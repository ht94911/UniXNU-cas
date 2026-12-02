/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Production board resource lease, bus open/close and original-temp read.
 * SOCCP callbacks below fail if used: these cases request only one BQ word. */
#include "NezhaPowerBoard.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static struct {
    unsigned opened,closed,transfers,votes_on,votes_off,read32;
    uint16_t raw;int mode;uint64_t ms;
} state;
static int lease(void *v,uint64_t id){assert(v==&state&&id==7);return state.mode!=6;}
static int read32(void *v,uint64_t id,uint64_t pa,uint32_t *out)
{
    assert(v==&state&&id==7);++state.read32;
    if(state.mode==7)return EIO;
    *out=pa==0xa94068?3u<<8:pa==0xa94064?1:0;return 0;
}
static int vote(void *v,uint64_t id,int on)
{
    assert(v==&state&&id==7);
    if(on){++state.votes_on;return state.mode==1?EIO:0;}
    ++state.votes_off;return state.mode==9?EIO:0;
}
static int dma(void *v,uint64_t id,uint32_t sid,uint64_t pa,uint32_t bytes)
{(void)v;(void)id;(void)sid;(void)pa;(void)bytes;assert(0);return EIO;}
static uint64_t now(void *v){assert(v==&state);return state.ms;}
static void pause_us(void *v,uint32_t us){(void)v;(void)us;assert(0);}
int np_gpi_open(NpGpi *g,uint64_t pa,uint32_t bytes,uint32_t ee,uint32_t gpii,uint32_t se,uint32_t proto)
{
    assert(pa==0xa00000&&bytes==0x60000&&ee==0x10000&&gpii==1&&se==5&&proto==3);
    ++state.opened;g->open=g->owned=true;state.ms+=2;
    return state.mode==2?EIO:0;
}
int np_gpi_close(NpGpi *g)
{
    ++state.closed;state.ms+=1;
    if(state.mode==4){g->poisoned=true;return EIO;}
    g->owned=g->open=false;return 0;
}
int np_gpi_i2c(NpGpi *g,const PgpiI2cClock *clock,uint8_t addr,const uint8_t *w,unsigned nw,uint8_t *r,unsigned nr)
{
    assert(g->open&&g->owned&&clock->clk_div==2&&addr==0x55);
    /* A 0x06 temperature request would fail this actual transfer assertion. */
    assert(nw==1&&w[0]==0x1e&&nr==2&&r);++state.transfers;state.ms+=3;
    if(state.mode==3){r[0]=0x44;return EIO;}
    r[0]=(uint8_t)state.raw;r[1]=(uint8_t)(state.raw>>8);
    if(state.mode==5)state.ms=995;
    return 0;
}
int np_soccp_attach(NpSoccp *s,volatile uint8_t *mem,uint32_t bytes,const NpSoccpIo *io)
{(void)s;(void)mem;(void)bytes;(void)io;assert(0);return EIO;}
int np_soccp_poll(NpSoccp *s){(void)s;assert(0);return EIO;}
int np_soccp_send(NpSoccp *s,const uint8_t *p,uint32_t n){(void)s;(void)p;(void)n;assert(0);return EIO;}
void np_soccp_quiesce(NpSoccp *s){(void)s;assert(0);}
int np_soccp_resume(NpSoccp *s){(void)s;assert(0);return EIO;}
void np_power27_link(int up,uint64_t epoch){(void)up;(void)epoch;assert(0);}
void np_power27_receive(uint64_t epoch,const uint8_t *p,uint32_t n){(void)epoch;(void)p;(void)n;assert(0);}
int np_power27_write_allowed(const uint8_t *p,uint32_t n){(void)p;(void)n;assert(0);return 0;}
int main(int argc,char **argv)
{
    assert(argc==2);state.mode=atoi(argv[1]);assert(state.mode>=0&&state.mode<=13);
    state.raw=3081;state.ms=1000;
    if(state.mode==10)state.raw=1450;
    if(state.mode==11)state.raw=4010;
    if(state.mode==12)state.raw=1449;
    if(state.mode==13)state.raw=4011;
    NpPowerBoard board;NpPowerOps ops={0};NpBoardResources resources={0};
    resources.context=&state;resources.lease=7;resources.gpii=1;
    resources.stock_clock=(PgpiI2cClock){2,12,11,22,0};
    resources.lease_valid=lease;resources.read32=read32;resources.gauge_vote=vote;
    resources.dma_identity=dma;resources.now_ms=now;resources.pause_us=pause_us;
    assert(!np_board_prepare(&board,&resources,&ops));
    if(state.mode==8)board.suspend=1;
    NpBoardTemperatureReading out;memset(&out,0xaa,sizeof(out));
    const int result=np_board_read_original_temperature(&board,&out);
    if(!state.mode||state.mode==10||state.mode==11){
        const int32_t expected=((int32_t)state.raw-2730)*100;
        assert(!result&&out.valid&&!out.error&&out.raw==state.raw&&out.milli_c==expected);
        assert(out.begin_ms==1000&&out.end_ms==1006&&state.opened==1&&state.closed==1&&state.transfers==1);
        assert(state.votes_on==1&&state.votes_off==1&&!board.vote&&!board.quarantine);
    }else{
        assert(result&&!out.valid&&out.error==result);
        assert(state.transfers<=1&&state.opened<=1&&state.closed<=1);
        if(state.mode==1||state.mode==6||state.mode==7||state.mode==8)assert(!state.transfers&&!state.opened);
        if(state.mode==2)assert(!state.transfers&&state.opened==1&&state.closed==1);
        if(state.mode==3)assert(!out.raw&&!out.milli_c&&state.transfers==1&&state.closed==1);
        if(state.mode==4)assert(board.quarantine&&board.vote&&state.votes_off==0);
        if(state.mode==5)assert(out.end_ms<out.begin_ms&&result==EIO);
        if(state.mode==6||state.mode==8)assert(result==EACCES&&!state.votes_on);
        if(state.mode==9)assert(board.quarantine&&board.vote&&state.transfers==1&&out.raw==3081);
        if(state.mode==12||state.mode==13)assert(result==ERANGE&&out.raw==state.raw&&!out.milli_c&&state.transfers==1);
    }
    printf("{\"case\":%d,\"result\":%d,\"valid\":%u,\"raw\":%u,\"milli_c\":%d,\"begin_ms\":%llu,\"end_ms\":%llu,\"transfers\":%u,\"opened\":%u,\"closed\":%u,\"vote_on\":%u,\"vote_off\":%u,\"quarantine\":%u}\n",
        state.mode,result,out.valid,out.raw,out.milli_c,(unsigned long long)out.begin_ms,(unsigned long long)out.end_ms,
        state.transfers,state.opened,state.closed,state.votes_on,state.votes_off,(unsigned)board.quarantine);
    return 0;
}
