/* SPDX-License-Identifier: MIT */
#include "NezhaCameraFlash.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>
static uint8_t regs[256];
static unsigned transactions, fail, writes;
static Sm8850SpmiV8 bus;
int sm8850_spmi_v8_find(Sm8850SpmiV8 *b,unsigned idx,uint16_t ppid,Sm8850SpmiChannel *c)
{
    assert(b==&bus && idx==0 && ppid==0x1ee);
    *c=(Sm8850SpmiChannel){.ppid=ppid,.bus=0,.owner=0};
    return 0;
}
int sm8850_spmi_v8_owns(Sm8850SpmiV8 *b,const Sm8850SpmiChannel *c)
{
    assert(b==&bus && c->bus==0 && c->ppid==0x1ee);
    return 0;
}
int sm8850_spmi_v8_read(Sm8850SpmiV8 *b,const Sm8850SpmiChannel *c,uint8_t reg,uint8_t *dst,unsigned n)
{
    assert(!sm8850_spmi_v8_owns(b,c) && n==1);
    if (++transactions==fail) return -1;
    *dst=regs[reg]; return 0;
}
int sm8850_spmi_v8_write(Sm8850SpmiV8 *b,const Sm8850SpmiChannel *c,uint8_t reg,const uint8_t *src,unsigned n)
{
    assert(!sm8850_spmi_v8_owns(b,c) && n==1);
    assert((reg>=0x3e && reg<=0x46) || (reg>=0x49 && reg<=0x4e));
    ++writes;
    if (++transactions==fail) return -1;
    regs[reg]=*src; return 0;
}
static void init(struct NzLight *l)
{
    memset(l,0,sizeof(*l)); memset(regs,0,sizeof(regs)); transactions=writes=fail=0;
    regs[4]=0x18;
    assert(!nz_light_probe(l,&bus) && !writes);
    regs[5]=7;
    assert(nz_light_probe(l,&bus) && !writes);
    transactions=0;
}
int main(void)
{
    struct NzLight l;
    init(&l);
    assert(!nz_light_set(&l,NzPhotoPulse,NzWhite,400,100,1,-1));
    assert(!nz_light_set(&l,NzControlCenter,NzYellow,100,0,2,450));
    assert(!nz_light_set(&l,NzPhotoPulse,NzWhite,400,100,3,481));
    assert(!l.armed && !l.fault && !transactions && !writes);
    assert(nz_light_tick(&l,1000,310) && !writes);
    assert(nz_light_set(&l,NzPhotoPulse,NzWhite,400,100,1001,310));
    assert(nz_light_tick(&l,1101,310) && !l.armed);
    init(&l);
    regs[6]=1;
    assert(!nz_light_set(&l,NzControlCenter,NzYellow,100,0,1,310) && l.fault);
    regs[6]=0;
    assert(!nz_light_set(&l,NzControlCenter,NzYellow,100,0,2,310) && !writes);
    init(&l);
    assert(!nz_light_set(&l,NzPhotoPulse,NzWhite,1000,130,1,300) && !writes);
    assert(nz_light_set(&l,NzPhotoPulse,NzWhite,1000,100,1,300));
    unsigned n=transactions;
    assert(regs[0x4e]==6 && regs[0x43]==9 && regs[0x44]==9 && regs[0x3f]==138);
    assert(!nz_light_set(&l,NzControlCenter,NzWhite,1000,0,5,300));
    assert(nz_light_tick(&l,101,310) && !regs[0x4e] && !regs[0x46]);
    assert(!nz_light_set(&l,NzPhotoPulse,NzWhite,1000,100,500,300));
    for (unsigned i=1;i<=n;++i) {
        init(&l); fail=i;
        assert(!nz_light_set(&l,NzPhotoPulse,NzWhite,1000,100,1,300));
        assert(!regs[0x4e] && !regs[0x46]);
    }
    init(&l);
    assert(nz_light_set(&l,NzControlCenter,NzYellow,100,0,1,300));
    assert(regs[0x4e]==9 && regs[0x49]==9 && !regs[0x42] && !regs[0x45]);
    assert(nz_light_off(&l));
    for (unsigned i=0;i<5;++i) {
        init(&l);
        assert(nz_light_set(&l,NzControlCenter,NzBoth,1000,0,1,300));
        assert(regs[0x49]==15 && regs[0x45]==4 && regs[0x42]==4);
        assert(nz_light_set(&l,NzControlCenter,NzBoth,500,0,1200,350));
        assert(l.deadline==30001);
        if (i<3) regs[i==0?6:i==1?7:9]=1;
        bool ok=nz_light_tick(&l,i==4?30001:1300,i==3?450:300);
        assert(ok==(i==4) && !regs[0x4e] && !regs[0x46]);
        assert(l.fault==(i!=4));
    }
    printf("PASS %u injected transaction failures, flash timer/cooldown, torch timeout, fault and temperature\n",n);
}
