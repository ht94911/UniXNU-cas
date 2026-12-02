// SPDX-License-Identifier: BSD-2-Clause-Patent
// Execute the actual worker's optional stopped4:1 consumer, once.
#define NP_HOST_BOOT_ARGUMENT 1
#define main retained_mode1_runtime_not_executed
#include "runtime_control.cpp"
#undef main
static unsigned scenario,mode0_calls,mode1_calls,mode_rows;
int PE_parse_boot_argn(const char *key,void *out,int bytes){
 if(strcmp(key,"nezha-power-wdt"))return 0;
 assert(bytes==4);unsigned value=2000;memcpy(out,&value,4);return 1;
}
static int set_mode1(void *,NpPumpModeReading *){++mode1_calls;return EIO;}
static int set_mode0(void *,unsigned mode,NpPumpModeReading *p){
 assert(mode==0);++mode0_calls;*p=NpPumpModeReading{};
 p->before[8]=1;p->after[8]=0;p->valid_before=p->valid_after=0x7ff;p->owned=0x1ff;
 return scenario==1?EIO:0;
}
static void record0(const char *p,size_t){
 if(strstr(p,"cp_mode_config=1")){
  ++mode_rows;assert(strstr(p,"target=0")&&strstr(p,"alarms_configured=0")&&
   strstr(p,"before_valid=2047")&&strstr(p,"before=")&&strstr(p,"after="));
 }
}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],nullptr,10);assert(scenario<6);
 test_mode=100;NpPowerOps ops={};ops.now_ms=now;ops.poll_link=poll;ops.send_mca=send;
 ops.read_gauge=gauge_read;ops.read_pump=pump_read;ops.quiesce=quiet;ops.resume=quiet;
 ops.schema_verified=1;ops.mca_reply_timeout_ms=1000;ops.control_mode=2;
 ops.property_online=0x20001;ops.property_status=0x2001;ops.property_input_uv=0x20002;ops.property_input_ua=0x20004;
 ops.status_valid_mask=0x1ff;ops.status_charging_mask=0x11f;ops.status_done=5;
 ops.set_pump_mode1=set_mode1;ops.set_pump_forward_mode=set_mode0;
 if(scenario==3)ops.set_pump_forward_mode=nullptr;
 if(scenario==4)ops.control_mode=1;
 if(scenario==5){
  ops.control_mode=8;ops.auth_enabled=1;static NpAuthMaterial material={};ops.auth_material=&material;
  ops.begin_connector=[](void *,unsigned,NpAdcNativeReading *){return 1;};
  ops.set_pump_watchdog=[](void *,unsigned,uint8_t *,uint8_t *){return 0;};
  ops.feed_pump_watchdog=[](void *,uint8_t *,uint8_t *){return 0;};
  ops.enable_pump=[](void *,uint32_t,NpPump *){return 0;};
  ops.disable_pump=ops.prepare_pump_exit=ops.restore_pump_mode=[](void *){return 0;};
 }
 if(scenario>=3){assert(np_power27_bind(&ops)==-1&&!mode0_calls&&!mode1_calls);puts("PASS stopped4:1 diagnostic bind refuses missing callback/unsupported control mode");return 0;}
 assert(!np_power27_bind(&ops));np_mca_link(&mca,1);persistentLog=1;additional_log=record0;
 assert(modeDiagnostic&&diagnosticForwardMode==0);
 if(scenario==2)modeDiagnostic=false;
 begin(test_ms);
 assert(!mode1_calls&&mode0_calls==(scenario==2?0u:1u)&&mode_rows==mode0_calls);
 assert(pumpError==(scenario==1?EIO:0));
 outgoing=cycle=false;mca.pending=0;test_ms+=2500;begin(test_ms);assert(mode0_calls==(scenario==2?0u:1u));
 control.allow_control=1;outgoing=cycle=false;mca.pending=0;auxiliary_begin(test_ms);
 if(scenario!=2)assert(!control.allow_control);
 assert(!writes&&!local_writes);
 printf("PASS stopped4:1 actualworker067 case%u configcalls%u logs%u noenable\n",scenario,mode0_calls,mode_rows);
 return 0;
}
