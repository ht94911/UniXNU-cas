/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaTorchCore.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Simulated SM8850 SPMI v8 arbiter + PMH0101 flash (0x1ee) + temp alarm (0x10a). */
#define CORE_BASE     0x0c400000ull
#define MAP_BASE      0x0c403000ull
#define OWNER_BASE    0x0c42a000ull
#define OBSERVER_BASE 0x0c4c0000ull
#define WRITER_BASE   0x0c900000ull

typedef struct {
    uint32_t map[16];
    uint32_t owner[16];
    uint8_t flash_regs[256];
    uint8_t alarm_regs[256];
    uint32_t last_cmd_data;
    uint32_t last_status;
    bool inject_readback_mismatch;
    uint64_t now_ms;
    bool battery_valid;
    int battery_c10;
    unsigned acquire_depth;
} Sim;

static uint8_t *reg_bank(Sim *s, unsigned apid)
{
    if (apid == 2u) return s->flash_regs;
    if (apid == 3u) return s->alarm_regs;
    return NULL;
}

static int sim_read32(void *ctx, uint64_t pa, uint32_t *out)
{
    Sim *s = ctx;
    if (pa == CORE_BASE) { *out = 0x80000001u; return 0; }
    if (pa == CORE_BASE + 4u) { *out = 16u; return 0; }
    if (pa == CORE_BASE + 8u) { *out = 16u; return 0; }
    if (pa >= MAP_BASE && pa < MAP_BASE + 128u) {
        uint32_t idx = (uint32_t)((pa - MAP_BASE) / 4u);
        *out = idx < 16u ? s->map[idx] : 0u;
        return 0;
    }
    if (pa >= OWNER_BASE && pa < OWNER_BASE + 64u) {
        *out = s->owner[(pa - OWNER_BASE) / 4u];
        return 0;
    }
    if (pa >= OBSERVER_BASE && pa < OBSERVER_BASE + 32u * 0x20u) {
        uint64_t off = (pa - OBSERVER_BASE) & 0x1fu;
        if (off == 0x08u) { *out = s->last_status; return 0; }
        if (off == 0x18u) { *out = s->last_cmd_data; return 0; }
        *out = 0; return 0;
    }
    if (pa >= WRITER_BASE && pa < WRITER_BASE + 32u * 0x200u) {
        uint64_t off = (pa - WRITER_BASE) & 0x1ffu;
        if (off == 0x08u) { *out = s->last_status; return 0; }
        *out = 0; return 0;
    }
    *out = 0;
    return 0;
}

static int sim_write32(void *ctx, uint64_t pa, uint32_t val)
{
    Sim *s = ctx;
    if (pa >= OBSERVER_BASE && pa < OBSERVER_BASE + 32u * 0x20u) {
        unsigned apid = (unsigned)((pa - OBSERVER_BASE) / 0x20u);
        uint64_t off = (pa - OBSERVER_BASE) & 0x1fu;
        if (off == 0x00u) {
            uint8_t reg = (uint8_t)((val >> 4) & 0xffu);
            uint8_t *bank = reg_bank(s, apid);
            s->last_cmd_data = bank ? bank[reg] : 0u;
            s->last_status = 1u; /* DONE */
        }
        return 0;
    }
    if (pa >= WRITER_BASE && pa < WRITER_BASE + 32u * 0x200u) {
        unsigned apid = (unsigned)((pa - WRITER_BASE) / 0x200u);
        uint64_t off = (pa - WRITER_BASE) & 0x1ffu;
        if (off == 0x10u) {
            s->last_cmd_data = val;
        } else if (off == 0x00u) {
            uint8_t reg = (uint8_t)((val >> 4) & 0xffu);
            uint8_t *bank = reg_bank(s, apid);
            if (bank) {
                uint8_t byte = (uint8_t)(s->last_cmd_data & 0xffu);
                if (s->inject_readback_mismatch && reg == NEZHA_TORCH_REG_ITARGET0) {
                    byte ^= 0x01u;
                }
                bank[reg] = byte;
            }
            s->last_status = 1u;
        }
        return 0;
    }
    return 0;
}

static void sim_pause(void *ctx, unsigned us) { (void)ctx; (void)us; }
static int sim_acquire(void *ctx) { Sim *s = ctx; s->acquire_depth++; return 0; }
static void sim_release(void *ctx) { Sim *s = ctx; assert(s->acquire_depth > 0); s->acquire_depth--; }
static uint64_t sim_now_ms(void *ctx) { return ((Sim *)ctx)->now_ms; }
static void sim_sleep_ms(void *ctx, unsigned ms) { ((Sim *)ctx)->now_ms += ms; }
static bool sim_bat(void *ctx, int *c10)
{
    Sim *s = ctx;
    if (!s->battery_valid) return false;
    *c10 = s->battery_c10;
    return true;
}

static void init_sim(Sim *s, Sm8850SpmiV8 *spmi, NezhaTorchCore *core, uint8_t mask)
{
    memset(s, 0, sizeof(*s));
    s->map[2] = NEZHA_TORCH_FLASH_PPID;
    s->owner[2] = 0u; /* EE0 */
    s->map[3] = NEZHA_TORCH_ALARM_PPID;
    s->owner[3] = 0u;
    s->flash_regs[NEZHA_TORCH_REG_TYPE] = NEZHA_TORCH_EXPECTED_TYPE;
    s->flash_regs[NEZHA_TORCH_REG_SUBTYPE] = NEZHA_TORCH_EXPECTED_SUBTYPE;
    s->alarm_regs[NEZHA_TORCH_ALARM_REG_SUBTYPE] = 0x09u;
    s->battery_valid = true;
    s->battery_c10 = 320; /* 32.0 C */

    Sm8850SpmiOps ops = { s, sim_read32, sim_write32, sim_pause, sim_acquire, sim_release };
    assert(sm8850_spmi_v8_init(spmi, &ops, 0u) == 0);
    NezhaTorchHostOps hops = { s, sim_bat, sim_now_ms, sim_sleep_ms };
    assert(nezha_torch_core_init(core, spmi, &hops, mask, 30u) == NEZHA_TORCH_OK);
}

int main(void)
{
    Sim s; Sm8850SpmiV8 spmi; NezhaTorchCore core;

    /* 1. Dual-channel led-0 (0x09) full brightness + dimming + off */
    init_sim(&s, &spmi, &core, 0x09u);
    assert(nezha_torch_core_set_level(&core, 1000u) == NEZHA_TORCH_OK);
    assert(core.lit && core.active_permille == 1000u);
    assert(s.flash_regs[NEZHA_TORCH_REG_MODULE_EN] == 0x80u);
    assert(s.flash_regs[NEZHA_TORCH_REG_EN_LED_CTRL] == 0x09u);
    /* 125 mA split across 2 channels = 62.5 mA/ch -> code 4 */
    assert(s.flash_regs[NEZHA_TORCH_REG_ITARGET0] == 4u);
    assert(s.flash_regs[NEZHA_TORCH_REG_ITARGET0 + 3] == 4u);
    assert(nezha_torch_core_watchdog(&core) == NEZHA_TORCH_OK);

    /* 2. Battery >= 45.0 C thermal cutoff */
    s.battery_c10 = 455;
    assert(nezha_torch_core_watchdog(&core) == NEZHA_TORCH_ERR_THERMAL);
    assert(!core.lit && s.flash_regs[NEZHA_TORCH_REG_MODULE_EN] == 0u);
    assert(s.flash_regs[NEZHA_TORCH_REG_EN_LED_CTRL] == 0u);

    /* 3. Cooled down, re-light, test 30s timeout latch + reset on 0 */
    s.battery_c10 = 330;
    assert(nezha_torch_core_set_level(&core, 500u) == NEZHA_TORCH_OK);
    s.now_ms += 30000u;
    assert(nezha_torch_core_watchdog(&core) == NEZHA_TORCH_ERR_TIMEOUT);
    assert(!core.lit);
    assert(nezha_torch_core_set_level(&core, 500u) == NEZHA_TORCH_ERR_TIMEOUT);
    assert(nezha_torch_core_set_level(&core, 0u) == NEZHA_TORCH_OK);
    assert(nezha_torch_core_set_level(&core, 500u) == NEZHA_TORCH_OK);

    /* 4. Active channel short fault cutoff */
    s.flash_regs[NEZHA_TORCH_REG_STATUS1] = 0x01u; /* ch0 short */
    assert(nezha_torch_core_watchdog(&core) == NEZHA_TORCH_ERR_FAULT);
    assert(!core.lit);
    s.flash_regs[NEZHA_TORCH_REG_STATUS1] = 0x00u;

    /* 5. PMIC temp alarm stage > 0 cutoff */
    assert(nezha_torch_core_set_level(&core, 400u) == NEZHA_TORCH_OK);
    s.alarm_regs[NEZHA_TORCH_ALARM_REG_STATUS] = 0x10u; /* gen2 stage 1 */
    assert(nezha_torch_core_watchdog(&core) == NEZHA_TORCH_ERR_THERMAL);
    assert(!core.lit);
    s.alarm_regs[NEZHA_TORCH_ALARM_REG_STATUS] = 0x00u;

    /* 6. Readback mismatch latches broken and refuses further writes */
    s.inject_readback_mismatch = true;
    assert(nezha_torch_core_set_level(&core, 800u) == NEZHA_TORCH_ERR_READBACK);
    assert(core.broken && !core.lit);
    s.inject_readback_mismatch = false;
    assert(nezha_torch_core_set_level(&core, 800u) == NEZHA_TORCH_ERR_BROKEN);

    assert(s.acquire_depth == 0u);
    printf("PASS torch_core_test (6/6 safety & dual-channel PMH0101 cases)\n");
    return 0;
}
