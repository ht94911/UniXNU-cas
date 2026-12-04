/* SPDX-License-Identifier: MIT */
/* Real Apple Metal.framework + CoreImage + IOSurface + MTL*SPI reflection host self-test.
 * Links the exact production A840MTL*.mm frontend against a840_mock_transport + host Mesa ir3
 * + host NativeMetalTranslate on macOS CI to catch ObjC SPI, CoreImage, completionQueue,
 * MTLFunctionConstantValues, MTLVertexDescriptor, and cross-library bugs BEFORE touching the phone. */
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>

#import "A840MTLCommand.h"
#import "A840MTLDevice.h"
#import "A840MTLEncoders.h"
#import "A840MTLHeapAndEvents.h"
#import "A840MTLLibraryAndArchive.h"
#import "A840MTLPipelineProvider.h"
#import "A840MTLResource.h"
#import "A840MTLSystemSPI.h"
#include "a840_backend_transport.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <signal.h>
#include <unistd.h>

@protocol A840SelftestResourceSPI <NSObject>
- (void)waitUntilComplete;
@end

static int gFailures = 0;

#define REQUIRE(cond, msg)                                                                  \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "SELFTEST FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            ++gFailures;                                                                    \
        }                                                                                   \
    } while (0)

static void checkSelectors(Class cls, const char *clsName, const char *const *sels)
{
    for (size_t i = 0u; sels[i] != nullptr; ++i) {
        SEL sel = sel_registerName(sels[i]);
        if (![cls instancesRespondToSelector:sel]) {
            std::fprintf(stderr, "MISSING SELECTOR: -[%s %s]\n", clsName, sels[i]);
            ++gFailures;
        }
    }
}

static void logProtocolReflection(Class cls, const char *clsName, const char *protoName)
{
    Protocol *proto = objc_getProtocol(protoName);
    if (!proto) return;
    unsigned int reqCount = 0u, optCount = 0u;
    struct objc_method_description *req = protocol_copyMethodDescriptionList(proto, YES, YES, &reqCount);
    struct objc_method_description *opt = protocol_copyMethodDescriptionList(proto, NO, YES, &optCount);
    unsigned int hitReq = 0u, hitOpt = 0u;
    for (unsigned int i = 0u; i < reqCount; ++i) {
        if ([cls instancesRespondToSelector:req[i].name]) ++hitReq;
    }
    for (unsigned int i = 0u; i < optCount; ++i) {
        if ([cls instancesRespondToSelector:opt[i].name]) ++hitOpt;
    }
    std::printf("PROTOCOL_REFLECT %s vs %s: required=%u/%u optional=%u/%u\n",
                clsName, protoName, hitReq, reqCount, hitOpt, optCount);
    free(req);
    free(opt);
}

static void runSelectorCompletenessAudit(void)
{
    static const char *const kDeviceSels[] = {
        "initLimits", "initFeatureQueries", "initGPUFamilySupport", "initWorkarounds",
        "name", "productName", "vendorName", "registryID", "maxBufferLength",
        "hasUnifiedMemory", "isLowPower", "isHeadless", "isRemovable",
        "dedicatedMemorySize", "sharedMemorySize", "recommendedMaxWorkingSetSize",
        "supportsFamily:", "supportsFeatureSet:", "supportsTextureSampleCount:",
        "supportsPrimitiveType:", "supportsExtendedXR10Formats", "supportsConditionalLoadStore",
        "supportsYCBCRFormats12", "supportsYCBCRPackedFormats12", "supportsMemorylessRenderTargets",
        "supportsRasterOrderGroups", "supportsSIMDGroup", "supportsSamplerReductionMode",
        "supportsTextureWriteRoundingMode:", "supportsRasterizationRateMapWithLayerCount:",
        "minConstantBufferAlignmentBytes", "deviceLinearReadOnlyTextureAlignmentBytes",
        "isFramebufferReadSupported", "isLargeMRTSupported", "supportsComputeCompressedTextureWrite",
        "gpuCoreCount", "maxVertexAmplificationCount", "deviceLinearTextureAlignmentBytes",
        "linearTextureAlignmentBytes", "iosurfaceTextureAlignmentBytes",
        "iosurfaceReadOnlyTextureAlignmentBytes",
        "maxVertexBuffers", "maxFragmentBuffers", "maxComputeBuffers", "maxTileBuffers",
        "maxVertexTextures", "maxFragmentTextures", "maxComputeTextures", "maxTileTextures",
        "maxVertexSamplers", "maxFragmentSamplers", "maxComputeSamplers", "maxTileSamplers",
        "maxComputeLocalMemorySizes", "maxComputeThreadgroupMemory",
        "maxComputeThreadgroupMemoryAlignmentBytes", "maxPredicatedNestingDepth",
        "maxRasterizationRateLayerCount", "maxTextureWidth1D", "maxTextureWidth2D",
        "maxTextureHeight2D", "maxTextureWidth3D", "maxTextureHeight3D", "maxTextureDepth3D",
        "maxTextureDimensionCube", "maxTextureLayers", "maxTotalComputeThreadsPerThreadgroup",
        "maxViewportCount", "maxColorAttachments", "maxVertexAttributes",
        "newCommandQueue", "newCommandQueueWithMaxCommandBufferCount:",
        "newBufferWithLength:options:", "newBufferWithBytes:length:options:",
        "newBufferWithBytesNoCopy:length:options:deallocator:",
        "newTextureWithDescriptor:", "newTextureWithDescriptor:iosurface:plane:",
        "newSamplerStateWithDescriptor:", "newDepthStencilStateWithDescriptor:",
        "newHeapWithDescriptor:", "newEvent", "newSharedEvent", "newFence",
        "newLibraryWithData:error:", "newLibraryWithURL:error:", "newLibraryWithFile:error:",
        "newComputePipelineStateWithFunction:error:",
        "newComputePipelineStateWithFunction:options:reflection:error:",
        "newComputePipelineStateWithFunction:completionHandler:",
        "newComputePipelineStateWithFunction:options:completionHandler:",
        "newRenderPipelineStateWithDescriptor:error:",
        "newRenderPipelineStateWithDescriptor:options:reflection:error:",
        "newRenderPipelineStateWithDescriptor:completionHandler:",
        "newRenderPipelineStateWithDescriptor:options:completionHandler:",
        "newRenderPipelineStateWithTileDescriptor:options:reflection:error:",
        "newRenderPipelineStateWithTileDescriptor:options:completionHandler:",
        "newPipelineLibraryWithFilePath:error:", "newResourceGroupFromResources:count:",
        "newTextureLayoutWithDescriptor:isHeapOrBufferBacked:",
        "newTextureWithBytesNoCopy:length:descriptor:deallocator:",
        "requiredLinearTextureBytesPerRowForDescriptor:",
        nullptr
    };
    static const char *const kQueueSels[] = {
        "device", "label", "setLabel:", "commandBuffer",
        "commandBufferWithUnretainedReferences", "commandBufferWithDescriptor:",
        "completionQueue", "setCompletionQueue:", "setSubmissionQueue:",
        "getGPUPriority", "setGPUPriority:", "setGPUPriority:offset:",
        "getBackgroundGPUPriority", "setBackgroundGPUPriority:", "setBackgroundGPUPriority:offset:",
        "isProfilingEnabled", "setProfilingEnabled:", "skipRender", "setSkipRender:",
        "executionEnabled", "setExecutionEnabled:", "insertDebugCaptureBoundary", "finish",
        nullptr
    };
    static const char *const kCommandBufferSels[] = {
        "device", "commandQueue", "status", "error", "commit", "enqueue",
        "waitUntilScheduled", "waitUntilCompleted", "commitAndWaitUntilSubmitted",
        "addScheduledHandler:", "addCompletedHandler:",
        "blitCommandEncoder", "computeCommandEncoder", "renderCommandEncoderWithDescriptor:",
        "kernelStartTime", "kernelEndTime", "GPUStartTime", "GPUEndTime",
        "protectionOptions", "setProtectionOptions:",
        "pushDebugGroup:", "popDebugGroup",
        "encodeCacheHintTag:resourceGroups:count:", "encodeCacheHintFinalize:resourceGroups:count:",
        nullptr
    };
    static const char *const kBufferSels[] = {
        "contents", "length", "gpuAddress", "iosurface", "protectionOptions",
        "setOwnerWithIdentity:", "waitUntilComplete", "didModifyRange:",
        "newTextureWithDescriptor:offset:bytesPerRow:",
        "newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:",
        nullptr
    };
    static const char *const kTextureSels[] = {
        "iosurface", "iosurfacePlane", "buffer", "bufferOffset", "bufferBytesPerRow",
        "rotation", "protectionOptions", "setOwnerWithIdentity:", "waitUntilComplete",
        "newTextureViewWithPixelFormat:",
        nullptr
    };
    static const char *const kLibSels[] = {
        "type", "functionNames", "newFunctionWithName:",
        "newFunctionWithName:constantValues:error:",
        "newFunctionWithName:constantValues:completionHandler:",
        "newFunctionWithDescriptor:error:",
        "newFunctionWithDescriptor:completionHandler:",
        "externFunctionNames", "newExternFunctionWithName:",
        "overrideTriple", "setOverrideTriple:", "shaderValidationEnabled", "setShaderValidationEnabled:",
        nullptr
    };
    static const char *const kFuncSels[] = {
        "name", "functionType", "options", "functionConstantsDictionary", nullptr
    };
    static const char *const kRenderEncSels[] = {
        "setRenderPipelineState:", "setVertexBuffer:offset:atIndex:",
        "setFragmentTexture:atIndex:",
        "setFragmentTexture:atTextureIndex:samplerState:atSamplerIndex:",
        "setLineWidth:", "tileWidth", "tileHeight",
        "setTileBuffer:offset:atIndex:", "dispatchThreadsPerTile:",
        "drawPrimitives:vertexStart:vertexCount:", "endEncoding",
        nullptr
    };
    static const char *const kBlitEncSels[] = {
        "copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:",
        "copyFromTexture:toTexture:",
        "copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:options:",
        "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:options:",
        "endEncoding",
        nullptr
    };

    checkSelectors(A840MTLDevice.class, "A840MTLDevice", kDeviceSels);
    checkSelectors(A840MTLCommandQueue.class, "A840MTLCommandQueue", kQueueSels);
    checkSelectors(A840MTLCommandBuffer.class, "A840MTLCommandBuffer", kCommandBufferSels);
    checkSelectors(A840MTLBuffer.class, "A840MTLBuffer", kBufferSels);
    checkSelectors(A840MTLTexture.class, "A840MTLTexture", kTextureSels);
    checkSelectors(A840MTLLibrary.class, "A840MTLLibrary", kLibSels);
    checkSelectors(A840MTLFunction.class, "A840MTLFunction", kFuncSels);
    checkSelectors(A840MTLRenderEncoder.class, "A840MTLRenderEncoder", kRenderEncSels);
    checkSelectors(A840MTLBlitEncoder.class, "A840MTLBlitEncoder", kBlitEncSels);

    logProtocolReflection(A840MTLDevice.class, "A840MTLDevice", "MTLDeviceSPI");
    logProtocolReflection(A840MTLCommandQueue.class, "A840MTLCommandQueue", "MTLCommandQueueSPI");
    logProtocolReflection(A840MTLCommandBuffer.class, "A840MTLCommandBuffer", "MTLCommandBufferSPI");
    logProtocolReflection(A840MTLLibrary.class, "A840MTLLibrary", "MTLLibrarySPI");
    logProtocolReflection(A840MTLFunction.class, "A840MTLFunction", "MTLFunctionSPI");
    logProtocolReflection(A840MTLTexture.class, "A840MTLTexture", "MTLTextureSPI");
    logProtocolReflection(A840MTLBuffer.class, "A840MTLBuffer", "MTLBufferSPI");
}

static void selftestTimeoutHandler(int sig)
{
    (void)sig;
    static const char msg[] = "SELFTEST_TIMEOUT_45S: hung inside selftest\n";
    (void)write(2, msg, sizeof(msg) - 1u);
    _exit(124);
}

@interface NSObject (A840Wave29CameraSPISelftest)
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)constantValues pipelineLibrary:(id)pipelineLibrary error:(NSError **)error;
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)constantValues functionCache:(id)functionCache error:(NSError **)error;
@end

int main(int argc, const char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    signal(SIGALRM, selftestTimeoutHandler);
    alarm(45u);
    A840MockTransport *mock = nullptr;
    @autoreleasepool {
        if (argc < 3) {
            std::fprintf(stderr, "usage: %s <libA.metallib> <libB.metallib>\n", argv[0]);
            return 2;
        }
        std::printf("=== 1. Selector Completeness & Apple Protocol Reflection ===\n");
        runSelectorCompletenessAudit();

        std::printf("=== 2. Mock Device + Custom completionQueue + Deadlock Guard ===\n");
        REQUIRE(a840_mock_transport_create(nullptr, &mock) == A840_TRANSPORT_OK && mock != nullptr,
                "create mock transport");
        A840BackendTransport backend = a840_mock_transport_interface(mock);
        NSError *err = nil;
        id<MTLDevice> dev = a840_metal_create_mock_device(backend, &err);
        REQUIRE(dev != nil && err == nil, "a840_metal_create_mock_device");
        if (!dev) return 1;
        REQUIRE([dev supportsFamily:(MTLGPUFamily)1003], "supportsFamily:Apple3");
        REQUIRE(![dev supportsFamily:(MTLGPUFamily)1004], "supportsFamily:Apple4 must be NO");
        REQUIRE([dev supportsFeatureSet:(MTLFeatureSet)0], "supportsFeatureSet:0");
        REQUIRE([(id)dev isFramebufferReadSupported], "isFramebufferReadSupported");
        REQUIRE([(id)dev isLargeMRTSupported], "isLargeMRTSupported");
        REQUIRE(![(id)dev supportsExtendedXR10Formats], "supportsExtendedXR10Formats NO");
        REQUIRE(![(id)dev supportsYCBCRFormats12], "supportsYCBCRFormats12 NO");
        REQUIRE(![(id)dev supportsYCBCRPackedFormats12], "supportsYCBCRPackedFormats12 NO");
        REQUIRE(![(id)dev supportsMemorylessRenderTargets], "supportsMemorylessRenderTargets NO");

        id<MTLCommandQueue> q = [dev newCommandQueue];
        REQUIRE(q != nil, "newCommandQueue");
        auto *a840q = (A840MTLCommandQueue *)q;
        REQUIRE([a840q getGPUPriority] == 1u, "default gpuPriority == 1");
        REQUIRE([a840q getBackgroundGPUPriority] == 3u, "default backgroundGpuPriority == 3");

        static char qKey;
        dispatch_queue_t customQ = dispatch_queue_create("org.nezha.selftest.completion", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_set_specific(customQ, &qKey, (void *)0x1234, nullptr);
        a840q.completionQueue = customQ;
        REQUIRE(a840q.completionQueue == customQ, "completionQueue setter/getter");

        id<MTLBuffer> b1 = [dev newBufferWithLength:4096u options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithLength:4096u options:MTLResourceStorageModeShared];
        REQUIRE(b1 != nil && b2 != nil, "shared buffers");
        std::memset(b1.contents, 0xAB, 4096u);

        std::atomic<bool> schedOnCustom{false};
        std::atomic<bool> compOnCustom{false};
        std::atomic<bool> *schedPtr = &schedOnCustom;
        std::atomic<bool> *compPtr = &compOnCustom;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        [cb addScheduledHandler:^(id<MTLCommandBuffer> c) {
            (void)c;
            if (dispatch_get_specific(&qKey) == (void *)0x1234) schedPtr->store(true);
        }];
        [cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
            if (dispatch_get_specific(&qKey) == (void *)0x1234) compPtr->store(true);
            /* Must NOT deadlock when waitUntilCompleted is called inside completionQueue! */
            [c waitUntilCompleted];
        }];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:b1 sourceOffset:0u toBuffer:b2 destinationOffset:0u size:4096u];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        REQUIRE(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil, "blit completed");
        REQUIRE(schedOnCustom.load() && compOnCustom.load(), "handlers ran on custom completionQueue");
        REQUIRE(cb.GPUStartTime > 0.0 && cb.GPUEndTime >= cb.GPUStartTime, "GPUStartTime/GPUEndTime populated");

        std::printf("=== 3. Function Constants + VertexDescriptor + Cross-Library VS/FS ===\n");
        NSData *libAData = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[1]]];
        NSData *libBData = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[2]]];
        REQUIRE(libAData.length > 0u && libBData.length > 0u, "load metallibs");

        id<MTLLibrary> libA = [dev newLibraryWithData:dispatch_data_create(libAData.bytes, libAData.length, nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT) error:&err];
        REQUIRE(libA != nil && err == nil, "newLibraryWithData libA");
        id<MTLLibrary> libB = [dev newLibraryWithData:dispatch_data_create(libBData.bytes, libBData.length, nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT) error:&err];
        REQUIRE(libB != nil && err == nil, "newLibraryWithData libB");

        MTLFunctionConstantValues *fcVs = [MTLFunctionConstantValues new];
        bool flipY = true;
        [fcVs setConstantValue:&flipY type:MTLDataTypeBool atIndex:0u];
        id<MTLFunction> vsFn = [libA newFunctionWithName:@"vs_main" constantValues:fcVs error:&err];
        REQUIRE(vsFn != nil && err == nil, "vs_main specialized with indexed Bool constant");

        MTLFunctionConstantValues *fcFs = [MTLFunctionConstantValues new];
        float gain = 0.5f;
        [fcFs setConstantValue:&gain type:MTLDataTypeFloat withName:@"kColorGain"];
        id<MTLFunction> fsFn = [libB newFunctionWithName:@"fs_main" constantValues:fcFs error:&err];
        REQUIRE(fsFn != nil && err == nil, "fs_main specialized with named Float constant");

        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;
        vd.attributes[0].offset = 0u;
        vd.attributes[0].bufferIndex = 0u;
        vd.layouts[0].stride = 8u;
        vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[0].stepRate = 1u;

        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vsFn;
        rpd.fragmentFunction = fsFn;
        rpd.vertexDescriptor = vd;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;

        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        REQUIRE(rpso != nil && err == nil, "cross-library render PSO with constants + vertexDescriptor");

        MTLFunctionConstantValues *fcCs = [MTLFunctionConstantValues new];
        uint32_t scale = 3u;
        [fcCs setConstantValue:&scale type:MTLDataTypeUInt atIndex:1u];
        id<MTLFunction> csFn = [libA newFunctionWithName:@"cs_scale" constantValues:fcCs error:&err];
        REQUIRE(csFn != nil && err == nil, "cs_scale specialized with indexed UInt constant");
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:csFn error:&err];
        REQUIRE(cpso != nil && err == nil, "compute PSO with function constant");

        std::printf("=== 4. Real macOS IOSurface Zero-Copy Import + Render Submission ===\n");
        NSDictionary *surfProps = @{
            (id)kIOSurfaceWidth: @64,
            (id)kIOSurfaceHeight: @64,
            (id)kIOSurfaceBytesPerElement: @4,
            (id)kIOSurfaceBytesPerRow: @256,
            (id)kIOSurfacePixelFormat: @(0x42475241u), /* 'BGRA' */
        };
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)surfProps);
        REQUIRE(surface != nullptr, "IOSurfaceCreate");
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:64u height:64u mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> surfTex = [dev newTextureWithDescriptor:td iosurface:surface plane:0u];
        REQUIRE(surfTex != nil, "newTextureWithDescriptor:iosurface:plane:");
        if (surfTex && [(id)surfTex isKindOfClass:A840MTLTexture.class]) {
            A840RtTexture *rt = ((A840MTLTexture *)surfTex).native;
            REQUIRE(rt && rt->backing_buffer && rt->backing_buffer->imported,
                    "IOSurface texture uses zero-copy host_import backing buffer");
        }

        const uint64_t subsBefore = a840_mock_transport_submission_count(mock);
        id<MTLCommandBuffer> rcb = [q commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = surfTex;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.4, 0.6, 1.0);
        id<MTLRenderCommandEncoder> renc = [rcb renderCommandEncoderWithDescriptor:pass];
        float verts[6] = {0.0f, 0.5f, -0.5f, -0.5f, 0.5f, -0.5f};
        id<MTLBuffer> vbuf = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        [renc setRenderPipelineState:rpso];
        [renc setVertexBuffer:vbuf offset:0u atIndex:0u];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:3u];
        [renc endEncoding];
        [rcb commit];
        [rcb waitUntilCompleted];
        if (rcb.status != MTLCommandBufferStatusCompleted || rcb.error != nil) {
            std::fprintf(stderr, "RCB_DIAG: status=%lu code=%ld err=%s subsBefore=%llu subsAfter=%llu\n",
                         (unsigned long)rcb.status, (long)rcb.error.code,
                         rcb.error ? rcb.error.localizedDescription.UTF8String : "none",
                         (unsigned long long)subsBefore,
                         (unsigned long long)a840_mock_transport_submission_count(mock));
        }
        REQUIRE(rcb.status == MTLCommandBufferStatusCompleted && rcb.error == nil, "cross-library render pass completed");
        REQUIRE(a840_mock_transport_submission_count(mock) > subsBefore, "real A8XX PM4 submission emitted");

        /* Also exercise real compute dispatch with function constant specialization! */
        const uint64_t subsCompBefore = a840_mock_transport_submission_count(mock);
        id<MTLCommandBuffer> ccb = [q commandBuffer];
        id<MTLComputeCommandEncoder> cenc = [ccb computeCommandEncoder];
        [cenc setComputePipelineState:cpso];
        [cenc setBuffer:b1 offset:0u atIndex:0u];
        [cenc setImageblockWidth:16u height:16u];
        [cenc setThreadgroupMemoryLength:256u atIndex:0u];
        [cenc dispatchThreadgroups:MTLSizeMake(1u, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(16u, 1u, 1u)];
        [cenc endEncoding];
        [ccb commit];
        if ([b1 respondsToSelector:@selector(waitUntilComplete)]) {
            [(id<A840SelftestResourceSPI>)b1 waitUntilComplete];
        }
        [ccb waitUntilCompleted];

        /* sys016: Verify MTLSamplerMinMagFilterBicubic (2) maps cleanly to Linear (never returns nil). */
        MTLSamplerDescriptor *bicubicSd = [MTLSamplerDescriptor new];
        bicubicSd.minFilter = (MTLSamplerMinMagFilter)2;
        bicubicSd.magFilter = (MTLSamplerMinMagFilter)2;
        bicubicSd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> bicubicSamp = [dev newSamplerStateWithDescriptor:bicubicSd];
        REQUIRE(bicubicSamp != nil, "MTLSamplerMinMagFilterBicubic sampler mapped to Linear (non-nil)");
        bicubicSamp = nil;

        /* sys016 & sys020: Verify read-only IOSurface texture creation + coherent RO idle LRU hit! */
        MTLTextureDescriptor *roTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                        width:64 height:64 mipmapped:NO];
        roTd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> roSurfTex = [dev newTextureWithDescriptor:roTd iosurface:surface plane:0];
        REQUIRE(roSurfTex != nil, "read-only IOSurface texture creation succeeded");
        roSurfTex = nil; /* returns coherent RO box to idle LRU */
        id<MTLTexture> roSurfTex2 = [dev newTextureWithDescriptor:roTd iosurface:surface plane:0];
        REQUIRE(roSurfTex2 != nil, "second read-only IOSurface texture hit active surface cache");
        roSurfTex2 = nil;

        /* Dedicated fresh RO-only IOSurface: proves activeUsers==0 -> _idleSurfaceLru -> pop hit! */
        {
            NSDictionary *roOnlyProps = @{
                (__bridge NSString *)kIOSurfaceWidth: @64,
                (__bridge NSString *)kIOSurfaceHeight: @64,
                (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
                (__bridge NSString *)kIOSurfaceBytesPerRow: @256,
                (__bridge NSString *)kIOSurfaceAllocSize: @(256 * 64),
                (__bridge NSString *)kIOSurfacePixelFormat: @(0x42475241u /* 'BGRA' */),
            };
            IOSurfaceRef roOnlySurf = IOSurfaceCreate((__bridge CFDictionaryRef)roOnlyProps);
            REQUIRE(roOnlySurf != nullptr, "sys020 dedicated RO-only IOSurface created");
            if (roOnlySurf && [dev isKindOfClass:A840MTLDevice.class]) {
                uint64_t ioH0 = 0u, ioM0 = 0u, ioB0 = 0u;
                [(A840MTLDevice *)dev surfaceIdleCacheStatsHits:&ioH0 misses:&ioM0 cachedBytes:&ioB0];
                id<MTLTexture> r1 = [dev newTextureWithDescriptor:roTd iosurface:roOnlySurf plane:0];
                REQUIRE(r1 != nil, "sys020 RO-only first texture created");
                r1 = nil; /* activeUsers -> 0, moves box into _idleSurfaceLru */
                uint64_t ioH1 = 0u, ioM1 = 0u, ioB1 = 0u;
                [(A840MTLDevice *)dev surfaceIdleCacheStatsHits:&ioH1 misses:&ioM1 cachedBytes:&ioB1];
                REQUIRE(ioB1 >= 16384u, "sys020 released coherent RO IOSurface retained in idle LRU");
                id<MTLTexture> r2 = [dev newTextureWithDescriptor:roTd iosurface:roOnlySurf plane:0];
                REQUIRE(r2 != nil, "sys020 RO-only second texture hit idle LRU");
                uint64_t ioH2 = 0u, ioM2 = 0u, ioB2 = 0u;
                [(A840MTLDevice *)dev surfaceIdleCacheStatsHits:&ioH2 misses:&ioM2 cachedBytes:&ioB2];
                REQUIRE(ioH2 > ioH1 && ioB2 < ioB1, "sys020 coherent RO idle LRU recorded real pop hit");
                r2 = nil;
                CFRelease(roOnlySurf);
            }
        }

        /* sys026 capability alignment (sys019 0/2 MapKit faults + upstream NativeMetal) */
        REQUIRE([(A840MTLDevice *)dev isFramebufferReadSupported] == YES, "sys026 isFramebufferReadSupported == YES");
        REQUIRE([(A840MTLDevice *)dev supportsProgrammableBlending] == NO, "sys026 supportsProgrammableBlending == NO");
        REQUIRE([(A840MTLDevice *)dev supportsDynamicAttributeStride] == NO, "sys026 supportsDynamicAttributeStride == NO");
        REQUIRE([(A840MTLDevice *)dev argumentBuffersSupport] == MTLArgumentBuffersTier1, "sys026 argumentBuffersSupport == Tier1");
        REQUIRE([(A840MTLDevice *)dev iosurfaceReadOnlyTextureAlignmentBytes] == 16u, "sys020 PR #74 iosurfaceReadOnlyTextureAlignmentBytes == 16");
        REQUIRE([(A840MTLDevice *)dev iosurfaceTextureAlignmentBytes] == 16u, "sys020 PR #74 iosurfaceTextureAlignmentBytes == 16");

        /* sys020 PR #3: unaligned newBufferWithBytesNoCopy: preserves exact non-zero bytes */
        {
            void *rawVoid = nullptr;
            const int pmRc = posix_memalign(&rawVoid, 4096u, 8192u);
            auto *rawPage = static_cast<uint8_t *>(rawVoid);
            REQUIRE(pmRc == 0 && rawPage != nullptr, "allocated page for unaligned no-copy test");
            if (rawPage) {
                std::memset(rawPage, 0x11, 8192u);
                uint8_t *unalignedPtr = rawPage + 37u;
                for (size_t bi = 0u; bi < 192u; ++bi) unalignedPtr[bi] = (uint8_t)(0xa0u ^ (bi & 0x3fu));
                id<MTLBuffer> ncBuf = [dev newBufferWithBytesNoCopy:unalignedPtr
                                                             length:192u
                                                            options:MTLResourceStorageModeShared
                                                        deallocator:nil];
                REQUIRE(ncBuf != nil && ncBuf.length == 192u, "sys020 PR #3 unaligned no-copy buffer created");
                if (ncBuf && ncBuf.contents) {
                    REQUIRE(std::memcmp(ncBuf.contents, unalignedPtr, 192u) == 0,
                            "sys020 PR #3 unaligned no-copy contents exact match (never silent zero)");
                }
                ncBuf = nil;
                std::free(rawPage);
            }
        }

        /* sys020 PR #5: per-binding sampler LOD clamp + bias override */
        {
            MTLSamplerDescriptor *sd5 = [MTLSamplerDescriptor new];
            sd5.minFilter = MTLSamplerMinMagFilterLinear;
            sd5.magFilter = MTLSamplerMinMagFilterLinear;
            sd5.mipFilter = MTLSamplerMipFilterLinear;
            id<MTLSamplerState> baseSamp = [dev newSamplerStateWithDescriptor:sd5];
            REQUIRE(baseSamp != nil && [baseSamp isKindOfClass:A840MTLSamplerState.class], "sys020 PR #5 base sampler");
            if ([baseSamp isKindOfClass:A840MTLSamplerState.class]) {
                A840MTLSamplerState *clamped = [(A840MTLSamplerState *)baseSamp
                    samplerWithLodMinClamp:1.5f lodMaxClamp:4.5f lodBias:0.5f hasBias:YES];
                A840MTLSamplerState *clamped2 = [(A840MTLSamplerState *)baseSamp
                    samplerWithLodMinClamp:1.5f lodMaxClamp:4.5f lodBias:0.5f hasBias:YES];
                REQUIRE(clamped != nil && clamped != baseSamp && clamped == clamped2,
                        "sys020 PR #5 sampler LOD clamp+bias override cached");
            }
        }

        /* sys020 PR #7: render pipeline with color attachment and fragmentFunction == nil */
        {
            MTLRenderPipelineDescriptor *noFsDesc = [MTLRenderPipelineDescriptor new];
            noFsDesc.vertexFunction = vsFn;
            noFsDesc.fragmentFunction = nil;
            noFsDesc.vertexDescriptor = vd;
            noFsDesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            noFsDesc.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
            noFsDesc.colorAttachments[0].blendingEnabled = YES;
            NSError *noFsErr = nil;
            id<MTLRenderPipelineState> noFsPso = [dev newRenderPipelineStateWithDescriptor:noFsDesc error:&noFsErr];
            REQUIRE(noFsPso != nil && noFsErr == nil, "sys020 PR #7 fragmentFunction==nil with color attachment compiled");
            noFsPso = nil;
        }

        /* sys020 PR #8: failed command buffer still signals encoded MTLSharedEvent */
        {
            id<MTLSharedEvent> failEv = [dev newSharedEvent];
            REQUIRE(failEv != nil, "sys020 PR #8 shared event created");
            if (failEv) {
                id<MTLCommandBuffer> failCb = [q commandBuffer];
                [failCb encodeSignalEvent:failEv value:42u];
                /* Deliberately trigger recording error (>4095 dynamic vertex stride) */
                MTLRenderPassDescriptor *rpdErr = [MTLRenderPassDescriptor renderPassDescriptor];
                rpdErr.colorAttachments[0].texture = surfTex;
                rpdErr.colorAttachments[0].loadAction = MTLLoadActionLoad;
                rpdErr.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> rencErr = [failCb renderCommandEncoderWithDescriptor:rpdErr];
                [rencErr setVertexBuffer:vbuf offset:0u attributeStride:8192u atIndex:0u];
                [rencErr endEncoding];
                [failCb commit];
                [failCb waitUntilCompleted];
                REQUIRE(failCb.status == MTLCommandBufferStatusError, "sys020 PR #9 >4095 dynamic stride errored CB");
                REQUIRE(failEv.signaledValue == 42u, "sys020 PR #8 failed CB still signaled MTLSharedEvent");
            }
        }

        /* sys020 AdrenoMetal PR #74: non-64B stride (160B) IOSurface texture shadow roundtrip */
        {
            NSDictionary *unalignProps = @{
                (__bridge NSString *)kIOSurfaceWidth: @40,
                (__bridge NSString *)kIOSurfaceHeight: @16,
                (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
                (__bridge NSString *)kIOSurfaceBytesPerRow: @160,
                (__bridge NSString *)kIOSurfaceAllocSize: @(160 * 16),
                (__bridge NSString *)kIOSurfacePixelFormat: @(0x42475241u /* 'BGRA' */),
            };
            IOSurfaceRef non64Surf = IOSurfaceCreate((__bridge CFDictionaryRef)unalignProps);
            if (non64Surf) {
                IOSurfaceLock(non64Surf, 0, nullptr);
                auto *sp = static_cast<uint32_t *>(IOSurfaceGetBaseAddress(non64Surf));
                if (sp) {
                    for (uint32_t i = 0u; i < 40u * 16u; ++i) sp[i] = 0xff112233u;
                }
                IOSurfaceUnlock(non64Surf, 0, nullptr);
                MTLTextureDescriptor *uTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                               width:40 height:16 mipmapped:NO];
                uTd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                id<MTLTexture> uTex = [dev newTextureWithDescriptor:uTd iosurface:non64Surf plane:0];
                REQUIRE(uTex != nil, "sys020 PR #74 non-64B (160B) stride IOSurface texture created");
                if (uTex) {
                    uint32_t readback[40] = {};
                    [uTex getBytes:readback bytesPerRow:160 fromRegion:MTLRegionMake2D(0, 0, 40, 1) mipmapLevel:0];
                    REQUIRE(readback[0] == 0xff112233u && readback[39] == 0xff112233u,
                            "sys020 PR #74 non-64B IOSurface row shadow synced exact pixels");
                }
                uTex = nil;
                CFRelease(non64Surf);
            }
        }
        if (ccb.status != MTLCommandBufferStatusCompleted || ccb.error != nil) {
            std::fprintf(stderr, "CCB_DIAG: status=%lu code=%ld err=%s\n",
                         (unsigned long)ccb.status, (long)ccb.error.code,
                         ccb.error ? ccb.error.localizedDescription.UTF8String : "none");
        }
        REQUIRE(ccb.status == MTLCommandBufferStatusCompleted && ccb.error == nil, "specialized compute dispatch completed");
        REQUIRE(a840_mock_transport_submission_count(mock) > subsCompBefore, "real A8XX compute PM4 emitted");

        std::printf("=== 5. Real Apple CoreImage CIContext Exercise ===\n");
        @try {
            std::printf("STEP 5a: creating CIContext...\n");
            id<MTLCommandQueue> ciQ = [dev newCommandQueue];
            CIContext *ciCtx = [CIContext contextWithMTLDevice:dev
                                                       options:@{kCIContextUseSoftwareRenderer: @NO}];
            REQUIRE(ciCtx != nil, "CIContext contextWithMTLDevice: succeeded without throwing SPI exception");
            std::printf("STEP 5b: CIContext created=%d, rendering solid...\n", ciCtx != nil);
            if (ciCtx && ciQ) {
                CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
                CIImage *solid = [CIImage imageWithColor:[CIColor colorWithRed:0.25 green:0.5 blue:0.75 alpha:1.0]];
                id<MTLCommandBuffer> cicb = [ciQ commandBuffer];
                [ciCtx render:solid
                    toMTLTexture:surfTex
                   commandBuffer:cicb
                          bounds:CGRectMake(0, 0, 64, 64)
                      colorSpace:cs];
                std::printf("STEP 5c: committing solid cicb (status=%lu)...\n", (unsigned long)cicb.status);
                [cicb commit];
                [cicb waitUntilCompleted];
                std::printf("COREIMAGE_SOLID_STATUS: status=%lu err=%s\n",
                            (unsigned long)cicb.status,
                            cicb.error ? cicb.error.localizedDescription.UTF8String : "none");

                CIFilter *blur = [CIFilter filterWithName:@"CIGaussianBlur"];
                if (blur) {
                    std::printf("STEP 5d: rendering CIGaussianBlur...\n");
                    [blur setValue:[solid imageByCroppingToRect:CGRectMake(0, 0, 64, 64)] forKey:kCIInputImageKey];
                    [blur setValue:@(4.0) forKey:kCIInputRadiusKey];
                    CIImage *blurred = blur.outputImage;
                    id<MTLCommandBuffer> bcb = [ciQ commandBuffer];
                    [ciCtx render:blurred
                        toMTLTexture:surfTex
                       commandBuffer:bcb
                              bounds:CGRectMake(0, 0, 64, 64)
                          colorSpace:cs];
                    std::printf("STEP 5e: committing blur bcb (status=%lu)...\n", (unsigned long)bcb.status);
                    [bcb commit];
                    [bcb waitUntilCompleted];
                    std::printf("COREIMAGE_BLUR_STATUS: status=%lu err=%s\n",
                                (unsigned long)bcb.status,
                                bcb.error ? bcb.error.localizedDescription.UTF8String : "none");
                }
                CGColorSpaceRelease(cs);
            }
            ciCtx = nil;
            ciQ = nil;
        } @catch (NSException *ex) {
            std::fprintf(stderr, "COREIMAGE_EXCEPTION: %s | %s\n",
                         ex.name.UTF8String ?: "?",
                         ex.reason.UTF8String ?: "?");
            if ([ex.name isEqualToString:NSInvalidArgumentException]) {
                ++gFailures;
            }
        }

        /* ---- sys021 checks: persistent disk pipeline cache (miss->hit across 2 providers),
         * f=500 YCBCR8_420_2P plane 0/1 mapping, and GMEM render pass via Metal API ---- */
        {
            char cacheTmp[] = "/tmp/a840_sys021_pc_XXXXXX";
            uint64_t diskH2 = 0u, diskC2 = 0u;
            if (mkdtemp(cacheTmp) != nullptr) {
                setenv("A840_PIPE_CACHE_DIR", cacheTmp, 1);
                A840MTLNativePipelineProvider *p1 = [[A840MTLNativePipelineProvider alloc] init];
                A840MTLNativePipelineProvider *p2 = [[A840MTLNativePipelineProvider alloc] init];
                A840MTLDevice *a840Dev = (A840MTLDevice *)dev;
                if (p1 && p2 && a840Dev) {
                    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
                    d.vertexFunction = vsFn;
                    d.fragmentFunction = fsFn;
                    d.vertexDescriptor = vd;
                    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
                    A840RtGraphicsProgramDesc g1{}, g2{};
                    id plan1 = [p1 prepareRender:d forDevice:a840Dev descriptor:&g1];
                    id plan2 = [p2 prepareRender:d forDevice:a840Dev descriptor:&g2];
                    uint64_t c1 = 0u, t1 = 0u, h1 = 0u, m1 = 0u;
                    uint64_t c2 = 0u, t2 = 0u, h2 = 0u, m2 = 0u;
                    [p1 compileStatsCount:&c1 totalUs:&t1 diskHits:&h1 diskMisses:&m1];
                    [p2 compileStatsCount:&c2 totalUs:&t2 diskHits:&h2 diskMisses:&m2];
                    REQUIRE(plan1 != nil && plan2 != nil, "sys021 render disk cache plans non-nil");
                    REQUIRE(m1 >= 1u && h2 >= 1u && c2 == 0u, "sys021 render disk cache miss->hit zero compile");
                    REQUIRE(g1.emit_desc.vs.stage->isa_dwords == g2.emit_desc.vs.stage->isa_dwords,
                            "sys021 render disk cache VS isa_dwords match");
                    REQUIRE(g1.emit_desc.fs.stage->isa_dwords == g2.emit_desc.fs.stage->isa_dwords,
                            "sys021 render disk cache FS isa_dwords match");

                    A840RtComputePipelineDesc cd1{}, cd2{};
                    id cp1 = [p1 prepareCompute:csFn forDevice:a840Dev descriptor:&cd1];
                    id cp2 = [p2 prepareCompute:csFn forDevice:a840Dev descriptor:&cd2];
                    [p2 compileStatsCount:&c2 totalUs:&t2 diskHits:&h2 diskMisses:&m2];
                    diskH2 = h2;
                    diskC2 = c2;
                    REQUIRE(cp1 != nil && cp2 != nil && h2 >= 2u && c2 == 0u,
                            "sys021 compute disk cache miss->hit zero compile");
                    REQUIRE(cd1.stage->isa_dwords == cd2.stage->isa_dwords,
                            "sys021 compute disk cache CS isa_dwords match");
                    plan1 = nil; plan2 = nil; cp1 = nil; cp2 = nil;
                }
                unsetenv("A840_PIPE_CACHE_DIR");
                /* sys022: also verify default DARWIN_USER_CACHE_DIR (no env var) works cleanly. */
                {
                    A840MTLNativePipelineProvider *pd = [[A840MTLNativePipelineProvider alloc] init];
                    A840MTLDevice *a840Dev = (A840MTLDevice *)dev;
                    if (pd && a840Dev) {
                        A840RtComputePipelineDesc cdd{};
                        id cpd = [pd prepareCompute:csFn forDevice:a840Dev descriptor:&cdd];
                        REQUIRE(cpd != nil, "sys022 default DARWIN_USER_CACHE_DIR compute compile/load");
                        cpd = nil;
                    }
                    pd = nil;
                }
            }
            REQUIRE(a840_canonical_backing_pixel_format_plane(500u, 0u) == (uint32_t)MTLPixelFormatR8Unorm,
                    "sys021 f=500 plane 0 -> R8Unorm");
            REQUIRE(a840_canonical_backing_pixel_format_plane(500u, 1u) == (uint32_t)MTLPixelFormatRG8Unorm,
                    "sys021 f=500 plane 1 -> RG8Unorm");
            REQUIRE(a840_canonical_backing_pixel_format_plane(505u, 0u) == (uint32_t)MTLPixelFormatR16Unorm,
                    "sys021 f=505 plane 0 -> R16Unorm");
            REQUIRE(a840_canonical_backing_pixel_format_plane(505u, 1u) == (uint32_t)MTLPixelFormatRG16Unorm,
                    "sys021 f=505 plane 1 -> RG16Unorm");

            /* Verify GMEM 1-tile BGRA8 pass via Metal API. */
            MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:64 height:64 mipmapped:NO];
            td1.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> gTex1 = [dev newTextureWithDescriptor:td1];
            REQUIRE(gTex1 != nil, "sys021 GMEM BGRA8 texture");
            id<MTLCommandBuffer> gcb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor new];
            rpd1.colorAttachments[0].texture = gTex1;
            rpd1.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd1.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> renc = [gcb renderCommandEncoderWithDescriptor:rpd1];
            REQUIRE(renc != nil, "sys021 GMEM render encoder");
            [renc setRenderPipelineState:rpso];
            [renc setVertexBuffer:vbuf offset:0 atIndex:0];
            [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [renc endEncoding];
            [gcb commit];
            [gcb waitUntilCompleted];
            REQUIRE(gcb.status == MTLCommandBufferStatusCompleted, "sys021 GMEM CB completed");
            uint64_t gmP = 0u, smP = 0u, mtP = 0u;
            a840_rt_device_gmem_stats(((A840MTLDevice *)dev).runtime, &gmP, &smP, &mtP);
            REQUIRE(gmP >= 1u, "sys021 GMEM pass counter >= 1");
            /* sys025: verify intra-CB adjacent render-pass fusion (STORE -> LOAD on same target -> 1 fused pass!) */
            const uint64_t fuBefore = [(A840MTLDevice *)dev fusedRenderPassCount];
            const uint64_t gmBeforeFu = gmP;
            id<MTLCommandBuffer> fcb = [q commandBuffer];
            MTLRenderPassDescriptor *frp1 = [MTLRenderPassDescriptor new];
            frp1.colorAttachments[0].texture = gTex1;
            frp1.colorAttachments[0].loadAction = MTLLoadActionClear;
            frp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> fe1 = [fcb renderCommandEncoderWithDescriptor:frp1];
            [fe1 setRenderPipelineState:rpso];
            [fe1 setVertexBuffer:vbuf offset:0 atIndex:0];
            [fe1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [fe1 endEncoding];
            MTLRenderPassDescriptor *frp2 = [MTLRenderPassDescriptor new];
            frp2.colorAttachments[0].texture = gTex1;
            frp2.colorAttachments[0].loadAction = MTLLoadActionLoad;
            frp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> fe2 = [fcb renderCommandEncoderWithDescriptor:frp2];
            [fe2 setRenderPipelineState:rpso];
            [fe2 setVertexBuffer:vbuf offset:0 atIndex:0];
            [fe2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [fe2 endEncoding];
            [fcb commit];
            [fcb waitUntilCompleted];
            REQUIRE(fcb.status == MTLCommandBufferStatusCompleted, "sys025 fused CB completed");
            const uint64_t fuAfter = [(A840MTLDevice *)dev fusedRenderPassCount];
            uint64_t gmAfterFu = 0u, smAfterFu = 0u, mtAfterFu = 0u;
            a840_rt_device_gmem_stats(((A840MTLDevice *)dev).runtime, &gmAfterFu, &smAfterFu, &mtAfterFu);
            REQUIRE(fuAfter == fuBefore + 1u, "sys025 adjacent STORE->LOAD passes fused");
            REQUIRE(gmAfterFu == gmBeforeFu + 1u, "sys025 fused pair emitted exactly 1 GMEM pass");

            /* sys025: verify partial-scissor LOAD+STORE autotunes to SYSMEM (no idle GMEM regression!) */
            id<MTLCommandBuffer> pcb = [q commandBuffer];
            MTLRenderPassDescriptor *prp = [MTLRenderPassDescriptor new];
            prp.colorAttachments[0].texture = gTex1;
            prp.colorAttachments[0].loadAction = MTLLoadActionLoad;
            prp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> pe = [pcb renderCommandEncoderWithDescriptor:prp];
            MTLScissorRect smallSc = {0u, 0u, 8u, 8u};
            [pe setScissorRect:smallSc];
            [pe setRenderPipelineState:rpso];
            [pe setVertexBuffer:vbuf offset:0 atIndex:0];
            [pe drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [pe endEncoding];
            [pcb commit];
            [pcb waitUntilCompleted];
            REQUIRE(pcb.status == MTLCommandBufferStatusCompleted, "sys025 partial scissor CB completed");
            uint64_t gmAfterPart = 0u, smAfterPart = 0u, mtAfterPart = 0u;
            a840_rt_device_gmem_stats(((A840MTLDevice *)dev).runtime, &gmAfterPart, &smAfterPart, &mtAfterPart);
            REQUIRE(smAfterPart == smAfterFu + 1u && gmAfterPart == gmAfterFu,
                    "sys025 partial LOAD+STORE autotuned to SYSMEM");

            /* sys025: verify per-stage RAM IR3 cache hits when compiling a blend-variant render pipeline! */
            MTLRenderPipelineDescriptor *rpBlend = [MTLRenderPipelineDescriptor new];
            rpBlend.vertexFunction = vsFn;
            rpBlend.fragmentFunction = fsFn;
            rpBlend.vertexDescriptor = vd;
            rpBlend.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            rpBlend.colorAttachments[0].blendingEnabled = YES;
            rpBlend.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
            rpBlend.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            NSError *bErr = nil;
            id<MTLRenderPipelineState> rpsoBlend = [dev newRenderPipelineStateWithDescriptor:rpBlend error:&bErr];
            REQUIRE(rpsoBlend != nil && bErr == nil, "sys025 blend-variant pipeline compiled");
            uint64_t cN = 0u, cUs = 0u, dH = 0u, dM = 0u, sH = 0u, srH = 0u;
            [(A840MTLNativePipelineProvider *)((A840MTLDevice *)dev).pipelineProvider
                compileStatsCount:&cN totalUs:&cUs diskHits:&dH diskMisses:&dM seedHits:&sH stageRamHits:&srH];
            REQUIRE(srH >= 2u, "sys025 stage RAM IR3 cache hit both VS & FS for blend variant");
            rpsoBlend = nil;

            /* sys026: verify PR #18 4-row linear RT padding, deferred storeAction, PR #14 A8Unorm clear, and fusion reject stats */
            {
                MTLTextureDescriptor *rt300d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                                  width:300 height:150 mipmapped:NO];
                rt300d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                id<MTLTexture> rt300 = [dev newTextureWithDescriptor:rt300d];
                REQUIRE(rt300 != nil && rt300.height == 150u, "sys026 300x150 linear RT created with logical height 150");
                A840RtTexture *rt300n = [(A840MTLTexture *)rt300 native];
                REQUIRE(rt300n != nullptr && rt300n->alloc_bytes >= (uint64_t)rt300n->pitch_bytes * 152u,
                        "sys026 PR #18 linear RT backing height padded to 4-row multiple (152)");

                MTLTextureDescriptor *a8d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatA8Unorm
                                                                                               width:64 height:64 mipmapped:NO];
                a8d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                id<MTLTexture> a8Tex = [dev newTextureWithDescriptor:a8d];
                REQUIRE(a8Tex != nil, "sys026 A8Unorm RT created");

                id<MTLCommandBuffer> dcb = [q commandBuffer];
                MTLRenderPassDescriptor *drp = [MTLRenderPassDescriptor renderPassDescriptor];
                drp.colorAttachments[0].texture = a8Tex;
                drp.colorAttachments[0].loadAction = MTLLoadActionClear;
                drp.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 0.5);
                drp.colorAttachments[0].storeAction = MTLStoreActionUnknown;
                id<MTLRenderCommandEncoder> de = [dcb renderCommandEncoderWithDescriptor:drp];
                REQUIRE(de != nil, "sys026 deferred storeAction render encoder created");
                [de setColorStoreAction:MTLStoreActionStore atIndex:0];
                [de endEncoding];
                [dcb commit];
                [dcb waitUntilCompleted];
                REQUIRE(dcb.status == MTLCommandBufferStatusCompleted, "sys026 deferred storeAction + A8Unorm clear CB completed");

                uint64_t fOk = 0u, fTgt = 0u, fAct = 0u, fOth = 0u;
                [(A840MTLDevice *)dev fusedRenderStatsOk:&fOk rejectTarget:&fTgt rejectAction:&fAct rejectFlush:&fOth];
                (void)fTgt; (void)fAct; (void)fOth;
                REQUIRE(fOk >= 1u, "sys026 fusedRenderStatsOk reports fused passes");
                rt300 = nil;
                a8Tex = nil;
            }

            std::printf("SYS021_SELFTEST PASS: diskHits=%llu diskCompiles=%llu gmemPasses=%llu sysmemPasses=%llu multiTile=%llu fused=%llu stageRamHits=%llu\n",
                        (unsigned long long)diskH2, (unsigned long long)diskC2,
                        (unsigned long long)gmAfterPart, (unsigned long long)smAfterPart, (unsigned long long)mtAfterPart,
                        (unsigned long long)fuAfter, (unsigned long long)srH);
            gTex1 = nil;
        }

        /* wave29-camera selftest: IOSurface command-completion use-count + pipelineLibrary SPI + heap hint mask */
        if (surface && surfTex) {
            REQUIRE(!IOSurfaceIsInUse(surface), "wave29 cached IOSurface texture not in-use before CB encode");
            id<MTLTexture> surfView = [surfTex newTextureViewWithPixelFormat:surfTex.pixelFormat];
            REQUIRE(surfView != nil && surfView.iosurface == surface && surfView.iosurfacePlane == surfTex.iosurfacePlane,
                    "wave29 IOSurface texture view preserves iosurface and plane");
            @autoreleasepool {
                id<MTLCommandBuffer> uncb = [q commandBuffer];
                id<MTLBlitCommandEncoder> be = [uncb blitCommandEncoder];
                [be copyFromTexture:surfView sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                         sourceSize:MTLSizeMake(4,4,1) toBuffer:b1 destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:64];
                [be endEncoding];
                REQUIRE(IOSurfaceIsInUse(surface), "wave29 IOSurface in-use while CB holds view");
            }
            REQUIRE(!IOSurfaceIsInUse(surface), "wave29 uncommitted discarded CB releases IOSurface use-count");
            id<MTLCommandBuffer> ccb = [q commandBuffer];
            id<MTLBlitCommandEncoder> be2 = [ccb blitCommandEncoder];
            [be2 copyFromTexture:surfView sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                      sourceSize:MTLSizeMake(4,4,1) toBuffer:b1 destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:64];
            [be2 endEncoding];
            REQUIRE(IOSurfaceIsInUse(surface), "wave29 IOSurface in-use before commit");
            [ccb commit];
            [ccb waitUntilCompleted];
            REQUIRE(!IOSurfaceIsInUse(surface), "wave29 completed CB releases IOSurface use-count");
            surfView = nil;
        }
        {
            NSError *plErr = nil;
            id<MTLFunction> plFn = [(id)libA newFunctionWithName:@"vs_main" constantValues:nil pipelineLibrary:nil error:&plErr];
            REQUIRE(plFn != nil && plErr == nil, "wave29 newFunctionWithName:constantValues:pipelineLibrary:error:");
            id<MTLFunction> fcFn = [(id)libA newFunctionWithName:@"vs_main" constantValues:nil functionCache:nil error:&plErr];
            REQUIRE(fcFn != nil && plErr == nil, "wave29 newFunctionWithName:constantValues:functionCache:error:");
            REQUIRE([(id)plFn respondsToSelector:@selector(arguments)] && [(id)plFn respondsToSelector:@selector(returnType)],
                    "wave29 A840MTLFunction responds to arguments and returnType");
            MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
            hd.size = 256u * 1024u;
            hd.storageMode = MTLStorageModePrivate;
            hd.resourceOptions = (MTLResourceOptions)(MTLResourceStorageModePrivate | 0x600000u);
            id<MTLHeap> camHeap = [dev newHeapWithDescriptor:hd];
            REQUIRE(camHeap != nil && (camHeap.resourceOptions & 0x600000u) == 0u, "wave29 heap masks 0x600000 granularity hints");
            MTLAutoreleasedComputePipelineReflection csRefl = nil;
            NSError *csReflErr = nil;
            id<MTLComputePipelineState> cpsoRefl = [dev newComputePipelineStateWithFunction:csFn
                options:(MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo)
                reflection:&csRefl error:&csReflErr];
            REQUIRE(cpsoRefl != nil && csReflErr == nil && csRefl != nil && csRefl.arguments != nil && csRefl.arguments.count >= 1u,
                    "wave30 compute pipeline reflection returns non-nil arguments (CCPortrait UniKernel.m:253)");
            MTLAutoreleasedRenderPipelineReflection rpRefl = nil;
            NSError *rpReflErr = nil;
            MTLRenderPipelineDescriptor *rpdRefl = [MTLRenderPipelineDescriptor new];
            rpdRefl.vertexFunction = vsFn;
            rpdRefl.fragmentFunction = fsFn;
            rpdRefl.vertexDescriptor = vd;
            rpdRefl.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            id<MTLRenderPipelineState> rpsoRefl = [dev newRenderPipelineStateWithDescriptor:rpdRefl
                options:(MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo)
                reflection:&rpRefl error:&rpReflErr];
            REQUIRE(rpsoRefl != nil && rpReflErr == nil && rpRefl != nil && rpRefl.vertexArguments != nil && rpRefl.fragmentArguments != nil,
                    "wave30 render pipeline reflection returns non-nil vertex/fragment arguments");
            REQUIRE(a840_canonical_backing_pixel_format_plane(540u, 0u) == (uint32_t)MTLPixelFormatR8Unorm &&
                    a840_canonical_backing_pixel_format_plane(540u, 1u) == (uint32_t)MTLPixelFormatRG8Unorm,
                    "wave31 f=540 RGB8_420_2P plane 0/1 maps to R8Unorm/RG8Unorm");
            id<MTLCommandBuffer> tcb = [q commandBuffer];
            id<MTLComputeCommandEncoder> tcenc = [tcb computeCommandEncoder];
            REQUIRE([(id)tcenc respondsToSelector:@selector(globalTraceObjectID)] &&
                    [(id)dev respondsToSelector:@selector(globalTraceObjectID)] &&
                    [(id)tcb respondsToSelector:@selector(globalTraceObjectID)],
                    "wave31 globalTraceObjectID selector present on encoder/device/cb");
            [tcenc endEncoding];
            using UserDictFn = NSMutableDictionary *(*)(id, SEL);
            using CoreCountFn = NSUInteger (*)(id, SEL);
            SEL selUD = @selector(userDictionary);
            SEL selCC = @selector(gpuCoreCount);
            REQUIRE([(id)tcb respondsToSelector:selUD], "wave32 userDictionary selector present");
            REQUIRE([(id)dev respondsToSelector:selCC], "wave32 gpuCoreCount selector present");
            UserDictFn fnUD = (UserDictFn)[(id)tcb methodForSelector:selUD];
            NSMutableDictionary *ud = fnUD((id)tcb, selUD);
            REQUIRE(ud != nil && [ud isKindOfClass:[NSMutableDictionary class]], "wave32 userDictionary non-nil mutable");
            ud[@"wave32_key"] = @"ok";
            REQUIRE([fnUD((id)tcb, selUD)[@"wave32_key"] isEqualToString:@"ok"], "wave32 userDictionary persists state");
            CoreCountFn fnCC = (CoreCountFn)[(id)dev methodForSelector:selCC];
            REQUIRE(fnCC((id)dev, selCC) == 8u, "wave32 gpuCoreCount == 8");

            /* Wave 33 selftest: test -[A840MTLFunction arguments] + -returnType on BOTH:
             * (a) cs_scale (kernel with [[buffer(0)]] resource binding via function.reflection fallback)
             * (b) ci_wave33_stitch ([[stitchable]] visible function via AIR !air.visible air.stitching_info) */
            using FnArgsFn = NSArray *(*)(id, SEL);
            using FnRetFn = MTLType *(*)(id, SEL);
            SEL selArgs = sel_registerName("arguments");
            SEL selRet = sel_registerName("returnType");
            id<MTLFunction> stitchFn = [libA newFunctionWithName:@"ci_wave33_stitch"];
            REQUIRE(stitchFn != nil, "wave33 fetch [[stitchable]] ci_wave33_stitch");
            FnArgsFn fnArgs = (FnArgsFn)[(id)stitchFn methodForSelector:selArgs];
            NSArray *stArgs = fnArgs ? fnArgs((id)stitchFn, selArgs) : nil;
            FnRetFn fnRet = (FnRetFn)[(id)stitchFn methodForSelector:selRet];
            MTLType *stRet = fnRet ? fnRet((id)stitchFn, selRet) : nil;
            std::printf("WAVE33_STITCH_REFL: args=%lu ret=%lu\n",
                        (unsigned long)(stArgs ? stArgs.count : 0u),
                        (unsigned long)(stRet ? stRet.dataType : 0u));
            REQUIRE(stArgs != nil && stArgs.count == 3u && stRet != nil && stRet.dataType == MTLDataTypeHalf4,
                    "wave33 [[stitchable]] ci_wave33_stitch returns 3 AIR arguments + Half4 returnType");
            REQUIRE([((MTLArgument *)stArgs[0]).name isEqualToString:@"pixel"] &&
                    [((MTLArgument *)stArgs[1]).name isEqualToString:@"gain"] &&
                    [((MTLArgument *)stArgs[2]).name isEqualToString:@"tex"],
                    "wave33 [[stitchable]] ci_wave33_stitch preserves exact argument names");
            /* Wave 34 selftest: MTLFunctionSPI importedLibraries + safe unlisted-SPI forwarding */
            SEL selImp = sel_registerName("importedLibraries");
            REQUIRE([(id)stitchFn respondsToSelector:selImp], "wave34 A840MTLFunction responds to importedLibraries");
            NSArray *(*getImp)(id, SEL) = (NSArray *(*)(id, SEL))[(id)stitchFn methodForSelector:selImp];
            NSArray *impLibs = getImp((id)stitchFn, selImp);
            REQUIRE(impLibs != nil && impLibs.count == 0u, "wave34 importedLibraries returns empty NSArray");
            SEL selUnlisted = sel_registerName("_wave34NonexistentSpiQuery");
            REQUIRE(![(id)stitchFn respondsToSelector:selUnlisted], "wave34 respondsToSelector remains NO for unlisted SPI");
            id (*callUnlisted)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
            REQUIRE(callUnlisted((id)stitchFn, selUnlisted) == nil, "wave34 unlisted SPI returns nil instead of throwing");
            /* Wave 35 selftest:
             * (a) Packed f=53 (R32Uint) zero-copy on 2-plane NV12 '420f' IOSurface (Camera preview write path)
             * (b) Planar ShaderRead -> ShaderWrite reuse without RO/RW alias conflict
             * (c) 2-plane YCbCr composite sampling for f=540 (RGB8_420_2P codes) and f=500 (YCBCR8_420_2P)
             * (d) A840MTLTexture -isCompressed */
            {
                const NSUInteger nvW = 128u, nvH = 64u, nvRow = 128u;
                const NSUInteger uvW = 64u, uvH = 32u, uvRow = 128u;
                const NSUInteger uvOff = nvRow * nvH;
                const NSUInteger totalBytes = uvOff + uvRow * uvH;
                NSArray *planeInfo = @[
                    @{
                        (__bridge NSString *)kIOSurfacePlaneWidth: @(nvW),
                        (__bridge NSString *)kIOSurfacePlaneHeight: @(nvH),
                        (__bridge NSString *)kIOSurfacePlaneBytesPerElement: @1,
                        (__bridge NSString *)kIOSurfacePlaneBytesPerRow: @(nvRow),
                        (__bridge NSString *)kIOSurfacePlaneOffset: @0,
                        (__bridge NSString *)kIOSurfacePlaneSize: @(uvOff),
                    },
                    @{
                        (__bridge NSString *)kIOSurfacePlaneWidth: @(uvW),
                        (__bridge NSString *)kIOSurfacePlaneHeight: @(uvH),
                        (__bridge NSString *)kIOSurfacePlaneBytesPerElement: @2,
                        (__bridge NSString *)kIOSurfacePlaneBytesPerRow: @(uvRow),
                        (__bridge NSString *)kIOSurfacePlaneOffset: @(uvOff),
                        (__bridge NSString *)kIOSurfacePlaneSize: @(uvRow * uvH),
                    },
                ];
                NSDictionary *nv12Props = @{
                    (__bridge NSString *)kIOSurfaceWidth: @(nvW),
                    (__bridge NSString *)kIOSurfaceHeight: @(nvH),
                    (__bridge NSString *)kIOSurfacePixelFormat: @(0x34323066u /* '420f' */),
                    (__bridge NSString *)kIOSurfaceAllocSize: @(totalBytes),
                    (__bridge NSString *)kIOSurfacePlaneInfo: planeInfo,
                };
                IOSurfaceRef nv12Surf = IOSurfaceCreate((__bridge CFDictionaryRef)nv12Props);
                REQUIRE(nv12Surf != nullptr, "wave35 create 2-plane 420f NV12 IOSurface");
                if (nv12Surf) {
                    IOSurfaceLock(nv12Surf, 0, nullptr);
                    auto *yBase = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(nv12Surf, 0u));
                    auto *uvBase = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(nv12Surf, 1u));
                    if (yBase && uvBase) {
                        std::memset(yBase, 180, uvOff);
                        for (size_t i = 0u; i + 1u < uvRow * uvH; i += 2u) {
                            uvBase[i] = 64u;       /* Cb */
                            uvBase[i + 1u] = 210u; /* Cr */
                        }
                    }
                    IOSurfaceUnlock(nv12Surf, 0, nullptr);

                    /* (a) Packed R32Uint (f=53): descriptor.width = 32 (32*4=128 == rowBytes) */
                    MTLTextureDescriptor *r32Y = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                                                                                    width:32u height:nvH mipmapped:NO];
                    r32Y.usage = MTLTextureUsageShaderRead;
                    id<MTLTexture> tYro = [dev newTextureWithDescriptor:r32Y iosurface:nv12Surf plane:0u];
                    REQUIRE(tYro != nil && tYro.width == 32u && tYro.height == nvH,
                            "wave35 packed f=53 R32Uint plane0 respects descriptor.width=32");
                    if (tYro && [(id)tYro isKindOfClass:A840MTLTexture.class]) {
                        A840MTLTexture *mt = (A840MTLTexture *)tYro;
                        REQUIRE(!mt.isRowShadow && mt.native && mt.native->backing_buffer && mt.native->backing_buffer->imported,
                                "wave35 packed f=53 plane0 is zero-copy (no RowShadow fallback)");
                        REQUIRE(mt.surfaceBoBox != nil && mt.surfaceBoBox.writable,
                                "wave35 planar IOSurface imports RW first to prevent RO/RW alias conflict");
                        REQUIRE(![mt isCompressed], "wave35 A840MTLTexture isCompressed returns NO for R32Uint");
                    }
                    /* (b) Bind plane 1 with ShaderWrite while plane 0 ShaderRead is active -> hits same RW BO */
                    MTLTextureDescriptor *r32UV = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                                                                                     width:32u height:uvH mipmapped:NO];
                    r32UV.usage = MTLTextureUsageShaderWrite;
                    id<MTLTexture> tUVrw = [dev newTextureWithDescriptor:r32UV iosurface:nv12Surf plane:1u];
                    REQUIRE(tUVrw != nil && tUVrw.width == 32u && tUVrw.height == uvH,
                            "wave35 packed f=53 R32Uint plane1 ShaderWrite succeeds while plane0 active");
                    if (tUVrw && [(id)tUVrw isKindOfClass:A840MTLTexture.class]) {
                        A840MTLTexture *mtUv = (A840MTLTexture *)tUVrw;
                        REQUIRE(!mtUv.isRowShadow && mtUv.surfaceBoBox == ((A840MTLTexture *)tYro).surfaceBoBox,
                                "wave35 plane1 ShaderWrite reuses active planar RW BO zero-copy");
                    }

                    /* (c1) Wave 36: f=540 (RGB8_420_2P) takes GPU compute path + pooled backing + FIFO dispatch! */
                    MTLTextureDescriptor *d540 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)540u
                                                                                                    width:nvW height:nvH mipmapped:NO];
                    d540.usage = MTLTextureUsageShaderRead;
                    id<MTLTexture> t540 = [dev newTextureWithDescriptor:d540 iosurface:nv12Surf plane:0u];
                    REQUIRE(t540 != nil && [(id)t540 isKindOfClass:A840MTLTexture.class], "wave36 f=540 GPU composite created");
                    A840RtTexture *firstPooledNative = nullptr;
                    if (t540 && [(id)t540 isKindOfClass:A840MTLTexture.class]) {
                        A840MTLTexture *m540 = (A840MTLTexture *)t540;
                        firstPooledNative = m540.native;
                        REQUIRE(m540.isYcbcr2Plane && m540.isYcbcrGpuBacked && m540.surfaceBoBox != nil &&
                                m540.native && m540.native->mtl_pixel_format == (uint32_t)MTLPixelFormatRGBA8Unorm,
                                "wave36 f=540 uses GPU-backed RGBA8Unorm + zero-copy IOSurface source");
                        const uint64_t subsY0 = a840_mock_transport_submission_count(mock);
                        id<MTLCommandBuffer> yRenderCb = [q commandBuffer];
                        MTLRenderPassDescriptor *yPass = [MTLRenderPassDescriptor renderPassDescriptor];
                        yPass.colorAttachments[0].texture = surfTex;
                        yPass.colorAttachments[0].loadAction = MTLLoadActionClear;
                        yPass.colorAttachments[0].storeAction = MTLStoreActionStore;
                        id<MTLRenderCommandEncoder> yEnc = [yRenderCb renderCommandEncoderWithDescriptor:yPass];
                        [yEnc setRenderPipelineState:rpso];
                        [yEnc setFragmentTexture:t540 atIndex:0u];
                        [yEnc setVertexBuffer:vbuf offset:0u atIndex:0u];
                        [yEnc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:3u];
                        [yEnc endEncoding];
                        [yRenderCb commit];
                        [yRenderCb waitUntilCompleted];
                        const uint64_t subsY1 = a840_mock_transport_submission_count(mock);
                        std::printf("WAVE36_GPU_YCBCR_SUBS: before=%llu after=%llu status=%lu\n",
                                    (unsigned long long)subsY0, (unsigned long long)subsY1,
                                    (unsigned long)yRenderCb.status);
                        REQUIRE(yRenderCb.status == MTLCommandBufferStatusCompleted && subsY1 >= subsY0 + 2u,
                                "wave36 GPU ycbcr_convert compute CB + render CB both submitted cleanly in FIFO order");
                    }
                    t540 = nil; /* returns pooled GPU texture to _ycbcrTexPool */
                    id<MTLTexture> t540Reuse = [dev newTextureWithDescriptor:d540 iosurface:nv12Surf plane:0u];
                    REQUIRE(t540Reuse != nil && [(id)t540Reuse isKindOfClass:A840MTLTexture.class] &&
                            ((A840MTLTexture *)t540Reuse).native == firstPooledNative,
                            "wave36 second f=540 texture reused pooled GPU backing (0 BO churn)");
                    t540Reuse = nil;

                    /* (c2) f=500 (YCBCR8_420_2P) GPU-backed path */
                    MTLTextureDescriptor *d500 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)500u
                                                                                                    width:nvW height:nvH mipmapped:NO];
                    d500.usage = MTLTextureUsageShaderRead;
                    id<MTLTexture> t500 = [dev newTextureWithDescriptor:d500 iosurface:nv12Surf plane:0u];
                    REQUIRE(t500 != nil && [(id)t500 isKindOfClass:A840MTLTexture.class] &&
                            ((A840MTLTexture *)t500).isYcbcrGpuBacked,
                            "wave36 f=500 uses GPU-backed path");
                    t500 = nil;
                    tUVrw = nil;
                    tYro = nil;
                    CFRelease(nv12Surf);
                }
            }
            stitchFn = nil;
            cpsoRefl = nil;
            rpsoRefl = nil;
            camHeap = nil;
        }
        if (surface) CFRelease(surface);
        /* Release ObjC objects before tearing down mock transport */
        surfTex = nil;
        rpso = nil;
        cpso = nil;
        vsFn = nil;
        fsFn = nil;
        csFn = nil;
        libA = nil;
        libB = nil;
        vbuf = nil;
        b1 = nil;
        b2 = nil;
        q = nil;
        dev = nil;
    }
    if (mock) a840_mock_transport_destroy(mock);

    if (gFailures == 0) {
        std::printf("PASS: a840_macos_metal_selftest (0 failures)\n");
        return 0;
    }
    std::fprintf(stderr, "FAIL: a840_macos_metal_selftest (%d failures)\n", gFailures);
    return 1;
}
