/* SPDX-License-Identifier: MIT */
#include "NezhaCameraSecondary.h"
#include "NezhaCameraHpe.h"

/* cambistmclkcc-canoe.c at fc30e54174d2. The RCGs are not at fixed
 * 4 KiB intervals. Only expose CMD, CFG and the matching gate. */
static uint32_t mclk_offset(const struct NzSecondary *s,uint32_t offset)
{
    if (offset!=0 && offset!=4 && offset!=24) return UINT32_MAX;
    switch (s->module->lens) {
    case NzFront:return 0x38+offset;
    case NzUltra:return 0x70+offset;
    case NzTele:return 0x54+offset;
    default:return UINT32_MAX;
    }
}
static uint32_t rd(void *ctx,uint32_t offset)
{
    const struct NzSecondary *s=ctx;
    uint32_t reg=mclk_offset(s,offset);
    const struct NezhaCameraRegisterIo *io=&s->port->mclk;
    return reg==UINT32_MAX?reg:io->read(io->context,reg);
}
static void wr(void *ctx,uint32_t offset,uint32_t value)
{
    const struct NzSecondary *s=ctx;
    uint32_t reg=mclk_offset(s,offset);
    const struct NezhaCameraRegisterIo *io=&s->port->mclk;
    if (reg!=UINT32_MAX) io->write(io->context,reg,value);
}
static void wait_ms(void *ctx,unsigned ms)
{
    const struct NzSecondary *s=ctx;
    s->port->mclk.wait_ms(s->port->mclk.context,ms);
}
static bool supply(void *ctx,enum NzSupply id,const char *name,unsigned mv)
{
    struct NzSecondary *s=ctx;
    (void)name;
    if (id==NzTeleLdo)
        return nz_secondary_tele_ldo(&s->port->gpio,&s->pins,mv!=0);
    return nz_lens_vote(s->port->rpmh,id,mv);
}
static bool pin(void *ctx,const struct NzModule *m,bool clock,bool active)
{
    struct NzSecondary *s=ctx;
    return m==s->module && nz_secondary_pin(&s->port->gpio,&s->clock,&s->pins,clock,active);
}

/* After a failed stream command keep the data path owned. Only a
 * confirmed assertion of this module's own reset permits normal halt,
 * IRQ join, fresh CSID acknowledgement and CPAS drain to proceed. */
bool nz_secondary_stop_failed_sensor(struct NzSecondary *s,struct NezhaCameraMainCapture *c)
{
    if (!s || !c || !s->bound || !s->port || !s->module || !s->power ||
        s->sensor.module!=s->module || s->module->lens==NzWide ||
        !(s->power->active&(1u<<s->module->lens)) || s->pins.module!=(unsigned)s->module->lens ||
        !s->sensor.needs_reset || !c->stream_may_be_on || c->uses_tpg ||
        c->secondary!=&s->sensor || c->secondary_bus!=&s->bus.ops ||
        !s->pins.reset_held || !s->port->mclk.wait_ms ||
        !nz_secondary_pin(&s->port->gpio,&s->clock,&s->pins,false,false)) return false;
    wait_ms(s,5);
    s->sensor.streaming=false;
    s->sensor.standby=false;
    c->stream_may_be_on=false;
    c->sensor_status=NezhaCciIoError;
    return true;
}
bool nz_secondary_shutdown(struct NzSecondary *s,bool detached,bool drained)
{
    if (!s || !s->module || !detached || !drained || s->sensor.streaming) return false;
    if (s->pins.reset_held) {
        if (!nz_lens_power_down(s->power,&s->ops,s->module->lens,true) ||
            !nz_secondary_restore(&s->port->gpio,&s->pins)) return false;
    }
    *s=(struct NzSecondary){0};
    return true;
}

static bool prepare_sensor(struct NzSecondary *s,const struct NzBoardPort *port,struct NzPower *power,
    enum NzLens lens,const uint8_t *program,size_t length,unsigned variant,struct NzWarmup *w,uint64_t lease)
{
    const struct NzModule *m=nz_module(lens);
    if (!s || s->module || !port || !power || power->fault || !m || lens==NzWide ||
        (power->active&(1u<<lens)) || !port->wait_us || !port->mclk.read ||
        !port->mclk.write || !port->mclk.wait_ms || !program || length<16 ||
        port->i2c_base!=m->base || port->phy_base!=0x9523000+0x2000*m->input.index ||
        !nz_sensor_profile_valid(lens,program,length,variant) ||
        !nz_resolve_lens_supplies(port->rpmh,port->db,port->db_size,lens)) return false;
    s->port=port; s->module=m; s->power=power;
    s->clock=(struct NezhaCameraRegisterIo){s,rd,wr,wait_ms};
    s->ops=(struct NzVoteOps){s,supply,pin,wait_ms};
    unsigned where=0;
    struct NzGpioI2c wire={0};
    if (!nz_secondary_hold(&port->gpio,lens,&s->pins)) where=1;
    else if (!nz_lens_power_up(power,&s->ops,lens)) where=2;
    else if (port->use_gpio) {
        if (m->bus!=NzQup || (port->i2c.read(port->i2c.context,0x40)&0x1001u) ||
            !nz_secondary_gpio_bus(&port->gpio,&s->pins,&wire,port->wait_us)) where=3;
        else if (!nz_lens_gpio_bind(&s->bus,lens,&wire)) where=4;
    } else if (!nz_secondary_bus_mux(&port->gpio,&s->pins)) where=3;
    else if (!nz_lens_bus_bind(&s->bus,lens,port->i2c_base,&port->i2c,port->wait_us)) where=4;
    if (where) {
        (void)nz_secondary_shutdown(s,true,true);
        s->failed_at=where;
        return false;
    }
    s->failed_at=0;
    s->bound=true;
    bool ok;
    if (w) ok=nz_warm_begin(w,lease,&s->sensor,&s->bus.ops,lens,program,length,variant);
    else if (lens==NzTele && variant==2 && m->bus==NzCci && m->master==0) {
        /* Identify at the established rate. Return to that rate before
         * SEM1218S, exposure or stream commands touch this master. */
        struct NzWarmup init={0};
        struct NzCciTableClock timing={0};
        ok=nz_warm_begin(&init,1,&s->sensor,&s->bus.ops,lens,program,length,variant);
        if (ok) {
            ok=nz_cci_table_start(&timing,&s->bus.regs,0,&s->bus.cci);
            if (ok) {
                ok=nz_warm_finish(&init,1);
                if (!nz_cci_table_finish(&timing,&s->bus.cci)) ok=false;
            } else (void)nz_warm_cancel(&init,1);
        }
    } else ok=nz_sensor_prepare(&s->sensor,&s->bus.ops,lens,program,length,variant);
    if (!ok) {
        unsigned ge=s->bus.geni.error,cc=s->bus.cci.phase,done=s->bus.geni.done;
        if (port->use_gpio) {
            ge=s->bus.wire.error; cc=s->bus.wire.id; done=s->bus.wire.transactions;
        }
        where=s->sensor.needs_reset?6:5;
        /* Leave uncertain CCI or GENI transfers owned until their actual
         * bus completion is observed. No implicit retry or stream-on. */
        if (!s->bus.cci.needs_recovery && !s->bus.geni.timeouts && !geni_i2c_busy(&s->bus.geni))
            (void)nz_secondary_shutdown(s,true,true);
        s->failed_at=where;s->geni_error=ge;s->cci_phase=cc;s->done=done;
        return false;
    }
    return true;
}
bool nz_secondary_prepare(struct NzSecondary *s,const struct NzBoardPort *port,struct NzPower *power,
    enum NzLens lens,const uint8_t *program,size_t length,unsigned variant)
{
    return prepare_sensor(s,port,power,lens,program,length,variant,NULL,0);
}
bool nz_secondary_warm_begin(struct NzSecondary *s,const struct NzBoardPort *port,struct NzPower *power,
    const uint8_t *program,size_t length,struct NzWarmup *w,uint64_t lease)
{
    if (!w || !lease || w->lease || !port || !port->use_gpio) return false;
    return prepare_sensor(s,port,power,NzUltra,program,length,0,w,lease);
}
/* Call with CCI0 master 0 prepared, AF stopped and the verified HPE
 * variant still held. Use the mode-4 FLL and the actual exposure
 * registers verified in the live HPE path. Its table does not write
 * standard output-width registers 0x034c and 0x034e directly. */
bool nz_secondary_tele_idle(struct NzSecondary *s,unsigned variant)
{
    const struct NzModule *m=nz_module(NzTele);
    if (!s || !m || variant!=2 || !s->bound || !s->port || s->port->use_gpio ||
        !s->power || s->power->fault || !(s->power->active&(1u<<NzTele)) ||
        s->module!=m || s->sensor.module!=m || s->sensor.needs_reset ||
        !s->sensor.standby || s->sensor.streaming || s->bus.module!=m ||
        s->bus.failed || s->bus.cci.needs_recovery || !s->bus.ops.read_id ||
        !s->bus.ops.frame_counter || !s->bus.ops.write || !s->pins.reset_held ||
        s->pins.module!=NzTele || !nz_secondary_clock_live(&s->clock,&s->pins)) return false;
    const uint8_t bank[]={0xfc,0xfc,0x40,0};
    uint16_t id=0;
    uint8_t count=0;
    if (!s->bus.ops.write(s->bus.ops.ctx,m,bank,sizeof(bank)) ||
        !s->bus.ops.read_id(s->bus.ops.ctx,m,m->chip_reg,&id) || id!=m->chip ||
        !s->bus.ops.frame_counter(s->bus.ops.ctx,m,&count) || count!=255) return false;
    struct NezhaCameraOvxControlReadback controls={0};
    return nz_hpe_read(&s->bus,&controls) && controls.bytes_read==8 &&
        controls.frame_lines==NzHpeFll;
}

bool nz_secondary_warm_check(struct NzSecondary *s)
{
    uint16_t id=0;
    uint8_t counter=0;
    const struct NzModule *m=nz_module(NzUltra);
    if (!s || !m || !s->bound || !s->port || !s->port->use_gpio || !s->power ||
        s->power->fault || !(s->power->active&(1u<<NzUltra)) || s->module!=m ||
        s->sensor.module!=m || s->sensor.needs_reset || !s->sensor.standby ||
        s->sensor.streaming || s->bus.failed || s->bus.module!=m ||
        !s->bus.ops.read_id || !s->bus.ops.frame_counter || !s->bus.ops.write) return false;
    const uint8_t bank[]={0xfc,0xfc,0x40,0};
    return s->bus.ops.write(s->bus.ops.ctx,m,bank,sizeof(bank)) &&
        s->bus.ops.read_id(s->bus.ops.ctx,m,m->chip_reg,&id) && id==m->chip &&
        s->bus.ops.frame_counter(s->bus.ops.ctx,m,&counter) && counter==0xff;
}
bool nz_secondary_mode(struct NzSecondary *s,struct NezhaCameraMainMode *mode,
    struct NezhaCameraMainCaptureIo *io)
{
    if (!s || !mode || !io || !s->bound || !s->module || !s->sensor.standby ||
        s->sensor.streaming || s->sensor.needs_reset || s->bus.failed || io->standby_controls ||
        io->secondary || io->secondary_bus) return false;
    const struct NzModule *m=s->module;
    *mode=(struct NezhaCameraMainMode){.expected_identity=m->chip,.width=m->width,
        .height=m->height,.input=m->input};
    io->secondary=&s->sensor;
    io->secondary_bus=&s->bus.ops;
    return true;
}
