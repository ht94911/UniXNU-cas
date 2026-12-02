/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaCharge.h"
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

static NpChargeFacts facts(void) {
 NpChargeFacts f={0};f.epoch=1;f.profile=7;f.now_ms=f.sample_ms=100;
 f.wired=f.sink=f.external=f.sample_valid=f.protocol_verified=1;
 f.battery_authenticated=f.adapter_authenticated=f.cable_authenticated=1;
 f.protections_verified=f.autonomous_fault_shutdown=f.limits_valid=f.remote_ready=1;
 f.pps_min_mv=5000;f.pps_max_mv=11000;
 f.pps_max_ma=f.cable_max_ma=f.input_limit_ma=f.thermal_input_ma=3000;
 f.battery_limit_ma=4000;f.board_power_mw=30000;
 f.requested_mv=9003;f.requested_ma=2026;f.requested_battery_ma=3900;
 f.pump_off_confirmed=1;return f;
}
static void emit(NpChargePolicy *p,NpChargeFacts *f,NpChargeCommand *c,unsigned action) {
 assert(np_charge_step(p,f,c)==1&&c->operation==action);
 assert(c->mv==p->mv&&c->ma==p->ma&&c->mv%20==0&&c->ma%50==0);
 assert(c->epoch==f->epoch&&c->profile==f->profile&&c->request_id);
}
static void ack(NpChargePolicy *p,NpChargeFacts *f,NpChargeCommand *c) {
 assert(np_charge_ack(p,c->epoch,c->request_id,0,f->now_ms)==1);++f->now_ms;
}
static void to_enable(NpChargePolicy *p,NpChargeFacts *f,NpChargeCommand *c) {
 emit(p,f,c,NP_ACTION_CONFIGURE_DISABLED_PUMP);ack(p,f,c);
 emit(p,f,c,NP_ACTION_REQUEST_PPS);ack(p,f,c);
 emit(p,f,c,NP_ACTION_VERIFY_CONTRACT);ack(p,f,c);
 f->actual_mv=p->mv;f->actual_ma=p->ma;f->contract_valid=1;
}
static void run(NpChargePolicy *p,NpChargeFacts *f,NpChargeCommand *c) {
 to_enable(p,f,c);emit(p,f,c,NP_ACTION_ENABLE_PUMP);ack(p,f,c);
 assert(p->state==NP_POLICY_RUN&&np_charge_step(p,f,c)==0);
}
int main(int argc,char **argv) {
 assert(argc==2);unsigned test=(unsigned)strtoul(argv[1],NULL,10);assert(test<26);
 uint32_t wire=0;NpChargePolicy p;NpChargeCommand c;NpChargeFacts f=facts();np_charge_init(&p);
 if(test==0){assert(!np_pps_encode(9003,2026,&wire)&&wire==((450u<<16)|40));}
 else if(test==1){assert(np_pps_encode(0,50,&wire)<0&&np_pps_encode(20,0,&wire)<0);}
 else if(test==2){assert(np_pps_encode(19,50,&wire)<0&&np_pps_encode(20,49,&wire)<0);}
 else if(test==3){assert(!np_pps_encode(65535u*20+19,65535u*50+49,&wire)&&wire==UINT32_MAX);}
 else if(test==4){assert(np_pps_encode(65536u*20,50,&wire)<0&&np_pps_encode(20,65536u*50,&wire)<0);}
 else if(test==5){assert(np_pps_encode(9003,2026,NULL)<0&&np_pps_encode(UINT32_MAX,UINT32_MAX,&wire)<0);}
 else if(test==6){run(&p,&f,&c);assert(p.mv==9000&&p.ma==2000);}
 else if(test==7||test==8){
  to_enable(&p,&f,&c);if(test==7)f.actual_mv=f.requested_mv;else f.actual_ma=f.requested_ma;
  emit(&p,&f,&c,NP_ACTION_DISABLE_PUMP);assert(p.state==NP_POLICY_STOP);
 } else if(test>=9&&test<=15){
  if(test==9){f.pps_min_mv=5001;f.requested_mv=5019;}
  if(test==10)f.requested_mv=11001; // raw intent still outside the verified profile
  if(test==11)f.requested_ma=3001;
  if(test==12)f.board_power_mw=18000;
  if(test==13)f.now_ms=f.sample_ms+1001;
  if(test==14)f.suspend=1;
  if(test==15)f.autonomous_fault_shutdown=0;
  assert(np_charge_step(&p,&f,&c)==0&&!p.owned&&c.operation==NP_ACTION_NONE);
 } else if(test==16){
  run(&p,&f,&c);f.requested_mv=9019;f.requested_ma=2049;++f.now_ms;
  assert(np_charge_step(&p,&f,&c)==0&&p.state==NP_POLICY_RUN&&p.mv==9000&&p.ma==2000);
 } else if(test==17||test==25){
  run(&p,&f,&c);if(test==17)f.requested_mv=9020;else f.requested_ma=2050;++f.now_ms;
  emit(&p,&f,&c,NP_ACTION_DISABLE_PUMP);assert(p.state==NP_POLICY_STOP);
 } else if(test==18){
  emit(&p,&f,&c,NP_ACTION_CONFIGURE_DISABLED_PUMP);ack(&p,&f,&c);
  emit(&p,&f,&c,NP_ACTION_REQUEST_PPS);uint64_t old=c.request_id;
  f.thermal_input_ma=500;++f.now_ms;emit(&p,&f,&c,NP_ACTION_DISABLE_PUMP);
  assert(np_charge_ack(&p,f.epoch,old,0,f.now_ms)==0);ack(&p,&f,&c);
  emit(&p,&f,&c,NP_ACTION_RELEASE_OWN_VOTES);ack(&p,&f,&c);assert(!p.owned);
 } else if(test==19){
  emit(&p,&f,&c,NP_ACTION_CONFIGURE_DISABLED_PUMP);++f.epoch;
  assert(np_charge_step(&p,&f,&c)==-1&&p.state==NP_POLICY_QUARANTINE);
 } else if(test==20){f.requested_battery_ma=4001;assert(np_charge_step(&p,&f,&c)==0);}
 else if(test==21){
  f.requested_mv=18000;f.pps_max_mv=20000;f.requested_ma=5000;
  f.pps_max_ma=f.cable_max_ma=f.input_limit_ma=f.thermal_input_ma=5000;f.board_power_mw=90000;
  run(&p,&f,&c);assert(p.mv==18000&&p.ma==5000); // software limit; no hardware power claim
 } else if(test==22){f.board_power_mw=90001;assert(np_charge_step(&p,&f,&c)==0);}
 else if(test==23){f.requested_ma=49;assert(np_charge_step(&p,&f,&c)==0);}
 else if(test==24){f.requested_mv=4999;assert(np_charge_step(&p,&f,&c)==0);}
 printf("PASS pps046 case=%u wire=%08x state=%u target=%u/%u\n",test,wire,p.state,p.mv,p.ma);
 return 0;
}
