// SPDX-License-Identifier: BSD-2-Clause-Patent
// Original input-suspend path, real worker and exact one-byte wire request.
#define NP_HOST_BOOT_ARGUMENT 1
#define NP_HOST_THREAD_START 1
#define main prior_runtime_cases_not_executed
#include "runtime_control.cpp"
#undef main
static unsigned input_case,input_pause_calls,input_resume_calls,input_reads;static bool input_paused,negative_startup_seen,confirmed_input_pause,pm_pause_requested;
static unsigned ffc_case,ffc_calls,ffc_enable_calls,ffc_disable_calls;static bool ffc_active,ffc_stage_after_voltage,ffc_effect_failed;static unsigned thermal_case;static bool thermal_checked,thermal_drop_started,startup_planned1000,thermal_ack_received;static uint32_t thermal_ack_mv,thermal_reduce_requests;static unsigned variant,mode_calls,wd_calls,enable_calls,disable_calls,exit_calls,restore_calls,feeds,cp_reads,expiry_rows;
static uint32_t cp_mode,cp_on,cp_wd,cp_fault;
static uint64_t last_cp_access,quiet_start,first_enable,expiry_access;
static unsigned reads_at_fence,feeds_at_fence;
static bool cccv_test;static unsigned pps_updates;static uint32_t simulated_vbat=4250,simulated_ibat=3000,simulated_temp=3030;
static int connector_begin(void *,unsigned,NpAdcNativeReading *){return 1;}
static int connector_poll(void *,NpAdcNativeReading *){return 1;}
static int connector_quiet(void *){return 0;}
static int cp_read(void *,NpPump *p){
 ++cp_reads;last_cp_access=test_ms;
 *p=NpPump{};p->chip=0x85;p->controls_valid=p->switching_valid=1;
 p->mode=(uint8_t)cp_mode;p->enable=p->switching=(uint8_t)cp_on;
 p->valid=23;p->bus_mv=(int32_t)test_vbus;p->battery_mv=(int32_t)simulated_vbat;p->bus_ma=300;p->die_centi_c=3000;
 p->control[2]=10;p->control[4]=0x1d;p->control[5]=19;p->control[13]=(uint8_t)cp_mode;p->control[12]=(uint8_t)cp_wd;
 p->control[10]=cp_on?0x80:0;p->control[9]=cp_on?2:0;p->control[20]=cp_fault?8:0x88;
 p->control[18]=cp_fault?0x10:0;
 (void)np_sc8585_protection_decode(&p->protection,0x85,p->control,0);
 if(quiet_start){expiry_access=test_ms;cp_fault=0;return EIO;}
 if(((variant==3&&cp_on)||variant==7)&&enable_calls){
  p->valid=0;reads_at_fence=cp_reads;feeds_at_fence=feeds;return EIO;}
 return 0;
}
static int cp_mode1(void *,NpPumpModeReading *p){
 ++mode_calls;last_cp_access=test_ms;*p=NpPumpModeReading{};
 p->valid_before=p->valid_after=0x7ff;p->owned=0x1ff;cp_mode=1;return 0;
}
static int cp_forward(void *,unsigned mode,NpPumpModeReading *p){
 assert(mode==0);++mode_calls;last_cp_access=test_ms;*p=NpPumpModeReading{};
 p->valid_before=p->valid_after=0x7ff;p->owned=0x1ff;cp_mode=0;return 0;
}
static int cp_enable_forward(void *context,unsigned mode,uint32_t mv,NpPump *p);
static int cp_watchdog(void *,unsigned timeout,uint8_t *observed,uint8_t *attempted){
 assert(timeout==5000&&!cp_on&&mode_calls==1);++wd_calls;last_cp_access=test_ms;
 cp_wd=0x2c;*observed=0x2c;*attempted=1;return 0;
}
static int cp_enable(void *,uint32_t mv,NpPump *p){
 assert(input_paused&&input_pause_calls==1&&confirmed_input_pause);
 assert(mv==(input_case==6?14900u:17600u)&&test_vbus==mv&&cp_mode==0&&wd_calls==1);
 ++enable_calls;last_cp_access=first_enable=test_ms;cp_on=1;
 *p=NpPump{};p->enable=p->enable_write_attempted=1;
 p->enable_requested_raw=0x80;p->enable_immediate_raw=0x88;p->enable_settled_raw=0x88;
 p->enable_immediate_valid=p->enable_settled_valid=1;p->enable_check_phase=5;p->enable_settle_ms=300;
 return variant==2?EIO:0;
}
static int cp_enable_forward(void *context,unsigned mode,uint32_t mv,NpPump *p){
 assert(mode==0&&mv>=12600&&mv<=20000);return cp_enable(context,mv,p);
}
static int cp_disable(void *){++disable_calls;last_cp_access=test_ms;
 if(reads_at_fence)assert(feeds==feeds_at_fence&&cp_reads==reads_at_fence);
 if(variant==4)return EIO;
 cp_on=0;return 0;
}
static int cp_exit(void *){assert(!cp_on);++exit_calls;last_cp_access=test_ms;cp_wd=0x28;cp_fault=0;quiet_start=0;return 0;}
static int cp_restore(void *){assert(!cp_on&&test_vbus==5000);++restore_calls;last_cp_access=test_ms;cp_mode=0;return 0;}
static int cp_feed(void *,uint8_t *observed,uint8_t *attempted){
 assert(!quiet_start);++feeds;last_cp_access=test_ms;*observed=0x2c;*attempted=1;
 return variant==1&&enable_calls?EIO:0;
}
static int wire_send(void *,const uint8_t *p,uint32_t n){
 assert(!wire_pending&&n==sizeof(wire));
 if(np_le32(p+8)==NP_MCA_WRITE){
  uint32_t prop=np_le32(p+12),value=np_le32(p+20);
  if(cccv_test&&variant==18&&prop==NP_BUCK_PPS_PD&&cp_on){
   control.buck.cccv.valid=0;
   assert(np_power27_write_allowed(p,n)==0);
   control.buck.cccv.valid=1;++pps_updates;return -2;
  }
  assert(np_power27_write_allowed(p,n)==1);
  uint8_t altered[NP_MCA_REQUEST];memcpy(altered,p,n);altered[20]^=1;
  assert(!np_power27_write_allowed(altered,n));
  if(prop==NP_BUCK_INPUT_SUSPEND){
   for(unsigned i=21;i<n;++i)assert(!p[i]);
   assert(value<=1);
   if(value){++input_pause_calls;assert(!cp_on&&test_vbus==5000);input_paused=input_case!=2;
    if(input_case==6)simulated_vbat=3576;}
   else{++input_resume_calls;assert(!cp_on&&test_vbus==5000&&(restore_calls==1||input_case==2));input_paused=input_case==3;}
  }else if(prop==NP_BUCK_PPS_PD){
   const uint32_t expected=thermal_case==6?(thermal_ack_received?850u:1000u):thermal_case==5?850u:thermal_case==4?(thermal_drop_started?750u:850u):1000u;
   assert((value&65535)*50==expected);
   if(thermal_case==6&&thermal_ack_received&&expected==850&&!thermal_reduce_requests){
    assert((value>>16)*20==thermal_ack_mv);++thermal_reduce_requests;
   }
   const uint32_t requested=(value>>16)*20;
   if(!cp_on){assert(requested==(input_case==6?14900u:thermal_case==4?17820u:17600u));test_vbus=requested;}
   else{assert(cccv_test&&requested>=12600&&requested<=20000);++pps_updates;
    if(variant==14)return 0; /* accepted update, missing completion */
    test_vbus=requested;
   }
  }
  else if(prop==NP_BUCK_FIXED_PD){assert(value==5000&&!cp_on);test_vbus=5000;}
  else{assert(prop==NP_BUCK_FCC&&(value==100||value==500));
   if(thermal_case==5&&value==500){assert(control.buck.pump_request_ma==1000);startup_planned1000=true;}
   test_fcc=value;}
  ++writes;
 }
 memcpy(wire,p,n);wire_pending=true;reply_at=test_ms+20;return 0;
}
static int wire_poll(void *){
 if(wire_pending&&test_ms>=reply_at){
  uint8_t answer[NP_MCA_RESPONSE]={0};memcpy(answer,wire,16);np_put32(answer+20,np_le32(wire+16));
  uint32_t prop=np_le32(wire+12),v=0;
  switch(prop){
   case 0x20001:v=1;break;case 0x2001:v=input_paused?6:3;break;
   case 0x20002:v=(variant==11||variant==12)&&cp_on?test_vbus*1000-(variant==11?224000u:501000u):test_vbus*1000;break;
   case 0x20004:v=input_paused?0:500000;break;case NP_BUCK_ICL:v=5000;break;case NP_BUCK_TERM_VOLT:v=4400;break;
   case NP_BUCK_ENABLE:v=1;break;case 0x2000c:v=11;break;case 0x2100d:v=1;break;case 0x2100e:v=2;break;
   case 0x21014:
    np_put32(answer+24,5000);np_put32(answer+28,5000);np_put32(answer+32,3000);
    np_put32(answer+40,3600);np_put32(answer+44,11000);np_put32(answer+48,6100);np_put32(answer+52,3);
    np_put32(answer+56,3600);np_put32(answer+60,20000);np_put32(answer+64,5000);np_put32(answer+68,3);break;
   case 0x2101c:assert(0&&"Unimplemented firmware getter must not be used");break;
   case NP_BUCK_INPUT_SUSPEND:if(np_le32(wire+8)==NP_MCA_READ){++input_reads;assert(0&&"Input suspend getter is unimplemented");}break;
   default:break;
  }
  if(prop==NP_BUCK_INPUT_SUSPEND&&np_le32(wire+8)==NP_MCA_WRITE&&((input_case==1&&np_le32(wire+20)==1)||(input_case==4&&np_le32(wire+20)==0))){np_put32(answer+16,1);}
  if(prop!=0x21014)np_put32(answer+24,v);
  wire_pending=false;++delivered;np_power27_receive(1,answer,sizeof(answer));
  if(thermal_case==6&&prop==NP_BUCK_PPS_PD&&np_le32(wire+8)==NP_MCA_WRITE&&cp_on&&!thermal_ack_received){
   assert(control.buck.state==NP_BUCK_PUMP_OBSERVE_REGULATION&&!control.buck.pending);
   thermal_ack_received=true;thermal_ack_mv=(np_le32(wire+20)>>16)*20;
  }
 }
 return 0;
}
static int gauge63(void *,uint8_t (*out)[2],uint32_t *mask){
 uint16_t w[10]={(uint16_t)simulated_vbat,(uint16_t)(cp_on?simulated_ibat:input_paused?-500:(int32_t)test_fcc),(uint16_t)simulated_temp,60,4500,5700,6800,331,80,0};
 if(input_paused&&!cp_on)negative_startup_seen=true;
 for(unsigned i=0;i<10;++i){out[i][0]=(uint8_t)w[i];out[i][1]=(uint8_t)(w[i]>>8);}*mask=0x3ff;test_ms+=4;return 0;
}
static void fresh_policy(){
 NpConnectorThermal c={};c.enabled=1;c.generation=test_ms;
 c.begin_ms=test_ms-2;c.end_ms=test_ms;c.attempted=c.valid_mask=3;
 for(auto &r:c.reading){r.converted=r.quiescent=1;r.centi_c=3000;}
 c.sampled_ms[0]=c.sampled_ms[1]=test_ms;np_control_connector_sample(&control,&c,test_ms);
}
static void advance(unsigned){
 if(thermal_case>=4){
  /* Hold the existing curve before changing its lower current vote. */
  simulated_vbat=(thermal_case==5||thermal_case==6||control.buck.pump_request_ma==750)?4250:4308;
 }
 if(cccv_test&&control.buck.cccv_updates>=2){
  if(variant==13){simulated_vbat=4524;simulated_ibat=1500;simulated_temp=3030;}
  if(variant==15)auth.verified=0;
  if(variant==16)np_control_stop(&control);
  if(variant==17)runtime_log_capped=1;
 }
 if(control.ffc_active&&control.jeita.vote.fcc_ma==4000){
  assert(control.jeita.profile==1&&control.jeita.vote.fcc_ma==4000&&control.jeita.vote.fv_mv==4530);
  assert(control.buck.cccv.profile==1);
  if(thermal_case==6)assert(control.buck.pump_request_ma==1000||control.buck.pump_request_ma==850);
  else if(thermal_case==5)assert(control.buck.pump_request_ma==850);
  else if(thermal_case==4)assert(control.buck.pump_request_ma==850||control.buck.pump_request_ma==750);
  else assert(control.buck.pump_request_ma==1000);
 }
 if(control.buck.cccv.stage==9&&control.buck.cccv_updates>=3)ffc_stage_after_voltage=true;
 if(enable_calls&&ffc_case==1&&control.buck.cccv_updates>=2)np_control_stop(&control);
 if(enable_calls&&ffc_case==2&&control.buck.cccv_updates>=2)auth.verified=0;
 if(enable_calls&&ffc_case==3&&control.buck.cccv_updates>=2)runtime_log_capped=1;
 if(enable_calls&&ffc_case==4&&control.buck.cccv_updates>=2)simulated_temp=3210;
 if(enable_calls&&ffc_case==5&&control.buck.cccv_updates>=2)system_inshutdown=1;
 if(enable_calls&&ffc_case==10&&control.buck.cccv_updates>=2&&!ffc_effect_failed){
  ffc_effect_failed=true;np_power27_link(0,1);
 }
 if(ffc_case==10&&ffc_disable_calls==2){system_inshutdown=1;return;}
 if(ffc_case==7&&ffc_enable_calls)np_control_stop(&control);
 if(input_case==5&&control.buck.cccv_updates>=2&&!pm_pause_requested){
  pm_pause_requested=true;assert(np_power_lifecycle_request(0)==1);
 }
 if(pm_pause_requested&&nezha_power27_lifecycle()==3){
  assert(!control.buck.owned&&!control.buck.unverified_effect&&!input_paused&&!cp_on);
  system_inshutdown=1;return;
 }
 if(input_case!=5&&control.buck.cccv_updates>=4&&(thermal_case!=4||(control.buck.pump_request_ma==750&&control.buck.cccv_updates>=3)))np_control_stop(&control);

 if(control.buck.state==NP_BUCK_PUMP_QUIET&&!quiet_start)quiet_start=test_ms;
 if(quiet_start&&!expiry_access){
  assert(last_cp_access<=quiet_start);
  if(test_ms-quiet_start>=5000){cp_on=0;cp_fault=NP_PUMP_WD_TIMEOUT;}
 }
 fresh_policy();
 if(ffc_case==6&&control.ffc_cleanup_failed){system_inshutdown=1;return;}
 if(variant==4&&enable_calls&&control.buck.state==NP_BUCK_PUMP_RUN)np_control_stop(&control);
 if(variant==8&&enable_calls&&control.buck.state==NP_BUCK_PUMP_RUN){
  feeds_at_fence=feeds;reads_at_fence=cp_reads;auth.verified=0;}
 if(control.buck.state==NP_BUCK_FINISHED||control.buck.state==NP_BUCK_UNCERTAIN){system_inshutdown=1;return;}
 assert(test_ms<130000);
}
static void logging(const char *p,size_t){
 if(strstr(p,"pump_command=ff000013"))++expiry_rows;
 if(strstr(p,"pump_enable_check=1")&&enable_calls){
  assert(strstr(p,"phase=5")&&strstr(p,"requested=128")&&strstr(p,"immediate_valid=1 immediate=136")&&
    strstr(p,"settled_valid=1 settled=136 wait_ms=300"));
 }
}

static int ffc_identity(void *,NpGaugeIdentity *id){id->valid=3;id->cell_code='F';memcpy(id->device_name,"BM6N",5);return 0;}
static int ffc_set(void *,unsigned enabled,unsigned auth_pending,NpFastModeReading *r){
 assert(!cycle&&!auxiliaryActive&&!mca.pending&&!auth_pending);++ffc_calls;
 if(enabled){++ffc_enable_calls;assert(cp_on&&enable_calls==1&&auth.verified&&auth.battery_ok&&auth.state==NP_AUTH_DONE);ffc_active=true;}
 else ++ffc_disable_calls;
 *r=NpFastModeReading{};r->attempted=1;
 if((ffc_case==6&&ffc_calls==1)||(ffc_case==7&&ffc_disable_calls==2)){r->owned=1;ffc_effect_failed=true;return EIO;}
 IOSleep(100);if(!enabled)ffc_active=false;
 r->valid=1;r->enabled=r->owned=enabled;return 0;
}
static int thermal_battery_temperature(void *,NpBoardTemperatureReading *out){out->valid=1;out->begin_ms=out->end_ms=test_ms;out->milli_c=37000;return 0;}
static void (*created_worker)(void *,wait_result_t);static void *created_context;static unsigned created_threads;
int PE_parse_boot_argn(const char *key,void *out,int size){
 if(!strcmp(key,"nezha-power")){assert(size==4);*(int *)out=10;return 1;}
 if(!strcmp(key,"nezha-power-log")){assert(size==4);*(uint32_t *)out=1;return 1;}
 return 0;
}
int kernel_thread_start(void (*entry)(void *,wait_result_t),void *context,thread_t *out){
 created_worker=entry;created_context=context;++created_threads;*out=nullptr;return KERN_SUCCESS;
}
static void starting_tick(unsigned ms){
 if(control.charger_thermal_enabled&&control.charger_thermal.valid){thermal_checked=true;
  assert(control.charger_thermal.current_ua<=22000000);}
 if(control.charger_thermal_enabled){
  NpBoardThermal b={};b.enabled=1;b.epoch=control.epoch;b.attachment=control.attachment;
  b.generation=stagingBoard.generation+1;b.begin_ms=test_ms-50;b.valid_mask=b.attempted_mask=255;
  if(thermal_case==4&&!thermal_drop_started&&enable_calls&&test_ms>first_enable+5000&&
     control.buck.state==NP_BUCK_PUMP_RUN&&!control.buck.pending)
   thermal_drop_started=true;
  const bool reduce=false;
  const int32_t mc=thermal_case==6?(thermal_ack_received?43000:39500):thermal_case==5?(control.buck.owned&2?42020:39500):thermal_case==4?(thermal_drop_started?44000:42000):reduce?44700:39500;
  const int32_t input=((mc-1307)*1000+(thermal_case>=4?964:0))/965;
  for(unsigned i=0;i<8;++i){b.input_milli_c[i]=input;b.sampled_ms[i]=test_ms-2;}
  if(thermal_case==2&&control.buck.cccv_updates>=2)b.valid_mask=254;
  if(thermal_case==3&&control.buck.cccv_updates>=2)b.epoch=control.epoch+1;
  stagingBoard=b;publish_board();
 }
 if(control.buck.input_suspend_confirmed)confirmed_input_pause=true;
 advance(ms);if(system_inshutdown)__atomic_store_n(&stopRequested,1u,__ATOMIC_RELEASE);}
int main(int argc,char **argv){
 assert(argc==2);input_case=(unsigned)strtoul(argv[1],nullptr,10);assert(input_case<7);thermal_case=ffc_case=variant=0;cccv_test=true;simulated_vbat=input_case==6?3650:4250;simulated_ibat=3000;simulated_temp=3130;
 if(thermal_case>=4){simulated_ibat=1000;simulated_temp=3130;simulated_vbat=thermal_case==6?4250:4308;}
 test_mode=100;test_icl=3000;test_type=11;NpAuthMaterial material={};
 NpPowerOps ops={};ops.now_ms=now;ops.poll_link=wire_poll;ops.send_mca=wire_send;
 ops.read_gauge=gauge63;ops.read_pump=cp_read;ops.quiesce=quiet;ops.resume=quiet;
 ops.input_suspend_enabled=1;ops.control_mode=cccv_test?9:7;ops.stock_support100w_valid=1;ops.stock_support100w=1;ops.schema_verified=1;ops.mca_reply_timeout_ms=1000;
 ops.property_online=0x20001;ops.property_status=0x2001;ops.property_input_uv=0x20002;ops.property_input_ua=0x20004;
 ops.status_valid_mask=0x1ff;ops.status_charging_mask=0x11f;ops.status_done=5;
 ops.auth_enabled=1;ops.auth_material=&material;ops.ffc_enabled=1;ops.set_gauge_fast_mode=ffc_set;ops.read_identity=ffc_identity;ops.country_cn=1;ops.read_original_temperature=thermal_battery_temperature;ops.begin_connector=connector_begin;ops.poll_connector=connector_poll;ops.quiesce_adc=connector_quiet;
 ops.set_pump_mode1=cp_mode1;ops.set_pump_watchdog=cp_watchdog;ops.feed_pump_watchdog=cp_feed;
 ops.set_pump_forward_mode=cp_forward;ops.enable_pump_forward_mode=cp_enable_forward;ops.enable_pump=cp_enable;ops.disable_pump=cp_disable;ops.prepare_pump_exit=cp_exit;ops.restore_pump_mode=cp_restore;
 if(ffc_case==9){ops.set_gauge_fast_mode=nullptr;assert(np_power27_bind(&ops)==-1);ops.set_gauge_fast_mode=ffc_set;}
 assert(!np_power27_bind(&ops));persistentLog=1;np_control_link(&control,1,1);np_mca_link(&mca,1);transportEpoch=1;
 auth.enabled=auth.battery_ok=auth.battery_checked=auth.verified=1;auth.epoch=auth.attachment=1;auth.state=NP_AUTH_DONE;
 NpGaugeIdentity id={};id.valid=3;id.cell_code='F';memcpy(id.device_name,"BM6N",5);np_control_profile(&control,&id,1);gaugeIdentity=id;io.country_cn=1;
 for(auto &m:control.meta){m.valid=1;m.at_ms=test_ms;}
 control.meta[NP_META_ICL].value=5000;control.meta[NP_META_TERM].value=4400;control.meta[NP_META_ENABLED].value=1;
 control.meta[NP_META_TYPE].value=11;control.meta[NP_META_DATA_ROLE].value=1;control.meta[NP_META_PD_STATE].value=2;
 control.caps.valid=1;control.caps.epoch=1;control.caps.present_mask=7;control.caps.at_ms=test_ms;
 control.caps.entry[0]={5000,5000,3000,NP_PD_FIXED};control.caps.entry[1]={3600,11000,6100,NP_PD_APDO};control.caps.entry[2]={3600,20000,5000,NP_PD_APDO};
 fresh_policy();additional_log=logging;
 additional_sleep=advance;
 if(ffc_case==8){auth.battery_checked=auth.battery_ok=auth.verified=0;auth.stop=1;auth.state=NP_AUTH_STOPPED;
  for(unsigned i=0;i<300;++i){step();IOSleep(50);}assert(!ffc_calls&&!mode_calls&&!enable_calls);
  puts("PASS FFC absent primary verification causes no mode or pump write");return 0;}
 additional_sleep=starting_tick;
 nezha_power27_start();assert(created_threads==1&&created_worker==worker&&control.charger_thermal_enabled);
 nezha_power27_start();assert(created_threads==1);
 created_worker(created_context,0);
 if(input_case==2){assert(workerExited&&lifecycle==5&&control.buck.state==NP_BUCK_FINISHED&&!control.buck.owned&&input_pause_calls==1&&!enable_calls&&input_resume_calls==1);puts("PASS inputpause ACK without hardware transition never enables pump, resumes input once");return 0;}
 if(input_case==3||input_case==4){assert(workerExited&&lifecycle==-1&&control.buck.state==NP_BUCK_UNCERTAIN&&(control.buck.owned&128)&&input_resume_calls==1&&!cp_on);puts("PASS inputresume failedcompletion keeps unknown owner without replay");return 0;}
 if(input_case==1){assert(workerExited&&lifecycle==-1&&control.buck.state==NP_BUCK_UNCERTAIN&&(control.buck.owned&128)&&input_pause_calls==1&&!enable_calls&&!input_resume_calls);puts("PASS input suspend failedACK keeps unknown owner and no pump enable");return 0;}
 assert(workerExited&&log_stopped&&lifecycle==5);
 assert(system_inshutdown);
 assert(!ffc_active&&!control.ffc_owned&&!control.ffc_active&&ffc_disable_calls==2);
 assert(input_pause_calls==1&&input_resume_calls==1&&!input_paused&&negative_startup_seen&&confirmed_input_pause&&!input_reads);
 assert(!cp_on&&test_vbus==5000&&disable_calls==1&&exit_calls==1&&restore_calls==1&&
  control.buck.state==NP_BUCK_FINISHED&&!control.buck.owned);
 assert(control.buck.cccv_updates>=(input_case==5?2:4));
 if(input_case==5)assert(pm_pause_requested);
 assert(thermal_checked);if(thermal_case>0)assert(control.buck.cccv_updates>=2);
 if(thermal_case==4)assert(thermal_drop_started&&control.buck.pump_request_ma==750&&control.buck.cccv_updates>=3&&enable_calls==1);
 if(thermal_case==5)assert(startup_planned1000&&control.buck.pump_request_ma==850&&control.buck.cccv_updates>=4&&enable_calls==1);
 if(thermal_case==6)assert(thermal_ack_received&&thermal_reduce_requests==1&&control.buck.pump_request_ma==850&&control.buck.cccv_updates>=4&&enable_calls==1);
 printf("PASS input suspend actual worker case%u modecalls%u PPS%u confirmations%u profile%u exit0\n",input_case,ffc_calls,pps_updates,control.buck.cccv_updates,control.buck.cccv.profile);
 return 0;
}
