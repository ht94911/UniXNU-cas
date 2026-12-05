/* SPDX-License-Identifier: MIT */
/* Apple SDK and arm64e linkage are qualified by Mac CI.
 * Wave 12 zero-fallback native resource wrappers: IOSurface, Heap aliasing,
 * Texture Views, Memoryless attachments, and probe006 sampler clamping. */
#import "A840MTLResource.h"
#import "A840MTLCommand.h"
#import "A840MTLHeapAndEvents.h"
#import "A840MTLDiagnostics.h"

#include <cmath>
#include <atomic>
#include <cstring>
#include "NativeMetalTranslate.h"

extern "C" void sys_dcache_flush(void *start, size_t length);

@protocol A840MTLPlanQuery <NSObject>
@optional
- (NSUInteger)imageblockCellBytes;
@end

static const uint8_t *a840B3a8Xr10Lut()
{
    static uint8_t lut[1024];
    static bool ready = false;
    if (!ready) {
        for (int c = 0; c < 1024; ++c) {
            int v = ((c - 384) * 255 + 255) / 510;
            if (c <= 384) v = 0;
            else if (c >= 894) v = 255;
            if (v < 0) v = 0;
            if (v > 255) v = 255;
            lut[c] = static_cast<uint8_t>(v);
        }
        ready = true;
    }
    return lut;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"

@implementation A840MTLAllocation {
    MTLResourceOptions _options;
    MTLPurgeableState _purgeableState;
    int32_t _inFlightCount;
    BOOL _pendingAliasable;
    os_unfair_lock _allocLock;
}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
@synthesize label = _label;

- (instancetype)initWithOwner:(A840MTLDevice *)owner options:(MTLResourceOptions)options
{
    if ((self = [super init])) {
        _owner = owner;
        _options = options;
        _purgeableState = MTLPurgeableStateNonVolatile;
        _allocLock = OS_UNFAIR_LOCK_INIT;
    }
    return self;
}

- (instancetype)initWithOwner:(A840MTLDevice *)owner
                         heap:(A840MTLHeap *)heap
                     subAlloc:(A840HeapSubAlloc *)subAlloc
                      options:(MTLResourceOptions)options
{
    if ((self = [self initWithOwner:owner options:options])) {
        _owningHeap = heap;
        _heapSubAlloc = subAlloc;
    }
    return self;
}

- (void)dealloc
{
    if (_heapSubAlloc) {
        os_unfair_lock_t lock = _owningHeap ? [_owningHeap heapLockPtr] : &_allocLock;
        os_unfair_lock_lock(lock);
        a840_heap_suballoc_release(_heapSubAlloc);
        _heapSubAlloc = nullptr;
        os_unfair_lock_unlock(lock);
    }
}

- (id<MTLDevice>)device { return _owner; }
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLStorageMode)storageMode
{
    return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
}
- (MTLCPUCacheMode)cpuCacheMode
{
    return (_options & MTLResourceCPUCacheModeWriteCombined) ? MTLCPUCacheModeWriteCombined : MTLCPUCacheModeDefaultCache;
}
- (MTLHazardTrackingMode)hazardTrackingMode
{
    return (_options & MTLResourceHazardTrackingModeUntracked) ? MTLHazardTrackingModeUntracked : MTLHazardTrackingModeTracked;
}
- (id<MTLHeap>)heap { return _owningHeap; }
- (NSUInteger)heapOffset { return _heapSubAlloc ? (NSUInteger)_heapSubAlloc->offset : 0u; }
- (BOOL)isAliasable
{
    if (!_heapSubAlloc) return NO;
    os_unfair_lock_t lock = _owningHeap ? [_owningHeap heapLockPtr] : &_allocLock;
    os_unfair_lock_lock(lock);
    const BOOL res = (_pendingAliasable || a840_heap_suballoc_is_aliasable(_heapSubAlloc)) ? YES : NO;
    os_unfair_lock_unlock(lock);
    return res;
}

- (void)retainInFlightUse
{
    if (!_heapSubAlloc) return;
    os_unfair_lock_t lock = _owningHeap ? [_owningHeap heapLockPtr] : &_allocLock;
    os_unfair_lock_lock(lock);
    _inFlightCount++;
    os_unfair_lock_unlock(lock);
}

- (void)releaseInFlightUse
{
    if (!_heapSubAlloc) return;
    os_unfair_lock_t lock = _owningHeap ? [_owningHeap heapLockPtr] : &_allocLock;
    os_unfair_lock_lock(lock);
    if (_inFlightCount > 0) _inFlightCount--;
    if (_inFlightCount == 0 && _pendingAliasable) {
        _pendingAliasable = NO;
        (void)a840_heap_suballoc_make_aliasable(_heapSubAlloc);
    }
    os_unfair_lock_unlock(lock);
}

- (void)makeAliasable
{
    if (!_heapSubAlloc) return;
    os_unfair_lock_t lock = _owningHeap ? [_owningHeap heapLockPtr] : &_allocLock;
    os_unfair_lock_lock(lock);
    if (_inFlightCount > 0) {
        _pendingAliasable = YES;
    } else {
        (void)a840_heap_suballoc_make_aliasable(_heapSubAlloc);
    }
    os_unfair_lock_unlock(lock);
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
    if (_owningHeap) {
        return [_owningHeap setPurgeableState:state];
    }
    const MTLPurgeableState prev = _purgeableState;
    if (state != MTLPurgeableStateKeepCurrent) {
        _purgeableState = state;
    }
    return prev;
}
- (uint64_t)protectionOptions { return 0u; }
- (int)setOwnerWithIdentity:(unsigned)identity
{
    (void)identity;
    return 46; /* KERN_NOT_SUPPORTED */
}
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (void)waitUntilComplete
{
    [A840MTLCommandBuffer waitForInFlightResource:self];
}
A840_SAFE_UNRECOGNIZED_FALLBACK
- (void)doesNotRecognizeSelector:(SEL)selector
{
    a840diag::recordMissingSelector(object_getClassName(self), sel_getName(selector));
    [super doesNotRecognizeSelector:selector];
}
@end

@implementation A840MTLBuffer {
    void *_noCopyPointer;
    void (^_deallocator)(void *, NSUInteger);
}

- (instancetype)initWithOwner:(A840MTLDevice *)owner native:(A840RtBuffer *)buffer
                      options:(MTLResourceOptions)options
{
    if ((self = [super initWithOwner:owner options:options])) _native = buffer;
    return self;
}

- (instancetype)initWithOwner:(A840MTLDevice *)owner
                       native:(A840RtBuffer *)buffer
                      options:(MTLResourceOptions)options
                noCopyPointer:(void *)noCopyPointer
                  deallocator:(void (^)(void *, NSUInteger))deallocator
{
    if ((self = [super initWithOwner:owner options:options])) {
        _native = buffer;
        _noCopyPointer = noCopyPointer;
        _deallocator = [deallocator copy];
    }
    return self;
}

- (instancetype)initWithOwner:(A840MTLDevice *)owner
                         heap:(A840MTLHeap *)heap
                     subAlloc:(A840HeapSubAlloc *)subAlloc
                      options:(MTLResourceOptions)options
{
    return [self initWithOwner:owner heap:heap subAlloc:subAlloc native:nullptr options:options];
}

- (instancetype)initWithOwner:(A840MTLDevice *)owner
                         heap:(A840MTLHeap *)heap
                     subAlloc:(A840HeapSubAlloc *)subAlloc
                       native:(A840RtBuffer *)buffer
                      options:(MTLResourceOptions)options
{
    if ((self = [super initWithOwner:owner heap:heap subAlloc:subAlloc options:options])) {
        _native = buffer;
    }
    return self;
}

- (void)dealloc
{
    const NSUInteger len = self.length;
    if (_native) {
        a840_rt_buffer_release(_native);
        _native = nullptr;
    }
    if (_deallocator && _noCopyPointer) {
        _deallocator(_noCopyPointer, len);
    }
}

- (NSUInteger)length
{
    if (_native) return (NSUInteger)_native->size_bytes;
    if (self.heapSubAlloc) return (NSUInteger)self.heapSubAlloc->size_bytes;
    return 0u;
}
- (NSUInteger)allocatedSize
{
    if (_native) return (NSUInteger)_native->alloc_bytes;
    if (self.heapSubAlloc) return (NSUInteger)self.heapSubAlloc->size_bytes;
    return 0u;
}
- (MTLGPUAddress)gpuAddress
{
    MTLGPUAddress va = 0u;
    if (_native) va = _native->gpu_va;
    else if (self.heapSubAlloc) va = self.heapSubAlloc->gpu_va;
    if (__builtin_expect(a840diag::isMapKitProcess(), 0)) {
        static std::atomic<uint32_t> sMkGaLog{0u};
        const uint32_t idx = sMkGaLog.fetch_add(1u, std::memory_order_relaxed);
        if (idx < 2u) {
            char msg[96] = {};
            snprintf(msg, sizeof(msg), "A840MK ga#%u va=%llx len=%lu",
                     idx, (unsigned long long)va, (unsigned long)self.length);
            a840diag::reportText(msg);
        }
    }
    return va;
}
- (void *)noCopyPointer { return _noCopyPointer; }
- (void *)contents
{
    if (_native) return _native->cpu_ptr;
    if (self.heapSubAlloc) return self.heapSubAlloc->cpu_ptr;
    return nullptr;
}
- (void)didModifyRange:(NSRange)range { (void)range; }
- (IOSurfaceRef)iosurface { return nullptr; }
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                    offset:(NSUInteger)offset
                               bytesPerRow:(NSUInteger)bytesPerRow
{
    if (!descriptor || !_native || !self.owner || !self.owner.runtime) return nil;
    if (descriptor.width == 0u || descriptor.height == 0u ||
        descriptor.width > UINT32_MAX || descriptor.height > UINT32_MAX ||
        bytesPerRow > UINT32_MAX) {
        return nil;
    }
    A840RtTextureDesc rtdesc{};
    rtdesc.mtl_pixel_format = a840_canonical_backing_pixel_format((uint32_t)descriptor.pixelFormat);
    rtdesc.tex_type = A840_TEX_2D;
    rtdesc.width = (uint32_t)descriptor.width;
    rtdesc.height = (uint32_t)descriptor.height;
    rtdesc.depth = 1u;
    rtdesc.array_layers = 1u;
    rtdesc.mip_levels = 1u;
    rtdesc.samples = 1u;
    rtdesc.tile_mode = A840_TILE_LINEAR;
    rtdesc.pitch_bytes = (uint32_t)bytesPerRow;
    rtdesc.usage_flags = A840_TEX_USAGE_SHADER_READ | A840_TEX_USAGE_CPU_VISIBLE;
    if (descriptor.usage & MTLTextureUsageShaderWrite) rtdesc.usage_flags |= A840_TEX_USAGE_SHADER_WRITE;
    if (descriptor.usage & MTLTextureUsageRenderTarget) rtdesc.usage_flags |= A840_TEX_USAGE_RENDER_TARGET;
    a840_fill_rt_swizzle_from_mtl(descriptor.swizzle, &rtdesc.custom_swizzle, rtdesc.swizzle);

    A840RtTexture *rtTex = nullptr;
    if (a840_rt_texture_create_on_buffer(self.owner.runtime, _native, (uint64_t)offset, &rtdesc, &rtTex) != A840_RT_OK) {
        return nil;
    }
    return [[A840MTLTexture alloc] initWithOwner:self.owner
                                          native:rtTex
                                      descriptor:descriptor
                                          buffer:self
                                    bufferOffset:offset
                               bufferBytesPerRow:bytesPerRow];
}
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                          offset:(NSUInteger)offset
                                     bytesPerRow:(NSUInteger)bytesPerRow
                                   bytesPerImage:(NSUInteger)bytesPerImage
{
    (void)bytesPerImage;
    return [self newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
}
@end

@implementation A840MTLTexture {
    MTLTextureDescriptor *_descriptor;
    IOSurfaceRef _iosurface;
    NSUInteger _iosurfacePlane;
    A840MTLTexture *_parentTexture;
    NSUInteger _parentRelativeLevel;
    NSUInteger _parentRelativeSlice;
    MTLPixelFormat _viewPixelFormat;
    MTLTextureType _viewTextureType;
    NSRange _viewLevelRange;
    NSRange _viewSliceRange;
    MTLTextureSwizzleChannels _swizzle;
    A840MTLBuffer *_backingBuffer;
    NSUInteger _bufferOffset;
    NSUInteger _bufferBytesPerRow;
    A840RtTexture *_iosurfaceNative;
    A840RtTexture *_b3a8Shadow;
    BOOL _isB3a8Plane0;
    size_t _b3a8Plane0Offset;
    size_t _b3a8Plane0Row;
    size_t _b3a8Plane1Offset;
    size_t _b3a8Plane1Row;
    uint32_t _lastB3a8Seed;
    BOOL _hasB3a8Seed;
    BOOL _isRowShadow;
    size_t _rowShadowPlaneOffset;
    size_t _rowShadowBytesPerRow;
    uint32_t _lastRowShadowSeed;
    BOOL _hasRowShadowSeed;
    BOOL _rowShadowGpuDirty;
    BOOL _isYcbcr2Plane;
    BOOL _isYcbcrGpuBacked;
    NSUInteger _iosurfaceRotation;
    BOOL _isRotatedSurface;
    size_t _rotatedPlaneOffset;
    size_t _rotatedRowBytes;
    uint32_t _rotatedStoredWidth;
    uint32_t _rotatedStoredHeight;
    BOOL _rotatedGpuDirtyFromSurface;
    uint32_t _ycbcrMtlFormat;
    uint32_t _ycbcrOsType;
    uint32_t _ycbcrMatrix;
    size_t _ycbcrLumaOffset;
    size_t _ycbcrLumaRow;
    size_t _ycbcrChromaOffset;
    size_t _ycbcrChromaRow;
    uint32_t _lastYcbcrSeed;
    uint64_t _lastYcbcrEpoch;
    BOOL _hasYcbcrConverted;
    os_unfair_lock _shadowLock;
}

- (instancetype)initWithOwner:(A840MTLDevice *)owner native:(A840RtTexture *)texture
                   descriptor:(MTLTextureDescriptor *)descriptor
{
    return [self initWithOwner:owner native:texture descriptor:descriptor
                     iosurface:nullptr plane:0u surfaceHandle:A840_SYS_INVALID_HANDLE];
}

static inline NSUInteger a840TextureTotalSlices(MTLTextureType t, NSUInteger arrayLength)
{
    const NSUInteger arr = arrayLength ? arrayLength : 1u;
    return (t == MTLTextureTypeCube || t == MTLTextureTypeCubeArray) ? (arr * 6u) : arr;
}

- (instancetype)initWithOwner:(A840MTLDevice *)owner
                       native:(A840RtTexture *)texture
                   descriptor:(MTLTextureDescriptor *)descriptor
                    iosurface:(IOSurfaceRef)iosurface
                        plane:(NSUInteger)plane
                surfaceHandle:(A840SysSurfaceHandle)surfaceHandle
{
    if ((self = [super initWithOwner:owner options:descriptor.resourceOptions])) {
        _native = texture;
        _iosurfaceNative = texture;
        _descriptor = [descriptor copy];
        _surfaceHandle = surfaceHandle;
        _iosurface = iosurface ? (IOSurfaceRef)CFRetain(iosurface) : nullptr;
        _iosurfacePlane = plane;
        _viewPixelFormat = descriptor.pixelFormat;
        _viewTextureType = descriptor.textureType;
        _viewLevelRange = NSMakeRange(0u, descriptor.mipmapLevelCount ?: 1u);
        _viewSliceRange = NSMakeRange(0u, a840TextureTotalSlices(_viewTextureType, descriptor.arrayLength));
        _swizzle = descriptor.swizzle;
        _shadowLock = OS_UNFAIR_LOCK_INIT;
    }
    return self;
}

- (instancetype)initWithOwner:(A840MTLDevice *)owner
               memorylessUbwc:(A840UbwcTexture *)memoryless
                   descriptor:(MTLTextureDescriptor *)descriptor
{
    return [self initWithOwner:owner native:nullptr memorylessUbwc:memoryless descriptor:descriptor];
}

- (instancetype)initWithOwner:(A840MTLDevice *)owner
                       native:(A840RtTexture *)texture
               memorylessUbwc:(A840UbwcTexture *)memoryless
                   descriptor:(MTLTextureDescriptor *)descriptor
{
    if ((self = [super initWithOwner:owner options:descriptor.resourceOptions])) {
        _native = texture;
        _memorylessNative = memoryless;
        _descriptor = [descriptor copy];
        _viewPixelFormat = descriptor.pixelFormat;
        _viewTextureType = descriptor.textureType;
        _viewLevelRange = NSMakeRange(0u, descriptor.mipmapLevelCount ?: 1u);
        _viewSliceRange = NSMakeRange(0u, a840TextureTotalSlices(_viewTextureType, descriptor.arrayLength));
        _swizzle = descriptor.swizzle;
    }
    return self;
}

- (instancetype)initWithOwner:(A840MTLDevice *)owner
                         heap:(A840MTLHeap *)heap
                     subAlloc:(A840HeapSubAlloc *)subAlloc
                   descriptor:(MTLTextureDescriptor *)descriptor
{
    return [self initWithOwner:owner heap:heap subAlloc:subAlloc native:nullptr descriptor:descriptor];
}

- (instancetype)initWithOwner:(A840MTLDevice *)owner
                         heap:(A840MTLHeap *)heap
                     subAlloc:(A840HeapSubAlloc *)subAlloc
                       native:(A840RtTexture *)texture
                   descriptor:(MTLTextureDescriptor *)descriptor
{
    if ((self = [super initWithOwner:owner heap:heap subAlloc:subAlloc options:descriptor.resourceOptions])) {
        _native = texture;
        _descriptor = [descriptor copy];
        _viewPixelFormat = descriptor.pixelFormat;
        _viewTextureType = descriptor.textureType;
        _viewLevelRange = NSMakeRange(0u, descriptor.mipmapLevelCount ?: 1u);
        _viewSliceRange = NSMakeRange(0u, a840TextureTotalSlices(_viewTextureType, descriptor.arrayLength));
        _swizzle = descriptor.swizzle;
    }
    return self;
}

- (instancetype)initWithOwner:(A840MTLDevice *)owner
                       native:(A840RtTexture *)texture
                   descriptor:(MTLTextureDescriptor *)descriptor
                       buffer:(A840MTLBuffer *)buffer
                 bufferOffset:(NSUInteger)bufferOffset
            bufferBytesPerRow:(NSUInteger)bufferBytesPerRow
{
    if ((self = [self initWithOwner:owner native:texture descriptor:descriptor
                          iosurface:nullptr plane:0u surfaceHandle:A840_SYS_INVALID_HANDLE])) {
        _backingBuffer = buffer;
        _bufferOffset = bufferOffset;
        _bufferBytesPerRow = bufferBytesPerRow;
    }
    return self;
}

static uint32_t a840MapSwizzleChannel(MTLTextureSwizzle ch, uint32_t fallback)
{
    switch (ch) {
    case MTLTextureSwizzleZero: return A840_SWIZZLE_ZERO;
    case MTLTextureSwizzleOne: return A840_SWIZZLE_ONE;
    case MTLTextureSwizzleRed: return A840_SWIZZLE_R;
    case MTLTextureSwizzleGreen: return A840_SWIZZLE_G;
    case MTLTextureSwizzleBlue: return A840_SWIZZLE_B;
    case MTLTextureSwizzleAlpha: return A840_SWIZZLE_A;
    default: return fallback;
    }
}

static uint32_t a840MapTextureType(MTLTextureType t)
{
    switch (t) {
    case MTLTextureType1D:
    case MTLTextureType1DArray: return A840_TEX_1D;
    case MTLTextureTypeCube:
    case MTLTextureTypeCubeArray: return A840_TEX_CUBE;
    case MTLTextureType3D: return A840_TEX_3D;
    default: return A840_TEX_2D;
    }
}

- (instancetype)initViewOfParent:(A840MTLTexture *)parent
                     pixelFormat:(MTLPixelFormat)pixelFormat
                     textureType:(MTLTextureType)textureType
                          levels:(NSRange)levelRange
                          slices:(NSRange)sliceRange
                         swizzle:(MTLTextureSwizzleChannels)swizzle
{
    if (!(self = [super initWithOwner:parent.owner options:parent.resourceOptions])) return nil;
    _parentTexture = parent;
    _shadowLock = OS_UNFAIR_LOCK_INIT;
    [parent syncCpuShadowIfNeeded];
    if (parent.native) {
        const uint32_t backingFmt = (parent.isYcbcr2Plane && pixelFormat == parent.pixelFormat)
            ? parent.native->mtl_pixel_format
            : a840_canonical_backing_pixel_format((uint32_t)pixelFormat);
        const uint32_t a840Type = a840MapTextureType(textureType);
        const uint32_t swz[4] = {
            a840MapSwizzleChannel(swizzle.red, A840_SWIZZLE_R),
            a840MapSwizzleChannel(swizzle.green, A840_SWIZZLE_G),
            a840MapSwizzleChannel(swizzle.blue, A840_SWIZZLE_B),
            a840MapSwizzleChannel(swizzle.alpha, A840_SWIZZLE_A),
        };
        const bool isDefaultSwz = (swz[0] == A840_SWIZZLE_R && swz[1] == A840_SWIZZLE_G &&
                                   swz[2] == A840_SWIZZLE_B && swz[3] == A840_SWIZZLE_A);
        A840RtTexture *viewTex = nullptr;
        if (a840_rt_texture_create_view(self.owner.runtime, parent.native, backingFmt, a840Type,
                                        (uint32_t)levelRange.location, (uint32_t)(levelRange.length ?: 1u),
                                        (uint32_t)sliceRange.location, (uint32_t)(sliceRange.length ?: 1u),
                                        !isDefaultSwz, swz, &viewTex) == A840_RT_OK && viewTex) {
            _native = viewTex;
        } else {
            _native = parent.native;
            a840_rt_texture_retain(_native);
        }
    }
    _descriptor = [parent->_descriptor copy];
    _iosurface = parent.iosurface ? (IOSurfaceRef)CFRetain(parent.iosurface) : nullptr;
    _iosurfacePlane = parent.iosurfacePlane;
    _surfaceHandle = A840_SYS_INVALID_HANDLE;
    auto composeMtlSwizCh = [](MTLTextureSwizzleChannels base, MTLTextureSwizzle ch) -> MTLTextureSwizzle {
        switch (ch) {
        case MTLTextureSwizzleRed:   return base.red;
        case MTLTextureSwizzleGreen: return base.green;
        case MTLTextureSwizzleBlue:  return base.blue;
        case MTLTextureSwizzleAlpha: return base.alpha;
        default: return ch;
        }
    };
    _viewPixelFormat = pixelFormat;
    _viewTextureType = textureType;
    _viewLevelRange = NSMakeRange(parent->_viewLevelRange.location + levelRange.location, levelRange.length);
    _viewSliceRange = NSMakeRange(parent->_viewSliceRange.location + sliceRange.location, sliceRange.length);
    _parentRelativeLevel = levelRange.location;
    _parentRelativeSlice = sliceRange.location;
    _swizzle = MTLTextureSwizzleChannelsMake(
        composeMtlSwizCh(parent->_swizzle, swizzle.red),
        composeMtlSwizCh(parent->_swizzle, swizzle.green),
        composeMtlSwizCh(parent->_swizzle, swizzle.blue),
        composeMtlSwizCh(parent->_swizzle, swizzle.alpha));
    return self;
}

- (void)dealloc
{
    if (_surfaceHandle != A840_SYS_INVALID_HANDLE && self.owner && self.owner.systemFrontend) {
        (void)a840_sys_unbind_iosurface(self.owner.systemFrontend, _surfaceHandle);
        _surfaceHandle = A840_SYS_INVALID_HANDLE;
    }
    if (_memorylessNative) {
        a840_ubwc_texture_destroy(_memorylessNative);
        _memorylessNative = nullptr;
    }
    A840RtTexture *orig = _iosurfaceNative ? _iosurfaceNative : _native;
    _native = nullptr;
    _iosurfaceNative = nullptr;
    if (_b3a8Shadow) {
        a840_rt_texture_release(_b3a8Shadow);
        _b3a8Shadow = nullptr;
    }
    if (orig) {
        if (_isYcbcr2Plane && _isYcbcrGpuBacked && !_parentTexture && self.owner) {
            [self.owner recyclePooledYcbcrTexture:orig];
        } else if (_isRotatedSurface && !_parentTexture && self.owner) {
            [self.owner recyclePooledRotatedTexture:orig];
        } else {
            a840_rt_texture_release(orig);
        }
    }
    if (_surfaceBoBox) {
        [self.owner releaseSurfaceBoBox:_surfaceBoBox];
        _surfaceBoBox = nil;
    }
    if (_iosurface) {
        CFRelease(_iosurface);
        _iosurface = nullptr;
    }
}

- (IOSurfaceRef)iosurface { return _iosurface; }
- (NSUInteger)iosurfacePlane { return _iosurfacePlane; }
static std::atomic<uint64_t> gA840YcbcrCommitEpoch{1u};

+ (void)bumpYcbcrCommitEpoch
{
    gA840YcbcrCommitEpoch.fetch_add(1u, std::memory_order_release);
}

- (NSUInteger)iosurfaceRotation { return _iosurfaceRotation; }
- (NSUInteger)rotation { return _parentTexture ? [_parentTexture rotation] : _iosurfaceRotation; }
- (BOOL)isRotatedSurface { return _isRotatedSurface && _surfaceBoBox != nil; }
- (size_t)rotatedPlaneOffset { return _rotatedPlaneOffset; }
- (size_t)rotatedRowBytes { return _rotatedRowBytes; }
- (uint32_t)rotatedStoredWidth { return _rotatedStoredWidth; }
- (uint32_t)rotatedStoredHeight { return _rotatedStoredHeight; }
- (BOOL)rotatedGpuDirtyFromSurface { return _rotatedGpuDirtyFromSurface; }
- (void)setRotatedGpuDirtyFromSurface:(BOOL)dirty { _rotatedGpuDirtyFromSurface = dirty; }

- (void)configureRotatedSurfaceRotation:(NSUInteger)rotation
                            planeOffset:(size_t)planeOffset
                               rowBytes:(size_t)rowBytes
                            storedWidth:(uint32_t)storedW
                           storedHeight:(uint32_t)storedH
{
    _iosurfaceRotation = rotation;
    _isRotatedSurface = (rotation >= 1u && rotation <= 4u);
    _rotatedPlaneOffset = planeOffset;
    _rotatedRowBytes = rowBytes;
    _rotatedStoredWidth = storedW;
    _rotatedStoredHeight = storedH;
    _rotatedGpuDirtyFromSurface = YES;
}

- (BOOL)isB3a8Plane0 { return _isB3a8Plane0; }
- (BOOL)isRowShadow { return _isRowShadow; }
- (BOOL)isYcbcr2Plane { return _isYcbcr2Plane; }
- (BOOL)isYcbcrGpuBacked { return _isYcbcrGpuBacked; }

- (void)configureB3a8Plane0Offset:(size_t)plane0Offset
                        plane0Row:(size_t)plane0Row
                     plane1Offset:(size_t)plane1Offset
                        plane1Row:(size_t)plane1Row
{
    _isB3a8Plane0 = YES;
    _b3a8Plane0Offset = plane0Offset;
    _b3a8Plane0Row = plane0Row;
    _b3a8Plane1Offset = plane1Offset;
    _b3a8Plane1Row = plane1Row;
    _hasB3a8Seed = NO;
    [self syncB3a8CpuContentIfNeeded];
}

- (void)configureRowShadowPlaneOffset:(size_t)planeOffset rowBytes:(size_t)rowBytes
{
    _isRowShadow = YES;
    _rowShadowPlaneOffset = planeOffset;
    _rowShadowBytesPerRow = rowBytes;
    _hasRowShadowSeed = NO;
    _rowShadowGpuDirty = NO;
    [self syncRowShadowIfNeeded];
}

- (void)syncRowShadowIfNeeded
{
    if (!_isRowShadow || !_iosurface || !_native || !_native->cpu_ptr || !_native->format_caps) return;
    const uint32_t seed = IOSurfaceGetSeed(_iosurface);
    os_unfair_lock_lock(&_shadowLock);
    if (_rowShadowGpuDirty || (_hasRowShadowSeed && seed == _lastRowShadowSeed)) {
        os_unfair_lock_unlock(&_shadowLock);
        return;
    }
    void *basePtr = IOSurfaceGetBaseAddress(_iosurface);
    const size_t allocSize = IOSurfaceGetAllocSize(_iosurface);
    const uint32_t w = _native->width;
    const uint32_t h = _native->height;
    const uint32_t bw = _native->format_caps->block_width ? _native->format_caps->block_width : 1u;
    const uint32_t bh = _native->format_caps->block_height ? _native->format_caps->block_height : 1u;
    const size_t blockBytes = _native->format_caps->block_bits / 8u;
    const size_t blocksX = ((size_t)w + bw - 1u) / bw;
    const size_t blocksY = ((size_t)h + bh - 1u) / bh;
    const size_t copyBytes = blocksX * blockBytes;
    const size_t srcRow = _rowShadowBytesPerRow ? _rowShadowBytesPerRow : copyBytes;
    const size_t dstRow = _native->pitch_bytes;
    if (basePtr && copyBytes > 0u && copyBytes <= srcRow && copyBytes <= dstRow &&
        blocksY > 0u &&
        _rowShadowPlaneOffset + (blocksY - 1u) * srcRow + copyBytes <= allocSize &&
        (blocksY - 1u) * dstRow + copyBytes <= _native->alloc_bytes) {
        const auto *src = static_cast<const uint8_t *>(basePtr) + _rowShadowPlaneOffset;
        auto *dst = static_cast<uint8_t *>(_native->cpu_ptr);
        for (size_t row = 0u; row < blocksY; ++row) {
            std::memcpy(dst + row * dstRow, src + row * srcRow, copyBytes);
        }
        _lastRowShadowSeed = seed;
        _hasRowShadowSeed = YES;
    }
    os_unfair_lock_unlock(&_shadowLock);
}

- (void)flushRowShadowToSurfaceIfNeeded
{
    if (_parentTexture) [_parentTexture flushRowShadowToSurfaceIfNeeded];
    if (!_isRowShadow || !_iosurface || !_native || !_native->cpu_ptr || !_native->format_caps) return;
    os_unfair_lock_lock(&_shadowLock);
    if (!_rowShadowGpuDirty) {
        os_unfair_lock_unlock(&_shadowLock);
        return;
    }
    void *basePtr = IOSurfaceGetBaseAddress(_iosurface);
    const size_t allocSize = IOSurfaceGetAllocSize(_iosurface);
    const uint32_t w = _native->width;
    const uint32_t h = _native->height;
    const uint32_t bw = _native->format_caps->block_width ? _native->format_caps->block_width : 1u;
    const uint32_t bh = _native->format_caps->block_height ? _native->format_caps->block_height : 1u;
    const size_t blockBytes = _native->format_caps->block_bits / 8u;
    const size_t blocksX = ((size_t)w + bw - 1u) / bw;
    const size_t blocksY = ((size_t)h + bh - 1u) / bh;
    const size_t copyBytes = blocksX * blockBytes;
    const size_t dstRow = _rowShadowBytesPerRow ? _rowShadowBytesPerRow : copyBytes;
    const size_t srcRow = _native->pitch_bytes;
    if (basePtr && copyBytes > 0u && copyBytes <= dstRow && copyBytes <= srcRow &&
        blocksY > 0u &&
        _rowShadowPlaneOffset + (blocksY - 1u) * dstRow + copyBytes <= allocSize &&
        (blocksY - 1u) * srcRow + copyBytes <= _native->alloc_bytes) {
        const auto *src = static_cast<const uint8_t *>(_native->cpu_ptr);
        auto *dst = static_cast<uint8_t *>(basePtr) + _rowShadowPlaneOffset;
        for (size_t row = 0u; row < blocksY; ++row) {
            std::memcpy(dst + row * dstRow, src + row * srcRow, copyBytes);
        }
        _lastRowShadowSeed = IOSurfaceGetSeed(_iosurface);
        _hasRowShadowSeed = YES;
    }
    _rowShadowGpuDirty = NO;
    os_unfair_lock_unlock(&_shadowLock);
}

- (void)markB3a8GpuWriteTarget
{
    if (!_isB3a8Plane0 || !_iosurfaceNative) return;
    os_unfair_lock_lock(&_shadowLock);
    _native = _iosurfaceNative;
    if (_iosurface) {
        _lastB3a8Seed = IOSurfaceGetSeed(_iosurface);
        _hasB3a8Seed = YES;
    }
    os_unfair_lock_unlock(&_shadowLock);
}

- (void)markGpuWriteTarget
{
    if (_parentTexture) [_parentTexture markGpuWriteTarget];
    if (_isB3a8Plane0) [self markB3a8GpuWriteTarget];
    if (_isRowShadow) {
        os_unfair_lock_lock(&_shadowLock);
        _rowShadowGpuDirty = YES;
        os_unfair_lock_unlock(&_shadowLock);
    }
}

- (void)configureYcbcr2PlaneFormat:(uint32_t)mtlFormat
                            ostype:(uint32_t)ostype
                        lumaOffset:(size_t)lumaOffset
                           lumaRow:(size_t)lumaRow
                      chromaOffset:(size_t)chromaOffset
                         chromaRow:(size_t)chromaRow
                            matrix:(uint32_t)matrix
                         gpuBacked:(BOOL)gpuBacked
{
    _isYcbcr2Plane = YES;
    _isYcbcrGpuBacked = gpuBacked;
    _ycbcrMtlFormat = mtlFormat;
    _ycbcrOsType = ostype;
    _ycbcrMatrix = matrix;
    _ycbcrLumaOffset = lumaOffset;
    _ycbcrLumaRow = lumaRow;
    _ycbcrChromaOffset = chromaOffset;
    _ycbcrChromaRow = chromaRow;
    _lastYcbcrSeed = 0u;
    _lastYcbcrEpoch = 0u;
    _hasYcbcrConverted = NO;
}

- (BOOL)claimYcbcrGpuConvertParams:(A840YcbcrGpuParams *)outParams
{
    if (!_isYcbcr2Plane || !_isYcbcrGpuBacked || !_iosurface || !_native || !self.surfaceBoBox || !self.surfaceBoBox.native) {
        return NO;
    }
    const uint32_t seed = IOSurfaceGetSeed(_iosurface);
    const uint64_t epoch = gA840YcbcrCommitEpoch.load(std::memory_order_acquire);
    os_unfair_lock_lock(&_shadowLock);
    if (_hasYcbcrConverted && seed == _lastYcbcrSeed && epoch == _lastYcbcrEpoch) {
        os_unfair_lock_unlock(&_shadowLock);
        return NO;
    }
    const uint32_t w = _native->width;
    const uint32_t h = _native->height;
    if (!w || !h || !_ycbcrLumaRow || !_ycbcrChromaRow) {
        os_unfair_lock_unlock(&_shadowLock);
        return NO;
    }
    const uint32_t f = _ycbcrMtlFormat;
    const bool isCodes = (f >= 540u && f <= 548u);
    const bool isSrgb = (f >= 520u && f <= 530u);
    const bool is10Bit = (f >= 505u && f <= 510u) || (f >= 525u && f <= 530u) || (f >= 543u && f <= 548u);
    const bool isPacked10 = (f >= 508u && f <= 510u) || (f >= 528u && f <= 530u) || (f >= 546u && f <= 548u);
    const uint32_t bitsMode = !is10Bit ? 0u : (isPacked10 ? 2u : 1u);
    uint32_t sub = 0u;
    if (f == 502u || f == 506u || f == 509u || f == 522u || f == 526u || f == 529u ||
        f == 541u || f == 544u || f == 547u) {
        sub = 1u;
    } else if (f == 503u || f == 507u || f == 510u || f == 523u || f == 527u || f == 530u ||
               f == 542u || f == 545u || f == 548u) {
        sub = 2u;
    }
    const uint32_t chromaW = (sub == 2u) ? w : ((w + 1u) >> 1u);
    const uint32_t chromaH = (sub == 0u) ? ((h + 1u) >> 1u) : h;
    const uint32_t os = _ycbcrOsType;
    const bool isFull =
        os == 0x34323066u || os == 0x34323266u || os == 0x34343466u ||
        os == 0x78663230u || os == 0x78663232u || os == 0x78663434u ||
        os == 0x70663230u || os == 0x70663232u || os == 0x70663434u ||
        os == 0x26663230u || os == 0x26663232u || os == 0x26663434u;
    const uint32_t outputCode = isCodes ? 2u : (isSrgb ? 1u : 0u);
    int32_t kb_r, kr_r, kb_g, kr_g, kb_b, kr_b;
    if (_ycbcrMatrix == 1u) {
        if (isFull) { kb_r = -1; kr_r = 12900; kb_g = -1534; kr_g = -3835; kb_b = 15201; kr_b = 1; }
        else        { kb_r = -1; kr_r = 14743; kb_g = -1753; kr_g = -4383; kb_b = 17373; kr_b = 1; }
    } else if (_ycbcrMatrix == 2u) {
        if (isFull) { kb_r = 0;  kr_r = 12080; kb_g = -1348; kr_g = -4680; kb_b = 15412; kr_b = -1; }
        else        { kb_r = 0;  kr_r = 13806; kb_g = -1540; kr_g = -5349; kb_b = 17614; kr_b = -1; }
    } else {
        if (isFull) { kb_r = -8; kr_r = 11483; kb_g = -2816; kr_g = -5850; kb_b = 14518; kr_b = 8; }
        else        { kb_r = -9; kr_r = 13123; kb_g = -3218; kr_g = -6686; kb_b = 16591; kr_b = 9; }
    }
    if (outParams) {
        outParams->width = w;
        outParams->height = h;
        outParams->luma_offset = (uint32_t)_ycbcrLumaOffset;
        outParams->luma_row_bytes = (uint32_t)_ycbcrLumaRow;
        outParams->chroma_offset = (uint32_t)_ycbcrChromaOffset;
        outParams->chroma_row_bytes = (uint32_t)_ycbcrChromaRow;
        outParams->chroma_w = chromaW;
        outParams->chroma_h = chromaH;
        outParams->flags = bitsMode | (sub << 2u) | ((isFull ? 1u : 0u) << 4u) | (outputCode << 5u);
        outParams->kb_r = kb_r;
        outParams->kr_r = kr_r;
        outParams->kb_g = kb_g;
        outParams->kr_g = kr_g;
        outParams->kb_b = kb_b;
        outParams->kr_b = kr_b;
        outParams->pad = 0u;
    }
    _lastYcbcrSeed = seed;
    _lastYcbcrEpoch = epoch;
    _hasYcbcrConverted = YES;
    os_unfair_lock_unlock(&_shadowLock);
    return YES;
}

static inline uint32_t a840YcbcrReadCode(const uint8_t *row, uint32_t idx, uint32_t bitsMode)
{
    if (bitsMode == 0u) return row[idx];
    if (bitsMode == 1u) {
        const size_t off = (size_t)idx * 2u;
        const uint32_t v = (uint32_t)row[off] | ((uint32_t)row[off + 1u] << 8u);
        return v >> 6u;
    }
    const size_t wOff = ((size_t)(idx / 3u)) * 4u;
    const uint32_t word = (uint32_t)row[wOff] | ((uint32_t)row[wOff + 1u] << 8u) |
                          ((uint32_t)row[wOff + 2u] << 16u) | ((uint32_t)row[wOff + 3u] << 24u);
    return (word >> ((idx % 3u) * 10u)) & 0x3FFu;
}

static inline uint32_t a840ClampU8(int32_t v)
{
    return (v <= 0) ? 0u : ((v >= 255) ? 255u : (uint32_t)v);
}

- (void)syncYcbcr2PlaneIfNeeded
{
    if (!_isYcbcr2Plane || !_iosurface || !_native || !_native->cpu_ptr) return;
    const uint32_t seed = IOSurfaceGetSeed(_iosurface);
    const uint64_t epoch = gA840YcbcrCommitEpoch.load(std::memory_order_acquire);
    os_unfair_lock_lock(&_shadowLock);
    if (_hasYcbcrConverted && seed == _lastYcbcrSeed && epoch == _lastYcbcrEpoch) {
        os_unfair_lock_unlock(&_shadowLock);
        return;
    }
    void *basePtr = IOSurfaceGetBaseAddress(_iosurface);
    const size_t allocSize = IOSurfaceGetAllocSize(_iosurface);
    const uint32_t w = _native->width;
    const uint32_t h = _native->height;
    const uint32_t dstPitch = _native->pitch_bytes;
    if (!basePtr || !w || !h || !_ycbcrLumaRow || !_ycbcrChromaRow ||
        _ycbcrLumaOffset >= allocSize || _ycbcrChromaOffset >= allocSize) {
        os_unfair_lock_unlock(&_shadowLock);
        return;
    }

    const uint32_t f = _ycbcrMtlFormat;
    const bool isCodes = (f >= 540u && f <= 548u);
    const bool is10Bit = (f >= 505u && f <= 510u) || (f >= 525u && f <= 530u) || (f >= 543u && f <= 548u);
    const bool isPacked10 = (f >= 508u && f <= 510u) || (f >= 528u && f <= 530u) || (f >= 546u && f <= 548u);
    const uint32_t bitsMode = !is10Bit ? 0u : (isPacked10 ? 2u : 1u);
    /* Subsampling: 0 = 4:2:0, 1 = 4:2:2, 2 = 4:4:4 */
    uint32_t sub = 0u;
    if (f == 502u || f == 506u || f == 509u || f == 522u || f == 526u || f == 529u ||
        f == 541u || f == 544u || f == 547u) {
        sub = 1u;
    } else if (f == 503u || f == 507u || f == 510u || f == 523u || f == 527u || f == 530u ||
               f == 542u || f == 545u || f == 548u) {
        sub = 2u;
    }
    const uint32_t chromaW = (sub == 2u) ? w : ((w + 1u) >> 1u);
    const uint32_t chromaH = (sub == 0u) ? ((h + 1u) >> 1u) : h;
    const size_t lumaUsed = (bitsMode == 0u) ? (size_t)w : ((bitsMode == 1u) ? (size_t)w * 2u : (((size_t)w + 2u) / 3u) * 4u);
    const size_t chromaCodes = (size_t)chromaW * 2u;
    const size_t chromaUsed = (bitsMode == 0u) ? chromaCodes : ((bitsMode == 1u) ? chromaCodes * 2u : ((chromaCodes + 2u) / 3u) * 4u);
    const size_t lumaSpan = ((size_t)h - 1u) * _ycbcrLumaRow + lumaUsed;
    const size_t chromaSpan = ((size_t)chromaH - 1u) * _ycbcrChromaRow + chromaUsed;
    if (_ycbcrLumaOffset + lumaSpan > allocSize || _ycbcrChromaOffset + chromaSpan > allocSize ||
        (size_t)h * dstPitch > _native->alloc_bytes) {
        os_unfair_lock_unlock(&_shadowLock);
        return;
    }

    auto *lumaBase = static_cast<uint8_t *>(basePtr) + _ycbcrLumaOffset;
    auto *chromaBase = static_cast<uint8_t *>(basePtr) + _ycbcrChromaOffset;
    /* Coherent readback of GPU-written IOSurface planes from cameracaptured/VideoToolbox. */
    sys_dcache_flush(lumaBase, lumaSpan);
    sys_dcache_flush(chromaBase, chromaSpan);

    auto *dstBase = static_cast<uint8_t *>(_native->cpu_ptr);

    /* Full range CoreVideo OSTypes: 420f/422f/444f/xf20/xf22/xf44/pf20/pf22/pf44/&f20/&f22/&f44 */
    const uint32_t os = _ycbcrOsType;
    const bool isFull =
        os == 0x34323066u || os == 0x34323266u || os == 0x34343466u ||
        os == 0x78663230u || os == 0x78663232u || os == 0x78663434u ||
        os == 0x70663230u || os == 0x70663232u || os == 0x70663434u ||
        os == 0x26663230u || os == 0x26663232u || os == 0x26663434u;
    /* Exact fixed-point coefficients from upstream NativeMetalYCbCr.rs (scaled for 10-bit inputs). */
    int32_t kb_r, kr_r, kb_g, kr_g, kb_b, kr_b;
    if (_ycbcrMatrix == 1u) { /* BT.709 */
        if (isFull) { kb_r = -1; kr_r = 12900; kb_g = -1534; kr_g = -3835; kb_b = 15201; kr_b = 1; }
        else        { kb_r = -1; kr_r = 14743; kb_g = -1753; kr_g = -4383; kb_b = 17373; kr_b = 1; }
    } else if (_ycbcrMatrix == 2u) { /* BT.2020 */
        if (isFull) { kb_r = 0;  kr_r = 12080; kb_g = -1348; kr_g = -4680; kb_b = 15412; kr_b = -1; }
        else        { kb_r = 0;  kr_r = 13806; kb_g = -1540; kr_g = -5349; kb_b = 17614; kr_b = -1; }
    } else { /* BT.601 */
        if (isFull) { kb_r = -8; kr_r = 11483; kb_g = -2816; kr_g = -5850; kb_b = 14518; kr_b = 8; }
        else        { kb_r = -9; kr_r = 13123; kb_g = -3218; kr_g = -6686; kb_b = 16591; kr_b = 9; }
    }

    if (bitsMode == 0u && sub == 0u && isCodes) {
        /* Fast path for f=540 (MTLPixelFormatRGB8_420_2P): RGBA8 = (Cr, Y, Cb, 255). */
        for (uint32_t y = 0u; y < h; ++y) {
            const uint8_t *yRow = lumaBase + (size_t)y * _ycbcrLumaRow;
            const uint8_t *uvRow = chromaBase + (size_t)(y >> 1u) * _ycbcrChromaRow;
            auto *dst = reinterpret_cast<uint32_t *>(dstBase + (size_t)y * dstPitch);
            uint32_t x = 0u;
            for (; x + 1u < w; x += 2u) {
                const uint32_t cb = uvRow[x];
                const uint32_t cr = uvRow[x + 1u];
                const uint32_t baseChroma = cr | (cb << 16u) | 0xFF000000u;
                dst[x]      = baseChroma | ((uint32_t)yRow[x] << 8u);
                dst[x + 1u] = baseChroma | ((uint32_t)yRow[x + 1u] << 8u);
            }
            if (x < w) {
                const uint32_t cx = (x >> 1u) < chromaW ? (x >> 1u) : (chromaW - 1u);
                const uint32_t cb = uvRow[cx * 2u];
                const uint32_t cr = uvRow[cx * 2u + 1u];
                dst[x] = cr | ((uint32_t)yRow[x] << 8u) | (cb << 16u) | 0xFF000000u;
            }
        }
    } else if (bitsMode == 0u && sub == 0u && !isCodes) {
        /* Fast path for f=500/520 (YCBCR8_420_2P / _sRGB): integer YCbCr->RGBA8. */
        for (uint32_t y = 0u; y < h; ++y) {
            const uint8_t *yRow = lumaBase + (size_t)y * _ycbcrLumaRow;
            const uint8_t *uvRow = chromaBase + (size_t)(y >> 1u) * _ycbcrChromaRow;
            auto *dst = reinterpret_cast<uint32_t *>(dstBase + (size_t)y * dstPitch);
            for (uint32_t x = 0u; x < w; ++x) {
                const uint32_t y8 = yRow[x];
                const uint32_t cx = (x >> 1u) < chromaW ? (x >> 1u) : (chromaW - 1u);
                const int32_t cb_s = ((int32_t)uvRow[cx * 2u] << 2) - 512;
                const int32_t cr_s = ((int32_t)uvRow[cx * 2u + 1u] << 2) - 512;
                const int32_t luma = isFull
                    ? (int32_t)(256u * ((y8 * 32768u + 127u) / 255u))
                    : (9576 * (((int32_t)y8 << 2) - 64));
                const uint32_t r = a840ClampU8((luma + kb_r * cb_s + kr_r * cr_s + 16384) >> 15);
                const uint32_t g = a840ClampU8((luma + kb_g * cb_s + kr_g * cr_s + 16384) >> 15);
                const uint32_t b = a840ClampU8((luma + kb_b * cb_s + kr_b * cr_s + 16384) >> 15);
                dst[x] = r | (g << 8u) | (b << 16u) | 0xFF000000u;
            }
        }
    } else {
        /* General path: 8-bit 4:2:2/4:4:4 and 10-bit unpacked/packed YCbCr / RGB420. */
        const uint32_t bits = (bitsMode == 0u) ? 8u : 10u;
        const uint32_t maxCode = (1u << bits) - 1u;
        const uint32_t up = 10u - bits;
        const uint32_t shiftOut = bits - 8u;
        for (uint32_t y = 0u; y < h; ++y) {
            const uint8_t *yRow = lumaBase + (size_t)y * _ycbcrLumaRow;
            const uint32_t cy = (sub == 0u) ? ((y >> 1u) < chromaH ? (y >> 1u) : (chromaH - 1u)) : y;
            const uint8_t *uvRow = chromaBase + (size_t)cy * _ycbcrChromaRow;
            auto *dst = reinterpret_cast<uint32_t *>(dstBase + (size_t)y * dstPitch);
            for (uint32_t x = 0u; x < w; ++x) {
                const uint32_t yc = a840YcbcrReadCode(yRow, x, bitsMode);
                const uint32_t cx = (sub == 2u) ? x : (((x >> 1u) < chromaW) ? (x >> 1u) : (chromaW - 1u));
                const uint32_t cb = a840YcbcrReadCode(uvRow, cx * 2u, bitsMode);
                const uint32_t cr = a840YcbcrReadCode(uvRow, cx * 2u + 1u, bitsMode);
                if (isCodes) {
                    dst[x] = ((cr >> shiftOut) & 0xFFu) |
                             (((yc >> shiftOut) & 0xFFu) << 8u) |
                             (((cb >> shiftOut) & 0xFFu) << 16u) | 0xFF000000u;
                } else {
                    const int32_t luma = isFull
                        ? (int32_t)(256u * ((yc * 32768u + (maxCode >> 1u)) / maxCode))
                        : (9576 * ((int32_t)(yc << up) - 64));
                    const int32_t cb_s = (int32_t)(cb << up) - 512;
                    const int32_t cr_s = (int32_t)(cr << up) - 512;
                    const uint32_t r = a840ClampU8((luma + kb_r * cb_s + kr_r * cr_s + 16384) >> 15);
                    const uint32_t g = a840ClampU8((luma + kb_g * cb_s + kr_g * cr_s + 16384) >> 15);
                    const uint32_t b = a840ClampU8((luma + kb_b * cb_s + kr_b * cr_s + 16384) >> 15);
                    dst[x] = r | (g << 8u) | (b << 16u) | 0xFF000000u;
                }
            }
        }
    }
    _lastYcbcrSeed = seed;
    _lastYcbcrEpoch = epoch;
    _hasYcbcrConverted = YES;
    os_unfair_lock_unlock(&_shadowLock);
}

- (void)syncCpuShadowIfNeeded
{
    if (_parentTexture) [_parentTexture syncCpuShadowIfNeeded];
    if (_isB3a8Plane0) [self syncB3a8CpuContentIfNeeded];
    if (_isYcbcr2Plane && !_isYcbcrGpuBacked) [self syncYcbcr2PlaneIfNeeded];
    if (_isRowShadow) [self syncRowShadowIfNeeded];
}

- (void)syncB3a8CpuContentIfNeeded
{
    if (!_isB3a8Plane0 || !_iosurface || !_iosurfaceNative) return;
    const uint32_t seed = IOSurfaceGetSeed(_iosurface);
    os_unfair_lock_lock(&_shadowLock);
    if (_hasB3a8Seed && seed == _lastB3a8Seed) {
        os_unfair_lock_unlock(&_shadowLock);
        return;
    }
    os_unfair_lock_unlock(&_shadowLock);
    void *basePtr = IOSurfaceGetBaseAddress(_iosurface);
    const size_t allocSize = IOSurfaceGetAllocSize(_iosurface);
    const uint32_t w = _iosurfaceNative->width;
    const uint32_t h = _iosurfaceNative->height;
    if (!basePtr || !w || !h ||
        _b3a8Plane0Offset + (size_t)h * _b3a8Plane0Row > allocSize ||
        _b3a8Plane1Offset + (size_t)h * _b3a8Plane1Row > allocSize) {
        return;
    }
    sys_dcache_flush(basePtr, allocSize);
    const auto *p0Base = static_cast<const uint8_t *>(basePtr) + _b3a8Plane0Offset;
    const auto *p1Base = static_cast<const uint8_t *>(basePtr) + _b3a8Plane1Offset;
    /* Distinguish CPU/CoreGraphics 10-bit BGR10_XR + A8 (Plane 1 non-zero AND Plane 0
     * bits 30..31 always 0) from Metal GPU-rendered BGRA8 (Plane 1 untouched = all 0). */
    uint32_t p1NonZero = 0u;
    uint32_t p0HighBits = 0u;
    const uint32_t stepY = h > 16u ? (h / 16u) : 1u;
    const uint32_t stepX = w > 16u ? (w / 16u) : 1u;
    for (uint32_t y = 0u; y < h; y += stepY) {
        const auto *row0 = reinterpret_cast<const uint32_t *>(p0Base + (size_t)y * _b3a8Plane0Row);
        const uint8_t *row1 = p1Base + (size_t)y * _b3a8Plane1Row;
        for (uint32_t x = 0u; x < w; x += stepX) {
            if (row1[x] != 0u) p1NonZero++;
            if ((row0[x] & 0xc0000000u) != 0u) p0HighBits++;
        }
    }
    os_unfair_lock_lock(&_shadowLock);
    if (p1NonZero == 0u || p0HighBits > 0u) {
        _native = _iosurfaceNative;
        _lastB3a8Seed = seed;
        _hasB3a8Seed = YES;
        os_unfair_lock_unlock(&_shadowLock);
        return;
    }
    if (!_b3a8Shadow) {
        A840RtTextureDesc sdesc{};
        sdesc.mtl_pixel_format = _iosurfaceNative->mtl_pixel_format;
        sdesc.tex_type = A840_TEX_2D;
        sdesc.width = w;
        sdesc.height = h;
        sdesc.depth = 1u;
        sdesc.array_layers = 1u;
        sdesc.mip_levels = 1u;
        sdesc.samples = 1u;
        sdesc.tile_mode = A840_TILE_LINEAR;
        sdesc.usage_flags = A840_TEX_USAGE_SHADER_READ | A840_TEX_USAGE_CPU_VISIBLE;
        if (a840_rt_texture_create(self.owner.runtime, &sdesc, &_b3a8Shadow) != A840_RT_OK ||
            !_b3a8Shadow || !_b3a8Shadow->cpu_ptr) {
            if (_b3a8Shadow) { a840_rt_texture_release(_b3a8Shadow); _b3a8Shadow = nullptr; }
            os_unfair_lock_unlock(&_shadowLock);
            return;
        }
    }
    const uint8_t *lut = a840B3a8Xr10Lut();
    auto *dstBase = static_cast<uint8_t *>(_b3a8Shadow->cpu_ptr);
    const uint32_t dstPitch = _b3a8Shadow->pitch_bytes;
    for (uint32_t y = 0u; y < h; ++y) {
        const auto *src0 = reinterpret_cast<const uint32_t *>(p0Base + (size_t)y * _b3a8Plane0Row);
        const uint8_t *src1 = p1Base + (size_t)y * _b3a8Plane1Row;
        auto *dst = reinterpret_cast<uint32_t *>(dstBase + (size_t)y * dstPitch);
        for (uint32_t x = 0u; x < w; ++x) {
            const uint32_t p = src0[x];
            const uint32_t b = lut[p & 0x3ffu];
            const uint32_t g = lut[(p >> 10u) & 0x3ffu];
            const uint32_t r = lut[(p >> 20u) & 0x3ffu];
            const uint32_t a = src1[x];
            dst[x] = b | (g << 8u) | (r << 16u) | (a << 24u);
        }
    }
    _native = _b3a8Shadow;
    _lastB3a8Seed = seed;
    _hasB3a8Seed = YES;
    os_unfair_lock_unlock(&_shadowLock);
}
- (MTLTextureType)textureType { return _viewTextureType; }
- (MTLPixelFormat)pixelFormat { return _viewPixelFormat; }
- (NSUInteger)width
{
    const NSUInteger shifted = _descriptor.width >> _parentRelativeLevel;
    return shifted ? shifted : 1u;
}
- (NSUInteger)height
{
    const NSUInteger shifted = _descriptor.height >> _parentRelativeLevel;
    return shifted ? shifted : 1u;
}
- (NSUInteger)depth { return _descriptor.depth ?: 1u; }
- (NSUInteger)mipmapLevelCount { return _viewLevelRange.length ?: 1u; }
- (NSUInteger)sampleCount { return _descriptor.sampleCount ?: 1u; }
- (NSUInteger)arrayLength
{
    const NSUInteger slices = _viewSliceRange.length ?: 1u;
    if (_viewTextureType == MTLTextureTypeCube || _viewTextureType == MTLTextureTypeCubeArray) {
        return (slices >= 6u) ? (slices / 6u) : 1u;
    }
    return slices;
}
- (NSUInteger)allocatedSize
{
    if (_native) return (NSUInteger)_native->alloc_bytes;
    if (self.heapSubAlloc) return (NSUInteger)self.heapSubAlloc->size_bytes;
    return 0u;
}
- (MTLTextureUsage)usage { return _descriptor.usage; }
- (MTLStorageMode)storageMode { return _descriptor.storageMode; }
- (BOOL)isFramebufferOnly { return NO; }
- (BOOL)isCompressed { return (_native && _native->format_caps && _native->format_caps->block_width > 1u) ? YES : NO; }
- (BOOL)allowGPUOptimizedContents { return _descriptor.allowGPUOptimizedContents; }
- (MTLTextureSwizzleChannels)swizzle { return _swizzle; }
- (MTLResourceID)gpuResourceID
{
    /* Encode metal2vulkan-v2 TextureWord (including effective swizzle) in high 32 bits with
     * safe null bindless index 0 in low 32 bits. */
    const uint32_t word = nmb_encode_texture_word_swizzled(
        static_cast<uint32_t>(_viewPixelFormat),
        static_cast<uint32_t>(_swizzle.red),
        static_cast<uint32_t>(_swizzle.green),
        static_cast<uint32_t>(_swizzle.blue),
        static_cast<uint32_t>(_swizzle.alpha));
    return MTLResourceID{static_cast<uint64_t>(word) << 32u};
}
- (id<MTLTexture>)parentTexture { return _parentTexture; }
- (NSUInteger)parentRelativeLevel { return _parentRelativeLevel; }
- (NSUInteger)parentRelativeSlice { return _parentRelativeSlice; }
- (id<MTLBuffer>)buffer { return _backingBuffer; }
- (NSUInteger)bufferOffset { return _bufferOffset; }
- (NSUInteger)bufferBytesPerRow { return _bufferBytesPerRow; }

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
{
    return [self newTextureViewWithPixelFormat:pixelFormat
                                   textureType:_viewTextureType
                                        levels:NSMakeRange(0u, self.mipmapLevelCount)
                                        slices:NSMakeRange(0u, _viewSliceRange.length ?: 1u)
                                       swizzle:_swizzle];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange
{
    return [self newTextureViewWithPixelFormat:pixelFormat
                                   textureType:textureType
                                        levels:levelRange
                                        slices:sliceRange
                                       swizzle:_swizzle];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange
                                        swizzle:(MTLTextureSwizzleChannels)swizzle
{
    const NSUInteger maxSlices = _viewSliceRange.length ?: 1u;
    if (!a840_sys_supports_pixel_format((uint32_t)pixelFormat)) {
        a840diag::noteWkTexViewFail((uint32_t)pixelFormat, (uint32_t)textureType,
                                    (uint32_t)sliceRange.location, (uint32_t)sliceRange.length,
                                    (uint32_t)maxSlices, "fmt");
        return nil;
    }
    if (levelRange.location + levelRange.length > self.mipmapLevelCount ||
        sliceRange.location + sliceRange.length > maxSlices ||
        levelRange.length == 0u || sliceRange.length == 0u) {
        a840diag::noteWkTexViewFail((uint32_t)pixelFormat, (uint32_t)textureType,
                                    (uint32_t)sliceRange.location, (uint32_t)sliceRange.length,
                                    (uint32_t)maxSlices, "rng");
        return nil;
    }
    /* Pass ranges relative to self (self.native already points at _viewLevelRange/_viewSliceRange). */
    return [[A840MTLTexture alloc] initViewOfParent:self
                                        pixelFormat:pixelFormat
                                        textureType:textureType
                                             levels:levelRange
                                             slices:sliceRange
                                            swizzle:swizzle];
}

- (void)transfer:(MTLRegion)region level:(NSUInteger)level slice:(NSUInteger)slice
          bytes:(void *)bytes rowBytes:(NSUInteger)rowBytes
          write:(BOOL)write
{
    if (!write) [self syncCpuShadowIfNeeded];
    const auto x = region.origin.x, y = region.origin.y;
    const auto width = region.size.width, height = region.size.height;
    if (!_native || !_native->format_caps)
        [NSException raise:NSInvalidArgumentException format:@"Invalid native 2-D texture transfer"];
    const NSUInteger bw = _native->format_caps->block_width ? _native->format_caps->block_width : 1u;
    const NSUInteger bh = _native->format_caps->block_height ? _native->format_caps->block_height : 1u;
    const NSUInteger blockBytes = _native->format_caps->block_bits / 8u;
    uint64_t subOffset = 0u;
    uint32_t subPitch = 0u, subW = 0u, subH = 0u;
    if (region.origin.z || region.size.depth != 1 || !bytes || !_native->cpu_ptr || blockBytes == 0u ||
        a840_rt_texture_get_subresource_layout(_native, (uint32_t)level, (uint32_t)slice,
                                               &subOffset, &subPitch, &subW, &subH) != A840_RT_OK ||
        x > subW || width > subW - x || y > subH || height > subH - y)
        [NSException raise:NSInvalidArgumentException format:@"Invalid native 2-D texture transfer"];
    if (!width || !height) return;
    const NSUInteger bx = x / bw;
    const NSUInteger by = y / bh;
    const NSUInteger blocksX = (width + bw - 1u) / bw;
    const NSUInteger blocksY = (height + bh - 1u) / bh;
    const NSUInteger copyBytes = blocksX * blockBytes;
    if (copyBytes > rowBytes || (blocksY && rowBytes > NSUIntegerMax / blocksY))
        [NSException raise:NSInvalidArgumentException format:@"Invalid native 2-D texture transfer"];
    auto *surfaceStart = static_cast<uint8_t *>(_native->cpu_ptr) + (size_t)subOffset +
                         by * (size_t)subPitch + bx * blockBytes;
    auto *surface = surfaceStart;
    auto *user = static_cast<uint8_t *>(bytes);
    for (NSUInteger row = 0; row < blocksY; ++row) {
        if (write) std::memcpy(surface, user, copyBytes);
        else std::memcpy(user, surface, copyBytes);
        surface += subPitch;
        user += rowBytes;
    }
    if (write && _iosurface) {
        if (_isRowShadow) {
            os_unfair_lock_lock(&_shadowLock);
            _rowShadowGpuDirty = YES;
            os_unfair_lock_unlock(&_shadowLock);
            [self flushRowShadowToSurfaceIfNeeded];
        } else {
            sys_dcache_flush(surfaceStart, blocksY * (size_t)subPitch);
        }
    }
}

- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes
          bytesPerRow:(NSUInteger)rowBytes
{
    [self transfer:region level:level slice:0 bytes:const_cast<void *>(bytes) rowBytes:rowBytes write:YES];
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
            withBytes:(const void *)bytes bytesPerRow:(NSUInteger)rowBytes bytesPerImage:(NSUInteger)imageBytes
{
    (void)imageBytes;
    [self transfer:region level:level slice:slice bytes:const_cast<void *>(bytes) rowBytes:rowBytes write:YES];
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)rowBytes fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
{
    [self transfer:region level:level slice:0 bytes:bytes rowBytes:rowBytes write:NO];
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)rowBytes bytesPerImage:(NSUInteger)imageBytes
     fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
{
    (void)imageBytes;
    [self transfer:region level:level slice:slice bytes:bytes rowBytes:rowBytes write:NO];
}
@end

static uint32_t addressMode(MTLSamplerAddressMode mode)
{
    switch (mode) {
    case MTLSamplerAddressModeRepeat: return A840_ADDRESS_REPEAT;
    case MTLSamplerAddressModeClampToEdge: return A840_ADDRESS_CLAMP_TO_EDGE;
    case MTLSamplerAddressModeMirrorRepeat: return A840_ADDRESS_MIRROR_REPEAT;
    case MTLSamplerAddressModeMirrorClampToEdge: return A840_ADDRESS_MIRROR_CLAMP;
    case MTLSamplerAddressModeClampToZero: return A840_ADDRESS_CLAMP_TO_BORDER;
    case MTLSamplerAddressModeClampToBorderColor: return A840_ADDRESS_CLAMP_TO_BORDER;
    default: return UINT32_MAX;
    }
}

static uint32_t clampAnisoPow2(NSUInteger raw)
{
    if (raw <= 1u) return 1u;
    if (raw >= 16u) return 16u;
    uint32_t p = 1u;
    while ((p << 1u) <= raw && p < 16u) p <<= 1u;
    return p;
}

typedef struct A840SamplerLodKey {
    float lodMin;
    float lodMax;
    float lodBias;
    bool valid;
} A840SamplerLodKey;

@implementation A840MTLSamplerState {
    A840MTLDevice *_owner;
    MTLSamplerDescriptor *_descriptor;
    uint32_t _words[A840_SAMP_CONST_DWORDS];
    A840SampDescInput _packInput;
    uint32_t _fastBorder;
    os_unfair_lock _overrideLock;
    A840SamplerLodKey _overrideKeys[4];
    A840MTLSamplerState *_overrideSamplers[4];
    uint32_t _overrideNext;
}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }

- (instancetype)initWithOwner:(A840MTLDevice *)owner descriptor:(MTLSamplerDescriptor *)descriptor
{
    if (!(self = [super init])) return nil;
    const BOOL norm = descriptor.normalizedCoordinates;
    /* Apple MTLSamplerDescriptor defaults lodMaxClamp to FLT_MAX; clamp to A8XX fixed-point max. */
    const float kMaxLod = 4095.0f / 256.0f;
    float minLod = norm ? descriptor.lodMinClamp : 0.0f;
    float maxLod = norm ? descriptor.lodMaxClamp : 0.0f;
    if (!(minLod >= 0.0f)) minLod = 0.0f;
    if (minLod > kMaxLod) minLod = kMaxLod;
    if (!(maxLod >= minLod)) maxLod = minLod;
    if (maxLod > kMaxLod) maxLod = kMaxLod;
    const uint32_t mipFilter = norm ? (uint32_t)descriptor.mipFilter : A840_MIP_NONE;
    const uint32_t maxAniso = norm ? clampAnisoPow2(descriptor.maxAnisotropy) : 1u;
    const uint32_t cmpFunc = (!norm || descriptor.compareFunction == MTLCompareFunctionNever)
        ? A840_COMPARE_DISABLED : (uint32_t)descriptor.compareFunction;
    /* Adreno 840 has no native cubic sampler filter; match integration088
     * (NativeMetalObjects.rs:2396) by mapping MTLSamplerMinMagFilterBicubic (2) -> Linear (1)
     * so RenderBox / CoreImage / iconservicesagent never abort on nil sampler states. */
    const uint32_t minF = (uint32_t)descriptor.minFilter >= A840_FILTER_LINEAR
                              ? A840_FILTER_LINEAR : A840_FILTER_NEAREST;
    const uint32_t magF = norm
                              ? ((uint32_t)descriptor.magFilter >= A840_FILTER_LINEAR
                                     ? A840_FILTER_LINEAR : A840_FILTER_NEAREST)
                              : minF;
    /* Map MTLSamplerBorderColor to Mesa bcolor_builtin index + A8XX FASTBORDERCOLOR
     * (a6xx_enums.xml: 0=0_0_0_0, 1=0_0_0_1, 3=1_1_1_1; tu_sampler.cc:64-113). */
    uint32_t bcolorIdx = 0u;
    uint32_t fastBorder = 0u;
    switch (descriptor.borderColor) {
    case MTLSamplerBorderColorOpaqueBlack:
        bcolorIdx = 2u;
        fastBorder = 1u;
        break;
    case MTLSamplerBorderColorOpaqueWhite:
        bcolorIdx = 4u;
        fastBorder = 3u;
        break;
    case MTLSamplerBorderColorTransparentBlack:
    default:
        bcolorIdx = 0u;
        fastBorder = 0u;
        break;
    }
    const A840SampDescInput input{
        minF,
        magF,
        mipFilter,
        addressMode(descriptor.sAddressMode), addressMode(descriptor.tAddressMode), addressMode(descriptor.rAddressMode),
        maxAniso, minLod, maxLod, 0.0f, cmpFunc,
        /* metal2vulkan-v2 scales pixel-coordinate dynamic samplers in SPIR-V using
         * SamplerWord bit 0; keep TPL1 hardware sampler normalized to avoid double-scaling. */
        bcolorIdx, 0u,
    };
    if (a840_encode_samp_const(&input, _words) != A840_EMIT_OK) return nil;
    /* A8XX_TEX_SAMP_2: bit 0 = FASTBORDERCOLOREN, bits 1..2 = FASTBORDERCOLOR. */
    _words[2] |= 1u | ((fastBorder & 3u) << 1u);
    _packInput = input;
    _fastBorder = fastBorder;
    _overrideLock = OS_UNFAIR_LOCK_INIT;
    std::memset(_overrideKeys, 0, sizeof(_overrideKeys));
    _overrideNext = 0u;
    _owner = owner;
    MTLSamplerDescriptor *stored = [descriptor copy];
    if (stored) {
        if ((uint32_t)stored.minFilter > A840_FILTER_LINEAR) stored.minFilter = MTLSamplerMinMagFilterLinear;
        if ((uint32_t)stored.magFilter > A840_FILTER_LINEAR) stored.magFilter = MTLSamplerMinMagFilterLinear;
    }
    _descriptor = stored;
    return self;
}

- (instancetype)initDerivedFrom:(A840MTLSamplerState *)base
                         minLod:(float)minLod
                         maxLod:(float)maxLod
                        lodBias:(float)lodBias
{
    if (!(self = [super init])) return nil;
    A840SampDescInput input = base->_packInput;
    input.min_lod = minLod;
    input.max_lod = maxLod;
    input.lod_bias = lodBias;
    if (a840_encode_samp_const(&input, _words) != A840_EMIT_OK) return nil;
    _words[2] |= 1u | ((base->_fastBorder & 3u) << 1u);
    _packInput = input;
    _fastBorder = base->_fastBorder;
    _overrideLock = OS_UNFAIR_LOCK_INIT;
    std::memset(_overrideKeys, 0, sizeof(_overrideKeys));
    _overrideNext = 0u;
    _owner = base->_owner;
    _descriptor = base->_descriptor;
    return self;
}

- (A840MTLSamplerState *)samplerWithLodMinClamp:(float)lodMinClamp
                                   lodMaxClamp:(float)lodMaxClamp
                                       lodBias:(float)lodBias
                                       hasBias:(BOOL)hasBias
{
    const BOOL norm = _descriptor ? _descriptor.normalizedCoordinates : YES;
    const float kMaxLod = 4095.0f / 256.0f;
    float minLod = norm ? lodMinClamp : 0.0f;
    float maxLod = norm ? lodMaxClamp : 0.0f;
    if (!(minLod >= 0.0f)) minLod = 0.0f;
    if (minLod > kMaxLod) minLod = kMaxLod;
    if (!(maxLod >= minLod)) maxLod = minLod;
    if (maxLod > kMaxLod) maxLod = kMaxLod;
    float bias = (norm && hasBias) ? lodBias : _packInput.lod_bias;
    if (!std::isfinite(bias)) bias = 0.0f;
    if (bias < -16.0f) bias = -16.0f;
    if (bias > 15.996f) bias = 15.996f;

    if (minLod == _packInput.min_lod && maxLod == _packInput.max_lod && bias == _packInput.lod_bias) {
        return self;
    }
    os_unfair_lock_lock(&_overrideLock);
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (_overrideKeys[i].valid &&
            _overrideKeys[i].lodMin == minLod &&
            _overrideKeys[i].lodMax == maxLod &&
            _overrideKeys[i].lodBias == bias &&
            _overrideSamplers[i]) {
            A840MTLSamplerState *hit = _overrideSamplers[i];
            os_unfair_lock_unlock(&_overrideLock);
            return hit;
        }
    }
    os_unfair_lock_unlock(&_overrideLock);

    A840MTLSamplerState *derived = [[A840MTLSamplerState alloc] initDerivedFrom:self
                                                                         minLod:minLod
                                                                         maxLod:maxLod
                                                                        lodBias:bias];
    if (!derived) return self;
    os_unfair_lock_lock(&_overrideLock);
    const uint32_t slot = _overrideNext & 3u;
    _overrideNext = (slot + 1u) & 3u;
    _overrideKeys[slot] = {minLod, maxLod, bias, true};
    _overrideSamplers[slot] = derived;
    os_unfair_lock_unlock(&_overrideLock);
    return derived;
}
- (id<MTLDevice>)device { return _owner; }
- (NSString *)label { return _descriptor.label; }
- (MTLResourceID)gpuResourceID
{
    const uint32_t word = _descriptor ? nmb_encode_sampler_word(
        _descriptor.normalizedCoordinates ? true : false,
        static_cast<uint32_t>(_descriptor.minFilter),
        static_cast<uint32_t>(_descriptor.magFilter),
        static_cast<uint32_t>(_descriptor.mipFilter),
        static_cast<uint32_t>(_descriptor.sAddressMode),
        static_cast<uint32_t>(_descriptor.tAddressMode),
        static_cast<uint32_t>(_descriptor.rAddressMode),
        static_cast<uint32_t>(_descriptor.borderColor),
        static_cast<uint32_t>(_descriptor.compareFunction)) : 0u;
    return MTLResourceID{static_cast<uint64_t>(word) << 32u};
}
- (const uint32_t *)descriptorWords { return _words; }
- (MTLSamplerDescriptor *)descriptor { return _descriptor; }
- (NSUInteger)pixelFormat { return MTLPixelFormatInvalid; }
A840_SAFE_UNRECOGNIZED_FALLBACK
- (void)doesNotRecognizeSelector:(SEL)selector
{
    a840diag::recordMissingSelector("A840MTLSamplerState", sel_getName(selector));
    [super doesNotRecognizeSelector:selector];
}
@end

@implementation A840MTLFence {
    A840MTLDevice *_owner;
}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
@synthesize label = _label;

- (instancetype)initWithOwner:(A840MTLDevice *)owner
{
    if ((self = [super init])) _owner = owner;
    return self;
}
- (id<MTLDevice>)device { return _owner; }
A840_SAFE_UNRECOGNIZED_FALLBACK
- (void)doesNotRecognizeSelector:(SEL)selector
{
    a840diag::recordMissingSelector("A840MTLFence", sel_getName(selector));
    [super doesNotRecognizeSelector:selector];
}
@end

@implementation A840MTLComputePipelineState {
    A840MTLDevice *_owner;
    id<MTLFunction> _function;
    A840RtComputePipelineDesc _descriptor;
}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (instancetype)initWithOwner:(A840MTLDevice *)owner function:(id<MTLFunction>)function
                   descriptor:(const A840RtComputePipelineDesc *)descriptor plan:(id)plan
{
    if ((self = [super init])) {
        _owner = owner;
        _function = function;
        _descriptor = *descriptor;
        _plan = plan;
    }
    return self;
}
- (id<MTLDevice>)device { return _owner; }
- (NSString *)label { return _function.name; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return A840_LIMIT_THREADSIZE_BASE * A840_LIMIT_MAX_WAVES; }
/* metal2vulkan-v2 always lowers Metal simdgroups to width 32 (lin & 31, lin >> 5). */
- (NSUInteger)threadExecutionWidth { return 32u; }
- (NSUInteger)staticThreadgroupMemoryLength { return _descriptor.stage ? _descriptor.stage->shared_mem_bytes : 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)imageblockDimensions
{
    if (_plan && [_plan respondsToSelector:@selector(imageblockCellBytes)]) {
        const NSUInteger cellBytes = [(id<A840MTLPlanQuery>)_plan imageblockCellBytes];
        if (cellBytes > 0u) {
            const NSUInteger w = imageblockDimensions.width ? imageblockDimensions.width : 1u;
            const NSUInteger h = imageblockDimensions.height ? imageblockDimensions.height : 1u;
            return ((cellBytes * w * h) + 15u) & ~static_cast<NSUInteger>(15u);
        }
    }
    return 0u;
}
- (BOOL)supportIndirectCommandBuffers { return YES; }
- (const A840RtComputePipelineDesc *)nativeDescriptor { return _plan && _descriptor.stage ? &_descriptor : nullptr; }
A840_SAFE_UNRECOGNIZED_FALLBACK
- (void)doesNotRecognizeSelector:(SEL)selector
{
    a840diag::recordMissingSelector("A840MTLComputePipelineState", sel_getName(selector));
    [super doesNotRecognizeSelector:selector];
}
@end

@implementation A840MTLRenderPipelineState {
    A840MTLDevice *_owner;
    A840RtGraphicsProgramDesc _descriptor;
}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (instancetype)initWithOwner:(A840MTLDevice *)owner configuration:(MTLRenderPipelineDescriptor *)configuration
                   descriptor:(const A840RtGraphicsProgramDesc *)descriptor plan:(id)plan
{
    if ((self = [super init])) {
        _owner = owner;
        _configuration = [configuration copy];
        _descriptor = *descriptor;
        _plan = plan;
    }
    return self;
}
- (id<MTLDevice>)device { return _owner; }
- (NSString *)label { return _configuration.label; }
- (BOOL)supportIndirectCommandBuffers { return _configuration.supportIndirectCommandBuffers; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return A840_LIMIT_THREADSIZE_BASE * A840_LIMIT_MAX_WAVES; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0u; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)imageblockDimensions
{
    if (_plan && [_plan respondsToSelector:@selector(imageblockCellBytes)]) {
        const NSUInteger cellBytes = [(id<A840MTLPlanQuery>)_plan imageblockCellBytes];
        if (cellBytes > 0u) {
            const NSUInteger w = imageblockDimensions.width ? imageblockDimensions.width : 1u;
            const NSUInteger h = imageblockDimensions.height ? imageblockDimensions.height : 1u;
            return ((cellBytes * w * h) + 15u) & ~static_cast<NSUInteger>(15u);
        }
    }
    return 0u;
}
- (const A840RtGraphicsProgramDesc *)nativeDescriptor
{
    return _plan && _descriptor.emit_desc.vs.stage && _descriptor.emit_desc.fs.stage ? &_descriptor : nullptr;
}
A840_SAFE_UNRECOGNIZED_FALLBACK
- (void)doesNotRecognizeSelector:(SEL)selector
{
    a840diag::recordMissingSelector("A840MTLRenderPipelineState", sel_getName(selector));
    [super doesNotRecognizeSelector:selector];
}
@end

#pragma clang diagnostic pop
