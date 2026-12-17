// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "NezhaDpuDirectMath.h"

int main() {
    /* Simulate SM8850 24 MHz mach_absolute_time (24 ticks/us):
     * 120.000 Hz => period = 200,000 ticks (8,333.33 us).
     * Panel height = 2608 lines, command-mode readout ~4,300 us => ~39.57 ticks/line (use 40 ticks/line). */
    constexpr uint64_t kTicksPerUs = 24ull;
    constexpr uint64_t kPeriod = 200000ull; /* 8333.33 us */
    constexpr uint64_t kLineTicks = 40ull;  /* 1.667 us/line => 2608 lines = 4346.7 us */
    constexpr uint64_t kMinPer = (1000000000ull / 135ull) * kTicksPerUs / 1000ull; /* ~7407 us */
    constexpr uint64_t kMaxPer = (1000000000ull / 105ull) * kTicksPerUs / 1000ull; /* ~9523 us */

    NezhaDpuPll pll{};
    const uint64_t f1Start = 10000000ull;
    const uint64_t t0 = f1Start + 200ull * kLineTicks;
    const uint64_t t1 = f1Start + 700ull * kLineTicks;
    const uint64_t f2Start = f1Start + kPeriod;
    const uint64_t t2 = f2Start + 350ull * kLineTicks;

    assert(nezha_dd_pll_init(&pll, NEZHA_DD_PANEL_H, t0, 200u, t1, 700u, 10u, t2, 350u, 11u, kMinPer, kMaxPer));
    assert(pll.locked);
    assert(pll.line_ticks == kLineTicks);
    assert(pll.period_ticks == kPeriod);
    assert(pll.start_ticks == f2Start);

    /* Reject 60 Hz panel period (16.67 ms > max 9.52 ms) */
    NezhaDpuPll bad60{};
    const uint64_t f2_60 = f1Start + 2ull * kPeriod;
    assert(!nezha_dd_pll_init(&bad60, NEZHA_DD_PANEL_H, t0, 200u, t1, 700u, 10u, f2_60 + 350ull * kLineTicks, 350u, 11u, kMinPer, kMaxPer));
    assert(!bad60.locked);

    /* Reject non-advancing lines or zero frame delta */
    NezhaDpuPll badLine{};
    assert(!nezha_dd_pll_init(&badLine, NEZHA_DD_PANEL_H, t0, 700u, t1, 700u, 10u, t2, 350u, 11u, kMinPer, kMaxPer));
    assert(!nezha_dd_pll_init(&badLine, NEZHA_DD_PANEL_H, t0, 200u, t1, 700u, 10u, t2, 350u, 10u, kMinPer, kMaxPer));

    /* Verify monotonic phase-locked VSYNC progression + half-period de-bounce */
    const uint64_t minLead = 500ull * kTicksPerUs;
    uint64_t prev = nezha_dd_pll_next_vsync(&pll, f2Start + 1000ull, 0ull, minLead);
    assert(prev == f2Start + kPeriod);

    /* If vsyncTick fires slightly early (200us before prev), next must advance a full period (no double-tick!) */
    uint64_t earlyNext = nezha_dd_pll_next_vsync(&pll, prev - 200ull * kTicksPerUs, prev, minLead);
    assert(earlyNext == prev + kPeriod);

    /* If vsyncTick fires slightly late (600us after prev), next must still land cleanly on prev + kPeriod */
    uint64_t lateNext = nezha_dd_pll_next_vsync(&pll, prev + 600ull * kTicksPerUs, prev, minLead);
    assert(lateNext == prev + kPeriod);

    /* Verify long-run drift tracking across 500 frames with +0.05% crystal drift (+100 ticks/frame) */
    const uint64_t driftedPer = kPeriod + 100ull;
    for (uint32_t df = 1u; df <= 500u; ++df) {
        const uint32_t f = 11u + df;
        const uint64_t fStart = f2Start + (uint64_t)df * driftedPer;
        const uint32_t sampleLine = 200u + (df % 1200u);
        nezha_dd_pll_observe(&pll, fStart + (uint64_t)sampleLine * kLineTicks, f, sampleLine, kMinPer, kMaxPer);
    }
    assert(pll.period_ticks == driftedPer);

    /* Verify 32-bit frame counter wraparound */
    NezhaDpuPll wrapPll{};
    assert(nezha_dd_pll_init(&wrapPll, NEZHA_DD_PANEL_H, t0, 200u, t1, 700u, 0xffffffffu, t2, 350u, 0u, kMinPer, kMaxPer));
    assert(wrapPll.locked && wrapPll.period_ticks == kPeriod);

    std::puts("PASS: T7-K1 SM8850 DPU INTF1 VSYNC PLL calibration, rejection, monotonicity, drift tracking, and wraparound");
    return 0;
}
