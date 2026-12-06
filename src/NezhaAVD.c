/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* NezhaAVD (AVD.videodecoder_ps): iOS 27 VideoToolbox hardware video decoder plugin
 * backed by SM8850 Qualcomm Iris VPU 4.0 (/dev/nezha_iris0).
 * Supports H.264 ('avc1'), HEVC ('hvc1'), VP9 ('vp09'), and AV1 ('av01') with
 * automatic fallback to Apple's software decoder for unsupported/secondary sessions. */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <stdarg.h>
#include <stdio.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <os/log.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "NezhaAnnexB.h"
#include "NezhaIrisVpu4Ioctl.h"
#include "VTDecoderSPI.h"

#ifndef kCMVideoCodecType_AV1
#define kCMVideoCodecType_AV1 ((FourCharCode)0x61763031u)
#endif

typedef struct {
    CMBaseClassID (*VTVideoDecoderGetClassID)(void);
    OSStatus (*CMDerivedObjectCreate)(CFAllocatorRef, const void *, CMBaseClassID, CMBaseObjectRef *);
    void *(*CMBaseObjectGetDerivedStorage)(CMBaseObjectRef);
    const void *(*CMBaseObjectGetVTable)(CMBaseObjectRef);
    CMBaseObjectRef (*VTVideoDecoderGetCMBaseObject)(VTVideoDecoderRef);
    OSStatus (*VTRegisterVideoDecoderWithInfo)(FourCharCode, CFDictionaryRef, VTDecoderCreateInstance);
    OSStatus (*VTSelectAndCreateVideoDecoderInstance)(FourCharCode, CFAllocatorRef, CFDictionaryRef, VTVideoDecoderRef *);
    OSStatus (*VTDecoderSessionSetPixelBufferAttributes)(VTVideoDecoderSession, CFDictionaryRef);
    CVPixelBufferPoolRef (*VTDecoderSessionGetPixelBufferPool)(VTVideoDecoderSession);
    OSStatus (*VTDecoderSessionCreatePixelBuffer)(VTVideoDecoderSession, VTVideoDecoderFrame, CVPixelBufferRef *);
    OSStatus (*VTDecoderSessionEmitDecodedFrame)(VTVideoDecoderSession, VTVideoDecoderFrame, OSStatus, VTDecodeInfoFlags, CVImageBufferRef);
    CFStringRef kIsHardwareAccelerated;
    CFStringRef kRating;
    bool loaded;
} NezhaVtSpi;

static NezhaVtSpi gSpi;

static bool loadVtSpi(void)
{
    if (gSpi.loaded) return true;
    gSpi.VTVideoDecoderGetClassID = (CMBaseClassID (*)(void))dlsym(RTLD_DEFAULT, "VTVideoDecoderGetClassID");
    gSpi.CMDerivedObjectCreate = (OSStatus (*)(CFAllocatorRef, const void *, CMBaseClassID, CMBaseObjectRef *))dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
    gSpi.CMBaseObjectGetDerivedStorage = (void *(*)(CMBaseObjectRef))dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
    gSpi.CMBaseObjectGetVTable = (const void *(*)(CMBaseObjectRef))dlsym(RTLD_DEFAULT, "CMBaseObjectGetVTable");
    gSpi.VTVideoDecoderGetCMBaseObject = (CMBaseObjectRef (*)(VTVideoDecoderRef))dlsym(RTLD_DEFAULT, "VTVideoDecoderGetCMBaseObject");
    gSpi.VTRegisterVideoDecoderWithInfo = (OSStatus (*)(FourCharCode, CFDictionaryRef, VTDecoderCreateInstance))dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo");
    gSpi.VTSelectAndCreateVideoDecoderInstance = (OSStatus (*)(FourCharCode, CFAllocatorRef, CFDictionaryRef, VTVideoDecoderRef *))dlsym(RTLD_DEFAULT, "VTSelectAndCreateVideoDecoderInstance");
    gSpi.VTDecoderSessionSetPixelBufferAttributes = (OSStatus (*)(VTVideoDecoderSession, CFDictionaryRef))dlsym(RTLD_DEFAULT, "VTDecoderSessionSetPixelBufferAttributes");
    gSpi.VTDecoderSessionGetPixelBufferPool = (CVPixelBufferPoolRef (*)(VTVideoDecoderSession))dlsym(RTLD_DEFAULT, "VTDecoderSessionGetPixelBufferPool");
    gSpi.VTDecoderSessionCreatePixelBuffer = (OSStatus (*)(VTVideoDecoderSession, VTVideoDecoderFrame, CVPixelBufferRef *))dlsym(RTLD_DEFAULT, "VTDecoderSessionCreatePixelBuffer");
    gSpi.VTDecoderSessionEmitDecodedFrame = (OSStatus (*)(VTVideoDecoderSession, VTVideoDecoderFrame, OSStatus, VTDecodeInfoFlags, CVImageBufferRef))dlsym(RTLD_DEFAULT, "VTDecoderSessionEmitDecodedFrame");
    const CFStringRef *pHw = (const CFStringRef *)dlsym(RTLD_DEFAULT, "kVTVideoDecoder_IsHardwareAccelerated");
    const CFStringRef *pRt = (const CFStringRef *)dlsym(RTLD_DEFAULT, "kVTVideoDecoderInfo_Rating");
    gSpi.kIsHardwareAccelerated = pHw ? *pHw : CFSTR("IsHardwareAccelerated");
    gSpi.kRating = pRt ? *pRt : CFSTR("Rating");
    gSpi.loaded = gSpi.VTVideoDecoderGetClassID && gSpi.CMDerivedObjectCreate &&
                  gSpi.CMBaseObjectGetDerivedStorage && gSpi.CMBaseObjectGetVTable &&
                  gSpi.VTVideoDecoderGetCMBaseObject && gSpi.VTRegisterVideoDecoderWithInfo &&
                  gSpi.VTSelectAndCreateVideoDecoderInstance && gSpi.VTDecoderSessionSetPixelBufferAttributes &&
                  gSpi.VTDecoderSessionCreatePixelBuffer && gSpi.VTDecoderSessionEmitDecodedFrame;
    return gSpi.loaded;
}

#define MAX_PENDING_FRAMES 32u
#define ANNEXB_BUF_BYTES   (2u * 1024u * 1024u)
#define PARAMSET_BUF_BYTES 8192u

static os_log_t gLog;
static _Thread_local bool tSoftwareLookup;

typedef struct {
    uint64_t pts_id;
    VTVideoDecoderFrame frame;
    bool in_use;
} PendingFrame;

typedef struct {
    pthread_mutex_t lock;
    FourCharCode codec;
    uint32_t iris_codec;
    VTVideoDecoderSession session;
    VTVideoDecoderRef software;  /* Non-NULL when forwarded to Apple software decoder */

    int fd;
    uint32_t iris_handle;
    uint32_t width;
    uint32_t height;
    uint8_t length_size;
    uint8_t param_sets[PARAMSET_BUF_BYTES];
    size_t param_len;
    bool sent_param_sets;

    uint8_t *annexb_buf;
    uint64_t next_pts_id;
    PendingFrame pending[MAX_PENDING_FRAMES];

    bool full_range;
    CFTypeRef color_matrix;
    CFTypeRef color_primaries;
    CFTypeRef color_transfer;
    CFTypeRef chroma_top;
    CFTypeRef chroma_bottom;

    uint64_t frames_in;
    uint64_t frames_out;
    uint64_t errors;
} NezhaDecoder;

#define NEZHA_IRIS_OUT_FLAG_MORE_READY 0x80000000u

static void avdKernelDiag(const NezhaDecoder *d, uint32_t code, const char *fmt, ...)
{
    if (!d || d->fd < 0) return;
    struct nezha_iris_diag_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.handle = d->iris_handle;
    msg.code = code;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg.text, sizeof(msg.text), fmt, ap);
    va_end(ap);
    (void)ioctl(d->fd, NEZHA_IRIS_IOCTL_LOG_DIAG, &msg);
}

static NezhaDecoder *storage(CMBaseObjectRef obj)
{
    return (NezhaDecoder *)gSpi.CMBaseObjectGetDerivedStorage(obj);
}

static const VTPluginDecoderVTable *softwareVTable(const NezhaDecoder *d)
{
    return (const VTPluginDecoderVTable *)gSpi.CMBaseObjectGetVTable(gSpi.VTVideoDecoderGetCMBaseObject(d->software));
}

static const char *codecName(FourCharCode c)
{
    switch (c) {
    case kCMVideoCodecType_H264: return "H.264";
    case kCMVideoCodecType_HEVC: return "HEVC";
    case kCMVideoCodecType_VP9:  return "VP9";
    case kCMVideoCodecType_AV1:  return "AV1";
    default: return "UNKNOWN";
    }
}

static uint32_t fourccToIrisCodec(FourCharCode c)
{
    switch (c) {
    case kCMVideoCodecType_H264: return NEZHA_IRIS_CODEC_AVC;
    case kCMVideoCodecType_HEVC: return NEZHA_IRIS_CODEC_HEVC;
    case kCMVideoCodecType_VP9:  return NEZHA_IRIS_CODEC_VP9;
    case kCMVideoCodecType_AV1:  return NEZHA_IRIS_CODEC_AV1;
    default: return 0u;
    }
}

static uint64_t pendingAdd(NezhaDecoder *d, VTVideoDecoderFrame frame)
{
    uint64_t id = ++d->next_pts_id;
    if (id == 0) id = ++d->next_pts_id;
    for (unsigned i = 0; i < MAX_PENDING_FRAMES; ++i) {
        if (!d->pending[i].in_use) {
            d->pending[i].pts_id = id;
            d->pending[i].frame = frame;
            d->pending[i].in_use = true;
            return id;
        }
    }
    /* Slot full: evict oldest so we never drop tracking silently */
    unsigned oldest = 0;
    for (unsigned i = 1; i < MAX_PENDING_FRAMES; ++i) {
        if (d->pending[i].pts_id < d->pending[oldest].pts_id) oldest = i;
    }
    gSpi.VTDecoderSessionEmitDecodedFrame(d->session, d->pending[oldest].frame, noErr,
                                     kVTDecodeInfo_FrameDropped, NULL);
    d->pending[oldest].pts_id = id;
    d->pending[oldest].frame = frame;
    d->pending[oldest].in_use = true;
    return id;
}

static VTVideoDecoderFrame pendingTake(NezhaDecoder *d, uint64_t pts_id)
{
    for (unsigned i = 0; i < MAX_PENDING_FRAMES; ++i) {
        if (d->pending[i].in_use && d->pending[i].pts_id == pts_id) {
            VTVideoDecoderFrame f = d->pending[i].frame;
            d->pending[i].in_use = false;
            return f;
        }
    }
    /* Fallback to oldest pending frame if firmware modified PTS */
    int oldest = -1;
    for (unsigned i = 0; i < MAX_PENDING_FRAMES; ++i) {
        if (d->pending[i].in_use && (oldest < 0 || d->pending[i].pts_id < d->pending[oldest].pts_id)) {
            oldest = (int)i;
        }
    }
    if (oldest >= 0) {
        VTVideoDecoderFrame f = d->pending[oldest].frame;
        d->pending[oldest].in_use = false;
        return f;
    }
    return NULL;
}

static void pendingDropAll(NezhaDecoder *d)
{
    for (unsigned i = 0; i < MAX_PENDING_FRAMES; ++i) {
        if (d->pending[i].in_use) {
            gSpi.VTDecoderSessionEmitDecodedFrame(d->session, d->pending[i].frame, noErr,
                                             kVTDecodeInfo_FrameDropped, NULL);
            d->pending[i].in_use = false;
        }
    }
}

static OSStatus startSoftwareFallback(NezhaDecoder *d, VTVideoDecoderSession session,
                                      CMVideoFormatDescriptionRef format, const char *why)
{
    const void *keys[] = { kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder };
    const void *vals[] = { kCFBooleanFalse };
    CFDictionaryRef spec = CFDictionaryCreate(NULL, keys, vals, 1,
                                              &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    VTVideoDecoderRef sw = NULL;
    tSoftwareLookup = true;
    OSStatus st = gSpi.VTSelectAndCreateVideoDecoderInstance(d->codec, kCFAllocatorDefault, spec, &sw);
    tSoftwareLookup = false;
    CFRelease(spec);

    const VTPluginDecoderVTable *vt = sw ? (const VTPluginDecoderVTable *)gSpi.CMBaseObjectGetVTable(gSpi.VTVideoDecoderGetCMBaseObject(sw)) : NULL;
    if (!st && (!vt || !vt->decoderClass || !vt->decoderClass->startSession)) {
        st = kVTCouldNotFindVideoDecoderErr;
    }
    if (!st) {
        st = vt->decoderClass->startSession(sw, session, format);
    }
    if (st) {
        if (sw) CFRelease(sw);
        os_log_error(gLog, "NezhaAVD: fallback failed (%{public}s) for %{public}s: %d",
                     why, codecName(d->codec), (int)st);
        return st;
    }
    d->software = sw;
    os_log(gLog, "NezhaAVD: %{public}s session falling back to software (%{public}s)", codecName(d->codec), why);
    return noErr;
}

static bool extractExtradata(NezhaDecoder *d, CMVideoFormatDescriptionRef format)
{
    CFDictionaryRef atoms = (CFDictionaryRef)CMFormatDescriptionGetExtension(
        format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) {
        return d->codec == kCMVideoCodecType_VP9 || d->codec == kCMVideoCodecType_AV1;
    }
    if (d->codec == kCMVideoCodecType_H264) {
        CFDataRef avcc = (CFDataRef)CFDictionaryGetValue(atoms, CFSTR("avcC"));
        if (!avcc || CFGetTypeID(avcc) != CFDataGetTypeID()) return false;
        return nezha_parse_avcc(CFDataGetBytePtr(avcc), (size_t)CFDataGetLength(avcc),
                                d->param_sets, sizeof(d->param_sets), &d->param_len, &d->length_size);
    }
    if (d->codec == kCMVideoCodecType_HEVC) {
        CFDataRef hvcc = (CFDataRef)CFDictionaryGetValue(atoms, CFSTR("hvcC"));
        if (!hvcc || CFGetTypeID(hvcc) != CFDataGetTypeID()) return false;
        return nezha_parse_hvcc(CFDataGetBytePtr(hvcc), (size_t)CFDataGetLength(hvcc),
                                d->param_sets, sizeof(d->param_sets), &d->param_len, &d->length_size);
    }
    return true;
}

static void captureColorAttachments(NezhaDecoder *d, CMVideoFormatDescriptionRef format)
{
    CFTypeRef fullRange = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_FullRangeVideo);
    d->full_range = (fullRange == kCFBooleanTrue);

    CFTypeRef m = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_YCbCrMatrix);
    d->color_matrix = m ? CFRetain(m)
                        : CFRetain(d->height >= 720u ? kCVImageBufferYCbCrMatrix_ITU_R_709_2
                                                     : kCVImageBufferYCbCrMatrix_ITU_R_601_4);
    CFTypeRef p = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_ColorPrimaries);
    d->color_primaries = p ? CFRetain(p) : NULL;
    CFTypeRef t = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_TransferFunction);
    d->color_transfer = t ? CFRetain(t) : NULL;
    CFTypeRef ct = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_ChromaLocationTopField);
    d->chroma_top = ct ? CFRetain(ct) : NULL;
    CFTypeRef cb = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_ChromaLocationBottomField);
    d->chroma_bottom = cb ? CFRetain(cb) : NULL;
}

static void applyColorAttachments(const NezhaDecoder *d, CVPixelBufferRef pixbuf)
{
    if (!pixbuf) return;
    if (d->color_matrix)
        CVBufferSetAttachment(pixbuf, kCVImageBufferYCbCrMatrixKey, d->color_matrix, kCVAttachmentMode_ShouldPropagate);
    if (d->color_primaries)
        CVBufferSetAttachment(pixbuf, kCVImageBufferColorPrimariesKey, d->color_primaries, kCVAttachmentMode_ShouldPropagate);
    if (d->color_transfer)
        CVBufferSetAttachment(pixbuf, kCVImageBufferTransferFunctionKey, d->color_transfer, kCVAttachmentMode_ShouldPropagate);
    if (d->chroma_top)
        CVBufferSetAttachment(pixbuf, kCVImageBufferChromaLocationTopFieldKey, d->chroma_top, kCVAttachmentMode_ShouldPropagate);
    if (d->chroma_bottom)
        CVBufferSetAttachment(pixbuf, kCVImageBufferChromaLocationBottomFieldKey, d->chroma_bottom, kCVAttachmentMode_ShouldPropagate);
}

static CFDictionaryRef createNv12AttrsDict(const NezhaDecoder *d, uint32_t w, uint32_t h, bool asArray)
{
    int32_t fmtPrimary = d->full_range ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                                       : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    int32_t fmtAlt = d->full_range ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
                                   : kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
    int32_t wi = (int32_t)w, hi = (int32_t)h, align = 256, planeAlign = 4096;
    int32_t extBottom = (int32_t)(((h + 31u) & ~31u) - h);
    CFNumberRef nFmt0 = CFNumberCreate(NULL, kCFNumberSInt32Type, &fmtPrimary);
    CFNumberRef nFmt1 = CFNumberCreate(NULL, kCFNumberSInt32Type, &fmtAlt);
    const void *fmts[2] = { nFmt0, nFmt1 };
    CFArrayRef fmtArr = asArray ? CFArrayCreate(NULL, fmts, 2, &kCFTypeArrayCallBacks) : NULL;
    CFNumberRef nW = CFNumberCreate(NULL, kCFNumberSInt32Type, &wi);
    CFNumberRef nH = CFNumberCreate(NULL, kCFNumberSInt32Type, &hi);
    CFNumberRef nAlign = CFNumberCreate(NULL, kCFNumberSInt32Type, &align);
    CFNumberRef nPlaneAlign = CFNumberCreate(NULL, kCFNumberSInt32Type, &planeAlign);
    CFNumberRef nExtB = CFNumberCreate(NULL, kCFNumberSInt32Type, &extBottom);
    CFDictionaryRef iosurf = CFDictionaryCreate(NULL, NULL, NULL, 0,
                                                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *keys[8];
    const void *vals[8];
    CFIndex n = 0;
    keys[n] = kCVPixelBufferPixelFormatTypeKey;      vals[n++] = asArray ? (const void *)fmtArr : (const void *)nFmt0;
    keys[n] = kCVPixelBufferWidthKey;                vals[n++] = nW;
    keys[n] = kCVPixelBufferHeightKey;               vals[n++] = nH;
    keys[n] = kCVPixelBufferBytesPerRowAlignmentKey; vals[n++] = nAlign;
    keys[n] = kCVPixelBufferPlaneAlignmentKey;       vals[n++] = nPlaneAlign;
    if (extBottom > 0) {
        keys[n] = kCVPixelBufferExtendedPixelsBottomKey; vals[n++] = nExtB;
    }
    keys[n] = kCVPixelBufferIOSurfacePropertiesKey;  vals[n++] = iosurf;
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, keys, vals, n,
                                               &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(iosurf); CFRelease(nExtB); CFRelease(nPlaneAlign); CFRelease(nAlign);
    CFRelease(nH); CFRelease(nW);
    if (fmtArr) CFRelease(fmtArr);
    CFRelease(nFmt1); CFRelease(nFmt0);
    return attrs;
}

static bool setPixelBufferAttrs(NezhaDecoder *d, uint32_t w, uint32_t h)
{
    CFDictionaryRef attrs = createNv12AttrsDict(d, w, h, true);
    OSStatus st = gSpi.VTDecoderSessionSetPixelBufferAttributes(d->session, attrs);
    CFRelease(attrs);
    if (st != noErr) {
        CFDictionaryRef attrs2 = createNv12AttrsDict(d, w, h, false);
        OSStatus st2 = gSpi.VTDecoderSessionSetPixelBufferAttributes(d->session, attrs2);
        CFRelease(attrs2);
        avdKernelDiag(d, 1u, "setPBA arr_st=%d num_st=%d %ux%u fr=%d", (int)st, (int)st2, w, h, d->full_range ? 1 : 0);
        return st2 == noErr;
    }
    CVPixelBufferPoolRef pool = gSpi.VTDecoderSessionGetPixelBufferPool ? gSpi.VTDecoderSessionGetPixelBufferPool(d->session) : NULL;
    avdKernelDiag(d, 1u, "setPBA ok %ux%u fr=%d pool=%d", w, h, d->full_range ? 1 : 0, pool ? 1 : 0);
    return true;
}

static OSStatus allocOutputPixelBuffer(NezhaDecoder *d, VTVideoDecoderFrame fallbackFrame, CVPixelBufferRef *outPixbuf, uint32_t *outSrc)
{
    *outPixbuf = NULL;
    if (outSrc) *outSrc = 0u;
    CVPixelBufferPoolRef pool = gSpi.VTDecoderSessionGetPixelBufferPool
                                    ? gSpi.VTDecoderSessionGetPixelBufferPool(d->session)
                                    : NULL;
    if (pool) {
        CVReturn cvr = CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, outPixbuf);
        if (cvr == kCVReturnSuccess && *outPixbuf) {
            IOSurfaceRef surf = CVPixelBufferGetIOSurface(*outPixbuf);
            if (surf && IOSurfaceGetID(surf) != 0u) {
                if (outSrc) *outSrc = 1u;
                return noErr;
            }
            CFRelease(*outPixbuf);
            *outPixbuf = NULL;
        }
    }
    if (fallbackFrame && gSpi.VTDecoderSessionCreatePixelBuffer) {
        OSStatus st = gSpi.VTDecoderSessionCreatePixelBuffer(d->session, fallbackFrame, outPixbuf);
        if (st == noErr && *outPixbuf) {
            IOSurfaceRef surf = CVPixelBufferGetIOSurface(*outPixbuf);
            if (surf && IOSurfaceGetID(surf) != 0u) {
                if (outSrc) *outSrc = 2u;
                return noErr;
            }
            CFRelease(*outPixbuf);
            *outPixbuf = NULL;
        }
    }
    /* Guaranteed IOSurface-backed NV12 fallback so cross-process videocodecd -> WebKit.GPU/backboardd never gets SID=0 */
    OSType fmt = d->full_range ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                               : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CFDictionaryRef attrs = createNv12AttrsDict(d, d->width, d->height, false);
    CVReturn cvr = CVPixelBufferCreate(kCFAllocatorDefault, d->width, d->height, fmt, attrs, outPixbuf);
    CFRelease(attrs);
    if (cvr == kCVReturnSuccess && *outPixbuf) {
        if (outSrc) *outSrc = 3u;
        return noErr;
    }
    avdKernelDiag(d, 2u, "allocPB FAIL pool=%d cvr=%d %ux%u", pool ? 1 : 0, (int)cvr, d->width, d->height);
    return kVTAllocationFailedErr;
}

static OSStatus startSession(VTVideoDecoderRef ref, VTVideoDecoderSession session,
                             CMVideoFormatDescriptionRef format)
{
    NezhaDecoder *d = storage(ref);
    d->session = session;
    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(format);
    if (dims.width <= 0 || dims.height <= 0 || dims.width > 4096 || dims.height > 2160) {
        return startSoftwareFallback(d, session, format, "unsupported dimensions");
    }
    if (!extractExtradata(d, format)) {
        return startSoftwareFallback(d, session, format, "extradata parse failed");
    }

    d->fd = open(NEZHA_IRIS_DEV_PATH, O_RDWR);
    if (d->fd < 0) {
        return startSoftwareFallback(d, session, format, "dev open failed");
    }

    struct nezha_iris_session_open open_req;
    memset(&open_req, 0, sizeof(open_req));
    open_req.codec = d->iris_codec;
    open_req.width = (uint32_t)dims.width;
    open_req.height = (uint32_t)dims.height;
    if (ioctl(d->fd, NEZHA_IRIS_IOCTL_SESSION_OPEN, &open_req) != 0 || open_req.status != 0 || !open_req.handle) {
        close(d->fd);
        d->fd = -1;
        return startSoftwareFallback(d, session, format, "iris busy or open failed");
    }

    d->iris_handle = open_req.handle;
    d->width = (uint32_t)dims.width;
    d->height = (uint32_t)dims.height;
    d->sent_param_sets = false;
    d->annexb_buf = (uint8_t *)malloc(ANNEXB_BUF_BYTES);
    if (!d->annexb_buf) {
        struct nezha_iris_session_ctl ctl = { d->iris_handle, 0, 0 };
        (void)ioctl(d->fd, NEZHA_IRIS_IOCTL_SESSION_CLOSE, &ctl);
        close(d->fd);
        d->fd = -1;
        d->iris_handle = 0;
        return startSoftwareFallback(d, session, format, "annexb OOM");
    }

    captureColorAttachments(d, format);
    if (!setPixelBufferAttrs(d, d->width, d->height)) {
        os_log_error(gLog, "NezhaAVD: setPixelBufferAttrs(%ux%u) failed", d->width, d->height);
    }
    os_log(gLog, "NezhaAVD: started HW %{public}s session %u (%ux%u) in %{public}s",
           codecName(d->codec), d->iris_handle, d->width, d->height, getprogname());
    return noErr;
}

static OSStatus decodeFrame(VTVideoDecoderRef ref, VTVideoDecoderFrame frame,
                            CMSampleBufferRef sample, VTDecodeFrameFlags flags,
                            VTDecodeInfoFlags *info)
{
    NezhaDecoder *d = storage(ref);
    if (d->software) {
        return softwareVTable(d)->decoderClass->decodeFrame(d->software, frame, sample, flags, info);
    }
    if (info) *info = 0;
    if (!sample) return kVTVideoDecoderBadDataErr;

    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    if (!block) return kVTVideoDecoderBadDataErr;
    size_t total_len = CMBlockBufferGetDataLength(block);
    if (!total_len || total_len > ANNEXB_BUF_BYTES - 65536u) {
        gSpi.VTDecoderSessionEmitDecodedFrame(d->session, frame, kVTVideoDecoderBadDataErr, 0, NULL);
        return noErr;
    }

    pthread_mutex_lock(&d->lock);

    /* Read contiguous sample bytes */
    char *raw_ptr = NULL;
    size_t len_at_off = 0;
    uint8_t *heap_copy = NULL;
    const uint8_t *src_bytes = NULL;
    if (CMBlockBufferGetDataPointer(block, 0, &len_at_off, NULL, &raw_ptr) == kCMBlockBufferNoErr &&
        len_at_off >= total_len) {
        src_bytes = (const uint8_t *)raw_ptr;
    } else {
        heap_copy = (uint8_t *)malloc(total_len);
        if (!heap_copy || CMBlockBufferCopyDataBytes(block, 0, total_len, heap_copy) != kCMBlockBufferNoErr) {
            free(heap_copy);
            pthread_mutex_unlock(&d->lock);
            gSpi.VTDecoderSessionEmitDecodedFrame(d->session, frame, kVTAllocationFailedErr, 0, NULL);
            return noErr;
        }
        src_bytes = heap_copy;
    }

    const uint8_t *submit_ptr = src_bytes;
    size_t submit_len = total_len;
    if (d->codec == kCMVideoCodecType_H264 || d->codec == kCMVideoCodecType_HEVC) {
        const uint8_t *ps = (!d->sent_param_sets && d->param_len) ? d->param_sets : NULL;
        size_t ps_len = ps ? d->param_len : 0u;
        if (!nezha_sample_to_annexb(src_bytes, total_len, d->length_size ? d->length_size : 4u,
                                    ps, ps_len, d->annexb_buf, ANNEXB_BUF_BYTES, &submit_len)) {
            avdKernelDiag(d, 6u, "annexb FAIL in=%llu len=%zu ls=%u", (unsigned long long)d->frames_in, total_len, d->length_size);
            free(heap_copy);
            pthread_mutex_unlock(&d->lock);
            gSpi.VTDecoderSessionEmitDecodedFrame(d->session, frame, kVTVideoDecoderBadDataErr, 0, NULL);
            return noErr;
        }
        d->sent_param_sets = true;
        submit_ptr = d->annexb_buf;
    }

    uint64_t pts_id = pendingAdd(d, frame);
    d->frames_in++;

    /* Allocate from VideoToolbox's pixel buffer pool (not bound to incoming frame, safe across B-frame reorder). */
    CVPixelBufferRef pixbuf = NULL;
    uint32_t pb_src = 0u;
    OSStatus pb_st = allocOutputPixelBuffer(d, frame, &pixbuf, &pb_src);
    if (pb_st != noErr || !pixbuf) {
        free(heap_copy);
        VTVideoDecoderFrame dropped = pendingTake(d, pts_id);
        pthread_mutex_unlock(&d->lock);
        if (dropped) gSpi.VTDecoderSessionEmitDecodedFrame(d->session, dropped, kVTAllocationFailedErr, 0, NULL);
        return noErr;
    }

    IOSurfaceRef surf0 = CVPixelBufferGetIOSurface(pixbuf);
    uint32_t sid0 = surf0 ? IOSurfaceGetID(surf0) : 0u;
    CVPixelBufferLockBaseAddress(pixbuf, 0);
    void *dst_y = CVPixelBufferGetBaseAddressOfPlane(pixbuf, 0);
    size_t stride_y = CVPixelBufferGetBytesPerRowOfPlane(pixbuf, 0);
    size_t height_y = CVPixelBufferGetHeightOfPlane(pixbuf, 0);
    void *dst_uv = CVPixelBufferGetBaseAddressOfPlane(pixbuf, 1);
    size_t stride_uv = CVPixelBufferGetBytesPerRowOfPlane(pixbuf, 1);
    size_t height_uv = CVPixelBufferGetHeightOfPlane(pixbuf, 1);

    struct nezha_iris_decode_req req;
    memset(&req, 0, sizeof(req));
    req.handle = d->iris_handle;
    req.pts = pts_id;
    req.src_addr = (uint64_t)(uintptr_t)submit_ptr;
    req.src_len = (uint32_t)submit_len;
    req.timeout_ms = 2000u;
    req.dst_y_addr = (uint64_t)(uintptr_t)dst_y;
    req.dst_y_stride = (uint32_t)stride_y;
    req.dst_y_size = (uint32_t)(stride_y * height_y);
    req.dst_uv_addr = (uint64_t)(uintptr_t)dst_uv;
    req.dst_uv_stride = (uint32_t)stride_uv;
    req.dst_uv_size = (uint32_t)(stride_uv * height_uv);

    int io_rc = ioctl(d->fd, NEZHA_IRIS_IOCTL_SESSION_DECODE, &req);
    CVPixelBufferUnlockBaseAddress(pixbuf, 0);
    free(heap_copy);

    if (io_rc == 0 && req.out_status == NEZHA_IRIS_STATUS_OK) {
        VTVideoDecoderFrame out_frame = pendingTake(d, req.out_pts);
        bool emitted_self = (out_frame == frame);
        bool more_ready = (req.out_flags & NEZHA_IRIS_OUT_FLAG_MORE_READY) != 0u;
        d->frames_out++;
        uint64_t f_in = d->frames_in, f_out = d->frames_out;
        applyColorAttachments(d, pixbuf);
        pthread_mutex_unlock(&d->lock);
        OSStatus emit_st = noErr;
        if (out_frame) {
            emit_st = gSpi.VTDecoderSessionEmitDecodedFrame(d->session, out_frame, noErr, 0, pixbuf);
        }
        if (f_out <= 8u || emit_st != noErr || sid0 == 0u) {
            avdKernelDiag(d, 3u, "emit #%llu/%llu src=%u sid=%#x fl=%#x self=%d st=%d str=%zu/%zu",
                          (unsigned long long)f_in, (unsigned long long)f_out,
                          pb_src, sid0, (unsigned)flags, emitted_self ? 1 : 0, (int)emit_st, stride_y, stride_uv);
        }
        CFRelease(pixbuf);

        /* Drain any additional ready frames produced by a B-frame reorder burst. */
        unsigned burst = 0;
        while (more_ready && burst < 16u) {
            burst++;
            pthread_mutex_lock(&d->lock);
            CVPixelBufferRef extra_pb = NULL;
            if (allocOutputPixelBuffer(d, NULL, &extra_pb, NULL) != noErr || !extra_pb) {
                pthread_mutex_unlock(&d->lock);
                break;
            }
            CVPixelBufferLockBaseAddress(extra_pb, 0);
            struct nezha_iris_decode_req dreq;
            memset(&dreq, 0, sizeof(dreq));
            dreq.handle = d->iris_handle;
            dreq.flags = NEZHA_IRIS_DECODE_FLAG_FLUSH_OUT;
            dreq.timeout_ms = 10u;
            dreq.dst_y_addr = (uint64_t)(uintptr_t)CVPixelBufferGetBaseAddressOfPlane(extra_pb, 0);
            dreq.dst_y_stride = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(extra_pb, 0);
            dreq.dst_y_size = (uint32_t)(dreq.dst_y_stride * CVPixelBufferGetHeightOfPlane(extra_pb, 0));
            dreq.dst_uv_addr = (uint64_t)(uintptr_t)CVPixelBufferGetBaseAddressOfPlane(extra_pb, 1);
            dreq.dst_uv_stride = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(extra_pb, 1);
            dreq.dst_uv_size = (uint32_t)(dreq.dst_uv_stride * CVPixelBufferGetHeightOfPlane(extra_pb, 1));
            int drc = ioctl(d->fd, NEZHA_IRIS_IOCTL_SESSION_DECODE, &dreq);
            CVPixelBufferUnlockBaseAddress(extra_pb, 0);
            if (drc == 0 && dreq.out_status == NEZHA_IRIS_STATUS_OK) {
                VTVideoDecoderFrame extra_frame = pendingTake(d, dreq.out_pts);
                if (extra_frame == frame) emitted_self = true;
                more_ready = (dreq.out_flags & NEZHA_IRIS_OUT_FLAG_MORE_READY) != 0u;
                d->frames_out++;
                applyColorAttachments(d, extra_pb);
                pthread_mutex_unlock(&d->lock);
                if (extra_frame) {
                    gSpi.VTDecoderSessionEmitDecodedFrame(d->session, extra_frame, noErr, 0, extra_pb);
                }
                CFRelease(extra_pb);
            } else {
                pthread_mutex_unlock(&d->lock);
                CFRelease(extra_pb);
                break;
            }
        }
        /* CRITICAL: Only report kVTDecodeInfo_Asynchronous if THIS incoming frame was NOT emitted synchronously! */
        if (!emitted_self && (flags & kVTDecodeFrame_EnableAsynchronousDecompression) && info) {
            *info |= kVTDecodeInfo_Asynchronous;
        }
        return noErr;
    }

    CFRelease(pixbuf);
    if (io_rc == 0 && req.out_status == NEZHA_IRIS_STATUS_NEED_MORE_INPUT) {
        uint64_t f_in = d->frames_in, f_out = d->frames_out;
        pthread_mutex_unlock(&d->lock);
        if (f_in <= 8u) {
            avdKernelDiag(d, 4u, "need_more #%llu/%llu fl=%#x", (unsigned long long)f_in, (unsigned long long)f_out, (unsigned)flags);
        }
        if ((flags & kVTDecodeFrame_EnableAsynchronousDecompression) && info) *info |= kVTDecodeInfo_Asynchronous;
        return noErr;
    }

    d->errors++;
    uint64_t f_in = d->frames_in, f_err = d->errors;
    VTVideoDecoderFrame err_frame = pendingTake(d, pts_id);
    pthread_mutex_unlock(&d->lock);
    avdKernelDiag(d, 5u, "decERR #%llu io=%d st=%u hfi=%d errs=%llu",
                  (unsigned long long)f_in, io_rc, req.out_status, req.hfi_error, (unsigned long long)f_err);
    if (err_frame) {
        gSpi.VTDecoderSessionEmitDecodedFrame(d->session, err_frame, kVTVideoDecoderMalfunctionErr, 0, NULL);
    }
    return noErr;
}

static OSStatus finishDelayedFrames(VTVideoDecoderRef ref)
{
    NezhaDecoder *d = storage(ref);
    if (d->software) {
        const VTPluginDecoderClass *sw = softwareVTable(d)->decoderClass;
        return sw->finishDelayedFrames ? sw->finishDelayedFrames(d->software) : noErr;
    }
    pthread_mutex_lock(&d->lock);
    if (d->fd >= 0 && d->iris_handle) {
        struct nezha_iris_session_ctl ctl = { d->iris_handle, 0, 0 };
        (void)ioctl(d->fd, NEZHA_IRIS_IOCTL_SESSION_FLUSH, &ctl);
        d->sent_param_sets = false;
        /* Drain any frames flushed by HFI_CMD_DRAIN before dropping remaining entries. */
        for (unsigned i = 0; i < MAX_PENDING_FRAMES; ++i) {
            CVPixelBufferRef pb = NULL;
            if (allocOutputPixelBuffer(d, NULL, &pb, NULL) != noErr || !pb) break;
            CVPixelBufferLockBaseAddress(pb, 0);
            struct nezha_iris_decode_req dreq;
            memset(&dreq, 0, sizeof(dreq));
            dreq.handle = d->iris_handle;
            dreq.flags = NEZHA_IRIS_DECODE_FLAG_FLUSH_OUT;
            dreq.timeout_ms = 25u;
            dreq.dst_y_addr = (uint64_t)(uintptr_t)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
            dreq.dst_y_stride = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            dreq.dst_y_size = (uint32_t)(dreq.dst_y_stride * CVPixelBufferGetHeightOfPlane(pb, 0));
            dreq.dst_uv_addr = (uint64_t)(uintptr_t)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
            dreq.dst_uv_stride = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
            dreq.dst_uv_size = (uint32_t)(dreq.dst_uv_stride * CVPixelBufferGetHeightOfPlane(pb, 1));
            int drc = ioctl(d->fd, NEZHA_IRIS_IOCTL_SESSION_DECODE, &dreq);
            CVPixelBufferUnlockBaseAddress(pb, 0);
            if (drc == 0 && dreq.out_status == NEZHA_IRIS_STATUS_OK) {
                VTVideoDecoderFrame f = pendingTake(d, dreq.out_pts);
                d->frames_out++;
                applyColorAttachments(d, pb);
                pthread_mutex_unlock(&d->lock);
                if (f) gSpi.VTDecoderSessionEmitDecodedFrame(d->session, f, noErr, 0, pb);
                CFRelease(pb);
                pthread_mutex_lock(&d->lock);
            } else {
                CFRelease(pb);
                break;
            }
        }
    }
    pendingDropAll(d);
    pthread_mutex_unlock(&d->lock);
    return noErr;
}

static OSStatus copySupportedPropertyDictionary(VTVideoDecoderRef ref, CFDictionaryRef *out)
{
    NezhaDecoder *d = storage(ref);
    if (d->software && softwareVTable(d)->decoderClass->copySupportedPropertyDictionary) {
        return softwareVTable(d)->decoderClass->copySupportedPropertyDictionary(d->software, out);
    }
    if (out) {
        CFMutableDictionaryRef supported = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (supported) {
            const void *pkeys[] = { kVTPropertyTypeKey, kVTPropertyReadWriteStatusKey };
            const void *pvals[] = { kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadOnly };
            CFDictionaryRef desc = CFDictionaryCreate(kCFAllocatorDefault, pkeys, pvals, 2,
                                                      &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            if (desc) {
                CFDictionarySetValue(supported, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, desc);
                CFRelease(desc);
            }
            *out = supported;
        } else {
            *out = NULL;
            return kVTAllocationFailedErr;
        }
    }
    return noErr;
}

static Boolean canAcceptFormatDescription(VTVideoDecoderRef ref, CMVideoFormatDescriptionRef format)
{
    NezhaDecoder *d = storage(ref);
    if (d->software && softwareVTable(d)->decoderClass->canAcceptFormatDescription) {
        return softwareVTable(d)->decoderClass->canAcceptFormatDescription(d->software, format);
    }
    return CMFormatDescriptionGetMediaSubType(format) == d->codec;
}

static OSStatus invalidate(CMBaseObjectRef ref)
{
    NezhaDecoder *d = storage(ref);
    if (d->software && softwareVTable(d)->baseClass->invalidate) {
        return softwareVTable(d)->baseClass->invalidate(gSpi.VTVideoDecoderGetCMBaseObject(d->software));
    }
    pthread_mutex_lock(&d->lock);
    pendingDropAll(d);
    if (d->fd >= 0 && d->iris_handle) {
        struct nezha_iris_session_ctl ctl = { d->iris_handle, 0, 0 };
        (void)ioctl(d->fd, NEZHA_IRIS_IOCTL_SESSION_CLOSE, &ctl);
        d->iris_handle = 0;
    }
    if (d->fd >= 0) {
        close(d->fd);
        d->fd = -1;
    }
    pthread_mutex_unlock(&d->lock);
    return noErr;
}

static void finalize(CMBaseObjectRef ref)
{
    NezhaDecoder *d = storage(ref);
    if (d->frames_in) {
        os_log(gLog, "NezhaAVD: ended %{public}s (%ux%u): in=%llu out=%llu err=%llu",
               codecName(d->codec), d->width, d->height, d->frames_in, d->frames_out, d->errors);
    }
    if (d->software) {
        CFRelease(d->software);
        d->software = NULL;
    }
    if (d->fd >= 0 && d->iris_handle) {
        struct nezha_iris_session_ctl ctl = { d->iris_handle, 0, 0 };
        (void)ioctl(d->fd, NEZHA_IRIS_IOCTL_SESSION_CLOSE, &ctl);
        d->iris_handle = 0;
    }
    if (d->fd >= 0) {
        close(d->fd);
        d->fd = -1;
    }
    if (d->color_matrix) { CFRelease(d->color_matrix); d->color_matrix = NULL; }
    if (d->color_primaries) { CFRelease(d->color_primaries); d->color_primaries = NULL; }
    if (d->color_transfer) { CFRelease(d->color_transfer); d->color_transfer = NULL; }
    if (d->chroma_top) { CFRelease(d->chroma_top); d->chroma_top = NULL; }
    if (d->chroma_bottom) { CFRelease(d->chroma_bottom); d->chroma_bottom = NULL; }
    free(d->annexb_buf);
    d->annexb_buf = NULL;
    pthread_mutex_destroy(&d->lock);
}

static CFStringRef copyDebugDescription(CMBaseObjectRef ref)
{
    NezhaDecoder *d = storage(ref);
    return CFStringCreateWithFormat(kCFAllocatorDefault, NULL,
                                    CFSTR("<NezhaAVD %s decoder %p on %s>"),
                                    codecName(d->codec), ref,
                                    d->software ? "Apple SW fallback" : "SM8850 Iris VPU 4.0");
}

static OSStatus copyProperty(CMBaseObjectRef ref, CFStringRef key, CFAllocatorRef allocator, void *value)
{
    NezhaDecoder *d = storage(ref);
    if (CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)) {
        *(CFTypeRef *)value = CFRetain(d->software ? kCFBooleanFalse : kCFBooleanTrue);
        return noErr;
    }
    if (d->software && softwareVTable(d)->baseClass->copyProperty) {
        return softwareVTable(d)->baseClass->copyProperty(gSpi.VTVideoDecoderGetCMBaseObject(d->software),
                                                          key, allocator, value);
    }
    return -12783;
}

static OSStatus setProperty(CMBaseObjectRef ref, CFStringRef key, CFTypeRef value)
{
    NezhaDecoder *d = storage(ref);
    if (d->software && softwareVTable(d)->baseClass->setProperty) {
        return softwareVTable(d)->baseClass->setProperty(gSpi.VTVideoDecoderGetCMBaseObject(d->software), key, value);
    }
    return noErr;
}

static const VTPluginBaseClass kBaseClass = {
    .version = 1,
    .derivedStorageSize = sizeof(NezhaDecoder),
    .invalidate = invalidate,
    .finalize = finalize,
    .copyDebugDescription = copyDebugDescription,
    .copyProperty = copyProperty,
    .setProperty = setProperty,
};

static const VTPluginDecoderClass kDecoderClass = {
    .version = 2,
    .startSession = startSession,
    .decodeFrame = decodeFrame,
    .copySupportedPropertyDictionary = copySupportedPropertyDictionary,
    .canAcceptFormatDescription = canAcceptFormatDescription,
    .finishDelayedFrames = finishDelayedFrames,
};

static const VTPluginDecoderVTable kVTable = { NULL, &kBaseClass, &kDecoderClass };

static OSStatus nezha_avd_create_instance(FourCharCode codec, CFAllocatorRef allocator, VTVideoDecoderRef *out)
{
    if (tSoftwareLookup) {
        return kVTCouldNotFindVideoDecoderErr;
    }
    uint32_t ic = fourccToIrisCodec(codec);
    if (!ic) {
        return kVTCouldNotFindVideoDecoderErr;
    }
    CMBaseObjectRef obj = NULL;
    OSStatus st = gSpi.CMDerivedObjectCreate(allocator, &kVTable, gSpi.VTVideoDecoderGetClassID(), &obj);
    if (st) return st;
    NezhaDecoder *d = storage(obj);
    memset(d, 0, sizeof(*d));
    pthread_mutex_init(&d->lock, NULL);
    d->fd = -1;
    d->codec = codec;
    d->iris_codec = ic;
    *out = obj;
    return noErr;
}

static void registerOneCodec(FourCharCode codec, int32_t rating)
{
    CFNumberRef num = CFNumberCreate(NULL, kCFNumberSInt32Type, &rating);
    const void *keys[] = { gSpi.kIsHardwareAccelerated, gSpi.kRating };
    const void *vals[] = { kCFBooleanTrue, num };
    CFDictionaryRef info = CFDictionaryCreate(NULL, keys, vals, 2,
                                              &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    OSStatus st = gSpi.VTRegisterVideoDecoderWithInfo(codec, info, nezha_avd_create_instance);
    CFRelease(info);
    CFRelease(num);
    if (st) {
        os_log_error(gLog, "NezhaAVD: VTRegisterVideoDecoderWithInfo failed codec=%#x st=%d",
                     (unsigned)codec, (int)st);
    }
}

__attribute__((visibility("default"))) void AVDRegister(void);
void AVDRegister(void)
{
    gLog = os_log_create("com.nezha.iris.avd", "decoder");
    if (!loadVtSpi()) {
        os_log_error(gLog, "NezhaAVD: failed to resolve VideoToolbox SPI via dlsym");
        return;
    }
    int fd = open(NEZHA_IRIS_DEV_PATH, O_RDWR);
    if (fd < 0) {
        os_log(gLog, "NezhaAVD: %{public}s cannot open %s (errno=%d)",
               getprogname(), NEZHA_IRIS_DEV_PATH, errno);
        return;
    }
    struct nezha_iris_info info;
    memset(&info, 0, sizeof(info));
    int rc = ioctl(fd, NEZHA_IRIS_IOCTL_GET_INFO, &info);
    close(fd);
    if (rc != 0 || !info.ready || !info.codecs_mask) {
        os_log(gLog, "NezhaAVD: Iris VPU4 not ready (rc=%d ready=%u stage=%u err=%d)",
               rc, info.ready, info.boot_stage, info.boot_error);
        return;
    }
    if (info.codecs_mask & NEZHA_IRIS_CODEC_MASK_AVC)  registerOneCodec(kCMVideoCodecType_H264, 1);
    if (info.codecs_mask & NEZHA_IRIS_CODEC_MASK_HEVC) registerOneCodec(kCMVideoCodecType_HEVC, 1);
    if (info.codecs_mask & NEZHA_IRIS_CODEC_MASK_VP9)  registerOneCodec(kCMVideoCodecType_VP9, 1);
    if (info.codecs_mask & NEZHA_IRIS_CODEC_MASK_AV1)  registerOneCodec(kCMVideoCodecType_AV1, 1);
    os_log(gLog, "NezhaAVD: registered Iris VPU4 HW codecs mask=%#x ver=%{public}s in %{public}s",
           info.codecs_mask, info.fw_version, getprogname());
}
