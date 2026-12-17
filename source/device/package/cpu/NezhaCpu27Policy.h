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
