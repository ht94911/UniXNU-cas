/* SPDX-License-Identifier: MIT */
#include "NezhaCameraNativeDevice.h"
#include "NezhaCameraSensorDesc.h"
#include "NezhaCameraNativeCapture.h"
#include "NezhaCameraNativeMemory.h"
#include "NezhaCameraControl.h"
#include "NezhaCameraRingState.h"
#include "NezhaCameraFrameExposure.h"
#include "userland/upstream/hakios/hakios.camera.h"
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/task.h>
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
static uint8_t *staging;
static struct hakios_camera_frame header;
static struct NezhaCameraNativeCaptureRequest request;
static struct NezhaCameraNativeCaptureResult result;
static bool made,opened,worker_active,reading,frame_ready,read_wanted;
static bool restart_blocked;
static unsigned staging_copies,staging_skipped,completed_reads;
static int failure;
static dev_t camera_dev;
static uint64_t last_read;
static struct NezhaCameraOvxControls pending_controls;
static bool control_pending,control_inflight;
static struct NezhaCameraOvxControlReadback observed_controls;
static uint32_t controls_observed_after;
static bool controls_observed;
static bool af_ready,focus_pending;
static uint16_t af_min_dac,af_max_dac,af_current_dac,af_prev_dac,pending_focus_dac;
static uint32_t af_applied_after;
static struct NezhaCameraRingState ring_state;
static void *ring_maps[NEZHA_CAMERA_RING_SLOTS];
static uint32_t selected_sensor_id=NEZHA_CAM_SENSOR_WIDE;
static uint32_t selected_mode_index=0;
static uint32_t available_sensor_mask=(1u<<NEZHA_CAM_SENSOR_WIDE);
static uint32_t optical_zoom_target_q16=0x30000u; /* 3.0x */
static uint32_t optical_zoom_actual_q16=0x30000u;
static bool optical_zoom_pending=false;
static bool optical_zoom_ready=false;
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

static bool continuing(void *context)
{
    (void)context;
    lck_mtx_lock(&camera_mutex);
    const bool on=opened && !failure && (!header.sequence || elapsed_ms(last_read)<3000);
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

static bool take_zoom(void *context,uint32_t *target_ratio_q16)
{
    (void)context;
    lck_mtx_lock(&camera_mutex);
    const bool take=opened && !failure && optical_zoom_pending;
    if (take) {
        *target_ratio_q16=optical_zoom_target_q16;
        optical_zoom_pending=false;
    }
    lck_mtx_unlock(&camera_mutex);
    return take;
}

static void update_zoom_state(void *context,bool ready,uint32_t actual_ratio_q16)
{
    (void)context;
    lck_mtx_lock(&camera_mutex);
    optical_zoom_ready=ready;
    if (ready) optical_zoom_actual_q16=actual_ratio_q16;
    lck_mtx_unlock(&camera_mutex);
}

static int device_ioctl(dev_t dev,u_long command,caddr_t data,int flags,struct proc *process)
{
    (void)dev;(void)flags;(void)process;
    if (!data) return EINVAL;

    if (command==NEZHA_CAMERA_QUERY_CAPS_IOCTL) {
        struct nezha_camera_caps *caps=(void *)data;
        bzero(caps,sizeof(*caps));
        lck_mtx_lock(&camera_mutex);
        caps->version=NEZHA_CAMERA_RING_VERSION;
        caps->sensor_mask=available_sensor_mask;
        caps->active_sensor=selected_sensor_id;
        caps->feature_flags=NEZHA_CAMERA_CAP_ZERO_COPY_RING |
            ((available_sensor_mask & ~(1u<<NEZHA_CAM_SENSOR_WIDE)) ? NEZHA_CAMERA_CAP_MULTI_SENSOR : 0u) |
            ((available_sensor_mask & (1u<<NEZHA_CAM_SENSOR_TELE)) ? NEZHA_CAMERA_CAP_OPTICAL_ZOOM : 0u);
        caps->zoom_min_q16=0x30000u;      /* 3.00x */
        caps->zoom_max_q16=0x45eb8u;      /* 4.37x */
        caps->focal_min_mm_q16=75u<<16;   /* 75mm */
        caps->focal_max_mm_q16=100u<<16;  /* 100mm */
        lck_mtx_unlock(&camera_mutex);
        return 0;
    }

    if (command==NEZHA_CAMERA_SELECT_SENSOR_IOCTL) {
        const struct nezha_camera_sensor_select *sel=(const void *)data;
        if (sel->sensor_id>=NEZHA_CAM_SENSOR_COUNT) return EINVAL;
        lck_mtx_lock(&camera_mutex);
        int error=0;
        if (!(available_sensor_mask & (1u<<sel->sensor_id))) {
            error=ENODEV;
        } else {
            const uint32_t prev_sid=selected_sensor_id;
            selected_sensor_id=sel->sensor_id;
            selected_mode_index=sel->mode_index;
            request.sensor_id=sel->sensor_id;
            request.mode_index=sel->mode_index;
            if (prev_sid!=sel->sensor_id) {
                control_pending=false;
                control_inflight=false;
                controls_observed=false;
                printf("NEZHA CAMERA: select sensor %u -> %u (mode=%u)\n", prev_sid, sel->sensor_id, sel->mode_index);
            }
        }
        lck_mtx_unlock(&camera_mutex);
        return error;
    }

    if (command==NEZHA_CAMERA_ZOOM_IOCTL) {
        struct nezha_camera_zoom_cmd *zc=(void *)data;
        uint32_t req_q16=zc->target_ratio_q16;
        if (req_q16<0x30000u) req_q16=0x30000u;
        if (req_q16>0x45eb8u) req_q16=0x45eb8u;
        lck_mtx_lock(&camera_mutex);
        int error=0;
        if (!opened || !worker_active) {
            error=ENXIO;
        } else if (selected_sensor_id!=NEZHA_CAM_SENSOR_TELE) {
            error=ENODEV;
        } else {
            if (!(zc->flags & NEZHA_CAMERA_ZOOM_FLAG_QUERY)) {
                optical_zoom_target_q16=req_q16;
                optical_zoom_pending=true;
            }
            const uint32_t cur=optical_zoom_ready ? optical_zoom_actual_q16 : optical_zoom_target_q16;
            zc->actual_ratio_q16=cur;
            /* Map 3.00x..4.37x (0x30000..0x45eb8) linearly to 75..100mm Q16.16 */
            const uint64_t span=(uint64_t)(cur-0x30000u);
            zc->focal_mm_q16=(75u<<16)+(uint32_t)((span*(25u<<16))/(0x45eb8u-0x30000u));
            zc->flags=optical_zoom_ready && !optical_zoom_pending ? NEZHA_CAMERA_ZOOM_FLAG_SETTLED : 0u;
        }
        lck_mtx_unlock(&camera_mutex);
        return error;
    }

    if (command==NEZHA_CAMERA_RING_MAP_IOCTL) {
        struct nezha_camera_ring_map *rm=(void *)data;
        bzero(rm,sizeof(*rm));
        lck_mtx_lock(&camera_mutex);
        if (!opened || failure) {
            const int err=failure ? failure : ENXIO;
            lck_mtx_unlock(&camera_mutex);
            return err;
        }
        if (ring_state.mapped) {
            lck_mtx_unlock(&camera_mutex);
            return EBUSY;
        }
        lck_mtx_unlock(&camera_mutex);

        /* Ensure the 3 x 15 MiB write-combined DMA pool is wired before mapping. */
        if (!nezha_camera_native_memory_ensure_pool(36u)) return ENOMEM;
        uint64_t addrs[NEZHA_CAMERA_RING_SLOTS]={0};
        uint32_t slot_bytes=0;
        void *maps[NEZHA_CAMERA_RING_SLOTS]={NULL};
        if (!nezha_camera_native_memory_map_ring(current_task(),addrs,&slot_bytes,maps)) return ENOMEM;

        lck_mtx_lock(&camera_mutex);
        if (!opened || failure || ring_state.mapped) {
            lck_mtx_unlock(&camera_mutex);
            nezha_camera_native_memory_unmap_ring(maps);
            return EBUSY;
        }
        for (unsigned i=0;i<NEZHA_CAMERA_RING_SLOTS;++i) ring_maps[i]=maps[i];
        nezha_camera_ring_set_mapped(&ring_state,true);
        last_read=mach_absolute_time();
        lck_mtx_unlock(&camera_mutex);

        rm->version=NEZHA_CAMERA_RING_VERSION;
        rm->slot_count=NEZHA_CAMERA_RING_SLOTS;
        rm->slot_bytes=slot_bytes;
        rm->flags=0;
        for (unsigned i=0;i<NEZHA_CAMERA_RING_SLOTS;++i) rm->slot_addr[i]=addrs[i];
        printf("NEZHA CAMERA: zero-copy ring mapped slots=%u bytes=%u\n",rm->slot_count,rm->slot_bytes);
        return 0;
    }

    if (command==NEZHA_CAMERA_RING_ACQUIRE_IOCTL) {
        struct nezha_camera_ring_frame *rf=(void *)data;
        uint32_t timeout_ms=rf->timeout_ms;
        if (timeout_ms>5000u) timeout_ms=5000u;
        const uint64_t start=mach_absolute_time();
        lck_mtx_lock(&camera_mutex);
        last_read=start;
        if (!opened || !worker_active || !ring_state.mapped) {
            const int err=failure ? failure : ENXIO;
            lck_mtx_unlock(&camera_mutex);
            return err;
        }
        if (!nezha_camera_ring_begin_wait(&ring_state)) {
            lck_mtx_unlock(&camera_mutex);
            return EBUSY;
        }
        int error=0;
        while (!ring_state.frame_ready) {
            if (!opened || failure || !worker_active || !ring_state.mapped) {
                error=failure ? failure : ENXIO;
                break;
            }
            if (timeout_ms==0 || elapsed_ms(start)>=timeout_ms) {
                error=EAGAIN;
                break;
            }
            struct timespec wait={0,20000000};
            const int werr=msleep(&frame_ready,&camera_mutex,PZERO|PCATCH,"nezha-cam-ring",&wait);
            if (werr && werr!=EWOULDBLOCK) { error=werr; break; }
        }
        if (!error) {
            uint32_t slot=0;
            struct hakios_camera_frame hdr;
            if (!nezha_camera_ring_claim(&ring_state,&slot,&hdr)) {
                error=EAGAIN;
            } else {
                rf->slot_index=slot;
                rf->header=hdr;
                last_read=mach_absolute_time();
                ++completed_reads;
            }
        } else {
            nezha_camera_ring_end_wait(&ring_state);
        }
        lck_mtx_unlock(&camera_mutex);
        return error;
    }

    if (command==NEZHA_CAMERA_RING_RELEASE_IOCTL) {
        const uint32_t slot=*(const uint32_t *)data;
        lck_mtx_lock(&camera_mutex);
        const bool ok=nezha_camera_ring_release(&ring_state,slot);
        if (ok) last_read=mach_absolute_time();
        lck_mtx_unlock(&camera_mutex);
        if (!ok) return EINVAL;
        wakeup(&ring_state);
        return 0;
    }

    if (command!=NEZHA_CAMERA_EXPOSURE_IOCTL) return ENOTTY;
    const struct hakios_camera_command *input=(const void *)data;
    if (input->command==HAKIOS_CAMERA_FOCUS) {
        if (input->bytes || input->b || input->c || input->d || input->a>NezhaCameraAk7316MaxDac)
            return EINVAL;
        lck_mtx_lock(&camera_mutex);
        int error=0;
        if (!opened || !worker_active) error=ENXIO;
        else if (failure) error=failure;
        else if (!af_ready) error=ENODEV;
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
    struct NezhaCameraOvxControlPlan plan={0};
    lck_mtx_lock(&camera_mutex);
    const uint32_t cur_sid=selected_sensor_id;
    lck_mtx_unlock(&camera_mutex);
    if (cur_sid==NEZHA_CAM_SENSOR_WIDE) {
        if (!nezha_camera_ovx10500u_control_plan(&controls,&plan)) return EINVAL;
    } else {
        const struct NezhaCameraSensorDescriptor *sd=nezha_camera_sensor_desc(cur_sid);
        if (!sd) return EINVAL;
        uint32_t fll=controls.frame_lines ? controls.frame_lines : sd->frame_lines_min;
        if (fll<sd->frame_lines_min) fll=sd->frame_lines_min;
        if (fll>sd->frame_lines_max) fll=sd->frame_lines_max;
        uint32_t exp=controls.exposure_lines < 4u ? 4u : controls.exposure_lines;
        if (exp>fll-10u) exp=fll-10u;
        uint32_t gain=controls.gain_q8 < sd->gain_unity ? sd->gain_unity : controls.gain_q8;
        if (gain>sd->gain_max) gain=sd->gain_max;
        if (gain>0xffffu) gain=0xffffu;
        plan.exposure_lines=exp;
        plan.frame_lines=fll;
        plan.analog_gain_q8=(uint16_t)gain;
    }
    lck_mtx_lock(&camera_mutex);
    int error=0;
    if (!opened || !worker_active) error=ENXIO;
    else if (failure) error=failure;
    else if (control_pending || control_inflight) error=EBUSY;
    else {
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
    if (!frame || !bytes || bytes>FrameBytes || !ticks || !layout ||
        !layout->width || !layout->height || !layout->stride) return false;
    const unsigned slot_idx=nezha_camera_native_memory_index_of(frame);
    lck_mtx_lock(&camera_mutex);
    const bool use_ring=opened && ring_state.mapped && slot_idx<NEZHA_CAMERA_RING_SLOTS;
    const bool copy=!use_ring && opened && !reading && read_wanted;
    struct hakios_camera_frame completed={0};
    if (use_ring || copy) {
        memcpy(completed.magic,HAKIOS_CAMERA_MAGIC,8);
        completed.header_bytes=sizeof(completed);
        completed.width=layout->width;completed.height=layout->height;completed.stride=layout->stride;
        completed.format=1;
        completed.bayer=(selected_sensor_id==NEZHA_CAM_SENSOR_WIDE) ? 3u :
                        (selected_sensor_id==NEZHA_CAM_SENSOR_FRONT) ? 2u :
                        (selected_sensor_id==NEZHA_CAM_SENSOR_ULTRA) ? 1u : 1u;
        completed.black=64;
        completed.sequence=sequence;completed.time=ticks;completed.focus=HAKIOS_CAMERA_NO_FOCUS;
        completed.sensor=selected_sensor_id;
        if (af_ready) {
            const bool settled=!af_applied_after || sequence>af_applied_after+1u;
            completed.focus=settled ? af_current_dac : af_prev_dac;
            completed.sensor=(0xAFu<<24) | (((uint32_t)af_max_dac & 0xFFFu)<<12) | ((uint32_t)af_min_dac & 0xFFFu);
        }
        if (controls_observed && !control_inflight && sequence>controls_observed_after) {
            /* Values read at this earlier completed-frame boundary. This
             * is a register snapshot; no per-frame exposure is fabricated. */
            completed.reserved[0]=0x4f565852u;
            completed.reserved[1]=observed_controls.exposure_lines;
            completed.reserved[2]=observed_controls.analog_gain_q8;
            completed.reserved[3]=observed_controls.frame_lines;
            completed.reserved[4]=controls_observed_after;
            if (!control_pending) {
                if (selected_sensor_id==NEZHA_CAM_SENSOR_WIDE) {
                    (void)nezha_camera_frame_exposure(&completed,&observed_controls,
                        controls_observed_after,sequence);
                } else {
                    const struct NezhaCameraSensorDescriptor *sd=nezha_camera_sensor_desc(selected_sensor_id);
                    if (sd) {
                        completed.exposure_lines=observed_controls.exposure_lines;
                        completed.line_ns=sd->line_ns;
                        completed.gain=observed_controls.analog_gain_q8;
                        completed.gain_unity=256u;
                        completed.gain_max=sd->gain_max;
                        completed.frame_lines=observed_controls.frame_lines;
                        completed.frame_lines_min=sd->frame_lines_min;
                        completed.frame_lines_max=sd->frame_lines_max;
                        completed.margin=10u;
                    }
                }
            }
        }
    }
    if (use_ring) {
        const bool offered=nezha_camera_ring_offer(&ring_state,slot_idx,&completed);
        lck_mtx_unlock(&camera_mutex);
        if (offered) {
            wakeup(&frame_ready);
            /* Hold this DMA slot out of VFE RDI0 while Metal Compute ISP reads
             * it zero-copy. Service the other two DMA slots every 2 ms so VFE
             * never overflows (bounded 120 ms safety cap). */
            const uint64_t wait_start=mach_absolute_time();
            bool complete=true;
            for (;;) {
                lck_mtx_lock(&camera_mutex);
                const bool held=opened && nezha_camera_ring_slot_held(&ring_state,slot_idx);
                if (!held) { lck_mtx_unlock(&camera_mutex); break; }
                if (elapsed_ms(wait_start)>=120) {
                    nezha_camera_ring_expire(&ring_state,slot_idx);
                    lck_mtx_unlock(&camera_mutex);
                    break;
                }
                struct timespec wait={0,2000000};
                (void)msleep(&ring_state,&camera_mutex,PZERO,"nezha-cam-hold",&wait);
                lck_mtx_unlock(&camera_mutex);
                if (!nezha_camera_native_capture_service_copy(frame)) {
                    complete=false;
                    lck_mtx_lock(&camera_mutex);
                    nezha_camera_ring_expire(&ring_state,slot_idx);
                    lck_mtx_unlock(&camera_mutex);
                    break;
                }
            }
            if (!complete) return !continuing(NULL);
        }
        if (sequence==1)
            printf("NEZHA CAMERA: zero-copy first frame sensor=%u slot=%u seq=%u bytes=%u ticks=%llu\n",
                selected_sensor_id,slot_idx,sequence,(unsigned)bytes,(unsigned long long)ticks);
        return true;
    }
    if (copy) {
        /* Copy only for an actual pending read. Preserve an already
         * published frame until its reader consumes it; while the ISP
         * holds its user buffer, DMA can return frames without another
         * 15 MiB staging overwrite. A read during this copy remains a
         * request for this same result. Close still joins the worker. */
        frame_ready=false;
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
        if (opened && complete) { header=completed;frame_ready=true;read_wanted=false;++staging_copies; }
        lck_mtx_unlock(&camera_mutex);
        if (!complete) return !continuing(NULL);
    }
    wakeup(&frame_ready);
    if (sequence==1) {
        const size_t mid=(bytes>16u) ? (bytes/2u) : 0u;
        printf("NEZHA CAMERA: native first frame sensor=%u seq=%u %ux%u bayer=%u bytes=%u px0=%02x,%02x,%02x,%02x mid=%02x,%02x,%02x,%02x\n",
            selected_sensor_id,sequence,layout->width,layout->height,completed.bayer,(unsigned)bytes,
            frame[0],frame[1],frame[2],frame[3],frame[mid],frame[mid+1],frame[mid+2],frame[mid+3]);
    }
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
    const bool okay=!continuing(NULL) || (eligible && nezha_camera_native_capture(&request,&result));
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
    if (!made || opened || worker_active || reading) {
        lck_mtx_unlock(&camera_mutex);return EBUSY;
    }
    if (restart_blocked) {
        lck_mtx_unlock(&camera_mutex);return EIO;
    }
    opened=worker_active=true;frame_ready=read_wanted=false;failure=0;
    staging_copies=staging_skipped=completed_reads=0;
    control_pending=control_inflight=false;
    controls_observed=false;controls_observed_after=0;
    af_ready=focus_pending=false;
    af_min_dac=af_max_dac=af_current_dac=af_prev_dac=pending_focus_dac=0;af_applied_after=0;
    nezha_camera_ring_reset(&ring_state);
    optical_zoom_pending=false;
    bzero(&result,sizeof(result));
    bzero(&header,sizeof(header));last_read=mach_absolute_time();
    lck_mtx_unlock(&camera_mutex);
    thread_t thread=THREAD_NULL;
    /* Qualcomm's camera work queue uses a dedicated high-priority owner.
     * Keep this sole XNU worker ahead of general background kernel work;
     * existing bounded copies, waits and the Stop gate stay unchanged. */
    const kern_return_t started=kernel_thread_start_priority(worker,NULL,BASEPRI_PREEMPT,&thread);
    if (started!=KERN_SUCCESS) {
        lck_mtx_lock(&camera_mutex);opened=worker_active=false;lck_mtx_unlock(&camera_mutex);
        return EIO;
    }
    thread_deallocate(thread);
    return 0;
}

static int device_close(dev_t dev,int flags,int type,struct proc *process)
{
    (void)dev;(void)flags;(void)type;(void)process;
    lck_mtx_lock(&camera_mutex);
    opened=false;frame_ready=read_wanted=false;control_pending=false;focus_pending=false;
    nezha_camera_ring_close(&ring_state);
    lck_mtx_unlock(&camera_mutex);
    nezha_camera_native_capture_request_stop();
    wakeup(&frame_ready);
    wakeup(&ring_state);
    const uint64_t start=mach_absolute_time();
    lck_mtx_lock(&camera_mutex);
    while (worker_active && elapsed_ms(start)<5000) {
        struct timespec wait={0,10000000};
        (void)msleep(&worker_active,&camera_mutex,PZERO,"nezha-camera-stop",&wait);
    }
    void *maps_to_free[NEZHA_CAMERA_RING_SLOTS]={NULL};
    for (unsigned i=0;i<NEZHA_CAMERA_RING_SLOTS;++i) {
        maps_to_free[i]=ring_maps[i];
        ring_maps[i]=NULL;
    }
    nezha_camera_ring_reset(&ring_state);
    const int error=worker_active ? EBUSY:0;
    lck_mtx_unlock(&camera_mutex);
    nezha_camera_native_memory_unmap_ring(maps_to_free);
    return error;
}

static int device_read(dev_t dev,struct uio *uio,int flags)
{
    (void)dev;
    if (uio_resid(uio)!=(user_ssize_t)(sizeof(header)+FrameBytes)) return EINVAL;
    const uint64_t start=mach_absolute_time();
    lck_mtx_lock(&camera_mutex);last_read=start;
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
    const struct hakios_camera_frame complete=header;
    lck_mtx_unlock(&camera_mutex);
    int error=uiomove((caddr_t)&complete,(int)sizeof(complete),uio);
    if (!error) error=uiomove((caddr_t)staging,FrameBytes,uio);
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
        vnode_specrdev(node)==camera_dev;
}

bool nezha_camera_native_device_init(const uint8_t *profile,size_t profile_bytes,
    const uint8_t *database,size_t database_bytes,bool AF_readonly_probe)
{
    if (made || !profile ||
        (profile_bytes!=NezhaCameraProfileCapacity && profile_bytes!=NezhaCameraProfileLegacyCapacity) ||
        !database || database_bytes!=0x20000)
        return false;
    const uint32_t mask=nezha_camera_profile_sensor_mask(profile,profile_bytes);
    if (!(mask & (1u<<NEZHA_CAM_SENSOR_WIDE))) return false;
    available_sensor_mask=mask;
    selected_sensor_id=NEZHA_CAM_SENSOR_WIDE;
    staging=(uint8_t *)IOMallocData(FrameBytes);
    if (!staging) return false;
    static const struct NezhaCameraFrameConsumer consumer={NULL,continuing,delivered};
    static const struct NezhaCameraNativeControlConsumer controls={
        NULL,take_controls,completed_controls,readback_controls,
        take_focus,update_focus_state,take_zoom,update_zoom_state
    };
    request=(struct NezhaCameraNativeCaptureRequest){.profile=profile,.profile_bytes=profile_bytes,
        .sensor_id=NEZHA_CAM_SENSOR_WIDE,.mode_index=0,
        .isolated_sensor_votes=true,.slot=80,.bank=10,.asid=0xfc00,.cci_queue_words=NezhaCameraCciCanoeQueue0Words,
        .command_database=database,.database_bytes=database_bytes,.checkpoint=checkpoint,.consumer=&consumer,.controls=&controls,
        .AF_readonly_probe=AF_readonly_probe,.AF_enable=true};
    printf("NEZHA CAMERA: native device initialized sensor_mask=%#x (ring=3x15MiB)\n",mask);
    const int major=cdevsw_add(-1,&device_methods);
    camera_dev=major>=0 ? makedev(major,0):0;
    made=major>=0 && devfs_make_node(camera_dev,DEVFS_CHAR,MobileUid,MobileGid,0600,"nezha-camera")!=NULL;
    if (!made) { IOFreeData(staging,FrameBytes);staging=NULL; }
    return made;
}
