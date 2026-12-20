/* SPDX-License-Identifier: MIT
 * Link with -ffunction-sections -Wl,--gc-sections, NezhaCameraProfile.c
 * and NezhaCameraOvx10500u.c. Input is the local camera resource. */
#include "NezhaCameraProfile.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static struct NezhaCameraOvxModeWrite table[2048];
static size_t count,done,groups,fail,delays,bursts;
static unsigned depth;

static enum NezhaCameraCciStatus finish(unsigned n,struct NezhaCameraCciObservation *obs)
{
    if (++groups==fail) {
        obs->needs_recovery=true;
        return NezhaCciNack;
    }
    done+=n;
    return NezhaCciOk;
}
enum NezhaCameraCciStatus nezha_camera_cci_write_bytes(
    const struct NezhaCameraRegisterIo *io,unsigned master,uint8_t slave,
    const struct NezhaCameraCciByteWrite *items,unsigned n,struct NezhaCameraCciObservation *obs)
{
    assert(io && master==1 && slave==16 && n>=2 && n<=16 && done+n<=count);
    assert(depth==NezhaCameraCciCanoeQueue0Words);
    for (unsigned j=0;j<n;++j) {
        const struct NezhaCameraOvxModeWrite *e=&table[done+j];
        assert(e->reg==items[j].reg && e->value==items[j].value && !e->burst && !e->delay_ms);
        assert(e->reg>=0x200 && (e->reg<0x3200 || e->reg>0x320f));
    }
    return finish(n,obs);
}
enum NezhaCameraCciStatus nezha_camera_cci_write_byte(
    const struct NezhaCameraRegisterIo *io,unsigned master,uint8_t slave,
    uint16_t reg,uint8_t val,struct NezhaCameraCciObservation *obs)
{
    assert(io && master==1 && slave==16 && done<count);
    assert(table[done].reg==reg && table[done].value==val && !table[done].burst);
    return finish(1,obs);
}
enum NezhaCameraCciStatus nezha_camera_cci_write_burst(
    const struct NezhaCameraRegisterIo *io,unsigned master,uint8_t slave,
    uint16_t reg,const uint8_t *data,size_t bytes,unsigned words,struct NezhaCameraCciObservation *obs)
{
    assert(io && master==1 && slave==16 && done<count && depth==words);
    assert(table[done].reg==reg && table[done].burst==data && table[done].burst_bytes==bytes);
    ++bursts;
    return finish(1,obs);
}
static void delay(void *ctx,unsigned ms)
{
    assert(!ctx && done && ms && table[done-1].delay_ms==ms);
    ++delays;
}
static void run(unsigned queue_depth, size_t inject)
{
    done=groups=delays=bursts=0;
    depth=queue_depth;fail=inject;
    const struct NezhaCameraRegisterIo io={.wait_ms=delay};
    struct NezhaCameraCciObservation obs;
    size_t applied;
    int rc=nezha_camera_ovx10500u_apply_mode(&io,table,count,depth,&applied,&obs);
    assert(done==applied);
    if (inject) assert(groups==fail && done<count && rc==NezhaCciNack && obs.needs_recovery);
    else assert(done==count && !rc && !obs.needs_recovery);
}
int main(int argc,char **argv)
{
    assert(argc==2);
    static _Alignas(4) uint8_t bytes[NezhaCameraProfileCapacity];
    FILE *fp=fopen(argv[1],"rb");
    assert(fp && fread(bytes,1,sizeof(bytes),fp)==sizeof(bytes) && fgetc(fp)==EOF);
    fclose(fp);
    struct NezhaCameraProfile p;
    assert(nezha_camera_profile_open(bytes,sizeof(bytes),&p));
    for (unsigned vendor=3;vendor<=7;vendor+=4) for (unsigned rev=0x41;rev<=0x45;rev+=4) {
        assert(nezha_camera_profile_revision_writes(&p,vendor,rev,table,2048,&count));
        run(32,0);
        assert(groups==count);
        size_t old_delays=delays,old_bursts=bursts;
        run(1024,0);
        assert(groups<count/10 && delays==old_delays && bursts==old_bursts);
        const size_t n=groups;
        for (size_t i=1;i<=n;++i) run(1024,i);
        printf("PASS vendor %u rev %02x: %zu operations, %zu submissions, all failure boundaries\n",vendor,rev,count,n);
    }
    for (unsigned j=0;j<35;++j)
        table[j]=(struct NezhaCameraOvxModeWrite){.reg=0x2400+j,.value=j};
    table[7].delay_ms=8;table[23].reg=0x103;table[30].reg=0x3208;
    count=35;
    run(1024,0);
    assert(delays==1 && groups==7);
    table[33].reg=0x100;
    struct NezhaCameraCciObservation obs;
    const struct NezhaCameraRegisterIo io={.wait_ms=delay};
    size_t applied=99;
    groups=0;
    assert(nezha_camera_ovx10500u_apply_mode(&io,table,count,1024,&applied,&obs)==NezhaCciInvalid);
    assert(!groups && !applied);
}
