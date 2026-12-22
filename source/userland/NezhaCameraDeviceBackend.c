/* SPDX-License-Identifier: MIT */
#include "NezhaCameraDeviceBackend.h"
#include "NezhaCameraFactory.h"
#include "NezhaRouteProtocol.h"
#include "NezhaCameraZoom.h"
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

enum { RawBytes=4096*3072*5/4, FrameBytes=sizeof(struct hakios_camera_frame)+RawBytes };
enum { Unavailable=-12783 };
struct Port {
    const char *path;
    unsigned lens;
    NezhaFigObject stream;
};
static struct Port back={"/dev/nezha-camera",NzMain,NULL};
static struct Port front={"/dev/nezha-camera-front",NzSelfie,NULL};
static struct NezhaCameraFigBackend front_backend;
static struct {
    struct Port *port;
    dispatch_source_t timer;
    dispatch_queue_t queue;
    uint8_t *frame;
    NezhaFigObject stream;
    int fd;
    unsigned busy;
    uintptr_t reservation;
    uint64_t last_sequence,last_time;
    unsigned recoveries;
    uint64_t selected_token;
    unsigned selected_lens;
    uint64_t recovered_base_token;
    int stopped_error;
    bool bound;
} reader={.fd=-1};

/* Active and idle requests share the one camera-service owner. */
#ifdef NEZHA_CAMERA_LIGHT
#include "NezhaCameraStreamLight.h"
#include "NezhaIdleTorch.h"
static int lamp_fd=-1;
static unsigned acknowledged_level;
static int reserve_lamp(void) { return open(back.path,O_RDONLY|O_NONBLOCK|O_CLOEXEC); }
static int release_lamp(int fd) { return close(fd)?errno:0; }
static int send_lamp(int fd,unsigned op,unsigned level)
{
    struct hakios_camera_command c={5,0,op,level,0,0};
    return ioctl(fd,NEZHA_CAMERA_CONTROL_IOCTL,&c)?errno:0;
}
static const struct NzTorchIo lamp_ops={reserve_lamp,send_lamp,release_lamp};
#include <mach/mach_time.h>
static uint64_t flash_requested_at;
uint64_t nz_light_still_time(void)
{
    mach_timebase_info_data_t rate;
    if (mach_timebase_info(&rate)!=0) return 0;
    return nz_light_exposed_after(mach_absolute_time(),rate.numer,rate.denom);
}
void nz_photo_flash_setting(int flash)
{
    __atomic_store_n(&flash_requested_at,flash==1?mach_absolute_time():0,__ATOMIC_RELEASE);
}
bool nz_photo_flash_requested(void)
{
    uint64_t when=__atomic_exchange_n(&flash_requested_at,0,__ATOMIC_ACQ_REL);
    uint64_t now=mach_absolute_time();
    mach_timebase_info_data_t rate;
    return when && now>=when && !mach_timebase_info(&rate) && rate.numer && rate.denom &&
        (now-when)<(500000000ULL*rate.denom)/rate.numer;
}
bool nz_capture_light_command(unsigned op,unsigned level,unsigned duration,struct NzLightRequest *out)
{
    if (!reader.queue || op==NzSystemLight || op>NzShutterLight) return false;
    __block int result=ENODEV;
    __block unsigned actual=0;
    dispatch_sync(reader.queue,^{
        if (reader.stopped_error) return;
        if (!reader.port && reader.fd<0 && !reader.timer) {
            result=nz_idle_torch(&lamp_fd,&lamp_ops,op,level,duration);
        } else {
            if (reader.port!=&back || reader.fd<0 || !reader.timer) return;
            struct hakios_camera_command c={5,0,op,level,duration,0};
            result=ioctl(reader.fd,NEZHA_CAMERA_CONTROL_IOCTL,&c)?errno:0;
        }
        if (op==NzViewfinderLight && !result) acknowledged_level=level;
        if (op==NzQueryLight && result!=EALREADY) acknowledged_level=0;
        actual=acknowledged_level;
    });
    bool torch=result==EALREADY && op==NzQueryLight;
    if (out) *out=(struct NzLightRequest){1,op,level,duration,torch?NzViewfinderLight:0,torch?actual:0u};
    if (op) fprintf(stderr,"nezha-camera: stream light op=%u level=%u duration=%u status=%d\n",
        op,level,duration,result);
    return !result || torch;
}
#endif

static bool ready(void *context)
{
    static unsigned reported;
    (void)context;
    /* HakiOS's vendor discovery tests presence. access(R_OK) uses real
     * credentials, while the later open is the actual capture permission
     * check. Registering a device must not begin a hardware reservation. */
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

static void released(void *context)
{
    (void)context;
    __atomic_store_n(&reader.busy,0u,__ATOMIC_RELEASE);
}

/* A camera SENSOR control checks exactly one physical ID, and returns
 * no bytes. Successful selection does not confirm delivery: the token
 * and Bayer layout must arrive on the first completed RAW frame. */
static int sensor_command(unsigned lens,uint64_t token)
{
    if (lens<NzSelfie || lens>NzLong || token>UINT32_MAX) return EINVAL;
    struct hakios_camera_command cmd=nz_sensor_command(lens,(uint32_t)token);
    return ioctl(reader.fd,NEZHA_CAMERA_CONTROL_IOCTL,&cmd)?errno:0;
}
static void frame_ready(void *context)
{
    const char *failure_step="read";
    int status=0;
    if ((uintptr_t)context!=reader.reservation || reader.fd<0 || !reader.stream ||
        __atomic_exchange_n(&reader.busy,1u,__ATOMIC_ACQ_REL)) return;
    const ssize_t bytes=read(reader.fd,reader.frame,FrameBytes);
    const int read_error=bytes<0 ? errno:0;
    if (bytes<0 && (errno==EAGAIN || errno==EWOULDBLOCK)) { released(NULL);return; }
    struct hakios_camera_frame header;
    if (bytes<(ssize_t)sizeof(header) || bytes>FrameBytes) goto failed;
    failure_step="header";
    memcpy(&header,reader.frame,sizeof(header));
    const bool tagged=header.reserved[0]==NZ_ROUTE_TAG;
    const uint32_t lens=tagged?header.reserved[1]:NzMain;
    const uint64_t token=tagged?((uint64_t)header.reserved[3]<<32)|header.reserved[2]:0;
    const uint32_t pitch=lens==NzLong?5104:5120;
    const uint32_t payload=pitch*3072;
    if (!reader.port || (reader.port==&front)!=(lens==NzSelfie) ||
        (lens==NzSelfie && !tagged) || lens<NzSelfie || lens>NzLong || (tagged && (!token || token>UINT32_MAX)) ||
        bytes!=(ssize_t)(sizeof(header)+payload)) goto failed;
    if (memcmp(header.magic,HAKIOS_CAMERA_MAGIC,8) || header.header_bytes!=sizeof(header) ||
        header.width!=(lens==NzLong?4080u:4096u) || header.height!=3072 || header.stride!=pitch || header.format!=1 ||
        header.bayer>3 || (!tagged && header.bayer!=3) || header.black!=64 || !header.sequence || (!tagged && header.sequence<=reader.last_sequence) ||
        header.time<=reader.last_time) goto failed;
    reader.last_sequence=header.sequence;reader.last_time=header.time;
    reader.recoveries=0;
    const struct NezhaCameraPreviewFrame geometry={header.width,3072,pitch,header.bayer,64,1023};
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
    if (tagged) {
        if (!(header.reserved[4]&(1u<<lens))) {CFRelease(metadata);goto failed;}
        double available=header.reserved[4];
        CFNumberRef mask=CFNumberCreate(NULL,kCFNumberDoubleType,&available);
        if (!mask) {CFRelease(metadata);goto failed;}
        CFDictionarySetValue(metadata,CFSTR("NezhaAvailableLenses"),mask);CFRelease(mask);
        /* Reopen restores the initial physical lens at token 1. Retain
         * its logical generation when the last acknowledged route was
         * that very lens and no auxiliary stream has been requested. */
        const uint64_t effective=reader.recovered_base_token && token==1 && lens==reader.port->lens &&
            reader.selected_lens==lens ? reader.recovered_base_token:token;
        double l=lens,t=(double)effective;
        CFNumberRef a=CFNumberCreate(NULL,kCFNumberDoubleType,&l);
        CFNumberRef b=CFNumberCreate(NULL,kCFNumberDoubleType,&t);
        if (a && b) {
            CFDictionarySetValue(metadata,CFSTR("NezhaLens"),a);
            CFDictionarySetValue(metadata,CFSTR("NezhaRouteToken"),b);
        }
        if (a) CFRelease(a);
        if (b) CFRelease(b);
        if (!a || !b) { CFRelease(metadata); goto failed; }
    }
    failure_step="enqueue";
    status=nezha_camera_fig_stream_enqueue(reader.stream,&geometry,reader.frame+sizeof(header),

        payload,header.time,metadata,released,NULL);
    CFRelease(metadata);
    if (!status) return;
failed:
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
    if (reader.fd>=0) {
        if (close(reader.fd)) reader.stopped_error=Unavailable;
        reader.fd=-1;
    }
    released(NULL);
    /* A front session with no first frame is a failed start. Repeated
     * immediate power-ups after that fault exhausted the shared receiver
     * on camera177. The descriptor is closed above. Only a new explicit
     * graph activation can try again. A rear graph may bind in between. */
    if (reader.port==&front && !reader.stopped_error && reader.last_sequence==0) {
        ++reader.reservation;
        reader.stream=NULL;
        reader.port=NULL;
        reader.recoveries=0;
        fprintf(stderr,"nezha-camera: front start failed, releasing reader without replay status=%d\n",
            reader.stopped_error);
        return;
    }
    /* Bounded transient recovery: if the capture stream is still active,
     * reopen the native node up to 3 times with a 150 ms backoff instead of
     * leaving the viewfinder permanently frozen. */
    if (reader.stream && reader.port && !reader.stopped_error && reader.recoveries<3u) {
        const unsigned attempt=++reader.recoveries;
        const uintptr_t expected_res=reader.reservation;
        fprintf(stderr,"nezha-camera: scheduling transient reader recovery attempt=%u/3\n",attempt);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,150LL*1000000LL),reader.queue,^{
            if (reader.reservation!=expected_res || !reader.stream || reader.fd>=0 ||
                reader.timer || reader.stopped_error ||
                __atomic_load_n(&reader.busy,__ATOMIC_ACQUIRE)) return;
            reader.fd=open(reader.port->path,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
            if (reader.fd<0) {
                fprintf(stderr,"nezha-camera: transient reader reopen failed attempt=%u errno=%d\n",attempt,errno);
                return;
            }
            /* The new native session resets its route and sequence.
             * Repeat negotiation before accepting a single frame. */
            if (reader.selected_token) {
                bool valid=!sensor_command(reader.port->lens,0);
                if (valid && reader.selected_lens!=reader.port->lens)
                    valid=!sensor_command(reader.selected_lens,reader.selected_token);
                reader.recovered_base_token=reader.selected_lens==reader.port->lens?reader.selected_token:0;
                if (!valid) {
                    close(reader.fd);reader.fd=-1;reader.stopped_error=Unavailable;
                    fprintf(stderr,"nezha-camera: recovery route rejected, release required\n");
                    return;
                }
            }
            reader.timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,reader.queue);
            if (!reader.timer) { close(reader.fd);reader.fd=-1;return; }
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
        struct Port *port=context;
        if (!port || !port->stream || (reader.port && reader.port!=port)) {
            result=Unavailable;return;
        }
        if (reader.fd>=0) return;
        if (reader.timer || reader.stopped_error ||
            __atomic_load_n(&reader.busy,__ATOMIC_ACQUIRE)) {
            result=Unavailable;return;
        }
#ifdef NEZHA_CAMERA_LIGHT
        /* End an idle torch reservation before opening either sensor.
         * Driver close always retires its lamp, even on a lost client. */
        if (nz_idle_end(&lamp_fd,&lamp_ops)) { result=Unavailable; return; }
#endif
        reader.fd=open(port->path,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
        if (reader.fd<0) {
            const int error=errno;
            if (__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<4)
                fprintf(stderr,"nezha-camera: native open status=%d errno=%d\n",Unavailable,error);
            result=Unavailable;return;
        }
        if (__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<4)
            fprintf(stderr,"nezha-camera: native open status=0 errno=0\n");
        reader.timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,reader.queue);
        if (!reader.timer) { close(reader.fd);reader.fd=-1;result=Unavailable;return; }
        reader.recovered_base_token=reader.selected_token=reader.selected_lens=0;
        reader.port=port;
        reader.stream=port->stream;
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
    __block int status=0;
    dispatch_sync(reader.queue,^{
        if (!context || reader.port!=context) return;
        static unsigned reports;
        if (__atomic_fetch_add(&reports,1u,__ATOMIC_RELAXED)<12)
            fprintf(stderr,"nezha-camera: reader end fd=%d timer=%u sequence=%llu error=%d\n",
                reader.fd,(unsigned)(reader.timer!=NULL),(unsigned long long)reader.last_sequence,reader.stopped_error);
        ++reader.reservation;
        if (reader.timer) {
            dispatch_source_cancel(reader.timer);
            dispatch_release(reader.timer);reader.timer=NULL;
        }
        if (reader.fd>=0 && close(reader.fd)) reader.stopped_error=Unavailable;
        reader.fd=-1;
        reader.stream=NULL;
        reader.port=NULL;
        status=reader.stopped_error;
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
        if (reader.port!=context || reader.fd<0 || reader.stopped_error || !reader.timer) return;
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
        if (reader.port!=context || reader.fd<0 || reader.stopped_error || !reader.timer) return;
        if (!ioctl(reader.fd,NEZHA_CAMERA_EXPOSURE_IOCTL,command)) result=0;
        else if (errno==EBUSY) result=-12781;
    });
    return result;
}

static bool standby(void *ctx,uint64_t token)
{
    if (ctx!=&back || !token || token>UINT32_MAX) return false;
    __block bool accepted=false;
    dispatch_sync(reader.queue,^{
        if (reader.port!=ctx || reader.fd<0 || reader.stopped_error || !reader.timer ||
            reader.selected_lens!=NzMain || reader.selected_token!=token || reader.recovered_base_token) return;
        struct hakios_camera_command c=nz_sensor_command(NzWideAngle,(uint32_t)token);
        c.b=NzSensorStandby;
        accepted=!ioctl(reader.fd,NEZHA_CAMERA_CONTROL_IOCTL,&c);
    });
    return accepted;
}
static int route(void *ctx,uint32_t lens,uint64_t token,uint32_t *available,uint64_t *active)
{
    struct Port *context=ctx;
    __block int result=Unavailable;
    dispatch_sync(reader.queue,^{
        if (reader.port!=context || reader.fd<0 || reader.stopped_error || !reader.timer) return;
        const unsigned primary=context->lens;
        unsigned target=lens?lens:primary;
        if ((lens && !token) || (!lens && token)) return;
        int error=sensor_command(target,token);
        unsigned mask=0;
        if (!error && !lens) {
            mask=1u<<primary;
            if (primary==NzMain) {
                for (unsigned other=NzWideAngle;other<=NzLong;++other)
                    if (!sensor_command(other,0)) mask|=1u<<other;
            }
        }
        fprintf(stderr,"nezha-camera: route op=%u target=%u errno=%d mask=%#x token=%llu\n",
            lens?1u:0u,target,error,mask,(unsigned long long)token);
        if (error) return;
        reader.recovered_base_token=0;
        reader.selected_token=token?token:1;
        reader.selected_lens=target;
        if (active) *active=reader.selected_token;
        if (available) *available=mask;
        result=0;
    });
    return result;
}

static int bind_stream(void *context,NezhaFigObject stream)
{
    struct Port *p=context;
    if (!p) return Unavailable;
    if (!stream) (void)end(context);
    __block int result=0;
    dispatch_sync(reader.queue,^{
        if (stream && p->stream && p->stream!=stream) { result=Unavailable;return; }
        p->stream=stream;
    });
    return result;
}

int nezha_camera_device_backend_bind(void)
{
    if (reader.bound) return 0;
    reader.frame=malloc(FrameBytes);
    if (!reader.frame) return Unavailable;
    reader.queue=dispatch_queue_create("org.unixnu.nezha.camera.reader",DISPATCH_QUEUE_SERIAL);
    if (!reader.queue) { free(reader.frame);reader.frame=NULL;return Unavailable; }
    front_backend=(struct NezhaCameraFigBackend){.context=&front,.front=true,.begin=begin,
        .end=end,.bind_stream=bind_stream,.exposure=exposure,.route=route};
    const struct NezhaCameraFigBackend backend={.context=&back,
        .front_port=access(front.path,F_OK)==0?&front_backend:NULL,.begin=begin,.end=end,.bind_stream=bind_stream,.exposure=exposure,.focus=focus,.route=route,.standby=standby};
    const int status=nezha_camera_factory_bind(&backend,ready);
    if (status) { dispatch_release(reader.queue);reader.queue=NULL;free(reader.frame);reader.frame=NULL;return status; }
    reader.bound=true;
    return 0;
}
