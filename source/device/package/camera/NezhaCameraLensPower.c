/* SPDX-License-Identifier: MIT
 * Local sensor board sequences and the live-DT regulator links. GPIO113
 * enables both tele analogue and digital rails. Repeated AF and actuator
 * voltage changes are a ramp from the same client, not extra references. */
#include "NezhaCameraLensPower.h"
struct Step { unsigned rail,mv,ms; };
static const char *const names[NzSupplies]={
    "B1B_E0","B2B_E0","L5M_E1","L4N_E1","L6N_E1","L1N_E1","L3M_E1","L4M_E1",
    "L2M_E1","L6M_E1","gpio113","L3N_E1","L5N_E1"
};
static const struct Step front_up[]={
    {NzBob1,3400,2},{NzBob2,3296,2},{NzFrontAf,2840,1},{NzFrontA,2840,1},
    {NzVio,1800,1},{NzFrontD,1160,1},{NzClock,19200,1},{NzReset,1,10}
};
static const struct Step ultra_up[]={
    {NzBob2,3296,2},{NzUltraAf,3200,10},{NzVio,1800,1},{NzUltraCustom,1800,1},
    {NzUltraA,2200,1},{NzUltraD,1000,1},{NzReset,1,1},{NzClock,19200,8}
};
static const struct Step tele_up[]={
    {NzBob2,3296,2},{NzVio,1800,1},{NzTeleLdo,1,1},{NzTeleLdo,1,1},
    {NzTeleMotion,2200,1},{NzTeleMotion,2650,2},{NzTeleMotion,2800,1},
    {NzTeleAf,2200,1},{NzTeleAf,2650,2},{NzTeleAf,3300,3},
    {NzReset,1,1},{NzClock,19200,10}
};
static const struct Step front_down[]={
    {NzClock,0,1},{NzReset,0,1},{NzFrontD,0,1},{NzVio,0,1},{NzFrontA,0,1},
    {NzFrontAf,0,1},{NzBob2,0,2},{NzBob1,0,2}
};
static const struct Step ultra_down[]={
    {NzClock,0,1},{NzReset,0,0},{NzUltraD,0,1},{NzUltraA,0,1},{NzUltraCustom,0,1},
    {NzVio,0,1},{NzUltraAf,0,1},{NzBob2,0,0}
};
static const struct Step tele_down[]={
    {NzClock,0,3},{NzReset,0,1},{NzTeleAf,0,3},{NzTeleMotion,0,0},{NzTeleLdo,0,1},
    {NzVio,0,1},{NzBob2,0,2}
};
static bool run(struct NzPower *p,const struct NzVoteOps *ops,const struct NzModule *m,
    const struct Step *seq,size_t n)
{
    unsigned lens=m->lens,bit=1u<<lens;
    for (size_t i=0;i<n;++i) {
        unsigned r=seq[i].rail,mv=seq[i].mv,flag=1u<<r;
        if (!mv && !(p->held[lens]&flag)) continue;
        if (mv) { p->failed_step=r+1; p->failed_mv=mv; }
        if (r>=NzSupplies) {
            if (mv) p->held[lens]|=flag;
            if (!ops->pin(ops->context,m,r==NzClock,mv!=0)) return false;
        } else {
            unsigned others=p->owners[r]&~bit;
            if (mv && others && p->mv[r]!=mv) return false;
            if (mv) {
                p->held[lens]|=flag;
                p->owners[r]|=bit;
            }
            if (!others && (p->mv[r]!=mv || !mv)) {
                if (!ops->supply(ops->context,(enum NzSupply)r,names[r],mv)) return false;
                p->mv[r]=mv;
            }
            if (!mv) p->owners[r]&=~bit;
        }
        if (!mv) p->held[lens]&=~flag;
        if (seq[i].ms) ops->wait_ms(ops->context,seq[i].ms);
    }
    return true;
}
static bool valid(const struct NzPower *p,const struct NzVoteOps *io,enum NzLens lens)
{
    return p && io && io->pin && io->supply && io->wait_ms && nz_module(lens) && lens!=NzWide;
}
#define RUN(a) run(p,io,nz_module(lens),a,sizeof(a)/sizeof((a)[0]))
bool nz_lens_power_down(struct NzPower *p,const struct NzVoteOps *io,enum NzLens lens,bool drained)
{
    if (!drained || !valid(p,io,lens)) return false;
    bool ok=lens==NzFront?RUN(front_down):lens==NzUltra?RUN(ultra_down):RUN(tele_down);
    if (!ok || p->held[lens]) { p->fault=true; return false; }
    p->active&=~(1u<<lens);
    return true;
}
bool nz_lens_power_up(struct NzPower *p,const struct NzVoteOps *io,enum NzLens lens)
{
    if (!valid(p,io,lens) || p->fault || p->held[lens] || (p->active&(1u<<lens))) return false;
    if (!io->pin(io->context,nz_module(lens),false,false)) return false;
    bool ok=lens==NzFront?RUN(front_up):lens==NzUltra?RUN(ultra_up):RUN(tele_up);
    if (!ok) {
        p->fault=true;
        (void)nz_lens_power_down(p,io,lens,true);
        return false;
    }
    p->failed_step=p->failed_mv=0;
    p->active|=1u<<lens;
    return true;
}

bool nz_lens_power_retire(struct NzPower *p)
{
    if (!p || p->active) return false;
    for (unsigned i=0;i<sizeof(p->held)/sizeof(p->held[0]);++i)
        if (p->held[i]) return false;
    for (unsigned i=0;i<NzSupplies;++i)
        if (p->owners[i] || p->mv[i]) return false;
    /* Retiring one fully unwound transaction cannot invalidate any
     * other camera owner's state. A failed teardown stays latched. */
    *p=(struct NzPower){0};
    return true;
}
