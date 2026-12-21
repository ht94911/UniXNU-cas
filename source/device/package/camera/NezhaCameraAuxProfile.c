/* SPDX-License-Identifier: MIT */
#include "NezhaCameraAuxProfile.h"
static uint32_t get32(const uint8_t *p)
{
    return p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);
}
const uint8_t *nz_aux_slot(enum NzLens lens)
{
    switch (lens) {
    case NzFront:return nz_aux_slots;
    case NzUltra:return nz_aux_slots+NzAuxSlotBytes;
    case NzTele:return nz_aux_slots+2*NzAuxSlotBytes;
    default:return NULL;
    }
}
/* NZP1. Local packaging verifies the source module, kernel and complete slot
 * SHA. The runtime rejects malformed layouts before touching any register. */
bool nz_aux_open(struct NzAuxProfile *out,enum NzLens lens,const uint8_t *data,
    size_t n,unsigned variant)
{
    const struct NzModule *m=nz_module(lens);
    if (!out || !m || lens==NzWide || !data || n!=NzAuxSlotBytes || (uintptr_t)data%4 ||
        get32(data)!=0x31505a4e || get32(data+4)!=(unsigned)lens ||
        get32(data+8)!=variant || get32(data+12)!=m->input.index ||
        get32(data+16)!=m->settle_ns || get32(data+20)!=m->width ||
        get32(data+24)!=m->height || get32(data+28)!=m->chip ||
        get32(data+32)!=(lens==NzFront?0u:lens==NzUltra?1u:3u)) return false;
    struct NzAuxProfile v={.lens=lens,.variant=variant,.bayer=get32(data+32)};
    struct NezhaCameraPhyTable tables[5];
    const unsigned counts[]={5,1,3,lens==NzTele?24u:22u,lens==NzTele?12u:4u};
    unsigned at=NzAuxHeader;
    for (unsigned i=0;i<5;++i) {
        if (get32(data+36+i*4)!=counts[i]) return false;
        tables[i].count=counts[i];
        tables[i].registers=(const struct NezhaCameraPhyRegister *)(const void *)(data+at);
        for (unsigned j=0;j<counts[i];++j) {
            const struct NezhaCameraPhyRegister *r=tables[i].registers+j;
            if (r->offset%4 || r->offset>=(i<3?0x1200u:0x200u) || r->offset==0x1014 ||
                r->value>255 || r->delay_us>1000) return false;
        }
        at+=counts[i]*16;
    }
    v.bytes=get32(data+56);
    if (get32(data+60)!=at || v.bytes>n-at ||
        !nz_sensor_profile_valid(lens,data+at,v.bytes,variant)) return false;
    v.program=data+at;
    if (lens==NzTele) {
        /* Optional signed per-device bounds in the unused last 16 bytes.
         * A profile without bounds retains working fixed-focus capture. */
        if (at+v.bytes<=n-16 && get32(data+n-16)==0x3146414e) {
            unsigned inf=get32(data+n-12),mac=get32(data+n-8);
            if (variant!=2 || inf<3920 || mac>29598 || inf>=mac || mac-inf>12000 ||
                (get32(data+n-4)^(inf|(mac<<16)))!=UINT32_MAX) return false;
            v.infinity=(uint16_t)inf; v.macro=(uint16_t)mac;
        }
        v.cphy=(struct NezhaCameraCsiphy24Profile){tables[0],tables[1],tables[2],tables[3],tables[4],
            {0x200,0x600,0xa00},(uint16_t)m->settle_ns};
    } else {
        /* The HAL field is not a directly programmable timer count.
         * ios-hyper's working v2.4.0 OV50M at 2.5 Gbps, 400 MHz uses
         * 42 ticks. JN5 runs at 2.496 Gbps on the same 400 MHz clock.
         * Preserve board-specific per-lane trim and the original blob. */
        if (m->bit_rate!=2500000000ULL && m->bit_rate!=2496000000ULL) return false;
        v.dphy=(struct NzDphyProfile){tables[0],tables[1],tables[2],tables[3],tables[4],
            m->input.index,lens==NzUltra?1u:0u,42,false};
    }
    *out=v;
    return true;
}
