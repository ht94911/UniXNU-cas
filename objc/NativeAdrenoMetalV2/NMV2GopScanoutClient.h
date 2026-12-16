// SPDX-License-Identifier: MIT
// T11.4: Pure Native Metal V2 GPU scanout presenter client for UniXNU NativeGOPPresenter
// (boot-arg sheng-fb-gpu=1, default on SM8850 A840).
//
// Reference provenance:
// - Wire protocol & 0x4148 handoff-only tunnel / 0x5343 scanout mapping: UniXNU/AdrenoMetal
//   (`GpuScanoutClient.h`, `GpuScanoutPresenter.h`, `NativeMetalBridgePhase.h`) &
//   `NativeAdrenoPublish.cpp`.
// - A840 adaptation: forces 64B-aligned linear `copyFromTexture:toBuffer:` so `emitter.cpp`
//   routes through hardware A2D `CP_BLIT (BLIT_OP_SCALE)` (~40-50 GB/s) instead of A840's
//   `CP_MEMCPY` buffer-copy fallback (~1 GB/s), and caches up to 4 `(buffer, linearTexture)`
//   pairs keyed by the kernel's 6-slot persistent `NGPSwap.reserved` mapping ID.
#pragma once

#if defined(__APPLE__) && !TARGET_OS_OSX && !defined(NM_V2_HOST_TEST)

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace nmv2_gop {

static constexpr uint32_t kHandoffOpenType = 0x4148u;
static constexpr uint32_t kTunnelMagic = 0x4e544e4cu; // 'NTNL'
static constexpr uint32_t kProbeMethod = 0xFFFFFFFFu;
static constexpr uint32_t kMaxProbeSelector = 256u;
static constexpr uint32_t kHandoffBase = 0x7000u;
static constexpr uint32_t kScanoutMemType = 0x5343u;

static constexpr uint32_t kNgpVersion = 1u;
static constexpr uint32_t kNgpBgrx8888 = 1u;
static constexpr uint32_t kNgpMethodMode = 0u;
static constexpr uint32_t kNgpMethodWaitSwap = 2u;
static constexpr uint32_t kNgpMethodCompleteSwap = 3u;

static constexpr uint32_t kIOReturnTimeoutU32 = 0xe00002d6u;
static constexpr uint32_t kIOReturnErrorU32 = 0xe00002bcu;
static constexpr uint32_t kIOReturnUnsupportedU32 = 0xe00002c7u;

struct NgpMode {
    uint32_t version;
    uint32_t format;
    uint64_t width;
    uint64_t height;
    uint64_t stride;
    uint64_t bytes;
};
struct NgpWait {
    uint64_t timeout_ms;
};
struct NgpSwap {
    uint64_t sequence;
    uint64_t address;
    uint64_t bytes;
    uint64_t stride;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t reserved; // Kernel 6-slot persistent mapping ID (0 = uncached)
};
struct NgpComplete {
    uint64_t sequence;
    uint32_t status;
    uint32_t reserved;
};

static_assert(sizeof(NgpMode) == 40, "NgpMode ABI size mismatch");
static_assert(sizeof(NgpWait) == 8, "NgpWait ABI size mismatch");
static_assert(sizeof(NgpSwap) == 48, "NgpSwap ABI size mismatch");
static_assert(sizeof(NgpComplete) == 16, "NgpComplete ABI size mismatch");

struct TunnelLink {
    io_connect_t conn = IO_OBJECT_NULL;
    uint32_t selector = 0u;
    bool hasSelector = false;

    bool probe() {
        uint32_t hdr[2] = { kTunnelMagic, kProbeMethod };
        for (uint32_t s = 0u; s < kMaxProbeSelector; ++s) {
            size_t outSz = 0u;
            const kern_return_t kr = IOConnectCallStructMethod(
                conn, s, hdr, sizeof(hdr), nullptr, &outSz);
            if (kr == KERN_SUCCESS) {
                selector = s;
                hasSelector = true;
                return true;
            }
        }
        return false;
    }

    kern_return_t call(uint32_t ngpMethod, const void *inBuf, size_t inSize,
                       void *outBuf, size_t outSize) const {
        if (!hasSelector || inSize > 112u) return kIOReturnBadArgument;
        uint8_t req[128];
        const uint32_t abiMethod = kHandoffBase + ngpMethod;
        memcpy(req, &kTunnelMagic, 4u);
        memcpy(req + 4u, &abiMethod, 4u);
        if (inBuf && inSize > 0u) {
            memcpy(req + 8u, inBuf, inSize);
        }
        size_t outCnt = outSize;
        return IOConnectCallStructMethod(
            conn, selector, req, 8u + inSize,
            outSize ? outBuf : nullptr, outSize ? &outCnt : nullptr);
    }
};

struct SourceSlot {
    uint32_t mapping = 0u;
    uint64_t addr = 0ULL;
    uint64_t bytes = 0ULL;
    uint64_t stride = 0ULL;
    uint64_t used = 0ULL;
    id<MTLBuffer> buf = nil;
    id<MTLTexture> tex = nil;
};

struct ThreadArgs {
    CFTypeRef retainedDevice;
    io_service_t port;
};

static inline uint64_t ticksToUs(uint64_t ticks) {
    static mach_timebase_info_data_t sTb = {0u, 0u};
    if (sTb.denom == 0u) {
        mach_timebase_info(&sTb);
    }
    if (sTb.denom == 0u) return 0ULL;
    return (ticks * (uint64_t)sTb.numer) / ((uint64_t)sTb.denom * 1000ULL);
}

static inline id<MTLTexture> makeLinearBgxTexture(id<MTLBuffer> buf,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint64_t stride) {
    if (!buf || width == 0u || height == 0u || (stride & 63ULL) != 0ULL) return nil;
    MTLTextureDescriptor *desc =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:(NSUInteger)width
                                                          height:(NSUInteger)height
                                                       mipmapped:NO];
    if (!desc) return nil;
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    return [buf newTextureWithDescriptor:desc offset:0u bytesPerRow:(NSUInteger)stride];
}

static void *scanoutThreadMain(void *rawArg) {
    ThreadArgs *args = static_cast<ThreadArgs *>(rawArg);
    if (!args) return nullptr;
    id<MTLDevice> device = (__bridge_transfer id<MTLDevice>)args->retainedDevice;
    const io_service_t port = args->port;
    delete args;

    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    auto logMsg = [](const char *msg) {
        nm_v2_ios27_stream_err_if_enabled(msg);
    };

    TunnelLink link{};
    mach_vm_address_t scanoutAddr = 0ULL;
    mach_vm_size_t scanoutLen = 0ULL;
    bool scanoutMapped = false;

    @autoreleasepool {
        char msg[80];
        const kern_return_t openKr =
            IOServiceOpen(port, mach_task_self(), kHandoffOpenType, &link.conn);
        if (openKr != KERN_SUCCESS || link.conn == IO_OBJECT_NULL) {
            snprintf(msg, sizeof(msg), "GOPSCAN open fail kr=0x%x", (unsigned)openKr);
            logMsg(msg);
            if (port) IOObjectRelease(port);
            return nullptr;
        }
        if (!link.probe()) {
            logMsg("GOPSCAN probe fail");
            IOServiceClose(link.conn);
            if (port) IOObjectRelease(port);
            return nullptr;
        }

        NgpMode mode{};
        const kern_return_t modeKr =
            link.call(kNgpMethodMode, nullptr, 0u, &mode, sizeof(mode));
        if (modeKr != KERN_SUCCESS || mode.version != kNgpVersion ||
            mode.format != kNgpBgrx8888 || mode.width == 0ULL || mode.height == 0ULL ||
            mode.stride < mode.width * 4ULL || mode.bytes < mode.stride * mode.height) {
            snprintf(msg, sizeof(msg), "GOPSCAN off/mode kr=0x%x v=%u f=%u",
                     (unsigned)modeKr, mode.version, mode.format);
            logMsg(msg);
            IOServiceClose(link.conn);
            if (port) IOObjectRelease(port);
            return nullptr;
        }

        const kern_return_t mapKr = IOConnectMapMemory64(
            link.conn, kScanoutMemType, mach_task_self(),
            &scanoutAddr, &scanoutLen,
            (IOOptionBits)(kIOMapAnywhere | kIOMapInhibitCache));
        if (mapKr != KERN_SUCCESS || scanoutAddr == 0ULL || scanoutLen < mode.bytes) {
            snprintf(msg, sizeof(msg), "GOPSCAN map fail kr=0x%x len=%llu",
                     (unsigned)mapKr, (unsigned long long)scanoutLen);
            logMsg(msg);
            IOServiceClose(link.conn);
            if (port) IOObjectRelease(port);
            return nullptr;
        }
        scanoutMapped = true;

        const uint64_t pageSz = (uint64_t)getpagesize();
        // IOConnectMapMemory64 returns exact mode.bytes (e.g. 1200*4*2608 = 12,518,400 = 3056.25 pages)
        // backed by full VM pages in XNU's IOMemoryMap. Never round DOWN below mode.bytes!
        const uint64_t targetBytes = (uint64_t)scanoutLen;
        id<MTLBuffer> targetBuf =
            [device newBufferWithBytesNoCopy:(void *)(uintptr_t)scanoutAddr
                                      length:(NSUInteger)targetBytes
                                     options:MTLResourceStorageModeShared
                                 deallocator:nil];
        id<MTLCommandQueue> queue = targetBuf ? [device newCommandQueue] : nil;
        if (queue) {
            if ([(id)queue respondsToSelector:@selector(setGPUPriority:)]) {
                [(id)queue setGPUPriority:0];
            }
            if ([(id)queue respondsToSelector:@selector(setBackgroundGPUPriority:)]) {
                [(id)queue setBackgroundGPUPriority:0];
            }
        }
        if (!targetBuf || !queue) {
            snprintf(msg, sizeof(msg), "GOPSCAN mtl init fail tb=%d q=%d",
                     targetBuf != nil ? 1 : 0, queue != nil ? 1 : 0);
            logMsg(msg);
            IOConnectUnmapMemory64(link.conn, kScanoutMemType, mach_task_self(), scanoutAddr);
            IOServiceClose(link.conn);
            if (port) IOObjectRelease(port);
            return nullptr;
        }

        snprintf(msg, sizeof(msg), "GOPSCAN ready %llux%llu s=%llu a2d=%d",
                 (unsigned long long)mode.width, (unsigned long long)mode.height,
                 (unsigned long long)mode.stride,
                 (((scanoutAddr | mode.stride) & 63ULL) == 0ULL) ? 1 : 0);
        logMsg(msg);

        static constexpr unsigned kCacheSlots = 4u;
        SourceSlot cache[kCacheSlots];
        uint64_t useSeq = 0ULL;
        uint64_t frames = 0ULL;
        uint64_t failures = 0ULL;
        uint64_t cacheHits = 0ULL;
        uint64_t totalUs = 0ULL;

        for (;;) {
            @autoreleasepool {
                NgpWait waitReq{500ULL};
                NgpSwap swap{};
                const kern_return_t wkr =
                    link.call(kNgpMethodWaitSwap, &waitReq, sizeof(waitReq), &swap, sizeof(swap));
                if (wkr != KERN_SUCCESS) {
                    if ((uint32_t)wkr == kIOReturnTimeoutU32) {
                        continue;
                    }
                    snprintf(msg, sizeof(msg), "GOPSCAN wait exit kr=0x%x n=%llu",
                             (unsigned)wkr, (unsigned long long)frames);
                    logMsg(msg);
                    break;
                }

                uint32_t completeStatus = kIOReturnErrorU32;
                const uint64_t t0 = mach_absolute_time();

                const uint64_t rowBytes = (uint64_t)swap.width * 4ULL;
                const bool geomOk =
                    (swap.format == kNgpBgrx8888) &&
                    (swap.address != 0ULL) &&
                    ((swap.address & (pageSz - 1ULL)) == 0ULL) &&
                    (swap.width == mode.width) &&
                    (swap.height == mode.height) &&
                    (swap.stride >= rowBytes) &&
                    (swap.bytes >= swap.stride * (uint64_t)(swap.height - 1u) + rowBytes);

                if (swap.format != kNgpBgrx8888) {
                    completeStatus = kIOReturnUnsupportedU32;
                } else if (geomOk) {
                    const uint64_t srcAlignedBytes =
                        (swap.bytes + pageSz - 1ULL) & ~(pageSz - 1ULL);
                    id<MTLBuffer> srcBuf = nil;
                    id<MTLTexture> srcTex = nil;

                    if (swap.reserved != 0u) {
                        unsigned victim = 0u;
                        for (unsigned i = 0u; i < kCacheSlots; ++i) {
                            if (cache[i].buf &&
                                cache[i].mapping == swap.reserved &&
                                cache[i].addr == swap.address &&
                                cache[i].bytes == srcAlignedBytes &&
                                cache[i].stride == swap.stride) {
                                cache[i].used = ++useSeq;
                                srcBuf = cache[i].buf;
                                srcTex = cache[i].tex;
                                ++cacheHits;
                                break;
                            }
                            if (!cache[i].buf || cache[i].used < cache[victim].used) {
                                victim = i;
                            }
                        }
                        if (!srcBuf) {
                            srcBuf = [device newBufferWithBytesNoCopy:(void *)(uintptr_t)swap.address
                                                               length:(NSUInteger)srcAlignedBytes
                                                              options:MTLResourceStorageModeShared
                                                          deallocator:nil];
                            if (srcBuf) {
                                srcTex = makeLinearBgxTexture(srcBuf, swap.width, swap.height, swap.stride);
                                cache[victim].mapping = swap.reserved;
                                cache[victim].addr = swap.address;
                                cache[victim].bytes = srcAlignedBytes;
                                cache[victim].stride = swap.stride;
                                cache[victim].used = ++useSeq;
                                cache[victim].buf = srcBuf;
                                cache[victim].tex = srcTex;
                            }
                        }
                    } else {
                        srcBuf = [device newBufferWithBytesNoCopy:(void *)(uintptr_t)swap.address
                                                           length:(NSUInteger)srcAlignedBytes
                                                          options:MTLResourceStorageModeShared
                                                      deallocator:nil];
                        if (srcBuf) {
                            srcTex = makeLinearBgxTexture(srcBuf, swap.width, swap.height, swap.stride);
                        }
                    }

                    if (srcBuf) {
                        id<MTLCommandBuffer> cb = [queue commandBuffer];
                        id<MTLBlitCommandEncoder> blit = cb ? [cb blitCommandEncoder] : nil;
                        if (blit) {
                            const bool useA2d =
                                (srcTex != nil) &&
                                (((swap.address | scanoutAddr | swap.stride | mode.stride) & 63ULL) == 0ULL);
                            if (useA2d) {
                                // Hardware A840 A2D CP_BLIT (BLIT_OP_SCALE, ~40-50 GB/s).
                                [blit copyFromTexture:srcTex
                                          sourceSlice:0u
                                          sourceLevel:0u
                                         sourceOrigin:MTLOriginMake(0u, 0u, 0u)
                                           sourceSize:MTLSizeMake((NSUInteger)swap.width, (NSUInteger)swap.height, 1u)
                                             toBuffer:targetBuf
                                    destinationOffset:0u
                               destinationBytesPerRow:(NSUInteger)mode.stride
                             destinationBytesPerImage:(NSUInteger)(mode.stride * (uint64_t)swap.height)];
                            } else if (swap.stride == mode.stride) {
                                [blit copyFromBuffer:srcBuf
                                        sourceOffset:0u
                                            toBuffer:targetBuf
                                   destinationOffset:0u
                                                size:(NSUInteger)(swap.stride * (uint64_t)(swap.height - 1u) + rowBytes)];
                            } else {
                                for (uint32_t y = 0u; y < swap.height; ++y) {
                                    [blit copyFromBuffer:srcBuf
                                            sourceOffset:(NSUInteger)((uint64_t)y * swap.stride)
                                                toBuffer:targetBuf
                                       destinationOffset:(NSUInteger)((uint64_t)y * mode.stride)
                                                    size:(NSUInteger)rowBytes];
                                }
                            }
                            [blit endEncoding];
                            [cb commit];
                            [cb waitUntilCompleted];
                            if (cb.status == MTLCommandBufferStatusCompleted) {
                                completeStatus = 0u;
                            }
                        }
                    }
                }

                const uint64_t dtUs = ticksToUs(mach_absolute_time() - t0);
                NgpComplete done{swap.sequence, completeStatus, 0u};
                const kern_return_t ckr =
                    link.call(kNgpMethodCompleteSwap, &done, sizeof(done), nullptr, 0u);
                if (completeStatus == 0u) {
                    ++frames;
                    totalUs += dtUs;
                } else {
                    ++failures;
                }

                const bool shouldLog =
                    (frames == 1ULL || frames == 10ULL || frames == 50ULL ||
                     frames == 250ULL || frames == 1000ULL || frames == 2000ULL || frames == 4000ULL) ||
                    (failures == 1ULL && completeStatus != 0u);
                if (shouldLog) {
                    const uint64_t avgUs = frames ? (totalUs / frames) : 0ULL;
                    snprintf(msg, sizeof(msg), "GOPSCAN n=%llu f=%llu dt=%llu avg=%llu h=%llu",
                             (unsigned long long)frames, (unsigned long long)failures,
                             (unsigned long long)dtUs, (unsigned long long)avgUs,
                             (unsigned long long)cacheHits);
                    logMsg(msg);
                }

                if (ckr != KERN_SUCCESS) {
                    snprintf(msg, sizeof(msg), "GOPSCAN comp exit kr=0x%x n=%llu",
                             (unsigned)ckr, (unsigned long long)frames);
                    logMsg(msg);
                    break;
                }
            }
        }
    }

    if (scanoutMapped && link.conn != IO_OBJECT_NULL) {
        (void)IOConnectUnmapMemory64(link.conn, kScanoutMemType, mach_task_self(), scanoutAddr);
    }
    if (link.conn != IO_OBJECT_NULL) {
        IOServiceClose(link.conn);
    }
    if (port) {
        IOObjectRelease(port);
    }
    return nullptr;
}

static inline void startClientOnce(id<MTLDevice> device, io_service_t port) {
    if (!device || !port) return;
    const char *disableEnv = getenv("NATIVE_METAL_DISABLE_GOP_SCANOUT");
    if (disableEnv && disableEnv[0] == '1') return;
    static dispatch_once_t sOnce;
    dispatch_once(&sOnce, ^{
        IOObjectRetain(port);
        ThreadArgs *args = new ThreadArgs{ CFBridgingRetain(device), port };
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_t tid = nullptr;
        if (pthread_create(&tid, &attr, scanoutThreadMain, args) != 0) {
            CFRelease(args->retainedDevice);
            IOObjectRelease(port);
            delete args;
        }
        pthread_attr_destroy(&attr);
    });
}

} // namespace nmv2_gop

#endif // defined(__APPLE__) && !TARGET_OS_OSX && !defined(NM_V2_HOST_TEST)
