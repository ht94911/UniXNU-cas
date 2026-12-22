/* SPDX-License-Identifier: MIT */
#include "NezhaCameraMainPins.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static unsigned gpio[117][2],clk[7];
static const unsigned pins[5][5]={{0},{3,91,4,5,3},{0},{7,93,0,1,7},{105,92,109,110,113}};
static unsigned lens;
static uint32_t read_gpio(void *v,uint32_t off)
{
    (void)v;
    unsigned i=0;
    for (;i<5 && pins[lens][i]!=off/4096;i++) {}
    assert(i<5 && off%4096<=4);
    return gpio[off/4096][off%4096/4];
}
static void write_gpio(void *v,uint32_t off,uint32_t val)
{
    (void)read_gpio(v,off);
    gpio[off/4096][off%4096/4]=val;
}
static uint32_t rd(void *v,uint32_t off)
{
    (void)v; assert(off==0 || off==4 || off==24); return clk[off/4];
}
static void wr(void *v,uint32_t off,uint32_t val)
{
    (void)rd(v,off);
    clk[off/4]=off==0?val&~1u:off==24?(val&1?1:0x80000000u):val;
}
static void wait_ms(void *v,unsigned ms){(void)v;assert(ms==1);}
int main(void)
{
    const struct NezhaCameraRegisterIo t={NULL,read_gpio,write_gpio,wait_ms},m={NULL,rd,wr,wait_ms};
    struct NezhaCameraMainPins s={0};
    assert(!nz_secondary_hold(&t,2,&s));
    for(lens=1;lens<=4;lens++) if(lens!=2) {
        clk[6]=0x80000000u;
        assert(nz_secondary_hold(&t,lens,&s));
        assert(!nz_secondary_hold(&t,lens,&s));
        assert(!nezha_camera_main_hold_reset(&t,&s));
        assert(nz_secondary_tele_ldo(&t,&s,true)==(lens==4));
        assert(nz_secondary_pin(&t,&m,&s,true,true) && clk[6]==1 && clk[1]==1);
        assert(nz_secondary_pin(&t,&m,&s,false,true));
        assert(nz_secondary_bus_mux(&t,&s));
        assert(nz_secondary_clock_live(&m,&s));
        clk[6]|=0x80000000u;
        assert(!nz_secondary_clock_live(&m,&s));
        clk[6]=1;clk[0]=1;
        assert(!nz_secondary_clock_live(&m,&s));
        clk[0]=0;clk[1]=0;
        assert(!nz_secondary_clock_live(&m,&s));
        clk[1]=1;
        assert(gpio[pins[lens][2]][0]==4 && gpio[pins[lens][3]][0]==4);
        assert(!nz_secondary_restore(&t,&s));
        assert(nz_secondary_pin(&t,&m,&s,true,false) && !clk[1] && clk[6]==0x80000000u);
        assert(!nz_secondary_clock_live(&m,&s));
        assert(nz_secondary_pin(&t,&m,&s,false,false));
        if(lens==4)assert(nz_secondary_tele_ldo(&t,&s,false));
        assert(nz_secondary_restore(&t,&s));
        for(unsigned i=0;i<117;++i)assert(!gpio[i][0] && !gpio[i][1]);
    }
    puts("PASS exclusive secondary pin maps including GPIO0, clock-before-restore and GPIO113");
}
