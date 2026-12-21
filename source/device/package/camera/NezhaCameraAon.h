/* SPDX-License-Identifier: MIT
 * camera.ko aon_cam_select_params_2_4_0, Qualcomm cam_csiphy_core.c
 * and the nezha DT: Ultra/PHY4 is AON0, Front/PHY2 is AON1. */
#ifndef NEZHA_CAMERA_AON_H
#define NEZHA_CAMERA_AON_H
#include "NezhaCameraRegisterIo.h"
#include <stdbool.h>
struct NzAonSelection {
    uint32_t offset,original;
    bool changed;
};
enum { NzAonSelectMask=0x101 };
static inline unsigned nz_receiver_floor(unsigned phy)
{
    /* get_clk_voting_dynamic: D-PHY requires strictly more than
     * data_rate/8. Retain the existing main and tele requests. */
    return phy==2?312500001u:phy==4?312000001u:266666667u;
}
static inline bool nz_main_path_select(const struct NezhaCameraRegisterIo *io,
    struct NzAonSelection *s,unsigned phy)
{
    if (!io || !io->read || !io->write || !s || s->offset || s->changed ||
        (phy!=2 && phy!=4)) return false;
    uint32_t off=phy==4?0x1e0u:0x1e4u;
    uint32_t value=io->read(io->context,off);
    if (value==UINT32_MAX) return false;
    s->offset=off;
    s->original=value&NzAonSelectMask;
    if (!s->original) return true;
    s->changed=true;
    io->write(io->context,off,value&~(uint32_t)NzAonSelectMask);
    return !(io->read(io->context,off)&NzAonSelectMask);
}
static inline bool nz_main_path_release(const struct NezhaCameraRegisterIo *io,
    struct NzAonSelection *s)
{
    if (!s || !io || !io->read || !io->write) return false;
    if (!s->changed) return true;
    if (s->offset!=0x1e0 && s->offset!=0x1e4) return false;
    uint32_t value=io->read(io->context,s->offset);
    if (value==UINT32_MAX || ((value&NzAonSelectMask) && (value&NzAonSelectMask)!=s->original))
        return false;
    if (!(value&NzAonSelectMask)) io->write(io->context,s->offset,value|s->original);
    value=io->read(io->context,s->offset);
    if (value==UINT32_MAX || (value&NzAonSelectMask)!=s->original) return false;
    s->changed=false;
    return true;
}
#endif
