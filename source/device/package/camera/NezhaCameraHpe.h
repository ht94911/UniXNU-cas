/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_HPE_H
#define NEZHA_CAMERA_HPE_H
#include "NezhaCameraFrameExposure.h"
#include "NezhaCameraLensBus.h"

static inline bool nz_hpe_set(struct NzLensBus *bus,const struct NezhaCameraOvxControls *v,bool initial)
{
    if (!bus || bus->module!=nz_module(NzTele) || !v || !bus->ops.write || bus->failed ||
        !nz_hpe_valid(v->exposure_lines,v->gain_q8,v->frame_lines)) return false;
    const uint16_t regs[]={0x0340,0x0202,0x0204,0x0702,0x0704,0x020e};
    const uint16_t value[]={NzHpeFll,(uint16_t)v->exposure_lines,(uint16_t)(v->gain_q8>>3),0,0,256};
    /* Only CIT and analog gain can change in a running fixed-rate graph. */
    for (unsigned i=initial?0u:1u;i<(initial?6u:3u);++i) {
        const uint8_t msg[]={(uint8_t)(regs[i]>>8),(uint8_t)regs[i],
            (uint8_t)(value[i]>>8),(uint8_t)value[i]};
        if (!bus->ops.write(bus->ops.ctx,bus->module,msg,sizeof(msg))) return false;
    }
    return true;
}
static inline bool nz_hpe_read(struct NzLensBus *bus,struct NezhaCameraOvxControlReadback *v)
{
    if (!bus || !v || bus->module!=nz_module(NzTele) || bus->failed) return false;
    const uint16_t regs[]={0x0340,0x0202,0x0204,0x020e};
    uint32_t words[4];
    v->bytes_read=0;
    for (unsigned i=0;i<4;i++) {
        uint8_t *octets=v->registers+2*i;
        if (nezha_camera_cci_read(&bus->regs,bus->module->master,bus->module->address,
                regs[i],octets,2,&bus->cci)!=NezhaCciOk) return false;
        words[i]=((uint32_t)octets[0]<<8)|octets[1];
        v->bytes_read+=2;
    }
    if (words[3]!=256 || !nz_hpe_valid(words[1],words[2]<<3,words[0])) return false;
    v->frame_lines=words[0];v->exposure_lines=words[1];
    v->analog_gain_q8=(uint16_t)(words[2]<<3);
    v->digital_gain_q10=words[3]<<2;
    return true;
}
#endif
