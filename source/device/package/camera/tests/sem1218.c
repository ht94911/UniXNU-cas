#include "NezhaCameraSem1218.h"
#include <assert.h>
#include <stdio.h>
static unsigned n,fail,word,latch;
static int wrong;
static void wait_ms(void *ctx,unsigned ms){(void)ctx;assert(ms<=5);}
static enum NezhaCameraCciStatus check(unsigned m,uint8_t a)
{
    assert(!m && a==0x59);
    return ++n==fail?NezhaCciNack:NezhaCciOk;
}
#define HEAD const struct NezhaCameraRegisterIo *io,unsigned m,uint8_t a,uint16_t reg
#define TAIL struct NezhaCameraCciObservation *o
enum NezhaCameraCciStatus nezha_camera_cci_read_byte(HEAD,uint8_t *v,TAIL)
{
    assert(io && (reg==0x208 || reg==0x200) && o); *v=1; return check(m,a);
}
enum NezhaCameraCciStatus nezha_camera_cci_write_byte(HEAD,uint8_t v,TAIL)
{
    assert(io && o);
    if(reg==0x256) {assert(v<=1);latch=v;}
    else assert((reg==0x202 && v==10) || (reg==0x200 && v<=1));
    return check(m,a);
}
enum NezhaCameraCciStatus nezha_camera_cci_write_word(HEAD,uint16_t v,TAIL)
{
    assert(io && o && !latch && reg==0x254);
    word=(v>>8)|((v&255)<<8);return check(m,a);
}
enum NezhaCameraCciStatus nezha_camera_cci_read(HEAD,uint8_t *v,unsigned count,TAIL)
{
    assert(io && o && latch && reg==0x254 && count==2);
    v[0]=(uint8_t)(word^wrong);v[1]=(uint8_t)(word>>8);return check(m,a);
}
int main(void)
{
    const struct NezhaCameraRegisterIo io={.wait_ms=wait_ms};
    struct NzAuxProfile p={.lens=NzTele,.variant=2,.infinity=12000,.macro=16100};
    struct NezhaCameraCciObservation o={0};
    for (fail=1;fail<=8;fail++){
        struct NzSemAf a={0};n=0;
        assert(!nz_sem_start(&io,&a,&p,&o) && !a.ready && n==fail);
    }
    struct NzSemAf a={0};fail=0;
    assert(nz_sem_start(&io,&a,&p,&o) && a.ready && word==p.infinity);
    for (unsigned i=0;i<=2048;i++) {
        assert(nz_sem_move(&io,&a,i,&o));
        assert(word>=p.infinity && word<=p.macro);
    }
    assert(word==p.macro && !nz_sem_move(&io,&a,2049,&o));
    wrong=1;
    assert(!nz_sem_move(&io,&a,1300,&o) && a.position==2048);
    wrong=0;
    assert(nz_sem_stop(&io,&a,&o) && word==p.infinity && !a.awake);
    p.macro=30000;
    assert(!nz_sem_start(&io,&a,&p,&o));
    puts("PASS SEM1218S: bounded AF, command byte order, readback mismatch, partial writes and park");
}
