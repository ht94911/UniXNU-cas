/* SPDX-License-Identifier: MIT */
#include "NezhaCameraNativeCapture.h"
#include "NezhaCameraCanoePins.h"
#include "NezhaCameraI2cGpio.h"
#include "NezhaCameraSem1218s.h"
#include "NezhaCameraSensorDesc.h"
#include "NezhaCameraNativeGcc.h"
#include "NezhaCameraNativeIrq.h"
#include "NezhaCameraNativeMemory.h"
#include "NezhaCameraNativeRpmh.h"
#include "NezhaCameraNativeSmmu.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include <string.h>
#include <sys/systm.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);

namespace {
struct RegisterWindow {
    vm_offset_t address;
    uint32_t bytes;
};

struct Capture {
    RegisterWindow window[12]{};
    RegisterWindow aux_phy_window[5]{};
    RegisterWindow gpio_window{}, mclk_window{};
    NezhaCameraRegisterIo reg[12]{};
    NezhaCameraGccIo gcc{};
    NezhaCameraCsiphy24Io phy{};
    NezhaCameraCaptureResourceIo resources_io{};
    NezhaCameraProfile profile{};
    NezhaCameraOvxModeWrite writes[2048]{};
    NezhaCameraMainPins pins{};
    NezhaCameraIfeBandwidth bandwidth{}, clear{};
    NezhaCameraCpasRt0Qos rt0_qos{};
    NezhaCameraRpmh *rpmh{};
    NezhaCameraNativeSmmu *smmu{};
    NezhaCameraNativeMemory *memory{};
    NezhaCameraNativeIrq *irq{};
    NezhaCamera1080Io camss{};
    NezhaCameraMainCaptureIo capture_io{};
    NezhaCameraMainCapture capture{};
    uint32_t cci_mask{}, timing[5]{}, vfe_bus_cgc_before{};
    const NezhaCameraNativeCaptureRequest *control_request{};
    unsigned control_frames{};
    NezhaCameraFrameStatus control_frame_status{NezhaFramesOk};
    bool used{}, cci_touched{}, dma_touched{}, running{}, cancelled{}, vfe_bus_cgc_owned{};
    unsigned stopped{};
    uint64_t completed_time{};
    uint64_t replacement_time{};
    bool replacement_pending{};
    const uint8_t *delivery_frame{};
    unsigned delivery_index{};
    bool delivery_active{};
    NezhaCameraFrameStatus copy_service_status{NezhaFramesOk};
    NezhaCameraNativeFrameWork work{};
    bool af_ready{};
    uint16_t af_min_dac{}, af_max_dac{}, af_infinity_dac{}, af_macro_dac{};
    uint16_t af_current_dac{}, af_park_dac{};
};

Capture state;
RegisterWindow display_observer[2];
enum { Camcc, Crm, Crmc, CrmCommon, IfeRsc, Cpas, Phy, Cci, Csid, Vfe, Tpg, CamnocRt };
constexpr uint32_t physical[] = {0x956d000, 0x9548000, 0x954a000, 0x954c000,
    0x9545000, 0x900b000, 0x9523000, 0x941b000, 0x9253000, 0x9151000, 0x93ff000, 0x9405000};
constexpr uint32_t sizes[] = {0x80000, 0x2000, 0x3000, 0x1000, 0x1000,
    0x1000, 0x2000, 0x1000, 0x6000, 0x20000, 0x1000, 0x10000};
constexpr uint32_t cci_master_irqs = 0x60ee6000u | (1u << 12) | (1u << 16) |
    (1u << 20) | (1u << 24) | (1u << 26);
// Qualcomm CAMSS v24 vfe_wm_start disables input clock gating before
// programming the full VFE1080 write master. The stock tfe1080 table
// confirms bus_wr_base 0x1000 and cgc_ovd offset 8.
constexpr uint32_t VfeBusCgc = 0x1008, VfeBusCgcNoGating = 0x07ffffff;

uint32_t read(void *cookie, uint32_t offset)
{
    const auto &w = *static_cast<RegisterWindow *>(cookie);
    if ((offset & 3u) || offset > w.bytes - 4u) return UINT32_MAX;
    const uint32_t value = *reinterpret_cast<volatile uint32_t *>(w.address + offset);
    __asm__ volatile("dmb oshld" ::: "memory");
    return value;
}

void write(void *cookie, uint32_t offset, uint32_t value)
{
    const auto &w = *static_cast<RegisterWindow *>(cookie);
    if ((offset & 3u) || offset > w.bytes - 4u) return;
    *reinterpret_cast<volatile uint32_t *>(w.address + offset) = value;
    __asm__ volatile("dsb oshst" ::: "memory");
}

void wait(void *, unsigned ms) { IOSleep(ms); }
void wait_frames(void *, unsigned ms) { nezha_camera_native_irq_wait(state.irq, ms); }
void wait_us(void *, unsigned us)
{
    if (us == 0u) return;
    if (us >= 50u) { IODelay(us); return; }
    uint64_t ticks = 0;
    nanoseconds_to_absolutetime((uint64_t)us * 1000ULL, &ticks);
    const uint64_t deadline = mach_absolute_time() + ticks;
    while (mach_absolute_time() < deadline) {
        __asm__ volatile("yield" ::: "memory");
    }
}

/* Four samples distinguish loss during the first APPS request from loss
 * during teardown. These are read-only versions/statuses, not frame
 * delivery evidence. Stock nezha DT supplies both physical addresses. */
void display_state(const char *stage)
{
    constexpr uint32_t address[] = {0x09800000, 0x09ac0000};
    for (unsigned i = 0; i < 2; ++i) {
        if (!display_observer[i].address)
            display_observer[i] = {ml_io_map(address[i], 0x1000), 0x1000};
    }
    if (!display_observer[0].address || !display_observer[1].address) return;
    printf("NEZHA CAMERA DISPLAY: %s dpu=%#x dsi=%#x ctrl=%#x status=%#x\n", stage,
        read(&display_observer[0], 0), read(&display_observer[1], 0),
        read(&display_observer[1], 4), read(&display_observer[1], 8));
}

void write_csid(void *cookie, uint32_t offset, uint32_t value)
{
    auto *s = static_cast<Capture *>(cookie);
    write(&s->window[Csid], offset, value);
    if (offset == 0x11c && value == 1 && s->replacement_pending) {
        /* The existing register write includes its device barrier. Record
         * the address-update submission, not a hardware acceptance or FPS.
         * No extra MMIO, IRQ logging or worker is introduced. */
        const uint64_t after = mach_absolute_time();
        if (s->replacement_time && after >= s->replacement_time &&
            after - s->replacement_time > s->work.completion_to_address_max)
            s->work.completion_to_address_max = after - s->replacement_time;
        ++s->work.replacements;
        s->replacement_pending = false;
    }
}

void write_vfe(void *cookie, uint32_t offset, uint32_t value)
{
    auto *s = static_cast<Capture *>(cookie);
    write(&s->window[Vfe], offset, value);
    if (offset == 0x2c04 && s->completed_time) {
        s->replacement_time = s->completed_time;
        s->replacement_pending = true;
    }
}

bool acquire_vfe_bus(Capture &s)
{
    auto &bus = s.reg[Vfe];
    if (s.vfe_bus_cgc_owned) return false;
    s.vfe_bus_cgc_before = bus.read(bus.context, VfeBusCgc);
    if (s.vfe_bus_cgc_before == UINT32_MAX) return false;
    s.vfe_bus_cgc_owned = true;
    const uint32_t expected = s.vfe_bus_cgc_before | VfeBusCgcNoGating;
    bus.write(bus.context, VfeBusCgc, expected);
    return bus.read(bus.context, VfeBusCgc) == expected;
}

bool restore_vfe_bus(Capture &s)
{
    if (!s.vfe_bus_cgc_owned) return true;
    auto &bus = s.reg[Vfe];
    const uint32_t current = bus.read(bus.context, VfeBusCgc);
    if (current == UINT32_MAX) return false;
    const uint32_t expected = (current & ~VfeBusCgcNoGating) |
        (s.vfe_bus_cgc_before & VfeBusCgcNoGating);
    bus.write(bus.context, VfeBusCgc, expected);
    if (bus.read(bus.context, VfeBusCgc) != expected) return false;
    s.vfe_bus_cgc_owned = false;
    return true;
}

uint8_t *frame_acquire(void *cookie, unsigned buffer)
{
    auto *s = static_cast<Capture *>(cookie);
    const uint64_t before = mach_absolute_time();
    if (s->completed_time && before >= s->completed_time && before - s->completed_time > s->work.queue_max)
        s->work.queue_max = before - s->completed_time;
    auto *frame = const_cast<uint8_t *>(static_cast<const uint8_t *>(nezha_camera_native_memory_acquire(s->memory, buffer)));
    const uint64_t after = mach_absolute_time();
    if (after >= before && after - before > s->work.acquire_max) s->work.acquire_max = after - before;
    return frame;
}

bool frame_return(void *cookie, unsigned buffer, bool requeue)
{
    auto *s = static_cast<Capture *>(cookie);
    const uint64_t before = mach_absolute_time();
    const bool returned = requeue ? nezha_camera_native_memory_publish(s->memory, buffer) :
        nezha_camera_native_memory_drop(s->memory, buffer);
    const uint64_t after = mach_absolute_time();
    if (after >= before && after - before > s->work.publish_max) s->work.publish_max = after - before;
    if (returned) {
        ++s->work.returns;
        if (s->completed_time && after >= s->completed_time &&
            after - s->completed_time > s->work.completion_to_publish_max)
            s->work.completion_to_publish_max = after - s->completed_time;
    }
    s->completed_time = 0;
    return returned;
}

uint32_t frame_fault(void *cookie)
{
    auto *s = static_cast<Capture *>(cookie);
    return nezha_camera_native_smmu_fault(s->smmu);
}

bool frame_next(void *cookie, NezhaCamera1080Events *event)
{
    auto *s = static_cast<Capture *>(cookie);
    const bool next = nezha_camera_native_irq_next(s->irq, event);
    if (next && event->buffer_done) s->completed_time = event->completed_time;
    return next;
}

bool client_continuing(void *cookie)
{
    const auto *request = static_cast<const NezhaCameraNativeCaptureRequest *>(cookie);
    return !__atomic_load_n(&state.stopped, __ATOMIC_ACQUIRE) &&
        request->consumer->continuing(request->consumer->context);
}

bool client_deliver(void *cookie, const NezhaCameraRaw10Layout *layout, const uint8_t *frame,
    size_t bytes, uint64_t ticks, uint32_t sequence)
{
    const auto *request = static_cast<const NezhaCameraNativeCaptureRequest *>(cookie);
    const unsigned owned = state.capture.cpu_frames;
    if (state.delivery_active || !owned || (owned & (owned - 1u))) return false;
    unsigned index = 0;
    while (index < NezhaCameraRdi1080MaxFrames && owned != (1u << index)) ++index;
    if (index == NezhaCameraRdi1080MaxFrames) return false;
    state.delivery_frame = frame;
    state.delivery_index = index;
    state.delivery_active = true;
    state.copy_service_status = NezhaFramesOk;
    const uint64_t before = mach_absolute_time();
    const bool delivered = request->consumer->deliver(request->consumer->context, layout, frame, bytes, ticks, sequence);
    const uint64_t after = mach_absolute_time();
    if (after >= before && after - before > state.work.delivery_max) state.work.delivery_max = after - before;
    if (delivered) ++state.work.deliveries;
    state.delivery_active = false;
    state.delivery_frame = nullptr;
    return delivered && state.copy_service_status == NezhaFramesOk;
}

void wait_controls(void *, unsigned milliseconds)
{
    const auto *request=state.control_request;
    if (!request) { IOSleep(milliseconds);return; }
    const NezhaCameraFrameMemoryIo memory{&state,frame_acquire,frame_return,frame_fault,frame_next};
    const NezhaCameraFrameConsumer client{const_cast<NezhaCameraNativeCaptureRequest *>(request),
        client_continuing,client_deliver};
    for (unsigned ms=0;ms<milliseconds;++ms) {
        /* CCI reports complete independently of RAW DMA. Waiting for CCI
         * must not leave both RAW buffers unconsumed. Reuse this same
         * worker and its exact cache/callback/requeue path; never consume
         * IRQs from another thread or poll the hardware a second time. */
        for (unsigned ready=0;ready<2 && state.control_frame_status==NezhaFramesOk &&
            client_continuing(client.context);++ready) {
            const unsigned before=state.capture.completed_frames;
            state.control_frame_status=nezha_camera_frame_consume(&state.capture_io,&state.capture,
                &state.reg[Csid],&memory,&client,0);
            state.control_frames+=state.capture.completed_frames-before;
            if (state.capture.completed_frames==before) break;
        }
        IODelay(1000);
    }
}

bool cci_idle(const NezhaCameraRegisterIo &bus)
{
    return bus.read(bus.context, 0x304) == 0 && bus.read(bus.context, 0x404) == 0 &&
        bus.read(bus.context, 0x504) == 0 && bus.read(bus.context, 0x604) == 0 &&
        bus.read(bus.context, 0x11c) == 0 && bus.read(bus.context, 0x21c) == 0;
}

bool restore_cci(Capture &s)
{
    if (!s.cci_touched) return true;
    auto &bus = s.reg[Cci];
    if (!cci_idle(bus)) {
        NezhaCameraCciObservation recovery{};
        if (nezha_camera_cci_recover_master(&bus, 1, 37500000, &recovery) != NezhaCciOk || !cci_idle(bus)) return false;
    }
    for (unsigned i = 0; i < 5; ++i) bus.write(bus.context, 0x200 + i * 4, s.timing[i]);
    for (unsigned i = 0; i < 5; ++i) if (bus.read(bus.context, 0x200 + i * 4) != s.timing[i]) return false;
    bus.write(bus.context, 0xc04, s.cci_mask);
    if (bus.read(bus.context, 0xc04) != s.cci_mask) return false;
    s.cci_touched = false;
    return true;
}

bool prepare_cci(Capture &s, NezhaCameraNativeCaptureResult &result)
{
    auto &bus = s.reg[Cci];
    if (bus.read(bus.context, 0) != NezhaCameraCciCanoeVersion) return false;
    s.cci_mask = bus.read(bus.context, 0xc04);
    if (s.cci_mask == UINT32_MAX || !cci_idle(bus)) return false;
    for (unsigned i = 0; i < 5; ++i) {
        s.timing[i] = bus.read(bus.context, 0x200 + i * 4);
        if (s.timing[i] == UINT32_MAX) return false;
    }
    s.cci_touched = true;
    bus.write(bus.context, 0xc04, s.cci_mask | cci_master_irqs);
    if (bus.read(bus.context, 0xc04) != (s.cci_mask | cci_master_irqs)) return false;
    result.status = nezha_camera_cci_recover_master(&bus, 1, 37500000, &result.cci);
    return result.status == NezhaCciOk;
}

bool checkpoint(const NezhaCameraNativeCaptureRequest &request, NezhaCameraNativeCaptureResult &result,
    NezhaCameraNativeCaptureStep step, unsigned a = 0, unsigned b = 0, unsigned c = 0)
{
    result.step = step;
    if (request.consumer && !client_continuing(const_cast<NezhaCameraNativeCaptureRequest *>(&request))) {
        state.cancelled = true;
        return false;
    }
    return !request.checkpoint || request.checkpoint(step, a, b, c);
}

bool cleanup(Capture &s, NezhaCameraNativeCaptureResult &result,
    const NezhaCameraRegisterIo &gpio, const NezhaCameraRegisterIo &mclk,
    const NezhaCameraMainRailIo &rails, const NezhaCameraCsiphy24Profile *profile, uint8_t *raw_sample)
{
    result.cleanup_step = NezhaNativeStopSensor;
    if (s.capture.sensor_transfer.needs_recovery) {
        NezhaCameraCciObservation recovery{};
        if (nezha_camera_cci_recover_master(&s.reg[Cci], 1, 37500000, &recovery) != NezhaCciOk) return false;
        s.capture.sensor_transfer.needs_recovery = false;
    }
    const bool paths_started = s.capture.rdi_started;
    if (!nezha_camera_main_capture_request_stop(&s.capture_io, &s.capture)) return false;
    result.cleanup_step = NezhaNativeStopIrq;
    if (s.irq && !nezha_camera_native_irq_stop(s.irq)) return false;
    if (s.irq) {
        result.irq_stopped = true;
        result.irq_fault = nezha_camera_native_irq_fault(s.irq);
        (void)nezha_camera_native_irq_failure(s.irq, &result.irq_failure);
        (void)nezha_camera_native_irq_failure_snapshot(s.irq, &result.irq_failure_snapshot);
    }
    if (paths_started) {
        result.cleanup_step = NezhaNativeStopCsid;
        result.csid_stop_attempted = true;
        /* The callback is joined before the worker reads/clears reset
         * status. A timeout retains the mappings and all resource leases;
         * neither a submitted stop nor reset-done proves CPAS drained. */
        if (!nezha_camera1080_reset_stopped_paths(&s.reg[Csid],
                &result.csid_stop_reset_status)) return false;
        result.csid_stop_acknowledged = true;
    }
    result.cleanup_step = NezhaNativeDrain;
    if (!nezha_camera_capture_resources_drain(&s.resources_io, &result.resources, true)) return false;
    // If cache publication failed, the sole CPU worker still owns this
    // frame. Drop its claim after drain without returning it to hardware.
    for (unsigned i = 0; i < NezhaCameraRdi1080MaxFrames; ++i) {
        if (!(s.capture.cpu_frames & (1u << i))) continue;
        if (!nezha_camera_native_memory_drop(s.memory, i) ||
            !nezha_camera_main_capture_release_frame(&s.capture_io, &s.capture, i, false)) return false;
    }
    result.cleanup_step = NezhaNativeDetach;
    const bool ready = !s.dma_touched || nezha_camera_native_smmu_prepare_detach(s.smmu);
    nezha_camera_native_smmu_fault_info(s.smmu, &result.smmu_fault);
    result.frames.fault |= result.smmu_fault.status;
    auto capture_io = s.capture_io;
    capture_io.dma_enter = nullptr;
    capture_io.dma_leave = nullptr;
    const bool detached = ready && (!s.dma_touched || nezha_camera_main_capture_finish_stop(&capture_io,
        nezha_camera_native_smmu_context(s.smmu), 100, &s.capture, true));
    if (s.smmu && !nezha_camera_native_smmu_release(&s.smmu, detached)) return false;
    result.cleanup_step = NezhaNativeReleaseMemory;
    if (raw_sample) {
        const unsigned final_buffer = result.frames.final_buffer;
        const auto *sample = nezha_camera_native_memory_acquire(s.memory, final_buffer);
        if (sample) {
            const size_t bytes = s.capture.layout.layout.frame_bytes;
            memcpy(raw_sample, sample, bytes);
            if (!nezha_camera_native_memory_drop(s.memory, final_buffer)) return false;
            result.raw_sample_bytes = bytes;
        }
    }
    if (s.memory && !nezha_camera_native_memory_release(&s.memory, true)) return false;
    /* QoS governs the active DMA path. Restore its owned words only
     * after the existing source/IRQ/reset/drain/detach sequence, before
     * releasing the surrounding CAMNOC clocks or CPAS lease. */
    if (s.rt0_qos.prepared || s.rt0_qos.touched) {
        result.cleanup_step = NezhaNativeRestoreRt0Qos;
        const auto qos_status = nezha_camera_cpas_rt0_qos_restore(&s.reg[CamnocRt],
            &result.resources.cpas, true, &s.rt0_qos);
        if (qos_status != NezhaCameraCpasOk) return false;
    }
    // Restore the bus clock bits only after producers, IRQ and DMA have
    // stopped. Capture resources still keep the VFE register page powered.
    if (!restore_vfe_bus(s)) return false;
    result.cleanup_step = NezhaNativeRestorePins;
    if (s.af_ready && s.cci_touched) {
        /* OEM 0.6 exponential soft-parking (pure integer) before VAF shutdown. */
        unsigned at = s.af_current_dac;
        const unsigned target = s.af_park_dac;
        for (unsigned step = 0; step < 16u && at != target; ++step) {
            unsigned next = target;
            if (at < target) {
                const unsigned rem = target - at;
                if (rem > 10u) {
                    next = target - (rem * 6u) / 10u;
                    if (next - at < 10u) next = at + 10u;
                    if (next > target) next = target;
                }
            } else {
                const unsigned rem = at - target;
                if (rem > 10u) {
                    next = target + (rem * 6u) / 10u;
                    if (at - next < 10u) next = at - 10u;
                    if (next < target) next = target;
                }
            }
            NezhaCameraAk7316Result mv{};
            if (nezha_camera_ak7316_set_position(&s.reg[Cci], (uint16_t)next, &mv) != NezhaCciOk)
                break;
            at = mv.position_dac;
            s.af_current_dac = (uint16_t)at;
            wait(nullptr, 10);
        }
        NezhaCameraAk7316Result deinit{};
        (void)nezha_camera_ak7316_deinitialize(&s.reg[Cci], &deinit);
        NezhaCameraCciObservation stby{};
        (void)nezha_camera_cci_write_reg8_byte(&s.reg[Cci], 1, 0x0c, 2, 0x40, &stby);
        wait(nullptr, 3);
        s.af_ready = false;
    }
    if (!restore_cci(s)) return false;
    if (s.pins.reset_held && !nezha_camera_main_restore_pins(&gpio, &mclk, &rails, &s.pins)) return false;
    result.cleanup_step = NezhaNativeReleaseResources;
    display_state("before-release");
    if (!nezha_camera_capture_resources_stop(&s.resources_io, &s.clear, profile,
        &result.resources, true, true)) return false;
    display_state("after-release");
    if (!nezha_camera_native_rpmh_close(&s.rpmh)) return false;
    result.cleanup_step = NezhaNativeCleanupDone;
    return true;
}
}

bool nezha_camera_native_capture(const NezhaCameraNativeCaptureRequest *request,
    NezhaCameraNativeCaptureResult *result)
{
    if (!request || !result || __atomic_load_n(&state.used, __ATOMIC_ACQUIRE) ||
        !request->command_database || request->database_bytes != 0x20000) return false;
    if (request->consumer && (request->test_pattern || request->raw_sample ||
        !request->consumer->continuing || !request->consumer->deliver)) return false;
    if (request->controls && (!request->consumer || !request->controls->take ||
        !request->controls->complete || !request->controls->readback)) return false;
    *result = {};
    result->step = NezhaNativeProfile;
    const bool pattern = request->test_pattern;
    if (!pattern && request->sensor_id != NEZHA_CAM_SENSOR_WIDE) {
        /* Phase 3 multi-sensor capture (Front OV50M, Ultra S5KJN5, Tele S5KHPE+SEM1218S).
         * Shares the exact same platform resource arbiter (CAMCC/CRM/CPAS/SMMU/Memory/
         * CSID0/VFE RDI0/IRQ) without duplicating singletons. */
        const auto *desc = nezha_camera_sensor_desc(request->sensor_id);
        NezhaCameraSensorProfile sp{};
        if (!desc || !nezha_camera_profile_open_sensor(request->profile, request->profile_bytes,
                request->sensor_id, &sp)) {
            return false;
        }
        __atomic_store_n(&state.used, true, __ATOMIC_RELEASE);
        state.stopped = 0;
        state.cancelled = false;
        state.completed_time = 0;
        state.replacement_time = 0;
        state.replacement_pending = false;
        state.delivery_frame = nullptr;
        state.delivery_active = false;
        state.copy_service_status = NezhaFramesOk;
        state.work = {};
        state.rt0_qos = {};

        /* Map shared CAMSS/CCI/CAMCC/CRM/CPAS windows once, plus this sensor's CSIPHY & MCLK. */
        result->step = NezhaNativeRegisterMap;
        for (unsigned i = 0; i < sizeof(physical) / sizeof(physical[0]); ++i) {
            if (i == Tpg) continue;
            if (!state.window[i].address) {
                state.window[i] = {ml_io_map(physical[i], sizes[i]), sizes[i]};
                if (!state.window[i].address) { result->status = physical[i]; state.used = false; return false; }
                if (i == Crmc) { state.window[i].address += 0x600; state.window[i].bytes -= 0x600; }
                if (i == CrmCommon) { state.window[i].address += 0xc00; state.window[i].bytes -= 0xc00; }
            }
            state.reg[i] = {&state.window[i], read, write, wait};
        }
        if (desc->csiphy_index >= 5u) { state.used = false; return false; }
        if (!state.aux_phy_window[desc->csiphy_index].address) {
            const uint32_t phy_pa = nezha_camera_csiphy_phys(desc->csiphy_index);
            state.aux_phy_window[desc->csiphy_index] = {ml_io_map(phy_pa, 0x2000u), 0x2000u};
            if (!state.aux_phy_window[desc->csiphy_index].address) {
                result->status = phy_pa; state.used = false; return false;
            }
        }
        if (!state.gpio_window.address) {
            const vm_offset_t ga = ml_io_map(NezhaCameraGpioPhysical, NezhaCameraGpioBytes);
            if (ga) state.gpio_window = {ga - NezhaCameraGpioOffset, NezhaCameraGpioBytes + NezhaCameraGpioOffset};
        }
        /* SM8850 cambistmclkcc (0x1760000, range 0..0x5010): MCLK0..7 live in page 0x1764000 at 0x1c stride! */
        if (!state.mclk_window.address) state.mclk_window = {ml_io_map(0x1764000, 0x1000), 0x1000};
        if (!state.gpio_window.address || !state.mclk_window.address ||
            desc->mclk_index > 7u || (desc->mclk_index * 0x1cu) + 0x1cu > state.mclk_window.bytes) {
            state.used = false; return false;
        }

        const NezhaCameraRegisterIo gpio_io{&state.gpio_window, read, write, wait};
        RegisterWindow mclk_slice{state.mclk_window.address + (desc->mclk_index * 0x1cu), 0x1cu};
        const NezhaCameraRegisterIo mclk_io{&mclk_slice, read, write, wait};
        const NezhaCameraRegisterIo phy_reg{&state.aux_phy_window[desc->csiphy_index], read, write, wait};

        if (!nezha_camera_native_gcc(&state.gcc) ||
            !nezha_camera_native_rpmh_open(&state.rpmh, request->command_database, request->database_bytes)) {
            state.used = false; return false;
        }
        state.phy = {phy_reg, wait_us};
        state.resources_io = {&state.gcc, &state.reg[Camcc], &state.reg[Crm], &state.reg[Crmc],
            &state.reg[CrmCommon], &state.reg[IfeRsc], &state.reg[Cpas], &state.phy, state.rpmh};
        state.camss = {&state, write_csid, write_vfe};
        state.capture_io = {};
        state.capture_io.cci = &state.reg[Cci];
        state.capture_io.camss = &state.camss;
        state.capture_io.cci_queue_words = request->cci_queue_words;

        NezhaCameraVrmState aux_rails[6]{};
        unsigned rails_held = 0;
        NezhaCameraVrmState aux_phy_extra[2]{};
        unsigned phy_extra_held = 0;
        NezhaCameraAuxCsiphyClocks aux_phy_clk{};
        bool aux_mx_arc = false;
        unsigned aux_step = 0;
        NezhaCameraI2cGpio gpio_i2c{};
        NezhaSem1218sState sem_state{};
        bool sem_active = false;
        bool sensor_streaming = false;
        bool aux_ok = false;

        /* Bus adapter struct for unified NezhaCameraSensorBusIo & NezhaSem1218sBusIo. */
        struct AuxBusCtx {
            const NezhaCameraSensorDescriptor *desc;
            NezhaCameraI2cGpio *gpio_i2c;
            const NezhaCameraRegisterIo *cci;
        } bus_ctx{desc, &gpio_i2c, &state.reg[Cci]};

        auto cci_recover_if_needed = [](const NezhaCameraRegisterIo *cci, unsigned master,
                                        enum NezhaCameraCciStatus st, const NezhaCameraCciObservation &obs) -> bool {
            if (st == NezhaCciOk) return true;
            if (obs.needs_recovery || st == NezhaCciNack || st == NezhaCciBusy || st == NezhaCciTimeout || st == NezhaCciIoError) {
                NezhaCameraCciObservation rec{};
                (void)nezha_camera_cci_recover_master(cci, master, 37500000u, &rec);
            }
            return false;
        };
        auto aux_write = [](void *c, uint8_t slave7, uint16_t reg, uint16_t val, uint8_t val_bytes) -> bool {
            auto *ctx = static_cast<AuxBusCtx *>(c);
            if (ctx->desc->bus_type == NezhaBusQup2Gpio) {
                return (val_bytes == 2u)
                    ? nezha_camera_i2c_gpio_write_reg16_val16(ctx->gpio_i2c, slave7, reg, val)
                    : nezha_camera_i2c_gpio_write_reg16_val8(ctx->gpio_i2c, slave7, reg, (uint8_t)val);
            }
            const unsigned master = (ctx->desc->bus_type == NezhaBusCci0Master0) ? 0u : 1u;
            NezhaCameraCciObservation obs{};
            const auto st = (val_bytes == 2u)
                ? nezha_camera_cci_write_word(ctx->cci, master, slave7, reg, val, &obs)
                : nezha_camera_cci_write_byte(ctx->cci, master, slave7, reg, (uint8_t)val, &obs);
            if (st != NezhaCciOk) {
                NezhaCameraCciObservation rec{};
                (void)nezha_camera_cci_recover_master(ctx->cci, master, 37500000u, &rec);
                return false;
            }
            return true;
        };
        auto aux_read = [](void *c, uint8_t slave7, uint16_t reg, uint16_t *val, uint8_t val_bytes) -> bool {
            auto *ctx = static_cast<AuxBusCtx *>(c);
            if (ctx->desc->bus_type == NezhaBusQup2Gpio) {
                if (val_bytes == 2u) return nezha_camera_i2c_gpio_read_reg16_val16(ctx->gpio_i2c, slave7, reg, val);
                uint8_t b = 0;
                if (!nezha_camera_i2c_gpio_read_reg16_val8(ctx->gpio_i2c, slave7, reg, &b)) return false;
                *val = b;
                return true;
            }
            const unsigned master = (ctx->desc->bus_type == NezhaBusCci0Master0) ? 0u : 1u;
            NezhaCameraCciObservation obs{};
            uint8_t b0 = 0, b1 = 0;
            if (nezha_camera_cci_read_byte(ctx->cci, master, slave7, reg, &b0, &obs) != NezhaCciOk) {
                NezhaCameraCciObservation rec{};
                (void)nezha_camera_cci_recover_master(ctx->cci, master, 37500000u, &rec);
                return false;
            }
            if (val_bytes == 1u) { *val = b0; return true; }
            if (nezha_camera_cci_read_byte(ctx->cci, master, slave7, (uint16_t)(reg + 1u), &b1, &obs) != NezhaCciOk) {
                NezhaCameraCciObservation rec{};
                (void)nezha_camera_cci_recover_master(ctx->cci, master, 37500000u, &rec);
                return false;
            }
            *val = (uint16_t)(((uint16_t)b0 << 8) | b1);
            return true;
        };
        const NezhaCameraSensorBusIo sensor_bus{&bus_ctx, aux_write, aux_read, wait};

        auto sem_write = [](void *c, uint8_t slave7, uint16_t reg, const uint8_t *data, size_t len) -> bool {
            auto *ctx = static_cast<AuxBusCtx *>(c);
            NezhaCameraCciObservation obs{};
            const auto st = nezha_camera_cci_write_burst(ctx->cci, 0u, slave7, reg, data, len,
                NezhaCameraCciCanoeQueue0Words, &obs);
            if (st != NezhaCciOk) {
                NezhaCameraCciObservation rec{};
                (void)nezha_camera_cci_recover_master(ctx->cci, 0u, 37500000u, &rec);
                return false;
            }
            return true;
        };
        auto sem_read = [](void *c, uint8_t slave7, uint16_t reg, uint8_t *data, size_t len) -> bool {
            auto *ctx = static_cast<AuxBusCtx *>(c);
            for (size_t i = 0; i < len; ++i) {
                NezhaCameraCciObservation obs{};
                if (nezha_camera_cci_read_byte(ctx->cci, 0u, slave7, (uint16_t)(reg + i), &data[i], &obs) != NezhaCciOk) {
                    NezhaCameraCciObservation rec{};
                    (void)nezha_camera_cci_recover_master(ctx->cci, 0u, 37500000u, &rec);
                    return false;
                }
            }
            return true;
        };
        (void)cci_recover_if_needed;
        const NezhaSem1218sBusIo sem_bus{&bus_ctx, sem_write, sem_read, wait};

        do {
            constexpr uint32_t average = 471860000, peak = 925857000;
            if (!nezha_camera_ife_bandwidth_checked(request->command_database, request->database_bytes,
                    average, peak, average, peak, &state.bandwidth, &result->bandwidth_failure) ||
                !nezha_camera_ife_bandwidth_checked(request->command_database, request->database_bytes,
                    0, 0, 0, 0, &state.clear, &result->bandwidth_failure)) break;
            /* Pass NULL profile first so CSIPHY2/3/4 MMIO is NOT touched before its CAM_CC clock & MX rail are on! */
            aux_step = 1;
            if (desc->csiphy_index == 2u || desc->csiphy_index == 4u) {
                if (!nezha_camera_rpmh_acquire_arc(state.rpmh, NezhaCameraArcMx, 64)) break;
                aux_mx_arc = true;
            }
            aux_step = 2;
            if (!nezha_camera_capture_resources_start(&state.resources_io, &state.bandwidth,
                    nullptr, &result->resources)) break;
            /* Acquire PHY rails, CCI0 clock, and the exact CSIPHY2/3/4 CAM_CC timer+rx clocks BEFORE starting CSIPHY! */
            aux_step = 3;
            bool phy_rails_ok = true;
            for (unsigned pr = 0; pr < 2u; ++pr) {
                if (!nezha_camera_rpmh_acquire_phy(state.rpmh, (enum NezhaCameraPhyRail)pr)) {
                    phy_rails_ok = false;
                    break;
                }
            }
            if (!phy_rails_ok) break;
            /* SM8850 CSIPHY2 (Front) & CSIPHY4 (Ultra-Wide) use L3D_E0 (0.88V) for csi-vdd-0p9
             * (CSIPHY0/1/3 use L3I_E0); CSIPHY4 also needs L9B_E0 (1.2V) and CPAS_AON_CAM_SEL0
             * (cpas + 0x1e0) bits 0 & 8 cleared to route PHY4 to main CSID0 instead of AON! */
            if (desc->csiphy_index == 2u || desc->csiphy_index == 4u) {
                if (!nezha_camera_rpmh_acquire_named(state.rpmh, request->command_database,
                        request->database_bytes, "L3D_E0", 880u, &aux_phy_extra[phy_extra_held])) {
                    break;
                }
                ++phy_extra_held;
            }
            if (desc->csiphy_index == 4u) {
                if (nezha_camera_rpmh_acquire_named(state.rpmh, request->command_database,
                        request->database_bytes, "L9B_E0", 1200u, &aux_phy_extra[phy_extra_held])) {
                    ++phy_extra_held;
                }
                const uint32_t aon_before = state.reg[Cpas].read(state.reg[Cpas].context, 0x1e0u);
                if (aon_before != UINT32_MAX && (aon_before & 0x101u) != 0u) {
                    state.reg[Cpas].write(state.reg[Cpas].context, 0x1e0u, aon_before & ~0x101u);
                }
                const uint32_t aon_after = state.reg[Cpas].read(state.reg[Cpas].context, 0x1e0u);
                printf("NEZHA CAMERA AUX: csiphy4 CPAS_AON_SEL0 %#x -> %#x\n", aon_before, aon_after);
            }
            aux_step = 4;
            if (nezha_camera_camcc_select_cci0_rate(&state.reg[Camcc], &result->resources.top, 37500000) != NezhaCameraCamccOk ||
                nezha_camera_camcc_enable_cci0(&state.reg[Camcc], &result->resources.top) != NezhaCameraCamccOk) break;
            aux_step = 5;
            if (nezha_camera_camcc_acquire_aux_csiphy(&state.reg[Camcc], desc->csiphy_index, &aux_phy_clk) != NezhaCameraCamccOk) break;
            aux_step = 6;
            if (!nezha_camera_csiphy24_start(&state.phy, &sp.phy, &result->resources.phy)) break;
            aux_step = 7;
            (void)nezha_camera_cpas_rt0_qos_start(&state.reg[CamnocRt], &result->resources.cpas, &state.rt0_qos);

            /* Power up sensor-specific RPMh rails. */
            bool rails_ok = true;
            for (unsigned r = 0; r < desc->rail_count; ++r) {
                if (!nezha_camera_rpmh_acquire_named(state.rpmh, request->command_database,
                        request->database_bytes, desc->rails[r].vrm_name, desc->rails[r].mv, &aux_rails[r])) {
                    rails_ok = false; break;
                }
                ++rails_held;
                if (desc->rails[r].delay_ms) wait(nullptr, desc->rails[r].delay_ms);
            }
            if (!rails_ok) break;

            /* Enable optional power GPIO, drive MCLK (19.2MHz XO), release reset GPIO. */
            const auto drive_gpio = [&](uint32_t g, bool high, bool func1) {
                const uint32_t off = g * NezhaCameraGpioStride;
                if (!func1) {
                    const uint32_t o = gpio_io.read(gpio_io.context, off + 4u);
                    gpio_io.write(gpio_io.context, off + 4u, (o & ~2u) | (high ? 2u : 0u));
                }
                const uint32_t c = gpio_io.read(gpio_io.context, off);
                const uint32_t ext = (c & (1u << 11)) ? (1u << 12) : 0u;
                const uint32_t cfg = func1 ? ((1u << 2) | (1u << 6)) : (1u << 9);
                gpio_io.write(gpio_io.context, off, (c & ~0x13ffu) | cfg | ext);
            };
            drive_gpio(desc->reset_gpio, false, false);
            if (desc->power_gpio) { drive_gpio(desc->power_gpio, true, false); wait(nullptr, 2); }
            /* Start MCLK RCG at 19.2MHz XO (matching ios-hyper camera_sm8850.c mclk()):
             * force root on -> set XO div1 -> update -> enable CBCR -> wait CLK_OFF clear. */
            {
                mclk_io.write(mclk_io.context, 0x0u, mclk_io.read(mclk_io.context, 0x0u) | 2u);
                const uint32_t cfg = mclk_io.read(mclk_io.context, 0x4u);
                mclk_io.write(mclk_io.context, 0x4u, (cfg & ~0x371fu) | 1u);
                mclk_io.write(mclk_io.context, 0x0u, mclk_io.read(mclk_io.context, 0x0u) | 1u);
                for (unsigned ms = 0; ms < 50u && (mclk_io.read(mclk_io.context, 0x0u) & 1u); ++ms) {
                    wait(nullptr, 1);
                }
                const uint32_t br = mclk_io.read(mclk_io.context, 0x18u);
                if ((br & 1u) == 0u) mclk_io.write(mclk_io.context, 0x18u, br | 1u);
                for (unsigned ms = 0; ms < 50u && (mclk_io.read(mclk_io.context, 0x18u) & (1u << 31)); ++ms) {
                    wait(nullptr, 1);
                }
            }
            drive_gpio(desc->mclk_gpio, false, true);
            wait(nullptr, 2);
            drive_gpio(desc->reset_gpio, true, false);
            wait(nullptr, 5);

            /* Acquire sensor control bus (QUP2 GPIO I2C or CCI0 Master 0). */
            if (desc->bus_type == NezhaBusQup2Gpio) {
                if (!nezha_camera_i2c_gpio_acquire(&gpio_i2c, &gpio_io, wait_us, desc->sda_gpio, desc->scl_gpio, 1u)) break;
            } else {
                drive_gpio(desc->sda_gpio, false, true);
                drive_gpio(desc->scl_gpio, false, true);
                NezhaCameraCciObservation cci_init{};
                if (nezha_camera_cci_recover_master(&state.reg[Cci], 0u, 37500000u, &cci_init) != NezhaCciOk) break;
                state.cci_touched = true;
            }

            /* Probe exact chip ID, apply init + mode register tables. */
            uint16_t chip_id = 0;
            aux_step = 9;
            if (!nezha_camera_sensor_probe_id(desc, &sensor_bus, &chip_id)) {
                printf("NEZHA CAMERA: aux sensor %s chip-id mismatch got=%#x want=%#x\n",
                    desc->name, chip_id, desc->chip_id_expected);
                break;
            }
            printf("NEZHA CAMERA AUX: %s chip-id OK got=%#x init=%zu mode=%zu\n",
                desc->name, chip_id, sp.init_count, sp.mode_count);
            aux_step = 10;
            const uint64_t init_t0 = mach_absolute_time();
            bool writes_ok = true;
            auto run_write_table = [&](const NezhaCameraSensorRegWrite *tbl, size_t cnt) {
                size_t w = 0;
                while (w < cnt && writes_ok) {
                    if ((w & 63u) == 0u && !client_continuing(const_cast<NezhaCameraNativeCaptureRequest *>(request))) {
                        writes_ok = false;
                        break;
                    }
                    const uint8_t vb = tbl[w].val_bytes;
                    if (desc->bus_type == NezhaBusQup2Gpio && (vb == 1u || vb == 2u)) {
                        uint8_t burst[66];
                        const uint16_t start_reg = tbl[w].reg;
                        burst[0] = (uint8_t)(start_reg >> 8);
                        burst[1] = (uint8_t)(start_reg & 0xffu);
                        size_t blen = 2u;
                        uint16_t expect_reg = start_reg;
                        uint16_t tail_delay = 0u;
                        while (w < cnt && tbl[w].val_bytes == vb && tbl[w].reg == expect_reg &&
                               blen + vb <= sizeof(burst)) {
                            if (vb == 2u) {
                                burst[blen++] = (uint8_t)(tbl[w].value >> 8);
                                burst[blen++] = (uint8_t)(tbl[w].value & 0xffu);
                            } else {
                                burst[blen++] = (uint8_t)(tbl[w].value & 0xffu);
                            }
                            expect_reg = (uint16_t)(expect_reg + vb);
                            tail_delay = tbl[w].delay_ms;
                            ++w;
                            if (tail_delay != 0u) break;
                        }
                        writes_ok = nezha_camera_i2c_gpio_write(&gpio_i2c, desc->slave7, burst, blen);
                        if (writes_ok && tail_delay) wait(nullptr, tail_delay);
                    } else if ((desc->bus_type == NezhaBusCci0Master0 || desc->bus_type == NezhaBusCci0Master1) &&
                               (vb == 1u || vb == 2u)) {
                        const unsigned master = (desc->bus_type == NezhaBusCci0Master0) ? 0u : 1u;
                        const uint16_t start_reg = tbl[w].reg;
                        uint8_t burst[256];
                        size_t blen = 0u;
                        uint16_t expect_reg = start_reg;
                        uint16_t tail_delay = 0u;
                        const size_t w_start = w;
                        while (w < cnt && tbl[w].val_bytes == vb && tbl[w].reg == expect_reg &&
                               blen + vb <= sizeof(burst)) {
                            if (vb == 2u) {
                                burst[blen++] = (uint8_t)(tbl[w].value >> 8);
                                burst[blen++] = (uint8_t)(tbl[w].value & 0xffu);
                            } else {
                                burst[blen++] = (uint8_t)(tbl[w].value & 0xffu);
                            }
                            expect_reg = (uint16_t)(expect_reg + vb);
                            tail_delay = tbl[w].delay_ms;
                            ++w;
                            if (tail_delay != 0u) break;
                        }
                        if (w - w_start >= 2u) {
                            NezhaCameraCciObservation obs{};
                            writes_ok = nezha_camera_cci_write_burst(bus_ctx.cci, master, desc->slave7,
                                start_reg, burst, blen, NezhaCameraCciCanoeQueue0Words, &obs) == NezhaCciOk;
                        } else {
                            writes_ok = aux_write(&bus_ctx, desc->slave7, tbl[w_start].reg, tbl[w_start].value, vb);
                        }
                        if (writes_ok && tail_delay) wait(nullptr, tail_delay);
                    } else {
                        writes_ok = aux_write(&bus_ctx, desc->slave7, tbl[w].reg, tbl[w].value, vb);
                        if (writes_ok && tbl[w].delay_ms) wait(nullptr, tbl[w].delay_ms);
                        ++w;
                    }
                }
            };
            run_write_table(sp.init_writes, sp.init_count);
            run_write_table(sp.mode_writes, sp.mode_count);
            {
                uint64_t ns = 0;
                absolutetime_to_nanoseconds(mach_absolute_time() - init_t0, &ns);
                printf("NEZHA CAMERA AUX: %s init_done ok=%u ms=%u\n",
                    desc->name, (unsigned)writes_ok, (unsigned)(ns / 1000000ULL));
            }
            if (!writes_ok) break;

            /* Initialize SEM1218S continuous optical zoom + AF on Telephoto.
             * Always recover CCI0 Master 0 cleanly if SEM1218S probe NACKs so
             * subsequent sensor AE and stream-on writes never hit NezhaCciBusy. */
            aux_step = 11;
            if (desc->actuator_type == NezhaActuatorSem1218s) {
                sem_active = nezha_sem1218s_init(&sem_bus, desc->actuator_slave7, &sem_state);
                printf("NEZHA CAMERA AUX: %s sem1218s ok=%u slave=%#x\n",
                    desc->name, (unsigned)sem_active, (unsigned)sem_state.slave7);
                if (!sem_active) {
                    NezhaCameraCciObservation rec{};
                    (void)nezha_camera_cci_recover_master(&state.reg[Cci], 0u, 37500000u, &rec);
                }
                if (sem_active && request->controls && request->controls->zoom_state) {
                    request->controls->zoom_state(request->controls->context, true, sem_state.current_ratio_q16);
                }
                if (sem_active && request->controls && request->controls->focus_state) {
                    request->controls->focus_state(request->controls->context, true,
                        sem_state.focus_min_dac, sem_state.focus_max_dac, sem_state.current_focus_dac, 0);
                }
            }

            /* Prepare shared 3x15 MiB DMA pool, SMMU, IRQ, CSID0/RDI0 for sp.width x sp.height. */
            aux_step = 12;
            uint32_t csid_reset = 0;
            if (!nezha_camera1080_prepare_csid(&state.reg[Csid], &csid_reset)) break;
            aux_step = 13;
            if (!nezha_camera_native_irq_open(&state.irq, &state.reg[Csid], &state.reg[Vfe], &result->irq_setup)) break;
            unsigned aux_phys_bits = 0;
            if (nezha_camera_native_smmu_prepare(&state.smmu, request->slot, request->bank,
                    request->asid, &aux_phys_bits) != ArmSmmu4KSuccess) break;
            aux_step = 14;
            if (!nezha_camera_native_memory_prepare(&state.memory, aux_phys_bits, sp.width, sp.height) ||
                !nezha_camera_native_memory_hold(state.memory)) break;
            if (nezha_camera_native_smmu_bind(state.smmu, state.memory) != ArmSmmu4KSuccess) break;
            state.capture_io.smmu = nezha_camera_native_smmu_io(state.smmu);
            state.capture_io.dma_owner = state.smmu;
            state.capture_io.dma_enter = nezha_camera_native_smmu_capture_enter;
            state.capture_io.dma_leave = nezha_camera_native_smmu_capture_leave;
            if (!acquire_vfe_bus(state)) break;
            state.dma_touched = true;

            aux_step = 15;
            const auto *plan = nezha_camera_native_memory_plan(state.memory);
            if (!plan || plan->frame_count < 2u ||
                !nezha_camera_rdi1080_pool_layout(sp.width, sp.height, plan->frames, plan->frame_count,
                    &state.capture.layout)) break;
            if (!nezha_camera_native_smmu_capture_enter(state.smmu)) break;
            const auto dma_st = nezha_camera_attach_ife_dma(state.capture_io.smmu, request->slot,
                request->bank, nezha_camera_native_smmu_context(state.smmu), 100,
                &state.capture.dma, &state.capture.dma_readback);
            nezha_camera_native_smmu_capture_leave(state.smmu);
            if (dma_st != ArmSmmu4KSuccess) break;

            aux_step = 16;
            const bool is_cphy = (desc->phy_type == NezhaPhyCphy3Trio);
            NezhaCamera1080Input aux_input{};
            aux_input.source = is_cphy ? NezhaCamera1080Cphy : NezhaCamera1080Dphy;
            aux_input.index = desc->csiphy_index;
            aux_input.lane_count = is_cphy ? 3u : 4u;
            aux_input.lanes[0] = 0;
            aux_input.lanes[1] = 1;
            aux_input.lanes[2] = 2;
            aux_input.lanes[3] = is_cphy ? 0 : 3;
            aux_input.epd_mode = (desc->sensor_id == NEZHA_CAM_SENSOR_TELE);
            aux_input.vc_full_width = (desc->val_width == NezhaRegVal16);
            if (!nezha_camera1080_start_rdi0(&state.camss, &aux_input, sp.width, sp.height, plan->frames)) break;
            state.capture.queued[0] = 0;
            state.capture.queued[1] = 1;
            state.capture.queued_count = 2;
            state.capture.ready_frames = plan->frame_count >= 3u ? (1u << 2) : 0u;
            state.capture.rdi_started = true;
            state.capture.stream_may_be_on = true;

            /* Apply sane indoor initial exposure & gain BEFORE stream-on so S5KJN5 /
             * S5KHPE / OV50M never start pitch-black, and publish readback so userland
             * AE runs continuously at 30 FPS on every auxiliary sensor. */
            aux_step = 17;
            const uint32_t init_fll = desc->frame_lines_min ? desc->frame_lines_min : 3488u;
            const uint32_t init_exp = (init_fll > 1600u) ? 1500u : (init_fll / 2u);
            const uint32_t init_gain = 1024u; /* 4.0x analog gain (Q8) */
            (void)nezha_camera_sensor_apply_ae(desc, &sensor_bus, init_exp, init_gain, init_fll);
            if (request->controls && request->controls->readback) {
                NezhaCameraOvxControlReadback init_rb{};
                init_rb.exposure_lines = init_exp;
                init_rb.frame_lines = init_fll;
                init_rb.analog_gain_q8 = (uint16_t)init_gain;
                init_rb.digital_gain_q10 = 1024u;
                init_rb.bytes_read = 11u;
                request->controls->readback(request->controls->context, &init_rb, 0u);
            }
            if (!nezha_camera_sensor_set_stream(desc, &sensor_bus, true)) break;
            sensor_streaming = true;
            aux_step = 18;

            const NezhaCameraFrameMemoryIo memory_io{&state, frame_acquire, frame_return, frame_fault, frame_next};
            const NezhaCameraFrameConsumer client{const_cast<NezhaCameraNativeCaptureRequest *>(request),
                client_continuing, client_deliver};
            NezhaCameraRegisterIo frame_wait = state.reg[Csid];
            frame_wait.wait_ms = wait_frames;
            __atomic_store_n(&state.running, true, __ATOMIC_RELEASE);
            state.control_request = request;

            while (client_continuing(client.context)) {
                result->status = nezha_camera_frame_consume(&state.capture_io, &state.capture,
                    &frame_wait, &memory_io, &client, 1000);
                if (result->status != NezhaFramesOk) break;
                if (request->controls && client_continuing(client.context)) {
                    if (sem_active && request->controls->take_zoom) {
                        uint32_t target_zoom = 0;
                        if (request->controls->take_zoom(request->controls->context, &target_zoom)) {
                            if (nezha_sem1218s_set_zoom(&sem_bus, &sem_state, target_zoom) &&
                                request->controls->zoom_state) {
                                request->controls->zoom_state(request->controls->context, true,
                                    sem_state.current_ratio_q16);
                            }
                        }
                    }
                    if (sem_active && request->controls->take_focus) {
                        uint16_t target_dac = 0;
                        if (request->controls->take_focus(request->controls->context, &target_dac)) {
                            if (nezha_sem1218s_set_focus(&sem_bus, &sem_state, target_dac) &&
                                request->controls->focus_state) {
                                request->controls->focus_state(request->controls->context, true,
                                    sem_state.focus_min_dac, sem_state.focus_max_dac,
                                    sem_state.current_focus_dac, state.capture.completed_frames);
                            }
                        }
                    }
                    NezhaCameraOvxControls ae_req{};
                    if (request->controls->take(request->controls->context, &ae_req)) {
                        const bool ae_ok = nezha_camera_sensor_apply_ae(desc, &sensor_bus,
                            ae_req.exposure_lines, ae_req.gain_q8, ae_req.frame_lines);
                        NezhaCameraOvxControlResult cr{};
                        request->controls->complete(request->controls->context,
                            ae_ok ? NezhaCciOk : NezhaCciIoError, &cr, state.capture.completed_frames);
                        if (ae_ok && request->controls->readback) {
                            NezhaCameraOvxControlReadback rb{};
                            rb.exposure_lines = ae_req.exposure_lines;
                            rb.frame_lines = ae_req.frame_lines;
                            rb.analog_gain_q8 = (uint16_t)ae_req.gain_q8;
                            rb.digital_gain_q10 = 1024u;
                            rb.bytes_read = 11u;
                            request->controls->readback(request->controls->context, &rb, state.capture.completed_frames);
                        }
                    }
                }
            }
            aux_ok = (result->status == NezhaFramesOk && state.capture.completed_frames > 0u);
        } while (false);
        if (state.capture.completed_frames == 0u && aux_step >= 6u) {
            uint16_t fcnt = 0xffffu;
            if (sensor_streaming) {
                const uint16_t fcreg = (desc->val_width == NezhaRegVal16) ? 0x0004u : 0x0100u;
                (void)sensor_bus.read_reg16(sensor_bus.context, desc->slave7, fcreg, &fcnt, (uint8_t)desc->val_width);
            }
            printf("NEZHA CAMERA AUX DIAG: %s step=%u fcnt=%#x mclk=%#x aon=%#x csid_top=%#x rx=%#x rdi0=%#x buf=%#x pkts=%#x crc=%#x phy_en=%#x phy_rst=%#x phy_ref=%#x phy_st0=%#x ln0=%#x clk=%#x\n",
                desc->name, aux_step, fcnt,
                mclk_io.read(mclk_io.context, 0x18u),
                state.reg[Cpas].read(state.reg[Cpas].context, 0x1e0u),
                state.reg[Csid].read(state.reg[Csid].context, 0x180u),
                state.reg[Csid].read(state.reg[Csid].context, 0x1b0u),
                state.reg[Csid].read(state.reg[Csid].context, 0x224u),
                state.reg[Csid].read(state.reg[Csid].context, 0x1a0u),
                state.reg[Csid].read(state.reg[Csid].context, 0x8c0u),
                state.reg[Csid].read(state.reg[Csid].context, 0x8c8u),
                phy_reg.read(phy_reg.context, 0x1014u),
                phy_reg.read(phy_reg.context, 0x1000u),
                phy_reg.read(phy_reg.context, 0x1184u),
                phy_reg.read(phy_reg.context, 0x1138u),
                phy_reg.read(phy_reg.context, 0x00c0u),
                phy_reg.read(phy_reg.context, 0x0ec0u));
        }
        printf("NEZHA CAMERA AUX: %s csiphy=%u step=%u ok=%u status=%u frames=%u\n",
            desc->name, desc->csiphy_index, aux_step, (unsigned)aux_ok,
            result->status, state.capture.completed_frames);

        /* Clean teardown for auxiliary sensor. */
        if (sensor_streaming) (void)nezha_camera_sensor_set_stream(desc, &sensor_bus, false);
        if (state.capture.rdi_started) nezha_camera1080_request_rdi0_stop(&state.camss);
        if (state.irq) (void)nezha_camera_native_irq_stop(state.irq);
        if (state.capture.rdi_started) {
            uint32_t stop_rst = 0;
            (void)nezha_camera1080_reset_stopped_paths(&state.reg[Csid], &stop_rst);
        }
        (void)nezha_camera_capture_resources_drain(&state.resources_io, &result->resources, true);
        if (state.smmu) {
            const bool det_ready = !state.dma_touched || nezha_camera_native_smmu_prepare_detach(state.smmu);
            bool detached = det_ready;
            if (det_ready && state.dma_touched && state.capture.dma.context_active) {
                detached = nezha_camera_detach_ife_dma(state.capture_io.smmu,
                    nezha_camera_native_smmu_context(state.smmu), 100,
                    &state.capture.dma, &state.capture.dma_readback) == ArmSmmu4KSuccess;
            }
            (void)nezha_camera_native_smmu_release(&state.smmu, detached);
        }
        if (state.memory) (void)nezha_camera_native_memory_release(&state.memory, true);
        if (state.rt0_qos.prepared || state.rt0_qos.touched) {
            (void)nezha_camera_cpas_rt0_qos_restore(&state.reg[CamnocRt],
                &result->resources.cpas, true, &state.rt0_qos);
        }
        (void)restore_vfe_bus(state);
        if (sem_active) (void)nezha_sem1218s_park_and_shutdown(&sem_bus, &sem_state);
        if (gpio_i2c.acquired) (void)nezha_camera_i2c_gpio_release(&gpio_i2c);
        /* Gate off MCLK CBCR and hold sensor reset LOW before releasing rails. */
        if (aux_step >= 7u) {
            const uint32_t br_off = mclk_io.read(mclk_io.context, 0x18u);
            if (br_off != UINT32_MAX && (br_off & 1u)) {
                mclk_io.write(mclk_io.context, 0x18u, br_off & ~1u);
            }
            const uint32_t cmd_off = mclk_io.read(mclk_io.context, 0x0u);
            if (cmd_off != UINT32_MAX && (cmd_off & 2u)) {
                mclk_io.write(mclk_io.context, 0x0u, cmd_off & ~2u);
            }
            const uint32_t rst_off = desc->reset_gpio * NezhaCameraGpioStride;
            const uint32_t ro = gpio_io.read(gpio_io.context, rst_off + 4u);
            if (ro != UINT32_MAX) gpio_io.write(gpio_io.context, rst_off + 4u, ro & ~2u);
            if (desc->power_gpio) {
                const uint32_t pwr_off = desc->power_gpio * NezhaCameraGpioStride;
                const uint32_t po = gpio_io.read(gpio_io.context, pwr_off + 4u);
                if (po != UINT32_MAX) gpio_io.write(gpio_io.context, pwr_off + 4u, po & ~2u);
            }
        }
        for (unsigned r = rails_held; r != 0; --r) {
            (void)nezha_camera_rpmh_release_named(state.rpmh, &aux_rails[r - 1u]);
        }
        if (result->resources.phy.reset_owned) {
            (void)nezha_camera_csiphy24_stop(&state.phy, &sp.phy, &result->resources.phy);
            result->resources.phy.reset_owned = false;
        }
        if (aux_phy_clk.ready || aux_phy_clk.csiphy_owned || aux_phy_clk.phytimer_owned || aux_phy_clk.root_owned) {
            (void)nezha_camera_camcc_release_aux_csiphy(&state.reg[Camcc], &aux_phy_clk);
        }
        if (result->resources.top.top_ready) {
            (void)nezha_camera_camcc_release_cci0(&state.reg[Camcc], &result->resources.top);
        }
        (void)nezha_camera_capture_resources_stop(&state.resources_io, &state.clear, nullptr,
            &result->resources, true, true);
        for (unsigned pe = phy_extra_held; pe != 0u; --pe) {
            (void)nezha_camera_rpmh_release_named(state.rpmh, &aux_phy_extra[pe - 1u]);
        }
        for (unsigned pr = 2u; pr != 0u; --pr) {
            (void)nezha_camera_rpmh_release_phy(state.rpmh, (enum NezhaCameraPhyRail)(pr - 1u));
        }
        if (aux_mx_arc) {
            (void)nezha_camera_rpmh_release_arc(state.rpmh, NezhaCameraArcMx);
        }
        if (state.irq) (void)nezha_camera_native_irq_retire(&state.irq);
        (void)nezha_camera_native_rpmh_close(&state.rpmh);
        result->frames.frames = state.capture.completed_frames;
        result->work = state.work;
        result->cleaned = true;
        result->passed = aux_ok || state.cancelled;
        __atomic_store_n(&state.running, false, __ATOMIC_RELEASE);
        state.capture = {};
        state.dma_touched = false;
        state.cci_touched = false;
        state.control_request = nullptr;
        __atomic_store_n(&state.used, false, __ATOMIC_RELEASE);
        return result->passed;
    }

    if (!pattern && (request->cci_queue_words != NezhaCameraCciCanoeQueue0Words ||
        !nezha_camera_profile_open(request->profile, request->profile_bytes, &state.profile) || !state.profile.vendor)) return false;
    const auto *profile = pattern ? nullptr : &state.profile.phy;
    const uint32_t width = pattern ? 640 : state.profile.width;
    const uint32_t height = pattern ? 480 : state.profile.height;
    const size_t sample_bytes = size_t(width) * height * 5 / 4;
    if (request->raw_sample && request->raw_sample_capacity < sample_bytes) return false;
    __atomic_store_n(&state.used, true, __ATOMIC_RELEASE);
    state.stopped = 0;
    state.cancelled = false;
    state.af_ready = false;
    state.af_min_dac = state.af_max_dac = state.af_infinity_dac = state.af_macro_dac = 0;
    state.af_current_dac = state.af_park_dac = 0;
    state.completed_time = 0;
    state.replacement_time = 0;
    state.replacement_pending = false;
    state.delivery_frame = nullptr;
    state.delivery_active = false;
    state.copy_service_status = NezhaFramesOk;
    state.work = {};
    state.rt0_qos = {};
    if (!checkpoint(*request, *result, NezhaNativeSharedOwners, physical[Camcc], physical[Csid], physical[Vfe])) {
        if (state.cancelled) {
            __atomic_store_n(&state.used, false, __ATOMIC_RELEASE);
            result->passed = result->cleaned = true;
            result->cleanup_step = NezhaNativeCleanupDone;
        }
        return result->passed;
    }
    result->step = NezhaNativeRegisterMap;
    for (unsigned i = 0; i < sizeof(physical) / sizeof(physical[0]); ++i) {
        if ((pattern && (i == Phy || i == Cci)) || (!pattern && i == Tpg)) continue;
        if (!state.window[i].address) {
            state.window[i] = {ml_io_map(physical[i], sizes[i]), sizes[i]};
            if (!state.window[i].address) {
                result->status = physical[i];
                return false;
            }
            // Unaligned DT apertures retain a view of a permanent map.
            if (i == Crmc) { state.window[i].address += 0x600; state.window[i].bytes -= 0x600; }
            if (i == CrmCommon) { state.window[i].address += 0xc00; state.window[i].bytes -= 0xc00; }
        }
        state.reg[i] = {&state.window[i], read, write, wait};
    }
    state.reg[Cci].wait_ms=wait_controls;
    if (!pattern) {
        if (!state.gpio_window.address) {
            const vm_offset_t address = ml_io_map(NezhaCameraGpioPhysical, NezhaCameraGpioBytes);
            if (address) state.gpio_window = {address - NezhaCameraGpioOffset,
                NezhaCameraGpioBytes + NezhaCameraGpioOffset};
        }
        if (!state.mclk_window.address) state.mclk_window = {ml_io_map(0x1764000, 0x1000), 0x1000};
        if (!state.gpio_window.address || !state.mclk_window.address) {
            result->status = !state.gpio_window.address ? NezhaCameraGpioPhysical : 0x1764000;
            return false;
        }
    }
    const NezhaCameraRegisterIo gpio{&state.gpio_window, read, write, wait}, mclk{&state.mclk_window, read, write, wait};
    result->step = NezhaNativeGccOwner;
    if (!nezha_camera_native_gcc(&state.gcc)) return false;
    result->step = NezhaNativeRpmhOwner;
    display_state("before-boot-proxy");
    if (!nezha_camera_native_rpmh_open(&state.rpmh, request->command_database, request->database_bytes)) {
        if (state.rpmh && nezha_camera_native_rpmh_close(&state.rpmh)) {
            state.used = false;
            result->cleaned = true;
            result->cleanup_step = NezhaNativeCleanupDone;
        }
        return false;
    }
    display_state("after-boot-proxy");
    state.rpmh->before_transaction = request->rpmh_checkpoint;
    state.rpmh->vote_acknowledged = request->rpmh_vote_acknowledged;
    state.rpmh->isolated_sensor_votes = !pattern && request->isolated_sensor_votes;
    const NezhaCameraMainRailIo rails{state.rpmh, nezha_camera_rpmh_acquire, nezha_camera_rpmh_release};
    state.phy = {state.reg[Phy], wait_us};
    state.resources_io = {&state.gcc, &state.reg[Camcc], &state.reg[Crm], &state.reg[Crmc],
        &state.reg[CrmCommon], &state.reg[IfeRsc], &state.reg[Cpas], &state.phy, state.rpmh};
    state.camss = {&state, write_csid, write_vfe};
    state.capture_io = {};
    state.capture_io.cci = pattern ? nullptr : &state.reg[Cci];
    state.capture_io.tpg = pattern ? &state.reg[Tpg] : nullptr;
    state.capture_io.camss = &state.camss;
    state.capture_io.cci_queue_words = request->cci_queue_words;
    bool okay = false;
    size_t writes = 0;
    do {
        // Qualcomm CAMSS v24 Nord HF MNOC reference for 4096x3072
        // at 30 fps. CAMNOC's separate clock floor is applied by CRM.
        constexpr uint32_t average = 471860000, peak = 925857000;
        result->step = NezhaNativeIfeBandwidth;
        if (!nezha_camera_ife_bandwidth_checked(request->command_database, request->database_bytes,
            average, peak, average, peak, &state.bandwidth, &result->bandwidth_failure) ||
            !nezha_camera_ife_bandwidth_checked(request->command_database, request->database_bytes,
                0, 0, 0, 0, &state.clear, &result->bandwidth_failure)) {
            result->status = result->bandwidth_failure.issue;
            break;
        }
        if (!checkpoint(*request, *result, NezhaNativeResources, physical[Crm], physical[IfeRsc], physical[Cpas]) ||
            !nezha_camera_capture_resources_start(&state.resources_io, &state.bandwidth, profile, &result->resources)) break;
        const auto qos_status = nezha_camera_cpas_rt0_qos_start(&state.reg[CamnocRt],
            &result->resources.cpas, &state.rt0_qos);
        if (qos_status != NezhaCameraCpasOk) {
            result->status = qos_status;
            break;
        }
        result->rt0_qos = state.rt0_qos;
        if (!pattern) {
            if (!checkpoint(*request, *result, NezhaNativePins, NezhaCameraGpioPhysical, 0x1764000, 0) ||
                !nezha_camera_main_hold_reset(&gpio, &state.pins) ||
                !nezha_camera_main_start_pins(&gpio, &mclk, &rails, &state.pins)) break;
            if (!checkpoint(*request, *result, NezhaNativeCci, physical[Cci], 37500000, 1) ||
                !prepare_cci(state, *result)) break;
            if (!checkpoint(*request, *result, NezhaNativeRevision, 0x51, 0x10, 0x900e)) break;
            auto &cci = state.reg[Cci];
            auto &identity = state.capture.identity;
            auto &revision = result->revision;
            result->status = nezha_camera_ovx10500u_read_identity(&cci, &identity);
            state.capture.sensor_transfer = identity.transfer;
            const unsigned chip = (unsigned)identity.bytes[0] << 8 | identity.bytes[1];
            if (result->status != NezhaCciOk || chip != NezhaCameraOvx10500uId) break;
            result->status = nezha_camera_ovx10500u_read_revision(&cci, &revision);
            state.capture.sensor_transfer = revision.transfer;
            state.capture.stream_may_be_on = revision.stream_may_be_on;
            if (result->status != NezhaCciOk) break;
            if (!nezha_camera_profile_revision_writes(&state.profile, revision.vendor, revision.version,
                state.writes, sizeof(state.writes) / sizeof(state.writes[0]), &writes)) {
                result->status = NezhaCciInvalid;
                break;
            }
            if (!checkpoint(*request, *result, NezhaNativeRevision, revision.vendor,
                revision.version, (unsigned)writes)) break;
            if (request->AF_readonly_probe) {
                result->AF_readonly_attempted=true;
                result->AF_eeprom_status=nezha_camera_eeprom_read_af(&cci,&result->AF_eeprom);
                printf("NEZHA CAMERA: AF readonly EEPROM status=%u bytes=%u checksum=%u infinity=%u macro=%u\n",
                    (unsigned)result->AF_eeprom_status,result->AF_eeprom.bytes_read,
                    (unsigned)result->AF_eeprom.AF_checksum_valid,result->AF_eeprom.infinity_dac,
                    result->AF_eeprom.macro_dac);
                if (result->AF_eeprom_status!=NezhaCciOk) {
                    state.capture.sensor_transfer=result->AF_eeprom.transfer;
                    state.capture.sensor_status=result->AF_eeprom_status;
                    result->status=result->AF_eeprom_status;
                    break;
                }
                result->AF_position_status=nezha_camera_ak7316_read_position(&cci,&result->AF_position);
                printf("NEZHA CAMERA: AF readonly position status=%u DAC=%u raw=%#x read=%u\n",
                    (unsigned)result->AF_position_status,result->AF_position.position_dac,
                    result->AF_position.register_value,(unsigned)result->AF_position.position_read);
                if (result->AF_position_status!=NezhaCciOk) {
                    state.capture.sensor_transfer=result->AF_position.transfer;
                    state.capture.sensor_status=result->AF_position_status;
                    result->status=result->AF_position_status;
                    break;
                }
            } else if (request->AF_enable) {
                NezhaCameraEepromAfRead af_eeprom{};
                const auto eeprom_st = nezha_camera_eeprom_read_af(&cci, &af_eeprom);
                result->AF_eeprom_status = eeprom_st;
                result->AF_eeprom = af_eeprom;
                uint16_t inf_dac = 0, mac_dac = 0, af_min = 0, af_max = 0;
                bool have_bounds = false;
                if (eeprom_st == NezhaCciOk && af_eeprom.AF_checksum_valid) {
                    inf_dac = af_eeprom.infinity_dac;
                    mac_dac = af_eeprom.macro_dac;
                    const int diff = (int)mac_dac - (int)inf_dac;
                    const unsigned dist = (unsigned)(diff < 0 ? -diff : diff);
                    const int margin = (int)(dist / 10u);
                    int first = (int)inf_dac + (inf_dac ? -margin : margin);
                    int last = (int)mac_dac + (mac_dac ? margin : -margin);
                    if (first < 0) first = 0;
                    if (first > NezhaCameraAk7316MaxDac) first = NezhaCameraAk7316MaxDac;
                    if (last < 0) last = 0;
                    if (last > NezhaCameraAk7316MaxDac) last = NezhaCameraAk7316MaxDac;
                    if (first != last) {
                        af_min = (uint16_t)(first < last ? first : last);
                        af_max = (uint16_t)(first < last ? last : first);
                        have_bounds = true;
                    }
                }
                if (!have_bounds) {
                    printf("NEZHA CAMERA: AF EEPROM unavailable status=%u bytes=%u checksum=%u (non-fatal)\n",
                        (unsigned)eeprom_st, af_eeprom.bytes_read, (unsigned)af_eeprom.AF_checksum_valid);
                } else {
                    NezhaCameraAk7316Result af_init{};
                    const auto init_st = nezha_camera_ak7316_initialize(&cci, &af_init);
                    result->AF_position_status = init_st;
                    result->AF_position = af_init;
                    if (init_st == NezhaCciOk && af_init.position_read) {
                        int init_target = (int)inf_dac + ((int)mac_dac - (int)inf_dac) / 5;
                        if (init_target < (int)af_min) init_target = (int)af_min;
                        if (init_target > (int)af_max) init_target = (int)af_max;
                        uint16_t cur = af_init.position_dac;
                        bool move_ok = true;
                        for (unsigned step = 0; step < 12u && cur != (uint16_t)init_target; ++step) {
                            const int delta = init_target - (int)cur;
                            uint16_t step_to = (uint16_t)init_target;
                            if (delta > 400) step_to = (uint16_t)(cur + 400u);
                            else if (delta < -400) step_to = (uint16_t)(cur - 400u);
                            NezhaCameraAk7316Result mv{};
                            if (nezha_camera_ak7316_set_position(&cci, step_to, &mv) != NezhaCciOk) {
                                move_ok = false;
                                break;
                            }
                            cur = mv.position_dac;
                            if (cur != (uint16_t)init_target) wait(nullptr, 2);
                        }
                        state.af_ready = move_ok;
                        state.af_infinity_dac = inf_dac;
                        state.af_macro_dac = mac_dac;
                        state.af_min_dac = af_min;
                        state.af_max_dac = af_max;
                        state.af_current_dac = cur;
                        state.af_park_dac = inf_dac;
                        printf("NEZHA CAMERA: AF AK7316 ready=%u infinity=%u macro=%u range=%u..%u init=%u\n",
                            (unsigned)state.af_ready, inf_dac, mac_dac, af_min, af_max, cur);
                        if (state.af_ready && request->controls && request->controls->focus_state) {
                            request->controls->focus_state(request->controls->context,
                                true, af_min, af_max, cur, 0);
                        }
                    } else {
                        printf("NEZHA CAMERA: AF AK7316 init failed status=%u ctrl=%#x raw=%#x (non-fatal)\n",
                            (unsigned)init_st, af_init.control, af_init.register_value);
                    }
                }
            }
        }
        uint32_t reset;
        if (!checkpoint(*request, *result, NezhaNativeCsid, physical[Csid], physical[Vfe], 0) ||
            !nezha_camera1080_prepare_csid(&state.reg[Csid], &reset)) break;
        if (!checkpoint(*request, *result, NezhaNativeIrq, reset, 0, 0) ||
            !nezha_camera_native_irq_open(&state.irq, &state.reg[Csid], &state.reg[Vfe], &result->irq_setup)) {
            result->status = result->irq_setup.status;
            break;
        }
        unsigned physical_bits;
        if (!checkpoint(*request, *result, NezhaNativeSmmu, request->slot, request->bank, request->asid)) break;
        result->status = nezha_camera_native_smmu_prepare(&state.smmu, request->slot, request->bank,
            request->asid, &physical_bits);
        if (result->status != ArmSmmu4KSuccess) break;
        if (!checkpoint(*request, *result, NezhaNativeMemory, physical_bits, width, height)) break;
        const bool prepared = nezha_camera_native_memory_prepare(&state.memory, physical_bits, width, height);
        const bool held = prepared && nezha_camera_native_memory_hold(state.memory);
        nezha_camera_native_memory_failure(&result->memory_failure);
        if (!held) {
            result->status = result->memory_failure.status;
            break;
        }
        printf("NEZHA CAMERA: native memory ready reused=%u raw-write-combined=%u\n",
            (unsigned)result->memory_failure.reused, (unsigned)result->memory_failure.raw_write_combined);
        result->status = nezha_camera_native_smmu_bind(state.smmu, state.memory);
        if (result->status != ArmSmmu4KSuccess) break;
        state.capture_io.smmu = nezha_camera_native_smmu_io(state.smmu);
        state.capture_io.dma_owner = state.smmu;
        state.capture_io.dma_enter = nezha_camera_native_smmu_capture_enter;
        state.capture_io.dma_leave = nezha_camera_native_smmu_capture_leave;
        if (!checkpoint(*request, *result, NezhaNativeStream, pattern ? physical[Tpg] : physical[Phy], width, height)) break;
        if (!acquire_vfe_bus(state)) {
            result->status = VfeBusCgc;
            break;
        }
        state.dma_touched = true;
        const NezhaCamera1080Input input = pattern ? NezhaCamera1080Input{NezhaCamera1080Tpg, 2, 0, {}, false, false} :
            NezhaCamera1080Input{NezhaCamera1080Cphy, 0, 3, {0, 1, 2, 0}, state.profile.epd_mode, false};
        const NezhaCameraMainMode mode{NezhaCameraOvx10500uId, width, height,
            state.writes, writes, input};
        NezhaCameraStandbyControls initial{};
        state.capture_io.standby_controls = request->controls ? &initial : nullptr;
        const bool started = nezha_camera_main_capture_start(&state.capture_io, &mode,
            nezha_camera_native_memory_plan(state.memory), nezha_camera_native_smmu_context(state.smmu),
            request->slot, request->bank, 100, &state.capture);
        state.capture_io.standby_controls = nullptr;
        if (initial.attempted) {
            result->control_readback = initial.sample;
            result->control_readback_status = initial.status;
            result->control_readback_before_stream = true;
            printf("NEZHA CAMERA: native initial controls before-stream=1 status=%u bytes=%u actual=%u/%u/%u/%u\n",
                (unsigned)initial.status, initial.sample.bytes_read, initial.sample.exposure_lines,
                initial.sample.frame_lines, initial.sample.analog_gain_q8, initial.sample.digital_gain_q10);
            if (initial.status != NezhaCciOk) result->status = NezhaFramesIo;
        }
        if (!started) break;
        if (!pattern) {
            uint8_t running = 0;
            NezhaCameraCciObservation observed{};
            result->stream_start_readback_status = nezha_camera_cci_read_byte(&state.reg[Cci], 1, 0x10,
                0x0100, &running, &observed);
            result->stream_start_readback = running;
            if (observed.needs_recovery) state.capture.sensor_transfer = observed;
            if (result->stream_start_readback_status != NezhaCciOk) {
                result->status = result->stream_start_readback_status;
                break;
            }
        }
        // Streaming has already begun. Avoid a filesystem sync before
        // consuming the two-frame queue.
        result->step = NezhaNativeFrames;
        const NezhaCameraFrameMemoryIo memory{&state, frame_acquire, frame_return, frame_fault, frame_next};
        if (request->consumer) {
            const NezhaCameraFrameConsumer client{const_cast<NezhaCameraNativeCaptureRequest *>(request),
                client_continuing, client_deliver};
            __atomic_store_n(&state.running, true, __ATOMIC_RELEASE);
            result->status = NezhaFramesOk;
            uint32_t read_controls_after=0;
            bool control_waiting=false;
            unsigned af_consecutive_errors=0;
            unsigned control_readback_retries=0;
            unsigned control_cci_errors=0;
            unsigned ae_drift_logs=0;
            state.control_request=request;
            state.control_frames=0;
            state.control_frame_status=NezhaFramesOk;
            NezhaCameraRegisterIo frame_wait = state.reg[Csid];
            frame_wait.wait_ms = wait_frames;
            while (client_continuing(client.context)) {
                result->status = nezha_camera_frame_consume(&state.capture_io, &state.capture,
                    &frame_wait, &memory, &client, 1000);
                if (result->status != NezhaFramesOk) {
                    if (state.copy_service_status != NezhaFramesOk) result->status = state.copy_service_status;
                    break;
                }
                if (request->controls && client_continuing(client.context)) {
                    if (state.af_ready && request->controls->take_focus) {
                        uint16_t focus_target = 0;
                        if (request->controls->take_focus(request->controls->context, &focus_target)) {
                            if (focus_target < state.af_min_dac) focus_target = state.af_min_dac;
                            if (focus_target > state.af_max_dac) focus_target = state.af_max_dac;
                            NezhaCameraAk7316Result mv{};
                            const auto fstatus = nezha_camera_ak7316_set_position(
                                &state.reg[Cci], focus_target, &mv);
                            if (fstatus == NezhaCciOk && mv.position_read) {
                                af_consecutive_errors = 0;
                                state.af_current_dac = mv.position_dac;
                                if (request->controls->focus_state) {
                                    request->controls->focus_state(request->controls->context,
                                        true, state.af_min_dac, state.af_max_dac,
                                        mv.position_dac, state.capture.completed_frames);
                                }
                            } else {
                                ++af_consecutive_errors;
                                if (mv.transfer.needs_recovery) {
                                    NezhaCameraCciObservation af_rec{};
                                    (void)nezha_camera_cci_recover_master(&state.reg[Cci], 1, 37500000, &af_rec);
                                }
                                printf("NEZHA CAMERA: AF move failed target=%u status=%u err=%u/3\n",
                                    focus_target, (unsigned)fstatus, af_consecutive_errors);
                                if (af_consecutive_errors >= 3) {
                                    printf("NEZHA CAMERA: AF disabled after %u consecutive CCI errors\n",
                                        af_consecutive_errors);
                                    state.af_ready = false;
                                    if (request->controls->focus_state) {
                                        request->controls->focus_state(request->controls->context,
                                            false, 0, 0, 0, 0);
                                    }
                                }
                            }
                        }
                    }
                    /* Initial settings were actually read after loading
                     * the mode, while DMA and the sensor were stopped.
                     * Qualify that unchanged snapshot only after a real
                     * frame; keep the adapter's two additional boundaries.
                     * A new group still gets two completed-frame boundaries
                     * before its real register read, as before. */
                    if (!result->control_readback_verified ||
                        (control_waiting && state.capture.completed_frames>=read_controls_after)) {
                        if (result->control_readback_verified || !result->control_readback_before_stream) {
                            const uint64_t before = mach_absolute_time();
                            result->control_readback_status=nezha_camera_ovx10500u_read_controls(
                                &state.reg[Cci],&result->control_readback);
                            const uint64_t after = mach_absolute_time();
                            if (after >= before && after - before > state.work.control_read_max)
                                state.work.control_read_max = after - before;
                        }
                        result->control_readback_after=state.capture.completed_frames;
                        if (result->control_readback_status!=NezhaCciOk) {
                            if (result->control_readback.transfer.needs_recovery) {
                                NezhaCameraCciObservation ae_rec{};
                                (void)nezha_camera_cci_recover_master(&state.reg[Cci], 1, 37500000, &ae_rec);
                            }
                            if (++control_cci_errors < 3 && result->control_readback_verified) {
                                printf("NEZHA CAMERA: AE readback transient CCI status=%u err=%u/3 (retrying)\n",
                                    (unsigned)result->control_readback_status, control_cci_errors);
                                read_controls_after=state.capture.completed_frames+1;
                                continue;
                            }
                            state.capture.sensor_transfer=result->control_readback.transfer;
                            state.capture.sensor_status=result->control_readback_status;
                            result->status=NezhaFramesIo;
                            break;
                        }
                        control_cci_errors=0;
                        if (state.control_frame_status!=NezhaFramesOk) {
                            result->status=state.control_frame_status;
                            break;
                        }
                        result->control_readback_verified=true;
                        if (control_waiting && (result->control_readback.exposure_lines!=result->control_result.plan.exposure_lines ||
                            result->control_readback.frame_lines!=result->control_result.plan.frame_lines ||
                            result->control_readback.analog_gain_q8!=result->control_result.plan.analog_gain_q8 ||
                            result->control_readback.digital_gain_q10!=result->control_result.plan.digital_gain_q10)) {
                            if (control_readback_retries < 3) {
                                ++control_readback_retries;
                                read_controls_after=state.capture.completed_frames+1;
                                continue;
                            }
                            if (++ae_drift_logs <= 8) {
                                printf("NEZHA CAMERA: AE readback drift exp=%u/%u fl=%u/%u ag=%u/%u (continuing)\n",
                                    result->control_readback.exposure_lines, result->control_result.plan.exposure_lines,
                                    result->control_readback.frame_lines, result->control_result.plan.frame_lines,
                                    (unsigned)result->control_readback.analog_gain_q8,
                                    (unsigned)result->control_result.plan.analog_gain_q8);
                            }
                        }
                        control_readback_retries=0;
                        request->controls->readback(request->controls->context,
                            &result->control_readback,result->control_readback_after);
                        control_waiting=false;
                    }
                    if (control_waiting) continue;
                    NezhaCameraOvxControls controls{};
                    if (request->controls->take(request->controls->context, &controls)) {
                        result->control_attempted = true;
                        result->control_completed_before = state.capture.completed_frames;
                        const uint64_t before = mach_absolute_time();
                        result->control_status = nezha_camera_ovx10500u_apply_controls(
                            &state.reg[Cci], &controls, &result->control_result);
                        const uint64_t after = mach_absolute_time();
                        if (after >= before && after - before > state.work.control_write_max)
                            state.work.control_write_max = after - before;
                        request->controls->complete(request->controls->context,
                            result->control_status, &result->control_result, result->control_completed_before);
                        if (result->control_status != NezhaCciOk) {
                            if (result->control_result.transfer.needs_recovery) {
                                NezhaCameraCciObservation ae_rec{};
                                (void)nezha_camera_cci_recover_master(&state.reg[Cci], 1, 37500000, &ae_rec);
                            }
                            if (!result->control_result.group_may_be_held && ++control_cci_errors < 3) {
                                printf("NEZHA CAMERA: AE apply transient CCI status=%u err=%u/3 (continuing)\n",
                                    (unsigned)result->control_status, control_cci_errors);
                                continue;
                            }
                            state.capture.sensor_transfer = result->control_result.transfer;
                            state.capture.sensor_status = result->control_status;
                            result->status = NezhaFramesIo;
                            break;
                        }
                        control_cci_errors=0;
                        if (state.control_frame_status!=NezhaFramesOk) {
                            result->status=state.control_frame_status;
                            break;
                        }
                        read_controls_after=state.capture.completed_frames+2;
                        control_readback_retries=0;
                        control_waiting=true;
                    }
                }
            }
            state.control_request=nullptr;
            result->control_serviced_frames=state.control_frames;
            result->frames.frames = state.capture.completed_frames;
        } else {
            result->status = nezha_camera_frame_probe(&state.capture_io, &state.capture, &state.reg[Csid],
                &state.reg[Vfe], &memory, 20, 3000, &result->frames);
        }
        okay = result->status == NezhaFramesOk;
    } while (false);
    if (!okay && state.capture.stream_may_be_on && state.capture.rdi_started) {
        /* Use the existing console result after cleanup, retaining this
         * pre-stop observation. No IRQ acknowledgement or poll fallback. */
        static constexpr uint32_t offsets[] = {
            0x880, 0x884, 0x180, 0x1b0, 0x224, 0x1a0,
            0x8c0, 0x8c4, 0x8c8, 0x5480, 0x5488, 0x5494,
        };
        for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i)
            result->capture_registers[i] = read(&state.window[Csid], offsets[i]);
        result->capture_registers[12] = read(&state.window[Vfe], 0x2c00);
        result->capture_registers[13] = read(&state.window[Vfe], VfeBusCgc);
        if (!pattern && !state.capture.sensor_transfer.needs_recovery) {
            uint8_t running = 0;
            NezhaCameraCciObservation observed{};
            result->stream_readback_status = nezha_camera_cci_read_byte(&state.reg[Cci], 1, 0x10,
                0x0100, &running, &observed);
            result->stream_readback = running;
            if (observed.needs_recovery) state.capture.sensor_transfer = observed;
        }
    }
    result->identity = state.capture.identity;
    result->capture_stage = state.capture.stage;
    result->sensor_status = state.capture.sensor_status;
    result->dma_status = state.capture.dma_status;
    result->applied_writes = state.capture.applied_writes;
    result->rpmh_address = state.rpmh->last_address;
    result->rpmh_ack = state.rpmh->last_command_status;
    result->rpmh_reply = state.rpmh->last_reply;
    if (state.capture.stage >= NezhaCaptureIdentity && !pattern) result->cci = state.capture.sensor_transfer;
    result->cleaned = cleanup(state, *result, gpio, mclk, rails, profile, okay ? request->raw_sample : nullptr);
    result->rt0_qos = state.rt0_qos;
    result->work = state.work;
    if (!result->cleaned && result->cleanup_step == NezhaNativeReleaseMemory)
        nezha_camera_native_memory_failure(&result->memory_failure);
    result->passed = (okay || state.cancelled) && result->cleaned && !result->irq_fault && !result->frames.fault &&
        (!request->raw_sample || result->raw_sample_bytes == sample_bytes);
    __atomic_store_n(&state.running, false, __ATOMIC_RELEASE);
    if (request->consumer && result->cleaned && !result->frames.fault &&
        (!state.irq || nezha_camera_native_irq_retire(&state.irq))) {
        state.capture = {};
        state.pins = {};
        state.irq = nullptr;
        state.dma_touched = false;
        state.cci_touched = false;
        state.control_request = nullptr;
        __atomic_store_n(&state.used, false, __ATOMIC_RELEASE);
    }
    return result->passed;
}

void nezha_camera_native_capture_request_stop(void)
{
    /* The normal worker performs all sensor/IRQ/DMA teardown; callers
     * only close its gate. A callback can request this without waiting
     * for the worker that is currently delivering its frame. */
    __atomic_store_n(&state.stopped, 1u, __ATOMIC_RELEASE);
    nezha_camera_native_irq_wake();
}

bool nezha_camera_native_capture_service_copy(const uint8_t *completed_frame)
{
    if (!state.delivery_active || !completed_frame || state.delivery_frame != completed_frame ||
        state.copy_service_status != NezhaFramesOk || !state.control_request ||
        __atomic_load_n(&state.stopped, __ATOMIC_ACQUIRE)) return false;
    /* Reuse exactly the original worker's completed-frame/cache/return
     * logic. This cannot recursively call the image consumer or CCI. */
    const uint64_t outer_time = state.completed_time;
    const NezhaCameraFrameMemoryIo memory{&state, frame_acquire, frame_return, frame_fault, frame_next};
    const NezhaCameraFrameConsumer consumer{const_cast<NezhaCameraNativeCaptureRequest *>(state.control_request),
        client_continuing, nullptr};
    unsigned recycled = 0;
    const uint64_t before = mach_absolute_time();
    state.copy_service_status = nezha_camera_frame_recycle_during_copy(&state.capture_io, &state.capture,
        &memory, &consumer, state.delivery_index, &recycled);
    const uint64_t after = mach_absolute_time();
    state.completed_time = outer_time;
    ++state.work.copy_service_calls;
    state.work.copy_recycled_frames += recycled;
    if (after >= before && after - before > state.work.copy_service_max)
        state.work.copy_service_max = after - before;
    return state.copy_service_status == NezhaFramesOk && client_continuing(consumer.context);
}

bool nezha_camera_native_capture_running(void)
{
    return __atomic_load_n(&state.running, __ATOMIC_ACQUIRE);
}

bool nezha_camera_native_capture_can_reopen(void)
{
    return !__atomic_load_n(&state.used, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&state.running, __ATOMIC_ACQUIRE);
}
