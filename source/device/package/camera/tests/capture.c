/* SPDX-License-Identifier: MIT */
#include "NezhaCameraMainCapture.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* The hardware helpers have their own tests. Record their observable
 * call order and make one sensor or DMA operation fail at a time. */
static char operations[80];
static bool shared_test,fail_detach,fail_receiver;
static unsigned attaches,detaches;
static unsigned operation_count;
static bool fail_attach, fail_stop, resume_main;
static bool dma_locked, fail_lock;
static enum NezhaCameraCciStatus controls_status;

static bool enter_dma(void *unused)
{
    (void)unused;
    assert(!dma_locked);
    if (fail_lock) {
        return false;
    }
    dma_locked = true;
    return true;
}

static void leave_dma(void *unused)
{
    (void)unused;
    assert(dma_locked);
    dma_locked = false;
}

static void event(char marker)
{
    assert(operation_count + 1 < sizeof(operations));
    operations[operation_count++] = marker;
    operations[operation_count] = 0;
}

enum NezhaCameraCciStatus nezha_camera_ovx10500u_read_identity(
    const struct NezhaCameraRegisterIo *cci, struct NezhaCameraOvxIdentity *identity)
{
    assert(cci != NULL && !dma_locked);
    event('i');
    *identity = (struct NezhaCameraOvxIdentity){.bytes = {0x12, 0x34}, .bytes_read = 2};
    if (resume_main) {
        identity->bytes[0]=NezhaCameraOvx10500uId>>8;
        identity->bytes[1]=NezhaCameraOvx10500uId&255;
    }
    return NezhaCciOk;
}

enum NezhaCameraCciStatus nezha_camera_ovx10500u_apply_mode(
    const struct NezhaCameraRegisterIo *cci, const struct NezhaCameraOvxModeWrite *writes,
    size_t count, unsigned burst_queue_words, size_t *applied, struct NezhaCameraCciObservation *transfer)
{
    assert(cci != NULL && writes != NULL && count == 1 && burst_queue_words == 64 && !dma_locked);
    event('m');
    *applied = count;
    *transfer = (struct NezhaCameraCciObservation){0};
    return NezhaCciOk;
}

enum NezhaCameraCciStatus nezha_camera_ovx10500u_set_stream(
    const struct NezhaCameraRegisterIo *cci, bool running,
    struct NezhaCameraCciObservation *transfer)
{
    assert(cci != NULL && !dma_locked);
    event(running ? 's' : 'x');
    *transfer = (struct NezhaCameraCciObservation){.needs_recovery = !running && fail_stop};
    return transfer->needs_recovery ? NezhaCciTimeout : NezhaCciOk;
}

enum NezhaCameraCciStatus nezha_camera_ovx10500u_read_controls(
    const struct NezhaCameraRegisterIo *cci, struct NezhaCameraOvxControlReadback *sample)
{
    assert(cci != NULL && !dma_locked);
    event('c');
    *sample = (struct NezhaCameraOvxControlReadback){0};
    if (controls_status != NezhaCciOk) {
        sample->bytes_read = 3;
        sample->transfer.needs_recovery = true;
        return controls_status;
    }
    sample->bytes_read = 11;
    sample->exposure_lines = 320;
    sample->frame_lines = 4000;
    sample->analog_gain_q8 = 544;
    sample->digital_gain_q10 = 1024;
    return NezhaCciOk;
}

ArmSmmu4KStatus nezha_camera_attach_ife_dma(const ArmSmmu4KIo *io,
    unsigned slot, unsigned bank, const ArmSmmu4KContextConfig *context,
    unsigned poll_budget, struct NezhaCameraDmaAttachment *attachment,
    struct NezhaCameraDmaReadback *readback)
{
    assert(io != NULL && slot == 2 && bank == 1 && context != NULL && poll_budget != 0);
    assert(readback != NULL && dma_locked);
    event('a');
    attachment->context_active = !fail_attach;
    if (shared_test && !fail_attach) {
        ++attaches;
        attachment->bank=bank;
        attachment->stream=(ArmSmmu4KStreamState){.attempted=1,.attached=1,.count=1,.bank=bank,
            .streams={{slot,NezhaCameraIfeSid}}};
    }
    return fail_attach ? ArmSmmu4KBusy : ArmSmmu4KSuccess;
}

ArmSmmu4KStatus nezha_camera_detach_ife_dma(const ArmSmmu4KIo *io,
    const ArmSmmu4KContextConfig *context, unsigned poll_budget,
    struct NezhaCameraDmaAttachment *attachment,
    struct NezhaCameraDmaReadback *readback)
{
    assert(io != NULL && context != NULL && poll_budget != 0 && readback != NULL);
    assert(attachment->context_active && dma_locked);
    event('d');
    if (shared_test) {
        ++detaches;
        if (fail_detach) {
            attachment->needs_hardware_recovery=true;
            return ArmSmmu4KTimeout;
        }
        *attachment=(struct NezhaCameraDmaAttachment){0};
    }
    attachment->context_active = false;
    return ArmSmmu4KSuccess;
}

bool nezha_camera1080_start_rdi0(const struct NezhaCamera1080Io *io,
    const struct NezhaCamera1080Input *input, uint32_t width, uint32_t height,
    const struct NezhaCameraFrameMapping buffers[2])
{
    assert(io != NULL && input != NULL && ((width == 640 && height == 480) || ((width==4096 || width==4080) && height==3072)) && buffers != NULL && !dma_locked);
    event('r');
    return !fail_receiver;
}

bool nezha_camera1080_start_tpg_bars(const struct NezhaCamera1080Io *io,
    const struct NezhaCameraRegisterIo *tpg, unsigned index,
    const struct NezhaCameraFrameMapping buffers[2])
{
    assert(io != NULL && tpg != NULL && index == 2 && buffers != NULL && !dma_locked);
    event('p');
    return true;
}

void nezha_camera1080_request_tpg_stop(const struct NezhaCamera1080Io *io,
    const struct NezhaCameraRegisterIo *tpg)
{
    assert(io != NULL && tpg != NULL && !dma_locked);
    event('z');
}

void nezha_camera1080_request_rdi0_stop(const struct NezhaCamera1080Io *io)
{
    assert(io != NULL);
    event('t');
}

bool nezha_camera1080_requeue_rdi0(const struct NezhaCamera1080Io *io,
    const struct NezhaCameraRdi1080 *layout, unsigned buffer)
{
    if (shared_test) {
        assert(io && io->context && buffer<3);
        assert(layout->image_address[0]==((*(unsigned *)io->context)*3+1)*0x10000u);
        return true;
    }
    assert(io != NULL && layout->image_address[0] == 0x2000 &&
        (buffer == 0 || (layout->frame_count == 3 && buffer == 2 && layout->image_address[2] == 0x4000)));
    event('q');
    return true;
}

static void unused_register_write(void *context, uint32_t offset, uint32_t value)
{
    (void)context;
    (void)offset;
    (void)value;
    assert(0);
}

static bool secondary_msg(void *v,const struct NzModule *m,const uint8_t *p,size_t n)
{
    assert(v==m && (n==3 || n==4) && !dma_locked);
    if (p[0]==0xfc) {
        assert(m->lens!=NzFront && n==4 && p[1]==0xfc && p[2]==0x40 && !p[3]);
        return true;
    }
    if (m->lens==NzFront && (p[0]==0x32 || p[0]==0x30)) return true;
    assert(p[0]==1 && p[1]==0 && p[2]<=1);
    if (n==4) assert(p[3]==(m->lens==NzTele?2:0));
    event(p[2]?'S':'X');
    return true;
}

static void stop_delay(void *ctx,unsigned us){assert(ctx && (us==1000 || us==5000));}
static bool frame_counter(void *ctx,const struct NzModule *m,uint8_t *v){
    assert(ctx==m);
    *v=(strchr(operations,'X') && (!shared_test || operations[operation_count-1]=='X'))?255:0;
    return true;
}
static void secondary_test(enum NzLens lens)
{
    operation_count=0;fail_attach=false;fail_lock=false;
    const struct NzModule *m=nz_module(lens);
    const struct NezhaCamera1080Io camss={NULL,unused_register_write,unused_register_write};
    const ArmSmmu4KIo smmu={0};
    const struct NezhaCameraDmaPlan plan={.frames={{0x1000000,0x1000000},{0x2000000,0x1000000}}};
    const ArmSmmu4KContextConfig ctx={.lower_tables=&plan.tables};
    struct NzSensor sensor={.module=m,.standby=true};
    const struct NzSensorBus bus={.ctx=(void *)m,.write=secondary_msg,.delay_us=stop_delay,.frame_counter=frame_counter};
    struct NezhaCameraMainCaptureIo io={.camss=&camss,.smmu=&smmu,.dma_enter=enter_dma,
        .dma_leave=leave_dma,.secondary=&sensor,.secondary_bus=&bus};
    struct NezhaCameraMainMode mode={.width=m->width,.height=m->height,.input=m->input};
    struct NezhaCameraMainCapture cap={0};
    assert(!nezha_camera_main_capture_start(&io,&mode,&plan,&ctx,2,1,100,&cap));
    assert(!operation_count);
    mode.expected_identity=m->chip;
    assert(nezha_camera_main_capture_start(&io,&mode,&plan,&ctx,2,1,100,&cap));
    assert(!strcmp(operations,"arS") && sensor.streaming);
    struct NezhaCameraMainCaptureIo other=io;
    other.secondary=NULL;
    assert(!nezha_camera_main_capture_request_stop(&other,&cap) && sensor.streaming);
    assert(nezha_camera_main_capture_request_stop(&io,&cap) && !sensor.streaming);
    assert(nezha_camera_main_capture_finish_stop(&io,&ctx,100,&cap,true));
    assert(!strcmp(operations,"arSXtd"));
    operation_count=0;
}

static void concurrent_test(unsigned first,unsigned paths,bool inject_detach)
{
    operation_count=attaches=detaches=0;
    shared_test=resume_main=true;fail_detach=inject_detach;
    const ArmSmmu4KIo smmu={0};
    const ArmSmmu4KConfig config={32,40,0x80000000,paths*3*3840};
    struct NzRearDmaPlan plan={.paths=paths,.tables={.root_physical=0x80000000,
        .table_pages=paths==3?74:50,.leaf_pages=paths*3*3840}};
    const ArmSmmu4KContextConfig ctx={.lower=&config,.lower_tables=&plan.tables};
    struct NzRearDomain d={.io=&smmu,.plan=&plan,.context=&ctx,.slot=2,.bank=1,
        .lock=enter_dma,.unlock=leave_dma};
    const struct NezhaCameraRegisterIo cci={0};
    struct NezhaCameraStandbyControls control={0};
    const struct NezhaCameraOvxModeWrite standby={.reg=0x3514,.value=0x7e};
    struct NezhaCameraMainCaptureIo io[3]={0};
    struct NezhaCameraMainCapture cap[3]={0};
    struct NezhaCameraMainMode mode[3]={0};
    struct NezhaCameraDmaPlan local[3]={0};
    struct NzSensor sensor[3]={0};
    struct NzSensorBus bus[3]={0};
    struct NezhaCamera1080Io hw[3]={0};
    unsigned id[]={0,1,2};
    for (unsigned i=0;i<paths;i++) {
        const struct NzModule *m=nz_module(i==0?NzWide:i==1?NzUltra:NzTele);
        hw[i]=(struct NezhaCamera1080Io){id+i,unused_register_write,unused_register_write};
        io[i]=(struct NezhaCameraMainCaptureIo){.cci=&cci,.camss=hw+i,.smmu=&smmu,
            .dma_enter=enter_dma,.dma_leave=leave_dma,.rear=&d,.receiver=i};
        mode[i]=(struct NezhaCameraMainMode){.expected_identity=m->chip,.height=3072,
            .width=m->width,.input=m->input};
        if (i) {
            sensor[i]=(struct NzSensor){.module=m,.standby=true};
            bus[i]=(struct NzSensorBus){.ctx=(void *)m,.write=secondary_msg,
                .delay_us=stop_delay,.frame_counter=frame_counter};
            io[i].secondary=sensor+i;io[i].secondary_bus=bus+i;
        } else {
            io[i].standby_controls=&control;io[i].fast_table=io[i].resume_table=true;
            mode[i].standby=&standby;mode[i].standby_count=1;
        }
        local[i].frame_count=3;
        for (unsigned j=0;j<3;j++) {
            unsigned n=i*3+j;
            local[i].frames[j]=plan.frames[n]=(struct NezhaCameraFrameMapping){(n+1)*NzDmaSpacing,NzDmaRawBytes};
        }
    }
    for (unsigned i=0;i<paths;i++) {
        struct NezhaCameraMainCaptureIo wrong=io[i];
        wrong.dma_enter=NULL;wrong.dma_leave=NULL;
        assert(!nezha_camera_main_capture_start(&wrong,mode+i,local+i,&ctx,2,1,100,cap+i));
        if (i) {
            wrong=io[i];wrong.camss=io[0].camss;
            assert(!nezha_camera_main_capture_start(&wrong,mode+i,local+i,&ctx,2,1,100,cap+i));
            assert(!nezha_camera_main_capture_start(io+i,mode+i,local,&ctx,2,1,100,cap+i));
        }
        if (i==1) {
            fail_receiver=true;
            assert(!nezha_camera_main_capture_start(io+i,mode+i,local+i,&ctx,2,1,100,cap+i));
            assert(nz_capture_mapped(cap+i) && !cap[i].rdi_started);
            assert(!nezha_camera_main_capture_finish_stop(io+i,&ctx,100,cap+i,false));
            assert(nezha_camera_main_capture_finish_stop(io+i,&ctx,100,cap+i,true));
            assert(!detaches && nz_capture_mapped(cap));
            fail_receiver=false;
        }
        assert(nezha_camera_main_capture_start(io+i,mode+i,local+i,&ctx,2,1,100,cap+i));
        assert(attaches==1 && !detaches && nz_capture_mapped(cap+i));
    }
    for (unsigned step=0;step<paths;step++) {
        unsigned pick=(first+step)%paths;
        for(unsigned n=0;n<12;n++) for(unsigned i=0;i<paths;i++) {
            if (!d.owner[i]) continue;
            struct NezhaCamera1080Events ev={.buffer_done=true,.consumed_address=0xff0000};
            unsigned b=0;
            assert(!nezha_camera_main_capture_complete_frame(cap+i,&ev,&b));
            ev.consumed_address=cap[i].layout.image_address[cap[i].queued[0]];
            assert(nezha_camera_main_capture_complete_frame(cap+i,&ev,&b));
            assert(!nezha_camera_main_capture_queue_spare(io+(i+1)%paths,cap+i));
            assert(nezha_camera_main_capture_queue_spare(io+i,cap+i));
            assert(nezha_camera_main_capture_release_frame(io+i,cap+i,b,true));
        }
        struct NezhaCameraMainCapture *c=cap+pick;
        assert(!nezha_camera_main_capture_request_stop(io+(pick+1)%paths,c));
        assert(nezha_camera_main_capture_request_stop(io+pick,c));
        assert(!nezha_camera_main_capture_finish_stop(io+pick,&ctx,100,c,false));
        assert(!nezha_camera_main_capture_finish_stop(io+(pick+1)%paths,&ctx,100,c,true));
        if(step+1==paths && inject_detach) {
            assert(!nezha_camera_main_capture_finish_stop(io+pick,&ctx,100,c,true));
            assert(d.failed && d.owner[pick]==c && !nz_capture_mapped(c) && detaches==1);
            assert(!nezha_camera_main_capture_finish_stop(io+pick,&ctx,100,c,true) && detaches==1);
        } else {
            assert(nezha_camera_main_capture_finish_stop(io+pick,&ctx,100,c,true));
            assert(!nz_capture_mapped(c) && !d.owner[pick] && detaches==(step+1==paths));
        }
    }
    assert(attaches==1 && detaches==1 && !dma_locked);
    operation_count=0;shared_test=resume_main=fail_detach=false;
}

int main(void)
{
    for(unsigned n=2;n<=3;n++)for(unsigned i=0;i<n;i++){
        concurrent_test(i,n,false);concurrent_test(i,n,true);
    }
    puts("PASS shared IFE domain: 10 receiver order/failure cases, attach once and detach only after last drain");
    secondary_test(NzFront);secondary_test(NzUltra);secondary_test(NzTele);
    const struct NezhaCameraRegisterIo cci = {0};
    const struct NezhaCamera1080Io camss = {NULL, unused_register_write, unused_register_write};
    const ArmSmmu4KIo smmu = {0};
    const struct NezhaCameraMainCaptureIo io = {
        .cci = &cci, .camss = &camss, .smmu = &smmu, .cci_queue_words = 64,
        .dma_enter = enter_dma, .dma_leave = leave_dma,
    };
    const struct NezhaCameraDmaPlan plan = {.frames = {{0x200000, 0x60000}, {0x300000, 0x60000}}};
    const ArmSmmu4KContextConfig context = {.lower_tables = &plan.tables};
    const struct NezhaCameraOvxModeWrite standby = {.reg = 0x3514, .value = 0x7e};
    struct NezhaCameraMainMode mode = {0x4321, 640, 480, &standby, 1,
                                      {NezhaCamera1080Cphy, 0, 3, {0, 1, 2}, false}};
    struct NezhaCameraMainCapture capture = {0};

    assert(!nezha_camera_main_capture_start(&io, &mode, &plan, &context, 2, 1, 100, &capture));
    assert(strcmp(operations, "i") == 0);
    assert(nezha_camera_main_capture_finish_stop(&io, &context, 100, &capture, false));

    operation_count = 0;
    mode.expected_identity = 0x1234;
    fail_lock = true;
    assert(!nezha_camera_main_capture_start(&io, &mode, &plan, &context, 2, 1, 100, &capture));
    assert(strcmp(operations, "im") == 0 && capture.dma_status == ArmSmmu4KBusy && !dma_locked);
    assert(nezha_camera_main_capture_finish_stop(&io, &context, 100, &capture, false));
    fail_lock = false;
    operation_count = 0;
    fail_attach = true;
    assert(!nezha_camera_main_capture_start(&io, &mode, &plan, &context, 2, 1, 100, &capture));
    assert(strcmp(operations, "ima") == 0 && capture.dma_status == ArmSmmu4KBusy && !dma_locked);
    assert(nezha_camera_main_capture_finish_stop(&io, &context, 100, &capture, false));

    operation_count = 0;
    fail_attach = false;
    assert(nezha_camera_main_capture_start(&io, &mode, &plan, &context, 2, 1, 100, &capture));
    assert(strcmp(operations, "imars") == 0);
    assert(!nezha_camera_main_capture_finish_stop(&io, &context, 100, &capture, true));

    unsigned buffer = 9;
    struct NezhaCamera1080Events events = {.start_of_frame = true};
    assert(!nezha_camera_main_capture_complete_frame(&capture, &events, &buffer) && buffer == 9);
    events.buffer_done = true;
    events.consumed_address = 0x3000;
    assert(!nezha_camera_main_capture_complete_frame(&capture, &events, &buffer) && buffer == 9);
    assert(capture.queued_count == 2 && capture.cpu_frames == 0);
    events.consumed_address = 0x2000;
    assert(nezha_camera_main_capture_complete_frame(&capture, &events, &buffer) && buffer == 0);
    assert(nezha_camera_main_capture_release_frame(&io, &capture, 0, true));
    assert(!nezha_camera_main_capture_release_frame(&io, &capture, 0, true));
    events.consumed_address = 0x3000;
    assert(nezha_camera_main_capture_complete_frame(&capture, &events, &buffer) && buffer == 1);
    events.consumed_address = 0x2000;
    assert(nezha_camera_main_capture_complete_frame(&capture, &events, &buffer) && buffer == 0);
    assert(!nezha_camera_main_capture_complete_frame(&capture, &events, &buffer));
    assert(capture.completed_frames == 3 && capture.cpu_frames == 3);

    fail_stop = true;
    assert(!nezha_camera_main_capture_request_stop(&io, &capture));
    assert(strcmp(operations, "imarsqx") == 0);
    assert(capture.dma.context_active && !nezha_camera_main_capture_finish_stop(&io, &context, 100, &capture, true));
    fail_stop = false;
    capture.sensor_transfer.needs_recovery = false; /* model of owner recovery */
    assert(nezha_camera_main_capture_request_stop(&io, &capture));
    assert(strcmp(operations, "imarsqxxt") == 0);
    assert(!nezha_camera_main_capture_finish_stop(&io, &context, 100, &capture, true));
    assert(!nezha_camera_main_capture_release_frame(&io, &capture, 0, true));
    assert(nezha_camera_main_capture_release_frame(&io, &capture, 0, false));
    assert(nezha_camera_main_capture_release_frame(&io, &capture, 1, false));
    assert(!nezha_camera_main_capture_finish_stop(&io, &context, 100, &capture, false));
    assert(capture.dma.context_active);
    assert(nezha_camera_main_capture_finish_stop(&io, &context, 100, &capture, true));
    assert(strcmp(operations, "imarsqxxtd") == 0 && capture.stage == NezhaCaptureIdle);

    /* The complete mode precedes the real initial register read. A
     * partial NACK/timeout never arms DMA/RDI or starts the sensor. */
    struct NezhaCameraStandbyControls initial = {0};
    struct NezhaCameraMainCaptureIo initial_io = io;
    initial_io.standby_controls = &initial;
    for (unsigned error = 0; error < 2; ++error) {
        controls_status = error ? NezhaCciTimeout : NezhaCciNack;
        operation_count = 0;
        assert(!nezha_camera_main_capture_start(&initial_io, &mode, &plan, &context, 2, 1, 100, &capture));
        assert(strcmp(operations, "imc") == 0 && initial.attempted && initial.status == controls_status);
        assert(initial.sample.bytes_read == 3 && !capture.rdi_started && !capture.dma.context_active &&
            !capture.stream_may_be_on && capture.sensor_status == controls_status &&
            capture.sensor_transfer.needs_recovery);
        assert(!nezha_camera_main_capture_finish_stop(&initial_io, &context, 100, &capture, false));
        capture.sensor_transfer.needs_recovery = false;
        assert(nezha_camera_main_capture_finish_stop(&initial_io, &context, 100, &capture, false));
    }
    controls_status = NezhaCciOk;
    operation_count = 0;
    assert(nezha_camera_main_capture_start(&initial_io, &mode, &plan, &context, 2, 1, 100, &capture));
    assert(strcmp(operations, "imcars") == 0 && initial.status == NezhaCciOk &&
        initial.sample.bytes_read == 11 && initial.sample.exposure_lines == 320);
    assert(nezha_camera_main_capture_request_stop(&initial_io, &capture));
    assert(nezha_camera_main_capture_finish_stop(&initial_io, &context, 100, &capture, true));
    assert(strcmp(operations, "imcarsxtd") == 0 && capture.stage == NezhaCaptureIdle);

    /* Resume skips the 1903 writes, never the exposure, identity, DMA or RX checks. */
    struct NezhaCameraMainCaptureIo reuse=initial_io;
    struct NezhaCameraMainMode wide=mode;
    wide.width=4096;wide.height=3072;wide.expected_identity=NezhaCameraOvx10500uId;
    const struct NezhaCameraDmaPlan full={.frames={{0x1000000,0x1000000},{0x2000000,0x1000000}}};
    const ArmSmmu4KContextConfig full_ctx={.lower_tables=&full.tables};
    reuse.fast_table=true;reuse.resume_table=true;
    operation_count=0;resume_main=true;
    assert(nezha_camera_main_capture_start(&reuse,&wide,&full,&full_ctx,2,1,100,&capture));
    assert(!strcmp(operations,"icars") && !capture.applied_writes);
    assert(nezha_camera_main_capture_request_stop(&reuse,&capture));
    assert(nezha_camera_main_capture_finish_stop(&reuse,&full_ctx,100,&capture,true));
    assert(!strcmp(operations,"icarsxtd"));
    operation_count=0;resume_main=false;

    /* The ready third mapping is not submitted at startup. It replaces
     * one matched completion before that completed mapping is returned. */
    struct NezhaCameraDmaPlan pool = plan;
    pool.frames[2] = (struct NezhaCameraFrameMapping){0x400000,0x60000};
    pool.frame_count = 3;
    const ArmSmmu4KContextConfig pool_context = {.lower_tables=&pool.tables};
    operation_count=0;
    assert(nezha_camera_main_capture_start(&io,&mode,&pool,&pool_context,2,1,100,&capture));
    assert(capture.layout.frame_count==3 && capture.layout.image_address[2]==0x4000 &&
        capture.ready_frames==4 && capture.queued_count==2);
    events.consumed_address=0x2000;
    assert(nezha_camera_main_capture_complete_frame(&capture,&events,&buffer) && buffer==0);
    assert(nezha_camera_main_capture_queue_spare(&io,&capture));
    assert(capture.queued[0]==1 && capture.queued[1]==2 && capture.queued_count==2 &&
        capture.cpu_frames==1 && !capture.ready_frames);
    assert(nezha_camera_main_capture_release_frame(&io,&capture,0,true) && capture.ready_frames==1);
    assert(!nezha_camera_main_capture_queue_spare(&io,&capture));
    assert(nezha_camera_main_capture_request_stop(&io,&capture));
    assert(!nezha_camera_main_capture_queue_spare(&io,&capture));
    assert(nezha_camera_main_capture_finish_stop(&io,&pool_context,100,&capture,true));
    assert(!capture.ready_frames && !capture.queued_count && !capture.cpu_frames);

    pool.frames[2]=pool.frames[0];operation_count=0;
    assert(!nezha_camera_main_capture_start(&io,&mode,&pool,&pool_context,2,1,100,&capture));
    assert(!operation_count && capture.stage==NezhaCaptureIdle);
    pool.frame_count=4;
    assert(!nezha_camera_main_capture_start(&io,&mode,&pool,&pool_context,2,1,100,&capture));
    assert(!operation_count && capture.stage==NezhaCaptureIdle);

    operation_count = 0;
    struct NezhaCameraMainCaptureIo pattern_io = io;
    const struct NezhaCameraRegisterIo tpg = {.write = unused_register_write};
    pattern_io.cci = NULL;
    pattern_io.tpg = &tpg;
    const struct NezhaCameraMainMode pattern = {.width = 640, .height = 480,
        .input = {.source = NezhaCamera1080Tpg, .index = 2}};
    assert(nezha_camera_main_capture_start(&pattern_io, &pattern, &plan, &context, 2, 1, 100, &capture));
    assert(strcmp(operations, "ap") == 0 && capture.stream_may_be_on);
    assert(nezha_camera_main_capture_request_stop(&pattern_io, &capture));
    assert(strcmp(operations, "apz") == 0 && !capture.stream_may_be_on);
    assert(nezha_camera_main_capture_finish_stop(&pattern_io, &context, 100, &capture, true));
    assert(strcmp(operations, "apzd") == 0);

    puts("Main camera verifies identity, starts DMA before stream-on, and hands off frames before teardown");
}
