/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Real Control/Buck admission and the existing ICL readback broker. */
#include <errno.h>
#define NP_STOCK_CURRENT_MAIN retained_stock_current_main
#include "stock_current083.c"
#undef NP_STOCK_CURRENT_MAIN

static void ready_normal(NpPowerControl *c)
{
 controller(c);
 c->buck.backend=NP_BUCK_OS4_STOCK_POLICY;c->buck.armed=1;
 c->buck.stop=0;c->adapter_verified=1;np_control_adapter_support(c,1);
 c->buck.state=NP_BUCK_POLICY_MONITOR;c->buck.epoch=1;
 c->buck.attachment=c->attachment;c->buck.owned=7;c->buck.target_fcc=1500;
 c->buck.stock.configured=1;c->buck.stock.seen=11;
 c->buck.stock.baseline[0]=3000;c->buck.stock.actual[0]=1500;
 c->buck.stock.target[0]=1500;c->buck.stock.baseline[1]=4400;
 c->buck.stock.actual[1]=c->buck.stock.target[1]=4470;
 c->buck.stock.baseline[3]=c->buck.stock.actual[3]=c->buck.stock.target[3]=1;
 c->caps.present_mask=3;
 c->caps.entry[1]=(NpPdEntry){3600,20000,5000,NP_PD_APDO};
 c->meta[NP_META_ICL].value=1500;
 c->charger_thermal.current_ua=3500000;
 c->sample.gauge.soc=65;c->sample.gauge.raw[2]=3095;
 c->sample.gauge.cycles=334;c->sample.gauge.current_ma=1000;
 c->sample.gauge.full_mah=5700;c->sample.gauge.remaining_mah=3685;
 c->sample.gauge.voltage_mv=c->pump.battery_mv=4048;
 c->sample.charger.epoch=1;c->sample.charger.state_valid=1;
 c->sample.charger.state_raw=3;c->sample.charger.usb_ua=500000;
 c->sample.charger.input_current_scope=NP_INPUT_CURRENT_MAIN_BUCK;
 c->pump.bus_mv=5000;c->pump.die_centi_c=4000;
 c->pump.protection.valid=c->pump.protection.bus_ocp_enabled=1;
 c->pump.protection.bus_ocp_ma=3300;
 c->pump.controls_valid=c->pump.switching_valid=1;
 np_control_profile(c,&(NpGaugeIdentity){.cell_code='F',.device_name="BM6N",.valid=3},1);
 np_control_sample(c,&c->sample,&c->pump,0,10000);
}

int main(int argc,char **argv)
{
 assert(argc==2);unsigned scenario=(unsigned)atoi(argv[1]);assert(scenario<18);
 NpPowerControl c;ready_normal(&c);NpBuckFacts f;NpBuck planned;
 NpAuxCommand command;uint32_t icl=0;
 if(scenario>=1&&scenario<=12){
  if(scenario==1)c.charger_thermal.current_ua=1500000;
  if(scenario==2)c.charger_thermal.valid=0;
  if(scenario==3)c.caps.at_ms=6999;
  if(scenario==4)c.sample.gauge.soc=85;
  if(scenario==5)c.pump.protection.faults=1;
  if(scenario==6)c.buck.stock.baseline[0]=1500;
  if(scenario==7)c.buck.owned&=~1u;
  if(scenario==8)c.buck.lease_until=10000;
  if(scenario==9)c.buck.pending=1;
  if(scenario==10)c.buck.unverified_effect=1;
  if(scenario==11)c.buck.stop=1;
  if(scenario==12)c.buck.cccv.cycles_valid=0;
  np_control_facts(&c,10000,&f);
  assert(!np_buck_prepare_reentry(&c.buck,&f,&planned,&icl));
  puts("PASS090 unavailable or ineligible cohort keeps the normal owner");return 0;
 }
 assert(np_control_next(&c,10000,&command)==1);
 assert(command.control==1&&command.property==NP_BUCK_ICL&&command.value==3000);
 assert(c.buck.backend==NP_BUCK_OS4_STOCK_POLICY&&c.buck.stock.reentry==1);
 assert(c.buck.owned==7&&c.buck.lease_until==20000&&c.buck.next_id==71);
 assert(np_control_write_allowed(&c,&command,10000));
 if(scenario==13||scenario==14){
  if(scenario==13)c.charger_thermal.current_ua=1000000;
  else c.sample.gauge.soc=85;
  assert(!np_control_write_allowed(&c,&command,10000));
  assert(c.buck.owned==7&&c.pending);return 0;
 }
 if(scenario==15){
  c.buck.wire_accepted=1;
  assert(np_control_complete(&c,&command,-ETIMEDOUT,0,0,10020)>0);
  assert(c.buck.backend==NP_BUCK_OS4_STOCK_POLICY&&c.buck.stop&&c.buck.owned==7);
  assert(c.buck.state==NP_BUCK_POLICY_DISABLE);return 0;
 }
 assert(np_control_complete(&c,&command,0,0,0,10020)==1);
 assert(c.buck.unverified_effect&&c.buck.stock.reentry==1);
 assert(np_control_next(&c,10020,&command)==1&&command.control==1&&!command.write);
 assert(command.property==NP_BUCK_ICL);
 uint8_t answer[4];np_put32(answer,scenario==16?1500:3000);
 assert(np_control_complete(&c,&command,0,answer,sizeof(answer),10040)==1);
 if(scenario==16){
  assert(c.buck.stock.reentry==2&&c.buck.stock.actual[0]==1500);
  (void)np_control_next(&c,10040,&command);
  assert(c.buck.backend==NP_BUCK_OS4_STOCK_POLICY&&c.buck.stock.reentry==4);
  c.buck.pending=c.pending=c.buck.unverified_effect=0;
  c.buck.state=NP_BUCK_POLICY_MONITOR;c.buck.stock.target[0]=1500;
  np_control_facts(&c,10040,&f);
  assert(!np_buck_prepare_reentry(&c.buck,&f,&planned,&icl));return 0;
 }
 if(scenario==17){
  c.stopping=1;(void)np_control_next(&c,10040,&command);
  assert(c.buck.backend==NP_BUCK_OS4_STOCK_POLICY);return 0;
 }
 assert(np_control_next(&c,10040,&command)==1);
 assert(command.control==1&&command.property==NP_BUCK_FCC&&command.value==500);
 assert(c.buck.backend==NP_BUCK_OS4_PPS_ADAPTER_TEST&&c.buck.stock.reentry==3);
 assert(c.buck.owned==2&&c.buck.stock.normal_owned==5&&c.buck.lease_until==20000);
 assert(np_buck_all_owned(&c.buck)==7);
 assert(c.buck.next_id==73&&c.buck.stock.baseline[0]==3000);
 assert(np_control_write_allowed(&c,&command,10040));
 puts("PASS090 ACK and actual ICL readback precede FCC/startup, with retained votes/lease/IDs");
 return 0;
}
