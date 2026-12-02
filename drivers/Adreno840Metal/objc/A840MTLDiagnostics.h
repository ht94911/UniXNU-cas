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
        sIsMk = (pn && strstr(pn, "MapKit") != nullptr);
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

struct IcoXrayStats {
    std::atomic<uint32_t> tex{0u};
    std::atomic<uint32_t> astc{0u};
    std::atomic<uint32_t> ios{0u};
    std::atomic<uint32_t> rsh{0u};
    std::atomic<uint32_t> nc{0u};
    std::atomic<uint32_t> ncSlack{0u};
    std::atomic<uint32_t> rep{0u};
    std::atomic<uint32_t> cbt{0u};
    std::atomic<uint32_t> c2t{0u};
};

inline IcoXrayStats &icoXray()
{
    static IcoXrayStats s;
    return s;
}

inline void reportText(const char *text);

inline void reportIcoXray(uint32_t tag)
{
    if (!isIconServicesProcess()) return;
    auto &x = icoXray();
    char msg[96] = {};
    snprintf(msg, sizeof(msg), "A840ICOX#%u t=%u a=%u i=%u rs=%u nc=%u/%u rp=%u cb=%u ct=%u",
             tag,
             x.tex.load(std::memory_order_relaxed),
             x.astc.load(std::memory_order_relaxed),
             x.ios.load(std::memory_order_relaxed),
             x.rsh.load(std::memory_order_relaxed),
             x.nc.load(std::memory_order_relaxed),
             x.ncSlack.load(std::memory_order_relaxed),
             x.rep.load(std::memory_order_relaxed),
             x.cbt.load(std::memory_order_relaxed),
             x.c2t.load(std::memory_order_relaxed));
    reportText(msg);
}

inline void recordCompTex(uint32_t fmt, uint32_t w, uint32_t h, uint32_t pitch,
                          uint32_t tile, int isIos, int isRsh)
{
    static std::atomic<uint32_t> sCompLog{0u};
    const uint32_t idx = sCompLog.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 6u) {
        char msg[96] = {};
        snprintf(msg, sizeof(msg), "A840CMPTX#%u p=%d f=%u %ux%u r=%u t=%u i=%d rs=%d",
                 idx, (int)getpid(), fmt, w, h, pitch, tile, isIos, isRsh);
        reportText(msg);
    }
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

} /* namespace a840diag */

#endif /* A840_MTL_DIAGNOSTICS_H */
