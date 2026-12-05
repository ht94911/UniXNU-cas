/* SPDX-License-Identifier: MIT */
/* Real-time iOS 27 diagnostics for pure-native Adreno 840 Metal:
 *  - SHENGTHROW uncaught ObjC exception record (read by XNU BootFaultProbe)
 *  - IOServiceOpen(port, task, 0x4147xxxx) progress markers & text rows */
#ifndef A840_MTL_DIAGNOSTICS_H
#define A840_MTL_DIAGNOSTICS_H

#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <mutex>
#include <string>
#include <time.h>
#include <unordered_set>

namespace a840diag {

inline std::atomic<unsigned> gAccelPort{0u};
inline std::atomic<unsigned> gTextRow{0u};
inline NSUncaughtExceptionHandler *gPrevHandler = nullptr;
inline char *gLastThrowText = nullptr;

inline void markPort(unsigned port, uint32_t value)
{
    if (!port) return;
    static int (*sOpenFn)(unsigned, unsigned, uint32_t, unsigned *) = nullptr;
    static int (*sCloseFn)(unsigned) = nullptr;
    static bool sResolved = false;
    if (!sResolved) {
        sResolved = true;
        if (void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_LOCAL)) {
            sOpenFn = reinterpret_cast<int (*)(unsigned, unsigned, uint32_t, unsigned *)>(
                dlsym(iokit, "IOServiceOpen"));
            sCloseFn = reinterpret_cast<int (*)(unsigned)>(dlsym(iokit, "IOServiceClose"));
        }
    }
    if (!sOpenFn) return;
    unsigned conn = 0u;
    if (sOpenFn(port, mach_task_self(), 0x41470000u | (value & 0xffffu), &conn) == 0 && conn && sCloseFn) {
        sCloseFn(conn);
    }
}

inline bool isMapKitProcess()
{
    static bool sIsMk = false;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *pn = getprogname();
        sIsMk = (pn && (strstr(pn, "MapKit") != nullptr || strstr(pn, "CoreLocation") != nullptr || strstr(pn, "Maps") != nullptr));
    });
    return sIsMk;
}

inline bool isBackboardProcess()
{
    static bool sIsBb = false;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *pn = getprogname();
        sIsBb = (pn && strcmp(pn, "backboardd") == 0);
    });
    return sIsBb;
}

inline bool isIconServicesProcess()
{
    static bool sIsIco = false;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *pn = getprogname();
        sIsIco = (pn && strstr(pn, "iconservices") != nullptr);
    });
    return sIsIco;
}

inline bool isWebKitGpuProcess()
{
    static bool sIsWk = false;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *pn = getprogname();
        sIsWk = (pn && strstr(pn, "WebKit.GPU") != nullptr);
    });
    return sIsWk;
}

struct WebKitFaultSnap {
    std::atomic<uint32_t> opKind{0u};   /* 1=draw, 2=idxDraw, 3=compute, 4=blit */
    std::atomic<uint32_t> isId{0u};
    std::atomic<uint32_t> setsMask{0u};
    std::atomic<uint32_t> vfdCount{0u};
    std::atomic<uint32_t> drawCount{0u};
    std::atomic<uint32_t> idxCount{0u};
    std::atomic<uint32_t> compCount{0u};
    std::atomic<uint32_t> blitCount{0u};
    std::atomic<uint32_t> lastCount{0u};
    std::atomic<uint32_t> lastIdxType{0u};
    std::atomic<uint32_t> faultLogs{0u};
    std::atomic<uint32_t> cbCount{0u};
    std::atomic<uint32_t> rpCount{0u};
    std::atomic<uint32_t> srcOk{0u};
    std::atomic<uint32_t> srcFail{0u};
    std::atomic<uint32_t> rpsOk{0u};
    std::atomic<uint32_t> rpsFail{0u};
    std::atomic<uint32_t> fnFail{0u};
    std::atomic<uint32_t> rpsLogs{0u};
    std::atomic<uint32_t> rpLogs{0u};
    std::atomic<uint32_t> fnFailLogs{0u};
    std::atomic<uint32_t> pxLogs{0u};
    std::atomic<uint32_t> wkSrcLogs{0u};
    std::atomic<uint32_t> csLogs{0u};
    std::atomic<uint32_t> cpsLogs{0u};
    std::atomic<uint64_t> lastPxNs{0u};
    std::atomic<uint64_t> lastRpBigNs{0u};
    std::atomic<uint64_t> lastCsNs{0u};
    std::atomic<uint64_t> lastStatNs{0u};
    std::atomic<uint32_t> lastStatCb{0u};
    char lastPipe[48] = {};
};

inline WebKitFaultSnap &wkSnap()
{
    static WebKitFaultSnap s;
    return s;
}

inline void noteWkBind(const char *label, bool isCompute, bool isId, uint32_t setsMask, uint32_t vfdCount)
{
    if (__builtin_expect(!isWebKitGpuProcess(), 1)) return;
    auto &s = wkSnap();
    s.isId.store(isId ? 1u : 0u, std::memory_order_relaxed);
    s.setsMask.store(setsMask, std::memory_order_relaxed);
    s.vfdCount.store(vfdCount, std::memory_order_relaxed);
    if (isCompute) s.opKind.store(3u, std::memory_order_relaxed);
    if (label && label[0]) {
        const size_t n = strnlen(label, sizeof(s.lastPipe) - 1u);
        memcpy(s.lastPipe, label, n);
        s.lastPipe[n] = '\0';
    }
}

inline void noteWkDraw(bool indexed, uint32_t count, uint32_t idxType)
{
    if (__builtin_expect(!isWebKitGpuProcess(), 1)) return;
    auto &s = wkSnap();
    s.opKind.store(indexed ? 2u : 1u, std::memory_order_relaxed);
    s.lastCount.store(count, std::memory_order_relaxed);
    s.lastIdxType.store(idxType, std::memory_order_relaxed);
    if (indexed) s.idxCount.fetch_add(1u, std::memory_order_relaxed);
    else s.drawCount.fetch_add(1u, std::memory_order_relaxed);
}

inline void reportText(const char *text);

inline uint64_t wkMonoNs()
{
    struct timespec ts{};
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * UINT64_C(1000000000) + static_cast<uint64_t>(ts.tv_nsec);
}

inline void noteWkCompute(uint32_t gx, uint32_t gy, uint32_t gz)
{
    if (__builtin_expect(!isWebKitGpuProcess(), 1)) return;
    auto &s = wkSnap();
    s.opKind.store(3u, std::memory_order_relaxed);
    s.lastCount.store(gx * gy * gz, std::memory_order_relaxed);
    const uint32_t n = s.compCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
    const uint32_t cur = s.csLogs.load(std::memory_order_relaxed);
    if (cur < 24u) {
        bool emit = (cur < 6u);
        if (!emit) {
            const uint64_t nowNs = wkMonoNs();
            uint64_t prev = s.lastCsNs.load(std::memory_order_relaxed);
            if (nowNs >= prev + UINT64_C(200000000) &&
                s.lastCsNs.compare_exchange_strong(prev, nowNs, std::memory_order_relaxed)) {
                emit = true;
            }
        }
        if (emit && s.csLogs.fetch_add(1u, std::memory_order_relaxed) < 24u) {
            char msg[128] = {};
            snprintf(msg, sizeof(msg), "A840WK_CS #%u g=%ux%ux%u %.28s",
                     n, gx, gy, gz, s.lastPipe[0] ? s.lastPipe : "?");
            reportText(msg);
        }
    }
}

inline void noteWkBlit()
{
    if (__builtin_expect(!isWebKitGpuProcess(), 1)) return;
    auto &s = wkSnap();
    s.opKind.store(4u, std::memory_order_relaxed);
    s.blitCount.fetch_add(1u, std::memory_order_relaxed);
}

struct LastRenderPassSnap {
    std::atomic<uint32_t> seq{0u};
    std::atomic<uint32_t> width{0u};
    std::atomic<uint32_t> height{0u};
    std::atomic<uint32_t> draws{0u};
    std::atomic<uint32_t> fmt{0u};
    std::atomic<uint32_t> flags{0u}; /* bit0=gmem, bit1..4=load, bit5..8=store */
};

inline LastRenderPassSnap &lastRenderPass()
{
    static LastRenderPassSnap s;
    return s;
}

inline void noteRenderPassEnd(uint32_t w, uint32_t h, uint32_t draws, uint32_t fmt,
                              bool gmem, uint32_t loadA, uint32_t storeA)
{
    auto &s = lastRenderPass();
    s.width.store(w, std::memory_order_relaxed);
    s.height.store(h, std::memory_order_relaxed);
    s.draws.store(draws, std::memory_order_relaxed);
    s.fmt.store(fmt, std::memory_order_relaxed);
    const uint32_t fl = (gmem ? 1u : 0u) | ((loadA & 0xfu) << 1u) | ((storeA & 0xfu) << 5u);
    s.flags.store(fl, std::memory_order_relaxed);
    s.seq.fetch_add(1u, std::memory_order_relaxed);
}

inline void setAcceleratorPort(unsigned port)
{
    if (port) gAccelPort.store(port, std::memory_order_release);
}

inline void mark(uint32_t value)
{
    markPort(gAccelPort.load(std::memory_order_acquire), value);
}

inline void reportTableRow(unsigned port, unsigned row, const char *line)
{
    if (!port || !line || row >= 48u) return;
    markPort(port, 0xC000u | (row & 0x3fu));
    const size_t len = strnlen(line, 88u);
    for (size_t i = 0u; i < len; i += 2u) {
        const unsigned a = static_cast<unsigned char>(line[i]) & 0x7fu;
        const unsigned b = (i + 1u < len) ? (static_cast<unsigned char>(line[i + 1u]) & 0x7fu) : 0u;
        markPort(port, 0x8000u | (a << 7u) | b);
    }
}

inline void reportText(const char *text)
{
    if (!text || !text[0]) return;
    const unsigned port = gAccelPort.load(std::memory_order_acquire);
    if (!port) return;
    static std::mutex sDedupLock;
    static std::unordered_set<std::string> sSeen;
    {
        std::lock_guard<std::mutex> hold(sDedupLock);
        if (sSeen.size() < 64u && !sSeen.insert(std::string(text, strnlen(text, 88u))).second) {
            return;
        }
    }
    const unsigned row = gTextRow.fetch_add(1u, std::memory_order_relaxed) % 32u;
    reportTableRow(port, row, text);
}

inline void reportWkFault(const char *where, int status, uint32_t usedDw)
{
    if (__builtin_expect(!isWebKitGpuProcess(), 1)) return;
    auto &s = wkSnap();
    const uint32_t n = s.faultLogs.fetch_add(1u, std::memory_order_relaxed);
    if (n >= 8u) return;
    const auto &rp = lastRenderPass();
    char msg[128] = {};
    snprintf(msg, sizeof(msg),
             "A840WK_FAULT %s st=%d dw=%u op=%u id=%u sm=%x vf=%u d=%u/%u c=%u rt=%ux%u:%u %.22s",
             where ? where : "?", status, usedDw,
             s.opKind.load(std::memory_order_relaxed),
             s.isId.load(std::memory_order_relaxed),
             s.setsMask.load(std::memory_order_relaxed),
             s.vfdCount.load(std::memory_order_relaxed),
             s.drawCount.load(std::memory_order_relaxed),
             s.idxCount.load(std::memory_order_relaxed),
             s.compCount.load(std::memory_order_relaxed),
             rp.width.load(std::memory_order_relaxed),
             rp.height.load(std::memory_order_relaxed),
             rp.fmt.load(std::memory_order_relaxed),
             s.lastPipe[0] ? s.lastPipe : "?");
    reportText(msg);
}

inline void noteWkSrc(bool ok)
{
    if (__builtin_expect(!isWebKitGpuProcess(), 1)) return;
    auto &s = wkSnap();
    if (ok) s.srcOk.fetch_add(1u, std::memory_order_relaxed);
    else s.srcFail.fetch_add(1u, std::memory_order_relaxed);
}

inline void noteWkSrcDetail(bool ok, size_t len, unsigned fnCount, const char *fn0, const char *fn1)
{
    if (__builtin_expect(!isWebKitGpuProcess(), 1)) return;
    auto &s = wkSnap();
    if (!ok || s.wkSrcLogs.fetch_add(1u, std::memory_order_relaxed) < 48u) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840WK_SRC %s len=%zu n=%u %.20s/%.20s",
                 ok ? "ok" : "FAIL", len, fnCount, fn0 ? fn0 : "-", fn1 ? fn1 : "-");
        reportText(msg);
    }
}

inline void noteWkCps(bool ok, const char *fn)
{
    if (__builtin_expect(!isWebKitGpuProcess(), 1)) return;
    auto &s = wkSnap();
    if (!ok || s.cpsLogs.fetch_add(1u, std::memory_order_relaxed) < 24u) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840WK_CPS %s %.36s", ok ? "ok" : "FAIL", fn ? fn : "?");
        reportText(msg);
    }
}

inline void noteWkFnFail(const char *name, bool hasCv, const char *why)
{
    if (__builtin_expect(!isWebKitGpuProcess(), 1)) return;
    auto &s = wkSnap();
    s.fnFail.fetch_add(1u, std::memory_order_relaxed);
    if (s.fnFailLogs.fetch_add(1u, std::memory_order_relaxed) < 16u) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840WK_FN fail %.28s cv=%d %.24s",
                 name ? name : "?", hasCv ? 1 : 0, why ? why : "?");
        reportText(msg);
    }
}

inline bool isSafari2dUiShaderName(const char *s)
{
    if (!s || !s[0]) return false;
    return strncmp(s, "Vfx", 3) == 0 || strncmp(s, "std_vert", 8) == 0 ||
           strncmp(s, "fixed_vert", 10) == 0 || strncmp(s, "buffer_image", 12) == 0 ||
           strncmp(s, "image_rect", 10) == 0 || strncmp(s, "stroke_line", 11) == 0 ||
           strncmp(s, "fill_", 5) == 0 || strncmp(s, "Timg", 4) == 0;
}

inline bool isWebGlShaderName(const char *s)
{
    if (!s || !s[0] || s[0] == '-' || s[0] == '?') return false;
    return !isSafari2dUiShaderName(s);
}

inline void noteWkTexViewFail(uint32_t fmt, uint32_t typ, uint32_t sl0, uint32_t sln, uint32_t maxSl, const char *why)
{
    if (__builtin_expect(!isWebKitGpuProcess(), 1)) return;
    static std::atomic<uint32_t> sTvLogs{0u};
    if (sTvLogs.fetch_add(1u, std::memory_order_relaxed) < 16u) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840WK_TVFAIL %s f=%u t=%u sl=%u+%u/%u",
                 why ? why : "?", fmt, typ, sl0, sln, maxSl);
        reportText(msg);
    }
}

inline void noteWkRps(bool ok, const char *vs, const char *fs,
                      uint32_t cc, uint32_t sc, uint32_t c0f, uint32_t df)
{
    if (__builtin_expect(!isWebKitGpuProcess(), 1)) return;
    auto &s = wkSnap();
    if (ok) s.rpsOk.fetch_add(1u, std::memory_order_relaxed);
    else s.rpsFail.fetch_add(1u, std::memory_order_relaxed);
    const bool uiVs = isSafari2dUiShaderName(vs);
    const bool isGl = (!uiVs && (isWebGlShaderName(vs) || isWebGlShaderName(fs))) ||
                      sc > 1u || df != 0u || cc > 1u || (c0f != 80u && c0f != 0u);
    if (!ok || (isGl && s.rpsLogs.fetch_add(1u, std::memory_order_relaxed) < 48u)) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840WK_RPS %s %.18s/%.18s c=%u s=%u f=%u d=%u",
                 ok ? "ok" : "FAIL", vs ? vs : "?", fs ? fs : "-", cc, sc, c0f, df);
        reportText(msg);
    }
}

inline void noteWkRpEnd(uint32_t w, uint32_t h, uint32_t c0f, uint32_t sc, uint32_t tile,
                        uint32_t df, bool hasRes, bool isIos, bool gmem,
                        uint32_t loadA, uint32_t storeA, uint32_t draws, const char *pipeName)
{
    if (__builtin_expect(!isWebKitGpuProcess(), 1)) return;
    auto &s = wkSnap();
    s.rpCount.fetch_add(1u, std::memory_order_relaxed);
    const bool isGl = isWebGlShaderName(pipeName) || sc > 1u || hasRes || df != 0u || (c0f != 80u && c0f != 0u);
    if (!isGl) return;
    if (s.rpLogs.load(std::memory_order_relaxed) >= 32u) return;
    if (!isGl || (w < 256u && h < 256u)) {
        const uint64_t nowNs = wkMonoNs();
        uint64_t prev = s.lastRpBigNs.load(std::memory_order_relaxed);
        if (nowNs < prev + UINT64_C(500000000) ||
            !s.lastRpBigNs.compare_exchange_strong(prev, nowNs, std::memory_order_relaxed)) {
            return;
        }
    }
    if (s.rpLogs.fetch_add(1u, std::memory_order_relaxed) < 32u) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840WK_RP %ux%u f=%u s=%u t=%u d=%u r=%d io=%d gm=%d ls=%u/%u dr=%u %.12s",
                 w, h, c0f, sc, tile, df, hasRes ? 1 : 0, isIos ? 1 : 0, gmem ? 1 : 0,
                 loadA, storeA, draws, pipeName ? pipeName : "-");
        reportText(msg);
    }
}

inline void noteWkGlPixel(uint32_t w, uint32_t h, uint32_t f, bool hasRes, bool gmem,
                          uint32_t dr, uint32_t p0, uint32_t p1, uint32_t p2, const char *pipe)
{
    if (__builtin_expect(!isWebKitGpuProcess(), 1)) return;
    if (w < 256u || h < 256u) return;
    auto &s = wkSnap();
    if (s.pxLogs.load(std::memory_order_relaxed) >= 32u) return;
    const uint64_t nowNs = wkMonoNs();
    uint64_t prev = s.lastPxNs.load(std::memory_order_relaxed);
    if (nowNs < prev + UINT64_C(500000000) ||
        !s.lastPxNs.compare_exchange_strong(prev, nowNs, std::memory_order_relaxed)) {
        return;
    }
    if (s.pxLogs.fetch_add(1u, std::memory_order_relaxed) < 32u) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840WK_PX %ux%u f=%u r=%d gm=%d dr=%u px=%08x/%08x/%08x %.10s",
                 w, h, f, hasRes ? 1 : 0, gmem ? 1 : 0, dr, p0, p1, p2, pipe ? pipe : "-");
        reportText(msg);
    }
}

inline void noteWkCbDone(uint32_t usedDw)
{
    if (__builtin_expect(!isWebKitGpuProcess(), 1)) return;
    (void)usedDw;
    auto &s = wkSnap();
    const uint32_t cbs = s.cbCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
    struct timespec ts{};
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t nowNs = static_cast<uint64_t>(ts.tv_sec) * UINT64_C(1000000000) +
                           static_cast<uint64_t>(ts.tv_nsec);
    uint64_t prev = s.lastStatNs.load(std::memory_order_relaxed);
    if (nowNs >= prev + UINT64_C(2000000000) &&
        s.lastStatNs.compare_exchange_strong(prev, nowNs, std::memory_order_relaxed)) {
        if (s.lastStatCb.exchange(cbs, std::memory_order_relaxed) != cbs) {
            char msg[128] = {};
            snprintf(msg, sizeof(msg),
                     "A840WK_STAT cb=%u rp=%u dr=%u ix=%u cs=%u bl=%u src=%u/%u rps=%u/%u fnf=%u %.14s",
                     cbs,
                     s.rpCount.load(std::memory_order_relaxed),
                     s.drawCount.load(std::memory_order_relaxed),
                     s.idxCount.load(std::memory_order_relaxed),
                     s.compCount.load(std::memory_order_relaxed),
                     s.blitCount.load(std::memory_order_relaxed),
                     s.srcOk.load(std::memory_order_relaxed),
                     s.srcFail.load(std::memory_order_relaxed),
                     s.rpsOk.load(std::memory_order_relaxed),
                     s.rpsFail.load(std::memory_order_relaxed),
                     s.fnFail.load(std::memory_order_relaxed),
                     s.lastPipe[0] ? s.lastPipe : "-");
            const unsigned port = gAccelPort.load(std::memory_order_acquire);
            if (port) {
                const unsigned row = gTextRow.fetch_add(1u, std::memory_order_relaxed) % 32u;
                reportTableRow(port, row, msg);
            }
        }
    }
}

inline void recordMissingSelector(const char *clsName, const char *selName)
{
    char buf[128] = {};
    snprintf(buf, sizeof(buf), "A840MISS %.32s %.80s", clsName ? clsName : "?", selName ? selName : "?");
    reportText(buf);
    char throwBuf[160] = {};
    snprintf(throwBuf, sizeof(throwBuf), "SHENGTHROW MissingSelector | %.110s |", buf);
    char *copy = strdup(throwBuf);
    if (copy) gLastThrowText = copy;
}

inline void uncaughtExceptionHandler(NSException *exception)
{
    @autoreleasepool {
        NSMutableString *text = [NSMutableString stringWithFormat:@"SHENGTHROW %@ | ", exception.name ?: @"?"];
        NSString *reason = exception.reason ?: @"";
        [text appendString:(reason.length > 96u ? [reason substringToIndex:96u] : reason)];
        [text appendString:@" |"];
        NSArray<NSNumber *> *frames = exception.callStackReturnAddresses;
        for (NSUInteger i = 0u; i < frames.count && i < 20u; ++i) {
            [text appendFormat:@" %llx", static_cast<unsigned long long>(frames[i].unsignedLongLongValue)];
        }
        for (NSUInteger i = 0u; i < text.length; ++i) {
            const unichar ch = [text characterAtIndex:i];
            if (ch < 32u || ch > 126u) {
                [text replaceCharactersInRange:NSMakeRange(i, 1u) withString:@"?"];
            }
        }
        if (const char *utf8 = text.UTF8String) {
            gLastThrowText = strdup(utf8);
            reportText(utf8);
        }
    }
    if (gPrevHandler) gPrevHandler(exception);
}

inline void installExceptionHandler()
{
    static bool installed = false;
    if (installed) return;
    installed = true;
    gPrevHandler = NSGetUncaughtExceptionHandler();
    NSSetUncaughtExceptionHandler(uncaughtExceptionHandler);
}

inline NSMethodSignature *fallbackMethodSignature(id selfObj, SEL selector)
{
    if (!selfObj || !selector) return nil;
    const char *clsName = class_getName(object_getClass(selfObj));
    const char *selName = sel_getName(selector);
    recordMissingSelector(clsName ?: "A840MTL", selName ?: "?");
    static const char *const kSpiProtos[] = {
        "MTLFunctionSPI", "MTLLibrarySPI", "MTLDeviceSPI", "MTLCommandQueueSPI",
        "MTLCommandBufferSPI", "MTLTextureSPI", "MTLBufferSPI", "MTLResourceSPI",
        "MTLRenderCommandEncoderSPI", "MTLComputeCommandEncoderSPI", "MTLBlitCommandEncoderSPI",
        "MTLComputePipelineStateSPI", "MTLRenderPipelineStateSPI", "MTLHeapSPI",
        "MTLSharedEventSPI", "MTLSamplerStateSPI", "MTLBinaryArchiveSPI",
        "MTLFunction", "MTLLibrary", "MTLDevice", "MTLCommandQueue", "MTLCommandBuffer",
        "MTLTexture", "MTLBuffer", "MTLRenderCommandEncoder", "MTLComputeCommandEncoder",
        "MTLBlitCommandEncoder", "MTLComputePipelineState", "MTLRenderPipelineState", "MTLHeap"
    };
    for (const char *pname : kSpiProtos) {
        Protocol *proto = objc_getProtocol(pname);
        if (!proto) continue;
        struct objc_method_description d = protocol_getMethodDescription(proto, selector, YES, YES);
        if (!d.types) d = protocol_getMethodDescription(proto, selector, NO, YES);
        if (d.types && d.types[0]) {
            NSMethodSignature *sig = [NSMethodSignature signatureWithObjCTypes:d.types];
            if (sig) return sig;
        }
    }
    char enc[32] = "@@:";
    size_t pos = 3u;
    if (selName) {
        for (const char *p = selName; *p && pos + 1u < sizeof(enc); ++p) {
            if (*p == ':') enc[pos++] = '@';
        }
    }
    enc[pos] = '\0';
    return [NSMethodSignature signatureWithObjCTypes:enc];
}

inline void fallbackForwardInvocation(NSInvocation *invocation)
{
    if (!invocation) return;
    const NSUInteger len = invocation.methodSignature.methodReturnLength;
    if (len > 0u && len <= 256u) {
        alignas(16) unsigned char zero[256] = {};
        [invocation setReturnValue:zero];
    }
}

} /* namespace a840diag */

#define A840_SAFE_UNRECOGNIZED_FALLBACK \
- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector \
{ \
    NSMethodSignature *sig = [super methodSignatureForSelector:selector]; \
    return sig ? sig : a840diag::fallbackMethodSignature(self, selector); \
} \
- (void)forwardInvocation:(NSInvocation *)invocation \
{ \
    a840diag::fallbackForwardInvocation(invocation); \
}

#endif /* A840_MTL_DIAGNOSTICS_H */
