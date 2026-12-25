/* SPDX-License-Identifier: GPL-2.0-only */
/* Nezha (Xiaomi 17 Ultra / SM8850) Peach HW2.0 (WCN7860 17cb:110e) Ath12kWifi board platform.
 * Reuses Nezha's hardware-verified SM8850 WCN power, CESTA v3, PCIe0 PHY/PARF/DBI/iATU,
 * APPS SMMU SID 0x1401 Stage-1 4K DMA, and SHA-256 verified firmware loader,
 * and bridges them to Linux v7.0.14 Ath12kWifi (2.4/5/6 GHz, 802.11n/ac/ax/be, WPA3-SAE, AWDL)
 * + EldenWifi24B156 WifiNet.cpp (iOS 27 CoreWiFi/IO80211) + unixnu-wpa_supplicant 2.12.
 */
#if defined(__arm64__) || defined(__aarch64__)

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

extern "C" {
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <net/if.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>

#include "adreno/ArmSmmu4KStreams.h"
#include "NezhaWifiPlatform.h"
#include "NezhaWifiRegistry.h"
#include "qcom/PeachApple80211.h"
#include "../NezhaJointResources.h"
#include <Sm8850ResourcesNative.h>
#include "../bluetooth27/NezhaWcnPower.h"
#include "qcom/NezhaPcieData.h"

#include "DmaArena.h"
#include "nw_abi.h"
#include "nw_awdl_probe.h"
#include "nw_control_endpoint.h"
#include "PlatformShutdownApi.h"

extern kmod_info_t g_kernel_kmod_info;
extern kern_return_t thread_terminate(thread_t);
extern int net_init_add(void (*func)(void));
extern void _disable_preemption(void);
extern void _enable_preemption(void);

void native_wifi_net_static_init(void) __asm__("__GLOBAL__sub_I_WifiNet.cpp");
void sheng_wifi_net_start(const uint8_t mac[6]);
bool sheng_wifi_net_pull_tx(void);
uint32_t sheng_wifi_net_get_ipv4(void);
void nezha_wifi_register(void);
void nezha_wifi_init(void);
}

namespace {

enum {
    W_GCC, W_PARF, W_PHY, W_SM, W_CRM, W_COMMON, W_CRMC, W_DBI,
    W_ATU, W_CFG, W_BAR, W_SMMU, W_EN, W_SW, W_PERST, W_SOL, W_RSC, W_DB, W_NWIN
};

struct WifiWindow {
    uint64_t pa;
    size_t bytes;
    vm_offset_t va;
};

static WifiWindow wifi_windows[W_NWIN] = {
    {0x00100000, 0xb0000, 0}, {0x01c00000, 0x3000, 0},
    {0x01c06000, 0x2000, 0}, {0x01d07000, 0x7000, 0},
    {0x01d01000, 0x2000, 0}, {NEZHA_PCIE_CRM_COMMON_PA, NEZHA_PCIE_CRM_COMMON_BYTES, 0},
    {0x01d03800, 0x2000, 0}, {0x400000000, 0x10000, 0},
    {0x410000000, 0x1000, 0}, {0x400100000, 0x4000, 0},
    {0x40400000, 0x200000, 0}, {0x15000000, 0x100000, 0},
    {0x0f110000, 0x1000, 0}, {0x0f112000, 0x2000, 0},
    {0x0f166000, 0x3000, 0}, {0x0f1cc000, 0x2000, 0},
    {0x18920000, 0x10000, 0}, {0x81c60000, 0x20000, 0},
};

static constexpr uint64_t WIFI_IOVA = 0x20000000ull;
static constexpr uint32_t WIFI_DMA_TARGET_BYTES = 128u << 20;  /* 128 MiB contiguous Normal-NC (matches Elden) */
static constexpr uint32_t WIFI_DMA_FALLBACK_BYTES = 64u << 20; /* 64 MiB fallback */
static constexpr size_t WIFI_TABLE_BYTES = 128u * 4096u;       /* 512 KiB LPAE tables (66 pages for 128 MiB) */
static constexpr uint32_t WIFI_ARENA_CAPACITY = EldenWifiArenaMaxBlocks; /* 16384 blocks */

static int wifi_fault = 0;
static unsigned wifi_phase = 0, wifi_bank = 0, wifi_slot = 0;
static unsigned wifi_msi_cap = 0, wifi_pm_cap = 0, wifi_pcie_cap = 0;
static const char *wifi_step = "init";
static uint64_t wifi_arena_pa = 0, wifi_tables_pa = 0;
static vm_offset_t wifi_arena = 0, wifi_tables = 0;
static uint32_t wifi_arena_bytes = 0;
static uint64_t wifi_context_offset = 0, wifi_check_at = 0;
static uint32_t wifi_context_control = 0;
static ArmSmmu4KIo wifi_smmu_io = {};
static ArmSmmu4KConfig wifi_table_config = {};
static ArmSmmu4KResult wifi_table_result = {};
static ArmSmmu4KContextConfig wifi_context = {};
static ArmSmmu4KStreamState wifi_stream = {};
static ArmSmmu4KStreamResult wifi_stream_result = {};
static uint64_t wifi_wcn_lease = 0;

static EldenWifiDmaArena gDmaArena = {};
static EldenWifiDmaBlock *gDmaBlocks = nullptr;
static IOLock *gDmaLock = nullptr;
static IOLock *gFwLock = nullptr;
static const uint32_t gArenaOwnerToken = 0x4e5a3738u;
static const uint64_t gArenaEpoch = 1ull;

static volatile uint32_t gWakeToken = 0;
static volatile uint32_t gWaiting = 0;
static volatile uint32_t gScanDoneCount = 0;
static volatile uint32_t gConnectEvents = 0;
static volatile uint32_t gSupplicantClients = 0;
static uint32_t gLogDebug = 0;
static uint32_t gLogLines = 0;

static char gMacText[40] = {};
static size_t gMacTextLen = 0;
static uint8_t gBoardMac[6] = {};

static uint64_t nowNs(void)
{
    uint64_t now = 0, ns = 0;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now, &ns);
    return ns;
}

static uint64_t nowUs(void) { return nowNs() / 1000ull; }
static uint64_t nowMs(void) { return nowNs() / 1000000ull; }

static void sleepUs(unsigned us)
{
    if (us >= 1000u) IOSleep((us + 999u) / 1000u);
    else if (us) IODelay(us);
}

static int wifi_access(unsigned w, size_t off, uint64_t *value, unsigned write, unsigned wide)
{
    size_t width = wide ? 8 : 4;
    if (w >= W_NWIN || !wifi_windows[w].va || off > wifi_windows[w].bytes - width || (off & (width - 1)))
        return EINVAL;
    if (nezha_wifi_mmio_access(wifi_windows[w].va + off, value, write, wide)) {
        wifi_fault = 1;
        return EIO;
    }
    return 0;
}

static int wifi_rd(unsigned w, size_t off, uint32_t *v)
{
    uint64_t t = 0;
    int err = wifi_access(w, off, &t, 0, 0);
    if (!err) *v = (uint32_t)t;
    return err;
}

static int wifi_wr(unsigned w, size_t off, uint32_t v)
{
    uint64_t t = v;
    return wifi_access(w, off, &t, 1, 0);
}

static int wifi_modify_unlocked(unsigned w, size_t off, uint32_t clear, uint32_t set)
{
    uint32_t v = 0;
    int err = wifi_rd(w, off, &v);
    if (err) return err;
    return wifi_wr(w, off, (v & ~clear) | set);
}

static int wifi_modify(unsigned w, size_t off, uint32_t clear, uint32_t set)
{
    int shared = (w == W_GCC || w == W_EN || w == W_SW || w == W_PERST || w == W_SOL);
    if (shared) nezha_wifi_domain_lock();
    int err = wifi_modify_unlocked(w, off, clear, set);
    if (shared) nezha_wifi_domain_unlock();
    return err;
}

static int wifi_poll(unsigned w, size_t off, uint32_t mask, uint32_t want, unsigned ms)
{
    uint64_t end = nowUs() + (uint64_t)ms * 1000ull;
    for (;;) {
        uint32_t v = 0;
        int err = wifi_rd(w, off, &v);
        if (err) return err;
        if ((v & mask) == want) return 0;
        if (nowUs() >= end) return ETIMEDOUT;
        sleepUs(100);
    }
}

#define WIFI_TRY(expr) do { int _e = (expr); if (_e) return _e; } while (0)

static int wifi_rpmh_arc(const char *name, uint32_t level)
{
    uint64_t deadline = nowUs() + 1000000ull;
    int e = 0;
    do {
        e = nezha_wcn_rpmh_arc(name, level);
        if (e != -EBUSY) break;
        sleepUs(1000);
    } while (nowUs() < deadline);
    return e < 0 ? -e : e;
}

static int wifi_pin(unsigned w, size_t off, unsigned mux, unsigned pull, unsigned drive, int out)
{
    uint32_t cfg = (pull & 3u) | ((mux & 15u) << 2) | ((drive & 7u) << 6) | ((out >= 0 ? 1u : 0u) << 9);
    nezha_wifi_domain_lock();
    int err = 0;
    if (out >= 0) err = wifi_wr(w, off + 4, out ? 2u : 0u);
    if (!err) err = wifi_wr(w, off, cfg);
    nezha_wifi_domain_unlock();
    return err;
}

static int wifi_power(void)
{
    wifi_step = "WCN power rails";
    WIFI_TRY(wifi_pin(W_PERST, 0, 0, 1, 0, 0));
    WIFI_TRY(wifi_pin(W_EN, 0, 0, 1, 0, 0));
    sleepUs(5000);
    int power = nezha_wcn_power_get(NEZHA_WCN_WLAN, &wifi_wcn_lease);
    if (power) return power < 0 ? -power : power;
    {
        uint32_t sw18 = 0, sw19 = 0;
        (void)wifi_rd(W_SW, 0, &sw18);
        (void)wifi_rd(W_SW, 0x1000, &sw19);
        int nosw = 0;
        (void)PE_parse_boot_argn("nezha_wifi_nosw", &nosw, sizeof(nosw));
        printf("NEZHA-WIFI7: GPIO18/19 pre=%#x/%#x nosw=%d\n", sw18, sw19, nosw);
        if (nosw != 1) {
            WIFI_TRY(wifi_modify(W_SW, 0, 0x3cu, 1u << 2));
            WIFI_TRY(wifi_modify(W_SW, 0x1000, 0x3cu, 1u << 2));
        }
    }
    WIFI_TRY(wifi_pin(W_SOL, 0, 0, 1, 1, 0));
    WIFI_TRY(wifi_pin(W_SOL, 0x1000, 0, 0, 0, -1));
    WIFI_TRY(wifi_pin(W_PERST, 0x1000, 1, 3, 0, -1));
    WIFI_TRY(wifi_pin(W_PERST, 0x2000, 0, 3, 0, -1));
    WIFI_TRY(wifi_pin(W_EN, 0, 0, 3, 7, 1));
    sleepUs(1000);
    wifi_phase = 1;
    return 0;
}

static int wifi_cesta(unsigned perf)
{
    uint32_t cfg = 0, enabled = 0, update = 0, busy = 0;
    wifi_step = "CESTA v3";
    WIFI_TRY(wifi_rd(W_COMMON, 0x0c, &enabled));
    WIFI_TRY(wifi_rd(W_COMMON, 4, &cfg));
    unsigned resources = (cfg >> 6) & 15u, nodes = (cfg >> 26) & 31u;
    unsigned states = cfg & 15u, channels = (cfg >> 4) & 3u;
    if (!enabled || enabled == 0xffffffffu || channels != 2u || states < 2u || states > 5u ||
        resources < 1u || resources > 2u || nodes > 16u || perf > 5u ||
        (nodes && 0xb0u + (nodes - 1u) * 0x2cu + 0x14u + states * 4u > 0x370u))
        return ENOTSUP;
    WIFI_TRY(wifi_rd(W_CRM, 0x374, &update));
    WIFI_TRY(wifi_rd(W_CRM, 0x370, &busy));
    if ((update & ~3u) || update == 3u || (busy & ~3u)) return EBUSY;
    unsigned old = update == 2u ? 1u : 0u, target = update ? old ^ 1u : 0u;
    for (unsigned type = 0; type < 2u; type++) {
        unsigned n = type ? nodes : resources, base = type ? 0xb0u : 0u;
        for (unsigned r = 0; r < n; r++) {
            for (unsigned s = 0; s < states; s++) {
                uint32_t value = 0;
                size_t off = base + r * 0x2cu + s * 4u;
                WIFI_TRY(wifi_rd(W_CRM, off + old * 0x14u, &value));
                if (!type && !r && s < 2u) value = perf;
                WIFI_TRY(wifi_wr(W_CRM, off + target * 0x14u, value));
            }
        }
    }
    WIFI_TRY(wifi_wr(W_CRM, 0x374, 1u << target));
    WIFI_TRY(wifi_poll(W_CRM, 0x370, 1u << target, 1u << target, 10));
    return 0;
}

static int wifi_pcie_resources(void)
{
    wifi_step = "PCIe state manager";
    WIFI_TRY(wifi_wr(W_SM, 0x1040, 0));
    WIFI_TRY(wifi_wr(W_SM, 0x1048, 0));
    for (unsigned i = 0; i < sizeof(wifi_sm_seq) / 4u; i++)
        WIFI_TRY(wifi_wr(W_SM, 4u * i, wifi_sm_seq[i]));
    for (unsigned i = 0; i < sizeof(wifi_sm_branch) / 4u; i++)
        WIFI_TRY(wifi_wr(W_SM, 0x1000u + 4u * i, wifi_sm_branch[i]));
    WIFI_TRY(wifi_modify(W_SM, 0x1090, 0, 1));
    wifi_step = "PCIe MX ARC vote";
    int arc_error = wifi_rpmh_arc("lmx.lvl", 384);
    printf("NEZHA-WIFI7: PCIe lmx.lvl=384 rc=%d\n", arc_error);
    if (arc_error) return arc_error;
    wifi_step = "PCIe PHY GDSC";
    WIFI_TRY(wifi_modify(W_GCC, 0x6c000, 0xfff002u, 0x222000u));
    WIFI_TRY(wifi_modify(W_GCC, 0x5214c, 4u, 0));
    WIFI_TRY(wifi_poll(W_GCC, 0x6c004, 1u << 16, 1u << 16, 10));
    WIFI_TRY(wifi_modify(W_GCC, 0x6c000, 0, 1u << 11));
    WIFI_TRY(wifi_cesta(4));
    wifi_phase = 2;
    return 0;
}

static int wifi_atu(unsigned region, uint32_t type, uint64_t base, uint64_t end, uint64_t target)
{
    unsigned off = region * 0x200u;
    WIFI_TRY(wifi_wr(W_ATU, off, type));
    WIFI_TRY(wifi_wr(W_ATU, off + 8, (uint32_t)base));
    WIFI_TRY(wifi_wr(W_ATU, off + 12, (uint32_t)(base >> 32)));
    WIFI_TRY(wifi_wr(W_ATU, off + 16, (uint32_t)end));
    WIFI_TRY(wifi_wr(W_ATU, off + 20, (uint32_t)target));
    WIFI_TRY(wifi_wr(W_ATU, off + 24, (uint32_t)(target >> 32)));
    WIFI_TRY(wifi_wr(W_ATU, off + 4, 1u << 31));
    return wifi_poll(W_ATU, off + 4, 1u << 31, 1u << 31, 10);
}

static unsigned wifi_sid_hash(unsigned bdf)
{
    unsigned crc = 0;
    for (int shift = 8; shift >= 0; shift -= 8) {
        crc ^= (bdf >> shift) & 255u;
        for (unsigned i = 0; i < 8u; i++) crc = (crc << 1) ^ ((crc & 128u) ? 7u : 0u);
        crc &= 255u;
    }
    return crc;
}

static int wifi_core_preset(uint32_t capability)
{
    unsigned offset = 0x100u, gen = capability & 15u, lanes = (capability >> 4) & 63u;
    WIFI_TRY(wifi_modify(W_DBI, 0x8bc, 0, 1));
    for (unsigned visited = 0; offset && visited < 64u; visited++) {
        uint32_t header = 0;
        if ((offset & 3u) || offset < 0x100u || offset > 0xfc0u) return EINVAL;
        WIFI_TRY(wifi_rd(W_DBI, offset, &header));
        if (!header || header == 0xffffffffu) break;
        unsigned id = header & 65535u;
        if ((id == 0x19u && gen >= 3u) || (id == 0x26u && gen >= 4u)) {
            unsigned first = (id == 0x19u) ? 12u : 32u, step = (id == 0x19u) ? 2u : 4u;
            for (unsigned i = 0; i < lanes; i += step)
                WIFI_TRY(wifi_wr(W_DBI, offset + first + (i / step) * 4u, 0x55555555u));
        }
        unsigned next = header >> 20;
        if (next && next <= offset) return EINVAL;
        offset = next;
    }
    return wifi_modify(W_DBI, 0x8bc, 1, 0);
}

static int wifi_mask_interrupts(void)
{
    uint32_t value = 0, next = 0;
    WIFI_TRY(wifi_rd(W_CFG, 4, &value));
    WIFI_TRY(wifi_wr(W_CFG, 4, (value & 0xfffbu) | 0x400u));
    wifi_msi_cap = 0;
    wifi_pm_cap = 0;
    wifi_pcie_cap = 0;
    if (value & 0x100000u) {
        WIFI_TRY(wifi_rd(W_CFG, 0x34, &next));
        next &= 255u;
        uint64_t visited = 0;
        for (unsigned n = 0; next && n < 48u; n++) {
            if ((next & 3u) || next < 0x40u || next > 0xfcu || (visited & (1ull << (next / 4u))))
                return EINVAL;
            visited |= 1ull << (next / 4u);
            WIFI_TRY(wifi_rd(W_CFG, next, &value));
            uint32_t masked = value;
            uint32_t cap_id = value & 255u;
            if (cap_id == 1u) {
                if (wifi_pm_cap || next > 0xf8u || ((value >> 16) & 7u) < 1u || ((value >> 16) & 7u) > 3u)
                    return EINVAL;
                wifi_pm_cap = next;
            } else if (cap_id == 5u) {
                if (wifi_msi_cap) return EINVAL;
                wifi_msi_cap = next;
                masked &= ~(1u << 16);
            } else if (cap_id == 0x10u) {
                if (!wifi_pcie_cap) wifi_pcie_cap = next;
            } else if (cap_id == 0x11u) {
                masked = (masked & ~(1u << 31)) | (1u << 30);
            }
            if (masked != value) {
                WIFI_TRY(wifi_wr(W_CFG, next, masked));
                uint32_t check = 0;
                WIFI_TRY(wifi_rd(W_CFG, next, &check));
                if (check != masked) return EIO;
            }
            next = (value >> 8) & 255u;
        }
        if (next) return EINVAL;
    }
    WIFI_TRY(wifi_rd(W_CFG, 4, &value));
    printf("NEZHA-WIFI7: PCI caps pm=%#x msi=%#x pcie=%#x cmd=%#x\n",
           wifi_pm_cap, wifi_msi_cap, wifi_pcie_cap, value);
    return (value & 0x404u) == 0x400u ? 0 : EIO;
}

static int wifi_pci_pm_restore(void)
{
    if (!wifi_pm_cap) return 0;
    uint32_t header = 0, power = 0;
    WIFI_TRY(wifi_rd(W_CFG, 0x0c, &header));
    if ((header >> 16) & 0x7fu) return EINVAL;
    WIFI_TRY(wifi_rd(W_CFG, wifi_pm_cap + 4u, &power));
    if (power == UINT32_MAX) return EIO;
    uint32_t before = power;
    if (power & 3u) {
        WIFI_TRY(wifi_wr(W_CFG, wifi_pm_cap + 4u, power & ~(3u | (1u << 15))));
        sleepUs(10000);
        WIFI_TRY(wifi_poll(W_CFG, wifi_pm_cap + 4u, 3u, 0, 100));
        WIFI_TRY(wifi_rd(W_CFG, wifi_pm_cap + 4u, &power));
    }
    printf("NEZHA-WIFI7: PCI PM %#x D0 %#x -> %#x\n", wifi_pm_cap, before, power);
    return 0;
}

static int wifi_pcie_link(void)
{
    uint32_t value = 0;
    wifi_step = "PCIe core reset";
    WIFI_TRY(wifi_modify(W_GCC, 0x6b000, 0, 1));
    WIFI_TRY(wifi_modify(W_GCC, 0x6c01c, 0, 1));
    sleepUs(1000);
    WIFI_TRY(wifi_modify(W_GCC, 0x6c01c, 1, 0));
    WIFI_TRY(wifi_modify(W_GCC, 0x6b000, 1, 0));
    sleepUs(1000);
    wifi_step = "PCIe PARF";
    WIFI_TRY(wifi_wr(W_PARF, 0x1000, 4));
    WIFI_TRY(wifi_modify(W_PARF, 0x40, 1, 0));
    WIFI_TRY(wifi_wr(W_PARF, 0, 0x365e));
    WIFI_TRY(wifi_modify(W_PARF, 0x174, 0, 1u << 4));
    WIFI_TRY(wifi_wr(W_PARF, 0x22c, 0));
    WIFI_TRY(wifi_wr(W_PARF, 0x508, 0));
    WIFI_TRY(wifi_wr(W_PARF, 0x350, 0));
    WIFI_TRY(wifi_wr(W_PARF, 0x354, 4));
    WIFI_TRY(wifi_wr(W_PARF, 0x634, 0x10000000));
    WIFI_TRY(wifi_wr(W_PARF, 0x638, 4));
    WIFI_TRY(wifi_wr(W_PARF, 0x358, 0));
    WIFI_TRY(wifi_wr(W_PARF, 0x35c, 0x80000000));
    WIFI_TRY(wifi_modify(W_PARF, 0x1a8, 1u << 31, 0));
    WIFI_TRY(wifi_modify(W_PARF, 0x1a4, 1, 0));
    WIFI_TRY(wifi_modify(W_PARF, 0x4a0, 1, 0));
    wifi_step = "PCIe PHY sequence";
    WIFI_TRY(wifi_wr(W_PHY, 0x440, 3));
    for (unsigned i = 0; i < sizeof(wifi_phy_seq) / sizeof(wifi_phy_seq[0]); i++) {
        WIFI_TRY(wifi_wr(W_PHY, wifi_phy_seq[i][0], wifi_phy_seq[i][1]));
        if (wifi_phy_seq[i][2]) sleepUs(wifi_phy_seq[i][2]);
    }
    sleepUs(1000);
    WIFI_TRY(wifi_poll(W_PHY, 0x414, 1u << 7, 0, 100));
    sleepUs(10000);
    WIFI_TRY(wifi_modify(W_DBI, 0x714, 0, 1u << 5));
    WIFI_TRY(wifi_modify(W_DBI, 0x80c, 0x1f00u, 1u << 8));
    WIFI_TRY(wifi_rd(W_DBI, 0x7c, &value));
    for (unsigned gen = 3u; gen <= (value & 15u) && gen <= 4u; gen++) {
        WIFI_TRY(wifi_modify(W_DBI, 0x890, 3u << 24, (gen - 3u) << 24));
        WIFI_TRY(wifi_modify(W_DBI, 0x8a8, 0xffff00u, 0));
        WIFI_TRY(wifi_modify(W_DBI, 0x890, 1u, 0));
        WIFI_TRY(wifi_modify(W_DBI, 0x8ac, 31u, 0));
    }
    WIFI_TRY(wifi_core_preset(value));
    WIFI_TRY(wifi_modify(W_DBI, 0x9c, 15u, 3u));
    WIFI_TRY(wifi_rd(W_DBI, 0x78, &value));
    WIFI_TRY(wifi_wr(W_DBI, 0x78, (value & 0x8fffu) | 0x5000u));
    WIFI_TRY(wifi_modify(W_PARF, 0x2c4, 1u, 0));
    WIFI_TRY(wifi_pin(W_PERST, 0, 0, 1, 0, 1));
    sleepUs(1000);
    wifi_step = "PCIe link training";
    WIFI_TRY(wifi_modify(W_PARF, 0x1b0, 0, 1u << 8));
    WIFI_TRY(wifi_poll(W_DBI, 0xf28, 0x400u, 0x400u, 100));
    WIFI_TRY(wifi_poll(W_DBI, 0x80, 1u << 29, 1u << 29, 100));
    WIFI_TRY(wifi_rd(W_DBI, 0x80, &value));
    printf("NEZHA-WIFI7: PCIe Gen%u x%u\n", (value >> 16) & 15u, (value >> 20) & 63u);
    WIFI_TRY(wifi_modify(W_DBI, 0x80, 0xffff0003u, 0));
    WIFI_TRY(wifi_wr(W_DBI, 0xb40, 20));
    WIFI_TRY(wifi_modify(W_PARF, 0x2c48, 0, 9));
    for (unsigned i = 0; i < 256u; i++) WIFI_TRY(wifi_wr(W_PARF, 0x2000u + 4u * i, 0));
    WIFI_TRY(wifi_wr(W_PARF, 0x2000u + 4u * wifi_sid_hash(0x100u), 0x01000100u));
    WIFI_TRY(wifi_modify(W_PARF, 0x2c00, 1u, 0));
    WIFI_TRY(wifi_atu(0, 4, 0x400100000ull, 0x40010ffffull, 0x01000000ull));
    WIFI_TRY(wifi_atu(2, 0, 0x40300000ull, 0x43ffffffull, 0x40300000ull));
    wifi_step = "Peach endpoint";
    WIFI_TRY(wifi_rd(W_CFG, 0, &value));
    printf("NEZHA-WIFI7: PCIe endpoint ID %#x\n", value);
    if (value != 0x110e17cbu) return ENODEV;
    WIFI_TRY(wifi_mask_interrupts());
    WIFI_TRY(wifi_pci_pm_restore());
    WIFI_TRY(wifi_rd(W_CFG, 4, &value));
    WIFI_TRY(wifi_wr(W_CFG, 4, value & 0xfff8u));
    uint32_t bar = 0, size = 0;
    WIFI_TRY(wifi_rd(W_CFG, 0x10, &bar));
    if ((bar & 7u) != 4u) return ENOTSUP;
    WIFI_TRY(wifi_wr(W_CFG, 0x10, 0xffffffffu));
    WIFI_TRY(wifi_rd(W_CFG, 0x10, &size));
    WIFI_TRY(wifi_wr(W_CFG, 0x10, bar));
    if ((size & ~15u) != 0xffe00000u) return ENOTSUP;
    WIFI_TRY(wifi_wr(W_CFG, 0x10, 0x40400000u | (bar & 15u)));
    WIFI_TRY(wifi_wr(W_CFG, 0x14, 0));
    WIFI_TRY(wifi_rd(W_CFG, 0x18, &bar));
    if (bar & 1u) return ENOTSUP;
    WIFI_TRY(wifi_wr(W_CFG, 0x18, 0x40300000u | (bar & 15u)));
    if ((bar & 6u) == 4u) WIFI_TRY(wifi_wr(W_CFG, 0x1c, 0));
    WIFI_TRY(wifi_wr(W_DBI, 0x18, 0x00010100u));
    WIFI_TRY(wifi_wr(W_DBI, 0x20, 0x43f04030u));
    WIFI_TRY(wifi_wr(W_DBI, 0x24, 0x0000fff0u));
    WIFI_TRY(wifi_rd(W_DBI, 4, &value));
    WIFI_TRY(wifi_wr(W_DBI, 4, (value & 0xffffu) | 6u));
    WIFI_TRY(wifi_rd(W_CFG, 4, &value));
    WIFI_TRY(wifi_wr(W_CFG, 4, (value & 0xfffbu) | 2u));
    wifi_phase = 3;
    return 0;
}

static int wifi_smmu_read32(void *, size_t o, uint32_t *v) { return wifi_rd(W_SMMU, o, v); }
static int wifi_smmu_write32(void *, size_t o, uint32_t v) { return wifi_wr(W_SMMU, o, v); }
static int wifi_smmu_read64(void *, size_t o, uint64_t *v) { return wifi_access(W_SMMU, o, v, 0, 1); }
static int wifi_smmu_write64(void *, size_t o, uint64_t v) { return wifi_access(W_SMMU, o, &v, 1, 1); }
static int wifi_smmu_barrier(void *)
{
    __asm__ volatile("dsb sy" ::: "memory");
    return wifi_fault ? EIO : 0;
}

static vm_offset_t wifi_contig(size_t bytes, uint64_t *pa)
{
    vm_offset_t va = nezha_wifi_allocate_pages(bytes, 1);
    if (!va) return 0;
    uint64_t base = nezha_wifi_physical(va);
    if (!base) return 0;
    for (size_t off = 4096u; off < bytes; off += 4096u) {
        if (nezha_wifi_physical(va + off) != base + off) return 0;
    }
    *pa = base;
    return va;
}

static int wifi_dma_locked(void)
{
    uint32_t id0 = 0, id1 = 0, id2 = 0;
    WIFI_TRY(wifi_rd(W_SMMU, 0x20, &id0));
    WIFI_TRY(wifi_rd(W_SMMU, 0x24, &id1));
    WIFI_TRY(wifi_rd(W_SMMU, 0x28, &id2));
    unsigned slots = id0 & 255u;
    unsigned banks = id1 & 255u;
    unsigned page = (id1 & (1u << 31)) ? 0x10000u : 0x1000u;
    unsigned cbbase = (1u << (((id1 >> 28) & 7u) + 1u)) * page;
    if (!slots || slots > 128u || !banks || banks > 128u) return ENOTSUP;
    wifi_smmu_io = ArmSmmu4KIo{nullptr, wifi_windows[W_SMMU].bytes, wifi_smmu_read32, wifi_smmu_read64, wifi_smmu_write32, wifi_smmu_write64, wifi_smmu_barrier};

    wifi_slot = slots;
    for (unsigned i = 0; i < slots; i++) {
        uint32_t smr = 0;
        WIFI_TRY(wifi_rd(W_SMMU, 0x800u + i * 4u, &smr));
        if (!(smr & (1u << 31)) && wifi_slot == slots) wifi_slot = i;
        else if ((smr & (1u << 31)) && (smr & 0x7fffu) == 0x1401u) return EBUSY;
    }
    if (wifi_slot == slots) return ENOSPC;

    uint32_t used_asid[8] = {};
    wifi_bank = banks;
    for (unsigned b = 0; b < banks; b++) {
        uint32_t cbar = 0, sctlr = 0;
        WIFI_TRY(wifi_rd(W_SMMU, page + b * 4u, &cbar));
        WIFI_TRY(wifi_rd(W_SMMU, cbbase + b * page, &sctlr));
        if (sctlr & 1u) {
            unsigned a = cbar & 255u;
            used_asid[a >> 5] |= 1u << (a & 31u);
            continue;
        }
        bool referenced = false;
        for (unsigned i = 0; i < slots; i++) {
            uint32_t smr = 0, s2cr = 0;
            WIFI_TRY(wifi_rd(W_SMMU, 0x800u + i * 4u, &smr));
            WIFI_TRY(wifi_rd(W_SMMU, 0xc00u + i * 4u, &s2cr));
            if ((smr & (1u << 31)) && ((s2cr >> 16) & 3u) == 0u && (s2cr & 255u) == b) referenced = true;
        }
        if (!referenced && wifi_bank == banks && b >= 2u) wifi_bank = b;
    }
    if (wifi_bank == banks) return ENOSPC;

    unsigned asid = 1;
    while (asid < 256u && (used_asid[asid >> 5] & (1u << (asid & 31u)))) asid++;
    if (asid >= 256u) return ENOSPC;

    WIFI_TRY(wifi_wr(W_SMMU, 0xc00u + wifi_slot * 4u, 2u << 16));
    ArmSmmu4KStream route = {wifi_slot, 0x1401u};
    if (ArmSmmu4KCheckFaultedStreams(&wifi_smmu_io, &route, 1, wifi_bank, &wifi_stream_result) != ArmSmmu4KSuccess)
        return EBUSY;

    static const uint8_t widths[] = {32, 36, 40, 42, 44, 48};
    unsigned encoding = (id2 >> 4) & 15u;
    if (encoding >= sizeof(widths) || ((wifi_arena_pa + wifi_arena_bytes) >> widths[encoding]) ||
        ((wifi_tables_pa + WIFI_TABLE_BYTES) >> widths[encoding]))
        return ENOTSUP;

    wifi_table_config = {32, widths[encoding], wifi_tables_pa, (uint64_t)(wifi_arena_bytes / 4096u)};
    ArmSmmu4KRange range = {WIFI_IOVA, wifi_arena_pa, wifi_arena_bytes, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    if (ArmSmmu4KBuild(&wifi_table_config, &range, 1, reinterpret_cast<uint64_t *>(wifi_tables),
                       WIFI_TABLE_BYTES / 4096u, &wifi_table_result) != ArmSmmu4KSuccess)
        return ENOTSUP;
    nezha_wifi_clean_tables(wifi_tables_pa, WIFI_TABLE_BYTES);
    wifi_context = {&wifi_table_config, nullptr, &wifi_table_result, nullptr, id0, id2, asid, 0, 0, 0, 0};
    WIFI_TRY(wifi_wr(W_SMMU, cbbase + wifi_bank * page + 4u, 0));
    uint32_t actlr = 0;
    WIFI_TRY(wifi_rd(W_SMMU, cbbase + wifi_bank * page + 4u, &actlr));
    if (actlr) return EIO;
    ArmSmmu4KProgramResult result = {};
    if (ArmSmmu4KProgramDisabledContext(&wifi_smmu_io, wifi_bank, &wifi_context, 1000, &result) != ArmSmmu4KSuccess)
        return EIO;
    if (ArmSmmu4KAttachStreams(&wifi_smmu_io, &wifi_stream, &route, 1, wifi_bank, &wifi_context, &wifi_stream_result) != ArmSmmu4KSuccess)
        return EIO;
    wifi_context_offset = cbbase + wifi_bank * page;
    WIFI_TRY(wifi_rd(W_SMMU, wifi_context_offset, &wifi_context_control));
    wifi_context_control &= ~(1u << 6);
    WIFI_TRY(wifi_wr(W_SMMU, wifi_context_offset, wifi_context_control));
    uint32_t control = 0;
    WIFI_TRY(wifi_rd(W_SMMU, wifi_context_offset, &control));
    if (control != wifi_context_control) return EIO;

    printf("NEZHA-WIFI7: SMMU SID 0x1401 -> bank=%u slot=%u ASID=%u IOVA=%#llx/%uMiB tables=%u pages\n",
           wifi_bank, wifi_slot, asid, (unsigned long long)WIFI_IOVA, wifi_arena_bytes >> 20,
           (unsigned)wifi_table_result.table_pages);
    wifi_phase = 4;
    return 0;
}

static int wifi_dma(void)
{
    wifi_step = "isolated WLAN DMA";
    nezha_wifi_domain_lock();
    wifi_arena_bytes = WIFI_DMA_TARGET_BYTES;
    wifi_arena = wifi_contig(wifi_arena_bytes, &wifi_arena_pa);
    if (!wifi_arena) {
        wifi_arena_bytes = WIFI_DMA_FALLBACK_BYTES;
        wifi_arena = wifi_contig(wifi_arena_bytes, &wifi_arena_pa);
    }
    wifi_tables = wifi_contig(WIFI_TABLE_BYTES, &wifi_tables_pa);
    int err = (!wifi_arena || !wifi_tables) ? ENOMEM : 0;
    if (!err) err = nezha_wifi_make_uncached(wifi_arena, wifi_arena_bytes);
    if (!err) {
        if (sm8850_apps_config_lock()) err = EBUSY;
        else {
            err = wifi_dma_locked();
            sm8850_apps_config_unlock();
        }
    }
    nezha_wifi_domain_unlock();
    if (!err) {
        /* DmaArena.c requires power-of-two bytes & IOVA alignment and itself reserves
         * the first 4 KiB at WIFI_IOVA exclusively as the MSI write sink. */
        gDmaBlocks = static_cast<EldenWifiDmaBlock *>(IOMallocData(WIFI_ARENA_CAPACITY * sizeof(EldenWifiDmaBlock)));
        if (!gDmaBlocks) {
            printf("NEZHA-WIFI7: DmaArena blocks alloc failed\n");
            err = ENOMEM;
        } else {
            memset(gDmaBlocks, 0, WIFI_ARENA_CAPACITY * sizeof(EldenWifiDmaBlock));
            int rc = elden_wifi_dma_arena_init(&gDmaArena, &gArenaOwnerToken, gArenaEpoch,
                                               reinterpret_cast<void *>(wifi_arena), WIFI_IOVA,
                                               wifi_arena_bytes, gDmaBlocks, WIFI_ARENA_CAPACITY);
            if (rc) {
                printf("NEZHA-WIFI7: DmaArena init failed rc=%d iova=%#llx bytes=%u\n",
                       rc, (unsigned long long)WIFI_IOVA, wifi_arena_bytes);
                err = EIO;
            } else {
                printf("NEZHA-WIFI7: DmaArena ready iova=%#llx size=%uMiB cap=%u\n",
                       (unsigned long long)WIFI_IOVA, wifi_arena_bytes >> 20, WIFI_ARENA_CAPACITY);
            }
        }
    }
    return err;
}

static int wifi_dma_health(void)
{
    if (!wifi_context_offset) return 0;
    uint64_t now = nowUs();
    if (now < wifi_check_at) return wifi_fault ? EIO : 0;
    wifi_check_at = now + 500000ull;
    uint32_t fsr = 0, control = 0, smr = 0, s2cr = 0;
    WIFI_TRY(wifi_rd(W_SMMU, wifi_context_offset + 0x58u, &fsr));
    WIFI_TRY(wifi_rd(W_SMMU, wifi_context_offset, &control));
    WIFI_TRY(wifi_rd(W_SMMU, 0x800u + wifi_slot * 4u, &smr));
    WIFI_TRY(wifi_rd(W_SMMU, 0xc00u + wifi_slot * 4u, &s2cr));
    if ((fsr & 0xc00001feu) || control != wifi_context_control ||
        smr != 0x80001401u || s2cr != wifi_bank) {
        uint64_t far = 0;
        if (fsr & 0xc00001feu) (void)wifi_access(W_SMMU, wifi_context_offset + 0x60u, &far, 0, 1);
        printf("NEZHA-WIFI7: SMMU FAULT FSR=%#x FAR=%#llx SCTLR=%#x SMR=%#x S2CR=%#x\n",
               fsr, (unsigned long long)far, control, smr, s2cr);
        wifi_fault = 1;
        return EIO;
    }
    return 0;
}

/* ---------------- Ath12kWifi lx_platform & nw_board callbacks ---------------- */

static void rtWakeWorker(void)
{
    __atomic_store_n(&gWakeToken, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gWaiting, __ATOMIC_SEQ_CST))
        thread_wakeup_one(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gWakeToken)));
}

static bool rtWaitMs(unsigned ms)
{
    if (!ms) return false;
    if (__atomic_exchange_n(&gWakeToken, 0u, __ATOMIC_SEQ_CST)) return true;
    __atomic_store_n(&gWaiting, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_exchange_n(&gWakeToken, 0u, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&gWaiting, 0u, __ATOMIC_RELEASE);
        return true;
    }
    assert_wait_timeout(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gWakeToken)), THREAD_UNINT, ms, NSEC_PER_MSEC);
    if (__atomic_exchange_n(&gWakeToken, 0u, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&gWaiting, 0u, __ATOMIC_RELEASE);
        clear_wait(current_thread(), THREAD_AWAKENED);
        return true;
    }
    thread_block(THREAD_CONTINUE_NULL);
    __atomic_store_n(&gWaiting, 0u, __ATOMIC_RELEASE);
    return __atomic_exchange_n(&gWakeToken, 0u, __ATOMIC_SEQ_CST) != 0u;
}

static uint64_t rtNowMs(void) { return nowMs(); }
static uint64_t rtNowNs(void) { return nowNs(); }
static uint64_t rtBoottimeNs(void) { return nowNs(); }
static void rtSleepMs(unsigned int ms) { if (ms) IOSleep(ms); }
static void rtBusyDelayUs(unsigned int us) { if (us) IODelay(us); }
static void rtPoll(void) { nw_wifi_poll(); }
static void rtHalt(void) { printf("NEZHA-WIFI7: rtHalt called\n"); }

static void rtLog(int level, const char *line)
{
    if (!line) return;
    if (level > 6 && !gLogDebug) return;
    if (gLogLines < 4000u || level <= 4) {
        gLogLines++;
        printf("NEZHA-WIFI7[%d]: %s\n", level, line);
    }
}

static void *rtAlloc(size_t n)
{
    if (!n) n = 1;
    uint8_t *raw = static_cast<uint8_t *>(IOMallocData(n + 16u));
    if (!raw) return nullptr;
    memset(raw, 0, n + 16u);
    *reinterpret_cast<size_t *>(raw) = n + 16u;
    return raw + 16u;
}

static void rtFree(void *ptr)
{
    if (!ptr) return;
    uint8_t *raw = static_cast<uint8_t *>(ptr) - 16u;
    IOFreeData(raw, *reinterpret_cast<size_t *>(raw));
}

static void *rtDmaAlloc(size_t n, uint64_t *bus)
{
    if (bus) *bus = 0;
    if (!gDmaLock || !bus) return nullptr;
    void *cpu = nullptr;
    IOLockLock(gDmaLock);
    int rc = elden_wifi_dma_arena_alloc(&gDmaArena, &gArenaOwnerToken, gArenaEpoch, n, &cpu, bus);
    IOLockUnlock(gDmaLock);
    if (rc != 0) printf("NEZHA-WIFI7: dma_alloc(%zu) failed rc=%d used=%u/%u\n", n, rc, gDmaArena.used, gDmaArena.bytes);
    return rc == 0 ? cpu : nullptr;
}

static void rtDmaFree(size_t n, void *cpu, uint64_t bus)
{
    if (!gDmaLock || !cpu) return;
    IOLockLock(gDmaLock);
    (void)elden_wifi_dma_arena_free(&gDmaArena, &gArenaOwnerToken, gArenaEpoch, n, cpu, bus);
    IOLockUnlock(gDmaLock);
}

static uint64_t rtDmaMap(void *cpu, size_t n, int dir)
{
    if (!gDmaLock || !cpu) return 0;
    uint64_t bus = 0;
    IOLockLock(gDmaLock);
    int rc = elden_wifi_dma_arena_map(&gDmaArena, &gArenaOwnerToken, gArenaEpoch, cpu, n, dir, &bus);
    IOLockUnlock(gDmaLock);
    return rc == 0 ? bus : 0;
}

static void rtDmaSync(uint64_t, size_t, int)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

static void rtBoardMac(uint8_t mac[6])
{
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    uint64_t seed = 0;
    if (id && id->getLength() >= sizeof(seed)) memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
    if (!seed) seed = 0x4e455a4841313701ull;
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < 8u; ++i) h = (h ^ ((seed >> (8u * i)) & 0xffu)) * 0x100000001b3ull;
    for (unsigned i = 0; i < 6u; ++i) mac[i] = (uint8_t)(h >> (8u * i));
    mac[0] = (uint8_t)((mac[0] & 0xfeu) | 0x02u);
    if (chosen) {
        if (!chosen->getProperty("mac-address-wifi0")) chosen->setProperty("mac-address-wifi0", mac, 6);
        chosen->release();
    }
    if (IORegistryEntry *wlan = IORegistryEntry::fromPath("/arm-io/wlan", gIODTPlane)) {
        if (!wlan->getProperty("local-mac-address")) wlan->setProperty("local-mac-address", mac, 6);
        wlan->release();
    }
}

static int rtFwGet(const char *path, const uint8_t **data, size_t *size)
{
    if (data) *data = nullptr;
    if (size) *size = 0;
    if (!path || !data || !size || !gFwLock) return -EINVAL;
    const char *base = path;
    for (const char *c = path; *c; ++c) if (*c == '/') base = c + 1;

    IOLockLock(gFwLock);
    if (!strcmp(base, "wlan_mac.bin")) {
        if (!gMacTextLen) {
            rtBoardMac(gBoardMac);
            gMacTextLen = (size_t)snprintf(gMacText, sizeof(gMacText), "address=%02x%02x%02x%02x%02x%02x\n",
                                           gBoardMac[0], gBoardMac[1], gBoardMac[2], gBoardMac[3], gBoardMac[4], gBoardMac[5]);
        }
        *data = reinterpret_cast<const uint8_t *>(gMacText);
        *size = gMacTextLen;
        IOLockUnlock(gFwLock);
        printf("NEZHA-WIFI7: fw %s -> synthetic MAC (%zuB)\n", base, gMacTextLen);
        return 0;
    }

    const char *mapped = nullptr;
    if (!strcmp(base, "amss.bin") || !strcmp(base, "amss20.bin")) mapped = "peach/amss20.bin";
    else if (!strcmp(base, "m3.bin") || !strcmp(base, "phy_ucode20.elf")) mapped = "peach/phy_ucode20.elf";
    else if (!strcmp(base, "aux_ucode.bin") || !strcmp(base, "aux_ucode20.elf")) mapped = "peach/aux_ucode20.elf";
    else if (!strcmp(base, "board.bin") || !strcmp(base, "board-2.bin") || !strcmp(base, "bdwlan.elf") || !strcmp(base, "bd_p1.elf")) mapped = "peach/bd_p1.elf";
    else if (!strcmp(base, "regdb.bin") || !strcmp(base, "regdb_xiaomi.bin")) mapped = "peach/regdb_xiaomi.bin";
    else if (!strcmp(base, "tmel.bin") || !strcmp(base, "tmel_peach_20.elf")) mapped = "tmel_peach_20.elf";
    else if (!strcmp(base, "qdss_trace_config.bin") || !strcmp(base, "qdss_trace_config_v2.cfg")) mapped = "peach/qdss_trace_config_v2.cfg";

    int rc = -ENOENT;
    if (mapped) {
        int err = nezha_wifi_firmware_view(mapped, data, size);
        if (err == 0 && *data && *size) {
            printf("NEZHA-WIFI7: fw %s -> %s (%zuB)\n", base, mapped, *size);
            rc = 0;
        } else {
            printf("NEZHA-WIFI7: fw %s -> %s FAILED err=%d\n", base, mapped, err);
            rc = err > 0 ? -err : -ENOENT;
        }
    } else {
        printf("NEZHA-WIFI7: fw miss %s\n", path);
    }
    IOLockUnlock(gFwLock);
    return rc;
}

static int rtCfgResolve(int off, int size, size_t *out_reg)
{
    if (size != 1 && size != 2 && size != 4) return -EINVAL;
    unsigned reg = 0;
    if ((uint32_t)off & 0x80000000u) {
        if (!wifi_pcie_cap) return -ENODEV;
        reg = wifi_pcie_cap + ((uint32_t)off & 0x7fffffffu);
    } else {
        reg = (unsigned)off;
    }
    if ((reg & (unsigned)(size - 1)) || reg + (unsigned)size > wifi_windows[W_CFG].bytes) return -EINVAL;
    *out_reg = reg;
    return 0;
}

static int rtCfgRead(int off, int size, uint32_t *v)
{
    if (!v) return -EINVAL;
    size_t reg = 0;
    int rc = rtCfgResolve(off, size, &reg);
    if (rc) return rc;
    uint32_t dw = 0;
    int err = wifi_rd(W_CFG, reg & ~3u, &dw);
    if (err) return -EIO;
    unsigned shift = (unsigned)(reg & 3u) * 8u;
    uint32_t mask = (size == 4) ? 0xffffffffu : ((1u << (size * 8)) - 1u);
    *v = (dw >> shift) & mask;
    return 0;
}

static int rtCfgWrite(int off, int size, uint32_t v)
{
    size_t reg = 0;
    int rc = rtCfgResolve(off, size, &reg);
    if (rc) return rc;
    if (size == 4) return wifi_wr(W_CFG, reg, v) ? -EIO : 0;
    uint32_t dw = 0;
    if (wifi_rd(W_CFG, reg & ~3u, &dw)) return -EIO;
    unsigned shift = (unsigned)(reg & 3u) * 8u;
    uint32_t mask = ((1u << (size * 8)) - 1u) << shift;
    dw = (dw & ~mask) | ((v << shift) & mask);
    return wifi_wr(W_CFG, reg & ~3u, dw) ? -EIO : 0;
}

static int rtMsiTarget(uint32_t *lo, uint32_t *hi, uint32_t *data)
{
    if (!lo || !hi || !data) return -EINVAL;
    *lo = (uint32_t)(WIFI_IOVA & 0xffffffffu);
    *hi = (uint32_t)(WIFI_IOVA >> 32);
    *data = 0u;
    return 0;
}

/* ---------------- BSD kern_ctl socket for unixnu-wpa_supplicant 2.12 ---------------- */

struct ControlClient {
    uint64_t session;
    uint32_t unit;
};

static kern_ctl_ref gControlRef = nullptr;
static IOLock *gControlLock = nullptr;
static ControlClient *gControlClient = nullptr;

static errno_t controlError(int status)
{
    switch (status) {
    case NW_CONTROL_OK: return 0;
    case NW_CONTROL_INVALID: return EINVAL;
    case NW_CONTROL_BUSY: return EWOULDBLOCK;
    case NW_CONTROL_NOT_READY: return ENXIO;
    case NW_CONTROL_AUTH_FAILED: return EACCES;
    case NW_CONTROL_TIMED_OUT: return ETIMEDOUT;
    case NW_CONTROL_UNSUPPORTED: return EOPNOTSUPP;
    case NW_CONTROL_NO_MEMORY: return ENOBUFS;
    case NW_CONTROL_NOT_FOUND: return ENOENT;
    case NW_CONTROL_STALE: return ESTALE;
    default: return EIO;
    }
}

static errno_t controlConnect(kern_ctl_ref, struct sockaddr_ctl *addr, void **unitinfo)
{
    if (!addr || !unitinfo || !gControlLock) return EINVAL;
    auto *client = static_cast<ControlClient *>(IOMallocData(sizeof(ControlClient)));
    if (!client) return ENOMEM;
    memset(client, 0, sizeof(*client));
    client->unit = addr->sc_unit;
    uint64_t session = 0;
    const int status = nw_wifi_control_attach(&session);
    if (status != NW_CONTROL_OK) {
        IOFreeData(client, sizeof(*client));
        return controlError(status);
    }
    client->session = session;
    IOLockLock(gControlLock);
    gControlClient = client;
    IOLockUnlock(gControlLock);
    *unitinfo = client;
    __atomic_fetch_add(&gSupplicantClients, 1u, __ATOMIC_RELEASE);
    printf("NEZHA-WIFI7: supplicant connected unit=%u session=%llu\n",
           client->unit, (unsigned long long)client->session);
    rtWakeWorker();
    return 0;
}

static errno_t controlDisconnect(kern_ctl_ref, uint32_t, void *unitinfo)
{
    auto *client = static_cast<ControlClient *>(unitinfo);
    if (!client) return 0;
    IOLockLock(gControlLock);
    if (gControlClient == client) gControlClient = nullptr;
    IOLockUnlock(gControlLock);
    nw_wifi_control_detach(client->session);
    printf("NEZHA-WIFI7: supplicant disconnected unit=%u\n", client->unit);
    IOFreeData(client, sizeof(*client));
    return 0;
}

static int controlReadMbuf(void *source, void *destination, size_t length)
{
    return mbuf_copydata(static_cast<mbuf_t>(source), 0, length, destination);
}

static errno_t controlReceive(kern_ctl_ref, uint32_t, void *unitinfo, mbuf_t packet, int)
{
    auto *client = static_cast<ControlClient *>(unitinfo);
    const int status = nw_wifi_control_receive(client->session, mbuf_pkthdr_len(packet), controlReadMbuf, packet);
    mbuf_freem(packet);
    rtWakeWorker();
    return controlError(status);
}

static void controlReceived(kern_ctl_ref, uint32_t, void *unitinfo, int)
{
    auto *client = static_cast<ControlClient *>(unitinfo);
    if (client) nw_wifi_control_writable(client->session);
    rtWakeWorker();
}

static errno_t controlGetOption(kern_ctl_ref, uint32_t, void *unitinfo, int option, void *bytes, size_t *length)
{
    if (option != NW_CONTROL_GET_SESSION) return ENOPROTOOPT;
    if (!length) return EINVAL;
    if (!bytes || *length < sizeof(uint64_t)) {
        *length = sizeof(uint64_t);
        return EMSGSIZE;
    }
    const uint64_t session = static_cast<ControlClient *>(unitinfo)->session;
    memcpy(bytes, &session, sizeof(session));
    *length = sizeof(session);
    return 0;
}

static int controlSend(void *, uint64_t session, const void *bytes, size_t length)
{
    IOLockLock(gControlLock);
    const bool active = gControlClient && gControlClient->session == session;
    const uint32_t unit = active ? gControlClient->unit : 0;
    IOLockUnlock(gControlLock);
    if (!active) return NW_CONTROL_SEND_CLOSED;
    const errno_t result = ctl_enqueuedata(gControlRef, unit, const_cast<void *>(bytes), length, CTL_DATA_EOR);
    if (!result) return NW_CONTROL_SEND_OK;
    if (result == ENOBUFS || result == EWOULDBLOCK) return NW_CONTROL_SEND_AGAIN;
    return NW_CONTROL_SEND_CLOSED;
}

static void rtCtrlWake(void *) { rtWakeWorker(); }

static int controlStart(void)
{
    if (gControlRef) return 0;
    if (!gControlLock) gControlLock = IOLockAlloc();
    if (!gControlLock) return ENOMEM;
    kern_ctl_reg reg = {};
    snprintf(reg.ctl_name, sizeof(reg.ctl_name), "%s", NW_CONTROL_NAME);
    reg.ctl_flags = CTL_FLAG_PRIVILEGED | CTL_FLAG_REG_EXTENDED;
    reg.ctl_sendsize = 256 * 1024;
    reg.ctl_recvsize = 512 * 1024;
    reg.ctl_connect = controlConnect;
    reg.ctl_disconnect = controlDisconnect;
    reg.ctl_send = controlReceive;
    reg.ctl_getopt = controlGetOption;
    reg.ctl_rcvd = controlReceived;
    const errno_t rc = ctl_register(&reg, &gControlRef);
    if (rc) return rc;
    const nw_control_transport transport = {nullptr, controlSend, rtCtrlWake};
    const int status = nw_wifi_control_transport_set(&transport);
    if (status) {
        ctl_deregister(gControlRef);
        gControlRef = nullptr;
        return controlError(status);
    }
    return 0;
}

static void rtOnScanDone(void)
{
    __atomic_fetch_add(&gScanDoneCount, 1u, __ATOMIC_RELEASE);
}

static void rtOnConnectDone(int res)
{
    __atomic_fetch_add(&gConnectEvents, 1u, __ATOMIC_RELEASE);
    printf("NEZHA-WIFI7: connect_done result=%d\n", res);
}

static void netStart(void)
{
    struct nw_wifi_status st = {};
    nw_wifi_status_get(&st);
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        printf("NEZHA-WIFI7: OSMetaClass::preModLoad failed\n");
        return;
    }
    native_wifi_net_static_init();
    const OSReturn r = OSMetaClass::postModLoad(handle);
    if (r) {
        printf("NEZHA-WIFI7: OSMetaClass::postModLoad failed rc=%d\n", (int)r);
        return;
    }
    printf("NEZHA-WIFI7: starting WifiNet en0 mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
           st.mac[0], st.mac[1], st.mac[2], st.mac[3], st.mac[4], st.mac[5]);
    sheng_wifi_net_start(st.mac);
}

static const char *phyName(uint32_t phy)
{
    switch (phy) {
    case NW_PHY_11A: return "11a";
    case NW_PHY_11B: return "11b";
    case NW_PHY_11G: return "11g";
    case NW_PHY_11N: return "11n(WiFi4)";
    case NW_PHY_11AC: return "11ac(WiFi5)";
    case NW_PHY_11AX: return "11ax(WiFi6)";
    case NW_PHY_11BE: return "11be(WiFi7)";
    default: return "unknown";
    }
}

static void logChannelsSummary(void)
{
    static struct nw_channel_info chans[128];
    int n = nw_wifi_supported_channels(chans, 128);
    if (n < 0) n = 0;
    unsigned c2 = 0, c5 = 0, c5dfs = 0, c6 = 0, c6psc = 0;
    for (int i = 0; i < n; ++i) {
        if (chans[i].flags & NW_CHAN_FLAG_DISABLED) continue;
        if (chans[i].freq_mhz < 3000u) c2++;
        else if (chans[i].freq_mhz < 5925u) {
            c5++;
            if (chans[i].flags & NW_CHAN_FLAG_RADAR) c5dfs++;
        } else {
            c6++;
            if (chans[i].flags & NW_CHAN_FLAG_PSC) c6psc++;
        }
    }
    printf("NEZHA-WIFI7: channels total=%d (2.4G=%u, 5G=%u [DFS=%u], 6G=%u [PSC=%u])\n",
           n, c2, c5, c5dfs, c6, c6psc);
}

static void parseBssGen(const uint8_t *ie, size_t len, bool *ht, bool *vht, bool *he, bool *eht)
{
    *ht = *vht = *he = *eht = false;
    for (size_t off = 0; off + 2 <= len; ) {
        uint8_t id = ie[off], elen = ie[off + 1];
        if (off + 2 + elen > len) break;
        if (id == 45u) *ht = true;
        else if (id == 191u) *vht = true;
        else if (id == 255u && elen >= 1u) {
            uint8_t ext = ie[off + 2];
            if (ext == 35u) *he = true;
            else if (ext == 108u) *eht = true;
        }
        off += 2u + elen;
    }
}

static void logScanSummary(void)
{
    int count = nw_wifi_bss_count();
    unsigned n2 = 0, n5 = 0, n6 = 0, shown5 = 0;
    for (int i = 0; i < count; ++i) {
        struct nw_bss_info bss = {};
        if (nw_wifi_bss_get(i, &bss) != 0) continue;
        if (bss.freq_mhz < 3000u) n2++;
        else if (bss.freq_mhz < 5925u) n5++;
        else n6++;
        if (bss.freq_mhz >= 4900u && shown5 < 12u) {
            bool ht, vht, he, eht;
            parseBssGen(bss.ie, bss.ie_len, &ht, &vht, &he, &eht);
            char ssid[33] = {};
            size_t sl = bss.ssid_len < 32u ? bss.ssid_len : 32u;
            memcpy(ssid, bss.ssid, sl);
            printf("NEZHA-WIFI7: BSS[%d] freq=%u rssi=%d gen=%s%s%s%s ssid='%s' bssid=%02x:%02x:%02x:%02x:%02x:%02x\n",
                   i, bss.freq_mhz, (int)bss.signal_dbm,
                   eht ? "BE/" : "", he ? "AX/" : "", vht ? "AC/" : "", ht ? "N" : "L",
                   ssid, bss.bssid[0], bss.bssid[1], bss.bssid[2], bss.bssid[3], bss.bssid[4], bss.bssid[5]);
            shown5++;
        }
    }
    printf("NEZHA-WIFI7: scan summary total=%d (2.4G=%u, 5G=%u, 6G=%u) scans=%u beacons=%u\n",
           count, n2, n5, n6, nw_wifi_stats.scans, nw_wifi_stats.beacons);
}

static int wifi_hw_bringup(void)
{
    wifi_step = "map MMIO windows";
    for (unsigned i = 0; i < W_NWIN; i++) {
        wifi_windows[i].va = nezha_wifi_map_device(wifi_windows[i].pa, wifi_windows[i].bytes);
        if (!wifi_windows[i].va) return ENOMEM;
    }
    WIFI_TRY(wifi_power());
    WIFI_TRY(wifi_pcie_resources());
    WIFI_TRY(wifi_pcie_link());
    WIFI_TRY(wifi_dma());
    return 0;
}

static void wifi_thread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "nezha-wifi7");
    (void)PE_parse_boot_argn("nezha_wifi_dbg", &gLogDebug, sizeof(gLogDebug));
    int err = nezha_wifi_diagnostic_init();
    gDmaLock = IOLockAlloc();
    gFwLock = IOLockAlloc();
    if (!gDmaLock || !gFwLock) err = ENOMEM;

    uint64_t deadline = nowUs() + 300000000ull;
    while (!err && !nezha_wifi_platform_ready() && nowUs() < deadline) sleepUs(100000);
    if (!err && !nezha_wifi_platform_ready()) err = ETIMEDOUT;

    /* Wait until /private/var/ngpu/firmware/wcn7860 is mounted and all 6 ADT-verified files load. */
    while (!err) {
        int ready = nezha_wifi_firmware_prepare();
        if (!ready) break;
        if ((ready != ENOENT && ready != EAGAIN) || nowUs() >= deadline) {
            err = ready;
            break;
        }
        sleepUs(100000);
    }
    if (err) {
        printf("NEZHA-WIFI7: firmware prepare failed err=%d\n", err);
        nezha_wifi_diagnostic_publish(wifi_phase, 0, err, 0, 0, 0, 0, wifi_bank, wifi_slot, "firmware");
        thread_terminate(current_thread());
        return;
    }

    if (!err) {
        const uint8_t *tmelData = nullptr;
        size_t tmelSize = 0;
        int tmelErr = nezha_wifi_firmware_view("tmel_peach_20.elf", &tmelData, &tmelSize);
        printf("NEZHA-WIFI7: precheck tmel_peach_20.elf rc=%d size=%zu\n", tmelErr, tmelSize);
    }

    err = wifi_hw_bringup();
    if (err) {
        printf("NEZHA-WIFI7: hw bringup failed err=%d at step=%s phase=%u\n", err, wifi_step, wifi_phase);
        nezha_wifi_diagnostic_publish(wifi_phase, 0, err, 0, 0, 0, 0, wifi_bank, wifi_slot, wifi_step);
        thread_terminate(current_thread());
        return;
    }

    static const struct lx_platform plat = {
        rtNowMs, rtSleepMs, rtPoll, rtLog, rtHalt,
        rtAlloc, rtFree, rtDmaAlloc, rtDmaFree, rtDmaMap, rtDmaSync,
        rtFwGet, rtNowNs, rtBoottimeNs, rtBusyDelayUs, _disable_preemption, _enable_preemption,
    };
    static struct nw_board board = {};
    board.bar = reinterpret_cast<void *>(wifi_windows[W_BAR].va);
    board.bar_len = wifi_windows[W_BAR].bytes;
    board.device_id = 0x110eu;
    board.msi_cap = (uint16_t)wifi_msi_cap;
    board.irq_base = 1000;
    board.cfg_read = rtCfgRead;
    board.cfg_write = rtCfgWrite;
    board.msi_target = rtMsiTarget;
    board.map_phys = nullptr;
    board.diagnostics = 0;

    static const struct nw_wifi_events initEvents = {
        rtOnScanDone, rtOnConnectDone, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    };

    nw_wifi_set_platform(&plat);
    nw_wifi_set_events(&initEvents);
    nw_wifi_irq_mode(0); /* Polled MSI mode: deterministic, zero GIC IRQ conflict */

    int ctrlRc = controlStart();
    printf("NEZHA-WIFI7: control socket (%s) rc=%d\n", NW_CONTROL_NAME, ctrlRc);

    const uint64_t tStart = nowMs();
    printf("NEZHA-WIFI7: starting Ath12kWifi Peach HW2.0 bar=%p/%zu msi_cap=%#x pcie_cap=%#x arena=%uMiB\n",
           board.bar, board.bar_len, board.msi_cap, wifi_pcie_cap, wifi_arena_bytes >> 20);

    const int startRc = nw_wifi_start(&plat, &board);
    printf("NEZHA-WIFI7: nw_wifi_start rc=%d elapsed=%llums stage=%u last_err=%d arena=(used=%u,peak=%u,live=%u,fail=%llu)\n",
           startRc, (unsigned long long)(nowMs() - tStart),
           nw_wifi_stats.stage, nw_wifi_stats.last_err,
           gDmaArena.used, gDmaArena.peak, gDmaArena.live,
           (unsigned long long)gDmaArena.allocation_failures);
    if (startRc != 0) {
        (void)wifi_dma_health();
        nezha_wifi_diagnostic_publish(wifi_phase, 0, startRc, 0, 0, 0, 0, wifi_bank, wifi_slot, "ath12k_start");
        thread_terminate(current_thread());
        return;
    }

    uint32_t awdlProbe = 0u;
    (void)PE_parse_boot_argn("awdl-probe", &awdlProbe, sizeof(awdlProbe));
    if (awdlProbe) nw_wifi_awdl_probe_set(awdlProbe >= 2u ? NW_AWDL_CMD_ALWAYS_ON : 1);

    uint32_t wifiIdleMs = 8u;
    (void)PE_parse_boot_argn("nezha-wifi-idle-ms", &wifiIdleMs, sizeof(wifiIdleMs));
    if (wifiIdleMs < 1u) wifiIdleMs = 1u;
    if (wifiIdleMs > 16u) wifiIdleMs = 16u;
    uint32_t wifiPs = 1u, wifiPsMs = 100u;
    (void)PE_parse_boot_argn("nezha-wifi-ps", &wifiPs, sizeof(wifiPs));
    (void)PE_parse_boot_argn("nezha-wifi-ps-ms", &wifiPsMs, sizeof(wifiPsMs));
    if (wifiPsMs < 20u) wifiPsMs = 20u;
    if (wifiPsMs > 500u) wifiPsMs = 500u;
    printf("NEZHA-WIFI7: thermal-opt idle_poll=%ums sta_ps=%u/%ums\n", wifiIdleMs, wifiPs ? 1u : 0u, wifiPsMs);

    bool netStarted = false, scanTriggered = false;
    bool idlePollActive = false, staPsApplied = false;
    uint32_t lastScanLogged = 0, lastFramesSeen = 0, pmLogTick = 0;
    uint32_t lastState = 0xffffffffu, lastIp4 = 0, lastPhy = 0xffffffffu, lastBw = 0;
    uint64_t nextDiagAt = nowMs() + 5000ull, lastActiveMs = nowMs(), ipUpSinceMs = 0;

    for (;;) {
        const int busy = nw_wifi_step();
        if (!netStarted && nw_wifi_stats.stage >= 4u) {
            netStarted = true;
            logChannelsSummary();
            netStart();
            nw_wifi_set_power_save(0, 100);
            int scRc = nw_wifi_scan(nullptr, 0);
            scanTriggered = true;
            printf("NEZHA-WIFI7: ready stage=%u initial scan rc=%d\n", nw_wifi_stats.stage, scRc);
        }
        const uint32_t scansNow = __atomic_load_n(&gScanDoneCount, __ATOMIC_ACQUIRE);
        if (scanTriggered && scansNow > lastScanLogged && lastScanLogged < 5u) {
            lastScanLogged = scansNow;
            logScanSummary();
        }

        bool pulled = false;
        if (netStarted) {
            pulled = sheng_wifi_net_pull_tx();
            if (!busy && !pulled) pulled = sheng_wifi_net_pull_tx();
        }

        const uint64_t tNow = nowMs();
        if (!netStarted && tNow >= nextDiagAt) {
            nextDiagAt = tNow + 5000ull;
            uint32_t mhistat = 0, mhictrl = 0;
            (void)wifi_rd(W_BAR, 0x48u, &mhistat);
            (void)wifi_rd(W_BAR, 0x38u, &mhictrl);
            printf("NEZHA-WIFI7: bringup tick t=%llums stage=%u last_err=%d mhi=%#x/%#x arena=(used=%u,peak=%u,live=%u,fail=%llu)\n",
                   (unsigned long long)(tNow - tStart), nw_wifi_stats.stage, nw_wifi_stats.last_err,
                   mhictrl, mhistat, gDmaArena.used, gDmaArena.peak, gDmaArena.live,
                   (unsigned long long)gDmaArena.allocation_failures);
            (void)wifi_dma_health();
        } else if (netStarted && tNow >= nextDiagAt) {
            nextDiagAt = tNow + 10000ull;
            struct nw_wifi_status st = {};
            nw_wifi_status_get(&st);
            const uint32_t ip4 = sheng_wifi_net_get_ipv4();
            if (ip4 != lastIp4) {
                nw_wifi_set_ipv4(ip4);
                lastIp4 = ip4;
            }
            if (st.state != lastState || st.phy_mode != lastPhy || st.bw_mhz != lastBw || ip4 != 0) {
                lastState = st.state;
                lastPhy = st.phy_mode;
                lastBw = st.bw_mhz;
                char linkText[128] = {};
                nw_wifi_link_state(linkText, (int)sizeof(linkText));
                char pmText[96] = {};
                if ((pmLogTick++ % 6u) == 0u) nw_wifi_pm_stats(pmText, (int)sizeof(pmText));
                if (pmText[0]) {
                    printf("NEZHA-WIFI7: state=%u freq=%uMHz phy=%s bw=%uMHz txrate=%u00kbps rssi=%d bss=%d ip=%u.%u.%u.%u sup=%u link=[%s] pm=[%s]\n",
                           st.state, st.freq_mhz, phyName(st.phy_mode), st.bw_mhz, st.tx_rate_100kbps,
                           (int)st.signal_dbm, nw_wifi_bss_count(),
                           ip4 & 0xffu, (ip4 >> 8) & 0xffu, (ip4 >> 16) & 0xffu, (ip4 >> 24) & 0xffu,
                           __atomic_load_n(&gSupplicantClients, __ATOMIC_ACQUIRE), linkText, pmText);
                } else {
                    printf("NEZHA-WIFI7: state=%u freq=%uMHz phy=%s bw=%uMHz txrate=%u00kbps rssi=%d bss=%d ip=%u.%u.%u.%u sup=%u link=[%s]\n",
                           st.state, st.freq_mhz, phyName(st.phy_mode), st.bw_mhz, st.tx_rate_100kbps,
                           (int)st.signal_dbm, nw_wifi_bss_count(),
                           ip4 & 0xffu, (ip4 >> 8) & 0xffu, (ip4 >> 16) & 0xffu, (ip4 >> 24) & 0xffu,
                           __atomic_load_n(&gSupplicantClients, __ATOMIC_ACQUIRE), linkText);
                }
                if (st.state == NW_STA_UP) {
                    logScanSummary();
                }
            }
            /* Enable 802.11 dynamic STA Power Save after link + DHCP settle; reset on drop. */
            if (st.state == NW_STA_UP && ip4 != 0u) {
                if (!ipUpSinceMs) ipUpSinceMs = tNow;
                if (wifiPs && !staPsApplied && (tNow - ipUpSinceMs) >= 2000ull) {
                    staPsApplied = true;
                    nw_wifi_set_power_save(1, (int)wifiPsMs);
                    printf("NEZHA-WIFI7: enabling dynamic STA PS timeout=%ums\n", wifiPsMs);
                }
            } else {
                ipUpSinceMs = 0;
                staPsApplied = false;
            }
            nezha_wifi_diagnostic_publish(wifi_phase, st.state, nw_wifi_stats.last_err,
                                          nw_wifi_stats.frames, 0, 0, 0, wifi_bank, wifi_slot, "ath12k_running");
            (void)wifi_dma_health();
        }

        const uint32_t framesNow = nw_wifi_stats.frames;
        if (busy || pulled || framesNow != lastFramesSeen || !netStarted || lastState != NW_STA_UP || lastIp4 == 0u) {
            lastFramesSeen = framesNow;
            lastActiveMs = tNow;
            if (idlePollActive) {
                idlePollActive = false;
                nw_wifi_irq_mode(0);
            }
        } else if (wifiIdleMs > 1u && !idlePollActive && (tNow - lastActiveMs) >= 120ull) {
            idlePollActive = true;
            nw_wifi_irq_mode(-(int)wifiIdleMs);
        }

        if (!busy && !pulled) {
            const unsigned maxCap = idlePollActive ? wifiIdleMs : 5u;
            unsigned waitMs = nw_wifi_wait_ms(maxCap > 10u ? maxCap : 10u);
            if (waitMs > maxCap) waitMs = maxCap;
            if (waitMs && rtWaitMs(waitMs)) {
                /* Woken by TX/control: snap immediately back to 1 ms polling. */
                lastActiveMs = nowMs();
                if (idlePollActive) {
                    idlePollActive = false;
                    nw_wifi_irq_mode(0);
                }
            }
        }
    }
}

} /* namespace */

/* ---------------- Board hooks exported to Ath12kWifi & WifiNet.cpp ---------------- */

extern "C" void peach_wlan_registry_state(NezhaWifiRegistryState *s)
{
    if (s) memset(s, 0, sizeof(*s));
}
extern "C" void peach_apple80211_observation(PeachAppleObservation *o)
{
    if (o) memset(o, 0, sizeof(*o));
}
extern "C" int elden_wifi_runtime_bind(void *) { return 0; }
extern "C" int elden_wifi_runtime_unbind(void *) { return 0; }

extern "C" int elden_wifi_runtime_enable_master(void)
{
    uint32_t cmd = 0, check = 0;
    if (wifi_rd(W_CFG, 4, &cmd)) return -EIO;
    uint32_t want = (cmd & 0xffffu) | 0x06u;
    if (wifi_wr(W_CFG, 4, want)) return -EIO;
    if (wifi_rd(W_CFG, 4, &check)) return -EIO;
    if ((check & 0x06u) != 0x06u) return -EIO;
    printf("NEZHA-WIFI7: PCIe BusMaster enabled cmd=%#x -> %#x\n", cmd, check);
    return 0;
}

struct nezha_ol_cpr_param {
    uint8_t pin_name[32];
    uint32_t wake_volt_valid;
    uint32_t wake_volt;
    uint32_t sleep_volt_valid;
    uint32_t sleep_volt;
};

extern "C" int pwrseq_qcom_wcn_set_ol_cpr(void *, const void *raw_params, size_t count)
{
    const auto *params = static_cast<const nezha_ol_cpr_param *>(raw_params);
    printf("NEZHA-WIFI7: ol_cpr received count=%zu\n", count);
    if (params) {
        for (size_t i = 0; i < count && i < 16u; ++i) {
            char name[33] = {};
            memcpy(name, params[i].pin_name, 32u);
            printf("NEZHA-WIFI7: ol_cpr[%zu] pin='%s' wake=%u(%u) sleep=%u(%u)\n",
                   i, name, params[i].wake_volt, params[i].wake_volt_valid,
                   params[i].sleep_volt, params[i].sleep_volt_valid);
        }
    }
    return 0;
}

extern "C" void native_wifi_logf(int level, const char *fmt, ...)
{
    if (!fmt) return;
    if (level > 6 && !gLogDebug) return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("NEZHA-WIFI7-NET[%d]: %s\n", level, buf);
}

extern "C" int sheng_wifi_file(const char *name, const uint8_t **data, size_t *size)
{
    return rtFwGet(name, data, size);
}

extern "C" void sheng_wifi_wake(void)
{
    rtWakeWorker();
}

extern "C" void nezha_wifi_init(void)
{
    int on = 0;
    thread_t thread = nullptr;
    (void)PE_parse_boot_argn("nezha_wifi", &on, sizeof(on));
    if (on != 1) return;
    DTEntry root = nullptr;
    const void *data = nullptr;
    unsigned size = 0;
    if (SecureDTLookupEntry(NULL, "/", &root) != kSuccess ||
        SecureDTGetProperty(root, "compatible", &data, &size) != kSuccess) return;
    bool nezha = false;
    for (unsigned off = 0; off < size;) {
        size_t n = strnlen(static_cast<const char *>(data) + off, size - off);
        if (n == size - off) return;
        if (n == 12 && !memcmp(static_cast<const char *>(data) + off, "xiaomi,nezha", 12)) nezha = true;
        off += (unsigned)n + 1u;
    }
    if (!nezha) return;
    static unsigned started = 0;
    if (__atomic_exchange_n(&started, 1u, __ATOMIC_ACQ_REL)) return;
    /* Publish /chosen/mac-address-wifi0 and /arm-io/wlan/local-mac-address early
     * before launchd/MobileGestalt starts (matches EldenWifi24B156). */
    rtBoardMac(gBoardMac);
    if (kernel_thread_start(wifi_thread, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}

extern "C" void nezha_wifi_register(void)
{
    unsigned mode = 0;
    if (!PE_parse_boot_argn("nezha_wifi", &mode, sizeof(mode)) || mode != 1u) return;
    static unsigned queued = 0;
    if (__atomic_exchange_n(&queued, 1u, __ATOMIC_ACQ_REL)) return;
    int error = net_init_add(nezha_wifi_init);
    if (error == EALREADY) nezha_wifi_init();
    else if (error) printf("NEZHA-WIFI7: net_init_add failed %d\n", error);
}

#endif
