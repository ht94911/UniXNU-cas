// SPDX-License-Identifier: BSD-2-Clause-Patent
// Current049 terminal dropped GPIO-read failure, exact original-value restore.
#define main prior_ADC_cases_not_executed
#include "adc_failure040.cpp"
#undef main
namespace {
unsigned scenario,restore_reads,restore_writes;
bool completed;
int rd(void *context,uint64_t pa,uint32_t *out) {
 if(completed&&restore_reads&&scenario==4&&pa==owner_pa+4){*out=1;return 0;}
 return fixture_read(context,pa,out);
}
int wr(void *context,uint64_t pa,uint32_t value) {
 const uint8_t reg=(uint8_t)(value>>4);
 if(completed&&pa==observer_pa+0x20&&reg==0x46){
  ++restore_reads;
  if(restore_reads==1)arm(1,0x46,scenario==1?5:9);
  else if(restore_reads==2&&(scenario==2||scenario==3))arm(1,0x46,scenario==2?9:5);
 }
 if(completed&&pa==writer_pa+0x200&&reg==0x46)++restore_writes;
 const int error=fixture_write(context,pa,value);
 if(completed&&pa==observer_pa+0x20&&reg==0x46&&restore_reads==1){
  if(scenario==5)model.regs[1][0x46]=spmi.qtm_expected^1u;
  if(scenario==6)model.regs[1][0x46]=spmi.qtm_before;
 }
 return error;
}
}
int main(int argc,char **argv) {
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],nullptr,10);assert(scenario<7);
 initialize_fixture();model.regs[1][0x46]=0xa8;
 spmi.io.read32=rd;spmi.io.write32=wr;NpAdcNativeReading r={};
 assert(np_adc_native_begin(1,&r)==1&&spmi.qtm_owned);
 fixture_ms+=50;model.regs[0][0x4a]=1;completed=true;
 assert(np_adc_native_poll(&r)==-1&&!r.converted&&!r.raw);
 const auto first=adc.first_failure;
 assert(first.valid&&first.error==(scenario==1?EACCES:EIO)&&first.reg==0x46&&first.op==NP_ADC_SPMI_READ);
 assert(!first.touched&&!first.uncertain);
 if(scenario==0||scenario==6){
  assert(r.error==EIO&&r.quiescent&&!spmi.qtm_owned&&!spmi.qtm_pending);
  assert(restore_reads==(scenario==6?2u:3u)&&restore_writes==(scenario==6?0u:1u));
  assert(model.regs[1][0x46]==0xa8&&memcmp(&first,&adc.first_failure,sizeof(first))==0);
  assert(np_adc_native_stop()==0&&!live_maps());
 }else {
  assert(!r.quiescent&&spmi.qtm_owned&&!spmi.qtm_pending);
  assert(!restore_writes&&restore_reads==(scenario==1||scenario==4?1u:2u));
  assert(memcmp(&first,&adc.first_failure,sizeof(first))==0);
  const auto before=model.conversion_writes;NpAdcNativeReading blocked={};
  assert(np_adc_native_begin(0,&blocked)==-1&&blocked.error==EBUSY&&!blocked.quiescent);
  assert(model.conversion_writes==before&&memcmp(&first,&adc.first_failure,sizeof(first))==0);
 }
 assert(model.conversion_writes==1&&model.clear_writes==1&&model.cleanup_writes==1);
 printf("PASS GPIO read050 case%u error=%d quiet=%u extra_reads=%u restore_writes=%u\n",
  scenario,r.error,r.quiescent,restore_reads,restore_writes);
 dispose_fixture();return 0;
}
