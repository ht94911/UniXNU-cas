/* SPDX-License-Identifier: MIT */
#include "NezhaCameraLensBus.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
/* Model an open drain 16-bit-address sensor, including its ACK phases.
 * No response on the wire is used as a sensor ID until all bits arrive. */
struct Sim {
    unsigned base,id,address,level[2],phase,bit,octet,n,ticks,stops,starts;
    unsigned fail,stuck,stretch,readbit,sda_writes;
    uint8_t bytes[32];
};
static uint32_t rd(void *ctx,unsigned off)
{
    struct Sim *s=ctx;
    unsigned line=(off-s->base)/4096;
    assert(line<=1 && (off&4095)==4);
    if (line) {
        if (s->stretch) { --s->stretch;return 0; }
        return s->level[1];
    }
    if (s->stuck) return 0;
    if (!s->phase || !s->level[1] || !s->bit) return s->level[0];
    unsigned pos=(s->bit-1)%9;
    if (s->phase==2) {
        if (pos==8) return s->level[0];
        unsigned at=s->readbit++;
        return at<16?((s->id>>(15-at))&1):1;
    }
    if (pos==8) return s->fail==s->n;
    return s->level[0];
}
static void wr(void *ctx,unsigned off,uint32_t data)
{
    struct Sim *s=ctx;
    unsigned line=(off-s->base)/4096;
    assert(line<=1 && !(off&4095) && (data==3 || data==515));
    unsigned old=s->level[line];
    s->level[line]=!(data&512);
    if (!line) ++s->sda_writes;
    if (old==s->level[line]) return;
    if (!line && s->level[1]) {
        if (!s->level[0]) {
            s->starts++;s->phase=1;s->bit=s->octet=0;
        } else {
            s->stops++;s->phase=0;s->bit=0;
        }
    }
    if (line && s->phase && s->level[1]) {
        unsigned pos=s->bit++%9;
        if (s->phase==1 && pos<8) s->octet=(s->octet<<1)|s->level[0];
        if (s->phase==1 && pos==8) {s->bytes[s->n++%32]=(uint8_t)s->octet;s->octet=0;}
    }
    if (line && !s->level[1] && s->phase==1 && s->bit==9 &&
        s->bytes[(s->n-1)%32]==((s->address<<1)|1)) {
        s->phase=2;s->bit=0;
    }
}
static void delay(void *ctx,unsigned us) { ((struct Sim *)ctx)->ticks+=us; }
int main(void)
{
    for (unsigned lens=1;lens<=3;lens+=2) {
        const struct NzModule *m=nz_module(lens);
        struct Sim t={.base=lens==NzFront?0x4000:0,.id=m->chip,.address=m->address,.level={1,1}};
        struct NezhaCameraRegisterIo io={&t,rd,wr,delay};
        struct NzGpioI2c x={.gpio=&io,.wait_us=delay,.offset={t.base,t.base+4096},.released={3,3}};
        struct NzLensBus b;
        assert(nz_lens_gpio_bind(&b,lens,&x));
        uint16_t id=0;
        t.stretch=3;
        assert(b.ops.read_id(&b,m,m->chip_reg,&id) && id==m->chip && t.readbit==16);
        assert(t.starts==2 && t.stops==1 && t.n==4 && t.bytes[0]==m->address*2 &&
            t.bytes[1]==m->chip_reg>>8 && t.bytes[2]==(m->chip_reg&255) && t.bytes[3]==m->address*2+1);
        uint8_t write[]={0x30,0x14,0x37,0x59};
        assert(b.ops.write(&b,m,write,sizeof(write)) && !memcmp(t.bytes+5,write,4));
        assert(t.starts==3 && t.stops==2 && t.level[0] && t.level[1]);
        t.fail=t.n+1;
        assert(!b.ops.write(&b,m,write,4) && t.stops==3 && b.wire.error==5);
        t.stuck=1;unsigned starts=t.starts;
        assert(!nz_wire_xfer(&x,m->address,write,4,NULL) && t.starts==starts && x.error==3);
        t.stuck=0;t.stretch=251;x.error=0;
        assert(!nz_wire_xfer(&x,m->address,write,4,NULL) && t.starts==starts && x.error==2);
        t.stretch=0;t.fail=0;x.error=0;t.readbit=0;
        assert(nz_lens_gpio_bind(&b,lens,&x));
        char name[48];snprintf(name,sizeof(name),"lens-%u-0.bin",lens);
        static uint8_t program[131072];
        FILE *f=fopen(name,"rb");assert(f);
        size_t n=fread(program,1,sizeof(program),f);fclose(f);
        struct NzSensor sensor={0};
        unsigned before=t.ticks,data_before=t.sda_writes;
        assert(nz_sensor_prepare(&sensor,&b.ops,lens,program,n,0));
        unsigned elapsed=t.ticks-before;
        unsigned data_writes=t.sda_writes-data_before;
        assert(elapsed<(lens==1?310000u:1050000u));
        assert(data_writes<(lens==1?1884u*36u:5344u*45u));
        printf("PASS lens %u requested delays=%u us SDA writes=%u\n",lens,elapsed,data_writes);
        assert(nz_sensor_stream(&sensor,&b.ops,true) && nz_sensor_stream(&sensor,&b.ops,false));
        assert(b.wire.transactions==(lens==1?1894u:5350u));
        if(lens==3) assert(t.readbit==24 && b.wire.last_reg==5 && b.wire.id==m->chip);
        uint8_t bad[]={0x12,0x34},value=0;
        assert(!nz_wire_transfer(&b.wire,m->address,bad,2,NULL,&value));
        unsigned bits=t.readbit;
        struct NezhaCameraOvxControlReadback snap={0};
        /* The fake sensor now returns all ones. Never publish that as
         * exposure. Verify the one- and two-byte repeated-start reads. */
        assert(!nz_lens_read_ae(&b,&snap));
        assert(t.readbit==bits+(lens==1?88u:64u) && b.wire.id==m->chip);
        printf("PASS GPIO camera %u wire ID, repeated start, NACK, stuck bus, stretching and %u transfers\n",lens,b.wire.transactions);
    }
}
