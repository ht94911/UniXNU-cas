/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Actual Control/Buck/Pd/Charge calls with a local MCA endpoint. */
#include "NezhaPowerControl.h"
#include "NezhaMca.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum { NORMAL,FIXED_ONLY,APDO_ONLY,LOW_APDO,LOW_ICL,OLD_PUMP_SAMPLE,PMIC_LOW_VOLTAGE,
 PUMP_LOW_VOLTAGE,MISMATCH_RUNNING,LOST_ACK,WRONG_ROLE,OVP_REFUSED,
 OVP_UNCERTAIN,EPOCH_LOST,PD_TO_PPS,SUSPEND_RUNNING,NO_VOLTAGE,HOT_RUNNING,
 NO_START_AUTH,CAPS_LOST_AFTER_PROTECT,TAMPERED_REQUEST,APDO_LIMIT_LOST_RUNNING,
 PUMP_FAULT_BEFORE_START,PUMP_FAULT_RUNNING,PUMP_FAULT_BEFORE_PPS,
 PUMP_FAULT_BEFORE_FCC,ADC_FAULT_BEFORE_START,ADC_FAULT_RUNNING,
 WARM_JEITA,WARM_FV_TOO_HIGH,PROFILE_UNKNOWN,CONNECTOR_HOT_RUNNING,
 JEITA_HOT_RUNNING,ICL6100_AFTER_PPS,ICL10000_AFTER_PPS,
 ICL_ABOVE_APDO_AFTER_PPS,ICL_UNKNOWN_AFTER_PPS,REPEATED_PUMP_SAMPLE,CASE_COUNT };
static unsigned scenario,pps_writes,high_fcc,low_writes,local_writes;
static unsigned fault_observed,wire_denied;
static uint64_t first_pump_at;
static uint32_t actual_mv=5000,actual_fcc=500;static uint8_t ovp=15;
static uint32_t properties[]={0x2008,0x2005,0x2007,0x2003,0x200d,0x200e,
 0x201b,0x2000c,0x21002,0x21014,0x21018,0x2101c,0x2100d,0x2100e,0x21022,0x21023};
static void reply(NpPowerControl *c,NpAuxCommand *cmd,uint64_t now) {
 uint8_t data[NP_PD_BYTES]={0};size_t n=cmd->reply_bytes;int error=0;
 if(cmd->control==2){
  assert(np_control_register_allowed(c,cmd,now)&&cmd->property==NP_BUCK_USB_OVP);
  assert(actual_mv<=5500&&(cmd->value>>8)==ovp);++local_writes;
  if(scenario==OVP_REFUSED&&cmd->value==(15u<<8))error=-EACCES;
  else {c->buck.wire_accepted=1;if(scenario==OVP_UNCERTAIN&&cmd->value==(15u<<8))error=-EIO;
   else ovp=(uint8_t)cmd->value&15;}
  data[0]=ovp;
 }else if(cmd->control){
  if((scenario==PUMP_FAULT_BEFORE_PPS&&cmd->property==NP_BUCK_PPS_PD)||
     (scenario==PUMP_FAULT_BEFORE_FCC&&cmd->property==NP_BUCK_FCC&&cmd->value==1500)){
   uint8_t bank[22]={0};bank[2]=ovp;bank[0x13-1]=0x40;
   assert(!np_sc8585_protection_decode(&c->pump.protection,0x85,bank,0));
   assert(!np_control_write_allowed(c,cmd,now));++wire_denied;
   (void)np_control_complete(c,cmd,-EACCES,data,n,now);return;
  }
  if(scenario==TAMPERED_REQUEST&&cmd->property==NP_BUCK_PPS_PD){
   NpAuxCommand wrong=*cmd;++wrong.value;assert(!np_control_write_allowed(c,&wrong,now));
  }
  assert(np_control_write_allowed(c,cmd,now));c->buck.wire_accepted=1;
  if(cmd->property==NP_BUCK_PPS_PD){
   assert(cmd->value==((450u<<16)|40u)&&ovp==0&&actual_fcc==500);++pps_writes;
   assert(pps_writes==1);
   if(scenario!=NO_VOLTAGE)actual_mv=9000;
   if(scenario==LOST_ACK)error=-ETIMEDOUT;
   if(scenario==PD_TO_PPS){
    const uint64_t attachment=c->attachment;
    c->meta[NP_META_TYPE].value=11;
    assert(np_control_usb_type(c,1,12,now)==0&&c->attachment==attachment&&c->caps.valid);
   }
  }else if(cmd->property==NP_BUCK_FIXED_PD){
   assert(cmd->value==5000);++low_writes;actual_mv=5000;
  }else {
   assert(cmd->property==NP_BUCK_FCC&&(cmd->value==100||cmd->value==500||cmd->value==1500));
   if(cmd->value==1500){assert(actual_mv==9000&&c->buck.confirmed_vbus_mv==9000&&c->caps.valid);++high_fcc;}
   actual_fcc=cmd->value;
  }
 }else {
  assert(cmd->index<NP_META_COUNT&&properties[cmd->index]==cmd->property);uint32_t value=0;
  switch(cmd->index){
   case NP_META_ICL:
    value=scenario==LOW_ICL?1500:3000;
    if(pps_writes&&scenario==ICL6100_AFTER_PPS)value=6100;
    if(pps_writes&&scenario==ICL10000_AFTER_PPS)value=10000;
    if(pps_writes&&scenario==ICL_ABOVE_APDO_AFTER_PPS)value=6101;
    if(pps_writes&&scenario==ICL_UNKNOWN_AFTER_PPS)value=UINT32_MAX;
    break;
   case NP_META_TERM:value=scenario==WARM_FV_TOO_HIGH?4480:4400;break;case NP_META_ENABLED:value=1;break;
   case NP_META_TYPE:value=scenario==PD_TO_PPS&&pps_writes?12:11;break;
   case NP_META_DATA_ROLE:value=scenario==WRONG_ROLE?0:1;break;
   case NP_META_PD_STATE:value=2;break;
   case NP_META_PDOS:
    np_put32(data,5000);np_put32(data+4,5000);np_put32(data+8,3000);
    if(scenario!=APDO_ONLY){np_put32(data+16,9000);np_put32(data+20,9000);np_put32(data+24,3000);}
    if(scenario!=FIXED_ONLY){np_put32(data+32,5000);np_put32(data+36,11000);
     uint32_t max_ma=scenario==LOW_APDO||(scenario==APDO_LIMIT_LOST_RUNNING&&high_fcc)?1500:3000;
     if(scenario==ICL6100_AFTER_PPS||scenario==ICL_ABOVE_APDO_AFTER_PPS)max_ma=6100;
     if(scenario==ICL10000_AFTER_PPS)max_ma=10000;
     np_put32(data+40,max_ma);np_put32(data+44,3);}
    break;
   case NP_META_PPS:assert(0&&"GET2101c has no actual firmware implementation");break;
   default:break;
  }
  if(cmd->index!=NP_META_PDOS){if(n==1)data[0]=(uint8_t)value;else np_put32(data,value);}
 }
 (void)np_control_complete(c,cmd,error,n?data:NULL,n,now);
}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],NULL,10);assert(scenario<CASE_COUNT);
 NpPowerControl c;np_control_init(&c,6);np_control_connector_policy_enable(&c,1);np_control_link(&c,1,1);
 NpGaugeIdentity identity={0};identity.valid=3;identity.cell_code='F';memcpy(identity.device_name,"BM6N",5);
 np_control_profile(&c,&identity,1);
 c.allow_control=scenario!=NO_START_AUTH;unsigned fault=0;
 for(uint64_t now=1000;now<350000;now+=100){
  NpSnapshot s={0};s.generation=1;s.valid=0x7fff;s.external=s.charging=1;
  s.gauge.present=1;s.gauge.soc=80;s.gauge.voltage_mv=4300;
  s.gauge.temperature_centi_c=(fault&&(scenario==HOT_RUNNING||scenario==JEITA_HOT_RUNNING))?5500:
   (scenario==WARM_JEITA||scenario==WARM_FV_TOO_HIGH)?3650:3000;
  s.gauge.raw[2]=(uint16_t)(2730+s.gauge.temperature_centi_c/10);
  s.gauge.remaining_mah=4500;s.gauge.full_mah=5700;
  if(scenario==PROFILE_UNKNOWN)c.identity.valid=0;
  s.gauge.current_ma=(int32_t)actual_fcc;s.gauge.end_ms=s.charger.end_ms=(now/2000)*2000;
  s.charger.usb_uv=(int32_t)((scenario==PMIC_LOW_VOLTAGE&&actual_mv==9000)?5000:actual_mv)*1000;s.at_ms=now;
  NpPump p={0};p.chip=0x85;p.controls_valid=p.switching_valid=1;p.valid=18;
  p.bus_mv=(int32_t)actual_mv;p.die_centi_c=3000;p.control[2]=ovp;
  if(scenario==PUMP_LOW_VOLTAGE&&actual_mv==9000)p.bus_mv=5000;
  if(scenario==MISMATCH_RUNNING&&high_fcc&&actual_mv==9000)p.bus_mv=8400;
  if(scenario==PUMP_FAULT_BEFORE_START||(scenario==PUMP_FAULT_RUNNING&&high_fcc))
   p.control[0x13-1]=0x40;
  assert(!np_sc8585_protection_decode(&p.protection,0x85,p.control,0));
  np_control_sample(&c,&s,&p,0,now);
  if(scenario==OLD_PUMP_SAMPLE&&c.buck.state==NP_BUCK_PD_OBSERVE_9V)
   c.pump_at=c.buck.voltage_after_ms;
  if(scenario==REPEATED_PUMP_SAMPLE&&c.buck.state==NP_BUCK_PD_OBSERVE_9V){
   if(!first_pump_at)first_pump_at=now;
   c.pump_at=first_pump_at;
  }
  NpConnectorThermal connector={0};connector.enabled=1;connector.generation=now/100;
  connector.begin_ms=now-2;connector.end_ms=now;connector.attempted=connector.valid_mask=3;
  connector.sampled_ms[0]=now-1;connector.sampled_ms[1]=now;
  for(unsigned i=0;i<2;++i){connector.reading[i].converted=connector.reading[i].quiescent=1;
   connector.reading[i].centi_c=(scenario==CONNECTOR_HOT_RUNNING&&high_fcc)?6500:3000;}
  np_control_connector_sample(&c,&connector,now);
  if(scenario==ADC_FAULT_BEFORE_START||(scenario==ADC_FAULT_RUNNING&&high_fcc))
   c.adc_error=ETIMEDOUT;
  NpBuckFacts facts;np_control_facts(&c,now,&facts);
  if(facts.fault&(NP_FAULT_PUMP|NP_FAULT_ADC))fault_observed=1;
  if(c.buck.state==NP_BUCK_RUNNING){
   fault=1;if(scenario==SUSPEND_RUNNING)np_control_stop(&c);
   if(scenario==EPOCH_LOST){np_control_link(&c,2,1);NpAuxCommand cmd;(void)np_control_next(&c,now,&cmd);break;}
  }
  if(scenario==CAPS_LOST_AFTER_PROTECT&&ovp==0&&!pps_writes){c.caps.valid=0;np_control_stop(&c);}
  NpAuxCommand cmd;int got=np_control_next(&c,now,&cmd);if(got>0)reply(&c,&cmd,now);
  if(c.buck.state==NP_BUCK_UNCERTAIN)break;
  if(c.buck.state==NP_BUCK_FINISHED&&(local_writes||pps_writes))break;
 }
 if(scenario==FIXED_ONLY||scenario==LOW_APDO||scenario==LOW_ICL||scenario==WRONG_ROLE||scenario==NO_START_AUTH||scenario==PUMP_FAULT_BEFORE_START||scenario==ADC_FAULT_BEFORE_START||scenario==WARM_FV_TOO_HIGH||scenario==PROFILE_UNKNOWN){
  assert(!pps_writes&&!high_fcc&&!local_writes);
  if(scenario==PUMP_FAULT_BEFORE_START)assert(fault_observed);
  if(scenario==ADC_FAULT_BEFORE_START)assert(fault_observed);
 }else if(scenario==ICL_UNKNOWN_AFTER_PPS){
  /* An unknown firmware sentinel still prevents any new control write.
   * Preserve the existing effects; this test must not call it a clean exit. */
  assert(c.buck.state==NP_BUCK_PD_REQUEST_5V&&c.buck.owned==12&&
   pps_writes==1&&!high_fcc&&!low_writes&&actual_fcc==100);
  assert(!c.meta[NP_META_ICL].valid);
 }else if(scenario==OVP_UNCERTAIN||scenario==EPOCH_LOST){assert(c.buck.state==NP_BUCK_UNCERTAIN&&c.buck.owned);}
 else {
  if(c.buck.state!=NP_BUCK_FINISHED||c.buck.owned||c.buck.unverified_effect)
   fprintf(stderr,"case%u state%u blocked%u owned%u pps%u high%u low%u\n",scenario,c.buck.state,c.buck.blocked,c.buck.owned,pps_writes,high_fcc,low_writes);
  assert(c.buck.state==NP_BUCK_FINISHED&&!c.buck.owned&&!c.buck.pending&&!c.buck.unverified_effect);
  assert(actual_mv==5000&&ovp==15&&pps_writes<=1&&low_writes<=1);
  if(scenario==NORMAL||scenario==APDO_ONLY||scenario==PD_TO_PPS||scenario==TAMPERED_REQUEST||scenario==WARM_JEITA||
     scenario==ICL6100_AFTER_PPS||scenario==ICL10000_AFTER_PPS)
   assert(pps_writes==1&&high_fcc==1&&low_writes==1&&actual_fcc==500);
  if(scenario==LOST_ACK||scenario==NO_VOLTAGE||scenario==OLD_PUMP_SAMPLE||
     scenario==PMIC_LOW_VOLTAGE||scenario==PUMP_LOW_VOLTAGE||scenario==REPEATED_PUMP_SAMPLE)
   assert(pps_writes==1&&!high_fcc&&actual_fcc==100);
  if(scenario==APDO_LIMIT_LOST_RUNNING)assert(pps_writes==1&&high_fcc==1&&actual_fcc==100);
  if(scenario==PUMP_FAULT_RUNNING)assert(fault_observed&&pps_writes==1&&high_fcc==1&&low_writes==1&&actual_fcc==100);
  if(scenario==PUMP_FAULT_BEFORE_PPS)assert(wire_denied==1&&!pps_writes&&!high_fcc&&actual_fcc==100);
  if(scenario==PUMP_FAULT_BEFORE_FCC)assert(wire_denied==1&&pps_writes==1&&!high_fcc&&low_writes==1&&actual_fcc==100);
  if(scenario==ADC_FAULT_RUNNING)assert(fault_observed&&pps_writes==1&&high_fcc==1&&low_writes==1&&actual_fcc==100);
  if(scenario==CONNECTOR_HOT_RUNNING||scenario==JEITA_HOT_RUNNING)assert(pps_writes==1&&high_fcc==1&&low_writes==1&&actual_fcc==100);
  if(scenario==MISMATCH_RUNNING)assert(pps_writes==1&&high_fcc==1&&low_writes==1&&actual_fcc==100);
  if(scenario==ICL_ABOVE_APDO_AFTER_PPS)assert(pps_writes==1&&!high_fcc&&actual_fcc==100);
 }
 printf("PASS PPS backend046 case%u pps%u high%u fixed5V%u local%u state%u\n",scenario,pps_writes,high_fcc,low_writes,local_writes,c.buck.state);
 return 0;
}
