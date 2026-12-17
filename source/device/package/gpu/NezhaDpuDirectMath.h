/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* SM8850 DPU13 / Display SMMU-500 zero-copy direct scanout constants (verified on Xiaomi 17 series).
 * nezha native 1200x2608 BGRA8888 (stride=4864, 12,685,312 B = 3,097 4 KiB pages) requires
 * 8 L3 tables (16 MiB) per slot instead of ios-hyper's 4 L3 tables (8 MiB). */
enum {
    NEZHA_DD_SMMU_PHYS   = 0x15000000u,
    NEZHA_DD_MDP_PHYS    = 0x09801000u,
    NEZHA_DD_MDP_SIZE    = 0x001a0000u,
    NEZHA_DD_IOVA_BASE   = 0x10000000u, /* 256 MiB: safe window well below 0xfc800000 UEFI FB */
    NEZHA_DD_SLOT_TABLES = 8u,          /* 8 x 2 MiB = 16 MiB per slot (4096 4 KiB pages) */
    NEZHA_DD_SLOT_BYTES  = NEZHA_DD_SLOT_TABLES * 0x200000u,
    NEZHA_DD_SLOTS       = 8u,          /* 8 slots = 128 MiB IOVA (covers all 7 backboardd swapchain bufs) */
    NEZHA_DD_TABLES      = 2u + NEZHA_DD_SLOTS * NEZHA_DD_SLOT_TABLES, /* 66 4 KiB pages = 264 KiB */
    NEZHA_DD_VIG0        = 0x2b000u,
    NEZHA_DD_VIG1        = 0x34000u,
    NEZHA_DD_REC         = 0x1000u,
    NEZHA_DD_CTL0        = 0x1f000u,
    NEZHA_DD_INTF1_FRAME = 0x18e0acu,
    NEZHA_DD_INTF1_LINE  = 0x18e0b0u,
    NEZHA_DD_PANEL_W     = 1200u,
    NEZHA_DD_PANEL_H     = 2608u,
    NEZHA_DD_STREAM_ID   = 0x800u,
    NEZHA_DD_MAX_STRIDE  = 6144u        /* excludes RGBA16F (>= 9600 B/row) automatically */
};

/* ARMv8 LPAE stage-1 descriptor attributes: AttrIndx=0 (MAIR0 0x44 Normal NC), AP=01 RW, ISH, AF=1 */
#define NEZHA_DD_PTE_ATTR ((1ull << 6) | (3ull << 8) | (1ull << 10))
#define NEZHA_DD_PA_LIMIT (1ull << 40)

static inline bool nezha_dd_layout_valid(uint32_t width, uint32_t height, uint64_t stride, uint64_t bytes)
{
    if (width != NEZHA_DD_PANEL_W || height != NEZHA_DD_PANEL_H) return false;
    if (stride < (uint64_t)width * 4ull || stride > NEZHA_DD_MAX_STRIDE || (stride & 3ull) != 0ull) return false;
    const uint64_t need = stride * (uint64_t)(height - 1u) + (uint64_t)width * 4ull;
    if (bytes < need) return false;
    const uint64_t pages = (need + 0xfffull) >> 12;
    return pages > 0 && pages <= (uint64_t)(NEZHA_DD_SLOT_BYTES >> 12);
}

static inline uint64_t nezha_dd_slot_iova(uint32_t slot)
{
    if (slot >= NEZHA_DD_SLOTS) return 0ull;
    return (uint64_t)NEZHA_DD_IOVA_BASE + (uint64_t)slot * (uint64_t)NEZHA_DD_SLOT_BYTES;
}

static inline int nezha_dd_l2_table_index(uint32_t l2_entry)
{
    if (l2_entry >= 512u) return -1;
    const uint64_t iova = (uint64_t)l2_entry << 21;
    const uint64_t end = (uint64_t)NEZHA_DD_IOVA_BASE + (uint64_t)NEZHA_DD_SLOTS * (uint64_t)NEZHA_DD_SLOT_BYTES;
    if (iova >= NEZHA_DD_IOVA_BASE && iova < end) {
        return (int)(2u + ((iova - NEZHA_DD_IOVA_BASE) >> 21));
    }
    return -1;
}

static inline uint32_t nezha_dd_l3_table_for_page(uint32_t slot, uint32_t page)
{
    return 2u + slot * NEZHA_DD_SLOT_TABLES + (page >> 9);
}

static inline uint32_t nezha_dd_l3_entry_for_page(uint32_t page)
{
    return page & 511u;
}

/* T7-K1: Pure SM8850 DPU INTF1 hardware scanline VSYNC PLL math (host-testable, zero MMIO). */
typedef struct NezhaDpuPll {
    bool     locked;
    uint32_t lines;
    uint64_t line_ticks;
    uint64_t period_ticks;
    uint64_t start_ticks;
    uint32_t frame;
    uint64_t ref_start_ticks;
    uint32_t ref_frame;
} NezhaDpuPll;

static inline bool nezha_dd_pll_init(NezhaDpuPll *p, uint32_t lines,
                                     uint64_t t0, uint32_t l0,
                                     uint64_t t1, uint32_t l1, uint32_t f1,
                                     uint64_t t2, uint32_t l2, uint32_t f2,
                                     uint64_t min_period_ticks, uint64_t max_period_ticks)
{
    if (!p || lines < 256u || l1 <= l0 || t1 <= t0 || f2 == f1) return false;
    const uint32_t df = f2 - f1;
    if (df == 0u || df > 64u) return false;
    const uint64_t line_ticks = (t1 - t0) / (uint64_t)(l1 - l0);
    if (line_ticks == 0ull) return false;
    const uint64_t start1 = t1 - (uint64_t)l1 * line_ticks;
    const uint64_t start2 = t2 - (uint64_t)l2 * line_ticks;
    if (start2 <= start1) return false;
    const uint64_t period = (start2 - start1) / (uint64_t)df;
    if (period < min_period_ticks || period > max_period_ticks) return false;
    /* Command-mode readout must be faster than a full refresh period. */
    if (line_ticks * (uint64_t)lines > period) return false;
    p->locked = true;
    p->lines = lines;
    p->line_ticks = line_ticks;
    p->period_ticks = period;
    p->start_ticks = start2;
    p->frame = f2;
    p->ref_start_ticks = start2;
    p->ref_frame = f2;
    return true;
}

static inline void nezha_dd_pll_observe(NezhaDpuPll *p, uint64_t now, uint32_t frame, uint32_t line,
                                        uint64_t min_period_ticks, uint64_t max_period_ticks)
{
    if (!p || !p->locked || line < 8u || line >= p->lines) return;
    const uint64_t start = now - (uint64_t)line * p->line_ticks;
    p->start_ticks = start;
    p->frame = frame;
    const uint32_t df = frame - p->ref_frame;
    if (df >= 240u && df < 0x80000000u && start > p->ref_start_ticks) {
        const uint64_t cand = (start - p->ref_start_ticks) / (uint64_t)df;
        if (cand >= min_period_ticks && cand <= max_period_ticks) {
            p->period_ticks = cand;
        }
        /* Slide anchor every ~4s so long runs stay tight without overflow. */
        if (df >= 480u) {
            p->ref_start_ticks = start;
            p->ref_frame = frame;
        }
    }
}

static inline uint64_t nezha_dd_pll_next_start(const NezhaDpuPll *p, uint64_t after)
{
    if (!p || !p->locked || p->period_ticks == 0ull) return 0ull;
    if (after <= p->start_ticks) return p->start_ticks;
    const uint64_t delta = after - p->start_ticks;
    const uint64_t steps = (delta + p->period_ticks - 1ull) / p->period_ticks;
    return p->start_ticks + steps * p->period_ticks;
}

static inline uint64_t nezha_dd_pll_next_vsync(const NezhaDpuPll *p, uint64_t now, uint64_t prev_vsync,
                                               uint64_t min_lead_ticks)
{
    if (!p || !p->locked || p->period_ticks == 0ull) return 0ull;
    uint64_t next = nezha_dd_pll_next_start(p, now + min_lead_ticks);
    if (prev_vsync != 0ull && next < prev_vsync + (p->period_ticks >> 1)) {
        next += p->period_ticks;
    }
    return next;
}
