/* SPDX-License-Identifier: MIT */
#include "NezhaCameraRearDelivery.h"
#include "NezhaCameraFrameMarker.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct Fixture {
    struct NezhaCameraMainCapture cap;
    struct NezhaCameraMainCaptureIo io;
    struct NezhaCamera1080Io hw;
    struct NezhaCameraRegisterIo csid;
    struct NezhaCameraFrameMemoryIo mem;
    struct NezhaCamera1080Events event;
    unsigned returns,writes,held;
    uint8_t *frame[3];
    bool fault,fail_return;
};
static struct Fixture rx[2];
static struct NzRoutes paths;
static struct NzHandoff hand;
static struct NzRearDelivery delivery;
static bool ae,want,cancel,staged,inject;
static void push_frame(unsigned,uint64_t);
static unsigned commits,rejects;
static uint64_t time_seen;
static enum NzLens aux;
static bool active(void *v){(void)v;return true;}
static bool wanted(void *v){(void)v;return want;}
static bool confirmed(void *v,enum NzLens lens,uint64_t lease,uint32_t seq)
{
    (void)v;
    assert(seq && paths.paths[lens==NzWide?0:1].token==lease);
    return ae;
}
static bool stage(void *v,enum NzLens lens,const struct NzReadyFrame *frame,
    const struct NezhaCameraRaw10Layout *layout,const uint8_t *data)
{
    (void)v;assert(!staged && frame->completed>time_seen);
    unsigned n=lens==NzWide?0:1;
    assert(rx[n].held && !(rx[n].held&(rx[n].held-1)));
    for (unsigned i=0;i<3;i++) if (rx[n].held==(1u<<i)) assert(data==rx[n].frame[i]);
    assert(frame->bytes==layout->frame_bytes && layout->stride==(lens==NzTele?5104u:5120u));
    assert(!nz_rear_service(&delivery));
    if (inject) {
        inject=false;
        const unsigned held=rx[n].held;
        assert(delivery.service_copy && !delivery.service_copy(&delivery,data+1));
        /* The peer completion is already queued. Inject a second
         * completion on the held side during the same staging pass. */
        push_frame(n,frame->completed+1);
        assert(delivery.service_copy(&delivery,data));
        assert(rx[n].held==held && !rx[1-n].held);
        assert(delivery.recycled[0]==1 && delivery.recycled[1]==1);
    }
    if (cancel && hand.route.requested) assert(nz_handoff_cancel(&hand,hand.route.requested));
    staged=true;
    return true;
}
static void finish(void *v,bool commit)
{
    (void)v;assert(staged);staged=false;
    if (commit) {assert(hand.published_time>time_seen);time_seen=hand.published_time;++commits;}
    else ++rejects;
}
static void write_reg(void *v,uint32_t reg,uint32_t value)
{ (void)reg;(void)value;((struct Fixture *)v)->writes++; }
static void never_wait(void *v,unsigned ms){(void)v;(void)ms;assert(false);}
static bool next(void *v,struct NezhaCamera1080Events *out)
{
    struct Fixture *f=v;*out=f->event;f->event=(struct NezhaCamera1080Events){0};return true;
}
static uint32_t fault(void *v){return ((struct Fixture *)v)->fault;}
static uint8_t *acquire(void *v,unsigned i)
{
    struct Fixture *f=v;assert(i<3 && !(f->held&(1u<<i)) && f->cap.cpu_frames==(f->held|(1u<<i)));
    f->held|=1u<<i;return f->frame[i];
}
static bool give_back(void *v,unsigned i,bool requeue)
{
    struct Fixture *f=v;assert((f->held&(1u<<i)) && requeue);
    if (f->fail_return) return false;
    ++f->returns;f->held&=~(1u<<i);return true;
}
static void push_frame(unsigned i,uint64_t t)
{
    struct Fixture *f=rx+i;
    assert(!f->event.buffer_done);
    unsigned b=f->cap.queued[0];
    f->event=(struct NezhaCamera1080Events){.buffer_done=true,.completed_time=t,
        .consumed_address=f->cap.layout.image_address[b]};
    for(unsigned row=0;row<4;row++) memset(f->frame[b]+nezha_camera_frame_marker_offset(
        &f->cap.layout.layout,row),17+i,64);
}
static void select_lens(enum NzLens lens,uint64_t t)
{
    struct NzRouteCommand cmd={1,NzRouteSelect,lens,0,hand.route.issued+1};
    assert(nz_handoff_request(&hand,&paths,&cmd,t));
}
static void trial(unsigned mode)
{
    struct NzRearDmaPlan plan={.paths=2};
    struct NzRearDomain domain={.plan=&plan,.slot=80,.bank=10};
    domain.attachment.context_active=true;domain.attachment.bank=10;
    domain.attachment.stream=(ArmSmmu4KStreamState){.attached=1,.count=1,.bank=10,
        .streams={{80,NezhaCameraIfeSid}}};
    struct NzRearOutput out={NULL,active,wanted,confirmed,stage,finish,NULL};
    commits=rejects=time_seen=0;ae=cancel=staged=false;want=true;
    paths=(struct NzRoutes){0};hand=(struct NzHandoff){0};
    delivery=(struct NzRearDelivery){.paths=&paths,.selection=&hand,.out=&out};
    memset(rx,0,sizeof(rx));
    for (unsigned i=0;i<2;i++) {
        struct Fixture *f=rx+i;
        for (unsigned j=0;j<3;j++) {
            plan.frames[i*3+j]=(struct NezhaCameraFrameMapping){(1+3*i+j)*NzDmaSpacing,NzDmaRawBytes};
            f->frame[j]=calloc(1,NzDmaRawBytes);assert(f->frame[j]);
        }
        uint64_t lease=nz_reserve(&paths,i,i?aux:NzWide,1u<<i,plan.frames+i*3,3);
        assert(lease);
        f->hw=(struct NezhaCamera1080Io){f,write_reg,write_reg};
        f->csid=(struct NezhaCameraRegisterIo){.context=f,.wait_ms=never_wait};
        f->mem=(struct NezhaCameraFrameMemoryIo){f,acquire,give_back,fault,next};
        f->io=(struct NezhaCameraMainCaptureIo){.camss=&f->hw,.rear=&domain,.receiver=i};
        f->cap=(struct NezhaCameraMainCapture){.receiver=i,.rear=&domain,.receiver_io=&f->hw,
            .layout=paths.paths[i].rdi,.rdi_started=true,.stream_may_be_on=true,
            .queued_count=2,.queued={0,1},.ready_frames=4};
        domain.owner[i]=&f->cap;
        delivery.source[i]=(struct NzRearSource){&f->io,&f->cap,&f->csid,&f->mem,lease};
    }
    uint64_t old=0;
    assert(nz_first_frame(&paths,1,1,1,NzDmaRawBytes) && nz_publish(&paths,1,&old));
    rx[0].cap.completed_frames=1;
    assert(nz_handoff_open(&hand,&paths,0x1c,1));
    select_lens(aux,10);
    push_frame(0,12);push_frame(1,11);
    assert(nz_rear_service(&delivery)==1 && !delivery.failed_mask && hand.route.requested==2);
    ae=true;want=false;push_frame(0,13);push_frame(1,14);
    assert(!nz_rear_service(&delivery) && rx[0].returns==2 && rx[1].returns==2);
    want=true;cancel=true;push_frame(0,16);push_frame(1,15);
    assert(nz_rear_service(&delivery)==1 && hand.route.lens==NzWide && rejects==1);
    cancel=false;
    for(unsigned i=0;i<120;i++) {
        uint64_t t=20+4*i;
        select_lens(aux,t);push_frame(0,t+1);push_frame(1,t+1);
        assert(nz_rear_service(&delivery)==2 && hand.route.lens==aux);
        select_lens(NzWide,t+2);push_frame(0,t+3);push_frame(1,t+3);
        assert(nz_rear_service(&delivery)==1 && hand.route.lens==NzWide);
    }
    assert(rx[0].returns==243 && rx[1].returns==243 && !delivery.failed_mask && commits==242);
    inject=true;
    push_frame(0,505);push_frame(1,504);
    assert(nz_rear_service(&delivery)==1 && !delivery.failed_mask);
    assert(!delivery.service_copy && !delivery.copy_source && !rx[0].held && !rx[1].held);
    select_lens(aux,510);
    push_frame(0,512);push_frame(1,511);
    if(mode==0) rx[1].fail_return=true;
    if(mode==1) rx[1].event.consumed_address=rx[0].event.consumed_address;
    if(mode==2) rx[1].fault=true;
    if(mode==3) delivery.source[1].lease++;
    if(mode==4) delivery.source[1].memory=&rx[0].mem;
    unsigned shown=nz_rear_service(&delivery);
    assert(shown==((mode==2 || mode==4)?0u:1u));
    assert(hand.route.lens==NzWide && !staged && delivery.failed_mask==((mode==2 || mode==4)?3u:2u));
    if (!mode) assert(rejects==2 && rx[1].held);
    for(unsigned i=0;i<2;i++)for(unsigned j=0;j<3;j++)free(rx[i].frame[j]);
}
int main(void)
{
    for(aux=NzUltra;aux<=NzTele;aux++) for(unsigned m=0;m<5;m++) trial(m);
    puts("PASS 2400 paired RDI handoffs with real frame ownership, AE gating, backpressure, cancellation, faults and stale path rejection");
}
