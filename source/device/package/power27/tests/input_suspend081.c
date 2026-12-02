/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaPowerControl.h"
#include "NezhaMca.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void fresh(NpBuck *b,NpBuckFacts *f,NpPdCaps *pd,uint64_t ms){
 f->now_ms=f->sampled_ms=f->gauge_ms=f->charger_ms=f->pump_ms=ms;
 b->cccv.sampled_ms=pd->at_ms=ms;
}
static void init(NpBuck *b,NpBuckFacts *f,NpPdCaps *pd){
 memset(b,0,sizeof(*b));memset(f,0,sizeof(*f));memset(pd,0,sizeof(*pd));
 pd->epoch=pd->valid=1;pd->present_mask=3;
 pd->entry[0]=(NpPdEntry){5000,5000,3000,NP_PD_FIXED};pd->entry[1]=(NpPdEntry){3600,20000,5000,NP_PD_APDO};
 b->backend=NP_BUCK_OS4_PPS_ADAPTER_TEST;b->armed=1;b->input_suspend_enabled=1;
 b->epoch=b->attachment=1;b->state=NP_BUCK_PUMP_INPUT_SUSPEND;b->owned=2;
 b->pump_target_mv=17600;b->pump_request_ma=850;b->lease_until=300000;
 b->cccv=(NpCccv){.epoch=1,.attachment=1,.stage=0,.rows=5,.valid=1,.initialized=1,.voltage_mv=4310,.current_max_ma=15600,.current_min_ma=12400,.cycles=332,.cycles_valid=1,.last_voltage_mv=4524};
 f->epoch=f->attachment=1;f->valid=f->online=f->charge_enabled=f->pmic_charging=f->policy_valid=f->policy_enabled=1;
 f->real_type=11;f->stock_support100w=1;f->pd_state=f->data_role=2;f->icl_ma=5000;f->term_mv=4400;f->policy_fcc=4000;f->policy_fv=4470;
 f->battery_mv=f->pump_battery_mv=4250;f->battery_ma=500;f->temperature_centi_c=3650;f->vbus_mv=f->pump_bus_mv=5000;
 f->pump_controls_valid=f->pump_switching_valid=f->pump_known_off=f->pump_protection_valid=1;f->pump_valid=23;f->pump_die_centi_c=4000;
 f->main_buck_bus_valid=f->main_buck_state_valid=1;f->main_buck_bus_ma=500;f->main_buck_state=3;
 f->pd=pd;f->charger_thermal_enabled=f->charger_thermal_valid=1;f->charger_thermal_ma=3500;
 fresh(b,f,pd,10000);assert(!np_adapter_select(pd,1,11,1,&b->adapter));
}
static void acknowledged(NpBuck *b,NpBuckFacts *f,NpPdCaps *pd,NpBuckCommand *cmd,uint32_t property,uint32_t value){
 assert(np_buck_next(b,f,cmd)==1&&cmd->property==property&&cmd->value==value);
 assert(np_buck_complete(b,cmd->id,0,0)==1);fresh(b,f,pd,f->now_ms+200);
}
int main(int argc,char **argv){
 assert(argc==2);unsigned scenario=(unsigned)atoi(argv[1]);assert(scenario<14);
 NpBuck b;NpBuckFacts f;NpPdCaps pd;NpBuckCommand cmd={0};init(&b,&f,&pd);
 assert(np_buck_next(&b,&f,&cmd)==1&&cmd.property==NP_BUCK_INPUT_SUSPEND&&cmd.value==1);
 uint64_t id=cmd.id;assert(!np_buck_next(&b,&f,&cmd)&&b.request_id==id);
 if(scenario==1){b.wire_accepted=1;assert(np_buck_complete(&b,id,-5,0)==-1);assert(b.state==NP_BUCK_UNCERTAIN&&(b.owned&128));assert(np_buck_next(&b,&f,&cmd)==-1);return 0;}
 assert(np_buck_complete(&b,id,0,0)==1&&(b.owned&128)&&b.unverified_effect);
 f.pmic_charging=0;f.main_buck_state=6;f.main_buck_bus_ma=0;f.battery_ma=-500;
 if(scenario==2){f.main_buck_bus_ma=306;fresh(&b,&f,&pd,32000);assert(!np_buck_next(&b,&f,&cmd));assert(b.state==NP_BUCK_PUMP_STOP&&(b.owned&128));return 0;}
 if(scenario==3){f.epoch=2;assert(np_buck_next(&b,&f,&cmd)==-1&&(b.owned&128));return 0;}
 fresh(&b,&f,&pd,12000);assert(!np_buck_next(&b,&f,&cmd)&&b.input_samples==1&&!b.input_suspend_confirmed);
 assert(!np_buck_next(&b,&f,&cmd)&&b.input_samples==1);
 fresh(&b,&f,&pd,12100);assert(!np_buck_next(&b,&f,&cmd)&&b.input_suspend_confirmed&&b.state==NP_BUCK_PUMP_SET_MODE);
 if(scenario>=9){
  b.pump_target_mv=15200;f.battery_mv=f.pump_battery_mv=3576;
  acknowledged(&b,&f,&pd,&cmd,NP_BUCK_PUMP_MODE1,0);
  acknowledged(&b,&f,&pd,&cmd,NP_BUCK_PUMP_WATCHDOG,5000);
  if(scenario==10){
   f.pump_ms=b.input_after_ms;
   assert(!np_buck_next(&b,&f,&cmd)&&b.state==NP_BUCK_PUMP_REQUEST_PPS&&!b.pending&&b.pump_target_mv==15200);
   return 0;
  }
  if(scenario==11){
   f.pump_battery_mv=2999;
   assert(!np_buck_next(&b,&f,&cmd)&&b.blocked==NP_BUCK_VOLTAGE&&!b.pending);
   return 0;
  }
  if(scenario==13){
   b.adapter.minimum_mv=15100;pd.entry[1].min_mv=15100;
   assert(!np_buck_next(&b,&f,&cmd)&&!b.pending);
   return 0;
  }
  uint32_t encoded;assert(!np_pps_encode(14900,850,&encoded));
  assert(np_buck_next(&b,&f,&cmd)==1&&cmd.property==NP_BUCK_PPS_PD&&cmd.value==encoded);
  assert(b.pump_target_mv==14900&&b.pump_request_ma==850);
  uint64_t request=cmd.id;
  assert(!np_buck_next(&b,&f,&cmd)&&b.request_id==request);
  assert(np_buck_complete(&b,request,0,0)==1);
  f.vbus_mv=f.pump_bus_mv=14900;
  if(scenario==12)f.pump_battery_mv=3650;
  fresh(&b,&f,&pd,16000);assert(!np_buck_next(&b,&f,&cmd)&&b.voltage_samples==1&&b.pump_target_mv==14900);
  fresh(&b,&f,&pd,16100);assert(!np_buck_next(&b,&f,&cmd)&&b.state==NP_BUCK_PUMP_START&&b.pump_target_mv==14900);
  puts("PASS startup target082: fresh paused voltage before first request; accepted target and current retained");
  return 0;
 }
 if(scenario==4){f.main_buck_bus_ma=306;assert(!np_buck_next(&b,&f,&cmd)&&b.stop&&b.state==NP_BUCK_PUMP_PREPARE_EXIT);return 0;}
 acknowledged(&b,&f,&pd,&cmd,NP_BUCK_PUMP_MODE1,0);
 acknowledged(&b,&f,&pd,&cmd,NP_BUCK_PUMP_WATCHDOG,5000);
 uint32_t pps;assert(!np_pps_encode(17600,850,&pps));acknowledged(&b,&f,&pd,&cmd,NP_BUCK_PPS_PD,pps);
 f.vbus_mv=f.pump_bus_mv=17600;fresh(&b,&f,&pd,15000);assert(!np_buck_next(&b,&f,&cmd));fresh(&b,&f,&pd,15100);assert(!np_buck_next(&b,&f,&cmd)&&b.state==NP_BUCK_PUMP_START);
 acknowledged(&b,&f,&pd,&cmd,NP_BUCK_PUMP_ENABLE,17600);
 f.pump_enable=f.pump_switching=1;f.pump_known_off=0;fresh(&b,&f,&pd,15400);
 assert(!np_buck_next(&b,&f,&cmd)&&b.state==NP_BUCK_PUMP_OBSERVE_START);
 f.battery_ma=2000;fresh(&b,&f,&pd,15500);assert(!np_buck_next(&b,&f,&cmd)&&b.state==NP_BUCK_PUMP_RUN);
 np_buck_stop(&b);acknowledged(&b,&f,&pd,&cmd,NP_BUCK_PUMP_DISABLE,0);
 f.pump_enable=f.pump_switching=0;f.pump_known_off=1;f.battery_ma=-500;
 acknowledged(&b,&f,&pd,&cmd,NP_BUCK_PUMP_EXIT_ADC,0);
 acknowledged(&b,&f,&pd,&cmd,NP_BUCK_FCC,100);
 acknowledged(&b,&f,&pd,&cmd,NP_BUCK_FIXED_PD,5000);
 f.vbus_mv=f.pump_bus_mv=5000;fresh(&b,&f,&pd,18000);assert(!np_buck_next(&b,&f,&cmd));fresh(&b,&f,&pd,18100);assert(!np_buck_next(&b,&f,&cmd)&&b.state==NP_BUCK_PUMP_RESTORE_MODE);
 acknowledged(&b,&f,&pd,&cmd,NP_BUCK_PUMP_MODE_RESTORE,0);assert(b.state==NP_BUCK_PUMP_INPUT_RESUME&&(b.owned&128));
 assert(np_buck_next(&b,&f,&cmd)==1&&cmd.property==NP_BUCK_INPUT_SUSPEND&&cmd.value==0);
 if(scenario==5){assert(np_buck_complete(&b,cmd.id,-5,0)==-1&&(b.owned&128)&&b.state==NP_BUCK_UNCERTAIN);return 0;}
 assert(np_buck_complete(&b,cmd.id,0,0)==1&&(b.owned&128)&&b.unverified_effect);
 if(scenario==6){fresh(&b,&f,&pd,41000);assert(np_buck_next(&b,&f,&cmd)==-1&&(b.owned&128));return 0;}
 f.pmic_charging=1;f.main_buck_state=3;f.main_buck_bus_ma=500;f.battery_ma=100;fresh(&b,&f,&pd,20000);
 if(scenario==7){f.pump_known_off=0;assert(!np_buck_next(&b,&f,&cmd)&&b.input_samples==0);return 0;}
 assert(!np_buck_next(&b,&f,&cmd)&&b.input_samples==1&&(b.owned&128));
 assert(!np_buck_next(&b,&f,&cmd)&&b.input_samples==1);
 fresh(&b,&f,&pd,20100);assert(!np_buck_next(&b,&f,&cmd)&&b.state==NP_BUCK_FINISHED&&!b.owned&&!b.unverified_effect);
 puts("PASS input suspend081: once write, two fresh main cohorts, negative startup, PPS-pump and 5V-before-input restoration");
 return 0;
}
