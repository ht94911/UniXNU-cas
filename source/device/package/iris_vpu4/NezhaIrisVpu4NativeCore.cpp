/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8850 (Xiaomi 17 Ultra / nezha) Qualcomm Iris VPU 4.0 Multi-Session Hardware Video
 * Decoder (H.264 / HEVC 8+10-bit P010 / VP9 / AV1) & Encoder (H.264 / HEVC) Engine. */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include <sys/systm.h>

#include "NezhaIrisDecode.h"
#include "NezhaIrisEncode.h"
#include "NezhaIrisVpu4Clock.h"
#include "NezhaIrisVpu4EncHfi.h"
#include "NezhaIrisVpu4Hfi.h"
#include "NezhaIrisVpu4NativeCore.h"
#include "NezhaIrisVpu4NativeSmmu.h"
#include "NezhaIrisVpu4Regs.h"

extern "C" {
extern bool sm8850_usb_domain_ready(void);
extern IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *),
                                  void *ctx, uint32_t *flags, uint64_t *router);
extern IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
extern uint64_t armcpu_spi_count(uint32_t intid);
extern void flush_dcache64(addr64_t addr, unsigned length, boolean_t phys);
extern IOReturn native_legacy_surface_lock(OSObject *surf, uint32_t options);
extern IOReturn native_legacy_surface_unlock(OSObject *surf, uint32_t options);
extern int nezha_iris_pas_load_auth(const uint8_t *elf, size_t elf_len, unsigned pas,
                                    uint64_t mem_pa, uint64_t mem_size);
extern int nezha_iris_pas_set_remote_state(uint32_t state, uint32_t subsys);
extern int nezha_iris_pas_shutdown(unsigned pas);
extern int nezha_iris_mem_protect_video(uint32_t cp_start, uint32_t cp_size,
                                        uint32_t cp_nonpixel_start, uint32_t cp_nonpixel_size);
extern const uint8_t nezha_iris_vpu_fw_slot[];
extern const uint64_t nezha_iris_vpu_fw_slot_size;
}

namespace {

constexpr uint32_t kMaxSessions = 8u;
constexpr uint32_t kNumInSlots  = 8u;
constexpr uint32_t kMaxPendingBs = 64u;
constexpr uint32_t kMaxOutSlots = 16u;
constexpr uint32_t kMaxDpbSlots = 20u;
constexpr uint32_t kVtpvAvcFourCC  = 0x61766331u; /* 'avc1' */
constexpr uint32_t kVtpvHevcFourCC = 0x68766331u; /* 'hvc1' */
constexpr uint32_t kVtpvVp9FourCC  = 0x76703039u; /* 'vp09' */
constexpr uint32_t kVtpvAv1FourCC  = 0x61763031u; /* 'av01' */

static struct IrisCtx *gIrisCtx = nullptr;

struct MmioWin {
    IOMemoryMap *keep = nullptr;
    uintptr_t va = 0u;
    uint32_t bytes = 0u;

    void unmap() {
        if (keep) { keep->release(); keep = nullptr; }
        va = 0u;
        bytes = 0u;
    }

    bool map(uint64_t pa, uint32_t len, IOOptionBits cache = kIOMapInhibitCache) {
        if (keep) return false;
        IODeviceMemory *m = IODeviceMemory::withRange(pa, len);
        if (!m) return false;
        keep = m->map(kIOMapAnywhere | cache);
        m->release();
        if (!keep) return false;
        va = (uintptr_t)keep->getVirtualAddress();
        bytes = len;
        return va != 0u;
    }

    int rd32(uint32_t off, uint32_t *out) const {
        if (!va || !out || (off & 3u) || bytes < 4u || off > bytes - 4u) return -14;
        uint32_t v;
        __asm__ volatile("ldr %w0,[%1]" : "=r"(v) : "r"(va + off) : "memory");
        *out = v;
        return 0;
    }

    int wr32(uint32_t off, uint32_t v) const {
        if (!va || (off & 3u) || bytes < 4u || off > bytes - 4u) return -14;
        __asm__ volatile("str %w0,[%1]\n\tdsb sy" :: "r"(v), "r"(va + off) : "memory");
        return 0;
    }
};

static uint32_t clkMmioRd32(void *ctx, uint32_t off)
{
    uint32_t v = 0u;
    (void)static_cast<MmioWin *>(ctx)->rd32(off, &v);
    return v;
}
static void clkMmioWr32(void *ctx, uint32_t off, uint32_t v)
{
    (void)static_cast<MmioWin *>(ctx)->wr32(off, v);
}
static void clkDelayUs(void *, uint32_t us)
{
    if (us >= 1000u) IOSleep((us + 999u) / 1000u);
    else IODelay(us);
}

static uint64_t nowUs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

static size_t dcacheLineSize()
{
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    return (size_t)4u << ((ctr >> 16) & 0xfu);
}

static void dcacheCleanRange(const void *addr, size_t len)
{
    if (!addr || !len) return;
    const size_t line = dcacheLineSize();
    uintptr_t p = (uintptr_t)addr & ~(line - 1u);
    const uintptr_t end = (uintptr_t)addr + len;
    for (; p < end; p += line)
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static void dcacheInvalRange(void *addr, size_t len)
{
    if (!addr || !len) return;
    const size_t line = dcacheLineSize();
    uintptr_t p = (uintptr_t)addr & ~(line - 1u);
    const uintptr_t end = (uintptr_t)addr + len;
    for (; p < end; p += line)
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static void flushPhysicalDcache(uint64_t pa, uint64_t bytes)
{
    constexpr uint64_t maxChunk = 1ULL << 20;
    while (bytes) {
        const uint64_t chunk = bytes > maxChunk ? maxChunk : bytes;
        flush_dcache64(pa, static_cast<unsigned>(chunk), 1);
        pa += chunk;
        bytes -= chunk;
    }
}

static void flushMemDescDcache(IOMemoryDescriptor *desc, uint64_t bytes)
{
    if (!desc || !bytes) return;
    const uint64_t limit = desc->getLength();
    if (bytes > limit) bytes = limit;
    uint64_t off = 0u;
    while (off < bytes) {
        IOByteCount segLen = 0;
        const addr64_t pa = desc->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || !segLen) break;
        uint64_t take = (uint64_t)segLen;
        if (take > bytes - off) take = bytes - off;
        flushPhysicalDcache(pa, take);
        off += take;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static bool bitmapTest(const uint8_t *bm, uint32_t idx)
{
    return (bm[idx >> 3] & (1u << (idx & 7u))) != 0u;
}
static void bitmapSet(uint8_t *bm, uint32_t idx)
{
    bm[idx >> 3] |= (uint8_t)(1u << (idx & 7u));
}
static void bitmapClear(uint8_t *bm, uint32_t idx)
{
    bm[idx >> 3] &= (uint8_t)~(1u << (idx & 7u));
}

static constexpr uint32_t kIrisDmaChunkBytes = 2u * 1024u * 1024u;

struct IrisDmaBuf {
    IOBufferMemoryDescriptor *desc = nullptr;
    IOBufferMemoryDescriptor **extraChunks = nullptr;
    uint32_t extraChunkCount = 0u;
    uint8_t *va = nullptr;
    uint64_t iova = 0u;
    uint32_t allocBytes = 0u;
    uint32_t reqBytes = 0u;
    uint32_t firstChunk = 0u;
    uint32_t numChunks = 0u;
    uint32_t numPages = 0u;
    bool queued = false;
    bool releaseDone = false;
};

struct IrisOutSlot {
    bool active = false;
    bool queued = false;
    bool readyToEmit = false;
    bool zeroCopy = false;
    NezhaIrisOutputSurface surf = {};
    uint32_t cbSlot = 0u;
    uint32_t cbPages = 0u;
    uint64_t iova = 0u;
    uint32_t bufSize = 0u;
    IrisDmaBuf staging = {};
    uint32_t doneDataSize = 0u;
    uint64_t doneTimestamp = 0u;
    uint32_t doneFlags = 0u;
    uint64_t doneSeq = 0u;
};

struct IrisInSlot {
    IrisDmaBuf dma = {};
    bool inUse = false;
};

struct IrisCtx {
    uint32_t mode = 0u;
    volatile uint32_t ready = 0u;
    uint8_t encEnabled = 1u;
    uint8_t pmEnabled = 1u;
    uint8_t zcEnabled = 1u;
    uint8_t zcFlushMode = 1u;
    MmioWin gcc, videocc, iris;
    NezhaIrisMmioIo gccIo, vccIo, vpuIo;
    uint32_t efuse = 0u;

    const uint8_t *fwElf = nullptr;
    size_t fwLen = 0u;
    char fwVersion[128];
    uint32_t bootStage = 0u;
    int32_t bootError = 0;

    uint8_t *ucVa = nullptr;
    uint32_t ucIova = 0u;
    uint32_t numOutSlots = 0u;
    uint32_t irqReadback = 0u;
    uint64_t irqRoute = 0u;

    IOLock *smmuLock = nullptr;
    IOLock *cmdLock = nullptr;
    IOLock *sessTblLock = nullptr;
    IOLock *pwrLock = nullptr;
    uint8_t intBitmap[NEZHA_IRIS_INT_CHUNKS / 8u];
    uint32_t outSlotMask = 0u;
    uint32_t nextSessionId = 1u;
    NezhaIrisDecSession *sessions[kMaxSessions];

    volatile uint32_t powered = 0u;
    volatile uint32_t isrActive = 0u;
    volatile uint32_t activeOpens = 0u;
    volatile uint32_t activeSessions = 0u;
    uint64_t lastBusyUs = 0u;
    uint64_t nextPmTryUs = 0u;
    uint32_t suspendCount = 0u;
    uint32_t resumeCount = 0u;
    uint32_t pcBusyStreak = 0u;

    NezhaIrisHfi hfi;
    NezhaIrisHfiOps hfiOps;

    volatile uint32_t irqCount = 0u;
    volatile uint32_t intrStatus = 0u;
    volatile uint32_t wakeToken = 0u;
    uint32_t dbgLogCount = 0u;
    uint8_t cmdPktBuf[IRIS_HFI_CORE_PKT_MAX];
    uint8_t msgPktBuf[IRIS_HFI_CORE_PKT_MAX];
};

static uint32_t readConfigU32(const char *name, uint32_t defVal)
{
    uint32_t v = defVal;
    (void)PE_parse_boot_argn(name, &v, sizeof(v));
    return v;
}

static void hfiCleanCb(void *ctx, const void *addr, size_t len) { (void)ctx; dcacheCleanRange(addr, len); }
static void hfiInvalCb(void *ctx, void *addr, size_t len) { (void)ctx; dcacheInvalRange(addr, len); }
static void hfiMbCb(void *ctx) { (void)ctx; __asm__ volatile("dsb sy" ::: "memory"); }
static void hfiDoorbellCb(void *ctx)
{
    auto *c = static_cast<IrisCtx *>(ctx);
    (void)c->iris.wr32(IRIS_CPU_IC_SOFTINT, 1u);
}

static void irisSpiIsr(void *arg)
{
    auto *c = static_cast<IrisCtx *>(arg);
    if (!c || !c->iris.va) return;
    __atomic_fetch_add(&c->isrActive, 1u, __ATOMIC_ACQ_REL);
    if (!__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE)) {
        (void)armcpu_spi_mask(NEZHA_IRIS_GIC_INTID, true);
        __atomic_fetch_sub(&c->isrActive, 1u, __ATOMIC_RELEASE);
        return;
    }
    uint32_t st = 0u;
    (void)c->iris.rd32(IRIS_WRAPPER_INTR_STATUS, &st);
    __atomic_fetch_or(&c->intrStatus, st, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&c->irqCount, 1u, __ATOMIC_RELAXED);
    (void)c->iris.wr32(IRIS_CPU_CS_A2HSOFTINTCLR, 1u);
    if (st & IRIS_INTR_A2HWD_BIT) {
        uint32_t mask = 0u;
        if (c->iris.rd32(IRIS_WRAPPER_INTR_MASK, &mask) == 0)
            (void)c->iris.wr32(IRIS_WRAPPER_INTR_MASK, mask | IRIS_INTR_A2HWD_BIT);
    }
    __atomic_fetch_sub(&c->isrActive, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&c->wakeToken);
}

static IOBufferMemoryDescriptor *irisAllocZeroChunk(uint32_t chunkBytes, uint8_t **outVa)
{
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), chunkBytes, 4096u);
    if (!desc) return nullptr;
    if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        desc->release();
        return nullptr;
    }
    uint8_t *va = static_cast<uint8_t *>(desc->getBytesNoCopy());
    if (va)
        dcacheCleanRange(va, chunkBytes);
    else
        flushMemDescDcache(desc, chunkBytes);
    if (outVa) *outVa = va;
    return desc;
}

static int irisAllocIntBuf(IrisCtx *c, uint32_t bytes, IrisDmaBuf *out, bool needCpuVa = true)
{
    if (!c || !out || !bytes) return -22;
    memset(out, 0, sizeof(*out));
    const uint32_t allocBytes = (bytes + 4095u) & ~4095u;
    const uint32_t numPages = allocBytes >> 12;
    const uint32_t numChunks = (allocBytes + (uint32_t)NEZHA_IRIS_INT_GRANULE - 1u) /
                               (uint32_t)NEZHA_IRIS_INT_GRANULE;

    /* VPU-private internal scratch buffers (e.g. 1904x3040 enc bin=57.5 MiB, dpb=33.7 MiB) never need
     * a single contiguous kernel VA mapping: split into <=2 MiB descriptors mapped contiguously in
     * Bank11 SMMU IOVA so kernel_map fragmentation after Camera/app bursts can never trigger ENOMEM (-12). */
    const bool useChunked = (!needCpuVa && allocBytes > kIrisDmaChunkBytes);
    const uint32_t totalDescs = useChunked
        ? ((allocBytes + kIrisDmaChunkBytes - 1u) / kIrisDmaChunkBytes)
        : 1u;

    uint8_t *va0 = nullptr;
    const uint32_t firstBytes = useChunked ? kIrisDmaChunkBytes : allocBytes;
    IOBufferMemoryDescriptor *desc0 = irisAllocZeroChunk(firstBytes, &va0);
    if (!desc0) {
        printf("NEZHA IRIS VPU4: allocIntBuf fail bytes=%u needVa=%u chunk=0/%u\n",
               allocBytes, needCpuVa ? 1u : 0u, totalDescs);
        return -12;
    }

    IOBufferMemoryDescriptor **extra = nullptr;
    const uint32_t extraCount = totalDescs - 1u;
    if (extraCount > 0u) {
        extra = static_cast<IOBufferMemoryDescriptor **>(
            IOMallocData(extraCount * sizeof(IOBufferMemoryDescriptor *)));
        if (!extra) {
            desc0->complete(kIODirectionInOut);
            desc0->release();
            return -12;
        }
        memset(extra, 0, extraCount * sizeof(IOBufferMemoryDescriptor *));
        uint32_t rem = allocBytes - firstBytes;
        for (uint32_t idx = 0u; idx < extraCount; ++idx) {
            const uint32_t cb = (rem > kIrisDmaChunkBytes) ? kIrisDmaChunkBytes : rem;
            extra[idx] = irisAllocZeroChunk(cb, nullptr);
            if (!extra[idx]) {
                printf("NEZHA IRIS VPU4: allocIntBuf fail bytes=%u needVa=0 chunk=%u/%u\n",
                       allocBytes, idx + 1u, totalDescs);
                for (uint32_t j = 0u; j < idx; ++j) {
                    extra[j]->complete(kIODirectionInOut);
                    extra[j]->release();
                }
                IOFreeData(extra, extraCount * sizeof(IOBufferMemoryDescriptor *));
                desc0->complete(kIODirectionInOut);
                desc0->release();
                return -12;
            }
            rem -= cb;
        }
    }

    auto freeAllDescs = [&]() {
        if (extra) {
            for (uint32_t j = 0u; j < extraCount; ++j) {
                if (extra[j]) {
                    extra[j]->complete(kIODirectionInOut);
                    extra[j]->release();
                }
            }
            IOFreeData(extra, extraCount * sizeof(IOBufferMemoryDescriptor *));
        }
        desc0->complete(kIODirectionInOut);
        desc0->release();
    };

    IOLockLock(c->smmuLock);
    uint32_t run = 0u, first = 0u;
    bool found = false;
    for (uint32_t i = 0; i < (uint32_t)NEZHA_IRIS_INT_CHUNKS; ++i) {
        if (!bitmapTest(c->intBitmap, i)) {
            if (run == 0u) first = i;
            if (++run == numChunks) { found = true; break; }
        } else {
            run = 0u;
        }
    }
    if (!found) {
        IOLockUnlock(c->smmuLock);
        freeAllDescs();
        return -28;
    }
    const uint64_t iova = NEZHA_IRIS_INT_IOVA_BASE + (uint64_t)first * NEZHA_IRIS_INT_GRANULE;
    bool mapOk = true;
    if (!useChunked) {
        mapOk = nezha_iris_smmu_map_pages(iova, desc0, numPages);
    } else {
        uint32_t pageOff = 0u;
        uint32_t rem = allocBytes;
        for (uint32_t d = 0u; d < totalDescs; ++d) {
            IOBufferMemoryDescriptor *cur = (d == 0u) ? desc0 : extra[d - 1u];
            const uint32_t cb = (rem > kIrisDmaChunkBytes) ? kIrisDmaChunkBytes : rem;
            const uint32_t cp = cb >> 12;
            if (!nezha_iris_smmu_fill_ptes(iova + ((uint64_t)pageOff << 12), cur, cp)) {
                if (pageOff > 0u)
                    nezha_iris_smmu_unmap_pages(iova, pageOff);
                mapOk = false;
                break;
            }
            pageOff += cp;
            rem -= cb;
        }
        if (mapOk) {
            nezha_iris_smmu_clean_ptes(iova, numPages);
            nezha_iris_smmu_sync_tlb();
        }
    }
    if (!mapOk) {
        IOLockUnlock(c->smmuLock);
        freeAllDescs();
        return -5;
    }
    for (uint32_t i = 0; i < numChunks; ++i)
        bitmapSet(c->intBitmap, first + i);
    IOLockUnlock(c->smmuLock);

    out->desc = desc0;
    out->extraChunks = extra;
    out->extraChunkCount = extraCount;
    out->va = useChunked ? nullptr : va0;
    out->iova = iova;
    out->allocBytes = allocBytes;
    out->reqBytes = bytes;
    out->firstChunk = first;
    out->numChunks = numChunks;
    out->numPages = numPages;
    return 0;
}

static void irisFreeIntBuf(IrisCtx *c, IrisDmaBuf *b)
{
    if (!c || !b || !b->desc) return;
    IOLockLock(c->smmuLock);
    nezha_iris_smmu_unmap_pages(b->iova, b->numPages);
    for (uint32_t i = 0; i < b->numChunks; ++i)
        bitmapClear(c->intBitmap, b->firstChunk + i);
    IOLockUnlock(c->smmuLock);
    if (b->extraChunks) {
        for (uint32_t i = 0u; i < b->extraChunkCount; ++i) {
            if (b->extraChunks[i]) {
                b->extraChunks[i]->complete(kIODirectionInOut);
                b->extraChunks[i]->release();
            }
        }
        IOFreeData(b->extraChunks, b->extraChunkCount * sizeof(IOBufferMemoryDescriptor *));
    }
    b->desc->complete(kIODirectionInOut);
    b->desc->release();
    memset(b, 0, sizeof(*b));
}

static int irisMapOutSlot(IrisCtx *c, IOMemoryDescriptor *desc, uint64_t bytes,
                          uint32_t *outSlot, uint64_t *outIova, uint32_t *outPages,
                          const uint64_t *preparedPtes = nullptr)
{
    if (!c || !desc || !bytes || bytes > NEZHA_IRIS_OUT_SLOT_SIZE) return -22;
    const uint32_t numPages = (uint32_t)((bytes + 4095ULL) >> 12);
    IOLockLock(c->smmuLock);
    uint32_t slot = c->numOutSlots;
    for (uint32_t i = 0; i < c->numOutSlots; ++i) {
        if (!(c->outSlotMask & (1u << i))) { slot = i; break; }
    }
    if (slot >= c->numOutSlots) {
        IOLockUnlock(c->smmuLock);
        return -28;
    }
    const uint64_t iova = NEZHA_IRIS_OUT_IOVA_BASE + (uint64_t)slot * NEZHA_IRIS_OUT_SLOT_SIZE;
    if (!nezha_iris_smmu_map_pages(iova, desc, numPages, preparedPtes)) {
        IOLockUnlock(c->smmuLock);
        return -5;
    }
    c->outSlotMask |= (1u << slot);
    IOLockUnlock(c->smmuLock);
    *outSlot = slot;
    *outIova = iova;
    *outPages = numPages;
    return 0;
}

static void irisUnmapOutSlot(IrisCtx *c, uint32_t slot, uint32_t pages)
{
    if (!c || slot >= c->numOutSlots) return;
    const uint64_t iova = NEZHA_IRIS_OUT_IOVA_BASE + (uint64_t)slot * NEZHA_IRIS_OUT_SLOT_SIZE;
    IOLockLock(c->smmuLock);
    nezha_iris_smmu_unmap_pages(iova, pages);
    c->outSlotMask &= ~(1u << slot);
    IOLockUnlock(c->smmuLock);
}

/* ---------- HFI Send Helpers (serialized via c->cmdLock) ---------- */
static int irisSendSessOpen(IrisCtx *c, uint32_t sid)
{
    IOLockLock(c->cmdLock);
    uint32_t n = nezha_iris_hfi_build_sess_open(&c->hfi, sid, c->cmdPktBuf, sizeof(c->cmdPktBuf));
    int rc = n ? nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
    IOLockUnlock(c->cmdLock);
    return rc;
}

static int irisSendSessCmd(IrisCtx *c, uint32_t sid, uint32_t cmd, uint32_t flags,
                           uint32_t port, uint32_t pinfo, const void *pay, uint32_t plen)
{
    IOLockLock(c->cmdLock);
    uint32_t n = nezha_iris_hfi_build_sess_cmd(&c->hfi, sid, cmd, flags, port, pinfo, pay, plen,
                                               c->cmdPktBuf, sizeof(c->cmdPktBuf));
    int rc = n ? nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
    IOLockUnlock(c->cmdLock);
    return rc;
}

static int irisSendPropU32(IrisCtx *c, uint32_t sid, uint32_t prop, uint32_t port,
                           uint32_t pinfo, uint32_t val)
{
    return irisSendSessCmd(c, sid, prop, 0u, port, pinfo, &val, sizeof(val));
}

static int irisSendPropU64Ex(IrisCtx *c, uint32_t sid, uint32_t prop, uint32_t port,
                             uint32_t payloadType, uint32_t lo, uint32_t hi)
{
    uint32_t pay[2] = { lo, hi };
    return irisSendSessCmd(c, sid, prop, 0u, port, payloadType, pay, sizeof(pay));
}

static int irisSendPropU64(IrisCtx *c, uint32_t sid, uint32_t prop, uint32_t port,
                           uint32_t lo, uint32_t hi)
{
    return irisSendPropU64Ex(c, sid, prop, port, IRIS_HFI_PAYLOAD_64_PACKED, lo, hi);
}

/* Exact Xiaomi SM8850 qcom,canoe-vidc-v2 buffer region mapping (msm_vidc_memory.c:546-584 +
 * msm_vidc_canoe.c:3985-3999): RAW, DPB, VPSS, PARTIAL_DATA use CB_NON_SECURE_PIXEL (0x2000);
 * BITSTREAM, BIN, COMV, NON_COMV, LINE, PERSIST, ARP use CB_NON_SECURE (0x200).
 * All 4 SIDs (0x1940/0x1A20/0x1944/0x1943) share our Bank 11 SMMU page table. */
static uint32_t irisBufCbFlag(uint32_t hfiBufType)
{
    switch (hfiBufType) {
    case IRIS_HFI_BUF_RAW:
    case IRIS_HFI_BUF_DPB:
    case IRIS_HFI_BUF_VPSS:
    case IRIS_HFI_BUF_PARTIAL:
        return IRIS_HFI_BUF_HOST_CB_NON_SECURE_PIXEL;
    default:
        return IRIS_HFI_BUF_HOST_CB_NON_SECURE;
    }
}

static int irisSendSubscribePsc(IrisCtx *c, uint32_t sid, uint32_t hfiCodec, uint32_t port)
{
    IOLockLock(c->cmdLock);
    uint32_t n = nezha_iris_hfi_build_subscribe_psc(&c->hfi, sid, hfiCodec, port,
                                                    c->cmdPktBuf, sizeof(c->cmdPktBuf));
    int rc = n ? nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
    IOLockUnlock(c->cmdLock);
    return rc;
}

static int irisSendSubscribeProp(IrisCtx *c, uint32_t sid, uint32_t hfiCodec, uint32_t port)
{
    IOLockLock(c->cmdLock);
    uint32_t n = nezha_iris_hfi_build_subscribe_prop(&c->hfi, sid, hfiCodec, port,
                                                     c->cmdPktBuf, sizeof(c->cmdPktBuf));
    int rc = n ? nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
    IOLockUnlock(c->cmdLock);
    return rc;
}

static int irisSendBuffer(IrisCtx *c, uint32_t sid, uint32_t port, uint32_t pktFlags,
                          const IrisHfiBuffer *hb)
{
    IOLockLock(c->cmdLock);
    uint32_t n = nezha_iris_hfi_build_buffer(&c->hfi, sid, port, pktFlags, hb,
                                             c->cmdPktBuf, sizeof(c->cmdPktBuf));
    int rc = n ? nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
    IOLockUnlock(c->cmdLock);
    return rc;
}


/* ---------- SM8850 VPU 4.0 Runtime Power Collapse & Warm/Cold Resume ---------- */
static int irisRuntimeSuspendLocked(IrisCtx *c)
{
    if (!c || !__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE)) return 0;

    /* Match upstream Linux iris_vpu_prepare_pc(): check PC_READY or (WFI && IDLE) first,
     * then send SYS_PC_PREP and wait for CTRL_STATUS_PC_READY (0x100) followed by WFI. */
    uint32_t ctrlSt = 0u, wfiSt = 0u;
    (void)c->iris.rd32(IRIS_CTRL_STATUS_REG, &ctrlSt);
    if ((ctrlSt & IRIS_CTRL_STATUS_PC_READY) == 0u) {
        (void)c->iris.rd32(IRIS_WRAPPER_TZ_CPU_STATUS, &wfiSt);
        if ((wfiSt & 1u) == 0u || (ctrlSt & IRIS_CTRL_INIT_IDLE_MSG_MASK) == 0u)
            return -16;

        IOLockLock(c->cmdLock);
        const uint32_t pcLen = nezha_iris_hfi_build_sys_pc_prep(&c->hfi, c->cmdPktBuf, sizeof(c->cmdPktBuf));
        const int hrc = pcLen ? nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, pcLen) : -22;
        IOLockUnlock(c->cmdLock);
        if (hrc != 0) return hrc;

        const uint64_t pcDeadline = nowUs() + 50000ULL;
        bool pcReady = false;
        while (nowUs() < pcDeadline) {
            if (c->iris.rd32(IRIS_CTRL_STATUS_REG, &ctrlSt) == 0 && (ctrlSt & IRIS_CTRL_STATUS_PC_READY)) {
                pcReady = true;
                break;
            }
            IODelay(250u);
        }
        if (!pcReady) return -16;

        const uint64_t wfiDeadline = nowUs() + 50000ULL;
        bool wfi = false;
        while (nowUs() < wfiDeadline) {
            if (c->iris.rd32(IRIS_WRAPPER_TZ_CPU_STATUS, &wfiSt) == 0 && (wfiSt & 1u)) {
                wfi = true;
                break;
            }
            IODelay(250u);
        }
        if (!wfi) return -16;
    }

    (void)armcpu_spi_mask(NEZHA_IRIS_GIC_INTID, true);
    __atomic_store_n(&c->powered, 0u, __ATOMIC_RELEASE);
    for (unsigned i = 0u; i < 100u && __atomic_load_n(&c->isrActive, __ATOMIC_ACQUIRE) != 0u; ++i)
        IODelay(10u);

    (void)nezha_iris_pas_set_remote_state(0u, 0u);
    nezha_iris_vpu4_power_off_hardware(&c->gccIo, &c->vccIo, &c->vpuIo, c->efuse);
    nezha_iris_vpu4_power_off_controller(&c->gccIo, &c->vccIo, &c->vpuIo);

    c->suspendCount++;
    if (c->suspendCount <= 8u || (c->suspendCount % 16u) == 0u) {
        printf("NEZHA IRIS VPU4: idle power collapse OK n=%u\n", c->suspendCount);
    }
    return 0;
}

static int irisRuntimeResumeLocked(IrisCtx *c)
{
    if (!c) return -22;
    if (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE)) return 0;
    const uint64_t t0 = nowUs();

    int rc = nezha_iris_videocc_power_on_controller(&c->gccIo, &c->vccIo);
    if (!rc) rc = nezha_iris_videocc_power_on_hardware(&c->gccIo, &c->vccIo, c->efuse);
    if (rc) {
        printf("NEZHA IRIS VPU4: PM resume clk/GDSC fail rc=%d step=%u reg=%#x val=%#x\n",
               rc, g_nezha_iris_clk_step, g_nezha_iris_clk_reg, g_nezha_iris_clk_val);
        return rc;
    }
    nezha_iris_apply_vpu_presets(&c->vpuIo);

    __atomic_store_n(&c->intrStatus, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&c->powered, 1u, __ATOMIC_RELEASE);
    (void)armcpu_spi_mask(NEZHA_IRIS_GIC_INTID, false);

    /* Upstream iris_set_hw_state(core, true) -> qcom_pas_set_remote_state(1, 0):
     * MUST un-suspend Xtensa in QTEE before writing CTRL_INIT for warm resume! */
    int ssrc = nezha_iris_pas_set_remote_state(1u, 0u);
    if (ssrc != 0) {
        printf("NEZHA IRIS VPU4: pas_set_remote_state(1,0) rc=%d\n", ssrc);
    }

    uint32_t ctrlStatus = 0u;
    rc = nezha_iris_boot_firmware_regs(&c->vpuIo, c->ucIova, NEZHA_IRIS_UC_REGION_SIZE,
                                       c->ucIova, c->ucIova + NEZHA_IRIS_SFR_OFFSET, &ctrlStatus);
    if (rc != 0) {
        printf("NEZHA IRIS VPU4: warm resume boot_regs rc=%d ctrl=%#x ssrc=%d -> cold PAS reload\n",
               rc, ctrlStatus, ssrc);
        (void)nezha_iris_pas_shutdown(NEZHA_IRIS_PAS_ID);
        (void)nezha_iris_hfi_init(&c->hfi, c->ucVa, c->ucIova, 0x4e5a49523430ULL, &c->hfiOps);
        rc = nezha_iris_pas_load_auth(c->fwElf, c->fwLen, NEZHA_IRIS_PAS_ID,
                                      NEZHA_IRIS_FW_CARVEOUT_PA, NEZHA_IRIS_FW_CARVEOUT_SIZE);
        if (!rc) {
            /* QTEE resets video CP windows on PAS shutdown; must re-apply mem_protect_video
             * or Xtensa rejects UC_REGION with ctrl_status=0x4 (invalid uc_region)! */
            int mp1 = nezha_iris_mem_protect_video(NEZHA_IRIS_CP_V2_TYPE_NONPXL, 0u,
                                                   NEZHA_IRIS_CP_NONPXL_START, NEZHA_IRIS_CP_NONPXL_SIZE);
            int mp2 = nezha_iris_mem_protect_video(NEZHA_IRIS_CP_V2_TYPE_NONSEC, 0u,
                                                   NEZHA_IRIS_CP_NONSEC_START, NEZHA_IRIS_CP_NONSEC_SIZE);
            if (mp1 || mp2) {
                printf("NEZHA IRIS VPU4: cold resume mem_protect_video nonpxl=%d nonsec=%d\n", mp1, mp2);
            }
            rc = nezha_iris_boot_firmware_regs(&c->vpuIo, c->ucIova, NEZHA_IRIS_UC_REGION_SIZE,
                                               c->ucIova, c->ucIova + NEZHA_IRIS_SFR_OFFSET, &ctrlStatus);
        }
        if (rc != 0) {
            uint64_t far = 0u;
            uint32_t fsr = nezha_iris_smmu_fault_status(&far);
            char sfr[128] = {};
            nezha_iris_hfi_read_sfr(&c->hfi, sfr, sizeof(sfr));
            (void)armcpu_spi_mask(NEZHA_IRIS_GIC_INTID, true);
            __atomic_store_n(&c->powered, 0u, __ATOMIC_RELEASE);
            nezha_iris_vpu4_power_off_hardware(&c->gccIo, &c->vccIo, &c->vpuIo, c->efuse);
            nezha_iris_vpu4_power_off_controller(&c->gccIo, &c->vccIo, &c->vpuIo);
            printf("NEZHA IRIS VPU4: PM cold resume FAILED rc=%d ctrl=%#x fsr=%#x far=%#llx sfr='%s'\n",
                   rc, ctrlStatus, fsr, (unsigned long long)far, sfr);
            return -5;
        }
        IOLockLock(c->cmdLock);
        uint32_t ilen = nezha_iris_hfi_build_sys_init(&c->hfi, c->cmdPktBuf, sizeof(c->cmdPktBuf));
        if (ilen) (void)nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, ilen);
        IOLockUnlock(c->cmdLock);
        NezhaIrisInitResp resp = {};
        const uint64_t dl = nowUs() + 2000000ULL;
        while (nowUs() < dl && !resp.init_done && !resp.sys_error) {
            int got = nezha_iris_hfi_queue_pop(&c->hfi, IRIS_HFI_Q_MSG, c->msgPktBuf, sizeof(c->msgPktBuf));
            if (got > 0)
                nezha_iris_hfi_parse_msg(c->msgPktBuf, (uint32_t)got, &resp);
            else
                IOSleep(2u);
        }
        if (!resp.init_done || !resp.init_ok) {
            printf("NEZHA IRIS VPU4: PM cold resume HFI_CMD_INIT fail\n");
            return -5;
        }
    }

    IOLockLock(c->cmdLock);
    uint32_t dbgLen = nezha_iris_hfi_build_sys_debug_config(
        &c->hfi, 0u,
        IRIS_HFI_DEBUG_LOG_ERROR | IRIS_HFI_DEBUG_LOG_FATAL,
        c->cmdPktBuf, sizeof(c->cmdPktBuf));
    if (dbgLen) (void)nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, dbgLen);
    uint32_t pcLen = nezha_iris_hfi_build_intra_pc(&c->hfi, 0u, c->cmdPktBuf, sizeof(c->cmdPktBuf));
    if (pcLen) (void)nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, pcLen);
    IOLockUnlock(c->cmdLock);
    (void)nezha_iris_vpu4_set_hwmode_ready(&c->vpuIo, &c->vccIo, c->efuse);

    c->lastBusyUs = nowUs();
    c->pcBusyStreak = 0u;
    c->resumeCount++;
    if (c->resumeCount <= 8u || (c->resumeCount % 16u) == 0u) {
        printf("NEZHA IRIS VPU4: PM resume OK n=%u dt=%llu us ctrl=%#x\n",
               c->resumeCount, (unsigned long long)(c->lastBusyUs - t0), ctrlStatus);
    }
    thread_wakeup((event_t)&c->wakeToken);
    return 0;
}

static int irisEnsurePoweredForOpen(IrisCtx *c)
{
    IOLockLock(c->pwrLock);
    int rc = 0;
    if (!__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE))
        rc = irisRuntimeResumeLocked(c);
    if (rc == 0) {
        __atomic_fetch_add(&c->activeOpens, 1u, __ATOMIC_ACQ_REL);
        c->lastBusyUs = nowUs();
    }
    IOLockUnlock(c->pwrLock);
    return rc;
}

static void irisFinishOpenGuard(IrisCtx *c, bool wakeDispatcher)
{
    IOLockLock(c->pwrLock);
    if (__atomic_load_n(&c->activeOpens, __ATOMIC_ACQUIRE) > 0u)
        __atomic_fetch_sub(&c->activeOpens, 1u, __ATOMIC_ACQ_REL);
    c->lastBusyUs = nowUs();
    IOLockUnlock(c->pwrLock);
    if (wakeDispatcher)
        thread_wakeup((event_t)&c->wakeToken);
}

static void irisMarkSessionClosed(IrisCtx *c)
{
    IOLockLock(c->pwrLock);
    c->lastBusyUs = nowUs();
    c->nextPmTryUs = 0u;
    c->pcBusyStreak = 0u;
    IOLockUnlock(c->pwrLock);
    thread_wakeup((event_t)&c->wakeToken);
}

/* ---------- Decode Session Struct & Worker ---------- */
static void irisSessionWorker(void *param, wait_result_t);
static void irisBootSelftestThread(void *param, wait_result_t);

struct PendingBsNode {
    PendingBsNode *next = nullptr;
    uint64_t frameId = 0u;
    uint32_t annexLen = 0u;
    uint32_t allocBytes = 0u;
    uint32_t drainGen = 0u;
    uint8_t  data[1];
};

constexpr uint32_t kEncBsPoolCount = IRIS_HFI_ENC_BITSTREAM_COUNT;

struct IrisEncBsSlot {
    IrisDmaBuf dma = {};
    bool queued = false;
    bool done = false;
    uint32_t dataOffset = 0u;
    uint32_t dataSize = 0u;
    uint64_t timestamp = 0u;
    uint32_t flags = 0u;
    uint32_t pictureType = 0u;
};

static constexpr size_t kIrisRawPageCapacity = NEZHA_IRIS_OUT_SLOT_SIZE >> 12;

struct IrisEncState {
    NezhaIrisEncConfig cfg = {};
    NezhaIrisEncBufSizes sz = {};
    IrisDmaBuf bufArp = {};
    IrisDmaBuf bufDpb = {};
    IrisDmaBuf rawStaging = {};
    uint64_t *rawPtes = nullptr;
    IrisEncBsSlot bsPool[kEncBsPoolCount];
    uint64_t inRawIova = 0u;
    bool inRawBusy = false;
    bool hasValidConfig = false;
    uint8_t cachedConfig[512];
    uint32_t cachedConfigLen = 0u;
    uint32_t curStride = 0u;
    uint32_t curScanY = 0u;
    bool rawPortStarted = false;
    bool bsPortStarted = false;
    IOLock *opLock = nullptr;
    uint32_t pixLogCount = 0u;
};



} // namespace

struct NezhaIrisDecSession {
    IrisCtx *ctx = nullptr;
    uint32_t sessionId = 0u;
    uint32_t hfiCodec = 0u;
    bool isEncode = false;
    IrisEncState *enc = nullptr;
    uint32_t initW = 0u;
    uint32_t initH = 0u;
    uint32_t dispW = 0u;
    uint32_t dispH = 0u;
    uint32_t codedW = 0u;
    uint32_t codedH = 0u;
    uint32_t nv12Stride = 0u;
    uint32_t outPixelStride = 0u;
    uint32_t nv12ScanY = 0u;
    uint32_t nv12Size = 0u;
    uint32_t fwMinCount = 4u;
    bool zeroCopyMode = false;
    bool is10Bit = false;

    uint8_t *extradata = nullptr;
    uint32_t extradataLen = 0u;
    uint32_t extradataCap = 0u;
    uint8_t nalLenSize = 4u;
    bool needExtradata = true;

    NezhaIrisDecodeCallbacks cbs = {};
    void *cbCtx = nullptr;

    IOLock *lock = nullptr;
    volatile uint32_t waitEv = 0u;
    volatile uint32_t workerEv = 0u;

    NezhaIrisSubcrParams subcr = {};

    /* State flags mutated under `lock` */
    bool openDone = false;
    bool openOk = false;
    bool startInDone = false;
    bool startOutDone = false;
    bool stopInDone = false;
    bool stopOutDone = false;
    bool closeDone = false;
    bool drainAck = false;
    bool drainLast = false;
    bool drainReqPending = false;
    static constexpr uint32_t kMaxDrainReplies = 8u;
    uint64_t drainReplyIds[kMaxDrainReplies] = {};
    uint32_t drainReplyCount = 0u;
    uint64_t drainGraceDeadline = 0u;
    uint64_t drainDeadline = 0u;
    uint32_t drainGen = 0u;
    uint64_t drainTargetSubmitted = 0u;
    uint64_t nextOutReplenishUs = 0u;
    bool pscPending = false;
    bool opscPending = false;
    bool pscLast = false;
    bool inputStarted = false;
    bool outputStarted = false;
    bool rawStartSent = false;
    bool draining = false;
    bool closing = false;
    bool failed = false;
    bool workerExited = false;
    uint32_t lastErr = 0u;

    uint64_t framesSubmitted = 0u;
    uint64_t framesEmitted = 0u;
    uint64_t nextDoneSeq = 0u;
    uint32_t msgLogCount = 0u;
    uint64_t lastEmittedFrameId = 0u;
    bool lastEmittedValid = false;
    uint32_t lastDecodeFlags = 0u;

    /* Buffers */
    IrisInSlot inSlots[kNumInSlots];
    PendingBsNode *pendingBsHead = nullptr;
    PendingBsNode *pendingBsTail = nullptr;
    uint32_t pendingBsCount = 0u;
    IrisDmaBuf bufPersist;
    IrisDmaBuf bufBin;
    IrisDmaBuf bufComv;
    IrisDmaBuf bufNonComv;
    IrisDmaBuf bufLine;
    IrisDmaBuf bufPartial;
    static constexpr uint32_t kMaxPendingFree = 16u;
    IrisDmaBuf pendingFree[kMaxPendingFree];
    IrisDmaBuf dpbBufs[kMaxDpbSlots];
    uint32_t numDpbBufs = 0u;
    IrisOutSlot outSlots[kMaxOutSlots];
    uint32_t numOutSlots = 0u;
    void (*selftestPixelCb)(void *ctx, const uint8_t *nv12, uint32_t dispW, uint32_t dispH,
                            uint32_t stride, uint32_t scanY) = nullptr;
};

namespace {

static void drainDebugQueue(IrisCtx *c, bool logAll)
{
    if (!c) return;
    uint8_t dbgBuf[512];
    uint32_t dumped = 0u;
    for (unsigned n = 0; n < 32u; ++n) {
        int got = nezha_iris_hfi_queue_pop(&c->hfi, IRIS_HFI_Q_DBG, dbgBuf, sizeof(dbgBuf));
        if (got <= (int)sizeof(IrisHfiDebugHeader)) break;
        IrisHfiDebugHeader hdr;
        memcpy(&hdr, dbgBuf, sizeof(hdr));
        uint32_t msgLen = (uint32_t)got - (uint32_t)sizeof(IrisHfiDebugHeader);
        if (msgLen == 0u) continue;
        const bool isErr = (hdr.debug_level & (IRIS_HFI_DEBUG_LOG_ERROR | IRIS_HFI_DEBUG_LOG_FATAL)) != 0u;
        const bool allow = isErr ? (c->dbgLogCount < 256u) : (logAll && dumped < 24u);
        if (allow) {
            dumped++;
            const uint8_t *src = dbgBuf + sizeof(IrisHfiDebugHeader);
            while (msgLen > 0u && (*src == '\n' || *src == '\r')) {
                src++;
                msgLen--;
            }
            char line[256];
            uint32_t copyLen = msgLen < (sizeof(line) - 1u) ? msgLen : (sizeof(line) - 1u);
            memcpy(line, src, copyLen);
            line[copyLen] = '\0';
            while (copyLen > 0u && (line[copyLen - 1u] == '\n' || line[copyLen - 1u] == '\r'))
                line[--copyLen] = '\0';
            if (copyLen > 0u) {
                c->dbgLogCount++;
                printf("NEZHA IRIS VPU4 FW[lvl=%#x]: %s\n", hdr.debug_level, line);
            }
        }
    }
}

static void irisDumpHwState(IrisCtx *c, const char *tag)
{
    if (!c) return;
    drainDebugQueue(c, true);
    uint32_t ctrl = 0u, intrSt = 0u, intrMask = 0u, tzCpu = 0u, vidle = 0u, pwrSt = 0u;
    (void)c->iris.rd32(IRIS_CPU_CS_CTRL_STATUS, &ctrl);
    (void)c->iris.rd32(IRIS_WRAPPER_INTR_STATUS, &intrSt);
    (void)c->iris.rd32(IRIS_WRAPPER_INTR_MASK, &intrMask);
    (void)c->iris.rd32(IRIS_WRAPPER_TZ_CPU_STATUS, &tzCpu);
    (void)c->iris.rd32(IRIS_VCODEC_SS_IDLE_STATUSN, &vidle);
    (void)c->iris.rd32(IRIS_WRAPPER_CORE_PWR_STATUS, &pwrSt);
    uint32_t nocVld = 0u, nl0 = 0u, nh0 = 0u, nl1 = 0u, nh1 = 0u, nl2 = 0u, nh2 = 0u;
    (void)c->iris.rd32(IRIS_NOC_ERL_ERRVLD_LOW, &nocVld);
    (void)c->iris.rd32(IRIS_NOC_ERL_ERRLOG0_LOW, &nl0);
    (void)c->iris.rd32(IRIS_NOC_ERL_ERRLOG0_HIGH, &nh0);
    (void)c->iris.rd32(IRIS_NOC_ERL_ERRLOG1_LOW, &nl1);
    (void)c->iris.rd32(IRIS_NOC_ERL_ERRLOG1_HIGH, &nh1);
    (void)c->iris.rd32(IRIS_NOC_ERL_ERRLOG2_LOW, &nl2);
    (void)c->iris.rd32(IRIS_NOC_ERL_ERRLOG2_HIGH, &nh2);
    uint32_t gMvs0c = 0u, gMvs0 = 0u, gVpp0 = 0u, gVpp1 = 0u;
    (void)c->videocc.rd32(VIDEO_CC_MVS0C_GDSCR, &gMvs0c);
    (void)c->videocc.rd32(VIDEO_CC_MVS0_GDSCR, &gMvs0);
    (void)c->videocc.rd32(VIDEO_CC_MVS0_VPP0_GDSCR, &gVpp0);
    (void)c->videocc.rd32(VIDEO_CC_MVS0_VPP1_GDSCR, &gVpp1);
    uint64_t cbFar = 0u;
    uint32_t cbFsr = nezha_iris_smmu_fault_status(&cbFar);
    char sfr[160] = {};
    nezha_iris_hfi_read_sfr(&c->hfi, sfr, sizeof(sfr));
    printf("NEZHA IRIS VPU4: DUMP[%s] ctrl=%#x idle=%#x pwr=%#x intr=%#x mask=%#x tz=%#x irqs=%u fsr=%#x far=%#llx sfr='%s'\n",
           tag ? tag : "?", ctrl, vidle, pwrSt, intrSt, intrMask, tzCpu, c->irqCount, cbFsr, (unsigned long long)cbFar, sfr);
    uint32_t lpiMvp = 0u, lpiCpu = 0u, lpiCtl = 0u;
    (void)c->iris.rd32(IRIS_AON_MVP_NOC_LPI_CONTROL, &lpiMvp);
    (void)c->iris.rd32(IRIS_WRAPPER_CPU_NOC_LPI_CTL, &lpiCpu);
    (void)c->iris.rd32(IRIS_AON_MVP_CTL_NOC_LPI_CTL, &lpiCtl);
    printf("NEZHA IRIS VPU4: DUMP[%s] gdsc(mvs0c=%#x mvs0=%#x vpp0=%#x vpp1=%#x) lpi(mvp=%#x cpu=%#x ctl=%#x) noc(vld=%#x e0=%#x/%#x e1=%#x/%#x e2=%#x/%#x)\n",
           tag ? tag : "?", gMvs0c, gMvs0, gVpp0, gVpp1, lpiMvp, lpiCpu, lpiCtl, nocVld, nl0, nh0, nl1, nh1, nl2, nh2);
}

static bool waitFlag(NezhaIrisDecSession *s, const bool *flag, uint32_t timeoutMs)
{
    const uint64_t deadline = nowUs() + (uint64_t)timeoutMs * 1000ULL;
    IOLockLock(s->lock);
    while (!*flag && !s->failed && !s->closing && nowUs() < deadline) {
        assert_wait_timeout((event_t)&s->waitEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
        IOLockUnlock(s->lock);
        thread_block(THREAD_CONTINUE_NULL);
        IOLockLock(s->lock);
    }
    const bool ok = *flag && !s->failed;
    IOLockUnlock(s->lock);
    return ok;
}

static void dispatchSessionMsg(IrisCtx *c, const void *msgBuf, uint32_t msgBytes)
{
    if (msgBytes < sizeof(IrisHfiHeader)) return;
    IrisHfiHeader hdr;
    memcpy(&hdr, msgBuf, sizeof(hdr));
    if (hdr.session_id == 0u) {
        NezhaIrisInitResp sysResp = {};
        nezha_iris_hfi_parse_msg(msgBuf, msgBytes, &sysResp);
        if (sysResp.sys_error) {
            printf("NEZHA IRIS VPU4: runtime SYS_ERROR type=0x%08x flags=0x%x\n",
                   sysResp.err_type, sysResp.err_flags);
            irisDumpHwState(c, "sys_error");
        }
        return;
    }

    IOLockLock(c->sessTblLock);
    NezhaIrisDecSession *s = nullptr;
    for (uint32_t i = 0; i < kMaxSessions; ++i) {
        if (c->sessions[i] && c->sessions[i]->sessionId == hdr.session_id) {
            s = c->sessions[i];
            break;
        }
    }
    if (!s) {
        IOLockUnlock(c->sessTblLock);
        return;
    }
    IOLockLock(s->lock);
    IOLockUnlock(c->sessTblLock);

    NezhaIrisSessEvents ev;
    nezha_iris_hfi_parse_sess_msg(msgBuf, msgBytes, &s->subcr, &ev);

    bool needNoOutDbg = false;
    if (ev.sess_error || ev.got_no_output || ev.got_data_corrupt) {
        s->msgLogCount++;
        if ((ev.sess_error || ev.got_no_output) && s->msgLogCount <= 4u)
            needNoOutDbg = true;
        if (s->msgLogCount <= 16u) {
            printf("NEZHA IRIS VPU4: MSGQ#%u sid=%u err=%u(0x%x) noout=%u corr=%u bufs=%u(t0=%u,sz0=%u,f0=0x%x)\n",
                   s->msgLogCount, s->sessionId, ev.sess_error, ev.err_type,
                   ev.got_no_output, ev.got_data_corrupt, ev.num_bufs,
                   ev.num_bufs ? ev.bufs[0].type : 0u,
                   ev.num_bufs ? ev.bufs[0].data_size : 0u,
                   ev.num_bufs ? ev.bufs[0].flags : 0u);
        }
    }

    if (ev.sess_error) {
        s->failed = true;
        s->lastErr = ev.err_type;
        uint32_t cbFsr = 0u;
        { uint64_t cbFar_ = 0u; cbFsr = nezha_iris_smmu_fault_status(&cbFar_); (void)cbFar_; }
        char sfr[128];
        nezha_iris_hfi_read_sfr(&c->hfi, sfr, sizeof(sfr));
        printf("NEZHA IRIS VPU4: sid=%u SESS_ERROR type=0x%08x flags=0x%x cb_fsr=0x%08x sfr='%s'\n",
               s->sessionId, ev.err_type, ev.err_flags, cbFsr, sfr);
    }
    if (ev.got_open) { s->openDone = true; s->openOk = ev.open_ok != 0u; }
    if (ev.got_start_in) { s->startInDone = true; if (!ev.start_ok) s->failed = true; }
    if (ev.got_start_out) { s->startOutDone = true; if (!ev.start_ok) s->failed = true; }
    if (ev.got_stop_in) s->stopInDone = true;
    if (ev.got_stop_out) s->stopOutDone = true;
    if (ev.got_close) s->closeDone = true;
    if (ev.got_drain) s->drainAck = true;
    if (ev.got_drain_last) s->drainLast = true;
    if (ev.got_psc_last) s->pscLast = true;
    if (ev.got_psc) {
        if (s->outputStarted) {
            printf("NEZHA IRIS VPU4: sid=%u post-start PSC res=0x%x fwMin=%u poc=%u\n",
                   s->sessionId, s->subcr.bitstream_resolution, s->subcr.fw_min_count, s->subcr.pic_order_cnt);
        }
        s->pscPending = true;
    }
    if (ev.got_opsc) {
        printf("NEZHA IRIS VPU4: sid=%u OPSC(PORT_RAW) res=0x%x fwMin=%u poc=%u\n",
               s->sessionId, s->subcr.bitstream_resolution, s->subcr.fw_min_count, s->subcr.pic_order_cnt);
        s->opscPending = true;
    }

    if (s->isEncode && s->enc) {
        IrisEncState *es = s->enc;
        for (uint32_t i = 0; i < ev.num_bufs; ++i) {
            const IrisHfiBuffer &b = ev.bufs[i];
            if (b.type == IRIS_HFI_BUF_RAW) {
                if (es->inRawBusy && es->inRawIova == b.base_address)
                    es->inRawBusy = false;
            } else if (b.type == IRIS_HFI_BUF_BITSTREAM) {
                if (b.flags & IRIS_HFI_BUF_FW_LAST) s->drainLast = true;
                for (uint32_t k = 0; k < kEncBsPoolCount; ++k) {
                    if (es->bsPool[k].dma.desc && es->bsPool[k].queued &&
                        es->bsPool[k].dma.iova == b.base_address) {
                        es->bsPool[k].queued = false;
                        es->bsPool[k].done = true;
                        es->bsPool[k].dataOffset = b.data_offset;
                        es->bsPool[k].dataSize = b.data_size;
                        es->bsPool[k].timestamp = b.timestamp;
                        es->bsPool[k].flags = b.flags;
                        es->bsPool[k].pictureType = ev.picture_type;
                        break;
                    }
                }
            } else {
                IrisDmaBuf *cand = nullptr;
                if (b.type == IRIS_HFI_BUF_ARP && es->bufArp.iova == b.base_address) cand = &es->bufArp;
                else if (b.type == IRIS_HFI_BUF_BIN && s->bufBin.iova == b.base_address) cand = &s->bufBin;
                else if (b.type == IRIS_HFI_BUF_COMV && s->bufComv.iova == b.base_address) cand = &s->bufComv;
                else if (b.type == IRIS_HFI_BUF_NON_COMV && s->bufNonComv.iova == b.base_address) cand = &s->bufNonComv;
                else if (b.type == IRIS_HFI_BUF_LINE && s->bufLine.iova == b.base_address) cand = &s->bufLine;
                else if (b.type == IRIS_HFI_BUF_DPB && es->bufDpb.iova == b.base_address) cand = &es->bufDpb;
                if (cand) {
                    cand->queued = false;
                    cand->releaseDone = true;
                }
            }
        }
    } else {
        for (uint32_t i = 0; i < ev.num_bufs; ++i) {
            const IrisHfiBuffer &b = ev.bufs[i];
            if (b.type == IRIS_HFI_BUF_BITSTREAM) {
                for (uint32_t k = 0; k < kNumInSlots; ++k) {
                    if (s->inSlots[k].dma.iova == b.base_address) {
                        s->inSlots[k].inUse = false;
                        break;
                    }
                }
            } else if (b.type == IRIS_HFI_BUF_RAW) {
                if (b.flags & IRIS_HFI_BUF_FW_LAST) s->drainLast = true;
                if (b.flags & IRIS_HFI_BUF_FW_PSC_LAST) s->pscLast = true;
                for (uint32_t k = 0; k < s->numOutSlots; ++k) {
                    if (s->outSlots[k].active && s->outSlots[k].queued &&
                        s->outSlots[k].iova == b.base_address) {
                        s->outSlots[k].queued = false;
                        s->outSlots[k].doneDataSize = b.data_size;
                        s->outSlots[k].doneTimestamp = b.timestamp;
                        s->outSlots[k].doneFlags = b.flags;
                        s->outSlots[k].doneSeq = ++s->nextDoneSeq;
                        s->outSlots[k].readyToEmit = true;
                        break;
                    }
                }
            } else {
                IrisDmaBuf *cand = nullptr;
                if (b.type == IRIS_HFI_BUF_BIN && s->bufBin.iova == b.base_address) cand = &s->bufBin;
                else if (b.type == IRIS_HFI_BUF_COMV && s->bufComv.iova == b.base_address) cand = &s->bufComv;
                else if (b.type == IRIS_HFI_BUF_NON_COMV && s->bufNonComv.iova == b.base_address) cand = &s->bufNonComv;
                else if (b.type == IRIS_HFI_BUF_LINE && s->bufLine.iova == b.base_address) cand = &s->bufLine;
                else if (b.type == IRIS_HFI_BUF_PARTIAL && s->bufPartial.iova == b.base_address) cand = &s->bufPartial;
                else if (b.type == IRIS_HFI_BUF_PERSIST && s->bufPersist.iova == b.base_address) cand = &s->bufPersist;
                else if (b.type == IRIS_HFI_BUF_DPB) {
                    for (uint32_t k = 0; k < s->numDpbBufs; ++k) {
                        if (s->dpbBufs[k].iova == b.base_address) { cand = &s->dpbBufs[k]; break; }
                    }
                }
                if (!cand) {
                    for (uint32_t k = 0; k < NezhaIrisDecSession::kMaxPendingFree; ++k) {
                        if (s->pendingFree[k].desc && s->pendingFree[k].iova == b.base_address) {
                            cand = &s->pendingFree[k];
                            break;
                        }
                    }
                }
                if (cand) {
                    cand->queued = false;
                    cand->releaseDone = true;
                }
            }
        }
    }

    thread_wakeup((event_t)&s->waitEv);
    thread_wakeup((event_t)&s->workerEv);
    IOLockUnlock(s->lock);
    if (needNoOutDbg)
        drainDebugQueue(c, true);
}

static int queueInternalBuf(NezhaIrisDecSession *s, uint32_t hfiType, uint32_t port,
                            uint32_t index, IrisDmaBuf *b)
{
    if (!b->desc || b->queued) return 0;
    IrisHfiBuffer hb;
    memset(&hb, 0, sizeof(hb));
    hb.type = hfiType;
    hb.index = index;
    hb.base_address = b->iova;
    hb.buffer_size = b->reqBytes;
    hb.flags = irisBufCbFlag(hfiType);
    int rc = irisSendBuffer(s->ctx, s->sessionId, port, IRIS_HFI_HOST_INTR_REQ, &hb);
    if (rc == 0) {
        b->queued = true;
        b->releaseDone = false;
    }
    return rc;
}

static void releaseInternalBufIfNeeded(NezhaIrisDecSession *s, uint32_t hfiType, uint32_t port,
                                       uint32_t index, IrisDmaBuf *b)
{
    if (!b->desc) return;
    if (b->queued && !s->failed) {
        IrisHfiBuffer hb;
        memset(&hb, 0, sizeof(hb));
        hb.type = hfiType;
        hb.index = index;
        hb.base_address = b->iova;
        hb.buffer_size = b->reqBytes;
        hb.flags = irisBufCbFlag(hfiType) | IRIS_HFI_BUF_HOST_RELEASE;
        /* Match Linux iris_release_internal_buffers: send RELEASE non-blocking and defer DMA free
         * until firmware returns RELEASE_DONE (after RESUME on PSC) or session teardown! */
        (void)irisSendBuffer(s->ctx, s->sessionId, port,
                             IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ, &hb);
        IOLockLock(s->lock);
        bool stashed = false;
        for (uint32_t k = 0; k < NezhaIrisDecSession::kMaxPendingFree; ++k) {
            if (!s->pendingFree[k].desc) {
                s->pendingFree[k] = *b;
                s->pendingFree[k].releaseDone = false;
                stashed = true;
                break;
            }
        }
        IOLockUnlock(s->lock);
        if (stashed) {
            memset(b, 0, sizeof(*b));
            return;
        }
    }
    irisFreeIntBuf(s->ctx, b);
}

static int ensureInputInternalBufs(NezhaIrisDecSession *s, uint32_t w, uint32_t h, uint32_t fwMin,
                                   bool forceRequeue = false, bool stageAfter = false)
{
    /* Match Xiaomi SM8850 msm_vidc_buffer_iris4.c:70-85:
     * AV1 requires fwMin + 7 (<=4K) or fwMin + 3 (>4K); AVC/HEVC use fwMin. */
    const uint32_t comvCount = (s->hfiCodec == IRIS_HFI_CODEC_DEC_AV1)
        ? ((w > 4096u || h > 2176u) ? (fwMin + 3u) : (fwMin + 7u))
        : fwMin;
    NezhaIrisVpuBufSizes sz;
    nezha_iris_vpu40_buf_sizes_ex(s->hfiCodec, w, h, comvCount, s->is10Bit ? 1 : 0, 0, &sz);

    const uint32_t mbCount = ((w + 15u) / 16u) * ((h + 15u) / 16u);
    const uint32_t stage = (w < 1280u && h < 720u && mbCount < 3680u) ? 1u : 2u;
    int rc = 0;

    if (!stageAfter) {
        /* Initial streamon_input: send STAGE/PIPE before queuing PERSIST/internal buffers. */
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_STAGE,
                             IRIS_HFI_PORT_NONE, IRIS_HFI_PAYLOAD_U32, stage);
        if (!rc)
            rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_PIPE,
                                 IRIS_HFI_PORT_NONE, IRIS_HFI_PAYLOAD_U32, NEZHA_IRIS_NUM_VPP_PIPES);
        if (rc) return rc;
    }

    if (!s->bufPersist.desc) {
        rc = irisAllocIntBuf(s->ctx, sz.persist, &s->bufPersist, false);
        if (rc) return rc;
        rc = queueInternalBuf(s, IRIS_HFI_BUF_PERSIST, IRIS_HFI_PORT_NONE, 0u, &s->bufPersist);
        if (rc) return rc;
    }

    struct IntBufSpec {
        IrisDmaBuf *buf;
        uint32_t hfiType;
        uint32_t wantBytes;
        bool isComv;
        bool needUpdate;
    } specs[5] = {
        { &s->bufBin,     IRIS_HFI_BUF_BIN,      sz.bin,      false, false },
        { &s->bufComv,    IRIS_HFI_BUF_COMV,     sz.comv,     true,  false },
        { &s->bufNonComv, IRIS_HFI_BUF_NON_COMV, sz.non_comv, false, false },
        { &s->bufLine,    IRIS_HFI_BUF_LINE,     sz.line,     false, false },
        { &s->bufPartial, IRIS_HFI_BUF_PARTIAL,  sz.partial,  false, false },
    };

    /* Phase 1: release stale (or on PSC/ABR reconfig, ALL — matching Linux iris_vdec_streamon_output /
     * QcomIris IrisSession.c:858-862) input internal buffers; deferred free reaps on RELEASE_DONE.
     * Buffers with wantBytes == 0 (e.g. VP9 COMV/NON_COMV, AV1 NON_COMV, non-AV1 PARTIAL) are skipped. */
    for (unsigned i = 0; i < 5u; ++i) {
        IrisDmaBuf *b = specs[i].buf;
        if (specs[i].wantBytes == 0u) {
            if (b->desc)
                releaseInternalBufIfNeeded(s, specs[i].hfiType, IRIS_HFI_PORT_BITSTREAM, 0u, b);
            specs[i].needUpdate = false;
            continue;
        }
        specs[i].needUpdate = forceRequeue || !b->desc || b->reqBytes != specs[i].wantBytes || !b->queued;
        if (specs[i].needUpdate && b->desc)
            releaseInternalBufIfNeeded(s, specs[i].hfiType, IRIS_HFI_PORT_BITSTREAM, 0u, b);
    }

    /* Phase 2: allocate and queue updated internal buffers (COMV_BUFFER_COUNT before COMV). */
    for (unsigned i = 0; !rc && i < 5u; ++i) {
        if (!specs[i].needUpdate || specs[i].wantBytes == 0u) continue;
        rc = irisAllocIntBuf(s->ctx, specs[i].wantBytes, specs[i].buf, false);
        if (rc) break;
        if (specs[i].isComv) {
            rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_COMV_BUFFER_COUNT,
                                 IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, comvCount);
            if (rc) break;
        }
        rc = queueInternalBuf(s, specs[i].hfiType, IRIS_HFI_PORT_BITSTREAM, 0u, specs[i].buf);
    }

    if (!rc && stageAfter) {
        /* First PSC / DRC (QcomIris IrisSession.c:861-862): STAGE & PIPE AFTER re-queuing internal bufs. */
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_STAGE,
                             IRIS_HFI_PORT_NONE, IRIS_HFI_PAYLOAD_U32, stage);
        if (!rc)
            rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_PIPE,
                                 IRIS_HFI_PORT_NONE, IRIS_HFI_PAYLOAD_U32, NEZHA_IRIS_NUM_VPP_PIPES);
    }
    return rc;
}

static bool surfaceMatchesZeroCopy(const NezhaIrisOutputSurface &sf, uint32_t w, uint32_t h,
                                   bool is10Bit,
                                   uint32_t *outStride, uint32_t *outPixelStride,
                                   uint32_t *outScanY, uint32_t *outSize)
{
    if (!sf.surface || !sf.mem_desc) return false;
    return nezha_iris_surface_matches_zc(
        sf.planes, sf.p0_offset, sf.p0_stride, sf.p1_offset, sf.p1_stride, sf.total_bytes,
        w, h, is10Bit ? 1 : 0, outStride, outPixelStride, outScanY, outSize) != 0;
}

static uint64_t irisActiveFlushSpan(const NezhaIrisOutputSurface &sf, uint32_t activeSize)
{
    const uint64_t span = sf.p0_offset + (uint64_t)activeSize;
    return (activeSize > 0u && span <= sf.total_bytes) ? span : sf.total_bytes;
}

static int prepareAndQueueOutSlot(NezhaIrisDecSession *s, uint32_t idx, const NezhaIrisOutputSurface &sf)
{
    IrisOutSlot &os = s->outSlots[idx];
    os.surf = sf;
    os.active = true;
    os.queued = false;
    os.readyToEmit = false;
    os.zeroCopy = s->zeroCopyMode;

    if (os.zeroCopy) {
        auto *mem = static_cast<IOMemoryDescriptor *>(sf.mem_desc);
        if (!s->selftestPixelCb)
            (void)native_legacy_surface_lock(static_cast<OSObject *>(sf.surface), 0u);
        if (mem->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            if (!s->selftestPixelCb)
                (void)native_legacy_surface_unlock(static_cast<OSObject *>(sf.surface), 0u);
            os.active = false;
            return -12;
        }
        if (s->ctx->zcFlushMode < 3u)
            flushMemDescDcache(mem, irisActiveFlushSpan(sf, s->nv12Size));
        int rc = irisMapOutSlot(s->ctx, mem, sf.total_bytes, &os.cbSlot, &os.iova, &os.cbPages);
        if (rc) {
            mem->complete(kIODirectionInOut);
            if (!s->selftestPixelCb)
                (void)native_legacy_surface_unlock(static_cast<OSObject *>(sf.surface), 0u);
            os.active = false;
            return rc;
        }
        os.iova += sf.p0_offset;
        os.bufSize = s->nv12Size;
    } else {
        if (!os.staging.desc || os.staging.reqBytes < s->nv12Size) {
            if (os.staging.desc) irisFreeIntBuf(s->ctx, &os.staging);
            int rc = irisAllocIntBuf(s->ctx, s->nv12Size, &os.staging);
            if (rc) { os.active = false; return rc; }
        }
        os.iova = os.staging.iova;
        os.bufSize = s->nv12Size;
    }

    IrisHfiBuffer hb;
    memset(&hb, 0, sizeof(hb));
    hb.type = IRIS_HFI_BUF_RAW;
    hb.index = idx;
    hb.base_address = os.iova;
    hb.buffer_size = os.bufSize;
    hb.flags = irisBufCbFlag(IRIS_HFI_BUF_RAW);
    IOLockLock(s->lock);
    os.queued = true;
    IOLockUnlock(s->lock);
    int rc = irisSendBuffer(s->ctx, s->sessionId, IRIS_HFI_PORT_RAW, IRIS_HFI_HOST_INTR_REQ, &hb);
    if (rc) {
        IOLockLock(s->lock);
        os.queued = false;
        IOLockUnlock(s->lock);
        if (os.zeroCopy) {
            irisUnmapOutSlot(s->ctx, os.cbSlot, os.cbPages);
            static_cast<IOMemoryDescriptor *>(sf.mem_desc)->complete(kIODirectionInOut);
            if (!s->selftestPixelCb)
                (void)native_legacy_surface_unlock(static_cast<OSObject *>(sf.surface), 0u);
        }
        os.active = false;
    }
    return rc;
}

static void copyNv12StagingToSurface(const IrisOutSlot &os, uint32_t dispW, uint32_t dispH,
                                     uint32_t srcStride, uint32_t srcScanY, bool is10Bit)
{
    if (!os.staging.va || !os.surf.mem_desc || !os.surf.surface) return;
    dcacheInvalRange(os.staging.va, os.staging.allocBytes);
    auto *mem = static_cast<IOMemoryDescriptor *>(os.surf.mem_desc);
    (void)native_legacy_surface_lock(static_cast<OSObject *>(os.surf.surface), 0u);
    if (mem->prepare(kIODirectionInOut) == kIOReturnSuccess) {
        IOMemoryMap *map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
        if (map) {
            auto *dst = reinterpret_cast<uint8_t *>(map->getVirtualAddress());
            const uint32_t rowBytes = dispW * (is10Bit ? 2u : 1u);
            const uint32_t copyW = (rowBytes <= srcStride && rowBytes <= os.surf.p0_stride) ? rowBytes : (uint32_t)os.surf.p0_stride;
            for (uint32_t y = 0; y < dispH; ++y) {
                const uint64_t dOff = os.surf.p0_offset + (uint64_t)y * os.surf.p0_stride;
                if (dOff + copyW <= os.surf.total_bytes)
                    memcpy(dst + dOff, os.staging.va + (size_t)y * srcStride, copyW);
            }
            const uint32_t uvH = (dispH + 1u) >> 1;
            const uint8_t *srcUv = os.staging.va + (size_t)srcStride * srcScanY;
            for (uint32_t y = 0; y < uvH; ++y) {
                const uint64_t dOff = os.surf.p1_offset + (uint64_t)y * os.surf.p1_stride;
                if (dOff + copyW <= os.surf.total_bytes)
                    memcpy(dst + dOff, srcUv + (size_t)y * srcStride, copyW);
            }
            map->release();
        }
        flushMemDescDcache(mem, os.surf.total_bytes);
        mem->complete(kIODirectionInOut);
    }
    (void)native_legacy_surface_unlock(static_cast<OSObject *>(os.surf.surface), 0u);
}

static void releaseAllOutputSlotsAndDpbs(NezhaIrisDecSession *s)
{
    IrisCtx *c = s->ctx;
    uint8_t uuids[kMaxOutSlots * 16u];
    void *surfs[kMaxOutSlots];
    uint32_t dcnt = 0u;
    for (uint32_t i = 0u; i < kMaxOutSlots; ++i) {
        IOLockLock(s->lock);
        IrisOutSlot &os = s->outSlots[i];
        const bool wasActive = os.active;
        const bool zc = os.zeroCopy;
        const uint32_t cbSlot = os.cbSlot;
        const uint32_t cbPages = os.cbPages;
        const NezhaIrisOutputSurface sf = os.surf;
        os.active = false;
        os.queued = false;
        os.readyToEmit = false;
        os.surf = {};
        IOLockUnlock(s->lock);
        if (wasActive) {
            if (zc && c) {
                irisUnmapOutSlot(c, cbSlot, cbPages);
                if (sf.mem_desc)
                    static_cast<IOMemoryDescriptor *>(sf.mem_desc)->complete(kIODirectionInOut);
                if (sf.surface && !s->selftestPixelCb)
                    (void)native_legacy_surface_unlock(static_cast<OSObject *>(sf.surface), 0u);
            }
            if (sf.surface && dcnt < kMaxOutSlots) {
                memcpy(uuids + dcnt * 16u, sf.uuid, 16u);
                surfs[dcnt++] = sf.surface;
            }
        }
        if (os.staging.desc && c)
            irisFreeIntBuf(c, &os.staging);
    }
    if (dcnt > 0u && s->cbs.discard_outputs)
        s->cbs.discard_outputs(s->cbCtx, uuids, dcnt, surfs);

    if (c) {
        for (uint32_t i = 0u; i < s->numDpbBufs; ++i)
            irisFreeIntBuf(c, &s->dpbBufs[i]);
    }
    s->numDpbBufs = 0u;
    s->numOutSlots = 0u;
}

static int configureAndStartOutputPort(NezhaIrisDecSession *s, const NezhaIrisSubcrParams &sp,
                                       const NezhaIrisPscPlan &plan, bool isAbrReconfig)
{
    const bool is10Bit = (plan.is_10bit != 0u);
    s->is10Bit = is10Bit;
    s->codedW = plan.coded_w;
    s->codedH = plan.coded_h;
    s->dispW  = plan.disp_w;
    s->dispH  = plan.disp_h;
    s->fwMinCount = plan.fw_min;

    NezhaIrisVpuBufSizes sz;
    nezha_iris_vpu40_buf_sizes_ex(s->hfiCodec, s->codedW, s->codedH, plan.fw_min, is10Bit ? 1 : 0, 0, &sz);

    /* Acquire guest IOSurfaces via 'Dbuf' to inspect exact plane layout before PORT_RAW config. */
    uint32_t wantOut = plan.fw_min + 2u;
    if (wantOut < 6u) wantOut = 6u;
    if (wantOut > kMaxOutSlots) wantOut = kMaxOutSlots;
    NezhaIrisOutputSurface initialSurfs[kMaxOutSlots];
    uint32_t gotOut = 0u;
    for (uint32_t i = 0; i < wantOut; ++i) {
        memset(&initialSurfs[i], 0, sizeof(initialSurfs[i]));
        if (s->cbs.alloc_output(s->cbCtx, 0u, &initialSurfs[i]) != 0)
            break;
        gotOut++;
    }
    if (gotOut < 2u) {
        printf("NEZHA IRIS VPU4: sid=%u %s alloc_output failed got=%u\n",
               s->sessionId, isAbrReconfig ? "ABR-PSC" : "PSC", gotOut);
        for (uint32_t i = 0; i < gotOut; ++i)
            s->cbs.discard_outputs(s->cbCtx, initialSurfs[i].uuid, 1u, &initialSurfs[i].surface);
        return -12;
    }

    uint32_t zStr = 0u, zPixStr = 0u, zScan = 0u, zSize = 0u;
    if (s->ctx->zcEnabled && surfaceMatchesZeroCopy(initialSurfs[0], s->codedW, s->codedH, is10Bit, &zStr, &zPixStr, &zScan, &zSize)) {
        s->zeroCopyMode = true;
        s->nv12Stride = zStr;
        s->outPixelStride = zPixStr;
        s->nv12ScanY  = zScan;
        s->nv12Size   = zSize;
    } else {
        s->zeroCopyMode = false;
        s->nv12Stride = is10Bit ? sz.p010_stride : sz.nv12_stride;
        s->outPixelStride = is10Bit ? sz.p010_pixel_stride : sz.nv12_stride;
        s->nv12ScanY  = is10Bit ? sz.p010_scan_y : sz.nv12_scan_y;
        s->nv12Size   = is10Bit ? sz.p010_size : sz.nv12_size;
    }

    printf("NEZHA IRIS VPU4: sid=%u %s %ux%u (disp %ux%u) bd=%u fwMin=%u(raw=%u) dpb=%u out=%u zc=%u str=%u(pix=%u) scY=%u prof=%u lvl=%u poc=%u cod=%u\n",
           s->sessionId, isAbrReconfig ? "ABR-PSC" : "PSC",
           s->codedW, s->codedH, s->dispW, s->dispH, is10Bit ? 10u : 8u,
           plan.fw_min, sp.fw_min_count, plan.dpb_count, gotOut,
           s->zeroCopyMode ? 1u : 0u, s->nv12Stride, s->outPixelStride, s->nv12ScanY,
           sp.profile, sp.level, sp.pic_order_cnt, sp.coded_frames);

    /* 1. PORT_RAW config params: OPB_ENABLE=1, NV12 or P010, LINEAR_STRIDE_SCANLINE.
     * (DECODE_ORDER_OUTPUT belongs on PORT_BITSTREAM before PORT_BITSTREAM START in dec_open!) */
    const uint32_t outFmt = is10Bit ? IRIS_HFI_COLOR_FMT_P010 : IRIS_HFI_COLOR_FMT_NV12;
    int rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_OPB_ENABLE,
                             IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, 1u);
    if (!rc)
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_COLOR_FORMAT,
                             IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32_ENUM, outFmt);
    if (!rc) {
        const uint32_t yPacked  = (s->outPixelStride << 16) | s->nv12ScanY;
        const uint32_t uvPacked = (s->outPixelStride << 16) | (s->nv12ScanY / 2u);
        rc = irisSendPropU64(s->ctx, s->sessionId, IRIS_HFI_PROP_LINEAR_STRIDE_SCAN,
                             IRIS_HFI_PORT_RAW, yPacked, uvPacked);
    }

    /* 2. Allocate QC08C (8-bit) or QC10C (10-bit) UBWC DPB buffers (queued AFTER PORT_RAW START).
     * Match Linux iris_vpu_dpb_count: AV1 always requires 11 DPB buffers on VPU40. */
    s->numDpbBufs = 0u;
    for (uint32_t i = 0; !rc && i < plan.dpb_count; ++i) {
        rc = irisAllocIntBuf(s->ctx, sz.dpb, &s->dpbBufs[i], false);
        if (!rc) s->numDpbBufs++;
    }

    /* 3. Match Linux iris_vdec_streamon_output / QcomIris IrisSession.c:856-875 exact order:
     * unconditionally release & re-queue BIN/COMV/NON_COMV/LINE/PARTIAL at stream's (codedW, codedH, fwMin),
     * send STAGE & PIPE after, then RESUME(PORT_BITSTREAM, SETTINGS_CHANGE) BEFORE START(PORT_RAW)! */
    if (!rc) rc = ensureInputInternalBufs(s, s->codedW, s->codedH, plan.fw_min, true, true);
    if (!rc) {
        const uint32_t resumePay = IRIS_HFI_CMD_SETTINGS_CHANGE;
        rc = irisSendSessCmd(s->ctx, s->sessionId, IRIS_HFI_CMD_RESUME,
                             IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                             IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32,
                             &resumePay, sizeof(resumePay));
    }

    /* 4. Subscribe PSC on PORT_RAW + echo src_subcr_params + subscribe PROP + START PORT_RAW */
    if (!rc) rc = irisSendSubscribePsc(s->ctx, s->sessionId, s->hfiCodec, IRIS_HFI_PORT_RAW);
    if (!rc) rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_BITSTREAM_RES, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.bitstream_resolution);
    if (!rc) rc = irisSendPropU64(s->ctx, s->sessionId, IRIS_HFI_PROP_CROP_OFFSETS, IRIS_HFI_PORT_RAW, sp.crop_offsets[0], sp.crop_offsets[1]);
    if (!rc && s->hfiCodec == IRIS_HFI_CODEC_DEC_AVC)
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_CODED_FRAMES, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.coded_frames);
    if (!rc && s->hfiCodec != IRIS_HFI_CODEC_DEC_AVC)
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_BIT_DEPTH, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.bit_depth ? sp.bit_depth : IRIS_HFI_BIT_DEPTH_8);
    if (!rc) rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_BUF_FW_MIN_OUT_CNT, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, plan.fw_min);
    if (!rc && s->hfiCodec == IRIS_HFI_CODEC_DEC_AVC)
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_PIC_ORDER_CNT_TYPE, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.pic_order_cnt);
    if (!rc) rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_PROFILE, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.profile);
    if (!rc) rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_LEVEL, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.level);
    if (!rc && (s->hfiCodec == IRIS_HFI_CODEC_DEC_HEVC || s->hfiCodec == IRIS_HFI_CODEC_DEC_AV1))
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_TIER, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.tier);
    if (!rc && s->hfiCodec == IRIS_HFI_CODEC_DEC_AV1) {
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_AV1_FILM_GRAIN, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.film_grain);
        if (!rc)
            rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_AV1_SUPER_BLOCK, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.super_block);
    }
    if (!rc && s->hfiCodec != IRIS_HFI_CODEC_DEC_VP9)
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_SIGNAL_COLOR_INFO, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.color_info);
    if (!rc) rc = irisSendSubscribeProp(s->ctx, s->sessionId, s->hfiCodec, IRIS_HFI_PORT_RAW);
    if (!rc) {
        IOLockLock(s->lock);
        if (s->closing) {
            IOLockUnlock(s->lock);
            rc = -125;
        } else {
            s->startOutDone = false;
            s->rawStartSent = true;
            IOLockUnlock(s->lock);
            rc = irisSendSessCmd(s->ctx, s->sessionId, IRIS_HFI_CMD_START,
                                 IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                                 IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
        }
    }
    if (!rc && !waitFlag(s, &s->startOutDone, 1000u)) {
        printf("NEZHA IRIS VPU4: sid=%u PORT_RAW START timeout/err\n", s->sessionId);
        rc = -60;
    }

    /* 5. Queue DPB buffers + RAW output buffers on PORT_RAW */
    for (uint32_t i = 0; !rc && i < s->numDpbBufs; ++i)
        rc = queueInternalBuf(s, IRIS_HFI_BUF_DPB, IRIS_HFI_PORT_RAW, i, &s->dpbBufs[i]);

    s->numOutSlots = gotOut;
    for (uint32_t i = 0; i < gotOut; ++i) {
        if (!rc) {
            rc = prepareAndQueueOutSlot(s, i, initialSurfs[i]);
        } else {
            s->cbs.discard_outputs(s->cbCtx, initialSurfs[i].uuid, 1u, &initialSurfs[i].surface);
        }
    }

    if (rc == 0) {
        IOLockLock(s->lock);
        s->outputStarted = true;
        if (s->drainReqPending && !s->draining)
            s->drainGraceDeadline = nowUs() + 80000ULL;
        thread_wakeup((event_t)&s->waitEv);
        IOLockUnlock(s->lock);
    }
    return rc;
}

static int handleFirstPsc(NezhaIrisDecSession *s)
{
    IOLockLock(s->lock);
    const NezhaIrisSubcrParams sp = s->subcr;
    s->pscPending = false;
    IOLockUnlock(s->lock);

    NezhaIrisPscPlan plan = {};
    int act = nezha_iris_psc_plan(s->hfiCodec, &sp, s->initW, s->initH,
                                  s->codedW, s->codedH, s->dispW, s->dispH,
                                  s->is10Bit ? 1 : 0, s->fwMinCount, s->numDpbBufs,
                                  0, kMaxDpbSlots, &plan);
    if (act < 0) {
        printf("NEZHA IRIS VPU4: sid=%u PSC rejected act=%d res=0x%08x bd=0x%08x\n",
               s->sessionId, act, sp.bitstream_resolution, sp.bit_depth);
        return act;
    }
    return configureAndStartOutputPort(s, sp, plan, false);
}

static int handleLatePsc(NezhaIrisDecSession *s)
{
    IOLockLock(s->lock);
    const NezhaIrisSubcrParams sp = s->subcr;
    const uint32_t curCodedW = s->codedW;
    const uint32_t curCodedH = s->codedH;
    const uint32_t curDispW  = s->dispW;
    const uint32_t curDispH  = s->dispH;
    const int cur10Bit       = s->is10Bit ? 1 : 0;
    const uint32_t curFwMin  = s->fwMinCount;
    const uint32_t curDpb    = s->numDpbBufs;
    IOLockUnlock(s->lock);

    NezhaIrisPscPlan plan = {};
    const int act = nezha_iris_psc_plan(s->hfiCodec, &sp, s->initW, s->initH,
                                        curCodedW, curCodedH, curDispW, curDispH,
                                        cur10Bit, curFwMin, curDpb,
                                        1, kMaxDpbSlots, &plan);
    if (act < 0) {
        printf("NEZHA IRIS VPU4: sid=%u late PSC rejected act=%d res=0x%08x bd=0x%08x\n",
               s->sessionId, act, sp.bitstream_resolution, sp.bit_depth);
        return act;
    }

    if (plan.action == NEZHA_IRIS_PSC_RESUME_ONLY) {
        const uint32_t resumePay = IRIS_HFI_CMD_SETTINGS_CHANGE;
        return irisSendSessCmd(s->ctx, s->sessionId, IRIS_HFI_CMD_RESUME,
                               IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                               IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32,
                               &resumePay, sizeof(resumePay));
    }

    /* Full mid-stream ABR resolution / bit-depth / DPB-count switch (DRC):
     * 1. STOP PORT_RAW so firmware releases all old RAW output + DPB buffers.
     * 2. Unmap & discard old output slots + free old staging & DPB buffers.
     * 3. Emit updated 'Dpba' via reconfigure_output callback so guest pool allocates new dimensions.
     * 4. Reconfigure PORT_RAW, reallocate internal + DPB + output buffers, RESUME & START PORT_RAW. */
    printf("NEZHA IRIS VPU4: sid=%u ABR switch %ux%u(%ubit) -> %ux%u(%ubit) fwMin=%u->%u dpb=%u->%u\n",
           s->sessionId, curDispW, curDispH, cur10Bit ? 10u : 8u,
           plan.disp_w, plan.disp_h, plan.is_10bit ? 10u : 8u,
           curFwMin, plan.fw_min, curDpb, plan.dpb_count);

    IOLockLock(s->lock);
    s->stopOutDone = false;
    s->startOutDone = false;
    s->pscLast = false;
    IOLockUnlock(s->lock);

    int rc = irisSendSessCmd(s->ctx, s->sessionId, IRIS_HFI_CMD_STOP,
                             IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                             IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
    if (!rc && !waitFlag(s, &s->stopOutDone, 1000u)) {
        printf("NEZHA IRIS VPU4: sid=%u ABR STOP(PORT_RAW) timeout\n", s->sessionId);
        return -60;
    }
    if (rc) return rc;

    IOLockLock(s->lock);
    s->outputStarted = false;
    s->rawStartSent = false;
    IOLockUnlock(s->lock);

    releaseAllOutputSlotsAndDpbs(s);

    if (plan.notify_dpba && s->cbs.reconfigure_output)
        s->cbs.reconfigure_output(s->cbCtx, plan.disp_w, plan.disp_h, plan.is_10bit != 0u);

    return configureAndStartOutputPort(s, sp, plan, true);
}

static int submitAnnexToInSlot(NezhaIrisDecSession *s, uint32_t slotIdx, uint64_t frameId,
                               const uint8_t *annex, uint32_t annexLen)
{
    IrisInSlot &in = s->inSlots[slotIdx];
    if (annexLen > in.dma.allocBytes) {
        if (annexLen > (8u << 20)) return -27;
        irisFreeIntBuf(s->ctx, &in.dma);
        if (irisAllocIntBuf(s->ctx, (annexLen + 65535u) & ~65535u, &in.dma) != 0)
            return -12;
    }
    memcpy(in.dma.va, annex, annexLen);
    dcacheCleanRange(in.dma.va, annexLen);

    IrisHfiBuffer hb;
    memset(&hb, 0, sizeof(hb));
    hb.type = IRIS_HFI_BUF_BITSTREAM;
    hb.index = slotIdx;
    hb.base_address = in.dma.iova;
    hb.buffer_size = (in.dma.allocBytes + 255u) & ~255u;
    hb.data_size = annexLen;
    hb.timestamp = frameId;
    hb.flags = IRIS_HFI_BUF_HOST_CB_NON_SECURE;
    return irisSendBuffer(s->ctx, s->sessionId, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_HOST_INTR_REQ, &hb);
}

static bool replenishOneOutSlot(NezhaIrisDecSession *s, uint32_t idx)
{
    NezhaIrisOutputSurface nextSf = {};
    if (s->cbs.alloc_output(s->cbCtx, 0u, &nextSf) != 0)
        return false;
    if (s->zeroCopyMode) {
        uint32_t tStr = 0u, tPixStr = 0u, tScan = 0u, tSz = 0u;
        if (!surfaceMatchesZeroCopy(nextSf, s->codedW, s->codedH, s->is10Bit, &tStr, &tPixStr, &tScan, &tSz) ||
            tStr != s->nv12Stride || tScan != s->nv12ScanY) {
            s->cbs.discard_outputs(s->cbCtx, nextSf.uuid, 1u, &nextSf.surface);
            return false;
        }
    }
    if (prepareAndQueueOutSlot(s, idx, nextSf) != 0) {
        s->cbs.discard_outputs(s->cbCtx, nextSf.uuid, 1u, &nextSf.surface);
        return false;
    }
    return true;
}

static void irisSessionWorker(void *param, wait_result_t)
{
    auto *s = static_cast<NezhaIrisDecSession *>(param);
    for (;;) {
        IOLockLock(s->lock);
        /* 1. Reap any deferred-release internal DMA buffers once firmware confirmed RELEASE_DONE. */
        IrisDmaBuf toFree = {};
        for (uint32_t k = 0; k < NezhaIrisDecSession::kMaxPendingFree; ++k) {
            if (s->pendingFree[k].desc && s->pendingFree[k].releaseDone) {
                toFree = s->pendingFree[k];
                memset(&s->pendingFree[k], 0, sizeof(s->pendingFree[k]));
                break;
            }
        }
        bool closing = s->closing;
        bool failed = s->failed;
        int readyIdx = -1;
        uint64_t bestSeq = UINT64_MAX;
        for (uint32_t i = 0; i < s->numOutSlots; ++i) {
            if (s->outSlots[i].active && s->outSlots[i].readyToEmit &&
                s->outSlots[i].doneSeq < bestSeq) {
                bestSeq = s->outSlots[i].doneSeq;
                readyIdx = (int)i;
            }
        }
        bool doPsc = s->pscPending && !s->outputStarted && !closing && !failed;
        /* Emit any already-ready old-resolution frames before tearing down PORT_RAW for ABR switch. */
        bool doLatePsc = s->pscPending && s->outputStarted && readyIdx < 0 && !closing && !failed;
        if (doLatePsc) s->pscPending = false;
        bool doOpsc = s->opscPending && !closing && !failed;
        if (doOpsc) s->opscPending = false;
        const uint64_t now = nowUs();
        /* Count active output slots so post-drain or transient Dbuf failure never starves PORT_RAW. */
        uint32_t activeOutCount = 0u;
        int refillOutIdx = -1;
        for (uint32_t i = 0; i < s->numOutSlots; ++i) {
            if (s->outSlots[i].active) activeOutCount++;
            else if (refillOutIdx < 0) refillOutIdx = (int)i;
        }
        const bool needOutReplenish =
            !toFree.desc && !doPsc && !doLatePsc && !doOpsc && readyIdx < 0 &&
            nezha_iris_should_replenish_out_slot(closing ? 1 : 0, failed ? 1 : 0,
                                                 s->outputStarted ? 1 : 0, s->drainLast ? 1 : 0) != 0 &&
            !s->pscPending && !s->opscPending &&
            refillOutIdx >= 0 && now >= s->nextOutReplenishUs &&
            (s->pendingBsHead != nullptr || s->framesSubmitted > s->framesEmitted ||
             ((s->draining || s->drainReqPending) && activeOutCount < 2u));
        const bool starveOutReplenish = needOutReplenish && (activeOutCount == 0u);

        /* 2. Pop one pending overflow bitstream frame if an input DMA slot is free.
         * While drainReqPending is active, only pop pre-drain frames (drainGen < s->drainGen);
         * post-drain frames (e.g. Loop #2) stay parked cleanly until finishDrain completes. */
        const bool hasPreDrainBs =
            s->pendingBsHead != nullptr &&
            (!s->drainReqPending || s->pendingBsHead->drainGen < s->drainGen);
        PendingBsNode *popBs = nullptr;
        int bsSlotIdx = -1;
        if (!doPsc && !closing && !failed && !s->draining && !starveOutReplenish && hasPreDrainBs) {
            for (uint32_t i = 0; i < kNumInSlots; ++i) {
                if (!s->inSlots[i].inUse) {
                    s->inSlots[i].inUse = true;
                    bsSlotIdx = (int)i;
                    popBs = s->pendingBsHead;
                    s->pendingBsHead = popBs->next;
                    if (!s->pendingBsHead) s->pendingBsTail = nullptr;
                    if (s->pendingBsCount > 0u) s->pendingBsCount--;
                    break;
                }
            }
        }
        const bool hasPreDrainBsAfterPop =
            s->pendingBsHead != nullptr &&
            (!s->drainReqPending || s->pendingBsHead->drainGen < s->drainGen);
        NezhaIrisDrainEvalIn drainIn = {};
        drainIn.ready_idx = readyIdx;
        drainIn.do_psc = doPsc ? 1 : 0;
        drainIn.psc_pending = s->pscPending ? 1 : 0;
        drainIn.opsc_pending = s->opscPending ? 1 : 0;
        drainIn.closing = closing ? 1 : 0;
        drainIn.failed = failed ? 1 : 0;
        drainIn.output_started = s->outputStarted ? 1 : 0;
        drainIn.drain_req_pending = s->drainReqPending ? 1 : 0;
        drainIn.draining = s->draining ? 1 : 0;
        drainIn.drain_last = s->drainLast ? 1 : 0;
        drainIn.has_pre_drain_bs = hasPreDrainBsAfterPop ? 1 : 0;
        drainIn.pop_bs = popBs ? 1 : 0;
        drainIn.now_us = now;
        drainIn.drain_grace_deadline_us = s->drainGraceDeadline;
        drainIn.drain_deadline_us = s->drainDeadline;
        drainIn.frames_emitted = s->framesEmitted;
        drainIn.drain_target_submitted = s->drainTargetSubmitted;
        NezhaIrisDrainEvalOut drainOut = {};
        nezha_iris_eval_drain(&drainIn, &drainOut);
        const bool startDrain = drainOut.start_drain != 0;
        const bool finishDrain = drainOut.finish_drain != 0;
        const bool finishDrainLast = s->drainLast;
        uint64_t finishDrainReplies[NezhaIrisDecSession::kMaxDrainReplies] = {};
        uint32_t finishDrainReplyCount = 0u;
        bool finishDrainResume = false;
        if (finishDrain) {
            finishDrainReplyCount = s->drainReplyCount;
            if (finishDrainReplyCount > NezhaIrisDecSession::kMaxDrainReplies)
                finishDrainReplyCount = NezhaIrisDecSession::kMaxDrainReplies;
            for (uint32_t r = 0u; r < finishDrainReplyCount; ++r)
                finishDrainReplies[r] = s->drainReplyIds[r];
            s->drainReplyCount = 0u;
            finishDrainResume = drainOut.send_resume != 0;
            /* If HFI_CMD_RESUME must be sent, keep draining/drainReqPending asserted until
             * irisSendSessCmd(RESUME) completes so concurrent decode submissions stay queued
             * in pendingBs and can never overtake RESUME on PORT_BITSTREAM. */
            if (!finishDrainResume) {
                s->draining = false;
                s->drainReqPending = false;
                s->drainLast = false;
            }
        }
        if (startDrain) {
            s->draining = true;
            s->drainAck = false;
            s->drainLast = false;
            s->drainDeadline = now + 500000ULL;
        }
        if (closing && readyIdx < 0 && !finishDrain && !toFree.desc) {
            s->workerExited = true;
            thread_wakeup((event_t)&s->waitEv);
            IOLockUnlock(s->lock);
            return;
        }
        if (!toFree.desc && !doPsc && !doLatePsc && !doOpsc && readyIdx < 0 && !popBs && !startDrain && !finishDrain && !needOutReplenish) {
            assert_wait_timeout((event_t)&s->workerEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
            IOLockUnlock(s->lock);
            thread_block(THREAD_CONTINUE_NULL);
            if (s->cbs.tick_timeouts) s->cbs.tick_timeouts(s->cbCtx);
            continue;
        }
        IOLockUnlock(s->lock);

        if (toFree.desc) {
            irisFreeIntBuf(s->ctx, &toFree);
            continue;
        }

        if (doOpsc) {
            const uint32_t resumePay = IRIS_HFI_CMD_SETTINGS_CHANGE;
            (void)irisSendSessCmd(s->ctx, s->sessionId, IRIS_HFI_CMD_RESUME,
                                  IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                                  IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32,
                                  &resumePay, sizeof(resumePay));
            continue;
        }

        if (doLatePsc) {
            if (handleLatePsc(s) != 0) {
                IOLockLock(s->lock);
                s->failed = true;
                thread_wakeup((event_t)&s->waitEv);
                IOLockUnlock(s->lock);
            }
            continue;
        }

        if (doPsc) {
            if (handleFirstPsc(s) != 0) {
                IOLockLock(s->lock);
                s->failed = true;
                thread_wakeup((event_t)&s->waitEv);
                IOLockUnlock(s->lock);
            }
            continue;
        }

        if (starveOutReplenish && refillOutIdx >= 0) {
            if (!replenishOneOutSlot(s, (uint32_t)refillOutIdx)) {
                IOLockLock(s->lock);
                s->nextOutReplenishUs = nowUs() + 20000ULL;
                IOLockUnlock(s->lock);
            }
            continue;
        }

        if (popBs && bsSlotIdx >= 0) {
            int qrc = submitAnnexToInSlot(s, (uint32_t)bsSlotIdx, popBs->frameId, popBs->data, popBs->annexLen);
            IOFreeData(popBs, popBs->allocBytes);
            if (qrc != 0) {
                IOLockLock(s->lock);
                s->inSlots[bsSlotIdx].inUse = false;
                IOLockUnlock(s->lock);
            }
            continue;
        }

        if (readyIdx >= 0) {
            const uint32_t idx = (uint32_t)readyIdx;
            IOLockLock(s->lock);
            IrisOutSlot &os = s->outSlots[idx];
            const bool zc = os.zeroCopy;
            const uint32_t cbSlot = os.cbSlot;
            const uint32_t cbPages = os.cbPages;
            const uint64_t doneIova = os.iova;
            const uint32_t dSize = os.doneDataSize;
            const uint32_t dBufFlags = os.doneFlags;
            const uint64_t frameId = os.doneTimestamp;
            const uint64_t nextEm = s->framesEmitted + 1u;
            NezhaIrisOutputSurface sf = os.surf;
            os.readyToEmit = false;
            os.active = false;
            os.surf = {};
            const bool isClosing = s->closing;
            const bool isDraining = s->draining || s->drainReqPending;
            const bool isFailed = s->failed;
            const uint32_t dflags = s->lastDecodeFlags;
            IOLockUnlock(s->lock);

            if (zc) {
                irisUnmapOutSlot(s->ctx, cbSlot, cbPages);
                auto *mem = static_cast<IOMemoryDescriptor *>(sf.mem_desc);
                if (dSize > 0u && !isClosing && s->ctx->zcFlushMode <= 1u)
                    flushMemDescDcache(mem, irisActiveFlushSpan(sf, s->nv12Size));
                if (dSize > 0u && !isClosing && s->selftestPixelCb) {
                    IOMemoryMap *smap = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
                    if (smap) {
                        const auto *base = reinterpret_cast<const uint8_t *>(smap->getVirtualAddress());
                        if (base && sf.p0_offset < sf.total_bytes)
                            s->selftestPixelCb(s->cbCtx, base + sf.p0_offset, s->dispW, s->dispH, s->nv12Stride, s->nv12ScanY);
                        smap->release();
                    }
                }
                mem->complete(kIODirectionInOut);
                if (!s->selftestPixelCb)
                    (void)native_legacy_surface_unlock(static_cast<OSObject *>(sf.surface), 0u);
            } else if (dSize > 0u && !isClosing) {
                if (s->selftestPixelCb && os.staging.va) {
                    dcacheInvalRange(os.staging.va, os.staging.allocBytes);
                    s->selftestPixelCb(s->cbCtx, os.staging.va, s->dispW, s->dispH, s->nv12Stride, s->nv12ScanY);
                } else {
                    IrisOutSlot tmp;
                    tmp.staging = os.staging;
                    tmp.surf = sf;
                    copyNv12StagingToSurface(tmp, s->dispW, s->dispH, s->nv12Stride, s->nv12ScanY, s->is10Bit);
                }
            }

            if (dSize > 0u && !isClosing) {
                if (!s->selftestPixelCb && (nextEm == 1u || nextEm == 10u) && sf.mem_desc && sf.surface) {
                    auto *dmem = static_cast<IOMemoryDescriptor *>(sf.mem_desc);
                    (void)native_legacy_surface_lock(static_cast<OSObject *>(sf.surface), 1u /* RO */);
                    if (dmem->prepare(kIODirectionInOut) == kIOReturnSuccess) {
                        IOByteCount segL = 0u;
                        const addr64_t pa0 = dmem->getPhysicalSegment(sf.p0_offset, &segL, kIOMemoryMapperNone);
                        IOMemoryMap *dmap = dmem->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
                        if (dmap) {
                            const auto *b = reinterpret_cast<const uint8_t *>(dmap->getVirtualAddress());
                            const uint32_t w = s->dispW ? s->dispW : 16u;
                            const uint32_t h = s->dispH ? s->dispH : 16u;
                            uint8_t yPts[5] = {};
                            uint8_t minY = 255u, maxY = 0u, uC = 0u, vC = 0u;
                            uint32_t nzY = 0u, nzUV = 0u;
                            const uint32_t ptsX[5] = { w / 2u, w / 4u, (3u * w) / 4u, w / 4u, (3u * w) / 4u };
                            const uint32_t ptsY[5] = { h / 2u, h / 4u, h / 4u, (3u * h) / 4u, (3u * h) / 4u };
                            for (uint32_t k = 0u; k < 5u; ++k) {
                                const uint64_t off = sf.p0_offset + (uint64_t)ptsY[k] * sf.p0_stride + ptsX[k];
                                if (off < sf.total_bytes) yPts[k] = b[off];
                            }
                            for (uint32_t gy = 0u; gy < 16u; ++gy) {
                                const uint32_t yy = (gy * h) / 16u;
                                for (uint32_t gx = 0u; gx < 16u; ++gx) {
                                    const uint32_t xx = (gx * w) / 16u;
                                    const uint64_t off = sf.p0_offset + (uint64_t)yy * sf.p0_stride + xx;
                                    if (off < sf.total_bytes) {
                                        const uint8_t v = b[off];
                                        if (v != 0u) nzY++;
                                        if (v < minY) minY = v;
                                        if (v > maxY) maxY = v;
                                    }
                                }
                            }
                            if (sf.p1_offset > 0u && sf.p1_stride > 0u) {
                                const uint64_t uvC = sf.p1_offset + (uint64_t)(h / 4u) * sf.p1_stride + ((w / 2u) & ~1u);
                                if (uvC + 1u < sf.total_bytes) { uC = b[uvC]; vC = b[uvC + 1u]; }
                                for (uint32_t gy = 0u; gy < 8u; ++gy) {
                                    const uint32_t yy = (gy * (h / 2u)) / 8u;
                                    for (uint32_t gx = 0u; gx < 16u; ++gx) {
                                        const uint32_t xx = ((gx * w) / 16u) & ~1u;
                                        const uint64_t off = sf.p1_offset + (uint64_t)yy * sf.p1_stride + xx;
                                        if (off + 1u < sf.total_bytes && (b[off] != 0u || b[off + 1u] != 0u)) nzUV++;
                                    }
                                }
                            }
                            printf("NEZHA IRIS VPU4: sid=%u PIX#%llu zc=%u iova=%#llx pa0=%#llx p0=%llu/%llu p1=%llu/%llu tot=%llu Y=[%02x,%02x,%02x,%02x,%02x] mm=%02x..%02x nzY=%u UV=(%02x,%02x) nzUV=%u\n",
                                   s->sessionId, (unsigned long long)nextEm, zc ? 1u : 0u,
                                   (unsigned long long)doneIova, (unsigned long long)pa0,
                                   (unsigned long long)sf.p0_offset, (unsigned long long)sf.p0_stride,
                                   (unsigned long long)sf.p1_offset, (unsigned long long)sf.p1_stride,
                                   (unsigned long long)sf.total_bytes,
                                   yPts[0], yPts[1], yPts[2], yPts[3], yPts[4],
                                   minY, maxY, nzY, uC, vC, nzUV);
                            dmap->release();
                        }
                        dmem->complete(kIODirectionInOut);
                    }
                    (void)native_legacy_surface_unlock(static_cast<OSObject *>(sf.surface), 1u /* RO */);
                }
                const uint32_t infoFlags = (dflags & 1u) ? 1u : 0u;
                s->cbs.emit_frame(s->cbCtx, frameId, sf.uuid, 0, infoFlags, sf.surface);
                IOLockLock(s->lock);
                s->framesEmitted++;
                s->lastEmittedFrameId = frameId;
                s->lastEmittedValid = true;
                if (s->drainReqPending && !s->draining)
                    s->drainGraceDeadline = nowUs() + 80000ULL;
                const uint64_t em = s->framesEmitted;
                thread_wakeup((event_t)&s->waitEv);
                IOLockUnlock(s->lock);
                if (em == 1u || em == 10u || em == 60u || (em % 120u) == 0u) {
                    printf("NEZHA IRIS VPU4: sid=%u emitted frame #%llu (frameId=%llu bytes=%u %ux%u zc=%u)\n",
                           s->sessionId, (unsigned long long)em, (unsigned long long)frameId,
                           dSize, s->dispW, s->dispH, zc ? 1u : 0u);
                }
            } else {
                s->cbs.discard_outputs(s->cbCtx, sf.uuid, 1u, &sf.surface);
                if (!isClosing && frameId != 0u && !(dBufFlags & IRIS_HFI_BUF_FW_LAST) && s->cbs.drop_frame)
                    s->cbs.drop_frame(s->cbCtx, frameId);
            }

            /* Keep PORT_RAW replenished during streaming AND in-flight drain until FW_LAST arrives:
             * Iris VPU 4.0 requires queued PORT_RAW buffers to emit the final drained frames and
             * IRIS_HFI_BUF_FW_LAST before entering DRAINED state for HFI_CMD_RESUME. */
            IOLockLock(s->lock);
            const bool replenish = nezha_iris_should_replenish_out_slot(
                s->closing ? 1 : 0, s->failed ? 1 : 0,
                s->outputStarted ? 1 : 0, s->drainLast ? 1 : 0) != 0;
            IOLockUnlock(s->lock);
            if (!isClosing && !isFailed && replenish) {
                if (!replenishOneOutSlot(s, idx)) {
                    IOLockLock(s->lock);
                    s->nextOutReplenishUs = nowUs() + 20000ULL;
                    IOLockUnlock(s->lock);
                }
            }
            continue;
        }

        if (startDrain) {
            int drc = irisSendSessCmd(s->ctx, s->sessionId, IRIS_HFI_CMD_DRAIN,
                                      IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                                      IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
            if (drc != 0) {
                IOLockLock(s->lock);
                s->drainLast = true;
                IOLockUnlock(s->lock);
            }
            continue;
        }

        if (finishDrain) {
            if (finishDrainResume) {
                const uint32_t resumePay = IRIS_HFI_CMD_DRAIN;
                (void)irisSendSessCmd(s->ctx, s->sessionId, IRIS_HFI_CMD_RESUME,
                                      IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                                      IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32,
                                      &resumePay, sizeof(resumePay));
                IOLockLock(s->lock);
                s->draining = false;
                s->drainReqPending = false;
                s->drainLast = false;
                s->needExtradata = true;
                IOLockUnlock(s->lock);
            }
            /* Reply to all waiting 'dfin' callers BEFORE replenishing output slots so the guest
             * decoder queue is unblocked immediately and cannot deadlock against 'Dbuf'. */
            if (s->cbs.drain_done) {
                for (uint32_t r = 0u; r < finishDrainReplyCount; ++r)
                    s->cbs.drain_done(s->cbCtx, finishDrainReplies[r], 0);
            }
            /* Replenish any output slots that were left inactive during drain! */
            uint32_t filledAfterDrain = 0u;
            if (!closing && !failed && s->outputStarted) {
                for (uint32_t idx = 0; idx < s->numOutSlots; ++idx) {
                    IOLockLock(s->lock);
                    bool needFill = !s->outSlots[idx].active && !s->closing && !s->failed;
                    IOLockUnlock(s->lock);
                    if (!needFill) {
                        filledAfterDrain++;
                        continue;
                    }
                    if (replenishOneOutSlot(s, idx)) {
                        filledAfterDrain++;
                    } else {
                        IOLockLock(s->lock);
                        s->nextOutReplenishUs = nowUs() + 20000ULL;
                        IOLockUnlock(s->lock);
                        break;
                    }
                }
            }
            if (finishDrainResume) {
                printf("NEZHA IRIS VPU4: sid=%u drain RESUME done last=%u em=%llu/%llu outAct=%u/%u\n",
                       s->sessionId, finishDrainLast ? 1u : 0u,
                       (unsigned long long)s->framesEmitted,
                       (unsigned long long)s->framesSubmitted,
                       filledAfterDrain, s->numOutSlots);
            }
            continue;
        }

        if (needOutReplenish && refillOutIdx >= 0) {
            if (!replenishOneOutSlot(s, (uint32_t)refillOutIdx)) {
                IOLockLock(s->lock);
                s->nextOutReplenishUs = nowUs() + 20000ULL;
                IOLockUnlock(s->lock);
            }
        }
    }
}


/* ---------- SM8850 Iris VPU 4.0 Bring-Up & Persistent MSGQ Dispatcher Thread ---------- */
static void irisThreadEntry(void *param, wait_result_t)
{
    (void)param;
    auto *c = static_cast<IrisCtx *>(IOMallocZeroData(sizeof(IrisCtx)));
    if (!c) {
        printf("NEZHA IRIS VPU4: OOM allocating IrisCtx (%zu B)\n", sizeof(IrisCtx));
        __atomic_store_n(&gIrisCtx, nullptr, __ATOMIC_RELEASE);
        return;
    }
    c->mode = 2u;
    c->encEnabled = (readConfigU32("nv-enc", 1u) != 0u) ? 1u : 0u;
    c->pmEnabled  = (readConfigU32("nv-pm", 1u) != 0u) ? 1u : 0u;
    c->zcEnabled  = (readConfigU32("nv-zc", 1u) != 0u) ? 1u : 0u;
    c->zcFlushMode = 1u;
    c->nextSessionId = 1u;
    strlcpy(c->fwVersion, "uninitialized", sizeof(c->fwVersion));
    c->smmuLock    = IOLockAlloc();
    c->cmdLock     = IOLockAlloc();
    c->sessTblLock = IOLockAlloc();
    c->pwrLock     = IOLockAlloc();
    if (!c->smmuLock || !c->cmdLock || !c->sessTblLock || !c->pwrLock) {
        printf("NEZHA IRIS VPU4: IOLockAlloc fail\n");
        return;
    }

    c->bootStage = 1u;
    const auto *hdr = reinterpret_cast<const struct nezha_iris_fw_header *>(nezha_iris_vpu_fw_slot);
    if (nezha_iris_vpu_fw_slot_size < NEZHA_IRIS_FW_HEADER_BYTES + 52u ||
        hdr->magic != NEZHA_IRIS_FW_SLOT_MAGIC ||
        hdr->payload_bytes < 52u ||
        (uint64_t)NEZHA_IRIS_FW_HEADER_BYTES + hdr->payload_bytes > nezha_iris_vpu_fw_slot_size) {
        printf("NEZHA IRIS VPU4: firmware slot empty or invalid magic=%#llx len=%u\n",
               (unsigned long long)hdr->magic, hdr->payload_bytes);
        c->bootError = -2;
        return;
    }
    c->fwElf = nezha_iris_vpu_fw_slot + NEZHA_IRIS_FW_HEADER_BYTES;
    c->fwLen = hdr->payload_bytes;
    if (c->fwElf[0] != 0x7fu || c->fwElf[1] != 'E' || c->fwElf[2] != 'L' || c->fwElf[3] != 'F') {
        printf("NEZHA IRIS VPU4: firmware payload is not ELF\n");
        c->bootError = -22;
        return;
    }
    printf("NEZHA IRIS VPU4: validated __neziris ELF payload %zu bytes\n", c->fwLen);

    for (unsigned wait_i = 0; wait_i < 400u && !sm8850_usb_domain_ready(); ++wait_i)
        IOSleep(50u);
    if (!sm8850_usb_domain_ready()) {
        printf("NEZHA IRIS VPU4: timeout waiting for sm8850_usb_domain_ready\n");
        c->bootError = -110;
        return;
    }

    c->bootStage = 2u;
    if (!c->gcc.map(NEZHA_IRIS_GCC_PA, NEZHA_IRIS_GCC_SIZE) ||
        !c->videocc.map(NEZHA_IRIS_VIDEO_CC_PA, NEZHA_IRIS_VIDEO_CC_SIZE) ||
        !c->iris.map(NEZHA_IRIS_VPU_PA, NEZHA_IRIS_VPU_SIZE)) {
        printf("NEZHA IRIS VPU4: MMIO map failed\n");
        c->bootError = -12;
        return;
    }
    c->gccIo = { &c->gcc,     clkMmioRd32, clkMmioWr32, clkDelayUs };
    c->vccIo = { &c->videocc, clkMmioRd32, clkMmioWr32, clkDelayUs };
    c->vpuIo = { &c->iris,    clkMmioRd32, clkMmioWr32, clkDelayUs };

    c->bootStage = 3u;
    int rc = nezha_iris_videocc_init_static(&c->gccIo, &c->vccIo);
    if (!rc) rc = nezha_iris_videocc_power_on_controller(&c->gccIo, &c->vccIo);
    if (!rc) {
        (void)c->iris.rd32(IRIS_WRAPPER_EFUSE_MONITOR, &c->efuse);
        rc = nezha_iris_videocc_power_on_hardware(&c->gccIo, &c->vccIo, c->efuse);
    }
    if (rc) {
        printf("NEZHA IRIS VPU4: video_cc/GDSC fail rc=%d step=%u reg=%#x val=%#x\n",
               rc, g_nezha_iris_clk_step, g_nezha_iris_clk_reg, g_nezha_iris_clk_val);
        c->bootError = rc;
        return;
    }
    nezha_iris_apply_vpu_presets(&c->vpuIo);
    printf("NEZHA IRIS VPU4: clocks, 5 GDSCs & 15 presets enabled (efuse=%#x)\n", c->efuse);

    c->bootStage = 4u;
    struct nezha_iris_smmu_dyn_info smmuInfo = {};
    rc = nezha_iris_smmu_setup_dyn(&smmuInfo);
    if (rc) {
        printf("NEZHA IRIS VPU4: SMMU setup failed rc=%d\n", rc);
        c->bootError = rc;
        return;
    }
    c->ucVa = static_cast<uint8_t *>(smmuInfo.uc_va);
    c->ucIova = smmuInfo.uc_iova;
    c->numOutSlots = smmuInfo.num_out_slots;

    c->hfiOps = { c, hfiCleanCb, hfiInvalCb, hfiMbCb, hfiDoorbellCb };
    rc = nezha_iris_hfi_init(&c->hfi, c->ucVa, c->ucIova, 0x4e5a49523430ULL, &c->hfiOps);
    if (rc) {
        printf("NEZHA IRIS VPU4: HFI queue table init failed rc=%d\n", rc);
        c->bootError = rc;
        return;
    }

    __atomic_store_n(&c->powered, 1u, __ATOMIC_RELEASE);
    {
        IOReturn ir = armcpu_spi_attach(NEZHA_IRIS_GIC_INTID, false, irisSpiIsr, c,
                                        &c->irqReadback, &c->irqRoute);
        printf("NEZHA IRIS VPU4: GIC INTID %u attach rc=%#x\n", NEZHA_IRIS_GIC_INTID, (unsigned)ir);
    }

    c->bootStage = 5u;
    rc = nezha_iris_pas_load_auth(c->fwElf, c->fwLen, NEZHA_IRIS_PAS_ID,
                                  NEZHA_IRIS_FW_CARVEOUT_PA, NEZHA_IRIS_FW_CARVEOUT_SIZE);
    if (rc) {
        printf("NEZHA IRIS VPU4: PAS 9 auth failed rc=%d\n", rc);
        c->bootError = rc;
        return;
    }
    int mp1 = nezha_iris_mem_protect_video(NEZHA_IRIS_CP_V2_TYPE_NONPXL, 0u,
                                           NEZHA_IRIS_CP_NONPXL_START, NEZHA_IRIS_CP_NONPXL_SIZE);
    int mp2 = nezha_iris_mem_protect_video(NEZHA_IRIS_CP_V2_TYPE_NONSEC, 0u,
                                           NEZHA_IRIS_CP_NONSEC_START, NEZHA_IRIS_CP_NONSEC_SIZE);
    printf("NEZHA IRIS VPU4: mem_protect_video v2 nonpxl=%d nonsec=%d\n", mp1, mp2);

    c->bootStage = 6u;
    uint32_t ctrlStatus = 0u;
    rc = nezha_iris_boot_firmware_regs(&c->vpuIo, c->ucIova, NEZHA_IRIS_UC_REGION_SIZE,
                                       c->ucIova, c->ucIova + NEZHA_IRIS_SFR_OFFSET, &ctrlStatus);
    if (rc) {
        uint64_t far = 0u;
        uint32_t fsr = nezha_iris_smmu_fault_status(&far);
        printf("NEZHA IRIS VPU4: boot_firmware_regs failed rc=%d ctrl=%#x smmu_fsr=%#x far=%#llx\n",
               rc, ctrlStatus, fsr, (unsigned long long)far);
        (void)nezha_iris_pas_shutdown(NEZHA_IRIS_PAS_ID);
        nezha_iris_smmu_quiesce();
        c->bootError = rc;
        return;
    }
    printf("NEZHA IRIS VPU4: Xtensa booted ctrl_status=%#x\n", ctrlStatus);

    c->bootStage = 7u;
    uint32_t len = nezha_iris_hfi_build_sys_init(&c->hfi, c->cmdPktBuf, sizeof(c->cmdPktBuf));
    int hrc = len ? nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, len) : -22;
    if (hrc == 0) {
        len = nezha_iris_hfi_build_image_version(&c->hfi, c->cmdPktBuf, sizeof(c->cmdPktBuf));
        if (len) (void)nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, len);
        len = nezha_iris_hfi_build_sys_debug_config(
            &c->hfi, 0u,
            IRIS_HFI_DEBUG_LOG_ERROR | IRIS_HFI_DEBUG_LOG_FATAL,
            c->cmdPktBuf, sizeof(c->cmdPktBuf));
        if (len) (void)nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, len);
        len = nezha_iris_hfi_build_intra_pc(&c->hfi, 0u, c->cmdPktBuf, sizeof(c->cmdPktBuf));
        if (len) (void)nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, len);
    }
    if (hrc != 0) {
        printf("NEZHA IRIS VPU4: HFI_CMD_INIT send fail rc=%d\n", hrc);
        c->bootError = hrc;
        return;
    }

    NezhaIrisInitResp resp = {};
    const uint64_t deadline = nowUs() + 3000000ULL;
    while (nowUs() < deadline && !(resp.init_done && resp.has_version) && !resp.sys_error) {
        int got = nezha_iris_hfi_queue_pop(&c->hfi, IRIS_HFI_Q_MSG, c->msgPktBuf, sizeof(c->msgPktBuf));
        if (got > 0) {
            nezha_iris_hfi_parse_msg(c->msgPktBuf, (uint32_t)got, &resp);
            continue;
        }
        assert_wait_timeout((event_t)&c->wakeToken, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
        thread_block(THREAD_CONTINUE_NULL);
    }
    if (!resp.init_done || !resp.init_ok || resp.sys_error) {
        uint64_t far = 0u;
        uint32_t fsr = nezha_iris_smmu_fault_status(&far);
        char sfr[160] = {};
        nezha_iris_hfi_read_sfr(&c->hfi, sfr, sizeof(sfr));
        printf("NEZHA IRIS VPU4: HFI_CMD_INIT FAIL err=%u irqs=%u fsr=%#x far=%#llx sfr='%s'\n",
               resp.err_type, c->irqCount, fsr, (unsigned long long)far, sfr);
        (void)nezha_iris_pas_shutdown(NEZHA_IRIS_PAS_ID);
        nezha_iris_smmu_quiesce();
        c->bootError = -110;
        return;
    }
    strlcpy(c->fwVersion, resp.has_version ? resp.version : "vfw-4.0", sizeof(c->fwVersion));
    (void)nezha_iris_vpu4_set_hwmode_ready(&c->vpuIo, &c->vccIo, c->efuse);

    c->bootStage = 8u;
    c->bootError = 0;
    c->lastBusyUs = nowUs();
    __atomic_store_n(&gIrisCtx, c, __ATOMIC_RELEASE);
    __atomic_store_n(&c->ready, 1u, __ATOMIC_RELEASE);
    printf("NEZHA IRIS VPU4: READY version=\"%s\" ctrl=%#x irqs=%u dec=AVC|HEVC(8+10)|VP9|AV1 enc=%u(AVC|HEVC) pm=%u\n",
           c->fwVersion, ctrlStatus, c->irqCount, c->encEnabled, c->pmEnabled);

    {
        uint32_t runSelf = 1u;
        (void)PE_parse_boot_argn("nezha_vpu_selftest", &runSelf, sizeof(runSelf));
        if (runSelf) {
            thread_t stThr = THREAD_NULL;
            if (kernel_thread_start(irisBootSelftestThread, c, &stThr) == KERN_SUCCESS && stThr != THREAD_NULL)
                thread_deallocate(stThr);
        }
    }

    for (;;) {
        const bool isPowered = (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE) != 0u);
        bool gotAny = false;
        if (isPowered) {
            uint32_t st = __atomic_exchange_n(&c->intrStatus, 0u, __ATOMIC_ACQ_REL);
            if (st & IRIS_INTR_A2HWD_BIT) {
                printf("NEZHA IRIS VPU4: WATCHDOG IRQ! disabling Phase 2 decode\n");
                irisDumpHwState(c, "watchdog");
                __atomic_store_n(&c->ready, 0u, __ATOMIC_RELEASE);
                IOLockLock(c->sessTblLock);
                for (uint32_t i = 0; i < kMaxSessions; ++i) {
                    if (c->sessions[i]) {
                        IOLockLock(c->sessions[i]->lock);
                        c->sessions[i]->failed = true;
                        thread_wakeup((event_t)&c->sessions[i]->waitEv);
                        thread_wakeup((event_t)&c->sessions[i]->workerEv);
                        IOLockUnlock(c->sessions[i]->lock);
                    }
                }
                IOLockUnlock(c->sessTblLock);
                return;
            }

            for (unsigned n = 0; n < 32u; ++n) {
                int got = nezha_iris_hfi_queue_pop(&c->hfi, IRIS_HFI_Q_MSG, c->msgPktBuf, sizeof(c->msgPktBuf));
                if (got <= 0) break;
                gotAny = true;
                dispatchSessionMsg(c, c->msgPktBuf, (uint32_t)got);
            }
            drainDebugQueue(c, false);
        }

        if (!gotAny) {
            bool anySess = false;
            IOLockLock(c->sessTblLock);
            for (uint32_t i = 0; i < kMaxSessions; ++i) {
                if (c->sessions[i]) { anySess = true; break; }
            }
            IOLockUnlock(c->sessTblLock);


            uint32_t waitMs = anySess ? 50u : 1500u;
            if (!anySess && c->pmEnabled) {
                if (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE) != 0u) {
                    const uint64_t now = nowUs();
                    const uint64_t idleTarget = c->lastBusyUs + 1500000ULL;
                    const uint64_t due = (idleTarget > c->nextPmTryUs) ? idleTarget : c->nextPmTryUs;
                    if (now >= due) {
                        IOLockLock(c->pwrLock);
                        bool stillIdle = (c->activeOpens == 0u) &&
                                         (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE) != 0u) &&
                                         (__atomic_load_n(&c->intrStatus, __ATOMIC_ACQUIRE) == 0u);
                        if (stillIdle) {
                            IOLockLock(c->sessTblLock);
                            for (uint32_t i = 0; i < kMaxSessions; ++i) {
                                if (c->sessions[i]) { stillIdle = false; break; }
                            }
                            IOLockUnlock(c->sessTblLock);
                        }
                        if (stillIdle) {
                            int src = irisRuntimeSuspendLocked(c);
                            if (src == 0) {
                                c->pcBusyStreak = 0u;
                            } else if (src == -16) {
                                c->pcBusyStreak++;
                                c->nextPmTryUs = nowUs() + ((c->pcBusyStreak >= 12u) ? 5000000ULL : 250000ULL);
                            } else {
                                c->nextPmTryUs = nowUs() + 30000000ULL;
                            }
                        }
                        IOLockUnlock(c->pwrLock);
                    }
                }
                if (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE) == 0u) {
                    waitMs = 60000u;
                } else {
                    const uint64_t now = nowUs();
                    const uint64_t idleTarget = c->lastBusyUs + 1500000ULL;
                    const uint64_t due = (idleTarget > c->nextPmTryUs) ? idleTarget : c->nextPmTryUs;
                    if (due <= now) waitMs = 50u;
                    else {
                        uint64_t remMs = (due - now + 999ULL) / 1000ULL;
                        waitMs = (remMs < 50ULL) ? 50u : (remMs > 1500ULL ? 1500u : (uint32_t)remMs);
                    }
                }
            }

            assert_wait_timeout((event_t)&c->wakeToken, THREAD_UNINT, waitMs, 1000u * NSEC_PER_USEC);
            if (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE) != 0u &&
                __atomic_load_n(&c->intrStatus, __ATOMIC_ACQUIRE) != 0u) {
                clear_wait(current_thread(), THREAD_AWAKENED);
            } else {
                thread_block(THREAD_CONTINUE_NULL);
            }
        }
    }
}

} /* namespace */

/* ---------- Public SM8850 Iris VPU 4.0 Entry & Legacy /dev/nezha_iris0 Shims ---------- */
extern "C" void nezha_iris_vpu4_probe(void)
{
    IrisCtx *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gIrisCtx, &expected, reinterpret_cast<IrisCtx *>(1ULL),
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    thread_t thr = nullptr;
    if (kernel_thread_start(irisThreadEntry, nullptr, &thr) == KERN_SUCCESS && thr) {
        thread_deallocate(thr);
    } else {
        __atomic_store_n(&gIrisCtx, nullptr, __ATOMIC_RELEASE);
    }
}

extern "C" bool nezha_iris_decode_ready(void)
{
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);
    return (uintptr_t)c > 1u && __atomic_load_n(&c->ready, __ATOMIC_ACQUIRE) != 0u;
}

extern "C" int nezha_iris_is_active(void)
{
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);
    if ((uintptr_t)c <= 1u) return 0;
    return (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&c->activeOpens, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&c->activeSessions, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
}

extern "C" int nezha_iris_core_boot(void)
{
    nezha_iris_vpu4_probe();
    return 0;
}

extern "C" void nezha_iris_core_get_info(struct nezha_iris_info *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->abi_version = NEZHA_IRIS_ABI_VERSION;
    out->codecs_mask = NEZHA_IRIS_CODEC_MASK_AVC | NEZHA_IRIS_CODEC_MASK_HEVC |
                       NEZHA_IRIS_CODEC_MASK_VP9 | NEZHA_IRIS_CODEC_MASK_AV1;
    out->max_width = 3840u;
    out->max_height = 2160u;
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);
    if ((uintptr_t)c > 1u) {
        out->boot_stage = c->bootStage;
        out->boot_error = c->bootError;
        out->ready = __atomic_load_n(&c->ready, __ATOMIC_ACQUIRE) ? 1u : 0u;
        out->irq_count = c->irqCount;
        strlcpy(out->fw_version, c->fwVersion, sizeof(out->fw_version));
    }
}

extern "C" int nezha_iris_core_session_open(struct nezha_iris_session_open *req) { (void)req; return -95; }
extern "C" int nezha_iris_core_session_decode(struct nezha_iris_decode_req *req) { (void)req; return -95; }
extern "C" int nezha_iris_core_session_flush(struct nezha_iris_session_ctl *req) { (void)req; return -95; }
extern "C" int nezha_iris_core_session_close(struct nezha_iris_session_ctl *req) { (void)req; return -95; }
extern "C" void nezha_iris_core_close_all_for_owner(void) {}
extern "C" void nezha_iris_core_on_proc_close(int pid) { (void)pid; }

static bool irisDimsValid(uint32_t w, uint32_t h)
{
    return nezha_iris_dims_valid(w, h) != 0;
}

extern "C" int nezha_iris_dec_open(uint32_t codec_fourcc, uint32_t width, uint32_t height,
                                   const uint8_t *extradata, uint32_t extradata_len, uint8_t nal_len_size,
                                   const NezhaIrisDecodeCallbacks *cbs, void *cb_ctx,
                                   NezhaIrisDecSession **out_sess)
{
    if (!out_sess || !cbs || !cbs->alloc_output || !cbs->emit_frame || !cbs->discard_outputs)
        return -22;
    *out_sess = nullptr;
    if (!nezha_iris_decode_ready()) return -19;
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);

    uint32_t hfiCodec = 0u;
    if (codec_fourcc == kVtpvAvcFourCC) hfiCodec = IRIS_HFI_CODEC_DEC_AVC;
    else if (codec_fourcc == kVtpvHevcFourCC) hfiCodec = IRIS_HFI_CODEC_DEC_HEVC;
    else if (codec_fourcc == kVtpvVp9FourCC) hfiCodec = IRIS_HFI_CODEC_DEC_VP9;
    else if (codec_fourcc == kVtpvAv1FourCC) hfiCodec = IRIS_HFI_CODEC_DEC_AV1;
    else return -95;

    if (!irisDimsValid(width, height)) return -22;
    if (nal_len_size == 0u || nal_len_size > 4u) nal_len_size = 4u;

    auto *s = static_cast<NezhaIrisDecSession *>(IOMallocData(sizeof(NezhaIrisDecSession)));
    if (!s) return -12;
    memset(s, 0, sizeof(*s));
    s->ctx = c;
    s->hfiCodec = hfiCodec;
    s->initW = width;
    s->initH = height;
    s->dispW = width;
    s->dispH = height;
    s->fwMinCount = 4u;
    s->nalLenSize = nal_len_size;
    s->needExtradata = true;
    s->cbs = *cbs;
    s->cbCtx = cb_ctx;
    s->lock = IOLockAlloc();
    if (!s->lock) { IOFreeData(s, sizeof(*s)); return -12; }

    if (extradata && extradata_len > 0u && extradata_len <= 65536u) {
        s->extradata = static_cast<uint8_t *>(IOMallocData(extradata_len));
        if (s->extradata) {
            memcpy(s->extradata, extradata, extradata_len);
            s->extradataLen = extradata_len;
            s->extradataCap = extradata_len;
        }
    }

    /* Wake Iris VPU40 if runtime-suspended and hold activeOpens guard until registered. */
    if (irisEnsurePoweredForOpen(c) != 0) {
        if (s->extradata) IOFreeData(s->extradata, s->extradataCap);
        IOLockFree(s->lock);
        IOFreeData(s, sizeof(*s));
        return -5;
    }

    /* Register session in global table */
    IOLockLock(c->sessTblLock);
    int slot = -1;
    for (uint32_t i = 0; i < kMaxSessions; ++i) {
        if (!c->sessions[i]) { slot = (int)i; break; }
    }
    if (slot < 0) {
        IOLockUnlock(c->sessTblLock);
        irisFinishOpenGuard(c, false);
        if (s->extradata) IOFreeData(s->extradata, s->extradataCap);
        IOLockFree(s->lock);
        IOFreeData(s, sizeof(*s));
        return -28;
    }
    s->sessionId = c->nextSessionId++;
    if (!s->sessionId) s->sessionId = c->nextSessionId++;
    c->sessions[slot] = s;
    __atomic_fetch_add(&c->activeSessions, 1u, __ATOMIC_ACQ_REL);
    IOLockUnlock(c->sessTblLock);
    irisFinishOpenGuard(c, true);

    /* Allocate 8 input bitstream DMA slots (512 KiB each for <=1080p = 4 MiB total, 1 MiB for >1080p;
     * grows dynamically if an individual IDR exceeds slot size). */
    const uint32_t inSlotBytes = (width > 1920u || height > 1088u) ? (1u << 20) : (512u << 10);
    int rc = 0;
    for (uint32_t i = 0; !rc && i < kNumInSlots; ++i)
        rc = irisAllocIntBuf(c, inSlotBytes, &s->inSlots[i].dma);

    /* Open HFI session */
    if (!rc) rc = irisSendSessOpen(c, s->sessionId);
    if (!rc && (!waitFlag(s, &s->openDone, 1000u) || !s->openOk)) rc = -5;
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_CODEC, IRIS_HFI_PORT_NONE, IRIS_HFI_PAYLOAD_U32_ENUM, hfiCodec);
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_DEC_DEFAULT_HEADER, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, 0u);

    /* Set initial PORT_BITSTREAM input properties.
     * Use Linux DEFAULT 320x240 (or 128x128 if stream is 320x240/320x256) so firmware ALWAYS sees
     * a mismatch against real SPS/VPS/SeqHdr dimensions and reliably fires HFI_CMD_SETTINGS_CHANGE (PSC)! */
    const uint32_t align = (hfiCodec == IRIS_HFI_CODEC_DEC_HEVC) ? 32u : 16u;
    const uint32_t aw = (width + align - 1u) & ~(align - 1u);
    const uint32_t ah = (height + align - 1u) & ~(align - 1u);
    const bool isProbeRes = (aw == 320u && (ah == 240u || ah == 256u));
    const uint32_t probeW = isProbeRes ? 128u : 320u;
    const uint32_t probeH = isProbeRes ? 128u : ((hfiCodec == IRIS_HFI_CODEC_DEC_HEVC) ? 256u : 240u);
    const uint32_t resPacked = (probeW << 16) | probeH;
    const uint32_t cropRB = 0u;
    uint32_t prof = 4u, lvl = 18u, tier = 1u, initFwMin = 4u;
    if (hfiCodec == IRIS_HFI_CODEC_DEC_HEVC) {
        prof = 0u; lvl = 11u; tier = 1u; initFwMin = 4u;
    } else if (hfiCodec == IRIS_HFI_CODEC_DEC_VP9) {
        prof = 0u; lvl = 11u; tier = 0u; initFwMin = 9u;
    } else if (hfiCodec == IRIS_HFI_CODEC_DEC_AV1) {
        /* SM8850 Canoe max AV1 level is HFI_AV1_LEVEL_6_0 = 16 (msm_vidc_canoe.c:2992). */
        prof = 0u; lvl = 16u; tier = 0u; initFwMin = 4u;
    }
    const uint32_t colorInfo = (5u << 26); /* unspecified */

    s->subcr.bitstream_resolution = resPacked;
    s->subcr.crop_offsets[0] = 0u;
    s->subcr.crop_offsets[1] = cropRB;
    s->subcr.bit_depth = IRIS_HFI_BIT_DEPTH_8;
    s->subcr.coded_frames = IRIS_HFI_CODED_PROGRESSIVE;
    s->subcr.fw_min_count = initFwMin;
    s->subcr.pic_order_cnt = 0u;
    s->subcr.profile = prof;
    s->subcr.level = lvl;
    s->subcr.tier = tier;
    s->subcr.color_info = colorInfo;
    s->subcr.film_grain = 0u;
    s->subcr.super_block = 0u;

    /* Match Xiaomi msm_vdec.c:1609-1664 exact order:
     * 1. Session-level caps (BUF_HOST_MAX_COUNT, START_RAP, DECODE_ORDER, AV1 DRAP/OP_POINT)
     * 2. Input internal buffers (STAGE/PIPE + PERSIST + BIN/COMV/NON_COMV/LINE/PARTIAL)
     * 3. SUBSCRIBE_MODE(PSC) FIRST, then initial PSC property values (msm_vdec.c:984-1007)
     * 4. SUBSCRIBE_MODE(PROP) + CMD_START(PORT_BITSTREAM) */
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_BUF_HOST_MAX_COUNT, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, 64u);
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_DEC_START_RAP, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, 1u);
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_DECODE_ORDER_OUTPUT, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, 1u);
    if (!rc && hfiCodec == IRIS_HFI_CODEC_DEC_AV1) {
        rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_AV1_DRAP_CONFIG, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, 0u);
        if (!rc)
            rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_AV1_OP_POINT, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, 0u);
    }

    if (!rc) rc = ensureInputInternalBufs(s, probeW, probeH, initFwMin);

    if (!rc) rc = irisSendSubscribePsc(c, s->sessionId, hfiCodec, IRIS_HFI_PORT_BITSTREAM);
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_BITSTREAM_RES, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, resPacked);
    if (!rc) rc = irisSendPropU64(c, s->sessionId, IRIS_HFI_PROP_CROP_OFFSETS, IRIS_HFI_PORT_BITSTREAM, 0u, cropRB);
    if (!rc && hfiCodec != IRIS_HFI_CODEC_DEC_AVC)
        rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_BIT_DEPTH, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, IRIS_HFI_BIT_DEPTH_8);
    if (!rc && hfiCodec == IRIS_HFI_CODEC_DEC_AVC)
        rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_CODED_FRAMES, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, IRIS_HFI_CODED_PROGRESSIVE);
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_BUF_FW_MIN_OUT_CNT, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, initFwMin);
    if (!rc && hfiCodec == IRIS_HFI_CODEC_DEC_AVC)
        rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_PIC_ORDER_CNT_TYPE, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, 0u);
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_PROFILE, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32_ENUM, prof);
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_LEVEL, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32_ENUM, lvl);
    if (!rc && (hfiCodec == IRIS_HFI_CODEC_DEC_HEVC || hfiCodec == IRIS_HFI_CODEC_DEC_AV1))
        rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_TIER, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32_ENUM, tier);
    if (!rc && hfiCodec == IRIS_HFI_CODEC_DEC_AV1) {
        rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_AV1_FILM_GRAIN, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32_ENUM, 0u);
        if (!rc)
            rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_AV1_SUPER_BLOCK, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32_ENUM, 0u);
    }
    if (!rc && hfiCodec != IRIS_HFI_CODEC_DEC_VP9)
        rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_SIGNAL_COLOR_INFO, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_32_PACKED, colorInfo);
    if (!rc) rc = irisSendSubscribeProp(c, s->sessionId, hfiCodec, IRIS_HFI_PORT_BITSTREAM);
    if (!rc) {
        rc = irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_START,
                             IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                             IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
    }
    if (!rc && !waitFlag(s, &s->startInDone, 1000u)) rc = -60;
    if (!rc) s->inputStarted = true;

    /* Launch dedicated per-session worker thread for PSC & frame emission */
    if (!rc) {
        thread_t wthr = THREAD_NULL;
        kern_return_t kr = kernel_thread_start(irisSessionWorker, s, &wthr);
        if (kr == KERN_SUCCESS && wthr != THREAD_NULL) {
            thread_deallocate(wthr);
        } else {
            s->workerExited = true;
            rc = -12;
        }
    } else {
        s->workerExited = true;
    }

    if (rc != 0) {
        printf("NEZHA IRIS VPU4: dec_open fail sid=%u codec=%u %ux%u rc=%d\n",
               s->sessionId, hfiCodec, width, height, rc);
        irisDumpHwState(c, "dec_open_fail");
        nezha_iris_dec_close(s);
        return rc;
    }

    const char *codecName = "AVC";
    if (hfiCodec == IRIS_HFI_CODEC_DEC_HEVC) codecName = "HEVC";
    else if (hfiCodec == IRIS_HFI_CODEC_DEC_VP9) codecName = "VP9";
    else if (hfiCodec == IRIS_HFI_CODEC_DEC_AV1) codecName = "AV1";
    printf("NEZHA IRIS VPU4: dec_open OK sid=%u codec=%s %ux%u extra=%uB nalSz=%u\n",
           s->sessionId, codecName,
           width, height, s->extradataLen, s->nalLenSize);
    *out_sess = s;
    return 0;
}

extern "C" int nezha_iris_dec_update_extradata(NezhaIrisDecSession *s,
                                               const uint8_t *extradata, uint32_t extradata_len,
                                               uint8_t nal_len_size)
{
    if (!s || !extradata || !extradata_len || extradata_len > 65536u) return -22;
    uint8_t *nb = static_cast<uint8_t *>(IOMallocData(extradata_len));
    if (!nb) return -12;
    memcpy(nb, extradata, extradata_len);
    IOLockLock(s->lock);
    uint8_t *old = s->extradata;
    uint32_t oldCap = s->extradataCap;
    s->extradata = nb;
    s->extradataLen = extradata_len;
    s->extradataCap = extradata_len;
    if (nal_len_size >= 1u && nal_len_size <= 4u) s->nalLenSize = nal_len_size;
    s->needExtradata = true;
    IOLockUnlock(s->lock);
    if (old) IOFreeData(old, oldCap);
    return 0;
}

extern "C" int nezha_iris_dec_decode(NezhaIrisDecSession *s, uint64_t frame_id, uint32_t decode_flags,
                                     const uint8_t *avcc_data, uint32_t avcc_len, uint32_t *out_info_flags)
{
    if (out_info_flags) *out_info_flags = 0u;
    if (!s || !avcc_data || !avcc_len) return -22;
    if (!nezha_iris_decode_ready()) return -19;

    /* NEVER block inside sel3! Try to grab a free DMA slot immediately (only if overflow FIFO
     * is empty so strict decode order is preserved). Otherwise enqueue into pendingBs FIFO and
     * let irisSessionWorker submit as slots free up! */
    int slotIdx = -1;
    IOLockLock(s->lock);
    s->lastDecodeFlags = decode_flags;
    const bool fail = s->failed || s->closing;
    const bool drainActive = s->draining || s->drainReqPending;
    const uint32_t snapDrainGen = s->drainGen;
    const bool forceExtra = s->needExtradata || drainActive;
    if (!fail && !s->pendingBsHead && !drainActive) {
        for (uint32_t i = 0; i < kNumInSlots; ++i) {
            if (!s->inSlots[i].inUse) {
                s->inSlots[i].inUse = true;
                slotIdx = (int)i;
                break;
            }
        }
    }
    const uint32_t curPending = s->pendingBsCount;
    const uint32_t extraLenSnap = s->extradataLen;
    if (!fail && s->needExtradata && !drainActive) s->needExtradata = false;
    IOLockUnlock(s->lock);
    if (fail) return -5;

    const uint32_t worstNeed = avcc_len + extraLenSnap + 4096u;
    if (worstNeed > (8u << 20)) {
        if (slotIdx >= 0) {
            IOLockLock(s->lock); s->inSlots[slotIdx].inUse = false; IOLockUnlock(s->lock);
        }
        return -27;
    }

    int isIdr = 0;
    uint32_t annexLen = 0u;
    if (slotIdx >= 0) {
        IrisInSlot &in = s->inSlots[slotIdx];
        if (worstNeed > in.dma.allocBytes) {
            irisFreeIntBuf(s->ctx, &in.dma);
            if (irisAllocIntBuf(s->ctx, (worstNeed + 65535u) & ~65535u, &in.dma) != 0) {
                IOLockLock(s->lock); in.inUse = false; IOLockUnlock(s->lock);
                return -12;
            }
        }
        annexLen = nezha_iris_nalu_to_annexb(
            s->hfiCodec, s->nalLenSize, avcc_data, avcc_len,
            s->extradata, s->extradataLen, forceExtra ? 1 : 0, 1,
            in.dma.va, in.dma.allocBytes, &isIdr);
        if (!annexLen) {
            IOLockLock(s->lock); in.inUse = false; IOLockUnlock(s->lock);
            return -22;
        }
        dcacheCleanRange(in.dma.va, annexLen);

        IrisHfiBuffer hb;
        memset(&hb, 0, sizeof(hb));
        hb.type = IRIS_HFI_BUF_BITSTREAM;
        hb.index = (uint32_t)slotIdx;
        hb.base_address = in.dma.iova;
        hb.buffer_size = (in.dma.allocBytes + 255u) & ~255u;
        hb.data_size = annexLen;
        hb.timestamp = frame_id;
        hb.flags = IRIS_HFI_BUF_HOST_CB_NON_SECURE;
        int rc = irisSendBuffer(s->ctx, s->sessionId, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_HOST_INTR_REQ, &hb);
        if (rc != 0) {
            IOLockLock(s->lock); in.inUse = false; IOLockUnlock(s->lock);
            return rc;
        }
    } else {
        if (curPending >= kMaxPendingBs) return -28;
        const uint32_t nodeBytes = (uint32_t)sizeof(PendingBsNode) + worstNeed;
        auto *node = static_cast<PendingBsNode *>(IOMallocData(nodeBytes));
        if (!node) return -12;
        node->next = nullptr;
        node->frameId = frame_id;
        node->allocBytes = nodeBytes;
        node->drainGen = snapDrainGen;
        annexLen = nezha_iris_nalu_to_annexb(
            s->hfiCodec, s->nalLenSize, avcc_data, avcc_len,
            s->extradata, s->extradataLen, forceExtra ? 1 : 0, 1,
            node->data, worstNeed, &isIdr);
        if (!annexLen) {
            IOFreeData(node, nodeBytes);
            return -22;
        }
        node->annexLen = annexLen;
        IOLockLock(s->lock);
        if (s->failed || s->closing) {
            IOLockUnlock(s->lock);
            IOFreeData(node, nodeBytes);
            return -5;
        }
        if (s->pendingBsTail) s->pendingBsTail->next = node;
        else s->pendingBsHead = node;
        s->pendingBsTail = node;
        s->pendingBsCount++;
        thread_wakeup((event_t)&s->workerEv);
        IOLockUnlock(s->lock);
    }

    IOLockLock(s->lock);
    s->framesSubmitted++;
    const uint64_t subCount = s->framesSubmitted;
    const bool failedNow = s->failed;
    IOLockUnlock(s->lock);

    if (subCount <= 4u) {
        printf("NEZHA IRIS VPU4: sid=%u queued BITSTREAM #%llu frameId=%llu dflags=0x%x avcc=%u annex=%u idr=%d q=%u\n",
               s->sessionId, (unsigned long long)subCount, (unsigned long long)frame_id,
               decode_flags, avcc_len, annexLen, isIdr, (slotIdx < 0) ? 1u : 0u);
        if (s->hfiCodec == IRIS_HFI_CODEC_DEC_AVC && subCount == 1u && slotIdx >= 0) {
            const uint8_t *p = s->inSlots[slotIdx].dma.va;
            const uint32_t n = (annexLen < 48u) ? annexLen : 48u;
            char hex[148];
            uint32_t o = 0u;
            for (uint32_t k = 0; k < n && o + 3u < sizeof(hex); ++k)
                o += (uint32_t)snprintf(hex + o, sizeof(hex) - o, "%02x%s", p[k], (k + 1u < n) ? " " : "");
            printf("NEZHA IRIS VPU4: sid=%u AVC#1 hdr(%uB): %s\n", s->sessionId, n, hex);
        }
    }

    if (out_info_flags) *out_info_flags = (decode_flags & 1u) ? 1u : 0u;
    return failedNow ? -5 : 0;
}

extern "C" int nezha_iris_dec_drain(NezhaIrisDecSession *s, uint64_t reply_id)
{
    if (!s || !nezha_iris_decode_ready()) return 1;
    IOLockLock(s->lock);
    if (!s->inputStarted || s->failed || s->closing || s->framesSubmitted == 0u) {
        IOLockUnlock(s->lock);
        return 1; /* Nothing to drain: never send HFI_CMD_DRAIN to an empty session! */
    }
    bool anyOutputPending = (s->pendingBsCount > 0u) || s->draining || s->pscPending || s->opscPending;
    for (uint32_t i = 0u; !anyOutputPending && i < s->numOutSlots; ++i)
        if (s->outSlots[i].readyToEmit) anyOutputPending = true;
    if (!anyOutputPending && s->framesEmitted >= s->framesSubmitted) {
        IOLockUnlock(s->lock);
        return 1; /* All submitted frames already emitted: skip redundant HFI_CMD_DRAIN/RESUME! */
    }
    if (s->drainReplyCount >= NezhaIrisDecSession::kMaxDrainReplies) {
        IOLockUnlock(s->lock);
        return 1;
    }
    s->drainReplyIds[s->drainReplyCount++] = reply_id;
    if (!s->drainReqPending) {
        const uint64_t now = nowUs();
        s->drainReqPending = true;
        s->drainGen++;
        s->drainTargetSubmitted = s->framesSubmitted;
        s->drainGraceDeadline = now + 80000ULL;
        s->drainDeadline = now + 500000ULL;
    }
    thread_wakeup((event_t)&s->workerEv);
    IOLockUnlock(s->lock);
    return 0; /* Deferred: irisSessionWorker will call cbs.drain_done() after drain + 'Demt'. */
}

extern "C" void nezha_iris_dec_close(NezhaIrisDecSession *s)
{
    if (!s) return;
    IrisCtx *c = s->ctx;

    IOLockLock(s->lock);
    s->closing = true;
    thread_wakeup((event_t)&s->workerEv);
    thread_wakeup((event_t)&s->waitEv);
    IOLockUnlock(s->lock);

    /* The worker may sit in a guest round-trip ('Dbuf'/'Demt', 2 s deadline each) that the guest
     * cannot answer while it is blocked in this very close ('dinv'/'Dsta'). Abort those waits, then
     * wait for the worker to exit before touching any slot: tearing down beside a live worker let it
     * flush a zero-copy surface whose wiring the teardown had already completed (root-362 panic
     * "IOGMD: not wired for the IODMACommand" in irisSessionWorker -> flushMemDescDcache) and,
     * after IOFreeData(s), run on freed session memory. */
    if (s->cbs.abort_waits) s->cbs.abort_waits(s->cbCtx);

    IOLockLock(s->lock);
    const uint64_t wStart = nowUs();
    uint64_t wNextLog = wStart + 2000000ULL;
    while (!s->workerExited) {
        const uint64_t wNow = nowUs();
        if (wNow >= wStart + 30000000ULL) break;
        if (wNow >= wNextLog) {
            printf("NEZHA IRIS VPU4: dec_close sid=%u waiting for worker %llu ms\n",
                   s->sessionId, (unsigned long long)((wNow - wStart) / 1000ULL));
            wNextLog = wNow + 2000000ULL;
        }
        assert_wait_timeout((event_t)&s->waitEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
        IOLockUnlock(s->lock);
        thread_block(THREAD_CONTINUE_NULL);
        IOLockLock(s->lock);
    }
    if (!s->workerExited) {
        /* Never race a live worker: leak the session (its slots stay wired and mapped) instead. */
        IOLockUnlock(s->lock);
        printf("NEZHA IRIS VPU4: dec_close sid=%u worker did not exit in 30 s; session leaked\n", s->sessionId);
        return;
    }
    const uint64_t wMs = (nowUs() - wStart) / 1000ULL;
    if (wMs >= 100u)
        printf("NEZHA IRIS VPU4: dec_close sid=%u worker exit took %llu ms\n", s->sessionId, (unsigned long long)wMs);
    const bool hadOut = s->outputStarted || s->rawStartSent;
    const bool hadIn  = s->inputStarted;
    IOLockUnlock(s->lock);

    /* Always STOP + CLOSE the firmware session while VPU is alive (even if s->failed was set
     * during an interrupted PSC/decode!) BEFORE unmapping SMMU pages out from under VPU DMA. */
    if (c && nezha_iris_decode_ready()) {
        uint64_t stopOutMs = 0u, stopInMs = 0u, closeMs = 0u;
        bool stopOutOk = !hadOut, stopInOk = !hadIn, closeOk = false;
        if (hadOut) {
            const uint64_t t0 = nowUs();
            (void)irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_STOP,
                                  IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                                  IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
            const uint64_t dl = t0 + 1000000ULL;
            IOLockLock(s->lock);
            while (!s->stopOutDone && nezha_iris_decode_ready() && nowUs() < dl) {
                assert_wait_timeout((event_t)&s->waitEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
                IOLockUnlock(s->lock); thread_block(THREAD_CONTINUE_NULL); IOLockLock(s->lock);
            }
            stopOutOk = s->stopOutDone;
            IOLockUnlock(s->lock);
            stopOutMs = (nowUs() - t0) / 1000ULL;
        }
        if (hadIn) {
            const uint64_t t0 = nowUs();
            (void)irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_STOP,
                                  IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                                  IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
            const uint64_t dl = t0 + 1000000ULL;
            IOLockLock(s->lock);
            while (!s->stopInDone && nezha_iris_decode_ready() && nowUs() < dl) {
                assert_wait_timeout((event_t)&s->waitEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
                IOLockUnlock(s->lock); thread_block(THREAD_CONTINUE_NULL); IOLockLock(s->lock);
            }
            stopInOk = s->stopInDone;
            IOLockUnlock(s->lock);
            stopInMs = (nowUs() - t0) / 1000ULL;
        }
        {
            const uint64_t t0 = nowUs();
            (void)irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_CLOSE,
                                  IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                                  IRIS_HFI_PORT_NONE, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
            const uint64_t dl = t0 + 1000000ULL;
            IOLockLock(s->lock);
            while (!s->closeDone && nezha_iris_decode_ready() && nowUs() < dl) {
                assert_wait_timeout((event_t)&s->waitEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
                IOLockUnlock(s->lock); thread_block(THREAD_CONTINUE_NULL); IOLockLock(s->lock);
            }
            closeOk = s->closeDone;
            IOLockUnlock(s->lock);
            closeMs = (nowUs() - t0) / 1000ULL;
        }
        if (!stopOutOk || !stopInOk || !closeOk || stopOutMs >= 100u || stopInMs >= 100u || closeMs >= 100u) {
            printf("NEZHA IRIS VPU4: dec_close sid=%u slow/timeout stopOut=%d(%llums) stopIn=%d(%llums) close=%d(%llums)\n",
                   s->sessionId, stopOutOk ? 1 : 0, (unsigned long long)stopOutMs,
                   stopInOk ? 1 : 0, (unsigned long long)stopInMs,
                   closeOk ? 1 : 0, (unsigned long long)closeMs);
        }
    }

    if (c) {
        IOLockLock(c->sessTblLock);
        for (uint32_t i = 0; i < kMaxSessions; ++i) {
            if (c->sessions[i] == s) {
                c->sessions[i] = nullptr;
                if (__atomic_load_n(&c->activeSessions, __ATOMIC_ACQUIRE) > 0u)
                    __atomic_fetch_sub(&c->activeSessions, 1u, __ATOMIC_ACQ_REL);
            }
        }
        IOLockUnlock(c->sessTblLock);
        irisMarkSessionClosed(c);
    }

    /* Discard any still-held guest output IOSurfaces, unmap Bank11 slots, and free staging + DPBs. */
    releaseAllOutputSlotsAndDpbs(s);

    while (s->pendingBsHead) {
        PendingBsNode *n = s->pendingBsHead;
        s->pendingBsHead = n->next;
        IOFreeData(n, n->allocBytes);
    }
    s->pendingBsTail = nullptr;
    s->pendingBsCount = 0u;

    if (c) {
        for (uint32_t i = 0; i < NezhaIrisDecSession::kMaxPendingFree; ++i) irisFreeIntBuf(c, &s->pendingFree[i]);
        irisFreeIntBuf(c, &s->bufPartial);
        irisFreeIntBuf(c, &s->bufLine);
        irisFreeIntBuf(c, &s->bufNonComv);
        irisFreeIntBuf(c, &s->bufComv);
        irisFreeIntBuf(c, &s->bufBin);
        irisFreeIntBuf(c, &s->bufPersist);
        for (uint32_t i = 0; i < kNumInSlots; ++i) irisFreeIntBuf(c, &s->inSlots[i].dma);
    }

    printf("NEZHA IRIS VPU4: dec_close sid=%u submitted=%llu emitted=%llu\n",
           s->sessionId, (unsigned long long)s->framesSubmitted, (unsigned long long)s->framesEmitted);

    if (s->extradata) IOFreeData(s->extradata, s->extradataCap);
    if (s->lock) IOLockFree(s->lock);
    IOFreeData(s, sizeof(*s));
}

/* ---------- Public C Encode Bridge (NezhaIrisEncode.h) ---------- */
namespace {

static int encQueueBsSlot(NezhaIrisDecSession *s, uint32_t idx)
{
    IrisEncState *es = s->enc;
    if (!es || idx >= kEncBsPoolCount) return -22;
    IrisEncBsSlot &slot = es->bsPool[idx];
    if (!slot.dma.desc || slot.queued) return 0;

    IrisHfiBuffer hb;
    memset(&hb, 0, sizeof(hb));
    hb.type = IRIS_HFI_BUF_BITSTREAM;
    hb.index = idx;
    hb.base_address = slot.dma.iova;
    hb.buffer_size = slot.dma.reqBytes;
    hb.flags = IRIS_HFI_BUF_HOST_CB_NON_SECURE;

    IOLockLock(s->lock);
    slot.queued = true;
    slot.done = false;
    IOLockUnlock(s->lock);

    int rc = irisSendBuffer(s->ctx, s->sessionId, IRIS_HFI_PORT_BITSTREAM,
                            IRIS_HFI_HOST_INTR_REQ, &hb);
    if (rc != 0) {
        IOLockLock(s->lock);
        slot.queued = false;
        IOLockUnlock(s->lock);
    }
    return rc;
}

static int encUpdateStrideScan(NezhaIrisDecSession *s, uint32_t stride, uint32_t scanY)
{
    IrisEncState *es = s->enc;
    if (!es) return -22;
    if (stride == es->curStride && scanY == es->curScanY) return 0;
    const uint32_t yPacked  = (stride << 16) | scanY;
    const uint32_t uvPacked = (stride << 16) | (scanY / 2u);
    int rc = irisSendPropU64(s->ctx, s->sessionId, IRIS_HFI_PROP_LINEAR_STRIDE_SCAN,
                             IRIS_HFI_PORT_RAW, yPacked, uvPacked);
    if (rc == 0) {
        es->curStride = stride;
        es->curScanY  = scanY;
    }
    return rc;
}

// IOSurfaceLockOptions read-only bit. The RAW input is read by the encoder
// or copied to staging, so its IOSurface seed should not advance here.
static constexpr uint32_t kIrisRawInputSurfaceLockOptions = 1u;

static int encCopyNv12ToStaging(IrisEncState *es, const NezhaIrisEncFrameIn *in)
{
    const uint32_t w = es->cfg.width;
    const uint32_t h = es->cfg.height;
    const uint32_t uvH = (h + 1u) >> 1;
    const uint32_t dstStride = es->sz.nv12_stride;
    const uint32_t dstScanY  = es->sz.nv12_scan_y;
    uint8_t *dstY  = es->rawStaging.va;
    uint8_t *dstUv = es->rawStaging.va + (size_t)dstStride * dstScanY;
    if (!dstY) return -12;

    if (in->memDesc) {
        auto *mem = static_cast<IOMemoryDescriptor *>(in->memDesc);
        if (in->surface)
            (void)native_legacy_surface_lock(static_cast<OSObject *>(in->surface), kIrisRawInputSurfaceLockOptions);
        if (mem->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            if (in->surface)
                (void)native_legacy_surface_unlock(static_cast<OSObject *>(in->surface), kIrisRawInputSurfaceLockOptions);
            return -12;
        }
        IOMemoryMap *map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
        if (!map) {
            mem->complete(kIODirectionInOut);
            if (in->surface)
                (void)native_legacy_surface_unlock(static_cast<OSObject *>(in->surface), kIrisRawInputSurfaceLockOptions);
            return -12;
        }
        const uint8_t *src = reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
        const uint64_t total = in->totalBytes ? in->totalBytes : mem->getLength();
        if (!src || in->p0Stride < w || in->p1Stride < w) {
            map->release();
            mem->complete(kIODirectionInOut);
            if (in->surface)
                (void)native_legacy_surface_unlock(static_cast<OSObject *>(in->surface), kIrisRawInputSurfaceLockOptions);
            return -22;
        }
        for (uint32_t y = 0u; y < h; ++y) {
            const uint64_t sOff = in->p0Offset + (uint64_t)y * in->p0Stride;
            if (sOff + w <= total)
                memcpy(dstY + (size_t)y * dstStride, src + sOff, w);
        }
        for (uint32_t y = 0u; y < uvH; ++y) {
            const uint64_t sOff = in->p1Offset + (uint64_t)y * in->p1Stride;
            if (sOff + w <= total)
                memcpy(dstUv + (size_t)y * dstStride, src + sOff, w);
        }
        if (es->pixLogCount < 2u) {
            const uint32_t pixIdx = ++es->pixLogCount;
            const uint32_t midY = h >> 1;
            const uint32_t midX = w >> 1;
            const uint8_t *rowY = dstY + (size_t)midY * dstStride;
            const uint8_t *rowUv = dstUv + (size_t)(midY >> 1) * dstStride;
            uint8_t mnY = 0xffu, mxY = 0u;
            for (uint32_t xi = 0u; xi < w; xi += 8u) {
                if (rowY[xi] < mnY) mnY = rowY[xi];
                if (rowY[xi] > mxY) mxY = rowY[xi];
            }
            printf("NEZHA IRIS VPU4: enc_in PIX#%u %ux%u str=%llu/%llu off=%llu/%llu Y=[%02x,%02x,%02x] mm=%02x..%02x UV=(%02x,%02x)\n",
                   pixIdx, w, h,
                   (unsigned long long)in->p0Stride, (unsigned long long)in->p1Stride,
                   (unsigned long long)in->p0Offset, (unsigned long long)in->p1Offset,
                   rowY[0], rowY[midX], rowY[w > 4u ? w - 4u : 0u], mnY, mxY,
                   rowUv[midX & ~1u], rowUv[(midX & ~1u) + 1u]);
        }
        map->release();
        mem->complete(kIODirectionInOut);
        if (in->surface)
            (void)native_legacy_surface_unlock(static_cast<OSObject *>(in->surface), kIrisRawInputSurfaceLockOptions);
    } else if (in->yBuf && in->uvBuf) {
        if (in->strideY < w || in->strideUV < w) return -22;
        for (uint32_t y = 0u; y < h; ++y)
            memcpy(dstY + (size_t)y * dstStride, in->yBuf + (size_t)y * in->strideY, w);
        for (uint32_t y = 0u; y < uvH; ++y)
            memcpy(dstUv + (size_t)y * dstStride, in->uvBuf + (size_t)y * in->strideUV, w);
    } else {
        return -22;
    }

    dcacheCleanRange(es->rawStaging.va, es->sz.nv12_size);
    return 0;
}

static bool waitEncStopClose(NezhaIrisDecSession *s, const bool *flag, uint32_t timeoutMs)
{
    const uint64_t dl = nowUs() + (uint64_t)timeoutMs * 1000ULL;
    IOLockLock(s->lock);
    while (!*flag && !s->failed && nowUs() < dl) {
        assert_wait_timeout((event_t)&s->waitEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
        IOLockUnlock(s->lock);
        thread_block(THREAD_CONTINUE_NULL);
        IOLockLock(s->lock);
    }
    const bool ok = *flag;
    IOLockUnlock(s->lock);
    return ok;
}

} // namespace

extern "C" bool nezha_iris_encode_available(void)
{
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);
    if (!c || reinterpret_cast<uintptr_t>(c) <= 1u) return false;
    return __atomic_load_n(&c->ready, __ATOMIC_ACQUIRE) != 0u && c->encEnabled != 0u;
}

extern "C" int nezha_iris_encode_open(const NezhaIrisEncConfig *cfg,
                                      NezhaIrisEncSession **out_sess)
{
    if (!cfg || !out_sess) return -22;
    *out_sess = nullptr;
    if (!nezha_iris_encode_available()) return -19;
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);

    uint32_t hfiCodec = 0u;
    if (cfg->codec == NEZHA_IRIS_ENC_CODEC_H264) hfiCodec = IRIS_HFI_CODEC_ENC_AVC;
    else if (cfg->codec == NEZHA_IRIS_ENC_CODEC_HEVC) hfiCodec = IRIS_HFI_CODEC_ENC_HEVC;
    else return -95;

    if (!irisDimsValid(cfg->width, cfg->height))
        return -22;

    NezhaIrisEncBufSizes sz;
    const uint32_t stage = nezha_iris_enc_select_stage(cfg->rcMode);
    if (nezha_iris_vpu40_enc_buf_sizes(hfiCodec, cfg->width, cfg->height, stage, cfg->rcMode, &sz) != 0)
        return -22;

    auto *s = static_cast<NezhaIrisDecSession *>(IOMallocData(sizeof(NezhaIrisDecSession)));
    if (!s) return -12;
    memset(s, 0, sizeof(*s));
    auto *es = static_cast<IrisEncState *>(IOMallocData(sizeof(IrisEncState)));
    if (!es) { IOFreeData(s, sizeof(*s)); return -12; }
    memset(es, 0, sizeof(*es));

    s->ctx = c;
    s->hfiCodec = hfiCodec;
    s->isEncode = true;
    s->enc = es;
    s->initW = cfg->width;
    s->initH = cfg->height;
    s->dispW = cfg->width;
    s->dispH = cfg->height;
    s->codedW = sz.coded_w;
    s->codedH = sz.coded_h;
    s->workerExited = true; /* Encoder runs synchronously without a separate decode worker */
    s->lock = IOLockAlloc();
    es->opLock = IOLockAlloc();
    if (!s->lock || !es->opLock) {
        if (es->opLock) IOLockFree(es->opLock);
        if (s->lock) IOLockFree(s->lock);
        IOFreeData(es, sizeof(*es));
        IOFreeData(s, sizeof(*s));
        return -12;
    }

    es->cfg = *cfg;
    if (!es->cfg.fpsNum) es->cfg.fpsNum = 30u;
    if (!es->cfg.fpsDen) es->cfg.fpsDen = 1u;
    if (!es->cfg.bitrate) es->cfg.bitrate = 4000000u;
    if (!es->cfg.gopFrames) es->cfg.gopFrames = 60u;
    es->sz = sz;
    es->curStride = sz.nv12_stride;
    es->curScanY  = sz.nv12_scan_y;

    /* Wake Iris VPU40 if runtime-suspended and hold activeOpens guard until registered. */
    if (irisEnsurePoweredForOpen(c) != 0) {
        IOLockFree(es->opLock);
        IOLockFree(s->lock);
        IOFreeData(es, sizeof(*es));
        IOFreeData(s, sizeof(*s));
        return -5;
    }

    /* Register encoder session in global session table */
    IOLockLock(c->sessTblLock);
    int slot = -1;
    for (uint32_t i = 0; i < kMaxSessions; ++i) {
        if (!c->sessions[i]) { slot = (int)i; break; }
    }
    if (slot < 0) {
        IOLockUnlock(c->sessTblLock);
        irisFinishOpenGuard(c, false);
        IOLockFree(es->opLock);
        IOLockFree(s->lock);
        IOFreeData(es, sizeof(*es));
        IOFreeData(s, sizeof(*s));
        return -28;
    }
    s->sessionId = c->nextSessionId++;
    if (!s->sessionId) s->sessionId = c->nextSessionId++;
    c->sessions[slot] = s;
    __atomic_fetch_add(&c->activeSessions, 1u, __ATOMIC_ACQ_REL);
    IOLockUnlock(c->sessTblLock);
    irisFinishOpenGuard(c, true);

    /* Allocate internal & output DMA buffers in Bank11 non-secure IOVA arena */
    int rc = irisAllocIntBuf(c, sz.arp, &es->bufArp, false);
    if (!rc) rc = irisAllocIntBuf(c, sz.bin, &s->bufBin, false);
    if (!rc) rc = irisAllocIntBuf(c, sz.comv, &s->bufComv, false);
    if (!rc) rc = irisAllocIntBuf(c, sz.non_comv, &s->bufNonComv, false);
    if (!rc) rc = irisAllocIntBuf(c, sz.line, &s->bufLine, false);
    if (!rc) rc = irisAllocIntBuf(c, sz.dpb, &es->bufDpb, false);
    for (uint32_t i = 0u; !rc && i < kEncBsPoolCount; ++i)
        rc = irisAllocIntBuf(c, sz.bitstream, &es->bsPool[i].dma, true);

    /* Open HFI session */
    if (!rc) rc = irisSendSessOpen(c, s->sessionId);
    if (!rc && (!waitFlag(s, &s->openDone, 1000u) || !s->openOk)) rc = -5;

    /* Match Linux iris_venc_streamon_input -> iris_venc_streamon_output:
     * 1. PORT_NONE (CODEC, STAGE, PIPE) + PORT_RAW geometry -> ARP + START(PORT_RAW)
     * 2. PORT_BITSTREAM geometry (BITSTREAM_RES, CROP, FRAME_RATE, ...) + single clean RC caps
     *    (TOTAL_BITRATE, TOTAL_PEAK_BITRATE, RATE_CONTROL, TIME_DELTA_RC=0, CAC=0, BOOST=0,
     *     MAINTAIN_MIN_QUALITY=0, VBV_DELAY=120 for CBR, MAX_GOP, MIN/MAX_QP)
     * 3. Internal buffers (BIN, COMV_COUNT, COMV, NON_COMV, LINE, DPB) + START(PORT_BITSTREAM) */
    if (!rc) {
        IOLockLock(c->cmdLock);
        uint32_t n = nezha_iris_enc_hfi_build_port_none(&c->hfi, s->sessionId, &es->cfg,
                                                        c->cmdPktBuf, sizeof(c->cmdPktBuf));
        rc = n ? nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        IOLockUnlock(c->cmdLock);
    }
    if (!rc) {
        IOLockLock(c->cmdLock);
        uint32_t n = nezha_iris_enc_hfi_build_port_raw(&c->hfi, s->sessionId, &es->cfg,
                                                       es->curStride, es->curScanY,
                                                       c->cmdPktBuf, sizeof(c->cmdPktBuf));
        rc = n ? nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        IOLockUnlock(c->cmdLock);
    }
    if (!rc) rc = queueInternalBuf(s, IRIS_HFI_BUF_ARP, IRIS_HFI_PORT_NONE, 0u, &es->bufArp);

    if (!rc) {
        rc = irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_START,
                             IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                             IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
    }
    if (!rc && !waitFlag(s, &s->startOutDone, 1000u)) rc = -60;
    if (!rc) es->rawPortStarted = true;

    if (!rc) {
        IOLockLock(c->cmdLock);
        uint32_t n = nezha_iris_enc_hfi_build_port_bitstream(&c->hfi, s->sessionId, &es->cfg,
                                                             c->cmdPktBuf, sizeof(c->cmdPktBuf));
        rc = n ? nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        IOLockUnlock(c->cmdLock);
    }
    if (!rc) {
        IOLockLock(c->cmdLock);
        uint32_t n = nezha_iris_enc_hfi_build_rc_caps(&c->hfi, s->sessionId, &es->cfg,
                                                      c->cmdPktBuf, sizeof(c->cmdPktBuf));
        rc = n ? nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        IOLockUnlock(c->cmdLock);
    }

    /* Queue output-side internal scratch buffers on PORT_BITSTREAM (COMV_BUFFER_COUNT before COMV!) */
    if (!rc) rc = queueInternalBuf(s, IRIS_HFI_BUF_BIN, IRIS_HFI_PORT_BITSTREAM, 0u, &s->bufBin);
    if (!rc) {
        IOLockLock(c->cmdLock);
        uint32_t n = nezha_iris_enc_hfi_build_comv_count(&c->hfi, s->sessionId,
                                                         IRIS_HFI_ENC_COMV_COUNT,
                                                         c->cmdPktBuf, sizeof(c->cmdPktBuf));
        rc = n ? nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        IOLockUnlock(c->cmdLock);
    }
    if (!rc) rc = queueInternalBuf(s, IRIS_HFI_BUF_COMV, IRIS_HFI_PORT_BITSTREAM, 0u, &s->bufComv);
    if (!rc) rc = queueInternalBuf(s, IRIS_HFI_BUF_NON_COMV, IRIS_HFI_PORT_BITSTREAM, 0u, &s->bufNonComv);
    if (!rc) rc = queueInternalBuf(s, IRIS_HFI_BUF_LINE, IRIS_HFI_PORT_BITSTREAM, 0u, &s->bufLine);
    if (!rc) rc = queueInternalBuf(s, IRIS_HFI_BUF_DPB, IRIS_HFI_PORT_BITSTREAM, 0u, &es->bufDpb);

    if (!rc) {
        rc = irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_START,
                             IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                             IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
    }
    if (!rc && !waitFlag(s, &s->startInDone, 1000u)) rc = -60;
    if (!rc) es->bsPortStarted = true;

    /* Pre-queue 4 bitstream output pool buffers */
    for (uint32_t i = 0u; !rc && i < kEncBsPoolCount; ++i)
        rc = encQueueBsSlot(s, i);

    if (rc != 0) {
        printf("NEZHA IRIS VPU4: enc_open fail sid=%u codec=%u %ux%u rc=%d\n",
               s->sessionId, cfg->codec, cfg->width, cfg->height, rc);
        irisDumpHwState(c, "enc_open_fail");
        nezha_iris_encode_close(reinterpret_cast<NezhaIrisEncSession *>(s));
        return rc;
    }

    printf("NEZHA IRIS VPU4: enc_open OK sid=%u codec=%s %ux%u br=%u gop=%u rc=%u stage=%u\n",
           s->sessionId, (cfg->codec == NEZHA_IRIS_ENC_CODEC_HEVC) ? "HEVC" : "AVC",
           cfg->width, cfg->height, es->cfg.bitrate, es->cfg.gopFrames,
           es->cfg.rcMode, stage);
    *out_sess = reinterpret_cast<NezhaIrisEncSession *>(s);
    return 0;
}

extern "C" int nezha_iris_encode_set_param(NezhaIrisEncSession *sess,
                                           uint32_t param_id, uint64_t value)
{
    auto *s = reinterpret_cast<NezhaIrisDecSession *>(sess);
    if (!s || !s->isEncode || !s->enc || !s->ctx) return -22;
    if (!nezha_iris_encode_available()) return -19;
    IrisCtx *c = s->ctx;
    IrisEncState *es = s->enc;

    IOLockLock(es->opLock);
    IOLockLock(s->lock);
    const bool bad = s->failed || s->closing;
    IOLockUnlock(s->lock);
    if (bad) { IOLockUnlock(es->opLock); return -5; }

    int rc = 0;
    if (param_id == NEZHA_IRIS_ENC_PARAM_BITRATE) {
        const uint32_t newBr = (uint32_t)value;
        const bool isCbr = (es->cfg.rcMode == NEZHA_IRIS_ENC_RC_CBR_CFR ||
                            es->cfg.rcMode == NEZHA_IRIS_ENC_RC_CBR_VFR);
        const uint32_t newPeak = isCbr
            ? newBr
            : ((newBr > 146666666u) ? 220000000u : (newBr + (newBr / 2u)));
        const bool raising = (newBr > es->cfg.bitrate);
        IOLockLock(c->cmdLock);
        if (raising) {
            /* vpu40_2v.mbn requires peak >= target at every transition: raise PEAK before TARGET. */
            uint32_t np = nezha_iris_enc_hfi_build_dyn_param(
                &c->hfi, s->sessionId, NEZHA_IRIS_ENC_PARAM_PEAK_BITRATE, newPeak,
                c->cmdPktBuf, sizeof(c->cmdPktBuf));
            if (np) (void)nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, np);
        }
        uint32_t n = nezha_iris_enc_hfi_build_dyn_param(&c->hfi, s->sessionId, param_id, value,
                                                        c->cmdPktBuf, sizeof(c->cmdPktBuf));
        rc = n ? nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        if (rc == 0 && !raising) {
            uint32_t np = nezha_iris_enc_hfi_build_dyn_param(
                &c->hfi, s->sessionId, NEZHA_IRIS_ENC_PARAM_PEAK_BITRATE, newPeak,
                c->cmdPktBuf, sizeof(c->cmdPktBuf));
            if (np) (void)nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, np);
        }
        IOLockUnlock(c->cmdLock);
        if (rc == 0) {
            es->cfg.bitrate = newBr;
            es->cfg.peakBitrate = newPeak;
        }
    } else {
        IOLockLock(c->cmdLock);
        uint32_t n = nezha_iris_enc_hfi_build_dyn_param(&c->hfi, s->sessionId, param_id, value,
                                                        c->cmdPktBuf, sizeof(c->cmdPktBuf));
        rc = n ? nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        IOLockUnlock(c->cmdLock);
        if (rc == 0) {
            if (param_id == NEZHA_IRIS_ENC_PARAM_PEAK_BITRATE) es->cfg.peakBitrate = (uint32_t)value;
            else if (param_id == NEZHA_IRIS_ENC_PARAM_GOP_FRAMES) es->cfg.gopFrames = (uint32_t)value;
        }
    }
    printf("NEZHA IRIS VPU4: enc_set_param sid=%u pid=%u val=%llu rc=%d\n",
           s->sessionId, param_id, (unsigned long long)value, rc);
    IOLockUnlock(es->opLock);
    return rc;
}

extern "C" int nezha_iris_encode_frame(NezhaIrisEncSession *sess,
                                       const NezhaIrisEncFrameIn *in,
                                       NezhaIrisEncFrameOut *out)
{
    auto *s = reinterpret_cast<NezhaIrisDecSession *>(sess);
    if (!s || !s->isEncode || !s->enc || !s->ctx || !in || !out || !out->outBuf || !out->outCap)
        return -22;
    if (!nezha_iris_encode_available()) return -19;

    out->outLen = 0u;
    out->configLen = 0u;
    out->isKeyframe = 0u;
    out->ptsNs = in->ptsNs;
    out->hfiFlags = 0u;
    out->pictureType = 0u;

    IrisCtx *c = s->ctx;
    IrisEncState *es = s->enc;
    IOLockLock(es->opLock);

    IOLockLock(s->lock);
    const bool bad = s->failed || s->closing || !es->rawPortStarted || !es->bsPortStarted;
    IOLockUnlock(s->lock);
    if (bad) { IOLockUnlock(es->opLock); return -5; }

    /* Optional keyframe request before queuing raw input */
    if (in->forceKeyframe) {
        IOLockLock(c->cmdLock);
        uint32_t n = nezha_iris_enc_hfi_build_dyn_param(
            &c->hfi, s->sessionId, NEZHA_IRIS_ENC_PARAM_REQUEST_SYNC_FRAME,
            IRIS_HFI_SYNC_FRAME_WITH_SEQ_HDR, c->cmdPktBuf, sizeof(c->cmdPktBuf));
        int krc = n ? nezha_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        IOLockUnlock(c->cmdLock);
        if (krc != 0) { IOLockUnlock(es->opLock); return krc; }
    }

    /* Replenish any idle bitstream output pool slots */
    for (uint32_t i = 0u; i < kEncBsPoolCount; ++i) {
        if (!es->bsPool[i].queued && !es->bsPool[i].done)
            (void)encQueueBsSlot(s, i);
    }

    /* Map NV12 input surface zero-copy when aligned, otherwise copy into NV12 staging buffer */
    bool zeroCopy = false;
    uint32_t cbSlot = 0u, cbPages = 0u;
    uint64_t rawIova = 0u;
    uint32_t rawBufSize = 0u;
    IOMemoryDescriptor *zcMem = nullptr;
    OSObject *zcSurf = nullptr;
    int rc = 0;

    if (in->memDesc) {
        NezhaIrisOutputSurface sf = {};
        sf.surface = in->surface ? in->surface : in->memDesc;
        sf.mem_desc = in->memDesc;
        sf.planes = in->planes;
        sf.p0_offset = in->p0Offset;
        sf.p0_stride = in->p0Stride;
        sf.p1_offset = in->p1Offset;
        sf.p1_stride = in->p1Stride;
        sf.total_bytes = in->totalBytes ? in->totalBytes
                                        : static_cast<IOMemoryDescriptor *>(in->memDesc)->getLength();
        uint32_t zStr = 0u, zScan = 0u, zSz = 0u;
        if (surfaceMatchesZeroCopy(sf, es->cfg.width, es->cfg.height, false, &zStr, nullptr, &zScan, &zSz) &&
            zStr == es->curStride && zScan == es->curScanY) {
            zcMem = static_cast<IOMemoryDescriptor *>(in->memDesc);
            zcSurf = static_cast<OSObject *>(in->surface);
            if (zcSurf) (void)native_legacy_surface_lock(zcSurf, kIrisRawInputSurfaceLockOptions);
            if (zcMem->prepare(kIODirectionInOut) == kIOReturnSuccess) {
                /* Iris VPU4 SMMU DMA is non-coherent with CPU caches. CPU/Metal shadow
                 * writeback (e.g. AutoLoop NV12 conversion) leaves dirty Y/UV lines in
                 * CPU cache; clean & invalidate to PoC unconditionally before VPU4 DMA. */
                flushMemDescDcache(zcMem, sf.total_bytes);
                if (es->pixLogCount < 2u && zcSurf) {
                    const uint32_t pixIdx = ++es->pixLogCount;
                    IOMemoryMap *smap = zcMem->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
                    if (smap) {
                        const auto *base = reinterpret_cast<const uint8_t *>(smap->getVirtualAddress());
                        const uint32_t w = es->cfg.width ? es->cfg.width : 16u;
                        const uint32_t h = es->cfg.height ? es->cfg.height : 16u;
                        const uint32_t ptsX[5] = { w / 2u, w / 4u, (3u * w) / 4u, w / 4u, (3u * w) / 4u };
                        const uint32_t ptsY[5] = { h / 2u, h / 4u, h / 4u, (3u * h) / 4u, (3u * h) / 4u };
                        uint8_t yPts[5] = {};
                        uint8_t mnY = 0xffu, mxY = 0u, uC = 0u, vC = 0u;
                        uint32_t nzY = 0u, nzUV = 0u;
                        if (base && in->p0Offset < sf.total_bytes) {
                            for (int p = 0; p < 5; ++p) {
                                const uint64_t off = in->p0Offset + (uint64_t)ptsY[p] * in->p0Stride + ptsX[p];
                                if (off < sf.total_bytes) yPts[p] = base[off];
                            }
                            const uint64_t midRow = in->p0Offset + (uint64_t)(h / 2u) * in->p0Stride;
                            const uint32_t scanW = (w < 256u) ? w : 256u;
                            for (uint32_t x = 0u; x < scanW && midRow + x < sf.total_bytes; ++x) {
                                const uint8_t v = base[midRow + x];
                                if (v < mnY) mnY = v;
                                if (v > mxY) mxY = v;
                                if (v != 0u) nzY++;
                            }
                            const uint64_t uvRow = in->p1Offset + (uint64_t)(h / 4u) * in->p1Stride;
                            const uint32_t uvMidX = (w / 2u) & ~1u;
                            if (uvRow + uvMidX + 1u < sf.total_bytes) {
                                uC = base[uvRow + uvMidX];
                                vC = base[uvRow + uvMidX + 1u];
                            }
                            const uint32_t scanUv = (w < 256u) ? (w & ~1u) : 256u;
                            for (uint32_t x = 0u; x + 1u < scanUv && uvRow + x + 1u < sf.total_bytes; x += 2u) {
                                if (base[uvRow + x] != 0u || base[uvRow + x + 1u] != 0u) nzUV++;
                            }
                        }
                        smap->release();
                        printf("NEZHA IRIS VPU4: enc_in sid=%u PIX#%u zc=1 p0=%llu/%llu p1=%llu/%llu tot=%llu "
                               "Y=[%02x,%02x,%02x,%02x,%02x] mm=%02x..%02x nzY=%u UV=(%02x,%02x) nzUV=%u\n",
                               s->sessionId, pixIdx,
                               (unsigned long long)in->p0Offset, (unsigned long long)in->p0Stride,
                               (unsigned long long)in->p1Offset, (unsigned long long)in->p1Stride,
                               (unsigned long long)sf.total_bytes,
                               yPts[0], yPts[1], yPts[2], yPts[3], yPts[4],
                               mnY, mxY, nzY, uC, vC, nzUV);
                    }
                }
                if (!es->rawPtes)
                    es->rawPtes = IONewData(uint64_t, kIrisRawPageCapacity);
                bool ready = true;
                if (es->rawPtes)
                    ready = nezha_iris_smmu_prepare_ptes(zcMem, sf.total_bytes, es->rawPtes);
                if (ready && irisMapOutSlot(c, zcMem, sf.total_bytes, &cbSlot, &rawIova,
                                           &cbPages, es->rawPtes) == 0) {
                    rawIova += in->p0Offset;
                    rawBufSize = zSz;
                    zeroCopy = true;
                } else {
                    zcMem->complete(kIODirectionInOut);
                    if (zcSurf) (void)native_legacy_surface_unlock(zcSurf, kIrisRawInputSurfaceLockOptions);
                    zcMem = nullptr;
                    zcSurf = nullptr;
                }
            } else {
                if (zcSurf) (void)native_legacy_surface_unlock(zcSurf, kIrisRawInputSurfaceLockOptions);
                zcMem = nullptr;
                zcSurf = nullptr;
            }
        }
    }

    if (!zeroCopy && rc == 0) {
        if (!es->rawStaging.desc)
            rc = irisAllocIntBuf(c, es->sz.nv12_size, &es->rawStaging);
        if (!rc) rc = encCopyNv12ToStaging(es, in);
        if (!rc) rc = encUpdateStrideScan(s, es->sz.nv12_stride, es->sz.nv12_scan_y);
        if (!rc) {
            rawIova = es->rawStaging.iova;
            rawBufSize = es->sz.nv12_size;
        }
    }

    if (rc == 0) {
        IrisHfiBuffer hb;
        memset(&hb, 0, sizeof(hb));
        hb.type = IRIS_HFI_BUF_RAW;
        hb.index = 0u;
        hb.base_address = rawIova;
        hb.buffer_size = rawBufSize;
        hb.data_size = rawBufSize;
        hb.timestamp = in->ptsNs;
        hb.flags = irisBufCbFlag(IRIS_HFI_BUF_RAW);

        IOLockLock(s->lock);
        es->inRawIova = rawIova;
        es->inRawBusy = true;
        IOLockUnlock(s->lock);

        rc = irisSendBuffer(c, s->sessionId, IRIS_HFI_PORT_RAW, IRIS_HFI_HOST_INTR_REQ, &hb);
        if (rc != 0) {
            IOLockLock(s->lock);
            es->inRawBusy = false;
            IOLockUnlock(s->lock);
        }
    }

    /* Wait for firmware to return input NV12 buffer AND produce encoded bitstream output */
    int bsIdx = -1;
    if (rc == 0) {
        const uint64_t deadline = nowUs() + 2000000ULL;
        IOLockLock(s->lock);
        for (;;) {
            if (bsIdx < 0) {
                for (uint32_t k = 0u; k < kEncBsPoolCount; ++k) {
                    if (es->bsPool[k].done) { bsIdx = (int)k; break; }
                }
            }
            if ((!es->inRawBusy && bsIdx >= 0) || s->failed || s->closing || nowUs() >= deadline)
                break;
            assert_wait_timeout((event_t)&s->waitEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
            IOLockUnlock(s->lock);
            thread_block(THREAD_CONTINUE_NULL);
            IOLockLock(s->lock);
        }
        const bool timedOut = (es->inRawBusy || bsIdx < 0) && !s->failed && !s->closing;
        const bool isFail = s->failed || s->closing;
        if (timedOut) {
            s->failed = true;
            es->inRawBusy = false;
        }
        IOLockUnlock(s->lock);

        if (timedOut) {
            printf("NEZHA IRIS VPU4: enc_frame timeout sid=%u rawBusy=%u bsIdx=%d\n",
                   s->sessionId, es->inRawBusy ? 1u : 0u, bsIdx);
            rc = -60;
        } else if (isFail) {
            rc = -5;
        }
    }

    /* Always unmap/unlock zero-copy input surface after firmware releases it (or on error) */
    if (zeroCopy) {
        irisUnmapOutSlot(c, cbSlot, cbPages);
        if (zcMem) zcMem->complete(kIODirectionInOut);
        if (zcSurf) (void)native_legacy_surface_unlock(zcSurf, kIrisRawInputSurfaceLockOptions);
    }

    /* Convert returned Annex-B bitstream to AVCC/HVCC + avcC/hvcC config box */
    if (rc == 0 && bsIdx >= 0) {
        IrisEncBsSlot &slot = es->bsPool[bsIdx];
        const uint32_t dOff = slot.dataOffset;
        const uint32_t dSz  = slot.dataSize;
        out->ptsNs = slot.timestamp;
        out->hfiFlags = slot.flags;
        out->pictureType = slot.pictureType;

        if (!slot.dma.va || dSz == 0u || dOff > slot.dma.allocBytes || dSz > slot.dma.allocBytes - dOff) {
            rc = -5;
        } else {
            // HFI has returned ownership of the bitstream payload; only this range is read.
            dcacheInvalRange(slot.dma.va + dOff, dSz);
            const uint8_t *annex = slot.dma.va + dOff;
            NezhaIrisEncNaluInfo ninfo;
            if (out->outAnnexB) {
                if (dSz > out->outCap) {
                    rc = -28;
                } else {
                    rc = nezha_iris_enc_annexb_to_avcc(es->cfg.codec, annex, dSz, nullptr, 0u, &ninfo);
                    if (rc == 0) {
                        memcpy(out->outBuf, annex, dSz);
                        out->outLen = dSz;
                    }
                }
            } else {
                rc = nezha_iris_enc_annexb_to_avcc(es->cfg.codec, annex, dSz,
                                                   out->outBuf, out->outCap, &ninfo);
                if (rc == 0)
                    out->outLen = ninfo.avcc_len;
            }

            if (rc == 0) {
                out->isKeyframe = ninfo.is_keyframe;
                if (es->cfg.codec == NEZHA_IRIS_ENC_CODEC_H264 && ninfo.has_sps && ninfo.has_pps) {
                    uint32_t clen = nezha_iris_enc_build_avcc(
                        annex + ninfo.sps_off, ninfo.sps_len,
                        annex + ninfo.pps_off, ninfo.pps_len,
                        es->cachedConfig, (uint32_t)sizeof(es->cachedConfig));
                    if (clen > 0u) {
                        es->cachedConfigLen = clen;
                        es->hasValidConfig = true;
                    }
                } else if (es->cfg.codec == NEZHA_IRIS_ENC_CODEC_HEVC &&
                           ninfo.has_vps && ninfo.has_sps && ninfo.has_pps) {
                    uint32_t clen = nezha_iris_enc_build_hvcc(
                        annex + ninfo.vps_off, ninfo.vps_len,
                        annex + ninfo.sps_off, ninfo.sps_len,
                        annex + ninfo.pps_off, ninfo.pps_len,
                        es->cachedConfig, (uint32_t)sizeof(es->cachedConfig));
                    if (clen > 0u) {
                        es->cachedConfigLen = clen;
                        es->hasValidConfig = true;
                    }
                }
                if (es->hasValidConfig && out->configBuf && out->configCap >= es->cachedConfigLen &&
                    (out->isKeyframe || s->framesEmitted == 0u ||
                     (ninfo.has_sps && ninfo.has_pps))) {
                    memcpy(out->configBuf, es->cachedConfig, es->cachedConfigLen);
                    out->configLen = es->cachedConfigLen;
                }
                s->framesSubmitted++;
                s->framesEmitted++;
                if (in->forceKeyframe || s->framesEmitted <= 5u) {
                    printf("NEZHA IRIS VPU4: enc_frame sid=%u f=%llu forceKey=%u outIdr=%u outLen=%u picT=%u flags=0x%x\n",
                           s->sessionId, (unsigned long long)s->framesEmitted,
                           in->forceKeyframe ? 1u : 0u,
                           out->isKeyframe, out->outLen, out->pictureType, out->hfiFlags);
                }
            }
        }

        IOLockLock(s->lock);
        slot.done = false;
        IOLockUnlock(s->lock);
        if (!s->failed && !s->closing)
            (void)encQueueBsSlot(s, (uint32_t)bsIdx);
    }

    IOLockUnlock(es->opLock);
    return rc;
}

extern "C" int nezha_iris_encode_drain(NezhaIrisEncSession *sess)
{
    auto *s = reinterpret_cast<NezhaIrisDecSession *>(sess);
    if (!s || !s->isEncode || !s->enc || !s->ctx) return -22;
    if (!nezha_iris_encode_available()) return 0;

    /* Encode is strictly synchronous per frame (1-in 1-out under es->opLock, B-frames=0):
     * once any in-flight encode_frame() releases es->opLock, all submitted frames have
     * already completed and returned from VPU40. Sending HFI_CMD_DRAIN/RESUME mid-session
     * causes vpu40_2v.mbn to hold subsequent RAW inputs after RESUME, so drain is a no-op. */
    IrisEncState *es = s->enc;
    IOLockLock(es->opLock);
    IOLockLock(s->lock);
    const bool bad = s->failed || s->closing;
    IOLockUnlock(s->lock);
    IOLockUnlock(es->opLock);
    return bad ? -5 : 0;
}

extern "C" void nezha_iris_encode_close(NezhaIrisEncSession *sess)
{
    auto *s = reinterpret_cast<NezhaIrisDecSession *>(sess);
    if (!s || !s->isEncode || !s->enc) return;
    IrisCtx *c = s->ctx;
    IrisEncState *es = s->enc;

    IOLockLock(s->lock);
    s->closing = true;
    thread_wakeup((event_t)&s->waitEv);
    IOLockUnlock(s->lock);

    /* Wait out any active synchronous encode_frame / drain call */
    if (es->opLock) {
        IOLockLock(es->opLock);
        IOLockUnlock(es->opLock);
    }

    if (c && nezha_iris_decode_ready() && s->openOk) {
        if (es->rawPortStarted) {
            (void)irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_STOP,
                                  IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                                  IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
            (void)waitEncStopClose(s, &s->stopOutDone, 1000u);
        }
        if (es->bsPortStarted) {
            (void)irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_STOP,
                                  IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                                  IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
            (void)waitEncStopClose(s, &s->stopInDone, 1000u);
        }
        (void)irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_CLOSE,
                              IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                              IRIS_HFI_PORT_NONE, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
        (void)waitEncStopClose(s, &s->closeDone, 1000u);
    }

    if (c) {
        IOLockLock(c->sessTblLock);
        for (uint32_t i = 0; i < kMaxSessions; ++i) {
            if (c->sessions[i] == s) {
                c->sessions[i] = nullptr;
                if (__atomic_load_n(&c->activeSessions, __ATOMIC_ACQUIRE) > 0u)
                    __atomic_fetch_sub(&c->activeSessions, 1u, __ATOMIC_ACQ_REL);
            }
        }
        IOLockUnlock(c->sessTblLock);
        irisMarkSessionClosed(c);

        for (uint32_t i = 0u; i < kEncBsPoolCount; ++i)
            irisFreeIntBuf(c, &es->bsPool[i].dma);
        irisFreeIntBuf(c, &es->rawStaging);
        irisFreeIntBuf(c, &es->bufDpb);
        irisFreeIntBuf(c, &s->bufLine);
        irisFreeIntBuf(c, &s->bufNonComv);
        irisFreeIntBuf(c, &s->bufComv);
        irisFreeIntBuf(c, &s->bufBin);
        irisFreeIntBuf(c, &es->bufArp);
    }

    printf("NEZHA IRIS VPU4: enc_close sid=%u encoded=%llu\n",
           s->sessionId, (unsigned long long)s->framesEmitted);

    if (es->rawPtes)
        IODeleteData(es->rawPtes, uint64_t, kIrisRawPageCapacity);
    if (es->opLock) IOLockFree(es->opLock);
    IOFreeData(es, sizeof(*es));
    s->enc = nullptr;
    if (s->lock) IOLockFree(s->lock);
    IOFreeData(s, sizeof(*s));
}

/* =========================================================================
 * Boot-Time Deterministic Silicon Pixel Selftest (AVC + HEVC + ENC + PM)
 * Decouples SM8850 Iris VPU 4.0 hardware verification from VideoToolbox/Apps.
 * Synthetic copyright-free 128x128 solid NV12 streams (Y=0x52, U=0x68, V=0x98),
 * verified 0-warning with ffprobe/ffmpeg (modeled on UniXNU-zizhan).
 * ========================================================================= */
namespace {

static const uint8_t kSelftestH264Idr128x128[106] = {
    0x00u, 0x00u, 0x00u, 0x01u, 0x67u, 0x42u, 0xc0u, 0x14u, 0xdcu, 0x20u, 0x46u, 0x84u,
    0x00u, 0x00u, 0x03u, 0x00u, 0x04u, 0x00u, 0x00u, 0x03u, 0x00u, 0xf0u, 0x3cu, 0x50u,
    0xaeu,
    0x00u, 0x00u, 0x00u, 0x01u, 0x68u, 0xceu, 0x01u, 0x4cu, 0xb2u,
    0x00u, 0x00u, 0x00u, 0x01u, 0x65u, 0x88u, 0x84u, 0x3au, 0x11u, 0x8au, 0x00u, 0x02u,
    0xceu, 0x31u, 0xc0u, 0x00u, 0x48u, 0x0eu, 0x38u, 0x00u, 0x09u, 0x01u, 0x49u, 0xc9u,
    0xc9u, 0xc9u, 0xc9u, 0xc9u, 0xc9u, 0xd7u, 0x5du, 0x75u, 0xd7u, 0x5du, 0x75u, 0xd7u,
    0x5du, 0x75u, 0xd7u, 0x5du, 0x75u, 0xd7u, 0x5du, 0x75u, 0xd7u, 0x5du, 0x75u, 0xd7u,
    0x5du, 0x75u, 0xd7u, 0x5du, 0x75u, 0xd7u, 0x5du, 0x75u, 0xd7u, 0x5du, 0x75u, 0xd7u,
    0x5du, 0x75u, 0xd7u, 0x5du, 0x75u, 0xd7u, 0x5du, 0x75u, 0xd7u, 0x5du, 0x75u, 0xe0u,
};

static const uint8_t kSelftestHevcIdr128x128[124] = {
    0x00u, 0x00u, 0x00u, 0x01u, 0x40u, 0x01u, 0x0cu, 0x01u, 0xffu, 0xffu, 0x01u, 0x60u,
    0x00u, 0x00u, 0x03u, 0x00u, 0x90u, 0x00u, 0x00u, 0x03u, 0x00u, 0x00u, 0x03u, 0x00u,
    0x5du, 0xbau, 0x02u, 0x40u,
    0x00u, 0x00u, 0x00u, 0x01u, 0x42u, 0x01u, 0x01u, 0x01u, 0x60u, 0x00u, 0x00u, 0x03u,
    0x00u, 0x90u, 0x00u, 0x00u, 0x03u, 0x00u, 0x00u, 0x03u, 0x00u, 0x5du, 0xa0u, 0x10u,
    0x20u, 0x20u, 0x59u, 0x6eu, 0xa4u, 0x93u, 0x2bu, 0x9au, 0x80u, 0x80u, 0x80u, 0x82u,
    0x00u, 0x00u, 0x07u, 0xd0u, 0x00u, 0x00u, 0xc3u, 0x50u, 0x10u,
    0x00u, 0x00u, 0x00u, 0x01u, 0x44u, 0x01u, 0xc1u, 0x72u, 0xb4u, 0x22u, 0x40u,
    0x00u, 0x00u, 0x00u, 0x01u, 0x28u, 0x01u, 0xafu, 0x04u, 0x78u, 0x3cu, 0x12u, 0x9au,
    0x79u, 0xfcu, 0xddu, 0xffu, 0xffu, 0xfeu, 0x1au, 0xffu, 0x65u, 0xf1u, 0x68u, 0x66u,
    0x5au, 0x25u, 0x98u, 0x44u, 0x18u, 0x5fu, 0x31u, 0xbau, 0x64u, 0xe0u, 0x54u, 0x3cu,
    0x50u, 0x00u, 0x01u, 0x7fu,
};

struct SelftestDecState {
    IOLock *lock = nullptr;
    bool gotFrame = false;
    bool pixelOk = false;
    uint32_t dispW = 0u, dispH = 0u;
    uint32_t sampleY = 0u, sampleU = 0u, sampleV = 0u;
    uint32_t maxDiff = 0u;
    uint32_t allocIdx = 0u;
};

static int selftestAllocOut(void *ctx, uint64_t /*hint_frame_id*/, NezhaIrisOutputSurface *out)
{
    auto *st = static_cast<SelftestDecState *>(ctx);
    if (!st || !out) return -22;
    memset(out, 0, sizeof(*out));
    out->uuid[0] = (uint8_t)(++st->allocIdx & 0xffu);
    return 0;
}

static void selftestDiscardOut(void *, const uint8_t *, uint32_t, void **) {}
static void selftestDrainDone(void *, uint64_t, int32_t) {}
static int selftestZcAllocOut(void *ctx, uint64_t, NezhaIrisOutputSurface *out)
{
    auto *st = static_cast<SelftestDecState *>(ctx);
    if (!st || !out) return -22;
    memset(out, 0, sizeof(*out));
    out->uuid[0] = (uint8_t)(++st->allocIdx & 0xffu);
    /* Simulate real iOS 27 420v IOSurface layout: p0_offset=4096, stride=256 (non-default > 128!), scanY=128,
     * p1_offset=4096+256*128=36864, total_bytes=65536, mapped into L1[2] 0x80000000 via irisMapOutSlot! */
    IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), 65536u, 4096u);
    if (!buf) return -12;
    void *va = buf->getBytesNoCopy();
    if (va) memset(va, 0, 65536u);
    out->surface = buf;
    out->mem_desc = buf;
    out->planes = 2u;
    out->p0_offset = 4096u;
    out->p0_stride = 256u;
    out->p1_offset = 4096u + 256u * 128u;
    out->p1_stride = 256u;
    out->total_bytes = 65536u;
    return 0;
}
static void selftestZcDiscardOut(void *, const uint8_t *, uint32_t count, void **surfaces)
{
    if (!surfaces) return;
    for (uint32_t i = 0u; i < count; ++i) {
        if (surfaces[i]) static_cast<IOBufferMemoryDescriptor *>(surfaces[i])->release();
    }
}
static void selftestZcEmitFrame(void *ctx, uint64_t, const uint8_t *, int32_t, uint32_t, void *surface)
{
    if (surface) static_cast<IOBufferMemoryDescriptor *>(surface)->release();
    auto *st = static_cast<SelftestDecState *>(ctx);
    if (!st) return;
    IOLockLock(st->lock);
    st->gotFrame = true;
    thread_wakeup((event_t)&st->gotFrame);
    IOLockUnlock(st->lock);
}
static void selftestEmitFrame(void *ctx, uint64_t, const uint8_t *, int32_t, uint32_t, void *)
{
    auto *st = static_cast<SelftestDecState *>(ctx);
    if (!st) return;
    IOLockLock(st->lock);
    st->gotFrame = true;
    thread_wakeup((event_t)&st->gotFrame);
    IOLockUnlock(st->lock);
}

static void selftestPixelInspect(void *ctx, const uint8_t *nv12, uint32_t dispW, uint32_t dispH,
                                 uint32_t stride, uint32_t scanY)
{
    auto *st = static_cast<SelftestDecState *>(ctx);
    if (!st || !nv12 || dispW < 16u || dispH < 16u || stride < dispW || scanY < dispH) return;
    const uint8_t *uvBase = nv12 + (size_t)stride * scanY;
    uint32_t maxDiff = 0u;
    const uint32_t coords[5][2] = {
        { 8u, 8u }, { dispW / 2u, dispH / 2u }, { dispW - 8u, dispH - 8u },
        { 8u, dispH - 8u }, { dispW - 8u, 8u },
    };
    for (unsigned i = 0u; i < 5u; ++i) {
        const uint32_t x = coords[i][0] & ~1u;
        const uint32_t y = coords[i][1] & ~1u;
        const uint32_t py = nv12[(size_t)y * stride + x];
        const uint32_t pu = uvBase[(size_t)(y / 2u) * stride + x];
        const uint32_t pv = uvBase[(size_t)(y / 2u) * stride + x + 1u];
        const uint32_t dy = (py > 0x52u) ? (py - 0x52u) : (0x52u - py);
        const uint32_t du = (pu > 0x68u) ? (pu - 0x68u) : (0x68u - pu);
        const uint32_t dv = (pv > 0x98u) ? (pv - 0x98u) : (0x98u - pv);
        if (dy > maxDiff) maxDiff = dy;
        if (du > maxDiff) maxDiff = du;
        if (dv > maxDiff) maxDiff = dv;
        if (i == 1u) {
            st->sampleY = py;
            st->sampleU = pu;
            st->sampleV = pv;
        }
    }
    IOLockLock(st->lock);
    st->dispW = dispW;
    st->dispH = dispH;
    st->maxDiff = maxDiff;
    st->pixelOk = (dispW == 128u && dispH == 128u && maxDiff <= 8u);
    IOLockUnlock(st->lock);
}

static bool runOneDecodeSelftest(IrisCtx *c, const char *tag, uint32_t fourcc,
                                 const uint8_t *annex, uint32_t annexLen, uint32_t hdrLen,
                                 bool useZc = false)
{
    if (!annex || annexLen <= hdrLen + 4u) return false;
    const uint64_t t0 = nowUs();
    SelftestDecState st;
    st.lock = IOLockAlloc();
    if (!st.lock) return false;

    NezhaIrisDecodeCallbacks cbs = {};
    cbs.alloc_output = useZc ? selftestZcAllocOut : selftestAllocOut;
    cbs.discard_outputs = useZc ? selftestZcDiscardOut : selftestDiscardOut;
    cbs.emit_frame = useZc ? selftestZcEmitFrame : selftestEmitFrame;
    cbs.drain_done = selftestDrainDone;

    NezhaIrisDecSession *s = nullptr;
    int rc = nezha_iris_dec_open(fourcc, 128u, 128u, annex, hdrLen, 4u, &cbs, &st, &s);
    if (rc != 0 || !s) {
        printf("NEZHA IRIS VPU4: SELFTEST %s FAIL open rc=%d\n", tag, rc);
        irisDumpHwState(c, tag);
        IOLockFree(st.lock);
        return false;
    }
    s->selftestPixelCb = selftestPixelInspect;

    /* Convert IDR slice (after 4B Annex-B start code at hdrLen) to 4B-BE AVCC/HVCC AU */
    const uint32_t sliceLen = annexLen - (hdrLen + 4u);
    uint8_t avccBuf[256];
    avccBuf[0] = (uint8_t)((sliceLen >> 24) & 0xffu);
    avccBuf[1] = (uint8_t)((sliceLen >> 16) & 0xffu);
    avccBuf[2] = (uint8_t)((sliceLen >> 8) & 0xffu);
    avccBuf[3] = (uint8_t)(sliceLen & 0xffu);
    memcpy(avccBuf + 4u, annex + hdrLen + 4u, sliceLen);

    uint32_t infoFlags = 0u;
    rc = nezha_iris_dec_decode(s, 1ULL, 1u /* async */, avccBuf, sliceLen + 4u, &infoFlags);
    if (rc == 0) {
        (void)nezha_iris_dec_drain(s, 1ULL);
        const uint64_t dl = nowUs() + 2500000ULL;
        IOLockLock(st.lock);
        while (!st.gotFrame && !s->failed && nowUs() < dl) {
            assert_wait_timeout((event_t)&st.gotFrame, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
            IOLockUnlock(st.lock);
            thread_block(THREAD_CONTINUE_NULL);
            IOLockLock(st.lock);
        }
        IOLockUnlock(st.lock);
    }

    const uint64_t dtMs = (nowUs() - t0) / 1000ULL;
    const bool ok = (rc == 0 && st.gotFrame && st.pixelOk);
    if (ok) {
        printf("NEZHA IRIS VPU4: SELFTEST %s PASS (%ux%u Y=%#x U=%#x V=%#x diff=%u dt=%llu ms)\n",
               tag, st.dispW, st.dispH, st.sampleY, st.sampleU, st.sampleV,
               st.maxDiff, (unsigned long long)dtMs);
    } else {
        printf("NEZHA IRIS VPU4: SELFTEST %s FAIL rc=%d got=%u pixOk=%u (%ux%u Y=%#x U=%#x V=%#x diff=%u failed=%u dt=%llu ms)\n",
               tag, rc, st.gotFrame ? 1u : 0u, st.pixelOk ? 1u : 0u,
               st.dispW, st.dispH, st.sampleY, st.sampleU, st.sampleV, st.maxDiff,
               s->failed ? 1u : 0u, (unsigned long long)dtMs);
        irisDumpHwState(c, tag);
    }

    nezha_iris_dec_close(s);
    IOLockFree(st.lock);
    return ok;
}

static bool runOneEncodeSelftest(IrisCtx *c)
{
    if (!nezha_iris_encode_available()) return false;
    const uint64_t t0 = nowUs();
    NezhaIrisEncConfig cfg = {};
    cfg.codec = NEZHA_IRIS_ENC_CODEC_H264;
    cfg.width = 128u;
    cfg.height = 128u;
    cfg.fpsNum = 30u;
    cfg.fpsDen = 1u;
    cfg.bitrate = 500000u;
    cfg.gopFrames = 30u;
    cfg.rcMode = NEZHA_IRIS_ENC_RC_VBR_CFR;
    cfg.profile = 1u; /* Baseline/Main */
    cfg.level = 11u;  /* 4.0 */

    NezhaIrisEncSession *es = nullptr;
    int rc = nezha_iris_encode_open(&cfg, &es);
    if (rc != 0 || !es) {
        printf("NEZHA IRIS VPU4: SELFTEST ENC_AVC FAIL open rc=%d\n", rc);
        irisDumpHwState(c, "selftest_enc_open");
        return false;
    }

    const uint32_t yBytes = 128u * 128u;
    const uint32_t uvBytes = 128u * 64u;
    uint8_t *yuv = static_cast<uint8_t *>(IOMallocData(yBytes + uvBytes));
    uint8_t *bs  = static_cast<uint8_t *>(IOMallocData(65536u));
    bool ok = false;
    uint32_t outBytes = 0u;
    if (yuv && bs) {
        memset(yuv, 0x52, yBytes);
        for (uint32_t i = 0u; i < uvBytes; i += 2u) {
            yuv[yBytes + i] = 0x68u;
            yuv[yBytes + i + 1u] = 0x98u;
        }
        NezhaIrisEncFrameIn fin = {};
        fin.yBuf = yuv;
        fin.uvBuf = yuv + yBytes;
        fin.strideY = 128u;
        fin.strideUV = 128u;
        fin.scanlineY = 128u;
        fin.ptsNs = 1000000ULL;
        fin.forceKeyframe = 1u;

        NezhaIrisEncFrameOut fout = {};
        fout.outBuf = bs;
        fout.outCap = 65536u;
        fout.outAnnexB = 1u;
        rc = nezha_iris_encode_frame(es, &fin, &fout);
        outBytes = fout.outLen;
        ok = (rc == 0 && outBytes >= 8u && bs[0] == 0x00u && bs[1] == 0x00u &&
              (bs[2] == 0x01u || (bs[2] == 0x00u && bs[3] == 0x01u)));
    }
    const uint64_t dtMs = (nowUs() - t0) / 1000ULL;
    if (ok) {
        printf("NEZHA IRIS VPU4: SELFTEST ENC_AVC 128x128 PASS (bytes=%u dt=%llu ms)\n",
               outBytes, (unsigned long long)dtMs);
    } else {
        printf("NEZHA IRIS VPU4: SELFTEST ENC_AVC 128x128 FAIL rc=%d bytes=%u dt=%llu ms\n",
               rc, outBytes, (unsigned long long)dtMs);
        irisDumpHwState(c, "selftest_enc");
    }
    if (yuv) IOFreeData(yuv, yBytes + uvBytes);
    if (bs)  IOFreeData(bs, 65536u);
    nezha_iris_encode_close(es);
    return ok;
}

static bool runOneHevcEncodeSelftest(IrisCtx *c, uint32_t width, uint32_t height)
{
    if (!nezha_iris_encode_available()) return false;
    const uint64_t t0 = nowUs();
    NezhaIrisEncConfig cfg = {};
    cfg.codec = NEZHA_IRIS_ENC_CODEC_HEVC;
    cfg.width = width;
    cfg.height = height;
    cfg.fpsNum = 60u;
    cfg.fpsDen = 1u;
    cfg.bitrate = 8000000u;
    cfg.gopFrames = 60u;
    cfg.rcMode = NEZHA_IRIS_ENC_RC_VBR_CFR;
    cfg.profile = NEZHA_IRIS_ENC_HEVC_PROF_MAIN;
    cfg.level = 0u; /* auto-select */

    NezhaIrisEncSession *es = nullptr;
    int rc = nezha_iris_encode_open(&cfg, &es);
    if (rc != 0 || !es) {
        printf("NEZHA IRIS VPU4: SELFTEST ENC_HEVC %ux%u FAIL open rc=%d\n", width, height, rc);
        irisDumpHwState(c, "selftest_enc_hevc_open");
        return false;
    }

    const uint32_t yBytes = width * height;
    const uint32_t uvBytes = width * (height >> 1);
    const uint32_t bsCap = 262144u;
    uint8_t *yuv = static_cast<uint8_t *>(IOMallocData(yBytes + uvBytes));
    uint8_t *bs  = static_cast<uint8_t *>(IOMallocData(bsCap));
    uint8_t cfgBox[256] = {};
    bool ok = false;
    uint32_t outBytes = 0u, cfgBytes = 0u;
    if (yuv && bs) {
        memset(yuv, 0x64, yBytes);
        memset(yuv + yBytes, 0x80, uvBytes);
        NezhaIrisEncFrameIn fin = {};
        fin.yBuf = yuv;
        fin.uvBuf = yuv + yBytes;
        fin.strideY = width;
        fin.strideUV = width;
        fin.scanlineY = height;
        fin.ptsNs = 16666667ULL;
        fin.forceKeyframe = 1u;

        NezhaIrisEncFrameOut fout = {};
        fout.outBuf = bs;
        fout.outCap = bsCap;
        fout.configBuf = cfgBox;
        fout.configCap = sizeof(cfgBox);
        fout.outAnnexB = 0u; /* verify HVCC + hvcC conversion path too! */
        rc = nezha_iris_encode_frame(es, &fin, &fout);
        outBytes = fout.outLen;
        cfgBytes = fout.configLen;
        ok = (rc == 0 && outBytes >= 16u && cfgBytes >= 23u && fout.isKeyframe != 0u);
    }
    const uint64_t dtMs = (nowUs() - t0) / 1000ULL;
    if (ok) {
        printf("NEZHA IRIS VPU4: SELFTEST ENC_HEVC %ux%u PASS (bytes=%u hvcC=%u dt=%llu ms)\n",
               width, height, outBytes, cfgBytes, (unsigned long long)dtMs);
    } else {
        printf("NEZHA IRIS VPU4: SELFTEST ENC_HEVC %ux%u FAIL rc=%d bytes=%u hvcC=%u dt=%llu ms\n",
               width, height, rc, outBytes, cfgBytes, (unsigned long long)dtMs);
        irisDumpHwState(c, "selftest_enc_hevc_frame");
    }
    if (yuv) IOFreeData(yuv, yBytes + uvBytes);
    if (bs)  IOFreeData(bs, bsCap);
    nezha_iris_encode_close(es);
    return ok;
}

static void irisBootSelftestThread(void *param, wait_result_t)
{
    IrisCtx *c = static_cast<IrisCtx *>(param);
    if (!c) return;
    /* Brief yield so dispatcher loop is already pumping MSGQ before selftest opens session #1. */
    IOSleep(100u);
    if (!nezha_iris_decode_ready()) return;

    const bool avcOk  = runOneDecodeSelftest(c, "AVC 128x128",  0x61766331u /* 'avc1' */,
                                             kSelftestH264Idr128x128, (uint32_t)sizeof(kSelftestH264Idr128x128), 34u);
    const bool hevcOk = nezha_iris_decode_ready() &&
                        runOneDecodeSelftest(c, "HEVC 128x128", 0x68766331u /* 'hvc1' */,
                                             kSelftestHevcIdr128x128, (uint32_t)sizeof(kSelftestHevcIdr128x128), 84u);
    const bool zcOk   = nezha_iris_decode_ready() &&
                        runOneDecodeSelftest(c, "ZC_HEVC_256", 0x68766331u /* 'hvc1' */,
                                             kSelftestHevcIdr128x128, (uint32_t)sizeof(kSelftestHevcIdr128x128), 84u, true);
    const bool encOk  = nezha_iris_decode_ready() && runOneEncodeSelftest(c);
    const bool encHevcPOk = nezha_iris_decode_ready() && runOneHevcEncodeSelftest(c, 1200u, 2608u);
    const bool encHevcLOk = nezha_iris_decode_ready() && runOneHevcEncodeSelftest(c, 2608u, 1200u);

    bool pmHevcOk = false;
    if (hevcOk && c->pmEnabled && nezha_iris_decode_ready()) {
        /* Wait 2.0s for idle power collapse, then re-decode HEVC to prove warm PM resume works! */
        IOSleep(2000u);
        pmHevcOk = runOneDecodeSelftest(c, "PM_RESUME_HEVC", 0x68766331u /* 'hvc1' */,
                                        kSelftestHevcIdr128x128, (uint32_t)sizeof(kSelftestHevcIdr128x128), 84u);
    }

    const uint32_t passed = (avcOk ? 1u : 0u) + (hevcOk ? 1u : 0u) + (zcOk ? 1u : 0u) +
                            (encOk ? 1u : 0u) + (encHevcPOk ? 1u : 0u) + (encHevcLOk ? 1u : 0u) +
                            (pmHevcOk ? 1u : 0u);
    printf("NEZHA IRIS VPU4: SILICON_SELFTEST_SUMMARY pass=%u/7 avc=%u hevc=%u zc256=%u enc=%u enc_hevc_p=%u enc_hevc_l=%u pm_hevc=%u\n",
           passed, avcOk ? 1u : 0u, hevcOk ? 1u : 0u, zcOk ? 1u : 0u,
           encOk ? 1u : 0u, encHevcPOk ? 1u : 0u, encHevcLOk ? 1u : 0u, pmHevcOk ? 1u : 0u);
}

} /* namespace */
