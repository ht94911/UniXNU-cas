// SPDX-License-Identifier: BSD-2-Clause-Patent
//050's request0/EOC1 after cleanup, through the actual Native/SPMI owner.
namespace {void waiting_pause(void *,unsigned);}
#define NP_ADC_FIXTURE_PAUSE waiting_pause
#define main prior_adc_cases_not_executed
#include "adc_failure040.cpp"
#undef main
namespace {
unsigned scenario,settle_us,cleanup_started_us;
bool cleanup_notified;
int waiting_read(void *context,uint64_t pa,uint32_t *out){
 if(cleanup_notified&&pa==owner_pa&&scenario==6){*out=1;return 0;}
 return fixture_read(context,pa,out);
}
int waiting_write(void *context,uint64_t pa,uint32_t value){
 const bool notification=pa==writer_pa&&(uint8_t)(value>>4)==0xe5&&!model.regs[0][0x50];
 const int result=fixture_write(context,pa,value);
 if(notification){
  cleanup_notified=true;cleanup_started_us=model.pauses_us;
  if(scenario==5)model.regs[0][0x54]^=1;
  if(scenario==7)arm(1,0x4a,9);
  if(scenario==10)model.regs[0][0x50]=0x80;
 }
 return result;
}
void waiting_pause(void *context,unsigned us){
 fixture_pause(context,us);
 if(cleanup_notified&&settle_us&&model.pauses_us-cleanup_started_us>=settle_us)
  model.regs[0][0x4a]=0;
}
}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],nullptr,10);assert(scenario<11);
 initialize_fixture();spmi.io={nullptr,waiting_read,waiting_write,waiting_pause};
 settle_us=scenario==1?500:scenario==2?14900:scenario==3?15000:scenario==8?15100:0;
 model.hold_clear_eoc=(settle_us||scenario==4||scenario==9);
 NpAdcNativeReading r={};begin_pending(r);
 if(scenario==9){arm(2,0xe5,9);settle_us=500;}
 const int result=np_adc_native_poll(&r);
 const bool success=scenario<=2;
 const bool retained=scenario==4||scenario==5||scenario==6||scenario==10;
 assert(model.conversion_writes==1&&model.clear_writes==1&&model.cleanup_writes==1);
 if(success){
  assert(result==0&&r.converted&&r.quiescent&&r.raw==0x8234&&!r.error);
  assert(model.pauses_us==settle_us&&fixture_logs.empty());
 }else {
  assert(result==-1&&!r.converted&&!r.raw&&r.error==(scenario==6?EACCES:EIO));
  assert(adc.first_failure.valid&&adc.first_failure.error==r.error);
  if(scenario==9)assert(adc.first_failure.reg==0xe5&&adc.first_failure.status==9);
  const auto first=adc.first_failure;
  if(retained){
   assert(!r.quiescent&&adc.touched&&adc.uncertain&&live_maps()==5);
   const auto writes=model.events.size();NpAdcNativeReading next={};
   assert(np_adc_native_begin(0,&next)==-1&&next.error==EBUSY&&model.events.size()==writes);
   assert(np_adc_native_stop()!=0&&live_maps()==5);
  }else assert(r.quiescent&&!adc.touched&&!adc.uncertain);
  assert(!memcmp(&first,&adc.first_failure,sizeof(first)));
 }
 assert(model.conversion_writes==1&&model.clear_writes==1&&model.cleanup_writes==1);
 if(!retained)assert(np_adc_native_stop()==0&&!live_maps());
 printf("PASS cleanupWait051 case%u error=%d quiet=%u wait=%u conversions=%u clear=%u cleanup=%u\n",
  scenario,r.error,r.quiescent,model.pauses_us,model.conversion_writes,model.clear_writes,model.cleanup_writes);
 dispose_fixture();return 0;
}
