// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include "NezhaDpuDirectMath.h"

extern "C" bool native_adreno_ring0_fences(uint32_t *submitted, uint32_t *retired) __attribute__((weak_import));

namespace {

struct NezhaDpuDirectSlot {
    IOMemoryDescriptor *mem;
    uint32_t bytes;
    uint64_t used;
    uint64_t firstPa;
    bool prepared;
};

struct NezhaDpuDirectState {
    bool cfgParsed, cfgEnabled;
    bool tried, ready, failed, showing;
    IOMemoryMap *mdpMap, *smmuMap, *cbMap;
    IOBufferMemoryDescriptor *tableBuf;
    volatile uint8_t *mdp, *smmu, *cb;
    uint8_t *tables;
    uint64_t tablePa[NEZHA_DD_TABLES];
    uint32_t bank, savedSctlr;
    uint32_t savedSrc0[2], savedStride[2];
    NezhaDpuDirectSlot slot[NEZHA_DD_SLOTS];
    uint32_t activeSlot;
    uint32_t shown, latched, kicked, unlatched, remaps, consecUnlatched;
    /* T5-K2: Shown-surface physical-page guard for zero-flicker triple-buffered DPU Direct. */
    IOLock *shownLock;
    uint32_t shownSeq;
    volatile uint64_t shownFirstPa;
    volatile uint32_t flipInFlight;
    volatile uint32_t shownWaits;
    volatile uint32_t shownWaitTimeouts;
    /* T7-K1: Hardware DPU INTF1 scanline VSYNC PLL + latch timing telemetry. */
    bool pllEnabled;
    bool pllCalibTried;
    NezhaDpuPll pll;
    uint64_t pllMinPeriodTicks, pllMaxPeriodTicks;
    uint64_t latchTotalUs, latchMaxUs;
    uint32_t latchSamples;
};

static NezhaDpuDirectState gNezhaDd;

static inline uint32_t ddRd(volatile uint8_t *base, uint32_t off)
{
    return *reinterpret_cast<const volatile uint32_t *>(base + off);
}

static inline void ddWr(volatile uint8_t *base, uint32_t off, uint32_t val)
{
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
}

static inline volatile uint64_t *ddTable(uint32_t n)
{
    return reinterpret_cast<volatile uint64_t *>(gNezhaDd.tables + 0x1000u * n);
}

static void ddClean(const volatile void *from, size_t bytes)
{
    for (uintptr_t line = reinterpret_cast<uintptr_t>(from) & ~uintptr_t(63);
         line < reinterpret_cast<uintptr_t>(from) + bytes; line += 64) {
        __asm__ volatile("dc cvac, %0" : : "r"(line) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void ddTlbFlush()
{
    ddWr(gNezhaDd.cb, 0x618u, 0u); /* TLBIALL */
    ddWr(gNezhaDd.cb, 0x7f0u, 0u); /* TLBSYNC */
    for (unsigned i = 0; i < 1000u && (ddRd(gNezhaDd.cb, 0x7f4u) & 1u); ++i) {
        IODelay(10u);
    }
}

static IOMemoryMap *ddMapMmio(uint64_t pa, uint64_t len)
{
    IODeviceMemory *dev = IODeviceMemory::withRange(pa, len);
    IOMemoryMap *map = dev ? dev->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(dev);
    if (!map || !map->getVirtualAddress() || map->getPhysicalAddress() != pa || map->getLength() < len) {
        OSSafeReleaseNULL(map);
        return nullptr;
    }
    return map;
}

static inline uint64_t ddUsToTicks(uint64_t us)
{
    uint64_t t = 0ull;
    nanoseconds_to_absolutetime(us * 1000ull, &t);
    return t;
}

static void ddPllObserveLocked()
{
    if (!gNezhaDd.mdp || !gNezhaDd.pll.locked) return;
    const uint32_t frame = ddRd(gNezhaDd.mdp, NEZHA_DD_INTF1_FRAME);
    const uint32_t line = ddRd(gNezhaDd.mdp, NEZHA_DD_INTF1_LINE);
    const uint64_t now = mach_absolute_time();
    nezha_dd_pll_observe(&gNezhaDd.pll, now, frame, line,
                         gNezhaDd.pllMinPeriodTicks, gNezhaDd.pllMaxPeriodTicks);
}

static void ddPllCalibrate()
{
    gNezhaDd.pllCalibTried = true;
    unsigned en = 1u;
    PE_parse_boot_argn("nezha-dpu-pll", &en, sizeof en);
    gNezhaDd.pllEnabled = (en != 0u);
    if (!gNezhaDd.pllEnabled || !gNezhaDd.mdp) return;

    nanoseconds_to_absolutetime(1000000000ull / 135ull, &gNezhaDd.pllMinPeriodTicks);
    nanoseconds_to_absolutetime(1000000000ull / 105ull, &gNezhaDd.pllMaxPeriodTicks);

    const uint64_t deadline = mach_absolute_time() + ddUsToTicks(60000ull);
    uint64_t t0 = 0ull, t1 = 0ull;
    uint32_t f0 = 0u, l0 = 0u, f1 = 0u, l1 = 0u;
    bool have0 = false, have1 = false;
    while (mach_absolute_time() < deadline) {
        const uint32_t f = ddRd(gNezhaDd.mdp, NEZHA_DD_INTF1_FRAME);
        const uint32_t l = ddRd(gNezhaDd.mdp, NEZHA_DD_INTF1_LINE);
        const uint64_t now = mach_absolute_time();
        if (l >= 100u && l + 100u < NEZHA_DD_PANEL_H) {
            if (!have0 || f != f0 || l < l0) {
                t0 = now; f0 = f; l0 = l; have0 = true;
            } else if (l >= l0 + 400u) {
                t1 = now; f1 = f; l1 = l; have1 = true;
                break;
            }
        }
        IODelay(40u);
    }
    if (!have1) {
        IOLog("NEZHA DPU PLL: skip no readout in 60ms\n");
        return;
    }
    while (mach_absolute_time() < deadline) {
        const uint32_t f = ddRd(gNezhaDd.mdp, NEZHA_DD_INTF1_FRAME);
        const uint32_t l = ddRd(gNezhaDd.mdp, NEZHA_DD_INTF1_LINE);
        const uint64_t now = mach_absolute_time();
        if (f != f1 && l >= 100u && l + 100u < NEZHA_DD_PANEL_H) {
            if (nezha_dd_pll_init(&gNezhaDd.pll, NEZHA_DD_PANEL_H,
                                  t0, l0, t1, l1, f1, now, l, f,
                                  gNezhaDd.pllMinPeriodTicks, gNezhaDd.pllMaxPeriodTicks)) {
                uint64_t perNs = 0ull, readNs = 0ull;
                absolutetime_to_nanoseconds(gNezhaDd.pll.period_ticks, &perNs);
                absolutetime_to_nanoseconds(gNezhaDd.pll.line_ticks * (uint64_t)NEZHA_DD_PANEL_H, &readNs);
                IOLog("NEZHA DPU PLL: locked period=%lluus readout=%lluus hz=%llu\n",
                      (unsigned long long)(perNs / 1000ull),
                      (unsigned long long)(readNs / 1000ull),
                      (unsigned long long)(perNs ? (1000000000ull / perNs) : 0ull));
            } else {
                IOLog("NEZHA DPU PLL: skip implausible timing f=%u->%u\n", f1, f);
            }
            return;
        }
        IODelay(40u);
    }
    IOLog("NEZHA DPU PLL: skip no second frame in 60ms\n");
}

static bool ddFlushWait()
{
    volatile uint8_t *ctl = gNezhaDd.mdp + NEZHA_DD_CTL0;
    const uint64_t tStart = mach_absolute_time();
    ddWr(ctl, 0x18u, (1u << 0) | (1u << 1) | (1u << 17));
    if ((ddRd(ctl, 0x18u) & 3u) == 0u) {
        gNezhaDd.latched++;
        gNezhaDd.latchSamples++;
        return true;
    }
    IOLock *lk = __atomic_load_n(&gNezhaDd.shownLock, __ATOMIC_ACQUIRE);
    auto recordLatch = [&]() {
        uint64_t ns = 0ull;
        absolutetime_to_nanoseconds(mach_absolute_time() - tStart, &ns);
        const uint64_t us = ns / 1000ull;
        gNezhaDd.latchTotalUs += us;
        if (us > gNezhaDd.latchMaxUs) gNezhaDd.latchMaxUs = us;
        gNezhaDd.latchSamples++;
        gNezhaDd.latched++;
    };
    /* T7-K1: If PLL is locked and the next hardware VSYNC edge is > 350us away,
     * sleep cleanly until 250us before the edge instead of coarse IOSleep(1) (1..1.8ms jitter). */
    if (gNezhaDd.pllEnabled && gNezhaDd.pll.locked && lk) {
        ddPllObserveLocked();
        const uint64_t now = mach_absolute_time();
        const uint64_t lead = ddUsToTicks(250ull);
        const uint64_t edge = nezha_dd_pll_next_start(&gNezhaDd.pll, now);
        if (edge > now + ddUsToTicks(350ull) && (edge - now) <= gNezhaDd.pll.period_ticks) {
            const uint64_t wakeAt = edge - lead;
            uint32_t dummy = 0u;
            IOLockLock(lk);
            (void)IOLockSleepDeadline(lk, &dummy, wakeAt, THREAD_UNINT);
            IOLockUnlock(lk);
        }
        /* Fine 50us edge capture window (~750us) catches CTL_FLUSH clear right at hardware VSYNC. */
        for (unsigned i = 0; i < 16u; ++i) {
            if ((ddRd(ctl, 0x18u) & 3u) == 0u) { recordLatch(); return true; }
            IODelay(50u);
        }
    } else {
        for (unsigned i = 0; i < 10u; ++i) {
            if ((ddRd(ctl, 0x18u) & 3u) == 0u) { recordLatch(); return true; }
            IODelay(100u);
        }
    }
    const uint64_t stepTicks = ddUsToTicks(250ull);
    const uint64_t deadline = tStart + ddUsToTicks(25000ull);
    while (mach_absolute_time() < deadline) {
        if ((ddRd(ctl, 0x18u) & 3u) == 0u) { recordLatch(); return true; }
        if (lk) {
            uint32_t dummy = 0u;
            IOLockLock(lk);
            (void)IOLockSleepDeadline(lk, &dummy, mach_absolute_time() + stepTicks, THREAD_UNINT);
            IOLockUnlock(lk);
        } else {
            IOSleep(1);
        }
    }
    ddWr(ctl, 0x1cu, 1u); /* CTL_START fallback if autorefresh paused */
    gNezhaDd.kicked++;
    for (unsigned ms = 0; ms < 25u; ++ms) {
        if ((ddRd(ctl, 0x18u) & 3u) == 0u) { recordLatch(); return true; }
        IOSleep(1);
    }
    gNezhaDd.unlatched++;
    return false;
}

static bool ddSetup()
{
    gNezhaDd.tried = true;
    const PE_Video &video = PE_state.video;
    if (!video.v_baseAddr || (video.v_baseAddr >> 32) != 0 ||
        video.v_width != NEZHA_DD_PANEL_W || video.v_height != NEZHA_DD_PANEL_H) {
        IOLog("NEZHA DPU DIRECT: skip video fb=%#llx %lux%lu\n",
              (unsigned long long)video.v_baseAddr, (unsigned long)video.v_width, (unsigned long)video.v_height);
        gNezhaDd.failed = true;
        return false;
    }
    gNezhaDd.mdpMap = ddMapMmio(NEZHA_DD_MDP_PHYS, NEZHA_DD_MDP_SIZE);
    gNezhaDd.smmuMap = ddMapMmio(NEZHA_DD_SMMU_PHYS, 0x2000u);
    if (!gNezhaDd.mdpMap || !gNezhaDd.smmuMap) {
        IOLog("NEZHA DPU DIRECT: skip mmio map failed\n");
        gNezhaDd.failed = true;
        return false;
    }
    gNezhaDd.mdp = reinterpret_cast<volatile uint8_t *>(gNezhaDd.mdpMap->getVirtualAddress());
    gNezhaDd.smmu = reinterpret_cast<volatile uint8_t *>(gNezhaDd.smmuMap->getVirtualAddress());

    /* Read-only proof: verify VIG0 and VIG1 currently scan out UEFI's exact 1200x2608 framebuffer (600x2608 each). */
    const uint32_t fb32 = (uint32_t)video.v_baseAddr;
    const uint32_t wantSize = (NEZHA_DD_PANEL_H << 16) | (NEZHA_DD_PANEL_W / 2u);
    const uint32_t v0Src = ddRd(gNezhaDd.mdp, NEZHA_DD_VIG0 + NEZHA_DD_REC + 0x4cu);
    const uint32_t v1Src = ddRd(gNezhaDd.mdp, NEZHA_DD_VIG1 + NEZHA_DD_REC + 0x4cu);
    const uint32_t v0Sz  = ddRd(gNezhaDd.mdp, NEZHA_DD_VIG0 + NEZHA_DD_REC + 0x14u);
    const uint32_t v1Sz  = ddRd(gNezhaDd.mdp, NEZHA_DD_VIG1 + NEZHA_DD_REC + 0x14u);
    if (v0Src != fb32 || v1Src != fb32 || v0Sz != wantSize || v1Sz != wantSize) {
        IOLog("NEZHA DPU DIRECT: skip pipe mismatch fb=%#x v0=%#x/%#x v1=%#x/%#x\n",
              fb32, v0Src, v0Sz, v1Src, v1Sz);
        gNezhaDd.failed = true;
        return false;
    }

    const uint32_t groups = ddRd(gNezhaDd.smmu, 0x20u) & 0xffu;
    const uint32_t banks = ddRd(gNezhaDd.smmu, 0x24u) & 0xffu;
    uint32_t group = ~0u;
    for (uint32_t n = 0; n < groups; ++n) {
        const uint32_t smr = ddRd(gNezhaDd.smmu, 0x800u + 4u * n);
        if ((smr >> 31) && (smr & 0x7fffu) == NEZHA_DD_STREAM_ID) {
            group = n;
            break;
        }
    }
    if (group == ~0u) {
        IOLog("NEZHA DPU DIRECT: skip stream 0x800 absent (groups=%u)\n", groups);
        gNezhaDd.failed = true;
        return false;
    }
    const uint32_t s2cr = ddRd(gNezhaDd.smmu, 0xc00u + 4u * group);
    const uint32_t bank = s2cr & 0xffu;
    if (((s2cr >> 16) & 3u) != 0u || bank >= banks) {
        IOLog("NEZHA DPU DIRECT: skip s2cr=%#x bank=%u/%u\n", s2cr, bank, banks);
        gNezhaDd.failed = true;
        return false;
    }
    gNezhaDd.bank = bank;
    gNezhaDd.cbMap = ddMapMmio(NEZHA_DD_SMMU_PHYS + (128ull + bank) * 0x1000ull, 0x1000u);
    if (!gNezhaDd.cbMap) {
        IOLog("NEZHA DPU DIRECT: skip cb map failed\n");
        gNezhaDd.failed = true;
        return false;
    }
    gNezhaDd.cb = reinterpret_cast<volatile uint8_t *>(gNezhaDd.cbMap->getVirtualAddress());
    const uint32_t cbar = ddRd(gNezhaDd.smmu, 0x1000u + 4u * bank);
    const uint32_t sctlr = ddRd(gNezhaDd.cb, 0x0u);
    gNezhaDd.savedSctlr = sctlr;
    if (((cbar >> 16) & 3u) != 1u || (sctlr & 1u) != 0u) {
        IOLog("NEZHA DPU DIRECT: skip bank=%u cbar=%#x sctlr=%#x\n", bank, cbar, sctlr);
        gNezhaDd.failed = true;
        return false;
    }

    gNezhaDd.tableBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut, NEZHA_DD_TABLES * 0x1000u, 0x000000fffffff000ULL);
    if (!gNezhaDd.tableBuf || gNezhaDd.tableBuf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        IOLog("NEZHA DPU DIRECT: skip table alloc failed\n");
        OSSafeReleaseNULL(gNezhaDd.tableBuf);
        gNezhaDd.failed = true;
        return false;
    }
    gNezhaDd.tables = reinterpret_cast<uint8_t *>(gNezhaDd.tableBuf->getBytesNoCopy());
    bzero(gNezhaDd.tables, NEZHA_DD_TABLES * 0x1000u);
    for (uint32_t n = 0; n < NEZHA_DD_TABLES; ++n) {
        IOByteCount segLen = 0;
        const addr64_t pa = gNezhaDd.tableBuf->getPhysicalSegment(n * 0x1000u, &segLen, kIOMemoryMapperNone);
        if (!pa || (pa & 0xfffull) || pa >= NEZHA_DD_PA_LIMIT || segLen < 0x1000u) {
            IOLog("NEZHA DPU DIRECT: skip table pa[%u]=%#llx len=%llu\n",
                  n, (unsigned long long)pa, (unsigned long long)segLen);
            gNezhaDd.failed = true;
            return false;
        }
        gNezhaDd.tablePa[n] = pa;
    }

    /* Level 1: 0..1 GiB -> L2 table; 1..4 GiB -> 1 GiB 1:1 blocks (UEFI FB at 0xfc800000 stays valid). */
    ddTable(0)[0] = gNezhaDd.tablePa[1] | 3ull;
    for (uint64_t g = 1; g < 4; ++g) {
        ddTable(0)[g] = (g << 30) | NEZHA_DD_PTE_ATTR | 1ull;
    }
    /* Level 2: 2 MiB 1:1 blocks everywhere except 0x10000000..0x18000000 (8 x 16 MiB L3 slots). */
    for (uint32_t m = 0; m < 512u; ++m) {
        const int idx = nezha_dd_l2_table_index(m);
        if (idx >= 0) {
            ddTable(1)[m] = gNezhaDd.tablePa[idx] | 3ull;
        } else {
            ddTable(1)[m] = ((uint64_t)m << 21) | NEZHA_DD_PTE_ATTR | 1ull;
        }
    }
    ddClean(gNezhaDd.tables, NEZHA_DD_TABLES * 0x1000u);

    ddWr(gNezhaDd.cb, 0x10u, (7u << 15) | 2u); /* TCR2: 40-bit PA */
    ddWr(gNezhaDd.cb, 0x20u, (uint32_t)gNezhaDd.tablePa[0]);
    ddWr(gNezhaDd.cb, 0x24u, (uint32_t)(gNezhaDd.tablePa[0] >> 32));
    ddWr(gNezhaDd.cb, 0x30u, 32u | (1u << 23)); /* TCR: T0SZ=32 (4 GiB), 4 KiB, uncached walk, EPD1 */
    ddWr(gNezhaDd.cb, 0x38u, 0x44u);            /* MAIR0 attr 0: Normal Non-Cacheable */
    ddWr(gNezhaDd.cb, 0x58u, 0xffffffffu);      /* clear FSR */
    __asm__ volatile("dsb sy" ::: "memory");

    const uint64_t rbTtbr = ((uint64_t)ddRd(gNezhaDd.cb, 0x24u) << 32) | ddRd(gNezhaDd.cb, 0x20u);
    const uint32_t rbTcr = ddRd(gNezhaDd.cb, 0x30u);
    if (rbTtbr != gNezhaDd.tablePa[0] || rbTcr != (32u | (1u << 23))) {
        IOLog("NEZHA DPU DIRECT: skip bank=%u refused tables ttbr=%#llx tcr=%#x\n",
              bank, (unsigned long long)rbTtbr, rbTcr);
        gNezhaDd.failed = true;
        return false;
    }
    ddTlbFlush();
    /* Enable translation + TEX remap + AF + fault report/terminate (no stall). */
    ddWr(gNezhaDd.cb, 0x0u, (1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 6));
    __asm__ volatile("dsb sy" ::: "memory");
    IOSleep(40);
    const uint32_t sctlrNow = ddRd(gNezhaDd.cb, 0x0u);
    const uint32_t fsrNow = ddRd(gNezhaDd.cb, 0x58u);
    if ((sctlrNow & 1u) == 0u || (fsrNow & 0x1feu) != 0u) {
        ddWr(gNezhaDd.cb, 0x0u, sctlr);
        __asm__ volatile("dsb sy" ::: "memory");
        IOLog("NEZHA DPU DIRECT: skip bank=%u faulted sctlr=%#x fsr=%#x\n", bank, sctlrNow, fsrNow);
        gNezhaDd.failed = true;
        return false;
    }

    gNezhaDd.savedSrc0[0] = v0Src;
    gNezhaDd.savedSrc0[1] = v1Src;
    gNezhaDd.savedStride[0] = ddRd(gNezhaDd.mdp, NEZHA_DD_VIG0 + NEZHA_DD_REC + 0x5cu);
    gNezhaDd.savedStride[1] = ddRd(gNezhaDd.mdp, NEZHA_DD_VIG1 + NEZHA_DD_REC + 0x5cu);
    if (!gNezhaDd.shownLock) {
        __atomic_store_n(&gNezhaDd.shownLock, IOLockAlloc(), __ATOMIC_RELEASE);
    }
    ddPllCalibrate();
    gNezhaDd.ready = true;
    IOLog("NEZHA DPU DIRECT: ready bank=%u slots=%ux%uMiB fb=%#x stride=%u line=%#x\n",
          bank, NEZHA_DD_SLOTS, NEZHA_DD_SLOT_BYTES >> 20, fb32, gNezhaDd.savedStride[0],
          ddRd(gNezhaDd.mdp, NEZHA_DD_INTF1_LINE));
    return true;
}

static uint64_t ddMapSurface(IOMemoryDescriptor *mem, uint32_t bytes, uint32_t *slotOut)
{
    const uint64_t now = mach_absolute_time();
    uint32_t s = NEZHA_DD_SLOTS, oldest = NEZHA_DD_SLOTS;
    for (uint32_t i = 0; i < NEZHA_DD_SLOTS; ++i) {
        if (gNezhaDd.slot[i].mem == mem && gNezhaDd.slot[i].bytes == bytes) {
            s = i;
            break;
        }
        if (i != gNezhaDd.activeSlot) {
            if (oldest == NEZHA_DD_SLOTS || !gNezhaDd.slot[i].mem ||
                (gNezhaDd.slot[oldest].mem && gNezhaDd.slot[i].used < gNezhaDd.slot[oldest].used)) {
                oldest = i;
            }
        }
    }
    if (s < NEZHA_DD_SLOTS) {
        gNezhaDd.slot[s].used = now;
        if (slotOut) *slotOut = s;
        return nezha_dd_slot_iova(s);
    }
    s = oldest < NEZHA_DD_SLOTS ? oldest : 0u;
    if (gNezhaDd.slot[s].mem) {
        if (gNezhaDd.slot[s].prepared) gNezhaDd.slot[s].mem->complete(kIODirectionOut);
        gNezhaDd.slot[s].mem->release();
        gNezhaDd.slot[s] = {};
    }
    mem->retain();
    const bool prepOk = (mem->prepare(kIODirectionOut) == kIOReturnSuccess);
    if (!prepOk) {
        mem->release();
        return 0ull;
    }
    const uint32_t pages = (bytes + 0xfffu) >> 12;
    uint32_t page = 0;
    uint64_t firstPa = 0ull;
    IOByteCount off = 0;
    while (page < pages) {
        IOByteCount segLen = 0;
        const addr64_t pa = mem->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || (pa & 0xfffull) || pa >= NEZHA_DD_PA_LIMIT || segLen < 0x1000u) {
            mem->complete(kIODirectionOut);
            mem->release();
            return 0ull;
        }
        uint64_t curPa = pa;
        IOByteCount rem = segLen & ~IOByteCount(0xfffu);
        while (rem >= 0x1000u && page < pages) {
            if (page == 0u) firstPa = curPa;
            ddTable(nezha_dd_l3_table_for_page(s, page))[nezha_dd_l3_entry_for_page(page)] =
                curPa | NEZHA_DD_PTE_ATTR | 3ull;
            curPa += 0x1000ull;
            rem -= 0x1000u;
            off += 0x1000u;
            ++page;
        }
    }
    for (uint32_t p = pages; p < (NEZHA_DD_SLOT_BYTES >> 12); ++p) {
        ddTable(nezha_dd_l3_table_for_page(s, p))[nezha_dd_l3_entry_for_page(p)] = 0ull;
    }
    ddClean(ddTable(2u + s * NEZHA_DD_SLOT_TABLES), NEZHA_DD_SLOT_TABLES * 0x1000u);
    ddTlbFlush();
    gNezhaDd.slot[s] = { mem, bytes, now, firstPa, true };
    __atomic_fetch_add(&gNezhaDd.remaps, 1u, __ATOMIC_RELEASE);
    if (slotOut) *slotOut = s;
    return nezha_dd_slot_iova(s);
}

static void ddPublishShownPa(uint64_t newPa)
{
    IOLock *lk = __atomic_load_n(&gNezhaDd.shownLock, __ATOMIC_ACQUIRE);
    if (lk) IOLockLock(lk);
    __atomic_store_n(&gNezhaDd.shownFirstPa, newPa & ~0xFFFULL, __ATOMIC_RELEASE);
    gNezhaDd.shownSeq++;
    if (lk) {
        IOLockWakeup(lk, &gNezhaDd.shownSeq, false);
        IOLockUnlock(lk);
    }
}

} // namespace

extern "C" uint32_t nezha_dpu_direct_remaps(void)
{
    return __atomic_load_n(&gNezhaDd.remaps, __ATOMIC_ACQUIRE);
}

extern "C" uint64_t nezha_dpu_direct_shown_first_pa(void)
{
    return __atomic_load_n(&gNezhaDd.shownFirstPa, __ATOMIC_ACQUIRE);
}

extern "C" uint32_t nezha_dpu_direct_flip_in_flight(void)
{
    return __atomic_load_n(&gNezhaDd.flipInFlight, __ATOMIC_ACQUIRE);
}

extern "C" bool nezha_dpu_direct_next_vsync(uint64_t now, uint64_t prev_vsync, uint64_t *next_out, uint64_t *period_out)
{
    if (!next_out || !gNezhaDd.ready || !gNezhaDd.pllEnabled || !gNezhaDd.pll.locked) return false;
    ddPllObserveLocked();
    const uint64_t next = nezha_dd_pll_next_vsync(&gNezhaDd.pll, now, prev_vsync, ddUsToTicks(500ull));
    if (next == 0ull) return false;
    *next_out = next;
    if (period_out) *period_out = gNezhaDd.pll.period_ticks;
    return true;
}

extern "C" uint32_t nezha_dpu_direct_shown_waits(void)
{
    return __atomic_load_n(&gNezhaDd.shownWaits, __ATOMIC_ACQUIRE);
}

extern "C" void nezha_dpu_direct_begin_flip(void)
{
    __atomic_fetch_add(&gNezhaDd.flipInFlight, 1u, __ATOMIC_ACQ_REL);
}

extern "C" void nezha_dpu_direct_end_flip(void)
{
    IOLock *lk = __atomic_load_n(&gNezhaDd.shownLock, __ATOMIC_ACQUIRE);
    if (lk) IOLockLock(lk);
    uint32_t cur = __atomic_load_n(&gNezhaDd.flipInFlight, __ATOMIC_ACQUIRE);
    if (cur > 0u) {
        __atomic_store_n(&gNezhaDd.flipInFlight, cur - 1u, __ATOMIC_RELEASE);
    }
    gNezhaDd.shownSeq++;
    if (lk) {
        IOLockWakeup(lk, &gNezhaDd.shownSeq, false);
        IOLockUnlock(lk);
    }
}

extern "C" bool nezha_dpu_direct_wait_not_shown(uint64_t pa, uint32_t max_ms)
{
    pa &= ~0xFFFULL;
    if (!pa ||
        __atomic_load_n(&gNezhaDd.shownFirstPa, __ATOMIC_ACQUIRE) != pa ||
        __atomic_load_n(&gNezhaDd.flipInFlight, __ATOMIC_ACQUIRE) == 0u) {
        return false;
    }
    IOLock *lk = __atomic_load_n(&gNezhaDd.shownLock, __ATOMIC_ACQUIRE);
    if (!lk) return false;
    __atomic_fetch_add(&gNezhaDd.shownWaits, 1u, __ATOMIC_RELAXED);
    uint64_t dl = 0;
    clock_interval_to_deadline(max_ms ? max_ms : 25u, NSEC_PER_MSEC, &dl);
    IOLockLock(lk);
    while (__atomic_load_n(&gNezhaDd.shownFirstPa, __ATOMIC_ACQUIRE) == pa &&
           __atomic_load_n(&gNezhaDd.flipInFlight, __ATOMIC_ACQUIRE) > 0u) {
        if (mach_absolute_time() >= dl) {
            __atomic_fetch_add(&gNezhaDd.shownWaitTimeouts, 1u, __ATOMIC_RELAXED);
            break;
        }
        (void)IOLockSleepDeadline(lk, &gNezhaDd.shownSeq, dl, THREAD_UNINT);
    }
    IOLockUnlock(lk);
    return true;
}

extern "C" void nezha_dpu_direct_off(void)
{
    if (gNezhaDd.ready && gNezhaDd.showing) {
        ddWr(gNezhaDd.mdp, NEZHA_DD_VIG0 + NEZHA_DD_REC + 0x4cu, gNezhaDd.savedSrc0[0]);
        ddWr(gNezhaDd.mdp, NEZHA_DD_VIG0 + NEZHA_DD_REC + 0x5cu, gNezhaDd.savedStride[0]);
        ddWr(gNezhaDd.mdp, NEZHA_DD_VIG1 + NEZHA_DD_REC + 0x4cu, gNezhaDd.savedSrc0[1]);
        ddWr(gNezhaDd.mdp, NEZHA_DD_VIG1 + NEZHA_DD_REC + 0x5cu, gNezhaDd.savedStride[1]);
        __asm__ volatile("dsb sy" ::: "memory");
        (void)ddFlushWait();
        gNezhaDd.showing = false;
        IOLog("NEZHA DPU DIRECT: restored UEFI FB after %u frames\n", gNezhaDd.shown);
    }
    for (uint32_t i = 0; i < NEZHA_DD_SLOTS; ++i) {
        if (gNezhaDd.slot[i].mem) {
            if (gNezhaDd.slot[i].prepared) gNezhaDd.slot[i].mem->complete(kIODirectionOut);
            gNezhaDd.slot[i].mem->release();
            gNezhaDd.slot[i] = {};
        }
    }
    __atomic_store_n(&gNezhaDd.flipInFlight, 0u, __ATOMIC_RELEASE);
    ddPublishShownPa(0ull);
    gNezhaDd.activeSlot = NEZHA_DD_SLOTS;
}

extern "C" bool nezha_dpu_direct_want(uint32_t width, uint32_t height, uint64_t stride)
{
    if (!gNezhaDd.cfgParsed) {
        unsigned v = 1u;
        PE_parse_boot_argn("nezha-dpu-direct", &v, sizeof v);
        gNezhaDd.cfgEnabled = (v != 0u);
        gNezhaDd.activeSlot = NEZHA_DD_SLOTS;
        gNezhaDd.cfgParsed = true;
    }
    if (!gNezhaDd.cfgEnabled || gNezhaDd.failed) return false;
    if (!nezha_dd_layout_valid(width, height, stride, stride * (uint64_t)(height - 1u) + (uint64_t)width * 4ull)) {
        return false;
    }
    /* Wait until GPU has submitted at least one frame so early CPU boot frames stay on standard path. */
    if (&native_adreno_ring0_fences) {
        uint32_t sub = 0u, ret = 0u;
        if (!native_adreno_ring0_fences(&sub, &ret) || sub == 0u) return false;
    }
    return true;
}

extern "C" bool nezha_dpu_direct_show(IOMemoryDescriptor *mem, uint32_t width, uint32_t height, uint64_t stride)
{
    if (!mem || !nezha_dpu_direct_want(width, height, stride)) return false;
    const uint64_t need = stride * (uint64_t)(height - 1u) + (uint64_t)width * 4ull;
    if (!nezha_dd_layout_valid(width, height, stride, mem->getLength())) return false;
    if (!gNezhaDd.ready && (gNezhaDd.tried || !ddSetup())) return false;

    uint32_t slot = NEZHA_DD_SLOTS;
    const uint64_t iova = ddMapSurface(mem, (uint32_t)need, &slot);
    if (!iova || (iova >> 32) != 0) {
        IOLog("NEZHA DPU DIRECT: map failed, fallback to GOPSCAN\n");
        nezha_dpu_direct_off();
        gNezhaDd.failed = true;
        return false;
    }
    ddWr(gNezhaDd.mdp, NEZHA_DD_VIG0 + NEZHA_DD_REC + 0x4cu, (uint32_t)iova);
    ddWr(gNezhaDd.mdp, NEZHA_DD_VIG0 + NEZHA_DD_REC + 0x5cu, (uint32_t)stride);
    ddWr(gNezhaDd.mdp, NEZHA_DD_VIG1 + NEZHA_DD_REC + 0x4cu, (uint32_t)iova);
    ddWr(gNezhaDd.mdp, NEZHA_DD_VIG1 + NEZHA_DD_REC + 0x5cu, (uint32_t)stride);
    __asm__ volatile("dsb sy" ::: "memory");

    const bool ok = ddFlushWait();
    const uint32_t fsr = ddRd(gNezhaDd.cb, 0x58u);
    if ((fsr & 0x1feu) != 0u) {
        IOLog("NEZHA DPU DIRECT: SMMU fault fsr=%#x, fallback to GOPSCAN\n", fsr);
        nezha_dpu_direct_off();
        gNezhaDd.failed = true;
        return false;
    }
    if (!ok) {
        if (++gNezhaDd.consecUnlatched >= 3u) {
            IOLog("NEZHA DPU DIRECT: 3 unlatched flips, fallback to GOPSCAN\n");
            nezha_dpu_direct_off();
            gNezhaDd.failed = true;
            return false;
        }
    } else {
        gNezhaDd.consecUnlatched = 0u;
        ddPublishShownPa(gNezhaDd.slot[slot].firstPa);
    }
    gNezhaDd.activeSlot = slot;
    gNezhaDd.showing = true;
    gNezhaDd.shown++;
    if (gNezhaDd.shown == 1u || gNezhaDd.shown == 10u || gNezhaDd.shown == 50u || (gNezhaDd.shown % 1000u) == 0u) {
        uint64_t perNs = 0ull;
        if (gNezhaDd.pll.locked) absolutetime_to_nanoseconds(gNezhaDd.pll.period_ticks, &perNs);
        const uint32_t lAvg = gNezhaDd.latchSamples ? (uint32_t)(gNezhaDd.latchTotalUs / gNezhaDd.latchSamples) : 0u;
        const uint32_t lMax = (uint32_t)gNezhaDd.latchMaxUs;
        gNezhaDd.latchTotalUs = 0ull;
        gNezhaDd.latchMaxUs = 0ull;
        gNezhaDd.latchSamples = 0u;
        IOLog("NEZHA DPU DIRECT: #%u iova=%#x latch=%u kick=%u unl=%u remaps=%u fsr=%#x pll=%u per=%u lw=%u/%u\n",
              gNezhaDd.shown, (uint32_t)iova, gNezhaDd.latched, gNezhaDd.kicked,
              gNezhaDd.unlatched, gNezhaDd.remaps, fsr,
              gNezhaDd.pll.locked ? 1u : 0u, (uint32_t)(perNs / 1000ull), lAvg, lMax);
    }
    return true;
}
