/* SPDX-License-Identifier: MIT */
#include "NezhaCameraCsiphy24.h"

/* Semantics from Qualcomm cam_csiphy_core.c. Register values are supplied
 * by the local stock module extractor, preserving the board's revision. */
enum {
    PhyDefault = 1, PhySettleLow = 4, PhySettleHigh = 8,
    PhyDphy = 16, PhyCphy = 32, PhyDphyCombo = 128, PhyCdr = 2048,
    PhyLaneEnable = 0x1014, PhyRefgenStatus = 0x1184,
    PhyRefgenReady = 1 << 7,
    MainCphyMask = (1 << 1) | (1 << 3) | (1 << 5),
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
    return io != NULL && io->registers.read != NULL && io->registers.write != NULL &&
        io->registers.wait_ms != NULL && io->wait_us != NULL && profile != NULL &&
        profile->lane_offsets[0] == 0x200 && profile->lane_offsets[1] == 0x600 &&
        profile->lane_offsets[2] == 0xa00 && profile->settle_count != 0 &&
        table_valid(profile->common, false) && table_valid(profile->reset_enter, false) &&
        table_valid(profile->reset_exit, false) && table_valid(profile->lane, true) &&
        table_valid(profile->rate, true);
}

static void apply(const struct NezhaCameraCsiphy24Io *io, struct NezhaCameraPhyTable table,
                  unsigned lane_offset, unsigned settle, bool clear)
{
    const struct NezhaCameraRegisterIo *regs = &io->registers;
    for (size_t i = 0; i < table.count; ++i) {
        const struct NezhaCameraPhyRegister *entry = &table.registers[i];
        if (entry->kind == PhyDphy || entry->kind == PhyDphyCombo) {
            continue;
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
    state->reset_owned = true;
    apply(io, profile->reset_enter, 0, profile->settle_count, false);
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
    apply(io, profile->common, 0, profile->settle_count, false);
    state->lanes_enabled = true;
    io->registers.write(io->registers.context, PhyLaneEnable, MainCphyMask);
    for (unsigned lane = 0; lane < 3; ++lane) {
        const unsigned offset = profile->lane_offsets[lane];
        apply(io, profile->lane, offset, profile->settle_count, false);
        apply(io, profile->rate, offset, profile->settle_count, false);
    }
    apply(io, profile->reset_exit, 0, profile->settle_count, false);
    return io->registers.read(io->registers.context, PhyLaneEnable) == MainCphyMask;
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
    const uint32_t lanes = io->registers.read(io->registers.context, PhyLaneEnable);
    if (lanes != 0 && lanes != MainCphyMask) {
        return false;
    }
    if (state->lanes_enabled) {
        io->registers.write(io->registers.context, PhyLaneEnable, 0);
        if (io->registers.read(io->registers.context, PhyLaneEnable) != 0) {
            return false;
        }
    }
    apply(io, profile->reset_enter, 0, profile->settle_count, false);
    apply(io, profile->common, 0, profile->settle_count, true);
    *state = (struct NezhaCameraCsiphy24State){0};
    return true;
}

/* D-PHY routing: Qualcomm cam_csiphy_program_lane_settings and
 * cam_csiphy_program_dphy_clk_lane, checked against ios-hyper 7c86b4b
 * phy_lane(). Local ctrl_reg_2_4_0 and ctrl_reg_2_4_0_1 profile data only. */
enum { DphyMask=0xd5, DphySkew=64, DphyClockSelect=32768 };
static bool dphy_lane_table(struct NezhaCameraPhyTable t,bool clock)
{
    if (!t.registers || t.count!=(clock?4u:22u)) return false;
    unsigned sel=0,settle=0;
    for (size_t i=0;i<t.count;++i) {
        const struct NezhaCameraPhyRegister *v=t.registers+i;
        if (v->offset%4 || v->offset>=0x200 || v->delay_us>1000 || v->value>255) return false;
        switch (v->kind) {
        case PhyDefault: break;
        case DphyClockSelect:
            if (v->offset!=0x28) return false;
            ++sel; break;
        case PhySettleLow:
            if (clock || v->offset!=8) return false;
            ++settle; break;
        case DphySkew: if (clock) return false; break;
        default: return false;
        }
    }
    return sel==1 && settle==(clock?0u:1u);
}
static bool dphy_valid(const struct NezhaCameraCsiphy24Io *io,const struct NzDphyProfile *p)
{
    return io && io->registers.read && io->registers.write && io->registers.wait_ms &&
        io->wait_us && p && ((p->phy==2 && !p->revision) || (p->phy==4 && p->revision==1)) &&
        p->settle_count>0 && p->settle_count<256 && table_valid(p->common,false) &&
        table_valid(p->reset_enter,false) && table_valid(p->reset_exit,false) &&
        dphy_lane_table(p->data,false) && dphy_lane_table(p->clock,true);
}
static void dphy_table(const struct NezhaCameraCsiphy24Io *io,const struct NzDphyProfile *p,
    struct NezhaCameraPhyTable t,unsigned base,bool clock,bool clear)
{
    const struct NezhaCameraRegisterIo *r=&io->registers;
    for (size_t j=0;j<t.count;++j) {
        const struct NezhaCameraPhyRegister *v=&t.registers[j];
        uint32_t val=v->value;
        if (v->kind==PhyCphy || v->kind==PhyDphyCombo) continue;
        if (v->kind==DphyClockSelect) {
            if (!clock) continue;
            val=4;
        }
        if (v->kind==PhySettleLow) val=p->settle_count;
        if (v->kind==DphySkew && !p->skew) val=0;
        r->write(r->context,base+v->offset,clear?0:val);
        if (v->delay_us) io->wait_us(r->context,v->delay_us);
    }
}
bool nz_dphy_start(const struct NezhaCameraCsiphy24Io *io,const struct NzDphyProfile *p,
    struct NezhaCameraCsiphy24State *s)
{
    if (!dphy_valid(io,p) || !s || s->reset_owned || s->lanes_enabled) return false;
    const struct NezhaCameraRegisterIo *r=&io->registers;
    if (r->read(r->context,PhyLaneEnable)!=0) return false;
    s->reset_owned=true;
    dphy_table(io,p,p->reset_enter,0,false,false);
    for (unsigned ms=0;;++ms) {
        s->refgen_status=r->read(r->context,PhyRefgenStatus);
        if (s->refgen_status==UINT32_MAX) return false;
        if (s->refgen_status&PhyRefgenReady) break;
        if (ms==10) return false;
        r->wait_ms(r->context,1);
    }
    dphy_table(io,p,p->common,0,false,false);
    s->lanes_enabled=true;
    r->write(r->context,PhyLaneEnable,DphyMask);
    for (unsigned lane=0;lane<4;++lane)
        dphy_table(io,p,p->data,0x400*lane,false,false);
    dphy_table(io,p,p->data,0xe00,false,false);
    dphy_table(io,p,p->clock,0xe00,true,false);
    /* Keep all five lanes in reset until the last clock-lane write
     * settles. Do not enable an interrupt without a local consumer. */
    io->wait_us(r->context,100);
    dphy_table(io,p,p->reset_exit,0,false,false);
    return r->read(r->context,PhyLaneEnable)==DphyMask;
}
bool nz_dphy_stop(const struct NezhaCameraCsiphy24Io *io,const struct NzDphyProfile *p,
    struct NezhaCameraCsiphy24State *s)
{
    if (!dphy_valid(io,p) || !s) return false;
    if (!s->reset_owned) return true;
    const struct NezhaCameraRegisterIo *r=&io->registers;
    uint32_t lanes=r->read(r->context,PhyLaneEnable);
    if (lanes && (!s->lanes_enabled || lanes!=DphyMask)) return false;
    if (lanes) {
        r->write(r->context,PhyLaneEnable,0);
        if (r->read(r->context,PhyLaneEnable)!=0) return false;
    }
    dphy_table(io,p,p->reset_enter,0,false,false);
    dphy_table(io,p,p->common,0,false,true);
    *s=(struct NezhaCameraCsiphy24State){0};
    return true;
}
