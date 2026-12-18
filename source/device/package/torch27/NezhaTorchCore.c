/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PMH0101 SPMI v8 Flash/Torch hardware state machine for Xiaomi 17 Ultra (nezha).
 * Register layout & safety architecture cross-referenced against Linux
 * leds-qcom-flash.c, qcom-spmi-temp-alarm.c, and melvincarroz/ios-hyper torch.c.
 * Transport uses nezha's verified Sm8850SpmiV8 + shared nezha_spmi_bus_acquire(). */
#include "NezhaTorchCore.h"
#include <string.h>

static bool allowed_write_reg(uint8_t reg)
{
    if (reg >= NEZHA_TORCH_REG_SAFETY_TIMER0 && reg <= NEZHA_TORCH_REG_SAFETY_TIMER0 + 3u) return true;
    if (reg >= NEZHA_TORCH_REG_ITARGET0 && reg <= NEZHA_TORCH_REG_ITARGET0 + 3u) return true;
    if (reg >= NEZHA_TORCH_REG_STROBE_CTRL0 && reg <= NEZHA_TORCH_REG_STROBE_CTRL0 + 3u) return true;
    return reg == NEZHA_TORCH_REG_MODULE_EN ||
           reg == NEZHA_TORCH_REG_IRESOLUTION ||
           reg == NEZHA_TORCH_REG_EN_LED_CTRL;
}

static uint32_t active_channel_count(uint8_t mask)
{
    uint32_t n = 0;
    for (unsigned i = 0; i < 4u; ++i) {
        if (mask & (1u << i)) ++n;
    }
    return n;
}

static int spmi_read1(NezhaTorchCore *ctx, const Sm8850SpmiChannel *ch, uint8_t reg, uint8_t *out)
{
    int rc = -1;
    for (unsigned tries = 0; tries < 3u; ++tries) {
        rc = sm8850_spmi_v8_read(ctx->spmi, ch, reg, out, 1u);
        if (rc == 0) return 0;
    }
    return rc;
}

static int spmi_write1_raw(NezhaTorchCore *ctx, uint8_t reg, uint8_t val)
{
    int rc = -1;
    for (unsigned tries = 0; tries < 3u; ++tries) {
        rc = sm8850_spmi_v8_write(ctx->spmi, &ctx->flash_ch, reg, &val, 1u);
        if (rc == 0) return 0;
    }
    return rc;
}

static NezhaTorchStatus put_verified(NezhaTorchCore *ctx, uint8_t reg, uint8_t val)
{
    if (ctx->broken) return NEZHA_TORCH_ERR_BROKEN;
    if (!allowed_write_reg(reg) || !ctx->flash_found || !ctx->flash_writable) {
        ctx->broken = true;
        return NEZHA_TORCH_ERR_OWNER;
    }
    if (spmi_write1_raw(ctx, reg, val) != 0) {
        ctx->broken = true;
        return NEZHA_TORCH_ERR_SPMI;
    }
    uint8_t rb = 0xffu;
    if (spmi_read1(ctx, &ctx->flash_ch, reg, &rb) != 0) {
        ctx->broken = true;
        return NEZHA_TORCH_ERR_SPMI;
    }
    if (rb != val) {
        ctx->broken = true;
        return NEZHA_TORCH_ERR_READBACK;
    }
    return NEZHA_TORCH_OK;
}

static NezhaTorchStatus put_bits(NezhaTorchCore *ctx, uint8_t reg, uint8_t mask, uint8_t val)
{
    uint8_t cur = 0;
    if (spmi_read1(ctx, &ctx->flash_ch, reg, &cur) != 0) {
        ctx->broken = true;
        return NEZHA_TORCH_ERR_SPMI;
    }
    uint8_t next = (uint8_t)((cur & ~mask) | (val & mask));
    if (next == cur) return NEZHA_TORCH_OK;
    return put_verified(ctx, reg, next);
}

static NezhaTorchStatus configure_channels(NezhaTorchCore *ctx)
{
    if (ctx->configured) return NEZHA_TORCH_OK;
    for (unsigned ch = 0; ch < 4u; ++ch) {
        if (!(ctx->channel_mask & (1u << ch))) continue;
        /* Software strobe (bits [6:4]=0, [2]=0), safety timer off (bit 7=0). */
        NezhaTorchStatus st = put_bits(ctx, (uint8_t)(NEZHA_TORCH_REG_STROBE_CTRL0 + ch), 0x74u, 0x00u);
        if (st != NEZHA_TORCH_OK) return st;
        st = put_bits(ctx, (uint8_t)(NEZHA_TORCH_REG_SAFETY_TIMER0 + ch), 0x80u, 0x00u);
        if (st != NEZHA_TORCH_OK) return st;
    }
    ctx->configured = true;
    return NEZHA_TORCH_OK;
}

NezhaTorchStatus nezha_torch_core_init(NezhaTorchCore *ctx, Sm8850SpmiV8 *spmi,
    const NezhaTorchHostOps *host, uint8_t channel_mask, uint32_t max_secs)
{
    if (!ctx || !spmi || !spmi->ready || !host || !host->now_ms || !host->sleep_ms) {
        return NEZHA_TORCH_ERR_ARG;
    }
    memset(ctx, 0, sizeof(*ctx));
    ctx->spmi = spmi;
    ctx->host = *host;
    channel_mask &= 0x0fu;
    if (channel_mask == 0u) channel_mask = 0x01u;
    ctx->channel_mask = channel_mask;
    if (max_secs == 0u) max_secs = NEZHA_TORCH_DEFAULT_MAX_SECS;
    if (max_secs > NEZHA_TORCH_HARD_MAX_SECS) max_secs = NEZHA_TORCH_HARD_MAX_SECS;
    ctx->max_on_ms = max_secs * 1000u;

    if (sm8850_spmi_v8_find(spmi, NEZHA_TORCH_SPMI_BUS, NEZHA_TORCH_FLASH_PPID, &ctx->flash_ch) != 0) {
        return NEZHA_TORCH_ERR_SPMI;
    }
    ctx->flash_found = true;
    ctx->flash_writable = (sm8850_spmi_v8_owns(spmi, &ctx->flash_ch) == 0);

    if (spmi_read1(ctx, &ctx->flash_ch, NEZHA_TORCH_REG_TYPE, &ctx->flash_type) != 0 ||
        spmi_read1(ctx, &ctx->flash_ch, NEZHA_TORCH_REG_SUBTYPE, &ctx->flash_subtype) != 0) {
        return NEZHA_TORCH_ERR_SPMI;
    }
    if (ctx->flash_type != NEZHA_TORCH_EXPECTED_TYPE ||
        ctx->flash_subtype != NEZHA_TORCH_EXPECTED_SUBTYPE) {
        return NEZHA_TORCH_ERR_IDENTITY;
    }

    if (sm8850_spmi_v8_find(spmi, NEZHA_TORCH_SPMI_BUS, NEZHA_TORCH_ALARM_PPID, &ctx->alarm_ch) == 0) {
        ctx->alarm_found = true;
        (void)spmi_read1(ctx, &ctx->alarm_ch, NEZHA_TORCH_ALARM_REG_SUBTYPE, &ctx->alarm_subtype);
    }

    return ctx->flash_writable ? NEZHA_TORCH_OK : NEZHA_TORCH_ERR_OWNER;
}

NezhaTorchStatus nezha_torch_core_check_fault(NezhaTorchCore *ctx)
{
    if (!ctx || !ctx->flash_found) return NEZHA_TORCH_ERR_ARG;

    uint8_t s1 = 0, s2 = 0, alarm_st = 0;
    if (spmi_read1(ctx, &ctx->flash_ch, NEZHA_TORCH_REG_STATUS1, &s1) != 0 ||
        spmi_read1(ctx, &ctx->flash_ch, NEZHA_TORCH_REG_STATUS2, &s2) != 0) {
        ctx->last_fault = NEZHA_TORCH_ERR_SPMI;
        return NEZHA_TORCH_ERR_SPMI;
    }
    ctx->last_status1 = s1;
    ctx->last_status2 = s2;

    /* PMH0101 / Linux leds-qcom-flash.c v8 semantics: STATUS1 bit (2*ch) is
     * short fault on active channel ch. Odd bits are normal active indicators. */
    uint8_t short_mask = 0;
    for (unsigned ch = 0; ch < 4u; ++ch) {
        if (ctx->channel_mask & (1u << ch)) short_mask |= (uint8_t)(1u << (2u * ch));
    }
    if ((s1 & short_mask) != 0u) {
        ctx->last_fault = NEZHA_TORCH_ERR_FAULT;
        return NEZHA_TORCH_ERR_FAULT;
    }
    if ((s2 & (NEZHA_TORCH_STATUS2_OTST1 | NEZHA_TORCH_STATUS2_OTST2 | NEZHA_TORCH_STATUS2_VPH_LOW)) != 0u) {
        ctx->last_fault = NEZHA_TORCH_ERR_THERMAL;
        return NEZHA_TORCH_ERR_THERMAL;
    }

    if (ctx->alarm_found) {
        if (spmi_read1(ctx, &ctx->alarm_ch, NEZHA_TORCH_ALARM_REG_STATUS, &alarm_st) != 0) {
            ctx->last_fault = NEZHA_TORCH_ERR_SPMI;
            return NEZHA_TORCH_ERR_SPMI;
        }
        uint8_t stage = (ctx->alarm_subtype == 0x08u) ? (uint8_t)(alarm_st & 0x03u) : (uint8_t)((alarm_st >> 4) & 0x07u);
        ctx->last_alarm_stage = stage;
        if (stage != 0u) {
            ctx->last_fault = NEZHA_TORCH_ERR_THERMAL;
            return NEZHA_TORCH_ERR_THERMAL;
        }
    }

    if (ctx->host.read_battery_temp_c10) {
        int c10 = 0;
        if (ctx->host.read_battery_temp_c10(ctx->host.context, &c10)) {
            ctx->battery_seen_valid = true;
            ctx->last_battery_c10 = c10;
            if (c10 >= NEZHA_TORCH_MAX_BATTERY_C10) {
                ctx->last_fault = NEZHA_TORCH_ERR_THERMAL;
                return NEZHA_TORCH_ERR_THERMAL;
            }
        } else if (ctx->battery_seen_valid) {
            ctx->last_fault = NEZHA_TORCH_ERR_THERMAL;
            return NEZHA_TORCH_ERR_THERMAL;
        }
    }

    ctx->last_fault = NEZHA_TORCH_OK;
    return NEZHA_TORCH_OK;
}

NezhaTorchStatus nezha_torch_core_off(NezhaTorchCore *ctx)
{
    if (!ctx || !ctx->flash_found || !ctx->flash_writable) {
        return NEZHA_TORCH_ERR_ARG;
    }
    bool was_broken = ctx->broken;
    bool off = false;
    bool writes_ok = true;

    for (unsigned tries = 0; tries < NEZHA_TORCH_DARK_RETRIES && !off; ++tries) {
        if (tries > 0u && ctx->host.sleep_ms) {
            ctx->host.sleep_ms(ctx->host.context, 5u);
        }
        if (spmi_write1_raw(ctx, NEZHA_TORCH_REG_MODULE_EN, 0x00u) != 0) writes_ok = false;
        if (spmi_write1_raw(ctx, NEZHA_TORCH_REG_EN_LED_CTRL, 0x00u) != 0) writes_ok = false;
        uint8_t mod = 0xffu, chs = 0xffu;
        if (spmi_read1(ctx, &ctx->flash_ch, NEZHA_TORCH_REG_MODULE_EN, &mod) == 0 &&
            spmi_read1(ctx, &ctx->flash_ch, NEZHA_TORCH_REG_EN_LED_CTRL, &chs) == 0 &&
            (mod & 0x80u) == 0u && (chs & ctx->channel_mask) == 0u) {
            off = true;
        }
    }

    bool cleanup_ok = off && writes_ok;
    if (off) {
        ctx->broken = false;
        for (unsigned ch = 0; ch < 4u; ++ch) {
            if (!(ctx->channel_mask & (1u << ch))) continue;
            if (put_bits(ctx, (uint8_t)(NEZHA_TORCH_REG_ITARGET0 + ch), 0x7fu, 0x00u) != NEZHA_TORCH_OK) {
                cleanup_ok = false;
            }
            if (put_bits(ctx, (uint8_t)(NEZHA_TORCH_REG_SAFETY_TIMER0 + ch), 0x80u, 0x00u) != NEZHA_TORCH_OK) {
                cleanup_ok = false;
            }
        }
    }
    ctx->broken = was_broken || !cleanup_ok;
    if (off) {
        ctx->lit = false;
        ctx->active_permille = 0u;
    }
    return cleanup_ok ? NEZHA_TORCH_OK : NEZHA_TORCH_ERR_SPMI;
}

NezhaTorchStatus nezha_torch_core_set_level(NezhaTorchCore *ctx, uint32_t permille)
{
    if (!ctx || !ctx->flash_found) return NEZHA_TORCH_ERR_ARG;
    if (permille > 1000u) permille = 1000u;

    if (permille == 0u) {
        ctx->timed_out_latched = false;
        if (!ctx->lit) {
            ctx->active_permille = 0u;
            return NEZHA_TORCH_OK;
        }
        return nezha_torch_core_off(ctx);
    }

    if (ctx->broken) return NEZHA_TORCH_ERR_BROKEN;
    if (ctx->timed_out_latched) return NEZHA_TORCH_ERR_TIMEOUT;

    if (!ctx->lit) {
        NezhaTorchStatus f = nezha_torch_core_check_fault(ctx);
        if (f != NEZHA_TORCH_OK) return f;
    }

    NezhaTorchStatus st = configure_channels(ctx);
    if (st != NEZHA_TORCH_OK) return st;

    uint32_t nch = active_channel_count(ctx->channel_mask);
    if (nch == 0u) return NEZHA_TORCH_ERR_ARG;
    uint32_t total_ua = (NEZHA_TORCH_MAX_TOTAL_UA * permille) / 1000u;
    uint32_t per_ch_ua = total_ua / nch;
    if (per_ch_ua < NEZHA_TORCH_IRES_UA) per_ch_ua = NEZHA_TORCH_IRES_UA;
    uint32_t max_per_ch_ua = NEZHA_TORCH_MAX_TOTAL_UA / nch;
    if (per_ch_ua > max_per_ch_ua) per_ch_ua = max_per_ch_ua;
    uint32_t code = (per_ch_ua + NEZHA_TORCH_IRES_UA / 2u) / NEZHA_TORCH_IRES_UA;
    if (code > 0u) --code;
    uint32_t max_code = (max_per_ch_ua + NEZHA_TORCH_IRES_UA / 2u) / NEZHA_TORCH_IRES_UA;
    if (max_code > 0u) --max_code;
    if (code > max_code) code = max_code;

    /* 12.5 mA resolution (bit=0) on each active channel. */
    st = put_bits(ctx, NEZHA_TORCH_REG_IRESOLUTION, ctx->channel_mask, 0x00u);
    if (st != NEZHA_TORCH_OK) return st;
    for (unsigned ch = 0; ch < 4u; ++ch) {
        if (!(ctx->channel_mask & (1u << ch))) continue;
        st = put_bits(ctx, (uint8_t)(NEZHA_TORCH_REG_ITARGET0 + ch), 0x7fu, (uint8_t)code);
        if (st != NEZHA_TORCH_OK) return st;
    }

    if (!ctx->lit) {
        /* Mark lit before MODULE_EN so any partial failure triggers emergency off. */
        ctx->lit = true;
        ctx->lit_since_ms = ctx->host.now_ms(ctx->host.context);
        st = put_verified(ctx, NEZHA_TORCH_REG_MODULE_EN, 0x80u);
        if (st != NEZHA_TORCH_OK) {
            (void)nezha_torch_core_off(ctx);
            return st;
        }
        st = put_bits(ctx, NEZHA_TORCH_REG_EN_LED_CTRL, ctx->channel_mask, ctx->channel_mask);
        if (st != NEZHA_TORCH_OK) {
            (void)nezha_torch_core_off(ctx);
            return st;
        }
    }

    ctx->active_permille = permille;
    return NEZHA_TORCH_OK;
}

NezhaTorchStatus nezha_torch_core_watchdog(NezhaTorchCore *ctx)
{
    if (!ctx || !ctx->lit) return NEZHA_TORCH_OK;

    uint64_t now = ctx->host.now_ms(ctx->host.context);
    if (now >= ctx->lit_since_ms && (now - ctx->lit_since_ms) >= ctx->max_on_ms) {
        ctx->timed_out_latched = true;
        ctx->last_fault = NEZHA_TORCH_ERR_TIMEOUT;
        (void)nezha_torch_core_off(ctx);
        return NEZHA_TORCH_ERR_TIMEOUT;
    }

    NezhaTorchStatus f = nezha_torch_core_check_fault(ctx);
    if (f != NEZHA_TORCH_OK) {
        (void)nezha_torch_core_off(ctx);
        return f;
    }
    return NEZHA_TORCH_OK;
}
