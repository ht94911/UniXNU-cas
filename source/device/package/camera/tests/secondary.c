/* SPDX-License-Identifier: MIT */
#include "NezhaCameraSecondary.h"
#define main run_geni_cases
#include "lens-bus.c"
#undef main
#include <string.h>
static uint32_t gpio[117][2],clock_words[64];
static unsigned offset,activity;
static uint32_t read_gpio(void *ctx,uint32_t reg)
{
    (void)ctx;assert(reg/4096<117 && reg%4096<8);
    return gpio[reg/4096][reg%4096/4];
}
static void write_gpio(void *ctx,uint32_t reg,uint32_t v)
{
    (void)read_gpio(ctx,reg);
    gpio[reg/4096][reg%4096/4]=v;activity++;
}
static uint32_t read_clock(void *ctx,uint32_t reg)
{
    (void)ctx;assert(reg==offset || reg==offset+4 || reg==offset+24);
    return clock_words[reg/4];
}
static void write_clock(void *ctx,uint32_t reg,uint32_t value)
{
    (void)read_clock(ctx,reg);activity++;
    clock_words[reg/4]=reg==offset?value&~1u:reg==offset+24?(value&1?1:0x80000000u):value;
}
bool nz_resolve_lens_supplies(struct NezhaCameraRpmh *o,const uint8_t *d,size_t n,enum NzLens lens)
{
    (void)o;(void)d;(void)n;
    return lens==NzFront || lens==NzUltra;
}
bool nz_lens_vote(struct NezhaCameraRpmh *o,enum NzSupply id,unsigned mv)
{
    o->lens_mv[id]=mv;
    return true;
}
int main(void)
{
    static uint8_t program[65536];
    for (unsigned i=1;i<=3;i+=2) {
        const struct NzModule *m=nz_module(i);
        char path[60];snprintf(path,sizeof(path),"lens-%u-0.bin",i);
        FILE *file=fopen(path,"rb");assert(file);
        size_t n=fread(program,1,sizeof(program),file);fclose(file);
        struct NzSecondary s={0};
        struct NzPower power={0};
        struct NezhaCameraRpmh rpmh={0};
        struct Fake f={0};
        struct NzBoardPort p={
            .gpio={0,read_gpio,write_gpio,wait},.mclk={0,read_clock,write_clock,wait},
            .i2c={&f,rd,wr,wait},.i2c_base=m->base,.phy_base=0x9523000+0x2000*m->input.index,
            .wait_us=wait,.rpmh=&rpmh
        };
        offset=i==1?0x38:0x70;activity=0;
        clock_words[(offset+24)/4]=0x80000000;
        assert(!nz_secondary_prepare(&s,&p,&power,i,program,n-1,0) && !activity);
        assert(!nz_secondary_prepare(&s,&p,&power,i,program,n,0) && !power.active && !s.module);
        f.data=(m->chip>>8)|(m->chip<<8);
        assert(nz_secondary_prepare(&s,&p,&power,i,program,n,0) && power.active==(1u<<i));
        assert(s.bus.geni.done==(i==1?1885:5345));
        struct NezhaCameraMainMode mode={0};
        struct NezhaCameraMainCaptureIo io={0};
        assert(nz_secondary_mode(&s,&mode,&io) && mode.input.index==m->input.index);
        assert(nz_sensor_stream(io.secondary,io.secondary_bus,true));
        assert(!nz_secondary_shutdown(&s,true,true));
        f.data=255;
        assert(nz_sensor_stream(io.secondary,io.secondary_bus,false));
        struct NezhaCameraMainCapture c={.stream_may_be_on=true,.secondary=io.secondary};
        assert(!nz_secondary_stop_failed_sensor(&s,&c) && c.stream_may_be_on);
        s.sensor.needs_reset=s.sensor.streaming=true;
        assert(!nz_secondary_stop_failed_sensor(&s,&c) && c.stream_may_be_on);
        c.secondary_bus=io.secondary_bus;
        assert(nz_secondary_stop_failed_sensor(&s,&c) && !c.stream_may_be_on &&
            !s.sensor.streaming && s.sensor.needs_reset && !s.sensor.standby);
        assert(!nz_secondary_stop_failed_sensor(&s,&c));
        assert(!nz_secondary_shutdown(&s,false,true) && !nz_secondary_shutdown(&s,true,false));
        assert(nz_secondary_shutdown(&s,true,true));
        for (unsigned j=0;j<NzSupplies;j++)assert(!rpmh.lens_mv[j]);
        for (unsigned j=0;j<117;j++)assert(!gpio[j][0] && !gpio[j][1]);
    }
    puts("PASS private front/ultra profiles through real GENI, clock, pin, standby and teardown code");
}
