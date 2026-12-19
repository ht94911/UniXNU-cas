/* SPDX-License-Identifier: MIT */
#include "NezhaCameraFigProvider.h"
#include "NezhaCameraFormats.h"
#include "NezhaCameraRenderer.h"
#include <Block.h>
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

/* HakiOS f128f1d camera_device.c is the device/stream property and graph
 * sequencing reference. Tables use this port's measured 24A446 PAC ABI;
 * property/output strings were decoded from its CMCaptureDevice/Core.
 * This provider advertises one main stream and only implemented controls. */
enum { Invalid = -12780, Unsupported = -12782, Unavailable = -12783 };
static const char queue_key;
static const char *const output_names[] = {"PrimaryScaler", "SecondaryScaler", "StillImage"};

enum { AfWatch, AfSteady, AfClimb, AfSweep, AfFineSearch, AfSettle };
struct NezhaAfState {
    int state;
    bool initialized, locked, now, sweep, turned;
    uint32_t minimum, maximum, at, target, start, best, fine_to;
    uint32_t coarse_step, fine_step, max_ramp;
    int way;
    unsigned worse, wait_frames, watch_skip, unlike, steady, steps, measured;
    float best_sharpness, min_sharpness, sharpness, level;
    float last_sharpness, last_level, sum_sharpness, sum_level;
    float window[4];
    double mode;
};
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(__APPLE__) && TARGET_OS_IPHONE
extern int nezha_camera_device_backend_select_sensor(uint32_t sensor_id);
extern int nezha_camera_device_backend_set_optical_zoom(float zoom_ratio);
extern int nezha_camera_device_backend_set_torch(float level);
#else
static inline __attribute__((unused)) int nezha_camera_device_backend_select_sensor(uint32_t sensor_id) { (void)sensor_id; return 0; }
static inline __attribute__((unused)) int nezha_camera_device_backend_set_optical_zoom(float zoom_ratio) { (void)zoom_ratio; return 0; }
static inline __attribute__((unused)) int nezha_camera_device_backend_set_torch(float level) { (void)level; return 0; }
#endif

struct Stream {
    uint32_t sensor_id;
    uint32_t active_rear_sensor;
    double requested_zoom;
    NezhaFigObject self_obj;
    dispatch_queue_t queue;
    struct NezhaCameraFigBackend backend;
    struct NezhaCameraPreview preview;
    struct NezhaCameraGraphOutput output[3];
    CFDictionaryRef configurations, handlers, enabled, colors;
    CFArrayRef formats;
    CFDictionaryRef supported;
    unsigned stills, generation;
    uint64_t delivered[3], first_time[3], last_time[3];
    struct NezhaAfState af;
    double min_fps, max_fps, max_allowed_fps;
    double exposure_bias, device_orientation, flash_mode, torch_mode, torch_level;
    double max_integration_time, ae_max_gain, ae_min_gain, memory_pool_id;
    double ae_metering_mode, max_frame_coalescing, ae_stability;
    bool multiple_output_enabled, high_current_torch, face_detection;
    bool video_recording, chroma_nr, temporal_nr, limit_ae_range;
    bool collecting, running, invalid, bound;
};
struct Device { NezhaFigObject stream; CFArrayRef streams; CFDictionaryRef supported; double memory_pool_id; };

static struct Stream *stream_of(NezhaFigObject o) { return nezha_fig_capture24_storage(o); }
static struct Device *device_of(NezhaFigObject o) { return nezha_fig_capture24_storage(o); }

/* The original HakiOS provider records graph start/stop and reservation
 * churn. Keep this existing daemon stderr bounded while locating the
 * actual close before native058's first completed frame. */
static void report_lifecycle(const char *operation, const struct Stream *s, NezhaFigStatus status)
{
    static unsigned reports;
    if (__atomic_fetch_add(&reports,1u,__ATOMIC_RELAXED)>=48) return;
    fprintf(stderr,"nezha-camera: lifecycle %s status=%d collecting=%u running=%u invalid=%u generation=%u\n",
        operation,status,(unsigned)s->collecting,(unsigned)s->running,(unsigned)s->invalid,s->generation);
}

static void report_output(const struct Stream *s, unsigned index)
{
    static unsigned reports;
    if (!s->delivered[index] || __atomic_fetch_add(&reports,1u,__ATOMIC_RELAXED)>=40) return;
    fprintf(stderr,"nezha-camera: output=%s callbacks=%llu first_ticks=%llu last_ticks=%llu generation=%u\n",
        output_names[index],(unsigned long long)s->delivered[index],
        (unsigned long long)s->first_time[index],(unsigned long long)s->last_time[index],s->generation);
    if (index==0 && nezha_camera_renderer_report_flow)
        nezha_camera_renderer_report_flow(s->preview.completed_sequence,s->last_time[index],s->generation);
}

static void serial(struct Stream *stream, dispatch_block_t work)
{
    if (dispatch_get_specific(&queue_key) == stream) work();
    else dispatch_sync(stream->queue, work);
}

static CFNumberRef number(double value)
{
    return CFNumberCreate(NULL, kCFNumberDoubleType, &value);
}

static bool key_is(CFStringRef key, const char *name)
{
    char text[128];
    return key && CFGetTypeID(key) == CFStringGetTypeID() &&
        CFStringGetCString(key, text, sizeof(text), kCFStringEncodingUTF8) && !strcmp(text, name);
}

static CFStringRef string(const char *name)
{
    return CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
}

/* Keep the existing daemon stderr bounded while observing the original
 * source loader's requests. This does not change a property or its error. */
static void report_property(bool stream, CFStringRef key, NezhaFigStatus status, CFTypeRef value)
{
    static unsigned reports[2];
    if (__atomic_fetch_add(&reports[stream],1u,__ATOMIC_RELAXED) >= (stream ? 96u : 32u)) return;
    char name[128]="<invalid>", text[128]="";
    if (key && CFGetTypeID(key)==CFStringGetTypeID())
        (void)CFStringGetCString(key,name,sizeof(name),kCFStringEncodingUTF8);
    const char *kind="null";
    long count=-1;
    double scalar=0;
    if (value) {
        CFTypeID type=CFGetTypeID(value);
        kind="object";
        if (type==CFStringGetTypeID()) {
            kind="string";
            (void)CFStringGetCString(value,text,sizeof(text),kCFStringEncodingUTF8);
        } else if (type==CFArrayGetTypeID()) {
            kind="array";count=CFArrayGetCount(value);
        } else if (type==CFDictionaryGetTypeID()) kind="dictionary";
        else if (type==CFNumberGetTypeID()) {
            kind="number";(void)CFNumberGetValue(value,kCFNumberDoubleType,&scalar);
        } else if (type==CFBooleanGetTypeID()) {
            kind="boolean";scalar=CFBooleanGetValue(value);
        }
    }
    fprintf(stderr,"nezha-camera: %s copy key=%s status=%d kind=%s count=%ld scalar=%.3f text=%s\n",
        stream ? "stream" : "device",name,status,kind,count,scalar,text);
}

static CFDictionaryRef dictionary(void)
{
    return CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks);
}

static CFDictionaryRef supported(const char *const names[][3], size_t count)
{
    CFMutableDictionaryRef all = CFDictionaryCreateMutable(NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!all) return NULL;
    for (size_t i=0; i<count; ++i) {
        CFStringRef name=string(names[i][0]), type=string(names[i][1]), access=string(names[i][2]);
        if (!name || !type || !access) {
            if (name) CFRelease(name);
            if (type) CFRelease(type);
            if (access) CFRelease(access);
            CFRelease(all);
            return NULL;
        }
        const void *keys[]={CFSTR("PropertyType"), CFSTR("ReadWriteStatus")};
        const void *values[]={type,access};
        CFDictionaryRef one=CFDictionaryCreate(NULL,keys,values,2,
            &kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
        if (one) CFDictionarySetValue(all,name,one);
        CFRelease(name);CFRelease(type);CFRelease(access);
        if (!one) { CFRelease(all); return NULL; }
        CFRelease(one);
    }
    return all;
}

static void replace(CFDictionaryRef *where, CFDictionaryRef value)
{
    CFRetain(value);
    if (*where) CFRelease(*where);
    *where=value;
}

static void update_entry(const void *key,const void *value,void *context)
{
    CFDictionarySetValue((CFMutableDictionaryRef)context,key,value);
}

struct OutputUpdate { CFMutableDictionaryRef merged; bool nested,failed; };
static void mark_entry(const void *key,const void *value,void *context)
{
    (void)key;(void)value;*(bool *)context=true;
}

static bool is_null_value(CFTypeRef value)
{
    return !value || value==(CFTypeRef)kCFNull;
}

static void update_output(const void *key,const void *value,void *context)
{
    struct OutputUpdate *update=context;
    if (update->failed) return;
    CFTypeRef current=CFDictionaryGetValue(update->merged,key);
    bool nonempty=false;
    if (update->nested && !is_null_value(value) && CFGetTypeID(value)==CFDictionaryGetTypeID())
        CFDictionaryApplyFunction(value,mark_entry,&nonempty);
    if (nonempty && !is_null_value(current) && CFGetTypeID(current)==CFDictionaryGetTypeID()) {
        CFMutableDictionaryRef fields=CFDictionaryCreateMutableCopy(NULL,0,current);
        if (!fields) { update->failed=true;return; }
        CFDictionaryApplyFunction(value,update_entry,fields);
        CFDictionarySetValue(update->merged,key,fields);CFRelease(fields);
    } else CFDictionarySetValue(update->merged,key,value);
}

/* HakiOS updates each named output independently. The original24A446
 * prepareForStillImageCapture path likewise sets a dictionary containing
 * only StillImage when changing its retained-buffer count. Omitted outputs
 * keep their existing pool, handler and enabled state. */
static CFMutableDictionaryRef updated_outputs(CFDictionaryRef current,CFDictionaryRef value,bool nested)
{
    struct OutputUpdate update={CFDictionaryCreateMutableCopy(NULL,0,current),nested,false};
    if (!update.merged) return NULL;
    CFDictionaryApplyFunction(value,update_output,&update);
    if (update.failed) { CFRelease(update.merged);return NULL; }
    return update.merged;
}

static void report_output_state(const struct Stream *s,const char *operation,NezhaFigStatus status)
{
    static unsigned reports;
    if (__atomic_fetch_add(&reports,1u,__ATOMIC_RELAXED)>=48) return;
    fprintf(stderr,"nezha-camera: output-update %s status=%d sequence=%llu generation=%u running=%u "
        "primary=%u/%u/%u secondary=%u/%u/%u still=%u/%u/%u pending=%u\n",operation,status,
        (unsigned long long)s->preview.completed_sequence,s->generation,(unsigned)s->running,
        (unsigned)(s->output[0].pool!=NULL),(unsigned)(s->output[0].handler!=NULL),(unsigned)s->output[0].running,
        (unsigned)(s->output[1].pool!=NULL),(unsigned)(s->output[1].handler!=NULL),(unsigned)s->output[1].running,
        (unsigned)(s->output[2].pool!=NULL),(unsigned)(s->output[2].handler!=NULL),(unsigned)s->output[2].running,s->stills);
}

static NezhaFigStatus validate_outputs(CFDictionaryRef configurations,
    CFDictionaryRef handlers, CFDictionaryRef enabled)
{
    for (unsigned i=0; i<3; ++i) {
        CFStringRef name=string(output_names[i]);
        if (!name) return Unavailable;
        CFTypeRef configuration=CFDictionaryGetValue(configurations,name);
        CFTypeRef callbacks=CFDictionaryGetValue(handlers,name);
        CFTypeRef on=CFDictionaryGetValue(enabled,name);
        CFRelease(name);
        if ((!is_null_value(configuration) && CFGetTypeID(configuration)!=CFDictionaryGetTypeID()) ||
            (!is_null_value(callbacks) && CFGetTypeID(callbacks)!=CFDictionaryGetTypeID()) ||
            (!is_null_value(on) && CFGetTypeID(on)!=CFBooleanGetTypeID() && CFGetTypeID(on)!=CFNumberGetTypeID()))
            return Invalid;
        CFTypeRef pool=!is_null_value(configuration) ? CFDictionaryGetValue(configuration,CFSTR("BufferPool")) : NULL;
        if (!is_null_value(pool) && CFGetTypeID(pool)!=CVPixelBufferPoolGetTypeID()) return Invalid;
    }
    return 0;
}

static NezhaFigStatus refresh_outputs(struct Stream *stream)
{
    for (unsigned i=0; i<3; ++i) {
        CFStringRef name=string(output_names[i]);
        if (!name) return Unavailable;
        CFTypeRef configuration=CFDictionaryGetValue(stream->configurations,name);
        CFTypeRef handlers=CFDictionaryGetValue(stream->handlers,name);
        CFTypeRef enabled=CFDictionaryGetValue(stream->enabled,name);
        CFRelease(name);
        if (is_null_value(configuration) || is_null_value(handlers)) { nezha_camera_graph_output_reset(&stream->output[i]); continue; }
        if (CFGetTypeID(configuration)!=CFDictionaryGetTypeID() ||
            CFGetTypeID(handlers)!=CFDictionaryGetTypeID()) return Invalid;
        CFTypeRef pool=CFDictionaryGetValue(configuration,CFSTR("BufferPool"));
        CFTypeRef handler=CFDictionaryGetValue(handlers,CFSTR("PixelBufferHandler"));
        if (is_null_value(pool) || is_null_value(handler)) { nezha_camera_graph_output_reset(&stream->output[i]); continue; }
        if (stream->output[i].pool!=(CVPixelBufferPoolRef)pool ||
            stream->output[i].handler!=(NezhaCameraPixelHandler)handler) {
            CVReturn status=nezha_camera_graph_output_configure(&stream->output[i],
                (CVPixelBufferPoolRef)pool,(NezhaCameraPixelHandler)handler,i!=2);
            if (status) return status;
        }
        bool on=!is_null_value(enabled) && CFGetTypeID(enabled)==CFBooleanGetTypeID() && CFBooleanGetValue(enabled);
        if (!is_null_value(enabled) && CFGetTypeID(enabled)==CFNumberGetTypeID()) {
            double n=0;
            on=CFNumberGetValue(enabled,kCFNumberDoubleType,&n) && n>0;
        }
        /* StillImage is requested one frame at a time. Scalers follow the
         * graph's enabled dictionary. Never deliver merely on reservation. */
        if (stream->running && (on || i==2)) (void)nezha_camera_graph_output_start(&stream->output[i]);
        else nezha_camera_graph_output_stop(&stream->output[i]);
    }
    return 0;
}

static double af_dict_number(CFDictionaryRef d, const char *name, double fallback)
{
    CFStringRef k=CFStringCreateWithCString(NULL,name,kCFStringEncodingUTF8);
    if (!k) return fallback;
    CFTypeRef v=CFDictionaryGetValue(d,k);
    CFRelease(k);
    double n=fallback;
    if (v && CFGetTypeID(v)==CFNumberGetTypeID() &&
        CFNumberGetValue(v,kCFNumberDoubleType,&n) && isfinite(n)) return n;
    return fallback;
}

static void af_reset_window(struct NezhaAfState *af)
{
    af->window[0]=0.3f; af->window[1]=0.3f;
    af->window[2]=0.7f; af->window[3]=0.7f;
}

static void af_parse_window(struct NezhaAfState *af, CFTypeRef value)
{
    CFDictionaryRef w=NULL;
    if (value && CFGetTypeID(value)==CFArrayGetTypeID() && CFArrayGetCount(value)>0)
        w=CFArrayGetValueAtIndex(value,0);
    else if (value && CFGetTypeID(value)==CFDictionaryGetTypeID())
        w=(CFDictionaryRef)value;
    double width=0, height=0;
    if (!w || CFGetTypeID(w)!=CFDictionaryGetTypeID() ||
        (width=af_dict_number(w,"width",0))<=0 ||
        (height=af_dict_number(w,"height",0))<=0) {
        af_reset_window(af);
        return;
    }
    double x0=af_dict_number(w,"hStart",0)/1000.0;
    double y0=af_dict_number(w,"vStart",0)/1000.0;
    width/=1000.0; height/=1000.0;
    if (width<0.1) { x0-=(0.1-width)*0.5; width=0.1; }
    if (height<0.1) { y0-=(0.1-height)*0.5; height=0.1; }
    if (width>1.0) width=1.0;
    if (height>1.0) height=1.0;
    if (x0<0.0) x0=0.0;
    if (x0+width>1.0) x0=1.0-width;
    if (y0<0.0) y0=0.0;
    if (y0+height>1.0) y0=1.0-height;
    af->window[0]=(float)x0; af->window[1]=(float)y0;
    af->window[2]=(float)(x0+width); af->window[3]=(float)(y0+height);
}

static void af_reset_session(struct NezhaAfState *af)
{
    float saved_win[4]={af->window[0],af->window[1],af->window[2],af->window[3]};
    double saved_mode=af->mode;
    memset(af,0,sizeof(*af));
    if (saved_win[2]>saved_win[0] && saved_win[3]>saved_win[1]) {
        memcpy(af->window,saved_win,sizeof(saved_win));
    } else {
        af_reset_window(af);
    }
    af->mode=saved_mode;
}

static void af_go(struct Stream *s, uint32_t target)
{
    struct NezhaAfState *af=&s->af;
    if (!s->backend.focus || af->maximum<=af->minimum) return;
    if (target<af->minimum) target=af->minimum;
    if (target>af->maximum) target=af->maximum;
    af->target=target;
    uint32_t next=target;
    if (af->at<target && target-af->at>af->max_ramp) next=af->at+af->max_ramp;
    else if (af->at>target && af->at-target>af->max_ramp) next=af->at-af->max_ramp;
    struct hakios_camera_command cmd={.command=HAKIOS_CAMERA_FOCUS,.a=next};
    if (s->backend.focus(s->backend.context,&cmd)) return;
    af->at=next;
    af->wait_frames=0;
    af->steps++;
    af->sum_sharpness=0; af->sum_level=0; af->measured=0;
}

static void af_start_sweep(struct Stream *s, const char *reason)
{
    struct NezhaAfState *af=&s->af;
    af->state=AfSweep;
    af->now=false; af->sweep=false; af->turned=false;
    af->best=af->at;
    af->best_sharpness=-1.0f;
    af->min_sharpness=1e9f;
    af->worse=0; af->steps=0; af->watch_skip=0;
    af->way=(af->at-af->minimum<=af->maximum-af->at) ? 1 : -1;
    const uint32_t edge=af->way>0 ? af->minimum : af->maximum;
    fprintf(stderr,"nezha-camera: AF sweep start reason=%s at=%u edge=%u range=%u..%u step=%u/%u win=%.2f,%.2f-%.2f,%.2f\n",
        reason,af->at,edge,af->minimum,af->maximum,af->coarse_step,af->fine_step,
        af->window[0],af->window[1],af->window[2],af->window[3]);
    af_go(s,edge);
}

static void af_start_fine(struct Stream *s)
{
    struct NezhaAfState *af=&s->af;
    af->state=AfFineSearch;
    const uint32_t span=af->fine_step*2u;
    const uint32_t lo=(af->best>af->minimum+span) ? af->best-span : af->minimum;
    af->fine_to=(af->best+span<=af->maximum) ? af->best+span : af->maximum;
    af->best_sharpness=-1.0f;
    af_go(s,lo);
}

static void af_step_frame(struct Stream *s, const struct NezhaCameraPreviewFrame *frame,
    const uint8_t *raw, const struct hakios_camera_frame *actual, CFDictionaryRef metadata)
{
    if (!s->backend.focus) return;
    const double pos_d=af_dict_number(metadata,"FocusPosition",-1.0);
    const double min_d=af_dict_number(metadata,"FocusRangeMin",-1.0);
    const double max_d=af_dict_number(metadata,"FocusRangeMax",-1.0);
    if (pos_d<0.0 || pos_d>4095.0 || min_d<0.0 || max_d>4095.0 || min_d>=max_d) return;
    const uint32_t actual_focus=(uint32_t)(pos_d+0.5);
    const uint32_t af_min=(uint32_t)(min_d+0.5);
    const uint32_t af_max=(uint32_t)(max_d+0.5);
    struct NezhaAfState *af=&s->af;
    af->minimum=af_min; af->maximum=af_max;
    const uint32_t range=af_max-af_min;
    uint32_t cstep=range/14u;
    if (cstep<24u) cstep=24u;
    if (cstep>256u) cstep=256u;
    uint32_t fstep=cstep/4u;
    if (fstep<8u) fstep=8u;
    if (fstep>48u) fstep=48u;
    uint32_t ramp=range/4u;
    if (ramp<200u) ramp=200u;
    if (ramp>600u) ramp=600u;
    af->coarse_step=cstep; af->fine_step=fstep; af->max_ramp=ramp;
    if (!af->initialized) {
        af->initialized=true;
        af->at=af->target=actual_focus;
        af_start_sweep(s,"init");
        return;
    }
    if (af->now) {
        af->at=actual_focus;
        af_start_sweep(s,"tap");
        return;
    }
    if (actual_focus!=af->at) {
        if (++af->wait_frames>12u) {
            af->wait_frames=0;
            struct hakios_camera_command retry={.command=HAKIOS_CAMERA_FOCUS,.a=af->at};
            (void)s->backend.focus(s->backend.context,&retry);
        }
        return;
    }
    af->wait_frames=0;
    if (af->at!=af->target) {
        af_go(s,af->target);
        return;
    }
    if (af->state==AfWatch) {
        if (af->locked) return;
        if (++af->watch_skip<3u) return;
        af->watch_skip=0;
    }
    struct hakios_camera_frame f_hdr={0};
    f_hdr.width=frame->width; f_hdr.height=frame->height;
    f_hdr.stride=frame->stride; f_hdr.bayer=frame->bayer; f_hdr.black=frame->black;
    float level=0.0f;
    float sharpness=isp_sharpness(&f_hdr,raw,af->window[0],af->window[1],af->window[2],af->window[3],&level);
    const unsigned needed=(actual && actual->gain_unity && actual->gain>=16u*actual->gain_unity) ? 2u : 1u;
    if (af->state!=AfWatch && needed>1u) {
        af->sum_sharpness+=sharpness; af->sum_level+=level;
        if (++af->measured<needed) return;
        sharpness=af->sum_sharpness/(float)af->measured;
        level=af->sum_level/(float)af->measured;
        af->sum_sharpness=0; af->sum_level=0; af->measured=0;
    }
    switch (af->state) {
    case AfWatch:
        if (af->sharpness>0.0f && sharpness>af->sharpness*0.65f && sharpness<af->sharpness*1.6f &&
            level>af->level*0.70f && level<af->level*1.40f) {
            af->unlike=0;
            return;
        }
        if (af->sharpness>0.0f && ++af->unlike<3u) return;
        af->sweep=(af->sharpness<=0.0f || sharpness<af->sharpness*0.35f);
        af->state=AfSteady;
        af->steady=0;
        af->last_sharpness=sharpness;
        af->last_level=level;
        return;
    case AfSteady:
        if (fabsf(sharpness-af->last_sharpness)<0.15f*(af->last_sharpness>1e-6f ? af->last_sharpness : 1e-6f) &&
            fabsf(level-af->last_level)<0.10f*(af->last_level>1.0f ? af->last_level : 1.0f)) {
            af->steady++;
        } else {
            af->steady=0;
        }
        af->last_sharpness=sharpness; af->last_level=level;
        if (af->steady<4u) return;
        if (af->sweep) {
            af_start_sweep(s,"scene-big");
            return;
        }
        af->state=AfClimb;
        af->best=af->start=af->at;
        af->best_sharpness=sharpness;
        af->way=(af->at+af->coarse_step>af->maximum) ? -1 : 1;
        af->turned=false; af->worse=0; af->steps=0;
        af_go(s,(uint32_t)((int)af->at+af->way*(int)af->coarse_step));
        return;
    case AfClimb: {
        const int next=(int)af->at+af->way*(int)af->coarse_step;
        const bool end=(next<(int)af->minimum || next>(int)af->maximum);
        if (sharpness>af->best_sharpness*1.02f) {
            af->best=af->at; af->best_sharpness=sharpness; af->worse=0;
        } else {
            af->worse++;
        }
        if (af->worse<2u && !end) { af_go(s,(uint32_t)next); return; }
        const int rev=(int)af->best-af->way*(int)af->coarse_step;
        if (!af->turned && af->best==af->start && rev>=(int)af->minimum && rev<=(int)af->maximum) {
            af->turned=true; af->way=-af->way; af->worse=0;
            af_go(s,(uint32_t)rev);
            return;
        }
        af_start_fine(s);
        return;
    }
    case AfSweep: {
        if (sharpness<af->min_sharpness) af->min_sharpness=sharpness;
        if (sharpness>af->best_sharpness) {
            af->best=af->at; af->best_sharpness=sharpness; af->worse=0;
        } else if (af->best_sharpness>af->min_sharpness*1.40f && sharpness<af->best_sharpness*0.80f) {
            af->worse++;
        }
        const int next=(int)af->at+af->way*(int)af->coarse_step;
        if (af->worse<2u && next>=(int)af->minimum && next<=(int)af->maximum) {
            af_go(s,(uint32_t)next);
            return;
        }
        af_start_fine(s);
        return;
    }
    case AfFineSearch:
        if (sharpness>af->best_sharpness) {
            af->best=af->at; af->best_sharpness=sharpness;
        }
        if (af->at+af->fine_step<=af->fine_to) {
            af_go(s,af->at+af->fine_step);
            return;
        }
        af->state=AfSettle;
        af_go(s,af->best);
        return;
    case AfSettle:
        af->state=AfWatch;
        af->sharpness=sharpness; af->level=level;
        af->unlike=0; af->watch_skip=0;
        fprintf(stderr,"nezha-camera: AF locked dac=%u range=%u..%u moves=%u sharpness=%.4f level=%.1f win=%.2f,%.2f-%.2f,%.2f\n",
            af->at,af->minimum,af->maximum,af->steps,sharpness,level,
            af->window[0],af->window[1],af->window[2],af->window[3]);
        return;
    }
}

static NezhaFigStatus begin(struct Stream *s, bool graph)
{
    if (s->invalid) return Unavailable;
    if (graph && s->running) return 0;
    if (!s->collecting) {
        const uint32_t target = (s->sensor_id == 0u) ? s->active_rear_sensor : s->sensor_id;
        (void)nezha_camera_device_backend_select_sensor(target);
        if (s->backend.bind_stream && s->self_obj)
            (void)s->backend.bind_stream(s->backend.context,s->self_obj);
        NezhaFigStatus result=s->backend.begin(s->backend.context);
        if (result) return result;
        s->collecting=true;
    }
    if (graph) {
        const float saved_zoom=s->preview.processing.zoom;
        nezha_camera_preview_init(&s->preview);
        if (isfinite(saved_zoom) && saved_zoom>=1.0f && saved_zoom<=8.0f)
            s->preview.processing.zoom=saved_zoom;
        af_reset_session(&s->af);
        memset(s->delivered,0,sizeof(s->delivered));
        memset(s->first_time,0,sizeof(s->first_time));
        memset(s->last_time,0,sizeof(s->last_time));
        __atomic_add_fetch(&s->generation,1u,__ATOMIC_RELEASE);
        s->running=true;
        NezhaFigStatus result=refresh_outputs(s);
        if (result) {
            s->running=false;
            for (unsigned i=0;i<3;++i) nezha_camera_graph_output_stop(&s->output[i]);
        }
        return result;
    }
    return 0;
}

static NezhaFigStatus stop_on_queue(struct Stream *s)
{
    if (s->running) for (unsigned i=0;i<3;++i) report_output(s,i);
    s->running=false;s->stills=0;__atomic_add_fetch(&s->generation,1u,__ATOMIC_RELEASE);
    for (unsigned i=0;i<3;++i) nezha_camera_graph_output_stop(&s->output[i]);
    if (!s->collecting) return 0;
    NezhaFigStatus result=s->backend.end(s->backend.context);
    if (!result) s->collecting=false;
    return result;
}

static NezhaFigStatus stream_start(NezhaFigObject o)
{
    struct Stream *s=stream_of(o);if (!s || !s->queue) return Unavailable;
    __block NezhaFigStatus result;
    serial(s,^{ result=begin(s,true); report_lifecycle("graph-start",s,result); });return result;
}

static NezhaFigStatus stream_stop(NezhaFigObject o)
{
    struct Stream *s=stream_of(o);if (!s || !s->queue) return Unavailable;
    __block NezhaFigStatus result;
    serial(s,^{ report_lifecycle("graph-stop-enter",s,0); result=stop_on_queue(s);
        report_lifecycle("graph-stop-done",s,result); });return result;
}

static NezhaFigStatus stream_invalidate(NezhaFigObject o)
{
    struct Stream *s=stream_of(o);if (!s || !s->queue) return Unavailable;
    __block NezhaFigStatus result;
    serial(s,^{ report_lifecycle("invalidate-enter",s,0); s->invalid=true; result=stop_on_queue(s);
        report_lifecycle("invalidate-done",s,result); });return result;
}

static void stream_finalize(NezhaFigObject o)
{
    struct Stream *s=stream_of(o);if (!s) return;
    if (s->queue) {
        (void)stream_invalidate(o);
        if (s->bound && s->backend.bind_stream)
            (void)s->backend.bind_stream(s->backend.context,NULL);
        serial(s,^{ for (unsigned i=0;i<3;++i) nezha_camera_graph_output_reset(&s->output[i]); });
        dispatch_release(s->queue);
    }
    CFTypeRef owned[]={s->configurations,s->handlers,s->enabled,s->colors,s->formats,s->supported};
    for (unsigned i=0;i<sizeof(owned)/sizeof(owned[0]);++i) if (owned[i]) CFRelease(owned[i]);
}

static NezhaFigString stream_description(NezhaFigObject o)
{
    (void)o;return CFRetain(CFSTR("<NezhaCaptureStream OVX10500U>"));
}

static NezhaFigStatus stream_copy(NezhaFigObject o,NezhaFigString key,NezhaFigAllocator allocator,void *out)
{
    (void)allocator;
    if (!out) return Invalid;
    *(CFTypeRef *)out=NULL;
    struct Stream *s=stream_of(o);if (!s || !s->queue) return Unavailable;
    __block CFTypeRef value=NULL;
    serial(s,^{
        const uint32_t sid=s->sensor_id<4u ? s->sensor_id : 0u;
        if (key_is(key,"PortType")) {
            value=CFRetain(sid==0u ? CFSTR("PortTypeBack") : sid==1u ? CFSTR("PortTypeFront") :
                sid==2u ? CFSTR("PortTypeBackSuperWide") : CFSTR("PortTypeBackTelephoto"));
        } else if (key_is(key,"UniqueID")) {
            value=CFRetain(sid==0u ? CFSTR("com.apple.avfoundation.avcapturedevice.built-in_video:0") :
                sid==1u ? CFSTR("com.apple.avfoundation.avcapturedevice.built-in_video:1") :
                sid==2u ? CFSTR("com.apple.avfoundation.avcapturedevice.built-in_video:5") :
                CFSTR("com.apple.avfoundation.avcapturedevice.built-in_video:2"));
        } else if (key_is(key,"ModelID")) {
            value=CFRetain(sid==0u ? CFSTR("nezha.ovx10500u.main") : sid==1u ? CFSTR("nezha.ov50m.front") :
                sid==2u ? CFSTR("nezha.s5kjn5.ultrawide") : CFSTR("nezha.s5khpe.telephoto"));
        } else if (key_is(key,"NonLocalizedName") || key_is(key,"LocalizedName")) {
            value=CFRetain(sid==0u ? CFSTR("Back Camera") : sid==1u ? CFSTR("Front Camera") :
                sid==2u ? CFSTR("Back Ultra Wide Camera") : CFSTR("Back Telephoto Camera"));
        }
        else if (key_is(key,"Manufacturer")) value=CFRetain(CFSTR("Xiaomi"));
        else if (key_is(key,"SupportedFormatsArray")) value=CFRetain(s->formats);
        else if (key_is(key,"FormatDescription")) {
            CFDictionaryRef format=CFArrayGetValueAtIndex(s->formats,0);
            CFTypeRef description=CFDictionaryGetValue(format,CFSTR("FormatDescription"));
            if (description) value=CFRetain(description);
        }
        else if (key_is(key,"SupportedPropertiesDictionary")) value=CFRetain(s->supported);
        else if (key_is(key,"Clock")) value=CFRetain(CMClockGetHostTimeClock());
        else if (key_is(key,"FormatIndex")) value=number(0);
        else if (key_is(key,"MinimumFrameRate")) value=number(s->min_fps);
        else if (key_is(key,"MaximumFrameRate")) value=number(s->max_fps);
        else if (key_is(key,"MaximumAllowedFrameRate")) value=number(s->max_allowed_fps);
        else if (key_is(key,"FocalLength")) {
            static const double fl[4]={8.71,2.69,1.54,20.0};
            value=number(fl[sid]);
        } else if (key_is(key,"LensFNumber")) {
            static const double fn[4]={1.67,2.20,2.20,2.39};
            value=number(fn[sid]);
        } else if (key_is(key,"PixelSize")) value=number(3.2);
        else if (key_is(key,"MaxZoomFactor")) {
#if defined(__APPLE__) && TARGET_OS_IPHONE
            value=number(sid==0u ? 40.0 : 4.0);
#else
            value=number(8.0);
#endif
        }
        else if (key_is(key,"ZoomFactor")) value=number(s->requested_zoom >= 1.0 ? s->requested_zoom : (double)s->preview.processing.zoom);
        else if (key_is(key,"ColorSpace")) value=number(0);
        else if (key_is(key,"SupportedColorSpaces")) {
            CFNumberRef srgb=number(0);
            if (srgb) { value=CFArrayCreate(NULL,(const void **)&srgb,1,&kCFTypeArrayCallBacks); CFRelease(srgb); }
        } else if (key_is(key,"HasAutoFocusPositionSensor") || key_is(key,"DeferAdditionOfAttachments")) value=CFRetain(kCFBooleanFalse);
        else if (key_is(key,"MultipleOutputSupportEnabled")) value=CFRetain(s->multiple_output_enabled ? kCFBooleanTrue : kCFBooleanFalse);
        else if (key_is(key,"HighCurrentTorchEnabled")) value=CFRetain(s->high_current_torch ? kCFBooleanTrue : kCFBooleanFalse);
        else if (key_is(key,"FaceDetectionEnabled")) value=CFRetain(s->face_detection ? kCFBooleanTrue : kCFBooleanFalse);
        else if (key_is(key,"VideoRecordingInProgress")) value=CFRetain(s->video_recording ? kCFBooleanTrue : kCFBooleanFalse);
        else if (key_is(key,"ChromaNoiseReductionEnabled")) value=CFRetain(s->chroma_nr ? kCFBooleanTrue : kCFBooleanFalse);
        else if (key_is(key,"TemporalNoiseReductionEnabled")) value=CFRetain(s->temporal_nr ? kCFBooleanTrue : kCFBooleanFalse);
        else if (key_is(key,"LimitAERange")) value=CFRetain(s->limit_ae_range ? kCFBooleanTrue : kCFBooleanFalse);
        else if (key_is(key,"ExposureBias")) value=number(s->exposure_bias);
        else if (key_is(key,"DeviceOrientation")) value=number(s->device_orientation);
        else if (key_is(key,"FlashMode")) value=number(s->flash_mode);
        else if (key_is(key,"HasFlash") || key_is(key,"FlashAvailable") || key_is(key,"TorchAvailable"))
            value=CFRetain(s->sensor_id!=1u ? kCFBooleanTrue : kCFBooleanFalse);
        else if (key_is(key,"MaxTorchLevel")) value=number(s->sensor_id!=1u ? 1.0 : 0.0);
        else if (key_is(key,"TorchMode")) value=number(s->torch_mode);
        else if (key_is(key,"TorchLevel")) value=number(s->torch_level);
        else if (key_is(key,"MaxIntegrationTime")) value=number(s->max_integration_time);
        else if (key_is(key,"AEMaxGain")) value=number(s->ae_max_gain);
        else if (key_is(key,"AEMinGain")) value=number(s->ae_min_gain);
        else if (key_is(key,"MemoryPoolID")) value=number(s->memory_pool_id);
        else if (key_is(key,"AEMeteringMode")) value=number(s->ae_metering_mode);
        else if (key_is(key,"MaxFrameCoalescingDuration")) value=number(s->max_frame_coalescing);
        else if (key_is(key,"AEStability")) value=number(s->ae_stability);
        else if (key_is(key,"RegionOfInterestForCameraControls") ||
            key_is(key,"AEWindowParams") || key_is(key,"HistogramParams") ||
            key_is(key,"FaceDetectionConfiguration")) value=dictionary();
        else if (key_is(key,"VideoOutputConfigurations")) value=CFRetain(s->configurations);
        else if (key_is(key,"VideoOutputsEnabled")) value=CFRetain(s->enabled);
        else if (key_is(key,"VideoOutputsColorInfo")) value=CFRetain(s->colors);
        else if (key_is(key,"AutoFocusMode")) value=number(s->af.mode);
        else if (key_is(key,"AFWindowParams")) value=CFArrayCreate(NULL,NULL,0,&kCFTypeArrayCallBacks);
    });
    *(CFTypeRef *)out=value;
    const NezhaFigStatus status=value ? 0 : Unavailable;
    report_property(true,key,status,value);
    return status;
}

static NezhaFigStatus stream_set(NezhaFigObject o,NezhaFigString key,const void *value)
{
    struct Stream *s=stream_of(o);if (!s || !s->queue) return Unavailable;
    __block NezhaFigStatus result=Unsupported;
    serial(s,^{
        if (s->invalid) { result=Unavailable;return; }
        if (key_is(key,"VideoOutputConfigurations") || key_is(key,"VideoOutputsEnabled") ||
            key_is(key,"VideoOutputHandlers") || key_is(key,"VideoOutputsColorInfo")) {
            if (!value || CFGetTypeID(value)!=CFDictionaryGetTypeID()) { result=Invalid;return; }
            CFDictionaryRef *where=key_is(key,"VideoOutputConfigurations") ? &s->configurations :
                key_is(key,"VideoOutputsEnabled") ? &s->enabled :
                key_is(key,"VideoOutputHandlers") ? &s->handlers : &s->colors;
            CFMutableDictionaryRef merged=updated_outputs(*where,value,where==&s->configurations);
            if (!merged) { result=Unavailable;return; }
            result=validate_outputs(where==&s->configurations ? merged : s->configurations,
                where==&s->handlers ? merged : s->handlers, where==&s->enabled ? merged : s->enabled);
            if (result) { CFRelease(merged);return; }
            replace(where,merged);CFRelease(merged);
            if (where==&s->colors) { result=0;return; }
            __atomic_add_fetch(&s->generation,1u,__ATOMIC_RELEASE);
            result=refresh_outputs(s);
            if (result) {
                s->running=false;
                for (unsigned i=0;i<3;++i) nezha_camera_graph_output_stop(&s->output[i]);
            }
            report_output_state(s,where==&s->configurations ? "configurations" :
                where==&s->handlers ? "handlers" : "enabled",result);
            return;
        }
        if (key_is(key,"StillImageCaptureNow")) {
            /* Original24A446 discards an empty options dictionary before
             * sending this command. NULL requests one ordinary photograph;
             * the device/stream still attaches its own capture settings. */
            if (value && CFGetTypeID(value)!=CFDictionaryGetTypeID()) result=Invalid;
            else if (!s->running || !s->output[2].running) result=Unavailable;
            else if (s->stills) result=-12781;
            else {
                s->stills=1;result=0;
                double req_flash=s->flash_mode;
                if (value && CFGetTypeID(value)==CFDictionaryGetTypeID()) {
                    CFTypeRef fm=CFDictionaryGetValue((CFDictionaryRef)value,CFSTR("FlashMode"));
                    double n=0.0;
                    if (fm && CFGetTypeID(fm)==CFNumberGetTypeID() &&
                        CFNumberGetValue((CFNumberRef)fm,kCFNumberDoubleType,&n) && isfinite(n))
                        req_flash=n;
                }
                if (s->sensor_id!=1u && req_flash>=1.0) {
                    const float restore_lvl=(s->torch_mode==1.0 && s->torch_level>0.0) ? (float)s->torch_level : 0.0f;
                    (void)nezha_camera_device_backend_set_torch(0.85f);
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,350LL*1000000LL),
                        dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
                            (void)nezha_camera_device_backend_set_torch(restore_lvl);
                        });
                }
            }
            static unsigned requests;
            if (__atomic_fetch_add(&requests,1u,__ATOMIC_RELAXED)<16)
                fprintf(stderr,"nezha-camera: still request payload=%s status=%d sequence=%llu generation=%u pending=%u\n",
                    !value ? "none" : CFGetTypeID(value)==CFDictionaryGetTypeID() ? "dictionary" : "other",
                    result,(unsigned long long)s->preview.completed_sequence,s->generation,s->stills);
            report_output_state(s,"StillImageCaptureNow",result);
            return;
        }
        if (key_is(key,"AutoFocusNow") || key_is(key,"ContinuousAutoFocusNow") ||
            key_is(key,"FocusNow") || key_is(key,"PeakTrackingFocusNow") ||
            key_is(key,"LockAFNow") || key_is(key,"ManualFocusNow") ||
            key_is(key,"AFWindowParams") || key_is(key,"AutoFocusMode")) {
            if (key_is(key,"AFWindowParams")) {
                af_parse_window(&s->af,value);
            } else if (key_is(key,"AutoFocusMode")) {
                double mode=0;
                if (value && CFGetTypeID(value)==CFNumberGetTypeID() &&
                    CFNumberGetValue(value,kCFNumberDoubleType,&mode) && isfinite(mode))
                    s->af.mode=mode;
            } else if (key_is(key,"LockAFNow")) {
                bool lock=true;
                if (value && CFGetTypeID(value)==CFBooleanGetTypeID()) lock=CFBooleanGetValue(value)!=0;
                s->af.locked=lock;
            } else if (key_is(key,"ManualFocusNow")) {
                double lp=-1.0;
                if (value && CFGetTypeID(value)==CFNumberGetTypeID())
                    (void)CFNumberGetValue(value,kCFNumberDoubleType,&lp);
                else if (value && CFGetTypeID(value)==CFDictionaryGetTypeID())
                    lp=af_dict_number((CFDictionaryRef)value,"LensPosition",-1.0);
                s->af.locked=true;
                if (s->af.initialized && isfinite(lp) && lp>=0.0 && lp<=1.0) {
                    const uint32_t dac=s->af.minimum+(uint32_t)(lp*(double)(s->af.maximum-s->af.minimum)+0.5);
                    s->af.state=AfWatch;
                    af_go(s,dac);
                }
            } else {
                s->af.locked=false;
                s->af.now=true;
                s->af.sweep=true;
            }
            result=0;
            return;
        }
        if (key_is(key,"DeferAdditionOfAttachments")) {
            result=value && CFGetTypeID(value)==CFBooleanGetTypeID() && !CFBooleanGetValue(value) ? 0 : Unsupported;
            return;
        }
        if (key_is(key,"FormatIndex") || key_is(key,"ColorSpace")) {
            double n;
            if (!value || CFGetTypeID(value)!=CFNumberGetTypeID() ||
                !CFNumberGetValue(value,kCFNumberDoubleType,&n)) { result=Invalid;return; }
            result=n==0 ? 0 : Unsupported;
            return;
        }
        if (key_is(key,"ZoomFactor")) {
            double n;
            if (!value || CFGetTypeID(value)!=CFNumberGetTypeID() ||
                !CFNumberGetValue(value,kCFNumberDoubleType,&n)) { result=Invalid;return; }
#if defined(__APPLE__) && TARGET_OS_IPHONE
            const double max_z=(s->sensor_id==0u) ? 40.0 : 4.0;
            if (!isfinite(n) || n<1.0 || n>max_z) { result=Unsupported;return; }
            s->requested_zoom=n;
            if (s->sensor_id==0u) {
                /* Xiaomi 17 Ultra unified Back Camera (display = n / 2.0):
                 *   n < 1.90  (0.5x..0.95x): Ultra-Wide S5KJN5 (sensor 2), digital crop = n
                 *   1.90..6.30 (1.0x..3.15x): Wide OVX10500U (sensor 0), digital crop = n / 2.0
                 *   >= 6.30   (3.2x..20.0x): Tele S5KHPE (sensor 3) + SEM1218S 3.26x..4.35x optical! */
                uint32_t target=0u;
                double crop=1.0;
                if (n < 1.90) {
                    target=2u;
                    crop=n;
                } else if (n < 6.30) {
                    target=0u;
                    crop=n / 2.0;
                } else {
                    target=3u;
                    const double disp=n / 2.0;
                    const double opt=disp < 3.26 ? 3.26 : (disp > 4.35 ? 4.35 : disp);
                    (void)nezha_camera_device_backend_set_optical_zoom((float)opt);
                    crop=disp / opt;
                }
                if (crop < 1.0) crop=1.0;
                if (target != s->active_rear_sensor) {
                    const uint32_t prev_sensor=s->active_rear_sensor;
                    s->active_rear_sensor=target;
                    /* Reset ISP/AE/AWB/LSC/AF state on physical sensor switch so the new sensor
                     * never inherits stale asked_lines/asked_gain (which froze Wide 1x AE!). */
                    nezha_camera_preview_init(&s->preview);
                    s->preview.processing.zoom=(float)crop;
                    af_reset_session(&s->af);
                    fprintf(stderr,"nezha-camera: rear zoom=%.2f sensor %u -> %u (crop=%.2f)\n",
                        n,prev_sensor,target,crop);
                    (void)nezha_camera_device_backend_select_sensor(target);
                } else {
                    s->preview.processing.zoom=(float)crop;
                }
            } else {
                s->preview.processing.zoom=(float)n;
            }
#else
            if (!isfinite(n) || n<1.0 || n>8.0) { result=Unsupported;return; }
            s->requested_zoom=n;
            s->preview.processing.zoom=(float)n;
#endif
            result=0;
            return;
        }
        if (key_is(key,"MinimumFrameRate") || key_is(key,"MaximumFrameRate") || key_is(key,"MaximumAllowedFrameRate")) {
            double n;
            if (!value || CFGetTypeID(value)!=CFNumberGetTypeID() ||
                !CFNumberGetValue(value,kCFNumberDoubleType,&n)) { result=Invalid;return; }
            if (!isfinite(n) || n<1.0 || n>30.0) { result=Unsupported;return; }
            if (key_is(key,"MinimumFrameRate")) s->min_fps=n;
            else if (key_is(key,"MaximumFrameRate")) s->max_fps=n;
            else s->max_allowed_fps=n;
            result=0;
            return;
        }
        if (key_is(key,"MultipleOutputSupportEnabled") || key_is(key,"HighCurrentTorchEnabled") ||
            key_is(key,"FaceDetectionEnabled") || key_is(key,"VideoRecordingInProgress") ||
            key_is(key,"ChromaNoiseReductionEnabled") || key_is(key,"TemporalNoiseReductionEnabled") ||
            key_is(key,"LimitAERange")) {
            if (!value || CFGetTypeID(value)!=CFBooleanGetTypeID()) { result=Invalid;return; }
            const bool flag=CFBooleanGetValue(value)!=0;
            if (key_is(key,"MultipleOutputSupportEnabled")) s->multiple_output_enabled=flag;
            else if (key_is(key,"HighCurrentTorchEnabled")) s->high_current_torch=flag;
            else if (key_is(key,"FaceDetectionEnabled")) s->face_detection=flag;
            else if (key_is(key,"VideoRecordingInProgress")) s->video_recording=flag;
            else if (key_is(key,"ChromaNoiseReductionEnabled")) s->chroma_nr=flag;
            else if (key_is(key,"TemporalNoiseReductionEnabled")) s->temporal_nr=flag;
            else s->limit_ae_range=flag;
            result=0;
            return;
        }
        if (key_is(key,"AEMeteringMode")) {
            if (!value) { result=Invalid;return; }
            if (CFGetTypeID(value)==CFStringGetTypeID()) { result=0;return; }
            double n;
            if (CFGetTypeID(value)!=CFNumberGetTypeID() ||
                !CFNumberGetValue(value,kCFNumberDoubleType,&n) || !isfinite(n)) { result=Invalid;return; }
            s->ae_metering_mode=n;
            result=0;
            return;
        }
        if (key_is(key,"ExposureBias") || key_is(key,"DeviceOrientation") || key_is(key,"FlashMode") ||
            key_is(key,"TorchMode") || key_is(key,"TorchLevel") || key_is(key,"MaxIntegrationTime") || key_is(key,"AEMaxGain") ||
            key_is(key,"AEMinGain") || key_is(key,"MemoryPoolID") || key_is(key,"AEStability") ||
            key_is(key,"MaxFrameCoalescingDuration")) {
            double n;
            if (!value || CFGetTypeID(value)!=CFNumberGetTypeID() ||
                !CFNumberGetValue(value,kCFNumberDoubleType,&n) || !isfinite(n)) { result=Invalid;return; }
            if (key_is(key,"ExposureBias")) s->exposure_bias=n;
            else if (key_is(key,"DeviceOrientation")) s->device_orientation=n;
            else if (key_is(key,"FlashMode")) {
                s->flash_mode=n;
            } else if (key_is(key,"TorchMode")) {
                s->torch_mode=n;
                if (s->sensor_id!=1u) {
                    if (n==1.0) (void)nezha_camera_device_backend_set_torch(s->torch_level>0.0 ? (float)s->torch_level : 0.6f);
                    else if (n==0.0) (void)nezha_camera_device_backend_set_torch(0.0f);
                }
            } else if (key_is(key,"TorchLevel")) {
                s->torch_level=n;
                if (s->sensor_id!=1u) (void)nezha_camera_device_backend_set_torch((float)n);
            }
            else if (key_is(key,"MaxIntegrationTime")) s->max_integration_time=n;
            else if (key_is(key,"AEMaxGain")) s->ae_max_gain=n;
            else if (key_is(key,"AEMinGain")) s->ae_min_gain=n;
            else if (key_is(key,"MemoryPoolID")) s->memory_pool_id=n;
            else if (key_is(key,"AEStability")) s->ae_stability=n;
            else s->max_frame_coalescing=n;
            result=0;
            return;
        }
        if (key_is(key,"LockAENow") || key_is(key,"UnlockAENow") ||
            key_is(key,"LockAWBNow") || key_is(key,"UnlockAWBNow") ||
            key_is(key,"TimeMachineSuspendNow") || key_is(key,"TimeMachineResumeNow") ||
            key_is(key,"RegionOfInterestForCameraControls") ||
            key_is(key,"AEWindowParams") || key_is(key,"Apply3AWindowSettings") ||
            key_is(key,"HistogramParams") || key_is(key,"FaceDetectionConfiguration") ||
            key_is(key,"AFEarlyOutParams") || key_is(key,"AFSearchPositions")) {
            result=0;
            return;
        }
    });return result;
}

static void add_missing(const void *key,const void *value,void *context)
{
    CFMutableDictionaryRef dictionary=context;
    if (!CFDictionaryGetValue(dictionary,key)) CFDictionarySetValue(dictionary,key,value);
}

static NezhaFigStatus stream_attachments(NezhaFigObject o,NezhaFigSample sample,NezhaFigDictionary options)
{
    (void)o;(void)options;
    if (!sample) return Invalid;
    /* HakiOS's AddAttachmentsToSampleBuffer moves the actual pixel's
     * metadata to the sample the capture graph created, preserving its
     * own fields. A last-frame fallback could attach a different frame's
     * timestamp, so this provider only accepts this image's dictionary. */
    CVImageBufferRef image=CMSampleBufferGetImageBuffer(sample);
    if (!image) return 0;
    CFTypeRef own=CVBufferCopyAttachment(image,CFSTR("MetadataDictionary"),NULL);
    if (!own) return 0;
    if (CFGetTypeID(own)!=CFDictionaryGetTypeID()) { CFRelease(own);return 0; }
    CFTypeRef existing=CMGetAttachment(sample,CFSTR("MetadataDictionary"),NULL);
    if (existing==own) { CFRelease(own);return 0; }
    CFMutableDictionaryRef merged=CFDictionaryCreateMutableCopy(NULL,0,
        existing && CFGetTypeID(existing)==CFDictionaryGetTypeID() ? existing:own);
    if (!merged) { CFRelease(own);return Unavailable; }
    if (existing && CFGetTypeID(existing)==CFDictionaryGetTypeID())
        CFDictionaryApplyFunction(own,add_missing,merged);
    CFRelease(own);
    CMSetAttachment(sample,CFSTR("MetadataDictionary"),merged,kCMAttachmentMode_ShouldPropagate);
    CFRelease(merged);
    return 0;
}

static const struct NezhaFigBaseClass stream_base={.version=1,.storage_size=sizeof(struct Stream),
    .invalidate=stream_invalidate,.finalize=stream_finalize,.copy_description=stream_description,
    .copy_property=stream_copy,.set_property=stream_set};
static const struct NezhaFigStreamClass stream_class={.version=2,.start=stream_start,.stop=stream_stop,
    .add_attachments=stream_attachments};
static const struct NezhaFigStreamVTable stream_table={.base=&stream_base,.stream=&stream_class};

static NezhaFigStatus device_control(NezhaFigObject o,NezhaFigArray streams,bool release)
{
    struct Device *d=device_of(o);
    if (!d || !streams || CFGetTypeID(streams)!=CFArrayGetTypeID() || CFArrayGetCount(streams)<1) return Invalid;
    const CFIndex req_count=CFArrayGetCount(streams);
    const CFIndex own_count=d->streams ? CFArrayGetCount(d->streams) : 0;
    NezhaFigStatus final_res=0;
    for (CFIndex ri=0;ri<req_count;++ri) {
        NezhaFigObject st=(NezhaFigObject)CFArrayGetValueAtIndex(streams,ri);
        bool owned=false;
        for (CFIndex oi=0;oi<own_count;++oi) {
            if (CFArrayGetValueAtIndex(d->streams,oi)==st) { owned=true; break; }
        }
        if (!owned) return Invalid;
        struct Stream *s=stream_of(st);
        __block NezhaFigStatus result=0;
        serial(s,^{
            if (s->invalid) {result=Unavailable;return;}
            result=(release || s->sensor_id!=0u) ? 0:begin(s,false);
            report_lifecycle(release ? "relinquish":"request",s,result);
        });
        if (result && !final_res) final_res=result;
    }
    return final_res;
}
static NezhaFigStatus request(NezhaFigObject o,NezhaFigArray streams,NezhaFigDictionary options)
{ (void)options;return device_control(o,streams,false); }
static NezhaFigStatus relinquish(NezhaFigObject o,NezhaFigArray streams,NezhaFigDictionary options)
{ (void)options;return device_control(o,streams,true); }
static NezhaFigStatus device_invalidate(NezhaFigObject o)
{
    struct Device *d=device_of(o);
    if (d && d->stream) {
        struct Stream *s=stream_of(d->stream);
        serial(s,^{ report_lifecycle("device-invalidate",s,0); });
    }
    /* HakiOS f128f1d keeps the independent stream alive when discovery
     * invalidates its temporary device. Actual062 closed before frame1
     * here; stream Stop/invalidate/finalize still owns hardware release. */
    return 0;
}
static void device_finalize(NezhaFigObject o)
{
    struct Device *d=device_of(o);if (!d) return;
    /* The capture graph may retain StreamArray after releasing this
     * device. Its last stream reference, rather than this device, ends
     * and unbinds the native reader, as the original provider does. */
    if (d->streams) CFRelease(d->streams);
    if (d->supported) CFRelease(d->supported);
}
static NezhaFigString device_description(NezhaFigObject o)
{ (void)o;return CFRetain(CFSTR("<NezhaCaptureDevice main camera>")); }
static NezhaFigStatus device_copy(NezhaFigObject o,NezhaFigString key,NezhaFigAllocator allocator,void *out)
{
    (void)allocator;
    if (!out) return Invalid;
    *(CFTypeRef *)out=NULL;
    struct Device *d=device_of(o);if (!d) return Unavailable;
    if (key_is(key,"StreamArray")) *(CFTypeRef *)out=CFRetain(d->streams);
    else if (key_is(key,"Clock")) *(CFTypeRef *)out=CFRetain(CMClockGetHostTimeClock());
    else if (key_is(key,"SupportedPropertiesDictionary")) *(CFTypeRef *)out=CFRetain(d->supported);
    else if (key_is(key,"MemoryPoolID")) *(CFTypeRef *)out=number(d->memory_pool_id);
    else if (key_is(key,"SupportedSynchronizedStreamsGroups")) *(CFTypeRef *)out=CFArrayCreate(NULL,NULL,0,&kCFTypeArrayCallBacks);
    const NezhaFigStatus status=*(CFTypeRef *)out ? 0 : Unavailable;
    report_property(false,key,status,*(CFTypeRef *)out);
    return status;
}
static NezhaFigStatus device_set(NezhaFigObject o,NezhaFigString key,const void *value)
{
    struct Device *d=device_of(o);if (!d) return Unavailable;
    if (key_is(key,"ClientIsActive") && value && CFGetTypeID(value)==CFBooleanGetTypeID()) {
        struct Stream *s=stream_of(d->stream);
        const bool active=CFBooleanGetValue(value);
        if (s && s->queue)
            serial(s,^{ report_lifecycle(active ? "client-active":"client-inactive",s,0); });
        return active ? 0 : stream_stop(d->stream);
    }
    if (key_is(key,"MemoryPoolID")) {
        double n;
        if (!value || CFGetTypeID(value)!=CFNumberGetTypeID() ||
            !CFNumberGetValue(value,kCFNumberDoubleType,&n) || !isfinite(n)) return Invalid;
        d->memory_pool_id=n;
        return 0;
    }
    return Unsupported;
}
static const struct NezhaFigBaseClass device_base={.version=1,.storage_size=sizeof(struct Device),
    .invalidate=device_invalidate,.finalize=device_finalize,.copy_description=device_description,
    .copy_property=device_copy,.set_property=device_set};
static const struct NezhaFigDeviceClass device_class={.version=3,.request_streams=request,.relinquish_streams=relinquish};
static const struct NezhaFigDeviceVTable device_table={.base=&device_base,.device=&device_class};

NezhaFigStatus nezha_camera_fig_provider_create(NezhaFigAllocator allocator,
    const struct NezhaCameraFigBackend *backend,CFArrayRef formats,NezhaFigObject *out)
{
    if (!out) return Invalid;
    *out=NULL;
    if (!backend || !backend->begin || !backend->end || !formats ||
        CFGetTypeID(formats)!=CFArrayGetTypeID() || CFArrayGetCount(formats)!=1) return Invalid;
    static const char *const props[][3]={
        {"PortType","String","ReadOnly"},{"UniqueID","String","ReadOnly"},
        {"NonLocalizedName","String","ReadOnly"},{"Manufacturer","String","ReadOnly"},
        {"SupportedFormatsArray","Collection","ReadOnly"},{"Clock","Clock","ReadOnly"},
        {"FormatDescription","FormatDescription","ReadOnly"},
        {"FocalLength","Number","ReadOnly"},{"LensFNumber","Number","ReadOnly"},
        {"PixelSize","Number","ReadOnly"},{"MaxZoomFactor","Number","ReadOnly"},
        {"ZoomFactor","Number","ReadWrite"},
        {"SupportedColorSpaces","Collection","ReadOnly"},{"ColorSpace","Number","ReadWrite"},
        {"FormatIndex","Number","ReadWrite"},{"MinimumFrameRate","Number","ReadWrite"},
        {"MaximumFrameRate","Number","ReadWrite"},{"MaximumAllowedFrameRate","Number","ReadWrite"},
        {"VideoOutputConfigurations","Collection","ReadWrite"},{"VideoOutputsEnabled","Collection","ReadWrite"},
        {"VideoOutputHandlers","Collection","WriteOnly"},{"VideoOutputsColorInfo","Collection","ReadWrite"},
        {"HasAutoFocusPositionSensor","Boolean","ReadOnly"},
        {"DeferAdditionOfAttachments","Boolean","ReadWrite"},{"StillImageCaptureNow","Collection","WriteOnly"},
        {"AutoFocusNow","Collection","WriteOnly"},{"ContinuousAutoFocusNow","Collection","WriteOnly"},
        {"FocusNow","Collection","WriteOnly"},{"PeakTrackingFocusNow","Collection","WriteOnly"},
        {"LockAFNow","Boolean","WriteOnly"},{"ManualFocusNow","Collection","WriteOnly"},
        {"AFWindowParams","Collection","ReadWrite"},{"AutoFocusMode","Number","ReadWrite"},
        {"MultipleOutputSupportEnabled","Boolean","ReadWrite"},
        {"ExposureBias","Number","ReadWrite"},{"DeviceOrientation","Number","ReadWrite"},
        {"HasFlash","Boolean","ReadOnly"},{"FlashAvailable","Boolean","ReadOnly"},
        {"TorchAvailable","Boolean","ReadOnly"},{"MaxTorchLevel","Number","ReadOnly"},
        {"FlashMode","Number","ReadWrite"},{"TorchMode","Number","ReadWrite"},{"TorchLevel","Number","ReadWrite"},
        {"HighCurrentTorchEnabled","Boolean","ReadWrite"},
        {"LockAENow","Boolean","WriteOnly"},{"UnlockAENow","Boolean","WriteOnly"},
        {"LockAWBNow","Boolean","WriteOnly"},{"UnlockAWBNow","Boolean","WriteOnly"},
        {"MaxIntegrationTime","Number","ReadWrite"},{"AEMaxGain","Number","ReadWrite"},
        {"AEMinGain","Number","ReadWrite"},{"FaceDetectionEnabled","Boolean","ReadWrite"},
        {"VideoRecordingInProgress","Boolean","ReadWrite"},{"MemoryPoolID","Number","ReadWrite"},
        {"ChromaNoiseReductionEnabled","Boolean","ReadWrite"},
        {"TemporalNoiseReductionEnabled","Boolean","ReadWrite"},
        {"RegionOfInterestForCameraControls","Collection","ReadWrite"},
        {"AEMeteringMode","Number","ReadWrite"},{"MaxFrameCoalescingDuration","Number","ReadWrite"},
        {"LimitAERange","Boolean","ReadWrite"},
        {"TimeMachineSuspendNow","Boolean","WriteOnly"},{"TimeMachineResumeNow","Boolean","WriteOnly"},
        {"AEWindowParams","Collection","ReadWrite"},{"Apply3AWindowSettings","Number","WriteOnly"},
        {"HistogramParams","Collection","ReadWrite"},{"FaceDetectionConfiguration","Collection","ReadWrite"},
        {"AEStability","Number","ReadWrite"},
        {"AFEarlyOutParams","Collection","WriteOnly"},{"AFSearchPositions","Collection","WriteOnly"},
    };
    static const char *const device_props[][3]={{"StreamArray","Collection","ReadOnly"},
        {"Clock","Clock","ReadOnly"},{"ClientIsActive","Boolean","ReadWrite"},
        {"MemoryPoolID","Number","ReadWrite"},
        {"SupportedSynchronizedStreamsGroups","Collection","ReadOnly"}};
#if defined(__APPLE__) && TARGET_OS_IPHONE
    const uint32_t stream_count=2u;
#else
    const uint32_t stream_count=1u;
#endif
    static const char *const qnames[4]={
        "org.unixnu.nezha.camera.main","org.unixnu.nezha.camera.front",
        "org.unixnu.nezha.camera.ultra","org.unixnu.nezha.camera.tele"
    };
    NezhaFigObject created[4]={NULL,NULL,NULL,NULL};
    NezhaFigObject device=NULL;
    NezhaFigStatus status=0;
    for (uint32_t si=0;si<stream_count;++si) {
        status=nezha_fig_capture24_create_stream(allocator,&stream_table,&created[si]);
        if (status) {
            for (uint32_t j=0;j<si;++j) CFRelease(created[j]);
            return status;
        }
        struct Stream *s=stream_of(created[si]);
        s->sensor_id=si;
        s->active_rear_sensor=0u;
#if defined(__APPLE__) && TARGET_OS_IPHONE
        s->requested_zoom=(si==0u) ? 2.0 : 1.0;
#else
        s->requested_zoom=1.0;
#endif
        s->self_obj=created[si];
        s->backend=*backend;
#if defined(__APPLE__) && TARGET_OS_IPHONE
        if (si==0u) s->formats=CFRetain(formats);
        else if (si==1u) s->formats=nezha_camera_formats_for_size(4096u,3072u,78.0);
        else if (si==2u) s->formats=nezha_camera_formats_for_size(4096u,3072u,115.0);
        else s->formats=nezha_camera_formats_for_size(4080u,3072u,28.5);
        if (!s->formats) s->formats=CFRetain(formats);
#else
        s->formats=CFRetain(formats);
#endif
        s->min_fps=2.0;s->max_fps=30.0;s->max_allowed_fps=30.0;
        s->multiple_output_enabled=true;
        s->max_integration_time=66666.0;s->ae_max_gain=64.0;s->ae_min_gain=1.0;
        af_reset_window(&s->af);
        s->queue=dispatch_queue_create(qnames[si],DISPATCH_QUEUE_SERIAL);
        s->configurations=dictionary();s->handlers=dictionary();s->enabled=dictionary();s->colors=dictionary();
        s->supported=supported(props,sizeof(props)/sizeof(props[0]));
        if (!s->queue || !s->configurations || !s->handlers || !s->enabled || !s->colors || !s->supported) {
            for (uint32_t j=0;j<=si;++j) CFRelease(created[j]);
            return Unavailable;
        }
        dispatch_queue_set_specific(s->queue,&queue_key,s,NULL);
        nezha_camera_preview_init(&s->preview);
    }
    status=nezha_fig_capture24_create_device(allocator,&device_table,&device);
    if (status) {
        for (uint32_t j=0;j<stream_count;++j) CFRelease(created[j]);
        return status;
    }
    struct Device *d=device_of(device);
    d->streams=CFArrayCreate(NULL,(const void **)created,(CFIndex)stream_count,&kCFTypeArrayCallBacks);
    d->stream=d->streams ? created[0] : NULL;
    d->supported=supported(device_props,sizeof(device_props)/sizeof(device_props[0]));
    for (uint32_t j=0;j<stream_count;++j) CFRelease(created[j]);
    if (!d->streams || !d->supported) { CFRelease(device);return Unavailable; }
    if (backend->bind_stream) {
        status=backend->bind_stream(backend->context,d->stream);
        if (status) { CFRelease(device);return status; }
        stream_of(d->stream)->bound=true;
    }
    *out=device;return 0;
}

static bool frame_controls(CFDictionaryRef metadata, uint64_t completed_time,
    struct hakios_camera_frame *actual)
{
    const char *names[]={"FrameSequence","ExposureLines","LineNanoseconds","AnalogGainQ8",
        "GainUnity","GainMaximum","FrameLengthLines","MinimumFrameLengthLines",
        "MaximumFrameLengthLines","ExposureMargin"};
    uint32_t values[10]={0};bool complete=true;
    for (unsigned i=0;i<10;++i) {
        CFStringRef key=string(names[i]);
        CFTypeRef value=key ? CFDictionaryGetValue(metadata,key):NULL;
        double n=0;
        complete &= value && CFGetTypeID(value)==CFNumberGetTypeID() &&
            CFNumberGetValue(value,kCFNumberDoubleType,&n) && isfinite(n) &&
            n>=1 && n<=UINT32_MAX && n==(double)(uint32_t)n;
        if (complete) values[i]=(uint32_t)n;
        if (key) CFRelease(key);
    }
    if (!complete) return false;
    *actual=(struct hakios_camera_frame){.sequence=values[0],.time=completed_time,
        .exposure_lines=values[1],.line_ns=values[2],.gain=values[3],.gain_unity=values[4],
        .gain_max=values[5],.frame_lines=values[6],.frame_lines_min=values[7],
        .frame_lines_max=values[8],.margin=values[9]};
    return true;
}

static CFDictionaryRef rendered_metadata(const struct Stream *s, CFDictionaryRef original,
    const struct NezhaCameraPreviewFrame *frame, const struct hakios_camera_frame *actual, bool complete,
    const struct isp_stats *statistics)
{
    /* HakiOS frame_metadata converts the actual frame's line time and
     * Q8 gains to Apple's seconds, Q8 gains and frames/second. These key
     * values were read from original24A446 CMCaptureCore CFStrings.
     * The native065 header only carries these fields after real eleven-
     * byte readback, the two-frame delay and sensor digital unity. Do not
     * replace transition frames with requested exposure or stable flags. */
    /* These describe the completed RAW and our actual software crop, even
     * while sensor exposure is in transition. The original 24A446 source
     * and transfer node read RawSensorWidth/Height and per-output zoom when
     * constructing TotalSensorCropRect/PrimaryCaptureRect. Their units are
     * this binned sensor mode, not the scaled graph buffer's dimensions. */
    CFMutableDictionaryRef result=CFDictionaryCreateMutableCopy(NULL,0,original);
    if (!result) return NULL;
    const CFStringRef geometry_keys[]={CFSTR("RawSensorWidth"),CFSTR("RawSensorHeight"),
        CFSTR("ZoomFactor"),CFSTR("SecondaryScalerZoomFactor")};
    const double geometry_values[]={frame->width,frame->height,
        s->preview.processing.zoom,s->preview.processing.zoom};
    for (unsigned i=0;i<sizeof(geometry_keys)/sizeof(geometry_keys[0]);++i) {
        CFNumberRef value=number(geometry_values[i]);
        if (!value) { CFRelease(result);return NULL; }
        CFDictionarySetValue(result,geometry_keys[i],value);CFRelease(value);
    }
    CFNumberRef generation=number(s->generation);
    if (!generation) { CFRelease(result);return NULL; }
    CFDictionarySetValue(result,CFSTR("NezhaCameraGraphGeneration"),generation);
    CFRelease(generation);
    if (s->af.initialized && s->af.maximum>s->af.minimum) {
        const double lp=(double)(s->af.at>s->af.minimum ? s->af.at-s->af.minimum : 0u)/
            (double)(s->af.maximum-s->af.minimum);
        CFNumberRef af_st=number(0);
        CFNumberRef af_lp=number(lp>1.0 ? 1.0 : lp);
        if (!af_st || !af_lp) {
            if (af_st) CFRelease(af_st);
            if (af_lp) CFRelease(af_lp);
            CFRelease(result);return NULL;
        }
        CFDictionarySetValue(result,CFSTR("AFStatus"),af_st); CFRelease(af_st);
        CFDictionarySetValue(result,CFSTR("LensPosition"),af_lp); CFRelease(af_lp);
        CFDictionarySetValue(result,CFSTR("AFLocked"),s->af.locked ? kCFBooleanTrue : kCFBooleanFalse);
    }
    static unsigned geometry_reports[2];
    const unsigned report=__atomic_fetch_add(&geometry_reports[complete?1:0],1u,__ATOMIC_RELAXED);
    if (report<2 || (report && report%300==0))
        fprintf(stderr,"nezha-camera: rendered metadata RAW=%ux%u applied_zoom=%.9g sensor_fields_present=%u "
            "sample=%u mean=%.9g/%.9g/%.9g bright=%.9g cells=%u "
            "seq=%llu exposure=%u line_ns=%u gain=%u/%u frame=%u "
            "digital=%.9g wb=%.9g/%.9g/%.9g pending=%u asked=%u/%u/%u\n",
            frame->width,frame->height,(double)s->preview.processing.zoom,(unsigned)complete,
            report,statistics->mean[0],statistics->mean[1],statistics->mean[2],
            statistics->bright,statistics->cells,(unsigned long long)s->preview.completed_sequence,actual->exposure_lines,
            actual->line_ns,actual->gain,actual->gain_unity,actual->frame_lines,
            (double)s->preview.processing.digital,(double)s->preview.processing.wb[0],
            (double)s->preview.processing.wb[1],(double)s->preview.processing.wb[2],
            (unsigned)s->preview.processing.asked,s->preview.processing.asked_lines,
            s->preview.processing.asked_gain,s->preview.processing.asked_frame_lines);
    if (!complete || actual->margin!=10 || actual->gain_unity!=256 ||
        actual->gain<256 || actual->gain>actual->gain_max || actual->gain_max>65280 ||
        actual->frame_lines_min<=10 || actual->frame_lines<actual->frame_lines_min ||
        actual->frame_lines_max<actual->frame_lines || actual->frame_lines_max>0xffffff ||
        actual->exposure_lines>actual->frame_lines-actual->margin) return result;
    const CFStringRef keys[]={CFSTR("ExposureTime"),CFSTR("AGC"),CFSTR("sensorDGain"),
        CFSTR("ispDGain"),CFSTR("CurrentFrameRate")};
    const double values[]={actual->exposure_lines*(double)actual->line_ns/1e9,
        actual->gain*(256.0/actual->gain_unity),256,
        floor(s->preview.processing.digital*256.0+0.5),
        1e9/(actual->frame_lines*(double)actual->line_ns)};
    for (unsigned i=0;i<sizeof(keys)/sizeof(keys[0]);++i) {
        CFNumberRef value=number(values[i]);
        if (!value) { CFRelease(result);return NULL; }
        CFDictionarySetValue(result,keys[i],value);CFRelease(value);
    }
    return result;
}

static NezhaFigStatus deliver_stream(struct Stream *s,
    const struct NezhaCameraPreviewFrame *frame,const uint8_t *raw,size_t bytes,
    uint64_t completed_time,CFDictionaryRef metadata)
{
    if (!s || !frame || (frame->width!=4096 && frame->width!=4080) || frame->height!=3072 ||
        frame->stride<(frame->width/4u*5u) || frame->bayer>3u || frame->black!=64 || frame->white!=1023 ||
        bytes!=(size_t)frame->stride*(size_t)frame->height ||
        !raw || !completed_time || !metadata || CFGetTypeID(metadata)!=CFDictionaryGetTypeID()) return Invalid;
    __block NezhaFigStatus result=Unavailable;
    serial(s,^{
        if (!s->running || s->invalid) return;
        const unsigned generation=s->generation;
        s->preview.graph_generation=generation;
        CFTypeRef frame_sequence=CFDictionaryGetValue(metadata,CFSTR("FrameSequence"));
        double sequence=0;
        s->preview.completed_sequence=frame_sequence && CFGetTypeID(frame_sequence)==CFNumberGetTypeID() &&
            CFNumberGetValue(frame_sequence,kCFNumberDoubleType,&sequence) && isfinite(sequence) &&
            sequence>=1 && sequence<=UINT32_MAX ? (uint32_t)sequence:0;
        bool attempted=false;
        bool enabled=false;
        for (unsigned i=0;i<3;++i)
            enabled |= s->output[i].running && (i!=2 || s->stills);
        struct isp_stats statistics;
        if (!enabled || !nezha_camera_preview_measure(&s->preview,frame,raw,bytes,&statistics)) return;
        struct hakios_camera_frame actual={0};
        const bool complete=frame_controls(metadata,completed_time,&actual);
        if (s->backend.exposure && complete) {
            struct hakios_camera_command command;
            const struct isp previous=s->preview.processing;
            if (nezha_camera_preview_auto_exposure(&s->preview,&actual,&statistics,&command) &&
                s->backend.exposure(s->backend.context,&command)) {
                /* Retain AWB from this frame, restore only AE when
                 * the native queue rejects the request. */
                s->preview.processing.digital=previous.digital;
                s->preview.processing.asked=previous.asked;
                s->preview.processing.asked_lines=previous.asked_lines;
                s->preview.processing.asked_gain=previous.asked_gain;
                s->preview.processing.asked_frame_lines=previous.asked_frame_lines;
            }
        }
        if (s->backend.focus) af_step_frame(s,frame,raw,complete ? &actual : NULL,metadata);
        CFDictionaryRef attached=rendered_metadata(s,metadata,frame,&actual,complete,&statistics);
        if (!attached) { result=Unavailable;return; }
        for (unsigned i=0;i<3 && s->running && s->generation==generation;++i) {
            if (!s->output[i].running || (i==2 && !s->stills)) continue;
            if (i==2) s->stills=0;
            NezhaFigStatus status=nezha_camera_graph_output_deliver(&s->output[i],&s->preview,frame,raw,bytes,completed_time,attached);
            /* HakiOS reports the first completed output and output_rate
             * after successful callbacks. These counters use the actual
             * completed frame clock, no new timer, IRQ trace or frame
             * reads. A reentrant Stop/Start cannot enter the next epoch. */
            if (!status && s->running && s->generation==generation) {
                s->last_time[i]=completed_time;
                if (!s->delivered[i]++) s->first_time[i]=completed_time;
                if (s->delivered[i]==1 || s->delivered[i]==32 || s->delivered[i]==64 ||
                    s->delivered[i]==128 || s->delivered[i]%300==0) report_output(s,i);
            }
            if (!attempted || (status && !result)) result=status;
            attempted=true;
            if (status && i==2 && s->running && s->generation==generation) s->stills=1;
        }
        CFRelease(attached);
    });return result;
}

NezhaFigStatus nezha_camera_fig_provider_deliver(NezhaFigObject o,
    const struct NezhaCameraPreviewFrame *frame,const uint8_t *raw,size_t bytes,
    uint64_t ticks,CFDictionaryRef metadata)
{
    struct Device *d=device_of(o);
    return d && d->stream ? deliver_stream(stream_of(d->stream),frame,raw,bytes,ticks,metadata) : Invalid;
}

NezhaFigStatus nezha_camera_fig_stream_enqueue(NezhaFigObject stream,
    const struct NezhaCameraPreviewFrame *frame,const uint8_t *raw,size_t bytes,
    uint64_t ticks,CFDictionaryRef metadata,void (*release)(void *),void *context)
{
    struct Stream *s=stream_of(stream);
    if (!s || !frame || !raw || !bytes || !ticks || !metadata || !release ||
        CFGetTypeID(metadata)!=CFDictionaryGetTypeID()) return Invalid;
    const unsigned generation=__atomic_load_n(&s->generation,__ATOMIC_ACQUIRE);
    const struct NezhaCameraPreviewFrame geometry=*frame;
    CFRetain(stream);CFRetain(metadata);
    dispatch_async(s->queue,^{
        if (s->generation==generation)
            (void)deliver_stream(s,&geometry,raw,bytes,ticks,metadata);
        CFRelease(metadata);CFRelease(stream);
        release(context);
    });
    return 0;
}
