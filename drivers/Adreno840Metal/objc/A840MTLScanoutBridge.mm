/* SPDX-License-Identifier: MIT */
/* Apple SDK and arm64e linkage are qualified by Mac CI.
 * Wave 12 pure native CARenderServer / MDSS 120Hz scanout bridge & Phase 3 hwtest adapters. */
#import <CoreFoundation/CoreFoundation.h>
#import "A840MTLScanoutBridge.h"
#import "A840MTLCommand.h"
#import "A840MTLEncoders.h"
#import "A840MTLResource.h"
#include "../transport/a840_hwtest_hook.h"
#include "Adreno840Regs.h"
#include "NativeAdrenoABI_v3.h"

#import "A840MTLDiagnostics.h"
#include <atomic>
#include <cstring>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
extern "C" void sys_dcache_flush(void *start, size_t length);
static inline uint64_t a840ScanoutNowUs(void)
{
    struct timespec ts{};
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * UINT64_C(1000000) + static_cast<uint64_t>(ts.tv_nsec) / 1000u;
}

static void *hwtestPhase3NewUbwcTexture(void *rawDevice,
                                        uint32_t width,
                                        uint32_t height,
                                        unsigned forScanout)
{
    if (!rawDevice || width == 0u || height == 0u) return nullptr;
    id obj = (__bridge id)rawDevice;
    if (![obj isKindOfClass:A840MTLDevice.class]) return nullptr;
    A840MTLDevice *device = (A840MTLDevice *)obj;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:width
                                                                                   height:height
                                                                                mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    A840MTLTexture *tex = [device newNativeUbwcTextureWithDescriptor:desc forScanout:(forScanout != 0u)];
    if (!tex) return nullptr;
    /* Caller expects +0 bridged id<MTLTexture>; keep autoreleased in caller's pool. */
    return (void *)CFAutorelease((__bridge_retained CFTypeRef)tex);
}

static int hwtestPhase3EncodeScanout(void *rawCommand,
                                     void *rawSource,
                                     void *rawDestination,
                                     unsigned mode)
{
    if (!rawCommand || !rawSource || !rawDestination || mode > 1u) return -1;
    id cbObj = (__bridge id)rawCommand;
    id srcObj = (__bridge id)rawSource;
    id dstObj = (__bridge id)rawDestination;
    if (![cbObj isKindOfClass:A840MTLCommandBuffer.class] ||
        ![srcObj isKindOfClass:A840MTLTexture.class] ||
        ![dstObj isKindOfClass:A840MTLTexture.class]) {
        return -1;
    }
    A840MTLCommandBuffer *cb = (A840MTLCommandBuffer *)cbObj;
    A840MTLScanoutBridge *bridge = cb.owner.scanoutBridge;
    if (!bridge) return -1;
    return [bridge encodePhase3ScanoutOnCommand:cb
                                         source:(A840MTLTexture *)srcObj
                                    destination:(A840MTLTexture *)dstObj
                                           mode:mode];
}

void a840_mtl_install_phase3_hwtest_adapters(void)
{
    a840_hwtest_phase3_register_adapters(hwtestPhase3NewUbwcTexture, hwtestPhase3EncodeScanout);
}


namespace {

/* Exact NativeGOPWire.h hand-off ABI (shared with NativeLegacyDisplay in XNU). */
enum {
    kNgpVersion = 1u,
    kNgpBgrx8888 = 1u,
    kNgpMethodMode = 0u,
    kNgpMethodWaitSwap = 2u,
    kNgpMethodCompleteSwap = 3u,
    kNgpOpenTypeHandoff = 0x4148u,
    kNgpTunnelBase = 0x7000u,
    kNgpTunnelMagic = 0x4e544e4cu,
    kNgpTunnelProbe = 0xffffffffu,
    kNgpMemoryScanoutToken = 0x5343u,
    kNgpMapInhibitCache = 0x101u
};

struct A840NgpMode {
    uint32_t version;
    uint32_t format;
    uint64_t width;
    uint64_t height;
    uint64_t stride;
    uint64_t bytes;
};

struct A840NgpWait {
    uint64_t timeout_ms;
};

struct A840NgpSwap {
    uint64_t sequence;
    uint64_t address;
    uint64_t bytes;
    uint64_t stride;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t reserved; /* mapping id */
};

struct A840NgpComplete {
    uint64_t sequence;
    uint32_t status;
    uint32_t reserved;
};

struct A840GopThreadArgs {
    void *bridgeRef;
    void *deviceRef;
    unsigned port;
};

struct A840GopLink {
    unsigned conn = 0u;
    uint32_t selector = 0u;
    int (*callFn)(unsigned, uint32_t, const void *, size_t, void *, size_t *) = nullptr;
    int (*mapFn)(unsigned, uint32_t, unsigned, uint64_t *, uint64_t *, uint32_t) = nullptr;
    int (*openFn)(unsigned, unsigned, uint32_t, unsigned *) = nullptr;
    int (*closeFn)(unsigned) = nullptr;

    bool probe()
    {
        const uint32_t probeBuf[2] = {kNgpTunnelMagic, kNgpTunnelProbe};
        for (uint32_t sel = 0u; sel < 256u; ++sel) {
            if (callFn(conn, sel, probeBuf, sizeof(probeBuf), nullptr, nullptr) == 0) {
                selector = sel;
                return true;
            }
        }
        return false;
    }

    int method(uint32_t m, const void *inBuf, size_t inBytes, void *outBuf, size_t outBytes)
    {
        uint8_t req[8 + 128] = {};
        if (inBytes > 128u) return -1;
        const uint32_t hdr[2] = {kNgpTunnelMagic, m};
        std::memcpy(req, hdr, 8u);
        if (inBytes && inBuf) std::memcpy(req + 8u, inBuf, inBytes);
        size_t o = outBytes;
        return callFn(conn, selector, req, 8u + inBytes, outBytes ? outBuf : nullptr, outBytes ? &o : nullptr);
    }
};

static void *a840GopScanoutThreadMain(void *rawArg)
{
    A840GopThreadArgs *args = static_cast<A840GopThreadArgs *>(rawArg);
    A840MTLScanoutBridge *bridge = (__bridge_transfer A840MTLScanoutBridge *)args->bridgeRef;
    A840MTLDevice *device = (__bridge_transfer A840MTLDevice *)args->deviceRef;
    const unsigned port = args->port;
    delete args;

    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    /* sys030 (NativeMetal PR #58 / AdrenoMetal PR #84): run dedicated 120Hz scanout presentation
     * thread with Mach real-time constraints so shader compiles never preempt scanout. */
    {
        mach_timebase_info_data_t tb{};
        if (mach_timebase_info(&tb) == KERN_SUCCESS && tb.numer != 0u) {
            auto nsToAbs = [&](uint64_t ns) -> uint32_t {
                return static_cast<uint32_t>((ns * static_cast<uint64_t>(tb.denom)) / static_cast<uint64_t>(tb.numer));
            };
            thread_time_constraint_policy_data_t tc{};
            tc.period = nsToAbs(UINT64_C(8333333));
            tc.computation = nsToAbs(UINT64_C(2000000));
            tc.constraint = nsToAbs(UINT64_C(4000000));
            tc.preemptible = 1;
            (void)thread_policy_set(mach_thread_self(),
                                    THREAD_TIME_CONSTRAINT_POLICY,
                                    reinterpret_cast<thread_policy_t>(&tc),
                                    THREAD_TIME_CONSTRAINT_POLICY_COUNT);
        }
    }
    sleep(2);

    @autoreleasepool {
        a840diag::markPort(port, 0x6700u);
        void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_LOCAL);
        if (!iokit) {
            a840diag::reportText("P0 no-iokit");
            return nullptr;
        }
        A840GopLink link{};
        link.openFn = reinterpret_cast<int (*)(unsigned, unsigned, uint32_t, unsigned *)>(dlsym(iokit, "IOServiceOpen"));
        link.closeFn = reinterpret_cast<int (*)(unsigned)>(dlsym(iokit, "IOServiceClose"));
        link.callFn = reinterpret_cast<int (*)(unsigned, uint32_t, const void *, size_t, void *, size_t *)>(
            dlsym(iokit, "IOConnectCallStructMethod"));
        link.mapFn = reinterpret_cast<int (*)(unsigned, uint32_t, unsigned, uint64_t *, uint64_t *, uint32_t)>(
            dlsym(iokit, "IOConnectMapMemory64"));
        if (!link.openFn || !link.callFn || !link.mapFn) {
            a840diag::reportText("P0 no-syms");
            return nullptr;
        }
        const int openRc = link.openFn(port, mach_task_self(), kNgpOpenTypeHandoff, &link.conn);
        if (openRc != 0 || !link.conn) {
            char msg[64] = {};
            snprintf(msg, sizeof(msg), "P0 e%x", (unsigned)openRc);
            a840diag::reportText(msg);
            return nullptr;
        }
        a840diag::markPort(port, 0x6701u);
        if (!link.probe()) {
            a840diag::reportText("P1 no-sel");
            if (link.closeFn) link.closeFn(link.conn);
            return nullptr;
        }
        a840diag::markPort(port, 0x6710u);
        A840NgpMode mode{};
        const int modeRc = link.method(kNgpTunnelBase + kNgpMethodMode, nullptr, 0u, &mode, sizeof(mode));
        a840diag::markPort(port, 0x6711u);
        if (modeRc != 0 || mode.version != kNgpVersion || mode.format != kNgpBgrx8888 ||
            mode.width == 0u || mode.height == 0u || mode.stride < mode.width * 4u ||
            mode.bytes < mode.stride * mode.height) {
            char msg[64] = {};
            snprintf(msg, sizeof(msg), "P2 e%x v%u f%u", (unsigned)modeRc, mode.version, mode.format);
            a840diag::reportText(msg);
            if (link.closeFn) link.closeFn(link.conn);
            return nullptr;
        }
        a840diag::markPort(port, 0x6712u);
        uint64_t scanoutAddr = 0u, scanoutLen = 0u;
        const int mapRc = link.mapFn(link.conn, kNgpMemoryScanoutToken, mach_task_self(),
                                     &scanoutAddr, &scanoutLen, kNgpMapInhibitCache);
        a840diag::markPort(port, 0x6713u);
        if (mapRc != 0 || !scanoutAddr || scanoutLen < mode.bytes) {
            char msg[64] = {};
            snprintf(msg, sizeof(msg), "P3 map e%x", (unsigned)mapRc);
            a840diag::reportText(msg);
            if (link.closeFn) link.closeFn(link.conn);
            return nullptr;
        }
        const size_t page = (size_t)getpagesize();
        const size_t alignedScanoutBytes = ((size_t)mode.bytes + page - 1u) & ~(page - 1u);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLBuffer> targetBuf = [device newBufferWithBytesNoCopy:(void *)(uintptr_t)scanoutAddr
                                                            length:alignedScanoutBytes
                                                           options:(MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined)
                                                       deallocator:nil];
        if (!queue || !targetBuf) {
            a840diag::reportText("P3 no-target-buf");
            if (link.closeFn) link.closeFn(link.conn);
            return nullptr;
        }
        if (![(id)targetBuf isKindOfClass:A840MTLBuffer.class] ||
            !((A840MTLBuffer *)targetBuf).native ||
            !((A840MTLBuffer *)targetBuf).native->imported) {
            a840diag::reportText("P3 target-not-imported");
            if (link.closeFn) link.closeFn(link.conn);
            return nullptr;
        }
        a840diag::markPort(port, 0x6715u);
        a840diag::reportText("P4 serving-native-a840");

        NSMutableDictionary<NSNumber *, id<MTLBuffer>> *srcCache = [NSMutableDictionary new];
        NSMutableDictionary<NSNumber *, NSNumber *> *srcAddrMap = [NSMutableDictionary new];
        NSMutableDictionary<NSNumber *, NSNumber *> *srcBytesMap = [NSMutableDictionary new];
        NSMutableDictionary<NSNumber *, NSValue *> *srcViewMap = [NSMutableDictionary new];
        NSMutableDictionary<NSNumber *, NSNumber *> *srcStrideMap = [NSMutableDictionary new];

        A840RtTexture *cachedDstView = nullptr;
        uint32_t cachedDstW = 0u, cachedDstH = 0u;
        auto clearSrcCache = [&]() {
            for (NSValue *v in srcViewMap.allValues) {
                auto *tv = static_cast<A840RtTexture *>(v.pointerValue);
                if (tv) a840_rt_texture_release(tv);
            }
            [srcViewMap removeAllObjects];
            [srcStrideMap removeAllObjects];
            [srcCache removeAllObjects];
            [srcAddrMap removeAllObjects];
            [srcBytesMap removeAllObjects];
        };

        uint64_t frames = 0u, failures = 0u;
        uint64_t prevFrameUs = 0u, lastReportUs = 0u;
        uint64_t winFrames = 0u, winAnimFrames = 0u, winAnimDtSum = 0u, winAnimDtMax = 0u;
        uint64_t winBlitSum = 0u, winBlitMax = 0u, winFast120 = 0u;
        uint64_t winWaitSum = 0u, winWaitMax = 0u;
        uint64_t lastIdleHash = 0u, lastIdleAddr = 0u, winIdleSamePix = 0u, winIdleSameAddr = 0u;
        uint32_t idleDiagCount = 0u, lastIdlePassSeq = 0u;
        uint32_t *idlePrevSnap = nullptr;
        uint32_t idleSnapW = 0u, idleSnapH = 0u;

        for (;;) {
            @autoreleasepool {
                A840NgpWait waitReq{500u};
                A840NgpSwap swap{};
                if (frames == 0u && failures == 0u) a840diag::markPort(port, 0x6720u);
                const uint64_t tWait0 = a840ScanoutNowUs();
                const int waitRc = link.method(kNgpTunnelBase + kNgpMethodWaitSwap,
                                               &waitReq, sizeof(waitReq), &swap, sizeof(swap));
                if (waitRc != 0) {
                    if ((unsigned)waitRc == 0xe00002d6u /* kIOReturnTimeout */) continue;
                    char msg[64] = {};
                    snprintf(msg, sizeof(msg), "PX wait e%x f%llu", (unsigned)waitRc, (unsigned long long)frames);
                    a840diag::reportText(msg);
                    break;
                }
                const uint64_t tStartUs = a840ScanoutNowUs();
                const uint64_t waitUs = (tStartUs >= tWait0) ? (tStartUs - tWait0) : 0u;
                bool isIdleCadence = false;
                if (prevFrameUs != 0u && tStartUs > prevFrameUs) {
                    const uint64_t dt = tStartUs - prevFrameUs;
                    if (dt < 50000u) {
                        winAnimFrames++;
                        winAnimDtSum += dt;
                        if (dt > winAnimDtMax) winAnimDtMax = dt;
                        if (dt <= 9500u) winFast120++;
                        winWaitSum += waitUs;
                        if (waitUs > winWaitMax) winWaitMax = waitUs;
                    } else {
                        isIdleCadence = true;
                    }
                }
                prevFrameUs = tStartUs;
                if (isIdleCadence && swap.address && swap.width > 0u && swap.height > 0u &&
                    swap.bytes >= swap.stride * swap.height) {
                    /* Sample 16 spread pixels ONLY on slow (>=50ms) idle cadence — zero cost during 120Hz. */
                    const uint8_t *sBase = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(swap.address));
                    uint64_t h = UINT64_C(0xcbf29ce484222325);
                    for (uint32_t sy = 0u; sy < 4u; ++sy) {
                        const uint32_t py = (uint32_t)(((uint64_t)(sy * 2u + 1u) * swap.height) / 8u);
                        for (uint32_t sx = 0u; sx < 4u; ++sx) {
                            const uint32_t px = (uint32_t)(((uint64_t)(sx * 2u + 1u) * swap.width) / 8u);
                            const uint32_t pxv = *reinterpret_cast<const volatile uint32_t *>(
                                sBase + (size_t)py * (size_t)swap.stride + (size_t)px * 4u);
                            h ^= (uint64_t)pxv;
                            h *= UINT64_C(0x100000001b3);
                        }
                    }
                    if (h == lastIdleHash) winIdleSamePix++;
                    if (swap.address == lastIdleAddr) winIdleSameAddr++;
                    lastIdleHash = h;
                    lastIdleAddr = swap.address;
                }

                bool ok = false;
                if (swap.format == kNgpBgrx8888 &&
                    swap.address && swap.bytes >= swap.stride * swap.height &&
                    swap.width <= mode.width && swap.height <= mode.height && swap.stride >= swap.width * 4u) {
                    const size_t alignedSrcBytes = ((size_t)swap.bytes + page - 1u) & ~(page - 1u);
                    id<MTLBuffer> srcBuf = nil;
                    A840RtTexture *cachedSrcView = nullptr;
                    NSNumber *cacheKey = swap.reserved ? @(swap.reserved) : nil;
                    if (cacheKey) {
                        NSNumber *prevAddr = srcAddrMap[cacheKey];
                        NSNumber *prevBytes = srcBytesMap[cacheKey];
                        if (prevAddr && prevAddr.unsignedLongLongValue == swap.address &&
                            prevBytes && prevBytes.unsignedLongLongValue == swap.bytes) {
                            srcBuf = srcCache[cacheKey];
                            NSNumber *prevStride = srcStrideMap[cacheKey];
                            if (prevStride && prevStride.unsignedLongLongValue == swap.stride) {
                                NSValue *svVal = srcViewMap[cacheKey];
                                if (svVal) cachedSrcView = static_cast<A840RtTexture *>(svVal.pointerValue);
                            }
                        }
                    }
                    if (!srcBuf) {
                        /* Use WriteCombined on swap source after initial frames so GPU-rendered frames
                         * skip redundant 12.6 MB CPU sys_dcache_flush on every scanout present. */
                        srcBuf = [device newBufferWithBytesNoCopy:(void *)(uintptr_t)swap.address
                                                           length:alignedSrcBytes
                                                          options:(MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined)
                                                      deallocator:nil];
                        if (srcBuf && cacheKey) {
                            if (srcCache.count >= 16u) clearSrcCache();
                            srcCache[cacheKey] = srcBuf;
                            srcAddrMap[cacheKey] = @(swap.address);
                            srcBytesMap[cacheKey] = @(swap.bytes);
                        }
                    }
                    if (frames < 4u) {
                        sys_dcache_flush(reinterpret_cast<void *>(static_cast<uintptr_t>(swap.address)), alignedSrcBytes);
                    }
                    if (srcBuf) {
                        if ((swap.stride % 64u) == 0u && (mode.stride % 64u) == 0u &&
                            swap.stride <= UINT32_MAX && mode.stride <= UINT32_MAX) {
                            /* Reuse cached A840RtTexture views to avoid per-frame view alloc/free. */
                            if (!cachedDstView || cachedDstW != swap.width || cachedDstH != swap.height) {
                                if (cachedDstView) { a840_rt_texture_release(cachedDstView); cachedDstView = nullptr; }
                                A840RtTextureDesc dstDesc{};
                                dstDesc.mtl_pixel_format = (uint32_t)MTLPixelFormatBGRA8Unorm;
                                dstDesc.tex_type = A840_TEX_2D;
                                dstDesc.width = swap.width;
                                dstDesc.height = swap.height;
                                dstDesc.depth = 1u;
                                dstDesc.array_layers = 1u;
                                dstDesc.mip_levels = 1u;
                                dstDesc.samples = 1u;
                                dstDesc.tile_mode = A840_TILE_LINEAR;
                                dstDesc.pitch_bytes = (uint32_t)mode.stride;
                                dstDesc.usage_flags = A840_TEX_USAGE_RENDER_TARGET;
                                if (a840_rt_texture_create_on_buffer(device.runtime, ((A840MTLBuffer *)targetBuf).native,
                                                                     0u, &dstDesc, &cachedDstView) == A840_RT_OK) {
                                    cachedDstW = swap.width;
                                    cachedDstH = swap.height;
                                }
                            }
                            A840RtTexture *tempSrcView = nullptr;
                            if (!cachedSrcView && [(id)srcBuf isKindOfClass:A840MTLBuffer.class] && ((A840MTLBuffer *)srcBuf).native) {
                                A840RtTextureDesc srcDesc{};
                                srcDesc.mtl_pixel_format = (uint32_t)MTLPixelFormatBGRA8Unorm;
                                srcDesc.tex_type = A840_TEX_2D;
                                srcDesc.width = swap.width;
                                srcDesc.height = swap.height;
                                srcDesc.depth = 1u;
                                srcDesc.array_layers = 1u;
                                srcDesc.mip_levels = 1u;
                                srcDesc.samples = 1u;
                                srcDesc.tile_mode = A840_TILE_LINEAR;
                                srcDesc.pitch_bytes = (uint32_t)swap.stride;
                                srcDesc.usage_flags = A840_TEX_USAGE_SHADER_READ;
                                A840RtTexture *sv = nullptr;
                                if (a840_rt_texture_create_on_buffer(device.runtime, ((A840MTLBuffer *)srcBuf).native,
                                                                     0u, &srcDesc, &sv) == A840_RT_OK && sv) {
                                    sv->color_format_id = A840_FMT6_8_8_8_X8_UNORM;
                                    if (cacheKey) {
                                        NSValue *oldVal = srcViewMap[cacheKey];
                                        if (oldVal) {
                                            auto *oldTv = static_cast<A840RtTexture *>(oldVal.pointerValue);
                                            if (oldTv) a840_rt_texture_release(oldTv);
                                        }
                                        srcViewMap[cacheKey] = [NSValue valueWithPointer:sv];
                                        srcStrideMap[cacheKey] = @(swap.stride);
                                        cachedSrcView = sv;
                                    } else {
                                        tempSrcView = sv;
                                        cachedSrcView = sv;
                                    }
                                }
                            }
                            A840MTLCommandBuffer *cb = (A840MTLCommandBuffer *)[queue commandBuffer];
                            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                            if (cb && blit && [(id)blit isKindOfClass:A840MTLBlitEncoder.class]) {
                                const BOOL encoded = (cachedSrcView && cachedDstView)
                                    ? [(A840MTLBlitEncoder *)blit encodeCachedScanoutBlitFromView:cachedSrcView
                                                                                           toView:cachedDstView
                                                                                            width:swap.width
                                                                                           height:swap.height
                                                                                     sourceBuffer:srcBuf
                                                                                destinationBuffer:targetBuf]
                                    : [(A840MTLBlitEncoder *)blit encodeLinearScanoutBlitFromBuffer:srcBuf
                                                                                       sourceStride:(uint32_t)swap.stride
                                                                                           toBuffer:targetBuf
                                                                                  destinationStride:(uint32_t)mode.stride
                                                                                              width:swap.width
                                                                                             height:swap.height];
                                [blit endEncoding];
                                if (encoded) {
                                    /* Direct synchronous submit+wait on dedicated USER_INTERACTIVE scanout thread:
                                     * zero GCD hops, zero _workQueue head-of-line blocking, zero _callbackQueue bounce. */
                                    [cb commitAndWaitSync];
                                    ok = (cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
                                }
                            }
                            if (tempSrcView) a840_rt_texture_release(tempSrcView);
                        } else {
                            const NSUInteger rowCopy = ((NSUInteger)swap.width * 4u) & ~(NSUInteger)3u;
                            ok = true;
                            for (uint32_t y0 = 0u; y0 < swap.height && ok; y0 += 128u) {
                                const uint32_t yEnd = (y0 + 128u < swap.height) ? (y0 + 128u) : swap.height;
                                A840MTLCommandBuffer *cb = (A840MTLCommandBuffer *)[queue commandBuffer];
                                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                                if (!cb || !blit) { ok = false; break; }
                                for (uint32_t y = y0; y < yEnd; ++y) {
                                    [blit copyFromBuffer:srcBuf sourceOffset:(NSUInteger)(y * swap.stride)
                                                toBuffer:targetBuf destinationOffset:(NSUInteger)(y * mode.stride)
                                                    size:rowCopy];
                                }
                                [blit endEncoding];
                                [cb commitAndWaitSync];
                                ok = (cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
                            }
                        }
                    }
                }
                const uint64_t tEndUs = a840ScanoutNowUs();
                const uint64_t blitUs = (tEndUs >= tStartUs) ? (tEndUs - tStartUs) : 0u;
                winFrames++;
                winBlitSum += blitUs;
                if (blitUs > winBlitMax) winBlitMax = blitUs;

                A840NgpComplete done{swap.sequence, ok ? 0u : 0xe00002bcu, 0u};
                const int compRc = link.method(kNgpTunnelBase + kNgpMethodCompleteSwap,
                                               &done, sizeof(done), nullptr, 0u);
                if (ok) ++frames; else ++failures;
                const BOOL periodicReport = (lastReportUs == 0u) || (tEndUs - lastReportUs >= UINT64_C(2000000)) || (winFrames >= 120u);
                if (frames == 1u || frames == 10u || frames == 50u || (!ok && failures <= 3u) || (ok && periodicReport)) {
                    char msg[128] = {};
                    if (ok) {
                        if (frames == 1u || frames == 10u || frames == 50u) {
                            const uint32_t rgbMask = (UINT32_C(1) << 24) - 1u;
                            uint32_t sNz = 0u, dNz = 0u, sHex = 0u, dHex = 0u;
                            const uint8_t *sBase = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(swap.address));
                            const uint8_t *dBase = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(scanoutAddr));
                            for (uint32_t gy = 0u; gy < 8u; ++gy) {
                                const uint32_t py = (uint32_t)(((uint64_t)(gy * 2u + 1u) * swap.height) / 16u);
                                for (uint32_t gx = 0u; gx < 8u; ++gx) {
                                    const uint32_t px = (uint32_t)(((uint64_t)(gx * 2u + 1u) * swap.width) / 16u);
                                    const uint32_t sv = *reinterpret_cast<const volatile uint32_t *>(sBase + (size_t)py * (size_t)swap.stride + (size_t)px * 4u);
                                    const uint32_t dv = *reinterpret_cast<const volatile uint32_t *>(dBase + (size_t)py * (size_t)mode.stride + (size_t)px * 4u);
                                    if ((sv & rgbMask) != 0u) { ++sNz; if (!sHex) sHex = sv; }
                                    if ((dv & rgbMask) != 0u) { ++dNz; if (!dHex) dHex = dv; }
                                }
                            }
                            snprintf(msg, sizeof(msg), "PF %llu/%llu s=%u/%08x d=%u/%08x bl=%lluus",
                                     (unsigned long long)frames, (unsigned long long)failures,
                                     sNz, sHex, dNz, dHex, (unsigned long long)blitUs);
                        } else {
                            uint64_t hits = 0u, misses = 0u, evicts = 0u, cachedB = 0u;
                            a840_rt_device_bo_cache_stats(device.runtime, &hits, &misses, &evicts, &cachedB);
                            const uint64_t avgBl = winFrames ? (winBlitSum / winFrames) : 0u;
                            const uint64_t avgDt = winAnimFrames ? (winAnimDtSum / winAnimFrames) : 0u;
                            const uint64_t avgWs = winAnimFrames ? (winWaitSum / winAnimFrames) : 0u;
                            const uint64_t fps10 = avgDt ? (UINT64_C(10000000) / avgDt) : 0u;
                            snprintf(msg, sizeof(msg), "PF %llu/%llu a=%llu/%llu fps=%llu.%llu dt=%llu/%llu bl=%llu/%llu ws=%llu/%llu",
                                     (unsigned long long)frames, (unsigned long long)failures,
                                     (unsigned long long)winFast120, (unsigned long long)winAnimFrames,
                                     (unsigned long long)(fps10 / 10u), (unsigned long long)(fps10 % 10u),
                                     (unsigned long long)avgDt, (unsigned long long)winAnimDtMax,
                                     (unsigned long long)avgBl, (unsigned long long)winBlitMax,
                                     (unsigned long long)avgWs, (unsigned long long)winWaitMax);
                            (void)hits; (void)misses; (void)cachedB;
                        }
                    } else {
                        snprintf(msg, sizeof(msg), "PF %llu/%llu fail %ux%u s=%llu/%llu f=%u",
                                 (unsigned long long)frames, (unsigned long long)failures,
                                 swap.width, swap.height,
                                 (unsigned long long)swap.stride, (unsigned long long)mode.stride,
                                 swap.format);
                    }
                    a840diag::reportText(msg);
                    static uint32_t pfReportCount = 0u;
                    if (ok && frames > 50u && ((pfReportCount++ % 5u) == 0u)) {
                        uint64_t ioH = 0u, ioM = 0u, ioB = 0u, fbE = 0u, fbS = 0u, cpN = 0u, cpUs = 0u;
                        uint64_t dcH = 0u, dcM = 0u, sdH = 0u, srH = 0u, gmP = 0u, smP = 0u, mtP = 0u, clP = 0u, clT = 0u;
                        uint64_t fuOk = 0u, fuTgt = 0u, fuAct = 0u, fuOth = 0u;
                        [device fusedRenderStatsOk:&fuOk rejectTarget:&fuTgt rejectAction:&fuAct rejectFlush:&fuOth];
                        [device surfaceIdleCacheStatsHits:&ioH misses:&ioM cachedBytes:&ioB];
                        [device fbBarrierStatsEmitted:&fbE skipped:&fbS];
                        a840_rt_device_gmem_stats(device.runtime, &gmP, &smP, &mtP);
                        a840_rt_device_gmem_clip_stats(device.runtime, &clP, &clT);
                        if ([device.pipelineProvider respondsToSelector:@selector(compileStatsCount:totalUs:diskHits:diskMisses:seedHits:stageRamHits:)]) {
                            [device.pipelineProvider compileStatsCount:&cpN totalUs:&cpUs diskHits:&dcH diskMisses:&dcM seedHits:&sdH stageRamHits:&srH];
                        } else if ([device.pipelineProvider respondsToSelector:@selector(compileStatsCount:totalUs:diskHits:diskMisses:)]) {
                            [device.pipelineProvider compileStatsCount:&cpN totalUs:&cpUs diskHits:&dcH diskMisses:&dcM];
                        } else if ([device.pipelineProvider respondsToSelector:@selector(compileStatsCount:totalUs:)]) {
                            [device.pipelineProvider compileStatsCount:&cpN totalUs:&cpUs];
                        }
                        char msg2[192] = {};
                        snprintf(msg2, sizeof(msg2), "PF2 gm=%llu/%llu/%llu cl=%llu/%llu fb=%llu/%llu cp=%llu/%llums sd=%llu/%llu io=%llu/%llu",
                                 (unsigned long long)gmP, (unsigned long long)smP, (unsigned long long)mtP,
                                 (unsigned long long)clP, (unsigned long long)clT,
                                 (unsigned long long)fbE, (unsigned long long)fbS,
                                 (unsigned long long)cpN, (unsigned long long)(cpUs / 1000u),
                                 (unsigned long long)sdH, (unsigned long long)srH,
                                 (unsigned long long)ioH, (unsigned long long)ioM);
                        (void)fuOk; (void)fuTgt; (void)fuAct; (void)fuOth; (void)ioB; (void)dcH; (void)dcM;
                        a840diag::reportText(msg2);
                    }
                    if (ok && frames > 50u && winAnimFrames == 0u && winFrames >= 5u && ((idleDiagCount++ % 4u) == 0u)) {
                        /* sys037: 1/4-strided full-screen pixel diff (once per ~8s at static idle only,
                         * 0 cost during active frames) to pinpoint exact changing region on 10Hz Home Screen. */
                        uint32_t diffCnt = 0u, bx0 = 0xffffu, by0 = 0xffffu, bx1 = 0u, by1 = 0u;
                        if (swap.address && swap.width >= 16u && swap.height >= 16u &&
                            swap.bytes >= swap.stride * swap.height) {
                            const uint32_t sw = swap.width / 4u, sh = swap.height / 4u;
                            const bool havePrev = (idlePrevSnap != nullptr && idleSnapW == sw && idleSnapH == sh);
                            if (!havePrev) {
                                free(idlePrevSnap);
                                idlePrevSnap = static_cast<uint32_t *>(malloc((size_t)sw * (size_t)sh * sizeof(uint32_t)));
                                idleSnapW = idlePrevSnap ? sw : 0u;
                                idleSnapH = idlePrevSnap ? sh : 0u;
                            }
                            if (idlePrevSnap) {
                                const uint8_t *sBase = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(swap.address));
                                for (uint32_t sy = 0u; sy < sh; ++sy) {
                                    const uint32_t py = sy * 4u;
                                    const uint32_t *row = reinterpret_cast<const uint32_t *>(sBase + (size_t)py * (size_t)swap.stride);
                                    uint32_t *dst = idlePrevSnap + (size_t)sy * (size_t)sw;
                                    for (uint32_t sx = 0u; sx < sw; ++sx) {
                                        const uint32_t px = sx * 4u;
                                        const uint32_t rgb = row[px] & UINT32_C(0x00ffffff);
                                        if (havePrev && dst[sx] != rgb) {
                                            diffCnt++;
                                            if (px < bx0) bx0 = px;
                                            if (py < by0) by0 = py;
                                            if (px > bx1) bx1 = px;
                                            if (py > by1) by1 = py;
                                        }
                                        dst[sx] = rgb;
                                    }
                                }
                            }
                        }
                        const auto &rp = a840diag::lastRenderPass();
                        const uint32_t curSeq = rp.seq.load(std::memory_order_relaxed);
                        const uint32_t dSeq = curSeq - lastIdlePassSeq;
                        lastIdlePassSeq = curSeq;
                        const uint32_t fl = rp.flags.load(std::memory_order_relaxed);
                        char imsg[128] = {};
                        snprintf(imsg, sizeof(imsg), "A840IDLE f=%llu diff=%u box=%u,%u-%u,%u dp=%u %ux%u d=%u gm=%u",
                                 (unsigned long long)winFrames,
                                 diffCnt,
                                 diffCnt ? bx0 : 0u, diffCnt ? by0 : 0u, bx1, by1,
                                 dSeq,
                                 rp.width.load(std::memory_order_relaxed),
                                 rp.height.load(std::memory_order_relaxed),
                                 rp.draws.load(std::memory_order_relaxed),
                                 fl & 1u);
                        a840diag::reportText(imsg);
                        (void)winIdleSamePix; (void)winIdleSameAddr;
                    }
                    lastReportUs = tEndUs;
                    winFrames = 0u; winAnimFrames = 0u; winAnimDtSum = 0u; winAnimDtMax = 0u;
                    winBlitSum = 0u; winBlitMax = 0u; winFast120 = 0u; winWaitSum = 0u; winWaitMax = 0u;
                    winIdleSamePix = 0u; winIdleSameAddr = 0u;
                }
                if (compRc != 0) break;
                (void)bridge;
            }
        }
        free(idlePrevSnap);
        clearSrcCache();
        if (cachedDstView) a840_rt_texture_release(cachedDstView);
        if (link.closeFn && link.conn) link.closeFn(link.conn);
    }
    return nullptr;
}

} /* namespace */

@implementation A840MTLScanoutBridge {
    uint64_t _presentedFrames;
    uint64_t _earlyPromisesSubmitted;
}

- (instancetype)initWithDevice:(A840MTLDevice *)device
{
    if (!(self = [super init]) || !device) return nil;
    _device = device;
    a840_mtl_install_phase3_hwtest_adapters();
    return self;
}

- (uint64_t)presentedFrames { return _presentedFrames; }
- (uint64_t)earlyPromisesSubmitted { return _earlyPromisesSubmitted; }
- (uint32_t)targetRefreshHz { return A840_SYS_DEFAULT_REFRESH_HZ; }

- (BOOL)registerSurfaceMetadataForTexture:(A840MTLTexture *)texture
{
    A840MTLDevice *dev = _device;
    if (!dev || !texture || !dev.wire) return NO;
    A840SysSurfaceInfo info{};
    if (texture.surfaceHandle != A840_SYS_INVALID_HANDLE &&
        a840_sys_query_surface(dev.systemFrontend, texture.surfaceHandle, &info) == A840_SYS_OK) {
        struct NativeAdrenoAbiSurfaceMetaV3 meta = info.surface_meta;
        meta.op = 1u;
        (void)a840_wire_call(dev.wire, NativeAdrenoMethodSurfaceMetaV3,
                             &meta, sizeof(meta), &meta, sizeof(meta));
        return YES;
    }
    return NO;
}

- (BOOL)notifyDisplayHandoffForSurface:(uint64_t)surfaceId
                             queueId:(uint64_t)queueId
                               fence:(uint64_t)fence
                        earlyPromise:(BOOL)earlyPromise
{
    A840MTLDevice *dev = _device;
    if (!dev || surfaceId == 0u) return NO;
    @synchronized (self) {
        _presentedFrames++;
        if (earlyPromise && dev.processRole == A840_SYS_ROLE_RENDER_SERVER) {
            _earlyPromisesSubmitted++;
        }
    }
    if (dev.wire) {
        struct NativeAdrenoAbiWriterPromiseV3 req{};
        struct NativeAdrenoAbiWriterPromiseReplyV3 reply{};
        req.op = (fence != 0u) ? NativeAdrenoPromiseFulfill : NativeAdrenoPromiseMake;
        req.surface_count = 1u;
        req.queue = queueId;
        req.fence = fence;
        req.surface_ids[0] = surfaceId;
        (void)a840_wire_call(dev.wire, NativeAdrenoMethodWriterPromiseV3,
                             &req, sizeof(req), &reply, sizeof(reply));
    }
    return YES;
}

- (void)startGopScanoutLoopWithAcceleratorPort:(unsigned)port
{
    A840MTLDevice *dev = _device;
    if (!dev || !port) return;
    static std::atomic<bool> started{false};
    if (started.exchange(true, std::memory_order_acq_rel)) return;
    auto *args = new A840GopThreadArgs{
        (__bridge_retained void *)self,
        (__bridge_retained void *)dev,
        port
    };
    pthread_t th{};
    pthread_attr_t attr{};
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 1u << 20);
    if (pthread_create(&th, &attr, a840GopScanoutThreadMain, args) != 0) {
        (void)(__bridge_transfer A840MTLScanoutBridge *)args->bridgeRef;
        (void)(__bridge_transfer A840MTLDevice *)args->deviceRef;
        delete args;
        started.store(false, std::memory_order_release);
    }
    pthread_attr_destroy(&attr);
}

- (int)encodePhase3ScanoutOnCommand:(A840MTLCommandBuffer *)command
                             source:(A840MTLTexture *)source
                        destination:(A840MTLTexture *)destination
                               mode:(unsigned)mode
{
    if (!command || !source || !destination || mode > 1u) return -1;
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    if (!blit) return -1;
    const NSUInteger w = source.width < destination.width ? source.width : destination.width;
    const NSUInteger h = source.height < destination.height ? source.height : destination.height;
    [blit copyFromTexture:source
              sourceSlice:0u
              sourceLevel:0u
             sourceOrigin:MTLOriginMake(0u, 0u, 0u)
               sourceSize:MTLSizeMake(w, h, 1u)
                toTexture:destination
         destinationSlice:0u
         destinationLevel:0u
        destinationOrigin:MTLOriginMake(0u, 0u, 0u)];
    [blit endEncoding];
    [command notePhase3ScanoutMode:mode];
    return 0;
}

@end
