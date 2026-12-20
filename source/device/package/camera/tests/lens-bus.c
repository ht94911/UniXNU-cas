#include "NezhaCameraLensBus.h"
#include <assert.h>
#include <stdio.h>
struct Fake {unsigned data,status,last,slave,writes;bool timeout;};
static uint32_t rd(void *v,uint32_t i)
{
    struct Fake *s=v;
    switch(i) {
    case GENI_FW_REVISION:return GENI_PROTO_I2C<<8;
    case GENI_CLK_CFG:case GENI_SCL_COUNTERS:case GENI_RX_FIFO_STATUS:return 1;
    case GENI_RX_FIFO:return s->data;
    case GENI_M_IRQ_STATUS:return s->timeout?0:s->status;
    default:return 0;
    }
}
static void wr(void *v,uint32_t i,uint32_t x)
{
    struct Fake *s=v; ++s->writes;
    if(i==GENI_M_IRQ_CLEAR)s->status&=~x;
    if(i==GENI_M_CMD0) {
        s->slave=(x>>9)&127;
        s->status=x>>27==GENI_OP_WRITE?GENI_M_TX_WATERMARK:GENI_M_CMD_DONE;
    }
    if(i==GENI_TX_FIFO){s->last=x;s->status=GENI_M_CMD_DONE;}
}
static void wait(void *v,unsigned n){(void)v;(void)n;}
int main(void)
{
    for (unsigned i=1;i<=3;i+=2) {
        const struct NzModule *m=nz_module(i);
        struct Fake f={.data=(m->chip>>8)|(m->chip<<8)};
        struct NezhaCameraRegisterIo io={&f,rd,wr,wait};
        struct NzLensBus b;
        assert(!nz_lens_bus_bind(&b,i,m->base^4,&io,wait) && !f.writes);
        assert(nz_lens_bus_bind(&b,i,m->base,&io,wait));
        uint16_t chip=0;
        assert(b.ops.read_id(&b,m,m->chip_reg,&chip) && chip==m->chip && f.slave==m->address);
        uint8_t msg[]={0x12,0x34,0x56,0x78};
        assert(b.ops.write(&b,m,msg,m->value_bytes+2u));
        assert(f.last==(i==1?0x563412u:0x78563412u));
        f.timeout=true;
        assert(!b.ops.read_id(&b,m,m->chip_reg,&chip) && b.failed && b.geni.timeouts);
        unsigned writes=f.writes;
        assert(!b.ops.write(&b,m,msg,4) && f.writes==writes);
    }
    puts("PASS GENI repeated start, 8/16-bit transfers, timeout/abort and bus quarantine");
    return 0;
}
