// SPDX-License-Identifier: BSD-2-Clause-Patent
// One real Runtime worker, MCA broker and normal-policy continuation. The
// simulated wire/hardware supplies only original OS4 replies and callbacks.
#define NP_HOST_BOOT_ARGUMENT 1
#define NP_HOST_THREAD_START 1
#define main retained_runtime_main
#include "runtime_control.cpp"
#undef main
static unsigned scenario,mode_calls,enables,disables,adc_exits,restores,feeds,pauses,resumes;
static bool delayed_wire(){return scenario==13||scenario==16||scenario==17;}
static unsigned pps_requests,current_updates,normal_fcc_writes,ffc_on_calls,ffc_off_calls;
static uint32_t apdo_ma=5000,accepted_ma,requested_ma,term_mv=4470;
static uint32_t normal_peak_fcc;
static uint8_t cp_mode,cp_on,charge_on=1;
static bool input_paused,ffc_on,changed_caps,recovered_caps,thermal_low,normal_seen;
static bool finish_queued,failed_pps,pm_queued,invalidated_current;
static bool reentry_enabled;
static uint64_t original_reentry_lease;
static uint64_t pps_ack_ms;
static uint64_t catalog_refresh_after;
static unsigned catalog_reads;static bool catalog_wait_seen;
static uint64_t last_run_gauge_ms,last_run_PPS_ms,last_run_PPS_generation;
static uint64_t max_run_gauge_gap_ms,max_run_PPS_gap_ms;
static uint64_t max_steady_first_cohort_gap_ms;
static uint64_t ack_sample_generation;
static bool awaiting_first_ack_cohort;
static unsigned first_ack_cohorts;
static unsigned regular_run_samples,confirmed_run_requests;
static void record(const char *p,size_t){
 if(!memcmp(p,"P1 ",3)&&io.stock_current_enabled)assert(strstr(p,"stock_current=1")&&strstr(p,"bus_ocp=4950"));
}
static void (*created_worker)(void *,wait_result_t);static void *created_context;static unsigned threads;
static int read_cp(void *,NpPump *p){
 *p=NpPump{};p->chip=0x85;p->mode=cp_mode;p->enable=p->switching=cp_on;
 p->controls_valid=p->switching_valid=1;p->valid=23;p->bus_mv=(int32_t)test_vbus;
 p->battery_mv=3600;p->bus_ma=cp_on?650:0;p->die_centi_c=3500;
 p->protection.valid=1;p->protection.bus_ocp_ma=4950;p->protection.bus_ocp_enabled=1;
 p->control[12]=4;if(delayed_wire())test_ms+=12;return 0;
}
static int forward(void *,unsigned mode,NpPumpModeReading *r){
 assert(!cp_on&&input_paused&&mode<=1);++mode_calls;cp_mode=(uint8_t)mode;
 *r=NpPumpModeReading{};r->owned=0x1ff;return 0;
}
static int mode1(void *c,NpPumpModeReading *r){return forward(c,1,r);}
static int watchdog(void *,unsigned ms,uint8_t *read,uint8_t *attempt){
 assert(!cp_on&&ms==5000);*read=4;*attempt=1;return 0;
}
static int feed(void *,uint8_t *read,uint8_t *attempt){++feeds;*read=4;*attempt=1;return 0;}
static int enable_forward(void *,unsigned mode,uint32_t mv,NpPump *r){
 assert(input_paused&&control.buck.input_suspend_confirmed&&mv==test_vbus&&mode==cp_mode);
 assert(control.buck.voltage_samples>=2&&auth.verified&&auth.battery_ok);
 assert(++enables==1);if(delayed_wire())test_ms+=300;cp_on=1;read_cp(nullptr,r);r->enable_write_attempted=1;return 0;
}
static int enable2(void *c,uint32_t mv,NpPump *r){return enable_forward(c,1,mv,r);}
static int disable(void *){++disables;cp_on=0;return 0;}
static int adc_exit(void *){assert(!cp_on);++adc_exits;return 0;}
static int restore(void *){assert(!cp_on&&test_vbus==5000);++restores;cp_mode=0;return 0;}
static int connector_start(void *,unsigned,NpAdcNativeReading *){return 1;}
static int connector_poll(void *,NpAdcNativeReading *){return 1;}
static int connector_quiet(void *){return 0;}
static int original_temperature(void *,NpBoardTemperatureReading *r){
 *r=NpBoardTemperatureReading{};r->valid=1;r->milli_c=36000;r->begin_ms=r->end_ms=test_ms;return 0;
}
static int identity(void *,NpGaugeIdentity *id){
 *id=NpGaugeIdentity{};id->valid=3;id->cell_code='F';memcpy(id->device_name,"BM6N",5);return 0;
}
static int fast(void *,unsigned enabled,unsigned auth_pending,NpFastModeReading *r){
 assert(!cycle&&!auxiliaryActive&&!mca.pending&&!auth_pending);
 if(enabled){assert(cp_on&&enables==1);++ffc_on_calls;}else ++ffc_off_calls;
 if(delayed_wire()){test_ms+=400;}
 ffc_on=enabled;*r=NpFastModeReading{};r->valid=1;r->enabled=r->owned=enabled;return 0;
}
static int current_gauge(void *,uint8_t (*out)[2],uint32_t *mask){
 if((scenario==12||delayed_wire())&&awaiting_first_ack_cohort){
  assert(control.buck.state==NP_BUCK_PUMP_OBSERVE_REGULATION);
  assert(!control.buck.voltage_samples&&control.caps.at_ms>pps_ack_ms);
  const uint64_t gap=test_ms-pps_ack_ms;
  if(first_ack_cohorts&&gap>max_steady_first_cohort_gap_ms)max_steady_first_cohort_gap_ms=gap;
  ++first_ack_cohorts;awaiting_first_ack_cohort=false;
 }
 if((scenario==12||delayed_wire())&&cp_on&&ffc_on&&
    control.buck.cccv_updates>=1){
  if(last_run_gauge_ms){
   const uint64_t gap=test_ms-last_run_gauge_ms;
   if(gap>max_run_gauge_gap_ms)max_run_gauge_gap_ms=gap;
  }
  last_run_gauge_ms=test_ms;++regular_run_samples;
 }
 const uint16_t soc=scenario==3?85:24;
 const int32_t current=cp_on?(thermal_low?700:delayed_wire()?1301:2000):input_paused?-300:charge_on?(int32_t)test_fcc-100:-100;
 uint16_t words[10]={3600,(uint16_t)current,3090,soc,(uint16_t)(soc*57),5700,6800,333,80,0};
 for(unsigned i=0;i<10;++i){out[i][0]=(uint8_t)words[i];out[i][1]=(uint8_t)(words[i]>>8);}
 *mask=0x3ff;test_ms+=delayed_wire()?8:4;return 0;
}
static int current_send(void *,const uint8_t *p,uint32_t n){
 assert(!wire_pending&&n==sizeof(wire));
 const uint32_t prop=np_le32(p+12),value=np_le32(p+20);
 if(np_le32(p+8)==NP_MCA_WRITE){
  int allowed=np_power27_write_allowed(p,n);if(allowed<=0)return allowed<0?-1:-2;
  if(prop==NP_BUCK_PPS_PD){
   const uint32_t mv=(value>>16)*20,ma=(value&65535)*50;
   assert((uint64_t)mv*ma<=90000000&&ma<=apdo_ma&&ma<=4950);
   if(cp_on){++current_updates;assert(ffc_on&&ma>=100);}
   else assert(ma<=2000);
   if((scenario==12||delayed_wire())&&cp_on){
    if(last_run_PPS_ms){
     const uint64_t gap=test_ms-last_run_PPS_ms;
     if(gap>max_run_PPS_gap_ms)max_run_PPS_gap_ms=gap;
     assert(control.sample.generation>=last_run_PPS_generation+2);
     assert(control.sample.generation>=ack_sample_generation+2);
    }
    last_run_PPS_ms=test_ms;last_run_PPS_generation=control.sample.generation;
    ++confirmed_run_requests;
   }
   ++pps_requests;requested_ma=ma;test_vbus=mv;
  }else if(prop==NP_BUCK_FIXED_PD){assert(value==5000&&!cp_on);test_vbus=value;}
  else if(prop==NP_BUCK_INPUT_SUSPEND){
   for(unsigned i=21;i<n;++i)assert(!p[i]);
   if(value){assert(++pauses==1);input_paused=true;}
   else{assert(!cp_on&&test_vbus==5000&&restores==1);assert(++resumes==1);input_paused=false;}
  }else if(prop==NP_BUCK_FCC){
   if(control.buck.backend==NP_BUCK_OS4_STOCK_POLICY){
    assert(!cp_on&&!input_paused&&!ffc_on&&value<=1500);++normal_fcc_writes;
    if(value>normal_peak_fcc)normal_peak_fcc=value;
    if(thermal_low)assert(value<=1000);
   }else assert(value==100||value==500);
   test_fcc=value;
  }else if(prop==NP_BUCK_ICL){
   assert(!cp_on&&!input_paused&&value<=3000);
   if(value>1500){
    assert(scenario>=14&&normal_seen&&!thermal_low&&value==3000);
    assert(!pauses&&!pps_requests&&control.buck.stock.reentry==1);
   }
   test_icl=value;
  }
  else if(prop==NP_BUCK_TERM_VOLT){assert(!cp_on&&!ffc_on&&value<=4470);term_mv=value;}
  else if(prop==NP_BUCK_ENABLE){assert(!cp_on&&!ffc_on&&value<=1);charge_on=(uint8_t)value;}
  else assert(0&&"Only original charging properties enter the wire");
  ++writes;
 }
 memcpy(wire,p,n);wire_pending=true;reply_at=test_ms+(delayed_wire()?50:20);return 0;
}
static int current_poll(void *){
 if(!wire_pending||test_ms<reply_at)return 0;
 uint8_t answer[NP_MCA_RESPONSE]={};memcpy(answer,wire,16);np_put32(answer+20,np_le32(wire+16));
 const uint32_t prop=np_le32(wire+12);uint32_t value=0;
 switch(prop){
 case 0x20001:value=1;break;case 0x2001:value=input_paused||!charge_on?7:3;break;
 case 0x20002:value=test_vbus*1000;break;case 0x20004:value=input_paused||!charge_on?0:500000;break;
 case NP_PACK_TBAT_PROPERTY:value=40;break;
 case NP_BUCK_ICL:value=test_icl;break;case NP_BUCK_TERM_VOLT:value=term_mv;break;
 case NP_BUCK_ENABLE:value=charge_on;break;case 0x2000c:value=scenario==9?1:11;break;
 case 0x2100d:value=1;break;case 0x2100e:value=2;break;
 case 0x21014:
  np_put32(answer+24,5000);np_put32(answer+28,5000);np_put32(answer+32,3000);
  if(scenario!=11||test_ms>=catalog_refresh_after){
   np_put32(answer+40,3600);np_put32(answer+44,20000);np_put32(answer+48,apdo_ma);np_put32(answer+52,3);
  }
  ++catalog_reads;break;
 case 0x21022:value=1;break;case 0x21023:value=0;break;
 case 0x2101c:case NP_BUCK_INPUT_SUSPEND:assert(np_le32(wire+8)!=NP_MCA_READ);break;
 default:break;
 }
 if(prop!=0x21014)np_put32(answer+24,value);
 if(scenario==5&&prop==NP_BUCK_PPS_PD&&cp_on&&!failed_pps){failed_pps=true;np_put32(answer+16,1);}
 const bool regulation=prop==NP_BUCK_PPS_PD&&np_le32(wire+8)==NP_MCA_WRITE&&
  control.buck.state==NP_BUCK_PUMP_REGULATE;
 wire_pending=false;++delivered;np_power27_receive(1,answer,sizeof(answer));
 if((scenario==12||delayed_wire())&&regulation&&!failed_pps){
  assert(control.buck.state==NP_BUCK_PUMP_OBSERVE_REGULATION);
  assert(control.buck.voltage_after_ms==test_ms&&control.buck.voltage_samples==0);
  assert(!refreshAt);awaiting_first_ack_cohort=true;
  ack_sample_generation=control.sample.generation;
 }
 if(prop==NP_BUCK_PPS_PD&&np_le32(wire+8)==NP_MCA_WRITE&&!failed_pps)pps_ack_ms=test_ms;
 return 0;
}
static void tick(unsigned){
 if(scenario==11&&test_ms<catalog_refresh_after){
  assert(!pauses&&!pps_requests&&!normal_fcc_writes&&!control.buck.normal_fallback);
  if(control.buck.armed&&control.buck.state==NP_BUCK_IDLE)catalog_wait_seen=true;
 }
 NpBoardThermal b={};b.enabled=1;b.epoch=control.epoch;b.attachment=control.attachment;
 b.generation=stagingBoard.generation+1;b.begin_ms=test_ms-50;b.valid_mask=b.attempted_mask=255;
 const int32_t mc=thermal_low?(scenario==8?46000:44700):39500;
 const int32_t input=((mc-1307)*1000+964)/965;
 for(unsigned i=0;i<8;++i){b.input_milli_c[i]=input;b.sampled_ms[i]=test_ms-2;}
 stagingBoard=b;publish_board();
 NpConnectorThermal t={};t.enabled=1;t.generation=test_ms;t.begin_ms=test_ms-2;t.end_ms=test_ms;
 t.attempted=t.valid_mask=3;t.sampled_ms[0]=t.sampled_ms[1]=test_ms;
 for(auto &r:t.reading){r.converted=r.quiescent=1;r.centi_c=3000;}
 np_control_connector_sample(&control,&t,test_ms);
 if(control.buck.state==NP_BUCK_PUMP_RUN&&control.buck.pump_request_ma>2000){
  accepted_ma=control.buck.pump_request_ma;assert(test_ms>pps_ack_ms);
  if(scenario==1&&!changed_caps){changed_caps=true;apdo_ma=3000;
   control.caps.entry[1].max_ma=apdo_ma;control.caps.at_ms=test_ms;control.meta[NP_META_PDOS].at_ms=test_ms;}
  if((scenario==2||scenario==8||scenario==10)&&!thermal_low)thermal_low=true;
  if(scenario==6&&!pm_queued){pm_queued=true;assert(np_power_lifecycle_request(0)==1);}
  if(scenario==7)runtime_log_capped=1;
 }
 if(scenario==1&&changed_caps&&!recovered_caps&&control.buck.state==NP_BUCK_PUMP_RUN&&
    control.buck.pump_request_ma==3000){recovered_caps=true;apdo_ma=5000;
   control.caps.entry[1].max_ma=apdo_ma;control.caps.at_ms=test_ms;control.meta[NP_META_PDOS].at_ms=test_ms;}
 if(scenario==4&&control.buck.state==NP_BUCK_PUMP_REGULATE&&!invalidated_current){
  invalidated_current=true;control.charger_thermal.valid=0;
 }
 if(control.buck.backend==NP_BUCK_OS4_STOCK_POLICY&&control.buck.state==NP_BUCK_POLICY_MONITOR){
  normal_seen=true;
  if(scenario>=14&&!original_reentry_lease)original_reentry_lease=control.buck.lease_until;
  if(scenario>=14&&test_ms>=30000&&!reentry_enabled)thermal_low=false;
  if(!finish_queued&&scenario!=10&&scenario<14){assert(!cp_on&&!input_paused&&!ffc_on);finish_queued=true;assert(np_power_finish_request()==1);}
  if((scenario==15||scenario==17)&&reentry_enabled&&!finish_queued){
   assert(control.buck.stock.configured&&(control.buck.owned&1u));
   assert(control.buck.stock.baseline[0]==3000&&control.buck.lease_until==original_reentry_lease);
   finish_queued=true;assert(np_power_finish_request()==1);
  }
 }
 if(scenario>=14&&enables){
  reentry_enabled=true;assert(control.buck.lease_until==original_reentry_lease);
  if((scenario==15||scenario==17)&&!thermal_low&&control.buck.cccv_updates>=3)thermal_low=true;
 }
 if(((scenario==0||scenario==11||scenario==13)&&control.buck.cccv_updates>=3)||
    (scenario==12&&control.buck.cccv_updates>=12)||
    ((scenario==14||scenario==16)&&enables&&control.buck.cccv_updates>=3)||
    (scenario==1&&recovered_caps&&control.buck.pump_request_ma==4950&&control.buck.cccv_updates>=5)){
  if(!finish_queued){finish_queued=true;assert(np_power_finish_request()==1);}
 }
 if(control.buck.state==NP_BUCK_FINISHED&&!control.buck.owned&&
    (!control.buck.normal_fallback||test_ms>=control.buck.lease_until||finish_queued||failed_pps||scenario==4)){
  system_inshutdown=1;stopRequested=1;
 }
 if(pm_queued&&lifecycle==3){assert(!cp_on&&!input_paused&&!control.buck.owned);system_inshutdown=1;stopRequested=1;}
 assert(test_ms<(scenario==10?330000u:180000u));
}
int PE_parse_boot_argn(const char *key,void *out,int size){
 if(!strcmp(key,"nezha-power")){assert(size==4);*(int *)out=11;return 1;}
 if(!strcmp(key,"nezha-power-pack-tbat")){assert(size==4);*(int *)out=delayed_wire();return 1;}
 if(!strcmp(key,"nezha-power-log")){assert(size==4);*(uint32_t *)out=1;return 1;}
 return 0;
}
int kernel_thread_start(void (*entry)(void *,wait_result_t),void *context,thread_t *out){
 created_worker=entry;created_context=context;++threads;*out=nullptr;return KERN_SUCCESS;
}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],nullptr,10);assert(scenario<18);
 thermal_low=scenario>=14;
 test_mode=100;test_icl=3000;test_type=scenario==9?1:11;NpAuthMaterial material={};
 NpPowerOps ops={};ops.control_mode=9;ops.stock_support100w_valid=ops.stock_support100w=1;
 ops.stock_current_enabled=ops.input_suspend_enabled=ops.ffc_enabled=1;
 ops.context=nullptr;ops.now_ms=now;ops.poll_link=current_poll;ops.send_mca=current_send;
 ops.read_gauge=current_gauge;ops.read_pump=read_cp;ops.quiesce=quiet;ops.resume=quiet;
 ops.schema_verified=1;ops.mca_reply_timeout_ms=1000;ops.country_cn=1;
 ops.property_online=0x20001;ops.property_status=0x2001;ops.property_input_uv=0x20002;ops.property_input_ua=0x20004;
 ops.status_valid_mask=0x1ff;ops.status_charging_mask=0x11f;ops.status_done=5;
 ops.auth_enabled=1;ops.auth_material=&material;ops.read_identity=identity;ops.set_gauge_fast_mode=fast;
 ops.set_pump_mode1=mode1;ops.set_pump_forward_mode=forward;ops.set_pump_watchdog=watchdog;
 ops.feed_pump_watchdog=feed;ops.enable_pump=enable2;ops.enable_pump_forward_mode=enable_forward;
 ops.disable_pump=disable;ops.prepare_pump_exit=adc_exit;ops.restore_pump_mode=restore;
 ops.begin_connector=connector_start;ops.poll_connector=connector_poll;ops.quiesce_adc=connector_quiet;
 ops.read_original_temperature=original_temperature;
 if(scenario==9){
  ops.read_original_temperature=nullptr;assert(np_power27_bind(&ops)==-1);
  ops.read_original_temperature=original_temperature;ops.input_suspend_enabled=0;assert(np_power27_bind(&ops)==-1);
  ops.input_suspend_enabled=1;ops.ffc_enabled=0;assert(np_power27_bind(&ops)==-1);
  assert(!bound&&!started&&!threads&&!writes);puts("PASS stockCurrent083 binding requires original current/input/FFC callbacks");return 0;
 }
 assert(!np_power27_bind(&ops));persistentLog=1;np_control_link(&control,1,1);np_mca_link(&mca,1);transportEpoch=1;
 auth.enabled=auth.battery_ok=auth.battery_checked=1;auth.verified=scenario!=9;
 auth.epoch=auth.attachment=1;auth.state=NP_AUTH_DONE;
 identity(nullptr,&gaugeIdentity);np_control_profile(&control,&gaugeIdentity,1);
 for(auto &m:control.meta){m.valid=1;m.at_ms=test_ms;}
 control.meta[NP_META_ICL].value=3000;control.meta[NP_META_TERM].value=4470;control.meta[NP_META_ENABLED].value=1;
 control.meta[NP_META_TYPE].value=test_type;control.meta[NP_META_PD_STATE].value=2;control.meta[NP_META_DATA_ROLE].value=1;
 control.caps.valid=1;control.caps.epoch=1;control.caps.at_ms=test_ms;control.caps.present_mask=3;
 control.caps.entry[0]={5000,5000,3000,NP_PD_FIXED};control.caps.entry[1]={3600,20000,5000,NP_PD_APDO};
 if(scenario==11){
  /* Same post-auth invalidation as the real auxiliary_done path. */
  memset(&control.caps,0,sizeof(control.caps));
  memset(&control.meta[NP_META_PDOS],0,sizeof(control.meta[NP_META_PDOS]));
  control.meta[NP_META_TYPE].valid=control.meta[NP_META_VERIFY].valid=0;
  catalog_refresh_after=test_ms+10000;
  control.meta[NP_META_PDOS].retry_ms=catalog_refresh_after;
 }
 if(delayed_wire())np_control_connector_policy_enable(&control,1);
 additional_sleep=tick;additional_log=record;
 nezha_power27_start();nezha_power27_start();assert(threads==1&&created_worker==worker);
 created_worker(created_context,0);
 assert(workerExited&&log_stopped&&lifecycle==5&&!cp_on&&!input_paused&&!ffc_on);
 assert(control.buck.state==NP_BUCK_FINISHED&&!control.buck.pending&&!control.buck.owned&&!control.buck.unverified_effect);
 if(scenario==3){assert(!enables&&!mode_calls&&!pauses&&!pps_requests&&normal_seen&&normal_fcc_writes);}
 else{assert(enables==1&&disables==1&&adc_exits==1&&restores==1&&pauses==1&&resumes==1&&feeds);}
 if(scenario==0)assert(accepted_ma==4950&&current_updates>=3&&ffc_on_calls==1);
 if(scenario==1)assert(changed_caps&&recovered_caps&&accepted_ma==4950&&current_updates>=5);
 if(scenario==2)assert(thermal_low&&normal_seen&&normal_fcc_writes&&control.buck.backend==NP_BUCK_OS4_STOCK_POLICY);
 if(scenario==4)assert(invalidated_current);
 if(scenario==5)assert(failed_pps&&control.buck.failures==1);
 if(scenario==6)assert(pm_queued);
 if(scenario==7)assert(runtime_log_capped);
 if(scenario==8)assert(thermal_low&&normal_seen&&normal_fcc_writes&&normal_peak_fcc==500&&!charge_on);
 if(scenario==10)assert(normal_seen&&!finish_queued&&test_ms>=control.buck.lease_until&&test_ms<330000);
 if(scenario==11)assert(catalog_wait_seen&&catalog_reads&&accepted_ma==4950&&current_updates>=3&&!normal_fcc_writes);
 if(scenario==13)assert(accepted_ma==4950&&control.buck.cccv_updates>=3&&finish_queued&&ffc_on_calls==1);
 if(scenario==14||scenario==16){
  assert(normal_seen&&normal_fcc_writes&&!thermal_low&&finish_queued&&enables==1);
  if(scenario==16)assert(current_updates>=3&&test_icl==100&&test_fcc==100&&!charge_on);
  assert(test_ms<300000&&accepted_ma==4950&&ffc_on_calls==1);
 }
 if(scenario==15||scenario==17){
  assert(reentry_enabled&&thermal_low&&normal_seen&&normal_fcc_writes&&finish_queued);
  assert(test_ms<original_reentry_lease&&control.buck.backend==NP_BUCK_OS4_STOCK_POLICY);
  assert(test_icl==100&&test_fcc==100&&!charge_on&&ffc_on_calls==1);
 }
 if(scenario==12){
  printf("cadence085 gauge_max_gap_ms=%llu PPS_max_gap_ms=%llu regular_samples=%u requests=%u\n",
    (unsigned long long)max_run_gauge_gap_ms,(unsigned long long)max_run_PPS_gap_ms,
    regular_run_samples,confirmed_run_requests);fflush(stdout);
  assert(regular_run_samples>=6&&confirmed_run_requests>=12);
  assert(max_run_gauge_gap_ms&&max_run_gauge_gap_ms<3000);
  assert(max_run_PPS_gap_ms&&max_run_PPS_gap_ms<3000);
  assert(accepted_ma==4950&&finish_queued&&control.buck.cccv_updates>=12);
 }
 if(scenario==12||delayed_wire()){
  printf("cohort088 steady_first_max_ms=%llu first_cohorts=%u PPS_max_gap_ms=%llu\n",
    (unsigned long long)max_steady_first_cohort_gap_ms,first_ack_cohorts,(unsigned long long)max_run_PPS_gap_ms);
  assert(first_ack_cohorts==confirmed_run_requests&&first_ack_cohorts>=3);
  assert(max_steady_first_cohort_gap_ms<700);
 }
 printf("PASS stockCurrent083 realworker%u PPS%u updates%u normalFCC%u threads%u exit0\n",
     scenario,pps_requests,current_updates,normal_fcc_writes,threads);
 return 0;
}
