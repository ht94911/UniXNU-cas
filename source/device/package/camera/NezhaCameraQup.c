/* SPDX-License-Identifier: MIT */
#include "NezhaCameraQup.h"
/* Canoe gcc_qupv3_wrap2 shared AHB/core and selected SE clock votes.
 * No RCG rewrite. Refuse a serial engine whose firmware or bit timing
 * is not already valid in geni_i2c_prepare(). */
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
bool nz_qup_stop(const struct NzQupVote *io,struct NzQupLease *lease,bool drained)
{
    if (!io || !io->clear || !lease || !drained || lease->engine>1 ||
        (lease->owned&~(0xfu|(1u<<(4+lease->engine))))) return false;
    if (lease->owned && !io->clear(io->context,lease->owned)) return false;
    *lease=(struct NzQupLease){0};
    return true;
}
