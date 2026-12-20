#include <assert.h>
#include <stdio.h>
#include "NezhaCameraQup.h"
#include "GeniI2c.h"
static unsigned votes,stalled,waits;
static uint32_t reg[0x280/4],ignore,invalid_root,changes;
static uint32_t get(void *v,unsigned off) {
    (void)v;assert(off<sizeof(reg) && !(off&3));
    return reg[off/4];
}
static void put(void *v,unsigned off,uint32_t value) {
    (void)v;assert(off==0x7c || off==GENI_CLK_CFG || off==GENI_SCL_COUNTERS);
    if (off!=ignore) reg[off/4]=value;
    ++changes;
}
static bool take(void *v,unsigned bits,unsigned *owned)
{
    (void)v; *owned=bits&~votes;votes|=bits;return true;
}
static bool drop(void *v,unsigned bits)
{
    (void)v;votes&=~bits;return true;
}
static uint32_t read32(void *v,unsigned off)
{
    (void)v;
    if (invalid_root && off>=0x1e030 && off<=0x1e04c) return 0;
    if (off>=0x1e16c && off<=0x1e188) return off==0x1e174;
    return off==stalled?0x80000000u:1;
}
static void wait_ms(void *v,unsigned ms){(void)v;waits+=ms;}
int main(void)
{
    struct NzQupVote io={0,take,drop,read32,wait_ms};
    struct NzQupLease lease={0};
    votes=0x80000003;
    assert(!nz_qup_start(&io,0x941b000,&lease));
    assert(nz_qup_start(&io,0x884000,&lease) && votes==0x8000002f);
    assert(!nz_qup_stop(&io,&lease,false));
    assert(nz_qup_stop(&io,&lease,true) && votes==0x80000003);
    stalled=0x1e004;
    assert(!nz_qup_start(&io,0x880000,&lease) && waits==20);
    assert(nz_qup_stop(&io,&lease,true) && votes==0x80000003);
    const struct NezhaCameraRegisterIo r={0,get,put,wait_ms};
    stalled=0;
    for (unsigned i=0;i<2;++i) {
        assert(nz_qup_start(&io,i?0x884000:0x880000,&lease));
        reg[GENI_FW_REVISION/4]=0;
        changes=0;
        assert(!nz_qup_timing(&io,&lease,&r) && !changes);
        reg[GENI_FW_REVISION/4]=GENI_PROTO_I2C<<8;
        reg[0x40/4]=1;
        assert(!nz_qup_timing(&io,&lease,&r) && !changes);
        reg[0x40/4]=0;
        if (!i) {
            invalid_root=1;
            assert(!nz_qup_timing(&io,&lease,&r) && !changes);
            invalid_root=0;
        }
        reg[0x7c/4]=6;
        assert(nz_qup_timing(&io,&lease,&r) && changes==3);
        assert(reg[0x7c/4]==(i?2u:0u) && reg[GENI_CLK_CFG/4]==0x71 && reg[GENI_SCL_COUNTERS/4]==0xa0301a);
        reg[0x40/4]=1;
        assert(!nz_qup_stop(&io,&lease,true) && lease.configured);
        reg[0x40/4]=0;
        assert(nz_qup_stop(&io,&lease,true) && votes==0x80000003);
        assert(reg[0x7c/4]==6 && !reg[GENI_CLK_CFG/4] && !reg[GENI_SCL_COUNTERS/4]);
    }
    assert(nz_qup_start(&io,0x884000,&lease));
    ignore=GENI_CLK_CFG;
    assert(!nz_qup_timing(&io,&lease,&r) && lease.configured);
    ignore=0;
    assert(nz_qup_stop(&io,&lease,true) && reg[0x7c/4]==6);
    assert(nz_qup_start(&io,0x880000,&lease));
    changes=0;
    reg[GENI_CLK_CFG/4]=0x31;
    reg[GENI_SCL_COUNTERS/4]=0x88013;
    assert(nz_qup_timing(&io,&lease,&r) && !changes && !lease.configured);
    assert(nz_qup_stop(&io,&lease,true) && !changes);
    puts("PASS camera wrap2 I2C XO timing, missing protocol, partial write rollback and existing boot timing");
    puts("PASS QUP2 clock ownership and bounded halt");
}
