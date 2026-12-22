/* SPDX-License-Identifier: MIT */
#include "NezhaCameraDma.h"
#include "NezhaCameraLens.h"
#include <stdio.h>
#include <string.h>
#include <assert.h>

enum { MaxPages=80, Parts=2 };
static uint64_t tables[MaxPages*512];
static ArmSmmu4KRange ranges[Parts*NzDmaMaxReceivers*NezhaCameraRdi1080MaxFrames];
static uint64_t lookup(const struct NzRearDmaPlan *plan,uint64_t va)
{
    const uint64_t phys_mask=UINT64_C(0x0000fffffffff000);
    uint64_t root=plan->tables.root_physical,table=root;
    for(unsigned level=plan->tables.start_level;level<4;level++) {
        assert(table>=root && (table-root)/4096<plan->tables.table_pages);
        unsigned shift=12+9*(3-level);
        uint64_t entry=tables[(table-root)/8+((va>>shift)&511u)];
        if (!entry) return 0;
        assert((entry&3)==3);
        if(level==3) {
            assert((entry&(UINT64_C(3)<<53))==(UINT64_C(3)<<53) && !(entry&(7u<<2)));
            return (entry&phys_mask)|(va&4095);
        }
        table=entry&phys_mask;
    }
    assert(0);return 0;
}
static void check(unsigned paths,unsigned bits)
{
    struct NzRearDmaPlan plan;
    unsigned frames=paths*3,count=frames*Parts;
    ArmSmmu4KConfig cfg={32,bits,0x80200000,frames*(NzDmaRawBytes/4096)};
    for(unsigned i=0;i<frames;i++) {
        uint64_t va=(i+1u)*NzDmaSpacing,pa=UINT64_C(0x180000000)+i*(32u<<20);
        ranges[i*2]=(ArmSmmu4KRange){va,pa,7u<<20,3,0,2};
        ranges[i*2+1]=(ArmSmmu4KRange){va+(7u<<20),pa+(16u<<20),8u<<20,3,0,2};
    }
    memset(tables,0x5e,sizeof(tables));
    assert(nz_rear_dma_plan(&cfg,paths,ranges,count,tables,32,&plan)==ArmSmmu4KCapacity);
    assert(!plan.paths && !plan.tables.table_pages);
    uint64_t pa=ranges[7].physical;
    ranges[7].physical=ranges[0].physical+4096;
    assert(nz_rear_dma_plan(&cfg,paths,ranges,count,tables,MaxPages,&plan)==ArmSmmu4KOverlap);
    ranges[7].physical=cfg.table_physical;
    assert(nz_rear_dma_plan(&cfg,paths,ranges,count,tables,MaxPages,&plan)==ArmSmmu4KOverlap);
    ranges[7].physical=pa;
    ranges[6].iova-=4096;
    assert(nz_rear_dma_plan(&cfg,paths,ranges,count,tables,MaxPages,&plan)==ArmSmmu4KBadRange);
    ranges[6].iova+=4096;
    assert(nz_rear_dma_plan(&cfg,paths,ranges,count-1,tables,MaxPages,&plan)==ArmSmmu4KBadRange);
    for(unsigned i=0;i<MaxPages*512;i++) assert(tables[i]==UINT64_C(0x5e5e5e5e5e5e5e5e));
    assert(nz_rear_dma_plan(&cfg,paths,ranges,count,tables,MaxPages,&plan)==ArmSmmu4KSuccess);
    assert(plan.paths==paths && plan.tables.leaf_pages==cfg.leaf_budget);
    for(unsigned i=0;i<count;i++) {
        const ArmSmmu4KRange *r=ranges+i;
        for(uint64_t j=0;j<r->bytes;j+=4096) assert(lookup(&plan,r->iova+j)==r->physical+j);
    }
    for(unsigned i=0;i<frames;i++) {
        uint64_t va=plan.frames[i].iova;
        assert(!lookup(&plan,va-4096));
        for(unsigned j=NzDmaRawBytes;j<NzDmaSpacing;j+=4096) assert(!lookup(&plan,va+j));
    }
    struct NzRoutes routes={0};
    uint64_t wide=nz_reserve(&routes,0,NzWide,1,plan.frames,3);
    uint64_t ultra=nz_reserve(&routes,1,NzUltra,2,plan.frames+3,3);
    assert(wide && ultra && !nz_release(&routes,ultra,false,true));
    assert(!nz_release(&routes,ultra,true,false) && nz_release(&routes,ultra,true,true));
    uint64_t tele=nz_reserve(&routes,1,NzTele,2,plan.frames+(paths==3?6:3),3);
    assert(tele && tele!=ultra && routes.paths[1].rdi.layout.stride==5104);
    assert(routes.paths[0].token==wide && routes.paths[0].rdi.layout.stride==5120);
    printf("PASS %u paths, %u-bit PA: %zu table pages, %zu leaves, %u unmapped guard pages\n",
        paths,bits,plan.tables.table_pages,plan.tables.leaf_pages,frames*256);
}
int main(void)
{
    for(unsigned n=2;n<=3;n++) {check(n,36);check(n,40);}
}
