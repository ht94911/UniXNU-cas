/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include "NezhaDpuDirectMath.h"

int main(void)
{
    /* Verify 16 MiB per slot holds 1200x2608 stride=4864 (12,685,312 B = 3,097 pages <= 4,096) */
    assert(NEZHA_DD_SLOT_BYTES == 16u * 1024u * 1024u);
    assert(NEZHA_DD_TABLES == 66u);
    assert(nezha_dd_layout_valid(1200, 2608, 4800, 12518400));
    assert(nezha_dd_layout_valid(1200, 2608, 4864, 12685312));
    assert(!nezha_dd_layout_valid(1200, 2608, 4864, 12680000)); /* too short */
    assert(!nezha_dd_layout_valid(1200, 2608, 9600, 25036800)); /* RGBA16F rejected */
    assert(!nezha_dd_layout_valid(1200, 2608, 4796, 12685312)); /* stride < width*4 */
    assert(!nezha_dd_layout_valid(1200, 2608, 4802, 12685312)); /* unaligned stride */
    assert(!nezha_dd_layout_valid(880, 1912, 3520, 6730240));   /* non-native rejected */

    /* Verify IOVA slot window 0x10000000..0x18000000 never overlaps 0xfc800000 UEFI FB */
    for (uint32_t s = 0; s < NEZHA_DD_SLOTS; ++s) {
        uint64_t iova = nezha_dd_slot_iova(s);
        assert(iova == 0x10000000ull + (uint64_t)s * 0x1000000ull);
        assert(iova + NEZHA_DD_SLOT_BYTES <= 0x18000000ull);
        assert((iova >> 32) == 0);
    }
    assert(nezha_dd_slot_iova(NEZHA_DD_SLOTS) == 0ull);

    /* Verify L2 index mapping covers exactly [128..191] -> tables [2..65], 1:1 elsewhere */
    assert(nezha_dd_l2_table_index(127) == -1);
    assert(nezha_dd_l2_table_index(128) == 2);
    assert(nezha_dd_l2_table_index(191) == 65);
    assert(nezha_dd_l2_table_index(192) == -1);
    assert(nezha_dd_l3_table_for_page(0, 0) == 2 && nezha_dd_l3_entry_for_page(0) == 0);
    assert(nezha_dd_l3_table_for_page(7, 4095) == 65 && nezha_dd_l3_entry_for_page(4095) == 511);

    puts("PASS: T4-K4 SM8850 DPU zero-copy direct scanout 16MiB slot & L2/L3 page-table math");
    return 0;
}
