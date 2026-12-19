/* SPDX-License-Identifier: MIT */
#include "NezhaCameraDeviceBackend.h"
#include "NezhaCameraFactory.h"
#include "NezhaCameraGpuIsp.h"
#include "upstream/hakios/hakios.camera.h"
#include "../NezhaCameraControl.h"
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern void nezha_camera_gpu_isp_register_ring_slot(unsigned slot_index, const void *base, size_t bytes) __attribute__((weak));
extern void nezha_camera_gpu_isp_clear_ring_slots(void) __attribute__((weak));

enum { MaxRawBytes=4096*3072*5/4, FrameBytes=sizeof(struct hakios_camera_frame)+MaxRawBytes };
enum { Unavailable=-12783 };
static struct {
    dispatch_source_t timer;
    dispatch_queue_t queue;
    uint8_t *frame;
    NezhaFigObject stream;
    int fd;
    unsigned busy;
    uintptr_t reservation;
    uint64_t last_sequence,last_time;
    unsigned recoveries;
    int stopped_error;
    bool bound;
    /* Phase 2 zero-copy DMA ring state */
    bool ring_active;
    struct nezha_camera_ring_map ring_map;
    uint32_t active_slot;
    /* Phase 3 multi-sensor & zoom state */
    uint32_t selected_sensor;
    unsigned aux_empty_ticks;
    struct nezha_camera_caps caps;
} reader={.fd=-1};

static bool ready(void *context)
{
    static unsigned reported;
    (void)context;
    const int exists=access("/dev/nezha-camera",F_OK);
    const int presence_error=exists ? errno:0;
    if (__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<4) {
        const int readable=access("/dev/nezha-camera",R_OK);
        const int read_error=readable ? errno:0;
        struct stat info={0};
        const int metadata=stat("/dev/nezha-camera",&info);
        const int metadata_error=metadata ? errno:0;
        fprintf(stderr,"nezha-camera: native node exists=%u errno=%d readable=%u errno=%d stat=%d uid=%u euid=%u owner=%u mode=%o\n",
            (unsigned)(exists==0),presence_error,(unsigned)(readable==0),read_error,metadata_error,
            (unsigned)getuid(),(unsigned)geteuid(),(unsigned)info.st_uid,(unsigned)info.st_mode);
    }
    return exists==0;
}

static void teardown_ring_locked(void)
{
    if (reader.ring_active) {
        if (nezha_camera_gpu_isp_clear_ring_slots) nezha_camera_gpu_isp_clear_ring_slots();
        reader.ring_active=false;
        memset(&reader.ring_map,0,sizeof(reader.ring_map));
    }
}

static void try_setup_ring_locked(void)
{
    teardown_ring_locked();
    if (reader.fd<0) return;
    memset(&reader.caps,0,sizeof(reader.caps));
    if (ioctl(reader.fd,NEZHA_CAMERA_QUERY_CAPS_IOCTL,&reader.caps)==0 &&
        reader.caps.active_sensor!=reader.selected_sensor &&
        (reader.caps.sensor_mask & (1u<<reader.selected_sensor))) {
        struct nezha_camera_sensor_select sel={.sensor_id=reader.selected_sensor,.mode_index=0};
        if (ioctl(reader.fd,NEZHA_CAMERA_SELECT_SENSOR_IOCTL,&sel)==0) {
            /* Persist selected_sensor_id across close/reopen so worker starts on that sensor. */
            (void)close(reader.fd);
            reader.fd=open("/dev/nezha-camera",O_RDONLY|O_NONBLOCK|O_CLOEXEC);
            if (reader.fd<0) return;
            (void)ioctl(reader.fd,NEZHA_CAMERA_QUERY_CAPS_IOCTL,&reader.caps);
        }
    }
    struct nezha_camera_ring_map rm={0};
    if (ioctl(reader.fd,NEZHA_CAMERA_RING_MAP_IOCTL,&rm)==0 &&
        rm.version==NEZHA_CAMERA_RING_VERSION &&
        rm.slot_count==NEZHA_CAMERA_RING_SLOTS &&
        rm.slot_bytes>=MaxRawBytes) {
        reader.ring_map=rm;
        reader.ring_active=true;
        if (nezha_camera_gpu_isp_register_ring_slot) {
            for (unsigned i=0;i<rm.slot_count;++i) {
                nezha_camera_gpu_isp_register_ring_slot(i,(const void *)(uintptr_t)rm.slot_addr[i],rm.slot_bytes);
            }
        }
        fprintf(stderr,"nezha-camera: zero-copy DMA ring active slots=%u bytes=%u sensor_mask=%#x\n",
            rm.slot_count,rm.slot_bytes,reader.caps.sensor_mask);
    }
}

static void released(void *context)
{
    const uintptr_t encoded=(uintptr_t)context;
    if (encoded) {
        const uint32_t slot=(uint32_t)(encoded-1u);
        if (reader.fd>=0 && reader.ring_active && slot<NEZHA_CAMERA_RING_SLOTS) {
            (void)ioctl(reader.fd,NEZHA_CAMERA_RING_RELEASE_IOCTL,&slot);
        }
    }
    __atomic_store_n(&reader.busy,0u,__ATOMIC_RELEASE);
}

static void frame_ready(void *context)
{
    const char *failure_step="read";
    int status=0;
    ssize_t bytes=0;
    int read_error=0;
    if ((uintptr_t)context!=reader.reservation || reader.fd<0 || !reader.stream ||
        __atomic_exchange_n(&reader.busy,1u,__ATOMIC_ACQ_REL)) return;

    struct hakios_camera_frame header;
    const uint8_t *raw_ptr=NULL;
    size_t raw_bytes=0;
    void *release_ctx=NULL;

    if (reader.ring_active) {
        struct nezha_camera_ring_frame rf={0};
        rf.timeout_ms=50; /* wait up to 50ms so kernel ring offer() sees waiter_active=1 */
        if (ioctl(reader.fd,NEZHA_CAMERA_RING_ACQUIRE_IOCTL,&rf)!=0) {
            read_error=errno;
            if (read_error==EAGAIN || read_error==EWOULDBLOCK) {
                if ((reader.selected_sensor==2u || reader.selected_sensor==3u) &&
                    reader.last_sequence==0 && ++reader.aux_empty_ticks>=140u) {
                    fprintf(stderr,"nezha-camera: aux sensor %u ring timed out (0 frames) — falling back to Wide (0)\n",
                        reader.selected_sensor);
                    reader.selected_sensor=0u;
                    reader.aux_empty_ticks=0u;
                    goto failed;
                }
                released(NULL); return;
            }
            failure_step="ring-acquire";
            goto failed;
        }
        if (rf.slot_index>=NEZHA_CAMERA_RING_SLOTS) { failure_step="ring-slot"; goto failed; }
        header=rf.header;
        const uint8_t *slot_ptr=(const uint8_t *)(uintptr_t)reader.ring_map.slot_addr[rf.slot_index];
        raw_bytes=(size_t)header.stride*(size_t)header.height;
        if (!slot_ptr || raw_bytes==0 || raw_bytes>reader.ring_map.slot_bytes || raw_bytes>MaxRawBytes) {
            uint32_t s=rf.slot_index;
            (void)ioctl(reader.fd,NEZHA_CAMERA_RING_RELEASE_IOCTL,&s);
            failure_step="ring-geom";
            goto failed;
        }
        /* Copy sequentially (~1.5ms) from uncached WC DMA ring into L1/L2-cached RAM
         * and immediately release the DMA slot so capture never stalls and ISP/AF/AE
         * runs at full cached 30 FPS instead of 4-6 FPS on WC memory. */
        memcpy(reader.frame+sizeof(header),slot_ptr,raw_bytes);
        {
            uint32_t s=rf.slot_index;
            (void)ioctl(reader.fd,NEZHA_CAMERA_RING_RELEASE_IOCTL,&s);
        }
        reader.active_slot=rf.slot_index;
        raw_ptr=reader.frame+sizeof(header);
        release_ctx=NULL;
        bytes=(ssize_t)(sizeof(header)+raw_bytes);
    } else {
        bytes=read(reader.fd,reader.frame,FrameBytes);
        read_error=bytes<0 ? errno:0;
        if (bytes<0 && (errno==EAGAIN || errno==EWOULDBLOCK)) {
            if ((reader.selected_sensor==2u || reader.selected_sensor==3u) &&
                reader.last_sequence==0 && ++reader.aux_empty_ticks>=250u) {
                fprintf(stderr,"nezha-camera: aux sensor %u timed out (0 frames in 4s) — falling back to Wide (0)\n",
                    reader.selected_sensor);
                reader.selected_sensor=0u;
                reader.aux_empty_ticks=0u;
                goto failed;
            }
            released(NULL); return;
        }
        if (bytes!=FrameBytes) goto failed;
        memcpy(&header,reader.frame,sizeof(header));
        raw_ptr=reader.frame+sizeof(header);
        raw_bytes=(size_t)header.stride*(size_t)header.height;
    }

    failure_step="header";
    if (memcmp(header.magic,HAKIOS_CAMERA_MAGIC,8) || header.header_bytes!=sizeof(header) ||
        header.width<4 || header.width>16384 || (header.width & 3u) ||
        header.height<4 || header.height>16384 || (header.height & 1u) ||
        header.stride<(header.width/4u*5u) || header.format!=1 ||
        header.bayer>3u || header.black!=64 || header.sequence<=reader.last_sequence ||
        header.time<=reader.last_time) goto failed;
    reader.last_sequence=header.sequence;reader.last_time=header.time;
    reader.recoveries=0;
    reader.aux_empty_ticks=0;

    const struct NezhaCameraPreviewFrame geometry={
        header.width,header.height,header.stride,header.bayer,header.black,1023
    };
    failure_step="metadata";
    const char *names[]={"FrameSequence","ExposureLines","LineNanoseconds","AnalogGainQ8",
        "GainUnity","GainMaximum","FrameLengthLines","MinimumFrameLengthLines",
        "MaximumFrameLengthLines","ExposureMargin"};
    const uint32_t controls[]={header.exposure_lines,header.line_ns,header.gain,header.gain_unity,
        header.gain_max,header.frame_lines,header.frame_lines_min,header.frame_lines_max,header.margin};
    CFMutableDictionaryRef metadata=CFDictionaryCreateMutable(NULL,0,
        &kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
    if (!metadata) goto failed;
    const bool has_frame_controls=header.exposure_lines && header.line_ns && header.gain &&
        header.gain_unity && header.gain_max && header.frame_lines && header.frame_lines_min &&
        header.frame_lines_max && header.margin;
    for (unsigned i=0;i<(has_frame_controls ? 10u:1u);++i) {
        CFStringRef key=CFStringCreateWithCString(NULL,names[i],kCFStringEncodingUTF8);
        double value=i ? (double)controls[i-1]:(double)header.sequence;
        CFNumberRef number=CFNumberCreate(NULL,kCFNumberDoubleType,&value);
        if (!key || !number) {
            if (key) CFRelease(key);
            if (number) CFRelease(number);
            CFRelease(metadata);goto failed;
        }
        CFDictionarySetValue(metadata,key,number);
        CFRelease(key);CFRelease(number);
    }
    if (((header.sensor>>24)&0xffu)==0xafu && header.focus<=4095u) {
        const uint32_t af_min=header.sensor & 0xfffu;
        const uint32_t af_max=(header.sensor>>12) & 0xfffu;
        if (af_min<af_max && af_max<=4095u) {
            static unsigned af_seen;
            if (__atomic_fetch_add(&af_seen,1u,__ATOMIC_RELAXED)<2)
                fprintf(stderr,"nezha-camera: AF feedback active pos=%u range=%u..%u\n",
                    header.focus,af_min,af_max);
            const char *af_names[]={"FocusPosition","FocusRangeMin","FocusRangeMax"};
            const double af_vals[]={(double)header.focus,(double)af_min,(double)af_max};
            for (unsigned i=0;i<3u;++i) {
                CFStringRef key=CFStringCreateWithCString(NULL,af_names[i],kCFStringEncodingUTF8);
                CFNumberRef number=CFNumberCreate(NULL,kCFNumberDoubleType,&af_vals[i]);
                if (!key || !number) {
                    if (key) CFRelease(key);
                    if (number) CFRelease(number);
                    CFRelease(metadata);goto failed;
                }
                CFDictionarySetValue(metadata,key,number);
                CFRelease(key);CFRelease(number);
            }
        }
    }
    failure_step="enqueue";
    status=nezha_camera_fig_stream_enqueue(reader.stream,&geometry,raw_ptr,
        raw_bytes,header.time,metadata,released,release_ctx);
    CFRelease(metadata);
    if (!status) return;
failed:
    if (release_ctx) released(release_ctx);
    {
        static unsigned reports;
        if (__atomic_fetch_add(&reports,1u,__ATOMIC_RELAXED)<12)
            fprintf(stderr,"nezha-camera: reader failure step=%s bytes=%lld expected=%u errno=%d status=%d sequence=%llu\n",
                failure_step,(long long)bytes,(unsigned)FrameBytes,read_error,status,
                (unsigned long long)reader.last_sequence);
    }
    if (reader.timer) {
        dispatch_source_cancel(reader.timer);
        dispatch_release(reader.timer);
        reader.timer=NULL;
    }
    teardown_ring_locked();
    if (reader.fd>=0) {
        if (close(reader.fd)) reader.stopped_error=Unavailable;
        reader.fd=-1;
    }
    if (!release_ctx) released(NULL);
    if (reader.stream && !reader.stopped_error && reader.recoveries<3u) {
        const unsigned attempt=++reader.recoveries;
        if (attempt>=2u && (reader.selected_sensor==2u || reader.selected_sensor==3u)) {
            fprintf(stderr,"nezha-camera: aux sensor %u failed recovery — falling back to Wide (0)\n",
                reader.selected_sensor);
            reader.selected_sensor=0u;
            reader.aux_empty_ticks=0u;
        }
        const uintptr_t expected_res=reader.reservation;
        fprintf(stderr,"nezha-camera: scheduling transient reader recovery attempt=%u/3\n",attempt);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,150LL*1000000LL),reader.queue,^{
            if (reader.reservation!=expected_res || !reader.stream || reader.fd>=0 ||
                reader.timer || reader.stopped_error ||
                __atomic_load_n(&reader.busy,__ATOMIC_ACQUIRE)) return;
            reader.fd=open("/dev/nezha-camera",O_RDONLY|O_NONBLOCK|O_CLOEXEC);
            if (reader.fd<0) {
                fprintf(stderr,"nezha-camera: transient reader reopen failed attempt=%u errno=%d\n",attempt,errno);
                return;
            }
            try_setup_ring_locked();
            reader.timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,reader.queue);
            if (!reader.timer) { teardown_ring_locked();close(reader.fd);reader.fd=-1;return; }
            ++reader.reservation;
            reader.last_sequence=reader.last_time=0;
            dispatch_set_context(reader.timer,(void *)reader.reservation);
            dispatch_source_set_event_handler_f(reader.timer,frame_ready);
            dispatch_source_set_timer(reader.timer,DISPATCH_TIME_NOW,16*1000000,2*1000000);
            dispatch_resume(reader.timer);
            fprintf(stderr,"nezha-camera: transient reader reopen succeeded attempt=%u\n",attempt);
        });
    }
}

static int begin(void *context)
{
    static unsigned reported;
    (void)context;
    __block int result=0;
    dispatch_sync(reader.queue,^{
        if (reader.fd>=0) return;
        if (!reader.stream || reader.timer || reader.stopped_error ||
            __atomic_load_n(&reader.busy,__ATOMIC_ACQUIRE)) {
            result=Unavailable;return;
        }
        reader.fd=open("/dev/nezha-camera",O_RDONLY|O_NONBLOCK|O_CLOEXEC);
        if (reader.fd<0) {
            const int error=errno;
            if (__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<4)
                fprintf(stderr,"nezha-camera: native open status=%d errno=%d\n",Unavailable,error);
            result=Unavailable;return;
        }
        try_setup_ring_locked();
        if (__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<4)
            fprintf(stderr,"nezha-camera: native open status=0 errno=0 ring=%u\n",(unsigned)reader.ring_active);
        reader.timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,reader.queue);
        if (!reader.timer) { teardown_ring_locked();close(reader.fd);reader.fd=-1;result=Unavailable;return; }
        ++reader.reservation;
        reader.last_sequence=reader.last_time=0;
        dispatch_set_context(reader.timer,(void *)reader.reservation);
        dispatch_source_set_event_handler_f(reader.timer,frame_ready);
        dispatch_source_set_timer(reader.timer,DISPATCH_TIME_NOW,16*1000000,2*1000000);
        dispatch_resume(reader.timer);
    });
    return result;
}

static int end(void *context)
{
    (void)context;
    dispatch_sync(reader.queue,^{
        static unsigned reports;
        if (__atomic_fetch_add(&reports,1u,__ATOMIC_RELAXED)<12)
            fprintf(stderr,"nezha-camera: reader end fd=%d timer=%u ring=%u sequence=%llu error=%d\n",
                reader.fd,(unsigned)(reader.timer!=NULL),(unsigned)reader.ring_active,
                (unsigned long long)reader.last_sequence,reader.stopped_error);
        ++reader.reservation;
        if (reader.timer) {
            dispatch_source_cancel(reader.timer);
            dispatch_release(reader.timer);reader.timer=NULL;
        }
        teardown_ring_locked();
        if (reader.fd>=0 && close(reader.fd)) reader.stopped_error=Unavailable;
        reader.fd=-1;
    });
    const int status=reader.stopped_error;
    dispatch_sync(reader.queue,^{
        reader.stopped_error=0;
        reader.recoveries=0;
    });
    return status;
}

static int exposure(void *context,const struct hakios_camera_command *command)
{
    (void)context;
    if (!command || command->command!=HAKIOS_CAMERA_EXPOSURE || command->bytes || command->d)
        return Unavailable;
    __block int result=Unavailable;
    dispatch_sync(reader.queue,^{
        if (reader.fd<0 || reader.stopped_error || !reader.timer) return;
        if (!ioctl(reader.fd,NEZHA_CAMERA_EXPOSURE_IOCTL,command)) result=0;
        else if (errno==EBUSY) result=-12781;
    });
    return result;
}

static int focus(void *context,const struct hakios_camera_command *command)
{
    (void)context;
    if (!command || command->command!=HAKIOS_CAMERA_FOCUS || command->bytes || command->b || command->c || command->d)
        return Unavailable;
    __block int result=Unavailable;
    dispatch_sync(reader.queue,^{
        if (reader.fd<0 || reader.stopped_error || !reader.timer) return;
        if (!ioctl(reader.fd,NEZHA_CAMERA_EXPOSURE_IOCTL,command)) result=0;
        else if (errno==EBUSY) result=-12781;
    });
    return result;
}

static int bind_stream(void *context,NezhaFigObject stream)
{
    (void)context;
    if (!stream) (void)end(NULL);
    __block int result=0;
    dispatch_sync(reader.queue,^{
        if (stream && reader.stream && reader.stream!=stream && reader.fd>=0) {
            /* Cleanly hand off hardware reader to the newly active camera stream. */
            ++reader.reservation;
            if (reader.timer) {
                dispatch_source_cancel(reader.timer);
                dispatch_release(reader.timer);reader.timer=NULL;
            }
            teardown_ring_locked();
            (void)close(reader.fd);
            reader.fd=-1;
        }
        reader.stream=stream;
    });
    return result;
}

int nezha_camera_device_backend_select_sensor(uint32_t sensor_id)
{
    if (sensor_id>=NEZHA_CAM_SENSOR_COUNT || !reader.bound) return Unavailable;
    __block int result=0;
    dispatch_sync(reader.queue,^{
        if (reader.selected_sensor==sensor_id) return;
        reader.selected_sensor=sensor_id;
        reader.aux_empty_ticks=0;
        reader.recoveries=0;
        if (reader.fd>=0) {
            /* Cleanly switch active sensor by stopping stream, selecting new sensor, and reopening. */
            ++reader.reservation;
            if (reader.timer) {
                dispatch_source_cancel(reader.timer);
                dispatch_release(reader.timer);reader.timer=NULL;
            }
            teardown_ring_locked();
            {
                struct nezha_camera_sensor_select sel={.sensor_id=sensor_id,.mode_index=0};
                (void)ioctl(reader.fd,NEZHA_CAMERA_SELECT_SENSOR_IOCTL,&sel);
            }
            (void)close(reader.fd);
            reader.fd=open("/dev/nezha-camera",O_RDONLY|O_NONBLOCK|O_CLOEXEC);
            if (reader.fd<0) { result=Unavailable; return; }
            try_setup_ring_locked();
            reader.timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,reader.queue);
            if (!reader.timer) { teardown_ring_locked();close(reader.fd);reader.fd=-1;result=Unavailable;return; }
            ++reader.reservation;
            reader.last_sequence=reader.last_time=0;
            dispatch_set_context(reader.timer,(void *)reader.reservation);
            dispatch_source_set_event_handler_f(reader.timer,frame_ready);
            dispatch_source_set_timer(reader.timer,DISPATCH_TIME_NOW,16*1000000,2*1000000);
            dispatch_resume(reader.timer);
        }
    });
    return result;
}

int nezha_camera_device_backend_set_optical_zoom(float zoom_ratio)
{
    if (!reader.bound) return Unavailable;
    if (zoom_ratio<3.0f) zoom_ratio=3.0f;
    if (zoom_ratio>4.37f) zoom_ratio=4.37f;
    const uint32_t q16=(uint32_t)(zoom_ratio*65536.0f+0.5f);
    __block int result=Unavailable;
    dispatch_sync(reader.queue,^{
        if (reader.fd<0 || reader.stopped_error) return;
        struct nezha_camera_zoom_cmd cmd={.target_ratio_q16=q16,.flags=0};
        if (ioctl(reader.fd,NEZHA_CAMERA_ZOOM_IOCTL,&cmd)==0) result=0;
    });
    return result;
}

int nezha_camera_device_backend_set_torch(float level)
{
    int tfd=open("/dev/nezha-torch",O_WRONLY|O_NONBLOCK|O_CLOEXEC);
    if (tfd<0) return Unavailable;
    if (level<0.0f) level=0.0f;
    if (level>1.0f) level=1.0f;
    uint32_t permille=(uint32_t)(level*1000.0f+0.5f);
    if (level>0.0f && permille==0u) permille=50u;
    if (permille>1000u) permille=1000u;
    const ssize_t wrote=write(tfd,&permille,sizeof(permille));
    close(tfd);
    return wrote==(ssize_t)sizeof(permille) ? 0 : Unavailable;
}

int nezha_camera_device_backend_bind(void)
{
    if (reader.bound) return 0;
    reader.frame=malloc(FrameBytes);
    if (!reader.frame) return Unavailable;
    reader.queue=dispatch_queue_create("org.unixnu.nezha.camera.reader",DISPATCH_QUEUE_SERIAL);
    if (!reader.queue) { free(reader.frame);reader.frame=NULL;return Unavailable; }
    const struct NezhaCameraFigBackend backend={.begin=begin,.end=end,.bind_stream=bind_stream,.exposure=exposure,.focus=focus};
    const int status=nezha_camera_factory_bind(&backend,ready);
    if (status) { dispatch_release(reader.queue);reader.queue=NULL;free(reader.frame);reader.frame=NULL;return status; }
    reader.bound=true;
    return 0;
}
