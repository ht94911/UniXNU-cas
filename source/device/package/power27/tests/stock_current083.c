/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Execute the production Buck and Control paths. Existing input-suspend
 * fixtures supply the actual mode9 cohort shape, not a second policy. */
#define main retained_input_suspend_main
#include "input_suspend081.c"
#undef main
static void running(NpBuck *b,NpBuckFacts *f,NpPdCaps *pd){
 init(b,f,pd);b->stock_current_enabled=1;b->state=NP_BUCK_PUMP_RUN;
 b->owned=250;b->input_suspend_confirmed=1;b->pump_request_ma=500;
 f->pump_enable=f->pump_switching=1;f->pump_known_off=0;f->pump_mode=0;
 f->ffc_active=1;f->policy_fv=4530;f->policy_fcc=4000;
 f->term_mv=4400;f->battery_mv=4200;f->pump_battery_mv=4200;
 f->battery_ma=1000;f->pump_bus_ma=500;f->vbus_mv=f->pump_bus_mv=17600;
 f->main_buck_state=7;f->main_buck_bus_ma=0;
 f->pump_bus_ocp_ma=4950;f->pump_bus_ocp_enabled=1;
 f->battery_soc=24;f->charger_thermal_ma=10000;
 b->cccv_gauge_ms=f->gauge_ms-1;
}
static void transition(NpBuck *b,NpBuckFacts *f,NpPdCaps *pd,NpBuckCommand *cmd,uint32_t ma){
 const uint32_t previous=b->pump_request_ma;
 assert(np_buck_next(b,f,cmd)==1&&cmd->property==NP_BUCK_PPS_PD);
 const uint32_t mv=(cmd->value>>16)*20;
 assert((cmd->value&65535)*50==ma&&b->pump_request_ma==previous);
 assert((uint64_t)mv*ma<=90000000u);
 const uint64_t id=cmd->id;assert(!np_buck_next(b,f,cmd)&&b->request_id==id);
 assert(np_buck_complete(b,id,0,0)==1&&b->pump_request_ma==previous);
 f->vbus_mv=f->pump_bus_mv=(int32_t)mv;
 fresh(b,f,pd,b->voltage_after_ms+100);assert(!np_buck_next(b,f,cmd));
 assert(b->voltage_samples==1&&b->pump_request_ma==previous);
 assert(!np_buck_next(b,f,cmd)&&b->voltage_samples==1);
 fresh(b,f,pd,f->now_ms+100);assert(!np_buck_next(b,f,cmd));
 assert(b->state==NP_BUCK_PUMP_RUN&&b->pump_request_ma==ma&&!b->unverified_effect);
}
static void controller(NpPowerControl *c){
 np_control_init(c,9);np_control_link(c,1,1);
 c->buck.stock_current_enabled=c->buck.input_suspend_enabled=1;
 c->allow_control=1;c->last_armed_attachment=c->attachment;
 c->buck.normal_fallback=1;c->buck.state=NP_BUCK_FINISHED;
 c->buck.lease_until=20000;c->buck.epoch=1;c->buck.attachment=c->attachment;
 c->buck.next_id=70;c->buck.changes=10;
 c->charger_thermal_enabled=1;c->charger_thermal_begin_ms=9900;
 c->charger_thermal=(NpChargerThermalCurrent){.epoch=1,.attachment=c->attachment,
     .sampled_ms=10000,.current_ua=1000000,.initialized=1,.valid=1};
 c->caps.epoch=c->caps.valid=1;c->caps.at_ms=10000;c->caps.present_mask=1;
 c->caps.entry[0]=(NpPdEntry){5000,5000,3000,NP_PD_FIXED};
 for(unsigned i=0;i<NP_META_COUNT;++i)c->meta[i]=(NpMeta){.at_ms=10000,.valid=1};
 c->meta[NP_META_ICL].value=3000;c->meta[NP_META_TERM].value=4470;
 c->meta[NP_META_ENABLED].value=1;c->meta[NP_META_TYPE].value=11;
 c->meta[NP_META_PD_STATE].value=2;c->meta[NP_META_DATA_ROLE].value=1;
 c->pump=(NpPump){.chip=0x85,.valid=23,.controls_valid=1,.switching_valid=1};c->pump_at=10000;
 c->sample.valid=0x7fff;
 c->sample.external=c->sample.charging=1;c->sample.gauge.present=1;
 c->sample.gauge.end_ms=c->sample.charger.end_ms=10000;
 c->sample.gauge.voltage_mv=4200;c->sample.gauge.current_ma=100;
 c->sample.gauge.temperature_centi_c=3650;c->sample.charger.usb_uv=5000000;
 c->jeita.vote=(NpJeitaVote){.valid=1,.full_valid=1,.enabled=1,.fcc_ma=4000,.fv_mv=4470,.iterm_ma=328};
 c->ffc_enabled=c->ffc_valid=1;
}
#ifndef NP_STOCK_CURRENT_MAIN
#define NP_STOCK_CURRENT_MAIN main
#endif
int NP_STOCK_CURRENT_MAIN(int argc,char **argv){
 assert(argc==2);unsigned scenario=(unsigned)atoi(argv[1]);assert(scenario<23);
 NpBuck b;NpBuckFacts f;NpPdCaps pd;NpBuckCommand cmd;running(&b,&f,&pd);
 if(scenario==0){
  assert(np_buck_pump_budget(&b,&f)==10000);
  f.charger_thermal_ma=22000;assert(np_buck_pump_budget(&b,&f)==15600);
  b.stock_current_enabled=0;assert(np_buck_pump_budget(&b,&f)==4000);
 }else if(scenario==1){
  f.charger_thermal_ma=22000;b.cccv.current_max_ma=7872;
  assert(np_buck_pump_budget(&b,&f)==7872);
  b.cccv.current_max_ma=15600;pd.entry[1].max_ma=2500;
  assert(np_buck_pump_budget(&b,&f)==10000);
  pd.entry[1].max_ma=5000;f.pump_bus_ocp_ma=2100;
  assert(np_buck_pump_budget(&b,&f)==8400);
 }else if(scenario==2){
  f.charger_thermal_valid=0;assert(!np_buck_pump_budget(&b,&f));
  f.charger_thermal_valid=1;f.charger_thermal_ma=0;assert(!np_buck_pump_budget(&b,&f));
  f.charger_thermal_ma=22000;f.pump_bus_ocp_enabled=0;assert(!np_buck_pump_budget(&b,&f));
 }else if(scenario==3){
  transition(&b,&f,&pd,&cmd,4950);assert(b.cccv_delta_mv>0);
  /* Thermal is the separate battery-feedback vote. Its lower value
   * makes the original curve regulator reduce voltage without guessing
   * that battery net current equals adapter current times ratio. */
  f.charger_thermal_ma=2000;f.battery_ma=3000;fresh(&b,&f,&pd,f.now_ms+1100);
  assert(np_buck_next(&b,&f,&cmd)==1&&b.cccv_delta_mv<0&&
     (cmd.value&65535)*50==4950);
 }else if(scenario==4){
  transition(&b,&f,&pd,&cmd,4950);pd.entry[1].max_ma=3000;
  fresh(&b,&f,&pd,f.now_ms+100);transition(&b,&f,&pd,&cmd,3000);
  pd.entry[1].max_ma=5000;fresh(&b,&f,&pd,f.now_ms+100);
  transition(&b,&f,&pd,&cmd,4950);
 }else if(scenario==5){
  b.pump_target_mv=b.confirmed_vbus_mv=19980;f.vbus_mv=f.pump_bus_mv=19980;
  f.battery_mv=4310;f.battery_ma=3000;f.policy_fv=4530;
  transition(&b,&f,&pd,&cmd,4500);
 }else if(scenario==6){
  assert(np_buck_next(&b,&f,&cmd)==1);
  const uint64_t id=cmd.id;f.charger_thermal_valid=0;
  NpBuck copy=b;copy.pending=0;assert(np_buck_next(&copy,&f,&cmd)==1&&cmd.property==NP_BUCK_PUMP_DISABLE);
  b.wire_accepted=1;assert(np_buck_complete(&b,id,-5,0)==1);
  assert(b.state==NP_BUCK_PUMP_STOP&&b.pump_request_ma==500);
 }else if(scenario==7){
  b.state=NP_BUCK_IDLE;b.epoch=b.attachment=0;b.owned=0;b.pump_target_mv=0;
  f.pump_enable=f.pump_switching=0;f.pump_known_off=1;f.vbus_mv=f.pump_bus_mv=5000;
  f.battery_soc=85;f.battery_mv=4000;
  assert(!np_buck_next(&b,&f,&cmd)&&b.normal_fallback&&b.state==NP_BUCK_FINISHED&&!b.pending);
 }else if(scenario==8){
  b.state=NP_BUCK_IDLE;b.epoch=b.attachment=0;b.owned=0;b.pump_target_mv=0;
  f.pump_enable=f.pump_switching=0;f.pump_known_off=1;f.vbus_mv=f.pump_bus_mv=5000;
  f.battery_soc=84;f.battery_mv=f.pump_battery_mv=4000;
  assert(np_buck_next(&b,&f,&cmd)==1&&cmd.property==NP_BUCK_FCC&&cmd.value==500);
  assert(b.pump_request_ma==2000&&!b.normal_fallback);
 }else if(scenario==9){
  f.charger_thermal_ma=1000;
  assert(np_buck_next(&b,&f,&cmd)==1&&cmd.property==NP_BUCK_PUMP_DISABLE&&b.normal_fallback);
  assert(b.stop&&b.state==NP_BUCK_PUMP_STOP);
 }else if(scenario==10){
  f.charger_thermal_ma=22000;b.cccv.current_max_ma=7872;
  f.battery_mv=4544;b.cccv.cycles=333;assert(np_buck_pump_budget(&b,&f)==7872);
  b.cccv.cycles=800;assert(np_buck_pump_budget(&b,&f)==7872);
 }else if(scenario>=18){
  /* 083's actual auth completion cleared the old fixed-only catalog.
   * Exercise the controller's next call before its pending APDO refresh. */
  b.state=NP_BUCK_IDLE;b.epoch=b.attachment=0;b.owned=0;b.pump_target_mv=0;
  f.pump_enable=f.pump_switching=0;f.pump_known_off=1;f.vbus_mv=f.pump_bus_mv=5000;
  f.battery_soc=27;f.battery_mv=f.pump_battery_mv=3723;f.battery_ma=504;
  const NpPdCaps valid=pd;const NpCccv curve=b.cccv;
  if(scenario==18)pd.valid=0;
  if(scenario==19)b.cccv.valid=0;
  if(scenario==20)pd.epoch=2;
  if(scenario==21)pd.at_ms=f.now_ms-3001;
  if(scenario==22)f.pump_bus_ocp_enabled=0;
  assert(!np_buck_next(&b,&f,&cmd)&&!b.normal_fallback&&b.state==NP_BUCK_IDLE&&b.armed&&!b.pending&&!b.owned);
  const uint64_t lease=b.lease_until;
  pd=valid;b.cccv=curve;f.pump_bus_ocp_enabled=1;fresh(&b,&f,&pd,f.now_ms+100);
  assert(np_buck_next(&b,&f,&cmd)==1&&cmd.property==NP_BUCK_FCC&&cmd.value==500);
  assert(!b.normal_fallback&&b.state==NP_BUCK_FCC_INITIALIZE&&b.lease_until==lease);
 }else{
  NpPowerControl c;NpAuxCommand a;controller(&c);
  if(scenario==12)c.buck.owned=128;
  if(scenario==13)c.ffc_active=c.ffc_owned=1;
  if(scenario==14)c.stopping=1;
  if(scenario==15)c.buck.lease_until=10000;
  if(scenario==16)c.buck.failures=1;
  if(scenario==17)c.buck.unverified_effect=1;
  (void)np_control_next(&c,10000,&a);
  if(scenario!=11){assert(c.buck.backend==NP_BUCK_OS4_PPS_ADAPTER_TEST);return 0;}
  assert(c.buck.backend==NP_BUCK_OS4_STOCK_POLICY&&c.buck.armed&&c.buck.lease_until==20000&&c.buck.next_id==71);
  assert(a.control==1&&a.property==NP_BUCK_FCC&&a.value==500&&np_control_write_allowed(&c,&a,10000));
  np_control_facts(&c,10000,&f);assert(f.policy_fcc==1000&&f.charger_thermal_ma==1000);
  const uint32_t lease=(uint32_t)c.buck.lease_until;
  assert(np_control_complete(&c,&a,0,0,0,10020)==1);
  c.meta[NP_META_SUSPEND].valid=0;np_control_facts(&c,10020,&f);assert(f.valid);
  f.charger_thermal_ma=500;
  (void)np_control_next(&c,20000,&a);assert(c.buck.stop&&c.buck.lease_until==lease);
 }
 printf("PASS stockCurrent083 case%u actual budget, PPS confirmation or bounded normal handoff\n",scenario);
 return 0;
}
