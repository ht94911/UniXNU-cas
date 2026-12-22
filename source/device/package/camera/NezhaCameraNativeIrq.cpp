/* SPDX-License-Identifier: MIT */
#include "NezhaCameraNativeIrq.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <sys/systm.h>

extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *),
    void *, uint32_t *, uint64_t *);

namespace {
constexpr uint32_t TopStatus = 0x180;
constexpr uint32_t TopMask = 0x184, BufferMask = 0x1a4, RxMask = 0x1b4, RdiMask = 0x228;
constexpr uint32_t TopEvents = (1u << 2) | (1u << 3) | (1u << 16);
constexpr unsigned MaxDrainPasses = 8;
constexpr unsigned RescueIdleWaits = 8;
constexpr uint32_t RdiRupMiss = 1u << 8;
constexpr uint32_t RdiEvents = (1u << 23) | (1u << 12) | (1u << 9) | (1u << 4) | (1u << 3) | RdiRupMiss;
// The stock 1080 common v1 table also exposes informational lane and
// line events. Those status bits can be set during a valid capture.
constexpr uint32_t RxErrors = 0x25fff000u | 0x08000000u;
// Stock common v1 keeps RUP_MISS separate from the fatal/nonfatal masks.
// Its ISP context warns and returns without stopping or reapplying the
// stream. Camera131 stopped only because our extra0x180 classified bit8
// as fatal. Keep ILLEGAL_DT_SWITCH bit7 and ILLEGAL_BATCH_ID bit24 fatal.
constexpr uint32_t RdiErrors = 0x2c1c6001u | 0x12000000u | (1u << 7) | (1u << 24);
constexpr uint32_t masks[] = {TopMask, BufferMask, RxMask, RdiMask};
constexpr uint32_t ResetDone = 1;
}

struct NezhaCameraNativeIrq {
    NezhaCameraRegisterIo csid{}, vfe{};
    NezhaCameraIrqQueue queue{};
    NezhaCamera1080Events failure{};
    NezhaCamera1080Events last_completed{};
    NezhaCameraNativeIrqFailureSnapshot failure_snapshot{};
    uint32_t fault{}, handlers{}, spi_readback{};
    uint32_t wake_generation{},draining{};
    uint32_t idle_waits{}, rescues{};
    uint64_t spi_route{};
    uint32_t mask_before[4]{};
    bool used{}, armed{}, stopped{}, retired{};
};

/* nezha DT, full CSID1080 receivers only. One static cookie per SPI,
 * valid across sensor changes. Do not derive these non-linear SPIs. */
static constexpr unsigned spi[]={0x259,0x25b,0x1af};
static NezhaCameraNativeIrq receivers[sizeof(spi)/sizeof(spi[0])];
static bool known(const NezhaCameraNativeIrq *p)
{
    for (const auto &slot:receivers) if (&slot==p) return true;
    return false;
}

static void notify(NezhaCameraNativeIrq *owner)
{
    __atomic_add_fetch(&owner->wake_generation, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&owner->wake_generation);
}

static bool pending(const NezhaCameraNativeIrq *owner)
{
    return __atomic_load_n(&owner->fault, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&owner->armed, __ATOMIC_SEQ_CST) ||
        __atomic_load_n(&owner->queue.produced, __ATOMIC_ACQUIRE) !=
        __atomic_load_n(&owner->queue.consumed, __ATOMIC_ACQUIRE);
}

static void stop_sources(NezhaCameraNativeIrq *owner)
{
    // The caller qualified an otherwise idle, exclusive CSID instance.
    for (unsigned i = 0; i < 4; ++i)
        owner->csid.write(owner->csid.context, masks[i], owner->mask_before[i]);
}

static void capture_failure(NezhaCameraNativeIrq *owner)
{
    auto &snapshot = owner->failure_snapshot;
    snapshot.fault_ticks = mach_absolute_time();
    snapshot.last_completed = owner->last_completed;
    snapshot.produced = __atomic_load_n(&owner->queue.produced, __ATOMIC_ACQUIRE);
    snapshot.consumed = __atomic_load_n(&owner->queue.consumed, __ATOMIC_ACQUIRE);
    /* Full tfe1080 bus_wr_base0x1000/client23 and common_reg_v1.
     * Match Qualcomm print_wm_info's current-context readback; never
     * change context selectors or clear the bus's error words. */
    constexpr uint32_t vfe_offsets[] = {
        0x2c00, 0x2c04, 0x2c08, 0x2c90, 0x2c94, 0x2c98, 0x2c9c,
        0x2c1c, 0x1064, 0x1068,
    };
    constexpr uint32_t csid_offsets[] = {0x114, 0x118, 0x11c};
    for (unsigned i = 0; i < NezhaCameraNativeIrqFaultWords; ++i) {
        const uint32_t value = i < 10 ?
            owner->vfe.read(owner->vfe.context, vfe_offsets[i]) :
            owner->csid.read(owner->csid.context, csid_offsets[i - 10]);
        snapshot.words[i] = value;
        if (value != UINT32_MAX) snapshot.valid_words |= 1u << i;
    }
}

static void drain_pending(NezhaCameraNativeIrq *owner)
{
    bool should_notify = false;
    /* Each CSID SPI is rising-edge triggered. Drain and ACK
     * until TOP_IRQ_STATUS & TopEvents drops to zero so an event arriving
     * during ACK never leaves the CSID IRQ line latched high across frames. */
    for (unsigned pass = 0; pass < MaxDrainPasses; ++pass) {
        NezhaCamera1080Events event{};
        const bool read = nezha_camera1080_take_rdi0_events(&owner->csid, &owner->vfe, &event);
        const bool failed = (event.rx_irq & RxErrors) || (event.rdi0_irq & RdiErrors);
        if (read && event.buffer_done) {
            event.completed_time = mach_absolute_time();
            if (!failed) owner->last_completed = event;
        }
        const bool frame_event = event.updated || event.start_of_frame || event.end_of_frame ||
            event.buffer_done || (event.rdi0_irq & RdiRupMiss);
        if (!read || failed || (frame_event && !nezha_camera_irq_push(&owner->queue, &event))) {
            owner->failure = event;
            capture_failure(owner);
            __atomic_store_n(&owner->fault, !read ? 1u : failed ? 2u : 3u, __ATOMIC_RELEASE);
            stop_sources(owner);
            __atomic_store_n(&owner->armed, false, __ATOMIC_SEQ_CST);
            should_notify = true;
            break;
        }
        if (frame_event) should_notify = true;
        const uint32_t remaining = owner->csid.read(owner->csid.context, TopStatus);
        if (remaining == UINT32_MAX || (remaining & TopEvents) == 0) break;
    }
    if (should_notify || __atomic_load_n(&owner->fault, __ATOMIC_ACQUIRE)) notify(owner);
}

/* The queue has one producer. Masking TOP does not revoke a pending
 * GIC interrupt. Serialize the ISR with the worker's latched-edge rescue
 * across sample, ACK and enqueue. A nested arrival requests a rescan,
 * never spins on a preempted worker or acknowledges its event twice. */
static void drain_exclusive(NezhaCameraNativeIrq *owner)
{
    constexpr uint32_t idle=0,owned=1,rescan=2;
    if (__atomic_exchange_n(&owner->draining,rescan,__ATOMIC_ACQ_REL)!=idle) return;
    for (unsigned attempt=0;attempt<MaxDrainPasses;++attempt) {
        __atomic_store_n(&owner->draining,owned,__ATOMIC_RELEASE);
        if (__atomic_load_n(&owner->armed,__ATOMIC_SEQ_CST)) drain_pending(owner);
        uint32_t expected=owned;
        if (__atomic_compare_exchange_n(&owner->draining,&expected,idle,false,
                __ATOMIC_RELEASE,__ATOMIC_RELAXED)) return;
    }
    /* A continuously asserted source cannot monopolize the interrupt.
     * Retain queued events and let the existing bounded rescue handle
     * any still-latched status. */
    __atomic_store_n(&owner->draining,idle,__ATOMIC_RELEASE);
    notify(owner);
}

static void interrupt(void *cookie)
{
    auto *owner = static_cast<NezhaCameraNativeIrq *>(cookie);
    __atomic_add_fetch(&owner->handlers, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&owner->armed, __ATOMIC_SEQ_CST)) {
        // Match Qualcomm's interrupt-driven completion delivery. Only
        // the normal worker acquires CPU frames and submits replacements.
        drain_exclusive(owner);
    }
    __atomic_sub_fetch(&owner->handlers, 1u, __ATOMIC_SEQ_CST);
}

bool nezha_camera_native_irq_open(NezhaCameraNativeIrq **out,
    const NezhaCameraRegisterIo *csid, const NezhaCameraRegisterIo *vfe,
    NezhaCameraNativeIrqSetup *setup)
{
    return nz_receiver_irq_open(0,out,csid,vfe,setup);
}

bool nz_receiver_irq_open(unsigned index,NezhaCameraNativeIrq **out,
    const NezhaCameraRegisterIo *csid,const NezhaCameraRegisterIo *vfe,
    NezhaCameraNativeIrqSetup *setup)
{
    if (!setup) return false;
    *setup = {NezhaIrqSetupInvalid, 0, 0, 0};
    if (index>=sizeof(spi)/sizeof(spi[0])) return false;
    auto &irq=receivers[index];
    const unsigned intid=32u+spi[index];
    if (!out || *out || !csid || !csid->read || !csid->write || !vfe || !vfe->read ||
        (irq.used && (!irq.stopped || irq.armed ||
         __atomic_load_n(&irq.handlers,__ATOMIC_SEQ_CST) ||
         __atomic_load_n(&irq.draining,__ATOMIC_ACQUIRE) || (irq.fault && !irq.retired)))) {
        return false;
    }
    for (const auto &other:receivers) {
        if (&other==&irq || !other.used || other.retired) continue;
        if (csid->context==other.csid.context || csid->context==other.vfe.context ||
            vfe->context==other.csid.context || vfe->context==other.vfe.context) return false;
    }
    uint32_t before[4];
    for (unsigned i = 0; i < 4; ++i) {
        before[i] = csid->read(csid->context, masks[i]);
        /* Stock CSID common v1 leaves its reset-done subscription on
         * TOP while otherwise stopped. It is not a live frame consumer. */
        const uint32_t allowed = i == 0 ? ResetDone : 0;
        if (before[i] & ~allowed) {
            *setup = {NezhaIrqSetupBusyMask, masks[i], before[i], allowed};
            return false;
        }
    }
    const bool attached = irq.used;
    irq.used = true;
    irq.stopped = false;
    irq.retired = false;
    __atomic_store_n(&irq.fault, 0u, __ATOMIC_RELEASE);
    irq.queue = {};
    irq.failure = {};
    irq.last_completed = {};
    irq.failure_snapshot = {};
    irq.idle_waits = 0;
    irq.rescues = 0;
    irq.csid = *csid;
    irq.vfe = *vfe;
    for (unsigned i = 0; i < 4; ++i) irq.mask_before[i] = before[i];
    *out = &irq;
    // Stock CSID rising edge. ArmCpu accepts the architectural INTID.
    if (!attached) {
        const IOReturn status = armcpu_spi_attach(intid, true, interrupt,
            &irq, &irq.spi_readback, &irq.spi_route);
        if (status != kIOReturnSuccess) {
            *setup = {NezhaIrqSetupAttach, intid, static_cast<uint32_t>(status), 0};
            return false;
        }
    }
    if ((irq.spi_readback & 7u) != 7u) {
        *setup = {NezhaIrqSetupSpiReadback, intid, irq.spi_readback, 7};
        return false;
    }
    constexpr uint32_t BufferDone = 1u << 16;
    __atomic_store_n(&irq.armed, true, __ATOMIC_SEQ_CST);
    csid->write(csid->context, RdiMask, RdiEvents | RdiErrors);
    csid->write(csid->context, BufferMask, BufferDone);
    csid->write(csid->context, RxMask, RxErrors);
    csid->write(csid->context, TopMask, TopEvents | before[0]);
    const uint32_t expected[] = {TopEvents | before[0], BufferDone, RxErrors, RdiEvents | RdiErrors};
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t observed = csid->read(csid->context, masks[i]);
        if (observed != expected[i]) {
            *setup = {NezhaIrqSetupMaskReadback, masks[i], observed, expected[i]};
            return false;
        }
    }
    *setup = {NezhaIrqSetupOk, 0, 0, 0};
    return true;
}

bool nezha_camera_native_irq_next(NezhaCameraNativeIrq *owner, NezhaCamera1080Events *event)
{
    if (!known(owner) || !event || nezha_camera_native_irq_fault(owner)) return false;
    if (!nezha_camera_irq_pop(&owner->queue, event)) *event = {};
    return true;
}

static void try_rescue_latched_edge(NezhaCameraNativeIrq *owner)
{
    if (!__atomic_load_n(&owner->armed, __ATOMIC_SEQ_CST) ||
        __atomic_load_n(&owner->fault, __ATOMIC_ACQUIRE)) return;
    const uint32_t observed_top = owner->csid.read(owner->csid.context, TopStatus);
    if (observed_top == UINT32_MAX || (observed_top & TopEvents) == 0) return;
    /* Temporarily mask CSID TOP events and wait for any active ISR to exit
     * before draining the latched status, then re-enable TOP events so the
     * rising-edge SPI line returns cleanly to LOW. */
    owner->csid.write(owner->csid.context, TopMask, owner->mask_before[0]);
    for (unsigned us = 0; us < 100 && __atomic_load_n(&owner->handlers, __ATOMIC_SEQ_CST) != 0; ++us) {
        IODelay(1);
    }
    if (__atomic_load_n(&owner->handlers, __ATOMIC_SEQ_CST) == 0 &&
        __atomic_load_n(&owner->armed, __ATOMIC_SEQ_CST)) {
        drain_exclusive(owner);
        ++owner->rescues;
        if (owner->rescues <= 8) {
            printf("NEZHA CAMERA: rescued latched CSID edge count=%u top=%#x\n",
                owner->rescues, observed_top);
        }
    }
    if (__atomic_load_n(&owner->armed, __ATOMIC_SEQ_CST)) {
        owner->csid.write(owner->csid.context, TopMask, TopEvents | owner->mask_before[0]);
    }
}

void nezha_camera_native_irq_wait(NezhaCameraNativeIrq *owner, unsigned milliseconds)
{
    if (!known(owner) || !milliseconds || milliseconds > 1000) return;
    const uint32_t generation = __atomic_load_n(&owner->wake_generation, __ATOMIC_ACQUIRE);
    if (pending(owner)) {
        owner->idle_waits = 0;
        return;
    }
    const wait_result_t armed = assert_wait_timeout((event_t)&owner->wake_generation,
        THREAD_UNINT, milliseconds, NSEC_PER_MSEC);
    if (armed != THREAD_WAITING) return;
    /* IRQ or Close can arrive before or after assert_wait_timeout. A
     * changed generation or a newly queued event clears the registered
     * wait; a later wake is retained by the scheduler before thread_block.
     * Reuse the display/GPU owner's existing XNU wait/clear/block pattern. */
    if (pending(owner) || generation != __atomic_load_n(&owner->wake_generation, __ATOMIC_ACQUIRE))
        clear_wait(current_thread(), THREAD_AWAKENED);
    thread_block(THREAD_CONTINUE_NULL);
    if (pending(owner)) {
        owner->idle_waits = 0;
    } else if (++owner->idle_waits >= RescueIdleWaits) {
        owner->idle_waits = 0;
        try_rescue_latched_edge(owner);
    }
}

void nezha_camera_native_irq_wake(void)
{
    nz_receiver_irq_wake(&receivers[0]);
}

void nz_receiver_irq_wake(NezhaCameraNativeIrq *owner)
{
    if (known(owner)) notify(owner);
}

uint32_t nezha_camera_native_irq_fault(const NezhaCameraNativeIrq *owner)
{
    return known(owner) ? __atomic_load_n(&owner->fault, __ATOMIC_ACQUIRE) : UINT32_MAX;
}

bool nezha_camera_native_irq_failure(const NezhaCameraNativeIrq *owner, NezhaCamera1080Events *event)
{
    if (!known(owner) || !event || !nezha_camera_native_irq_fault(owner)) return false;
    *event = owner->failure;
    return true;
}

bool nezha_camera_native_irq_failure_snapshot(const NezhaCameraNativeIrq *owner,
    NezhaCameraNativeIrqFailureSnapshot *snapshot)
{
    if (!known(owner) || !snapshot || !owner->stopped ||
        __atomic_load_n(&owner->handlers, __ATOMIC_SEQ_CST) ||
        !nezha_camera_native_irq_fault(owner)) return false;
    *snapshot = owner->failure_snapshot;
    return true;
}

bool nezha_camera_native_irq_stop(NezhaCameraNativeIrq *owner)
{
    if (!known(owner) || !owner->used) return false;
    stop_sources(owner);
    __atomic_store_n(&owner->armed, false, __ATOMIC_SEQ_CST);
    notify(owner);
    for (unsigned ms = 0; ms <= 100; ++ms) {
        if (__atomic_load_n(&owner->handlers, __ATOMIC_SEQ_CST) == 0 &&
            !__atomic_load_n(&owner->draining,__ATOMIC_ACQUIRE)) {
            for (unsigned i = 0; i < 4; ++i)
                if (owner->csid.read(owner->csid.context, masks[i]) != owner->mask_before[i]) return false;
            owner->stopped = true;
            return true;
        }
        if (ms < 100) IOSleep(1);
    }
    return false;
}

bool nezha_camera_native_irq_retire(NezhaCameraNativeIrq **owner)
{
    if (!owner || !known(*owner)) return false;
    auto &irq=**owner;
    if (!irq.used || !irq.stopped ||
        __atomic_load_n(&irq.armed, __ATOMIC_SEQ_CST) ||
        __atomic_load_n(&irq.handlers, __ATOMIC_SEQ_CST) ||
        __atomic_load_n(&irq.draining,__ATOMIC_ACQUIRE)) return false;
    // No MMIO after resource release. The saved failure has already been
    // copied into the capture result; retain it here until the next open.
    irq.retired = true;
    *owner = nullptr;
    return true;
}
