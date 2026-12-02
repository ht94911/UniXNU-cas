// SPDX-License-Identifier: BSD-2-Clause-Patent
// Actual first pump sample calls the same optional owner once, with no enable.
#define main prior_runtime_cases_not_executed
#include "runtime_control.cpp"
#undef main
static unsigned scenario,watchdog_calls;
static bool watchdog_line;
static int config(void *,unsigned timeout,uint8_t *observed,uint8_t *attempted){
 assert(timeout==1000);++watchdog_calls;*attempted=1;*observed=0x2b;
 return scenario==1?EIO:0;
}
static void logged(const char *p,size_t n){
 (void)n;
 if(strstr(p,"watchdog_config=1")){
  watchdog_line=true;assert(strstr(p,"autonomous_shutdown_verified=0"));
 }
}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],nullptr,10);assert(scenario<3);
 test_mode=100;NpPowerOps ops={};ops.now_ms=now;ops.poll_link=poll;
 ops.send_mca=send;ops.read_gauge=gauge_read;ops.read_pump=pump_read;ops.quiesce=quiet;ops.resume=quiet;
 ops.schema_verified=1;ops.mca_reply_timeout_ms=1000;ops.control_mode=2;
 ops.property_online=0x20001;ops.property_status=0x2001;ops.property_input_uv=0x20002;ops.property_input_ua=0x20004;
 ops.status_valid_mask=0x1ff;ops.status_charging_mask=0x11f;ops.status_done=5;ops.set_pump_watchdog=config;
 assert(!np_power27_bind(&ops));persistentLog=1;additional_log=logged;
 watchdogTimeout=scenario==2?0:1000;
 np_mca_link(&mca,1);begin(test_ms);
 assert(watchdog_calls==(scenario==2?0u:1u)&&watchdog_line==(scenario!=2));
 assert(!writes&&!local_writes&&!pumpSample.enable);
 assert(pumpError==(scenario==1?EIO:0));
 outgoing=cycle=false;mca.pending=0;test_ms+=3000;begin(test_ms);
 assert(watchdog_calls==(scenario==2?0u:1u)&&!writes&&!local_writes);
  outgoing=cycle=false;mca.pending=0;control.allow_control=1;
  auxiliary_begin(test_ms);
  if(scenario!=2)assert(!control.allow_control&&!writes&&!local_writes);
 printf("PASS runtimeWatchdog054 case%u configcalls=%u pumpreads=%u enablewrites=%u\n",scenario,watchdog_calls,pump_reads,writes);
}
