#include "NezhaCameraCamss1080.h"
#include <assert.h>
#include <stdio.h>
struct fixture {
    uint32_t top,rx,clear_top,clear_rx,mask;
    unsigned waited,requests,acks,late,stuck;
};
static uint32_t read_reg(void *v,uint32_t off)
{
    struct fixture *f=v;
    switch(off) {
    case 0x180:return f->top;
    case 0x1b0:return f->rx;
    case 0x184:return f->mask;
    case 0x1b4:case 0x228:case 0x1a4:case 0x1a0:case 0x224:return 0;
    default:assert(0);return UINT32_MAX;
    }
}
static void write_reg(void *v,uint32_t off,uint32_t val)
{
    struct fixture *f=v;
    switch(off) {
    case 0x188:f->clear_top=val;break;
    case 0x1b8:f->clear_rx=val;break;
    case 0x1a8:case 0x22c:assert(!val);break;
    case 0x110:
        assert(val==1);
        if ((f->top&1) && (f->clear_top&1)) ++f->acks;
        f->rx&=~f->clear_rx;f->top&=~f->clear_top;
        if (f->late && !f->rx) { f->late--;f->rx=0x300000ff; f->top|=4; }
        break;
    case 0x108:assert(val==1);break;
    case 0x10c:
        assert(val==1);++f->requests;
        if (f->stuck) {f->top|=4;f->rx=0x300000ff;}
        else if (!(f->top&4)) f->top|=1;
        break;
    default:assert(0);
    }
}
static void wait_ms(void *v,unsigned ms){((struct fixture *)v)->waited+=ms;}
int main(void)
{
    struct fixture f={.top=4,.rx=0x300000ff,.late=2};
    struct NezhaCameraRegisterIo io={&f,read_reg,write_reg,wait_ms};
    uint32_t status=0;
    assert(nz_csid_quiet_failed_receiver(&io,&io) && !f.top && !f.rx && f.waited==71);
    assert(nezha_camera1080_reset_stopped_paths(&io,&status) && status==1 && f.acks==1);
    f.mask=4;
    assert(!nz_csid_quiet_failed_receiver(&io,&io) && f.requests==1);
    f.mask=1;f.stuck=1;
    assert(!nezha_camera1080_reset_stopped_paths(&io,&status) && status==4 && f.acks==1);
    assert(nz_csid_quiet_failed_receiver(&io,&io) && !f.top);
    assert(!nezha_camera1080_reset_stopped_paths(&io,&status) && f.acks==1);
    f.stuck=0;
    assert(nz_csid_quiet_failed_receiver(&io,&io));
    assert(nezha_camera1080_reset_stopped_paths(&io,&status) && f.acks==2);
    puts("PASS RX residual removal, late packets, masked owners and unacknowledged halt rejection");
}
