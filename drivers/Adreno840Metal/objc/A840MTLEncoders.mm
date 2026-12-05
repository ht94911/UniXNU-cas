/* SPDX-License-Identifier: MIT */
/* Apple SDK and arm64e linkage are qualified by Mac CI.
 * Wave 12 zero-fallback full-system Metal encoders:
 *   - Render: Depth/Stencil, StencilRef, BlendColor, Multi-Viewport/Scissor,
 *     MSAA 2x/4x + Resolve, Memoryless, FBFetch, ICB executeCommandsInBuffer:,
 *     Indirect Draw, Heap/Resource residency, Fences, Barriers
 *   - Compute: Dynamic localSize variants, Indirect Dispatch, ThreadgroupMemory,
 *     ICB executeCommandsInBuffer:, Heap/Resource residency, Fences, Barriers
 *   - Blit: Buffer/Texture copies (2D + Buffer<->Texture), FillBuffer, ICB reset/copy */
#import "A840MTLEncoders.h"
#import "A840MTLHeapAndEvents.h"
#import "A840MTLDiagnostics.h"
#include "../core/a840_production_router.h"
#include "../transport/a840_hwtest_hook.h"
#include "gen/a840_bitfields.h"
#import <objc/runtime.h>

#include <cmath>
#include <cstring>

@interface A840MTLBindings ()
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index;
- (void)setBufferOffset:(NSUInteger)offset index:(NSUInteger)index;
- (void)setBufferStride:(NSUInteger)stride index:(NSUInteger)index;
- (void)setTexture:(id<MTLTexture>)texture index:(NSUInteger)index;
- (void)setSampler:(id<MTLSamplerState>)sampler index:(NSUInteger)index;
- (void)setData:(NSData *)data index:(NSUInteger)index;
- (void)setRawBytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)index;
@end

@implementation A840MTLBindings
- (instancetype)init
{
    if ((self = [super init])) {
        _generation = 1u;
    }
    return self;
}
- (NSDictionary<NSNumber *, id<MTLBuffer>> *)buffers
{
    NSMutableDictionary<NSNumber *, id<MTLBuffer>> *d = [NSMutableDictionary new];
    uint32_t m = _bufMask;
    while (m) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
        m &= m - 1u;
        if (_bufs[i]) d[@(i)] = _bufs[i];
    }
    return d;
}
- (NSDictionary<NSNumber *, NSNumber *> *)bufferOffsets
{
    NSMutableDictionary<NSNumber *, NSNumber *> *d = [NSMutableDictionary new];
    uint32_t m = _bufMask;
    while (m) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
        m &= m - 1u;
        if (_bufs[i]) d[@(i)] = @(_bufOffsets[i]);
    }
    return d;
}
- (NSDictionary<NSNumber *, id<MTLTexture>> *)textures
{
    NSMutableDictionary<NSNumber *, id<MTLTexture>> *d = [NSMutableDictionary new];
    uint64_t lo = _texMaskLo;
    while (lo) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctzll(lo));
        lo &= lo - 1u;
        if (_texs[i]) d[@(i)] = _texs[i];
    }
    uint64_t hi = _texMaskHi;
    while (hi) {
        const uint32_t i = 64u + static_cast<uint32_t>(__builtin_ctzll(hi));
        hi &= hi - 1u;
        if (_texs[i]) d[@(i)] = _texs[i];
    }
    return d;
}
- (NSDictionary<NSNumber *, id<MTLSamplerState>> *)samplers
{
    NSMutableDictionary<NSNumber *, id<MTLSamplerState>> *d = [NSMutableDictionary new];
    uint32_t m = _sampMask;
    while (m) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
        m &= m - 1u;
        if (_samps[i]) d[@(i)] = _samps[i];
    }
    return d;
}
- (NSDictionary<NSNumber *, NSData *> *)inlineBytes
{
    NSMutableDictionary<NSNumber *, NSData *> *d = [NSMutableDictionary new];
    uint32_t m = _inlineMask;
    while (m) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
        m &= m - 1u;
        if (_inlineLens[i] > 0u) {
            if (_inlineBig[i]) d[@(i)] = _inlineBig[i];
            else d[@(i)] = [NSData dataWithBytes:_inlineSmall[i] length:_inlineLens[i]];
        }
    }
    return d;
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index
{
    if (index >= A840_BIND_MAX_BUFFERS) return;
    const uint32_t bit = UINT32_C(1) << index;
    const uint64_t off64 = buffer ? static_cast<uint64_t>(offset) : 0u;
    if (_bufs[index] == buffer && _bufOffsets[index] == off64 &&
        (_inlineMask & bit) == 0u && (_bufStrideSetMask & bit) == 0u) return;
    _bufs[index] = buffer;
    _bufOffsets[index] = off64;
    _bufStrides[index] = 0u;
    _bufStrideSetMask &= ~bit;
    if (buffer) _bufMask |= bit; else _bufMask &= ~bit;
    _inlineMask &= ~bit;
    _inlineLens[index] = 0u;
    _inlineBig[index] = nil;
    _generation++;
}
- (void)setBufferOffset:(NSUInteger)offset index:(NSUInteger)index
{
    if (index >= A840_BIND_MAX_BUFFERS || !_bufs[index]) return;
    const uint64_t off64 = static_cast<uint64_t>(offset);
    if (_bufOffsets[index] == off64) return;
    _bufOffsets[index] = off64;
    _generation++;
}
- (void)setBufferStride:(NSUInteger)stride index:(NSUInteger)index
{
    if (index >= A840_BIND_MAX_BUFFERS) return;
    const uint32_t bit = UINT32_C(1) << index;
    if (stride == NSUIntegerMax) {
        if ((_bufStrideSetMask & bit) == 0u) return;
        _bufStrideSetMask &= ~bit;
        _bufStrides[index] = 0u;
        _generation++;
        return;
    }
    const uint32_t s32 = static_cast<uint32_t>(stride);
    if ((_bufStrideSetMask & bit) != 0u && _bufStrides[index] == s32) return;
    _bufStrideSetMask |= bit;
    _bufStrides[index] = s32;
    _generation++;
}
- (void)setTexture:(id<MTLTexture>)texture index:(NSUInteger)index
{
    if (index >= A840_BIND_MAX_TEXTURES) return;
    void *rtPtr = [(id)texture isKindOfClass:A840MTLTexture.class] ? static_cast<void *>(((A840MTLTexture *)texture).native) : nullptr;
    if (_texs[index] == texture && _texNatives[index] == rtPtr) return;
    _texs[index] = texture;
    _texNatives[index] = rtPtr;
    if (index < 64u) {
        const uint64_t bit = UINT64_C(1) << index;
        if (texture) _texMaskLo |= bit; else _texMaskLo &= ~bit;
    } else {
        const uint64_t bit = UINT64_C(1) << (index - 64u);
        if (texture) _texMaskHi |= bit; else _texMaskHi &= ~bit;
    }
    _generation++;
}
- (void)setSampler:(id<MTLSamplerState>)sampler index:(NSUInteger)index
{
    if (index >= A840_BIND_MAX_SAMPLERS) return;
    if (_samps[index] == sampler) return;
    _samps[index] = sampler;
    const uint16_t bit = static_cast<uint16_t>(1u << index);
    if (sampler) _sampMask |= bit; else _sampMask &= static_cast<uint16_t>(~bit);
    _generation++;
}
- (void)setData:(NSData *)data index:(NSUInteger)index
{
    [self setRawBytes:data.bytes length:data.length index:index];
}
- (void)setRawBytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)index
{
    if (index >= A840_BIND_MAX_BUFFERS) return;
    const uint32_t bit = UINT32_C(1) << index;
    const BOOL hadBuf = (_bufs[index] != nil) || ((_bufMask & bit) != 0u);
    _bufs[index] = nil;
    _bufOffsets[index] = 0u;
    _bufStrides[index] = 0u;
    _bufStrideSetMask &= ~bit;
    _bufMask &= ~bit;
    if (!bytes || length == 0u) {
        if ((_inlineMask & bit) == 0u) {
            if (hadBuf) _generation++;
            return;
        }
        _inlineMask &= ~bit;
        _inlineLens[index] = 0u;
        _inlineBig[index] = nil;
        _generation++;
        return;
    }
    if (length <= A840_BIND_INLINE_SMALL_BYTES) {
        if ((_inlineMask & bit) != 0u && !_inlineBig[index] &&
            _inlineLens[index] == static_cast<uint32_t>(length) &&
            std::memcmp(_inlineSmall[index], bytes, length) == 0) {
            return;
        }
        std::memcpy(_inlineSmall[index], bytes, length);
        _inlineBig[index] = nil;
        _inlineLens[index] = static_cast<uint32_t>(length);
        _inlineMask |= bit;
        _generation++;
    } else {
        if ((_inlineMask & bit) != 0u && _inlineBig[index] &&
            _inlineBig[index].length == length &&
            std::memcmp(_inlineBig[index].bytes, bytes, length) == 0) {
            return;
        }
        _inlineBig[index] = [NSData dataWithBytes:bytes length:length];
        _inlineLens[index] = static_cast<uint32_t>(length);
        _inlineMask |= bit;
        _generation++;
    }
}
@end

static inline A840MTLBuffer *a840AsBuffer(__unsafe_unretained id obj)
{
    if (!obj) return nil;
    static Class sCls = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ sCls = A840MTLBuffer.class; });
    if (__builtin_expect(object_getClass(obj) == sCls, 1)) return (A840MTLBuffer *)obj;
    return [obj isKindOfClass:sCls] ? (A840MTLBuffer *)obj : nil;
}
static inline A840MTLTexture *a840AsTexture(__unsafe_unretained id obj)
{
    if (!obj) return nil;
    static Class sCls = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ sCls = A840MTLTexture.class; });
    if (__builtin_expect(object_getClass(obj) == sCls, 1)) return (A840MTLTexture *)obj;
    return [obj isKindOfClass:sCls] ? (A840MTLTexture *)obj : nil;
}
static A840RtBuffer *nativeBuffer(__unsafe_unretained id<MTLBuffer> buffer, A840MTLDevice *owner)
{
    A840MTLBuffer *native = a840AsBuffer(buffer);
    return (native && native.owner == owner) ? native.native : nullptr;
}
static A840RtTexture *nativeTexture(__unsafe_unretained id<MTLTexture> texture, A840MTLDevice *owner)
{
    A840MTLTexture *native = a840AsTexture(texture);
    return (native && native.owner == owner) ? native.native : nullptr;
}

@interface A840MTLEncoder ()
- (instancetype)initWithCommand:(A840MTLCommandBuffer *)command;
@property(nonatomic, strong, readonly) A840MTLCommandBuffer *command;
- (BOOL)checkActive;
- (void)endNative;
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
@implementation A840MTLEncoder {
    BOOL _ended;
}
@synthesize label = _label;

- (instancetype)initWithCommand:(A840MTLCommandBuffer *)command
{
    if (!(self = [super init]) || ![command beginEncoder]) return nil;
    _command = command;
    return self;
}
- (void)dealloc { if (!_ended) [_command abandonEncoder]; }
- (id<MTLDevice>)device { return _command.owner; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (BOOL)checkActive
{
    if (_ended) {
        [_command recordFailure:A840_RT_STATE_ERROR reason:@"enc_ended"];
        return NO;
    }
    return YES;
}
- (void)endNative { }
- (void)endEncoding
{
    if (_ended) return;
    [self endNative];
    _ended = YES;
    [_command finishEncoder];
}
- (void)insertDebugSignpost:(NSString *)string { (void)string; (void)[self checkActive]; }
- (void)pushDebugGroup:(NSString *)string { (void)string; (void)[self checkActive]; }
- (void)popDebugGroup { (void)[self checkActive]; }
A840_SAFE_UNRECOGNIZED_FALLBACK
- (void)doesNotRecognizeSelector:(SEL)selector
{
    a840diag::recordMissingSelector(object_getClassName(self), sel_getName(selector));
    [super doesNotRecognizeSelector:selector];
}
@end

@implementation A840MTLBlitEncoder {
    A840RtBlitEncoder *_native;
    BOOL _didNon2dWrite;
}
- (instancetype)initWithCommand:(A840MTLCommandBuffer *)command
{
    if (!(self = [super initWithCommand:command])) return nil;
    if (command.wantsRaw) {
        const A840RtStatus st = a840_rt_cb_begin_blit(command.native, &_native);
        if (st != A840_RT_OK) [command recordFailure:st reason:@"blit_begin"];
    }
    return self;
}
- (void)dealloc
{
    a840_rt_blit_destroy(_native);
}
- (void)endNative
{
    if (_native) {
        if (self.command.wantsRaw) {
            if (_didNon2dWrite) {
                (void)a840_rt_blit_barrier(_native,
                    A840_RT_CACHE_UCHE_CLEAN | A840_CACHE_UCHE_INV, true, true);
                _didNon2dWrite = NO;
            }
            const A840RtStatus st = a840_rt_blit_end(_native);
            if (st != A840_RT_OK) [self.command recordFailure:st reason:@"blit_end"];
        }
        a840_rt_blit_destroy(_native);
        _native = nullptr;
    }
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)sourceOffset
              toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)destinationOffset size:(NSUInteger)size
{
    if (![self checkActive]) return;
    A840MTLCommandBuffer *cb = self.command;
    [cb useResource:src];
    [cb useWrittenResource:dst];
    if (!cb.wantsRaw || !size) return;
    auto *s = nativeBuffer(src, cb.owner), *d = nativeBuffer(dst, cb.owner);
    if (!s || !d || size > UINT32_MAX || (sourceOffset | destinationOffset | size) % 4) {
        [cb recordFailure:A840_RT_UNSUPPORTED reason:@"blit_copy_buf_arg"];
        return;
    }
    const A840RtStatus st = a840_rt_blit_copy_buffer(_native, s, sourceOffset, d, destinationOffset, (uint32_t)size);
    if (st != A840_RT_OK) [cb recordFailure:st reason:@"blit_copy_buf"];
    else _didNon2dWrite = YES;
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst
       destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dsto
{
    if (![self checkActive]) return;
    A840MTLCommandBuffer *cb = self.command;
    [cb useResource:src];
    [cb useWrittenResource:dst];

    if (!cb.wantsRaw || !size.width || !size.height) return;
    if ([(id)src isKindOfClass:A840MTLTexture.class]) {
        [(A840MTLTexture *)src syncCpuShadowIfNeeded];
        [cb recordYcbcrInputTexture:src];
    }
    auto *s = nativeTexture(src, cb.owner), *d = nativeTexture(dst, cb.owner);
    if (so.z || dsto.z || size.depth != 1 ||
        !s || !d || so.x > UINT32_MAX || so.y > UINT32_MAX || dsto.x > UINT32_MAX ||
        dsto.y > UINT32_MAX || size.width > UINT32_MAX || size.height > UINT32_MAX ||
        ss > UINT32_MAX || sl > UINT32_MAX || ds > UINT32_MAX || dl > UINT32_MAX) {
        [cb recordFailure:A840_RT_UNSUPPORTED
                   reason:[NSString stringWithFormat:@"blit_2d_arg ss=%lu sl=%lu ds=%lu dl=%lu d=%lu",
                           (unsigned long)ss, (unsigned long)sl, (unsigned long)ds, (unsigned long)dl,
                           (unsigned long)size.depth]];
        return;
    }
    A840RtTexture *sView = nullptr, *dView = nullptr;
    A840RtTexture *effS = s, *effD = d;
    if (ss || sl) {
        if (a840_rt_texture_create_view(cb.owner.runtime, s, s->mtl_pixel_format, A840_TEX_2D,
                                        (uint32_t)sl, 1u, (uint32_t)ss, 1u, false, nullptr, &sView) != A840_RT_OK || !sView) {
            [cb recordFailure:A840_RT_UNSUPPORTED
                       reason:[NSString stringWithFormat:@"blit_2d_sview ss=%lu sl=%lu", (unsigned long)ss, (unsigned long)sl]];
            return;
        }
        effS = sView;
    }
    if (ds || dl) {
        if (a840_rt_texture_create_view(cb.owner.runtime, d, d->mtl_pixel_format, A840_TEX_2D,
                                        (uint32_t)dl, 1u, (uint32_t)ds, 1u, false, nullptr, &dView) != A840_RT_OK || !dView) {
            if (sView) a840_rt_texture_release(sView);
            [cb recordFailure:A840_RT_UNSUPPORTED
                       reason:[NSString stringWithFormat:@"blit_2d_dview ds=%lu dl=%lu", (unsigned long)ds, (unsigned long)dl]];
            return;
        }
        effD = dView;
    }
    const A840Rect2D source{(uint32_t)so.x, (uint32_t)so.y, (uint32_t)size.width, (uint32_t)size.height};
    const A840Rect2D dest{(uint32_t)dsto.x, (uint32_t)dsto.y, (uint32_t)size.width, (uint32_t)size.height};
    a840diag::noteWkBlit();
    const A840RtStatus st = a840_rt_blit_2d(_native, effS, &source, effD, &dest, A840_FILTER_NEAREST);
    if (st != A840_RT_OK) {
        [cb recordFailure:st
                   reason:[NSString stringWithFormat:@"blit_2d s=%u/%u d=%u/%u %ux%u",
                           effS->mtl_pixel_format, effS->tile_mode,
                           effD->mtl_pixel_format, effD->tile_mode,
                           source.width, source.height]];
    }
    if (sView) a840_rt_texture_release(sView);
    if (dView) a840_rt_texture_release(dView);
}
- (BOOL)encodeLinearScanoutBlitFromBuffer:(id<MTLBuffer>)sourceBuffer
                             sourceStride:(uint32_t)sourceStride
                                 toBuffer:(id<MTLBuffer>)destinationBuffer
                        destinationStride:(uint32_t)destinationStride
                                    width:(uint32_t)width
                                   height:(uint32_t)height
{
    if (![self checkActive] || !sourceBuffer || !destinationBuffer || !width || !height) return NO;
    if ((sourceStride % 64u) != 0u || (destinationStride % 64u) != 0u ||
        sourceStride < width * 4u || destinationStride < width * 4u) {
        return NO;
    }
    A840MTLCommandBuffer *cb = self.command;
    [cb useResource:sourceBuffer];
    [cb useWrittenResource:destinationBuffer];
    if (!cb.wantsRaw) return YES;
    {
        auto *sb = nativeBuffer(sourceBuffer, cb.owner);
        auto *db = nativeBuffer(destinationBuffer, cb.owner);
        if (!sb || !db) return NO;

        A840RtTextureDesc srcDesc{};
        srcDesc.mtl_pixel_format = (uint32_t)MTLPixelFormatBGRA8Unorm;
        srcDesc.tex_type = A840_TEX_2D;
        srcDesc.width = width;
        srcDesc.height = height;
        srcDesc.depth = 1u;
        srcDesc.array_layers = 1u;
        srcDesc.mip_levels = 1u;
        srcDesc.samples = 1u;
        srcDesc.tile_mode = A840_TILE_LINEAR;
        srcDesc.pitch_bytes = sourceStride;
        srcDesc.usage_flags = A840_TEX_USAGE_SHADER_READ;

        A840RtTextureDesc dstDesc = srcDesc;
        dstDesc.pitch_bytes = destinationStride;
        dstDesc.usage_flags = A840_TEX_USAGE_RENDER_TARGET;

        A840RtTexture *srcView = nullptr;
        A840RtTexture *dstView = nullptr;
        A840RtStatus st = a840_rt_texture_create_on_buffer(cb.owner.runtime, sb, 0u, &srcDesc, &srcView);
        if (st != A840_RT_OK || !srcView) {
            [cb recordFailure:st reason:[NSString stringWithFormat:@"scanout_src %ux%u s=%u", width, height, sourceStride]];
            return NO;
        }
        st = a840_rt_texture_create_on_buffer(cb.owner.runtime, db, 0u, &dstDesc, &dstView);
        if (st != A840_RT_OK || !dstView) {
            a840_rt_texture_release(srcView);
            [cb recordFailure:st reason:[NSString stringWithFormat:@"scanout_dst %ux%u s=%u", width, height, destinationStride]];
            return NO;
        }
        /* Force opaque 0xff alpha on BGRX->BGRA scanout: Adreno TPL1 FMT6_8_8_8_X8_UNORM
         * samples alpha=1.0 (a6xx_enums.xml:45) so MDSS SSPP never blends 0-alpha to black. */
        srcView->color_format_id = A840_FMT6_8_8_8_X8_UNORM;
        const A840Rect2D rect{0u, 0u, width, height};
        st = a840_rt_blit_2d(_native, srcView, &rect, dstView, &rect, A840_FILTER_NEAREST);
        if (st != A840_RT_OK) {
            [cb recordFailure:st reason:[NSString stringWithFormat:@"scanout_2d %ux%u %u->%u", width, height, sourceStride, destinationStride]];
        }
        a840_rt_texture_release(srcView);
        a840_rt_texture_release(dstView);
        return st == A840_RT_OK;
    }
}
- (BOOL)encodeCachedScanoutBlitFromView:(A840RtTexture *)srcView
                                 toView:(A840RtTexture *)dstView
                                  width:(uint32_t)width
                                 height:(uint32_t)height
                           sourceBuffer:(id<MTLBuffer>)sourceBuffer
                      destinationBuffer:(id<MTLBuffer>)destinationBuffer
{
    if (![self checkActive] || !srcView || !dstView || !width || !height) return NO;
    A840MTLCommandBuffer *cb = self.command;
    if (sourceBuffer) [cb useResource:sourceBuffer];
    if (destinationBuffer) [cb useWrittenResource:destinationBuffer];
    if (!cb.wantsRaw) return YES;
    const A840Rect2D rect{0u, 0u, width, height};
    const A840RtStatus st = a840_rt_blit_2d(_native, srcView, &rect, dstView, &rect, A840_FILTER_NEAREST);
    if (st != A840_RT_OK) {
        [cb recordFailure:st reason:[NSString stringWithFormat:@"scanout_2d_c %ux%u", width, height]];
        return NO;
    }
    return YES;
}
- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id<MTLTexture>)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
{
    (void)sourceBytesPerImage;
    if (![self checkActive]) return;

    A840MTLCommandBuffer *cb = self.command;
    [cb useResource:sourceBuffer];
    [cb useWrittenResource:destinationTexture];
    if (!cb.wantsRaw || !sourceSize.width || !sourceSize.height) return;
    auto *sb = nativeBuffer(sourceBuffer, cb.owner);
    auto *dt = nativeTexture(destinationTexture, cb.owner);
    if (!sb || !dt || !dt->format_caps ||
        destinationLevel >= dt->mip_levels || destinationSlice >= dt->array_layers ||
        sourceOffset > sb->size_bytes ||
        sourceSize.width > UINT32_MAX || sourceSize.height > UINT32_MAX ||
        destinationOrigin.x > UINT32_MAX || destinationOrigin.y > UINT32_MAX) {
        [cb recordFailure:A840_RT_UNSUPPORTED reason:@"buf2tex_arg"];
        return;
    }
    const NSUInteger bw = dt->format_caps->block_width ? dt->format_caps->block_width : 1u;
    const NSUInteger bh = dt->format_caps->block_height ? dt->format_caps->block_height : 1u;
    const NSUInteger bpp = dt->format_caps->block_bits / 8u;
    if (bpp == 0u) {
        [cb recordFailure:A840_RT_UNSUPPORTED reason:@"buf2tex_bpp"];
        return;
    }
    const BOOL isCompressed = ((dt->format_caps->flags & A840_FORMAT_COMPRESSED) != 0u) || bw > 1u || bh > 1u;
    if (isCompressed) {
        const NSUInteger bx = destinationOrigin.x / bw;
        const NSUInteger by = destinationOrigin.y / bh;
        const NSUInteger blocksX = (sourceSize.width + bw - 1u) / bw;
        const NSUInteger blocksY = (sourceSize.height + bh - 1u) / bh;
        const NSUInteger rowBytes = blocksX * bpp;
        const NSUInteger effSrcRow = sourceBytesPerRow ? sourceBytesPerRow : rowBytes;
        if (effSrcRow < rowBytes || effSrcRow > UINT32_MAX || blocksX > UINT32_MAX || blocksY > UINT32_MAX) {
            [cb recordFailure:A840_RT_RANGE_ERROR reason:@"buf2tex_comp_row"];
            return;
        }
        const A840RtStatus cst = a840_rt_blit_copy_buffer_texture_raw(
            _native, sb, (uint64_t)sourceOffset, (uint32_t)effSrcRow,
            dt, (uint32_t)destinationLevel, (uint32_t)destinationSlice,
            (uint32_t)bx, (uint32_t)by, (uint32_t)blocksX, (uint32_t)blocksY, true);
        if (cst == A840_RT_OK) return;
        /* Fallback for non-4B-aligned sourceOffset/rowBytes when CPU-visible. */
        if (sb->cpu_ptr && dt->cpu_ptr) {
            uint64_t subOff = 0u;
            uint32_t subPitch = 0u, subW = 0u, subH = 0u;
            if (a840_rt_texture_get_subresource_layout(dt, (uint32_t)destinationLevel, (uint32_t)destinationSlice,
                                                       &subOff, &subPitch, &subW, &subH) == A840_RT_OK) {
                const auto *srcPtr = static_cast<const uint8_t *>(sb->cpu_ptr) + sourceOffset;
                auto *dstPtr = static_cast<uint8_t *>(dt->cpu_ptr) + (size_t)subOff +
                               by * (size_t)subPitch + bx * bpp;
                for (NSUInteger r = 0u; r < blocksY; ++r) {
                    std::memcpy(dstPtr, srcPtr, rowBytes);
                    srcPtr += effSrcRow;
                    dstPtr += subPitch;
                }
                return;
            }
        }
        [cb recordFailure:cst reason:@"buf2tex_comp_fail"];
        return;
    }
    const NSUInteger rowBytes = sourceSize.width * bpp;
    const NSUInteger effSrcRow = sourceBytesPerRow ? sourceBytesPerRow : rowBytes;
    if (effSrcRow < rowBytes) {
        [cb recordFailure:A840_RT_RANGE_ERROR reason:@"buf2tex_row"];
        return;
    }
    const A840Rect2D srcRect{0u, 0u, (uint32_t)sourceSize.width, (uint32_t)sourceSize.height};
    const A840Rect2D dstRect{(uint32_t)destinationOrigin.x, (uint32_t)destinationOrigin.y,
                             (uint32_t)sourceSize.width, (uint32_t)sourceSize.height};

    {
        A840RtTexture *dstView = nullptr;
        A840RtTexture *effDst = dt;
        if (destinationLevel > 0u || destinationSlice > 0u) {
            if (a840_rt_texture_create_view(cb.owner.runtime, dt, dt->mtl_pixel_format, A840_TEX_2D,
                                            (uint32_t)destinationLevel, 1u, (uint32_t)destinationSlice, 1u,
                                            false, nullptr, &dstView) != A840_RT_OK || !dstView) {
                [cb recordFailure:A840_RT_UNSUPPORTED reason:@"buf2tex_view"];
                return;
            }
            effDst = dstView;
        }
        /* 1. Fast zero-copy GPU-ordered 2D blit when buffer offset & pitch are 64B aligned. */
        if ((sourceOffset % 64u) == 0u && (effSrcRow % 64u) == 0u && effSrcRow <= UINT32_MAX) {
            A840RtTextureDesc viewDesc{};
            viewDesc.mtl_pixel_format = effDst->mtl_pixel_format;
            viewDesc.tex_type = A840_TEX_2D;
            viewDesc.width = (uint32_t)sourceSize.width;
            viewDesc.height = (uint32_t)sourceSize.height;
            viewDesc.depth = 1u;
            viewDesc.array_layers = 1u;
            viewDesc.mip_levels = 1u;
            viewDesc.samples = 1u;
            viewDesc.tile_mode = A840_TILE_LINEAR;
            viewDesc.pitch_bytes = (uint32_t)effSrcRow;
            viewDesc.usage_flags = A840_TEX_USAGE_SHADER_READ;
            A840RtTexture *bufView = nullptr;
            if (a840_rt_texture_create_on_buffer(cb.owner.runtime, sb, (uint64_t)sourceOffset,
                                                 &viewDesc, &bufView) == A840_RT_OK && bufView) {
                const A840RtStatus st = a840_rt_blit_2d(_native, bufView, &srcRect, effDst, &dstRect, A840_FILTER_NEAREST);
                a840_rt_texture_release(bufView);
                if (dstView) a840_rt_texture_release(dstView);
                if (st == A840_RT_OK) return;
                dstView = nullptr;
            }
        }
        /* 2. Unaligned bytesPerRow/offset: stage into fresh 64B-aligned transient texture + GPU blit. */
        if (sb->cpu_ptr) {
            if (!dstView && (destinationLevel > 0u || destinationSlice > 0u)) {
                (void)a840_rt_texture_create_view(cb.owner.runtime, dt, dt->mtl_pixel_format, A840_TEX_2D,
                                                  (uint32_t)destinationLevel, 1u, (uint32_t)destinationSlice, 1u,
                                                  false, nullptr, &dstView);
                effDst = dstView ? dstView : dt;
            }
            A840RtTextureDesc stageDesc{};
            stageDesc.mtl_pixel_format = effDst->mtl_pixel_format;
            stageDesc.tex_type = A840_TEX_2D;
            stageDesc.width = (uint32_t)sourceSize.width;
            stageDesc.height = (uint32_t)sourceSize.height;
            stageDesc.depth = 1u;
            stageDesc.array_layers = 1u;
            stageDesc.mip_levels = 1u;
            stageDesc.samples = 1u;
            stageDesc.tile_mode = A840_TILE_LINEAR;
            stageDesc.usage_flags = A840_TEX_USAGE_SHADER_READ | A840_TEX_USAGE_CPU_VISIBLE;
            A840RtTexture *stageTex = nullptr;
            if (a840_rt_texture_create(cb.owner.runtime, &stageDesc, &stageTex) == A840_RT_OK &&
                stageTex && stageTex->cpu_ptr) {
                const auto *srcPtr = static_cast<const uint8_t *>(sb->cpu_ptr) + sourceOffset;
                auto *dstPtr = static_cast<uint8_t *>(stageTex->cpu_ptr);
                for (NSUInteger row = 0u; row < sourceSize.height; ++row) {
                    std::memcpy(dstPtr, srcPtr, rowBytes);
                    srcPtr += effSrcRow;
                    dstPtr += stageTex->pitch_bytes;
                }
                const A840RtStatus st = a840_rt_blit_2d(_native, stageTex, &srcRect, effDst, &dstRect, A840_FILTER_NEAREST);
                a840_rt_texture_release(stageTex);
                if (dstView) a840_rt_texture_release(dstView);
                if (st == A840_RT_OK) return;
                [cb recordFailure:st reason:@"buf2tex_stage_blit"];
                return;
            }
            if (stageTex) a840_rt_texture_release(stageTex);
        }
        if (dstView) a840_rt_texture_release(dstView);
    }
    [cb recordFailure:A840_RT_UNSUPPORTED reason:@"buf2tex_fail"];
}
- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage
{
    (void)destinationBytesPerImage;
    if (![self checkActive]) return;
    A840MTLCommandBuffer *cb = self.command;
    [cb useResource:sourceTexture];
    [cb useWrittenResource:destinationBuffer];
    if (!cb.wantsRaw || !sourceSize.width || !sourceSize.height) return;
    if ([(id)sourceTexture isKindOfClass:A840MTLTexture.class]) {
        [(A840MTLTexture *)sourceTexture syncCpuShadowIfNeeded];
        [cb recordYcbcrInputTexture:sourceTexture];
    }
    auto *st = nativeTexture(sourceTexture, cb.owner);
    auto *db = nativeBuffer(destinationBuffer, cb.owner);
    if (!st || !db || sourceLevel >= st->mip_levels || sourceSlice >= st->array_layers || !st->format_caps ||
        destinationOffset > db->size_bytes ||
        sourceSize.width > UINT32_MAX || sourceSize.height > UINT32_MAX ||
        sourceOrigin.x > UINT32_MAX || sourceOrigin.y > UINT32_MAX) {
        [cb recordFailure:A840_RT_UNSUPPORTED reason:@"tex2buf_arg"];
        return;
    }
    const NSUInteger bw = st->format_caps->block_width ? st->format_caps->block_width : 1u;
    const NSUInteger bh = st->format_caps->block_height ? st->format_caps->block_height : 1u;
    const NSUInteger bpp = st->format_caps->block_bits / 8u;
    if (bpp == 0u) {
        [cb recordFailure:A840_RT_UNSUPPORTED reason:@"tex2buf_bpp"];
        return;
    }
    const BOOL isCompressed = ((st->format_caps->flags & A840_FORMAT_COMPRESSED) != 0u) || bw > 1u || bh > 1u;
    if (isCompressed) {
        const NSUInteger bx = sourceOrigin.x / bw;
        const NSUInteger by = sourceOrigin.y / bh;
        const NSUInteger blocksX = (sourceSize.width + bw - 1u) / bw;
        const NSUInteger blocksY = (sourceSize.height + bh - 1u) / bh;
        const NSUInteger rowBytes = blocksX * bpp;
        const NSUInteger effDstRow = destinationBytesPerRow ? destinationBytesPerRow : rowBytes;
        if (effDstRow < rowBytes || effDstRow > UINT32_MAX || blocksX > UINT32_MAX || blocksY > UINT32_MAX) {
            [cb recordFailure:A840_RT_RANGE_ERROR reason:@"tex2buf_comp_row"];
            return;
        }
        const A840RtStatus cst = a840_rt_blit_copy_buffer_texture_raw(
            _native, db, (uint64_t)destinationOffset, (uint32_t)effDstRow,
            st, (uint32_t)sourceLevel, (uint32_t)sourceSlice,
            (uint32_t)bx, (uint32_t)by, (uint32_t)blocksX, (uint32_t)blocksY, false);
        if (cst == A840_RT_OK) return;
        [cb recordFailure:cst reason:@"tex2buf_comp_fail"];
        return;
    }
    const NSUInteger rowBytes = sourceSize.width * bpp;
    const NSUInteger effDstRow = destinationBytesPerRow ? destinationBytesPerRow : rowBytes;
    if (effDstRow < rowBytes) {
        [cb recordFailure:A840_RT_RANGE_ERROR reason:@"tex2buf_row"];
        return;
    }
    const A840Rect2D srcRect{(uint32_t)sourceOrigin.x, (uint32_t)sourceOrigin.y,
                             (uint32_t)sourceSize.width, (uint32_t)sourceSize.height};
    const A840Rect2D dstRect{0u, 0u, (uint32_t)sourceSize.width, (uint32_t)sourceSize.height};

    /* 1. GPU-ordered 2D blit into buffer when 64B-aligned (works on Private & Shared textures). */
    if ((destinationOffset % 64u) == 0u && (effDstRow % 64u) == 0u && effDstRow <= UINT32_MAX) {
        {
            A840RtTexture *srcView = nullptr;
            A840RtTexture *effSrc = st;
            if (sourceLevel > 0u || sourceSlice > 0u) {
                if (a840_rt_texture_create_view(cb.owner.runtime, st, st->mtl_pixel_format, A840_TEX_2D,
                                                (uint32_t)sourceLevel, 1u, (uint32_t)sourceSlice, 1u,
                                                false, nullptr, &srcView) == A840_RT_OK && srcView) {
                    effSrc = srcView;
                }
            }
            A840RtTextureDesc viewDesc{};
            viewDesc.mtl_pixel_format = effSrc->mtl_pixel_format;
            viewDesc.tex_type = A840_TEX_2D;
            viewDesc.width = (uint32_t)sourceSize.width;
            viewDesc.height = (uint32_t)sourceSize.height;
            viewDesc.depth = 1u;
            viewDesc.array_layers = 1u;
            viewDesc.mip_levels = 1u;
            viewDesc.samples = 1u;
            viewDesc.tile_mode = A840_TILE_LINEAR;
            viewDesc.pitch_bytes = (uint32_t)effDstRow;
            viewDesc.usage_flags = A840_TEX_USAGE_RENDER_TARGET;
            A840RtTexture *bufView = nullptr;
            if (((!sourceLevel && !sourceSlice) || srcView) &&
                a840_rt_texture_create_on_buffer(cb.owner.runtime, db, (uint64_t)destinationOffset,
                                                 &viewDesc, &bufView) == A840_RT_OK && bufView) {
                const A840RtStatus bst = a840_rt_blit_2d(_native, effSrc, &srcRect, bufView, &dstRect, A840_FILTER_NEAREST);
                a840_rt_texture_release(bufView);
                if (srcView) a840_rt_texture_release(srcView);
                if (bst == A840_RT_OK) {
                    (void)a840_rt_blit_barrier(_native, A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV, true, false);
                    return;
                }
                srcView = nullptr;
            }
            if (srcView) a840_rt_texture_release(srcView);
        }
    }
    /* 2. Unaligned linear Shared texture fallback. */
    uint64_t subOff = 0u;
    uint32_t subPitch = 0u, subW = 0u, subH = 0u;
    if (!st->cpu_ptr || !db->cpu_ptr ||
        a840_rt_texture_get_subresource_layout(st, (uint32_t)sourceLevel, (uint32_t)sourceSlice,
                                               &subOff, &subPitch, &subW, &subH) != A840_RT_OK) {
        [cb recordFailure:A840_RT_UNSUPPORTED reason:@"tex2buf_unaligned_private"];
        return;
    }
    const auto *srcPtr = static_cast<const uint8_t *>(st->cpu_ptr) + (size_t)subOff +
                         sourceOrigin.y * subPitch + sourceOrigin.x * bpp;
    auto *dstPtr = static_cast<uint8_t *>(db->cpu_ptr) + destinationOffset;
    for (NSUInteger row = 0u; row < sourceSize.height; ++row) {
        std::memcpy(dstPtr, srcPtr, rowBytes);
        srcPtr += subPitch;
        dstPtr += effDstRow;
    }
    (void)a840_rt_blit_barrier(_native, A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV, true, false);
}
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value
{
    if (![self checkActive]) return;
    A840MTLCommandBuffer *cb = self.command;
    [cb useWrittenResource:buffer];
    if (!cb.wantsRaw || !range.length) return;
    auto *b = nativeBuffer(buffer, cb.owner);
    if (!b || !b->cpu_ptr || range.location + range.length > b->size_bytes) {
        [cb recordFailure:A840_RT_RANGE_ERROR];
        return;
    }
    std::memset(static_cast<uint8_t *>(b->cpu_ptr) + range.location, value, range.length);
    (void)a840_rt_blit_barrier(_native, A840_CACHE_CCU_FLUSH_COLOR | A840_RT_CACHE_UCHE_CLEAN | A840_CACHE_UCHE_INV, true, true);
}
- (void)synchronizeResource:(id<MTLResource>)resource
{
    if (![self checkActive]) return;
    [self.command useResource:resource];
    if (self.command.wantsRaw) {
        (void)a840_rt_blit_barrier(_native, A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV, true, false);
    }
}
- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level
{
    (void)texture;
    (void)slice;
    (void)level;
    if (![self checkActive]) return;
    if (_native) {
        (void)a840_rt_blit_barrier(_native, A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV, true, false);
    }
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture
{
    if (![self checkActive]) return;
    A840MTLCommandBuffer *cb = self.command;
    [cb useWrittenResource:texture];
    if (!cb.wantsRaw) return;
    auto *tex = nativeTexture(texture, cb.owner);
    if (!tex || tex->mip_levels <= 1u) return;
    a840diag::noteWkBlit();
    {
        for (uint32_t sl = 0u; sl < tex->array_layers; ++sl) {
            for (uint32_t lvl = 0u; lvl + 1u < tex->mip_levels; ++lvl) {
                A840RtTexture *srcView = nullptr;
                A840RtTexture *dstView = nullptr;
                if (a840_rt_texture_create_view(cb.owner.runtime, tex, tex->mtl_pixel_format,
                                                A840_TEX_2D, lvl, 1u, sl, 1u,
                                                false, nullptr, &srcView) != A840_RT_OK || !srcView) {
                    break;
                }
                if (a840_rt_texture_create_view(cb.owner.runtime, tex, tex->mtl_pixel_format,
                                                A840_TEX_2D, lvl + 1u, 1u, sl, 1u,
                                                false, nullptr, &dstView) != A840_RT_OK || !dstView) {
                    a840_rt_texture_release(srcView);
                    break;
                }
                const A840Rect2D srcRect{0u, 0u, srcView->width, srcView->height};
                const A840Rect2D dstRect{0u, 0u, dstView->width, dstView->height};
                const A840RtStatus st = a840_rt_blit_2d(_native, srcView, &srcRect, dstView, &dstRect, A840_FILTER_LINEAR);
                a840_rt_texture_release(srcView);
                a840_rt_texture_release(dstView);
                if (st != A840_RT_OK) {
                    [cb recordFailure:st reason:@"gen_mips_blit"];
                    return;
                }
                (void)a840_rt_blit_barrier(_native,
                    A840_CACHE_CCU_FLUSH_COLOR | A840_RT_CACHE_UCHE_CLEAN |
                    A840_CACHE_CCU_INV_COLOR | A840_CACHE_UCHE_INV, true, true);
            }
        }
    }
}
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range
{
    if (![self checkActive]) return;
    if ([(id)buffer isKindOfClass:A840MTLIndirectCommandBuffer.class]) {
        [(A840MTLIndirectCommandBuffer *)buffer resetWithRange:range];
    }
}
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source
                      sourceRange:(NSRange)sourceRange
                      destination:(id<MTLIndirectCommandBuffer>)destination
                 destinationIndex:(NSUInteger)destinationIndex
{
    if (![self checkActive]) return;
    if (![(id)source isKindOfClass:A840MTLIndirectCommandBuffer.class] ||
        ![(id)destination isKindOfClass:A840MTLIndirectCommandBuffer.class]) {
        [self.command recordFailure:A840_RT_WRONG_DEVICE reason:@"wrong_dev_1"];
        return;
    }
    auto *s = [(A840MTLIndirectCommandBuffer *)source nativeIcb];
    auto *d = [(A840MTLIndirectCommandBuffer *)destination nativeIcb];
    if (!s || !d ||
        a840_icb_copy_range(d, (uint32_t)destinationIndex, s, (uint32_t)sourceRange.location, (uint32_t)sourceRange.length) != A840_RT_OK) {
        [self.command recordFailure:A840_RT_RANGE_ERROR];
    }
}
- (void)updateFence:(id<MTLFence>)fence
{
    if (![self checkActive]) return;
    (void)fence;
    if (self.command.wantsRaw) {
        (void)a840_rt_blit_barrier(_native, A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV, true, false);
    }
}
- (void)waitForFence:(id<MTLFence>)fence
{
    if (![self checkActive]) return;
    (void)fence;
    if (self.command.wantsRaw) {
        (void)a840_rt_blit_barrier(_native, A840_CACHE_UCHE_INV, true, true);
    }
}
- (void)copyFromTexture:(id<MTLTexture>)sourceTexture toTexture:(id<MTLTexture>)destinationTexture
{
    if (!sourceTexture || !destinationTexture) return;
    const NSUInteger w = sourceTexture.width < destinationTexture.width ? sourceTexture.width : destinationTexture.width;
    const NSUInteger h = sourceTexture.height < destinationTexture.height ? sourceTexture.height : destinationTexture.height;
    [self copyFromTexture:sourceTexture
              sourceSlice:0u
              sourceLevel:0u
             sourceOrigin:MTLOriginMake(0u, 0u, 0u)
               sourceSize:MTLSizeMake(w, h, 1u)
                toTexture:destinationTexture
         destinationSlice:0u
         destinationLevel:0u
        destinationOrigin:MTLOriginMake(0u, 0u, 0u)];
}
- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id<MTLTexture>)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
               options:(MTLBlitOption)options
{
    (void)options;
    [self copyFromBuffer:sourceBuffer
            sourceOffset:sourceOffset
       sourceBytesPerRow:sourceBytesPerRow
     sourceBytesPerImage:sourceBytesPerImage
              sourceSize:sourceSize
               toTexture:destinationTexture
        destinationSlice:destinationSlice
        destinationLevel:destinationLevel
       destinationOrigin:destinationOrigin];
}
- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage
                options:(MTLBlitOption)options
{
    (void)options;
    [self copyFromTexture:sourceTexture
              sourceSlice:sourceSlice
              sourceLevel:sourceLevel
             sourceOrigin:sourceOrigin
               sourceSize:sourceSize
                 toBuffer:destinationBuffer
        destinationOffset:destinationOffset
   destinationBytesPerRow:destinationBytesPerRow
 destinationBytesPerImage:destinationBytesPerImage];
}
@end

@implementation A840MTLComputeEncoder {
    A840RtComputeEncoder *_native;
    A840MTLBindings *_bindings;
    id<MTLComputePipelineState> _pipeline, _boundPipeline;
    id _boundVariantPlan;
    uint32_t _imageblockWidth;
    uint32_t _imageblockHeight;
    uint32_t _tgLengths[32];
}

- (MTLDispatchType)dispatchType { return MTLDispatchTypeSerial; }
- (instancetype)initWithCommand:(A840MTLCommandBuffer *)command dispatchType:(MTLDispatchType)dispatchType
{
    if (!(self = [super initWithCommand:command])) return nil;
    _bindings = [A840MTLBindings new];
    /* Metal default compute imageblock extent is 1x1 when setImageblockWidth:height: is not called. */
    _imageblockWidth = 1u;
    _imageblockHeight = 1u;
    std::memset(_tgLengths, 0, sizeof(_tgLengths));
    (void)dispatchType;
    if (command.wantsRaw) {
        const A840RtStatus st = a840_rt_cb_begin_compute(command.native, &_native);
        if (st != A840_RT_OK) [command recordFailure:st reason:@"cs_begin"];
    }
    return self;
}
- (void)dealloc
{
    a840_rt_compute_destroy(_native);
}
- (void)endNative
{
    if (_native) {
        if (self.command.wantsRaw) {
            const A840RtStatus st = a840_rt_compute_end(_native);
            if (st != A840_RT_OK) [self.command recordFailure:st reason:@"cs_end"];
        }
        a840_rt_compute_destroy(_native);
        _native = nullptr;
    }
}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline
{
    if (![self checkActive]) return;
    if ([(id)pipeline isKindOfClass:A840MTLComputePipelineState.class] && pipeline.device != self.device)
        [self.command recordFailure:A840_RT_WRONG_DEVICE reason:@"wrong_dev_2"];
    _pipeline = pipeline;
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    if (![self checkActive]) return;
    [self.command useWrittenResource:buffer];
    [_bindings setBuffer:buffer offset:offset index:index];
    if (buffer && !nativeBuffer(buffer, self.command.owner) &&
        !([(id)buffer isKindOfClass:A840MTLBuffer.class] && [(A840MTLBuffer *)buffer heapSubAlloc]))
        [self.command recordFailure:A840_RT_WRONG_DEVICE reason:@"wrong_dev_3"];
}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range
{
    if (!buffers || !offsets) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
    }
}
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    if (![self checkActive]) return;
    [_bindings setBufferOffset:offset index:index];
}
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index
{
    if ([(id)texture isKindOfClass:A840MTLTexture.class]) {
        if (!self.command.isInternalYcbcrConvert) {
            [(A840MTLTexture *)texture syncCpuShadowIfNeeded];
            [self.command recordYcbcrInputTexture:texture];
        }
    }
    if (![self checkActive]) return;
    [self.command useResource:texture];
    [_bindings setTexture:texture index:index];
    /* Only mark shader-writable compute textures as GPU write targets so read-only
     * CPU-drawn 'b3a8' textures stay on their decoded shadow instead of reverting to raw XR10. */
    const MTLTextureUsage csUsage = texture ? texture.usage : MTLTextureUsageUnknown;
    if (texture && (self.command.isInternalYcbcrConvert || csUsage == MTLTextureUsageUnknown ||
                    (csUsage & MTLTextureUsageShaderWrite) != 0u)) {
        [self.command useWrittenResource:texture];
    } else {
        [self.command useResource:texture];
    }
    if (texture && !nativeTexture(texture, self.command.owner))
        [self.command recordFailure:A840_RT_WRONG_DEVICE reason:@"wrong_dev_4"];
}
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range
{
    if (!textures) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        [self setTexture:textures[i] atIndex:range.location + i];
    }
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index
{
    if (![self checkActive]) return;
    [_bindings setSampler:sampler index:index];
    if (sampler && (![(id)sampler isKindOfClass:A840MTLSamplerState.class] || sampler.device != self.device))
        [self.command recordFailure:A840_RT_WRONG_DEVICE reason:@"wrong_dev_5"];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range
{
    if (!samplers) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        [self setSamplerState:samplers[i] atIndex:range.location + i];
    }
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler
            lodMinClamp:(float)lodMinClamp
            lodMaxClamp:(float)lodMaxClamp
                atIndex:(NSUInteger)index
{
    id<MTLSamplerState> eff = sampler;
    if ([(id)sampler isKindOfClass:A840MTLSamplerState.class]) {
        eff = [(A840MTLSamplerState *)sampler samplerWithLodMinClamp:lodMinClamp
                                                         lodMaxClamp:lodMaxClamp
                                                             lodBias:0.0f
                                                             hasBias:NO];
    }
    [self setSamplerState:eff atIndex:index];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers
            lodMinClamps:(const float [])lodMinClamps
            lodMaxClamps:(const float [])lodMaxClamps
               withRange:(NSRange)range
{
    if (!samplers || !lodMinClamps || !lodMaxClamps) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        [self setSamplerState:samplers[i]
                  lodMinClamp:lodMinClamps[i]
                  lodMaxClamp:lodMaxClamps[i]
                      atIndex:range.location + i];
    }
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler
            lodMinClamp:(float)lodMinClamp
            lodMaxClamp:(float)lodMaxClamp
                lodBias:(float)lodBias
                atIndex:(NSUInteger)index
{
    id<MTLSamplerState> eff = sampler;
    if ([(id)sampler isKindOfClass:A840MTLSamplerState.class]) {
        eff = [(A840MTLSamplerState *)sampler samplerWithLodMinClamp:lodMinClamp
                                                         lodMaxClamp:lodMaxClamp
                                                             lodBias:lodBias
                                                             hasBias:YES];
    }
    [self setSamplerState:eff atIndex:index];
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
    if (!bytes && length) { [self.command recordFailure:A840_RT_INVALID_ARG reason:@"cs_setbytes_null"]; return; }
    if (![self checkActive]) return;
    [_bindings setRawBytes:bytes length:length index:index];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
    if (![self checkActive]) return;
    if (index >= 32u || length > self.command.owner.systemCaps.max_threadgroup_memory_bytes) {
        [self.command recordFailure:A840_RT_RANGE_ERROR reason:@"cs_tg_mem_range"];
        return;
    }
    /* Metal rounds threadgroup memory lengths up to 16-byte multiples. */
    _tgLengths[index] = static_cast<uint32_t>((length + 15u) & ~static_cast<NSUInteger>(15u));
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height
{
    if (![self checkActive]) return;
    const BOOL wPow2 = (width > 0u) && ((width & (width - 1u)) == 0u);
    const BOOL hPow2 = (height > 0u) && ((height & (height - 1u)) == 0u);
    if (!wPow2 || !hPow2 || width > 1024u || height > 1024u || width * height > 1024u) {
        [self.command recordFailure:A840_RT_RANGE_ERROR reason:@"cs_ib_size"];
        return;
    }
    _imageblockWidth = static_cast<uint32_t>(width);
    _imageblockHeight = static_cast<uint32_t>(height);
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage
{
    (void)usage;
    if (![self checkActive]) return;
    [self.command useResource:resource];
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count usage:(MTLResourceUsage)usage
{
    (void)usage;
    if (![self checkActive] || !resources) return;
    for (NSUInteger i = 0u; i < count; ++i) [self.command useResource:resources[i]];
}
- (void)useHeap:(id<MTLHeap>)heap
{
    if (![self checkActive]) return;
    [self.command useHeap:heap];
}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)count
{
    if (![self checkActive] || !heaps) return;
    for (NSUInteger i = 0u; i < count; ++i) [self.command useHeap:heaps[i]];
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope
{
    (void)scope;
    if (![self checkActive]) return;
    {
        if (self.command.wantsRaw) {
            const A840RtStatus st = a840_rt_compute_barrier(_native,
                A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV, true, false);
            if (st != A840_RT_OK) [self.command recordFailure:st reason:@"cs_barrier"];
        }
    }
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer withRange:(NSRange)executionRange
{
    if (![self checkActive]) return;
    A840MTLCommandBuffer *cb = self.command;
    [cb useResource:indirectCommandBuffer];
    if (![(id)indirectCommandBuffer isKindOfClass:A840MTLIndirectCommandBuffer.class]) {
        [cb recordFailure:A840_RT_WRONG_DEVICE reason:@"wrong_dev_6"];
        return;
    }
    (void)executionRange;
    {
        if (cb.wantsRaw) {
            (void)a840_rt_compute_barrier(_native, A840_CACHE_UCHE_INV, true, false);
        }
    }
}
- (void)dispatch:(MTLSize)grid local:(MTLSize)local nonuniform:(BOOL)nonuniform
{
    if (![self checkActive]) return;
    A840MTLCommandBuffer *cb = self.command;
    if (!cb.wantsRaw || !grid.width || !grid.height || !grid.depth) return;
    A840MTLComputePipelineState *state = [(id)_pipeline isKindOfClass:A840MTLComputePipelineState.class] ?
        (A840MTLComputePipelineState *)_pipeline : nil;
    const A840RtComputePipelineDesc *desc = state.nativeDescriptor;
    A840RtComputePipelineDesc variantDesc{};
    id activePlan = state.plan;
    const NSUInteger lxw = local.width ? local.width : 1u;
    const NSUInteger lyh = local.height ? local.height : 1u;
    const NSUInteger lzd = local.depth ? local.depth : 1u;
    const BOOL isRaggedGrid = nonuniform &&
        ((grid.width % lxw) != 0u || (grid.height % lyh) != 0u || (grid.depth % lzd) != 0u);
    if (desc && state.device == cb.owner) {
        if ([cb.owner.pipelineProvider respondsToSelector:@selector(prepareComputeVariantForPlan:localSize:imageblockWidth:imageblockHeight:threadgroupLengths:threadgroupLengthCount:multiRegion:forDevice:descriptor:)]) {
            id variantPlan = [cb.owner.pipelineProvider prepareComputeVariantForPlan:state.plan
                                                                           localSize:local
                                                                     imageblockWidth:_imageblockWidth
                                                                    imageblockHeight:_imageblockHeight
                                                                  threadgroupLengths:_tgLengths
                                                              threadgroupLengthCount:32u
                                                                         multiRegion:isRaggedGrid
                                                                           forDevice:cb.owner
                                                                          descriptor:&variantDesc];
            if (variantPlan && variantDesc.stage) {
                activePlan = variantPlan;
                desc = &variantDesc;
            }
        } else if ([cb.owner.pipelineProvider respondsToSelector:@selector(prepareComputeVariantForPlan:localSize:imageblockWidth:imageblockHeight:threadgroupLengths:threadgroupLengthCount:forDevice:descriptor:)]) {
            {
                id variantPlan = [cb.owner.pipelineProvider prepareComputeVariantForPlan:state.plan
                                                                               localSize:local
                                                                         imageblockWidth:_imageblockWidth
                                                                        imageblockHeight:_imageblockHeight
                                                                      threadgroupLengths:_tgLengths
                                                                  threadgroupLengthCount:32u
                                                                               forDevice:cb.owner
                                                                              descriptor:&variantDesc];
                if (variantPlan && variantDesc.stage) {
                    activePlan = variantPlan;
                    desc = &variantDesc;
                }
            }
        } else if ((desc->stage->local_size[0] != local.width ||
                    desc->stage->local_size[1] != local.height ||
                    desc->stage->local_size[2] != local.depth) &&
                   [cb.owner.pipelineProvider respondsToSelector:@selector(prepareComputeVariantForPlan:localSize:forDevice:descriptor:)]) {
            {
                id variantPlan = [cb.owner.pipelineProvider prepareComputeVariantForPlan:state.plan
                                                                               localSize:local
                                                                               forDevice:cb.owner
                                                                              descriptor:&variantDesc];
                if (variantPlan && variantDesc.stage) {
                    activePlan = variantPlan;
                    desc = &variantDesc;
                }
            }
        }
    }
    if (!desc || state.device != cb.owner || desc->stage->local_size[0] != local.width ||
        desc->stage->local_size[1] != local.height || desc->stage->local_size[2] != local.depth ||
        grid.width > UINT32_MAX || grid.height > UINT32_MAX || grid.depth > UINT32_MAX) {
        [cb recordFailure:A840_RT_UNSUPPORTED];
        return;
    }
    {
        if (_boundPipeline != state || _boundVariantPlan != activePlan) {
            const A840RtStatus st = a840_rt_compute_set_pipeline(_native, desc);
            if (st != A840_RT_OK) { [cb recordFailure:st reason:@"cs_setpipe"]; return; }
            _boundPipeline = state;
            _boundVariantPlan = activePlan;
        }
        A840RtStatus bindStatus = A840_RT_OK;
        if ([cb.owner.pipelineProvider respondsToSelector:@selector(bindCompute:plan:bindings:gridSize:threadgroupSize:nonuniform:)]) {
            bindStatus = [cb.owner.pipelineProvider bindCompute:_native plan:activePlan bindings:_bindings
                                                       gridSize:grid threadgroupSize:local nonuniform:nonuniform];
        } else {
            bindStatus = [cb.owner.pipelineProvider bindCompute:_native plan:activePlan bindings:_bindings];
        }
        if (bindStatus != A840_RT_OK) { [cb recordFailure:bindStatus reason:@"cs_bind"]; return; }
        const uint32_t x = (uint32_t)grid.width, y = (uint32_t)grid.height, z = (uint32_t)grid.depth;
        const uint32_t lx = local.width ? (uint32_t)local.width : 1u;
        const uint32_t ly = local.height ? (uint32_t)local.height : 1u;
        const uint32_t lz = local.depth ? (uint32_t)local.depth : 1u;
        /* metal2vulkan-v2 lowers dispatchThreads: with DispatchRegion (nonuniform=YES) over
         * full ceil(grid/local) Vulkan workgroups (vkCmdDispatch); do not shrink edge groups
         * via OpenCL SP_CS_NDRANGE_7. */
        const uint32_t gx = nonuniform ? (uint32_t)(((uint64_t)x + lx - 1u) / lx) : x;
        const uint32_t gy = nonuniform ? (uint32_t)(((uint64_t)y + ly - 1u) / ly) : y;
        const uint32_t gz = nonuniform ? (uint32_t)(((uint64_t)z + lz - 1u) / lz) : z;
        a840diag::noteWkCompute(gx, gy, gz);
        const auto status = a840_rt_compute_dispatch_threadgroups(_native, gx, gy, gz);
        if (status != A840_RT_OK) {
            [cb recordFailure:status reason:@"cs_dispatch"];
            return;
        }
        char scope[A840_HWTEST_SCOPE_MAX_BYTES];
        if (a840_hwtest_phase3_get_scope((__bridge void *)cb, scope, sizeof(scope)) &&
            std::strcmp(scope, "ubwc6_write") == 0) {
            [cb notePhase3UbwcExecuted:YES];
        }
    }
}
- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local
{
    [self dispatch:grid local:local nonuniform:NO];
}
- (void)dispatchThreads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local
{
    [self dispatch:grid local:local nonuniform:YES];
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)buffer indirectBufferOffset:(NSUInteger)offset
                         threadsPerThreadgroup:(MTLSize)local
{
    if (![self checkActive]) return;
    A840MTLCommandBuffer *cb = self.command;
    [cb useResource:buffer];
    if (!cb.wantsRaw) return;
    auto *indBuf = nativeBuffer(buffer, cb.owner);
    A840MTLComputePipelineState *state = [(id)_pipeline isKindOfClass:A840MTLComputePipelineState.class] ?
        (A840MTLComputePipelineState *)_pipeline : nil;
    const A840RtComputePipelineDesc *desc = state.nativeDescriptor;
    if (!indBuf || !desc || state.device != cb.owner) {
        [cb recordFailure:A840_RT_UNSUPPORTED];
        return;
    }
    (void)local;
    {
        if (_boundPipeline != state) {
            const A840RtStatus st = a840_rt_compute_set_pipeline(_native, desc);
            if (st != A840_RT_OK) { [cb recordFailure:st reason:@"cs_ind_pipe"]; return; }
            _boundPipeline = state;
            _boundVariantPlan = state.plan;
        }
        const A840RtStatus bindSt = [cb.owner.pipelineProvider bindCompute:_native plan:state.plan bindings:_bindings];
        if (bindSt != A840_RT_OK) { [cb recordFailure:bindSt reason:@"cs_ind_bind"]; return; }
        const A840RtStatus dispSt = a840_rt_compute_dispatch_indirect(_native, indBuf, offset);
        if (dispSt != A840_RT_OK) [cb recordFailure:dispSt reason:@"cs_ind_disp"];
    }
}
- (void)fence:(id<MTLFence>)fence update:(BOOL)update
{
    (void)update;
    if (![self checkActive]) return;
    A840MTLCommandBuffer *cb = self.command;
    if (!cb.wantsRaw) return;
    if (![(id)fence isKindOfClass:A840MTLFence.class] || fence.device != cb.owner) {
        [cb recordFailure:A840_RT_WRONG_DEVICE reason:@"wrong_dev_7"];
        return;
    }
    {
        const A840RtStatus st = a840_rt_compute_barrier(_native,
            A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV, true, true);
        if (st != A840_RT_OK) [cb recordFailure:st reason:@"cs_fence"];
    }
}
- (void)updateFence:(id<MTLFence>)fence { [self fence:fence update:YES]; }
- (void)waitForFence:(id<MTLFence>)fence { [self fence:fence update:NO]; }
@end

static BOOL attachmentShape(MTLRenderPassAttachmentDescriptor *attachment)
{
    id<MTLTexture> tex = attachment.texture;
    if (!tex) return YES;
    const NSUInteger mips = tex.mipmapLevelCount ? tex.mipmapLevelCount : 1u;
    const NSUInteger arr = tex.arrayLength ? tex.arrayLength : 1u;
    const MTLTextureType tt = tex.textureType;
    const NSUInteger layers = (tt == MTLTextureTypeCube || tt == MTLTextureTypeCubeArray) ? (arr * 6u) : arr;
    return attachment.level < mips && attachment.slice < layers && attachment.depthPlane == 0u;
}

static uint32_t primitiveType(MTLPrimitiveType primitive)
{
    switch (primitive) {
    case MTLPrimitiveTypePoint: return A840_PRIM_POINTS;
    case MTLPrimitiveTypeLine: return A840_PRIM_LINES;
    case MTLPrimitiveTypeLineStrip: return A840_PRIM_LINE_STRIP;
    case MTLPrimitiveTypeTriangle: return A840_PRIM_TRIANGLES;
    case MTLPrimitiveTypeTriangleStrip: return A840_PRIM_TRIANGLE_STRIP;
    default: return UINT32_MAX;
    }
}

static uint8_t blendFactor(MTLBlendFactor factor)
{
    switch (factor) {
    case MTLBlendFactorZero: return A840_FACTOR_ZERO;
    case MTLBlendFactorOne: return A840_FACTOR_ONE;
    case MTLBlendFactorSourceColor: return A840_FACTOR_SRC_COLOR;
    case MTLBlendFactorOneMinusSourceColor: return A840_FACTOR_ONE_MINUS_SRC_COLOR;
    case MTLBlendFactorSourceAlpha: return A840_FACTOR_SRC_ALPHA;
    case MTLBlendFactorOneMinusSourceAlpha: return A840_FACTOR_ONE_MINUS_SRC_ALPHA;
    case MTLBlendFactorDestinationColor: return A840_FACTOR_DST_COLOR;
    case MTLBlendFactorOneMinusDestinationColor: return A840_FACTOR_ONE_MINUS_DST_COLOR;
    case MTLBlendFactorDestinationAlpha: return A840_FACTOR_DST_ALPHA;
    case MTLBlendFactorOneMinusDestinationAlpha: return A840_FACTOR_ONE_MINUS_DST_ALPHA;
    case MTLBlendFactorSourceAlphaSaturated: return A840_FACTOR_SRC_ALPHA_SATURATE;
    case MTLBlendFactorBlendColor: return A840_FACTOR_CONSTANT_COLOR;
    case MTLBlendFactorOneMinusBlendColor: return A840_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case MTLBlendFactorBlendAlpha: return A840_FACTOR_CONSTANT_ALPHA;
    case MTLBlendFactorOneMinusBlendAlpha: return A840_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return UINT8_MAX;
    }
}

static uint8_t blendOperation(MTLBlendOperation operation)
{
    switch (operation) {
    case MTLBlendOperationAdd: return A840_BLEND_ADD;
    case MTLBlendOperationSubtract: return A840_BLEND_SUB;
    case MTLBlendOperationReverseSubtract: return A840_BLEND_REVERSE_SUB;
    case MTLBlendOperationMin: return A840_BLEND_MIN;
    case MTLBlendOperationMax: return A840_BLEND_MAX;
    default: return UINT8_MAX;
    }
}

static BOOL pipelineBlend(MTLRenderPipelineDescriptor *configuration, A840RtRenderStateDesc *out)
{
    const BOOL hasFs = (configuration.fragmentFunction != nil);
    for (unsigned i = 0; i < A840_MAX_COLOR_TARGETS; ++i) {
        auto *attachment = configuration.colorAttachments[i];
        auto &blend = out->color_blends[i];
        blend = {};
        if (!hasFs || attachment.pixelFormat == MTLPixelFormatInvalid) continue;
        const MTLColorWriteMask mask = attachment.writeMask;
        blend.write_mask = (mask & MTLColorWriteMaskRed ? 1u : 0u) |
            (mask & MTLColorWriteMaskGreen ? 2u : 0u) |
            (mask & MTLColorWriteMaskBlue ? 4u : 0u) |
            (mask & MTLColorWriteMaskAlpha ? 8u : 0u);
        blend.enabled = attachment.isBlendingEnabled;
        if (!blend.enabled) continue;
        blend.src_rgb = blendFactor(attachment.sourceRGBBlendFactor);
        blend.dst_rgb = blendFactor(attachment.destinationRGBBlendFactor);
        blend.src_alpha = blendFactor(attachment.sourceAlphaBlendFactor);
        blend.dst_alpha = blendFactor(attachment.destinationAlphaBlendFactor);
        blend.op_rgb = blendOperation(attachment.rgbBlendOperation);
        blend.op_alpha = blendOperation(attachment.alphaBlendOperation);
        if (blend.src_rgb == UINT8_MAX || blend.dst_rgb == UINT8_MAX ||
            blend.src_alpha == UINT8_MAX || blend.dst_alpha == UINT8_MAX ||
            blend.op_rgb == UINT8_MAX || blend.op_alpha == UINT8_MAX) return NO;
    }
    return YES;
}

static uint16_t floatToHalfBits(float f)
{
    uint32_t x = 0u;
    std::memcpy(&x, &f, sizeof(x));
    const uint32_t sign = (x >> 16u) & 0x8000u;
    const int32_t exp = (int32_t)((x >> 23u) & 0xffu) - 127 + 15;
    const uint32_t mant = x & 0x7fffffu;
    if (exp <= 0) return (uint16_t)sign;
    if (exp >= 31) return (uint16_t)(sign | 0x7c00u);
    return (uint16_t)(sign | ((uint32_t)exp << 10u) | (mant >> 13u));
}

static double linearToSrgbChannel(double c)
{
    if (c <= 0.0) return 0.0;
    if (c >= 1.0) return 1.0;
    return (c <= 0.0031308) ? (c * 12.92) : (1.055 * std::pow(c, 1.0 / 2.4) - 0.055);
}

static BOOL convertClear(id<MTLTexture> texture, MTLClearColor color,
                         uint32_t output[4], float outF32[4], bool *outIsF32)
{
    if (!texture) return NO;
    const uint32_t rawFmt = a840_canonical_backing_pixel_format((uint32_t)texture.pixelFormat);
    const A840FormatCaps *caps = a840_format_caps_lookup(rawFmt);
    if (!caps || !caps->renderable) return NO;
    const double components[4] = {color.red, color.green, color.blue, color.alpha};
    for (unsigned i = 0u; i < 4u; ++i) {
        if (!std::isfinite(components[i])) return NO;
        if (outF32) outF32[i] = (float)components[i];
    }
    if (outIsF32) *outIsF32 = true;
    /* Encode RB_A2D_SRC_SOLID_C0..3 according to A8XX R2D intermediate format (Mesa tu_clear_blit.cc:348). */
    switch ((MTLPixelFormat)rawFmt) {
    case MTLPixelFormatR16Float:
    case MTLPixelFormatRG16Float:
    case MTLPixelFormatRGBA16Float:
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatBGR10A2Unorm:
    case MTLPixelFormatRG11B10Float:
    case MTLPixelFormatRGB9E5Float:
        for (unsigned i = 0u; i < 4u; ++i) {
            double v = components[i];
            if (rawFmt == (uint32_t)MTLPixelFormatRGB10A2Unorm || rawFmt == (uint32_t)MTLPixelFormatBGR10A2Unorm) {
                v = std::fmax(0.0, std::fmin(1.0, v));
            }
            output[i] = floatToHalfBits((float)v);
        }
        return YES;
    case MTLPixelFormatR32Float:
    case MTLPixelFormatRG32Float:
    case MTLPixelFormatRGBA32Float:
        for (unsigned i = 0u; i < 4u; ++i) {
            const float f = (float)components[i];
            std::memcpy(&output[i], &f, sizeof(uint32_t));
        }
        return YES;
    case MTLPixelFormatR16Unorm:
    case MTLPixelFormatRG16Unorm:
    case MTLPixelFormatRGBA16Unorm:
        for (unsigned i = 0u; i < 4u; ++i) {
            const float f = (float)(std::lround(std::fmax(0.0, std::fmin(1.0, components[i])) * 65535.0) / 65535.0);
            std::memcpy(&output[i], &f, sizeof(uint32_t));
        }
        return YES;
    case MTLPixelFormatR16Snorm:
    case MTLPixelFormatRG16Snorm:
    case MTLPixelFormatRGBA16Snorm:
        for (unsigned i = 0u; i < 4u; ++i) {
            const float f = (float)std::fmax(-1.0, std::fmin(1.0, components[i]));
            std::memcpy(&output[i], &f, sizeof(uint32_t));
        }
        return YES;
    case MTLPixelFormatR8Uint:
    case MTLPixelFormatRG8Uint:
    case MTLPixelFormatRGBA8Uint:
    case MTLPixelFormatR16Uint:
    case MTLPixelFormatRG16Uint:
    case MTLPixelFormatRGBA16Uint:
    case MTLPixelFormatR32Uint:
    case MTLPixelFormatRG32Uint:
    case MTLPixelFormatRGBA32Uint:
    case MTLPixelFormatRGB10A2Uint:
        if (outIsF32) *outIsF32 = false;
        for (unsigned i = 0u; i < 4u; ++i) output[i] = (uint32_t)std::fmax(0.0, components[i]);
        return YES;
    case MTLPixelFormatR8Sint:
    case MTLPixelFormatRG8Sint:
    case MTLPixelFormatRGBA8Sint:
    case MTLPixelFormatR16Sint:
    case MTLPixelFormatRG16Sint:
    case MTLPixelFormatRGBA16Sint:
    case MTLPixelFormatR32Sint:
    case MTLPixelFormatRG32Sint:
    case MTLPixelFormatRGBA32Sint:
        if (outIsF32) *outIsF32 = false;
        for (unsigned i = 0u; i < 4u; ++i) {
            const int32_t v = (int32_t)std::llround(components[i]);
            std::memcpy(&output[i], &v, sizeof(uint32_t));
        }
        return YES;
    case MTLPixelFormatA8Unorm:
        /* sys026 (NativeMetal PR #14 / Mesa tu_clear_blit.cc:343): PIPE_FORMAT_A8_UNORM
         * swizzle is {0, 0, 0, X}, so R2D clear DW0..2 stay 0 and only DW3 carries alpha. */
        output[0] = 0u;
        output[1] = 0u;
        output[2] = 0u;
        output[3] = (uint32_t)std::lround(std::fmax(0.0, std::fmin(1.0, components[3])) * 255.0);
        return YES;
    default: {
        const bool isSrgb = (caps->flags & A840_FORMAT_SRGB) != 0u;
        for (unsigned i = 0u; i < 4u; ++i) {
            const double c = (isSrgb && i < 3u) ? linearToSrgbChannel(components[i]) : components[i];
            output[i] = (uint32_t)std::lround(std::fmax(0.0, std::fmin(1.0, c)) * 255.0);
        }
        return YES;
    }
    }
}

@interface A840MTLRenderEncoder ()
- (BOOL)canFuseWithNextDesc:(const A840RtRenderPassDesc *)next rejectKind:(int *)rejectKind;
- (BOOL)ensureNativePassStartedForDraw:(BOOL)forDraw isFetchedColor:(BOOL)isFetchedColor;
- (void)finalizeParkedNativePass;
@end

@implementation A840MTLRenderEncoder {
    A840RtRenderEncoder *_native;
    id<MTLRenderPipelineState> _pipeline, _boundPipeline;
    A840MTLDepthStencilState *_depthStencilState;
    A840MTLBindings *_vertexBindings, *_fragmentBindings;
    id<MTLTexture> _colorTextures[A840_MAX_COLOR_TARGETS];
    id<MTLTexture> _colorResolve0;
    A840RtTexture *_colorTargetNatives[A840_MAX_COLOR_TARGETS];
    uint32_t _colorTextureCount;
    id<MTLTexture> _depthTextureObj;
    id<MTLTexture> _stencilTextureObj;
    A840RtTexture *_transientAttachmentViews[2u * A840_MAX_COLOR_TARGETS + 4u];
    uint32_t _transientAttachmentViewCount;
    A840RtRenderPassDesc _pendingPassDesc;
    BOOL _pendingPassValid;
    BOOL _anyHeapAttachment;
    BOOL _canParkForFusion;
    BOOL _usedFenceOrBarrier;
    BOOL _finalized;
    A840RtRenderStateDesc _state;
    BOOL _stateEmitted;
    BOOL _stateDirty;
    BOOL _scissorDirty;
    BOOL _blendColorDirty;
    BOOL _stencilRefDirty;
    BOOL _useGmemScope;
    BOOL _hasMemorylessDepth;
    BOOL _hasDepthTarget;
    BOOL _hasStencilTarget;
    BOOL _hasCombinedDepth24Stencil8;
    uint32_t _passWidth;
    uint32_t _passHeight;
    uint32_t _drawCount;
    BOOL _usesFbfetch;
    __unsafe_unretained id _lastBindPlan;
    uint64_t _lastBindVsGen;
    uint64_t _lastBindFsGen;
    bool _boundForceLateZ;
    A840Rect2D _dirtyRects[32];
    uint32_t _dirtyRectCount;
    BOOL _dirtyFullPass;
    BOOL _passHasUavWrite;
    BOOL _mkIsolateMsaa;
    BOOL _mkDidSplitSysmem;
    BOOL _mkOrigHasResolve;
    uint8_t _mkOrigColorStore[A840_MAX_COLOR_TARGETS];
}

static inline bool a840RectsOverlap(const A840Rect2D &a, const A840Rect2D &b)
{
    const uint64_t ax0 = a.x, ax1 = (uint64_t)a.x + a.width;
    const uint64_t ay0 = a.y, ay1 = (uint64_t)a.y + a.height;
    const uint64_t bx0 = b.x, bx1 = (uint64_t)b.x + b.width;
    const uint64_t by0 = b.y, by1 = (uint64_t)b.y + b.height;
    return ax0 < bx1 && bx0 < ax1 && ay0 < by1 && by0 < ay1;
}

- (instancetype)initWithCommand:(A840MTLCommandBuffer *)command pass:(MTLRenderPassDescriptor *)pass
{
    MTLRenderPassDescriptor *original = [pass copy];
    if (!(self = [super initWithCommand:command])) return nil;
    _vertexBindings = [A840MTLBindings new];
    _fragmentBindings = [A840MTLBindings new];
    _stateDirty = YES;
    _state.viewport_count = _state.scissor_count = 1;
    _state.line_width = 1;
    _state.front_clockwise = true; /* Metal default frontFacingWinding is MTLWindingClockwise. */
    _state.sample_mask = UINT16_MAX;

    A840RtRenderPassDesc descriptor{};
    descriptor.sample_count = 1;
    BOOL nativeAttachments = YES;
    uint32_t naFlags = 0u;
    uint32_t badFmt = 0u, badLvl = 0u, badSlc = 0u;
    id<MTLTexture> first = nil;
    NSUInteger firstLevel = 0u;
    auto resolveAttachmentTarget = [&](MTLRenderPassAttachmentDescriptor *att, A840RtTexture *base) -> A840RtTexture * {
        if (!base || (att.level == 0u && att.slice == 0u)) return base;
        A840RtTexture *viewTex = nullptr;
        {
            if (a840_rt_texture_create_view(command.owner.runtime, base, base->mtl_pixel_format,
                                            A840_TEX_2D, (uint32_t)att.level, 1u,
                                            (uint32_t)att.slice, 1u, false, nullptr, &viewTex) == A840_RT_OK && viewTex) {
                if (_transientAttachmentViewCount < 2u * A840_MAX_COLOR_TARGETS + 4u) {
                    _transientAttachmentViews[_transientAttachmentViewCount++] = viewTex;
                }
                return viewTex;
            }
        }
        return nullptr;
    };
    auto resolveResolveTarget = [&](MTLRenderPassAttachmentDescriptor *att, A840RtTexture *base) -> A840RtTexture * {
        if (!base || (att.resolveLevel == 0u && att.resolveSlice == 0u)) return base;
        A840RtTexture *viewTex = nullptr;
        {
            if (a840_rt_texture_create_view(command.owner.runtime, base, base->mtl_pixel_format,
                                            A840_TEX_2D, (uint32_t)att.resolveLevel, 1u,
                                            (uint32_t)att.resolveSlice, 1u, false, nullptr, &viewTex) == A840_RT_OK && viewTex) {
                if (_transientAttachmentViewCount < 2u * A840_MAX_COLOR_TARGETS + 4u) {
                    _transientAttachmentViews[_transientAttachmentViewCount++] = viewTex;
                }
                return viewTex;
            }
        }
        return nullptr;
    };
    for (unsigned i = 0; i < A840_MAX_COLOR_TARGETS; ++i) {
        MTLRenderPassColorAttachmentDescriptor *attachment = original.colorAttachments[i];
        id<MTLTexture> texture = attachment.texture;
        [command useWrittenResource:texture];
        [command useWrittenResource:attachment.resolveTexture];
        if (attachment.resolveTexture) descriptor.has_msaa_resolve = true;
        if (!texture) continue;
        if (!first) { first = texture; firstLevel = attachment.level; }
        descriptor.color_count = i + 1;
        _colorTextures[i] = texture;
        _colorTextureCount = i + 1u;
        A840RtTexture *baseTex = nativeTexture(texture, command.owner);
        if (texture.storageMode == MTLStorageModeMemoryless) descriptor.has_memoryless_attachment = true;
        if (texture.sampleCount > descriptor.sample_count) descriptor.sample_count = (uint32_t)texture.sampleCount;
        if (!attachmentShape(attachment)) { nativeAttachments = NO; naFlags |= 2u; badLvl = (uint32_t)attachment.level; badSlc = (uint32_t)attachment.slice; }
        else { descriptor.color_targets[i] = resolveAttachmentTarget(attachment, baseTex); }
        _colorTargetNatives[i] = descriptor.color_targets[i];
        if (!descriptor.color_targets[i]) { nativeAttachments = NO; naFlags |= 1u; badFmt = (uint32_t)texture.pixelFormat; badLvl = (uint32_t)attachment.level; badSlc = (uint32_t)attachment.slice; }
        if (attachment.resolveTexture) {
            if (i == 0u) _colorResolve0 = attachment.resolveTexture;
            A840RtTexture *resBase = nativeTexture(attachment.resolveTexture, command.owner);
            descriptor.color_resolve_targets[i] = resolveResolveTarget(attachment, resBase);
            if (!descriptor.color_resolve_targets[i]) {
                nativeAttachments = NO; naFlags |= 32u; badFmt = (uint32_t)attachment.resolveTexture.pixelFormat;
            }
        }
        descriptor.color_memoryless[i] = (texture.storageMode == MTLStorageModeMemoryless);
        switch (attachment.loadAction) {
        case MTLLoadActionDontCare: descriptor.color_load_action[i] = A840_RT_LOAD_DONT_CARE; break;
        case MTLLoadActionLoad:     descriptor.color_load_action[i] = A840_RT_LOAD_LOAD; break;
        case MTLLoadActionClear:    descriptor.color_load_action[i] = A840_RT_LOAD_CLEAR; break;
        default:                    descriptor.color_load_action[i] = A840_RT_LOAD_AUTO; break;
        }
        switch (attachment.storeAction) {
        case MTLStoreActionDontCare:                  descriptor.color_store_action[i] = A840_RT_STORE_DONT_CARE; break;
        case MTLStoreActionStore:                     descriptor.color_store_action[i] = A840_RT_STORE_STORE; break;
        case MTLStoreActionMultisampleResolve:        descriptor.color_store_action[i] = A840_RT_STORE_RESOLVE; break;
        case MTLStoreActionStoreAndMultisampleResolve:descriptor.color_store_action[i] = A840_RT_STORE_STORE_AND_RESOLVE; break;
        default:                                      descriptor.color_store_action[i] = A840_RT_STORE_AUTO; break;
        }
        if (attachment.loadAction == MTLLoadActionClear) {
            descriptor.color_clear[i] = true;
            if (!convertClear(texture, attachment.clearColor, descriptor.color_clear_values[i],
                              descriptor.color_clear_rgba_f32[i], &descriptor.color_clear_is_f32[i])) {
                nativeAttachments = NO; naFlags |= 4u; badFmt = (uint32_t)texture.pixelFormat;
            }
        }
    }

    MTLRenderPassAttachmentDescriptor *depth = original.depthAttachment, *stencil = original.stencilAttachment;
    MTLRenderPassAttachmentDescriptor *dsList[2] = {depth, stencil};
    for (unsigned idx = 0u; idx < 2u; ++idx) {
        MTLRenderPassAttachmentDescriptor *attachment = dsList[idx];
        if (!attachment) continue;
        [command useWrittenResource:attachment.texture];
        [command useWrittenResource:attachment.resolveTexture];
        if (attachment.resolveTexture) descriptor.has_msaa_resolve = true;
        if (!attachment.texture) continue;
        if (!first) { first = attachment.texture; firstLevel = attachment.level; }
        if (attachment.texture.storageMode == MTLStorageModeMemoryless) {
            descriptor.has_memoryless_attachment = true;
            _hasMemorylessDepth = YES;
        }
        if (attachment.texture.sampleCount > descriptor.sample_count)
            descriptor.sample_count = (uint32_t)attachment.texture.sampleCount;
        if (!attachmentShape(attachment)) { nativeAttachments = NO; naFlags |= 8u; badLvl = (uint32_t)attachment.level; badSlc = (uint32_t)attachment.slice; }
    }
    _depthTextureObj = depth.texture;
    _stencilTextureObj = stencil.texture;
    descriptor.depth_target = (depth && attachmentShape(depth)) ? resolveAttachmentTarget(depth, nativeTexture(depth.texture, command.owner)) : nullptr;
    descriptor.stencil_target = (stencil && attachmentShape(stencil)) ? resolveAttachmentTarget(stencil, nativeTexture(stencil.texture, command.owner)) : nullptr;
    _hasDepthTarget = (descriptor.depth_target != nullptr);
    _hasStencilTarget = (descriptor.stencil_target != nullptr);
    _hasCombinedDepth24Stencil8 = (descriptor.depth_target != nullptr && descriptor.depth_target->mtl_pixel_format == 255u);
    if (original.depthAttachment && descriptor.depth_target) {
        descriptor.depth_memoryless = (original.depthAttachment.texture.storageMode == MTLStorageModeMemoryless);
        switch (original.depthAttachment.loadAction) {
        case MTLLoadActionDontCare: descriptor.depth_load_action = A840_RT_LOAD_DONT_CARE; break;
        case MTLLoadActionLoad:     descriptor.depth_load_action = A840_RT_LOAD_LOAD; break;
        case MTLLoadActionClear:    descriptor.depth_load_action = A840_RT_LOAD_CLEAR; break;
        default:                    descriptor.depth_load_action = A840_RT_LOAD_AUTO; break;
        }
        switch (original.depthAttachment.storeAction) {
        case MTLStoreActionDontCare:                  descriptor.depth_store_action = A840_RT_STORE_DONT_CARE; break;
        case MTLStoreActionStore:                     descriptor.depth_store_action = A840_RT_STORE_STORE; break;
        case MTLStoreActionMultisampleResolve:        descriptor.depth_store_action = A840_RT_STORE_RESOLVE; break;
        case MTLStoreActionStoreAndMultisampleResolve:descriptor.depth_store_action = A840_RT_STORE_STORE_AND_RESOLVE; break;
        default:                                      descriptor.depth_store_action = A840_RT_STORE_AUTO; break;
        }
        if (original.depthAttachment.loadAction == MTLLoadActionClear) {
            descriptor.depth_clear = true;
            descriptor.depth_clear_value = (float)original.depthAttachment.clearDepth;
        }
    }
    if (original.stencilAttachment && descriptor.stencil_target) {
        descriptor.stencil_memoryless = (original.stencilAttachment.texture.storageMode == MTLStorageModeMemoryless);
        switch (original.stencilAttachment.loadAction) {
        case MTLLoadActionDontCare: descriptor.stencil_load_action = A840_RT_LOAD_DONT_CARE; break;
        case MTLLoadActionLoad:     descriptor.stencil_load_action = A840_RT_LOAD_LOAD; break;
        case MTLLoadActionClear:    descriptor.stencil_load_action = A840_RT_LOAD_CLEAR; break;
        default:                    descriptor.stencil_load_action = A840_RT_LOAD_AUTO; break;
        }
        switch (original.stencilAttachment.storeAction) {
        case MTLStoreActionDontCare:                  descriptor.stencil_store_action = A840_RT_STORE_DONT_CARE; break;
        case MTLStoreActionStore:                     descriptor.stencil_store_action = A840_RT_STORE_STORE; break;
        case MTLStoreActionMultisampleResolve:        descriptor.stencil_store_action = A840_RT_STORE_RESOLVE; break;
        case MTLStoreActionStoreAndMultisampleResolve:descriptor.stencil_store_action = A840_RT_STORE_STORE_AND_RESOLVE; break;
        default:                                      descriptor.stencil_store_action = A840_RT_STORE_AUTO; break;
        }
        if (original.stencilAttachment.loadAction == MTLLoadActionClear) {
            descriptor.stencil_clear = true;
            descriptor.stencil_clear_value = original.stencilAttachment.clearStencil;
        }
    }
    if ((depth.texture && !descriptor.depth_target && depth.texture.storageMode != MTLStorageModeMemoryless) ||
        (stencil.texture && !descriptor.stencil_target && stencil.texture.storageMode != MTLStorageModeMemoryless)) {
        nativeAttachments = NO; naFlags |= 16u;
        badFmt = (uint32_t)(depth.texture ? depth.texture.pixelFormat : stencil.texture.pixelFormat);
    }

    if (first) {
        const uint32_t pw = (uint32_t)((first.width >> firstLevel) ? (first.width >> firstLevel) : 1u);
        const uint32_t ph = (uint32_t)((first.height >> firstLevel) ? (first.height >> firstLevel) : 1u);
        _passWidth = pw;
        _passHeight = ph;
        /* Flip Metal clip-space +Y up to upper-left framebuffer coordinates using negative viewport height. */
        _state.viewports[0] = {0.0f, (float)ph, (float)pw, -(float)ph, 0.0f, 1.0f};
        _state.scissors[0] = {0, 0, pw, ph};
    }

    char scope[A840_HWTEST_SCOPE_MAX_BYTES];
    if (a840_hwtest_phase3_get_scope((__bridge void *)command, scope, sizeof(scope))) {
        if (std::strcmp(scope, "force_gmem_96x32") == 0) {
            _useGmemScope = YES;
        } else if (std::strcmp(scope, "ubwc6_sample") == 0) {
            [command notePhase3UbwcExecuted:NO];
        }
    }

    {
        if (!command.wantsRaw) return self;
        A840ProdRenderQuery prodQuery{};
        prodQuery.color_attachment_count = descriptor.color_count;
        prodQuery.sample_count = descriptor.sample_count;
        prodQuery.uses_gmem = _useGmemScope ? true : false;
        prodQuery.has_memoryless_attachment = descriptor.has_memoryless_attachment;
        prodQuery.has_msaa_resolve = descriptor.has_msaa_resolve;
        const A840ProdDecision route = a840_prod_route_render(command.owner.productionRouter, &prodQuery);
        if (route.status != A840_PROD_OK || route.target != A840_PROD_ROUTE_NATIVE ||
            !nativeAttachments || !first || first.width > UINT32_MAX || first.height > UINT32_MAX) {
            [command recordFailure:A840_RT_UNSUPPORTED
                            reason:[NSString stringWithFormat:@"rp_unsup rs=%d rt=%d na=%u f=%u l=%u s=%u cc=%u sc=%u first=%d",
                                    (int)route.status, (int)route.target, naFlags, badFmt, badLvl, badSlc,
                                    descriptor.color_count, descriptor.sample_count, first ? 1 : 0]];
        } else {
            A840RtRenderPassDesc passDesc = descriptor;
            passDesc.has_memoryless_attachment = false;
            /* sys036: sys035-bisect proved pure SYSMEM eliminates 100% of 4x4 icon black dots.
             * Keep iconservicesagent permanently on SYSMEM (zero runtime FPS cost since icons
             * cache in MappedImageCache/IconsCache), while backboardd/apps run full GMEM. */
            passDesc.allow_gmem = !a840diag::isIconServicesProcess();
            _pendingPassDesc = passDesc;
            _pendingPassValid = YES;
            if (__builtin_expect(passDesc.sample_count > 1u, 0)) {
                _mkIsolateMsaa = YES;
                _mkOrigHasResolve = passDesc.has_msaa_resolve ? YES : NO;
                std::memcpy(_mkOrigColorStore, passDesc.color_store_action, sizeof(_mkOrigColorStore));
            }
            for (uint32_t hi = 0u; hi < _colorTextureCount; ++hi) {
                if ([(id)_colorTextures[hi] isKindOfClass:A840MTLAllocation.class] &&
                    ((A840MTLAllocation *)_colorTextures[hi]).heapSubAlloc != nullptr) {
                    _anyHeapAttachment = YES;
                    break;
                }
            }
            if (!_anyHeapAttachment && depth.texture &&
                [(id)depth.texture isKindOfClass:A840MTLAllocation.class] &&
                ((A840MTLAllocation *)depth.texture).heapSubAlloc != nullptr) {
                _anyHeapAttachment = YES;
            }
            _canParkForFusion = (!_useGmemScope &&
                                 !passDesc.has_msaa_resolve &&
                                 passDesc.sample_count == 1u &&
                                 passDesc.color_count > 0u &&
                                 original.visibilityResultBuffer == nil);

            /* sys025 (AdrenoMetal 1e18f81 OPT-PF Part A + NativeMetal 9a5ddbd):
             * Attempt safe same-CB adjacent render-encoder fusion with any parked pass. */
            A840MTLRenderEncoder *parked = [command takeParkedRenderEncoder];
            if (parked) {
                int rejectKind = 0;
                if (_canParkForFusion && [parked canFuseWithNextDesc:&passDesc rejectKind:&rejectKind]) {
                    if (parked->_native != nullptr) {
                        _native = parked->_native;
                        parked->_native = nullptr;
                        /* Propagate fused pass final store actions into the active native pass. */
                        for (uint32_t ci = 0u; ci < passDesc.color_count; ++ci) {
                            if (passDesc.color_store_action[ci] == A840_RT_STORE_STORE) {
                                (void)a840_rt_render_set_color_store_action(_native, ci, A840_RT_STORE_STORE);
                            }
                        }
                        if (passDesc.depth_target && passDesc.depth_store_action == A840_RT_STORE_STORE) {
                            (void)a840_rt_render_set_depth_store_action(_native, A840_RT_STORE_STORE);
                        }
                        if (passDesc.stencil_target && passDesc.stencil_store_action == A840_RT_STORE_STORE) {
                            (void)a840_rt_render_set_stencil_store_action(_native, A840_RT_STORE_STORE);
                        }
                        _drawCount = parked->_drawCount;
                        _usesFbfetch = parked->_usesFbfetch;
                        _passHasUavWrite = parked->_passHasUavWrite;
                        _hasMemorylessDepth = _hasMemorylessDepth || parked->_hasMemorylessDepth;
                        _dirtyFullPass = (_drawCount > 0u);
                        _dirtyRectCount = 0u;
                        for (uint32_t vi = 0u; vi < parked->_transientAttachmentViewCount; ++vi) {
                            if (parked->_transientAttachmentViews[vi] &&
                                _transientAttachmentViewCount < 2u * A840_MAX_COLOR_TARGETS + 4u) {
                                _transientAttachmentViews[_transientAttachmentViewCount++] =
                                    parked->_transientAttachmentViews[vi];
                                parked->_transientAttachmentViews[vi] = nullptr;
                            }
                        }
                        parked->_transientAttachmentViewCount = 0u;
                        parked->_finalized = YES;
                        /* Reset dynamic state at fused seam per NativeMetal 9a5ddbd:
                         * _state already holds Metal defaults (FRONT_CW=true, full viewport/scissor,
                         * depth/stencil disabled, blendColor=0); _stateEmitted=NO forces full emit! */
                        [command.owner recordFusedRenderPass];
                    } else if (parked->_pendingPassValid) {
                        /* Both passes are lazy (parked had 0 draws, e.g. clear-only -> draw):
                         * fold parked pass's load/clear actions into this encoder! */
                        for (uint32_t ci = 0u; ci < _pendingPassDesc.color_count; ++ci) {
                            if (_pendingPassDesc.color_load_action[ci] == A840_RT_LOAD_LOAD &&
                                parked->_pendingPassDesc.color_load_action[ci] == A840_RT_LOAD_CLEAR) {
                                _pendingPassDesc.color_load_action[ci] = A840_RT_LOAD_CLEAR;
                                _pendingPassDesc.color_clear[ci] = parked->_pendingPassDesc.color_clear[ci];
                                _pendingPassDesc.color_clear_is_f32[ci] = parked->_pendingPassDesc.color_clear_is_f32[ci];
                                std::memcpy(_pendingPassDesc.color_clear_values[ci],
                                            parked->_pendingPassDesc.color_clear_values[ci],
                                            sizeof(_pendingPassDesc.color_clear_values[ci]));
                                std::memcpy(_pendingPassDesc.color_clear_rgba_f32[ci],
                                            parked->_pendingPassDesc.color_clear_rgba_f32[ci],
                                            sizeof(_pendingPassDesc.color_clear_rgba_f32[ci]));
                            }
                        }
                        if (_pendingPassDesc.depth_target &&
                            _pendingPassDesc.depth_load_action == A840_RT_LOAD_LOAD &&
                            parked->_pendingPassDesc.depth_load_action == A840_RT_LOAD_CLEAR) {
                            _pendingPassDesc.depth_load_action = A840_RT_LOAD_CLEAR;
                            _pendingPassDesc.depth_clear = parked->_pendingPassDesc.depth_clear;
                            _pendingPassDesc.depth_clear_value = parked->_pendingPassDesc.depth_clear_value;
                        }
                        if (_pendingPassDesc.stencil_target &&
                            _pendingPassDesc.stencil_load_action == A840_RT_LOAD_LOAD &&
                            parked->_pendingPassDesc.stencil_load_action == A840_RT_LOAD_CLEAR) {
                            _pendingPassDesc.stencil_load_action = A840_RT_LOAD_CLEAR;
                            _pendingPassDesc.stencil_clear = parked->_pendingPassDesc.stencil_clear;
                            _pendingPassDesc.stencil_clear_value = parked->_pendingPassDesc.stencil_clear_value;
                        }
                        _anyHeapAttachment = _anyHeapAttachment || parked->_anyHeapAttachment;
                        parked->_finalized = YES;
                        [command.owner recordFusedRenderPass];
                    } else {
                        [command.owner recordFusedRejectAction];
                        [parked finalizeParkedNativePass];
                    }
                } else {
                    if (rejectKind == 1) {
                        [command.owner recordFusedRejectTarget];
                        if (__builtin_expect(a840diag::isBackboardProcess(), 0)) {
                            static std::atomic<uint32_t> sFuseMissLog{0u};
                            const uint32_t fidx = sFuseMissLog.fetch_add(1u, std::memory_order_relaxed);
                            if (fidx < 8u) {
                                const A840RtRenderPassDesc &pv = parked->_pendingPassDesc;
                                const A840RtTexture *pt = pv.color_count > 0u ? pv.color_targets[0] : nullptr;
                                const A840RtTexture *nt = passDesc.color_count > 0u ? passDesc.color_targets[0] : nullptr;
                                char msg[96] = {};
                                snprintf(msg, sizeof(msg),
                                         "A840FUSEMISS #%u %llu:%ux%u/%u->%llu:%ux%u/%u c%u/%u d%d/%d",
                                         fidx,
                                         static_cast<unsigned long long>(pt ? pt->bo_handle : 0u),
                                         pt ? pt->width : 0u, pt ? pt->height : 0u,
                                         pt ? pt->mtl_pixel_format : 0u,
                                         static_cast<unsigned long long>(nt ? nt->bo_handle : 0u),
                                         nt ? nt->width : 0u, nt ? nt->height : 0u,
                                         nt ? nt->mtl_pixel_format : 0u,
                                         pv.color_count, passDesc.color_count,
                                         pv.depth_target != nullptr ? 1 : 0,
                                         passDesc.depth_target != nullptr ? 1 : 0);
                                a840diag::reportText(msg);
                            }
                        }
                    } else {
                        [command.owner recordFusedRejectAction];
                    }
                    [parked finalizeParkedNativePass];
                }
            }
            if (__builtin_expect(a840diag::isMapKitProcess(), 0)) {
                static std::atomic<uint32_t> sMkRpLog{0u};
                const uint32_t ridx = sMkRpLog.fetch_add(1u, std::memory_order_relaxed);
                if (ridx < 4u) {
                    const A840RtTexture *ct = passDesc.color_count > 0u ? passDesc.color_targets[0] : nullptr;
                    const uint32_t df = passDesc.depth_target ? passDesc.depth_target->mtl_pixel_format : 0u;
                    char msg[96] = {};
                    snprintf(msg, sizeof(msg),
                             "A840MK rp#%u %ux%u f%u s%u d%u cl=%d/%d/%d r%d m%d",
                             ridx, ct ? ct->width : 0u, ct ? ct->height : 0u,
                             ct ? ct->mtl_pixel_format : 0u, passDesc.sample_count, df,
                             passDesc.color_clear[0] ? 1 : 0, passDesc.depth_clear ? 1 : 0,
                             passDesc.stencil_clear ? 1 : 0, passDesc.has_msaa_resolve ? 1 : 0,
                             passDesc.has_memoryless_attachment ? 1 : 0);
                    a840diag::reportText(msg);
                }
            }
            if (_useGmemScope) {
                /* Hwtest scope: start immediately without deferring. */
                (void)[self ensureNativePassStartedForDraw:YES isFetchedColor:NO];
            }
        }
    }
    return self;
}

static bool a840RtTargetsMatch(const A840RtTexture *a, const A840RtTexture *b)
{
    if (a == b) return true;
    if (!a || !b) return false;
    return a->bo_handle == b->bo_handle &&
           a->gpu_va == b->gpu_va &&
           a->mtl_pixel_format == b->mtl_pixel_format &&
           a->width == b->width &&
           a->height == b->height &&
           a->tile_mode == b->tile_mode &&
           a->samples == b->samples;
}

static bool a840FusionActionsCompatible(uint8_t prevStore, uint8_t nextLoad, uint8_t nextStore)
{
    if (nextLoad == A840_RT_LOAD_CLEAR) return false;
    if (prevStore == A840_RT_STORE_RESOLVE || prevStore == A840_RT_STORE_STORE_AND_RESOLVE ||
        nextStore == A840_RT_STORE_RESOLVE || nextStore == A840_RT_STORE_STORE_AND_RESOLVE) {
        return false;
    }
    if (prevStore == A840_RT_STORE_DONT_CARE && nextLoad == A840_RT_LOAD_LOAD) return false;
    if (prevStore == A840_RT_STORE_DONT_CARE && nextStore == A840_RT_STORE_STORE) return false;
    return true;
}

- (BOOL)canFuseWithNextDesc:(const A840RtRenderPassDesc *)next rejectKind:(int *)rejectKind
{
    if (rejectKind) *rejectKind = 2;
    if (a840diag::isIconServicesProcess()) return NO; /* sys036: match dot-free iconservicesagent SYSMEM path */
    if (!next || !_pendingPassValid || !_canParkForFusion || _usedFenceOrBarrier || _finalized) return NO;
    if (_native && !a840_rt_render_has_ib2_headroom(_native)) return NO;
    const A840RtRenderPassDesc &prev = _pendingPassDesc;
    if (prev.color_count != next->color_count || prev.color_count == 0u) {
        if (rejectKind) *rejectKind = 1;
        return NO;
    }
    if (prev.sample_count != 1u || next->sample_count != 1u ||
        prev.has_msaa_resolve || next->has_msaa_resolve) {
        return NO;
    }
    for (uint32_t i = 0u; i < prev.color_count; ++i) {
        if (!a840RtTargetsMatch(prev.color_targets[i], next->color_targets[i])) {
            if (rejectKind) *rejectKind = 1;
            return NO;
        }
        if (prev.color_targets[i] &&
            !a840FusionActionsCompatible(prev.color_store_action[i],
                                         next->color_load_action[i],
                                         next->color_store_action[i])) {
            return NO;
        }
    }
    if (!a840RtTargetsMatch(prev.depth_target, next->depth_target)) {
        if (rejectKind) *rejectKind = 1;
        return NO;
    }
    if (prev.depth_target &&
        !a840FusionActionsCompatible(prev.depth_store_action,
                                     next->depth_load_action,
                                     next->depth_store_action)) {
        return NO;
    }
    if (!a840RtTargetsMatch(prev.stencil_target, next->stencil_target)) {
        if (rejectKind) *rejectKind = 1;
        return NO;
    }
    if (prev.stencil_target &&
        !a840FusionActionsCompatible(prev.stencil_store_action,
                                     next->stencil_load_action,
                                     next->stencil_store_action)) {
        return NO;
    }
    if (rejectKind) *rejectKind = 0;
    return YES;
}

- (BOOL)ensureNativePassStartedForDraw:(BOOL)forDraw isFetchedColor:(BOOL)isFetchedColor
{
    if (_native) return YES;
    if (!_pendingPassValid || !self.command.wantsRaw) return NO;

    A840RtRenderPassDesc passDesc = _pendingPassDesc;
    if (!_useGmemScope) {
        /* Mesa 85fda3b36405 tu_autotune.cc:1780-1810 smart GMEM vs SYSMEM policy:
         *  - 0-draw clear-only passes -> SYSMEM (fast A2D BLIT_EVENT_CLEAR, ~0.15ms vs 1.5ms GMEM).
         *  - All-LOAD+STORE passes (no CLEAR, no DONT_CARE, no memoryless, no depth discard):
         *      * Partial dirty scissor (<25% area, or <50% area without FetchedColor) -> SYSMEM
         *        (eliminates sys024 1.24ms -> 3.39ms idle/partial-update GMEM regression!).
         *      * Large >=64bpp (RGBA16F) multi-tile LOAD+STORE without FetchedColor -> SYSMEM
         *        (avoids 50 MB DRAM LOAD_GMEM + STORE_GMEM round-trip!).
         *  - Passes with CLEAR / DONT_CARE / memoryless / depth-discard / large FetchedColor -> GMEM! */
        bool allLoadAndStore = (passDesc.color_count > 0u);
        for (uint32_t i = 0u; i < passDesc.color_count; ++i) {
            if (!passDesc.color_targets[i]) continue;
            if (passDesc.color_memoryless[i] ||
                passDesc.color_load_action[i] == A840_RT_LOAD_CLEAR ||
                passDesc.color_load_action[i] == A840_RT_LOAD_DONT_CARE ||
                passDesc.color_store_action[i] == A840_RT_STORE_DONT_CARE) {
                allLoadAndStore = false;
                break;
            }
        }
        if (allLoadAndStore && passDesc.depth_target) {
            if (passDesc.depth_memoryless ||
                passDesc.depth_load_action == A840_RT_LOAD_CLEAR ||
                passDesc.depth_load_action == A840_RT_LOAD_DONT_CARE ||
                passDesc.depth_store_action == A840_RT_STORE_DONT_CARE) {
                allLoadAndStore = false;
            }
        }
        if (allLoadAndStore && passDesc.stencil_target) {
            if (passDesc.stencil_memoryless ||
                passDesc.stencil_load_action == A840_RT_LOAD_CLEAR ||
                passDesc.stencil_load_action == A840_RT_LOAD_DONT_CARE ||
                passDesc.stencil_store_action == A840_RT_STORE_DONT_CARE) {
                allLoadAndStore = false;
            }
        }
        if (!forDraw) {
            passDesc.prefer_sysmem = true;
        } else if (allLoadAndStore) {
            const uint64_t surfArea = (uint64_t)_passWidth * (uint64_t)_passHeight;
            bool isSmallDirty = false;
            bool isHalfDirty = false;
            if (_state.scissor_count == 1u && surfArea > 0u) {
                const uint64_t scArea = (uint64_t)_state.scissors[0].width * (uint64_t)_state.scissors[0].height;
                isSmallDirty = (scArea * 4u < surfArea);
                isHalfDirty = (scArea * 2u < surfArea);
            }
            const bool isLargeWide = (surfArea >= UINT64_C(512) * 512u) &&
                passDesc.color_targets[0] && passDesc.color_targets[0]->format_caps &&
                passDesc.color_targets[0]->format_caps->block_bits >= 64u;
            /* sys031 (NativeMetal PR #36 f66b2d2 + PR #37): pure 1x color LOAD+STORE passes with
             * no FetchedColor and no depth/stencil avoid full-surface GMEM LOAD+STORE DRAM copies
             * by rendering directly in SYSMEM (hot in SLC/CCU); all CLEAR/DONT_CARE/memoryless/DS/
             * FetchedColor (Liquid Glass) passes stay on-chip in GMEM with scissor clipping. */
            const bool isPureColorLoadStore = (!isFetchedColor &&
                                               passDesc.color_count == 1u &&
                                               !passDesc.depth_target &&
                                               !passDesc.stencil_target);
            if (isPureColorLoadStore ||
                (isSmallDirty && !isFetchedColor) ||
                (isHalfDirty && !isFetchedColor) ||
                (isLargeWide && !isFetchedColor)) {
                passDesc.prefer_sysmem = true;
            }
        }
    }

    const A840RtStatus st = a840_rt_cb_begin_render_pass(self.command.native, &passDesc, &_native);
    if (st == A840_RT_OK && _native) {
        if (_anyHeapAttachment && !a840_rt_render_is_gmem(_native)) {
            (void)a840_rt_render_barrier(_native,
                A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_CCU_FLUSH_DEPTH |
                A840_RT_CACHE_UCHE_CLEAN | A840_CACHE_CCU_INV_COLOR |
                A840_RT_CACHE_CCU_INV_DEPTH | A840_CACHE_UCHE_INV, true, true);
        }
        return YES;
    }
    A840RtTexture *c0 = passDesc.color_count ? passDesc.color_targets[0] : nullptr;
    [self.command recordFailure:(st == A840_RT_FALLBACK_REQUIRED ? A840_RT_UNSUPPORTED : st)
                         reason:[NSString stringWithFormat:@"begin_render_pass st=%d cf0=%u/%u df=%u/%u sf=%u/%u sc=%u res=%d",
                                 (int)st,
                                 c0 ? c0->mtl_pixel_format : 0u, c0 ? c0->tile_mode : 0u,
                                 passDesc.depth_target ? passDesc.depth_target->mtl_pixel_format : 0u,
                                 passDesc.depth_target ? passDesc.depth_target->tile_mode : 0u,
                                 passDesc.stencil_target ? passDesc.stencil_target->mtl_pixel_format : 0u,
                                 passDesc.stencil_target ? passDesc.stencil_target->tile_mode : 0u,
                                 passDesc.sample_count, passDesc.has_msaa_resolve ? 1 : 0]];
    return NO;
}

- (void)finalizeParkedNativePass
{
    if (_finalized) return;
    _finalized = YES;
    if (!_native && _pendingPassValid && self.command.wantsRaw) {
        /* 0-draw render pass: emit clear only if any attachment actually has MTLLoadActionClear. */
        bool hasAnyClear = _pendingPassDesc.depth_clear || _pendingPassDesc.stencil_clear;
        for (uint32_t i = 0u; i < _pendingPassDesc.color_count && !hasAnyClear; ++i) {
            if (_pendingPassDesc.color_clear[i]) hasAnyClear = true;
        }
        if (hasAnyClear) {
            (void)[self ensureNativePassStartedForDraw:NO isFetchedColor:NO];
        }
    }
    uint32_t realTw = 0u, realTh = 0u, realTx = 0u, realTy = 0u;
    const BOOL realGmem = (_native != nullptr) &&
        a840_rt_render_get_gmem_plan_dims(_native, &realTw, &realTh, &realTx, &realTy);
    if (_native) {
        if (self.command.wantsRaw) {
            A840RtTexture *ct0Snap = (_colorTextureCount > 0u) ? nativeTexture(_colorTextures[0], self.command.owner) : nullptr;
            a840diag::noteRenderPassEnd(_passWidth, _passHeight, _drawCount,
                                        ct0Snap ? ct0Snap->mtl_pixel_format : 0u,
                                        realGmem ? true : false,
                                        static_cast<uint32_t>(_pendingPassDesc.color_load_action[0]),
                                        static_cast<uint32_t>(_pendingPassDesc.color_store_action[0]));
            if (__builtin_expect(a840diag::isWebKitGpuProcess(), 0)) {
                id<MTLTexture> outTex = (_pendingPassDesc.has_msaa_resolve && _colorResolve0)
                    ? _colorResolve0
                    : (_colorTextureCount > 0u ? _colorTextures[0] : nil);
                IOSurfaceRef wkSurf = (outTex && [outTex respondsToSelector:@selector(iosurface)])
                    ? outTex.iosurface : nullptr;
                const char *wkPipe = a840diag::wkSnap().lastPipe;
                const uint32_t wkFmt = ct0Snap ? ct0Snap->mtl_pixel_format : 0u;
                const uint32_t wkDFmt = _pendingPassDesc.depth_target ? _pendingPassDesc.depth_target->mtl_pixel_format : 0u;
                a840diag::noteWkRpEnd(_passWidth, _passHeight,
                                      wkFmt,
                                      _pendingPassDesc.sample_count,
                                      ct0Snap ? ct0Snap->tile_mode : 9u,
                                      wkDFmt,
                                      _pendingPassDesc.has_msaa_resolve,
                                      wkSurf != nullptr,
                                      realGmem ? true : false,
                                      static_cast<uint32_t>(_pendingPassDesc.color_load_action[0]),
                                      static_cast<uint32_t>(_pendingPassDesc.color_store_action[0]),
                                      _drawCount, wkPipe);
                const bool wkIsGlPx = a840diag::isWebGlShaderName(wkPipe) ||
                                      _pendingPassDesc.has_msaa_resolve ||
                                      (_pendingPassDesc.sample_count > 1u) ||
                                      (_pendingPassDesc.depth_target != nullptr);
                if (wkSurf && wkIsGlPx && _drawCount > 0u && _passWidth >= 256u && _passHeight >= 256u) {
                    [self.command recordWkGlSurface:wkSurf width:_passWidth height:_passHeight
                                                fmt:wkFmt res:_pendingPassDesc.has_msaa_resolve ? YES : NO
                                               gmem:realGmem draws:_drawCount pipe:wkPipe];
                }
            }
            const A840RtStatus st = a840_rt_render_end_pass(_native);
            if (st != A840_RT_OK) [self.command recordFailure:st reason:@"rp_end"];
        }
        a840_rt_render_destroy(_native);
        _native = nullptr;
    }
    /* Wave 33: only run deferred MSAA resolve when SYSMEM single-draw isolation actually split the pass!
     * Wave 31 left draw-splitting inside isMapKitProcess() while enabling _mkIsolateMsaa globally, which
     * caused non-MapKit GMEM MSAA passes (e.g. MercuryPosterExtension lockscreen wallpaper) to run a
     * second CLEAR(black) pass that overwrote the resolved wallpaper texture with solid black. */
    if (__builtin_expect(_mkDidSplitSysmem && _mkOrigHasResolve && _drawCount > 0u, 0) && self.command.wantsRaw) {
        _pendingPassDesc.has_msaa_resolve = true;
        for (uint32_t ci = 0u; ci < A840_MAX_COLOR_TARGETS; ++ci) {
            _pendingPassDesc.color_clear[ci] = false;
            if (_pendingPassDesc.color_targets[ci]) {
                _pendingPassDesc.color_load_action[ci] = A840_RT_LOAD_LOAD;
            }
        }
        std::memcpy(_pendingPassDesc.color_store_action, _mkOrigColorStore, sizeof(_mkOrigColorStore));
        if ([self ensureNativePassStartedForDraw:NO isFetchedColor:NO] && _native) {
            (void)a840_rt_render_end_pass(_native);
            a840_rt_render_destroy(_native);
            _native = nullptr;
            [self.command mkFlushSingleDrawSync];
        }
    }
    if (_passWidth && _passHeight) {
        const BOOL gmemFlag = _useGmemScope || realGmem;
        const uint32_t tw = realGmem ? realTw : (_useGmemScope ? 96u : 0u);
        const uint32_t th = realGmem ? realTh : (_useGmemScope ? 32u : 0u);
        const uint32_t tx = realGmem ? realTx : (tw ? (_passWidth + tw - 1u) / tw : 0u);
        const uint32_t ty = realGmem ? realTy : (th ? (_passHeight + th - 1u) / th : 0u);
        [self.command notePhase3RenderPass:gmemFlag
                           memorylessDepth:_hasMemorylessDepth
                              fbfetchDraws:_usesFbfetch ? _drawCount : 0u
                                     tileW:tw tileH:th tilesX:tx tilesY:ty];
    }
}

- (void)dealloc
{
    a840_rt_render_destroy(_native);
    _native = nullptr;
    for (uint32_t i = 0u; i < _transientAttachmentViewCount; ++i) {
        if (_transientAttachmentViews[i]) {
            a840_rt_texture_release(_transientAttachmentViews[i]);
            _transientAttachmentViews[i] = nullptr;
        }
    }
    _transientAttachmentViewCount = 0u;
}
- (void)endNative
{
    if (!_mkIsolateMsaa && _canParkForFusion && !_usedFenceOrBarrier && self.command.wantsRaw &&
        (_native == nullptr || a840_rt_render_has_ib2_headroom(_native))) {
        [self.command parkRenderEncoder:self];
        return;
    }
    [self finalizeParkedNativePass];
}
static uint8_t a840MapStoreAction(MTLStoreAction action)
{
    switch (action) {
    case MTLStoreActionDontCare:                   return A840_RT_STORE_DONT_CARE;
    case MTLStoreActionStore:                      return A840_RT_STORE_STORE;
    case MTLStoreActionMultisampleResolve:         return A840_RT_STORE_RESOLVE;
    case MTLStoreActionStoreAndMultisampleResolve: return A840_RT_STORE_STORE_AND_RESOLVE;
    default:                                       return A840_RT_STORE_AUTO;
    }
}
- (void)setColorStoreAction:(MTLStoreAction)storeAction atIndex:(NSUInteger)colorAttachmentIndex
{
    if (![self checkActive] || colorAttachmentIndex >= A840_MAX_COLOR_TARGETS) return;
    const uint8_t mapped = a840MapStoreAction(storeAction);
    _pendingPassDesc.color_store_action[colorAttachmentIndex] = mapped;
    if (_native) {
        (void)a840_rt_render_set_color_store_action(_native, (uint32_t)colorAttachmentIndex, mapped);
    }
}
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)storeActionOptions atIndex:(NSUInteger)colorAttachmentIndex
{
    (void)storeActionOptions;
    (void)colorAttachmentIndex;
}
- (void)setDepthStoreAction:(MTLStoreAction)storeAction
{
    if (![self checkActive]) return;
    const uint8_t mapped = a840MapStoreAction(storeAction);
    _pendingPassDesc.depth_store_action = mapped;
    if (_native) {
        (void)a840_rt_render_set_depth_store_action(_native, mapped);
    }
}
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)storeActionOptions
{
    (void)storeActionOptions;
}
- (void)setStencilStoreAction:(MTLStoreAction)storeAction
{
    if (![self checkActive]) return;
    const uint8_t mapped = a840MapStoreAction(storeAction);
    _pendingPassDesc.stencil_store_action = mapped;
    if (_native) {
        (void)a840_rt_render_set_stencil_store_action(_native, mapped);
    }
}
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)storeActionOptions
{
    (void)storeActionOptions;
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline
{
    if (![self checkActive]) return;
    if (_pipeline == pipeline) return;
    if ([(id)pipeline isKindOfClass:A840MTLRenderPipelineState.class] && pipeline.device != self.device)
        [self.command recordFailure:A840_RT_WRONG_DEVICE reason:@"rp_pipe_dev"];
    _pipeline = pipeline;
}
- (void)setViewport:(MTLViewport)viewport
{
    if (![self checkActive]) return;
    const A840Viewport next = {(float)viewport.originX, (float)(viewport.originY + viewport.height),
        (float)viewport.width, -(float)viewport.height, (float)viewport.znear, (float)viewport.zfar};
    if (_state.viewport_count == 1u &&
        std::memcmp(&_state.viewports[0], &next, sizeof(next)) == 0) return;
    _state.viewport_count = 1;
    _state.viewports[0] = next;
    _stateDirty = YES;
}
- (void)setViewports:(const MTLViewport [])viewports count:(NSUInteger)count
{
    if (![self checkActive] || !viewports || count == 0u || count > A840_MAX_VIEWPORTS) {
        [self.command recordFailure:A840_RT_RANGE_ERROR];
        return;
    }
    _state.viewport_count = (uint32_t)count;
    for (NSUInteger i = 0u; i < count; ++i) {
        _state.viewports[i] = {(float)viewports[i].originX,
            (float)(viewports[i].originY + viewports[i].height),
            (float)viewports[i].width, -(float)viewports[i].height,
            (float)viewports[i].znear, (float)viewports[i].zfar};
    }
    _stateDirty = YES;
}
- (void)setScissorRect:(MTLScissorRect)rect
{
    if (![self checkActive]) return;
    if (rect.x > UINT32_MAX || rect.y > UINT32_MAX || rect.width > UINT32_MAX || rect.height > UINT32_MAX) {
        [self.command recordFailure:A840_RT_RANGE_ERROR];
        return;
    }
    const A840Rect2D next = {(uint32_t)rect.x, (uint32_t)rect.y, (uint32_t)rect.width, (uint32_t)rect.height};
    if (_state.scissor_count == 1u &&
        std::memcmp(&_state.scissors[0], &next, sizeof(next)) == 0) return;
    _state.scissor_count = 1;
    _state.scissors[0] = next;
    if (_stateEmitted) _scissorDirty = YES;
    else _stateDirty = YES;
}
- (void)setScissorRects:(const MTLScissorRect [])scissorRects count:(NSUInteger)count
{
    if (![self checkActive] || !scissorRects || count == 0u || count > A840_MAX_VIEWPORTS) {
        [self.command recordFailure:A840_RT_RANGE_ERROR];
        return;
    }
    _state.scissor_count = (uint32_t)count;
    for (NSUInteger i = 0u; i < count; ++i) {
        _state.scissors[i] = {(uint32_t)scissorRects[i].x, (uint32_t)scissorRects[i].y,
            (uint32_t)scissorRects[i].width, (uint32_t)scissorRects[i].height};
    }
    if (_stateEmitted) _scissorDirty = YES;
    else _stateDirty = YES;
}
- (void)setCullMode:(MTLCullMode)cull
{
    if (![self checkActive]) return;
    const bool cf = (cull == MTLCullModeFront);
    const bool cb = (cull == MTLCullModeBack);
    if (_state.cull_front == cf && _state.cull_back == cb) return;
    _state.cull_front = cf;
    _state.cull_back = cb;
    _stateDirty = YES;
}
- (void)setFrontFacingWinding:(MTLWinding)winding
{
    if (![self checkActive]) return;
    const bool cw = (winding == MTLWindingClockwise);
    if (_state.front_clockwise == cw) return;
    _state.front_clockwise = cw;
    _stateDirty = YES;
}
- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha
{
    if (![self checkActive]) return;
    const float next[4] = {red, green, blue, alpha};
    if (std::memcmp(_state.blend_color, next, sizeof(next)) == 0) return;
    std::memcpy(_state.blend_color, next, sizeof(next));
    if (_stateEmitted) _blendColorDirty = YES;
    else _stateDirty = YES;
}
- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode
{
    if (![self checkActive]) return;
    const bool dc = (depthClipMode == MTLDepthClipModeClamp);
    if (_state.depth_clamp == dc) return;
    _state.depth_clamp = dc;
    _stateDirty = YES;
}
- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp
{
    (void)depthBias;
    (void)slopeScale;
    (void)clamp;
    (void)[self checkActive];
}
- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode
{
    (void)fillMode;
    (void)[self checkActive];
}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)state
{
    if (![self checkActive]) return;
    if (_depthStencilState == state) return;
    if (!state) {
        _depthStencilState = nil;
        _state.depth_test = false;
        _state.depth_write = false;
        _state.stencil_test = false;
        _stateDirty = YES;
        return;
    }
    if (![(id)state isKindOfClass:A840MTLDepthStencilState.class] || state.device != self.device) {
        [self.command recordFailure:A840_RT_WRONG_DEVICE reason:@"rp_ds_dev"];
        return;
    }
    _depthStencilState = (A840MTLDepthStencilState *)state;
    const A840DepthStencilVariantDesc *ds = _depthStencilState.nativeDesc;
    if (ds) {
        const uint8_t prevFrontRef = _state.front.reference;
        const uint8_t prevBackRef = _state.back.reference;
        const bool prevDepthClamp = _state.depth_clamp;
        _state.depth_test = ds->depth_test;
        _state.depth_write = ds->depth_write;
        _state.depth_clamp = prevDepthClamp || ds->depth_clamp;
        _state.depth_compare = ds->depth_compare;
        _state.stencil_test = ds->stencil_test;
        _state.front = ds->front;
        _state.back = ds->back;
        _state.front.reference = prevFrontRef;
        _state.back.reference = prevBackRef;
        _stateDirty = YES;
    }
}
- (void)setStencilReferenceValue:(uint32_t)referenceValue
{
    [self setStencilFrontReferenceValue:referenceValue backReferenceValue:referenceValue];
}
- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue
                   backReferenceValue:(uint32_t)backReferenceValue
{
    if (![self checkActive]) return;
    const uint8_t f = (uint8_t)(frontReferenceValue & 255u);
    const uint8_t b = (uint8_t)(backReferenceValue & 255u);
    if (_state.front.reference == f && _state.back.reference == b) return;
    _state.front.reference = f;
    _state.back.reference = b;
    if (_stateEmitted) _stencilRefDirty = YES;
    else _stateDirty = YES;
}
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset
{
    (void)mode;
    (void)offset;
    (void)[self checkActive];
}
- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const MTLVertexAmplificationViewMapping *)viewMappings
{
    (void)viewMappings;
    if (![self checkActive]) return;
    if (count < 1u || count > A840_VERTEX_AMP_MAX_VIEWS) {
        [self.command recordFailure:A840_RT_UNSUPPORTED];
    }
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage
{
    (void)usage;
    if (![self checkActive]) return;
    [self.command useResource:resource];
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages
{
    (void)usage;
    (void)stages;
    if (![self checkActive]) return;
    [self.command useResource:resource];
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count usage:(MTLResourceUsage)usage
{
    (void)usage;
    if (![self checkActive] || !resources) return;
    for (NSUInteger i = 0u; i < count; ++i) [self.command useResource:resources[i]];
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages
{
    (void)usage;
    (void)stages;
    if (![self checkActive] || !resources) return;
    for (NSUInteger i = 0u; i < count; ++i) [self.command useResource:resources[i]];
}
- (void)useHeap:(id<MTLHeap>)heap
{
    if (![self checkActive]) return;
    [self.command useHeap:heap];
}
- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages
{
    (void)stages;
    if (![self checkActive]) return;
    [self.command useHeap:heap];
}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)count
{
    if (![self checkActive] || !heaps) return;
    for (NSUInteger i = 0u; i < count; ++i) [self.command useHeap:heaps[i]];
}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)count stages:(MTLRenderStages)stages
{
    (void)stages;
    if (![self checkActive] || !heaps) return;
    for (NSUInteger i = 0u; i < count; ++i) [self.command useHeap:heaps[i]];
}
- (void)textureBarrier
{
    /* MTLBarrierScopeRenderTargets (1 << 2) is marked API_UNAVAILABLE(ios) in iOS SDK headers;
     * invoke memoryBarrierWithScope with raw scope value 4u | MTLBarrierScopeTextures. */
    [self memoryBarrierWithScope:(MTLBarrierScope)(MTLBarrierScopeTextures | (1u << 2))
                     afterStages:MTLRenderStageFragment
                    beforeStages:MTLRenderStageFragment];
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope
                   afterStages:(MTLRenderStages)after
                  beforeStages:(MTLRenderStages)before
{
    (void)scope;
    (void)after;
    (void)before;
    if (![self checkActive]) return;
    _usedFenceOrBarrier = YES;
    if (self.command.wantsRaw && [self ensureNativePassStartedForDraw:YES isFetchedColor:NO] && _native) {
        const A840RtStatus st = a840_rt_render_barrier(_native,
            A840_CACHE_CCU_FLUSH_COLOR | A840_RT_CACHE_UCHE_CLEAN |
            A840_CACHE_CCU_INV_COLOR | A840_CACHE_UCHE_INV, true, true);
        if (st != A840_RT_OK) [self.command recordFailure:st reason:@"rp_barrier"];
        _dirtyRectCount = 0u;
        _dirtyFullPass = NO;
        _passHasUavWrite = NO;
    }
}
- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages
{
    (void)fence;
    (void)stages;
    if (![self checkActive]) return;
    _usedFenceOrBarrier = YES;
    if (self.command.wantsRaw && [self ensureNativePassStartedForDraw:YES isFetchedColor:NO] && _native) {
        (void)a840_rt_render_barrier(_native,
            A840_CACHE_CCU_FLUSH_COLOR | A840_RT_CACHE_UCHE_CLEAN |
            A840_CACHE_CCU_INV_COLOR | A840_CACHE_UCHE_INV, true, true);
        _dirtyRectCount = 0u;
        _dirtyFullPass = NO;
        _passHasUavWrite = NO;
    }
}
- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages
{
    (void)fence;
    (void)stages;
    if (![self checkActive]) return;
    _usedFenceOrBarrier = YES;
    if (self.command.wantsRaw && [self ensureNativePassStartedForDraw:YES isFetchedColor:NO] && _native) {
        (void)a840_rt_render_barrier(_native,
            A840_CACHE_CCU_INV_COLOR | A840_CACHE_UCHE_INV, true, true);
    }
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer withRange:(NSRange)executionRange
{
    if (![self checkActive]) return;
    A840MTLCommandBuffer *cb = self.command;
    [cb useResource:indirectCommandBuffer];
    if (![(id)indirectCommandBuffer isKindOfClass:A840MTLIndirectCommandBuffer.class]) {
        [cb recordFailure:A840_RT_WRONG_DEVICE reason:@"wrong_dev_8"];
        return;
    }
    (void)executionRange;
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index fragment:(BOOL)fragment
{
    if (![self checkActive]) return;
    [self.command useResource:buffer];
    [(fragment ? _fragmentBindings : _vertexBindings) setBuffer:buffer offset:offset index:index];
    if (buffer && !nativeBuffer(buffer, self.command.owner) &&
        !([(id)buffer isKindOfClass:A840MTLBuffer.class] && [(A840MTLBuffer *)buffer heapSubAlloc]))
        [self.command recordFailure:A840_RT_WRONG_DEVICE reason:[NSString stringWithFormat:@"rp_buf_dev f=%d i=%lu %s", fragment ? 1 : 0, (unsigned long)index, object_getClassName(buffer)]];
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    [self setBuffer:buffer offset:offset index:index fragment:NO];
}
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range
{
    if (!buffers || !offsets) return;
    for (NSUInteger i = 0u; i < range.length; ++i) [self setVertexBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    if (![self checkActive]) return;
    [_vertexBindings setBufferOffset:offset index:index];
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset
        attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index
{
    if (![self checkActive]) return;
    if (stride != NSUIntegerMax && stride > 4095u) {
        [self.command recordFailure:A840_RT_UNSUPPORTED reason:@"vfd_dyn_stride_range"];
        return;
    }
    [self setBuffer:buffer offset:offset index:index fragment:NO];
    [_vertexBindings setBufferStride:stride index:index];
}
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers
                 offsets:(const NSUInteger [])offsets
        attributeStrides:(const NSUInteger [])strides
               withRange:(NSRange)range
{
    if (!buffers || !offsets || !strides) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        [self setVertexBuffer:buffers[i] offset:offsets[i]
              attributeStride:strides[i] atIndex:range.location + i];
    }
}
- (void)setVertexBufferOffset:(NSUInteger)offset
              attributeStride:(NSUInteger)stride
                      atIndex:(NSUInteger)index
{
    if (![self checkActive]) return;
    if (stride != NSUIntegerMax && stride > 4095u) {
        [self.command recordFailure:A840_RT_UNSUPPORTED reason:@"vfd_dyn_stride_range"];
        return;
    }
    [_vertexBindings setBufferOffset:offset index:index];
    [_vertexBindings setBufferStride:stride index:index];
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length
       attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index
{
    if (![self checkActive]) return;
    if (stride != NSUIntegerMax && stride > 4095u) {
        [self.command recordFailure:A840_RT_UNSUPPORTED reason:@"vfd_dyn_stride_range"];
        return;
    }
    [self setBytes:bytes length:length index:index fragment:NO];
    [_vertexBindings setBufferStride:stride index:index];
}
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    [self setBuffer:buffer offset:offset index:index fragment:YES];
}
- (void)setFragmentBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range
{
    if (!buffers || !offsets) return;
    for (NSUInteger i = 0u; i < range.length; ++i) [self setFragmentBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    if (![self checkActive]) return;
    [_fragmentBindings setBufferOffset:offset index:index];
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)index fragment:(BOOL)fragment
{
    if (!bytes && length) { [self.command recordFailure:A840_RT_INVALID_ARG reason:@"rp_setbytes_null"]; return; }
    if (![self checkActive]) return;
    [(fragment ? _fragmentBindings : _vertexBindings) setRawBytes:bytes length:length index:index];
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
    [self setBytes:bytes length:length index:index fragment:NO];
}
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
    [self setBytes:bytes length:length index:index fragment:YES];
}
- (void)setTexture:(id<MTLTexture>)texture index:(NSUInteger)index fragment:(BOOL)fragment
{
    if (![self checkActive]) return;
    [self.command useResource:texture];
    [(fragment ? _fragmentBindings : _vertexBindings) setTexture:texture index:index];
    if (texture && !nativeTexture(texture, self.command.owner))
        [self.command recordFailure:A840_RT_WRONG_DEVICE reason:[NSString stringWithFormat:@"rp_tex_dev f=%d i=%lu %s", fragment ? 1 : 0, (unsigned long)index, object_getClassName(texture)]];
}
- (void)setVertexTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index
{
    if ([(id)texture isKindOfClass:A840MTLTexture.class]) {
        [(A840MTLTexture *)texture syncCpuShadowIfNeeded];
        [self.command recordYcbcrInputTexture:texture];
    }
    [self setTexture:texture index:index fragment:NO];
}
- (void)setVertexTextures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range
{
    if (!textures) return;
    for (NSUInteger i = 0u; i < range.length; ++i) [self setVertexTexture:textures[i] atIndex:range.location + i];
}
- (void)setFragmentTexture:(id<MTLTexture>)texture
            atTextureIndex:(NSUInteger)textureIndex
              samplerState:(id<MTLSamplerState>)sampler
            atSamplerIndex:(NSUInteger)samplerIndex
{
    [self setFragmentTexture:texture atIndex:textureIndex];
    [self setFragmentSamplerState:sampler atIndex:samplerIndex];
}
- (void)setLineWidth:(float)width { (void)width; }
- (NSUInteger)tileWidth { return 32u; }
- (NSUInteger)tileHeight { return 32u; }
- (void)setTileBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index { (void)buffer; (void)offset; (void)index; }
- (void)setTileBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index { (void)offset; (void)index; }
- (void)setTileBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index { (void)bytes; (void)length; (void)index; }
- (void)setTileTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index { (void)texture; (void)index; }
- (void)setTileSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index { (void)sampler; (void)index; }
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile { (void)threadsPerTile; }
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile inRegion:(MTLRegion)region { (void)threadsPerTile; (void)region; }
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile inRegion:(MTLRegion)region withRenderTargetArrayIndex:(NSUInteger)index { (void)threadsPerTile; (void)region; (void)index; }
- (void)setFragmentTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index
{
    if ([(id)texture isKindOfClass:A840MTLTexture.class]) {
        [(A840MTLTexture *)texture syncCpuShadowIfNeeded];
        [self.command recordYcbcrInputTexture:texture];
    }
    [self setTexture:texture index:index fragment:YES];
}
- (void)setFragmentTextures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range
{
    if (!textures) return;
    for (NSUInteger i = 0u; i < range.length; ++i) [self setFragmentTexture:textures[i] atIndex:range.location + i];
}
- (void)setSampler:(id<MTLSamplerState>)sampler index:(NSUInteger)index fragment:(BOOL)fragment
{
    if (![self checkActive]) return;
    [(fragment ? _fragmentBindings : _vertexBindings) setSampler:sampler index:index];
    if (sampler && (![(id)sampler isKindOfClass:A840MTLSamplerState.class] || sampler.device != self.device))
        [self.command recordFailure:A840_RT_WRONG_DEVICE reason:[NSString stringWithFormat:@"rp_samp_dev f=%d i=%lu %s", fragment ? 1 : 0, (unsigned long)index, object_getClassName(sampler)]];
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index
{
    [self setSampler:sampler index:index fragment:NO];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range
{
    if (!samplers) return;
    for (NSUInteger i = 0u; i < range.length; ++i) [self setVertexSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index
{
    [self setSampler:sampler index:index fragment:YES];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range
{
    if (!samplers) return;
    for (NSUInteger i = 0u; i < range.length; ++i) [self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setSampler:(id<MTLSamplerState>)sampler
       lodMinClamp:(float)lodMinClamp
       lodMaxClamp:(float)lodMaxClamp
           lodBias:(float)lodBias
           hasBias:(BOOL)hasBias
             index:(NSUInteger)index
          fragment:(BOOL)fragment
{
    id<MTLSamplerState> eff = sampler;
    if ([(id)sampler isKindOfClass:A840MTLSamplerState.class]) {
        eff = [(A840MTLSamplerState *)sampler samplerWithLodMinClamp:lodMinClamp
                                                         lodMaxClamp:lodMaxClamp
                                                             lodBias:lodBias
                                                             hasBias:hasBias];
    }
    [self setSampler:eff index:index fragment:fragment];
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler
                  lodMinClamp:(float)lodMinClamp
                  lodMaxClamp:(float)lodMaxClamp
                      atIndex:(NSUInteger)index
{
    [self setSampler:sampler lodMinClamp:lodMinClamp lodMaxClamp:lodMaxClamp lodBias:0.0f hasBias:NO index:index fragment:NO];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers
                  lodMinClamps:(const float [])lodMinClamps
                  lodMaxClamps:(const float [])lodMaxClamps
                     withRange:(NSRange)range
{
    if (!samplers || !lodMinClamps || !lodMaxClamps) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        [self setVertexSamplerState:samplers[i] lodMinClamp:lodMinClamps[i] lodMaxClamp:lodMaxClamps[i] atIndex:range.location + i];
    }
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler
                  lodMinClamp:(float)lodMinClamp
                  lodMaxClamp:(float)lodMaxClamp
                      lodBias:(float)lodBias
                      atIndex:(NSUInteger)index
{
    [self setSampler:sampler lodMinClamp:lodMinClamp lodMaxClamp:lodMaxClamp lodBias:lodBias hasBias:YES index:index fragment:NO];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler
                    lodMinClamp:(float)lodMinClamp
                    lodMaxClamp:(float)lodMaxClamp
                        atIndex:(NSUInteger)index
{
    [self setSampler:sampler lodMinClamp:lodMinClamp lodMaxClamp:lodMaxClamp lodBias:0.0f hasBias:NO index:index fragment:YES];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers
                    lodMinClamps:(const float [])lodMinClamps
                    lodMaxClamps:(const float [])lodMaxClamps
                       withRange:(NSRange)range
{
    if (!samplers || !lodMinClamps || !lodMaxClamps) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        [self setFragmentSamplerState:samplers[i] lodMinClamp:lodMinClamps[i] lodMaxClamp:lodMaxClamps[i] atIndex:range.location + i];
    }
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler
                    lodMinClamp:(float)lodMinClamp
                    lodMaxClamp:(float)lodMaxClamp
                        lodBias:(float)lodBias
                        atIndex:(NSUInteger)index
{
    [self setSampler:sampler lodMinClamp:lodMinClamp lodMaxClamp:lodMaxClamp lodBias:lodBias hasBias:YES index:index fragment:YES];
}
- (void)emitDraw:(const A840RtDrawDesc &)draw
{
    A840MTLCommandBuffer *cb = self.command;
    if (!cb.wantsRaw) return;
    A840MTLRenderPipelineState *state = [(id)_pipeline isKindOfClass:A840MTLRenderPipelineState.class] ?
        (A840MTLRenderPipelineState *)_pipeline : nil;
    if (state && state.device != cb.owner) { [cb recordFailure:A840_RT_WRONG_DEVICE reason:@"rp_draw_pipe_dev"]; return; }
    const A840RtGraphicsProgramDesc *desc = state.nativeDescriptor;
    MTLRenderPipelineDescriptor *configuration = state.configuration;
    if (!desc || !configuration.isRasterizationEnabled || draw.primitive == UINT32_MAX ||
        configuration.maxVertexAmplificationCount > A840_VERTEX_AMP_MAX_VIEWS ||
        !a840_sys_supports_sample_count((uint32_t)(configuration.rasterSampleCount ?: 1u))) {
        [cb recordFailure:A840_RT_UNSUPPORTED reason:@"rp_draw_cfg"];
        return;
    }
    BOOL drawUsesFbfetch = NO;
    if (configuration.fragmentFunction.name &&
        [configuration.fragmentFunction.name containsString:@"fetch"]) {
        _usesFbfetch = YES;
        drawUsesFbfetch = YES;
    }
    if (!drawUsesFbfetch &&
        [cb.owner.pipelineProvider respondsToSelector:@selector(planUsesFetchedColor:)] &&
        [cb.owner.pipelineProvider planUsesFetchedColor:state.plan]) {
        _usesFbfetch = YES;
        drawUsesFbfetch = YES;
    }
    if (![self ensureNativePassStartedForDraw:YES isFetchedColor:drawUsesFbfetch]) return;
    {
        if (_boundPipeline != state) {
            A840RtRenderStateDesc nextBlendState{};
            if (!pipelineBlend(configuration, &nextBlendState)) {
                [cb recordFailure:A840_RT_UNSUPPORTED reason:@"rp_blend_unsup"];
                return;
            }
            const bool blendChanged = (!_stateEmitted) ||
                (std::memcmp(_state.color_blends, nextBlendState.color_blends, sizeof(_state.color_blends)) != 0);
            if (blendChanged) {
                std::memcpy(_state.color_blends, nextBlendState.color_blends, sizeof(_state.color_blends));
            }
            const uint32_t fsFlags = desc->emit_desc.fs.stage ? desc->emit_desc.fs.stage->flags_out : 0u;
            const bool nextLateZ = ((fsFlags & 1u) == 0u) || ((fsFlags & 2u) != 0u) ||
                                   (desc->emit_desc.depth_output < A840_REGID_UNUSED) ||
                                   (desc->emit_desc.stencil_output < A840_REGID_UNUSED) ||
                                   (desc->emit_desc.sample_mask_output < A840_REGID_UNUSED);
            const A840RtStatus st = a840_rt_render_set_program(_native, desc);
            if (st != A840_RT_OK) { const auto &ed = desc->emit_desc; [cb recordFailure:st reason:[NSString stringWithFormat:@"render_set_program st=%d vs(c=%u ig=%u dw=%u fr=%d hr=%d pvt=%u) fs(c=%u ig=%u dw=%u fr=%d hr=%d pvt=%u) vid=%u pos=%u vinc=%u varc=%u c0=%u/%u fc=%u/%u", (int)st, ed.vs.stage->constlen_vec4, ed.vs.stage->instruction_groups, ed.vs.stage->isa_dwords, ed.vs.stage->max_full_reg, ed.vs.stage->max_half_reg, ed.vs.stage->private_mem_bytes, ed.fs.stage->constlen_vec4, ed.fs.stage->instruction_groups, ed.fs.stage->isa_dwords, ed.fs.stage->max_full_reg, ed.fs.stage->max_half_reg, ed.fs.stage->private_mem_bytes, (unsigned)ed.vertex_id, (unsigned)ed.position, ed.vertex_input_count, ed.varying_count, (unsigned)ed.colors[0].regid, (unsigned)ed.colors[0].component_mask, (unsigned)ed.fs_inputs.frag_coord, (unsigned)ed.fs_inputs.frag_coord_mask]]; return; }
            _boundPipeline = state;
            _lastBindPlan = nil;
            if (blendChanged || !_stateEmitted || nextLateZ != _boundForceLateZ) {
                _boundForceLateZ = nextLateZ;
                _stateDirty = YES;
            }
        }
        /* sys026 (NativeMetal PR #12): serialize overlapping primitives in FetchedColor draws
         * via GRAS_SC_CNTL.SINGLE_PRIM_MODE = FLUSH_PER_OVERLAP_AND_OVERWRITE (0x8). */
        const bool wantRof = drawUsesFbfetch ? true : false;
        if (_state.raster_order_feedback != wantRof) {
            _state.raster_order_feedback = wantRof;
            _stateDirty = YES;
        }
        if (!_stateEmitted || _stateDirty) {
            A840RtRenderStateDesc effectiveState = _state;
            if (!_hasDepthTarget) {
                effectiveState.depth_test = false;
                effectiveState.depth_write = false;
            }
            if (!_hasStencilTarget && !_hasCombinedDepth24Stencil8) {
                effectiveState.stencil_test = false;
            }
            const A840RtStatus st = a840_rt_render_set_state(_native, &effectiveState);
            if (st != A840_RT_OK) {
                [cb recordFailure:st reason:[NSString stringWithFormat:@"render_set_state st=%d hd=%d hs=%d dt=%d dw=%d stn=%d",
                                             (int)st, _hasDepthTarget ? 1 : 0, _hasStencilTarget ? 1 : 0,
                                             effectiveState.depth_test ? 1 : 0, effectiveState.depth_write ? 1 : 0,
                                             effectiveState.stencil_test ? 1 : 0]];
                return;
            }
            _stateEmitted = YES;
            _stateDirty = NO;
            _scissorDirty = NO;
            _blendColorDirty = NO;
            _stencilRefDirty = NO;
            /* sys029 (NativeMetal PR #23 03526a4): re-emit fresh VFD/bindless/push state
             * after any mid-pass full render-state transition (fixes needBind==0 after set_state). */
            _lastBindPlan = nil;
        } else {
            if (_scissorDirty) {
                const A840RtStatus st = a840_rt_render_set_scissors(_native, _state.scissors, _state.scissor_count);
                if (st != A840_RT_OK) { [cb recordFailure:st reason:[NSString stringWithFormat:@"render_set_scissors failed st=%d", (int)st]]; return; }
                _scissorDirty = NO;
            }
            if (_blendColorDirty) {
                const A840RtStatus st = a840_rt_render_set_blend_color(_native, _state.blend_color);
                if (st != A840_RT_OK) { [cb recordFailure:st reason:[NSString stringWithFormat:@"render_set_blend failed st=%d", (int)st]]; return; }
                _blendColorDirty = NO;
            }
            if (_stencilRefDirty) {
                const A840RtStatus st = a840_rt_render_set_stencil_ref(_native, _state.front.reference, _state.back.reference);
                if (st != A840_RT_OK) { [cb recordFailure:st reason:[NSString stringWithFormat:@"render_set_stencil failed st=%d", (int)st]]; return; }
                _stencilRefDirty = NO;
            }
        }
        const BOOL needBind = (_lastBindPlan != state.plan ||
                               _lastBindVsGen != _vertexBindings->_generation ||
                               _lastBindFsGen != _fragmentBindings->_generation);
        if (needBind) {
            A840RtStatus bindSt = A840_RT_OK;
            if ([cb.owner.pipelineProvider respondsToSelector:@selector(bindRender:plan:vertexBindings:fragmentBindings:colorTargets:colorTargetNatives:colorTargetCount:)]) {
                __unsafe_unretained id<MTLTexture> rawColors[A840_MAX_COLOR_TARGETS] = {};
                const uint32_t colorLim = _colorTextureCount < A840_MAX_COLOR_TARGETS ? _colorTextureCount : A840_MAX_COLOR_TARGETS;
                for (uint32_t ci = 0u; ci < colorLim; ++ci) rawColors[ci] = _colorTextures[ci];
                bindSt = [cb.owner.pipelineProvider bindRender:_native plan:state.plan
                    vertexBindings:_vertexBindings fragmentBindings:_fragmentBindings
                      colorTargets:rawColors colorTargetNatives:_colorTargetNatives colorTargetCount:colorLim];
            } else if ([cb.owner.pipelineProvider respondsToSelector:@selector(bindRender:plan:vertexBindings:fragmentBindings:colorTargets:colorTargetCount:)]) {
                __unsafe_unretained id<MTLTexture> rawColors[A840_MAX_COLOR_TARGETS] = {};
                const uint32_t colorLim = _colorTextureCount < A840_MAX_COLOR_TARGETS ? _colorTextureCount : A840_MAX_COLOR_TARGETS;
                for (uint32_t ci = 0u; ci < colorLim; ++ci) rawColors[ci] = _colorTextures[ci];
                bindSt = [cb.owner.pipelineProvider bindRender:_native plan:state.plan
                    vertexBindings:_vertexBindings fragmentBindings:_fragmentBindings
                      colorTargets:rawColors colorTargetCount:colorLim];
            } else {
                bindSt = [cb.owner.pipelineProvider bindRender:_native plan:state.plan
                    vertexBindings:_vertexBindings fragmentBindings:_fragmentBindings];
            }
            if (bindSt != A840_RT_OK) { [cb recordFailure:bindSt reason:[NSString stringWithFormat:@"bindRender failed st=%d", (int)bindSt]]; return; }
            _lastBindPlan = state.plan;
            _lastBindVsGen = _vertexBindings->_generation;
            _lastBindFsGen = _fragmentBindings->_generation;
        }
        /* Adreno 840 Color CCU is not coherent with TPL1/UCHE.
         * Optimization (sys020):
         *  1. Pure FetchedColor ([[color(N)]]) only reads gl_FragCoord.xy inside its own scissor:
         *     skip the CCU barrier completely when disjoint from all dirty rects since last flush!
         *  2. When no UAV writes occurred since last barrier (!_passHasUavWrite), emit ONLY
         *     CCU_FLUSH_COLOR | UCHE_INV (keeping Color CCU hot & avoiding full UCHE L2 DRAM flush).
         *  3. Never omit UCHE_CLEAN before UCHE_INV when _passHasUavWrite is true! */
        BOOL isFetchedColor = NO;
        BOOL isSelfSample = NO;
        if ([cb.owner.pipelineProvider respondsToSelector:@selector(planUsesFetchedColor:)] &&
            [cb.owner.pipelineProvider planUsesFetchedColor:state.plan]) {
            _usesFbfetch = YES;
            isFetchedColor = YES;
        }
        if (_drawCount > 0u && (_dirtyFullPass || _dirtyRectCount > 0u) && _colorTextureCount > 0u) {
            A840MTLBindings *bArr[2] = {_vertexBindings, _fragmentBindings};
            for (uint32_t ci = 0u; ci < _colorTextureCount && !isSelfSample; ++ci) {
                A840RtTexture *ct = nativeTexture(_colorTextures[ci], cb.owner);
                if (!ct) continue;
                const uint64_t targetBo = ct->bo_handle;
                for (int bi = 0; bi < 2 && !isSelfSample; ++bi) {
                    A840MTLBindings *b = bArr[bi];
                    uint64_t lo = b->_texMaskLo;
                    while (lo) {
                        const uint32_t idx = static_cast<uint32_t>(__builtin_ctzll(lo));
                        lo &= lo - 1u;
                        A840RtTexture *rt = nativeTexture(b->_texs[idx], cb.owner);
                        if (rt && rt->bo_handle == targetBo) { isSelfSample = YES; break; }
                    }
                    uint64_t hi = b->_texMaskHi;
                    while (hi && !isSelfSample) {
                        const uint32_t idx = 64u + static_cast<uint32_t>(__builtin_ctzll(hi));
                        hi &= hi - 1u;
                        A840RtTexture *rt = nativeTexture(b->_texs[idx], cb.owner);
                        if (rt && rt->bo_handle == targetBo) { isSelfSample = YES; break; }
                    }
                }
            }
        }
        BOOL needsCcuBarrier = NO;
        if (_drawCount > 0u && (_dirtyFullPass || _dirtyRectCount > 0u)) {
            if (isSelfSample) {
                needsCcuBarrier = YES;
            } else if (isFetchedColor) {
                if (_dirtyFullPass || _state.scissor_count != 1u) {
                    needsCcuBarrier = YES;
                } else {
                    const A840Rect2D &cur = _state.scissors[0];
                    for (uint32_t di = 0u; di < _dirtyRectCount; ++di) {
                        if (a840RectsOverlap(cur, _dirtyRects[di])) {
                            needsCcuBarrier = YES;
                            break;
                        }
                    }
                }
                [cb.owner recordFbBarrierEmitted:needsCcuBarrier];
            }
        } else if (isFetchedColor) {
            [cb.owner recordFbBarrierEmitted:NO];
        }
        const BOOL isGmem = a840_rt_render_is_gmem(_native);
        if (isGmem && isFetchedColor && a840_rt_render_consume_gmem_blit_clean(_native)) {
            /* Mesa tu_cmd_buffer.cc:5961-5977: BLIT_EVENT load/clear into GMEM must emit
             * CCU_RESOLVE_CLEAN + UCHE_INV before first TILE6_2 FetchedColor read. */
            const A840RtStatus cst = a840_rt_render_barrier(
                _native, A840_RT_CACHE_CCU_RESOLVE_CLEAN | A840_CACHE_UCHE_INV, false, true);
            if (cst != A840_RT_OK) {
                [cb recordFailure:cst reason:[NSString stringWithFormat:@"gmem_blit_clean st=%d", (int)cst]];
                return;
            }
        }
        if (isGmem && isSelfSample && !isFetchedColor && !a840_rt_render_is_gmem_multitile(_native)) {
            const A840RtStatus fst = a840_rt_render_gmem_flush_to_sysmem(_native);
            if (fst != A840_RT_OK) {
                [cb recordFailure:fst reason:[NSString stringWithFormat:@"gmem_self_flush st=%d", (int)fst]];
                return;
            }
            needsCcuBarrier = NO;
            _dirtyRectCount = 0u;
            _dirtyFullPass = NO;
            _passHasUavWrite = NO;
        }
        if (needsCcuBarrier) {
            uint32_t mask;
            bool waitMem;
            if (isGmem && !_passHasUavWrite) {
                /* sys025 (Mesa tu_cmd_buffer.cc:371-411 + NativeMetal emitter.cpp:758):
                 * On-chip GMEM FetchedColor uses silicon-calibrated fb_lite (UCHE_INV+WFI only,
                 * ZERO CCU_FLUSH_COLOR!) or Mesa single-WFI CCU_FLUSH_COLOR+UCHE_INV fallback. */
                mask = a840_rt_get_gmem_fb_lite()
                    ? A840_CACHE_UCHE_INV
                    : (A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV);
                waitMem = false;
            } else if (_passHasUavWrite) {
                mask = A840_CACHE_CCU_FLUSH_COLOR | A840_RT_CACHE_UCHE_CLEAN |
                       A840_CACHE_CCU_INV_COLOR | A840_CACHE_UCHE_INV;
                waitMem = true;
            } else {
                mask = A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV;
                waitMem = true;
            }
            const A840RtStatus bst = a840_rt_render_barrier(_native, mask, waitMem, true);
            if (bst != A840_RT_OK) {
                [cb recordFailure:bst reason:[NSString stringWithFormat:@"render_ccu_barrier st=%d", (int)bst]];
                return;
            }
            _dirtyRectCount = 0u;
            _dirtyFullPass = NO;
            _passHasUavWrite = NO;
        }
        if (!_passHasUavWrite &&
            [cb.owner.pipelineProvider respondsToSelector:@selector(planUsesUavWrite:)] &&
            [cb.owner.pipelineProvider planUsesUavWrite:state.plan]) {
            _passHasUavWrite = YES;
        }
        const A840RtStatus drawSt = a840_rt_render_draw(_native, &draw);
        if (drawSt != A840_RT_OK) {
            [cb recordFailure:drawSt reason:[NSString stringWithFormat:@"render_draw failed st=%d", (int)drawSt]];
            return;
        }
        if (!_dirtyFullPass) {
            if (_state.scissor_count != 1u || _dirtyRectCount >= 32u) {
                _dirtyFullPass = YES;
            } else {
                const A840Rect2D &s = _state.scissors[0];
                if ((s.x == 0u && s.y == 0u && s.width >= _passWidth && s.height >= _passHeight) ||
                    (s.width == 0u || s.height == 0u)) {
                    if (s.width > 0u && s.height > 0u) _dirtyFullPass = YES;
                } else {
                    /* Pad by 16px X / 4px Y so 64B CCU cache-line neighbors stay coherent. */
                    const uint32_t x0 = (s.x > 16u) ? (s.x - 16u) : 0u;
                    const uint32_t y0 = (s.y > 4u) ? (s.y - 4u) : 0u;
                    const uint64_t x1raw = (uint64_t)s.x + s.width + 16u;
                    const uint64_t y1raw = (uint64_t)s.y + s.height + 4u;
                    const uint32_t x1 = (x1raw > _passWidth && _passWidth > 0u) ? _passWidth : (uint32_t)x1raw;
                    const uint32_t y1 = (y1raw > _passHeight && _passHeight > 0u) ? _passHeight : (uint32_t)y1raw;
                    _dirtyRects[_dirtyRectCount++] = {x0, y0, (x1 > x0) ? (x1 - x0) : 0u, (y1 > y0) ? (y1 - y0) : 0u};
                }
            }
        }
        if (__builtin_expect(a840diag::isMapKitProcess(), 0)) {
            const char *lbl = ([_pipeline isKindOfClass:A840MTLRenderPipelineState.class] &&
                               ((A840MTLRenderPipelineState *)_pipeline).label.length)
                                  ? ((A840MTLRenderPipelineState *)_pipeline).label.UTF8String
                                  : nullptr;
            [self.command noteMkDrawIndexed:(draw.index_type != A840_INDEX_NONE) label:lbl];
        }
        if (__builtin_expect(_mkIsolateMsaa, 0) && _native && !a840_rt_render_is_gmem(_native)) {
            _mkDidSplitSysmem = YES;
                if (_mkOrigHasResolve) {
                    for (uint32_t ci = 0u; ci < _colorTextureCount && ci < A840_MAX_COLOR_TARGETS; ++ci) {
                        (void)a840_rt_render_set_color_store_action(_native, ci, A840_RT_STORE_STORE);
                    }
                }
                (void)a840_rt_render_end_pass(_native);
                a840_rt_render_destroy(_native);
                _native = nullptr;
                [self.command mkFlushSingleDrawSync];
                _boundPipeline = nil;
                _lastBindPlan = nil;
                _stateEmitted = NO;
                _stateDirty = YES;
                _dirtyRectCount = 0u;
                _dirtyFullPass = NO;
                _passHasUavWrite = NO;
                for (uint32_t ci = 0u; ci < A840_MAX_COLOR_TARGETS; ++ci) {
                    _pendingPassDesc.color_clear[ci] = false;
                    if (_pendingPassDesc.color_targets[ci]) {
                        _pendingPassDesc.color_load_action[ci] = A840_RT_LOAD_LOAD;
                    }
                }
                _pendingPassDesc.depth_clear = false;
                if (_pendingPassDesc.depth_target) _pendingPassDesc.depth_load_action = A840_RT_LOAD_LOAD;
                _pendingPassDesc.stencil_clear = false;
            if (_pendingPassDesc.stencil_target) _pendingPassDesc.stencil_load_action = A840_RT_LOAD_LOAD;
            _pendingPassDesc.has_msaa_resolve = false;
        }
        if (__builtin_expect(a840diag::isIconServicesProcess(), 0) && _drawCount == 0u) {
            static std::atomic<uint32_t> sIcoLog{0u};
            const uint32_t iidx = sIcoLog.fetch_add(1u, std::memory_order_relaxed);
            if (iidx < 8u) {
                A840RtTexture *ct0 = (_colorTextureCount > 0u) ? nativeTexture(_colorTextures[0], cb.owner) : nullptr;
                char msg[96] = {};
                snprintf(msg, sizeof(msg), "A840ICO #%u %ux%u f=%u t=%u s=%u l=%u/%u gm=%d fbf=%d",
                         iidx, _passWidth, _passHeight,
                         ct0 ? ct0->mtl_pixel_format : 0u,
                         ct0 ? ct0->tile_mode : 9u,
                         ct0 ? ct0->samples : 0u,
                         static_cast<unsigned>(_pendingPassDesc.color_load_action[0]),
                         static_cast<unsigned>(_pendingPassDesc.color_store_action[0]),
                         isGmem ? 1 : 0, isFetchedColor ? 1 : 0);
                a840diag::reportText(msg);
            }
            (void)iidx;
        }
        _drawCount++;
    }
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
{
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:1 baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start
           vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
{
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:instances baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start
           vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base
{
    if (![self checkActive]) return;
    if (start > UINT32_MAX || count > UINT32_MAX || instances > UINT32_MAX || base > UINT32_MAX) {
        [self.command recordFailure:A840_RT_RANGE_ERROR];
        return;
    }
    A840RtDrawDesc draw{};
    draw.primitive = primitiveType(type);
    draw.index_type = A840_INDEX_NONE;
    draw.count = (uint32_t)count;
    draw.instance_count = (uint32_t)instances;
    draw.first_vertex = (uint32_t)start;
    draw.first_instance = (uint32_t)base;
    if (count && instances) {
        a840diag::noteWkDraw(false, draw.count, 0u);
        [self emitDraw:draw];
    }
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
              indexBufferOffset:(NSUInteger)offset
{
    [self drawIndexedPrimitives:type indexCount:count indexType:indexType indexBuffer:indexBuffer
               indexBufferOffset:offset instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
              indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances
{
    [self drawIndexedPrimitives:type indexCount:count indexType:indexType indexBuffer:indexBuffer
              indexBufferOffset:offset instanceCount:instances baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
              indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances
                     baseVertex:(NSInteger)vertex baseInstance:(NSUInteger)base
{
    if (![self checkActive]) return;
    [self.command useResource:indexBuffer];
    if (!count || !instances || !self.command.wantsRaw) return;
    A840RtBuffer *buffer = nativeBuffer(indexBuffer, self.command.owner);
    const A840IndexType encodedType = indexType == MTLIndexTypeUInt16 ? A840_INDEX_UINT16 :
        indexType == MTLIndexTypeUInt32 ? A840_INDEX_UINT32 : A840_INDEX_NONE;
    if (!buffer || encodedType == A840_INDEX_NONE || count > UINT32_MAX ||
        instances > UINT32_MAX || base > UINT32_MAX || vertex < INT32_MIN || vertex > INT32_MAX ||
        offset > indexBuffer.length || (indexBuffer.length - offset) / (NSUInteger)encodedType > UINT32_MAX) {
        [self.command recordFailure:A840_RT_UNSUPPORTED];
        return;
    }
    A840RtDrawDesc draw{};
    draw.primitive = primitiveType(type);
    draw.index_type = encodedType;
    draw.count = (uint32_t)count;
    draw.instance_count = (uint32_t)instances;
    draw.first_instance = (uint32_t)base;
    draw.base_vertex = (int32_t)vertex;
    draw.index_capacity = (uint32_t)((indexBuffer.length - offset) / (NSUInteger)encodedType);
    draw.index_buffer = buffer;
    draw.index_offset = offset;
    a840diag::noteWkDraw(true, draw.count, static_cast<uint32_t>(draw.index_type));
    [self emitDraw:draw];
}
- (void)drawPrimitives:(MTLPrimitiveType)type indirectBuffer:(id<MTLBuffer>)buffer
          indirectBufferOffset:(NSUInteger)offset
{
    if (![self checkActive]) return;
    A840MTLCommandBuffer *cb = self.command;
    [cb useResource:buffer];
    auto *indBuf = nativeBuffer(buffer, cb.owner);
    if (!indBuf || !indBuf->cpu_ptr || offset + 16u > indBuf->size_bytes) {
        [cb recordFailure:A840_RT_RANGE_ERROR];
        return;
    }
    uint32_t args[4] = {};
    std::memcpy(args, static_cast<const uint8_t *>(indBuf->cpu_ptr) + offset, sizeof(args));
    [self drawPrimitives:type vertexStart:args[2] vertexCount:args[0]
           instanceCount:args[1] baseInstance:args[3]];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
               indirectBuffer:(id<MTLBuffer>)indirectBuffer
         indirectBufferOffset:(NSUInteger)indirectBufferOffset
{
    if (![self checkActive]) return;
    A840MTLCommandBuffer *cb = self.command;
    [cb useResource:indexBuffer];
    [cb useResource:indirectBuffer];
    auto *indBuf = nativeBuffer(indirectBuffer, cb.owner);
    if (!indBuf || !indBuf->cpu_ptr || indirectBufferOffset + 20u > indBuf->size_bytes) {
        [cb recordFailure:A840_RT_RANGE_ERROR];
        return;
    }
    uint32_t args[5] = {};
    std::memcpy(args, static_cast<const uint8_t *>(indBuf->cpu_ptr) + indirectBufferOffset, sizeof(args));
    const NSUInteger stride = (indexType == MTLIndexTypeUInt32) ? 4u : 2u;
    [self drawIndexedPrimitives:type
                     indexCount:args[0]
                      indexType:indexType
                    indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset + (NSUInteger)args[2] * stride
                  instanceCount:args[1]
                     baseVertex:(NSInteger)(int32_t)args[3]
                   baseInstance:args[4]];
}
@end
#pragma clang diagnostic pop
