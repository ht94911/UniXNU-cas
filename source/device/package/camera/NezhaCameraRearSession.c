/* SPDX-License-Identifier: MIT */
#include "NezhaCameraRearSession.h"

static bool next_event(void *context,struct NezhaCamera1080Events *event)
{
    struct NzRearChannel *c=context;
    return nezha_camera_native_irq_next(c->irq,event);
}
static uint32_t fault(void *context)
{
    struct NzRearChannel *c=context;
    return nezha_camera_native_smmu_fault(c->domain);
}
static uint8_t *acquire(void *context,unsigned index)
{
    struct NzRearChannel *c=context;
    return (uint8_t *)nezha_camera_native_memory_acquire(c->pool,index);
}
static bool give_back(void *context,unsigned index,bool queue)
{
    struct NzRearChannel *c=context;
    return queue?nezha_camera_native_memory_publish(c->pool,index):
                 nezha_camera_native_memory_drop(c->pool,index);
}

static bool bind_slot(struct NzRearSession *s,unsigned i,struct NzRearDomain *d,
    struct NezhaCameraNativeSmmu *domain,const struct NzRearInput *input)
{
    const struct NezhaCameraMainCaptureIo *io=input->io;
    struct NezhaCameraMainCapture *cap=input->capture;
    if (!io || !cap || io->rear!=d || cap->rear!=d || io->receiver!=i || cap->receiver!=i ||
        !nz_capture_mapped(cap) || !cap->rdi_started || !cap->stream_may_be_on ||
        cap->uses_tpg || cap->cpu_frames || cap->queued_count!=2 || cap->layout.frame_count!=3 ||
        cap->receiver_io!=io->camss || !io->camss || !input->csid || !input->csid->wait_ms ||
        !input->irq || nezha_camera_native_irq_fault(input->irq)) return false;
    enum NzLens lens=NzWide;
    if (i==1) {
        if (!io->secondary || io->secondary!=cap->secondary || !io->secondary->module ||
            !io->secondary->streaming || io->secondary->needs_reset || !io->secondary_bus ||
            io->secondary_bus!=cap->secondary_bus) return false;
        lens=io->secondary->module->lens;
        if ((lens!=NzUltra && lens!=NzTele) || io->secondary->module!=nz_module(lens)) return false;
    } else if (io->secondary || cap->secondary) return false;
    const struct NezhaCameraDmaPlan *plan=nz_rear_memory_buffers(s->pool,i);
    if (!plan || plan->frame_count!=3) return false;
    const uint64_t id=nz_reserve(&s->paths,i,lens,1u<<i,plan->frames,3);
    if (!id) return false;
    const struct NezhaCameraRdi1080 *expected=&s->paths.paths[i].rdi;
    if (cap->layout.layout.stride!=expected->layout.stride ||
        cap->layout.layout.frame_bytes!=expected->layout.frame_bytes) return false;
    for (unsigned j=0;j<3;j++)
        if (cap->layout.image_address[j]!=expected->image_address[j]) return false;
    struct NzRearChannel *c=&s->channel[i];
    c->pool=nz_rear_memory_path(s->pool,i);
    if (!c->pool) return false;
    c->domain=domain;c->irq=input->irq;
    c->frames=(struct NezhaCameraFrameMemoryIo){c,acquire,give_back,fault,next_event};
    s->delivery.source[i]=(struct NzRearSource){io,cap,input->csid,&c->frames,id};
    return true;
}
static void clear_pair(struct NzRearSession *s)
{
    /* A repeated bind of the same storage cannot reuse an old lease. */
    const uint64_t generation=s->paths.generation;
    *s=(struct NzRearSession){0};
    s->paths.generation=generation;
}
bool nz_rear_bind(struct NzRearSession *s,struct NzRearMemory *pool,
    struct NezhaCameraNativeSmmu *domain,const struct NzRearPreview *preview,
    const struct NzRearInput in[2],uint32_t seq,uint64_t ticks)
{
    if (!s || s->bound || s->pool || !pool || !domain || !seq || !ticks || !in || !preview ||
        !preview->begin || !preview->sync || !preview->end || !preview->readback || !preview->focus ||
        in[0].irq==in[1].irq || !in[0].csid || !in[1].csid ||
        in[0].csid->context==in[1].csid->context || nezha_camera_native_smmu_fault(domain)) return false;
    struct NzRearDomain *d=nz_rear_memory_domain(pool);
    if (!d || d->retiring || d->failed || !d->plan || d->plan->paths!=2 ||
        d->lock_owner!=domain || !d->context || d->context!=nezha_camera_native_smmu_context(domain) ||
        d->context->lower_tables!=&d->plan->tables || d->io!=nezha_camera_native_smmu_io(domain) ||
        !in[0].capture || in[0].capture->completed_frames<seq) return false;
    s->pool=pool;
    s->client=preview;
    s->delivery.paths=&s->paths;
    s->delivery.selection=&s->handoff;
    uint64_t old=0;
    if (!bind_slot(s,0,d,domain,in) || !bind_slot(s,1,d,domain,in+1) ||
        s->channel[0].pool==s->channel[1].pool ||
        !nz_first_frame(&s->paths,s->delivery.source[0].lease,seq,ticks,
             in[0].capture->layout.layout.frame_bytes) ||
        !nz_publish(&s->paths,s->delivery.source[0].lease,&old) || old ||
        !preview->begin(&s->delivery)) {
        clear_pair(s);
        return false;
    }
    s->bound=true;
    return true;
}

bool nz_rear_poll(struct NzRearSession *s,unsigned *published)
{
    if (!published) return false;
    *published=0;
    if (!s || !s->bound || s->delivery.busy || !s->client || !s->delivery.out ||
        !s->client->sync(&s->delivery) || !s->delivery.out->running(s->delivery.out->context)) return false;
    *published=nz_rear_service(&s->delivery);
    if (*published) s->last_shown=*published;
    /* A failed path stays pinned. The coordinator acknowledges a full
     * physical drain before it can be reused or replaced. */
    return !s->delivery.failed_mask;
}

bool nz_rear_unbind(struct NzRearSession *s)
{
    if (!s || !s->bound || s->delivery.busy || !s->client || !s->client->end(&s->delivery)) return false;
    clear_pair(s);
    return true;
}
