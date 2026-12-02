// SPDX-License-Identifier: BSD-2-Clause-Patent
// Consume the stock mode adapter once, retaining its before/after evidence.
#define main prior_runtime_main_not_run
#include "runtime_control.cpp"
#undef main
static unsigned scenario,calls,mode_rows;
static int set_mode(void *,NpPumpModeReading *p){
 ++calls;*p=NpPumpModeReading{};
 p->before[8]=0;p->after[8]=1;p->valid_before=0x7ff;p->valid_after=0x7ff;p->owned=0x1ff;
 return scenario==1?EIO:0;
}
static void record(const char *p,size_t){
 if(strstr(p,"cp_mode_config=1")){
  ++mode_rows;assert(strstr(p,"target=1")&&strstr(p,"alarms_configured=0")&&strstr(p,"before_valid=2047")&&strstr(p,"before=")&&strstr(p,"after="));
 }
}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],nullptr,10);assert(scenario<3);
 test_mode=100;NpPowerOps ops={};ops.now_ms=now;ops.poll_link=poll;ops.send_mca=send;
 ops.read_gauge=gauge_read;ops.read_pump=pump_read;ops.quiesce=quiet;ops.resume=quiet;
 ops.schema_verified=1;ops.mca_reply_timeout_ms=1000;ops.control_mode=2;
 ops.property_online=0x20001;ops.property_status=0x2001;ops.property_input_uv=0x20002;ops.property_input_ua=0x20004;
 ops.status_valid_mask=0x1ff;ops.status_charging_mask=0x11f;ops.status_done=5;ops.set_pump_mode1=set_mode;
 assert(!np_power27_bind(&ops));np_mca_link(&mca,1);persistentLog=1;additional_log=record;
 modeDiagnostic=scenario!=2;begin(test_ms);
 assert(calls==(scenario==2?0u:1u)&&mode_rows==calls);
 assert(pumpError==(scenario==1?EIO:0));
 outgoing=cycle=false;mca.pending=0;test_ms+=2500;begin(test_ms);assert(calls==(scenario==2?0u:1u));
 control.allow_control=1;outgoing=cycle=false;mca.pending=0;auxiliary_begin(test_ms);
 if(scenario!=2)assert(!control.allow_control);
 assert(!writes&&!local_writes);
 printf("PASS runtimeMode059 case%u configcalls=%u records=%u noenable\n",scenario,calls,mode_rows);
 return 0;
}
