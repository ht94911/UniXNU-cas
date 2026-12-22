/* SPDX-License-Identifier: MIT */
#include "NezhaCameraRearControls.h"
#include <assert.h>
#include <stdio.h>
static unsigned reads,writes;
static bool fail;
static struct NzLensBus *target;
static uint32_t invalid_read(void *p,uint32_t off) {(void)p;(void)off;assert(false);return 0;}
static void invalid_write(void *p,uint32_t off,uint32_t v) {(void)p;(void)off;(void)v;assert(false);}
static void invalid_wait(void *p,unsigned ms) {(void)p;(void)ms;assert(false);}
static const struct NezhaCameraRegisterIo wide={NULL,invalid_read,invalid_write,invalid_wait};
static struct NezhaCameraOvxControls saved;
static void get_sample(struct NezhaCameraOvxControlReadback *out)
{
    ++reads;
    *out=(struct NezhaCameraOvxControlReadback){.frame_lines=saved.frame_lines,.exposure_lines=saved.exposure_lines,
        .digital_gain_q10=1024,.analog_gain_q8=(uint16_t)saved.gain_q8,.bytes_read=8};
}
enum NezhaCameraCciStatus nezha_camera_cci_write_bytes(const struct NezhaCameraRegisterIo *io,unsigned master,
    uint8_t slave,const struct NezhaCameraCciByteWrite *items,unsigned n,struct NezhaCameraCciObservation *obs)
{
    assert(io==&wide && master==1 && slave==0x10 && n==14 && items);
    ++writes;
    if (fail) {obs->needs_recovery=true;return NezhaCciNack;}
    return NezhaCciOk;
}
enum NezhaCameraCciStatus nezha_camera_cci_read(const struct NezhaCameraRegisterIo *io,unsigned master,
    uint8_t slave,uint16_t reg,uint8_t *v,unsigned n,struct NezhaCameraCciObservation *obs)
{
    ++reads;
    if (fail) {obs->needs_recovery=true;return NezhaCciNack;}
    assert(io==&target->regs && !master && slave==0x2d && n==2);
    unsigned value=reg==0x340?saved.frame_lines:reg==0x202?saved.exposure_lines:
        reg==0x204?saved.gain_q8>>3:reg==0x20e?256:0;
    assert(value);v[0]=value>>8;v[1]=value;
    return NezhaCciOk;
}
bool nz_lens_read_ae(struct NzLensBus *bus,struct NezhaCameraOvxControlReadback *out)
{
    assert(bus==target && bus->module->lens==NzUltra);
    get_sample(out);return !fail;
}
static bool emit(void *ctx,const struct NzModule *m,const uint8_t *data,size_t size)
{
    assert(ctx==target && m==target->module && size==4);
    unsigned reg=((unsigned)data[0]<<8)|data[1];
    assert(reg==0x202 || reg==0x204 || (m->lens==NzUltra && (reg==0xfcfc || reg==0x104)));
    ++writes;return !fail;
}
static bool seed(unsigned slot,uint64_t lease,uint32_t seq,enum NzLens lens,struct NezhaCameraOvxControls *x)
{(void)slot;(void)lease;(void)seq;(void)lens;(void)x;return false;}
static bool ack(unsigned slot,uint64_t lease,uint32_t seq,const struct NezhaCameraOvxControls *x)
{(void)slot;(void)lease;(void)seq;(void)x;return false;}
static void trial(enum NzLens lens)
{
    struct NzRearPreview preview={.seed=seed,.applied=ack};
    struct NzRearSession session={.bound=true,.client=&preview};
    struct NzLensBus b={.module=nz_module(lens)};
    b.ops.ctx=target=&b;b.ops.write=emit;
    struct NezhaCameraMainCaptureIo main={.cci=&wide},aux={.secondary_bus=&b.ops};
    session.delivery.source[0].io=&main;session.delivery.source[1].io=&aux;
    session.paths.paths[1].lens=lens;
    struct NzRearControlPorts ports={0};
    assert(!nz_pair_control_bind(&session,&ports,&b.regs,&b));
    assert(nz_pair_control_bind(&session,&ports,&wide,&b));
    assert(!nz_pair_control_bind(&session,&ports,&wide,&b));
    struct NezhaCameraOvxControls primary={120,2246,512};
    writes=reads=0;fail=false;
    const struct NzRearControlIo *io=session.controls;
    assert(!io->apply(io->context,0,lens,&primary) && !io->apply(io->context,1,NzWide,&primary));
    assert(!writes && io->apply(io->context,0,NzWide,&primary) && writes==1);
    saved=(struct NezhaCameraOvxControls){1500,lens==NzUltra?5588u:9760u,512};
    assert(io->apply(io->context,1,lens,&saved) && writes==(lens==NzUltra?6u:3u));
    struct NezhaCameraOvxControlReadback sample={0};
    assert(io->read(io->context,1,lens,&sample) && sample.frame_lines==saved.frame_lines &&
        sample.exposure_lines==saved.exposure_lines && sample.analog_gain_q8==saved.gain_q8);
    fail=true;
    assert(!io->read(io->context,1,lens,&sample) && ports.failed);
    unsigned w=writes;
    assert(!io->apply(io->context,0,NzWide,&primary) && writes==w);
}
int main(void)
{
    trial(NzUltra);trial(NzTele);
    puts("PASS paired exposure control bus selection, write groups, readback and failed-bus latch");
}
