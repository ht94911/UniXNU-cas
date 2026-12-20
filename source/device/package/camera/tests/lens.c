/* SPDX-License-Identifier: MIT */
#include "NezhaCameraLens.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static unsigned writes,fail,wrong;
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
    return ++writes!=fail;
}
static void delay(void *c,uint32_t us) { (void)c; assert(us<=5000); }
static void sensor(enum NzLens lens,unsigned variant)
{
    static uint8_t pack[262144];
    char name[60];
    snprintf(name,sizeof(name),"lens-%u-%u.bin",lens,variant);
    FILE *f=fopen(name,"rb"); assert(f);
    size_t n=fread(pack,1,sizeof(pack),f);fclose(f);
    struct NzSensorBus bus={0,id,send_msg,delay};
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
    assert(nz_sensor_stream(&s,&bus,true) && !nz_sensor_stream(&s,&bus,true));
    assert(nz_sensor_stream(&s,&bus,false) && !nz_sensor_stream(&s,&bus,false));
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
