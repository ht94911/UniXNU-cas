/* SPDX-License-Identifier: MIT */
#include "NezhaCameraNativeCapture.h"
#include "../cpu/NezhaCpu27Policy.h"
#include "NezhaCameraAuxProfile.h"
#include "NezhaCameraSecondary.h"
#include "NezhaCameraHpe.h"
#include "NezhaCameraDphyExposure.h"
#include "NezhaCameraSem1218.h"
#include "NezhaCameraCanoePins.h"
#include "NezhaCameraNativeGcc.h"
#include "NezhaCameraNativeIrq.h"
#include "NezhaCameraNativeMemory.h"
#include "NezhaCameraNativeRpmh.h"
#include "NezhaCameraNativeSmmu.h"
#include "NezhaCameraRearControls.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include <string.h>
#include <sys/systm.h>

extern "C" volatile uint32_t nezha_cpu_bat_stage;
extern "C" volatile int32_t nezha_power_battery_centi_c;
extern "C" volatile uint64_t nezha_power_battery_updated_ms;
extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);

namespace {
struct RegisterWindow {
    vm_offset_t address;
    uint32_t bytes;
};

/* Never stack-allocate two capture states on the kernel worker. */
struct Peer {
    NzRearMemory *memory{};
    NzRearSession session{};
    NzRearControlPorts ports{};
    NzSiblingResources resources{};
    NezhaCameraRegisterIo csid{},vfe{},rsc{};
    NezhaCameraCsiphy24Io phy{};
    NezhaCamera1080Io camss{};
    NezhaCameraMainCaptureIo io{};
    NezhaCameraMainCapture capture{};
    NezhaCameraNativeIrq *irq{};
    NezhaCameraNativeIrqSetup setup{};
    const NzAuxProfile *profile{};
    uint32_t cgc{},timing[5]{},mask{};
    bool cgc_owned{},cci_owned{},bound{},attempted{},stop_required{};
    unsigned physical_switches{};
    uint64_t ready_until{};
};
static RegisterWindow peer_csid,peer_vfe,peer_rsc;

struct Capture {
    Peer peer{};
    RegisterWindow window[12]{};
    RegisterWindow gpio_window{}, mclk_window{}, low_gpio{};
    RegisterWindow phys[5]{}, qup[2]{};
    NzQupVote vote{};
    NzQupLease lease{};
    NzBoardPort port{};
    NzPower power{};
    NzSemAf tele_af{};
    /* Pointers in NzSecondary and NzSensorBus refer back into the same
     * object. Each physical module keeps a fixed address for its lease. */
    NzSecondary secondary{},tele{};
    NzBoardPort tele_port{};
    const NzAuxProfile *parked_tele{};
    uint64_t tele_since{};
    NzWarmup warm{};
    const NzAuxProfile *prepared{};
    uint64_t warm_serial{},warm_start{};
    bool warm_attempted{},carry{};
    /* Only meaningful while the main module owns its physical rails.
     * Never retain an IRQ, DMA slot, AF command, frame or exposure. */
    const uint8_t *parked_profile{};
    NezhaCameraOvxRevision parked_revision{};
    uint64_t parked_since{};
    unsigned master{1};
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

RegisterWindow *gpio_window_for(Capture *s,uint32_t off)
{
    const unsigned pin=off/0x1000;
    if (pin==0 || pin==1 || pin==3 || pin==4 || pin==5 || pin==7) return &s->low_gpio;
    if (pin>=89 && pin<=116) return &s->gpio_window;
    return nullptr;
}
uint32_t secondary_gpio_read(void *ctx,uint32_t off)
{
    auto *w=gpio_window_for(static_cast<Capture *>(ctx),off);
    return w && w->address?read(w,off):UINT32_MAX;
}
void secondary_gpio_write(void *ctx,uint32_t off,uint32_t value)
{
    auto *w=gpio_window_for(static_cast<Capture *>(ctx),off);
    if (w && w->address) write(w,off,value);
}

void wait(void *, unsigned ms) { IOSleep(ms); }
bool warm_slice(Capture &s);
void wait_frames(void *, unsigned ms)
{
    /* Called only after draining already-acknowledged entries on the sole
     * frame worker. A short transaction may replace one idle sleep. */
    if (!warm_slice(state)) nezha_camera_native_irq_wait(state.irq,ms);
}
void wait_us(void *, unsigned us) { IODelay(us); }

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
    if (!request || state.peer.attempted) { IOSleep(milliseconds);return; }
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
        if (nezha_camera_cci_recover_master(&bus, s.master, 37500000, &recovery) != NezhaCciOk || !cci_idle(bus)) return false;
    }
    for (unsigned i = 0; i < 5; ++i) bus.write(bus.context, 0x100u * (1+s.master) + i * 4, s.timing[i]);
    for (unsigned i = 0; i < 5; ++i) if (bus.read(bus.context, 0x100u * (1+s.master) + i * 4) != s.timing[i]) return false;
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
        s.timing[i] = bus.read(bus.context, 0x100u * (1+s.master) + i * 4);
        if (s.timing[i] == UINT32_MAX) return false;
    }
    s.cci_touched = true;
    const uint32_t irqs=s.master?cci_master_irqs:(0x18000ee6u|0x111u|(1u<<24)|(1u<<25));
    bus.write(bus.context, 0xc04, s.cci_mask | irqs);
    if (bus.read(bus.context, 0xc04) != (s.cci_mask | irqs)) return false;
    result.status = nezha_camera_cci_recover_master(&bus, s.master, 37500000, &result.cci);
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

static uint64_t warm_now_ms()
{
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    return ns/1000000;
}
static bool warm_permitted(uint64_t now,bool retained=false,uint64_t since=0)
{
    const uint64_t stamp=__atomic_load_n(&nezha_power_battery_updated_ms,__ATOMIC_ACQUIRE);
    const int32_t cc=__atomic_load_n(&nezha_power_battery_centi_c,__ATOMIC_RELAXED);
    const unsigned stage=__atomic_load_n(&nezha_cpu_bat_stage,__ATOMIC_ACQUIRE);
    if (!stamp || now<stamp || now-stamp>10000 || cc<0 || stage>=NZ27_BAT_STAGES-1) return false;
    const unsigned current=nz27_bat_stage_next(stage,cc,true,0);
    /* No speculative script at stage 2. Keep an already idle sensor
     * briefly for a reversal. Stage 3 always drops secondary ownership. */
    return current<2 || (retained && current==2 && now>=since && now-since<=10000);
}
static bool release_main(Capture &s)
{
    if (!s.parked_profile) return true;
    if (!s.rpmh || !s.pins.reset_held || s.pins.module || (s.cci_touched && s.master==1) || s.af_ready) return false;
    const NezhaCameraRegisterIo gpio{&s.gpio_window,read,write,wait},mclk{&s.mclk_window,read,write,wait};
    const NezhaCameraMainRailIo rails{s.rpmh,nezha_camera_rpmh_acquire,nezha_camera_rpmh_release};
    if (!nezha_camera_main_restore_pins(&gpio,&mclk,&rails,&s.pins)) return false;
    s.parked_profile=nullptr;
    s.parked_revision={};
    return true;
}
static bool release_tele(Capture &s)
{
    if (s.tele_af.awake || s.tele.bus.cci.needs_recovery || s.tele.sensor.streaming) return false;
    if (s.tele.module && (s.tele.module!=nz_module(NzTele) ||
        !nz_secondary_shutdown(&s.tele,true,true))) return false;
    s.parked_tele=nullptr;
    s.tele_since=0;
    return true;
}
static bool release_standby(Capture &s)
{
    if (s.warm.lease && !nz_warm_cancel(&s.warm,s.warm.lease)) return false;
    if (s.secondary.module && (s.secondary.module->lens!=NzUltra ||
        s.secondary.sensor.streaming || s.secondary.bus.geni.timeouts ||
        geni_i2c_busy(&s.secondary.bus.geni) || !nz_secondary_shutdown(&s.secondary,true,true)))
        return false;
    if ((s.lease.owned || s.lease.ready) && !nz_qup_stop(&s.vote,&s.lease,true)) return false;
    if (!s.tele.module && !nz_lens_power_retire(&s.power)) return false;
    s.prepared=nullptr;
    return true;
}
static bool start_standby(Capture &s,const NezhaCameraNativeCaptureRequest &request)
{
    const auto *p=request.standby;
    const auto *m=nz_module(NzUltra);
    if (!m || !p || p->lens!=NzUltra || p->variant || s.secondary.module ||
        !s.rpmh || s.rpmh->unsettled || s.warm_serial==UINT64_MAX) return false;
    if (!s.low_gpio.address) s.low_gpio={ml_io_map(0xf100000,0x8000),0x8000};
    auto &w=s.qup[0];
    if (!w.address) w={ml_io_map(m->base,0x4000),0x4000};
    if (!s.low_gpio.address || !w.address || !nz_native_qup(&s.vote,wait)) return false;
    NezhaCameraRegisterIo bus{&w,read,write,wait};
    /* Do not repurpose an active QUP engine. Only the known idle,
     * FIFO-disabled board path qualifies for overlapped initialization. */
    if (!nz_qup_start(&s.vote,m->base,&s.lease) ||
        bus.read(bus.context,GENI_IF_DISABLE)!=1 ||
        !nz_qup_timing(&s.vote,&s.lease,&bus) || !s.lease.gpio) return false;
    s.port={{&s,secondary_gpio_read,secondary_gpio_write,wait},
        {&s.mclk_window,read,write,wait},bus,s.rpmh,request.command_database,
        request.database_bytes,m->base,0x9523000u+0x2000u*m->input.index,wait_us,true};
    return nz_secondary_warm_begin(&s.secondary,&s.port,&s.power,p->program,p->bytes,
        &s.warm,++s.warm_serial);
}
static void standby_failed(Capture &s,const NezhaCameraNativeCaptureRequest &r)
{
    (void)r.standby_event(NzStandbyFailed);
    if (!release_standby(s)) {
        /* Keep uncertain ownership for the normal teardown. */
        s.control_frame_status=NezhaFramesIo;
        __atomic_store_n(&s.stopped,1u,__ATOMIC_RELEASE);
    }
    printf("NEZHA CAMERA: ultra standby retired frames=%u\n",s.capture.completed_frames);
}
bool warm_slice(Capture &s)
{
    const auto *r=s.control_request;
    if (!r || !r->standby_event || s.capture.completed_frames<4 ||
        __atomic_load_n(&s.stopped,__ATOMIC_ACQUIRE)) return false;
    const uint64_t now=warm_now_ms();
    /* Parked sensors never own this receiver or its AF worker. Revoke
     * only their own pins and votes when thermal headroom disappears. */
    if ((s.parked_tele && !warm_permitted(now,true,s.tele_since) && !release_tele(s)) ||
        (s.parked_profile && !warm_permitted(now,true,s.parked_since) && !release_main(s)) ||
        (r->aux && s.prepared && !warm_permitted(now,true,s.warm_start) && !release_standby(s))) {
        s.control_frame_status=NezhaFramesIo;
        __atomic_store_n(&s.stopped,1u,__ATOMIC_RELEASE);
        return false;
    }
    if (r->aux || !r->standby || (s.warm_attempted && !s.warm.lease && !s.prepared)) return false;
    if (!s.warm_attempted) {
        if (!r->standby_event(NzStandbyWanted)) return false;
        s.warm_attempted=true;
        s.warm_start=now;
        if (!warm_permitted(now) || !start_standby(s,*r)) standby_failed(s,*r);
        return false;
    }
    if (!warm_permitted(now,s.prepared!=nullptr,s.warm_start) ||
        (!s.prepared && now-s.warm_start>12000u) ||
        !r->standby_event(NzStandbyWanted)) {
        standby_failed(s,*r);
        return false;
    }
    if (s.prepared) return false;
    const auto status=nz_warm_step(&s.warm,s.warm_serial,1);
    if (status==NzWarmPending) return true;
    if (status==NzWarmReady && nz_secondary_warm_check(&s.secondary)) {
        s.prepared=r->standby;
        printf("NEZHA CAMERA: ultra standby ready after=%llu ms main-frames=%u\n",
            (unsigned long long)(warm_now_ms()-s.warm_start),s.capture.completed_frames);
        /* A request arriving before initialization completes must not
         * tear down the main receiver immediately before we bind. */
        if (s.peer.memory && r->paired_preview) {
            s.peer.ready_until=warm_now_ms()+250;
            return true;
        }
        if (r->standby_event(NzStandbyReady)) return true;
    }
    standby_failed(s,*r);
    return false;
}

#include "NezhaCameraNativePair.h"

bool cleanup(Capture &s, NezhaCameraNativeCaptureResult &result,
    const NezhaCameraRegisterIo &gpio, const NezhaCameraRegisterIo &mclk,
    const NezhaCameraMainRailIo &rails, const NezhaCameraCsiphy24Profile *profile, uint8_t *raw_sample,bool keep,const NzAuxProfile *park,const uint8_t *main_profile)
{
    result.cleanup_step = NezhaNativeStopSensor;
    if (s.peer.attempted && !peer_quiet(s)) return false;
    if (s.capture.sensor_transfer.needs_recovery) {
        NezhaCameraCciObservation recovery{};
        if (nezha_camera_cci_recover_master(&s.reg[Cci], 1, 37500000, &recovery) != NezhaCciOk) return false;
        s.capture.sensor_transfer.needs_recovery = false;
    }
    const bool paths_started = s.capture.rdi_started;
    if (!nezha_camera_main_capture_request_stop(&s.capture_io, &s.capture)) {
        auto &active=s.capture.secondary==&s.tele.sensor?s.tele:s.secondary;
        if (!nz_secondary_stop_failed_sensor(&active,&s.capture)) return false;
        result.sensor_status=NezhaCciIoError;
        printf("NEZHA CAMERA: stop sensor reset module=%u\n",(unsigned)active.module->lens);
        if (!nezha_camera_main_capture_request_stop(&s.capture_io,&s.capture)) return false;
    }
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
        const bool failed_rx=result.irq_stopped && result.irq_fault==2 &&
            s.capture.secondary && result.irq_failure.rx_irq;
        if (failed_rx && !nz_csid_quiet_failed_receiver(&s.reg[Csid],&s.reg[Vfe])) return false;
        bool reset=nezha_camera1080_reset_stopped_paths(&s.reg[Csid],&result.csid_stop_reset_status);
        if (!reset && failed_rx && result.csid_stop_reset_status==4u) {
            /* One bounded retry for the observed latched RX condition.
             * Never skip a failed acknowledgment or the drain below. */
            if (!nz_csid_quiet_failed_receiver(&s.reg[Csid],&s.reg[Vfe])) return false;
            reset=nezha_camera1080_reset_stopped_paths(&s.reg[Csid],&result.csid_stop_reset_status);
        }
        if (!reset) return false;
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
    auto &pair=s.peer;
    if (pair.memory && !peer_drop(s)) return false;
    const bool managed=s.capture.rear!=nullptr;
    const bool ready = managed || !s.dma_touched || nezha_camera_native_smmu_prepare_detach(s.smmu);
    nezha_camera_native_smmu_fault_info(s.smmu, &result.smmu_fault);
    result.frames.fault |= result.smmu_fault.status;
    auto capture_io = s.capture_io;
    if (!managed) {
        capture_io.dma_enter = nullptr;
        capture_io.dma_leave = nullptr;
    }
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
    if (pair.memory) {
        if (!nz_rear_memory_release(&pair.memory,true)) return false;
        s.memory=nullptr;
    } else if (s.memory && !nezha_camera_native_memory_release(&s.memory, true)) return false;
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
    if (!peer_restore_bus(s) || !restore_vfe_bus(s)) return false;
    result.cleanup_step = NezhaNativeRestorePins;
    if (s.tele_af.awake) {
        if (s.tele.bus.cci.needs_recovery) {
            NezhaCameraCciObservation recovered{};
            if (nezha_camera_cci_recover_master(&s.reg[Cci],0,37500000,&recovered)!=NezhaCciOk) return false;
            s.tele.bus.cci={};
        }
        if (!nz_sem_stop(&s.reg[Cci],&s.tele_af,&s.tele.bus.cci)) return false;
    }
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
    if (s.warm.lease && !nz_warm_cancel(&s.warm,s.warm.lease)) return false;
    /* Past IRQ join, DMA detach, buffer release and PHY retirement.
     * Keep only verified stopped modules. In particular, a clock lease
     * for the alternate sensor must not imply either bus is usable. */
    keep=keep && !result.irq_fault && !result.frames.fault && !s.capture.stream_may_be_on &&
        !s.power.fault && !s.rpmh->unsettled && !s.capture.sensor_transfer.needs_recovery;
    if (keep && park && park->lens==NzUltra && s.lease.ready && s.lease.gpio &&
        nz_secondary_warm_check(&s.secondary)) {
        s.prepared=park;
        s.warm_start=warm_now_ms();
        printf("NEZHA CAMERA: ultra standby parked after stop\n");
    }
    if (keep && park && park->lens==NzTele && s.cci_touched && (!s.master || pair.cci_owned) &&
        !s.tele_af.awake && nz_secondary_tele_idle(&s.tele,park->variant)) {
        s.parked_tele=park;
        s.tele_since=warm_now_ms();
        printf("NEZHA CAMERA: tele standby parked after stop\n");
    }
    if (s.tele.bus.cci.needs_recovery) {
        NezhaCameraCciObservation recovered{};
        if (!s.cci_touched || (s.master && !pair.cci_owned) ||
            nezha_camera_cci_recover_master(&s.reg[Cci],0,37500000,&recovered)!=NezhaCciOk) return false;
        s.tele.bus.cci={};
        s.parked_tele=nullptr;
    }
    if ((!keep || !s.parked_tele) && !release_tele(s)) return false;
    if (s.secondary.module && s.secondary.module->lens==NzFront &&
        (geni_i2c_busy(&s.secondary.bus.geni) || s.secondary.bus.geni.timeouts ||
         !nz_secondary_shutdown(&s.secondary,true,true))) return false;
    if ((!keep || !s.prepared) && !release_standby(s)) return false;
    if (!peer_restore_cci(s) || !restore_cci(s)) return false;
    if (keep && main_profile && s.pins.reset_held && s.pins.running && !s.capture.stream_may_be_on &&
        result.revision.vendor_read && result.revision.version_read && !result.revision.stream_may_be_on &&
        !result.irq_fault && !result.frames.fault && !s.capture.sensor_transfer.needs_recovery) {
        s.parked_profile=main_profile;
        s.parked_revision=result.revision;
        s.parked_since=warm_now_ms();
        printf("NEZHA CAMERA: main standby parked after stop\n");
    }
    if (!keep && !release_main(s)) return false;
    if (s.pins.reset_held && !s.parked_profile &&
        !nezha_camera_main_restore_pins(&gpio,&mclk,&rails,&s.pins)) return false;
    result.cleanup_step = NezhaNativeReleaseResources;
    display_state("before-release");
    if (result.resources.sibling &&
        !nz_sibling_stop(&s.resources_io,&result.resources,&pair.resources,&s.clear,true,true)) return false;
    if (pair.irq && !nezha_camera_native_irq_retire(&pair.irq)) return false;
    if (!nezha_camera_capture_resources_stop(&s.resources_io, &s.clear, profile,
        &result.resources, true, true)) return false;
    display_state("after-release");
    if (keep && (s.prepared || s.parked_profile || s.parked_tele)) s.carry=true;
    else {
        s.prepared=nullptr;
        if (!nezha_camera_native_rpmh_close(&s.rpmh)) return false;
    }
    result.cleanup_step = NezhaNativeCleanupDone;
    return true;
}
}

bool nz_native_retire_standby(void)
{
    if (!state.carry) return true;
    if (state.running || !release_main(state) || !release_tele(state) || !release_standby(state) || !nezha_camera_native_rpmh_close(&state.rpmh)) {
        __atomic_store_n(&state.used,true,__ATOMIC_RELEASE);
        return false;
    }
    state.carry=false;
    return true;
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
    const bool same_rear=request->standby_event && request->consumer && !request->test_pattern &&
        (!request->aux || request->aux==request->standby || request->aux==request->tele_profile) &&
        (!state.prepared || state.prepared==request->standby) &&
        (!state.parked_tele || state.parked_tele==request->tele_profile) &&
        (!state.parked_profile || state.parked_profile==request->profile);
    if (state.carry && !same_rear && !nz_native_retire_standby()) return false;
    const bool resuming_main=state.carry && !request->aux;
    static_assert(__is_trivially_copyable(Peer),"Peer must remain plain storage");
    __builtin_memset(&state.peer,0,sizeof(state.peer));
    state.warm_attempted=false;
    const bool pattern = request->test_pattern;
    const auto *aux=request->aux;
    const auto *module=aux?nz_module(aux->lens):nullptr;
    const bool hpe=aux && aux->lens==NzTele && aux->variant==2;
    const bool dphy=module && (module->lens==NzFront || module->lens==NzUltra);
    if (aux && (pattern || !module || (!dphy && !hpe) || !request->consumer ||
        request->raw_sample || !nz_sensor_profile_valid(aux->lens,aux->program,aux->bytes,aux->variant)))
        return false;
    const bool qup=module && module->bus==NzQup;
    auto &sensor_slot=hpe?state.tele:state.secondary;
    auto &port=hpe?state.tele_port:state.port;
    state.master=module?module->master:1;
    if (!pattern && !aux && (request->cci_queue_words != NezhaCameraCciCanoeQueue0Words ||
        !nezha_camera_profile_open(request->profile, request->profile_bytes, &state.profile) || !state.profile.vendor)) return false;
    const auto *profile = pattern || qup ? nullptr : aux ? &aux->cphy : &state.profile.phy;
    const uint32_t phy_address=module?0x9523000u+0x2000u*module->input.index:physical[Phy];
    const uint32_t width = pattern ? 640 : module ? module->width : state.profile.width;
    const uint32_t height = pattern ? 480 : module ? module->height : state.profile.height;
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
        if (module && i==Phy) {
            auto &selected=state.phys[module->input.index];
            if (!selected.address) selected={ml_io_map(phy_address,0x2000),0x2000};
            if (!selected.address) {result->status=phy_address;return false;}
            state.reg[i]={&selected,read,write,wait};
            continue;
        }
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
    if (qup) {
        if (!state.low_gpio.address) state.low_gpio={ml_io_map(0xf100000,0x8000),0x8000};
        auto &w=state.qup[module->lens==NzFront?1:0];
        if (!w.address) w={ml_io_map(module->base,0x4000),0x4000};
        if (!state.low_gpio.address || !w.address || !nz_native_qup(&state.vote,wait)) return false;
    }
    result->step = NezhaNativeGccOwner;
    if (!nezha_camera_native_gcc(&state.gcc)) return false;
    result->step = NezhaNativeRpmhOwner;
    display_state("before-boot-proxy");
    const bool inherited=state.carry;
    if (inherited && (!state.rpmh || state.rpmh->unsettled ||
        (state.prepared && (!state.lease.gpio || !state.lease.ready)) ||
        (state.parked_tele && (!state.tele.bound || state.tele_af.awake)))) return false;
    state.carry=false;
    if (!inherited && !nezha_camera_native_rpmh_open(&state.rpmh, request->command_database, request->database_bytes)) {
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
    if (module) {
        result->resources.capture.phy_index=module->input.index;
        if (qup) result->resources.dphy=&aux->dphy;
    }
    state.phy = {state.reg[Phy], wait_us};
    const bool pair_candidate=!pattern && !module && request->consumer && request->controls &&
        request->paired_preview && request->paired_preview->snapshot && request->standby &&
        request->standby_event && !request->AF_readonly_probe && warm_permitted(warm_now_ms());
    result->resources.paired=pair_candidate;
    state.resources_io = {&state.gcc, &state.reg[Camcc], &state.reg[Crm], &state.reg[Crmc],
        &state.reg[CrmCommon], &state.reg[IfeRsc], &state.reg[Cpas], &state.phy, state.rpmh};
    state.camss = {&state, write_csid, write_vfe};
    state.capture_io = {};
    state.capture_io.cci = pattern ? nullptr : &state.reg[Cci];
    state.capture_io.tpg = pattern ? &state.reg[Tpg] : nullptr;
    state.capture_io.camss = &state.camss;
    state.capture_io.cci_queue_words = request->cci_queue_words;
    state.capture_io.fast_table = !module && !pattern && request->consumer;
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
        if (qup)
            printf("NEZHA CAMERA: DPHY %u select=%#x before=%#x rx=%u csid=%u\n",
                module->input.index,result->resources.selection.offset,result->resources.selection.original,
                result->resources.rx_rate,result->resources.csid_rate);
        const auto qos_status = nezha_camera_cpas_rt0_qos_start(&state.reg[CamnocRt],
            &result->resources.cpas, &state.rt0_qos);
        if (qos_status != NezhaCameraCpasOk) {
            result->status = qos_status;
            break;
        }
        result->rt0_qos = state.rt0_qos;
        if (resuming_main && state.prepared) {
            if (warm_permitted(warm_now_ms(),true,state.warm_start) &&
                nz_secondary_warm_check(&state.secondary) && request->standby_event(NzStandbyParked)) {
                state.warm_attempted=true;
                printf("NEZHA CAMERA: ultra standby reused on main\n");
            } else if (!release_standby(state)) break;
        }
        if (module) {
            if (!checkpoint(*request,*result,NezhaNativePins,module->reset_pin,module->mclk_pin,module->lens)) break;
            const NezhaCameraRegisterIo bus=qup?
                NezhaCameraRegisterIo{&state.qup[module->lens==NzFront?1:0],read,write,wait}:state.reg[Cci];
            if (!qup && !prepare_cci(state,*result)) break;
            if (hpe && state.parked_tele==aux && warm_permitted(warm_now_ms(),true,state.tele_since) &&
                nz_secondary_tele_idle(&state.tele,aux->variant)) {
                state.parked_tele=nullptr;
                printf("NEZHA CAMERA: tele standby consumed\n");
            } else if (qup && state.prepared==aux &&
                warm_permitted(warm_now_ms(),true,state.warm_start) && nz_secondary_warm_check(&sensor_slot)) {
                state.prepared=nullptr;
                printf("NEZHA CAMERA: ultra standby consumed\n");
            } else {
                if (qup && state.prepared && !release_standby(state)) break;
                if (hpe && state.parked_tele) {
                    /* Never issue a second command on an uncertain CCI
                     * queue. Confirm reset before releasing the old power. */
                    if (state.tele.bus.cci.needs_recovery) {
                        NezhaCameraCciObservation recovered{};
                        if (nezha_camera_cci_recover_master(&state.reg[Cci],0,37500000,&recovered)!=NezhaCciOk) break;
                        state.tele.bus.cci={};
                    }
                    if (!release_tele(state)) break;
                }
                if (qup) {
                    if (!nz_qup_start(&state.vote,module->base,&state.lease)) break;
                    if (!nz_qup_timing(&state.vote,&state.lease,&bus)) {
                        printf("NEZHA CAMERA: secondary timing module=%u proto=%#x clk=%#x scl=%#x if-disable=%#x status=%#x dfs=%#x\n",
                            (unsigned)module->lens,bus.read(bus.context,GENI_FW_REVISION),
                            bus.read(bus.context,GENI_CLK_CFG),bus.read(bus.context,GENI_SCL_COUNTERS),
                            bus.read(bus.context,GENI_IF_DISABLE),bus.read(bus.context,0x40),bus.read(bus.context,0x7c));
                        break;
                    }
                }
                port={{&state,secondary_gpio_read,secondary_gpio_write,wait},mclk,bus,
                    state.rpmh,request->command_database,request->database_bytes,module->base,phy_address,wait_us,qup && state.lease.gpio};
                if (!nz_secondary_prepare(&sensor_slot,&port,&state.power,module->lens,
                    aux->program,aux->bytes,aux->variant)) {
                    printf("NEZHA CAMERA: secondary prepare failed module=%u bus=%u cci=%u geni=%u power=%u resource=%u mv=%u rpmh=%u at=%u done=%u\n",
                        (unsigned)module->lens,(unsigned)module->bus,sensor_slot.cci_phase,
                        sensor_slot.geni_error,(unsigned)state.power.fault,
                        state.power.failed_step,state.power.failed_mv,(unsigned)state.rpmh->status,
                        sensor_slot.failed_at,sensor_slot.done);
                    break;
                }
            }
        } else if (!pattern) {
            if (!checkpoint(*request,*result,NezhaNativePins,NezhaCameraGpioPhysical,0x1764000,0)) break;
            if (state.parked_profile && (!resuming_main || state.parked_profile!=request->profile ||
                !state.pins.running || !request->controls || !state.capture_io.fast_table ||
                !warm_permitted(warm_now_ms(),true,state.parked_since)) && !release_main(state)) break;
            if (!state.parked_profile && (!nezha_camera_main_hold_reset(&gpio,&state.pins) ||
                !nezha_camera_main_start_pins(&gpio,&mclk,&rails,&state.pins))) break;
            const bool resume=state.parked_profile!=nullptr;
            /* The live path now owns these pins, including every error exit. */
            state.parked_profile=nullptr;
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
            if (resume) {
                bool match=false;
                result->status=nz_ovx_check_parked(&cci,&state.capture.sensor_transfer,&match);
                if (result->status!=NezhaCciOk) break;
                if (match) {
                    revision=state.parked_revision;
                    state.capture_io.resume_table=true;
                    printf("NEZHA CAMERA: main standby consumed\n");
                }
                state.parked_revision={};
            }
            if (!state.capture_io.resume_table) {
                result->status = nezha_camera_ovx10500u_read_revision(&cci, &revision);
                state.capture.sensor_transfer = revision.transfer;
                state.capture.stream_may_be_on = revision.stream_may_be_on;
                if (result->status != NezhaCciOk) break;
            }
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
        bool held=false;
        if (pair_candidate) {
            held=nz_rear_memory_prepare(&state.peer.memory,physical_bits,2) &&
                nz_rear_memory_hold(state.peer.memory);
            if (held) state.memory=nz_rear_memory_path(state.peer.memory,0);
        } else {
            held=nezha_camera_native_memory_prepare(&state.memory,physical_bits,width,height) &&
                nezha_camera_native_memory_hold(state.memory);
        }
        nezha_camera_native_memory_failure(&result->memory_failure);
        if (!held) {
            result->status = result->memory_failure.status;
            break;
        }
        printf("NEZHA CAMERA: native memory ready reused=%u raw-write-combined=%u\n",
            (unsigned)result->memory_failure.reused, (unsigned)result->memory_failure.raw_write_combined);
        if (pair_candidate) {
            result->status=nz_rear_smmu_bind(state.smmu,state.peer.memory);
            if (result->status!=ArmSmmu4KSuccess || !nz_rear_smmu_path(state.smmu,0,&state.capture_io)) break;
        } else {
            result->status = nezha_camera_native_smmu_bind(state.smmu, state.memory);
            if (result->status != ArmSmmu4KSuccess) break;
            state.capture_io.smmu = nezha_camera_native_smmu_io(state.smmu);
            state.capture_io.dma_owner = state.smmu;
            state.capture_io.dma_enter = nezha_camera_native_smmu_capture_enter;
            state.capture_io.dma_leave = nezha_camera_native_smmu_capture_leave;
        }
        if (!checkpoint(*request, *result, NezhaNativeStream, pattern ? physical[Tpg] : phy_address, width, height)) break;
        if (!acquire_vfe_bus(state)) {
            result->status = VfeBusCgc;
            break;
        }
        state.dma_touched = true;
        const NezhaCamera1080Input input = pattern ? NezhaCamera1080Input{NezhaCamera1080Tpg, 2, 0, {}, false} :
            NezhaCamera1080Input{NezhaCamera1080Cphy, 0, 3, {0, 1, 2, 0}, state.profile.epd_mode};
        NezhaCameraMainMode mode{NezhaCameraOvx10500uId, width, height,
            state.writes, writes, input};
        if (module && !nz_secondary_mode(&sensor_slot,&mode,&state.capture_io)) break;
        NezhaCameraStandbyControls initial{};
        state.capture_io.standby_controls = request->controls && !module ? &initial : nullptr;
        NezhaCameraOvxControls aux_set{2440,NzHpeFll,512};
        if (dphy) {
            const unsigned fll=nz_dphy_fll(module->lens);
            aux_set={fll/2,fll,512};
            if (!nz_dphy_expose(&sensor_slot.bus.ops,module,&aux_set,true)) {
                result->status=NezhaFramesIo;
                break;
            }
        }
        if (hpe && !nz_hpe_set(&sensor_slot.bus,&aux_set,true)) {
            result->status=NezhaFramesIo;
            break;
        }
        if (hpe && request->controls && request->controls->focus_state && aux->infinity) {
            bool ready=nz_sem_start(&state.reg[Cci],&state.tele_af,aux,&sensor_slot.bus.cci);
            printf("NEZHA CAMERA: SEM1218S ready=%u awake=%u recovery=%u\n",
                (unsigned)ready,(unsigned)state.tele_af.awake,(unsigned)sensor_slot.bus.cci.needs_recovery);
            if (sensor_slot.bus.cci.needs_recovery) {
                NezhaCameraCciObservation obs{};
                if (nezha_camera_cci_recover_master(&state.reg[Cci],0,37500000,&obs)!=NezhaCciOk) break;
                sensor_slot.bus.cci={};
            }
            request->controls->focus_state(request->controls->context,ready,0,NzSemLogicalMax,0,0);
        }
        const bool started = nezha_camera_main_capture_start(&state.capture_io, &mode,
            pair_candidate?nz_rear_memory_buffers(state.peer.memory,0):nezha_camera_native_memory_plan(state.memory),
            nezha_camera_native_smmu_context(state.smmu),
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
        if (!pattern && !module) {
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
            unsigned aux_read_at=2,aux_mismatches=0,aux_reports=0;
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
                if (state.peer.ready_until && warm_now_ms()>=state.peer.ready_until) {
                    state.peer.ready_until=0;
                    (void)request->standby_event(NzStandbyReady);
                    if (!client_continuing(client.context)) break;
                }
                if (pair_candidate && !control_waiting && !state.peer.attempted &&
                    state.capture.completed_frames>=4 && peer_ready(state,*request)) {
                    uint32_t seq=0;uint64_t stamp=0;
                    if (request->paired_preview->snapshot(&seq,&stamp)) {
                        state.peer.attempted=true;
                        if (!peer_start(state,*request,*result,seq,stamp) ||
                            !peer_service(state,*request)) result->retry_single=true;
                        result->status=NezhaFramesOk;
                        break;
                    }
                }
                result->status = nezha_camera_frame_consume(&state.capture_io, &state.capture,
                    &frame_wait, &memory, &client, 1000);
                if (result->status != NezhaFramesOk) {
                    if (state.copy_service_status != NezhaFramesOk) result->status = state.copy_service_status;
                    break;
                }
                if (module && request->controls && client_continuing(client.context)) {
                    const auto *sink=request->controls;
                    const unsigned seq=state.capture.completed_frames;
                    uint16_t pos=0;
                    if (hpe && state.tele_af.ready && sink->take_focus && sink->focus_state &&
                        sink->take_focus(sink->context,&pos)) {
                        bool moved=nz_sem_move(&state.reg[Cci],&state.tele_af,pos,&sensor_slot.bus.cci);
                        if (!moved) {
                            state.tele_af.ready=false;
                            printf("NEZHA CAMERA: SEM1218S feedback unavailable at step %u\n",pos);
                        }
                        sink->focus_state(sink->context,moved,0,NzSemLogicalMax,state.tele_af.position,seq);
                        if (sensor_slot.bus.cci.needs_recovery) {
                            NezhaCameraCciObservation obs{};
                            if (nezha_camera_cci_recover_master(&state.reg[Cci],0,37500000,&obs)!=NezhaCciOk) {
                                result->status=NezhaFramesIo;break;
                            }
                            sensor_slot.bus.cci={};
                        }
                    }
                    if (aux_read_at && seq>=aux_read_at) {
                        NezhaCameraOvxControlReadback snap{};
                        const bool read_ok=hpe?nz_hpe_read(&sensor_slot.bus,&snap):
                            nz_lens_read_ae(&sensor_slot.bus,&snap);
                        const bool match=read_ok && snap.frame_lines==aux_set.frame_lines &&
                            snap.exposure_lines==aux_set.exposure_lines &&
                            snap.analog_gain_q8==aux_set.gain_q8;
                        if (aux_reports++<8) {
                            if (!hpe) printf("NEZHA CAMERA: DPHY module=%u controls seq=%u bytes=%u actual=%u/%u/%u match=%u\n",
                                (unsigned)module->lens,seq,snap.bytes_read,snap.exposure_lines,snap.analog_gain_q8,
                                snap.frame_lines,(unsigned)match);
                            else printf("NEZHA CAMERA: HPE controls seq=%u bytes=%u actual=%u/%u/%u match=%u\n",
                                seq,snap.bytes_read,snap.exposure_lines,snap.analog_gain_q8,
                                snap.frame_lines,(unsigned)match);
                        }
                        if (!match) {
                            if ((hpe?!sensor_slot.bus.cci.needs_recovery:read_ok) && ++aux_mismatches<=2) {
                                aux_read_at=seq+1;
                                continue;
                            }
                            result->status=NezhaFramesIo;
                            break;
                        }
                        sink->readback(sink->context,&snap,seq);
                        aux_read_at=0;aux_mismatches=0;
                    } else if (!aux_read_at && sink->take(sink->context,&aux_set)) {
                        NezhaCameraOvxControlResult applied{};
                        bool sent=hpe?nz_hpe_set(&sensor_slot.bus,&aux_set,false):
                            nz_dphy_expose(&sensor_slot.bus.ops,module,&aux_set,false);
                        applied.transfer=sensor_slot.bus.cci;
                        applied.applied_writes=sent?(hpe?2:module->lens==NzFront?8:5):0;
                        sink->complete(sink->context,sent?NezhaCciOk:NezhaCciIoError,&applied,seq);
                        if (!sent) {result->status=NezhaFramesIo;break;}
                        aux_read_at=seq+2;
                    }
                    continue;
                }
                if (!module && request->controls && client_continuing(client.context)) {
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
        if (!pattern && !module && !state.capture.sensor_transfer.needs_recovery) {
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
    const uint64_t now=warm_now_ms();
    const bool retry=!okay && !state.cancelled && result->status==NezhaFramesSequence &&
        state.capture.rdi_started && state.capture.completed_frames && state.capture.stream_may_be_on &&
        aux && aux==request->standby && module && module->lens==NzUltra &&
        !sensor_slot.sensor.needs_reset && !sensor_slot.bus.failed;
    if (!okay && pair_candidate && !state.cancelled) result->retry_single=true;
    const bool keep=(okay || retry) && !pattern && request->standby_event &&
        (result->retry_single || request->standby_event(retry?NzStandbyRetry:NzRearSwitch)) &&
        warm_permitted(now,true,now);
    const auto *park=keep && state.peer.stop_required?state.peer.profile:
        keep && aux && (aux==request->standby || (hpe && aux==request->tele_profile)) ? aux:nullptr;
    result->cleaned = cleanup(state, *result, gpio, mclk, rails, profile,
        okay ? request->raw_sample : nullptr,keep,park,keep && !module?request->profile:nullptr);
    result->retry_standby=retry && park && result->cleaned && state.carry && state.prepared==park &&
        result->irq_stopped && result->csid_stop_acknowledged && !result->irq_fault &&
        !result->frames.fault && !result->smmu_fault.status;
    result->rt0_qos = state.rt0_qos;
    result->work = state.work;
    if (!result->cleaned && result->cleanup_step == NezhaNativeReleaseMemory)
        nezha_camera_native_memory_failure(&result->memory_failure);
    result->passed = (okay || state.cancelled) && result->cleaned && !result->irq_fault && !result->frames.fault &&
        (!request->raw_sample || result->raw_sample_bytes == sample_bytes);
    __atomic_store_n(&state.running, false, __ATOMIC_RELEASE);
    if (request->consumer && result->cleaned && !result->frames.fault &&
        (!state.irq || nezha_camera_native_irq_retire(&state.irq)) &&
        (state.carry || (!state.tele.module && !state.secondary.module && nz_lens_power_retire(&state.power)))) {
        state.capture = {};
        if (!state.parked_profile) state.pins = {};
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
