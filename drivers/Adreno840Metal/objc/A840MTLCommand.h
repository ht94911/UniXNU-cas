/* SPDX-License-Identifier: MIT */
#ifndef A840_MTL_COMMAND_H
#define A840_MTL_COMMAND_H

#import "A840MTLResource.h"

@class A840MTLCommandBuffer, A840MTLHeap;

@interface A840MTLCommandQueue : NSObject <MTLCommandQueue>
- (instancetype)initWithOwner:(A840MTLDevice *)owner;
- (instancetype)initWithOwner:(A840MTLDevice *)owner maxCommandBufferCount:(NSUInteger)maxCount;
@property(nonatomic, strong, readonly) A840MTLDevice *owner;
@property(nonatomic, readonly) A840RtQueue *native;
@property(nonatomic, readonly) NSUInteger maxCommandBufferCount;
@property(atomic, strong) dispatch_queue_t completionQueue;
- (NSUInteger)getGPUPriority;
- (BOOL)setGPUPriority:(NSUInteger)priority;
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset;
- (NSUInteger)getBackgroundGPUPriority;
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority;
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset;
@end

@interface A840MTLCommandBuffer : NSObject <MTLCommandBuffer>
- (instancetype)initWithQueue:(A840MTLCommandQueue *)queue;
@property(nonatomic, strong, readonly) A840MTLDevice *owner;
@property(nonatomic, readonly) A840RtCmdBuffer *native;
@property(nonatomic, readonly) BOOL wantsRaw;
@property(nonatomic, assign) BOOL isInternalYcbcrConvert;
- (void)recordYcbcrInputTexture:(id<MTLTexture>)texture;
- (void)commitSyncSubmitOnly;
- (BOOL)beginEncoder;
- (void)finishEncoder;
- (void)abandonEncoder;
- (void)parkRenderEncoder:(id)encoder;
- (id)takeParkedRenderEncoder;
- (void)flushParkedRenderEncoder;
- (void)useResource:(id<MTLResource>)resource;
- (void)useWrittenResource:(id<MTLResource>)resource;
- (void)useHeap:(id<MTLHeap>)heap;
- (void)recordFailure:(A840RtStatus)status;
- (void)recordFailure:(A840RtStatus)status reason:(NSString *)reason;
- (void)recordWkGlSurface:(IOSurfaceRef)surface width:(uint32_t)w height:(uint32_t)h fmt:(uint32_t)f
                      res:(BOOL)hasRes gmem:(BOOL)gmem draws:(uint32_t)draws pipe:(const char *)pipe;
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value;
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value;
- (void)presentDrawable:(id<MTLDrawable>)drawable;
- (void)commitAndWaitSync;
- (void)notePhase3RenderPass:(BOOL)gmem
             memorylessDepth:(BOOL)memorylessDepth
                fbfetchDraws:(uint32_t)fbfetchDraws
                       tileW:(uint32_t)tileW
                       tileH:(uint32_t)tileH
                      tilesX:(uint32_t)tilesX
                      tilesY:(uint32_t)tilesY;
- (void)notePhase3UbwcExecuted:(BOOL)wroteBlocks;
- (void)notePhase3ScanoutMode:(unsigned)mode;
- (void)noteMkDrawIndexed:(BOOL)indexed label:(const char *)label;
- (void)mkFlushSingleDrawSync;
+ (void)waitForInFlightResource:(id<MTLResource>)resource;
@end

#endif /* A840_MTL_COMMAND_H */
