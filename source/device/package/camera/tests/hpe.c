/* SPDX-License-Identifier: MIT */
#include "NezhaCameraHpe.h"
#include <assert.h>
#include <stdio.h>
static const struct NzModule tele={.lens=NzTele,.master=0,.address=0x2d};
const struct NzModule *nz_module(enum NzLens lens){ return lens==NzTele ? &tele:NULL; }
static uint16_t reg[0x800];
static unsigned writes,reads,fail;
static bool send(void *ctx,const struct NzModule *m,const uint8_t *v,size_t n)
{
    static const unsigned order[]={0x340,0x202,0x204,0x702,0x704,0x20e};
    assert(ctx && m==&tele && n==4 && writes<6);
    unsigned k=((unsigned)v[0]<<8)|v[1];
    assert(k==order[writes]);
    if (++writes==fail) return false;
    reg[k]=(uint16_t)((v[2]<<8)|v[3]);
    return true;
}
enum NezhaCameraCciStatus nezha_camera_cci_read(
    const struct NezhaCameraRegisterIo *io,unsigned master,uint8_t addr,uint16_t k,
    uint8_t *v,unsigned count,struct NezhaCameraCciObservation *obs)
{
    assert(io && master==0 && addr==0x2d && count==2 && obs && k<0x800);
    if (++reads==fail) return NezhaCciNack;
    v[0]=(uint8_t)(reg[k]>>8);v[1]=(uint8_t)reg[k];
    return NezhaCciOk;
}
int main(void)
{
    struct NzLensBus b={.module=&tele,.ops={.write=send}};
    b.ops.ctx=&b;
    struct NezhaCameraOvxControls v={2440,9760,512};
    struct NezhaCameraOvxControlReadback s={0};
    struct hakios_camera_frame f={0};
    for (fail=1;fail<=6;++fail) {
        writes=0;
        assert(!nz_hpe_set(&b,&v,true) && writes==fail);
    }
    fail=writes=0;
    assert(nz_hpe_set(&b,&v,true) && writes==6);
    assert(reg[0x202]==2440 && reg[0x204]==64 && reg[0x20e]==256);
    for (fail=1;fail<=4;++fail) {
        reads=0;
        assert(!nz_hpe_read(&b,&s) && reads==fail && !nz_hpe_frame(&f,&s,2,5));
    }
    fail=reads=0;
    assert(nz_hpe_read(&b,&s));
    assert(!nz_hpe_frame(&f,&s,2,4) && nz_hpe_frame(&f,&s,2,5));
    assert(f.gain==512 && f.margin==64 && f.line_ns==3410 && f.exposure_lines==2440);
    writes=1;v.gain_q8=4097;
    assert(!nz_hpe_set(&b,&v,false) && writes==1);
    v.gain_q8=4096;v.exposure_lines=9697;
    assert(!nz_hpe_set(&b,&v,false) && writes==1);
    v.exposure_lines=9696;
    assert(nz_hpe_set(&b,&v,false) && writes==3 && nz_hpe_read(&b,&s));
    assert(s.analog_gain_q8==4096 && s.exposure_lines==9696);
    reg[0x20e]=0;assert(!nz_hpe_read(&b,&s));
    puts("PASS mode 4 register order, Q5 gain, delayed exposure metadata and partial transfer rejection");
}
