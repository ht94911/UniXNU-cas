/* SPDX-License-Identifier: MIT */
#ifndef A840_MTL_ENCODERS_H
#define A840_MTL_ENCODERS_H

#import "A840MTLCommand.h"

/* Per-stage Metal slots exposed to the pipeline's binding plan. Inline byte
 * arguments are owned copies. A buffer and inline bytes never share a slot. */
enum {
    A840_BIND_MAX_BUFFERS = 32u,
    A840_BIND_MAX_TEXTURES = 128u,
    A840_BIND_MAX_SAMPLERS = 16u,
    A840_BIND_INLINE_SMALL_BYTES = 256u
};

@interface A840MTLBindings : NSObject {
@public
    /* sys026 (NativeMetal PR #10): _bufs and _texs are strongly retained by
     * A840MTLCommandBuffer._resources before binding; __unsafe_unretained eliminates
     * per-bind/teardown ARC retain/release overhead across 160 resource slots per stage. */
    __unsafe_unretained id<MTLBuffer> _bufs[A840_BIND_MAX_BUFFERS];
    uint64_t _bufOffsets[A840_BIND_MAX_BUFFERS];
    uint32_t _bufStrides[A840_BIND_MAX_BUFFERS];
    uint32_t _bufStrideSetMask;
    uint8_t _inlineSmall[A840_BIND_MAX_BUFFERS][A840_BIND_INLINE_SMALL_BYTES];
    __strong NSData *_inlineBig[A840_BIND_MAX_BUFFERS];
    uint32_t _inlineLens[A840_BIND_MAX_BUFFERS];
    __unsafe_unretained id<MTLTexture> _texs[A840_BIND_MAX_TEXTURES];
    void *_texNatives[A840_BIND_MAX_TEXTURES];
    __strong id<MTLSamplerState> _samps[A840_BIND_MAX_SAMPLERS];
    uint32_t _bufMask;
    uint32_t _inlineMask;
    uint64_t _texMaskLo;
    uint64_t _texMaskHi;
    uint16_t _sampMask;
    uint64_t _generation;
}
@property(nonatomic, readonly) NSDictionary<NSNumber *, id<MTLBuffer>> *buffers;
@property(nonatomic, readonly) NSDictionary<NSNumber *, NSNumber *> *bufferOffsets;
@property(nonatomic, readonly) NSDictionary<NSNumber *, id<MTLTexture>> *textures;
@property(nonatomic, readonly) NSDictionary<NSNumber *, id<MTLSamplerState>> *samplers;
@property(nonatomic, readonly) NSDictionary<NSNumber *, NSData *> *inlineBytes;
@end

@interface A840MTLEncoder : NSObject <MTLCommandEncoder>
@end

@interface A840MTLBlitEncoder : A840MTLEncoder <MTLBlitCommandEncoder>
- (instancetype)initWithCommand:(A840MTLCommandBuffer *)command;
- (BOOL)encodeLinearScanoutBlitFromBuffer:(id<MTLBuffer>)sourceBuffer
                             sourceStride:(uint32_t)sourceStride
                                 toBuffer:(id<MTLBuffer>)destinationBuffer
                        destinationStride:(uint32_t)destinationStride
                                    width:(uint32_t)width
                                   height:(uint32_t)height;
- (BOOL)encodeCachedScanoutBlitFromView:(A840RtTexture *)srcView
                                 toView:(A840RtTexture *)dstView
                                  width:(uint32_t)width
                                 height:(uint32_t)height
                           sourceBuffer:(id<MTLBuffer>)sourceBuffer
                      destinationBuffer:(id<MTLBuffer>)destinationBuffer;
@end

@interface A840MTLComputeEncoder : A840MTLEncoder <MTLComputeCommandEncoder>
- (instancetype)initWithCommand:(A840MTLCommandBuffer *)command dispatchType:(MTLDispatchType)dispatchType;
@end

@interface A840MTLRenderEncoder : A840MTLEncoder <MTLRenderCommandEncoder>
- (instancetype)initWithCommand:(A840MTLCommandBuffer *)command pass:(MTLRenderPassDescriptor *)pass;
@end

#endif /* A840_MTL_ENCODERS_H */
