/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* New thermal vote consumers; existing JEITA/ADC/protocol primitives retain
 * their qualified evidence. Use the real control and buck state machines. */
#include "NezhaPowerControl.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void fresh(NpPowerControl *c,uint64_t now)
{
    c->sample.valid=NP_BIT(NP_PRESENT)|NP_BIT(NP_SOC)|NP_BIT(NP_VOLTAGE)|
        NP_BIT(NP_TEMPERATURE)|NP_BIT(NP_EXTERNAL)|NP_BIT(NP_CHARGING)|
        NP_BIT(NP_USB_VOLTAGE)|NP_BIT(NP_CURRENT);
    c->sample.gauge.end_ms=c->sample.charger.end_ms=now;
    c->sample.gauge.present=1;c->sample.gauge.soc=60;
    c->sample.gauge.voltage_mv=3900;c->sample.gauge.temperature_centi_c=4000;
    c->sample.gauge.current_ma=100;c->sample.external=1;c->sample.charging=1;
    c->sample.charger.usb_uv=5000000;
    for(unsigned i=0;i<NP_META_COUNT;++i)
        c->meta[i]=(NpMeta){.valid=1,.at_ms=now};
    c->meta[NP_META_ICL].value=1500;c->meta[NP_META_TERM].value=4480;
    c->meta[NP_META_ENABLED].value=1;c->meta[NP_META_TYPE].value=3;
    c->meta[NP_META_DATA_ROLE].value=1;c->meta[NP_META_PD_STATE].value=2;
    c->meta[NP_META_CID].value=1;
    c->source_online=1;c->source_online_valid=1;c->source_online_at_ms=now;
    c->pump_error=0;c->pump_at=now;c->pump.chip=0x85;
    c->pump.controls_valid=c->pump.switching_valid=1;c->pump.valid=18;
    c->jeita.vote=(NpJeitaVote){.valid=1,.full_valid=1,.enabled=1,
        .fcc_ma=4000,.fv_mv=4480,.iterm_ma=328};
}
static NpConnectorThermal pair(uint64_t gen,uint64_t end,int t)
{
    NpConnectorThermal s={.enabled=1,.attempted=3,.valid_mask=3,
        .generation=gen,.begin_ms=end-20,.end_ms=end};
    for(unsigned i=0;i<2;++i){
        s.sampled_ms[i]=end-10+i*10;
        s.reading[i].converted=s.reading[i].quiescent=1;
        s.reading[i].centi_c=t*100;s.reading[i].c1024=t*1024;
    }
    return s;
}
static void sample(NpPowerControl *c,uint64_t gen,uint64_t now,int t)
{NpConnectorThermal s=pair(gen,now,t);fresh(c,now);np_control_connector_sample(c,&s,now);}
static void setup(NpPowerControl *c)
{
    np_control_init(c,5);np_control_connector_policy_enable(c,1);
    np_control_link(c,19,1);c->allow_control=1;
    sample(c,1,1000,40);
    c->buck.armed=1;c->buck.epoch=19;c->buck.attachment=c->attachment;
    c->buck.stop=0;
    c->buck.state=NP_BUCK_POLICY_FCC_CHECK;c->buck.owned=2;
    c->buck.target_fcc=1000;c->buck.stock.configured=1;c->buck.stock.seen=11;
    c->buck.stock.actual[0]=1500;c->buck.stock.actual[1]=4480;
    c->buck.stock.actual[3]=1;c->buck.feedback_samples=1;
}
static void enabled(const NpPowerControl *c,uint64_t now,int value)
{NpBuckFacts f;np_control_facts(c,now,&f);assert(f.valid&&f.policy_valid);assert(f.policy_enabled==(unsigned)value);}
static void passed(const char *name){printf("PASS %s\n",name);}
int main(int argc,char **argv)
{
    setvbuf(stdout,0,_IONBF,0);
    NpPowerControl c;NpAuxCommand cmd;uint8_t off=0;
    if(argc>1&&!strcmp(argv[1],"tail"))goto tail;
    setup(&c);enabled(&c,1000,1);
    sample(&c,2,1200,65);enabled(&c,1200,0);
    assert(c.connector_antiburn.latch&&!c.stopping);
    assert(np_control_next(&c,1200,&cmd)==1&&cmd.control==1&&cmd.write&&
        cmd.property==NP_BUCK_ENABLE&&cmd.value==0);
    assert(np_control_write_allowed(&c,&cmd,1201));
    assert(np_control_complete(&c,&cmd,0,0,0,1210)>=0);
    assert(np_control_next(&c,1220,&cmd)==1&&!cmd.write&&
        cmd.property==NP_BUCK_ENABLE&&cmd.reply_bytes==1);
    assert(np_control_complete(&c,&cmd,0,&off,1,1230)>=0);
    assert(c.buck.stock.actual[3]==0&&c.buck.state==NP_BUCK_POLICY_STOP_OBSERVE);
    passed("hot-vote-interrupts-FCC-feedback-with-disable-and-readback");

    setup(&c);sample(&c,2,1200,65);sample(&c,3,2000,54);
    c.meta[NP_META_CID]=(NpMeta){.value=0,.valid=0,.at_ms=2000};
    enabled(&c,2000,0);
    c.meta[NP_META_CID].valid=1;c.meta[NP_META_CID].error=-4;
    enabled(&c,2000,0);
    c.meta[NP_META_CID].error=0;c.meta[NP_META_OTG_PLUGIN].valid=0;
    enabled(&c,2000,0);
    sample(&c,4,6000,54);c.meta[NP_META_CID].value=0;
    c.meta[NP_META_CID].at_ms=c.meta[NP_META_OTG_PLUGIN].at_ms=2999;
    enabled(&c,6000,0);
    passed("unknown-error-or-stale-false-cannot-recover-hot-latch");

    setup(&c);sample(&c,2,1200,65);sample(&c,3,2000,54);
    c.meta[NP_META_CID].value=0;c.meta[NP_META_OTG_PLUGIN].value=0;
    c.buck.state=NP_BUCK_POLICY_MONITOR;c.buck.stock.actual[3]=0;
    assert(!np_control_next(&c,2000,&cmd));
    assert(!c.connector_antiburn.latch&&c.source_online==1);
    assert(np_control_next(&c,2050,&cmd)==1&&cmd.write&&
        cmd.property==NP_BUCK_ENABLE&&cmd.value==1);
    assert(np_control_write_allowed(&c,&cmd,2051));
    passed("fresh-CID-and-plugin-false-resume-through-existing-enable-path");

    setup(&c);c.buck.state=NP_BUCK_POLICY_SYNC;c.buck.stock.actual[3]=0;
    assert(np_control_next(&c,1000,&cmd)==1&&cmd.write&&cmd.value==1);
    sample(&c,2,1100,65);
    assert(!np_control_write_allowed(&c,&cmd,1101));
    passed("queued-enable-rechecks-new-hot-cohort-before-wire-write");

    setup(&c);np_control_connector_invalidate(&c,-70);
    assert(!c.connector_antiburn.latch&&!c.connector_antiburn.cooldown_wait);
    assert(!c.meta[NP_META_CID].valid&&!c.meta[NP_META_OTG_PLUGIN].valid);
    sample(&c,2,2000,40);enabled(&c,2000,0);
    sample(&c,3,3000,40);enabled(&c,3000,1);
    assert(!c.stopping&&c.meta[NP_META_CID].value==1);
    passed("healthy-PM-rebuilds-rate-and-restores-with-CID-still-connected");

tail:
    setup(&c);np_connector_antiburn_init(&c.connector_antiburn);
    sample(&c,2,1200,62);
    assert(c.connector_antiburn.cooldown_wait&&!c.connector_antiburn.latch);
    np_control_connector_invalidate(&c,-70);
    sample(&c,3,2000,59);enabled(&c,2000,0);
    sample(&c,4,3000,54);c.meta[NP_META_CID].value=0;
    assert(!np_control_next(&c,3000,&cmd)||!cmd.write||cmd.value==0);
    enabled(&c,3000,1);
    assert(!c.connector_antiburn.cooldown_wait);
    passed("unknown-board-cooling-wait-survives-PM-and-55C-hysteresis");

    setup(&c);fresh(&c,3500);c.buck.state=NP_BUCK_POLICY_SYNC;
    c.buck.stock.actual[3]=0;
    assert(np_control_next(&c,3500,&cmd)==1&&cmd.write&&cmd.value==1);
    fresh(&c,4001);assert(c.buck.command.deadline_ms>4001);
    assert(!np_control_write_allowed(&c,&cmd,4001));
    passed("expired-temperature-blocks-enable-inside-current-command-deadline");
    puts("CONNECTOR_CONTROL_CASES=7");return 0;
}
