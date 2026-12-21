/* SPDX-License-Identifier: MIT */
#include "NezhaCameraLens.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
struct Recorder {
    uint8_t bytes[65536];
    unsigned length,transfers,stop;
};
static bool sensor_id(void *ctx,const struct NzModule *m,uint16_t reg,uint16_t *v)
{
    (void)ctx;
    assert(reg==m->chip_reg);
    *v=m->chip;
    return true;
}
static bool send(void *ctx,const struct NzModule *m,const uint8_t *data,size_t n)
{
    struct Recorder *r=ctx;
    assert(m && r->length+4+n<=sizeof(r->bytes));
    if (++r->transfers==r->stop) return false;
    unsigned pos=r->length;
    r->bytes[pos]=(uint8_t)(n>>8);
    r->bytes[pos+1]=(uint8_t)n;
    memcpy(r->bytes+pos+4,data,n);
    r->length+=4+(unsigned)n;
    return true;
}
static void delay(void *ctx,uint32_t us)
{
    struct Recorder *r=ctx;
    /* Store a separate ordered delay marker. */
    assert(us<=5000 && r->length+4<sizeof r->bytes);
    r->bytes[r->length++]=0;
    r->bytes[r->length++]=0;
    r->bytes[r->length++]=(uint8_t)(us>>8);
    r->bytes[r->length++]=(uint8_t)us;
}
static void lens(enum NzLens lens,unsigned variant)
{
    static uint8_t blob[65536];
    static struct Recorder ref,got;
    char name[64];snprintf(name,sizeof name,"lens-%u-%u.bin",lens,variant);
    FILE *f=fopen(name,"rb");assert(f);
    size_t n=fread(blob,1,sizeof blob,f);assert(feof(f));fclose(f);
    memset(&ref,0,sizeof ref);
    struct NzSensor s={0};
    struct NzSensorBus b={.ctx=&ref,.read_id=sensor_id,.write=send,.delay_us=delay};
    assert(nz_sensor_prepare(&s,&b,lens,blob,n,variant));
    b.ctx=&got;
    for(unsigned batch=1;batch<=32;batch++){
        memset(&got,0,sizeof got);
        s=(struct NzSensor){0};
        struct NzWarmup w={0};
        assert(nz_warm_begin(&w,42,&s,&b,lens,blob,n,variant));
        assert(!nz_warm_cancel(&w,41));
        assert(nz_warm_step(&w,41,1)==NzWarmRejected && !got.transfers);
        assert(nz_warm_step(&w,42,33)==NzWarmRejected && !got.transfers);
        while(w.remaining){
            assert(!s.streaming && !s.standby && !nz_sensor_stream(&s,&b,true));
            unsigned before=got.transfers;
            enum NzWarmStatus status=nz_warm_step(&w,42,batch);
            assert(status==(s.standby?NzWarmReady:NzWarmPending));
            assert(got.transfers>before && got.transfers<=before+batch);
        }
        assert(s.standby && !w.lease && !s.needs_reset && got.length==ref.length);
        assert(!memcmp(got.bytes,ref.bytes,ref.length));
    }
    for(unsigned stop=1;stop<ref.transfers;stop+=97){
        memset(&got,0,sizeof got);
        s=(struct NzSensor){0};
        struct NzWarmup w={0};got.stop=stop;
        assert(nz_warm_begin(&w,15,&s,&b,lens,blob,n,variant));
        enum NzWarmStatus status;
        do { status=nz_warm_step(&w,15,3); }while(status==NzWarmPending);
        assert(status==NzWarmFault && got.transfers==stop && s.needs_reset && !s.standby);
        assert(!nz_sensor_stream(&s,&b,true) && nz_warm_step(&w,15,3)==NzWarmRejected);
    }
    memset(&got,0,sizeof got);s=(struct NzSensor){0};
    struct NzWarmup w={0};
    assert(nz_warm_begin(&w,11,&s,&b,lens,blob,n,variant));
    assert(nz_warm_step(&w,11,8)==NzWarmPending && nz_warm_cancel(&w,11));
    assert(!nz_sensor_stream(&s,&b,true) && s.needs_reset);
    printf("PASS lens %u: %u transfers, 32 slice sizes, interruption, stale token, NACK and no premature stream-on\n",lens,ref.transfers);
}
int main(void){ lens(NzUltra,0);lens(NzTele,2);lens(NzFront,0); }
