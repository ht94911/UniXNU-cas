/* SPDX-License-Identifier: MIT */
#include "NezhaCameraCamcc.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>
struct Clocks { uint32_t regs[0x22000/4]; unsigned writes; };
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
    if (off==0x21004) c->regs[0x21008/4]=(value&1)?0x8000:0x10000;
    else if (off==0x20044 || off==0x20064 || off==0x20084 || off==0x200dc || off==0x20100)
        value=(value&~0x80000001u) | (value&2?0:0x80000000u);
    else if (off==0x20048 || off==0x20068 || off==0x20088 || off==0x200e0 || off==0x20104)
        assert(c->regs[(off-4)/4]&2);
    else value=(value&~0x80000000u) | (value&1?0:0x80000000u);
    c->regs[off/4]=value;
}
static void delay(void *ctx,unsigned ms) { (void)ctx;assert(ms==1); }
int main(void)
{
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
