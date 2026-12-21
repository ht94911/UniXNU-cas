/* SPDX-License-Identifier: MIT */
#include "NezhaCameraQup.h"
#include "GeniI2c.h"
/* Canoe gcc_qupv3_wrap2 shared AHB/core and selected SE clock votes. */
bool nz_qup_start(const struct NzQupVote *io,uint32_t base,struct NzQupLease *lease)
{
    if (!io || !io->set || !io->clear || !io->read || !io->wait_ms || !lease ||
        lease->owned || lease->ready || (base!=0x880000 && base!=0x884000)) return false;
    unsigned engine=base==0x880000?0u:1u;
    unsigned mask=0xfu|(1u<<(4+engine));
    lease->engine=engine;
    if (!io->set(io->context,mask,&lease->owned)) return false;
    const unsigned gates[]={0x232a0,0x2329c,0x23298,0x232b4,engine?0x1e140u:0x1e004u};
    for (unsigned j=0;j<5;++j) {
        for (unsigned i=0;;++i) {
            uint32_t v=io->read(io->context,gates[j]);
            if (v==UINT32_MAX) return false;
            if (!(v&(1u<<31)) || ((v>>28)&7)==2) break;
            if (i==20) return false;
            io->wait_ms(io->context,1);
        }
    }
    lease->ready=true;
    return true;
}
/* The same verified XO/1 and Linux 100 kHz timing as NezhaGeniBoard,
 * restricted to the two wrap2 camera engines in gcc-canoe.c. The shared
 * RCG table is read-only. Never touch a busy or non-I2C engine. */
static bool put(const struct NezhaCameraRegisterIo *r,unsigned off,uint32_t value)
{
    r->write(r->context,off,value);
    return r->read(r->context,off)==value;
}
bool nz_qup_timing(const struct NzQupVote *io,struct NzQupLease *l,const struct NezhaCameraRegisterIo *r)
{
    if (!io || !io->read || !r || !r->read || !r->write || !l || !l->ready ||
        l->configured || l->engine>1) return false;
    uint32_t disable=r->read(r->context,GENI_IF_DISABLE);
    if (((r->read(r->context,GENI_FW_REVISION)>>8)&255)!=GENI_PROTO_I2C ||
        disable==UINT32_MAX || (r->read(r->context,0x40)&0x1001u)) return false;
    if (disable&1u) {
        /* Both wrap2 camera engines returned IF_DISABLE=1, STATUS=0
         * in 175. Do not alter SE registers or touch the GPI rings. */
        l->gpio=true;
        return true;
    }
    l->original_index=r->read(r->context,0x7c);
    l->original_clock=r->read(r->context,GENI_CLK_CFG);
    l->original_scl=r->read(r->context,GENI_SCL_COUNTERS);
    if (l->original_index==UINT32_MAX || l->original_clock==UINT32_MAX ||
        l->original_scl==UINT32_MAX) return false;
    if ((l->original_clock&1) && l->original_scl) return true;
    const unsigned cmd=l->engine?0x1e150:0x1e014;
    uint32_t dfs=io->read(io->context,cmd+0x14);
    if (dfs==UINT32_MAX) return false;
    unsigned n=(dfs&1)?8:1,index=0;
    for (;index<n;++index) {
        unsigned off=(dfs&1)?0x1c+index*4:4;
        uint32_t cfg=io->read(io->context,cmd+off);
        if (cfg==UINT32_MAX) return false;
        if ((cfg&0x371f)==1) break;
    }
    if (index==n) return false;
    l->regs=*r;
    l->configured=true;
    return put(r,0x7c,index) && put(r,GENI_CLK_CFG,(7u<<4)|1) &&
        put(r,GENI_SCL_COUNTERS,(10u<<20)|(12u<<10)|26);
}
bool nz_qup_stop(const struct NzQupVote *io,struct NzQupLease *lease,bool drained)
{
    if (!io || !io->clear || !lease || !drained || lease->engine>1 ||
        (lease->owned&~(0xfu|(1u<<(4+lease->engine))))) return false;
    if (lease->configured) {
        const struct NezhaCameraRegisterIo *r=&lease->regs;
        if (!r->read || !r->write || (r->read(r->context,0x40)&0x1001u) ||
            !put(r,GENI_SCL_COUNTERS,lease->original_scl) ||
            !put(r,GENI_CLK_CFG,lease->original_clock) ||
            !put(r,0x7c,lease->original_index)) return false;
        lease->configured=false;
    }
    if (lease->owned && !io->clear(io->context,lease->owned)) return false;
    *lease=(struct NzQupLease){0};
    return true;
}
