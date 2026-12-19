/* SPDX-License-Identifier: MIT */
#include "NezhaCameraCsiphy24.h"

/* Semantics from Qualcomm cam_csiphy_core.c & stock-cam_csiphy_2_4_0_hwreg.h.
 * Supports both 3-trio C-PHY (CSIPHY0 Wide, CSIPHY3 Tele: lanes 1/3/5 at
 * 0x200/0x600/0xA00) and 4-lane D-PHY (CSIPHY2 Front, CSIPHY4 Ultra: data
 * lanes 0/2/4/6 at 0x000/0x400/0x800/0xC00 + clock lane 7 at 0xE00). */
enum {
    PhyDefault = 1, PhySettleLow = 4, PhySettleHigh = 8,
    PhyDphy = 16, PhyCphy = 32, PhyDphyCombo = 128, PhyCdr = 2048,
    PhyLaneEnable = 0x1014, PhyRefgenStatus = 0x1184,
    PhyRefgenReady = 1 << 7,
    MainCphyMask = (1 << 1) | (1 << 3) | (1 << 5),
    Dphy4LaneMask = (1 << 0) | (1 << 2) | (1 << 4) | (1 << 6) | (1 << 7),
};

static bool table_valid(struct NezhaCameraPhyTable table, bool lane)
{
    if (table.registers == NULL || table.count == 0 || table.count > 128) {
        return false;
    }
    for (size_t i = 0; i < table.count; ++i) {
        const struct NezhaCameraPhyRegister *entry = &table.registers[i];
        if (entry->offset % 4 != 0 || entry->offset >= (lane ? 0x200u : 0x1200u) ||
            entry->offset == PhyLaneEnable || entry->value > 0xff || entry->delay_us > 1000 ||
            (entry->kind != PhyDefault && entry->kind != PhyDphy && entry->kind != PhyCphy && entry->kind != PhyDphyCombo &&
             entry->kind != PhySettleLow && entry->kind != PhySettleHigh && entry->kind != PhyCdr)) {
            return false;
        }
    }
    return true;
}

static bool profile_valid(const struct NezhaCameraCsiphy24Io *io,
                          const struct NezhaCameraCsiphy24Profile *profile)
{
    if (io == NULL || io->registers.read == NULL || io->registers.write == NULL ||
        io->registers.wait_ms == NULL || io->wait_us == NULL || profile == NULL ||
        profile->settle_count == 0 ||
        !table_valid(profile->common, false) || !table_valid(profile->reset_enter, false) ||
        !table_valid(profile->reset_exit, false) || !table_valid(profile->lane, true)) {
        return false;
    }
    if (profile->is_dphy) {
        for (unsigned i = 0; i < 5u; ++i) {
            if ((profile->dphy_lane_offsets[i] & 0x1ffu) != 0 || profile->dphy_lane_offsets[i] > 0xe00u) {
                return false;
            }
        }
        return true;
    }
    return table_valid(profile->rate, true) &&
        profile->lane_offsets[0] == 0x200 && profile->lane_offsets[1] == 0x600 &&
        profile->lane_offsets[2] == 0xa00;
}

static void apply(const struct NezhaCameraCsiphy24Io *io, struct NezhaCameraPhyTable table,
                  unsigned lane_offset, unsigned settle, bool is_dphy, bool clear)
{
    const struct NezhaCameraRegisterIo *regs = &io->registers;
    for (size_t i = 0; i < table.count; ++i) {
        const struct NezhaCameraPhyRegister *entry = &table.registers[i];
        if (is_dphy) {
            if (entry->kind == PhyCphy || entry->kind == PhyDphyCombo) continue;
        } else {
            if (entry->kind == PhyDphy || entry->kind == PhyDphyCombo) continue;
        }
        uint32_t value = entry->value;
        if (entry->kind == PhySettleLow) {
            value = settle & 0xffu;
        } else if (entry->kind == PhySettleHigh) {
            value = settle >> 8;
        }
        regs->write(regs->context, lane_offset + entry->offset, clear ? 0 : value);
        if (entry->delay_us != 0) {
            io->wait_us(regs->context, entry->delay_us);
        }
    }
}

bool nezha_camera_csiphy24_start(const struct NezhaCameraCsiphy24Io *io,
    const struct NezhaCameraCsiphy24Profile *profile, struct NezhaCameraCsiphy24State *state)
{
    if (!profile_valid(io, profile) || state == NULL || state->reset_owned ||
        io->registers.read(io->registers.context, PhyLaneEnable) != 0) {
        return false;
    }
    const bool is_dphy = profile->is_dphy;
    const uint32_t lane_mask = is_dphy ? Dphy4LaneMask : MainCphyMask;
    state->reset_owned = true;
    apply(io, profile->reset_enter, 0, profile->settle_count, is_dphy, false);
    bool reference_ready = false;
    for (unsigned ms = 0; ms <= 10; ++ms) {
        state->refgen_status = io->registers.read(io->registers.context, PhyRefgenStatus);
        if (state->refgen_status != UINT32_MAX && (state->refgen_status & PhyRefgenReady) != 0) {
            reference_ready = true;
            break;
        }
        if (ms != 10) {
            io->registers.wait_ms(io->registers.context, 1);
        }
    }
    if (!reference_ready) {
        return false;
    }
    apply(io, profile->common, 0, profile->settle_count, is_dphy, false);
    state->lanes_enabled = true;
    io->registers.write(io->registers.context, PhyLaneEnable, lane_mask);
    if (is_dphy) {
        /* Program all 4 D-PHY data lanes (0x000, 0x400, 0x800, 0xC00) and the
         * primary clock lane (0xE00), then apply stock csiphy_2ph_v2_4_0_clk_ln_reg
         * edge-case settings on the clock lane. Never apply C-PHY rate table to D-PHY! */
        for (unsigned lane = 0; lane < 5u; ++lane) {
            const unsigned offset = profile->dphy_lane_offsets[lane];
            apply(io, profile->lane, offset, profile->settle_count, true, false);
        }
        const unsigned clk_off = profile->dphy_lane_offsets[4];
        io->registers.write(io->registers.context, clk_off + 0x0028u, 0x04u); /* CLK_EN_SEL */
        io->registers.write(io->registers.context, clk_off + 0x0000u, 0x80u);
        io->registers.write(io->registers.context, clk_off + 0x000cu, 0xffu);
        io->registers.write(io->registers.context, clk_off + 0x0038u, 0x1fu);
    } else {
        for (unsigned lane = 0; lane < 3u; ++lane) {
            const unsigned offset = profile->lane_offsets[lane];
            apply(io, profile->lane, offset, profile->settle_count, false, false);
            apply(io, profile->rate, offset, profile->settle_count, false, false);
        }
    }
    apply(io, profile->reset_exit, 0, profile->settle_count, is_dphy, false);
    return io->registers.read(io->registers.context, PhyLaneEnable) == lane_mask;
}

bool nezha_camera_csiphy24_stop(const struct NezhaCameraCsiphy24Io *io,
    const struct NezhaCameraCsiphy24Profile *profile, struct NezhaCameraCsiphy24State *state)
{
    if (!profile_valid(io, profile) || state == NULL) {
        return false;
    }
    if (!state->reset_owned) {
        return true;
    }
    const bool is_dphy = profile->is_dphy;
    const uint32_t lane_mask = is_dphy ? Dphy4LaneMask : MainCphyMask;
    const uint32_t lanes = io->registers.read(io->registers.context, PhyLaneEnable);
    if (lanes != 0 && lanes != lane_mask) {
        return false;
    }
    if (state->lanes_enabled) {
        io->registers.write(io->registers.context, PhyLaneEnable, 0);
        if (io->registers.read(io->registers.context, PhyLaneEnable) != 0) {
            return false;
        }
    }
    apply(io, profile->reset_enter, 0, profile->settle_count, is_dphy, false);
    apply(io, profile->common, 0, profile->settle_count, is_dphy, true);
    *state = (struct NezhaCameraCsiphy24State){0};
    return true;
}
