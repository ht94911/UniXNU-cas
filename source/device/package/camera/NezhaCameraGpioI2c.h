/* SPDX-License-Identifier: MIT
 * Open-drain camera-only adapter for FIFO-disabled wrap2 SE0 and SE1.
 * See ios-hyper ec316f3 drivers/board/i2c_gpio.h. TLMM ownership,
 * before-images and restoration stay with NezhaCameraMainPins.
 * A low line during an idle check never triggers a recovery clock. */
#ifndef NEZHA_CAMERA_GPIO_I2C_H
#define NEZHA_CAMERA_GPIO_I2C_H
#include "NezhaCameraRegisterIo.h"
#include <stdbool.h>
#include <stddef.h>
struct NzGpioI2c {
    const struct NezhaCameraRegisterIo *gpio;
    void (*wait_us)(void *,unsigned);
    uint32_t offset[2],released[2];
    unsigned transactions,error;
    bool sda_known,sda_released;
    uint16_t last_reg,id;
};
enum { NzData=0,NzClockLine=1,NzCtlOE=1u<<9 };
static inline bool nz_wire_level(struct NzGpioI2c *b,unsigned line)
{
    uint32_t value=b->gpio->read(b->gpio->context,b->offset[line]+4);
    if (value==UINT32_MAX) { b->error=1;return false; }
    return (value&1u)!=0;
}
static inline void nz_wire_pause(struct NzGpioI2c *b)
{
    /* Both actual board buses specify 1 MHz. Allow at least 2 us per
     * half-cycle (at most 250 kHz) for these dedicated, open-drain pins.
     * Retain clock-stretch, arbitration, NACK and bus-idle checks. */
    b->wait_us(b->gpio->context,2);
}
static inline void nz_wire(struct NzGpioI2c *b,unsigned line,bool release)
{
    if (line==NzData) {
        if (b->sda_known && b->sda_released==release) return;
        b->sda_released=release;
        b->sda_known=true;
    }
    b->gpio->write(b->gpio->context,b->offset[line],b->released[line]|(release?0:NzCtlOE));
}
static inline bool nz_wire_raise(struct NzGpioI2c *b)
{
    nz_wire(b,NzClockLine,true);
    for (unsigned n=0;n<250;++n) {
        nz_wire_pause(b);
        if (nz_wire_level(b,NzClockLine)) return true;
        if (b->error) return false;
    }
    b->error=2;
    return false;
}
static inline bool nz_wire_start(struct NzGpioI2c *b)
{
    nz_wire(b,NzData,true);
    nz_wire_pause(b);
    if (!nz_wire_raise(b) || !nz_wire_level(b,NzData)) {
        if (!b->error) b->error=3;
        return false;
    }
    nz_wire(b,NzData,false);nz_wire_pause(b);nz_wire(b,NzClockLine,false);
    return true;
}
static inline bool nz_wire_bit(struct NzGpioI2c *b,bool release,bool *in)
{
    nz_wire(b,NzData,release);nz_wire_pause(b);
    if (!nz_wire_raise(b)) return false;
    *in=nz_wire_level(b,NzData);
    nz_wire(b,NzClockLine,false);
    return !b->error;
}
static inline bool nz_wire_send(struct NzGpioI2c *b,uint8_t octet)
{
    bool in;
    for (unsigned mask=128;mask;mask>>=1) {
        if (!nz_wire_bit(b,(octet&mask)!=0,&in)) return false;
        if ((octet&mask) && !in) { b->error=4;return false; }
    }
    if (!nz_wire_bit(b,true,&in)) return false;
    if (in) { b->error=5;return false; }
    return true;
}
static inline bool nz_wire_read(struct NzGpioI2c *b,uint8_t *out,bool last)
{
    unsigned v=0;
    bool in;
    for (unsigned i=0;i<8;++i) {
        if (!nz_wire_bit(b,true,&in)) return false;
        v=(v<<1)|(unsigned)in;
    }
    if (!nz_wire_bit(b,last,&in)) return false;
    *out=(uint8_t)v;
    return true;
}
static inline bool nz_wire_transfer(struct NzGpioI2c *b,uint8_t slave,const uint8_t *data,size_t n,uint16_t *id,
    uint8_t *counter)
{
    if (counter) {
        if (id || !data || n!=2) return false;
        unsigned addr=((unsigned)data[0]<<8)|data[1];
        const bool ov=slave==0x10 && (addr==0x3840 || addr==0x380e || addr==0x380f ||
            (addr>=0x3500 && addr<=0x3502) || (addr>=0x3508 && addr<=0x350c));
        if (!ov && (slave!=0x3d || addr!=5)) return false;
    }
    if (!b || !b->gpio || b->error || !data || ((id || counter)?n!=2:(n!=3 && n!=4)) ||
        (slave!=0x10 && slave!=0x3d)) return false;
    /* Cache only intra-transaction writes under the existing pin lease. */
    b->sda_known=false;
    b->last_reg=(uint16_t)((data[0]<<8)|data[1]);
    if (!nz_wire_start(b)) return false;
    bool ok=nz_wire_send(b,(uint8_t)(slave<<1));
    for (unsigned i=0;i<n && ok;++i) ok=nz_wire_send(b,data[i]);
    uint8_t hi=0,lo=0;
    if (ok && (id || counter))
        ok=nz_wire_start(b) && nz_wire_send(b,(uint8_t)((slave<<1)|1)) &&
            nz_wire_read(b,&hi,counter!=NULL) && (counter || nz_wire_read(b,&lo,true));
    /* NACK still owns the bus. After contention or a clock timeout
     * release both pins without forcing a STOP into another transfer. */
    if (!b->error || b->error==5) {
        nz_wire(b,NzData,false);nz_wire_pause(b);
        ok=nz_wire_raise(b) && ok;
    }
    nz_wire(b,NzData,true);nz_wire(b,NzClockLine,true);nz_wire_pause(b);
    if (!ok || b->error || !nz_wire_level(b,NzData) || !nz_wire_level(b,NzClockLine)) return false;
    ++b->transactions;
    if (counter) *counter=hi;
    if (id) {
        *id=(uint16_t)((hi<<8)|lo);
        if (b->last_reg==0 || b->last_reg==0x300b) b->id=*id;
    }
    return true;
}
static inline bool nz_wire_xfer(struct NzGpioI2c *b,uint8_t slave,const uint8_t *data,size_t n,uint16_t *id)
{
    return nz_wire_transfer(b,slave,data,n,id,NULL);
}
#endif
