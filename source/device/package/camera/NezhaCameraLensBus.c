/* SPDX-License-Identifier: MIT
 * GENI FIFO protocol from the port's upstream GeniI2c state machine.
 * S5KHPE uses CCI0 master 0, never the main capture's master 1. */
#include "NezhaCameraLensBus.h"

static void delay_bus(void *v,uint32_t us)
{
    struct NzLensBus *b=v;
    if (us>=1000 && us%1000==0 && b->regs.wait_ms) b->regs.wait_ms(b->regs.context,us/1000);
    else b->wait(b->regs.context,us);
}
static bool wait_geni(struct NzLensBus *b)
{
    for (unsigned stage=0;stage<6;++stage) {
        for (unsigned poll=0;poll<500;++poll) {
            int rc=geni_i2c_poll(&b->geni);
            if (rc!=GeniPending) return rc==GeniDone;
            delay_bus(b,5);
        }
        int rc=geni_i2c_timeout(&b->geni);
        if (rc!=GeniPending) return rc==GeniDone;
    }
    return false;
}
static bool read_id(void *v,const struct NzModule *m,uint16_t reg,uint16_t *out)
{
    struct NzLensBus *b=v;
    if (!b || !m || m!=b->module || b->failed || !out || reg!=m->chip_reg) return false;
    uint8_t bytes[2]={(uint8_t)(reg>>8),(uint8_t)reg};
    if (b->wire.gpio) {
        if (nz_wire_xfer(&b->wire,m->address,bytes,2,out) && *out==m->chip) return true;
        goto fail;
    }
    if (m->bus==NzQup) {
        if (geni_i2c_start_read_bytes(&b->geni,bytes,2,2) || !wait_geni(b)) goto fail;
        bytes[0]=(uint8_t)b->geni.rx;
        bytes[1]=(uint8_t)(b->geni.rx>>8);
    } else if (nezha_camera_cci_read(&b->regs,m->master,m->address,reg,bytes,2,&b->cci)!=NezhaCciOk)
        goto fail;
    *out=(uint16_t)((bytes[0]<<8)|bytes[1]);
    if (*out==m->chip) return true;
fail:
    b->failed=true;
    return false;
}
/* Only JN5 and HPE expose the 8-bit frame counter at address 5. */
static bool frame_counter(void *ctx,const struct NzModule *m,uint8_t *v)
{
    struct NzLensBus *b=ctx;
    const uint8_t addr[]={0,5};
    if (!b || !m || b->module!=m || b->failed || !v) return false;
    if (m->lens==NzTele)
        return nezha_camera_cci_read_byte(&b->regs,m->master,m->address,5,v,&b->cci)==NezhaCciOk;
    if (m->lens!=NzUltra) return false;
    if (b->wire.gpio) return nz_wire_transfer(&b->wire,m->address,addr,2,NULL,v);
    if (geni_i2c_start_read_bytes(&b->geni,addr,2,1) || !wait_geni(b)) return false;
    *v=(uint8_t)b->geni.rx;
    return true;
}
static bool send_msg(void *v,const struct NzModule *m,const uint8_t *msg,size_t n)
{
    struct NzLensBus *b=v;
    if (!b || !m || m!=b->module || b->failed || !msg || n<3 || n>258) return false;
    const uint16_t reg=(uint16_t)((msg[0]<<8)|msg[1]);
    if (b->wire.gpio) {
        if (nz_wire_xfer(&b->wire,m->address,msg,n,NULL)) {
            if (!(b->wire.transactions%128u)) b->regs.wait_ms(b->regs.context,1);
            return true;
        }
    } else if (m->bus==NzQup) {
        if (n<=8 && !geni_i2c_start_write_bytes(&b->geni,msg,(uint32_t)n) && wait_geni(b)) return true;
    } else {
        enum NezhaCameraCciStatus rc;
        if (n==3) rc=nezha_camera_cci_write_byte(&b->regs,m->master,m->address,reg,msg[2],&b->cci);
        else if (n==4) rc=nezha_camera_cci_write_word(&b->regs,m->master,m->address,reg,
            (uint16_t)((msg[2]<<8)|msg[3]),&b->cci);
        else rc=nezha_camera_cci_write_burst(&b->regs,m->master,m->address,reg,msg+2,n-2,
            NezhaCameraCciCanoeQueue0Words,&b->cci);
        if (rc==NezhaCciOk) return true;
    }
    b->failed=true;
    return false;
}
bool nz_lens_gpio_bind(struct NzLensBus *b,enum NzLens lens,const struct NzGpioI2c *wire)
{
    const struct NzModule *m=nz_module(lens);
    if (!b || !wire || !m || m->bus!=NzQup || !wire->gpio || !wire->wait_us ||
        !wire->gpio->wait_ms || wire->error || wire->offset[0]!=(lens==NzFront?0x4000u:0u) ||
        wire->offset[1]!=wire->offset[0]+0x1000u) return false;
    *b=(struct NzLensBus){.module=m,.regs=*wire->gpio,.wait=wire->wait_us,.wire=*wire};
    b->ops=(struct NzSensorBus){b,read_id,send_msg,delay_bus,frame_counter};
    return true;
}
bool nz_lens_bus_bind(struct NzLensBus *b,enum NzLens lens,uint32_t phys,
    const struct NezhaCameraRegisterIo *io,void (*wait)(void *,unsigned))
{
    const struct NzModule *m=nz_module(lens);
    if (!b || !m || lens==NzWide || m->base!=phys || !io || !io->read || !io->write ||
        !io->wait_ms || !wait) return false;
    *b=(struct NzLensBus){.module=m,.regs=*io,.wait=wait};
    if (m->bus==NzQup) {
        const GeniIo gi={io->read,io->write,io->context};
        if (geni_i2c_prepare(&b->geni,&gi,m->address,NULL)) return false;
    } else if (io->read(io->context,0)!=NezhaCameraCciCanoeVersion) return false;
    b->ops=(struct NzSensorBus){b,read_id,send_msg,delay_bus,frame_counter};
    return true;
}

/* Fixed set of mode-1 controls, each read with a repeated start.
 * No new register interface on either device node. */
bool nz_lens_read_ae(struct NzLensBus *b,struct NezhaCameraOvxControlReadback *out)
{
    if (!b || !out || !b->module || b->failed ||
        (b->module->lens!=NzFront && b->module->lens!=NzUltra)) return false;
    const bool front=b->module->lens==NzFront;
    const unsigned ov[]={0x3840,0x380e,0x380f,0x3500,0x3501,0x3502,0x3508,0x3509,0x350a,0x350b,0x350c};
    const unsigned jn[]={0x0340,0x0202,0x0204,0x020e};
    uint8_t *r=out->registers;
    out->bytes_read=0;
    for(unsigned i=0;i<(front?11u:4u);++i) {
        const unsigned reg=front?ov[i]:jn[i];
        const uint8_t addr[]={(uint8_t)(reg>>8),(uint8_t)reg};
        if (b->wire.gpio) {
            uint16_t word=0;
            if (front) {
                if (!nz_wire_transfer(&b->wire,b->module->address,addr,2,NULL,&r[i])) return false;
            } else {
                if (!nz_wire_xfer(&b->wire,b->module->address,addr,2,&word)) return false;
                r[2*i]=(uint8_t)(word>>8); r[2*i+1]=(uint8_t)word;
            }
        } else {
            if (geni_i2c_start_read_bytes(&b->geni,addr,2,front?1:2) || !wait_geni(b)) return false;
            r[front?i:2*i]=(uint8_t)b->geni.rx;
            if (!front) r[2*i+1]=(uint8_t)(b->geni.rx>>8);
        }
        out->bytes_read+=front?1u:2u;
    }
    if (front) {
        out->frame_lines=(r[0]<<16)|(r[1]<<8)|r[2];
        out->exposure_lines=(r[3]<<16)|(r[4]<<8)|r[5];
        out->analog_gain_q8=(uint16_t)((r[6]<<8)|r[7]);
        if (r[8]!=1 || r[9] || r[10]) return false;
    } else {
        out->frame_lines=(r[0]<<8)|r[1];
        out->exposure_lines=(r[2]<<8)|r[3];
        if (r[4]>2 || r[6]!=1 || r[7]) return false;
        out->analog_gain_q8=(uint16_t)((r[4]<<11)|(r[5]<<3));
    }
    out->digital_gain_q10=1024;
    return true;
}
