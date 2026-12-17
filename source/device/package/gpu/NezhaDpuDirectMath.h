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
