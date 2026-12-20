#include "NezhaCameraLensPower.h"
#include <assert.h>
#include <stdio.h>
struct Fixture { unsigned calls,fail,volts[NzSupplies],pins[5],delays; };
static bool supply(void *ctx,enum NzSupply r,const char *name,unsigned mv)
{
    struct Fixture *f=ctx;
    assert(r<NzSupplies && name && *name);
    f->volts[r]=mv;
    return ++f->calls!=f->fail;
}
static bool pin(void *ctx,const struct NzModule *m,bool clock,bool active)
{
    struct Fixture *f=ctx;
    unsigned flag=clock?2:1;
    if (active) f->pins[m->lens]|=flag;
    else f->pins[m->lens]&=~flag;
    return ++f->calls!=f->fail;
}
static void delay(void *ctx,unsigned ms){((struct Fixture *)ctx)->delays+=ms;}
int main(void)
{
    struct Fixture f={0};
    struct NzVoteOps io={&f,supply,pin,delay};
    struct NzPower p={0};
    assert(nz_lens_power_up(&p,&io,NzUltra));
    assert(!nz_lens_power_retire(&p));
    assert(nz_lens_power_up(&p,&io,NzTele));
    assert(!nz_lens_power_down(&p,&io,NzUltra,false));
    assert(nz_lens_power_down(&p,&io,NzUltra,true) && f.volts[NzVio]==1800 && f.volts[NzBob2]==3296);
    assert(f.volts[NzTeleAf]==3300 && f.volts[NzTeleMotion]==2800 && f.volts[NzTeleLdo]);
    assert(nz_lens_power_down(&p,&io,NzTele,true) && !f.volts[NzVio] && !p.active);
    struct NzPower bad={.fault=true};
    bad.mv[NzTeleMotion]=2200;
    assert(!nz_lens_power_retire(&bad) && bad.fault);
    bad.mv[NzTeleMotion]=0; bad.held[NzFront]=1;
    assert(!nz_lens_power_retire(&bad) && bad.fault);
    bad.held[NzFront]=0; bad.owners[NzVio]=1;
    assert(!nz_lens_power_retire(&bad) && bad.fault);
    for(unsigned l=1;l<=4;l++) if(l!=NzWide) {
        p=(struct NzPower){0}; f=(struct Fixture){0};
        assert(nz_lens_power_up(&p,&io,l) && f.pins[l]==3);
        unsigned n=f.calls;
        assert(nz_lens_power_down(&p,&io,l,true));
        for(unsigned i=1;i<=n;i++) {
            f=(struct Fixture){.fail=i};p=(struct NzPower){0};
            assert(!nz_lens_power_up(&p,&io,l) && !f.pins[l] && !p.held[l] && !p.active);
            for(unsigned j=0;j<NzSupplies;j++) assert(!f.volts[j] && !p.owners[j]);
            if (i>1) {
                assert(p.fault && p.failed_step);
                assert(!nz_lens_power_up(&p,&io,NzTele));
            }
            assert(nz_lens_power_retire(&p) && !p.fault && !p.failed_step);
            assert(nz_lens_power_up(&p,&io,NzTele));
            assert(nz_lens_power_down(&p,&io,NzTele,true));
            assert(nz_lens_power_retire(&p));
        }
        printf("PASS lens %u ramp, shutdown and %u failed-stage unwinds\n",l,n);
    }
}
