// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real error telemetry preserves observed controls and suppresses repeats.
#define main prior_runtime_main_not_run
#include "runtime_control.cpp"
#undef main
static unsigned scenario,error_rows;
static int failure_pump(void *,NpPump *p){
 *p=NpPump{};p->chip=0x85;p->controls_valid=p->switching_valid=1;
 p->control[0x0d-1]=0x28;p->control[0x15-1]=0;p->control[0x16-1]=0xff;
 if(scenario)p->control[0x13-1]=0x10;
 assert(!np_sc8585_protection_decode(&p->protection,0x85,p->control,0));
 return EIO;
}
static void record(const char *p,size_t){
 if(strstr(p,"cp_controls_valid=1 cp_controls=")){
  ++error_rows;assert(strstr(p,"error=5")&&strstr(p,"valid_raw=0"));
 }
}
int main(){
 test_mode=100;NpPowerOps ops={};ops.now_ms=now;ops.poll_link=poll;ops.send_mca=send;
 ops.read_gauge=gauge_read;ops.read_pump=failure_pump;ops.quiesce=quiet;ops.resume=quiet;
 ops.schema_verified=1;ops.mca_reply_timeout_ms=1000;ops.control_mode=2;
 ops.property_online=0x20001;ops.property_status=0x2001;ops.property_input_uv=0x20002;ops.property_input_ua=0x20004;
 ops.status_valid_mask=0x1ff;ops.status_charging_mask=0x11f;ops.status_done=5;
 assert(!np_power27_bind(&ops));persistentLog=1;additional_log=record;np_mca_link(&mca,1);
 begin(test_ms);assert(error_rows==1&&!pumpSample.valid&&pumpSample.controls_valid&&pumpError==EIO);
 outgoing=cycle=false;mca.pending=0;test_ms+=2500;begin(test_ms);assert(error_rows==1);
 scenario=1;outgoing=cycle=false;mca.pending=0;test_ms+=2500;begin(test_ms);
 assert(error_rows==2&&pumpSample.protection.faults==NP_PUMP_WD_TIMEOUT&&!pumpSample.valid);
 assert(!writes&&!local_writes);
 puts("PASS runtimeFault056 actual failed pump control bytes retained; repeats suppressed, changed fault logged, no enable");
}
