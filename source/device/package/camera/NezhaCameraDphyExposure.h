/* SPDX-License-Identifier: MIT
 * OV50M and JN5 mode 1. No user-selected register addresses. Values from
 * the board modules and CamX CalculateExposure/FillExposureSettings.
 * Both use a conservative 64 line guard and at most 16x analog gain.
 */
#ifndef NEZHA_CAMERA_DPHY_EXPOSURE_H
#define NEZHA_CAMERA_DPHY_EXPOSURE_H
#include "NezhaCameraFrameExposure.h"
#include "NezhaCameraLens.h"
enum { NzFrontFll=5006, NzUltraFll=5588, NzAuxMargin=64, NzAuxGainLimit=4096 };
static inline unsigned nz_dphy_fll(enum NzLens lens)
{
    return lens==NzFront?NzFrontFll:lens==NzUltra?NzUltraFll:0;
}
static inline bool nz_dphy_valid_controls(enum NzLens lens,unsigned lines,unsigned gain,unsigned frame)
{
    return frame && frame==nz_dphy_fll(lens) && lines>=4 && lines<=frame-NzAuxMargin &&
        gain>=256 && gain<=NzAuxGainLimit && !(gain&7u);
}
static inline bool nz_dphy_frame(enum NzLens lens,struct hakios_camera_frame *f,
    const struct NezhaCameraOvxControlReadback *c,uint32_t after,uint32_t seq)
{
    if (!c || !f || !after || seq<after || seq-after<3 ||
        c->bytes_read!=(lens==NzFront?11u:8u) || c->digital_gain_q10!=1024 ||
        !nz_dphy_valid_controls(lens,c->exposure_lines,c->analog_gain_q8,c->frame_lines)) return false;
    f->exposure_lines=c->exposure_lines;
    f->line_ns=lens==NzFront?6648:5955;
    f->gain=c->analog_gain_q8;
    f->gain_unity=256;
    f->gain_max=NzAuxGainLimit;
    f->frame_lines=f->frame_lines_min=f->frame_lines_max=c->frame_lines;
    f->margin=NzAuxMargin;
    return true;
}
static inline bool nz_dphy_reg(const struct NzSensorBus *io,const struct NzModule *m,
    unsigned reg,unsigned value)
{
    const uint8_t data[]={(uint8_t)(reg>>8),(uint8_t)reg,(uint8_t)(value>>8),(uint8_t)value};
    if (m->lens==NzUltra) return io->write(io->ctx,m,data,4);
    const uint8_t octet[]={data[0],data[1],data[3]};
    return io->write(io->ctx,m,octet,3);
}
static inline bool nz_dphy_expose(const struct NzSensorBus *io,const struct NzModule *m,
    const struct NezhaCameraOvxControls *v,bool initial)
{
    if (!io || !io->write || !m || !v ||
        !nz_dphy_valid_controls(m->lens,v->exposure_lines,v->gain_q8,v->frame_lines)) return false;
    unsigned lines=v->exposure_lines,gain=v->gain_q8,fll=v->frame_lines;
    if (m->lens==NzFront) {
        /* Open and launch group 1 only for changes during streaming. */
        if (!initial && !nz_dphy_reg(io,m,0x3208,1)) return false;
        if (initial && (!nz_dphy_reg(io,m,0x3840,0) || !nz_dphy_reg(io,m,0x380e,fll>>8) ||
            !nz_dphy_reg(io,m,0x380f,fll))) return false;
        if (!nz_dphy_reg(io,m,0x3500,0) || !nz_dphy_reg(io,m,0x3501,lines>>8) ||
            !nz_dphy_reg(io,m,0x3502,lines) || !nz_dphy_reg(io,m,0x3508,gain>>8) ||
            !nz_dphy_reg(io,m,0x3509,gain)) return false;
        if (initial) return nz_dphy_reg(io,m,0x350a,1) && nz_dphy_reg(io,m,0x350b,0) && nz_dphy_reg(io,m,0x350c,0);
        return nz_dphy_reg(io,m,0x3208,17) && nz_dphy_reg(io,m,0x3208,161);
    }
    if (!nz_dphy_reg(io,m,0xfcfc,0x4000)) return false;
    if (initial) {
        if (!nz_dphy_reg(io,m,0x0340,fll) || !nz_dphy_reg(io,m,0x0702,0) ||
            !nz_dphy_reg(io,m,0x0704,0)) return false;
    } else if (!nz_dphy_reg(io,m,0x0104,0x0101)) return false;
    if (!nz_dphy_reg(io,m,0x0202,lines) || !nz_dphy_reg(io,m,0x0204,gain>>3)) return false;
    return initial?nz_dphy_reg(io,m,0x020e,256):nz_dphy_reg(io,m,0x0104,1);
}
#endif
