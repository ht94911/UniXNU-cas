#include <assert.h>
#include <stdio.h>
#include "NezhaCameraQup.h"
static unsigned votes,stalled,waits;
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
    puts("PASS QUP2 clock ownership and bounded halt");
}
