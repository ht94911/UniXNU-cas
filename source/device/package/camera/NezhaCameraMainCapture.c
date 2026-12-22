/* SPDX-License-Identifier: MIT */
#include "NezhaCameraMainCapture.h"

static bool valid_dma_owner(const struct NezhaCameraMainCaptureIo *io)
{
    return (io->dma_enter == NULL) == (io->dma_leave == NULL);
}

static unsigned frame_count(const struct NezhaCameraMainCapture *capture)
{
    return capture->layout.frame_count ? capture->layout.frame_count : NezhaCameraRdi1080QueuedFrames;
}

static bool owns_receiver(const struct NezhaCameraMainCaptureIo *io,
    const struct NezhaCameraMainCapture *cap)
{
    if (!cap->rear) return !io || !io->rear;
    const struct NzRearDomain *d=cap->rear;
    return io && io->rear==d && io->receiver==cap->receiver && io->camss==cap->receiver_io &&
        io->smmu==d->io && io->dma_owner==d->lock_owner && io->dma_enter==d->lock &&
        io->dma_leave==d->unlock && cap->receiver<NzDmaMaxReceivers && d->owner[cap->receiver]==cap;
}

static bool rear_matches(const struct NezhaCameraMainCaptureIo *io,
    const struct NezhaCameraDmaPlan *buffers,const ArmSmmu4KContextConfig *ctx,
    const struct NezhaCameraMainMode *mode,unsigned slot,unsigned bank)
{
    const struct NzRearDomain *d=io->rear;
    if (!d) return ctx->lower_tables==&buffers->tables;
    if (!d->plan || d->failed || d->retiring || d->plan->paths<2 || d->plan->paths>NzDmaMaxReceivers ||
        io->receiver>=d->plan->paths || d->owner[io->receiver] || d->context!=ctx ||
        d->slot!=slot || d->bank!=bank || d->io!=io->smmu || !ctx->lower ||
        ctx->lower_tables!=&d->plan->tables || !ctx->lower_tables->table_pages ||
        ctx->lower->table_physical!=ctx->lower_tables->root_physical ||
        buffers->frame_count!=NezhaCameraRdi1080MaxFrames || mode->height!=3072 ||
        mode->input.source==NezhaCamera1080Tpg || !io->dma_enter || !io->dma_leave)
        return false;
    if (io->dma_owner!=d->lock_owner || io->dma_enter!=d->lock || io->dma_leave!=d->unlock ||
        !io->camss->context || !ctx->lower_tables->leaf_pages || ctx->lower->input_bits!=32 ||
        ctx->lower_tables->leaf_pages!=(size_t)d->plan->paths*NezhaCameraRdi1080MaxFrames*(NzDmaRawBytes/4096))
        return false;
    for (unsigned i=0;i<NzDmaMaxReceivers;i++) {
        const struct NezhaCameraMainCapture *other=d->owner[i];
        if (!other) continue;
        if (!nz_capture_mapped(other) || !other->receiver_io ||
            other->receiver_io->context==io->camss->context) return false;
    }
    const struct NzModule *m=io->secondary?io->secondary->module:nz_module(NzWide);
    if (!m || m->lens==NzFront || (io->receiver==0)!=(m->lens==NzWide) ||
        (m->lens!=NzWide && !io->secondary_bus) ||
        (d->plan->paths==3 && io->receiver && (io->receiver==1)!=(m->lens==NzUltra)) ||
        mode->width!=m->width || mode->expected_identity!=m->chip ||
        mode->input.index!=m->input.index || mode->input.source!=m->input.source) return false;
    for (unsigned i=0;i<NezhaCameraRdi1080MaxFrames;i++) {
        const unsigned n=io->receiver*NezhaCameraRdi1080MaxFrames+i;
        const struct NezhaCameraFrameMapping *f=&d->plan->frames[n];
        if (f->iova!=(n+1u)*NzDmaSpacing || f->mapped_bytes!=NzDmaRawBytes ||
            buffers->frames[i].iova!=f->iova || buffers->frames[i].mapped_bytes!=f->mapped_bytes)
            return false;
    }
    return true;
}

static ArmSmmu4KStatus join_rear(const struct NezhaCameraMainCaptureIo *io,
    struct NezhaCameraMainCapture *cap,unsigned budget)
{
    struct NzRearDomain *d=io->rear;
    bool first=true;
    for (unsigned i=0;i<NzDmaMaxReceivers;i++) {
        if (d->owner[i]==cap) return ArmSmmu4KBusy;
        if (d->owner[i]) first=false;
    }
    if (d->failed || d->owner[io->receiver]) return ArmSmmu4KBusy;
    if (first) {
        ArmSmmu4KStatus rc=nezha_camera_attach_ife_dma(d->io,d->slot,d->bank,d->context,
            budget,&d->attachment,&cap->dma_readback);
        if (rc!=ArmSmmu4KSuccess) {
            if (d->attachment.context_active || d->attachment.needs_hardware_recovery ||
                d->attachment.stream.attempted) d->failed=true;
            return rc;
        }
    }
    const struct NezhaCameraDmaAttachment *a=&d->attachment;
    if (!a->context_active || a->needs_hardware_recovery || a->bank!=d->bank ||
        a->stream.poisoned || !a->stream.attached || a->stream.count!=1 ||
        a->stream.bank!=d->bank || a->stream.streams[0].slot!=d->slot ||
        a->stream.streams[0].sid!=NezhaCameraIfeSid) {
        d->failed=true;
        return ArmSmmu4KStateMismatch;
    }
    d->owner[io->receiver]=cap;
    cap->rear=d;cap->receiver=io->receiver;cap->receiver_io=io->camss;
    return ArmSmmu4KSuccess;
}

static ArmSmmu4KStatus leave_rear(const struct NezhaCameraMainCaptureIo *io,
    struct NezhaCameraMainCapture *cap,const ArmSmmu4KContextConfig *context,unsigned budget)
{
    struct NzRearDomain *d=cap->rear;
    if (!d || io->rear!=d || d->context!=context || d->io!=io->smmu ||
        io->receiver!=cap->receiver || !nz_capture_mapped(cap)) return ArmSmmu4KStateMismatch;
    bool last=true;
    for (unsigned i=0;i<NzDmaMaxReceivers;i++) if (i!=cap->receiver && d->owner[i]) last=false;
    if (last) {
        ArmSmmu4KStatus rc=nezha_camera_detach_ife_dma(d->io,context,budget,&d->attachment,&cap->dma_readback);
        if (rc!=ArmSmmu4KSuccess) {d->failed=true;return rc;}
    }
    d->owner[cap->receiver]=NULL;
    cap->rear=NULL;cap->receiver=0;cap->receiver_io=NULL;
    return ArmSmmu4KSuccess;
}

bool nezha_camera_main_capture_start(const struct NezhaCameraMainCaptureIo *io,
    const struct NezhaCameraMainMode *mode, const struct NezhaCameraDmaPlan *buffers,
    const ArmSmmu4KContextConfig *context, unsigned slot, unsigned bank,
    unsigned poll_budget, struct NezhaCameraMainCapture *capture)
{
    struct NezhaCameraRdi1080 layout;
    if (io == NULL || io->camss == NULL || io->smmu == NULL || !valid_dma_owner(io) ||
        mode == NULL || buffers == NULL ||
        context == NULL || !rear_matches(io,buffers,context,mode,slot,bank) || capture == NULL ||
        capture->rear || capture->dma.context_active || capture->dma.needs_hardware_recovery ||
        capture->stage != NezhaCaptureIdle ||
        !nezha_camera_rdi1080_pool_layout(mode->width, mode->height, buffers->frames,
            buffers->frame_count ? buffers->frame_count : NezhaCameraRdi1080QueuedFrames, &layout)) {
        return false;
    }

    capture->uses_tpg = mode->input.source == NezhaCamera1080Tpg;
    if (io->secondary || io->secondary_bus) {
        struct NzSensor *sensor=io->secondary;
        const struct NzModule *m=sensor?sensor->module:NULL;
        if (!m || !io->secondary_bus || m!=nz_module(m->lens) || m->lens==NzWide ||
            sensor->needs_reset || !sensor->standby || sensor->streaming ||
            mode->expected_identity!=m->chip || mode->width!=m->width ||
            mode->height!=m->height || mode->input.source!=m->input.source ||
            mode->input.index!=m->input.index || mode->input.lane_count!=m->input.lane_count ||
            mode->input.epd_mode!=m->input.epd_mode || mode->standby_count ||
            io->standby_controls || capture->uses_tpg) return false;
        for (unsigned i=0;i<m->input.lane_count;++i)
            if (mode->input.lanes[i]!=m->input.lanes[i]) return false;
        capture->secondary=sensor;
        capture->secondary_bus=io->secondary_bus;
        capture->stage=NezhaCaptureStandby;
    } else if (capture->uses_tpg) {
        if (io->tpg == NULL || mode->input.index >= 3 || mode->width != 640 || mode->height != 480) {
            return false;
        }
    } else {
        if (io->cci == NULL || mode->expected_identity == 0 ||
            (mode->input.source != NezhaCamera1080Dphy && mode->input.source != NezhaCamera1080Cphy)) {
            return false;
        }
        capture->stage = NezhaCaptureIdentity;
        capture->sensor_status = nezha_camera_ovx10500u_read_identity(io->cci, &capture->identity);
        capture->sensor_transfer = capture->identity.transfer;
        const uint16_t chip = (uint16_t)((uint16_t)capture->identity.bytes[0] << 8) |
            capture->identity.bytes[1];
        if (capture->sensor_status != NezhaCciOk || chip != mode->expected_identity) {
            return false;
        }

        capture->stage = NezhaCaptureStandby;
        if (io->resume_table) {
            capture->applied_writes=0;
            if (chip!=NezhaCameraOvx10500uId || mode->width!=4096 || mode->height!=3072 ||
                !io->standby_controls || !io->fast_table || !mode->standby_count || !mode->standby)
                return false;
        } else {
            struct NzCciTableClock timing={0};
            if (io->fast_table && (chip!=NezhaCameraOvx10500uId ||
                !nz_cci_table_start(&timing,io->cci,1,&capture->sensor_transfer))) {
                capture->sensor_status=NezhaCciIoError;
                return false;
            }
            capture->sensor_status = nezha_camera_ovx10500u_apply_mode(io->cci, mode->standby,
                mode->standby_count, io->cci_queue_words, &capture->applied_writes, &capture->sensor_transfer);
            if (io->fast_table && !nz_cci_table_finish(&timing,&capture->sensor_transfer) &&
                capture->sensor_status==NezhaCciOk) capture->sensor_status=NezhaCciIoError;
            if (capture->sensor_status != NezhaCciOk) {
                return false;
            }
        }
        if (io->standby_controls != NULL) {
            struct NezhaCameraStandbyControls *initial = io->standby_controls;
            initial->attempted = true;
            initial->status = nezha_camera_ovx10500u_read_controls(io->cci, &initial->sample);
            capture->sensor_status = initial->status;
            capture->sensor_transfer = initial->sample.transfer;
            if (initial->status != NezhaCciOk) {
                return false;
            }
        }
    }

    capture->stage = NezhaCaptureDma;
    if (io->dma_enter != NULL && !io->dma_enter(io->dma_owner)) {
        capture->dma_status = ArmSmmu4KBusy;
        return false;
    }
    capture->dma_status = io->rear ? join_rear(io,capture,poll_budget) :
        nezha_camera_attach_ife_dma(io->smmu, slot, bank, context,
        poll_budget, &capture->dma, &capture->dma_readback);
    if (io->dma_leave != NULL) {
        io->dma_leave(io->dma_owner);
    }
    if (capture->dma_status != ArmSmmu4KSuccess) {
        return false;
    }

    capture->stage = NezhaCaptureReceiver;
    capture->rdi_started = capture->uses_tpg ?
        nezha_camera1080_start_tpg_bars(io->camss, io->tpg, mode->input.index, buffers->frames) :
        nezha_camera1080_start_rdi0(io->camss, &mode->input, mode->width, mode->height, buffers->frames);
    if (!capture->rdi_started) {
        return false;
    }
    capture->layout = layout;
    capture->queued[0] = 0;
    capture->queued[1] = 1;
    capture->queued_count = 2;
    capture->completed_frames = 0;
    capture->cpu_frames = 0;
    capture->ready_frames = layout.frame_count == NezhaCameraRdi1080MaxFrames ? 1u << 2 : 0;

    capture->stage = NezhaCaptureStreamRequest;
    capture->stream_may_be_on = true;
    if (capture->secondary) {
        capture->sensor_status=nz_sensor_stream(capture->secondary,capture->secondary_bus,true)
            ? NezhaCciOk:NezhaCciIoError;
    } else if (!capture->uses_tpg) {
        capture->sensor_status = nezha_camera_ovx10500u_set_stream(io->cci, true, &capture->sensor_transfer);
    }
    return capture->sensor_status == NezhaCciOk;
}

bool nezha_camera_main_capture_complete_frame(struct NezhaCameraMainCapture *capture,
    const struct NezhaCamera1080Events *events, unsigned *buffer)
{
    if (capture == NULL || events == NULL || buffer == NULL || !events->buffer_done ||
        !capture->rdi_started || !nz_capture_mapped(capture) ||
        capture->queued_count == 0 || capture->queued_count > 2) {
        return false;
    }
    const unsigned index = capture->queued[0];
    /* An interrupt can coalesce multiple completions. Do not infer that
     * the queue head completed if hardware reports a different address. */
    if (frame_count(capture) > NezhaCameraRdi1080MaxFrames || index >= frame_count(capture) ||
        ((capture->cpu_frames | capture->ready_frames) & (1u << index)) != 0 ||
        events->consumed_address != capture->layout.image_address[index]) {
        return false;
    }
    capture->queued[0] = capture->queued[1];
    --capture->queued_count;
    capture->cpu_frames |= 1u << index;
    ++capture->completed_frames;
    *buffer = index;
    return true;
}

bool nezha_camera_main_capture_queue_spare(const struct NezhaCameraMainCaptureIo *io,
    struct NezhaCameraMainCapture *capture)
{
    if (io == NULL || capture == NULL || !owns_receiver(io,capture) || frame_count(capture) != NezhaCameraRdi1080MaxFrames ||
        !capture->rdi_started || !capture->stream_may_be_on || !nz_capture_mapped(capture) ||
        capture->queued_count != NezhaCameraRdi1080QueuedFrames - 1u || !capture->ready_frames ||
        (capture->ready_frames & (capture->ready_frames - 1u)) != 0 || !capture->cpu_frames ||
        (capture->cpu_frames & (capture->cpu_frames - 1u)) != 0 ||
        (capture->ready_frames & capture->cpu_frames) != 0 ||
        (capture->ready_frames >> NezhaCameraRdi1080MaxFrames) != 0 ||
        (capture->cpu_frames >> NezhaCameraRdi1080MaxFrames) != 0 ||
        capture->queued[0] >= NezhaCameraRdi1080MaxFrames ||
        ((capture->cpu_frames | capture->ready_frames) & (1u << capture->queued[0])) != 0) return false;
    for (unsigned i = 0; i < NezhaCameraRdi1080MaxFrames; ++i) {
        if (!(capture->ready_frames & (1u << i))) continue;
        for (unsigned j = 0; j < capture->queued_count; ++j)
            if (capture->queued[j] == i) return false;
        if (!nezha_camera1080_requeue_rdi0(io->camss, &capture->layout, i)) return false;
        capture->queued[capture->queued_count++] = (uint8_t)i;
        capture->ready_frames &= ~(1u << i);
        return true;
    }
    return false;
}

bool nezha_camera_main_capture_release_frame(const struct NezhaCameraMainCaptureIo *io,
    struct NezhaCameraMainCapture *capture, unsigned buffer, bool requeue)
{
    if (capture == NULL || !owns_receiver(io,capture) || frame_count(capture) > NezhaCameraRdi1080MaxFrames ||
        buffer >= frame_count(capture) || (capture->cpu_frames & (1u << buffer)) == 0) {
        return false;
    }
    if (requeue) {
        if (io == NULL || !capture->rdi_started || !capture->stream_may_be_on ||
            !nz_capture_mapped(capture) || capture->queued_count > NezhaCameraRdi1080QueuedFrames) {
            return false;
        }
        if (frame_count(capture) == NezhaCameraRdi1080MaxFrames) {
            /* The spare filled the address queue before this CPU read.
             * Mark this published buffer idle; never submit a third address. */
            if (capture->queued_count != NezhaCameraRdi1080QueuedFrames || capture->ready_frames ||
                capture->queued[0] >= frame_count(capture) || capture->queued[1] >= frame_count(capture) ||
                capture->queued[0] == capture->queued[1] || capture->queued[0] == buffer ||
                capture->queued[1] == buffer) return false;
            capture->ready_frames |= 1u << buffer;
        } else {
            if (capture->queued_count >= NezhaCameraRdi1080QueuedFrames ||
                !nezha_camera1080_requeue_rdi0(io->camss, &capture->layout, buffer)) return false;
            capture->queued[capture->queued_count++] = (uint8_t)buffer;
        }
    }
    capture->cpu_frames &= ~(1u << buffer);
    return true;
}

bool nezha_camera_main_capture_recycle_while_copying(const struct NezhaCameraMainCaptureIo *io,
    struct NezhaCameraMainCapture *capture, unsigned buffer, unsigned held_buffer)
{
    if (!io || !capture || !owns_receiver(io,capture) || frame_count(capture) != NezhaCameraRdi1080MaxFrames ||
        buffer >= NezhaCameraRdi1080MaxFrames || held_buffer >= NezhaCameraRdi1080MaxFrames ||
        buffer == held_buffer || !capture->rdi_started || !capture->stream_may_be_on ||
        !nz_capture_mapped(capture) || capture->ready_frames || capture->queued_count != 1 ||
        capture->cpu_frames != ((1u << buffer) | (1u << held_buffer)) ||
        capture->queued[0] >= NezhaCameraRdi1080MaxFrames ||
        capture->queued[0] == buffer || capture->queued[0] == held_buffer) return false;
    /* The older source remains CPU-owned. Only this newly completed,
     * sampled and republished mapping fills the address queue again. */
    if (!nezha_camera1080_requeue_rdi0(io->camss, &capture->layout, buffer)) return false;
    capture->queued[capture->queued_count++] = (uint8_t)buffer;
    capture->cpu_frames &= ~(1u << buffer);
    return true;
}

bool nezha_camera_main_capture_request_stop(const struct NezhaCameraMainCaptureIo *io,
    struct NezhaCameraMainCapture *capture)
{
    if (io == NULL || capture == NULL || (capture->rear && !owns_receiver(io,capture)) || capture->sensor_transfer.needs_recovery) {
        return false;
    }
    if (capture->stream_may_be_on && !capture->uses_tpg) {
        if (capture->secondary) {
            if (capture->secondary!=io->secondary || capture->secondary_bus!=io->secondary_bus)
                return false;
            capture->sensor_status=nz_sensor_stream(capture->secondary,capture->secondary_bus,false)
                ? NezhaCciOk:NezhaCciIoError;
        } else {
            capture->sensor_status=nezha_camera_ovx10500u_set_stream(
                io->cci,false,&capture->sensor_transfer);
        }
        if (capture->sensor_status != NezhaCciOk) {
            return false;
        }
        capture->stream_may_be_on = false;
    }
    if (capture->rdi_started) {
        if (io->camss == NULL || io->camss->write_csid == NULL || io->camss->write_vfe == NULL) {
            return false;
        }
        if (capture->uses_tpg) {
            if (io->tpg == NULL || io->tpg->write == NULL) {
                return false;
            }
            nezha_camera1080_request_tpg_stop(io->camss, io->tpg);
            capture->stream_may_be_on = false;
        } else {
            nezha_camera1080_request_rdi0_stop(io->camss);
        }
        capture->rdi_started = false;
    }
    return true;
}

bool nezha_camera_main_capture_finish_stop(const struct NezhaCameraMainCaptureIo *io,
    const ArmSmmu4KContextConfig *context, unsigned poll_budget,
    struct NezhaCameraMainCapture *capture, bool dma_drained)
{
    if (io == NULL || !valid_dma_owner(io) || capture == NULL || capture->stream_may_be_on ||
        capture->rdi_started || capture->sensor_transfer.needs_recovery || capture->cpu_frames != 0) {
        return false;
    }
    if (!dma_drained && capture->stage >= NezhaCaptureReceiver) {
        return false;
    }
    if (io->rear && io->rear->failed) return false;
    if (capture->rear && (!owns_receiver(io,capture) ||
        context!=capture->rear->context || io->smmu!=capture->rear->io || !dma_drained)) return false;
    capture->queued_count = 0;
    capture->ready_frames = 0;
    if (capture->rear || capture->dma.context_active || capture->dma.needs_hardware_recovery) {
        struct NzRearDomain *d=capture->rear;
        bool final=d && d->last_enter;
        if (final) for (unsigned i=0;i<NzDmaMaxReceivers;i++)
            if (i!=capture->receiver && d->owner[i]) final=false;
        if (final) d->retiring=true;
        if (final ? !d->last_enter(d->lock_owner) :
            (io->dma_enter != NULL && !io->dma_enter(io->dma_owner))) {
            if (final) d->failed=true;
            capture->dma_status = ArmSmmu4KBusy;
            return false;
        }
        capture->dma_status = capture->rear ? leave_rear(io,capture,context,poll_budget) :
            nezha_camera_detach_ife_dma(io->smmu, context, poll_budget,
            &capture->dma, &capture->dma_readback);
        if (io->dma_leave != NULL && (!final || capture->dma_status!=ArmSmmu4KSuccess))
            io->dma_leave(io->dma_owner);
        if (capture->dma_status != ArmSmmu4KSuccess) {
            return false;
        }
    }
    capture->stage = NezhaCaptureIdle;
    return true;
}
