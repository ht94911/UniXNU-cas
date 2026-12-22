/* SPDX-License-Identifier: MIT */
#include "NezhaCameraCci.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
struct Test {
    unsigned master,writes,fail_at;
    uint32_t reg[0x700/4];
};
static uint32_t rd(void *ctx,uint32_t off)
{
    struct Test *t=ctx;
    assert(!(off&3) && off<sizeof(t->reg));
    return t->reg[off/4];
}
static void wr(void *ctx,uint32_t off,uint32_t word)
{
    struct Test *t=ctx;
    unsigned base=(t->master+1)*256;
    assert(off==base+4*(t->writes%5));
    if (++t->writes!=t->fail_at) t->reg[off/4]=word;
}
static void test(unsigned master,unsigned fail)
{
    struct Test t={.master=master};
    struct NezhaCameraRegisterIo io={.context=&t,.read=rd,.write=wr};
    t.reg[0]=NezhaCameraCciCanoeVersion;
    uint32_t *bank=&t.reg[(master+1)*64];
    assert(nezha_camera_cci_standard_timing(&io,master,37500000));
    const uint32_t saved[]={0xc900ae,0xcc00e7,0x1600a2,227,0x163};
    const uint32_t fast[]={0x260038,0x280028,0x160023,62,0x63};
    assert(!memcmp(bank,saved,sizeof(saved)));
    t.writes=0;
    struct NezhaCameraCciObservation obs={0};
    struct NzCciTableClock timing={0};
    unsigned busy[]={0x304+512*master,0x404+512*master,0x11c+256*master};
    for (unsigned i=0;i<3;i++) {
        t.reg[busy[i]/4]=1;
        assert(!nz_cci_table_start(&timing,&io,master,&obs) && !t.writes);
        t.reg[busy[i]/4]=0;
    }
    t.fail_at=fail;
    if (fail>0 && fail<=5) {
        assert(!nz_cci_table_start(&timing,&io,master,&obs));
        assert(!timing.bus && !obs.needs_recovery && t.writes==10 && !memcmp(bank,saved,sizeof(saved)));
        return;
    }
    assert(nz_cci_table_start(&timing,&io,master,&obs));
    assert(t.writes==5 && !memcmp(bank,fast,sizeof(fast)));
    assert(!nz_cci_table_start(&timing,&io,master,&obs) && t.writes==5);
    if (fail==11) obs.needs_recovery=true;
    if (fail==12) t.reg[busy[1]/4]=1;
    if (fail) {
        assert(!nz_cci_table_finish(&timing,&obs) && obs.needs_recovery);
        assert(t.writes==(fail>10?5u:10u));
    } else {
        assert(nz_cci_table_finish(&timing,&obs) && !timing.bus);
        assert(!memcmp(bank,saved,sizeof(saved)) && t.writes==10);
    }
}
int main(void)
{
    for (unsigned m=0;m<=1;m++) for (unsigned fault=0;fault<=12;fault++) test(m,fault);
    puts("PASS CCI0 both clock banks, five-word fast/restore, busy FIFO and all failed readbacks");
}
