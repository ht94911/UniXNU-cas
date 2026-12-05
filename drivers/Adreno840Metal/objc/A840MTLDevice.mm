/* SPDX-License-Identifier: MIT */
/* Apple SDK and arm64e linkage are qualified by Mac CI.
 * Wave 12 zero-fallback full-system Adreno 840 Metal device. */
#import "A840MTLDevice.h"
#import "A840MTLCommand.h"
#import "A840MTLResource.h"
#import "A840MTLScanoutBridge.h"
#import "A840MTLSystemSPI.h"
#import "A840MTLDiagnostics.h"
#ifdef A840_HAS_YCBCR_METALLIB
#include "a840_ycbcr_metallib.h"
#endif
#import <objc/message.h>
#import <objc/runtime.h>

#include <atomic>
#include <vector>
#include <mutex>
#include <time.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>


static void a840FillBaseLimits(id device)
{
    Class base = objc_getClass("_MTLDevice");
    SEL limitsSel = sel_registerName("limits");
    if (!base || !device || ![device isKindOfClass:base] || !class_getInstanceMethod(base, limitsSel)) {
        return;
    }
    uint8_t *limits = reinterpret_cast<uint8_t *(*)(id, SEL)>(objc_msgSend)(device, limitsSel);
    const ptrdiff_t at = limits - reinterpret_cast<uint8_t *>((__bridge void *)device);
    const ptrdiff_t instance = static_cast<ptrdiff_t>(class_getInstanceSize(base));
    if (!limits || at <= 0 || at >= instance) return;
    ptrdiff_t end = instance;
    bool found = false;
    unsigned ivarCount = 0u;
    Ivar *ivars = class_copyIvarList(base, &ivarCount);
    for (unsigned i = 0u; i < ivarCount; ++i) {
        const ptrdiff_t off = ivar_getOffset(ivars[i]);
        if (off == at) found = true;
        else if (off > at && off < end) end = off;
    }
    free(ivars);
    if (!found || end - at < 8) return;
    const size_t size = static_cast<size_t>(end - at);
    static const char *const kLimitSelectors[] = {
        "maxVertexBuffers", "maxFragmentBuffers", "maxComputeBuffers", "maxTileBuffers",
        "maxVertexTextures", "maxFragmentTextures", "maxComputeTextures", "maxTileTextures",
        "maxVertexSamplers", "maxFragmentSamplers", "maxComputeSamplers", "maxTileSamplers",
        "maxComputeLocalMemorySizes", "maxComputeThreadgroupMemory",
        "maxComputeThreadgroupMemoryAlignmentBytes", "maxPredicatedNestingDepth",
        "maxRasterizationRateLayerCount", "maxTextureWidth1D", "maxTextureWidth2D",
        "maxTextureHeight2D", "maxTextureWidth3D", "maxTextureHeight3D", "maxTextureDepth3D",
        "maxTextureDimensionCube", "maxTextureLayers", "maxTotalComputeThreadsPerThreadgroup",
        "maxViewportCount", "maxColorAttachments", "maxVertexAttributes",
        "maxVertexAmplificationCount", "maxBufferLength", "maxThreadgroupMemoryLength",
        "minConstantBufferAlignmentBytes",
        nullptr
    };
    Class ownCls = object_getClass(device);
    for (size_t idx = 0u; kLimitSelectors[idx] != nullptr; ++idx) {
        SEL sel = sel_registerName(kLimitSelectors[idx]);
        Method own = class_getInstanceMethod(ownCls, sel);
        Method orig = class_getInstanceMethod(base, sel);
        if (!own || !orig || method_getNumberOfArguments(orig) != 2u) continue;
        const char *enc = method_getTypeEncoding(own);
        if (!enc || enc[0] != 'Q') continue;
        auto ownGetter = reinterpret_cast<NSUInteger (*)(id, SEL)>(method_getImplementation(own));
        auto baseGetter = reinterpret_cast<NSUInteger (*)(id, SEL)>(method_getImplementation(orig));
        const uint64_t value = static_cast<uint64_t>(ownGetter(device, sel));
        for (size_t off = 0u; off + 4u <= size; off += 4u) {
            uint32_t saved = 0u;
            memcpy(&saved, limits + off, 4u);
            const uint32_t marker = 0x5a17c000u | static_cast<uint32_t>(off & 0xfffu);
            memcpy(limits + off, &marker, 4u);
            const NSUInteger seen = baseGetter(device, sel);
            memcpy(limits + off, &saved, 4u);
            if (static_cast<uint32_t>(seen) != marker || (seen >> 32) != 0u) continue;
            bool wide = false;
            if (off + 8u <= size) {
                uint32_t next = 0u, one = 1u;
                memcpy(&next, limits + off + 4u, 4u);
                memcpy(limits + off, &marker, 4u);
                memcpy(limits + off + 4u, &one, 4u);
                wide = (baseGetter(device, sel) >> 32) == 1u;
                memcpy(limits + off, &saved, 4u);
                memcpy(limits + off + 4u, &next, 4u);
            }
            if (wide) {
                memcpy(limits + off, &value, 8u);
            } else {
                const uint32_t narrow = value > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(value);
                memcpy(limits + off, &narrow, 4u);
            }
            break;
        }
    }
}

static char callbackKey;
static std::mutex deviceCreation;

NSError *a840_metal_error(A840RtStatus status, NSString *operation)
{
    return [NSError errorWithDomain:@"Adreno840Metal" code:status
                            userInfo:@{NSLocalizedDescriptionKey: operation}];
}

uint32_t a840_canonical_backing_pixel_format_plane(uint32_t mtl_pixel_format, uint32_t plane)
{
    switch (mtl_pixel_format) {
    case 500u: /* MTLPixelFormatYCBCR8_420_2P (NV12: plane 0 Y=R8, plane 1 UV=RG8) */
    case 501u: /* MTLPixelFormatYCBCR8_422_2P */
    case 503u: /* MTLPixelFormatYCBCR8_444_2P */
    case 540u: /* MTLPixelFormatRGB8_420_2P (cameracaptured 2-plane 8-bit) */
    case 541u: /* MTLPixelFormatRGB8_422_2P */
    case 542u: /* MTLPixelFormatRGB8_444_2P */
        return (plane == 0u) ? (uint32_t)MTLPixelFormatR8Unorm : (uint32_t)MTLPixelFormatRG8Unorm;
    case 502u: /* MTLPixelFormatYCBCR8_420_2P_sRGB */
    case 504u: /* MTLPixelFormatYCBCR8_422_2P_sRGB */
        return (plane == 0u) ? (uint32_t)MTLPixelFormatR8Unorm_sRGB : (uint32_t)MTLPixelFormatRG8Unorm_sRGB;
    case 505u: /* MTLPixelFormatYCBCR10_420_2P (P010: plane 0 Y=R16, plane 1 UV=RG16) */
    case 508u: /* MTLPixelFormatYCBCR10_420_2P_PACKED */
    case 509u: /* MTLPixelFormatYCBCR10_420_2P_FULL */
    case 543u: /* MTLPixelFormatRGB10_420_2P */
        return (plane == 0u) ? (uint32_t)MTLPixelFormatR16Unorm : (uint32_t)MTLPixelFormatRG16Unorm;
    case 550u: /* MTLPixelFormatRGB10A8_2P_XR10 ('b3a8' plane 0 = 4 B/px) */
    case 554u: /* MTLPixelFormatBGR10_XR */
        return (uint32_t)MTLPixelFormatBGRA8Unorm;
    case 551u: /* MTLPixelFormatRGB10A8_2P_XR10_sRGB */
    case 555u: /* MTLPixelFormatBGR10_XR_sRGB */
        return (uint32_t)MTLPixelFormatBGRA8Unorm_sRGB;
    case 261u: /* MTLPixelFormatX32_Stencil8 (ANGLE stencil view of Depth32Float_Stencil8) */
        return (uint32_t)MTLPixelFormatStencil8;
    case 552u: /* MTLPixelFormatBGRA10_XR (8 B/px) */
    case 553u: /* MTLPixelFormatBGRA10_XR_sRGB (8 B/px) */
        return (uint32_t)MTLPixelFormatRGBA16Float;
    default:
        return mtl_pixel_format;
    }
}

uint32_t a840_canonical_backing_pixel_format(uint32_t mtl_pixel_format)
{
    return a840_canonical_backing_pixel_format_plane(mtl_pixel_format, 0u);
}

static uint32_t a840MapMtlSwizzle(MTLTextureSwizzle ch, uint32_t fallback)
{
    switch (ch) {
    case MTLTextureSwizzleZero:  return A840_SWIZZLE_ZERO;
    case MTLTextureSwizzleOne:   return A840_SWIZZLE_ONE;
    case MTLTextureSwizzleRed:   return A840_SWIZZLE_R;
    case MTLTextureSwizzleGreen: return A840_SWIZZLE_G;
    case MTLTextureSwizzleBlue:  return A840_SWIZZLE_B;
    case MTLTextureSwizzleAlpha: return A840_SWIZZLE_A;
    default: return fallback;
    }
}

void a840_fill_rt_swizzle_from_mtl(MTLTextureSwizzleChannels sw, bool *outCustom, uint32_t outSwiz[4])
{
    const uint32_t mapped[4] = {
        a840MapMtlSwizzle(sw.red, A840_SWIZZLE_R),
        a840MapMtlSwizzle(sw.green, A840_SWIZZLE_G),
        a840MapMtlSwizzle(sw.blue, A840_SWIZZLE_B),
        a840MapMtlSwizzle(sw.alpha, A840_SWIZZLE_A),
    };
    const bool isDefault = (mapped[0] == A840_SWIZZLE_R && mapped[1] == A840_SWIZZLE_G &&
                            mapped[2] == A840_SWIZZLE_B && mapped[3] == A840_SWIZZLE_A);
    if (outSwiz) {
        for (uint32_t i = 0u; i < 4u; ++i) outSwiz[i] = mapped[i];
    }
    if (outCustom) *outCustom = !isDefault;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
@interface A840MTLResourceGroup : NSObject
@property(nonatomic, copy) NSArray *resources;
@end
@implementation A840MTLResourceGroup
@end

typedef struct A840SurfaceBoKey {
    uint64_t surfaceId;
    uint64_t baseAddr;
    uint64_t alignedAlloc;
} A840SurfaceBoKey;

static inline uint64_t a840DeviceNowNs(void)
{
    struct timespec ts{};
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * UINT64_C(1000000000) + static_cast<uint64_t>(ts.tv_nsec);
}

static constexpr NSUInteger kA840SurfaceIdleMaxEntries = 48u;
static constexpr uint64_t kA840SurfaceIdleMaxTotalBytes = UINT64_C(256) * 1024u * 1024u;
static constexpr uint64_t kA840SurfaceIdleMaxSingleBytes = UINT64_C(64) * 1024u * 1024u;
static constexpr uint64_t kA840SurfaceIdleTtlNs = UINT64_C(1000) * 1000u * 1000u;

@implementation A840MTLSurfaceBoBox {
    A840RtBuffer *_native;
    IOSurfaceRef _iosurface;
    BOOL _writable;
    BOOL _coherentRo;
    uint64_t _alignedAlloc;
    NSValue *_cacheKey;
    std::atomic<bool> _released;
}
- (instancetype)initWithOwner:(A840MTLDevice *)owner
                       native:(A840RtBuffer *)buffer
                    iosurface:(IOSurfaceRef)iosurface
                     writable:(BOOL)writable
                 alignedAlloc:(uint64_t)alignedAlloc
                     cacheKey:(NSValue *)cacheKey
{
    if ((self = [super init])) {
        (void)owner;
        _native = buffer;
        _iosurface = iosurface ? (IOSurfaceRef)CFRetain(iosurface) : nullptr;
        _writable = writable;
        _coherentRo = !writable;
        _alignedAlloc = alignedAlloc;
        _cacheKey = cacheKey;
        _activeUsers = 1u;
        _inIdleLru = NO;
        _idleSinceNs = 0u;
        _released.store(false, std::memory_order_relaxed);
    }
    return self;
}
- (A840RtBuffer *)native { return _native; }
- (BOOL)writable { return _writable; }
- (BOOL)coherentRo { return _coherentRo; }
- (uint64_t)alignedAlloc { return _alignedAlloc; }
- (NSValue *)cacheKey { return _cacheKey; }
- (void)releaseNativeNow
{
    if (_released.exchange(true, std::memory_order_acq_rel)) return;
    if (_native) {
        a840_rt_buffer_release(_native);
        _native = nullptr;
    }
    if (_iosurface) {
        CFRelease(_iosurface);
        _iosurface = nullptr;
    }
}
- (void)dealloc
{
    [self releaseNativeNow];
}
@end

@implementation A840MTLDevice {
    A840IokitTransport *_transport;
    A840ProdRouter _prodRouter;
    A840SysFrontend *_systemFrontend;
    A840SysDeviceCaps _systemCaps;
    A840SysProcRole _processRole;
    uint64_t _systemRegistryID;
    A840MTLScanoutBridge *_scanoutBridge;
    BOOL _ownsContext;
    os_unfair_lock _surfaceLock;
    NSMutableDictionary<NSValue *, A840MTLSurfaceBoBox *> *_surfaceBoMap;
    NSMutableArray<A840MTLSurfaceBoBox *> *_idleSurfaceLru;
    uint64_t _idleSurfaceBytes;
    BOOL _tornDown;
    dispatch_queue_t _maintenanceQueue;
    dispatch_source_t _idleSweepTimer;
    dispatch_source_t _memPressureSource;
    std::atomic<uint64_t> _surfaceIdleHits;
    std::atomic<uint64_t> _surfaceIdleMisses;
    std::atomic<uint64_t> _fbBarriersEmitted;
    std::atomic<uint64_t> _fbBarriersSkipped;
    std::atomic<uint64_t> _fusedRenderPasses;
    std::atomic<uint64_t> _fusedRejectTarget;
    std::atomic<uint64_t> _fusedRejectAction;
    std::atomic<uint64_t> _fusedRejectFlush;
    os_unfair_lock _ycbcrLock;
    std::vector<A840RtTexture *> _ycbcrTexPool;
    id _ycbcrPlan;
    A840RtComputePipelineDesc _ycbcrDesc;
    BOOL _ycbcrReady;
    BOOL _ycbcrInitFailed;
    std::vector<A840RtTexture *> _rotTexPool;
    id _rotPlan;
    A840RtComputePipelineDesc _rotDesc;
    BOOL _rotReady;
    BOOL _rotInitFailed;
}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (NSUInteger)gpuCoreCount { return 8u; }
- (BOOL)isBuiltIn { return YES; }
- (uint64_t)cmdBufArgsSize { return 48u; }
- (NSUInteger)featureProfile { return 0u; }
- (BOOL)supportsVertexAmplification { return NO; }
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count == 1u; }

+ (void)initialize
{
    if (self == [A840MTLDevice class]) {
        Protocol *spi = objc_getProtocol("MTLDeviceSPI");
        if (spi) {
            class_addProtocol(self, spi);
        }
    }
}

- (instancetype)initWithTransport:(A840IokitTransport *)transport
                 pipelineProvider:(id<A840MTLPipelineProvider>)provider
                      processRole:(A840SysProcRole)processRole
                       registryID:(uint64_t)registryID
                            error:(NSError **)error
{
    if (!(self = [super init])) return nil;
    if (!transport) {
        if (error) *error = a840_metal_error(A840_RT_INVALID_ARG, @"A NativeAdreno transport is required");
        return nil;
    }
    _transport = transport;
    _pipelineProvider = provider;
    _processRole = processRole;
    _systemRegistryID = registryID;
    (void)a840_prod_router_init(&_prodRouter);
    const auto backend = _transport.backend;
    A840RtStatus status;
    {
        std::lock_guard<std::mutex> lock(deviceCreation);
        status = a840_rt_device_create(&backend, A840_ROUTE_PHASE4_ALL, &_runtime);
    }
    if (status == A840_RT_OK && _transport.wire) {
        _ownsContext = a840_wire_attach_context(_transport.wire, _runtime) == A840_TRANSPORT_OK;
        if (!_ownsContext) status = A840_RT_TRANSPORT_ERROR;
    }
    if (status != A840_RT_OK) {
        if (error) *error = a840_metal_error(status, @"Could not initialize the NativeAdreno connection");
        return nil;
    }
    a840_rt_device_set_bo_pool_enabled(_runtime, true);
    a840_sys_query_caps(_runtime, &_systemCaps);
    A840SysFrontendConfig feCfg{};
    a840_sys_frontend_default_config(&feCfg, processRole);
    feCfg.registry_id = registryID ? registryID : _runtime->device_id;
    if (a840_sys_frontend_create(_runtime, &feCfg, &_systemFrontend) != A840_SYS_OK) {
        if (error) *error = a840_metal_error(A840_RT_OOM, @"Could not initialize native system frontend core");
        return nil;
    }
    dispatch_queue_attr_t uiAttr = dispatch_queue_attr_make_with_qos_class(
        DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
    _workQueue = dispatch_queue_create("org.unixnu.adreno840.submit", uiAttr);
    _callbackQueue = dispatch_queue_create("org.unixnu.adreno840.callbacks", uiAttr);
    dispatch_queue_set_specific(_callbackQueue, &callbackKey, (__bridge void *)self, nullptr);
    _surfaceLock = OS_UNFAIR_LOCK_INIT;
    _surfaceBoMap = [NSMutableDictionary new];
    _idleSurfaceLru = [NSMutableArray new];
    _idleSurfaceBytes = 0u;
    _tornDown = NO;
    _surfaceIdleHits.store(0u, std::memory_order_relaxed);
    _surfaceIdleMisses.store(0u, std::memory_order_relaxed);
    _fbBarriersEmitted.store(0u, std::memory_order_relaxed);
    _fbBarriersSkipped.store(0u, std::memory_order_relaxed);
    _fusedRenderPasses.store(0u, std::memory_order_relaxed);
    _fusedRejectTarget.store(0u, std::memory_order_relaxed);
    _fusedRejectAction.store(0u, std::memory_order_relaxed);
    _fusedRejectFlush.store(0u, std::memory_order_relaxed);

    dispatch_queue_attr_t maintAttr = dispatch_queue_attr_make_with_qos_class(
        DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
    _maintenanceQueue = dispatch_queue_create("org.unixnu.adreno840.maint", maintAttr);
    __weak A840MTLDevice *weakSelf = self;
    _idleSweepTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _maintenanceQueue);
    if (_idleSweepTimer) {
        dispatch_source_set_timer(_idleSweepTimer,
                                  dispatch_time(DISPATCH_TIME_NOW, (int64_t)(500ull * 1000000ull)),
                                  500ull * 1000000ull, 250ull * 1000000ull);
        dispatch_source_set_event_handler(_idleSweepTimer, ^{
            A840MTLDevice *strong = weakSelf;
            if (strong) [strong sweepExpiredSurfaceBoCache];
        });
        dispatch_resume(_idleSweepTimer);
    }
    _memPressureSource = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
        DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
        _maintenanceQueue);
    if (_memPressureSource) {
        dispatch_source_set_event_handler(_memPressureSource, ^{
            A840MTLDevice *strong = weakSelf;
            if (!strong) return;
            const unsigned long flags = strong->_memPressureSource
                ? dispatch_source_get_data(strong->_memPressureSource)
                : 0ul;
            const BOOL isComp = (strong->_processRole == A840_SYS_ROLE_RENDER_SERVER);
            if ((flags & DISPATCH_MEMORYPRESSURE_CRITICAL) != 0ul) {
                [strong purgeIdleSurfaceBoCache];
                if (strong->_runtime) {
                    a840_rt_device_trim_bo_cache(strong->_runtime, isComp ? (UINT64_C(64) << 20) : (UINT64_C(8) << 20));
                }
            } else if (!isComp) {
                /* Non-compositor (e.g. WebKit.GPU 300 MiB ActiveSoft limit): aggressively release idle
                 * surfaces and trim BO pool on WARN to prevent Jetsam/EXC_RESOURCE footprints. */
                [strong purgeIdleSurfaceBoCache];
                if (strong->_runtime) {
                    a840_rt_device_trim_bo_cache(strong->_runtime, UINT64_C(24) << 20);
                }
            } else {
                /* Compositor WARN: keep hot BO pool intact (trim gently to 160 MiB) to avoid
                 * re-inducing 10-12ms kernel wiring stalls observed in sys020. */
                [strong sweepExpiredSurfaceBoCache];
                if (strong->_runtime) {
                    a840_rt_device_trim_bo_cache(strong->_runtime, UINT64_C(160) << 20);
                }
            }
        });
        dispatch_resume(_memPressureSource);
    }

    _ycbcrLock = OS_UNFAIR_LOCK_INIT;
    _ycbcrReady = NO;
    _ycbcrInitFailed = NO;
    _rotReady = NO;
    _rotInitFailed = NO;
    _scanoutBridge = [[A840MTLScanoutBridge alloc] initWithDevice:self];
    a840FillBaseLimits(self);
    return self;
}

- (instancetype)initWithTransport:(A840IokitTransport *)transport
                 pipelineProvider:(id<A840MTLPipelineProvider>)provider
                            error:(NSError **)error
{
    const A840SysProcRole role = a840_sys_classify_process(getprogname());
    return [self initWithTransport:transport
                  pipelineProvider:provider
                       processRole:role
                        registryID:0u
                             error:error];
}

- (void)dealloc
{
    if (_idleSweepTimer) {
        dispatch_source_cancel(_idleSweepTimer);
        _idleSweepTimer = nil;
    }
    if (_memPressureSource) {
        dispatch_source_cancel(_memPressureSource);
        _memPressureSource = nil;
    }
    if ([_pipelineProvider respondsToSelector:@selector(invalidateCachesForDevice:)]) {
        [(id)_pipelineProvider performSelector:@selector(invalidateCachesForDevice:) withObject:self];
    }
    _pipelineProvider = nil;
    _scanoutBridge = nil;

    NSMutableArray<A840MTLSurfaceBoBox *> *toRelease = [NSMutableArray new];
    os_unfair_lock_lock(&_surfaceLock);
    _tornDown = YES;
    for (A840MTLSurfaceBoBox *b in _idleSurfaceLru) {
        b.inIdleLru = NO;
        [toRelease addObject:b];
    }
    [_idleSurfaceLru removeAllObjects];
    _idleSurfaceBytes = 0u;
    for (A840MTLSurfaceBoBox *b in _surfaceBoMap.allValues) {
        [toRelease addObject:b];
    }
    [_surfaceBoMap removeAllObjects];
    os_unfair_lock_unlock(&_surfaceLock);
    for (A840MTLSurfaceBoBox *b in toRelease) {
        [b releaseNativeNow];
    }

    std::vector<A840RtTexture *> ycbcrDrain;
    std::vector<A840RtTexture *> rotDrain;
    os_unfair_lock_lock(&_ycbcrLock);
    ycbcrDrain.swap(_ycbcrTexPool);
    rotDrain.swap(_rotTexPool);
    _ycbcrPlan = nil;
    _ycbcrReady = NO;
    _rotPlan = nil;
    _rotReady = NO;
    os_unfair_lock_unlock(&_ycbcrLock);
    for (A840RtTexture *t : ycbcrDrain) {
        if (t) a840_rt_texture_release(t);
    }
    for (A840RtTexture *t : rotDrain) {
        if (t) a840_rt_texture_release(t);
    }

    if (_systemFrontend) {
        a840_sys_frontend_destroy(_systemFrontend);
        _systemFrontend = nullptr;
    }
    if (_ownsContext) a840_wire_detach_context(_transport.wire);
    a840_rt_device_destroy(_runtime);
}

- (void)sweepExpiredSurfaceBoCache
{
    const uint64_t nowNs = a840DeviceNowNs();
    NSMutableArray<A840MTLSurfaceBoBox *> *expired = nil;
    os_unfair_lock_lock(&_surfaceLock);
    while (_idleSurfaceLru.count > 0u) {
        A840MTLSurfaceBoBox *front = _idleSurfaceLru[0];
        if (nowNs >= front.idleSinceNs && (nowNs - front.idleSinceNs) >= kA840SurfaceIdleTtlNs) {
            [_idleSurfaceLru removeObjectAtIndex:0u];
            front.inIdleLru = NO;
            if (_idleSurfaceBytes >= front.alignedAlloc) _idleSurfaceBytes -= front.alignedAlloc;
            else _idleSurfaceBytes = 0u;
            if (front.cacheKey && _surfaceBoMap[front.cacheKey] == front) {
                [_surfaceBoMap removeObjectForKey:front.cacheKey];
            }
            if (!expired) expired = [NSMutableArray new];
            [expired addObject:front];
        } else {
            break;
        }
    }
    os_unfair_lock_unlock(&_surfaceLock);
    for (A840MTLSurfaceBoBox *b in expired) {
        [b releaseNativeNow];
    }
}

- (A840RtTexture *)acquirePooledYcbcrTextureWidth:(uint32_t)width
                                          height:(uint32_t)height
                                          format:(uint32_t)mtlFormat
{
    if (!_runtime || !width || !height) return nullptr;
    os_unfair_lock_lock(&_ycbcrLock);
    for (size_t i = _ycbcrTexPool.size(); i > 0u; --i) {
        A840RtTexture *cand = _ycbcrTexPool[i - 1u];
        if (cand && cand->width == width && cand->height == height &&
            cand->mtl_pixel_format == mtlFormat) {
            _ycbcrTexPool.erase(_ycbcrTexPool.begin() + static_cast<ptrdiff_t>(i - 1u));
            os_unfair_lock_unlock(&_ycbcrLock);
            return cand;
        }
    }
    os_unfair_lock_unlock(&_ycbcrLock);

    A840RtTextureDesc rtdesc{};
    rtdesc.mtl_pixel_format = mtlFormat;
    rtdesc.tex_type = A840_TEX_2D;
    rtdesc.width = width;
    rtdesc.height = height;
    rtdesc.depth = 1u;
    rtdesc.array_layers = 1u;
    rtdesc.mip_levels = 1u;
    rtdesc.samples = 1u;
    rtdesc.tile_mode = A840_TILE_LINEAR;
    rtdesc.pitch_bytes = 0u;
    rtdesc.usage_flags = A840_TEX_USAGE_SHADER_READ | A840_TEX_USAGE_SHADER_WRITE;
    A840RtTexture *tex = nullptr;
    if (a840_rt_texture_create(_runtime, &rtdesc, &tex) != A840_RT_OK) return nullptr;
    return tex;
}

- (void)recyclePooledYcbcrTexture:(A840RtTexture *)texture
{
    if (!texture) return;
    A840RtTexture *evicted = nullptr;
    os_unfair_lock_lock(&_ycbcrLock);
    if (_tornDown || texture->alloc_bytes > (UINT64_C(16) << 20)) {
        evicted = texture;
    } else {
        _ycbcrTexPool.push_back(texture);
        if (_ycbcrTexPool.size() > 16u) {
            evicted = _ycbcrTexPool.front();
            _ycbcrTexPool.erase(_ycbcrTexPool.begin());
        }
    }
    os_unfair_lock_unlock(&_ycbcrLock);
    if (evicted) a840_rt_texture_release(evicted);
}

- (BOOL)ensureYcbcrComputePlan:(id __autoreleasing *)outPlan
                    descriptor:(A840RtComputePipelineDesc *)outDesc
{
#ifdef A840_HAS_YCBCR_METALLIB
    os_unfair_lock_lock(&_ycbcrLock);
    if (_ycbcrReady && _ycbcrPlan) {
        if (outPlan) *outPlan = _ycbcrPlan;
        if (outDesc) *outDesc = _ycbcrDesc;
        os_unfair_lock_unlock(&_ycbcrLock);
        return YES;
    }
    if (_ycbcrInitFailed || _tornDown || !_pipelineProvider) {
        os_unfair_lock_unlock(&_ycbcrLock);
        return NO;
    }
    os_unfair_lock_unlock(&_ycbcrLock);

    /* Compile embedded ycbcr_convert.metallib once outside _ycbcrLock (no device retain cycle). */
    dispatch_data_t data = dispatch_data_create(
        kA840YcbcrConvertMetallib, kA840YcbcrConvertMetallibSize,
        nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *err = nil;
    id<MTLLibrary> lib = data ? [self newLibraryWithData:data error:&err] : nil;
    id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"ycbcr_convert"] : nil;
    A840RtComputePipelineDesc desc{};
    id plan = fn ? [_pipelineProvider prepareCompute:fn forDevice:self descriptor:&desc] : nil;

    os_unfair_lock_lock(&_ycbcrLock);
    if (!_tornDown && plan && desc.stage) {
        if (!_ycbcrReady) {
            _ycbcrPlan = plan;
            _ycbcrDesc = desc;
            _ycbcrReady = YES;
        }
        if (outPlan) *outPlan = _ycbcrPlan;
        if (outDesc) *outDesc = _ycbcrDesc;
        os_unfair_lock_unlock(&_ycbcrLock);
        return YES;
    }
    _ycbcrInitFailed = YES;
    os_unfair_lock_unlock(&_ycbcrLock);
    a840diag::reportText("A840YCBCR gpu_init_failed");
    return NO;
#else
    (void)outPlan;
    (void)outDesc;
    return NO;
#endif
}

- (A840RtTexture *)acquirePooledRotatedTextureWidth:(uint32_t)width
                                             height:(uint32_t)height
                                             format:(uint32_t)mtlFormat
{
    if (!_runtime || !width || !height) return nullptr;
    os_unfair_lock_lock(&_ycbcrLock);
    for (size_t i = _rotTexPool.size(); i > 0u; --i) {
        A840RtTexture *cand = _rotTexPool[i - 1u];
        if (cand && cand->width == width && cand->height == height &&
            cand->mtl_pixel_format == mtlFormat && cand->backing_buffer != nullptr) {
            _rotTexPool.erase(_rotTexPool.begin() + static_cast<ptrdiff_t>(i - 1u));
            os_unfair_lock_unlock(&_ycbcrLock);
            return cand;
        }
    }
    os_unfair_lock_unlock(&_ycbcrLock);

    const A840FormatCaps *fc = a840_format_caps_lookup(mtlFormat);
    if (!fc || (fc->flags & A840_FORMAT_COMPRESSED) != 0u) return nullptr;
    const uint32_t bpp = fc->block_bits / 8u;
    if (bpp != 4u && bpp != 8u && bpp != 16u) return nullptr;
    const uint32_t pitch = ((width * bpp) + 63u) & ~63u;
    const uint64_t rawBytes = (uint64_t)pitch * (uint64_t)height;
    const uint64_t allocBytes = (rawBytes + (A840_RT_PAGE_BYTES - 1u)) & ~((uint64_t)A840_RT_PAGE_BYTES - 1u);

    A840RtBufferDesc bdesc{};
    bdesc.size_bytes = allocBytes ? allocBytes : A840_RT_PAGE_BYTES;
    bdesc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_WRITE;
    A840RtBuffer *buf = nullptr;
    if (a840_rt_buffer_create(_runtime, &bdesc, &buf) != A840_RT_OK || !buf) return nullptr;

    A840RtTextureDesc rtdesc{};
    rtdesc.mtl_pixel_format = mtlFormat;
    rtdesc.tex_type = A840_TEX_2D;
    rtdesc.width = width;
    rtdesc.height = height;
    rtdesc.depth = 1u;
    rtdesc.array_layers = 1u;
    rtdesc.mip_levels = 1u;
    rtdesc.samples = 1u;
    rtdesc.tile_mode = A840_TILE_LINEAR;
    rtdesc.pitch_bytes = pitch;
    rtdesc.usage_flags = A840_TEX_USAGE_RENDER_TARGET | A840_TEX_USAGE_SHADER_READ | A840_TEX_USAGE_SHADER_WRITE;
    A840RtTexture *tex = nullptr;
    const A840RtStatus st = a840_rt_texture_create_on_buffer(_runtime, buf, 0u, &rtdesc, &tex);
    a840_rt_buffer_release(buf);
    if (st != A840_RT_OK) return nullptr;
    return tex;
}

- (void)recyclePooledRotatedTexture:(A840RtTexture *)texture
{
    if (!texture) return;
    A840RtTexture *evicted = nullptr;
    os_unfair_lock_lock(&_ycbcrLock);
    if (_tornDown || texture->alloc_bytes > (UINT64_C(32) << 20)) {
        evicted = texture;
    } else {
        _rotTexPool.push_back(texture);
        if (_rotTexPool.size() > 8u) {
            evicted = _rotTexPool.front();
            _rotTexPool.erase(_rotTexPool.begin());
        }
    }
    os_unfair_lock_unlock(&_ycbcrLock);
    if (evicted) a840_rt_texture_release(evicted);
}

- (BOOL)ensureRotateComputePlan:(id __autoreleasing *)outPlan
                     descriptor:(A840RtComputePipelineDesc *)outDesc
{
#ifdef A840_HAS_YCBCR_METALLIB
    os_unfair_lock_lock(&_ycbcrLock);
    if (_rotReady && _rotPlan) {
        if (outPlan) *outPlan = _rotPlan;
        if (outDesc) *outDesc = _rotDesc;
        os_unfair_lock_unlock(&_ycbcrLock);
        return YES;
    }
    if (_rotInitFailed || _tornDown || !_pipelineProvider) {
        os_unfair_lock_unlock(&_ycbcrLock);
        return NO;
    }
    os_unfair_lock_unlock(&_ycbcrLock);

    dispatch_data_t data = dispatch_data_create(
        kA840YcbcrConvertMetallib, kA840YcbcrConvertMetallibSize,
        nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *err = nil;
    id<MTLLibrary> lib = data ? [self newLibraryWithData:data error:&err] : nil;
    id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"rotate_surface"] : nil;
    A840RtComputePipelineDesc desc{};
    id plan = fn ? [_pipelineProvider prepareCompute:fn forDevice:self descriptor:&desc] : nil;

    os_unfair_lock_lock(&_ycbcrLock);
    if (!_tornDown && plan && desc.stage) {
        if (!_rotReady) {
            _rotPlan = plan;
            _rotDesc = desc;
            _rotReady = YES;
        }
        if (outPlan) *outPlan = _rotPlan;
        if (outDesc) *outDesc = _rotDesc;
        os_unfair_lock_unlock(&_ycbcrLock);
        return YES;
    }
    _rotInitFailed = YES;
    os_unfair_lock_unlock(&_ycbcrLock);
    a840diag::reportText("A840ROT gpu_init_failed");
    return NO;
#else
    (void)outPlan;
    (void)outDesc;
    return NO;
#endif
}

- (void)purgeIdleSurfaceBoCache
{
    NSArray<A840MTLSurfaceBoBox *> *evicted = nil;
    os_unfair_lock_lock(&_surfaceLock);
    if (_idleSurfaceLru.count > 0u) {
        evicted = [_idleSurfaceLru copy];
        for (A840MTLSurfaceBoBox *b in _idleSurfaceLru) {
            b.inIdleLru = NO;
            if (b.cacheKey && _surfaceBoMap[b.cacheKey] == b) {
                [_surfaceBoMap removeObjectForKey:b.cacheKey];
            }
        }
        [_idleSurfaceLru removeAllObjects];
        _idleSurfaceBytes = 0u;
    }
    os_unfair_lock_unlock(&_surfaceLock);
    for (A840MTLSurfaceBoBox *b in evicted) {
        [b releaseNativeNow];
    }
}

- (A840MTLSurfaceBoBox *)acquireOrImportSurfaceBoForIOSurface:(IOSurfaceRef)iosurface
                                                      basePtr:(void *)basePtr
                                                 alignedAlloc:(uint64_t)alignedAlloc
                                                  gpuWritable:(BOOL)gpuWritable
                                             explicitGpuWrite:(BOOL)explicitGpuWrite
                                                    outStatus:(A840RtStatus *)outStatus
{
    if (outStatus) *outStatus = A840_RT_INVALID_ARG;
    if (!iosurface || !basePtr || alignedAlloc == 0u || !_runtime) return nil;

    const uint32_t surfId = IOSurfaceGetID(iosurface);
    NSValue *cacheKey = nil;
    if (surfId != 0u) {
        const A840SurfaceBoKey k{(uint64_t)surfId, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(basePtr)), alignedAlloc};
        cacheKey = [NSValue valueWithBytes:&k objCType:@encode(A840SurfaceBoKey)];
    }

    /* 1. Fast cache lookup under os_unfair_lock (no KMD ioctl on hit!). */
    if (cacheKey) {
        A840MTLSurfaceBoBox *hit = nil;
        A840MTLSurfaceBoBox *staleRoToEvict = nil;
        os_unfair_lock_lock(&_surfaceLock);
        A840MTLSurfaceBoBox *existing = _surfaceBoMap[cacheKey];
        if (existing && existing.native) {
            if (existing.writable || !explicitGpuWrite) {
                if (existing.inIdleLru) {
                    [_idleSurfaceLru removeObjectIdenticalTo:existing];
                    existing.inIdleLru = NO;
                    if (_idleSurfaceBytes >= existing.alignedAlloc) _idleSurfaceBytes -= existing.alignedAlloc;
                    else _idleSurfaceBytes = 0u;
                }
                existing.activeUsers = existing.activeUsers + 1u;
                hit = existing;
            } else if (existing.inIdleLru) {
                /* Caller needs RW while cached entry is idle RO: evict RO before RW import
                 * to avoid NativeAdrenoVm physical-page aliasClass conflict (0xe00002c2). */
                [_idleSurfaceLru removeObjectIdenticalTo:existing];
                existing.inIdleLru = NO;
                if (_idleSurfaceBytes >= existing.alignedAlloc) _idleSurfaceBytes -= existing.alignedAlloc;
                else _idleSurfaceBytes = 0u;
                [_surfaceBoMap removeObjectForKey:cacheKey];
                staleRoToEvict = existing;
            }
        }
        os_unfair_lock_unlock(&_surfaceLock);
        if (staleRoToEvict) [staleRoToEvict releaseNativeNow];
        if (hit) {
            _surfaceIdleHits.fetch_add(1u, std::memory_order_relaxed);
            if (outStatus) *outStatus = A840_RT_OK;
            return hit;
        }
    }

    _surfaceIdleMisses.fetch_add(1u, std::memory_order_relaxed);

    /* 2. Miss: import IOSurface pages into GPU VA space outside _surfaceLock. */
    A840RtBufferDesc bdesc{};
    bdesc.size_bytes = alignedAlloc;
    bdesc.alignment = A840_RT_PAGE_BYTES;
    BOOL actualWritable = gpuWritable;
    bdesc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_CPU_VISIBLE |
        (actualWritable ? A840_BUF_USAGE_WRITE : 0u);
    bdesc.host_import = true;
    bdesc.host_ptr = basePtr;
    A840RtBuffer *surfBo = nullptr;
    A840RtStatus st = a840_rt_buffer_create(_runtime, &bdesc, &surfBo);
    if (st != A840_RT_OK) {
        /* Purge idle RO cache in case another idle box holds overlapping physical pages. */
        [self purgeIdleSurfaceBoCache];
        st = a840_rt_buffer_create(_runtime, &bdesc, &surfBo);
    }
    if (st != A840_RT_OK && !actualWritable) {
        actualWritable = YES;
        bdesc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_CPU_VISIBLE | A840_BUF_USAGE_WRITE;
        st = a840_rt_buffer_create(_runtime, &bdesc, &surfBo);
    } else if (st != A840_RT_OK && actualWritable && !explicitGpuWrite) {
        actualWritable = NO;
        bdesc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_CPU_VISIBLE;
        st = a840_rt_buffer_create(_runtime, &bdesc, &surfBo);
    }
    if (outStatus) *outStatus = st;
    if (st != A840_RT_OK || !surfBo) return nil;

    A840MTLSurfaceBoBox *newBox = [[A840MTLSurfaceBoBox alloc] initWithOwner:self
                                                                      native:surfBo
                                                                   iosurface:iosurface
                                                                    writable:actualWritable
                                                                alignedAlloc:alignedAlloc
                                                                    cacheKey:cacheKey];
    if (!cacheKey) return newBox;

    A840MTLSurfaceBoBox *winner = newBox;
    A840MTLSurfaceBoBox *loserToRelease = nil;
    os_unfair_lock_lock(&_surfaceLock);
    if (!_tornDown) {
        A840MTLSurfaceBoBox *existing = _surfaceBoMap[cacheKey];
        if (existing && existing.native && (existing.writable || !explicitGpuWrite)) {
            if (existing.inIdleLru) {
                [_idleSurfaceLru removeObjectIdenticalTo:existing];
                existing.inIdleLru = NO;
                if (_idleSurfaceBytes >= existing.alignedAlloc) _idleSurfaceBytes -= existing.alignedAlloc;
                else _idleSurfaceBytes = 0u;
            }
            existing.activeUsers = existing.activeUsers + 1u;
            winner = existing;
            loserToRelease = newBox;
        } else {
            if (existing && existing.inIdleLru) {
                [_idleSurfaceLru removeObjectIdenticalTo:existing];
                existing.inIdleLru = NO;
                if (_idleSurfaceBytes >= existing.alignedAlloc) _idleSurfaceBytes -= existing.alignedAlloc;
                else _idleSurfaceBytes = 0u;
                loserToRelease = existing;
            }
            _surfaceBoMap[cacheKey] = newBox;
        }
    }
    os_unfair_lock_unlock(&_surfaceLock);
    if (loserToRelease) [loserToRelease releaseNativeNow];
    return winner;
}

- (void)releaseSurfaceBoBox:(A840MTLSurfaceBoBox *)box
{
    if (!box) return;
    NSMutableArray<A840MTLSurfaceBoBox *> *evicted = nil;
    BOOL releaseNow = NO;
    os_unfair_lock_lock(&_surfaceLock);
    if (box.activeUsers > 0u) {
        box.activeUsers = box.activeUsers - 1u;
    }
    if (box.activeUsers == 0u) {
        const BOOL isComp = (_processRole == A840_SYS_ROLE_RENDER_SERVER);
        const NSUInteger maxEntries = isComp ? kA840SurfaceIdleMaxEntries : 16u;
        const uint64_t maxSingle = isComp ? kA840SurfaceIdleMaxSingleBytes : (UINT64_C(16) << 20);
        const uint64_t maxTotal = isComp ? kA840SurfaceIdleMaxTotalBytes : (UINT64_C(32) << 20);
        const BOOL eligible = !_tornDown && box.coherentRo && box.cacheKey != nil &&
                              _surfaceBoMap[box.cacheKey] == box &&
                              box.alignedAlloc <= maxSingle;
        if (eligible) {
            box.inIdleLru = YES;
            box.idleSinceNs = a840DeviceNowNs();
            [_idleSurfaceLru addObject:box];
            _idleSurfaceBytes += box.alignedAlloc;
            while (_idleSurfaceLru.count > maxEntries ||
                   _idleSurfaceBytes > maxTotal) {
                A840MTLSurfaceBoBox *victim = _idleSurfaceLru[0];
                [_idleSurfaceLru removeObjectAtIndex:0u];
                victim.inIdleLru = NO;
                if (_idleSurfaceBytes >= victim.alignedAlloc) _idleSurfaceBytes -= victim.alignedAlloc;
                else _idleSurfaceBytes = 0u;
                if (victim.cacheKey && _surfaceBoMap[victim.cacheKey] == victim) {
                    [_surfaceBoMap removeObjectForKey:victim.cacheKey];
                }
                if (!evicted) evicted = [NSMutableArray new];
                [evicted addObject:victim];
            }
        } else {
            if (box.cacheKey && _surfaceBoMap[box.cacheKey] == box) {
                [_surfaceBoMap removeObjectForKey:box.cacheKey];
            }
            releaseNow = YES;
        }
    }
    os_unfair_lock_unlock(&_surfaceLock);
    for (A840MTLSurfaceBoBox *v in evicted) {
        [v releaseNativeNow];
    }
    if (releaseNow) {
        [box releaseNativeNow];
    }
}

- (void)surfaceIdleCacheStatsHits:(uint64_t *)hits
                           misses:(uint64_t *)misses
                      cachedBytes:(uint64_t *)cachedBytes
{
    if (hits) *hits = _surfaceIdleHits.load(std::memory_order_relaxed);
    if (misses) *misses = _surfaceIdleMisses.load(std::memory_order_relaxed);
    if (cachedBytes) {
        os_unfair_lock_lock(&_surfaceLock);
        *cachedBytes = _idleSurfaceBytes;
        os_unfair_lock_unlock(&_surfaceLock);
    }
}

- (void)recordFbBarrierEmitted:(BOOL)emitted
{
    if (emitted) _fbBarriersEmitted.fetch_add(1u, std::memory_order_relaxed);
    else _fbBarriersSkipped.fetch_add(1u, std::memory_order_relaxed);
}

- (void)fbBarrierStatsEmitted:(uint64_t *)emitted skipped:(uint64_t *)skipped
{
    if (emitted) *emitted = _fbBarriersEmitted.load(std::memory_order_relaxed);
    if (skipped) *skipped = _fbBarriersSkipped.load(std::memory_order_relaxed);
}

- (void)recordFusedRenderPass
{
    _fusedRenderPasses.fetch_add(1u, std::memory_order_relaxed);
}

- (void)recordFusedRejectTarget
{
    _fusedRejectTarget.fetch_add(1u, std::memory_order_relaxed);
}

- (void)recordFusedRejectAction
{
    _fusedRejectAction.fetch_add(1u, std::memory_order_relaxed);
}

- (void)recordFusedRejectFlush
{
    _fusedRejectFlush.fetch_add(1u, std::memory_order_relaxed);
}

- (uint64_t)fusedRenderPassCount
{
    return _fusedRenderPasses.load(std::memory_order_relaxed);
}

- (void)fusedRenderStatsOk:(uint64_t *)ok
              rejectTarget:(uint64_t *)tgt
              rejectAction:(uint64_t *)act
               rejectFlush:(uint64_t *)oth
{
    if (ok) *ok = _fusedRenderPasses.load(std::memory_order_relaxed);
    if (tgt) *tgt = _fusedRejectTarget.load(std::memory_order_relaxed);
    if (act) *act = _fusedRejectAction.load(std::memory_order_relaxed);
    if (oth) *oth = _fusedRejectFlush.load(std::memory_order_relaxed);
}

- (A840IokitWire *)wire { return _transport.wire; }
- (A840ProdRouter *)productionRouter { return &_prodRouter; }
- (A840SysFrontend *)systemFrontend { return _systemFrontend; }
- (A840SysDeviceCaps)systemCaps { return _systemCaps; }
- (A840SysProcRole)processRole { return _processRole; }
- (A840MTLScanoutBridge *)scanoutBridge { return _scanoutBridge; }
- (BOOL)isCallbackThread { return dispatch_get_specific(&callbackKey) == (__bridge void *)self; }

/* _MTLAddDevice invokes these four hooks during plugin registration on iOS 27.
 * Overriding them as empty prevents _MTLDevice from probing nonexistent Apple GPU tables and aborting. */
- (void)initLimits { a840FillBaseLimits(self); }
- (void)initFeatureQueries {}
- (void)initGPUFamilySupport {}
- (void)initWorkarounds {}

- (BOOL)respondsToSelector:(SEL)selector
{
    /* Inherited _MTLDevice targetDeviceInfo is NULL without Apple IOGPU. */
    if (selector == sel_registerName("targetDeviceInfo")) return NO;
    return [super respondsToSelector:selector];
}

- (NSString *)name { return @"Adreno 840"; }
- (NSString *)productName { return @"Adreno 840"; }
- (NSString *)vendorName { return @"Qualcomm"; }
A840_SAFE_UNRECOGNIZED_FALLBACK
- (void)doesNotRecognizeSelector:(SEL)selector
{
    a840diag::recordMissingSelector("A840MTLDevice", sel_getName(selector));
    [super doesNotRecognizeSelector:selector];
}
- (uint64_t)registryID { return _systemRegistryID ? _systemRegistryID : (_runtime ? _runtime->device_id : 0u); }
- (NSUInteger)maxBufferLength { return _runtime ? (NSUInteger)_runtime->transport_caps.max_bo_bytes : (256u * 1024u * 1024u); }
- (MTLSize)maxThreadsPerThreadgroup
{
    const NSUInteger limit = A840_LIMIT_THREADSIZE_BASE * A840_LIMIT_MAX_WAVES;
    return MTLSizeMake(limit, limit, limit);
}

- (id<MTLCommandQueue>)newCommandQueue { return [[A840MTLCommandQueue alloc] initWithOwner:self]; }
- (id<MTLFence>)newFence { return [[A840MTLFence alloc] initWithOwner:self]; }

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
    if (!length) return nil;
    const MTLStorageMode mode = (MTLStorageMode)((options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
    if (mode != MTLStorageModeShared && mode != MTLStorageModePrivate) {
        return nil;
    }
    uint32_t usage = A840_BUF_USAGE_READ | A840_BUF_USAGE_WRITE | A840_BUF_USAGE_SHADER;
    if (mode == MTLStorageModeShared) usage |= A840_BUF_USAGE_CPU_VISIBLE;
    const A840RtBufferDesc desc{length, 0, usage, false, nullptr};
    A840RtBuffer *buffer = nullptr;
    if (a840_rt_buffer_create(_runtime, &desc, &buffer) != A840_RT_OK)
        return nil;
    return [[A840MTLBuffer alloc] initWithOwner:self native:buffer options:options];
}

- (id<MTLBuffer>)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length
                           options:(MTLResourceOptions)options
{
    if (!bytes || !length) return nil;
    A840MTLBuffer *buffer = (A840MTLBuffer *)[self newBufferWithLength:length options:options];
    if (!buffer || a840_rt_buffer_write(buffer.native, 0, bytes, length) != A840_RT_OK) return nil;
    return buffer;
}

- (A840MTLTexture *)newNativeUbwcTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                            forScanout:(BOOL)forScanout
{
    if (!descriptor || !_systemFrontend || !descriptor.width || !descriptor.height) return nil;
    A840SysIOSurfaceDesc sdesc{};
    sdesc.mtl_pixel_format = (uint32_t)descriptor.pixelFormat;
    sdesc.width = (uint32_t)descriptor.width;
    sdesc.height = (uint32_t)descriptor.height;
    sdesc.usage_flags = A840_TEX_USAGE_SHADER_READ | A840_TEX_USAGE_SHADER_WRITE | A840_TEX_USAGE_RENDER_TARGET;
    sdesc.for_scanout = forScanout ? true : false;
    sdesc.request_ubwc6 = true;
    A840SysSurfaceHandle handle = A840_SYS_INVALID_HANDLE;
    A840SysSurfaceInfo info{};
    if (a840_sys_bind_iosurface(_systemFrontend, &sdesc, &handle, &info) != A840_SYS_OK) {
        return nil;
    }

    A840RtTextureDesc rtdesc{};
    rtdesc.mtl_pixel_format = (uint32_t)descriptor.pixelFormat;
    rtdesc.tex_type = A840_TEX_2D;
    rtdesc.width = (uint32_t)descriptor.width;
    rtdesc.height = (uint32_t)descriptor.height;
    rtdesc.depth = 1u;
    rtdesc.array_layers = 1u;
    rtdesc.mip_levels = 1u;
    rtdesc.samples = 1u;
    rtdesc.tile_mode = A840_TILE_LINEAR;
    rtdesc.usage_flags = A840_TEX_USAGE_SHADER_READ | A840_TEX_USAGE_SHADER_WRITE |
                         A840_TEX_USAGE_RENDER_TARGET | A840_TEX_USAGE_CPU_VISIBLE;
    A840RtTexture *rtTex = nullptr;
    if (a840_rt_texture_create(_runtime, &rtdesc, &rtTex) != A840_RT_OK) {
        (void)a840_sys_unbind_iosurface(_systemFrontend, handle);
        return nil;
    }
    return [[A840MTLTexture alloc] initWithOwner:self
                                          native:rtTex
                                      descriptor:descriptor
                                       iosurface:nullptr
                                           plane:0u
                                   surfaceHandle:handle];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
    if (!descriptor || !descriptor.width || !descriptor.height ||
        descriptor.width > UINT32_MAX || descriptor.height > UINT32_MAX) {
        return nil;
    }
    static std::atomic<uint32_t> sTexFailDiag{0u};
    if (!a840_sys_supports_sample_count((uint32_t)(descriptor.sampleCount ? descriptor.sampleCount : 1u))) {
        if (sTexFailDiag.fetch_add(1u, std::memory_order_relaxed) < 10u) {
            char msg[128] = {};
            snprintf(msg, sizeof(msg), "A840TEX fail %.12s msaa=%lu f=%lu %lux%lu",
                     getprogname() ?: "?", (unsigned long)descriptor.sampleCount,
                     (unsigned long)descriptor.pixelFormat,
                     (unsigned long)descriptor.width, (unsigned long)descriptor.height);
            a840diag::reportText(msg);
        }
        return nil;
    }
    if (descriptor.pixelFormat > UINT32_MAX) return nil;
    const uint32_t backingFmt = a840_canonical_backing_pixel_format((uint32_t)descriptor.pixelFormat);
    const A840FormatCaps *format = a840_format_caps_lookup(backingFmt);
    if (!format) {
        if (sTexFailDiag.fetch_add(1u, std::memory_order_relaxed) < 10u) {
            char msg[128] = {};
            snprintf(msg, sizeof(msg), "A840TEX fail %.12s nofmt f=%lu t=%lu %lux%lu",
                     getprogname() ?: "?", (unsigned long)descriptor.pixelFormat,
                     (unsigned long)descriptor.textureType,
                     (unsigned long)descriptor.width, (unsigned long)descriptor.height);
            a840diag::reportText(msg);
        }
        return nil;
    }

    const BOOL isMemoryless = (descriptor.storageMode == MTLStorageModeMemoryless);
    const BOOL isDepthStencil = ((format->flags & (A840_FORMAT_DEPTH | A840_FORMAT_STENCIL)) != 0u);
    if (isMemoryless) {
        A840UbwcTextureDesc mdesc{};
        mdesc.kind = A840_P3_TEX_MEMORYLESS;
        mdesc.storage_mode = A840_STORAGE_MEMORYLESS;
        mdesc.mtl_pixel_format = backingFmt;
        mdesc.width = (uint32_t)descriptor.width;
        mdesc.height = (uint32_t)descriptor.height;
        mdesc.array_layers = (uint32_t)(descriptor.arrayLength ? descriptor.arrayLength : 1u);
        mdesc.samples = (uint32_t)(descriptor.sampleCount ? descriptor.sampleCount : 1u);
        mdesc.tile_mode = A840_TILE_TILED;
        mdesc.usage_flags = A840_TEX_USAGE_RENDER_TARGET;
        A840UbwcTexture *memTex = nullptr;
        A840RtTexture *sysmemBacking = nullptr;
        A840RtTextureDesc rdesc{};
        rdesc.mtl_pixel_format = backingFmt;
        rdesc.tex_type = A840_TEX_2D;
        rdesc.width = mdesc.width;
        rdesc.height = mdesc.height;
        rdesc.depth = 1u;
        rdesc.array_layers = mdesc.array_layers;
        rdesc.mip_levels = 1u;
        rdesc.samples = mdesc.samples;
        rdesc.tile_mode = (isDepthStencil || rdesc.samples > 1u) ? A840_TILE_TILED : A840_TILE_LINEAR;
        rdesc.usage_flags = A840_TEX_USAGE_RENDER_TARGET | A840_TEX_USAGE_SHADER_READ;
        a840_fill_rt_swizzle_from_mtl(descriptor.swizzle, &rdesc.custom_swizzle, rdesc.swizzle);
        if (a840_ubwc_texture_create(_runtime, &mdesc, &memTex) != A840_RT_OK) return nil;
        if (a840_rt_texture_create(_runtime, &rdesc, &sysmemBacking) != A840_RT_OK) {
            sysmemBacking = nullptr;
        }
        return [[A840MTLTexture alloc] initWithOwner:self native:sysmemBacking
                                      memorylessUbwc:memTex descriptor:descriptor];
    }

    A840RtTextureDesc desc{};
    desc.mtl_pixel_format = backingFmt;
    switch (descriptor.textureType) {
    case MTLTextureType1D:
    case MTLTextureType1DArray: desc.tex_type = A840_TEX_1D; break;
    case MTLTextureTypeCube:
    case MTLTextureTypeCubeArray: desc.tex_type = A840_TEX_CUBE; break;
    case MTLTextureType3D: desc.tex_type = A840_TEX_3D; break;
    default: desc.tex_type = A840_TEX_2D; break;
    }
    desc.width = (uint32_t)descriptor.width;
    desc.height = (uint32_t)descriptor.height;
    desc.depth = (uint32_t)(descriptor.depth ? descriptor.depth : 1u);
    desc.array_layers = (uint32_t)(descriptor.arrayLength ? descriptor.arrayLength : 1u);
    if (desc.tex_type == A840_TEX_CUBE) desc.array_layers *= 6u;
    desc.mip_levels = (uint32_t)(descriptor.mipmapLevelCount ? descriptor.mipmapLevelCount : 1u);
    desc.samples = (uint32_t)(descriptor.sampleCount ? descriptor.sampleCount : 1u);
    desc.tile_mode = (isDepthStencil || desc.samples > 1u) ? A840_TILE_TILED : A840_TILE_LINEAR;
    desc.usage_flags = (descriptor.storageMode == MTLStorageModeShared) ? A840_TEX_USAGE_CPU_VISIBLE : 0u;
    if (descriptor.usage == MTLTextureUsageUnknown || (descriptor.usage & MTLTextureUsageShaderRead))
        desc.usage_flags |= A840_TEX_USAGE_SHADER_READ;
    if (descriptor.usage & MTLTextureUsageShaderWrite) desc.usage_flags |= A840_TEX_USAGE_SHADER_WRITE;
    if (descriptor.usage & MTLTextureUsageRenderTarget) desc.usage_flags |= A840_TEX_USAGE_RENDER_TARGET;
    a840_fill_rt_swizzle_from_mtl(descriptor.swizzle, &desc.custom_swizzle, desc.swizzle);

    A840RtTexture *texture = nullptr;
    const A840RtStatus status = a840_rt_texture_create(_runtime, &desc, &texture);
    if (status != A840_RT_OK) {
        if (sTexFailDiag.fetch_add(1u, std::memory_order_relaxed) < 10u) {
            char msg[128] = {};
            snprintf(msg, sizeof(msg), "A840TEX fail %.12s rt=%d f=%u t=%u %ux%ux%u s=%u",
                     getprogname() ?: "?", (int)status, desc.mtl_pixel_format, (unsigned)desc.tex_type,
                     desc.width, desc.height, desc.depth, desc.samples);
            a840diag::reportText(msg);
        }
        return nil;
    }
    return [[A840MTLTexture alloc] initWithOwner:self native:texture descriptor:descriptor];
}

- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor
{
    if (!descriptor) return nil;
    return [[A840MTLSamplerState alloc] initWithOwner:self descriptor:descriptor];
}

- (id<MTLLibrary>)newDefaultLibrary
{
    if ([_pipelineProvider respondsToSelector:@selector(defaultLibraryForDevice:)])
        return [_pipelineProvider defaultLibraryForDevice:self];
    return nil;
}

- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error
{
    if ([_pipelineProvider respondsToSelector:@selector(libraryWithURL:forDevice:error:)])
        return [_pipelineProvider libraryWithURL:url forDevice:self error:error];
    if (error) *error = a840_metal_error(A840_RT_UNSUPPORTED, @"No native Metal library provider");
    return nil;
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function
                                                            error:(NSError **)error
{
    if (!function) {
        if (error) *error = a840_metal_error(A840_RT_INVALID_ARG, @"Compute function is required");
        return nil;
    }
    A840RtComputePipelineDesc desc{};
    id plan;
    plan = [_pipelineProvider prepareCompute:function forDevice:self descriptor:&desc];
    A840MTLComputePipelineState *pipeline = [[A840MTLComputePipelineState alloc]
        initWithOwner:self function:function descriptor:&desc plan:plan];
    if (pipeline.nativeDescriptor) {
        a840diag::noteWkCps(true, function.name.UTF8String);
        return pipeline;
    }
    a840diag::noteWkCps(false, function.name.UTF8String);
    if (plan) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PIPE cs-nodesc %.40s", function.name.UTF8String ?: "?");
        a840diag::reportText(msg);
    }
    if (error) *error = a840_metal_error(A840_RT_UNSUPPORTED, @"Native compute pipeline compilation failed");
    return nil;
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                                             options:(MTLPipelineOption)options
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                               error:(NSError **)error
{
    if (reflection) *reflection = nil;
    if (!descriptor || !descriptor.computeFunction) {
        if (error) *error = a840_metal_error(A840_RT_INVALID_ARG, @"Compute descriptor missing function");
        return nil;
    }
    const BOOL wantRefl = reflection != nullptr &&
                          ((options & (MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo)) != 0u);
    if ([_pipelineProvider respondsToSelector:@selector(prepareComputeWithDescriptor:forDevice:descriptor:)]) {
        A840RtComputePipelineDesc desc{};
        id plan;
        plan = [_pipelineProvider prepareComputeWithDescriptor:descriptor forDevice:self descriptor:&desc];
        A840MTLComputePipelineState *pipeline = [[A840MTLComputePipelineState alloc]
            initWithOwner:self function:descriptor.computeFunction descriptor:&desc plan:plan];
        if (pipeline.nativeDescriptor) {
            if (wantRefl && [_pipelineProvider respondsToSelector:@selector(reflectComputeWithDescriptor:)]) {
                *reflection = [_pipelineProvider reflectComputeWithDescriptor:descriptor];
            }
            return pipeline;
        }
        if (plan) {
            char msg[128] = {};
            snprintf(msg, sizeof(msg), "A840PIPE cs-nodesc %.40s",
                     descriptor.computeFunction.name.UTF8String ?: "?");
            a840diag::reportText(msg);
        }
        if (error) *error = a840_metal_error(A840_RT_UNSUPPORTED, @"Native compute pipeline compilation failed");
        return nil;
    }
    id<MTLComputePipelineState> fallbackPso = [self newComputePipelineStateWithFunction:descriptor.computeFunction error:error];
    if (fallbackPso && wantRefl && [_pipelineProvider respondsToSelector:@selector(reflectComputeWithDescriptor:)]) {
        *reflection = [_pipelineProvider reflectComputeWithDescriptor:descriptor];
    }
    return fallbackPso;
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                                               error:(NSError **)error
{
    return [self newComputePipelineStateWithDescriptor:descriptor
                                               options:MTLPipelineOptionNone
                                            reflection:nil
                                                 error:error];
}

static inline dispatch_queue_t a840AsyncCompileQueueDev(void)
{
    /* NativeMetal PR #57 (bdaa1d5): run async compiles at caller's QoS, capped at USER_INITIATED. */
    qos_class_t qos = qos_class_self();
    if (qos == QOS_CLASS_UNSPECIFIED || qos == QOS_CLASS_USER_INTERACTIVE) {
        qos = QOS_CLASS_USER_INITIATED;
    }
    return dispatch_get_global_queue(qos, 0);
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                            completionHandler:(MTLNewComputePipelineStateCompletionHandler)completionHandler
{
    if (!completionHandler) return;
    MTLComputePipelineDescriptor *descCopy = [descriptor copy];
    dispatch_async(a840AsyncCompileQueueDev(), ^{
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [self newComputePipelineStateWithDescriptor:descCopy error:&err];
        completionHandler(pso, err);
    });
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                      options:(MTLPipelineOption)options
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)completionHandler
{
    if (!completionHandler) return;
    MTLComputePipelineDescriptor *descCopy = [descriptor copy];
    dispatch_async(a840AsyncCompileQueueDev(), ^{
        NSError *err = nil;
        MTLAutoreleasedComputePipelineReflection refl = nil;
        id<MTLComputePipelineState> pso = [self newComputePipelineStateWithDescriptor:descCopy
                                                                              options:options
                                                                           reflection:&refl
                                                                                error:&err];
        completionHandler(pso, refl, err);
    });
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)configuration
                                                            error:(NSError **)error
{
    if (!configuration) {
        if (error) *error = a840_metal_error(A840_RT_INVALID_ARG, @"Render pipeline descriptor is required");
        return nil;
    }
    A840RtGraphicsProgramDesc desc{};
    id plan;
    plan = [_pipelineProvider prepareRender:configuration forDevice:self descriptor:&desc];
    A840MTLRenderPipelineState *pipeline = [[A840MTLRenderPipelineState alloc]
        initWithOwner:self configuration:configuration descriptor:&desc plan:plan];
    const uint32_t wkC0Fmt = static_cast<uint32_t>(configuration.colorAttachments[0].pixelFormat);
    const uint32_t wkDFmt = static_cast<uint32_t>(configuration.depthAttachmentPixelFormat);
    const uint32_t wkSc = static_cast<uint32_t>(configuration.rasterSampleCount);
    uint32_t wkCc = 0u;
    for (NSUInteger ci = 0u; ci < 8u; ++ci) {
        if (configuration.colorAttachments[ci].pixelFormat != MTLPixelFormatInvalid) wkCc++;
    }
    if (pipeline.nativeDescriptor) {
        a840diag::noteWkRps(true,
                            configuration.vertexFunction.name.UTF8String,
                            configuration.fragmentFunction.name.UTF8String,
                            wkCc, wkSc, wkC0Fmt, wkDFmt);
        return pipeline;
    }
    a840diag::noteWkRps(false,
                        configuration.vertexFunction.name.UTF8String,
                        configuration.fragmentFunction.name.UTF8String,
                        wkCc, wkSc, wkC0Fmt, wkDFmt);
    if (plan) {
        a840diag::reportText("A840PIPE rps-nodesc");
    }
    if (error) *error = a840_metal_error(A840_RT_UNSUPPORTED, @"Native render pipeline compilation failed");
    return nil;
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                             error:(NSError **)error
{
    if (reflection) *reflection = nil;
    id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:descriptor error:error];
    if (pso && reflection &&
        ((options & (MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo)) != 0u) &&
        [_pipelineProvider respondsToSelector:@selector(reflectRenderWithDescriptor:)]) {
        *reflection = [_pipelineProvider reflectRenderWithDescriptor:descriptor];
    }
    return pso;
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                             error:(NSError **)error
{
    if (reflection) *reflection = nil;
    id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:function error:error];
    if (pso && reflection &&
        ((options & (MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo)) != 0u) &&
        [_pipelineProvider respondsToSelector:@selector(reflectComputeWithDescriptor:)]) {
        MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
        cd.computeFunction = function;
        *reflection = [_pipelineProvider reflectComputeWithDescriptor:cd];
    }
    return pso;
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function
                          completionHandler:(MTLNewComputePipelineStateCompletionHandler)completionHandler
{
    if (!completionHandler) return;
    dispatch_async(a840AsyncCompileQueueDev(), ^{
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:function error:&err];
        completionHandler(pso, err);
    });
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function
                                    options:(MTLPipelineOption)options
                          completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)completionHandler
{
    if (!completionHandler) return;
    dispatch_async(a840AsyncCompileQueueDev(), ^{
        NSError *err = nil;
        MTLAutoreleasedComputePipelineReflection refl = nil;
        id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:function
                                                                            options:options
                                                                         reflection:&refl
                                                                              error:&err];
        completionHandler(pso, refl, err);
    });
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completionHandler
{
    if (!completionHandler) return;
    MTLRenderPipelineDescriptor *descCopy = [descriptor copy];
    dispatch_async(a840AsyncCompileQueueDev(), ^{
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:descCopy error:&err];
        completionHandler(pso, err);
    });
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                     options:(MTLPipelineOption)options
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)completionHandler
{
    if (!completionHandler) return;
    MTLRenderPipelineDescriptor *descCopy = [descriptor copy];
    dispatch_async(a840AsyncCompileQueueDev(), ^{
        NSError *err = nil;
        MTLAutoreleasedRenderPipelineReflection refl = nil;
        id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:descCopy
                                                                            options:options
                                                                         reflection:&refl
                                                                              error:&err];
        completionHandler(pso, refl, err);
    });
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
                                                               options:(MTLPipelineOption)options
                                                            reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                                 error:(NSError **)error
{
    (void)options;
    char msg[128] = {};
    snprintf(msg, sizeof(msg), "A840PIPE tile %.40s", descriptor.tileFunction.name.UTF8String ?: "?");
    a840diag::reportText(msg);
    if (reflection) *reflection = nil;
    if (error) *error = a840_metal_error(A840_RT_UNSUPPORTED, @"Tile render pipelines not yet supported on Adreno 840");
    return nil;
}

- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
                                         options:(MTLPipelineOption)options
                               completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)completionHandler
{
    if (!completionHandler) return;
    NSError *err = nil;
    MTLAutoreleasedRenderPipelineReflection refl = nil;
    id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithTileDescriptor:descriptor
                                                                            options:options
                                                                         reflection:&refl
                                                                              error:&err];
    completionHandler(pso, refl, err);
}

- (id)newPipelineLibraryWithFilePath:(NSString *)filepath error:(NSError **)error
{
    if (error) {
        *error = a840_metal_error(A840_RT_UNSUPPORTED,
                                  [NSString stringWithFormat:@"No pipeline library on Adreno 840: %@", filepath.lastPathComponent ?: @""]);
    }
    return nil;
}

- (id)newResourceGroupFromResources:(const id __unsafe_unretained [])resources count:(NSUInteger)count
{
    A840MTLResourceGroup *group = [A840MTLResourceGroup new];
    NSMutableArray *held = [NSMutableArray arrayWithCapacity:count];
    for (NSUInteger i = 0u; i < count; ++i) {
        if (resources && resources[i]) [held addObject:resources[i]];
    }
    group.resources = held;
    return group;
}

- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)descriptor isHeapOrBufferBacked:(BOOL)isHeapOrBufferBacked
{
    (void)descriptor;
    (void)isHeapOrBufferBacked;
    return nil;
}

- (id<MTLTexture>)newTextureWithBytesNoCopy:(void *)bytes
                                     length:(NSUInteger)length
                                 descriptor:(MTLTextureDescriptor *)descriptor
                                deallocator:(void (^)(void *, NSUInteger))deallocator
{
    (void)bytes;
    (void)length;
    (void)descriptor;
    (void)deallocator;
    return nil;
}

- (NSUInteger)requiredLinearTextureBytesPerRowForDescriptor:(MTLTextureDescriptor *)descriptor
{
    if (!descriptor || descriptor.width == 0u || descriptor.pixelFormat > UINT32_MAX) return 0u;
    const A840FormatCaps *caps = a840_format_caps_lookup((uint32_t)descriptor.pixelFormat);
    if (!caps || caps->block_width == 0u) return 0u;
    const NSUInteger blocksX = (descriptor.width + caps->block_width - 1u) / caps->block_width;
    const NSUInteger elemBytes = (caps->flags & A840_FORMAT_SEPARATE_DEPTH_STENCIL_PLANES) ? 4u : (caps->block_bits / 8u);
    const NSUInteger raw = blocksX * elemBytes;
    return (raw + 63u) & ~(NSUInteger)63u;
}
@end
#pragma clang diagnostic pop

id<MTLDevice> a840_metal_create_device(mach_port_t connection, BOOL ownsConnection,
    void *reserved, id<A840MTLPipelineProvider> provider, NSError **error)
{
    if (reserved != nullptr) {
        (void)a840_prod_route_request_fallback(nullptr);
        if (error) *error = a840_metal_error(A840_RT_UNSUPPORTED,
                                             @"Non-native delegate injection is permanently forbidden");
        return nil;
    }
    A840IokitTransport *transport = [[A840IokitTransport alloc] initWithConnection:connection
        takesOwnership:ownsConnection error:error];
    if (!transport) return nil;
    return [[A840MTLDevice alloc] initWithTransport:transport
                                   pipelineProvider:provider error:error];
}
