/* SPDX-License-Identifier: MIT */
#include "NezhaCameraFrameProbe.h"
#include "NezhaCameraRearDelivery.h"
#include "NezhaCameraFrameMarker.h"
#include "NezhaCameraIrqQueue.h"

static bool sample(const uint8_t *frame, const struct NezhaCameraRdi1080 *rdi, uint32_t *digest)
{
    uint32_t hash = 2166136261u;
    const uint32_t stride = rdi->layout.stride;
    const uint32_t bytes = rdi->layout.frame_bytes;
    const uint32_t height = rdi->layout.height;
    const uint32_t width = rdi->layout.packed_line_bytes;
    if (!frame || width < 64 || stride < width || height < 4 || bytes / stride < height) {
        return false;
    }
    for (unsigned row = 0; row < 4; ++row) {
        const uint8_t *line = frame + nezha_camera_frame_marker_offset(&rdi->layout, row);
        bool changed = false, nonzero = false;
        for (unsigned i = 0; i < 64; ++i) {
            changed |= line[i] != 0xa5;
            nonzero |= line[i] != 0;
            hash = (hash ^ line[i]) * 16777619u;
        }
        if (!changed || !nonzero) {
            return false;
        }
    }
    *digest = hash;
    return true;
}

enum NezhaCameraFrameStatus nezha_camera_frame_consume(
    const struct NezhaCameraMainCaptureIo *io, struct NezhaCameraMainCapture *capture,
    const struct NezhaCameraRegisterIo *csid, const struct NezhaCameraFrameMemoryIo *memory,
    const struct NezhaCameraFrameConsumer *consumer, unsigned budget_ms)
{
    if (!io || !capture || !capture->rdi_started || !capture->stream_may_be_on ||
        !csid || !csid->wait_ms || !memory || !memory->next_event || !memory->acquire ||
        !memory->return_frame || !memory->fault || !consumer || !consumer->continuing ||
        !consumer->deliver || budget_ms > 3000) return NezhaFramesInvalid;
    const unsigned attempts=budget_ms ? budget_ms+1u:NezhaCameraIrqSlots;
    unsigned drained=0;
    for (unsigned ms=0;ms<attempts;++ms) {
        if (!consumer->continuing(consumer->context)) return NezhaFramesOk;
        if (memory->fault(memory->context)) return NezhaFramesSmmu;
        struct NezhaCamera1080Events event;
        if (!memory->next_event(memory->context,&event)) return NezhaFramesIo;
        if (event.buffer_done) {
            if (!event.completed_time || capture->completed_frames==UINT32_MAX) return NezhaFramesSequence;
            unsigned index;
            if (!nezha_camera_main_capture_complete_frame(capture,&event,&index)) return NezhaFramesSequence;
            if (capture->layout.frame_count == NezhaCameraRdi1080MaxFrames &&
                !nezha_camera_main_capture_queue_spare(io,capture)) {
                /* No CPU/cache acquisition happened. The original teardown
                 * must still stop and drain the remaining queued mappings. */
                (void)nezha_camera_main_capture_release_frame(io,capture,index,false);
                return NezhaFramesSequence;
            }
            uint8_t *frame=memory->acquire(memory->context,index);
            if (!frame) {
                (void)nezha_camera_main_capture_release_frame(io,capture,index,false);
                return NezhaFramesCache;
            }
            uint32_t digest;
            const bool changed=sample(frame,&capture->layout,&digest);
            const bool delivered=changed && consumer->deliver(consumer->context,&capture->layout.layout,
                frame,capture->layout.layout.frame_bytes,event.completed_time,capture->completed_frames);
            const bool requeue=delivered && consumer->continuing(consumer->context);
            if (requeue) {
                for (unsigned row=0;row<4;++row) {
                    uint8_t *line=frame+nezha_camera_frame_marker_offset(&capture->layout.layout,row);
                    for (unsigned i=0;i<64;++i) line[i]=0xa5;
                }
            }
            if (!memory->return_frame(memory->context,index,requeue)) return NezhaFramesCache;
            if (!nezha_camera_main_capture_release_frame(io,capture,index,requeue)) return NezhaFramesSequence;
            return !changed ? NezhaFramesUnwritten : !delivered ? NezhaFramesIo : NezhaFramesOk;
        }
        const bool queued=event.top_irq || event.rx_irq || event.rdi0_irq || event.buffer_irq ||
            event.updated || event.start_of_frame || event.end_of_frame;
        if (!budget_ms) {
            if (!queued)
                return NezhaFramesOk;
        } else if (queued && ++drained<NezhaCameraIrqSlots) {
            /* These events were already read and ACKed by the sole IRQ
             * owner. Drain its bounded queue before sleeping; a SOF/RUP
             * notice cannot postpone an already queued BUF_DONE. An
             * endless producer still consumes the caller's wait budget. */
            --ms;
        } else {
            drained=0;
            if (ms<budget_ms) csid->wait_ms(csid->context,1);
        }
    }
    return budget_ms ? NezhaFramesTimeout:NezhaFramesOk;
}

enum NezhaCameraFrameStatus nezha_camera_frame_recycle_during_copy(
    const struct NezhaCameraMainCaptureIo *io, struct NezhaCameraMainCapture *capture,
    const struct NezhaCameraFrameMemoryIo *memory, const struct NezhaCameraFrameConsumer *consumer,
    unsigned held_buffer,
    unsigned *recycled_frames)
{
    if (!io || !capture || !memory || !memory->next_event || !memory->fault ||
        !memory->acquire || !memory->return_frame || !consumer || !consumer->continuing || !recycled_frames ||
        held_buffer >= NezhaCameraRdi1080MaxFrames ||
        capture->layout.frame_count != NezhaCameraRdi1080MaxFrames ||
        !capture->rdi_started || !capture->stream_may_be_on || !nz_capture_mapped(capture) ||
        capture->cpu_frames != (1u << held_buffer) || capture->queued_count != 2 ||
        capture->ready_frames || capture->queued[0] >= NezhaCameraRdi1080MaxFrames ||
        capture->queued[1] >= NezhaCameraRdi1080MaxFrames ||
        capture->queued[0] == capture->queued[1] ||
        capture->queued[0] == held_buffer || capture->queued[1] == held_buffer)
        return NezhaFramesInvalid;
    *recycled_frames = 0;
    for (unsigned drained = 0; drained < NezhaCameraIrqSlots; ++drained) {
        if (!consumer->continuing(consumer->context)) return NezhaFramesOk;
        if (memory->fault(memory->context)) return NezhaFramesSmmu;
        struct NezhaCamera1080Events event;
        if (!memory->next_event(memory->context, &event)) return NezhaFramesIo;
        if (!event.buffer_done) {
            if (!event.top_irq && !event.rx_irq && !event.rdi0_irq && !event.buffer_irq &&
                !event.updated && !event.start_of_frame && !event.end_of_frame) return NezhaFramesOk;
            continue;
        }
        if (!event.completed_time || capture->completed_frames == UINT32_MAX) return NezhaFramesSequence;
        unsigned index;
        if (!nezha_camera_main_capture_complete_frame(capture, &event, &index)) return NezhaFramesSequence;
        uint8_t *frame = memory->acquire(memory->context, index);
        if (!frame) {
            (void)nezha_camera_main_capture_release_frame(io, capture, index, false);
            return NezhaFramesCache;
        }
        uint32_t digest;
        const bool changed = sample(frame, &capture->layout, &digest);
        if (changed) {
            for (unsigned row = 0; row < NezhaCameraFrameMarkerRows; ++row) {
                uint8_t *line = frame + nezha_camera_frame_marker_offset(&capture->layout.layout, row);
                for (unsigned i = 0; i < NezhaCameraFrameMarkerBytes; ++i) line[i] = 0xa5;
            }
        }
        const bool requeue = changed && consumer->continuing(consumer->context);
        if (!memory->return_frame(memory->context, index, requeue)) return NezhaFramesCache;
        if (!changed) {
            (void)nezha_camera_main_capture_release_frame(io, capture, index, false);
            return NezhaFramesUnwritten;
        }
        if (!requeue || !consumer->continuing(consumer->context)) {
            (void)nezha_camera_main_capture_release_frame(io, capture, index, false);
            return NezhaFramesOk;
        }
        if (!nezha_camera_main_capture_recycle_while_copying(io, capture, index, held_buffer))
            return NezhaFramesSequence;
        ++*recycled_frames;
    }
    return NezhaFramesOk;
}

enum NezhaCameraFrameStatus nezha_camera_frame_probe(
    const struct NezhaCameraMainCaptureIo *io, struct NezhaCameraMainCapture *capture,
    const struct NezhaCameraRegisterIo *csid, const struct NezhaCameraRegisterIo *vfe,
    const struct NezhaCameraFrameMemoryIo *memory, unsigned target, unsigned budget_ms,
    struct NezhaCameraFrameResult *result)
{
    if (!io || !capture || !capture->rdi_started || !capture->stream_may_be_on ||
        !csid || !csid->wait_ms || !vfe || !memory || !memory->acquire ||
        !memory->return_frame || !memory->fault || target < 1 || target > 20 ||
        !budget_ms || budget_ms > 3000 || !result) {
        return NezhaFramesInvalid;
    }
    *result = (struct NezhaCameraFrameResult){0};
    for (unsigned ms = 0; ms <= budget_ms; ++ms) {
        result->fault = memory->fault(memory->context);
        if (result->fault) {
            return NezhaFramesSmmu;
        }
        struct NezhaCamera1080Events events;
        const bool received = memory->next_event ? memory->next_event(memory->context, &events) :
            nezha_camera1080_take_rdi0_events(csid, vfe, &events);
        if (!received) {
            return NezhaFramesIo;
        }
        result->updated += events.updated;
        result->sof += events.start_of_frame;
        result->eof += events.end_of_frame;
        result->last_rx |= events.rx_irq;
        result->last_rdi |= events.rdi0_irq;
        result->last_buffer |= events.buffer_irq;
        if (events.buffer_done) {
            result->last_address = events.consumed_address;
            unsigned buffer;
            if (!nezha_camera_main_capture_complete_frame(capture, &events, &buffer)) {
                return NezhaFramesSequence;
            }
            if (capture->layout.frame_count == NezhaCameraRdi1080MaxFrames &&
                !nezha_camera_main_capture_queue_spare(io,capture)) {
                (void)nezha_camera_main_capture_release_frame(io,capture,buffer,false);
                return NezhaFramesSequence;
            }
            uint8_t *frame = memory->acquire(memory->context, buffer);
            if (!frame) {
                (void)nezha_camera_main_capture_release_frame(io, capture, buffer, false);
                return NezhaFramesCache;
            }
            const bool changed = sample(frame, &capture->layout, &result->sample_digest[buffer]);
            result->sampled[buffer] |= changed;
            result->frames += changed;
            const bool requeue = changed && result->frames < target;
            if (requeue) {
                for (unsigned row = 0; row < 4; ++row) {
                    uint8_t *line = frame + nezha_camera_frame_marker_offset(&capture->layout.layout, row);
                    for (unsigned i = 0; i < 64; ++i) line[i] = 0xa5;
                }
            }
            if (!memory->return_frame(memory->context, buffer, requeue)) {
                /* A failed publication keeps the native CPU claim. The
                 * caller must stop and resolve it before freeing memory. */
                return NezhaFramesCache;
            }
            if (!nezha_camera_main_capture_release_frame(io, capture, buffer, requeue)) {
                (void)nezha_camera_main_capture_release_frame(io, capture, buffer, false);
                return NezhaFramesSequence;
            }
            if (!changed) {
                return NezhaFramesUnwritten;
            }
            if (result->frames == target) {
                result->final_buffer = buffer;
                return result->updated && result->sof && result->eof ? NezhaFramesOk : NezhaFramesSequence;
            }
        }
        if (ms < budget_ms) {
            csid->wait_ms(csid->context, 1);
        }
    }
    return NezhaFramesTimeout;
}


struct NzDispatch {
    struct NzRearDelivery *pair;
    unsigned index;
    bool staged,skip;
    struct NzReadyFrame frame;
};
static bool rear_continues(void *context)
{
    struct NzDispatch *d=context;
    const struct NzRearOutput *out=d->pair->out;
    return out->running(out->context);
}
static bool rear_service_copy(struct NzRearDelivery *,const uint8_t *);
static bool rear_copy(void *context,const struct NezhaCameraRaw10Layout *layout,
    const uint8_t *raw,size_t bytes,uint64_t stamp,uint32_t sequence)
{
    struct NzDispatch *d=context;
    struct NzRearDelivery *pair=d->pair;
    struct NzHandoff *h=pair->selection;
    struct NzPath *path=&pair->paths->paths[d->index];
    const struct NzRearOutput *out=pair->out;
    const uint64_t lease=pair->source[d->index].lease;
    if (!lease || lease!=path->token || path->rdi.layout.width!=layout->width ||
        path->rdi.layout.height!=layout->height || path->rdi.layout.stride!=layout->stride ||
        path->rdi.layout.frame_bytes!=bytes) return false;
    /* Ignore a stale completion, but still return its DMA buffer.
     * Every off-screen path must keep replenishing the hardware FIFO. */
    if (d->skip || stamp<=h->published_time || !out->wanted(out->context)) return true;
    const bool active=pair->paths->live==lease;
    if (!active && (!h->route.requested || h->expected_path!=lease ||
        h->route.target!=path->lens || stamp<=h->selected_after)) return true;
    d->frame=(struct NzReadyFrame){lease,sequence,stamp,
        active?h->route.active:h->route.requested,(uint32_t)bytes,
        out->exposure(out->context,path->lens,lease,sequence)};
    if (!active && !d->frame.exposure_confirmed) return true;
    pair->service_copy=rear_service_copy;
    pair->copy_source=raw;
    pair->copy_slot=d->index;
    d->staged=out->stage(out->context,path->lens,&d->frame,layout,raw);
    pair->service_copy=NULL;
    pair->copy_source=NULL;
    return d->staged;
}
static bool rear_source_valid(struct NzRearDelivery *p,unsigned i)
{
    const struct NzRearSource *s=&p->source[i];
    const struct NzPath *path=&p->paths->paths[i];
    if (!s->io || !s->capture || !s->memory || !s->csid || !s->lease ||
        s->lease!=path->token || ((i==0)!=(path->lens==NzWide)) ||
        (i && path->lens!=NzUltra && path->lens!=NzTele) ||
        !s->io->rear || s->capture->rear!=s->io->rear || s->capture->receiver!=i ||
        s->io->receiver!=i || s->io->camss!=s->capture->receiver_io ||
        !nz_capture_mapped(s->capture) || s->capture->layout.frame_count!=3 ||
        s->capture->layout.frame_count!=path->rdi.frame_count) return false;
    for(unsigned j=0;j<3;j++) if (s->capture->layout.image_address[j]!=path->rdi.image_address[j]) return false;
    return true;
}
static void rear_failure(struct NzRearDelivery *p,unsigned i,enum NezhaCameraFrameStatus status)
{
    if (!(p->failed_mask&(1u<<i))) p->status[i]=status;
    p->failed_mask|=1u<<i;
    if (status==NezhaFramesSmmu) {
        p->failed_mask=3;p->status[0]=p->status[1]=NezhaFramesSmmu;
    }
    if (p->selection->expected_path==p->source[i].lease || p->failed_mask==3)
        (void)nz_handoff_cancel(p->selection,p->selection->route.requested);
}

static bool rear_service_copy(struct NzRearDelivery *p,const uint8_t *source)
{
    if (!p || !p->busy || !source || source!=p->copy_source || p->copy_slot>1 ||
        p->service_copy!=rear_service_copy || !p->out->running(p->out->context)) return false;
    for (unsigned pass=0;pass<2;pass++) {
        unsigned i=p->copy_slot^pass;
        if (p->failed_mask&(1u<<i)) continue;
        struct NzRearSource *src=&p->source[i];
        struct NzDispatch d={.pair=p,.index=i,.skip=true};
        const struct NezhaCameraFrameConsumer consumer={&d,rear_continues,rear_copy};
        if (!rear_source_valid(p,i)) {
            rear_failure(p,i,NezhaFramesInvalid);continue;
        }
        struct NezhaCameraMainCapture *cap=src->capture;
        enum NezhaCameraFrameStatus status;
        unsigned recycled=0;
        if (!pass) {
            unsigned held=0;
            while (held<3 && cap->cpu_frames!=(1u<<held)) ++held;
            status=nezha_camera_frame_recycle_during_copy(src->io,cap,src->memory,&consumer,held,&recycled);
        } else {
            const uint32_t before=cap->completed_frames;
            status=nezha_camera_frame_consume(src->io,cap,src->csid,src->memory,&consumer,0);
            if (status==NezhaFramesOk) recycled=cap->completed_frames-before;
        }
        if (status!=NezhaFramesOk) rear_failure(p,i,status);
        else p->recycled[i]+=recycled;
    }
    return !(p->failed_mask&(1u<<p->copy_slot)) && p->out->running(p->out->context);
}

unsigned nz_rear_service(struct NzRearDelivery *p)
{
    if (!p || p->busy || !p->paths || !p->selection || !p->out ||
        !p->out->running || !p->out->wanted || !p->out->exposure || !p->out->stage ||
        !p->out->finish || !p->paths->live || !p->selection->route.active) return 0;
    if (p->source[0].memory && p->source[1].memory &&
        (p->source[0].memory->context==p->source[1].memory->context ||
         (p->source[0].io && p->source[1].io && p->source[0].io->rear!=p->source[1].io->rear))) {
        p->failed_mask=3;
        p->status[0]=p->status[1]=NezhaFramesInvalid;
        return 0;
    }
    p->busy=true;
    unsigned published=0;
    const unsigned first=p->selection->route.requested ?
        (p->selection->route.target==NzWide?0u:1u) : (p->selection->route.lens==NzWide?0u:1u);
    for (unsigned pass=0;pass<2;pass++) {
        const unsigned i=first^pass;
        struct NzRearSource *src=&p->source[i];
        if (p->failed_mask&(1u<<i)) continue;
        struct NzDispatch d={.pair=p,.index=i,.skip=published!=0};
        const struct NezhaCameraFrameConsumer client={&d,rear_continues,rear_copy};
        if (!rear_continues(&d)) break;
        enum NezhaCameraFrameStatus status=rear_source_valid(p,i)?
            nezha_camera_frame_consume(src->io,src->capture,src->csid,src->memory,&client,0):NezhaFramesInvalid;
        if (status!=NezhaFramesOk) rear_failure(p,i,status);
        if (!d.staged) continue;
        /* Never expose a new epoch if release of the underlying DMA
         * mapping failed or the selection changed during the copy. */
        uint64_t old=0;
        const bool commit=!(p->failed_mask&(1u<<i));
        bool accepted=commit && rear_continues(&d) && src->lease==d.frame.lease &&
            (p->out->publish ?
                p->out->publish(p->out->context,p->selection,p->paths,i,&d.frame) :
                nz_handoff_publish(p->selection,p->paths,i,&d.frame,&old));
        p->out->finish(p->out->context,accepted);
        if (accepted) published=1u<<i;
    }
    p->busy=false;
    return published;
}
