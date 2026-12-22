/* SPDX-License-Identifier: MIT */
#include "NezhaCameraNativeDevice.h"
#include "NezhaCameraNativeCapture.h"
#include "NezhaCameraRearPreview.h"
#include "NezhaCameraRearExposure.h"
#include "NezhaCameraControl.h"
#include "NezhaCameraLightControl.h"
#include "NezhaCameraRoute.h"
#include "NezhaCameraAuxProfile.h"
#include "NezhaCameraDphyExposure.h"
#include "userland/upstream/hakios/hakios.camera.h"
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/vnode.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>

/* BSD param.h and the scheduler use different spellings of MAXPRI=127.
 * Import the actual scheduler priority without changing the BSD macro. */
#pragma push_macro("MAXPRI")
#undef MAXPRI
#include <kern/sched.h>
#pragma pop_macro("MAXPRI")

/* The BSD recipe omits MACH_KERNEL_PRIVATE, as does NativeHidInput.
 * Use the same typed declaration from the selected XNU thread.h. */
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation,
    void *parameter, integer_t priority, thread_t *new_thread);

/* HakiOS f128f1d camdev_read supplies the header + CPU RAW and bounded
 * reader sleep sequence. Hardware, DMA/cache ownership and Stop use this
 * port's continuous controller. A reading user buffer is never DMA-backed.
 * One staging frame satisfies an actual pending read while two RAW
 * buffers are queued and a third ready buffer replaces each completion
 * before the requested staging copy starts. Other frames return without
 * replacing the published result or waiting for a client. */
static LCK_GRP_DECLARE(camera_group,"nezha-camera");
static LCK_MTX_DECLARE(camera_mutex,&camera_group);
enum { FrameBytes=4096*3072*5/4, MobileUid=501, MobileGid=501 };
static struct NzRouteState route;
static uint8_t *staging;
static struct hakios_camera_frame header;
static struct NezhaCameraNativeCaptureRequest request;
static struct NezhaCameraNativeCaptureResult result;
static bool made,opened,capture_requested,worker_active,reading,frame_ready,read_wanted;
static bool restart_blocked;
static unsigned staging_copies,staging_skipped,completed_reads;
static int failure;
static dev_t camera_dev,front_dev;
static bool front_made;
static struct NzAuxProfile aux_profiles[5];
static uint32_t rear_available;
static enum NzLens producing;
static uint64_t producing_token;
static uint32_t staged_bytes;
static const struct NezhaCameraNativeControlConsumer *wide_controls;
/* All phase changes are under camera_mutex. Preparing a standby sensor
 * never changes the logical lens or the token on returned main frames. */
static bool control_inflight;
static bool standby_requested,standby_ready,standby_failed,retiring_for_switch;
static uint64_t retried_token; /* under camera_mutex, once per published JN5 selection */
static bool waiting_for_ultra(void)
{
    return standby_requested && !standby_ready && !standby_failed &&
        producing==NzWide && route.lens==NzWide && producing_token==route.active &&
        route.requested && route.target==NzUltra;
}
static bool standby_event(unsigned event)
{
    lck_mtx_lock(&camera_mutex);
    const bool owner=opened && !failure && worker_active && producing==route.lens &&
        producing_token==route.active && route.negotiated && (route.available&(1u<<NzUltra));
    if (event==NzRearSwitch) {
        const bool switching_rear=opened && !failure && worker_active && route.negotiated &&
            producing==route.lens && producing_token==route.active && route.requested &&
            route.target!=producing && route.target>=NzWide && route.target<=NzTele &&
            producing>=NzWide && producing<=NzTele && (route.available&(1u<<route.target));
        lck_mtx_unlock(&camera_mutex);
        return switching_rear;
    }
    if (event==NzStandbyRetry) {
        const bool allow=owner && producing==NzUltra && !route.requested &&
            producing_token!=retried_token && !reading && !control_inflight;
        lck_mtx_unlock(&camera_mutex);
        return allow;
    }
    if (event==NzStandbyPark) {
        bool park=owner && producing==NzUltra && route.requested && route.target==NzWide;
        lck_mtx_unlock(&camera_mutex);
        return park;
    }
    if (event==NzStandbyParked) {
        /* Main has been selected, but its first frame has not published
         * yet. Do not advance route.active or tag any pixels here. */
        const bool valid=opened && !failure && worker_active && route.negotiated &&
            producing==NzWide && (route.lens==NzUltra || route.lens==NzTele) && route.target==NzWide &&
            producing_token==route.requested && route.requested && !standby_failed &&
            !standby_requested && (route.available&(1u<<NzUltra));
        if (valid) standby_requested=standby_ready=true;
        lck_mtx_unlock(&camera_mutex);
        return valid;
    }
    bool active=owner && producing==NzWide && standby_requested && !standby_failed;
    if (event==NzStandbyFailed) {
        standby_failed=true;
        standby_ready=false;
        active=false;
    } else if (active && event==NzStandbyReady) standby_ready=true;
    if (event==NzStandbyTransfer)
        active=active && standby_ready && route.requested && route.target==NzUltra;
    else if (route.requested && route.target!=NzUltra) active=false;
    lck_mtx_unlock(&camera_mutex);
    return active;
}
static bool switching(void)
{
    if (waiting_for_ultra()) return false;
    return route.requested ? (route.target!=producing || route.requested!=producing_token):
        (route.lens!=producing || route.active!=producing_token);
}
static uint64_t last_read;
static struct NezhaCameraOvxControls pending_controls;
static bool control_pending;
static struct NezhaCameraOvxControlReadback observed_controls;
static uint32_t controls_observed_after;
static bool controls_observed;
static bool af_ready,focus_pending;
static uint16_t af_min_dac,af_max_dac,af_current_dac,af_prev_dac,pending_focus_dac;
static uint32_t af_applied_after;
extern void thread_terminate_self(void);
extern volatile uint32_t native_source_storage_boot_state;
extern volatile unsigned nezha27_usb_reset_owner_ready;
extern volatile int nezha_touch_stage;

static uint64_t elapsed_ms(uint64_t start)
{
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time()-start,&ns);
    return ns/1000000;
}

/* This object lives on the device worker. Only selection, publication
 * and the single staging slot use camera_mutex. Never hold it while
 * copying 15 MiB or calling sensor I/O. */
struct NzPreviewSample {
    struct NzRearExposure ae;
    uint32_t focus_after;
    uint16_t low,high,position;
};
static struct {
    struct NzRearDelivery *pair;
    struct NzPreviewSample samples[2];
    struct hakios_camera_frame staged;
    uint64_t staging_epoch,selection_time;
    bool copying;
} preview;

static bool paired_live(void)
{
    return preview.pair && opened && worker_active && !failure && route.negotiated &&
        producing!=NzFront && route.lens==producing && route.active==producing_token &&
        (!route.requested || route.target==NzWide ||
         route.target==preview.pair->paths->paths[1].lens);
}
static bool paired_running(void *ctx)
{
    (void)ctx;
    lck_mtx_lock(&camera_mutex);
    const bool ok=paired_live() && (!header.sequence || elapsed_ms(last_read)<3000);
    lck_mtx_unlock(&camera_mutex);
    return ok;
}
static bool paired_wanted(void *ctx)
{
    (void)ctx;
    lck_mtx_lock(&camera_mutex);
    const bool ok=paired_live() && read_wanted && !frame_ready && !reading && !preview.copying;
    lck_mtx_unlock(&camera_mutex);
    return ok;
}
static bool pair_matches(unsigned i,uint64_t lease)
{
    return i<2 && lease && preview.pair && preview.samples[i].ae.lease==lease &&
        preview.pair->paths->paths[i].token==lease;
}
static bool paired_readback(unsigned i,uint64_t lease,uint32_t seq,
    const struct NezhaCameraOvxControlReadback *value)
{
    if (!seq || !pair_matches(i,lease)) return false;
    if (!nz_rear_observe(&preview.samples[i].ae,lease,seq,value)) return false;
    /* A target seed may be read after the selection was cancelled.
     * Only acknowledge the active path's client controls. */
    if (value && preview.pair->paths->live==lease) {
        lck_mtx_lock(&camera_mutex);
        if (opened && producing==preview.samples[i].ae.lens && control_inflight) {
            observed_controls=*value;controls_observed_after=seq;
            controls_observed=true;control_inflight=false;
        }
        lck_mtx_unlock(&camera_mutex);
    }
    return true;
}
static bool paired_applied(unsigned i,uint64_t lease,uint32_t seq,const struct NezhaCameraOvxControls *plan)
{
    return pair_matches(i,lease) && nz_rear_expect(&preview.samples[i].ae,lease,seq,plan);
}
static bool paired_seed(unsigned i,uint64_t lease,uint32_t seq,enum NzLens target,
    struct NezhaCameraOvxControls *out)
{
    return pair_matches(i,lease) && preview.pair->paths->live==lease &&
        preview.pair->paths->paths[i^1].lens==target &&
        nz_rear_seed(&preview.samples[i].ae,lease,seq,target,out);
}
static bool paired_focus(unsigned i,uint64_t lease,uint32_t seq,uint16_t low,uint16_t high,uint16_t position)
{
    if (!pair_matches(i,lease) || seq<preview.samples[i].focus_after ||
        preview.pair->paths->paths[i].lens==NzUltra || high>4095 || low>=high ||
        position<low || position>high) return false;
    struct NzPreviewSample *s=&preview.samples[i];
    s->focus_after=seq;s->low=low;s->high=high;s->position=position;
    return true;
}
static bool paired_exposure(void *ctx,enum NzLens lens,uint64_t lease,uint32_t seq)
{
    (void)ctx;
    const unsigned i=lens==NzWide?0:1;
    if (!pair_matches(i,lease) || lens!=preview.pair->paths->paths[i].lens) return false;
    const struct NzPreviewSample *s=&preview.samples[i];
    struct hakios_camera_frame *h=&preview.staged;
    bzero(h,sizeof(*h));
    h->focus=HAKIOS_CAMERA_NO_FOCUS;
    if (s->high && (!s->focus_after || (seq>s->focus_after && seq-s->focus_after>1))) {
        h->focus=s->position;
        h->sensor=(0xafu<<24)|((uint32_t)s->high<<12)|s->low;
    }
    return nz_rear_exposure_frame(&s->ae,lease,seq,h);
}
static bool paired_stage(void *ctx,enum NzLens lens,const struct NzReadyFrame *f,
    const struct NezhaCameraRaw10Layout *layout,const uint8_t *raw)
{
    (void)ctx;
    if (!layout || !raw || !f || !f->bytes || f->bytes>FrameBytes ||
        f->bytes!=layout->frame_bytes || lens<NzWide || lens>NzTele) return false;
    lck_mtx_lock(&camera_mutex);
    const bool ok=paired_live() && !reading && !frame_ready && read_wanted &&
        !preview.copying && f->completed>header.time;
    if (ok) {
        preview.copying=true;
        preview.staging_epoch=f->epoch;
    }
    lck_mtx_unlock(&camera_mutex);
    /* A withdrawn request is not a camera error. publish will discard it. */
    if (!ok) return true;
    struct hakios_camera_frame *h=&preview.staged;
    memcpy(h->magic,HAKIOS_CAMERA_MAGIC,8);
    h->header_bytes=sizeof(*h);h->width=layout->width;h->height=layout->height;
    h->stride=layout->stride;h->format=1;h->black=64;
    h->bayer=lens==NzWide?3:aux_profiles[lens].bayer;
    h->time=f->completed;h->sequence=f->sequence;
    for (size_t n=0;n<f->bytes;n+=65536) {
        size_t bytes=f->bytes-n;
        if (bytes>65536) bytes=65536;
        memcpy(staging+n,raw+n,bytes);
        struct NzRearDelivery *p=preview.pair;
        if (n+bytes<f->bytes && (p->service_copy ? !p->service_copy(p,raw):!paired_running(NULL))) {
            preview.staging_epoch=0;
            break;
        }
    }
    return true;
}
static bool paired_commit(void *ctx,struct NzHandoff *h,struct NzRoutes *paths,
    unsigned slot,const struct NzReadyFrame *f)
{
    (void)ctx;
    lck_mtx_lock(&camera_mutex);
    uint64_t old=0;
    const bool ok=paired_live() && h==preview.pair->selection && paths==preview.pair->paths &&
        preview.copying && f->epoch==preview.staging_epoch && read_wanted &&
        !reading && !frame_ready && f->completed>header.time && preview.staged.time==f->completed &&
        route.active==h->route.active && route.lens==h->route.lens &&
        route.requested==h->route.requested && route.target==h->route.target &&
        route.issued==h->route.issued && nz_handoff_publish(h,paths,slot,f,&old);
    if (ok) {
        if (old) {
            route=h->route;producing=route.lens;producing_token=route.active;
            const struct NzPreviewSample *s=&preview.samples[slot];
            control_pending=control_inflight=focus_pending=controls_observed=false;
            af_ready=s->high>s->low;af_min_dac=s->low;af_max_dac=s->high;
            af_prev_dac=af_current_dac=s->position;af_applied_after=s->focus_after;
        }
        header=preview.staged;staged_bytes=f->bytes;
        read_wanted=false;frame_ready=true;++staging_copies;
    }
    lck_mtx_unlock(&camera_mutex);
    return ok;
}
static void paired_finish(void *ctx,bool committed)
{
    (void)ctx;
    lck_mtx_lock(&camera_mutex);
    preview.copying=false;preview.staging_epoch=0;
    lck_mtx_unlock(&camera_mutex);
    if (committed) wakeup(&frame_ready);
}
static bool paired_snapshot(uint32_t *seq,uint64_t *ticks)
{
    if (!seq || !ticks) return false;
    lck_mtx_lock(&camera_mutex);
    const bool ok=opened && !failure && worker_active && !preview.pair && !reading && !frame_ready &&
        route.negotiated && route.active==producing_token && producing==NzWide &&
        route.lens==NzWide && header.sequence && header.sequence<=UINT32_MAX && header.time &&
        !control_inflight && !control_pending && !focus_pending && controls_observed &&
        (!route.requested || route.target==NzUltra || route.target==NzTele);
    if (ok) {*seq=(uint32_t)header.sequence;*ticks=header.time;}
    lck_mtx_unlock(&camera_mutex);
    return ok;
}

static bool paired_begin(struct NzRearDelivery *p)
{
    static const struct NzRearOutput sink={NULL,paired_running,paired_wanted,paired_exposure,
        paired_stage,paired_finish,paired_commit};
    if (!p || p->busy || !p->selection || !p->paths || p->out || p->failed_mask ||
        !p->paths->live || p->paths->live!=p->paths->paths[0].token ||
        !p->paths->paths[0].ready || p->paths->paths[0].lens!=NzWide ||
        !p->paths->paths[1].token || (p->paths->paths[1].lens!=NzUltra &&
        p->paths->paths[1].lens!=NzTele)) return false;
    lck_mtx_lock(&camera_mutex);
    bool valid=!preview.pair && opened && worker_active && !failure && !reading &&
        producing==NzWide && route.lens==NzWide && producing_token==route.active &&
        route.negotiated && header.sequence && header.time==p->paths->paths[0].last_time &&
        header.sequence==p->paths->paths[0].last_seq && (route.available&(1u<<p->paths->paths[1].lens));
    if (valid) {
        preview.pair=p;p->out=&sink;
        for (unsigned i=0;i<2;i++) {
            preview.samples[i].ae.lease=p->paths->paths[i].token;
            preview.samples[i].ae.lens=p->paths->paths[i].lens;
        }
        if (controls_observed && !control_inflight && !control_pending)
            (void)nz_rear_observe(&preview.samples[0].ae,preview.samples[0].ae.lease,
                controls_observed_after,&observed_controls);
        if (af_ready && !focus_pending) {
            preview.samples[0].low=af_min_dac;preview.samples[0].high=af_max_dac;
            preview.samples[0].position=af_current_dac;preview.samples[0].focus_after=af_applied_after;
        }
        preview.selection_time=mach_absolute_time();
    }
    lck_mtx_unlock(&camera_mutex);
    return valid;
}
static bool paired_sync(struct NzRearDelivery *p)
{
    lck_mtx_lock(&camera_mutex);
    bool ok=p && p==preview.pair && !p->busy && !preview.copying && paired_live();
    if (ok) {
        struct NzHandoff *h=p->selection;
        h->route=route;
        h->published_time=header.time;
        h->selected_after=preview.selection_time;
        h->expected_path=route.requested?p->paths->paths[route.target==NzWide?0:1].token:0;
    }
    lck_mtx_unlock(&camera_mutex);
    return ok;
}
static bool paired_end(struct NzRearDelivery *p)
{
    lck_mtx_lock(&camera_mutex);
    bool ok=p && p==preview.pair && !p->busy && !preview.copying;
    if (ok) {
        p->out=NULL;
        bzero(&preview,sizeof(preview));
    }
    lck_mtx_unlock(&camera_mutex);
    return ok;
}
static const struct NzRearPreview pair_api={paired_snapshot,paired_begin,paired_sync,paired_readback,paired_focus,paired_end,paired_applied,paired_seed};

static bool continuing(void *context)
{
    (void)context;
    lck_mtx_lock(&camera_mutex);
    const bool move=switching() && !paired_live();
    if (move && opened && worker_active) retiring_for_switch=true;
    const bool on=opened && !failure && !move && (!header.sequence || elapsed_ms(last_read)<3000);
    lck_mtx_unlock(&camera_mutex);
    return on;
}

static bool checkpoint(unsigned step,unsigned a,unsigned b,unsigned c)
{
    const bool on=continuing(NULL);
    /* Reuse the capture engine's existing stage callback and kernel
     * console. No extra MMIO, waits, file writes or IRQ logging. */
    printf("NEZHA CAMERA: native worker step=%u a=%#x b=%#x c=%#x continuing=%u\n",
        step,a,b,c,(unsigned)on);
    return on;
}

static bool take_controls(void *context,struct NezhaCameraOvxControls *out)
{
    (void)context;
    lck_mtx_lock(&camera_mutex);
    const bool take=opened && !failure && control_pending;
    if (take) {
        *out=pending_controls;
        control_pending=false;control_inflight=true;
        controls_observed=false;
    }
    lck_mtx_unlock(&camera_mutex);
    return take;
}

static void completed_controls(void *context,enum NezhaCameraCciStatus status,
    const struct NezhaCameraOvxControlResult *control,uint32_t completed_before)
{
    (void)context;(void)control;(void)completed_before;
    lck_mtx_lock(&camera_mutex);
    if (status!=NezhaCciOk) { failure=EIO;control_pending=false; }
    lck_mtx_unlock(&camera_mutex);
    wakeup(&frame_ready);
}

static void readback_controls(void *context,const struct NezhaCameraOvxControlReadback *control,
    uint32_t sampled_after)
{
    (void)context;
    lck_mtx_lock(&camera_mutex);
    observed_controls=*control;controls_observed_after=sampled_after;
    controls_observed=true;control_inflight=false;
    lck_mtx_unlock(&camera_mutex);
}

static bool take_focus(void *context,uint16_t *out)
{
    (void)context;
    lck_mtx_lock(&camera_mutex);
    const bool take=opened && !failure && af_ready && focus_pending;
    if (take) {
        *out=pending_focus_dac;
        focus_pending=false;
    }
    lck_mtx_unlock(&camera_mutex);
    return take;
}

static void update_focus_state(void *context,bool ready,uint16_t min_dac,uint16_t max_dac,
    uint16_t current_dac,uint32_t applied_after)
{
    (void)context;
    lck_mtx_lock(&camera_mutex);
    if (ready) {
        if (!af_ready) {
            af_prev_dac=current_dac;
        } else if (!af_applied_after || applied_after>af_applied_after+1u) {
            af_prev_dac=af_current_dac;
        }
        af_min_dac=min_dac;af_max_dac=max_dac;
        af_current_dac=current_dac;
        af_applied_after=(af_ready && current_dac==af_prev_dac) ? 0 : applied_after;
        af_ready=true;
    } else {
        af_ready=false;focus_pending=false;
        af_min_dac=af_max_dac=af_current_dac=af_prev_dac=0;af_applied_after=0;
    }
    lck_mtx_unlock(&camera_mutex);
}

extern int nz_capture_light(struct proc *,const struct hakios_camera_command *);
extern void nz_capture_light_close(struct proc *);
static int start_frames_locked(void);
static int device_ioctl(dev_t dev,u_long command,caddr_t data,int flags,struct proc *process)
{
    (void)dev;(void)flags;(void)process;
    if (command!=NEZHA_CAMERA_CONTROL_IOCTL) return ENOTTY;
    if (!data) return EINVAL;
    const struct hakios_camera_command *input=(const void *)data;
    if (input->command==NZ_CAMERA_LIGHT) {
        if (!nz_stream_light_valid(input)) return EINVAL;
        lck_mtx_lock(&camera_mutex);
        bool reserved=dev==camera_dev && opened && producing!=NzFront && !failure;
        bool idle=reserved && !capture_requested && !worker_active && !route.negotiated &&
            (input->a==NzQueryLight || input->a==NzViewfinderLight);
        bool live=idle || (reserved && worker_active &&
            (!input->b || (!switching() && route.negotiated)));
        lck_mtx_unlock(&camera_mutex);
        return live ? nz_capture_light(process,input) : ENODEV;
    }
    if (input->command==HAKIOS_CAMERA_SENSOR) {
        if (input->b==NzSensorStandby) {
            if (input->bytes || input->d!=NZ_SENSOR_CONTROL_V1 || input->a!=NzUltra || !input->c) return EINVAL;
            lck_mtx_lock(&camera_mutex);
            bool ok=dev==camera_dev && opened && worker_active && !failure && !standby_failed &&
                producing==NzWide && route.negotiated && route.lens==NzWide &&
                route.active==input->c && producing_token==route.active && !route.requested &&
                (route.available&(1u<<NzUltra)) && request.standby && completed_reads>=2;
            if (ok) standby_requested=true;
            lck_mtx_unlock(&camera_mutex);
            return ok?0:ENODEV;
        }
        if (input->bytes || input->d!=NZ_SENSOR_CONTROL_V1 || input->a<NzFront ||
            input->a>NzTele || input->b!=(input->c?NzSensorSelect:NzSensorCheck)) return EINVAL;
        int rc=0;
        lck_mtx_lock(&camera_mutex);
        if (!opened || (route.lens==NzFront ? dev!=front_dev : dev!=camera_dev))
            rc=ENXIO;
        else if (failure) rc=failure;
        else if (!(route.available&(1u<<input->a))) rc=ENODEV;
        else if (input->b==NzSensorCheck) {
            if (!route.negotiated && (route.active!=1 || input->a!=route.lens)) rc=EINVAL;
            else if (!(rc=start_frames_locked())) route.negotiated=true;
        } else if (!worker_active) rc=ENXIO;
        else {
            struct NzRouteCommand select={1,NzRouteSelect,input->a,0,input->c};
            if (!nz_route_command(&route,&select)) rc=EINVAL;
            else if (switching() || preview.pair) {
                if (preview.pair) preview.selection_time=mach_absolute_time();
                frame_ready=false;read_wanted=true;
                control_pending=focus_pending=false;
            }
        }
        lck_mtx_unlock(&camera_mutex);
        return rc;
    }
    lck_mtx_lock(&camera_mutex);
    bool live=opened && (worker_active || (!capture_requested && producing==NzWide));
    bool wide=producing==NzWide && !switching();
    bool tele=producing==NzTele && !switching();
    enum NzLens source=producing;
    bool fixed=(tele || source==NzFront || source==NzUltra) && !switching();
    lck_mtx_unlock(&camera_mutex);
    if (!live) return ENXIO;
    if (fixed && input->command==HAKIOS_CAMERA_EXPOSURE) {
        if (input->bytes || input->d || (tele ? !nz_hpe_valid(input->a,input->b,input->c) :
            !nz_dphy_valid_controls(source,input->a,input->b,input->c))) return EINVAL;
        int error=0;
        lck_mtx_lock(&camera_mutex);
        if (!opened || !worker_active || producing!=source || switching() ||
            dev!=(source==NzFront?front_dev:camera_dev)) error=ENODEV;
        else if (failure) error=failure;
        else if (control_pending || control_inflight) error=EBUSY;
        else {
            pending_controls=(struct NezhaCameraOvxControls){input->a,input->c,input->b};
            control_pending=true;
        }
        lck_mtx_unlock(&camera_mutex);
        return error;
    }
    if (!wide && !(tele && input->command==HAKIOS_CAMERA_FOCUS)) return ENODEV;
    if (input->command==HAKIOS_CAMERA_FOCUS) {
        if (input->bytes || input->b || input->c || input->d || input->a>NezhaCameraAk7316MaxDac)
            return EINVAL;
        lck_mtx_lock(&camera_mutex);
        int error=0;
        if (!opened || !worker_active) error=ENXIO;
        else if (failure) error=failure;
        else if (!af_ready || switching() || (tele && producing!=NzTele) || (wide && producing!=NzWide)) error=ENODEV;
        else if (input->a<af_min_dac || input->a>af_max_dac) error=EINVAL;
        else {
            pending_focus_dac=(uint16_t)input->a;
            focus_pending=true;
        }
        lck_mtx_unlock(&camera_mutex);
        return error;
    }
    if (input->command!=HAKIOS_CAMERA_EXPOSURE || input->bytes || input->d) return EINVAL;
    struct NezhaCameraOvxControls controls={input->a,input->c,input->b};
    struct NezhaCameraOvxControlPlan plan;
    if (!nezha_camera_ovx10500u_control_plan(&controls,&plan)) return EINVAL;
    lck_mtx_lock(&camera_mutex);
    int error=0;
    if (!opened) error=ENXIO;
    else if (failure) error=failure;
    else if (producing!=NzWide || switching()) error=ENODEV;
    else if (control_pending || control_inflight) error=EBUSY;
    else if ((error=start_frames_locked())==0) {
        pending_controls=(struct NezhaCameraOvxControls){plan.exposure_lines,plan.frame_lines,plan.analog_gain_q8};
        control_pending=true;
    }
    lck_mtx_unlock(&camera_mutex);
    /* Success is a queued request. Only the capture worker submits CCI
     * and records its ACK; no frame control metadata is synthesized. */
    return error;
}

static bool delivered(void *context,const struct NezhaCameraRaw10Layout *layout,
    const uint8_t *frame,size_t bytes,uint64_t ticks,uint32_t sequence)
{
    (void)context;
    const struct NzModule *module=nz_module(producing);
    const unsigned pitch=producing==NzTele?5104:5120;
    if (!frame || !layout || !module || bytes>FrameBytes || bytes!=pitch*3072u ||
        !ticks || !sequence || layout->width!=module->width || layout->height!=3072 ||
        layout->stride!=pitch) return false;
    lck_mtx_lock(&camera_mutex);
    const bool copy=opened && !reading && read_wanted && !switching() && ticks>header.time;
    struct hakios_camera_frame completed={0};
    if (copy) {
        /* Copy only for an actual pending read. Preserve an already
         * published frame until its reader consumes it; while the ISP
         * holds its user buffer, DMA can return frames without another
         * 15 MiB staging overwrite. A read during this copy remains a
         * request for this same result. Close still joins the worker. */
        frame_ready=false;
        memcpy(completed.magic,HAKIOS_CAMERA_MAGIC,8);
        completed.header_bytes=sizeof(completed);
        completed.width=layout->width;completed.height=layout->height;completed.stride=pitch;
        completed.format=1;completed.bayer=request.aux?request.aux->bayer:3;completed.black=64;
        completed.sequence=sequence;completed.time=ticks;completed.focus=HAKIOS_CAMERA_NO_FOCUS;
        if (af_ready) {
            const bool settled=!af_applied_after || sequence>af_applied_after+1u;
            completed.focus=settled ? af_current_dac : af_prev_dac;
            completed.sensor=(0xAFu<<24) | (((uint32_t)af_max_dac & 0xFFFu)<<12) | ((uint32_t)af_min_dac & 0xFFFu);
        }
        if (producing==NzTele && controls_observed && !control_pending && !control_inflight) {
            (void)nz_hpe_frame(&completed,&observed_controls,controls_observed_after,sequence);
        } else if ((producing==NzFront || producing==NzUltra) && controls_observed &&
                   !control_pending && !control_inflight) {
            (void)nz_dphy_frame(producing,&completed,&observed_controls,controls_observed_after,sequence);
        } else if (producing==NzWide && controls_observed && !control_inflight && sequence>controls_observed_after) {
            /* Values read at this earlier completed-frame boundary. This
             * is a register snapshot; no per-frame exposure is fabricated. */
            completed.reserved[0]=0x4f565852u;
            completed.reserved[1]=observed_controls.exposure_lines;
            completed.reserved[2]=observed_controls.analog_gain_q8;
            completed.reserved[3]=observed_controls.frame_lines;
            completed.reserved[4]=controls_observed_after;
            if (!control_pending)
                (void)nezha_camera_frame_exposure(&completed,&observed_controls,
                    controls_observed_after,sequence);
        }
    } else if (opened) ++staging_skipped;
    lck_mtx_unlock(&camera_mutex);
    if (copy) {
        /* Keep the original source CPU-owned and copy only for pending
         * reads. A whole 15 MiB delivery occupied the frame worker for
         * 44.100 ms in 137. Drain ACKed completions between 64 KiB chunks
         * so the other two buffers keep feeding hardware during this copy.
         * No client mutex, extra thread, allocation or MMIO polling here. */
        bool complete=true;
        for (size_t offset=0;offset<bytes;offset+=65536u) {
            const size_t count=bytes-offset<65536u ? bytes-offset:65536u;
            memcpy(staging+offset,frame+offset,count);
            if (offset+count<bytes && !nezha_camera_native_capture_service_copy(frame)) {
                complete=false;break;
            }
        }
        lck_mtx_lock(&camera_mutex);
        if (opened && complete && !switching() && (!route.requested || waiting_for_ultra() ||
            nz_route_complete(&route,producing,producing_token))) {
            header=completed;staged_bytes=(uint32_t)bytes;
            frame_ready=true;read_wanted=false;++staging_copies;
        }
        lck_mtx_unlock(&camera_mutex);
        if (!complete) return !continuing(NULL);
    }
    wakeup(&frame_ready);
    if (sequence==1)
        printf("NEZHA CAMERA: native first frame sequence=%u bytes=%u ticks=%llu\n",
            sequence,(unsigned)bytes,(unsigned long long)ticks);
    return true;
}

static void worker(void *argument,wait_result_t wait_result)
{
    (void)argument;(void)wait_result;
    thread_set_thread_name(current_thread(),"nezha-camera-frames");
    printf("NEZHA CAMERA: native worker waiting storage=%u usb=%u touch=%d\n",
        native_source_storage_boot_state,nezha27_usb_reset_owner_ready,nezha_touch_stage);
    /* Publishing the node precedes camera-daemon discovery. The first
     * open waits for the same storage/USB/touch prerequisites as C2. */
    bool eligible=false;
    for (unsigned attempt=0;attempt<2400 && continuing(NULL);++attempt) {
        if (native_source_storage_boot_state==4 && nezha27_usb_reset_owner_ready && nezha_touch_stage==7) {
            eligible=true;break;
        }
        if (native_source_storage_boot_state==5 || native_source_storage_boot_state==6) break;
        IOSleep(50);
    }
    bool okay=false,initial=true,single=false;
    enum NzLens previous=NzWide;
    lck_mtx_lock(&camera_mutex);
    retried_token=0;
    lck_mtx_unlock(&camera_mutex);
    for (;;) {
        lck_mtx_lock(&camera_mutex);
        if (!opened) {lck_mtx_unlock(&camera_mutex);okay=true;break;}
        producing=route.requested?route.target:route.lens;
        producing_token=route.requested?route.requested:route.active;
        request.aux=producing==NzWide?NULL:&aux_profiles[producing];
        request.controls=wide_controls;
        retiring_for_switch=standby_requested=standby_ready=standby_failed=false;
        request.standby=producing!=NzFront && (route.available&(1u<<NzUltra)) ?
            &aux_profiles[NzUltra] : NULL;
        request.tele_profile=producing!=NzFront && (route.available&(1u<<NzTele)) &&
            aux_profiles[NzTele].variant==2 ? &aux_profiles[NzTele] : NULL;
        request.standby_event=(request.standby || request.tele_profile)?standby_event:NULL;
        request.paired_preview=producing==NzWide && route.negotiated && !single?&pair_api:NULL;
        request.prefer_tele=previous==NzTele;
        request.AF_enable=!request.aux;
        af_ready=focus_pending=controls_observed=control_inflight=false;
        if (!initial) control_pending=false;
        initial=false;
        af_applied_after=0;
        frame_ready=false;
        lck_mtx_unlock(&camera_mutex);
        result.retry_standby=result.retry_single=false;
        okay=eligible && nezha_camera_native_capture(&request,&result);
        lck_mtx_lock(&camera_mutex);
        if (preview.pair) {failure=EIO;okay=false;}
        previous=producing;
        bool reopen=opened && !failure && nezha_camera_native_capture_can_reopen();
        const bool degrade=!single && reopen && result.retry_single && result.cleaned &&
            !result.smmu_fault.status && !result.frames.fault && request.paired_preview;
        if (degrade) single=true;
        if (!degrade && !okay && reopen && route.requested==producing_token && route.target==producing) {
            route.available&=~(1u<<(unsigned)producing);
            route.target=0;route.requested=0;
        }
        /* A pinch can reverse between the final callback and DMA drain.
         * The old physical path is already stopped even if the logical
         * route is back to its original value. Reopen that route once. */
        const bool retry=reopen && !okay && result.retry_standby && result.cleaned &&
            result.irq_stopped && result.csid_stop_acknowledged && !result.irq_fault &&
            !result.frames.fault && !result.smmu_fault.status && result.status==NezhaFramesSequence &&
            producing==NzUltra && route.lens==producing && route.active==producing_token &&
            !route.requested && producing_token!=retried_token;
        if (retry) retried_token=producing_token;
        bool again=reopen && (degrade || retry || switching() || (okay && retiring_for_switch && !route.requested));
        if (again) read_wanted=true;
        lck_mtx_unlock(&camera_mutex);
        if (!again) break;
        if (degrade) printf("NEZHA CAMERA: paired fallback lens=%u status=%u\n",
            (unsigned)producing,result.status);
        if (retry) printf("NEZHA CAMERA: ultra sequence restart token=%llu after frames=%u\n",
            (unsigned long long)producing_token,result.frames.frames);
        if (result.irq_fault)
            printf("NEZHA CAMERA: route fault module=%u irq=%#x rx=%#x rdi=%#x frames=%u\n",
                (unsigned)producing,result.irq_fault,result.irq_failure.rx_irq,
                result.irq_failure.rdi0_irq,result.frames.frames);
        printf("NEZHA CAMERA: route drained module=%u token=%llu status=%u frames=%u\n",
            (unsigned)producing,(unsigned long long)producing_token,result.status,result.frames.frames);
    }
    /* Covers a cancelled selection between the two capture calls. */
    if (!nz_native_retire_standby()) { okay=false; result.cleaned=false; }
    printf("NEZHA CAMERA: native worker result=%u eligible=%u step=%u status=%u "
        "resources=%u/%u/%u frames=%u sensor=%u writes=%u irq=%#x smmu=%#x cleanup=%u/%u irq-stopped=%u resource-cleanup=%u/%u control-frames=%u\n",
        (unsigned)okay,(unsigned)eligible,result.step,result.status,
        (unsigned)result.resources.step,result.resources.status,result.resources.detail,
        result.frames.frames,result.sensor_status,(unsigned)result.applied_writes,
        result.irq_fault,result.smmu_fault.status,(unsigned)result.cleaned,(unsigned)result.cleanup_step,
        (unsigned)result.irq_stopped,(unsigned)result.resources.cleanup_step,result.resources.cleanup_status,
        result.control_serviced_frames);
    const struct NezhaCameraNativeFrameWork *work=&result.work;
    lck_mtx_lock(&camera_mutex);
    const unsigned copied=staging_copies,skipped=staging_skipped,reads=completed_reads;
    lck_mtx_unlock(&camera_mutex);
    printf("NEZHA CAMERA: native service deliveries=%u returns=%u max-ticks queue=%llu acquire=%llu delivery=%llu publish=%llu completed-to-publish=%llu control-write=%llu control-read=%llu replacements=%u completed-to-address=%llu staging-copies=%u staging-skipped=%u completed-reads=%u copy-service-calls=%u copy-recycled=%u copy-service-max=%llu\n",
        work->deliveries,work->returns,(unsigned long long)work->queue_max,
        (unsigned long long)work->acquire_max,(unsigned long long)work->delivery_max,
        (unsigned long long)work->publish_max,(unsigned long long)work->completion_to_publish_max,
        (unsigned long long)work->control_write_max,(unsigned long long)work->control_read_max,
        work->replacements,(unsigned long long)work->completion_to_address_max,
        copied,skipped,reads,work->copy_service_calls,work->copy_recycled_frames,
        (unsigned long long)work->copy_service_max);
    if (result.csid_stop_attempted)
        printf("NEZHA CAMERA: native CSID stop acknowledged=%u reset-status=%#x\n",
            (unsigned)result.csid_stop_acknowledged,result.csid_stop_reset_status);
    const struct NezhaCameraCpasRt0Qos *qos=&result.rt0_qos;
    if (qos->applied || qos->prepared || qos->failed_offset)
        printf("NEZHA CAMERA: native RT0 QoS applied=%u restored=%u changed=%#x held=%#x "
            "before=%#x/%#x/%#x/%#x/%#x programmed=%#x/%#x/%#x/%#x/%#x failure=%#x/%#x/%#x\n",
            (unsigned)qos->applied,(unsigned)qos->restored,qos->changed,qos->touched,
            qos->before[0],qos->before[1],qos->before[2],qos->before[3],qos->before[4],
            qos->programmed[0],qos->programmed[1],qos->programmed[2],qos->programmed[3],qos->programmed[4],
            qos->failed_offset,qos->failed_observed,qos->failed_expected);
    if (result.irq_fault) {
        /* The IRQ owner already captured these words before acknowledgement.
         * Report them after teardown; do not read MMIO or log inside the IRQ. */
        const struct NezhaCamera1080Events *event=&result.irq_failure;
        printf("NEZHA CAMERA: native IRQ failure top=%#x rx=%#x rdi=%#x buffer=%#x consumed=%#x ticks=%llu\n",
            event->top_irq,event->rx_irq,event->rdi0_irq,event->buffer_irq,
            event->consumed_address,(unsigned long long)event->completed_time);
        const struct NezhaCameraNativeIrqFailureSnapshot *snapshot=&result.irq_failure_snapshot;
        const uint32_t *words=snapshot->words;
        printf("NEZHA CAMERA: native IRQ first-fault ticks=%llu valid=%#x queue=%u/%u "
            "last-done=%#x/%llu WM=%#x/%#x/%#x addresses=%#x/%#x/%#x/%#x limiter=%#x "
            "bus-errors=%#x/%#x updates=%#x/%#x/%#x\n",
            (unsigned long long)snapshot->fault_ticks,snapshot->valid_words,snapshot->produced,snapshot->consumed,
            snapshot->last_completed.consumed_address,(unsigned long long)snapshot->last_completed.completed_time,
            words[0],words[1],words[2],words[3],words[4],words[5],words[6],words[7],
            words[8],words[9],words[10],words[11],words[12]);
    }
    if (!okay) {
        const struct NezhaCameraNativeMemoryFailure *memory=&result.memory_failure;
        printf("NEZHA CAMERA: native memory failure step=%u object=%u status=%#x bytes=%llu spans=%llu held=%#x reused=%u\n",
            memory->step,memory->object,memory->status,(unsigned long long)memory->requested_bytes,
            (unsigned long long)memory->spans,memory->held,(unsigned)memory->reused);
        const struct NezhaCameraCpas *cpas=&result.resources.cpas;
        printf("NEZHA CAMERA: native CPAS failure offset=%#x control=%#x status=%#x expected=%#x touched=%u stop-requested=%u drained=%u\n",
            cpas->failed_offset,cpas->failed_control,cpas->failed_status,cpas->failed_expected,
            cpas->touched,cpas->stop_requested,(unsigned)cpas->drained);
        const struct NezhaCameraOvxControlReadback *sample=&result.control_readback;
        const struct NezhaCameraOvxControlPlan *plan=&result.control_result.plan;
        printf("NEZHA CAMERA: native controls failure attempted=%u write-status=%u before=%u writes=%u held=%u read-status=%u after=%u bytes=%u actual=%u/%u/%u/%u expected=%u/%u/%u/%u\n",
            (unsigned)result.control_attempted,(unsigned)result.control_status,result.control_completed_before,
            (unsigned)result.control_result.applied_writes,(unsigned)result.control_result.group_may_be_held,
            (unsigned)result.control_readback_status,result.control_readback_after,(unsigned)sample->bytes_read,
            sample->exposure_lines,sample->frame_lines,sample->analog_gain_q8,sample->digital_gain_q10,
            plan->exposure_lines,plan->frame_lines,plan->analog_gain_q8,plan->digital_gain_q10);
        printf("NEZHA CAMERA: native stream failure stage=%u dma=%u start=%u/%u running=%u/%u CSID=%#x/%#x/%#x/%#x/%#x/%#x/%#x/%#x/%#x/%#x/%#x/%#x VFE=%#x/%#x\n",
            result.capture_stage,result.dma_status,result.stream_start_readback_status,result.stream_start_readback,
            result.stream_readback_status,result.stream_readback,
            result.capture_registers[0],result.capture_registers[1],result.capture_registers[2],
            result.capture_registers[3],result.capture_registers[4],result.capture_registers[5],
            result.capture_registers[6],result.capture_registers[7],result.capture_registers[8],
            result.capture_registers[9],result.capture_registers[10],result.capture_registers[11],
            result.capture_registers[12],result.capture_registers[13]);
    }
    lck_mtx_lock(&camera_mutex);
    if (!okay) failure=EIO;
    else if (opened) failure=EAGAIN; /* idle client must close before reopening */
    restart_blocked=!nezha_camera_native_capture_can_reopen();
    worker_active=false;
    lck_mtx_unlock(&camera_mutex);
    wakeup(&worker_active);wakeup(&frame_ready);
    thread_terminate_self();
}

static int device_open(dev_t dev,int flags,int type,struct proc *process)
{
    (void)dev;(void)flags;(void)type;(void)process;
    lck_mtx_lock(&camera_mutex);
    if (!made || (dev!=camera_dev && (!front_made || dev!=front_dev)) || opened || worker_active || reading) {
        lck_mtx_unlock(&camera_mutex);return EBUSY;
    }
    if (restart_blocked || preview.pair) {
        lck_mtx_unlock(&camera_mutex);return EIO;
    }
    retiring_for_switch=standby_requested=standby_ready=standby_failed=false;
    opened=true;capture_requested=worker_active=false;frame_ready=read_wanted=false;failure=0;
    staging_copies=staging_skipped=completed_reads=0;
    control_pending=control_inflight=false;
    controls_observed=false;controls_observed_after=0;
    af_ready=focus_pending=false;
    af_min_dac=af_max_dac=af_current_dac=af_prev_dac=pending_focus_dac=0;af_applied_after=0;
    bzero(&result,sizeof(result));
    /* Additional bits require per-module power, identity and DMA qualification. */
    producing=dev==camera_dev?NzWide:NzFront;
    producing_token=1;staged_bytes=0;
    route=(struct NzRouteState){.available=producing==NzFront?1u<<NzFront:rear_available,
        .lens=producing,.active=1,.issued=1};
    bzero(&header,sizeof(header));last_read=mach_absolute_time();
    lck_mtx_unlock(&camera_mutex);
    return 0;
}

/* Fig requests TorchLevel on an inactive back graph. Opening its existing
 * descriptor must not power a sensor, allocate DMA or start a reader.
 * Only a valid capture operation can consume this reservation, once.
 * The caller holds camera_mutex; the new worker first takes that lock. */
static int start_frames_locked(void)
{
    if (!opened) return ENXIO;
    if (failure) return failure;
    if (capture_requested) return worker_active?0:ENXIO;
    capture_requested=worker_active=true;
    thread_t thread=THREAD_NULL;
    if (kernel_thread_start_priority(worker,NULL,BASEPRI_PREEMPT,&thread)!=KERN_SUCCESS) {
        worker_active=false;
        failure=EIO;
        return failure;
    }
    thread_deallocate(thread);
    return 0;
}

static int device_close(dev_t dev,int flags,int type,struct proc *process)
{
    (void)dev;(void)flags;(void)type;(void)process;
    lck_mtx_lock(&camera_mutex);
    bool stop=capture_requested;
    opened=false;frame_ready=read_wanted=false;control_pending=false;focus_pending=false;lck_mtx_unlock(&camera_mutex);
    if (dev==camera_dev) nz_capture_light_close(process);
    if (!stop) return 0;
    nezha_camera_native_capture_request_stop();wakeup(&frame_ready);
    const uint64_t start=mach_absolute_time();
    lck_mtx_lock(&camera_mutex);
    while (worker_active && elapsed_ms(start)<5000) {
        struct timespec wait={0,10000000};
        (void)msleep(&worker_active,&camera_mutex,PZERO,"nezha-camera-stop",&wait);
    }
    const int error=worker_active ? EBUSY:0;
    lck_mtx_unlock(&camera_mutex);return error;
}

static int device_read(dev_t dev,struct uio *uio,int flags)
{
    (void)dev;
    if (uio_resid(uio)!=(user_ssize_t)(sizeof(header)+FrameBytes)) return EINVAL;
    const uint64_t start=mach_absolute_time();
    lck_mtx_lock(&camera_mutex);last_read=start;
    if (opened && !capture_requested) {
        int rc=start_frames_locked();
        if (rc) {lck_mtx_unlock(&camera_mutex);return rc;}
    }
    if (!frame_ready && !reading && opened && !failure && worker_active) read_wanted=true;
    while (!frame_ready) {
        if (!opened || failure || !worker_active) {
            const int error=failure ? failure:ENXIO;
            lck_mtx_unlock(&camera_mutex);return error;
        }
        if (flags & IO_NDELAY) { lck_mtx_unlock(&camera_mutex);return EAGAIN; }
        if (elapsed_ms(start)>=15000) { lck_mtx_unlock(&camera_mutex);return EAGAIN; }
        struct timespec wait={0,100000000};
        const int error=msleep(&frame_ready,&camera_mutex,PZERO|PCATCH,"nezha-camera-frame",&wait);
        if (error && error!=EWOULDBLOCK) { lck_mtx_unlock(&camera_mutex);return error; }
    }
    if (reading) { lck_mtx_unlock(&camera_mutex);return EBUSY; }
    reading=true;frame_ready=false;
    const uint32_t payload=staged_bytes;
    struct hakios_camera_frame complete=header;
    if (route.negotiated) {
        /* Only the negotiated reader consumes these slots. Never alias
         * the legacy OVXR readback words in unnegotiated capture. */
        complete.reserved[0]=NZ_ROUTE_TAG;
        complete.reserved[1]=route.lens;
        complete.reserved[2]=(uint32_t)route.active;
        complete.reserved[3]=(uint32_t)(route.active>>32);
        complete.reserved[4]=route.available;
    }
    lck_mtx_unlock(&camera_mutex);
    int error=uiomove((caddr_t)&complete,(int)sizeof(complete),uio);
    if (!error) error=uiomove((caddr_t)staging,(int)payload,uio);
    lck_mtx_lock(&camera_mutex);reading=false;last_read=mach_absolute_time();
    if (!error) ++completed_reads;
    lck_mtx_unlock(&camera_mutex);
    return error;
}

static const struct cdevsw device_methods={
    .d_open=device_open,.d_close=device_close,.d_read=device_read,.d_write=eno_rdwrt,
    .d_ioctl=device_ioctl,.d_stop=eno_stop,.d_reset=eno_reset,.d_select=eno_select,
    .d_mmap=eno_mmap,.d_strategy=eno_strat,.d_type=0
};

/* Match the one owned character node by devfs tag and device identity.
 * No pathname aliases or other device nodes receive the camera grant. */
bool nezha_camera_native_node(vnode_t node)
{
    return made && node && vnode_ischr(node) && vnode_tag(node)==VT_DEVFS &&
        (vnode_specrdev(node)==camera_dev || (front_made && vnode_specrdev(node)==front_dev));
}

bool nezha_camera_native_device_init(const uint8_t *profile,size_t profile_bytes,
    const uint8_t *database,size_t database_bytes,bool AF_readonly_probe)
{
    if (made || !profile || profile_bytes!=NezhaCameraProfileCapacity || !database || database_bytes!=0x20000)
        return false;
    struct NezhaCameraProfile parsed;
    if (!nezha_camera_profile_open(profile,profile_bytes,&parsed) ||
        parsed.width!=4096 || parsed.height!=3072) return false;
    staging=(uint8_t *)IOMallocData(FrameBytes);
    if (!staging) return false;
    static const struct NezhaCameraFrameConsumer consumer={NULL,continuing,delivered};
    static const struct NezhaCameraNativeControlConsumer controls={NULL,take_controls,completed_controls,readback_controls,take_focus,update_focus_state};
    request=(struct NezhaCameraNativeCaptureRequest){.profile=profile,.profile_bytes=profile_bytes,
        .isolated_sensor_votes=true,.slot=80,.bank=10,.asid=0xfc00,.cci_queue_words=NezhaCameraCciCanoeQueue0Words,
        .command_database=database,.database_bytes=database_bytes,.checkpoint=checkpoint,.consumer=&consumer,.controls=&controls,
        .AF_readonly_probe=AF_readonly_probe,.AF_enable=true};
    wide_controls=&controls;
    rear_available=1u<<NzWide;
    if (nz_aux_open(&aux_profiles[NzUltra],NzUltra,nz_aux_slot(NzUltra),NzAuxSlotBytes,0))
        rear_available|=1u<<NzUltra;
    /* A private slot may be packed only after a measured tele selector.
     * Empty, malformed or multi-match inputs never advertise a long lens. */
    for (unsigned v=0;v<3;++v) {
        if (nz_aux_open(&aux_profiles[NzTele],NzTele,nz_aux_slot(NzTele),NzAuxSlotBytes,v)) {
            rear_available|=1u<<NzTele; break;
        }
    }
    const int major=cdevsw_add(-1,&device_methods);
    camera_dev=major>=0 ? makedev(major,0):0;
    made=major>=0 && devfs_make_node(camera_dev,DEVFS_CHAR,MobileUid,MobileGid,0600,"nezha-camera")!=NULL;
    if (!made) { IOFreeData(staging,FrameBytes);staging=NULL; }
    if (made && nz_aux_open(&aux_profiles[NzFront],NzFront,nz_aux_slot(NzFront),NzAuxSlotBytes,0)) {
        front_dev=makedev(major,1);
        front_made=devfs_make_node(front_dev,DEVFS_CHAR,MobileUid,MobileGid,0600,"nezha-camera-front")!=NULL;
    }
    printf("NEZHA CAMERA: ports front=%u rear-mask=%#x\n",(unsigned)front_made, rear_available);
    return made;
}
