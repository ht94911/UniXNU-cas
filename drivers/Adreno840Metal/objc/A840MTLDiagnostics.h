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

/* sys028-xray: zero-blind-spot MapKit cb#2 forensics (zero overhead on non-MapKit). */
inline std::atomic<uint32_t> gMkCbSeq{0u};
inline std::atomic<uint32_t> gMkNoCopy{0u};
inline std::atomic<uint32_t> gMkNoCopySub{0u};
inline std::atomic<uint32_t> gMkHeapBuf{0u};
inline std::atomic<uint32_t> gMkTexOnBuf{0u};
inline std::atomic<uint32_t> gMkIndDraw{0u};
inline std::atomic<uint32_t> gMkBufOff{0u};
inline std::atomic<uint32_t> gMkDynStride{0u};
inline std::atomic<uint32_t> gMkZeroAddr{0u};
inline std::atomic<uint32_t> gMkUboEmit{0u};
inline std::atomic<uint32_t> gMkGmemRp{0u};
inline std::atomic<uint32_t> gMkDrawWarnCount{0u};
inline std::atomic<uint32_t> gMkPackLines{0u};

inline std::atomic<bool> gMkFaultCaught{false};
inline std::atomic<uint32_t> gMkRpGlobal{0u};

struct MkBindSnapshot {
    char label[28];
    uint64_t minBufVa;
    uint64_t minVfdVa;
    uint64_t minTexVa;
    uint64_t zeroVa;
    uint32_t ub0;
    uint32_t ub1;
    uint32_t zeroAddrCnt;
    uint32_t pushBase[2];
    uint32_t pushDst[2];
    uint32_t pushCnt[2];
    uint32_t constlen[2];
    uint32_t pushWords[2][32];
    uint32_t argBytes[2];
    uint64_t argHead[2][4];
    uint64_t setVas[4];
    uint32_t vfdCount;
    uint64_t vfdVas[4];
};
inline std::mutex gMkSnapLock;
inline MkBindSnapshot gMkLastBind{"-", UINT64_MAX, UINT64_MAX, UINT64_MAX, 0u, 0u, 0u, 0u, {}, {}, {}, {}, {}, {}, {}, {}, 0u, {}};
inline char gMkPackBuf[96] = {};
inline uint32_t gMkPackCnt = 0u;

inline void mkRecordBindSnapshot(const MkBindSnapshot &snap)
{
    std::lock_guard<std::mutex> hold(gMkSnapLock);
    gMkLastBind = snap;
}

inline MkBindSnapshot mkGetBindSnapshot()
{
    std::lock_guard<std::mutex> hold(gMkSnapLock);
    return gMkLastBind;
}

inline void mkFlushPackedDraws(void (*emitFn)(const char *))
{
    char line[96] = {};
    {
        std::lock_guard<std::mutex> hold(gMkSnapLock);
        if (gMkPackCnt == 0u || !gMkPackBuf[0]) return;
        snprintf(line, sizeof(line), "%.88s", gMkPackBuf);
        gMkPackBuf[0] = '\0';
        gMkPackCnt = 0u;
    }
    if (emitFn && line[0] && gMkPackLines.fetch_add(1u, std::memory_order_relaxed) < 12u) {
        emitFn(line);
    }
}

inline void mkAppendPackedDraw(uint32_t drawIdx, const char *shortName, bool needBind,
                               uint32_t cnt, int32_t bv, uint32_t inst,
                               void (*emitFn)(const char *))
{
    char item[32] = {};
    if (bv != 0 || inst > 1u) {
        snprintf(item, sizeof(item), "%u:%.6s(%d,%u,%d,%u)",
                 drawIdx, shortName ? shortName : "?", needBind ? 1 : 0, cnt, bv, inst);
    } else {
        snprintf(item, sizeof(item), "%u:%.7s(%d,%u)",
                 drawIdx, shortName ? shortName : "?", needBind ? 1 : 0, cnt);
    }
    char flushLine[96] = {};
    {
        std::lock_guard<std::mutex> hold(gMkSnapLock);
        if (gMkPackCnt == 0u) {
            snprintf(gMkPackBuf, sizeof(gMkPackBuf), "A840MK2 %s", item);
            gMkPackCnt = 1u;
        } else {
            const size_t curLen = strlen(gMkPackBuf);
            const size_t addLen = strlen(item) + 1u;
            if (curLen + addLen > 86u) {
                snprintf(flushLine, sizeof(flushLine), "%.88s", gMkPackBuf);
                snprintf(gMkPackBuf, sizeof(gMkPackBuf), "A840MK2 %s", item);
                gMkPackCnt = 1u;
            } else {
                snprintf(gMkPackBuf + curLen, sizeof(gMkPackBuf) - curLen, " %s", item);
                gMkPackCnt++;
                if (gMkPackCnt >= 3u) {
                    snprintf(flushLine, sizeof(flushLine), "%.88s", gMkPackBuf);
                    gMkPackBuf[0] = '\0';
                    gMkPackCnt = 0u;
                }
            }
        }
    }
    if (emitFn && flushLine[0] && gMkPackLines.fetch_add(1u, std::memory_order_relaxed) < 12u) {
        emitFn(flushLine);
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

inline void mkBisectDumpFault(uint32_t cbIdx, uint32_t rpIdx, uint32_t drawIdx,
                              const char *phase, int chk,
                              uint64_t idxVa, uint32_t idxType,
                              uint32_t cnt, int32_t bv, uint32_t inst, uint32_t bi)
{
    const MkBindSnapshot s = mkGetBindSnapshot();
    char line[96] = {};
    snprintf(line, sizeof(line), "A840BS FAULT %s cb#%u rp#%u d#%u chk=%d %.24s",
             phase ? phase : "?", cbIdx, rpIdx, drawIdx, chk, s.label);
    reportText(line);
    snprintf(line, sizeof(line), "A840BS DRAW it=%u cnt=%u bv=%d in=%u bi=%u iv=%llx zv=%llx",
             idxType, cnt, bv, inst, bi,
             (unsigned long long)(idxVa == UINT64_MAX ? 0u : idxVa),
             (unsigned long long)s.zeroVa);
    reportText(line);
    snprintf(line, sizeof(line), "A840BS META ub=%x/%x za=%u pb=%u/%u pd=%u/%u pc=%u/%u cl=%u/%u",
             s.ub0, s.ub1, s.zeroAddrCnt,
             s.pushBase[0], s.pushBase[1], s.pushDst[0], s.pushDst[1],
             s.pushCnt[0], s.pushCnt[1], s.constlen[0], s.constlen[1]);
    reportText(line);
    snprintf(line, sizeof(line), "A840BS VP0 %08x %08x %08x %08x %08x %08x %08x %08x",
             s.pushWords[0][0], s.pushWords[0][1], s.pushWords[0][2], s.pushWords[0][3],
             s.pushWords[0][4], s.pushWords[0][5], s.pushWords[0][6], s.pushWords[0][7]);
    reportText(line);
    if (s.pushCnt[0] > 2u) {
        snprintf(line, sizeof(line), "A840BS VP1 %08x %08x %08x %08x %08x %08x %08x %08x",
                 s.pushWords[0][8], s.pushWords[0][9], s.pushWords[0][10], s.pushWords[0][11],
                 s.pushWords[0][12], s.pushWords[0][13], s.pushWords[0][14], s.pushWords[0][15]);
        reportText(line);
    }
    if (s.pushCnt[0] > 4u) {
        snprintf(line, sizeof(line), "A840BS VP2 %08x %08x %08x %08x %08x %08x %08x %08x",
                 s.pushWords[0][16], s.pushWords[0][17], s.pushWords[0][18], s.pushWords[0][19],
                 s.pushWords[0][20], s.pushWords[0][21], s.pushWords[0][22], s.pushWords[0][23]);
        reportText(line);
    }
    snprintf(line, sizeof(line), "A840BS FP0 %08x %08x %08x %08x %08x %08x %08x %08x",
             s.pushWords[1][0], s.pushWords[1][1], s.pushWords[1][2], s.pushWords[1][3],
             s.pushWords[1][4], s.pushWords[1][5], s.pushWords[1][6], s.pushWords[1][7]);
    reportText(line);
    if (s.pushCnt[1] > 2u) {
        snprintf(line, sizeof(line), "A840BS FP1 %08x %08x %08x %08x %08x %08x %08x %08x",
                 s.pushWords[1][8], s.pushWords[1][9], s.pushWords[1][10], s.pushWords[1][11],
                 s.pushWords[1][12], s.pushWords[1][13], s.pushWords[1][14], s.pushWords[1][15]);
        reportText(line);
    }
    if (s.argBytes[0] > 0u || s.argBytes[1] > 0u) {
        snprintf(line, sizeof(line), "A840BS ARG0 %u %llx %llx %llx %llx",
                 s.argBytes[0],
                 (unsigned long long)s.argHead[0][0], (unsigned long long)s.argHead[0][1],
                 (unsigned long long)s.argHead[0][2], (unsigned long long)s.argHead[0][3]);
        reportText(line);
        snprintf(line, sizeof(line), "A840BS ARG1 %u %llx %llx %llx %llx",
                 s.argBytes[1],
                 (unsigned long long)s.argHead[1][0], (unsigned long long)s.argHead[1][1],
                 (unsigned long long)s.argHead[1][2], (unsigned long long)s.argHead[1][3]);
        reportText(line);
    }
    snprintf(line, sizeof(line), "A840BS VFD%u %llx %llx %llx %llx S=%llx,%llx",
             s.vfdCount,
             (unsigned long long)s.vfdVas[0], (unsigned long long)s.vfdVas[1],
             (unsigned long long)s.vfdVas[2], (unsigned long long)s.vfdVas[3],
             (unsigned long long)s.setVas[0], (unsigned long long)s.setVas[1]);
    reportText(line);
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
