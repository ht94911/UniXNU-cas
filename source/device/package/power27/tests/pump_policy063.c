/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Real controller through start, silent expiry, measured exit, and failures. */
#include "NezhaPowerControl.h"
#include "NezhaMca.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned scenario,mode_calls,wd_calls,enables,disables,exit_adc,restores,pps,low,expiry;
static uint32_t actual_mv=5000,actual_fcc=500;static uint8_t pump_mode,pump_on;
static uint64_t quiet_began;
static void seed(NpPowerControl *c,uint64_t now){
 for(unsigned i=0;i<NP_META_COUNT;++i)c->meta[i]=(NpMeta){0,0,now,0,1};
 c->meta[NP_META_ICL].value=3000;c->meta[NP_META_TERM].value=4400;
 c->meta[NP_META_ENABLED].value=1;c->meta[NP_META_TYPE].value=11;
 c->meta[NP_META_DATA_ROLE].value=1;c->meta[NP_META_PD_STATE].value=2;
 c->caps.valid=1;c->caps.epoch=1;c->caps.at_ms=now;c->caps.present_mask=3;
 c->caps.entry[0]=(NpPdEntry){5000,5000,3000,NP_PD_FIXED};
 c->caps.entry[1]=(NpPdEntry){5000,11000,3000,NP_PD_APDO};
 NpSnapshot s={0};s.valid=0x7fff;s.external=s.charging=1;s.at_ms=now;
 s.gauge.present=1;s.gauge.soc=60;s.gauge.voltage_mv=4250;s.gauge.temperature_centi_c=3000;
 s.gauge.raw[2]=3030;s.gauge.remaining_mah=4500;s.gauge.full_mah=5700;
 s.gauge.current_ma=pump_on?3000:(int32_t)actual_fcc;
 s.gauge.end_ms=s.charger.end_ms=now;s.charger.usb_uv=(int32_t)actual_mv*1000;
 NpPump p={0};p.chip=0x85;p.controls_valid=p.switching_valid=1;p.valid=22;
 p.bus_mv=(int32_t)actual_mv;p.battery_mv=4250;p.die_centi_c=3000;
 p.mode=pump_mode;p.enable=p.switching=pump_on;p.control[13]=pump_mode;p.control[2]=3;
 (void)np_sc8585_protection_decode(&p.protection,0x85,p.control,0);
 if(scenario==1&&c->buck.state==NP_BUCK_PUMP_RUN){
  s.gauge.temperature_centi_c=5500;s.gauge.raw[2]=3280;}
 if(scenario==2&&c->buck.state==NP_BUCK_PUMP_OBSERVE_PPS)p.bus_mv=5000;
 if(scenario==3&&c->buck.state==NP_BUCK_PUMP_RUN)p.protection.faults=NP_PUMP_TSHUT;
 if(scenario==4&&c->buck.state==NP_BUCK_PUMP_OBSERVE_PPS)c->caps.at_ms=c->buck.voltage_after_ms;
 if(np_buck_pump_quiet(&c->buck))p.valid=0;
 np_control_sample(c,&s,&p,0,now);
 if(scenario==10&&c->buck.state==NP_BUCK_PD_OBSERVE_5V)
  c->pump_at=c->buck.voltage_after_ms;
 NpConnectorThermal t={0};t.enabled=1;t.generation=now;t.begin_ms=now-2;t.end_ms=now;t.valid_mask=t.attempted=3;
 for(unsigned i=0;i<2;++i){t.sampled_ms[i]=now;t.reading[i].converted=t.reading[i].quiescent=1;t.reading[i].centi_c=3000;}
 np_control_connector_sample(c,&t,now);
 c->allow_control=1;
}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],0,10);assert(scenario<11);
 NpPowerControl c;np_control_init(&c,7);np_control_connector_policy_enable(&c,1);np_control_link(&c,1,1);
 NpGaugeIdentity id={0};id.valid=3;id.cell_code='F';memcpy(id.device_name,"BM6N",5);np_control_profile(&c,&id,1);
 for(uint64_t now=1000;now<160000;now+=100){
  seed(&c,now);
  if((scenario==7||scenario==9)&&enables&&c.buck.state==NP_BUCK_PUMP_RUN)np_control_stop(&c);
  if(c.buck.state==NP_BUCK_PUMP_QUIET&&!quiet_began)quiet_began=now;
  NpAuxCommand cmd={0};int got=np_control_next(&c,now,&cmd);if(got<=0)continue;
  uint8_t reply[NP_PD_BYTES]={0};int error=0;
  if(cmd.control==2){
   assert(np_control_register_allowed(&c,&cmd,now));c.buck.wire_accepted=1;reply[0]=1;
   switch(cmd.property){
    case NP_BUCK_PUMP_MODE1:++mode_calls;pump_mode=1;assert(actual_mv==5000);break;
    case NP_BUCK_PUMP_WATCHDOG:++wd_calls;assert(mode_calls==1&&pump_mode==1);break;
    case NP_BUCK_PUMP_ENABLE:++enables;assert(cmd.value==8800&&actual_mv==8800&&pps==1&&wd_calls==1);
     pump_on=1;if(scenario==5)error=-ETIMEDOUT;break;
    case NP_BUCK_PUMP_EXPIRY:++expiry;assert(quiet_began&&now-quiet_began>=7900);reply[0]=scenario!=6;
     if(scenario!=6)pump_on=0;
     break;
    case NP_BUCK_PUMP_DISABLE:++disables;if(scenario==7)error=-EIO;else pump_on=0;break;
    case NP_BUCK_PUMP_EXIT_ADC:++exit_adc;assert(!pump_on);break;
    case NP_BUCK_PUMP_MODE_RESTORE:++restores;assert(!pump_on&&actual_mv==5000);pump_mode=0;break;
    default:assert(0);
   }
  }else if(cmd.control){
   assert(cmd.write&&np_control_write_allowed(&c,&cmd,now));c.buck.wire_accepted=1;
   if(cmd.property==NP_BUCK_FCC){assert(cmd.value==500||cmd.value==100);actual_fcc=cmd.value;}
   else if(cmd.property==NP_BUCK_PPS_PD){++pps;assert(cmd.value==((440u<<16)|40u));actual_mv=8800;if(scenario==8)error=-ETIMEDOUT;}
   else{assert(cmd.property==NP_BUCK_FIXED_PD&&cmd.value==5000);++low;actual_mv=5000;}
  }else{
   assert(cmd.index<NP_META_COUNT&&cmd.index!=NP_META_PPS);
   if(cmd.index==NP_META_PDOS){np_put32(reply,5000);np_put32(reply+4,5000);np_put32(reply+8,3000);
    np_put32(reply+16,5000);np_put32(reply+20,11000);np_put32(reply+24,3000);np_put32(reply+28,3);}
   else if(cmd.reply_bytes==1)reply[0]=(uint8_t)c.meta[cmd.index].value;
   else np_put32(reply,c.meta[cmd.index].value);
  }
  (void)np_control_complete(&c,&cmd,error,reply,cmd.reply_bytes,now);
  if(c.buck.state==NP_BUCK_FINISHED||c.buck.state==NP_BUCK_UNCERTAIN)break;
 }
 if(scenario==7)assert(c.buck.state==NP_BUCK_UNCERTAIN&&pump_on&&disables==1&&c.buck.owned);
 else if(scenario==10)assert(c.buck.state==NP_BUCK_UNCERTAIN&&!pump_on&&(c.buck.owned&24)==24&&!restores&&low==1);
 else assert(c.buck.state==NP_BUCK_FINISHED&&!c.buck.owned&&!pump_on&&actual_mv==5000&&restores==1);
 if(!scenario)assert(c.buck.pump_shutdown_verified&&enables==1&&expiry==1&&pps==1&&low==1);
 if(scenario==1||scenario==3||scenario==5||scenario==9)assert(enables==1&&disables==1&&!expiry);
 if(scenario==2||scenario==4||scenario==8)assert(!enables&&pps==1&&low==1);
 if(scenario==6)assert(!c.buck.pump_shutdown_verified&&expiry==1&&disables==1);
 printf("PASS pumpPolicy063 case%u state%u mode%u WD%u enable%u stop%u expiry%u verified%u\n",
  scenario,c.buck.state,mode_calls,wd_calls,enables,disables,expiry,c.buck.pump_shutdown_verified);
}
