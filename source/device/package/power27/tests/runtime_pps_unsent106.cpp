// SPDX-License-Identifier: BSD-2-Clause-Patent
// Actual Runtime pre-send cancellation with105's measured Control/Buck facts.
#define main retained_runtime106_main
#include "runtime_control.cpp"
#undef main
extern "C" void np_test_pps_captured105(NpPowerControl *);
static unsigned sent,wire_pps,recorded_replans;
static uint64_t transmitted_id;
static int local_poll(void *) {return 0;}
static int local_send(void *,const uint8_t *packet,uint32_t bytes) {
 ++sent;assert(bytes==NP_MCA_REQUEST);
 if(np_le32(packet+8)==NP_MCA_WRITE&&np_le32(packet+12)==NP_BUCK_PPS_PD) {
  assert(np_power27_write_allowed(packet,bytes)==1);
  ++wire_pps;transmitted_id=auxiliaryCommand.id;return 0;
 }
 return -1;
}
static void record_replan(const char *line,size_t) {
 if(strstr(line,"pps_unsent_replan=1"))++recorded_replans;
}
int main() {
 controlLock=IOLockAlloc();snapshotLock=IOLockAlloc();assert(controlLock&&snapshotLock);
 np_test_pps_captured105(&control);test_ms=935141;NpAuxCommand command;
 assert(np_control_next(&control,test_ms,&command)==1&&command.value==51642467);
 const uint64_t issued=command.id;const uint32_t owned=np_buck_all_owned(&control.buck);
 // The board cohort completes after planning and before the wire send.
 control.charger_thermal.sampled_ms=935142;control.charger_thermal_begin_ms=934407;
 control.charger_thermal.current_ua=4119028;
 control.charger_thermal_request_ma=control.charger_thermal_device_ma=4119;
 np_mca_init(&mca);np_mca_link(&mca,1);mca.epoch=1;transportEpoch=1;
 assert(np_mca_begin(&mca,command.property,NP_MCA_WRITE,&command.value,4,0,request)==NP_MCA_REQUEST);
 auxiliaryCommand=command;auxiliaryActive=outgoing=true;authAuxiliary=false;
 cycle=false;pumpTelemetryFenced=false;queuedAt=935141;watchdogFedAt=935142;
 refreshAt=UINT64_MAX;lifecycle=1;persistentLog=1;
 io=NpPowerOps{};io.now_ms=now;io.poll_link=local_poll;io.send_mca=local_send;
 io.control_mode=9;io.stock_current_enabled=io.stock_continuous=io.ffc_enabled=1;
 io.schema_verified=1;io.mca_reply_timeout_ms=1000;
 auth.enabled=auth.battery_ok=auth.battery_checked=auth.verified=1;
 auth.epoch=auth.attachment=1;auth.state=NP_AUTH_DONE;
 additional_log=record_replan;
 // Keep metadata fresh so this step isolates cancellation, without new reads.
 for(auto &entry:control.meta){entry.at_ms=935141;entry.valid=1;}
 control.caps.at_ms=935141;test_ms=935193;step();
 assert(recorded_replans==1&&!wire_pps&&!sent&&!auxiliaryActive&&!outgoing&&!mca.pending);
 assert(control.buck.state==NP_BUCK_PUMP_RUN&&!control.buck.stop&&!control.buck.failures);
 assert(!control.pending&&!control.buck.pending&&!control.buck.unverified_effect);
 assert(control.ffc_active&&auth.verified&&!pumpTelemetryFenced);
 assert(np_buck_all_owned(&control.buck)==owned&&control.buck.request_id==issued);
 // The same cohort never regenerates or sends the cancelled request.
 test_ms=935200;step();assert(!wire_pps&&recorded_replans==1);
 assert(control.buck.state==NP_BUCK_PUMP_RUN&&!control.buck.failures);
 // The next complete source cohort permits a new request and its real ACK.
 test_ms=936200;watchdogFedAt=test_ms;
 control.sample.generation++;
 control.sample.gauge.end_ms=control.sample.charger.end_ms=control.sample.at_ms=test_ms;
 control.pump_at=control.buck.cccv.sampled_ms=test_ms;
 control.charger_thermal.sampled_ms=test_ms;control.charger_thermal_begin_ms=test_ms-720;
 control.charger_thermal_request_ma=control.charger_thermal_device_ma=4300;
 control.charger_thermal.current_ua=4300000;
 for(auto &entry:control.meta){entry.at_ms=test_ms;entry.valid=1;}
 control.caps.at_ms=test_ms;
 step();assert(auxiliaryActive&&outgoing&&!sent);
 assert(auxiliaryCommand.id>issued&&auxiliaryCommand.property==NP_BUCK_PPS_PD);
 test_ms+=1;step();assert(wire_pps==1&&transmitted_id>issued&&!outgoing&&mca.pending);
 assert(control.buck.wire_accepted&&!control.buck.failures);
 uint8_t answer[NP_MCA_RESPONSE]={};memcpy(answer,request,16);
 np_put32(answer+20,np_le32(request+16));test_ms+=50;
 np_power27_receive(1,answer,sizeof(answer));
 assert(control.buck.state==NP_BUCK_PUMP_OBSERVE_REGULATION&&!control.buck.stop);
 assert(!mca.pending&&!auxiliaryActive&&control.buck.voltage_samples==0);
 puts("PASS106 actual Runtime cancels unsent105PPS before io.send_mca, keeps pump/FFC/input owners and does not replay");
 return 0;
}
