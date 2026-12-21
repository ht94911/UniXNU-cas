/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include "NezhaCameraAuxProfile.h"
const uint8_t nz_aux_slots[3*NzAuxSlotBytes]={0};
static uint32_t blob[3*NzAuxSlotBytes/4];
int main(int argc,char **argv)
{
    assert(argc==2 || argc==3);
    FILE *f=fopen(argv[1],"rb");assert(f);
    assert(fread(blob,1,sizeof(blob),f)==sizeof(blob));fclose(f);
    const uint8_t *base=(const uint8_t *)blob;
    struct NzAuxProfile p;
    assert(!nz_aux_open(&p,NzFront,nz_aux_slot(NzFront),NzAuxSlotBytes,0));
    assert(nz_aux_open(&p,NzFront,base,NzAuxSlotBytes,0) && p.dphy.phy==2 && p.dphy.settle_count==26 && !p.bayer);
    assert(nz_aux_open(&p,NzUltra,base+NzAuxSlotBytes,NzAuxSlotBytes,0) && p.dphy.phy==4 && p.dphy.settle_count==36 && p.bayer==1);
    /* The obsolete shared override must be rejected for either module. */
    for (unsigned i=0;i<2;++i) {
        unsigned offset=i*NzAuxSlotBytes/4+4;
        uint32_t saved=blob[offset];
        blob[offset]=42;
        assert(!nz_aux_open(&p,i?NzUltra:NzFront,base+i*NzAuxSlotBytes,NzAuxSlotBytes,0));
        blob[offset]=saved;
    }
    assert(!nz_aux_open(&p,NzTele,base+2*NzAuxSlotBytes,NzAuxSlotBytes,0));
    assert(!nz_aux_open(&p,NzTele,base+2*NzAuxSlotBytes,NzAuxSlotBytes,1));
    if (argc==3) {
        assert(nz_aux_open(&p,NzTele,base+2*NzAuxSlotBytes,NzAuxSlotBytes,2));
        assert(p.variant==2 && p.cphy.rate.count==12 && p.bayer==3 && p.bytes==8976);
    } else assert(!nz_aux_open(&p,NzTele,base+2*NzAuxSlotBytes,NzAuxSlotBytes,2));
    assert(!nz_aux_open(&p,NzUltra,base,NzAuxSlotBytes,0));
    assert(!nz_aux_open(&p,NzFront,base,NzAuxSlotBytes-1,0));
    for (unsigned i=0;i<16;i++) {
        blob[i]^=0x80000000u;
        assert(!nz_aux_open(&p,NzFront,base,NzAuxSlotBytes,0));
        blob[i]^=0x80000000u;
    }
    puts("PASS local auxiliary slots, HPE gating, cross-lens and 16 malformed fields");
}
