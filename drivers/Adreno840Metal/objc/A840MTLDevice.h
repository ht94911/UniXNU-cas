/* SPDX-License-Identifier: MIT */
#ifndef A840_MTL_DEVICE_H
#define A840_MTL_DEVICE_H

#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#import <dispatch/dispatch.h>
#import <os/lock.h>
#import "../transport/a840_iokit_transport.h"
#include "../core/a840_production_router.h"
#include "../core/a840_runtime_cmd.h"
#include "../core/a840_system_frontend_core.h"

@class A840MTLDevice, A840MTLBindings, A840MTLTexture, A840MTLScanoutBridge;

/* The bundle's pipeline record provider supplies owned, uploaded compiler
 * output. The returned token keeps every pointed-to record and BO alive.
 * Binding methods consume Metal-indexed snapshots and call the C core's
 * Compute Bindless/Const or Render SDS interfaces. */
@protocol A840MTLPipelineProvider <NSObject>
- (id)prepareCompute:(id<MTLFunction>)function forDevice:(A840MTLDevice *)device
          descriptor:(A840RtComputePipelineDesc *)descriptor;
- (id)prepareRender:(MTLRenderPipelineDescriptor *)pipeline forDevice:(A840MTLDevice *)device
         descriptor:(A840RtGraphicsProgramDesc *)descriptor;
- (A840RtStatus)bindCompute:(A840RtComputeEncoder *)encoder plan:(id)plan
                    bindings:(A840MTLBindings *)bindings;
- (A840RtStatus)bindRender:(A840RtRenderEncoder *)encoder plan:(id)plan
            vertexBindings:(A840MTLBindings *)vertex fragmentBindings:(A840MTLBindings *)fragment;
@optional
- (A840RtStatus)bindCompute:(A840RtComputeEncoder *)encoder plan:(id)plan
                    bindings:(A840MTLBindings *)bindings
                    gridSize:(MTLSize)grid
             threadgroupSize:(MTLSize)local
                  nonuniform:(BOOL)nonuniform;
- (id<MTLLibrary>)defaultLibraryForDevice:(A840MTLDevice *)device;
- (id<MTLLibrary>)libraryWithURL:(NSURL *)url forDevice:(A840MTLDevice *)device error:(NSError **)error;
- (id)prepareComputeWithDescriptor:(MTLComputePipelineDescriptor *)pipelineDescriptor
                         forDevice:(A840MTLDevice *)device
                        descriptor:(A840RtComputePipelineDesc *)descriptor;
- (id)prepareComputeVariantForPlan:(id)plan localSize:(MTLSize)localSize
                         forDevice:(A840MTLDevice *)device
                        descriptor:(A840RtComputePipelineDesc *)descriptor;
- (id)prepareComputeVariantForPlan:(id)plan
                         localSize:(MTLSize)localSize
                   imageblockWidth:(uint32_t)imageblockWidth
                  imageblockHeight:(uint32_t)imageblockHeight
                threadgroupLengths:(const uint32_t *)threadgroupLengths
            threadgroupLengthCount:(uint32_t)threadgroupLengthCount
                         forDevice:(A840MTLDevice *)device
                        descriptor:(A840RtComputePipelineDesc *)descriptor;
- (id)prepareComputeVariantForPlan:(id)plan
                         localSize:(MTLSize)localSize
                   imageblockWidth:(uint32_t)imageblockWidth
                  imageblockHeight:(uint32_t)imageblockHeight
                threadgroupLengths:(const uint32_t *)threadgroupLengths
            threadgroupLengthCount:(uint32_t)threadgroupLengthCount
                       multiRegion:(BOOL)multiRegion
                         forDevice:(A840MTLDevice *)device
                        descriptor:(A840RtComputePipelineDesc *)descriptor;
- (A840RtStatus)bindRender:(A840RtRenderEncoder *)encoder plan:(id)plan
            vertexBindings:(A840MTLBindings *)vertex fragmentBindings:(A840MTLBindings *)fragment
              colorTargets:(id<MTLTexture> const __unsafe_unretained *)colorTargets
          colorTargetCount:(uint32_t)colorTargetCount;
- (A840RtStatus)bindRender:(A840RtRenderEncoder *)encoder plan:(id)plan
            vertexBindings:(A840MTLBindings *)vertex fragmentBindings:(A840MTLBindings *)fragment
              colorTargets:(id<MTLTexture> const __unsafe_unretained *)colorTargets
        colorTargetNatives:(A840RtTexture * const *)colorTargetNatives
          colorTargetCount:(uint32_t)colorTargetCount;
- (BOOL)planUsesFetchedColor:(id)plan;
- (BOOL)planUsesUavWrite:(id)plan;
- (void)compileStatsCount:(uint64_t *)count totalUs:(uint64_t *)totalUs;
- (void)compileStatsCount:(uint64_t *)count totalUs:(uint64_t *)totalUs
                 diskHits:(uint64_t *)diskHits diskMisses:(uint64_t *)diskMisses;
- (void)compileStatsCount:(uint64_t *)count totalUs:(uint64_t *)totalUs
                 diskHits:(uint64_t *)diskHits diskMisses:(uint64_t *)diskMisses
                 seedHits:(uint64_t *)seedHits stageRamHits:(uint64_t *)stageRamHits;
- (uint64_t)fullPlanSeedHits;
- (MTLComputePipelineReflection *)reflectComputeWithDescriptor:(MTLComputePipelineDescriptor *)descriptor;
- (MTLRenderPipelineReflection *)reflectRenderWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor;
@end

@interface A840MTLSurfaceBoBox : NSObject
@property(nonatomic, readonly) A840RtBuffer *native;
@property(nonatomic, readonly) BOOL writable;
@property(nonatomic, readonly) BOOL coherentRo;
@property(nonatomic, readonly) uint64_t alignedAlloc;
@property(nonatomic, strong, readonly) NSValue *cacheKey;
@property(nonatomic, assign) uint32_t activeUsers;
@property(nonatomic, assign) BOOL inIdleLru;
@property(nonatomic, assign) uint64_t idleSinceNs;
- (instancetype)initWithOwner:(A840MTLDevice *)owner
                       native:(A840RtBuffer *)buffer
                    iosurface:(IOSurfaceRef)iosurface
                     writable:(BOOL)writable
                 alignedAlloc:(uint64_t)alignedAlloc
                     cacheKey:(NSValue *)cacheKey;
- (void)releaseNativeNow;
@end

#if !TARGET_OS_OSX
@interface _MTLDevice : NSObject
@end
@interface A840MTLDevice : _MTLDevice <MTLDevice>
#else
@interface A840MTLDevice : NSObject <MTLDevice>
#endif
- (instancetype)init NS_UNAVAILABLE;
- (instancetype)initWithTransport:(A840IokitTransport *)transport
                 pipelineProvider:(id<A840MTLPipelineProvider>)provider
                      processRole:(A840SysProcRole)processRole
                       registryID:(uint64_t)registryID
                            error:(NSError **)error NS_DESIGNATED_INITIALIZER;
- (instancetype)initWithTransport:(A840IokitTransport *)transport
                 pipelineProvider:(id<A840MTLPipelineProvider>)provider
                            error:(NSError **)error;
- (A840MTLTexture *)newNativeUbwcTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                            forScanout:(BOOL)forScanout;
@property(nonatomic, readonly) A840RtDevice *runtime;
@property(nonatomic, readonly) A840IokitWire *wire;
@property(nonatomic, readonly) A840ProdRouter *productionRouter;
@property(nonatomic, readonly) A840SysFrontend *systemFrontend;
@property(nonatomic, readonly) A840SysDeviceCaps systemCaps;
@property(nonatomic, readonly) A840SysProcRole processRole;
@property(nonatomic, strong, readonly) A840MTLScanoutBridge *scanoutBridge;
@property(nonatomic, strong, readonly) id<A840MTLPipelineProvider> pipelineProvider;
@property(nonatomic, strong, readonly) dispatch_queue_t workQueue;
@property(nonatomic, strong, readonly) dispatch_queue_t callbackQueue;
- (A840MTLSurfaceBoBox *)acquireOrImportSurfaceBoForIOSurface:(IOSurfaceRef)iosurface
                                                      basePtr:(void *)basePtr
                                                 alignedAlloc:(uint64_t)alignedAlloc
                                                  gpuWritable:(BOOL)gpuWritable
                                             explicitGpuWrite:(BOOL)explicitGpuWrite
                                                    outStatus:(A840RtStatus *)outStatus;
- (void)releaseSurfaceBoBox:(A840MTLSurfaceBoBox *)box;
- (void)purgeIdleSurfaceBoCache;
- (A840RtTexture *)acquirePooledYcbcrTextureWidth:(uint32_t)width
                                          height:(uint32_t)height
                                          format:(uint32_t)mtlFormat;
- (void)recyclePooledYcbcrTexture:(A840RtTexture *)texture;
- (BOOL)ensureYcbcrComputePlan:(id __autoreleasing *)outPlan
                    descriptor:(A840RtComputePipelineDesc *)outDesc;
- (A840RtTexture *)acquirePooledRotatedTextureWidth:(uint32_t)width
                                             height:(uint32_t)height
                                             format:(uint32_t)mtlFormat;
- (void)recyclePooledRotatedTexture:(A840RtTexture *)texture;
- (BOOL)ensureRotateComputePlan:(id __autoreleasing *)outPlan
                     descriptor:(A840RtComputePipelineDesc *)outDesc;
- (void)surfaceIdleCacheStatsHits:(uint64_t *)hits
                           misses:(uint64_t *)misses
                      cachedBytes:(uint64_t *)cachedBytes;
- (void)recordFbBarrierEmitted:(BOOL)emitted;
- (void)fbBarrierStatsEmitted:(uint64_t *)emitted skipped:(uint64_t *)skipped;
- (void)recordFusedRenderPass;
- (void)recordFusedRejectTarget;
- (void)recordFusedRejectAction;
- (void)recordFusedRejectFlush;
- (uint64_t)fusedRenderPassCount;
- (void)fusedRenderStatsOk:(uint64_t *)ok
              rejectTarget:(uint64_t *)tgt
              rejectAction:(uint64_t *)act
               rejectFlush:(uint64_t *)oth;
- (BOOL)isCallbackThread;
@end

#ifdef __cplusplus
extern "C" {
#endif
__attribute__((visibility("default")))
id<MTLDevice> a840_metal_create_device(mach_port_t connection, BOOL ownsConnection,
    void *reserved, id<A840MTLPipelineProvider> provider, NSError **error);
#ifdef __cplusplus
}
#endif

NSError *a840_metal_error(A840RtStatus status, NSString *operation);
uint32_t a840_canonical_backing_pixel_format(uint32_t mtl_pixel_format);
uint32_t a840_canonical_backing_pixel_format_plane(uint32_t mtl_pixel_format, uint32_t plane);
void a840_fill_rt_swizzle_from_mtl(MTLTextureSwizzleChannels sw, bool *outCustom, uint32_t outSwiz[4]);

#endif /* A840_MTL_DEVICE_H */
