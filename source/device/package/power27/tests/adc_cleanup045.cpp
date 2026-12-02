// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real Native/SPMI/ADC calls; reuse the existing040 MMIO model.
#define main original_adc_cases_not_executed
#include "adc_failure040.cpp"
#undef main

namespace {
unsigned cleanup_case,peripheral_attempts,clear_attempts,config_reads;
bool lose_owner,oneshot;
int cleanup_read(void *context,uint64_t pa,uint32_t *out) {
 if(lose_owner&&pa==owner_pa){*out=1;return 0;}
 return fixture_read(context,pa,out);
}
int cleanup_write(void *context,uint64_t pa,uint32_t value) {
 const bool peripheral=pa==writer_pa&&(uint8_t)(value>>4)==0x50;
 const bool clear=pa==writer_pa&&(uint8_t)(value>>4)==0x4b;
 if(clear){++clear_attempts;if(cleanup_case==10&&clear_attempts==1)arm(2,0x4b,9);}
 if(peripheral){
  ++peripheral_attempts;
  if(peripheral_attempts==1&&cleanup_case)arm(2,0x50,cleanup_case==7?3:9);
  if(peripheral_attempts==2&&(cleanup_case==3||cleanup_case==4||cleanup_case==11))
   arm(2,0x50,cleanup_case==11?3:9);
 }
 const bool config=pa==observer_pa&&(uint8_t)(value>>4)==0x4f&&peripheral_attempts&&cleanup_case;
 if(config){
  ++config_reads;
  if(deferredFailure)assert(fixture_logs.empty()); // initial recovery precedes first-failure logging
  if(cleanup_case==5&&config_reads==1)arm(1,0x4f,5);
 }
 const int error=fixture_write(context,pa,value);
 if(oneshot&&pa==writer_pa&&(uint8_t)(value>>4)==0xe5&&model.regs[0][0x50])
  model.regs[0][0x4a]=1;
 if(peripheral&&peripheral_attempts==1&&cleanup_case){
  if(cleanup_case!=2&&cleanup_case!=7&&cleanup_case!=12)model.regs[0][0x50]=0x80;
  if(cleanup_case==6)model.regs[0][0x54]^=1;
  if(cleanup_case==8)lose_owner=true;
  if(cleanup_case==9)model.regs[0][0x50]=0x40;
 }
 if(peripheral&&peripheral_attempts==2&&cleanup_case==3)model.regs[0][0x50]=0x80;
 if(peripheral&&peripheral_attempts==2&&cleanup_case==13)arm(1,0x4f,5);
 return error;
}
void one_conversion() {
 unsigned requests=0;
 for(const auto &e:model.events)
  if(e.kind=='w'&&e.address==writer_pa&&(uint8_t)(e.value>>4)==0xe5)++requests;
 assert(model.conversion_writes==1&&requests==1+model.cleanup_writes);
}
}
int main(int argc,char **argv) {
 assert(argc==2);cleanup_case=(unsigned)strtoul(argv[1],nullptr,10);assert(cleanup_case<14);
 initialize_fixture();spmi.io.read32=cleanup_read;spmi.io.write32=cleanup_write;
 NpAdcNativeReading reading={};int result;
 if(cleanup_case==12){oneshot=true;result=np_adc_native_read(0,&reading);}
 else {begin_pending(reading);result=np_adc_native_poll(&reading);}
 if(cleanup_case==0){
  assert(!result&&reading.converted&&reading.quiescent&&!reading.error);
  assert(peripheral_attempts==1&&!config_reads);
 } else {
  assert((cleanup_case==12?result==EIO:result==-1)&&reading.error==EIO&&!reading.converted&&!reading.raw);
  const auto saved=adc.first_failure;
  assert(saved.valid&&saved.error==EIO&&saved.call==(cleanup_case==12?3:2));
  assert(saved.ppid==0x90&&saved.reg==(cleanup_case==10?0x4b:0x50)&&saved.op==2);
  assert(saved.status_valid&&saved.status==(cleanup_case==7?3u:9u));
  assert(saved.touched&&saved.uncertain&&saved.cleanup_started);
  const bool recovered=cleanup_case==1||cleanup_case==2||cleanup_case==4||cleanup_case==10||cleanup_case==12;
  if(recovered){
   assert(reading.quiescent&&!adc.touched&&!adc.uncertain&&!adc.async_phase);
   assert(peripheral_attempts==(cleanup_case==2||cleanup_case==12?1u:2u));
   assert(model.regs[0][0x50]==0&&model.regs[0][0x4a]==0&&model.cleanup_writes==1);
   assert(!adc.conversions);one_conversion();
   assert(memcmp(&saved,&adc.first_failure,sizeof(saved))==0);
   oneshot=false;cleanup_case=0;fixture_ms+=1000;
   assert(np_adc_native_begin(0,&reading)==1);fixture_ms+=50;model.regs[0][0x4a]=1;
   assert(np_adc_native_poll(&reading)==0&&reading.converted&&reading.quiescent&&!adc.first_failure.valid);
   assert(model.conversion_writes==2);
   assert(np_adc_native_stop()==0&&!live_maps());
  } else {
   assert(!reading.quiescent&&adc.touched&&adc.uncertain&&adc.cleanup_started);
   assert(!model.cleanup_writes&&model.conversion_writes==1);
   assert(peripheral_attempts==((cleanup_case==3||cleanup_case==11||cleanup_case==13)?2u:1u));
   const auto before=model.events.size();NpAdcNativeReading blocked={};
   assert(np_adc_native_begin(0,&blocked)==-1&&blocked.error==EBUSY&&!blocked.quiescent);
   assert(model.events.size()==before&&memcmp(&saved,&adc.first_failure,sizeof(saved))==0);
   const auto writes=peripheral_attempts;assert(np_adc_native_stop()!=0&&peripheral_attempts==writes);
  }
 }
 printf("PASS cleanup045 case=%u clears=%u peripheral=%u config_reads=%u conversions=%u cleanup=%u\n",
        (unsigned)strtoul(argv[1],nullptr,10),clear_attempts,peripheral_attempts,config_reads,model.conversion_writes,model.cleanup_writes);
 dispose_fixture();return 0;
}
