/* SPDX-License-Identifier: MIT
 * Host test. Supply lens-4-2.bin locally. Only CCI transport and physical
 * pin/vote operations are modeled. Use the real board and profile paths. */
#include "NezhaCameraSecondary.h"
#include "NezhaCameraHpe.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint32_t pins[117][2],clock_regs[64],cci[512];
static uint16_t words[65536],bank;
static unsigned transactions,fail,table_writes;
static bool running;
static uint32_t gpio_read(void *ctx,uint32_t reg)
{
    (void)ctx;assert(reg/4096<117 && reg%4096<8);
    return pins[reg/4096][reg%4096/4];
}
static void gpio_write(void *ctx,uint32_t reg,uint32_t value)
{
    (void)gpio_read(ctx,reg);pins[reg/4096][reg%4096/4]=value;
}
static uint32_t clock_read(void *ctx,uint32_t reg)
{
    (void)ctx;assert(reg==0x54 || reg==0x58 || reg==0x6c);
    return clock_regs[reg/4];
}
static void clock_write(void *ctx,uint32_t reg,uint32_t value)
{
    (void)clock_read(ctx,reg);
    clock_regs[reg/4]=reg==0x54?value&~1u:reg==0x6c?(value&1?1:0x80000000):value;
}
static uint32_t rd(void *ctx,uint32_t reg)
{
    assert(ctx==cci && reg<sizeof(cci));return !reg?NezhaCameraCciCanoeVersion:cci[reg/4];
}
static void wr(void *ctx,uint32_t reg,uint32_t v)
{
    assert(ctx==cci && reg>=0x100 && reg<=0x110);cci[reg/4]=v;
}
static void wait(void *ctx,unsigned us){(void)ctx;(void)us;}
bool nz_resolve_lens_supplies(struct NezhaCameraRpmh *o,const uint8_t *d,size_t n,enum NzLens lens)
{
    (void)d;(void)n;return o && lens==NzTele;
}
bool nz_lens_vote(struct NezhaCameraRpmh *o,enum NzSupply id,unsigned mv)
{
    assert(o && id<NzSupplies);o->lens_mv[id]=mv;return true;
}
#define BUS const struct NezhaCameraRegisterIo *io,unsigned master,uint8_t slave,uint16_t reg
#define OBS struct NezhaCameraCciObservation *obs
static enum NezhaCameraCciStatus step(BUS,OBS)
{
    (void)reg;assert(master==0 && slave==0x2d && io->context==cci && !obs->needs_recovery);
    if (++transactions==fail) {obs->needs_recovery=true;return NezhaCciNack;}
    if (cci[0x100/4]==0x260038) ++table_writes;
    else assert(cci[0x100/4]==0xc900ae);
    return NezhaCciOk;
}
enum NezhaCameraCciStatus __wrap_nezha_camera_cci_write_word(BUS,uint16_t val,OBS)
{
    if (step(io,master,slave,reg,obs)) return NezhaCciNack;
    if (reg==0xfcfc) bank=val;
    else if (bank==0x4000) {
        words[reg]=val;
        if (reg==0x100) {assert(val==0x102);running=true;}
    }
    return NezhaCciOk;
}
enum NezhaCameraCciStatus __wrap_nezha_camera_cci_write_byte(BUS,uint8_t val,OBS)
{
    assert(reg==0x100 && !val);
    if (step(io,master,slave,reg,obs)) return NezhaCciNack;
    running=false;return NezhaCciOk;
}
enum NezhaCameraCciStatus __wrap_nezha_camera_cci_write_burst(BUS,const uint8_t *data,size_t n,unsigned size,OBS)
{
    assert(size==1024 && n && n%2==0);
    if (step(io,master,slave,reg,obs)) return NezhaCciNack;
    if (bank==0x4000) for (unsigned i=0;i<n;i+=2) words[reg+i]=((uint16_t)data[i]<<8)|data[i+1];
    return NezhaCciOk;
}
enum NezhaCameraCciStatus __wrap_nezha_camera_cci_read(BUS,uint8_t *out,unsigned n,OBS)
{
    if (step(io,master,slave,reg,obs)) return NezhaCciNack;
    assert(n==2 && bank==0x4000);
    uint16_t v=reg==0?0x1b7e:words[reg];
    out[0]=v>>8;out[1]=v;return NezhaCciOk;
}
enum NezhaCameraCciStatus __wrap_nezha_camera_cci_read_byte(BUS,uint8_t *v,OBS)
{
    assert(reg==5);
    if (step(io,master,slave,reg,obs)) return NezhaCciNack;
    *v=running?12:255;return NezhaCciOk;
}
static void trial(const uint8_t *p,size_t len,unsigned fault)
{
    struct NezhaCameraRpmh rpmh={0};
    struct NzPower power={0};
    struct NzSecondary s={0};
    struct NzBoardPort port={.gpio={NULL,gpio_read,gpio_write,wait},.mclk={NULL,clock_read,clock_write,wait},
        .i2c={cci,rd,wr,wait},.rpmh=&rpmh,.i2c_base=0x941b000,.phy_base=0x9529000,.wait_us=wait};
    clock_regs[0x6c/4]=0x80000000u;
    bank=0x4000;transactions=fail=table_writes=0;
    assert(nezha_camera_cci_standard_timing(&port.i2c,0,37500000));
    assert(nz_secondary_prepare(&s,&port,&power,NzTele,p,len,2));
    assert(words[0x340]==NzHpeFll && table_writes==182);
    const struct NezhaCameraOvxControls set={2440,NzHpeFll,512};
    for (unsigned turn=0;turn<4;turn++) {
        assert(nz_hpe_set(&s.bus,&set,true));
        assert(nz_sensor_stream(&s.sensor,&s.bus.ops,true));
        assert(!nz_secondary_tele_idle(&s,2) && running);
        assert(nz_sensor_stream(&s.sensor,&s.bus.ops,false));
        assert(!running && !nz_secondary_tele_idle(&s,1));
        if (fault) {
            if (fault<=7) fail=transactions+fault;
            if (fault==8) words[0x340]=1;
            if (fault==9) clock_regs[0x6c/4]=0x80000000;
            if (fault==10) running=true;
            assert(!nz_secondary_tele_idle(&s,2));
            if (fault<=7) {
                assert(s.bus.cci.needs_recovery && transactions==fail);
                assert(!nz_secondary_tele_idle(&s,2) && transactions==fail);
                s.bus.cci.needs_recovery=false;
            }
            running=false;
            clock_regs[0x6c/4]=1;
            break;
        }
        assert(nz_secondary_tele_idle(&s,2) && nz_secondary_tele_idle(&s,2));
    }
    assert(table_writes==182 && nz_secondary_shutdown(&s,true,true));
    for (unsigned i=0;i<117;i++) assert(!pins[i][0] && !pins[i][1]);
    for (unsigned i=0;i<NzSupplies;i++) assert(!rpmh.lens_mv[i]);
    assert(nz_lens_power_retire(&power));
}
int main(void)
{
    static uint8_t p[65536];
    FILE *f=fopen("lens-4-2.bin","rb");assert(f);
    size_t n=fread(p,1,sizeof(p),f);assert(feof(f));fclose(f);
    for (unsigned i=0;i<=10;i++) trial(p,n,i);
    puts("PASS HPE v2 four restarts, 182 fast writes once, stopped identity, clock, FLL and 7 NACK boundaries");
}
