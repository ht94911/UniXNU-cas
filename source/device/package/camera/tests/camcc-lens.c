/* SPDX-License-Identifier: MIT */
#include "NezhaCameraCamcc.h"
#include "NezhaCameraCrm.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>
struct Clocks { uint32_t regs[0x22000/4]; unsigned writes,block; };
static uint32_t read(void *ctx,uint32_t off)
{
    struct Clocks *c=ctx;
    assert(off<sizeof(c->regs) && off%4==0);
    return c->regs[off/4];
}
static void write(void *ctx,uint32_t off,uint32_t value)
{
    struct Clocks *c=ctx;
    assert(off<sizeof(c->regs) && off%4==0);
    ++c->writes;
    if (off==c->block) return;
    if (off==0x21004 || off==0x21080 || off==0x210e4)
        c->regs[(off+4)/4]=(value&1)?0x8000:0x10000;
    else if (off==0x20000 || off==0x20044 || off==0x20064 || off==0x20084 || off==0x200dc || off==0x20100)
        value=(value&~0x80000001u) | (value&2?0:0x80000000u);
    else if (off==0x20004 || off==0x20048 || off==0x20068 || off==0x20088 || off==0x200e0 || off==0x20104)
        assert(c->regs[(off-4)/4]&2);
    else value=(value&~0x80000000u) | (value&1?0:0x80000000u);
    c->regs[off/4]=value;
}
static void delay(void *ctx,unsigned ms) { (void)ctx;assert(ms==1); }
static void rear(unsigned stall)
{
    struct Clocks c={0};
    const unsigned domains[]={0x21004,0x21080,0x210e4};
    const unsigned extra[]={0x2009c,0x200a0,0x210d8,0x210ac,0x210bc,0x210dc,0x210c0};
    const unsigned long_path[]={0x2007c,0x20080,0x2113c,0x21110,0x21120,0x21140,0x21124};
    struct NezhaCameraRegisterIo io={&c,read,write,delay};
    for (unsigned i=0;i<3;i++) {
        c.regs[domains[i]/4]=1;c.regs[(domains[i]+4)/4]=0x8000;
        const uint32_t base=(i+3)*0x1000;
        c.regs[(base+0x18)/4]=1u<<10;
        c.regs[(base+0x10)/4]=38+i;
        assert(nezha_camera_crm_canoe_parent_rate(&io,(enum NezhaCameraCrmClock)i,6,0,0)==(38+i)*9600000u);
        assert(nezha_camera_crm_canoe_parent_rate(&io,(enum NezhaCameraCrmClock)i,6,0x25,0x8777)==360280000u);
        assert(!nezha_camera_crm_canoe_parent_rate(&io,(enum NezhaCameraCrmClock)i,4,38,0));
    }
    for (unsigned i=0;i<7;i++) {
        c.regs[extra[i]/4]=0x80000000;
        c.regs[long_path[i]/4]=0x80000000;
    }
    struct NezhaCameraCamccLease top={.top_ready=true};
    struct NezhaCameraPll0Lease pll={.ready=true};
    struct NezhaCameraCaptureClocks main={0},ultra={0},tele={0};
    assert(nz_camcc_acquire_sibling(&io,&main,&ultra,1,4)==NezhaCameraCamccBusy);
    assert(!nezha_camera_camcc_acquire_capture(&io,&top,&pll,&main));
    assert(nz_camcc_acquire_sibling(&io,&main,&tele,0,3)==NezhaCameraCamccInvalid);
    assert(!nz_camcc_acquire_sibling(&io,&main,&tele,2,3));
    for (unsigned i=0;i<7;i++) assert(read(&c,long_path[i])==1);
    unsigned before=c.writes;
    assert(nz_camcc_acquire_sibling(&io,&main,&ultra,1,3)==NezhaCameraCamccBusy);
    assert(nz_camcc_acquire_sibling(&io,&main,&ultra,2,4)==NezhaCameraCamccBusy);
    assert(before==c.writes);
    if (stall) c.block=extra[stall-1];
    assert(nz_camcc_acquire_sibling(&io,&main,&ultra,1,4)==
        (stall?NezhaCameraCamccTimeout:NezhaCameraCamccOk));
    assert(nz_camcc_acquire_sibling(&io,&main,&ultra,1,4)==NezhaCameraCamccBusy);
    assert(nezha_camera_camcc_release_capture(&io,&main,true)==NezhaCameraCamccBusy);
    assert(nezha_camera_camcc_release_capture(&io,&ultra,false)==NezhaCameraCamccBusy);
    if (!stall) for (unsigned i=0;i<7;i++) assert(read(&c,extra[i])==1);
    c.block=0;
    assert(!nezha_camera_camcc_release_capture(&io,&ultra,true));
    for (unsigned i=0;i<7;i++) {
        assert(read(&c,extra[i])==0x80000000);
        assert(read(&c,long_path[i])==1);
    }
    assert(read(&c,0x21030)==1 && read(&c,0x20020)==1 && read(&c,0x20004)==0x100301);
    assert(nezha_camera_camcc_release_capture(&io,&main,true)==NezhaCameraCamccBusy);
    assert(!nezha_camera_camcc_release_capture(&io,&tele,true));
    assert(!nezha_camera_camcc_release_capture(&io,&main,true));
    for (unsigned i=0;i<3;i++) assert(read(&c,domains[i])==1);
}
int main(void)
{
    for(unsigned i=0;i<=7;i++) rear(i);
    puts("PASS PLL3/4/5, TFE0/1/2 and 7 sibling gate faults with primary held");
    const uint32_t timer[]={0,0,0x20044,0x20064,0x20084};
    for (unsigned phy=1;phy<5;++phy) {
        struct Clocks c={0};
        c.regs[0x21004/4]=1; c.regs[0x21008/4]=0x8000;
        c.regs[0x20018/4]=c.regs[0x2001c/4]=0x80000000;
        struct NezhaCameraRegisterIo io={&c,read,write,delay};
        struct NezhaCameraCamccLease top={.top_ready=true};
        struct NezhaCameraPll0Lease pll={.ready=true};
        struct NezhaCameraCaptureClocks capture={.phy_index=phy};
        int status=nezha_camera_camcc_acquire_capture(&io,&top,&pll,&capture);
        if (phy==1) { assert(status==NezhaCameraCamccInvalid && !c.writes); continue; }
        assert(status==NezhaCameraCamccOk && capture.ready);
        assert(read(&c,timer[phy]+4)==0x100301 && read(&c,timer[phy]+0x18)==1 && read(&c,timer[phy]+0x1c)==1);
        assert(read(&c,0x20018)==0x80000000 && read(&c,0x2001c)==0x80000000 && !read(&c,4));
        capture.phy_index=0;
        assert(nezha_camera_camcc_release_capture(&io,&capture,false)==NezhaCameraCamccBusy);
        assert(nezha_camera_camcc_release_capture(&io,&capture,true)==NezhaCameraCamccOk);
        assert(!read(&c,timer[phy]+4) && !(read(&c,timer[phy]+0x18)&1) && !(read(&c,timer[phy]+0x1c)&1));
    }
    puts("PASS CSI2/3/4 timer/gate acquisition and release without touching CSI0");
}
