/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaPowerControl.h"
#include "NezhaMca.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void fresh(NpBuckFacts *f,NpPdCaps *pd,NpBuck *b,uint64_t ms)
{f->now_ms=f->sampled_ms=f->gauge_ms=f->charger_ms=f->pump_ms=ms;pd->at_ms=ms;b->cccv.sampled_ms=ms;}
int main(int argc,char **argv)
{
 assert(argc==2);unsigned scenario=(unsigned)atoi(argv[1]);assert(scenario<60);
 NpPdCaps pd={.epoch=1,.at_ms=10000,.valid=1,.present_mask=15};
 pd.entry[0]=(NpPdEntry){5000,5000,3000,NP_PD_FIXED};pd.entry[1]=(NpPdEntry){3600,11000,6100,NP_PD_APDO};pd.entry[2]=(NpPdEntry){3600,20000,5000,NP_PD_APDO};pd.entry[3]=(NpPdEntry){3600,21000,4750,NP_PD_APDO};
 NpBuck b={0};b.backend=NP_BUCK_OS4_PPS_ADAPTER_TEST;b.armed=1;b.epoch=b.attachment=1;b.state=NP_BUCK_PUMP_RUN;b.owned=122;b.pump_target_mv=17400;b.pump_request_ma=1000;b.lease_until=300000;
 b.cccv=(NpCccv){.epoch=1,.attachment=1,.sampled_ms=10000,.stage=2,.rows=2,.valid=1,.initialized=1,.voltage_mv=4464,.current_max_ma=7872,.current_min_ma=800,.cycles=331,.cycles_valid=1,.last_voltage_mv=4464};
 assert(!np_adapter_select(&pd,1,11,1,&b.adapter)&&b.adapter.ratio==4&&b.adapter.pump_mode==0);
 NpBuckFacts f={0};f.epoch=f.attachment=1;f.pd=&pd;fresh(&f,&pd,&b,10000);f.valid=f.online=f.charge_enabled=f.pmic_charging=f.policy_valid=f.policy_enabled=1;f.real_type=11;f.stock_support100w=1;f.pd_state=2;f.data_role=2;f.icl_ma=5000;f.term_mv=4400;f.policy_fcc=4000;f.policy_fv=4470;f.battery_mv=4300;f.pump_battery_mv=4200;f.battery_ma=3000;f.temperature_centi_c=3650;f.vbus_mv=f.pump_bus_mv=17400;f.pump_controls_valid=f.pump_switching_valid=f.pump_enable=f.pump_switching=1;f.pump_valid=23;f.pump_mode=0;f.pump_die_centi_c=4000;f.main_buck_bus_valid=1;f.main_buck_bus_ma=0;f.pump_bus_ma=500;
 if(scenario==1)b.cccv.cycles_valid=0;
 if(scenario==2)f.stock_support100w=-1;
 if(scenario==3)pd.entry[2].max_mv=17000;
 if(scenario==4)f.pump_mode=1;
 if(scenario==5){b.cccv.stage=3;f.battery_mv=4465;}
 if(scenario==6){b.state=NP_BUCK_IDLE;b.epoch=b.attachment=b.owned=0;b.pump_target_mv=0;f.pump_known_off=1;f.pump_enable=f.pump_switching=0;f.vbus_mv=f.pump_bus_mv=5000;}
 if(scenario==7){b.pump_target_mv=20000;f.vbus_mv=f.pump_bus_mv=20000;}
 if(scenario==8)f.attachment=2;
 if(scenario==9)f.main_buck_bus_valid=0;
 if(scenario==10){b.state=NP_BUCK_PUMP_SET_MODE;f.pump_enable=f.pump_switching=0;f.pump_known_off=1;}
 if(scenario==11){b.state=NP_BUCK_PUMP_START;f.pump_known_off=1;f.pump_enable=f.pump_switching=0;}
 if(scenario==12){b.state=NP_BUCK_PUMP_REGULATE;b.cccv_target_mv=17420;f.stock_support100w=0;}
 if(scenario==13){b.state=NP_BUCK_PUMP_REGULATE;b.cccv_target_mv=17420;f.pump_enable=f.pump_switching=0;f.pump_known_off=1;f.vbus_mv=f.pump_bus_mv=5000;}

 if(scenario>=14&&scenario<=21){
  f.battery_ma=1000;f.pump_bus_ma=100;
  b.cccv.current_max_ma=2624;
  if(scenario==14){
   b.state=NP_BUCK_IDLE;b.epoch=b.attachment=b.owned=0;b.pump_target_mv=0;
   f.pump_known_off=1;f.pump_enable=f.pump_switching=0;f.vbus_mv=f.pump_bus_mv=5000;
  }
  if(scenario==15)b.pump_request_ma=650;
  if(scenario==17)b.cccv.current_max_ma=0;
  if(scenario==18)b.cccv.valid=0;
  if(scenario==19){b.pump_request_ma=650;f.charger_thermal_enabled=f.charger_thermal_valid=1;f.charger_thermal_ma=2599;}
  if(scenario==20){b.pump_request_ma=650;f.charger_thermal_enabled=f.charger_thermal_valid=1;f.charger_thermal_ma=0;}
  if(scenario==21){
   f.stock_support100w=0;f.icl_ma=6100;f.pump_mode=1;
   b.pump_target_mv=8700;b.pump_request_ma=1300;f.vbus_mv=f.pump_bus_mv=8700;
   assert(!np_adapter_select(&pd,1,11,0,&b.adapter)&&b.adapter.ratio==2);
  }
 }
 if(scenario>=22){
  f.icl_ma=100;
  if(scenario==23){
   b.state=NP_BUCK_IDLE;b.epoch=b.attachment=b.owned=0;b.pump_target_mv=0;
   f.pump_known_off=1;f.pump_enable=f.pump_switching=0;f.vbus_mv=f.pump_bus_mv=5000;
  }
  if(scenario==24){
   b.state=NP_BUCK_PUMP_OBSERVE_PPS;b.owned=58;b.voltage_after_ms=9000;
   f.pump_known_off=1;f.pump_enable=f.pump_switching=0;
  }
  if(scenario==25)f.icl_ma=0;
  if(scenario==26)f.icl_ma=UINT32_MAX;
  if(scenario==27){pd.entry[2].max_ma=500;pd.entry[1].max_ma=500;pd.entry[3].max_ma=500;}
  if(scenario==28){f.charger_thermal_enabled=f.charger_thermal_valid=1;f.charger_thermal_ma=2999;}
  if(scenario==29){b.state=NP_BUCK_PUMP_REQUEST_PPS;b.owned=50;f.pump_known_off=1;f.pump_enable=f.pump_switching=0;f.vbus_mv=f.pump_bus_mv=5000;}
  if(scenario==30){b.state=NP_BUCK_PUMP_START;b.owned=58;f.pump_known_off=1;f.pump_enable=f.pump_switching=0;}
 }
 if(scenario>=31&&scenario<=39){
  f.icl_ma=5000;f.battery_ma=1000;f.pump_bus_ma=200;
  f.charger_thermal_enabled=f.charger_thermal_valid=1;f.charger_thermal_ma=3000;
  b.pump_request_ma=850;b.cccv.current_max_ma=7872;
  if(scenario==32)f.charger_thermal_valid=0;
  if(scenario==33)f.charger_thermal_ma=0;
  if(scenario==34)f.battery_ma=3001;
  if(scenario==35)f.charger_thermal_ma=2999;
  if(scenario==36)b.cccv.current_max_ma=2624;
 }
 if(scenario>=40&&scenario<=45){
  f.icl_ma=5000;
  b.state=scenario==42?NP_BUCK_PUMP_REQUEST_PPS:scenario==41?NP_BUCK_PUMP_SET_MODE:NP_BUCK_FCC_BASELINE;
  b.owned=scenario==42?50:2;f.pump_known_off=1;f.pump_enable=f.pump_switching=0;
  f.vbus_mv=f.pump_bus_mv=5000;f.pump_mode=0;f.battery_ma=490;
  f.charger_thermal_enabled=f.charger_thermal_valid=1;f.charger_thermal_ma=3972;
  b.pump_request_ma=1000;b.feedback_after_ms=9000;
  if(scenario==43)f.charger_thermal_valid=0;
  if(scenario==44)f.charger_thermal_ma=0;
  if(scenario==45)b.owned|=8;
 }
 if(scenario>=46&&scenario<=55){
  f.icl_ma=5000;f.battery_ma=1000;f.pump_bus_ma=200;
  f.charger_thermal_enabled=f.charger_thermal_valid=1;f.charger_thermal_ma=3750;
  b.pump_request_ma=1000;b.state=NP_BUCK_PUMP_OBSERVE_REGULATION;
  b.cccv_target_mv=17420;b.cccv_target_ma=1000;b.cccv_delta_mv=20;
  b.voltage_after_ms=9000;
  f.vbus_mv=f.pump_bus_mv=17420;
  if(scenario==47){b.pending=1;b.command=(NpBuckCommand){1,1,12000,NP_BUCK_PPS_PD,(871u<<16)|20u,1};}
  if(scenario==48)f.charger_thermal_valid=0;
  if(scenario==49)f.charger_thermal_ma=0;
  if(scenario==50)f.attachment=2;
  if(scenario==51){b.state=NP_BUCK_PUMP_OBSERVE_PPS;b.owned=58;b.cccv_target_mv=17400;b.cccv_delta_mv=0;f.pump_known_off=1;f.pump_enable=f.pump_switching=0;f.vbus_mv=f.pump_bus_mv=17400;}
  if(scenario==52)f.charger_thermal_ma=3000;
  if(scenario==55){b.state=NP_BUCK_PUMP_START;b.owned=58;b.cccv_target_mv=17400;b.cccv_delta_mv=0;f.pump_known_off=1;f.pump_enable=f.pump_switching=0;f.vbus_mv=f.pump_bus_mv=17400;}
 }
 if(scenario>=56){
  b.pump_request_ma=850;f.main_buck_bus_ma=344;f.pump_bus_ma=339;
  f.battery_mv=f.pump_battery_mv=3660;f.battery_ma=1787;
  b.pump_target_mv=15020;f.vbus_mv=f.pump_bus_mv=15020;
  b.cccv.stage=0;b.cccv.current_max_ma=15600;b.cccv.voltage_mv=4310;
  b.cccv.last_voltage_mv=4524;b.cccv.cycles=332;
  f.charger_thermal_enabled=f.charger_thermal_valid=1;f.charger_thermal_ma=3500;
  if(scenario==57)f.main_buck_bus_ma=4700;
  if(scenario==58)f.main_buck_bus_valid=0;
  if(scenario==59){pd.at_ms=6000;}
 }
 NpBuckCommand cmd={0};int got=np_buck_next(&b,&f,&cmd);
 if(scenario>=56){
  if(scenario==58||scenario==59)assert(got==1&&b.stop&&cmd.property==NP_BUCK_PUMP_DISABLE);
  else {
   assert(got==1&&!b.stop&&cmd.property==NP_BUCK_PPS_PD);
   assert((cmd.value&65535)*50==850&&b.pump_request_ma==850);
   assert((int32_t)(cmd.value>>16)*20==15020+(scenario==57?-20:20));
  }
  printf("PASS adapter capability scope case%u request%u max%u delta%d\n",scenario,b.pump_request_ma,b.adapter.adapter_ma,b.cccv_delta_mv);
  return 0;
 }
 if(scenario>=46){
  if(scenario==47){assert(!got&&b.pending&&b.cccv_target_ma==1000&&b.pump_request_ma==1000);}
  else if(scenario==48||scenario==49||scenario==50){assert(got==1&&b.stop&&cmd.property==NP_BUCK_PUMP_DISABLE&&b.pump_request_ma==1000);}
  else{
   const uint32_t ma=scenario==52?750u:900u;
   const uint32_t mv=scenario==51||scenario==55?17400u:17420u;
   assert(got==1&&!b.stop&&cmd.property==NP_BUCK_PPS_PD&&(cmd.value&65535)*50==ma&&(cmd.value>>16)*20==mv);
   const uint64_t old_id=cmd.id;
   assert(!np_buck_next(&b,&f,&cmd)&&b.request_id==old_id&&b.pump_request_ma==1000);
   if(scenario==53){assert(np_buck_complete(&b,old_id,-5,0)==1&&b.stop&&b.pump_request_ma==1000);}
   else{
    assert(np_buck_complete(&b,old_id,0,0)==1&&b.pump_request_ma==1000);
    fresh(&f,&pd,&b,12000);(void)np_buck_next(&b,&f,&cmd);
    assert(b.voltage_samples==1&&b.pump_request_ma==1000);
    (void)np_buck_next(&b,&f,&cmd);assert(b.voltage_samples==1);
    if(scenario==54){f.charger_thermal_ma=2800;fresh(&f,&pd,&b,12100);assert(np_buck_next(&b,&f,&cmd)==1&&cmd.property==NP_BUCK_PPS_PD&&(cmd.value&65535)==14&&b.pump_request_ma==1000);}
    else{fresh(&f,&pd,&b,12100);(void)np_buck_next(&b,&f,&cmd);assert(b.pump_request_ma==ma&&!b.stop);}
   }
  }
  printf("PASS acknowledgedvoltage reduction case%u state%u current%u target%u\n",scenario,b.state,b.pump_request_ma,b.cccv_target_ma);return 0;
 }
 if(scenario>=40&&scenario<=45){
  if(scenario==40){assert(!got&&!b.stop&&b.pump_request_ma==950&&b.feedback_samples==1);}
  else if(scenario==41){assert(got==1&&cmd.property==NP_BUCK_PUMP_MODE1&&b.pump_request_ma==950&&!b.stop);}
  else if(scenario==42){assert(got==1&&cmd.property==NP_BUCK_PPS_PD&&(cmd.value&65535)==19&&!b.stop);}
  else{assert(b.stop&&b.pump_request_ma==1000);}
  printf("PASS startupplannedcurrent case%u planned%u state%u\n",scenario,b.pump_request_ma,b.state);return 0;
 }
 if(scenario>=31&&scenario<=39){
  if(scenario==32||scenario==33||scenario==34)assert(got==1&&cmd.property==NP_BUCK_PUMP_DISABLE&&b.stop);
  else{
   const uint32_t expected=scenario==35?700u:scenario==36?650u:750u;
   assert(got==1&&cmd.property==NP_BUCK_PPS_PD&&!b.stop);
   assert((cmd.value>>16)*20==17400&&(cmd.value&65535)*50==expected);
   assert(b.pump_request_ma==850&&b.cccv_target_ma==expected);
   if(scenario==37){assert(np_buck_complete(&b,cmd.id,-5,0)==1&&b.stop);assert(b.pump_request_ma==850);}
   else{
    assert(np_buck_complete(&b,cmd.id,0,0)==1&&b.state==NP_BUCK_PUMP_OBSERVE_REGULATION&&b.pump_request_ma==850);
    assert(!b.last_boost_ms&&!b.last_buck_ms&&!b.cccv_boost_done);
    if(scenario==38){fresh(&f,&pd,&b,40000);(void)np_buck_next(&b,&f,&cmd);assert(b.stop&&b.pump_request_ma==850);}
    else if(scenario==39){f.charger_thermal_ma=2800;fresh(&f,&pd,&b,12000);assert(np_buck_next(&b,&f,&cmd)==1&&cmd.property==NP_BUCK_PPS_PD&&!b.stop&&(cmd.value&65535)==14&&b.pump_request_ma==850);}
    else{fresh(&f,&pd,&b,12000);(void)np_buck_next(&b,&f,&cmd);assert(b.voltage_samples==1&&b.pump_request_ma==850);
     (void)np_buck_next(&b,&f,&cmd);assert(b.voltage_samples==1&&b.pump_request_ma==850);
     fresh(&f,&pd,&b,12100);(void)np_buck_next(&b,&f,&cmd);assert(b.state==NP_BUCK_PUMP_RUN&&b.pump_request_ma==expected&&b.cccv_updates==1&&!b.stop);}
   }
  }
  printf("PASS actualcurrentreduction case%u accepted%u target%u state%u\n",scenario,b.pump_request_ma,b.cccv_target_ma,b.state);return 0;
 }
 if(scenario>=22){
  if(scenario==23)assert(!got&&b.state==NP_BUCK_IDLE&&!b.stop&&b.blocked==NP_BUCK_CAPS);
  else if(scenario==24){
   assert(!got&&b.voltage_samples==1&&b.state==NP_BUCK_PUMP_OBSERVE_PPS);
   (void)np_buck_next(&b,&f,&cmd);assert(b.voltage_samples==1);
   fresh(&f,&pd,&b,10100);(void)np_buck_next(&b,&f,&cmd);assert(b.state==NP_BUCK_PUMP_START&&!b.stop);
   assert(np_buck_next(&b,&f,&cmd)==1&&cmd.property==NP_BUCK_PUMP_ENABLE&&cmd.value==17400);
  }else if(scenario==30)assert(got==1&&cmd.property==NP_BUCK_PUMP_ENABLE&&cmd.value==17400&&!b.stop);
  else if(scenario==29){assert(!got&&b.stop&&b.state==NP_BUCK_PUMP_PREPARE_EXIT);}
  else if(scenario==22){assert(got==1&&cmd.property==NP_BUCK_PPS_PD&&!b.stop&&(cmd.value&65535)==20);}
  else assert(got==1&&cmd.property==NP_BUCK_PUMP_DISABLE&&b.stop);
  printf("PASS mainbuck/APDO scope case%u: mainlimit%u state%u action%x\n",scenario,f.icl_ma,b.state,cmd.property);return 0;
 }
 if(scenario>=14){
  if(scenario==14)assert(got==1&&cmd.property==NP_BUCK_FCC&&cmd.value==500&&b.pump_request_ma==650);
  else if(scenario==15||scenario==21){
   assert(got==1&&cmd.property==NP_BUCK_PPS_PD&&!b.stop);
   assert((cmd.value&65535)==(scenario==21?26u:13u));
   assert(np_buck_complete(&b,cmd.id,0,0)==1&&b.state==NP_BUCK_PUMP_OBSERVE_REGULATION);
   fresh(&f,&pd,&b,12000);(void)np_buck_next(&b,&f,&cmd);assert(b.voltage_samples==1);
   fresh(&f,&pd,&b,12100);(void)np_buck_next(&b,&f,&cmd);assert(b.cccv_updates==1&&!b.stop);
  }else if(scenario==16||scenario==19){assert(got==1&&cmd.property==NP_BUCK_PPS_PD&&!b.stop&&(cmd.value&65535)==(scenario==19?12u:13u));}
  else assert(got==1&&cmd.property==NP_BUCK_PUMP_DISABLE&&b.stop);
  printf("PASS actual adapter curve/channel/thermal budget case%u request%u\n",scenario,b.pump_request_ma);return 0;
 }
 if(scenario==10){assert(got==1&&cmd.property==NP_BUCK_PUMP_MODE1&&cmd.value==0);}
 else if(scenario==11){assert(got==1&&cmd.property==NP_BUCK_PUMP_ENABLE&&cmd.value==17400);}
 else if(scenario==12||scenario==13){assert(got==1&&cmd.property==NP_BUCK_PUMP_DISABLE&&b.stop);}
 else if((scenario>=1&&scenario<=4)||scenario==8||scenario==9){assert(got==1&&b.stop&&cmd.property==NP_BUCK_PUMP_DISABLE);}
 else if(scenario==6){assert(got==1&&cmd.property==NP_BUCK_FCC&&cmd.value==500&&b.adapter.ratio==4&&b.pump_target_mv==17400&&b.pump_request_ma==1000);}
 else if(scenario==7){assert(!got&&!cmd.property&&!b.stop);}
 else{
  assert(got==1&&cmd.property==NP_BUCK_PPS_PD&&(cmd.value&65535)==20);
  uint32_t target=(cmd.value>>16)*20;assert(target==(scenario==5?17380u:17420u));
  assert(np_buck_complete(&b,cmd.id,0,0)==1&&b.state==NP_BUCK_PUMP_OBSERVE_REGULATION);
  fresh(&f,&pd,&b,12000);(void)np_buck_next(&b,&f,&cmd);assert(b.voltage_samples==1&&!b.cccv_updates);
  (void)np_buck_next(&b,&f,&cmd);assert(b.voltage_samples==1&&!b.cccv_updates);
  fresh(&f,&pd,&b,12100);(void)np_buck_next(&b,&f,&cmd);assert(b.state==NP_BUCK_PUMP_RUN&&b.cccv_updates==1&&b.pump_target_mv==target);
 }
 printf("PASS adapter controller case%u, actual4:1 selection and ratio-budgeted1A, one ACK/two new voltage cohorts\n",scenario);
 return 0;
}
