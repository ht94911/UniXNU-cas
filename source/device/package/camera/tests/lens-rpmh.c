/* SPDX-License-Identifier: MIT */
#include "NezhaCameraRpmh.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { IrqEnable = 0xd00, IrqStatus = 0xd04, IrqClear = 0xd08, Tcs = 0x1240,
       Control = 0x24, Status = 0x28, Command = 0x34, Address = 0x38, Data = 0x3c,
       Ack = 0x40, Reply = 0x44, Slot = 4 };

static const uint32_t address[] = {0x40010, 0x40000, 0x44040, 0x44050, 0x44060, 0x30010, 0x30020, 0x30030, 0x44210, 0x44220, 0x44230, 0x44240, 0x44250, 0x44260, 0x44270, 0x44280, 0x44290, 0x442a0};

struct Rsc {
    uint32_t reg[0x1300 / 4];
    uint32_t mv[18], on[18], mode[18];
    uint32_t vote_address[128], vote_value[128];
    unsigned reads, votes, waits;
    uint32_t failed_offset;
    bool timeout, locked, foreign_irq, zero_readback;
};

static uint32_t read_rsc(void *context, uint32_t offset)
{
    struct Rsc *rsc = context;
    assert(offset % 4 == 0 && offset < sizeof(rsc->reg));
    return rsc->reg[offset / 4];
}

static void write_rsc(void *context, uint32_t offset, uint32_t value)
{
    struct Rsc *rsc = context;
    assert(offset % 4 == 0 && offset < sizeof(rsc->reg));
    rsc->reg[offset / 4] = value;
    if (offset == IrqEnable) {
        assert((value & ~Slot) == (rsc->foreign_irq ? 3u : 2u));
    } else if (offset == IrqClear) {
        assert(value == Slot);
        rsc->reg[IrqStatus / 4] &= ~value;
    } else if (offset == Tcs + Control && value == 0x1010000) {
        const uint32_t target = rsc->reg[(Tcs + Address) / 4];
        const uint32_t message = rsc->reg[(Tcs + Command) / 4];
        unsigned rail = 0;
        while (rail < 18 && target != address[rail] &&
               ((rail >= 5 && rail<8) || (target != address[rail] + 4 && target != address[rail] + 8))) {
            ++rail;
        }
        assert(rail < 18 && (message == 0x108 || message == 0x10108));
        uint32_t *field = target == address[rail] ? &rsc->mv[rail] :
            target == address[rail] + 4 ? &rsc->on[rail] : &rsc->mode[rail];
        if (rsc->timeout) {
            rsc->reg[(Tcs + Status) / 4] = 0;
            return;
        }
        if (message == 0x108) {
            ++rsc->reads;
            rsc->reg[(Tcs + Reply) / 4] = rsc->zero_readback ? 0 : *field;
        } else {
            assert(rsc->votes < 128);
            rsc->vote_address[rsc->votes] = target;
            rsc->vote_value[rsc->votes] = rsc->reg[(Tcs + Data) / 4];
            ++rsc->votes;
            *field = rsc->reg[(Tcs + Data) / 4];
        }
        rsc->reg[(Tcs + Ack) / 4] = 0x10100;
        if (rsc->reg[IrqEnable / 4] & Slot) rsc->reg[IrqStatus / 4] |= Slot;
    }
}

static void wait_ms(void *context, unsigned ms)
{
    struct Rsc *rsc = context;
    assert(!rsc->locked);
    rsc->waits += ms;
}

static bool enter(void *context)
{
    struct Rsc *rsc = context;
    assert(!rsc->locked);
    rsc->locked = true;
    return true;
}

static void leave(void *context)
{
    struct Rsc *rsc = context;
    assert(rsc->locked);
    rsc->locked = false;
}

static bool guarded_write(void *context, uint32_t offset, uint32_t value)
{
    struct Rsc *rsc = context;
    assert(rsc->locked && offset != IrqEnable);
    if (offset == rsc->failed_offset) {
        return false;
    }
    write_rsc(context, offset, value);
    return true;
}

static bool guarded_irq(void *context, bool enabled)
{
    struct Rsc *rsc = context;
    assert(rsc->locked);
    /* Model an unrelated slot becoming enabled before our IRQ restore. */
    if (!enabled) {
        rsc->foreign_irq = true;
        rsc->reg[IrqEnable / 4] |= 1;
    }
    const uint32_t old = rsc->reg[IrqEnable / 4];
    write_rsc(context, IrqEnable, enabled ? old | Slot : old & ~(uint32_t)Slot);
    return true;
}

int main(void)
{
    uint8_t db[144 + 24 * 18 + 10] = {
        [4] = 0xdb, [5] = 0x30, [6] = 0x03, [7] = 0x0c, [8] = 4, [12] = 176, [13] = 1, [14] = 18};
    const char *names[] = {"B2B_E0", "B1B_E0", "L5M_E1", "L1D_E0", "L3I_E0", "mmcx.lvl", "mxc.lvl", "mx.lvl", "L4N_E1","L6N_E1","L1N_E1","L3M_E1","L4M_E1","L2M_E1","L6M_E1","L3N_E1","L5N_E1","L3D_E0"};
    for (unsigned i = 0; i < 18; ++i) {
        uint8_t *entry = db + 144 + i * 24;
        memcpy(entry, names[i], strlen(names[i]));
        for (unsigned b = 0; b < 4; ++b) {
            entry[16 + b] = (uint8_t)(address[i] >> (b * 8));
        }
        if (i >= 5 && i<8) {
            entry[20] = 10;
        }
    }
    const uint8_t levels[] = {0, 0, 16, 0, 48, 0, 56, 0, 64, 0};
    memcpy(db + 144 + 24 * 18, levels, sizeof(levels));
    struct Rsc rsc = {.reg = {[0] = 0x40300, [0xc / 4] = 0x800c8104,
                              [IrqEnable / 4] = 2 | Slot, [(Tcs + Status) / 4] = 1},
                      .mv = {2720, 3400, 1200, 1200, 880, 1, 4, 0}, .on = {1, 1, 0}};
    const struct NezhaCameraRegisterIo io = {&rsc, read_rsc, write_rsc, wait_ms};
    struct NezhaCameraRpmh owner;
    assert(nezha_camera_rpmh_init(&owner, &io, db, sizeof(db)));
    assert(nezha_camera_rpmh_acquire(&owner, NezhaCameraMainBob2, 3296));
    assert(rsc.on[0] == 1 && rsc.mv[0] == 3296 && rsc.votes == 1);
    assert(nezha_camera_rpmh_release(&owner, NezhaCameraMainBob2));
    assert(rsc.on[0] == 1 && rsc.mv[0] == 2720 && rsc.votes == 2);

    assert(nezha_camera_rpmh_acquire(&owner, NezhaCameraMainBob1, 3400));
    assert(nezha_camera_rpmh_release(&owner, NezhaCameraMainBob1));
    assert(rsc.votes == 2);

    assert(nezha_camera_rpmh_acquire(&owner, NezhaCameraMainVio, 1800));
    assert(rsc.on[2] == 1 && rsc.mv[2] == 1800 && rsc.votes == 4);
    assert(nezha_camera_rpmh_release(&owner, NezhaCameraMainVio));
    assert(rsc.on[2] == 0 && rsc.mv[2] == 1200 && rsc.votes == 6);
    assert(rsc.reg[IrqEnable / 4] == (2 | Slot) && !owner.unsettled);

    rsc.mv[0] = 3400;
    assert(!nezha_camera_rpmh_acquire(&owner, NezhaCameraMainBob2, 3296));
    assert(rsc.votes == 6 && owner.status == NezhaCameraRpmhReadback);
    rsc.timeout = true;
    assert(!nezha_camera_rpmh_acquire(&owner, NezhaCameraMainVio, 1800));
    assert(owner.unsettled && owner.status == NezhaCameraRpmhTimeout && rsc.waits == 100);
    assert(!nezha_camera_rpmh_acquire(&owner, NezhaCameraMainVio, 1800));
    assert(rsc.votes == 6 && rsc.waits == 100);

    rsc.timeout = false;
    rsc.reg[(Tcs + Control) / 4] = 0;
    rsc.reg[(Tcs + Status) / 4] = 1;
    rsc.reg[(Tcs + 0x20) / 4] = 0;
    rsc.reg[(Tcs + 0x2c) / 4] = 0;
    assert(nezha_camera_rpmh_init(&owner, &io, db, sizeof(db)));
    assert(nezha_camera_rpmh_init_capture(&owner, db, sizeof(db)));
    /* Either sensor can be the first user, and either can leave first. */
    for (unsigned order=0;order<4;order++) {
        unsigned votes=rsc.votes;
        if (order&1) assert(nz_lens_vote(&owner,NzVio,1800));
        assert(nezha_camera_rpmh_acquire(&owner,NezhaCameraMainVio,1800));
        if (!(order&1)) assert(nz_lens_vote(&owner,NzVio,1800));
        assert(!nz_lens_vote(&owner,NzVio,1700));
        assert(!nezha_camera_rpmh_acquire(&owner,NezhaCameraMainVio,1800));
        assert(rsc.votes==votes+2 && rsc.on[2] && rsc.mv[2]==1800);
        if (order&2) assert(nz_lens_vote(&owner,NzVio,0));
        else assert(nezha_camera_rpmh_release(&owner,NezhaCameraMainVio));
        assert(rsc.on[2] && rsc.mv[2]==1800 && rsc.votes==votes+2);
        if (order&2) assert(nezha_camera_rpmh_release(&owner,NezhaCameraMainVio));
        else assert(nz_lens_vote(&owner,NzVio,0));
        assert(!rsc.on[2] && rsc.mv[2]==1200 && rsc.votes==votes+4);
        assert(!owner.shared_users[NezhaCameraMainVio]);
    }
    puts("PASS main and auxiliary power ownership in all four release orders");
    assert(!nz_rear_phy_get(&owner,4));
    assert(nz_select_phy_supply(&owner,0));
    assert(nezha_camera_rpmh_acquire_phy(&owner,NezhaCameraPhy1p2));
    assert(!nz_rear_phy_get(&owner,3));
    assert(nezha_camera_rpmh_acquire_phy(&owner,NezhaCameraPhy0p9));
    assert(rsc.on[3] && rsc.on[4] && !rsc.on[17]);
    const unsigned primary_votes=rsc.votes;
    assert(!nz_rear_phy_get(&owner,2) && nz_rear_phy_get(&owner,3));
    assert(!nz_rear_phy_get(&owner,4) && !nz_rear_phy_put(&owner,4,true));
    assert(!nezha_camera_rpmh_release_phy(&owner,NezhaCameraPhy1p2));
    assert(nz_rear_phy_put(&owner,3,true) && rsc.votes==primary_votes);
    for (unsigned i=0;i<3;i++) {
        assert(nz_rear_phy_get(&owner,4) && rsc.on[17] && rsc.mv[17]==880);
        assert(!nz_select_phy_supply(&owner,3) && !nz_rear_phy_put(&owner,4,false));
        assert(!nezha_camera_rpmh_release_phy(&owner,NezhaCameraPhy0p9));
        assert(owner.rail[4].address==owner.cphy_address && owner.selected_phy==0);
        assert(nz_rear_phy_put(&owner,4,true) && !rsc.on[17] && rsc.on[3] && rsc.on[4]);
    }
    assert(nezha_camera_rpmh_release_phy(&owner,NezhaCameraPhy0p9));
    assert(nezha_camera_rpmh_release_phy(&owner,NezhaCameraPhy1p2));
    puts("PASS paired PHY votes, distinct D-PHY rail, held C-PHY, no third load and primary-last release");
    assert(nz_select_phy_supply(&owner,2));
    assert(nezha_camera_rpmh_acquire_phy(&owner,NezhaCameraPhy0p9));
    assert(rsc.mv[17]==880 && rsc.on[17] && !rsc.on[4]);
    assert(!nz_select_phy_supply(&owner,3));
    assert(nezha_camera_rpmh_release_phy(&owner,NezhaCameraPhy0p9));
    assert(nz_select_phy_supply(&owner,3));
    assert(!nz_lens_vote(&owner,NzUltraA,2200));
    assert(!nz_resolve_lens_supplies(&owner,db,sizeof(db),NzWide));
    assert(nz_resolve_lens_supplies(&owner,db,sizeof(db),NzFront));
    assert(nz_resolve_lens_supplies(&owner,db,sizeof(db),NzUltra));
    assert(nz_resolve_lens_supplies(&owner,db,sizeof(db),NzTele));
    assert(!nz_lens_vote(&owner,NzUltraD,2200));
    assert(nz_lens_vote(&owner,NzUltraD,1000) && rsc.mv[13]==1000 && rsc.on[13]);
    assert(nz_lens_vote(&owner,NzUltraD,0) && !rsc.on[13]);
    assert(!nz_lens_vote(&owner,NzTeleAf,3300));
    assert(nz_lens_vote(&owner,NzTeleAf,2200));
    assert(!nz_lens_vote(&owner,NzTeleAf,3300));
    assert(nz_lens_vote(&owner,NzTeleAf,2650) && nz_lens_vote(&owner,NzTeleAf,3300));
    assert(rsc.on[16] && rsc.mv[16]==3300);
    assert(nz_lens_vote(&owner,NzTeleAf,0) && !rsc.on[16]);
    assert(nz_lens_vote(&owner,NzTeleMotion,2200) && nz_lens_vote(&owner,NzTeleMotion,2650));
    assert(nz_lens_vote(&owner,NzTeleMotion,0) && !rsc.on[15]);
    /* Reproduce the APPS reply seen on the isolated sensor consumer.
     * Do not infer that a zero reply means that the enable was removed. */
    rsc.zero_readback=true;
    assert(!nz_lens_vote(&owner,NzFrontD,1160));
    assert(nz_lens_vote(&owner,NzFrontD,0) && !rsc.on[10]);
    owner.isolated_sensor_votes=true;
    unsigned votes=rsc.votes;
    assert(nz_lens_vote(&owner,NzFrontD,1160) && rsc.on[10]);
    assert(rsc.votes==votes+2 && owner.rail[5+NzFrontD].readback_unavailable);
    assert(nz_lens_vote(&owner,NzFrontD,0) && !rsc.on[10] && rsc.votes==votes+3);
    assert(nz_lens_vote(&owner,NzUltraA,2200) && rsc.on[12]);
    assert(nz_lens_vote(&owner,NzUltraA,0) && !rsc.on[12]);
    for (unsigned id=NzTeleMotion; id<=NzTeleAf; ++id) {
        unsigned rail=id==NzTeleMotion?15:16;
        unsigned last=id==NzTeleMotion?2800:3300;
        votes=rsc.votes;
        assert(nz_lens_vote(&owner,id,2200) && rsc.on[rail] && rsc.mv[rail]==2200);
        assert(!nz_lens_vote(&owner,id,last) && !nz_lens_vote(&owner,id,2651));
        assert(nz_lens_vote(&owner,id,2650) && rsc.mv[rail]==2650);
        assert(nz_lens_vote(&owner,id,last) && rsc.mv[rail]==last);
        assert(nz_lens_vote(&owner,id,0) && !rsc.on[rail] && rsc.votes==votes+5);
    }
    assert(nz_lens_vote(&owner,NzTeleMotion,2200));
    rsc.zero_readback=false;
    rsc.mv[15]=2260;
    votes=rsc.votes;
    assert(!nz_lens_vote(&owner,NzTeleMotion,2650) && rsc.votes==votes);
    rsc.mv[15]=2200;
    assert(nz_lens_vote(&owner,NzTeleMotion,0) && !rsc.on[15]);
    rsc.zero_readback=false;
    rsc.mv[9]=3100;
    votes=rsc.votes;
    assert(!nz_lens_vote(&owner,NzFrontA,2840) && rsc.votes==votes);
    assert(nz_lens_vote(&owner,NzFrontA,0));
    puts("PASS acknowledged fixed lens votes, off after zero replies, ordered tele ramps and reject mismatched voltage");
    puts("PASS command database resolution, L3D, individual lens votes, ramp and partial release");
}
