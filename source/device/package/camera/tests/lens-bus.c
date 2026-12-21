#include "NezhaCameraLensBus.h"
#include <assert.h>
#include <stdio.h>
struct Fake {unsigned data,status,last,slave,writes;bool timeout,controls;};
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
    if(i==GENI_TX_FIFO){
        s->last=x;s->status=GENI_M_CMD_DONE;
        if(s->controls){
            switch (x) {
            case 0x4038:case 0x0035:case 0x0935:case 0x0b35:case 0x0c35:s->data=0;break;
            case 0x0e38:s->data=0x13;break;
            case 0x0f38:s->data=0x8e;break;
            case 0x0135:s->data=0x05;break;
            case 0x0235:s->data=0x80;break;
            case 0x0835:s->data=0x02;break;
            case 0x0a35:s->data=1;break;
            case 0x4003:s->data=0xd415;break;
            case 0x0202:s->data=0x8005;break;
            case 0x0402:s->data=0x4000;break;
            case 0x0e02:s->data=1;break;
            default:assert(0);
            }
        }
    }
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
        f.controls=true;
        struct NezhaCameraOvxControlReadback snap={0};
        assert(nz_lens_read_ae(&b,&snap));
        assert(snap.bytes_read==(i==1?11u:8u) && snap.exposure_lines==1408 &&
            snap.frame_lines==(i==1?5006u:5588u) && snap.analog_gain_q8==512 &&
            snap.digital_gain_q10==1024);
        f.controls=false;
        f.timeout=true;
        assert(!b.ops.read_id(&b,m,m->chip_reg,&chip) && b.failed && b.geni.timeouts);
        unsigned writes=f.writes;
        assert(!b.ops.write(&b,m,msg,4) && f.writes==writes);
    }
    puts("PASS GENI repeated start, 8/16-bit transfers, timeout/abort and bus quarantine");
    return 0;
}
