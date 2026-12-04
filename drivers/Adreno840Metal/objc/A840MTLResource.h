/* SPDX-License-Identifier: MIT */
#ifndef A840_MTL_RESOURCE_H
#define A840_MTL_RESOURCE_H

#import <IOSurface/IOSurfaceRef.h>
#import "A840MTLDevice.h"
#include "../core/a840_heap_allocator.h"
#include "../core/a840_system_frontend_core.h"

@class A840MTLHeap;

/* Pure native Adreno 840 resource wrappers (Wave 12 zero-fallback system frontend). */
@interface A840MTLAllocation : NSObject <MTLResource>
- (instancetype)initWithOwner:(A840MTLDevice *)owner options:(MTLResourceOptions)options;
- (instancetype)initWithOwner:(A840MTLDevice *)owner
                         heap:(A840MTLHeap *)heap
                     subAlloc:(A840HeapSubAlloc *)subAlloc
                      options:(MTLResourceOptions)options;
@property(nonatomic, strong, readonly) A840MTLDevice *owner;
@property(nonatomic, strong, readonly) A840MTLHeap *owningHeap;
@property(nonatomic, readonly) A840HeapSubAlloc *heapSubAlloc;
- (void)retainInFlightUse;
- (void)releaseInFlightUse;
@end

@interface A840MTLBuffer : A840MTLAllocation <MTLBuffer>
- (instancetype)initWithOwner:(A840MTLDevice *)owner native:(A840RtBuffer *)buffer
                      options:(MTLResourceOptions)options;
- (instancetype)initWithOwner:(A840MTLDevice *)owner
                       native:(A840RtBuffer *)buffer
                      options:(MTLResourceOptions)options
                noCopyPointer:(void *)noCopyPointer
                  deallocator:(void (^)(void *, NSUInteger))deallocator;
- (instancetype)initWithOwner:(A840MTLDevice *)owner
                         heap:(A840MTLHeap *)heap
                     subAlloc:(A840HeapSubAlloc *)subAlloc
                      options:(MTLResourceOptions)options;
- (instancetype)initWithOwner:(A840MTLDevice *)owner
                         heap:(A840MTLHeap *)heap
                     subAlloc:(A840HeapSubAlloc *)subAlloc
                       native:(A840RtBuffer *)buffer
                      options:(MTLResourceOptions)options;
@property(nonatomic, readonly) A840RtBuffer *native;
@property(nonatomic, readonly) void *noCopyPointer;
@end

@interface A840MTLTexture : A840MTLAllocation <MTLTexture>
- (instancetype)initWithOwner:(A840MTLDevice *)owner native:(A840RtTexture *)texture
                   descriptor:(MTLTextureDescriptor *)descriptor;
- (instancetype)initWithOwner:(A840MTLDevice *)owner
                       native:(A840RtTexture *)texture
                   descriptor:(MTLTextureDescriptor *)descriptor
                    iosurface:(IOSurfaceRef)iosurface
                        plane:(NSUInteger)plane
                surfaceHandle:(A840SysSurfaceHandle)surfaceHandle;
- (instancetype)initWithOwner:(A840MTLDevice *)owner
               memorylessUbwc:(A840UbwcTexture *)memoryless
                   descriptor:(MTLTextureDescriptor *)descriptor;
- (instancetype)initWithOwner:(A840MTLDevice *)owner
                       native:(A840RtTexture *)texture
               memorylessUbwc:(A840UbwcTexture *)memoryless
                   descriptor:(MTLTextureDescriptor *)descriptor;
- (instancetype)initWithOwner:(A840MTLDevice *)owner
                         heap:(A840MTLHeap *)heap
                     subAlloc:(A840HeapSubAlloc *)subAlloc
                   descriptor:(MTLTextureDescriptor *)descriptor;
- (instancetype)initWithOwner:(A840MTLDevice *)owner
                         heap:(A840MTLHeap *)heap
                     subAlloc:(A840HeapSubAlloc *)subAlloc
                       native:(A840RtTexture *)texture
                   descriptor:(MTLTextureDescriptor *)descriptor;
- (instancetype)initWithOwner:(A840MTLDevice *)owner
                       native:(A840RtTexture *)texture
                   descriptor:(MTLTextureDescriptor *)descriptor
                       buffer:(A840MTLBuffer *)buffer
                 bufferOffset:(NSUInteger)bufferOffset
            bufferBytesPerRow:(NSUInteger)bufferBytesPerRow;
@property(nonatomic, readonly) A840RtTexture *native;
@property(nonatomic, readonly) A840UbwcTexture *memorylessNative;
@property(nonatomic, readonly) A840SysSurfaceHandle surfaceHandle;
@property(nonatomic, readonly) IOSurfaceRef iosurface;
@property(nonatomic, readonly) NSUInteger iosurfacePlane;
@property(nonatomic, readonly) BOOL isB3a8Plane0;
@property(nonatomic, readonly) BOOL isRowShadow;
typedef struct A840YcbcrGpuParams {
    uint32_t width;
    uint32_t height;
    uint32_t luma_offset;
    uint32_t luma_row_bytes;
    uint32_t chroma_offset;
    uint32_t chroma_row_bytes;
    uint32_t chroma_w;
    uint32_t chroma_h;
    uint32_t flags;
    int32_t kb_r;
    int32_t kr_r;
    int32_t kb_g;
    int32_t kr_g;
    int32_t kb_b;
    int32_t kr_b;
    uint32_t pad;
} A840YcbcrGpuParams;

@property(nonatomic, readonly) BOOL isYcbcr2Plane;
@property(nonatomic, readonly) BOOL isYcbcrGpuBacked;
@property(nonatomic, strong) A840MTLSurfaceBoBox *surfaceBoBox;
- (BOOL)isCompressed;
- (void)configureB3a8Plane0Offset:(size_t)plane0Offset
                        plane0Row:(size_t)plane0Row
                     plane1Offset:(size_t)plane1Offset
                        plane1Row:(size_t)plane1Row;
- (void)configureYcbcr2PlaneFormat:(uint32_t)mtlFormat
                            ostype:(uint32_t)ostype
                        lumaOffset:(size_t)lumaOffset
                           lumaRow:(size_t)lumaRow
                      chromaOffset:(size_t)chromaOffset
                         chromaRow:(size_t)chromaRow
                            matrix:(uint32_t)matrix
                         gpuBacked:(BOOL)gpuBacked;
- (BOOL)claimYcbcrGpuConvertParams:(A840YcbcrGpuParams *)outParams;
- (void)configureRowShadowPlaneOffset:(size_t)planeOffset rowBytes:(size_t)rowBytes;
- (void)syncB3a8CpuContentIfNeeded;
- (void)syncYcbcr2PlaneIfNeeded;
- (void)syncCpuShadowIfNeeded;
- (void)markB3a8GpuWriteTarget;
- (void)markGpuWriteTarget;
- (void)flushRowShadowToSurfaceIfNeeded;
+ (void)bumpYcbcrCommitEpoch;
@property(nonatomic, readonly) NSUInteger iosurfaceRotation;
@property(nonatomic, readonly) BOOL isRotatedSurface;
@property(nonatomic, readonly) size_t rotatedPlaneOffset;
@property(nonatomic, readonly) size_t rotatedRowBytes;
@property(nonatomic, readonly) uint32_t rotatedStoredWidth;
@property(nonatomic, readonly) uint32_t rotatedStoredHeight;
@property(nonatomic, assign) BOOL rotatedGpuDirtyFromSurface;
- (NSUInteger)rotation;
- (void)configureRotatedSurfaceRotation:(NSUInteger)rotation
                            planeOffset:(size_t)planeOffset
                               rowBytes:(size_t)rowBytes
                            storedWidth:(uint32_t)storedW
                           storedHeight:(uint32_t)storedH;
@end

@interface A840MTLSamplerState : NSObject <MTLSamplerState>
- (instancetype)initWithOwner:(A840MTLDevice *)owner descriptor:(MTLSamplerDescriptor *)descriptor;
- (A840MTLSamplerState *)samplerWithLodMinClamp:(float)lodMinClamp
                                   lodMaxClamp:(float)lodMaxClamp
                                       lodBias:(float)lodBias
                                       hasBias:(BOOL)hasBias;
@property(nonatomic, readonly) const uint32_t *descriptorWords;
@property(nonatomic, readonly) MTLSamplerDescriptor *descriptor;
@end

@interface A840MTLFence : NSObject <MTLFence>
- (instancetype)initWithOwner:(A840MTLDevice *)owner;
@end

@interface A840MTLComputePipelineState : NSObject <MTLComputePipelineState>
- (instancetype)initWithOwner:(A840MTLDevice *)owner function:(id<MTLFunction>)function
                   descriptor:(const A840RtComputePipelineDesc *)descriptor plan:(id)plan;
@property(nonatomic, readonly) const A840RtComputePipelineDesc *nativeDescriptor;
@property(nonatomic, strong, readonly) id plan;
@end

@interface A840MTLRenderPipelineState : NSObject <MTLRenderPipelineState>
- (instancetype)initWithOwner:(A840MTLDevice *)owner configuration:(MTLRenderPipelineDescriptor *)configuration
                   descriptor:(const A840RtGraphicsProgramDesc *)descriptor plan:(id)plan;
@property(nonatomic, readonly) const A840RtGraphicsProgramDesc *nativeDescriptor;
@property(nonatomic, strong, readonly) MTLRenderPipelineDescriptor *configuration;
@property(nonatomic, strong, readonly) id plan;
@end

#endif /* A840_MTL_RESOURCE_H */
