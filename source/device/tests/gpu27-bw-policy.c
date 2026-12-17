/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include "../package/gpu/NezhaGpuPerfPolicy.h"

static const uint8_t legacy_bw[18] = {1,1,1,2,2,2,3,3,4,5,6,7,7,8,9,10,11,11};
static const uint8_t boost_bw[18]  = {1,1,1,2,2,2,3,3,4,7,9,10,10,11,11,11,11,11};

int main(void) {
    /* 1. Active tiers (level 10..18) with bat_stage 0, 1, 2 (<49.0 C) and demand=1 -> bw=11 (20.83 GB/s),
     *    even when GPU die >= 80 C (cool=0) or thermal cap active! */
    for (uint32_t bs = 0; bs < 3u; ++bs) {
        for (uint32_t lv = 10u; lv <= 18u; ++lv) {
            uint32_t bw = nezha_gpu_perf_bandwidth_v2(lv, boost_bw[lv - 1], 0u, 0, 1, 14u, 1, bs);
            assert(bw == 11u);
        }
    }
    /* 2. Battery >= 49.0 C (bat_stage == 3) -> drops back cleanly to conservative legacy base */
    for (uint32_t lv = 10u; lv <= 18u; ++lv) {
        uint32_t bw = nezha_gpu_perf_bandwidth_v2(lv, legacy_bw[lv - 1], 0u, 0, 1, 0u, 1, 3u);
        assert(bw == legacy_bw[lv - 1]);
    }
    /* 3. Idle/low tiers (level 1..9) -> zero extra DDR BW even when bw_boost=1 */
    for (uint32_t lv = 1u; lv <= 9u; ++lv) {
        assert(boost_bw[lv - 1] == legacy_bw[lv - 1]);
        uint32_t bw = nezha_gpu_perf_bandwidth_v2(lv, boost_bw[lv - 1], 0u, 1, 1, 0u, 1, 0u);
        assert(bw == legacy_bw[lv - 1]);
    }
    /* 4. No demand at active tier -> uses raised active floor (boost_bw) while bat_stage<3 */
    assert(nezha_gpu_perf_bandwidth_v2(11u, boost_bw[10], 0u, 0, 0, 0u, 1, 0u) == 9u);
    assert(nezha_gpu_perf_bandwidth_v2(14u, boost_bw[13], 0u, 0, 0, 0u, 1, 2u) == 11u);
    /* 5. bw_boost=0 -> 100% legacy behavior */
    assert(nezha_gpu_perf_bandwidth_v2(10u, legacy_bw[9], 0u, 1, 1, 0u, 0, 0u) == 5u);
    assert(nezha_gpu_perf_bandwidth_v2(11u, legacy_bw[10], 0u, 0, 1, 0u, 0, 0u) == 6u);
    assert(nezha_gpu_perf_bandwidth_v2(12u, legacy_bw[11], 4u, 1, 1, 0u, 0, 0u) == 7u);
    puts("[PASS] T5-K1 GPU27 DDR bandwidth boost (<49.0C bat_stage<3, idle zero-regression, legacy fallback)");
    return 0;
}
