/* SPDX-License-Identifier: MIT */
#include "NezhaCameraOvx10500u.h"
#include <assert.h>
#include <stdio.h>
static unsigned n,fail,bad;
enum NezhaCameraCciStatus nezha_camera_cci_read(const struct NezhaCameraRegisterIo *bus,
    unsigned master,uint8_t slave,uint16_t reg,uint8_t *b,unsigned count,struct NezhaCameraCciObservation *o)
{
    ++n;
    assert(bus && master==1 && slave==0x10 && !o->needs_recovery);
    assert((n==1 && reg==0x100 && count==1) || (n==2 && reg==0x3808 && count==2) ||
        (n==3 && reg==0x380a && count==2));
    if (fail==n) {o->needs_recovery=true;return NezhaCciNack;}
    b[0]=n==1?0:n==2?16:12;
    if (bad==n) ++b[0];
    if (n!=1) b[1]=0;
    return NezhaCciOk;
}
enum NezhaCameraCciStatus nezha_camera_cci_read_byte(const struct NezhaCameraRegisterIo *bus,
    unsigned master,uint8_t slave,uint16_t reg,uint8_t *b,struct NezhaCameraCciObservation *o)
{
    return nezha_camera_cci_read(bus,master,slave,reg,b,1,o);
}
int main(void)
{
    const struct NezhaCameraRegisterIo bus={0};
    for (unsigned i=0;i<7;i++) {
        n=0;fail=i<=3?i:0;bad=i>3?i-3:0;
        bool good=true;
        struct NezhaCameraCciObservation o={0};
        int rc=nz_ovx_check_parked(&bus,&o,&good);
        assert(good==(i==0));
        assert(rc==(fail?NezhaCciNack:bad==1?NezhaCciBusy:NezhaCciOk));
        assert(n==(fail?fail:bad==1?1:3) && o.needs_recovery==(fail!=0));
    }
    puts("PASS OVX stopped mode readback, streaming gate, wrong geometry and three NACK points");
}
