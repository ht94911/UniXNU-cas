/* SPDX-License-Identifier: MIT
 * nezha live DTS / Parameter Parser 6.0.7. No firmware tables in source.
 * Only the physical OV50M is shared with the ios-hyper front. Its QUP bus,
 * clock and reset on nezha are different. */
#include "NezhaCameraLens.h"

static const struct NzModule modules[]={
    { NzFront,NzQup,0x884000,0,0x10,0x300b,0x504d,91,3,1,1,4096,3072,26,2500000000ULL,
      {NezhaCamera1080Dphy,2,4,{0,1,2,3},false} },
    /* Main retains the validated paired OVX profile, including rate/EPD. */
    { NzWide,NzCci,0x941b000,1,0x10,0x300b,0x5058,89,106,1,1,4096,3072,0,0,
      {NezhaCamera1080Cphy,0,3,{0,1,2,0},true} },
    { NzUltra,NzQup,0x880000,0,0x3d,0,0x38e5,93,7,1,2,4096,3072,36,2496000000ULL,
      {NezhaCamera1080Dphy,4,4,{0,1,2,3},false} },
    { NzTele,NzCci,0x941b000,0,0x2d,0,0x1b7e,92,105,4,2,4080,3072,36,6741504000ULL,
      {NezhaCamera1080Cphy,3,3,{0,1,2,0},false} }
};
const struct NzModule *nz_module(enum NzLens lens)
{
    return (unsigned)lens>=1 && (unsigned)lens<=4 ? &modules[lens-1]:NULL;
}
static struct NzPath *find_path(struct NzRoutes *r,uint64_t token)
{
    if (r && token) for (unsigned i=0;i<2;++i)
        if (r->paths[i].token==token) return &r->paths[i];
    return NULL;
}
uint64_t nz_reserve(struct NzRoutes *r,unsigned slot,enum NzLens lens,uint32_t mask,
    const struct NezhaCameraFrameMapping *buffers,unsigned count)
{
    const struct NzModule *m=nz_module(lens);
    if (!r || !m || slot>1 || !mask || r->paths[slot].token || r->generation==UINT64_MAX) return 0;
    const struct NzPath *other=&r->paths[slot^1];
    if (other->token && ((other->resource_mask&mask) || other->lens==lens ||
        other->lens==NzFront || lens==NzFront)) return 0;
    struct NzPath path={.resource_mask=mask,.lens=lens};
    if (!nezha_camera_rdi1080_pool_layout(m->width,m->height,buffers,count,&path.rdi)) return 0;
    for (unsigned i=0;i<count;++i) path.mapped[i]=buffers[i].mapped_bytes;
    if (other->token) {
        for (unsigned i=0;i<count;++i) for (unsigned j=0;j<other->rdi.frame_count;++j) {
            uint64_t b=(uint64_t)other->rdi.image_address[j]<<8;
            if (buffers[i].iova<b+other->mapped[j] &&
                b<buffers[i].iova+buffers[i].mapped_bytes) return 0;
        }
    }
    path.token=++r->generation;
    r->paths[slot]=path;
    return path.token;
}
bool nz_first_frame(struct NzRoutes *r,uint64_t token,uint64_t seq,uint64_t time,uint32_t bytes)
{
    struct NzPath *p=find_path(r,token);
    if (!p || seq<=p->last_seq || time<=p->last_time || bytes!=p->rdi.layout.frame_bytes) return false;
    p->last_seq=seq; p->last_time=time; p->ready=true;
    return true;
}
bool nz_publish(struct NzRoutes *r,uint64_t token,uint64_t *retire)
{
    struct NzPath *p=find_path(r,token);
    if (!p || !p->ready || !retire || token==r->live) return false;
    struct NzPath *old=find_path(r,r->live);
    if (old && (p->last_time<=old->last_time || token<old->token)) return false;
    *retire=r->live;
    r->live=token;
    return true;
}
bool nz_release(struct NzRoutes *r,uint64_t token,bool dma_stopped,bool consumers_done)
{
    struct NzPath *p=find_path(r,token);
    if (!p || !dma_stopped || !consumers_done) return false;
    if (r->live==token) r->live=0;
    *p=(struct NzPath){0};
    return true;
}

static uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0]<<8)|p[1]); }
/* NZL1: immutable private pack, versioned per sensor and mode. Each transfer
 * carries addr16 + 1..128 typed data values, then an optional delay. Validate
 * the entire pack including banked Samsung stream registers before any IO. */
static bool next_record(struct NzWarmup *w,const struct NzModule *m)
{
    const uint8_t *data=w->profile;
    const size_t n=w->size;
    size_t at=w->offset;
    unsigned bank=w->bank;
    if (at>n || !w->remaining) return false;
    if (n-at<6) return false;
    unsigned len=be16(data+at), wait=be16(data+at+2);
    at+=4;
    if (len<=2 || len>2+128u*m->value_bytes || len>n-at || wait>5000 ||
        (len-2)%m->value_bytes || (m->lens!=NzTele && len!=2u+m->value_bytes)) return false;
    unsigned reg=be16(data+at);
    if (reg+len-2>65536u) return false;
    if (reg==0xfcfc && m->value_bytes==2) {
        if (len!=4) return false;
        bank=be16(data+at+2);
    }
    if (bank==0x4000 && reg<=0x100 && reg+len-2>0x100) return false;
    if (w->bus) {
        if (!w->bus->write(w->bus->ctx,m,data+at,len)) return false;
        if (wait) w->bus->delay_us(w->bus->ctx,wait);
    }
    w->offset=at+len;
    w->bank=bank;
    --w->remaining;
    return true;
}
bool nz_sensor_profile_valid(enum NzLens lens,const uint8_t *data,size_t n,unsigned variant)
{
    const struct NzModule *m=nz_module(lens);
    if (!m || lens==NzWide || variant>(lens==NzTele?2u:0u)) return false;
    if (!data || n<16 || n>256*1024 || data[0]!='N' || data[1]!='Z' || data[2]!='L' ||
        data[3]!='1' || data[4]!=m->lens || data[5]!=m->mode || data[6]!=m->value_bytes ||
        data[7]!=variant || be16(data+8)!=m->chip || be16(data+10)!=m->width ||
        be16(data+12)!=m->height) return false;
    unsigned count=be16(data+14);
    unsigned expected=m->lens==NzFront?1884:m->lens==NzUltra?5344:variant==2?182:540;
    if (count!=expected) return false;
    struct NzWarmup verify={.profile=data,.size=n,.offset=16,.remaining=count,.bank=0x4000};
    while (verify.remaining) if (!next_record(&verify,m)) return false;
    return verify.offset==n && verify.bank==0x4000;
}
bool nz_warm_begin(struct NzWarmup *w,uint64_t lease,struct NzSensor *s,
    const struct NzSensorBus *bus,enum NzLens lens,const uint8_t *profile,size_t bytes,unsigned variant)
{
    const struct NzModule *m=nz_module(lens);
    if (!w || w->lease || !lease || !s || s->module || s->needs_reset || s->streaming ||
        s->standby || !m || lens==NzWide || !bus || !bus->read_id || !bus->write || !bus->delay_us ||
        !nz_sensor_profile_valid(lens,profile,bytes,variant)) return false;
    uint16_t id=0;
    if (!bus->read_id(bus->ctx,m,m->chip_reg,&id) || id!=m->chip) return false;
    s->module=m;
    *w=(struct NzWarmup){s,bus,profile,bytes,16,lease,be16(profile+14),0x4000};
    return true;
}
bool nz_warm_cancel(struct NzWarmup *w,uint64_t lease)
{
    if (!w || !lease || w->lease!=lease || !w->sensor) return false;
    /* A partial banked script must never be reused or resumed by another
     * lens. Its owner must perform the existing hardware reset/unwind. */
    w->sensor->needs_reset=true;
    *w=(struct NzWarmup){0};
    return true;
}
enum NzWarmStatus nz_warm_step(struct NzWarmup *w,uint64_t lease,unsigned budget)
{
    if (!w || !lease || w->lease!=lease || !budget || budget>32 ||
        !w->sensor || !w->sensor->module || w->sensor->needs_reset ||
        w->sensor->streaming || w->sensor->standby) return NzWarmRejected;
    while (w->remaining && budget--) {
        if (!next_record(w,w->sensor->module)) {
            (void)nz_warm_cancel(w,lease);
            return NzWarmFault;
        }
    }
    if (w->remaining) return NzWarmPending;
    if (w->offset!=w->size || w->bank!=0x4000) {
        (void)nz_warm_cancel(w,lease);
        return NzWarmFault;
    }
    w->sensor->standby=true;
    *w=(struct NzWarmup){0};
    return NzWarmReady;
}
bool nz_sensor_prepare(struct NzSensor *s,const struct NzSensorBus *bus,enum NzLens lens,
    const uint8_t *profile,size_t bytes,unsigned variant)
{
    struct NzWarmup w={0};
    if (!nz_warm_begin(&w,1,s,bus,lens,profile,bytes,variant)) return false;
    return nz_warm_finish(&w,1);
}
bool nz_warm_finish(struct NzWarmup *w,uint64_t lease)
{
    enum NzWarmStatus status;
    do { status=nz_warm_step(w,lease,32); } while (status==NzWarmPending);
    return status==NzWarmReady;
}
static bool counter_matches(const struct NzSensorBus *bus,const struct NzModule *m,
    bool idle,unsigned ms)
{
    for (unsigned i=0;;++i) {
        uint8_t counter=0;
        if (!bus->frame_counter(bus->ctx,m,&counter)) return false;
        if ((counter==0xff)==idle) return true;
        if (i>=ms) return false;
        bus->delay_us(bus->ctx,1000);
    }
}
static bool front_byte(const struct NzSensorBus *bus,uint16_t reg,uint8_t value)
{
    const uint8_t msg[]={(uint8_t)(reg>>8),(uint8_t)reg,value};
    return bus->write(bus->ctx,nz_module(NzFront),msg,sizeof(msg));
}
static bool stop_tail(const struct NzSensorBus *bus,const struct NzModule *m)
{
    if (m->lens==NzUltra) {
        bus->delay_us(bus->ctx,5000);
        return counter_matches(bus,m,true,30);
    }
    if (m->lens==NzTele) return counter_matches(bus,m,true,100);
    if (m->lens!=NzFront) return false;
    /* OV50M resets both shadow groups after the stream gate closes. */
    bus->delay_us(bus->ctx,1000);
    if (!front_byte(bus,0x320d,1)) return false;
    for (uint8_t group=0;group<2;++group) {
        if (!front_byte(bus,0x3208,group) || !front_byte(bus,0x300a,0) ||
            !front_byte(bus,0x3208,(uint8_t)(0x10|group))) return false;
    }
    return true;
}
bool nz_sensor_stream(struct NzSensor *s,const struct NzSensorBus *bus,bool on)
{
    if (!s || !s->module || !bus || !bus->write || s->needs_reset ||
        (on ? !s->standby : !s->streaming)) return false;
    /* Use each module's original stream-on operation, which is not
     * part of the initialization or resolution table. SEMCO HPE
     * writes 0x0102, setting 0x0101 together with stream-on. A byte
     * write left the image reflected with the wrong Bayer phase.
     * Preserve the distinct one-byte HPE stop and OmniVision controls. */
    const bool samsung=s->module->lens==NzTele || s->module->lens==NzUltra;
    if (!on && (!bus->delay_us || (samsung && !bus->frame_counter))) return false;
    /* HPE POLL_NOT_EQUAL before stop. Do not race frame startup. */
    if (!on && s->module->lens==NzTele && !counter_matches(bus,s->module,false,150)) {
        /* A read failure may require CCI recovery. Do not write on a
         * potentially faulted bus. The owner can assert sensor reset. */
        s->needs_reset=true;
        return false;
    }
    const bool word=samsung && (on || s->module->lens==NzUltra);
    const uint8_t bank[]={0xfc,0xfc,0x40,0};
    const uint8_t msg[]={1,0,on?1:0,(on && s->module->lens==NzTele)?2:0};
    if ((word && !bus->write(bus->ctx,s->module,bank,sizeof(bank))) ||
        !bus->write(bus->ctx,s->module,msg,word?4:3)) {
        s->needs_reset=true;
        return false;
    }
    if (!on && !stop_tail(bus,s->module)) {
        s->needs_reset=true;
        return false;
    }
    s->streaming=on; s->standby=!on;
    return true;
}
