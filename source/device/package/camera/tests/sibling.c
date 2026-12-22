/* SPDX-License-Identifier: MIT
 * Exercise pair ordering at the boundary of the separately tested
 * native clock, regulator, RSC and physical receiver owners. */
#include "NezhaCameraCaptureResources.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>
static int fail;
static unsigned rail,reg,state;
static bool pass(int step)
{
    if (step>0) {
        assert(state==(unsigned)step-1);
        ++state;
    } else {
        assert(state==(unsigned)-step);
        if (fail!=step) --state;
    }
    return fail!=step;
}
static uint32_t read(void *p,uint32_t off){assert(p==&reg && off==0x1e0);return reg;}
static void write(void *p,uint32_t off,uint32_t value)
{assert(p==&reg && off==0x1e0 && (value==0 || value==0x101));reg=value;}
bool nz_rear_phy_get(struct NezhaCameraRpmh *o,unsigned phy)
{
    assert(phy==rail);o->sibling_phy=phy;return pass(1);
}
bool nz_rear_phy_put(struct NezhaCameraRpmh *o,unsigned phy,bool stopped)
{
    assert(phy==rail && o->sibling_phy==rail && stopped);
    if (!pass(-1)) return false;
    o->sibling_phy=0;return true;
}
uint32_t nezha_camera_crm_canoe_parent_rate(void *ctx,enum NezhaCameraCrmClock clock,unsigned source,unsigned l,unsigned a)
{(void)ctx;(void)clock;(void)source;(void)l;(void)a;return 0;}
enum NezhaCameraCrmStatus nezha_camera_crm_load_plan(const struct NezhaCameraRegisterIo *io,
    const struct NezhaCameraCrmParent *parent,enum NezhaCameraCrmClock clock,struct NezhaCameraCrmPlan *p)
{
    assert(io && parent && clock==NezhaCameraCrmTfe1 && !state);
    p->clock=clock;p->rate[0]=360280000;p->count=1;return NezhaCameraCrmOk;
}
enum NezhaCameraCrmStatus nezha_camera_crm_acquire(const struct NezhaCameraRegisterIo *io,
    const struct NezhaCameraCrmPlan *p,uint32_t minimum,struct NezhaCameraCrmLease *s)
{
    assert(io && p->clock==1 && minimum==360280000);
    s->requested=true;return pass(2)?NezhaCameraCrmOk:NezhaCameraCrmTimeout;
}
enum NezhaCameraCrmStatus nezha_camera_crm_release(const struct NezhaCameraRegisterIo *io,
    struct NezhaCameraCrmLease *s,bool drained)
{
    assert(io && s->requested && drained);if(!pass(-2)) return NezhaCameraCrmTimeout;
    s->requested=false;return NezhaCameraCrmOk;
}
enum NezhaCameraCamccStatus nz_camcc_acquire_sibling(const struct NezhaCameraRegisterIo *io,
    struct NezhaCameraCaptureClocks *p,struct NezhaCameraCaptureClocks *s,unsigned n,unsigned phy)
{
    assert(io && n==1 && phy==rail && p->ready);
    s->primary=p;return pass(3)?NezhaCameraCamccOk:NezhaCameraCamccTimeout;
}
enum NezhaCameraCamccStatus nezha_camera_camcc_release_capture(const struct NezhaCameraRegisterIo *io,
    struct NezhaCameraCaptureClocks *s,bool drained)
{
    assert(io && drained && s->primary);if (!pass(-3)) return NezhaCameraCamccTimeout;
    s->primary=NULL;return NezhaCameraCamccOk;
}
enum NezhaCameraIfeRscStatus nezha_camera_ife_rsc_start(const struct NezhaCameraRegisterIo *io,
    const struct NezhaCameraIfeBandwidth *bw,struct NezhaCameraIfeRsc *s)
{
    assert(io && bw && io->context==&rail);
    s->owned=true;return pass(4)?NezhaCameraIfeRscOk:NezhaCameraIfeRscTimeout;
}
enum NezhaCameraIfeRscStatus nezha_camera_ife_rsc_stop(const struct NezhaCameraRegisterIo *io,
    const struct NezhaCameraIfeBandwidth *bw,struct NezhaCameraIfeRsc *s,bool drained)
{
    assert(io && bw && s->owned && drained);
    if (!pass(-4)) return NezhaCameraIfeRscTimeout;
    s->owned=false;return NezhaCameraIfeRscOk;
}
#define PHY(name,kind,type,index) \
bool name(const struct NezhaCameraCsiphy24Io *io,const struct type *p,struct NezhaCameraCsiphy24State *s) \
{assert(io && io->registers.context==&rail && rail==index && p && reg==(rail==3?0x101:0)); \
 if ((kind)>0) s->reset_owned=true; \
 if (!pass(kind)) return false; \
 s->reset_owned=(kind)>0;return true;}
PHY(nz_dphy_start,5,NzDphyProfile,4)
PHY(nz_dphy_stop,-5,NzDphyProfile,4)
PHY(nezha_camera_csiphy24_start,5,NezhaCameraCsiphy24Profile,3)
PHY(nezha_camera_csiphy24_stop,-5,NezhaCameraCsiphy24Profile,3)
static void trial(int inject)
{
    struct NezhaCameraRpmh rpmh={.capture_resources=true};
    struct NezhaCameraRegisterIo rsc={.context=&rail},base={.context=&reg,.read=read,.write=write};
    struct NezhaCameraCsiphy24Io phy={.registers=rsc},primary={.registers=base};
    struct NezhaCameraGccIo gcc={0};
    struct NezhaCameraCaptureResourceIo io={&gcc,&base,&base,&base,&base,&base,&base,&primary,&rpmh};
    struct NezhaCameraCaptureResources p={.paired=true,.step=NezhaResourcesReady,
        .top={.top_ready=true},.pll0={.ready=true},.capture={.ready=true},.phy={.lanes_enabled=true},
        .ife={.ready=true},.cpas={.ready=true,.acquired=true},.rx_rate=400000000,.csid_rate=400000000};
    const struct NzDphyProfile dp={.phy=4};
    const struct NezhaCameraCsiphy24Profile cp={0};
    const struct NezhaCameraIfeBandwidth bw={0};
    struct NzSiblingResources s={0};
    fail=inject;reg=0x101;
    assert(!nz_sibling_start(&io,&p,&s,&base,&phy,&bw,&cp,NULL));
    assert(!nz_sibling_start(&io,&p,&s,&rsc,&primary,&bw,&cp,NULL));
    assert(!nz_sibling_start(&io,&p,&s,&rsc,&phy,&bw,&cp,&dp));
    assert(!state && !p.sibling);
    assert(nz_sibling_start(&io,&p,&s,&rsc,&phy,&bw,rail==3?&cp:NULL,rail==4?&dp:NULL)==(inject<=0));
    assert(p.sibling==&s && state==(inject>0?(unsigned)inject:5u));
    assert(!nz_sibling_stop(&io,&p,&s,&bw,true,true));
    p.cpas.drained=true;
    assert(!nz_sibling_stop(&io,&p,&s,&bw,false,true));
    assert(!nz_sibling_stop(&io,&p,&s,&bw,true,false));
    if (inject<0) {
        assert(!nz_sibling_stop(&io,&p,&s,&bw,true,true));
        assert(p.sibling==&s && state==(unsigned)-inject);
        fail=0;
    }
    assert(nz_sibling_stop(&io,&p,&s,&bw,true,true));
    assert(!state && !p.sibling && !rpmh.sibling_phy && reg==0x101 && p.capture.ready);
}
int main(void)
{
    for (rail=3;rail<=4;rail++) for(int i=-5;i<=5;i++) trial(i);
    puts("PASS 22 paired CSIPHY/CRM/TFE/RSC lifecycles, partial starts, drain barriers and failed release retry");
}
