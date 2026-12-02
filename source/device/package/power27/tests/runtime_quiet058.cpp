// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hold actual Runtime CP callbacks across the no-feed interval; BQ keeps running.
#define main prior_runtime_main_not_run
#include "runtime_control.cpp"
#undef main
static unsigned reads,feed_calls;
static int read_cp(void *,NpPump *p){
 ++reads;*p=NpPump{};p->chip=0x85;p->controls_valid=p->switching_valid=1;
 p->control[12]=0x2c;p->control[20]=8;p->control[18]=0x10;
 assert(!np_sc8585_protection_decode(&p->protection,0x85,p->control,0));return EIO;
}
static int feed(void *,uint8_t *,uint8_t *){++feed_calls;return 0;}
int main(){
 test_mode=100;NpPowerOps ops={};ops.now_ms=now;ops.poll_link=poll;ops.send_mca=send;
 ops.read_gauge=gauge_read;ops.read_pump=read_cp;ops.quiesce=quiet;ops.resume=quiet;
 ops.schema_verified=1;ops.mca_reply_timeout_ms=1000;ops.control_mode=2;
 ops.property_online=0x20001;ops.property_status=0x2001;ops.property_input_uv=0x20002;ops.property_input_ua=0x20004;
 ops.status_valid_mask=0x1ff;ops.status_charging_mask=0x11f;ops.status_done=5;ops.feed_pump_watchdog=feed;
 assert(!np_power27_bind(&ops));np_mca_link(&mca,1);watchdogTimeout=5000;
 watchdogFeedDiagnostic=watchdogQuietDiagnostic=watchdogConfigured=watchdogFeedStopped=true;
 watchdogFedAt=1000;watchdogFeedBegan=1000;test_ms=2000;
 begin(test_ms);assert(!reads&&!pumpSample.valid&&pumpError==EAGAIN&&stagingGauge.valid);
 cycle=outgoing=false;mca.pending=0;test_ms=8999;begin(test_ms);
 assert(!reads&&!feed_calls&&stagingGauge.valid);
 cycle=outgoing=false;mca.pending=0;test_ms=9000;begin(test_ms);
 assert(reads==1&&pumpError==EIO&&pumpSample.controls_valid&&!pumpSample.valid);
 assert(pumpSample.protection.faults==NP_PUMP_WD_TIMEOUT&&!pumpSample.enable);
 cycle=outgoing=false;mca.pending=0;test_ms=10000;draining=true;begin(test_ms);
 assert(reads==2&&!feed_calls&&!writes&&!local_writes);
 puts("PASS quiet058: no CP access for8s, gauge continues, expiry evidence retained and drain allowed");
}
