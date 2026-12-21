/* SPDX-License-Identifier: MIT */
#include "NezhaCameraLens.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static unsigned writes,fail,wrong,phase,step;
static bool id(void *c,const struct NzModule *m,uint16_t reg,uint16_t *result)
{
    (void)c;
    assert(reg==m->chip_reg);
    *result=m->chip^wrong;
    return true;
}
static bool send_msg(void *c,const struct NzModule *m,const uint8_t *buf,size_t n)
{
    (void)c;
    assert(n>=3 && n<=258 && buf && m->lens!=NzWide);
    if (phase==2 && m->lens==NzFront && step) {
        assert(step<8 && n==3 && (buf[0]==0x32 || buf[0]==0x30));
        ++step;
    } else if (phase) {
        const bool word=m->lens==NzUltra || (phase==1 && m->lens==NzTele);
        if (word && !step) assert(n==4 && !memcmp(buf,"\xfc\xfc\x40\x00",4));
        else {
            assert(step==(unsigned)word && n==(word?4u:3u));
            assert(buf[0]==1 && buf[1]==0 && buf[2]==(phase==1));
            if (word) assert(buf[3]==(m->lens==NzTele?2:0));
        }
        ++step;
    }
    return ++writes!=fail;
}
static void delay(void *c,uint32_t us) { (void)c; assert(us<=5000); }
static unsigned poll_fail,polls;
static bool counter(void *ctx,const struct NzModule *m,uint8_t *v)
{
    (void)ctx;
    assert(phase==2 && m->lens!=NzFront);
    ++polls;
    *v=step?255:0;
    if (poll_fail==1) *v=(uint8_t)~*v;
    return poll_fail!=2;
}
static void sensor(enum NzLens lens,unsigned variant)
{
    static uint8_t pack[262144];
    char name[60];
    snprintf(name,sizeof(name),"lens-%u-%u.bin",lens,variant);
    FILE *f=fopen(name,"rb"); assert(f);
    size_t n=fread(pack,1,sizeof(pack),f);fclose(f);
    struct NzSensorBus bus={0,id,send_msg,delay,counter};
    struct NzSensor s={0};
    writes=0; wrong=0;
    assert(!nz_sensor_prepare(&s,&bus,lens,pack,n-1,variant));
    assert(!nz_sensor_prepare(&s,&bus,lens,pack,n,99));
    wrong=1;
    assert(!nz_sensor_prepare(&s,&bus,lens,pack,n,variant) && !writes);
    wrong=0; fail=5;
    assert(!nz_sensor_prepare(&s,&bus,lens,pack,n,variant) && writes==5 && s.needs_reset);
    assert(!nz_sensor_stream(&s,&bus,true));
    s=(struct NzSensor){0}; writes=fail=0;
    assert(nz_sensor_prepare(&s,&bus,lens,pack,n,variant));
    assert(writes==((unsigned)pack[14]*256+pack[15]));
    if (lens==NzTele) for (unsigned i=1;i<=2;i++) {
        struct NzSensor t=s;
        unsigned previous=writes;
        fail=writes+i;phase=1;step=0;
        assert(!nz_sensor_stream(&t,&bus,true) && !t.streaming && t.needs_reset && step==i);
        assert(!nz_sensor_stream(&t,&bus,true) && step==i);
        fail=0;writes=previous;
    }
    phase=1;step=0;
    assert(nz_sensor_stream(&s,&bus,true) && !nz_sensor_stream(&s,&bus,true));
    assert(step==(lens==NzFront?1u:2u));
    phase=2;step=0;
    if (lens!=NzFront) {
        for (poll_fail=1;poll_fail<=2;++poll_fail) {
            struct NzSensor t=s;
            unsigned saved=writes;
            polls=step=0;
            assert(!nz_sensor_stream(&t,&bus,false) && t.needs_reset && t.streaming);
            assert(polls==(poll_fail==2?1u:lens==NzUltra?31u:151u));
            writes=saved;
        }
        poll_fail=step=0;
    } else {
        for(unsigned i=1;i<=8;++i){
            struct NzSensor t=s;
            unsigned saved=writes;
            fail=writes+i;step=0;
            assert(!nz_sensor_stream(&t,&bus,false) && t.streaming && t.needs_reset);
            writes=saved;
        }
        fail=step=0;
    }
    assert(nz_sensor_stream(&s,&bus,false) && !nz_sensor_stream(&s,&bus,false));
    assert(step==(lens==NzFront?8u:lens==NzUltra?2u:1u));phase=0;
    printf("PASS %s %u transfers including on/off\n",name,writes);
}
int main(void)
{
    sensor(NzFront,0);sensor(NzUltra,0);
    for (unsigned i=0;i<3;++i) sensor(NzTele,i);
    struct NzRoutes r={0};
    const struct NezhaCameraFrameMapping a[]={{0x1000000,0x1000000},{0x2000000,0x1000000}};
    const struct NezhaCameraFrameMapping b[]={{0x3000000,0x1000000},{0x4000000,0x1000000}};
    uint64_t one=nz_reserve(&r,0,NzWide,3,a,2),old=0;
    assert(one && !nz_publish(&r,one,&old));
    assert(nz_first_frame(&r,one,1,90,15728640) && nz_publish(&r,one,&old) && old==0);
    assert(!nz_reserve(&r,1,NzUltra,2,b,2) && !nz_reserve(&r,1,NzTele,4,a,2));
    assert(!nz_reserve(&r,1,NzFront,4,b,2));
    uint64_t tele=nz_reserve(&r,1,NzTele,4,b,2);
    assert(tele && r.paths[1].rdi.layout.stride==5104 && !nz_publish(&r,tele,&old));
    assert(!nz_first_frame(&r,tele,1,80,15728640));
    assert(nz_first_frame(&r,tele,1,80,5104*3072) && !nz_publish(&r,tele,&old));
    assert(nz_first_frame(&r,tele,2,100,5104*3072) && nz_publish(&r,tele,&old) && old==one);
    assert(!nz_release(&r,old,true,false) && !nz_release(&r,old,false,true));
    assert(nz_release(&r,old,true,true) && r.live==tele);
    assert(!nz_first_frame(&r,old,3,102,15728640));
    puts("PASS resource conflict, overlap, stale timestamp, delayed first frame, DMA retirement");
}
