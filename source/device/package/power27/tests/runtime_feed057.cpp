// SPDX-License-Identifier: BSD-2-Clause-Patent
// The actual worker feeds a stopped watchdog, then observes the no-feed phase.
#define main prior_runtime_main_not_run
#include "runtime_control.cpp"
#undef main
static unsigned scenario,feed_calls,stop_rows,feed_rows;
static int feed(void *,uint8_t *observed,uint8_t *attempted){
 ++feed_calls;*observed=0x2c;*attempted=1;return scenario==1?EIO:0;
}
static void record(const char *p,size_t){
 if(strstr(p,"watchdog_feed=1"))++feed_rows;
 if(strstr(p,"feed_stop=1"))++stop_rows;
}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],nullptr,10);assert(scenario<7);
 test_mode=100;NpPowerOps ops={};ops.now_ms=now;ops.poll_link=poll;ops.send_mca=send;
 ops.read_gauge=gauge_read;ops.read_pump=pump_read;ops.quiesce=quiet;ops.resume=quiet;
 ops.schema_verified=1;ops.mca_reply_timeout_ms=1000;ops.control_mode=2;
 ops.property_online=0x20001;ops.property_status=0x2001;ops.property_input_uv=0x20002;ops.property_input_ua=0x20004;
 ops.status_valid_mask=0x1ff;ops.status_charging_mask=0x11f;ops.status_done=5;
 ops.feed_pump_watchdog=feed;assert(!np_power27_bind(&ops));
 persistentLog=1;additional_log=record;watchdogTimeout=5000;
 watchdogFeedDiagnostic=watchdogConfigured=true;watchdogFeedBegan=watchdogFedAt=test_ms;
 if(scenario==2){test_ms+=5000;feed_watchdog(test_ms);assert(!feed_calls&&stop_rows==1);}
 else if(scenario==3){--test_ms;feed_watchdog(test_ms);assert(!feed_calls&&stop_rows==1);}
 else if(scenario==4){draining=true;test_ms+=1000;feed_watchdog(test_ms);assert(!feed_calls&&!stop_rows);}
 else if(scenario==5){stopRequested=1;test_ms+=1000;feed_watchdog(test_ms);assert(!feed_calls&&!stop_rows);}
 else if(scenario==6){system_inshutdown=1;test_ms+=1000;feed_watchdog(test_ms);assert(!feed_calls&&!stop_rows);}
 else{
  test_ms+=999;feed_watchdog(test_ms);assert(!feed_calls);
  ++test_ms;feed_watchdog(test_ms);assert(feed_calls==1);
  if(scenario==1){assert(watchdogFeedStopped&&stop_rows==1&&!feed_rows);test_ms+=1000;feed_watchdog(test_ms);assert(feed_calls==1);}
  else{
   for(unsigned i=2;i<60;++i){test_ms=watchdogFeedBegan+i*1000;feed_watchdog(test_ms);}
   assert(feed_calls==59&&feed_rows==59&&!stop_rows);
   test_ms=watchdogFeedBegan+60000;feed_watchdog(test_ms);
   assert(watchdogFeedStopped&&stop_rows==1&&feed_calls==59);
   test_ms+=10000;feed_watchdog(test_ms);assert(feed_calls==59&&stop_rows==1);
  }
 }
 np_mca_link(&mca,1);control.allow_control=1;outgoing=cycle=false;mca.pending=0;
 auxiliary_begin(test_ms);assert(!control.allow_control&&!writes&&!local_writes);
 printf("PASS runtimeFeed057 case%u feeds=%u stop=%u nochargewrites\n",scenario,feed_calls,stop_rows);
}
