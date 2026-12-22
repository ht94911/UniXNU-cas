/* SPDX-License-Identifier: MIT
 * RX events after acknowledgement and CPU mappings are synthetic;
 * session, DMA ownership checks, frame consumer, staging, ioctl,
 * epoch publication and character-device read are production code. */
#include "NezhaCameraRearSession.h"
#include "NezhaCameraFrameMarker.h"
struct NezhaCameraNativeSmmu { ArmSmmu4KIo io; ArmSmmu4KContextConfig config; };
struct NezhaCameraNativeIrq { struct NezhaCamera1080Events ev; };
struct NezhaCameraNativeMemory { uint8_t *data[3];unsigned held; };
struct NzRearMemory {
    struct NzRearDomain domain;
    struct NzRearDmaPlan plan;
    struct NezhaCameraDmaPlan views[2];
    struct NezhaCameraNativeMemory memory[2];
};
const ArmSmmu4KIo *nezha_camera_native_smmu_io(const struct NezhaCameraNativeSmmu *s)
{return &s->io;}
const ArmSmmu4KContextConfig *nezha_camera_native_smmu_context(const struct NezhaCameraNativeSmmu *s)
{return &s->config;}
uint32_t nezha_camera_native_smmu_fault(const struct NezhaCameraNativeSmmu *s)
{assert(s);return 0;}
bool nezha_camera_native_irq_next(struct NezhaCameraNativeIrq *irq,struct NezhaCamera1080Events *ev)
{*ev=irq->ev;irq->ev=(struct NezhaCamera1080Events){0};return true;}
uint32_t nezha_camera_native_irq_fault(const struct NezhaCameraNativeIrq *irq)
{assert(irq);return 0;}
const void *nezha_camera_native_memory_acquire(struct NezhaCameraNativeMemory *m,unsigned i)
{assert(i<3 && !(m->held&(1u<<i)));m->held|=1u<<i;return m->data[i];}
bool nezha_camera_native_memory_publish(struct NezhaCameraNativeMemory *m,unsigned i)
{assert(i<3 && (m->held&(1u<<i)));m->held&=~(1u<<i);return true;}
bool nezha_camera_native_memory_drop(struct NezhaCameraNativeMemory *m,unsigned i)
{return nezha_camera_native_memory_publish(m,i);}
struct NezhaCameraNativeMemory *nz_rear_memory_path(struct NzRearMemory *m,unsigned i)
{assert(i<2);return &m->memory[i];}
struct NzRearDomain *nz_rear_memory_domain(struct NzRearMemory *m)
{return &m->domain;}
const struct NezhaCameraDmaPlan *nz_rear_memory_buffers(const struct NzRearMemory *m,unsigned i)
{assert(i<2);return &m->views[i];}
static void hw_write(void *ctx,uint32_t offset,uint32_t data)
{assert(ctx && offset && data);}
static void no_wait(void *ctx,unsigned ms){(void)ctx;(void)ms;assert(false);}
struct ControlTrace {
    enum NzLens aux;
    unsigned step,writes,reads;
    struct NezhaCameraOvxControls pending[2];
};
static bool pair_write(void *context,unsigned i,enum NzLens lens,const struct NezhaCameraOvxControls *v)
{
    struct ControlTrace *c=context;
    assert(i<2 && lens==(i?c->aux:NzWide));
    assert((i && (c->step==2 || c->step==6)) || (!i && c->step==11));
    assert(v->gain_q8>=256 && v->frame_lines==(i?(lens==NzTele?9760u:5588u):2246u));
    c->pending[i]=*v;
    c->writes++;
    return true;
}
static bool pair_read(void *context,unsigned i,enum NzLens lens,struct NezhaCameraOvxControlReadback *v)
{
    struct ControlTrace *c=context;
    assert(i<2 && lens==(i?c->aux:NzWide));
    assert((i && (c->step==4 || c->step==5 || c->step==8)) || (!i && c->step==13));
    const struct NezhaCameraOvxControls *t=&c->pending[i];
    *v=(struct NezhaCameraOvxControlReadback){.bytes_read=i?8u:11u,
        .exposure_lines=t->exposure_lines,.frame_lines=t->frame_lines,
        .analog_gain_q8=(uint16_t)t->gain_q8,.digital_gain_q10=1024};
    if (c->step==4) v->analog_gain_q8^=8;
    c->reads++;
    return true;
}
static void session_test(const struct NezhaCameraNativeCaptureRequest *request,enum NzLens aux)
{
    struct NzRearSession session={0};
    struct NzRearMemory m={0};
    struct NezhaCameraNativeSmmu smmu={.config={.lower_tables=&m.plan.tables}};
    m.plan.paths=2;
    m.domain=(struct NzRearDomain){.plan=&m.plan,.lock_owner=&smmu,.context=&smmu.config,.io=&smmu.io,
        .slot=80,.bank=10,.attachment={.bank=10,.context_active=true,.stream={
            .attached=1,.count=1,.bank=10,.streams={{80,NezhaCameraIfeSid}}}}};
    struct NezhaCameraNativeIrq irq[2]={0};
    struct NezhaCamera1080Io hw[2]={0};
    struct NezhaCameraMainCaptureIo io[2]={0};
    struct NezhaCameraMainCapture cap[2]={0};
    struct NezhaCameraRegisterIo reg[2]={0};
    struct NzRearInput in[2]={0};
    struct NzSensor sensor={.module=nz_module(aux),.streaming=true};
    struct NzSensorBus bus={0};
    const struct NzRearPreview *api=request->paired_preview;
    const dev_t dev=makedev(1,0);
    const size_t bytes=sizeof(struct hakios_camera_frame)+15728640;
    uint8_t *buf=malloc(bytes);assert(buf);
    for(unsigned i=0;i<2;i++) {
        hw[i]=(struct NezhaCamera1080Io){&cap[i],hw_write,hw_write};
        reg[i]=(struct NezhaCameraRegisterIo){.context=hw+i,.wait_ms=no_wait};
        io[i]=(struct NezhaCameraMainCaptureIo){.camss=hw+i,.smmu=&smmu.io,
            .rear=&m.domain,.receiver=i,.dma_owner=&smmu};
        cap[i]=(struct NezhaCameraMainCapture){.rear=&m.domain,.receiver=i,.receiver_io=hw+i,
            .rdi_started=true,.stream_may_be_on=true,.queued_count=2,.ready_frames=4,.queued={0,1}};
        m.domain.owner[i]=cap+i;
        m.views[i].frame_count=3;
        for(unsigned j=0;j<3;j++) {
            unsigned n=i*3+j;
            m.plan.frames[n]=m.views[i].frames[j]=(struct NezhaCameraFrameMapping){(n+1)*NzDmaSpacing,NzDmaRawBytes};
            m.memory[i].data[j]=calloc(1,NzDmaRawBytes);assert(m.memory[i].data[j]);
        }
        assert(nezha_camera_rdi1080_pool_layout(i?sensor.module->width:4096,3072,m.views[i].frames,3,&cap[i].layout));
        in[i]=(struct NzRearInput){io+i,cap+i,reg+i,irq+i};
    }
    cap[1].secondary=io[1].secondary=&sensor;
    cap[1].secondary_bus=io[1].secondary_bus=&bus;
    cap[0].completed_frames=1;
    uint64_t stamp=mach_absolute_time();
    capture_raw=malloc(NzDmaRawBytes);assert(capture_raw);
    memset(capture_raw,NzWide,NzDmaRawBytes);copy_source=capture_raw;copy_chunks=0;
    assert(request->consumer->deliver(NULL,&cap->layout.layout,capture_raw,NzDmaRawBytes,stamp,1));
    struct uio q={buf,bytes,0};assert(!methods->d_read(dev,&q,IO_NDELAY));
    assert(!nz_rear_bind(&session,&m,&smmu,api,in,1,stamp+1));
    in[1].irq=in[0].irq;
    assert(!nz_rear_bind(&session,&m,&smmu,api,in,1,stamp));
    in[1].irq=irq+1;
    assert(nz_rear_bind(&session,&m,&smmu,api,in,1,stamp));
    struct NezhaCameraOvxControlReadback main={.bytes_read=11,.exposure_lines=120,.frame_lines=2246,
        .analog_gain_q8=512,.digital_gain_q10=1024};
    struct NezhaCameraOvxControlReadback other={.bytes_read=8,.exposure_lines=700,
        .frame_lines=aux==NzTele?9760:5588,.analog_gain_q8=768,.digital_gain_q10=1024};
    assert(api->readback(0,session.paths.paths[0].token,1,&main));
    assert(api->readback(1,session.paths.paths[1].token,1,&other));
    const bool controlled=route_case==24 || route_case==25;
    struct ControlTrace trace={.aux=aux};
    const struct NzRearControlIo ports={&trace,pair_write,pair_read};
    if (controlled) assert(nz_rear_use_controls(&session,&ports) && !nz_rear_use_controls(&session,&ports));
    const unsigned last=controlled?14:10;
    for(unsigned t=0;t<=last;t++) {
        trace.step=t;
        /* A request for the auxiliary path waits out the first 3
         * frames. The original primary must still deliver during it. */
        unsigned slot=t<3?0:(t-2)%2;
        unsigned expected_token=t<3?1:t-1;
        if (controlled) {
            /* Cancel a target after the actual sensor write but before
             * its readback. No stale image may take over on retry. */
            slot=t>=10 && t<14;
            expected_token=t<10?1:slot?3:4;
            if (t==0 || t==3 || t==6 || t==11) {
                struct hakios_camera_command cmd=nz_sensor_command(t==0 || t==6?aux:NzWide,
                    t==0?2:t==3?1:t==6?3:4);
                assert(!methods->d_ioctl(dev,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&cmd,0,NULL));
            }
        } else if(t==0 || t>3) {
            struct hakios_camera_command cmd=nz_sensor_command(t==0 || slot?aux:NzWide,t==0?2:t-1);
            assert(!methods->d_ioctl(dev,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&cmd,0,NULL));
        }
        q=(struct uio){buf,bytes,0};
        assert(methods->d_read(dev,&q,IO_NDELAY)==EAGAIN);
        for(unsigned i=0;i<2;i++) {
            unsigned b=cap[i].queued[0];assert(b<3);
            uint8_t *raw=m.memory[i].data[b];
            raw[0]=raw[cap[i].layout.layout.frame_bytes-1]=i?aux:NzWide;
            for(unsigned r=0;r<4;r++) memset(raw+nezha_camera_frame_marker_offset(&cap[i].layout.layout,r),7+i,64);
            irq[i].ev=(struct NezhaCamera1080Events){.buffer_done=true,.completed_time=mach_absolute_time(),
                .consumed_address=cap[i].layout.image_address[b]};
            if (i==slot) {copy_source=raw;copy_chunks=0;}
        }
        unsigned shown=0;
        assert(nz_rear_poll(&session,&shown) && shown==(1u<<slot));
        assert(!m.memory[0].held && !m.memory[1].held && !cap[0].cpu_frames && !cap[1].cpu_frames);
        if (t==last) break;
        assert(!methods->d_read(dev,&q,IO_NDELAY));
        const struct hakios_camera_frame *h=(void *)buf;
        assert(h->reserved[1]==(slot?aux:NzWide) && h->reserved[2]==expected_token);
        assert(h->stride==(slot && aux==NzTele?5104u:5120u) && h->time>stamp);
        assert(buf[q.offset-1]==h->reserved[1] && buf[sizeof(*h)]==h->reserved[1]);
        stamp=h->time;
    }
    if (controlled) {
        assert(trace.writes==3 && trace.reads==4 && session.handoff.route.active==4);
        assert(!session.pending[0].check_after && !session.pending[1].check_after);
    }
    assert(session.delivery.recycled[0]+session.delivery.recycled[1]>0);
    assert(nz_rear_unbind(&session) && !session.bound);
    for(unsigned i=0;i<2;i++)for(unsigned j=0;j<3;j++) free(m.memory[i].data[j]);
    free(buf);copy_source=NULL;
}
