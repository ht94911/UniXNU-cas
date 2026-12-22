/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_REAR_CONTROLS_H
#define NEZHA_CAMERA_REAR_CONTROLS_H
#include "NezhaCameraRearSession.h"
#include "NezhaCameraHpe.h"
#include "NezhaCameraDphyExposure.h"

/* The primary stays on CCI0/M1. Its peer uses either CCI0/M0 or
 * the separate JN5 control bus. Never write exposure on an AF slave. */
struct NzRearControlPorts {
    struct NzRearControlIo io;
    const struct NezhaCameraRegisterIo *wide;
    struct NzLensBus *peer;
    struct NezhaCameraOvxControlResult primary_result;
    struct NezhaCameraCciObservation observation;
    bool failed;
};
static inline bool nz_pair_control_port(const struct NzRearControlPorts *p,unsigned slot,enum NzLens lens)
{
    if (!p || p->failed || !p->wide || !p->peer || !p->peer->module || slot>1) return false;
    if (!slot) return lens==NzWide && !p->observation.needs_recovery &&
        !p->primary_result.transfer.needs_recovery && !p->primary_result.group_may_be_held;
    return (lens==NzTele || lens==NzUltra) && p->peer->module==nz_module(lens) &&
        !p->peer->failed && !p->peer->cci.needs_recovery;
}
static inline bool nz_pair_apply(void *context,unsigned slot,enum NzLens lens,
    const struct NezhaCameraOvxControls *value)
{
    struct NzRearControlPorts *p=(struct NzRearControlPorts *)context;
    if (!value || !nz_pair_control_port(p,slot,lens)) return false;
    bool ok;
    if (!slot) {
        struct NezhaCameraOvxControlPlan q;
        if (!nezha_camera_ovx10500u_control_plan(value,&q) || q.analog_gain_q8!=value->gain_q8 ||
            q.frame_lines!=value->frame_lines || q.exposure_lines!=value->exposure_lines) return false;
        ok=nezha_camera_ovx10500u_apply_controls(p->wide,value,&p->primary_result)==NezhaCciOk;
    } else if (lens==NzTele) ok=nz_hpe_set(p->peer,value,false);
    else ok=nz_dphy_expose(&p->peer->ops,p->peer->module,value,false);
    if (!ok) p->failed=true;
    return ok;
}
static inline bool nz_pair_read(void *context,unsigned slot,enum NzLens lens,
    struct NezhaCameraOvxControlReadback *v)
{
    struct NzRearControlPorts *p=(struct NzRearControlPorts *)context;
    if (!v || !nz_pair_control_port(p,slot,lens)) return false;
    bool ok;
    if (!slot) {
        ok=nezha_camera_ovx10500u_read_controls(p->wide,v)==NezhaCciOk;
        p->observation=v->transfer;
    } else if (lens==NzTele) ok=nz_hpe_read(p->peer,v);
    else ok=nz_lens_read_ae(p->peer,v);
    if (!ok) p->failed=true;
    return ok;
}
static inline bool nz_pair_control_bind(struct NzRearSession *session,struct NzRearControlPorts *p,
    const struct NezhaCameraRegisterIo *wide,struct NzLensBus *peer)
{
    if (!session || !session->bound || !p || p->failed || p->wide || p->peer || !wide || !peer ||
        !session->delivery.source[0].io || !session->delivery.source[1].io ||
        session->delivery.source[0].io->cci!=wide ||
        session->delivery.source[1].io->secondary_bus!=&peer->ops ||
        peer->module!=nz_module(session->paths.paths[1].lens)) return false;
    p->io=(struct NzRearControlIo){p,nz_pair_apply,nz_pair_read};
    if (!nz_rear_use_controls(session,&p->io)) return false;
    p->wide=wide;p->peer=peer;
    return true;
}
#endif
