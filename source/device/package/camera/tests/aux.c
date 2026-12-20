/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include "NezhaCameraAuxProfile.h"
const uint8_t nz_aux_slots[3*NzAuxSlotBytes]={0};
static uint32_t blob[3*NzAuxSlotBytes/4];
int main(int argc,char **argv)
{
    assert(argc==2);
    FILE *f=fopen(argv[1],"rb");assert(f);
    assert(fread(blob,1,sizeof(blob),f)==sizeof(blob));fclose(f);
    const uint8_t *base=(const uint8_t *)blob;
    struct NzAuxProfile p;
    assert(!nz_aux_open(&p,NzFront,nz_aux_slot(NzFront),NzAuxSlotBytes,0));
    assert(nz_aux_open(&p,NzFront,base,NzAuxSlotBytes,0) && p.dphy.phy==2 && !p.bayer);
    assert(nz_aux_open(&p,NzUltra,base+NzAuxSlotBytes,NzAuxSlotBytes,0) && p.dphy.phy==4 && p.bayer==1);
    assert(!nz_aux_open(&p,NzTele,base+2*NzAuxSlotBytes,NzAuxSlotBytes,0));
    assert(!nz_aux_open(&p,NzUltra,base,NzAuxSlotBytes,0));
    assert(!nz_aux_open(&p,NzFront,base,NzAuxSlotBytes-1,0));
    for (unsigned i=0;i<16;i++) {
        blob[i]^=0x80000000u;
        assert(!nz_aux_open(&p,NzFront,base,NzAuxSlotBytes,0));
        blob[i]^=0x80000000u;
    }
    puts("PASS local front and ultra slots, absent tele, cross-lens and 16 malformed fields");
}
