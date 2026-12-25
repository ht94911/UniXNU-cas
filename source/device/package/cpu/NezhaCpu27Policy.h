/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdint.h>
#include <stdbool.h>
/* XNU PROCESSOR_CPU_LOAD_INFO supplies four cumulative 32-bit counters.
 * Differences are modulo32, and the ratio uses their sum, not an assumed
 * tick frequency or a private cpu_data layout. */
static inline bool nz27_cpu_load_delta(const uint32_t now[4],const uint32_t old[4],unsigned idle,uint32_t *busy)
{
    if(!now || !old || !busy || idle>=4)return false;
    uint64_t ticks_total=0;uint32_t delta[4];
    for(unsigned i=0;i<4;++i){delta[i]=now[i]-old[i];ticks_total+=delta[i];}
    if(!ticks_total)return false;
    *busy=(uint32_t)((ticks_total-delta[idle])*1000/ticks_total);return true;
}
static inline uint32_t nz27_cpu_ceiling(const uint32_t *khz,uint32_t count,uint32_t ceiling)
{
    uint32_t n=0;if(!khz || !count)return 0;
    while(n+1<count && khz[n+1]<=ceiling)++n;
    return n;
}
static inline bool nz27_scmi_envelope(uint32_t expected,uint32_t actual,uint32_t bytes)
{
    return (expected&0x0fffffffu)==(actual&0x0fffffffu) && bytes>=4 && bytes<=104 && !(bytes&3);
}

/* T4-K2: Decoupled battery-temperature ceiling (45.0 / 47.5 / 49.0 C with 1.5 C hysteresis)
 * independent of high-Hz SoC stage table, plus ios-hyper silent-sensor hold. */
enum { NZ27_BAT_STAGES = 4 };
static const uint32_t nz27_bat_th_mhz[3][NZ27_BAT_STAGES] = {
    { 0, 2112, 1785, 1555 },   /* domain 0, cpus 0-5 */
    { 0, 2438, 2112, 1747 },   /* domain 1, cpus 6-7 */
    { 0,  646,  578,  500 },   /* GPU */
};
static inline uint32_t nz27_bat_stage_next(uint32_t cur, int32_t bat_cc, bool valid, uint32_t stale_rounds)
{
    if (cur >= NZ27_BAT_STAGES) cur = NZ27_BAT_STAGES - 1;
    if (!valid) return stale_rounds >= 600u ? 0u : cur;
    uint32_t next = cur;
    if (bat_cc >= 4900) next = 3u;
    else if (bat_cc >= 4750) { if (next < 2u) next = 2u; }
    else if (bat_cc >= 4500) { if (next < 1u) next = 1u; }
    if (next >= 3u && bat_cc < 4750) next = 2u;
    if (next >= 2u && bat_cc < 4600) next = 1u;
    if (next >= 1u && bat_cc < 4350) next = 0u;
    return next;
}
static inline uint32_t nz27_thermal_effective_mhz(uint32_t soc_mhz, uint32_t bat_mhz)
{
    if (!soc_mhz) return bat_mhz;
    if (!bat_mhz) return soc_mhz;
    return soc_mhz < bat_mhz ? soc_mhz : bat_mhz;
}
static inline bool nz27_tsens_silent_hold(uint32_t seen_mask, uint32_t now_valid_mask)
{
    return (seen_mask & ~now_valid_mask) != 0u;
}

/* Phase 1+2 Thermal/Idle Opt: Android OEM SM8850 (Canoe 6+2) WALT-adapted CPU DVFS helper.
 * Pure, deterministic, host-testable policy preserving full firmware OPP table access while:
 *  - stepping up to OEM hispeed_freq (1324.8 / 2438.4 MHz) at busy >= 85% instead of blind 2x turbo blast
 *  - ramping 1.45x above hispeed at busy >= 90% (reaches max within 2-3 windows under sustained load)
 *  - dropping idle domains quickly to min OPP (384 / 768 MHz) via quiet >= 3 (busy < 15%) and down_windows >= 2
 *  - gating frame_pct floor on boosting or active domain busy >= 8% so static 10.5fps DPU swaps don't lock Prime at 1.6 GHz.
 */
struct nz27_cpu_gov_cfg {
    uint32_t hispeed_khz;     /* OEM hispeed target (d0: 1324800, d1: 2438400) */
    uint32_t floor_level;     /* active low floor level (d0: 537600 kHz, d1: 768000 kHz) */
    uint32_t boost_level;     /* touch boost floor level */
    uint32_t frame_pct;       /* frame floor % of top when active */
    uint32_t quiet_windows;   /* consecutive busy < 150 windows before dropping to level 0 (default 3) */
    uint32_t down_hyst;       /* consecutive lower-want windows before stepping down (default 2) */
};

struct nz27_cpu_gov_state {
    uint32_t quiet;
    uint32_t down_windows;
    uint32_t want_max_down;
};

static inline uint32_t nz27_cpu_gov_step(
    const uint32_t *khz, uint32_t levels, uint32_t cur, uint32_t top,
    uint32_t busy, bool boosting, bool framing,
    const struct nz27_cpu_gov_cfg *cfg, struct nz27_cpu_gov_state *st)
{
    if (!khz || !levels) return 0u;
    if (top >= levels) top = levels - 1u;
    const uint32_t cur_idx = cur < levels ? cur : levels - 1u;
    const uint32_t cur_khz = khz[cur_idx];

    uint64_t need = (uint64_t)cur_khz * busy * 5ull / 4ull / 1000ull;
    if (busy >= 850u) {
        if (cur_khz < cfg->hispeed_khz && need < (uint64_t)cfg->hispeed_khz) {
            need = (uint64_t)cfg->hispeed_khz;
        } else if (busy >= 900u) {
            const uint64_t ramp = (uint64_t)cur_khz * 145ull / 100ull;
            if (need < ramp) need = ramp;
        }
    }

    st->quiet = busy < 150u ? (st->quiet + 1u) : 0u;
    const uint32_t q_lim = cfg->quiet_windows ? cfg->quiet_windows : 3u;
    const uint32_t floor_lv = st->quiet >= q_lim ? 0u : (cfg->floor_level < top ? cfg->floor_level : top);

    uint32_t want = floor_lv;
    while (want < top && khz[want] < need) {
        want++;
    }
    if (framing && (boosting || busy >= 80u)) {
        while (want < top && (uint64_t)khz[want] * 100ull < (uint64_t)khz[top] * cfg->frame_pct) {
            want++;
        }
    }
    if (boosting && want < cfg->boost_level) {
        want = cfg->boost_level < top ? cfg->boost_level : top;
    }

    const uint32_t down_lim = cfg->down_hyst ? cfg->down_hyst : 2u;
    if (cur > top) {
        st->down_windows = 0u;
        return want;
    }
    if (want > cur) {
        st->down_windows = 0u;
        return want;
    }
    if (want < cur) {
        st->want_max_down = st->down_windows ? (want > st->want_max_down ? want : st->want_max_down) : want;
        if (++st->down_windows < down_lim) {
            return cur;
        }
        want = st->want_max_down < top ? st->want_max_down : top;
        st->down_windows = 0u;
        return want;
    }
    st->down_windows = 0u;
    return cur;
}
