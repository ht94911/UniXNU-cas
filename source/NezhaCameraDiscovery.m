/* SPDX-License-Identifier: MIT */
/* Compile without ARC: the original _newFigCaptureSources returns a
 * caller-owned CFArray and the original _init consumes self and returns
 * an owned object. A plain IMP observer must preserve both conventions. */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <CoreMedia/CoreMedia.h>
#include "NezhaCameraDiscovery.h"
#include "userland/NezhaCameraZoomScale.h"
#include "NezhaFigCapture24A446.h"
#include "NezhaCameraMetal.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <ptrauth.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef struct OpaqueFigCaptureSource *CameraSource;
static IMP original_new_sources,original_video_init,original_video_devices,original_filter,original_access,original_copy_property,original_connection_init;
static IMP original_input_init,original_session_start,original_session_commit,original_session_add,original_session_can_add;
static IMP original_capabilities_init,original_preferred_device,original_engine_init,original_engine_device,original_engine_input,original_engine_start,original_capture_available;
static IMP original_capabilities_get;
static IMP original_preview_queue,original_preview_format,original_preview_first,original_preview_timeout;
static IMP original_photo_capture;
static const struct NezhaFigDeviceVTable *(*source_vtable)(NezhaFigObject);
static FILE *observations;
static intptr_t av_slide,camera_ui_slide;
static bool av_present,observers_installed,connection_observer_installed,session_observers_installed;
static bool camera_ui_present,camera_ui_observers_installed,original_camera_client;
static bool preview_observers_installed;
static bool photo_observer_installed;
static bool metal_required_installed;
static const uint8_t av_uuid[16]={0xf2,0x7f,0x14,0xdb,0xc4,0xd4,0x3d,0xff,
    0x85,0x2b,0x2f,0x19,0x61,0xc9,0x44,0x35};
static const uint8_t camera_ui_uuid[16]={0x91,0x02,0xbd,0xfc,0xac,0xcf,0x3a,0xcb,
    0xa9,0x10,0x6f,0xa1,0x39,0xd0,0xa5,0x5d};

/* The original Camera080 constructs its real main device but never starts
 * our graph. Observe its next native boundaries, without selecting devices,
 * adding inputs, calling Start ourselves, or changing completion blocks. */
static void report_device(const char *stage,id device)
{
    NSString *identifier=device ? ((id (*)(id,SEL))objc_msgSend)
        (device,sel_registerName("uniqueID")):nil;
    fprintf(observations,"nezha-camera-discovery: %s device=%u id=%s\n",stage,
        (unsigned)(device!=nil),identifier.UTF8String ?: "<absent>");
}

static id input_init(id self,SEL selector,id device,NSError **error)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<8;
    if (report) report_device("original input init entered",device);
    id input=((id (*)(id,SEL,id,NSError **))original_input_init)(self,selector,device,error);
    if (report) fprintf(observations,"nezha-camera-discovery: original input init returned input=%u error=%ld domain=%s\n",
        (unsigned)(input!=nil),(long)(error ? (*error).code:0),
        error && *error ? (*error).domain.UTF8String : "<none>");
    /* Native init consumes self. Preserve its owned result and NSError*. */
    return input;
}

static void session_start(id self,SEL selector)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<8;
    if (report) fputs("nezha-camera-discovery: original session start entered\n",observations);
    ((void (*)(id,SEL))original_session_start)(self,selector);
    if (report) fprintf(observations,"nezha-camera-discovery: original session start returned running=%u interrupted=%u\n",
        (unsigned)((BOOL (*)(id,SEL))objc_msgSend)(self,sel_registerName("isRunning")),
        (unsigned)((BOOL (*)(id,SEL))objc_msgSend)(self,sel_registerName("isInterrupted")));
}

/* Camera107 delivered PrimaryScaler frames, but its renderer log did not
 * identify a main preview surface. Follow the original preview's queue,
 * format and first-display notifications in the existing client log. Each
 * observer calls the original exactly once with the same arguments. */
static void preview_queue(id self,SEL selector,unsigned slot,id queue,double rotation,CGSize size)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<16;
    if (report) fprintf(observations,"nezha-camera-discovery: preview queue ticks=%llu slot=%u queue=%u class=%s rotation=%.3f size=%.3fx%.3f\n",
        (unsigned long long)mach_absolute_time(),slot,(unsigned)(queue!=nil),
        queue ? class_getName(object_getClass(queue)):"<absent>",rotation,size.width,size.height);
    ((void (*)(id,SEL,unsigned,id,double,CGSize))original_preview_queue)(self,selector,slot,queue,rotation,size);
    if (report) fprintf(observations,"nezha-camera-discovery: preview queue returned ticks=%llu\n",
        (unsigned long long)mach_absolute_time());
}

static void preview_format(id self,SEL selector,CMFormatDescriptionRef format)
{
    static unsigned reported;
    if (__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<8) {
        const CMVideoDimensions size=format ? CMVideoFormatDescriptionGetDimensions(format):(CMVideoDimensions){0,0};
        fprintf(observations,"nezha-camera-discovery: preview format ticks=%llu present=%u fourcc=%08x size=%dx%d\n",
            (unsigned long long)mach_absolute_time(),(unsigned)(format!=NULL),
            format ? (unsigned)CMFormatDescriptionGetMediaSubType(format):0,size.width,size.height);
    }
    ((void (*)(id,SEL,CMFormatDescriptionRef))original_preview_format)(self,selector,format);
}

static unsigned rear_initializing;
static void preview_first(id self,SEL selector)
{
    __atomic_store_n(&rear_initializing,0,__ATOMIC_RELEASE);
    ((void (*)(id,SEL))original_preview_first)(self,selector);
    static unsigned reported;
    if (__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<8)
        fprintf(observations,"nezha-camera-discovery: preview first-display ticks=%llu\n",
            (unsigned long long)mach_absolute_time());
}

static void preview_timeout(id self,SEL selector)
{
    static unsigned reported;
    if (__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<8)
        fprintf(observations,"nezha-camera-discovery: preview timeout ticks=%llu\n",
            (unsigned long long)mach_absolute_time());
    ((void (*)(id,SEL))original_preview_timeout)(self,selector);
}

static void photo_capture(id self,SEL selector,id settings,id delegate)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<16;
    if (report) fprintf(observations,"nezha-camera-discovery: original photo request entered ticks=%llu settings=%u delegate=%u\n",
        (unsigned long long)mach_absolute_time(),(unsigned)(settings!=nil),(unsigned)(delegate!=nil));
    ((void (*)(id,SEL,id,id))original_photo_capture)(self,selector,settings,delegate);
    if (report) fprintf(observations,"nezha-camera-discovery: original photo request returned ticks=%llu\n",
        (unsigned long long)mach_absolute_time());
}

static void prepare_front_preview(id session);
static void session_commit(id self,SEL selector)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<8;
    if (report) fputs("nezha-camera-discovery: original session commit entered\n",observations);
    prepare_front_preview(self);
    ((void (*)(id,SEL))original_session_commit)(self,selector);
    if (report) fputs("nezha-camera-discovery: original session commit returned\n",observations);
}

/* CameraUI 24A446. The two tables are read as a pair. Keep Camera's
 * own arrays intact and follow the video input actually added to the
 * capture session, not devices probed while prewarming either side. */
static bool nz_dial_installed;
static unsigned nz_video_position;
static IMP nz_original_steps,nz_original_labels,nz_original_button,nz_original_multiplier;
static IMP nz_original_display,nz_original_factor;
static bool nz_rear_video(id device)
{
    if (![device respondsToSelector:sel_registerName("uniqueID")]) return false;
    NSString *uid=((id (*)(id,SEL))objc_msgSend)(device,sel_registerName("uniqueID"));
    return [uid isEqualToString:@"com.apple.avfoundation.avcapturedevice.built-in_video:0"];
}
static void nz_video_input(id input)
{
    if (!nz_dial_installed || ![input respondsToSelector:sel_registerName("device")]) return;
    id device=((id (*)(id,SEL))objc_msgSend)(input,sel_registerName("device"));
    if (![device respondsToSelector:sel_registerName("position")]) return;
    NSInteger pos=((NSInteger (*)(id,SEL))objc_msgSend)(device,sel_registerName("position"));
    if (pos!=1 && pos!=2) return;
    unsigned selected=pos==1 && nz_rear_video(device)?1:2;
    __atomic_store_n(&rear_initializing,selected==1,__ATOMIC_RELEASE);
    __atomic_store_n(&nz_video_position,selected,__ATOMIC_RELEASE);
    fprintf(observations,"nezha-camera-discovery: zoom video position=%u\n",selected);
}
/* Keep the stock rotation pipeline, pools and completion callbacks.
 * On this port the mirrored preview transfer tries an unsupported
 * texture format every frame. Change the AV preview connection only,
 * never the still, movie or data outputs. */
static id nz_object(id obj,const char *name)
{
    SEL sel=sel_registerName(name);
    return [obj respondsToSelector:sel]?((id (*)(id,SEL))objc_msgSend)(obj,sel):nil;
}
static bool nz_front_preview_connection(id c)
{
    if (!nz_object(c,"videoPreviewLayer") || nz_object(c,"output")) return false;
    NSArray *ports=nz_object(c,"inputPorts");
    if (![ports isKindOfClass:[NSArray class]] || ports.count!=1) return false;
    id source=nz_object(nz_object(ports.firstObject,"input"),"device");
    NSString *uid=nz_object(source,"uniqueID");
    return [uid isKindOfClass:[NSString class]] &&
        [uid isEqualToString:@"com.apple.avfoundation.avcapturedevice.built-in_video:1"];
}
static void prepare_front_preview(id session)
{
    if (__atomic_load_n(&nz_video_position,__ATOMIC_ACQUIRE)!=2) return;
    NSArray *links=nz_object(session,"connections");
    if (![links isKindOfClass:[NSArray class]]) return;
    SEL supported=sel_registerName("isVideoMirroringSupported");
    SEL automatic=sel_registerName("setAutomaticallyAdjustsVideoMirroring:");
    SEL mirror=sel_registerName("setVideoMirrored:");
    SEL current=sel_registerName("isVideoMirrored");
    for (id link in links) {
        if (!nz_front_preview_connection(link) || ![link respondsToSelector:supported] ||
            ![link respondsToSelector:automatic] || ![link respondsToSelector:mirror] ||
            ![link respondsToSelector:current] || !((BOOL (*)(id,SEL))objc_msgSend)(link,supported)) continue;
        ((void (*)(id,SEL,BOOL))objc_msgSend)(link,automatic,NO);
        ((void (*)(id,SEL,BOOL))objc_msgSend)(link,mirror,NO);
        fprintf(observations,"nezha-camera-discovery: front preview mirrored=%u\n",
            (unsigned)((BOOL (*)(id,SEL))objc_msgSend)(link,current));
    }
}
static bool nz_dial_rear(void)
{
    return __atomic_load_n(&nz_video_position,__ATOMIC_ACQUIRE)==1;
}
static NSArray *nz_steps(NSArray *native,bool labels)
{
    if (!nz_dial_rear() || ![native isKindOfClass:[NSArray class]] || native.count<2) return nil;
    id lo=native.firstObject,hi=native.lastObject;
    if (![lo isKindOfClass:[NSNumber class]] || ![hi isKindOfClass:[NSNumber class]]) return nil;
    double bottom=[lo doubleValue],top=[hi doubleValue];
    if (!isfinite(bottom) || bottom<1 || bottom>2.00001 || !isfinite(top) || top<6.4) return nil;
    if (top>16) top=16;
    double scale=labels ? 1.0 : NZ_REAR_MAIN_FACTOR;
    NSArray *stops=@[@(NZ_REAR_MIN_DISPLAY*scale),@(scale),@(2*scale),@(3.2*scale)];
    return top>6.40001 ? [stops arrayByAddingObject:@(top*scale/NZ_REAR_MAIN_FACTOR)] : stops;
}
static id nz_dial_points(id self,SEL cmd)
{
    id steps=((id (*)(id,SEL))nz_original_steps)(self,cmd);
    return nz_steps(steps,false) ?: steps;
}
static id nz_dial_labels(id self,SEL cmd)
{
    id steps=((id (*)(id,SEL))nz_original_steps)(self,sel_registerName("_zoomFactors"));
    return nz_steps(steps,true) ?: ((id (*)(id,SEL))nz_original_labels)(self,cmd);
}
static double nz_dial_button(id self,SEL cmd,double label,NSInteger device)
{
    double native=((double (*)(id,SEL,double,NSInteger))nz_original_button)(self,cmd,label,device);
    if (!nz_dial_rear() || !isfinite(label) || label<0.49 || label>NZ_REAR_MAX_DISPLAY) return native;
    double out=nz_device_zoom(true,label<NZ_REAR_MIN_DISPLAY ? NZ_REAR_MIN_DISPLAY : label);
    static unsigned reported;
    if (__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<24)
        fprintf(observations,"nezha-camera-discovery: button display=%.3f native=%.3f control=%.3f\n",label,native,out);
    return out;
}
/* The 24A446 control interpolates both directions. It can cache the
 * original graph's minimum of 2 before adding the rear input. Bind only
 * the rear control, and leave other positions and invalid probes alone. */
static double nz_dial_display(id self,SEL cmd,double factor)
{
    if (nz_dial_rear() && (factor==1.0 || (factor>=1.0 && factor<=1.200001 &&
        __atomic_load_n(&rear_initializing,__ATOMIC_ACQUIRE)))) return 1.0;
    if (nz_dial_rear() && isfinite(factor) && factor>=1.0 &&
        factor<=NZ_REAR_MAX_DISPLAY*NZ_REAR_MAIN_FACTOR)
        return fmax(NZ_REAR_MIN_DISPLAY,factor/NZ_REAR_MAIN_FACTOR);
    return ((double (*)(id,SEL,double))nz_original_display)(self,cmd,factor);
}
static double nz_dial_factor(id self,SEL cmd,double display)
{
    if (nz_dial_rear() && isfinite(display) && display>=0.5 && display<=NZ_REAR_MAX_DISPLAY)
        return nz_device_zoom(true,fmax(NZ_REAR_MIN_DISPLAY,display));
    return ((double (*)(id,SEL,double))nz_original_factor)(self,cmd,display);
}
static double nz_dial_multiplier(id self,SEL cmd)
{
    if (nz_rear_video(self)) return 1.0/NZ_REAR_MAIN_FACTOR;
    return ((double (*)(id,SEL))nz_original_multiplier)(self,cmd);
}
/* CameraUI configures a toggle when discovery exposes one logical back
 * device. Supply the stock control with the four calibrated endpoints at
 * configuration time, not just when reading an existing dial's factors. */
static IMP nz_original_configure,nz_original_supported;
static BOOL nz_dial_supported(id self,SEL cmd)
{
    if (nz_dial_rear()) return YES;
    return ((BOOL (*)(id,SEL))nz_original_supported)(self,cmd);
}
static bool nz_ui_method(Class c,SEL sel,const char *encoding,uintptr_t address)
{
    Method m=c?class_getInstanceMethod(c,sel):NULL;
    if (!m || !method_getTypeEncoding(m) || strcmp(method_getTypeEncoding(m),encoding)) return false;
    return (uintptr_t)ptrauth_strip(method_getImplementation(m),ptrauth_key_function_pointer)==address+camera_ui_slide;
}
/* The logical graph opens on main, but CameraUI supplied its minimum
 * (1.2) twice before the first preview, then a 1.0 reset. Do not turn
 * either into a lens selection. Explicit 1.2 after start is still ultra. */
static double nz_initial_dial_factor(double factor)
{
    if (factor==1. || (factor<=1.200001 && __atomic_load_n(&rear_initializing,__ATOMIC_ACQUIRE)))
        return NZ_REAR_MAIN_FACTOR;
    return fmax(1.2,factor);
}
static void nz_configure_dial(id self,SEL cmd,id config,BOOL animated)
{
    ((void (*)(id,SEL,id,BOOL))nz_original_configure)(self,cmd,config,animated);
    if (!nz_dial_rear() || !config || ![NSThread isMainThread]) return;
    Class view=objc_getClass("CAMViewfinderViewController");
    SEL allowed=sel_registerName("_isZoomAllowedForGraphConfiguration:");
    SEL wants=sel_registerName("_wantsZoomControlForGraphConfiguration:");
    SEL getter=sel_registerName("_zoomControl");
    if (!nz_ui_method(view,allowed,"B24@0:8@16",0x1bead6fe8ULL) ||
        !nz_ui_method(view,wants,"B24@0:8@16",0x1beb6b07cULL) ||
        !nz_ui_method(view,getter,"@16@0:8",0x1beb9b5b0ULL) ||
        !((BOOL (*)(id,SEL,id))objc_msgSend)(self,allowed,config) ||
        !((BOOL (*)(id,SEL,id))objc_msgSend)(self,wants,config)) return;
    id control=((id (*)(id,SEL))objc_msgSend)(self,getter);
    Class type=objc_getClass("CAMZoomControl");
    SEL zoom=sel_registerName("zoomFactor");
    SEL triple=sel_registerName("configureForTripleDeviceWithZoomFactor:minimumZoomFactor:displayMinimumZoomFactor:maximumZoomFactor:displayMaximumZoomFactor:switchOverZoomFactor1:displaySwitchOverZoomFactor1:switchOverZoomFactor2:displaySwitchOverZoomFactor2:");
    if (!control || object_getClass(control)!=type ||
        !nz_ui_method(type,zoom,"d16@0:8",0x1beb48788ULL) ||
        !nz_ui_method(type,triple,"v88@0:8d16d24d32d40d48d56d64d72d80",0x1beb42a78ULL)) return;
    double factor=((double (*)(id,SEL))objc_msgSend)(control,zoom);
    if (!isfinite(factor) || factor<1.0 || factor>16.0) return;
    ((void (*)(id,SEL,double,double,double,double,double,double,double,double,double))objc_msgSend)
        (control,triple,nz_initial_dial_factor(factor),1.2,0.6,16.,8.,2.,1.,6.4,3.2);
    static unsigned configured;
    if (__atomic_fetch_add(&configured,1u,__ATOMIC_RELAXED)<4)
        fprintf(observations,"nezha-camera-discovery: V64 native rear configuration factor=%.3f configured=%.3f\n",factor,nz_initial_dial_factor(factor));
}
static void nz_install_dial(void)
{
    if (nz_dial_installed || !original_camera_client || !camera_ui_observers_installed || !av_present) return;
    char target[64]={0};size_t length=sizeof(target);
    if (sysctlbyname("hw.target",target,&length,NULL,0) ||
        (strcmp(target,"V64") && strcmp(target,"V64AP"))) return;
    struct { const char *type,*name,*encoding; uintptr_t address; IMP replacement,*saved; } rows[]={
        {"CAMCaptureCapabilities","zoomControlSupported","B16@0:8",0x1bec400a0ULL+camera_ui_slide,(IMP)nz_dial_supported,&nz_original_supported},
        {"CAMViewfinderViewController","_configureZoomControlForGraphConfiguration:animated:","v28@0:8@16B24",0x1beb8a7c0ULL+camera_ui_slide,(IMP)nz_configure_dial,&nz_original_configure},
        {"CAMZoomControl","_zoomFactors","@16@0:8",0x1bea81f00ULL+camera_ui_slide,(IMP)nz_dial_points,&nz_original_steps},
        {"CAMZoomControl","_displayZoomFactors","@16@0:8",0x1beac3fd8ULL+camera_ui_slide,(IMP)nz_dial_labels,&nz_original_labels},
        {"CAMViewfinderViewController","_zoomFactorForSelectButtonDisplayZoomFactor:device:","d32@0:8d16q24",0x1beb8bae4ULL+camera_ui_slide,(IMP)nz_dial_button,&nz_original_button},
        {"CAMZoomControl","_displayZoomValueForZoomFactor:","d24@0:8d16",0x1bea571f0ULL+camera_ui_slide,(IMP)nz_dial_display,&nz_original_display},
        {"CAMZoomControl","_zoomFactorForDisplayZoomValue:","d24@0:8d16",0x1beb434c4ULL+camera_ui_slide,(IMP)nz_dial_factor,&nz_original_factor},
        {"AVCaptureFigVideoDevice","displayVideoZoomFactorMultiplier","d16@0:8",0x1ad9384f4ULL+av_slide,(IMP)nz_dial_multiplier,&nz_original_multiplier},
    };
    enum { dialCount=sizeof(rows)/sizeof(rows[0]) };
    Method methods[dialCount];
    for (unsigned i=0;i<dialCount;++i) {
        Class c=objc_getClass(rows[i].type);
        Method m=c?class_getInstanceMethod(c,sel_registerName(rows[i].name)):NULL;
        IMP imp=m?method_getImplementation(m):NULL;
        const char *enc=m?method_getTypeEncoding(m):NULL;
        if (!imp || !enc || strcmp(enc,rows[i].encoding) ||
            (uintptr_t)ptrauth_strip(imp,ptrauth_key_function_pointer)!=rows[i].address) {
            static bool reported;
            if (!reported) fprintf(observations,"nezha-camera-discovery: dial inactive index=%u encoding=%s\n",i,enc ?: "missing");
            reported=true;
            return;
        }
        methods[i]=m; *rows[i].saved=imp;
    }
    for (unsigned i=0;i<dialCount;++i) method_setImplementation(methods[i],rows[i].replacement);
    nz_dial_installed=true;
    fputs("nezha-camera-discovery: V64 rear dial installed\n",observations);
}

static void session_add(id self,SEL selector,id input)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<8;
    if (report) fprintf(observations,"nezha-camera-discovery: original session add entered input=%u\n",(unsigned)(input!=nil));
    ((void (*)(id,SEL,id))original_session_add)(self,selector,input);
    nz_video_input(input);
    if (report) fputs("nezha-camera-discovery: original session add returned\n",observations);
}

static BOOL session_can_add(id self,SEL selector,id input)
{
    const BOOL allowed=((BOOL (*)(id,SEL,id))original_session_can_add)(self,selector,input);
    static unsigned reported;
    if (__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<8)
        fprintf(observations,"nezha-camera-discovery: original session canAddInput input=%u allowed=%u\n",
            (unsigned)(input!=nil),(unsigned)allowed);
    return allowed;
}

static id capabilities_init(id self,SEL selector,long host)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<4;
    if (report) fprintf(observations,"nezha-camera-discovery: original capabilities init entered host=%ld\n",host);
    id capabilities=((id (*)(id,SEL,long))original_capabilities_init)(self,selector,host);
    if (report) fprintf(observations,"nezha-camera-discovery: original capabilities init returned object=%u back=%u front=%u multiCam=%u\n",
        (unsigned)(capabilities!=nil),
        (unsigned)((BOOL (*)(id,SEL))objc_msgSend)(capabilities,sel_registerName("isBackCameraSupported")),
        (unsigned)((BOOL (*)(id,SEL))objc_msgSend)(capabilities,sel_registerName("isFrontCameraSupported")),
        (unsigned)((BOOL (*)(id,SEL))objc_msgSend)(capabilities,sel_registerName("useMultiCamSession")));
    return capabilities;
}

static id capabilities_get(id self,SEL selector)
{
    id capabilities=((id (*)(id,SEL))original_capabilities_get)(self,selector);
    static unsigned reported;
    if (__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<4) {
        fprintf(observations,"nezha-camera-discovery: original capabilities object=%u back=%u front=%u multiCam=%u\n",
            (unsigned)(capabilities!=nil),
            (unsigned)((BOOL (*)(id,SEL))objc_msgSend)(capabilities,sel_registerName("isBackCameraSupported")),
            (unsigned)((BOOL (*)(id,SEL))objc_msgSend)(capabilities,sel_registerName("isFrontCameraSupported")),
            (unsigned)((BOOL (*)(id,SEL))objc_msgSend)(capabilities,sel_registerName("useMultiCamSession")));
        char target[64]={0};size_t length=sizeof(target);
        const int target_status=sysctlbyname("hw.target",target,&length,NULL,0);
        id (*model)(void)=(id (*)(void))dlsym(RTLD_DEFAULT,"FigCaptureGetModelSpecificName");
        id name=model ? model():nil;
        fprintf(observations,"nezha-camera-discovery: original camera model target_status=%d target=%.63s captureModel=%s\n",
            target_status,target,[name UTF8String] ?: "<absent>");
    }
    return capabilities;
}

static long preferred_device(id self,SEL selector,long position,long mode,long configuration,long strength,BOOL simultaneous)
{
    const long selected=((long (*)(id,SEL,long,long,long,long,BOOL))original_preferred_device)
        (self,selector,position,mode,configuration,strength,simultaneous);
    static unsigned reported;
    if (__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<16)
        fprintf(observations,"nezha-camera-discovery: original preferred device position=%ld mode=%ld configuration=%ld strength=%ld simultaneous=%u selected=%ld\n",
            position,mode,configuration,strength,(unsigned)simultaneous,selected);
    return selected;
}

static id engine_init(id self,SEL selector,id power,id controller,long options)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<4;
    if (report) fprintf(observations,"nezha-camera-discovery: original engine init entered options=%ld\n",options);
    id engine=((id (*)(id,SEL,id,id,long))original_engine_init)(self,selector,power,controller,options);
    if (report) fprintf(observations,"nezha-camera-discovery: original engine init returned object=%u\n",(unsigned)(engine!=nil));
    return engine;
}

static id engine_device(id self,SEL selector,NSString *type,long position)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<16;
    if (report) fprintf(observations,"nezha-camera-discovery: original engine device entered type=%s position=%ld\n",type.UTF8String ?: "<absent>",position);
    id device=((id (*)(id,SEL,id,long))original_engine_device)(self,selector,type,position);
    if (report) fprintf(observations,"nezha-camera-discovery: original engine device returned object=%u\n",(unsigned)(device!=nil));
    return device;
}

static id engine_input(id self,SEL selector)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<8;
    if (report) fputs("nezha-camera-discovery: original engine input entered\n",observations);
    id input=((id (*)(id,SEL))original_engine_input)(self,selector);
    if (report) fprintf(observations,"nezha-camera-discovery: original engine input returned input=%u\n",(unsigned)(input!=nil));
    return input;
}

static void engine_start(id self,SEL selector,unsigned long retries,double interval,id reason,id completion)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<8;
    if (report) fprintf(observations,"nezha-camera-discovery: original engine start entered retries=%lu interval=%.3f completion=%u\n",retries,interval,(unsigned)(completion!=nil));
    ((void (*)(id,SEL,unsigned long,double,id,id))original_engine_start)(self,selector,retries,interval,reason,completion);
    if (report) fputs("nezha-camera-discovery: original engine start request returned\n",observations);
}

static void capture_available(id self,SEL selector,BOOL available)
{
    static unsigned reported;
    if (__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<8)
        fprintf(observations,"nezha-camera-discovery: original capture available=%u\n",(unsigned)available);
    ((void (*)(id,SEL,BOOL))original_capture_available)(self,selector,available);
}

static id source_property(CameraSource source,CFStringRef key,int32_t *error)
{
    CFTypeRef value=NULL;
    const struct NezhaFigDeviceVTable *table=source && source_vtable ?
        source_vtable((NezhaFigObject)source):NULL;
    *error=table && table->base && table->base->copy_property ?
        table->base->copy_property((NezhaFigObject)source,key,NULL,&value):-12782;
    return (id)value;
}

static void report_source(CameraSource source,unsigned index)
{
    int32_t attributes_error=0,formats_error=0,connected_error=0;
    id attributes=source_property(source,CFSTR("Attributes"),&attributes_error);
    id formats=source_property(source,CFSTR("Formats"),&formats_error);
    id connected=source_property(source,CFSTR("Connected"),&connected_error);
    NSString *identifier=attributes ? ((id (*)(id,SEL))objc_msgSend)
        (attributes,sel_registerName("uniqueID")):nil;
    int32_t type=attributes ? ((int32_t (*)(id,SEL))objc_msgSend)
        (attributes,sel_registerName("deviceType")):0;
    int32_t position=attributes ? ((int32_t (*)(id,SEL))objc_msgSend)
        (attributes,sel_registerName("position")):0;
    fprintf(observations,"nezha-camera-discovery: remote source index=%u object=%u attributes=%u error=%d type=%d position=%d id=%s formats=%lu error=%d connected=%u error=%d\n",
        index,(unsigned)(source!=NULL),(unsigned)(attributes!=nil),attributes_error,type,position,
        identifier.UTF8String ?: "<absent>",(unsigned long)[formats count],formats_error,
        (unsigned)[connected boolValue],connected_error);
    [connected release];[formats release];[attributes release];
}

static CFArrayRef new_sources(id self,SEL selector)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<4;
    if (report) fputs("nezha-camera-discovery: original remote query entered\n",observations);
    CFArrayRef sources=((CFArrayRef (*)(id,SEL))original_new_sources)(self,selector);
    if (report) {
        const CFIndex count=sources ? CFArrayGetCount(sources):0;
        fprintf(observations,"nezha-camera-discovery: original remote query returned array=%u count=%ld\n",
            (unsigned)(sources!=NULL),count);
        for (CFIndex i=0;i<count && i<4;++i)
            report_source((CameraSource)CFArrayGetValueAtIndex(sources,i),(unsigned)i);
    }
    return sources;
}

static id video_init(id self,SEL selector,CameraSource source)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<4;
    if (report) fprintf(observations,"nezha-camera-discovery: original video init entered source=%u\n",
        (unsigned)(source!=NULL));
    id device=((id (*)(id,SEL,CameraSource))original_video_init)(self,selector,source);
    /* The initializer may have released self. Read only its returned object. */
    if (report) fprintf(observations,"nezha-camera-discovery: original video init returned device=%u\n",
        (unsigned)(device!=nil));
    return device;
}

static id copy_property(id self,SEL selector,CFStringRef key)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<32;
    const char *name=[(id)key UTF8String] ?: "<absent>";
    if (report) fprintf(observations,"nezha-camera-discovery: original property entered key=%s\n",name);
    id value=((id (*)(id,SEL,CFStringRef))original_copy_property)(self,selector,key);
    if (report) {
        fprintf(observations,"nezha-camera-discovery: original property returned key=%s value=%u\n",
            name,(unsigned)(value!=nil));
        if (value && (CFEqual(key,CFSTR("Hidden")) || CFEqual(key,CFSTR("ReadyToUnhide"))))
            fprintf(observations,"nezha-camera-discovery: original visibility property key=%s boolean=%u\n",
                name,(unsigned)[value boolValue]);
    }
    /* _copy returns an owned object. Return it untouched to the native caller. */
    return value;
}

static id connection_init(id self,SEL selector,NSString *name,unsigned long options)
{
    static unsigned reported;
    const bool report=[name hasPrefix:@"com.apple.lsd."] &&
        __atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<12;
    if (report) fprintf(observations,"nezha-camera-discovery: original LS connection entered name=%s options=%lu uid=%u\n",
        name.UTF8String,options,(unsigned)geteuid());
    id connection=((id (*)(id,SEL,id,unsigned long))original_connection_init)(self,selector,name,options);
    if (report) fprintf(observations,"nezha-camera-discovery: original LS connection returned name=%s object=%u\n",
        name.UTF8String,(unsigned)(connection!=nil));
    return connection;
}

static id video_devices(id self,SEL selector,id prior)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<4;
    if (report) fputs("nezha-camera-discovery: original video device construction entered\n",observations);
    id devices=((id (*)(id,SEL,id))original_video_devices)(self,selector,prior);
    if (report) fprintf(observations,"nezha-camera-discovery: original video device construction returned count=%lu\n",
        (unsigned long)[devices count]);
    return devices;
}

static BOOL camera_access(id self,SEL selector)
{
    const BOOL allowed=((BOOL (*)(id,SEL))original_access)(self,selector);
    static unsigned reported;
    if (__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<8)
        fprintf(observations,"nezha-camera-discovery: original camera access enabled=%u\n",(unsigned)allowed);
    return allowed;
}

static void filter_devices(id self,SEL selector,id devices,id types,id media,long position)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<8;
    if (report) {
        fprintf(observations,"nezha-camera-discovery: original filter entered input=%lu types=%lu position=%ld\n",
            (unsigned long)[devices count],(unsigned long)[types count],position);
        for (id device in devices) {
            NSString *identifier=((id (*)(id,SEL))objc_msgSend)(device,sel_registerName("uniqueID"));
            NSString *type=((id (*)(id,SEL))objc_msgSend)(device,sel_registerName("deviceType"));
            BOOL connected=((BOOL (*)(id,SEL))objc_msgSend)(device,sel_registerName("isConnected"));
            fprintf(observations,"nezha-camera-discovery: original filter device id=%s type=%s connected=%u\n",
                identifier.UTF8String ?: "<absent>",type.UTF8String ?: "<absent>",(unsigned)connected);
        }
    }
    /* v48@0:8@16@24@32q40: this filters the mutable input and returns void. */
    ((void (*)(id,SEL,id,id,id,long))original_filter)(self,selector,devices,types,media,position);
    if (report) fprintf(observations,"nezha-camera-discovery: original filter returned output=%lu\n",
        (unsigned long)[devices count]);
}

static bool matches_uuid(const struct mach_header_64 *header,const uint8_t expected[16])
{
    if (!header || header->magic!=MH_MAGIC_64 || header->ncmds>256 || header->sizeofcmds>65536) return false;
    const uint8_t *cursor=(const uint8_t *)(header+1),*end=cursor+header->sizeofcmds;
    for (unsigned i=0;i<header->ncmds;++i) {
        if ((size_t)(end-cursor)<sizeof(struct load_command)) return false;
        const struct load_command *command=(const void *)cursor;
        if (command->cmdsize<sizeof(*command) || command->cmdsize>(size_t)(end-cursor)) return false;
        if (command->cmd==LC_UUID)
            return command->cmdsize>=sizeof(struct uuid_command) &&
                !memcmp(((const struct uuid_command *)command)->uuid,expected,16);
        cursor+=command->cmdsize;
    }
    return false;
}

static void install_session_observers(void)
{
    if (!original_camera_client || !av_present || session_observers_installed) return;
    Class input=objc_getClass("AVCaptureDeviceInput"),session=objc_getClass("AVCaptureSession");
    struct {Class type;const char *selector,*encoding;uintptr_t address;IMP replacement;IMP *original;} rows[]={
        {input,"initWithDevice:error:","@32@0:8@16^@24",0x1ad8f580cULL,(IMP)input_init,&original_input_init},
        {session,"startRunning","v16@0:8",0x1ad8c62ecULL,(IMP)session_start,&original_session_start},
        {session,"commitConfiguration","v16@0:8",0x1ad85f188ULL,(IMP)session_commit,&original_session_commit},
        {session,"addInput:","v24@0:8@16",0x1ad883104ULL,(IMP)session_add,&original_session_add},
        {session,"canAddInput:","B24@0:8@16",0x1ad882b1cULL,(IMP)session_can_add,&original_session_can_add},
    };
    Method methods[5];
    for (unsigned i=0;i<5;++i) {
        methods[i]=rows[i].type ? class_getInstanceMethod(rows[i].type,sel_registerName(rows[i].selector)):NULL;
        IMP current=methods[i] ? method_getImplementation(methods[i]):NULL;
        const char *encoding=methods[i] ? method_getTypeEncoding(methods[i]):NULL;
        if (!current || !encoding || strcmp(encoding,rows[i].encoding) ||
            (uintptr_t)ptrauth_strip(current,ptrauth_key_function_pointer)!=(uintptr_t)(rows[i].address+av_slide)) return;
    }
    for (unsigned i=0;i<5;++i) {
        *rows[i].original=method_getImplementation(methods[i]);
        method_setImplementation(methods[i],rows[i].replacement);
    }
    session_observers_installed=true;
    fputs("nezha-camera-discovery: original input/session observers installed\n",observations);
}

static void install_preview_observers(void)
{
    if (!original_camera_client || !av_present || preview_observers_installed) return;
    Class preview=objc_getClass("AVCaptureVideoPreviewLayer");
    if (!preview) return;
    /* Exact24A446 method metadata: direct selector AND type offsets use
     * the dyld selector-string base (method-list flags0xe000000f). */
    struct {const char *selector,*encoding;uintptr_t address;IMP replacement;IMP *original;} rows[]={
        {"didUpdatePreviewImageQueueSlot:imageQueue:rotationDegrees:size:","v52@0:8I16@20d28{CGSize=dd}36",
            0x1ad88bdf8ULL,(IMP)preview_queue,&original_preview_queue},
        {"didUpdatePreviewFormatDescription:","v24@0:8^{opaqueCMFormatDescription=}16",
            0x1ad88353cULL,(IMP)preview_format,&original_preview_format},
        {"_previewMonitorDidDisplayFirstPreviewFrame","v16@0:8",
            0x1ad8876e8ULL,(IMP)preview_first,&original_preview_first},
        {"_previewMonitorTimeout","v16@0:8",
            0x1ad98e58cULL,(IMP)preview_timeout,&original_preview_timeout},
    };
    Method methods[4];
    for (unsigned i=0;i<4;++i) {
        methods[i]=class_getInstanceMethod(preview,sel_registerName(rows[i].selector));
        IMP current=methods[i] ? method_getImplementation(methods[i]):NULL;
        const char *encoding=methods[i] ? method_getTypeEncoding(methods[i]):NULL;
        if (!current || !encoding || strcmp(encoding,rows[i].encoding) ||
            (uintptr_t)ptrauth_strip(current,ptrauth_key_function_pointer)!=(uintptr_t)(rows[i].address+av_slide)) return;
    }
    for (unsigned i=0;i<4;++i) {
        *rows[i].original=method_getImplementation(methods[i]);
        method_setImplementation(methods[i],rows[i].replacement);
    }
    preview_observers_installed=true;
    fputs("nezha-camera-discovery: original preview queue/format/first-display observers installed\n",observations);
}

static void install_photo_observer(void)
{
    if (!original_camera_client || !av_present || photo_observer_installed) return;
    Class type=objc_getClass("AVCapturePhotoOutput");
    Method method=type ? class_getInstanceMethod(type,sel_registerName("capturePhotoWithSettings:delegate:")):NULL;
    IMP current=method ? method_getImplementation(method):NULL;
    const char *encoding=method ? method_getTypeEncoding(method):NULL;
    if (!current || !encoding || strcmp(encoding,"v32@0:8@16@24") ||
        (uintptr_t)ptrauth_strip(current,ptrauth_key_function_pointer)!=(uintptr_t)(0x1ad962144ULL+av_slide)) return;
    original_photo_capture=current;method_setImplementation(method,(IMP)photo_capture);
    photo_observer_installed=true;
    fputs("nezha-camera-discovery: original photo request observer installed\n",observations);
}

static void install_camera_ui_observers(void)
{
    if (!original_camera_client || !camera_ui_present || camera_ui_observers_installed) return;
    Class capabilities=objc_getClass("CAMCaptureCapabilities"),engine=objc_getClass("CAMCaptureEngine");
    Class device=objc_getClass("CAMCaptureEngineDevice"),controller=objc_getClass("CUCaptureController");
    struct {Class type;const char *selector,*encoding;uintptr_t address;IMP replacement;IMP *original;} rows[]={
        {capabilities,"initWithHostProcess:","@24@0:8q16",0x1bea06828ULL,(IMP)capabilities_init,&original_capabilities_init},
        {capabilities,"preferredDeviceForPosition:mode:videoConfiguration:videoStabilizationStrength:frontRearSimultaneousVideoEnabled:",
            "q52@0:8q16q24q32q40B48",0x1bec40894ULL,(IMP)preferred_device,&original_preferred_device},
        {engine,"initWithPowerController:captureController:options:","@40@0:8@16@24q32",0x1bec8bfc0ULL,(IMP)engine_init,&original_engine_init},
        {engine,"_captureEngineDeviceForDeviceType:position:","@32@0:8@16q24",0x1bea4f794ULL,(IMP)engine_device,&original_engine_device},
        {device,"captureDeviceInput","@16@0:8",0x1beb2c014ULL,(IMP)engine_input,&original_engine_input},
        {engine,"startWithRetryCount:retryInterval:logReason:completion:","v48@0:8Q16d24@32@?40",0x1bea2a0fcULL,(IMP)engine_start,&original_engine_start},
        {controller,"_setCaptureAvailable:","v20@0:8B16",0x1beac0520ULL,(IMP)capture_available,&original_capture_available},
    };
    Method methods[7];
    Method getter=capabilities ? class_getClassMethod(capabilities,sel_registerName("capabilities")):NULL;
    IMP get=getter ? method_getImplementation(getter):NULL;
    const char *getter_encoding=getter ? method_getTypeEncoding(getter):NULL;
    if (!get || !getter_encoding || strcmp(getter_encoding,"@16@0:8") ||
        (uintptr_t)ptrauth_strip(get,ptrauth_key_function_pointer)!=(uintptr_t)(0x1bea066c4ULL+camera_ui_slide)) return;
    for (unsigned i=0;i<7;++i) {
        methods[i]=rows[i].type ? class_getInstanceMethod(rows[i].type,sel_registerName(rows[i].selector)):NULL;
        IMP current=methods[i] ? method_getImplementation(methods[i]):NULL;
        const char *encoding=methods[i] ? method_getTypeEncoding(methods[i]):NULL;
        if (!current || !encoding || strcmp(encoding,rows[i].encoding) ||
            (uintptr_t)ptrauth_strip(current,ptrauth_key_function_pointer)!=(uintptr_t)(rows[i].address+camera_ui_slide)) return;
    }
    original_capabilities_get=get;method_setImplementation(getter,(IMP)capabilities_get);
    for (unsigned i=0;i<7;++i) {
        *rows[i].original=method_getImplementation(methods[i]);
        method_setImplementation(methods[i],rows[i].replacement);
    }
    camera_ui_observers_installed=true;
    fputs("nezha-camera-discovery: original CameraUI selection/engine observers installed\n",observations);
}

static void image_arrived(const struct mach_header *header,intptr_t slide)
{
    if (original_camera_client && !metal_required_installed && nezha_camera_metal_install(header,slide)) {
        metal_required_installed=true;
        fputs("nezha-camera-discovery: exact GPU051 function constant required getter installed\n",observations);
    }
    if (observers_installed && connection_observer_installed &&
        (!original_camera_client || (session_observers_installed && camera_ui_observers_installed && preview_observers_installed && photo_observer_installed))) return;
    if (matches_uuid((const struct mach_header_64 *)header,av_uuid)) {av_present=true;av_slide=slide;}
    if (matches_uuid((const struct mach_header_64 *)header,camera_ui_uuid)) {camera_ui_present=true;camera_ui_slide=slide;}
    install_camera_ui_observers();
    nz_install_dial();
    install_session_observers();
    install_preview_observers();
    install_photo_observer();
    if (!av_present) return;
    if (!connection_observer_installed) {
        Class connection=objc_getClass("NSXPCConnection");
        Method method=connection ? class_getInstanceMethod(connection,
            sel_registerName("initWithMachServiceName:options:")):NULL;
        IMP initializer=method ? method_getImplementation(method):NULL;
        const char *encoding=method ? method_getTypeEncoding(method):NULL;
        if (initializer && encoding && !strcmp(encoding,"@32@0:8@16Q24") &&
            (uintptr_t)ptrauth_strip(initializer,ptrauth_key_function_pointer)==(uintptr_t)(0x180b9d3f4ULL+av_slide)) {
            original_connection_init=initializer;method_setImplementation(method,(IMP)connection_init);
            connection_observer_installed=true;
            fputs("nezha-camera-discovery: original LS connection observer installed\n",observations);
        }
    }
    if (observers_installed) return;
    Class video=objc_getClass("AVCaptureFigVideoDevice"),device=objc_getClass("AVCaptureDevice");
    struct {Class type;bool class_method;const char *selector,*encoding;uintptr_t address;IMP replacement;IMP *original;} rows[]={
        {video,true,"_newFigCaptureSources","@16@0:8",0x1ad9298c8ULL,(IMP)new_sources,&original_new_sources},
        {video,false,"_initWithFigCaptureSource:","@24@0:8^{OpaqueFigCaptureSource=}16",0x1ad865c18ULL,(IMP)video_init,&original_video_init},
        {video,true,"_devicesWithPriorRegisteredDevices:","@24@0:8@16",0x1ad92992cULL,(IMP)video_devices,&original_video_devices},
        {device,true,"_filterConnectedDevices:withDeviceTypes:mediaType:position:","v48@0:8@16@24@32q40",0x1ad8763c0ULL,(IMP)filter_devices,&original_filter},
        {video,false,"_cameraAccessIsEnabled","B16@0:8",0x1ad880f74ULL,(IMP)camera_access,&original_access},
        {video,false,"_copyFigCaptureSourceProperty:","@24@0:8^{__CFString=}16",0x1ad882a3cULL,(IMP)copy_property,&original_copy_property},
    };
    const unsigned count=sizeof(rows)/sizeof(rows[0]);
    Method methods[6];
    for (unsigned i=0;i<count;++i) {
        SEL selector=sel_registerName(rows[i].selector);
        methods[i]=rows[i].type ? (rows[i].class_method ? class_getClassMethod(rows[i].type,selector):
            class_getInstanceMethod(rows[i].type,selector)):NULL;
        IMP original=methods[i] ? method_getImplementation(methods[i]):NULL;
        const char *encoding=methods[i] ? method_getTypeEncoding(methods[i]):NULL;
        if (!original || !encoding || strcmp(encoding,rows[i].encoding) ||
            (uintptr_t)ptrauth_strip(original,ptrauth_key_function_pointer)!=(uintptr_t)(rows[i].address+av_slide)) return;
    }
    void *core=dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia",RTLD_NOW|RTLD_LOCAL);
    source_vtable=core ? (const struct NezhaFigDeviceVTable *(*)(NezhaFigObject))dlsym(core,"CMBaseObjectGetVTable"):NULL;
    if (!source_vtable) return;
    for (unsigned i=0;i<count;++i) {
        *rows[i].original=method_getImplementation(methods[i]);
        method_setImplementation(methods[i],rows[i].replacement);
    }
    observers_installed=true;
    fputs("nezha-camera-discovery: original AVFCapture source/init/filter observers installed\n",observations);
}

void nezha_camera_discovery_observe(void)
{
    /* The launcher already owns a launchd stderr file. */
    if (!observations) {
        int fd=dup(STDERR_FILENO);
        if (fd>=0) {
            observations=fdopen(fd,"a");
            if (!observations) close(fd);
        }
    }
    if (!observations) return;
    setvbuf(observations,NULL,_IONBF,0);
    _dyld_register_func_for_add_image(image_arrived);
}

__attribute__((constructor)) static void initialize_camera_client(void)
{
    const char *name=getprogname();
    /* The kernel separately checks the original Camera CDHash, parent,
     * signature and explicit camera mode6 before permitting insertion. */
    if (!name || strcmp(name,"Camera") || geteuid()!=501) return;
    /* The original Camera's MobileSlideShow profile already permits /tmp.
     * Actual079 denied creation in mobile/Library/Logs before installation. */
    int fd=open("/tmp/nezha-camera-client-081.stderr",
        O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC,0644);
    if (fd<0) return;
    observations=fdopen(fd,"a");
    if (!observations) {close(fd);return;}
    setvbuf(observations,NULL,_IONBF,0);
    original_camera_client=true;
    fprintf(observations,"nezha-camera-discovery: original Camera client pid=%u\n",(unsigned)getpid());
    nezha_camera_discovery_observe();
}
