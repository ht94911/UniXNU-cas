// SPDX-License-Identifier: BSD-2-Clause-Patent
// Actual continuously sampling worker keeps a30minute log within its1MiB file.
#define NP_RUNTIME_BOARD_MAIN prior_board_cases_not_executed
#include "runtime_board043.cpp"
#undef main
static unsigned log_variant,board_persisted,connector_persisted,pack_persisted;
static size_t persisted_bytes;
static uint64_t snapshots_seen;
static void logging_capture(const char *p,size_t n){
 persisted_bytes+=n;
 if(!memcmp(p,"T3 board_diag=1 ",16))++board_persisted;
 else if(!memcmp(p,"T3 gen=",7))++connector_persisted;
 else if(!memcmp(p,"T1 ",3))++pack_persisted;
}
static void long_advance(unsigned){
 NpBoardThermal t={};assert(np_power_board_thermal_copy(&t)==1);
 snapshots_seen=t.generation;
 if(test_ms>=1801000)system_inshutdown=1;
}
static void setup(){
 test_mode=100;NpPowerOps ops={};ops.now_ms=now;ops.poll_link=poll;
 ops.send_mca=send;ops.read_gauge=gauge_read;ops.read_pump=pump_read;
 ops.quiesce=quiet;ops.resume=reactivate;ops.schema_verified=1;ops.mca_reply_timeout_ms=1000;
 ops.property_online=0x20001;ops.property_status=0x2001;ops.property_input_uv=0x20002;ops.property_input_ua=0x20004;
 ops.status_valid_mask=0x1ff;ops.status_charging_mask=0x11f;ops.status_done=5;ops.control_mode=6;
 ops.set_pump_usb_ovp=usb_ovp;ops.read_original_temperature=battery_temperature;
 ops.begin_connector=begin_adc;ops.poll_connector=poll_adc;ops.quiesce_adc=quiet_adc;
 assert(!np_power27_bind(&ops));persistentLog=1;additional_log=logging_capture;
}
static void board_generation(uint64_t end){
 test_ms=end;stagingBoard=NpBoardThermal{};stagingBoard.enabled=1;
 stagingBoard.generation=++generation;stagingBoard.epoch=control.epoch;
 stagingBoard.attachment=control.attachment;stagingBoard.begin_ms=end-720;
 stagingBoard.attempted_mask=stagingBoard.valid_mask=255;
 for(unsigned i=0;i<8;++i){stagingBoard.raw[i]=(uint16_t)(i?30000:3030);
  stagingBoard.input_milli_c[i]=30000;stagingBoard.sampled_ms[i]=end-700+i*90;}
}
int main(int argc,char **argv){
 assert(argc==2||argc==3);log_variant=(unsigned)strtoul(argv[1],nullptr,10);assert(log_variant<7);setup();
 if(argc==3){assert(!strcmp(argv[2],"7"));io.control_mode=7;np_control_init(&control,7);}
 if(!log_variant){
  started=1;additional_sleep=long_advance;worker(nullptr,0);
  assert(workerExited&&log_stopped&&shutdown_lines==1&&!writes&&!local_writes);
  assert(snapshots_seen>800&&battery_reads>800&&begins==8*battery_reads);
  assert(board_persisted>=150&&board_persisted<190&&connector_persisted<210);
  assert(pack_persisted<190&&persisted_bytes<524288);
 }else {
  np_control_link(&control,1,1);board_generation(2000);publish_board();
  assert(board_persisted==1&&boardThermal.generation==1);
  board_generation(3000);
  if(log_variant==2){stagingBoard.valid_mask&=~8u;stagingBoard.errors[3]=EIO;}
  if(log_variant==3){++control.attachment;stagingBoard.attachment=control.attachment;}
  if(log_variant==4){io.control_mode=2;}
  if(log_variant==5){stagingBoard.retained=1;}
  if(log_variant==6){test_ms=1000;stagingBoard.begin_ms=280;stagingBoard.end_ms=1000;
   for(unsigned i=0;i<8;++i)stagingBoard.sampled_ms[i]=300+i*90;}
  publish_board();
  assert(board_persisted==(log_variant==1?1u:2u));
  assert(boardThermal.generation==2&&connectorAt==test_ms+1000);
  if(log_variant==1){board_generation(12000);publish_board();assert(board_persisted==2&&boardThermal.generation==3);}
 }
 printf("PASS log052 case%u livegenerations=%llu loggedboard=%u connector=%u pack=%u bytes=%zu shutdown=%u\n",
  log_variant,(unsigned long long)snapshots_seen,board_persisted,connector_persisted,pack_persisted,persisted_bytes,shutdown_lines);
}
