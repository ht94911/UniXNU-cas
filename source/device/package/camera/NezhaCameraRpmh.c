/* SPDX-License-Identifier: MIT */
#include "NezhaCameraRpmh.h"

/* The APPS DRV2 configuration is from the stock FDT and the existing touch
 * driver. Request construction is shared with sheng. The read command, reply
 * and VRM field layout follow Linux rpmh-rsc.c and qcom-rpmh-regulator.c. */
enum {
    AppsDrvId = 0x40300, AppsConfig = 0x800c8104u,
    TcsOffset = 0xd00, CameraTcs = 2, TcsBit = 1 << CameraTcs,
    CommandWrite = 1 << 16, CommandAcknowledged = (1 << 16) | (1 << 8),
    VrmVoltage = 0, VrmEnable = 4, VrmMode = 8, VrmVoltageMask = 0x1fff, VrmEnableMask = 1,
    FirstPhy = 3, FirstLens = 5,
};

static const struct {
    const char *name;
    unsigned requested_mv, min_mv, max_mv;
} rail_profile[] = {
    [NezhaCameraMainBob2] = {"B2B_E0", 3296, 2704, 3552},
    [NezhaCameraMainBob1] = {"B1B_E0", 3400, 3400, 3400},
    [NezhaCameraMainVio] = {"L5M_E1", 1800, 1200, 1800},
    [FirstPhy + NezhaCameraPhy1p2] = {"L1D_E0", 1200, 1200, 1256},
    [FirstPhy + NezhaCameraPhy0p9] = {"L3I_E0", 880, 880, 920},
    [FirstLens+NzFrontAf]={"L4N_E1",2840,2840,2840},
    [FirstLens+NzFrontA]={"L6N_E1",2840,2840,2840},
    [FirstLens+NzFrontD]={"L1N_E1",1160,1160,1160},
    [FirstLens+NzUltraAf]={"L3M_E1",3200,3200,3200},
    [FirstLens+NzUltraA]={"L4M_E1",2200,2200,2200},
    [FirstLens+NzUltraD]={"L2M_E1",1000,1000,1000},
    [FirstLens+NzUltraCustom]={"L6M_E1",1800,1800,1800},
    [FirstLens+NzTeleMotion]={"L3N_E1",2800,1800,2800},
    [FirstLens+NzTeleAf]={"L5N_E1",3300,1800,3304},
};
static const char *const arc_name[] = {"mmcx.lvl", "mxc.lvl", "mx.lvl"};

static uint32_t read_rsc(const struct NezhaCameraRpmh *owner, uint32_t offset)
{
    return owner->rsc.read(owner->rsc.context, offset);
}

static bool write_rsc(const struct NezhaCameraRpmh *owner, uint32_t offset, uint32_t value)
{
    if (owner->guard.write != NULL) {
        return owner->guard.write(owner->rsc.context, offset, value);
    }
    owner->rsc.write(owner->rsc.context, offset, value);
    return true;
}

static bool enter(const struct NezhaCameraRpmh *owner)
{
    return owner->guard.enter == NULL || owner->guard.enter(owner->rsc.context);
}

static void leave(const struct NezhaCameraRpmh *owner)
{
    if (owner->guard.leave != NULL) {
        owner->guard.leave(owner->rsc.context);
    }
}

static bool set_irq(const struct NezhaCameraRpmh *owner, bool enabled)
{
    if (owner->guard.irq_enable != NULL) {
        return owner->guard.irq_enable(owner->rsc.context, enabled);
    }
    const uint32_t old = read_rsc(owner, TcsOffset);
    if (old == UINT32_MAX) {
        return false;
    }
    const uint32_t expected = enabled ? old | TcsBit : old & ~(uint32_t)TcsBit;
    return write_rsc(owner, TcsOffset, expected) &&
        ((read_rsc(owner, TcsOffset) ^ expected) & TcsBit) == 0;
}

static bool idle(const struct NezhaCameraRpmh *owner, uint32_t tcs)
{
    const QcomRscLayout *l = &owner->layout;
    return read_rsc(owner, tcs + l->status) == 1 &&
        read_rsc(owner, tcs + l->control) == 0 &&
        read_rsc(owner, tcs + l->cmd_enable) == 0 &&
        read_rsc(owner, tcs + l->wait_for_cmpl) == 0 &&
        (read_rsc(owner, TcsOffset + l->irq_status) & TcsBit) == 0;
}

static bool transact(struct NezhaCameraRpmh *owner, uint32_t address,
                     uint32_t value, uint32_t *reply)
{
    const QcomRscLayout *l = &owner->layout;
    const uint32_t tcs_relative = CameraTcs * l->tcs_stride;
    const uint32_t tcs = TcsOffset + tcs_relative;
    owner->last_address = address;
    owner->last_value = value;
    if (!owner->restoring && owner->before_transaction != NULL &&
        !owner->before_transaction(owner->observer_context, address, value, reply != NULL)) {
        owner->status = NezhaCameraRpmhReadback;
        return false;
    }
    if (owner->unsettled || !enter(owner)) {
        owner->status = NezhaCameraRpmhBusy;
        return false;
    }
    owner->last_irq = read_rsc(owner, TcsOffset + l->irq_status);
    owner->last_tcs_status = read_rsc(owner, tcs + l->status);
    owner->last_command_status = UINT32_MAX;
    owner->last_reply = UINT32_MAX;
    if (!idle(owner, tcs)) {
        leave(owner);
        owner->status = NezhaCameraRpmhBusy;
        return false;
    }

    QcomRpmhWrite writes[9];
    const unsigned count = qcom_rpmh_active_request(l, CameraTcs, &address, &value, 1, writes, 9);
    if (count != 9) {
        leave(owner);
        owner->status = NezhaCameraRpmhInvalid;
        return false;
    }
    const uint32_t irq_enable = read_rsc(owner, TcsOffset);
    if (irq_enable == UINT32_MAX) {
        leave(owner);
        owner->status = NezhaCameraRpmhReadback;
        return false;
    }
    owner->unsettled = true;
    /* Unlike touch's ACK-only poll, this path qualifies completion with
     * the TCS IRQ status. The RSC only publishes that bit when enabled,
     * as in Linux and the existing native audio/baseband owner. */
    if ((irq_enable & TcsBit) == 0 && !set_irq(owner, true)) {
        leave(owner);
        owner->status = NezhaCameraRpmhReadback;
        return false;
    }
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t offset = writes[i].offset;
        uint32_t word = writes[i].value;
        if (reply != NULL) {
            if (offset == tcs_relative + l->cmd_msgid) {
                word &= ~(uint32_t)CommandWrite;
            }
            if (offset == tcs_relative + l->cmd_data) {
                continue;
            }
        }
        if (!write_rsc(owner, TcsOffset + offset, word)) {
            leave(owner);
            owner->status = NezhaCameraRpmhReadback;
            return false;
        }
    }
    leave(owner);

    bool done = false;
    for (unsigned ms = 0; ms <= 100; ++ms) {
        owner->last_irq = read_rsc(owner, TcsOffset + l->irq_status);
        owner->last_tcs_status = read_rsc(owner, tcs + l->status);
        owner->last_command_status = read_rsc(owner, tcs + l->cmd_data + 4);
        if (owner->last_irq != UINT32_MAX && (owner->last_irq & TcsBit) != 0 &&
            owner->last_tcs_status == 1 && owner->last_command_status != UINT32_MAX &&
            (owner->last_command_status & CommandAcknowledged) == CommandAcknowledged) {
            done = true;
            break;
        }
        if (ms != 100) {
            owner->rsc.wait_ms(owner->rsc.context, 1);
        }
    }
    if (!done) {
        if (reply != NULL && owner->last_command_status != UINT32_MAX &&
            (owner->last_command_status & CommandAcknowledged) == CommandAcknowledged) {
            owner->last_reply = read_rsc(owner, tcs + l->cmd_data + 8);
        }
        owner->status = NezhaCameraRpmhTimeout;
        return false;
    }

    if (!enter(owner)) {
        owner->status = NezhaCameraRpmhBusy;
        return false;
    }
    const uint32_t command_status = read_rsc(owner, tcs + l->cmd_data + 4);
    owner->last_command_status = command_status;
    const bool acknowledged = command_status != UINT32_MAX &&
        (command_status & CommandAcknowledged) == CommandAcknowledged;
    if (reply != NULL && acknowledged) {
        *reply = read_rsc(owner, tcs + l->cmd_data + 8);
        owner->last_reply = *reply;
    }
    const unsigned finish_count = qcom_rpmh_finish(l, CameraTcs, writes, 9);
    bool restored = finish_count != 0;
    for (unsigned i = 0; restored && i < finish_count; ++i) {
        restored = write_rsc(owner, TcsOffset + writes[i].offset, writes[i].value);
    }
    restored = restored && write_rsc(owner, tcs + l->wait_for_cmpl, 0) &&
        ((irq_enable & TcsBit) != 0 || set_irq(owner, false));
    owner->unsettled = !restored || !idle(owner, tcs) ||
        ((read_rsc(owner, TcsOffset) ^ irq_enable) & TcsBit) != 0;
    leave(owner);
    const bool ok = !owner->unsettled && acknowledged && (reply == NULL || *reply != UINT32_MAX);
    owner->status = ok ? NezhaCameraRpmhOk : NezhaCameraRpmhReadback;
    if (ok && reply == NULL && owner->vote_acknowledged != NULL) {
        owner->vote_acknowledged(owner->observer_context, address, value, command_status);
    }
    return ok;
}

bool nezha_camera_rpmh_init(struct NezhaCameraRpmh *owner,
    const struct NezhaCameraRegisterIo *rsc, const uint8_t *db, size_t db_bytes)
{
    return nezha_camera_rpmh_init_guarded(owner, rsc, NULL, db, db_bytes);
}

bool nezha_camera_rpmh_init_guarded(struct NezhaCameraRpmh *owner,
    const struct NezhaCameraRegisterIo *rsc, const struct NezhaCameraRpmhGuard *guard,
    const uint8_t *db, size_t db_bytes)
{
    if (owner == NULL || rsc == NULL || rsc->read == NULL || rsc->wait_ms == NULL ||
        (guard == NULL && rsc->write == NULL) ||
        (guard != NULL && (guard->enter == NULL || guard->leave == NULL || guard->write == NULL ||
                          guard->irq_enable == NULL)) ||
        rsc->read(rsc->context, 0) != AppsDrvId || rsc->read(rsc->context, 0xc) != AppsConfig) {
        return false;
    }
    struct NezhaCameraRpmh init = {.rsc = *rsc, .layout = qcom_rsc_layout(AppsDrvId)};
    if (guard != NULL) {
        init.guard = *guard;
    }
    for (unsigned i = 0; i < 3; ++i) {
        QcomRpmhResource resource;
        if (qcom_cmd_db_find(db, db_bytes, rail_profile[i].name, &resource) != QcomRpmhOk ||
            (resource.address & 0xffff000fu) != 0x40000u) {
            return false;
        }
        for (unsigned j = 0; j < i; ++j) {
            if (init.rail[j].address == resource.address) {
                return false;
            }
        }
        init.rail[i].address = resource.address;
    }
    *owner = init;
    return true;
}

static bool read_rail(struct NezhaCameraRpmh *owner, struct NezhaCameraVrmState *rail)
{
    uint32_t voltage, enable;
    if (!transact(owner, rail->address + VrmVoltage, 0, &voltage) ||
        !transact(owner, rail->address + VrmEnable, 0, &enable)) {
        return false;
    }
    rail->observed_mv = voltage & VrmVoltageMask;
    rail->observed_on = (enable & VrmEnableMask) != 0;
    return true;
}

static bool acquire_vrm(struct NezhaCameraRpmh *owner, unsigned index, unsigned millivolts)
{
    struct NezhaCameraVrmState *rail = &owner->rail[index];
    if (rail->voltage_changed || rail->enable_changed || !read_rail(owner, rail)) {
        return false;
    }
    rail->original_on = rail->observed_on;
    rail->original_mv = rail->observed_mv;
    rail->readback_unavailable = false;
    const bool original_in_range = rail->original_mv >= rail_profile[index].min_mv &&
        rail->original_mv <= rail_profile[index].max_mv;
    if ((!original_in_range && (rail->original_on || rail->original_mv != 0)) ||
        (rail->original_on && rail->original_mv > millivolts)) {
        owner->status = NezhaCameraRpmhReadback;
        return false;
    }

    if (rail->original_mv != millivolts) {
        rail->voltage_changed = true;
        if (!transact(owner, rail->address + VrmVoltage, millivolts, NULL)) {
            return false;
        }
    }
    if (!rail->original_on) {
        rail->enable_changed = true;
        if (!transact(owner, rail->address + VrmEnable, 1, NULL)) {
            return false;
        }
    }
    if (rail->voltage_changed || rail->enable_changed) {
        /* The camera supplies on the measured board share the APPS
         * TCS with the main sensor. Require acknowledged voltage and
         * enable writes before considering an all-zero reply unavailable.
         * The actuator sequence also checks every step against its own
         * last acknowledged setpoint. Never treat mixed replies as zero. */
        const bool lens=index>=FirstLens+NzFrontAf && index<=FirstLens+NzTeleAf &&
            index!=FirstLens+NzTeleLdo;
        const bool isolated=owner->isolated_sensor_votes && (index<FirstPhy || lens);
        if (isolated) {
            owner->rsc.wait_ms(owner->rsc.context, 2);
        }
        if (!read_rail(owner, rail)) return false;
        if (isolated && rail->voltage_changed && rail->enable_changed &&
            rail->original_mv == 0 && !rail->original_on && rail->observed_mv == 0 && !rail->observed_on) {
            /* The 009 hardware completed both writes and returned zero
             * for both reads. The ACKs grant this temporary APPS vote;
             * the sensor ID must still match over CCI or GENI. */
            rail->readback_unavailable = true;
            return true;
        }
    }
    if (!rail->observed_on || rail->observed_mv != millivolts) {
        owner->status = NezhaCameraRpmhReadback;
        return false;
    }
    return true;
}

static bool release_vrm(struct NezhaCameraRpmh *owner, unsigned index)
{
    struct NezhaCameraVrmState *rail = &owner->rail[index];
    if (!rail->voltage_changed && !rail->enable_changed) {
        return true;
    }
    if (!read_rail(owner, rail)) {
        return false;
    }
    const unsigned target = index>=FirstLens ? owner->lens_mv[index-FirstLens] :
        rail_profile[index].requested_mv;
    if ((rail->observed_mv != rail->original_mv && rail->observed_mv != target) ||
        (!rail->enable_changed && rail->observed_on != rail->original_on)) {
        owner->status = NezhaCameraRpmhReadback;
        return false;
    }

    /* A zero reply after an acknowledged enable can be an unsupported
     * readback, not proof that our APPS vote has already been removed. */
    if (rail->enable_changed &&
        !transact(owner, rail->address + VrmEnable, 0, NULL)) {
        return false;
    }
    /* An inherited zero is the absent setpoint of a disabled regulator. */
    if (rail->voltage_changed && rail->original_mv != 0 && rail->observed_mv != rail->original_mv &&
        !transact(owner, rail->address + VrmVoltage, rail->original_mv, NULL)) {
        return false;
    }
    if (!read_rail(owner, rail)) {
        return false;
    }
    if (rail->observed_on != rail->original_on ||
        (rail->original_mv != 0 && rail->observed_mv != rail->original_mv)) {
        owner->status = NezhaCameraRpmhReadback;
        return false;
    }
    rail->voltage_changed = false;
    rail->enable_changed = false;
    return true;
}

/* Called by the serialized power owner, never from an interrupt. Keep
 * the first snapshot until the last consumer releases its vote. Failed
 * first acquisitions are not shareable, but still need owner rollback. */
enum { NzPinClient=1, NzLensClient=2 };
static bool shared_vote(struct NezhaCameraRpmh *o,enum NezhaCameraMainRail rail,
    unsigned client,unsigned mv)
{
    if (!o || (unsigned)rail>=FirstPhy || o->unsettled ||
        (client!=NzPinClient && client!=NzLensClient)) return false;
    uint8_t users=o->shared_users[rail];
    if (mv) {
        if (mv!=rail_profile[rail].requested_mv || o->shared_failed[rail] || (users&client))
            return false;
        if (!users && !acquire_vrm(o,rail,mv)) {
            if (o->rail[rail].voltage_changed || o->rail[rail].enable_changed) {
                o->shared_failed[rail]=client;
                o->shared_users[rail]=client;
            }
            return false;
        }
        o->shared_users[rail]=(uint8_t)(users|client);
        return true;
    }
    if (!(users&client)) return true; /* harmless unwind after early failure */
    if (users==client) {
        o->restoring=true;
        const bool ok=release_vrm(o,rail);
        o->restoring=false;
        if (!ok) {
            o->shared_failed[rail]=client;
            return false;
        }
        o->shared_failed[rail]=0;
    }
    o->shared_users[rail]=(uint8_t)(users&~client);
    return true;
}
bool nezha_camera_rpmh_acquire(void *context, enum NezhaCameraMainRail rail, unsigned millivolts)
{
    return millivolts && shared_vote(context,rail,NzPinClient,millivolts);
}
bool nezha_camera_rpmh_release(void *context, enum NezhaCameraMainRail rail)
{
    return shared_vote(context,rail,NzPinClient,0);
}

bool nezha_camera_rpmh_init_capture(struct NezhaCameraRpmh *owner,
    const uint8_t *db, size_t db_bytes)
{
    if (owner == NULL || owner->rsc.read == NULL || owner->capture_resources || owner->unsettled) {
        return false;
    }
    for (unsigned i = FirstPhy; i < FirstLens; ++i) {
        QcomRpmhResource resource;
        if (qcom_cmd_db_find(db, db_bytes, rail_profile[i].name, &resource) != QcomRpmhOk ||
            (resource.address & 0xffff000fu) != 0x40000u) {
            return false;
        }
        for (unsigned j = 0; j < i; ++j) {
            if (owner->rail[j].address == resource.address) {
                return false;
            }
        }
        owner->rail[i].address = resource.address;
    }
    for (unsigned i = 0; i < 3; ++i) {
        QcomRpmhResource resource;
        if (qcom_cmd_db_find(db, db_bytes, arc_name[i], &resource) != QcomRpmhOk ||
            (resource.address & 0xffff0003u) != 0x30000u || resource.level_count < 2 ||
            resource.levels[0] != 0) {
            return false;
        }
        for (unsigned j = 1; j < resource.level_count; ++j) {
            if (resource.levels[j] < resource.levels[j - 1]) {
                return false;
            }
        }
        for (unsigned j = 0; j < i; ++j) {
            if (owner->arc[j].resource.address == resource.address) {
                return false;
            }
        }
        owner->arc[i].resource = resource;
    }
    owner->cphy_address=owner->rail[FirstPhy+NezhaCameraPhy0p9].address;
    QcomRpmhResource dphy;
    if (qcom_cmd_db_find(db,db_bytes,"L3D_E0",&dphy)==QcomRpmhOk &&
        (dphy.address & 0xffff000fu)==0x40000u) {
        bool unique=true;
        for (unsigned j=0;j<5;++j)
            if (owner->rail[j].address==dphy.address) unique=false;
        if (unique) owner->dphy_address=dphy.address;
    }
    owner->capture_resources = true;
    return true;
}

/* Resolve only the selected physical module, before touching its pins.
 * A device lacking any secondary supplies can still use the main camera. */
bool nz_resolve_lens_supplies(struct NezhaCameraRpmh *o,const uint8_t *db,size_t n,enum NzLens lens)
{
    if (!o || !db || !o->capture_resources || o->unsettled ||
        (lens!=NzFront && lens!=NzUltra && lens!=NzTele)) return false;
    const unsigned first=lens==NzFront?NzFrontAf:lens==NzUltra?NzUltraAf:NzTeleMotion;
    const unsigned last=lens==NzFront?NzFrontD:lens==NzUltra?NzUltraCustom:NzTeleAf;
    uint32_t addr[NzSupplies]={0};
    for (unsigned i=first;i<=last;++i) {
        QcomRpmhResource res;
        unsigned slot=FirstLens+i;
        if (o->lens_mv[i] || o->rail[slot].voltage_changed || o->rail[slot].enable_changed ||
            qcom_cmd_db_find(db,n,rail_profile[slot].name,&res)!=QcomRpmhOk ||
            (res.address&0xffff000fu)!=0x40000u || res.address==o->dphy_address ||
            res.address==o->cphy_address) return false;
        for (unsigned j=0;j<FirstLens+NzSupplies;++j)
            if (j!=slot && o->rail[j].address==res.address) return false;
        for (unsigned j=first;j<i;++j) if (addr[j]==res.address) return false;
        addr[i]=res.address;
    }
    for (unsigned i=first;i<=last;++i) o->rail[FirstLens+i].address=addr[i];
    return true;
}
bool nz_lens_vote(struct NezhaCameraRpmh *o,enum NzSupply id,unsigned mv)
{
    if (!o || !o->capture_resources || o->unsettled || (unsigned)id>=NzSupplies || id==NzTeleLdo)
        return false;
    if (id<=NzVio) {
        enum NezhaCameraMainRail rail=id==NzBob1?NezhaCameraMainBob1:
            id==NzBob2?NezhaCameraMainBob2:NezhaCameraMainVio;
        return shared_vote(o,rail,NzLensClient,mv);
    }
    unsigned index=FirstLens+(unsigned)id;
    struct NezhaCameraVrmState *r=&o->rail[index];
    if (!r->address) return false;
    if (!mv) {
        o->restoring=true;
        bool ok=release_vrm(o,index);
        o->restoring=false;
        if (ok) o->lens_mv[id]=0;
        return ok;
    }
    bool ramp=id==NzTeleMotion || id==NzTeleAf;
    unsigned old=o->lens_mv[id];
    unsigned next=ramp?(old==0?2200u:old==2200?2650u:old==2650?rail_profile[index].requested_mv:0u):
        (old?0u:rail_profile[index].requested_mv);
    if (mv!=next) return false;
    if (!old) {
        o->lens_mv[id]=mv;
        return acquire_vrm(o,index,mv);
    }
    if (!read_rail(o,r) || r->original_on) return false;
    const bool unavailable=o->isolated_sensor_votes && r->readback_unavailable &&
        r->voltage_changed && r->enable_changed && !r->original_mv &&
        !r->observed_on && !r->observed_mv;
    if (!unavailable && (!r->observed_on || r->observed_mv!=old)) return false;
    r->voltage_changed=true;
    if (!transact(o,r->address+VrmVoltage,mv,NULL)) return false;
    o->lens_mv[id]=mv;
    if (!read_rail(o,r)) return false;
    if (unavailable && !r->observed_on && !r->observed_mv) return true;
    if (!r->observed_on || r->observed_mv!=mv) return false;
    r->readback_unavailable=false;
    return true;
}

bool nz_select_phy_supply(struct NezhaCameraRpmh *owner,unsigned phy)
{
    if (!owner || owner->sibling_phy || !owner->capture_resources || owner->unsettled ||
        (phy!=0 && phy!=2 && phy!=3 && phy!=4)) return false;
    struct NezhaCameraPhyRequest *r=&owner->phy[NezhaCameraPhy0p9];
    const bool dphy=phy==2 || phy==4;
    const uint32_t addr=dphy?owner->dphy_address:owner->cphy_address;
    if (!addr || r->voltage_changed || r->mode_changed || r->enable_changed) return false;
    if (addr!=owner->rail[FirstPhy+NezhaCameraPhy0p9].address) {
        if (r->enabled) return false;
        /* Disabled rail's retained 880mV shadow is local to that rail.
         * Do not skip programming the newly selected regulator. */
        *r=(struct NezhaCameraPhyRequest){0};
        owner->rail[FirstPhy+NezhaCameraPhy0p9].address=addr;
    }
    owner->selected_phy=phy;
    return true;
}

static bool request_phy(struct NezhaCameraRpmh *owner,enum NezhaCameraPhyRail rail,
    struct NezhaCameraPhyRequest *req,uint32_t address,bool dphy)
{
    const unsigned index=FirstPhy+(unsigned)rail;
    /* Actual csiphy0 DT loads: L1D 14660uA, L3I 151020uA. The stock
     * pmic7-ldo mode table maps DT2/DT3 to VRM4/VRM5, with 30000uA
     * threshold. Set mode and voltage before enable, as stock reorder. */
    unsigned mode = rail == NezhaCameraPhy1p2 ? 4u : 5u;
    unsigned millivolts = rail_profile[index].requested_mv;
    if (rail==NezhaCameraPhy0p9 && dphy &&
        req->millivolts>912) return false;
    if (req->voltage_changed || req->mode_changed || req->enable_changed ||
        (req->millivolts && (req->millivolts < rail_profile[index].min_mv ||
                            req->millivolts > rail_profile[index].max_mv))) {
        owner->status = NezhaCameraRpmhReadback;
        return false;
    }
    req->original_mv = req->millivolts;
    req->original_mode = req->mode;
    req->original_on = req->enabled;
    if (req->enabled && req->millivolts > millivolts) millivolts = req->millivolts;
    if (req->enabled && req->mode > mode) mode = req->mode;
    /* Same-module rpmh-regulator.ko getters read req+0x15c/0x160.
     * camera014's zero RSC response after ACK is not this request. Keep
     * a partially submitted request owned until its teardown ACKs. */
    if (req->mode != mode) {
        req->mode_changed = true;
        if (!transact(owner, address + VrmMode, mode, NULL)) return false;
        req->mode = mode;
    }
    if (req->millivolts != millivolts) {
        req->voltage_changed = true;
        if (!transact(owner, address + VrmVoltage, millivolts, NULL)) return false;
        req->millivolts = millivolts;
    }
    if (!req->enabled) {
        req->enable_changed = true;
        if (!transact(owner, address + VrmEnable, 1, NULL)) return false;
        req->enabled = true;
    }
    owner->status = NezhaCameraRpmhOk;
    return true;
}

static bool restore_phy(struct NezhaCameraRpmh *owner,struct NezhaCameraPhyRequest *req,uint32_t address)
{
    if (!req->voltage_changed && !req->mode_changed && !req->enable_changed) return true;
    if (owner->unsettled) return false;
    /* Disable first. A disabled stock VRM retains its programmed mode
     * and voltage; absent original setpoints are not zero-voltage writes. */
    if (req->enable_changed) {
        if (!transact(owner, address + VrmEnable, req->original_on ? 1u : 0u, NULL)) return false;
        req->enabled = req->original_on;
    }
    if (req->voltage_changed && req->original_mv && req->millivolts != req->original_mv) {
        if (!transact(owner, address + VrmVoltage, req->original_mv, NULL)) return false;
        req->millivolts = req->original_mv;
    }
    if (req->mode_changed && req->original_mode && req->mode != req->original_mode) {
        if (!transact(owner, address + VrmMode, req->original_mode, NULL)) return false;
        req->mode = req->original_mode;
    }
    req->voltage_changed = req->mode_changed = req->enable_changed = false;
    owner->status = NezhaCameraRpmhOk;
    return true;
}

bool nezha_camera_rpmh_acquire_phy(struct NezhaCameraRpmh *owner,enum NezhaCameraPhyRail rail)
{
    if (!owner || !owner->capture_resources || owner->sibling_phy || (unsigned)rail>=2 ||
        owner->unsettled) return false;
    return request_phy(owner,rail,&owner->phy[rail],owner->rail[FirstPhy+(unsigned)rail].address,
        owner->selected_phy==2 || owner->selected_phy==4);
}

bool nezha_camera_rpmh_release_phy(struct NezhaCameraRpmh *owner,enum NezhaCameraPhyRail rail)
{
    if (!owner || !owner->capture_resources || owner->sibling_phy || (unsigned)rail>=2) return false;
    return restore_phy(owner,&owner->phy[rail],owner->rail[FirstPhy+(unsigned)rail].address);
}

bool nz_rear_phy_get(struct NezhaCameraRpmh *o,unsigned phy)
{
    /* Each 1.2 V consumer requests 14660 uA in the live DT. The pair
     * remains below 30000 uA. A third would require a new mode vote. */
    if (!o || !o->capture_resources || o->unsettled || o->selected_phy || o->sibling_phy ||
        o->sibling_ready || (phy!=3 && phy!=4) || !o->cphy_address ||
        o->rail[FirstPhy+NezhaCameraPhy0p9].address!=o->cphy_address ||
        !o->phy[0].enabled || o->phy[0].millivolts<1200 || o->phy[0].millivolts>1256 ||
        o->phy[0].mode<4 || !o->phy[1].enabled || o->phy[1].millivolts<880 ||
        o->phy[1].millivolts>920 || o->phy[1].mode<5) return false;
    if (phy==4 && (!o->dphy_address || o->dphy_address==o->cphy_address ||
        o->dphy_address==o->rail[FirstPhy].address || o->sibling_dphy.millivolts>912)) return false;
    /* A partial request still owns its lease. Do not change either
     * primary address or reuse L3I's software shadow for L3D. */
    o->sibling_phy=phy;
    if (phy==4 && !request_phy(o,NezhaCameraPhy0p9,&o->sibling_dphy,o->dphy_address,true)) return false;
    o->sibling_ready=true;
    return true;
}

bool nz_rear_phy_put(struct NezhaCameraRpmh *o,unsigned phy,bool stopped)
{
    if (!o || !stopped || o->unsettled || (phy!=3 && phy!=4) || o->sibling_phy!=phy) return false;
    o->sibling_ready=false;
    if (phy==4 && !restore_phy(o,&o->sibling_dphy,o->dphy_address)) return false;
    o->sibling_phy=0;
    return true;
}

bool nezha_camera_rpmh_preserve_boot_arc(struct NezhaCameraRpmh *owner,
    enum NezhaCameraArcRail rail, unsigned level)
{
    if (!owner || !owner->capture_resources || (unsigned)rail >= 3 || !level || owner->unsettled)
        return false;
    struct NezhaCameraArcState *arc = &owner->arc[rail];
    uint32_t index;
    if (arc->changed || arc->current_index ||
        qcom_rpmh_level_index(&arc->resource, level, &index) != QcomRpmhOk ||
        arc->resource.levels[index] != level) {
        owner->status = NezhaCameraRpmhInvalid;
        return false;
    }
    if (!transact(owner, arc->resource.address, index, NULL)) return false;
    arc->original_index = arc->current_index = index;
    return true;
}

bool nezha_camera_rpmh_acquire_arc(struct NezhaCameraRpmh *owner,
    enum NezhaCameraArcRail rail, unsigned level)
{
    if (owner == NULL || !owner->capture_resources || (unsigned)rail >= 3 || level == 0) {
        return false;
    }
    struct NezhaCameraArcState *arc = &owner->arc[rail];
    uint32_t index;
    if (qcom_rpmh_level_index(&arc->resource, level, &index) != QcomRpmhOk ||
        arc->resource.levels[index] < level) {
        owner->status = NezhaCameraRpmhInvalid;
        return false;
    }
    if (arc->changed || arc->current_index >= arc->resource.level_count) {
        return false;
    }
    arc->original_index = arc->current_index;
    arc->requested_index = index;
    if (arc->resource.levels[arc->current_index] >= level) {
        return true;
    }
    arc->changed = true;
    /* Stock OnePlus SM8850 fc30e54174d2 rpmh-regulator.c functions
     * rpmh_regulator_arc_get_voltage_sel / send_aggregate_requests cache
     * the APPS request and wait for
     * an ACK when raising it. The raw read response is not that getter:
     * camera013 read zero after a fully acknowledged index3 request.
     * Linux rpmhpd_send_corner likewise uses ACK plus active_corner.
     * A native integration seeds this request from the shared boot proxy
     * before capture. Camera votes must not lower that inherited APPS
     * request; a different TCS is not a different remote ARC master. */
    if (!transact(owner, arc->resource.address, index, NULL)) {
        return false;
    }
    arc->current_index = index;
    return true;
}

bool nezha_camera_rpmh_release_arc(struct NezhaCameraRpmh *owner, enum NezhaCameraArcRail rail)
{
    if (owner == NULL || !owner->capture_resources || (unsigned)rail >= 3) {
        return false;
    }
    struct NezhaCameraArcState *arc = &owner->arc[rail];
    if (!arc->changed) {
        return true;
    }
    if (arc->current_index != arc->original_index && arc->current_index != arc->requested_index) {
        owner->status = NezhaCameraRpmhReadback;
        return false;
    }
    /* A partial or rejected transaction retains changed until the
     * original request has received its own completion ACK. */
    if (!transact(owner, arc->resource.address, arc->original_index, NULL)) {
        return false;
    }
    arc->current_index = arc->original_index;
    arc->changed = false;
    return true;
}
