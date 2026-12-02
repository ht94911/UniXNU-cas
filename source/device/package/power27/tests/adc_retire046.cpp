// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real Native/SPMI/Gen4 calls, using040's existing MMIO fixture.
#define main old_adc_cases_not_executed
#include "adc_failure040.cpp"
#undef main
namespace {
unsigned retire_case,notify_calls,config_calls,peripheral_calls;
bool late_notification,lose_owner;
int retire_read(void *context,uint64_t pa,uint32_t *out){
 if(lose_owner&&pa==owner_pa){*out=1;return 0;}
 return fixture_read(context,pa,out);
}
int retire_write(void *context,uint64_t pa,uint32_t value){
 const bool write=pa==writer_pa;
 const uint8_t reg=(uint8_t)(value>>4);
 if(write&&reg==0x4f){
  ++config_calls;if(config_calls==1&&(retire_case==3||retire_case==4||retire_case==10))arm(2,0x4f,9);
 }
 if(write&&reg==0xe5){
  ++notify_calls;
  if(notify_calls==1&&retire_case&&retire_case!=3&&retire_case!=4&&retire_case!=10)arm(2,0xe5,9);
 }
 if(write&&reg==0x50){++peripheral_calls;if(retire_case==8&&peripheral_calls==1)arm(2,0x50,9);}
 const int result=fixture_write(context,pa,value);
 if(write&&reg==0x4f&&config_calls==1){
  if(retire_case==3)memcpy(model.regs[0]+0x4f,adc.before_config,7);
  if(retire_case==10){model.regs[0][0x54]^=1;model.regs[0][0x4a]=1;}
 }
 if(write&&reg==0xe5&&notify_calls==1&&retire_case&&retire_case!=3&&retire_case!=4&&retire_case!=10){
  if(retire_case==2)model.regs[0][0x4a]=1;
  else {--model.conversion_writes;late_notification=true;model.regs[0][0x4a]=0;}
  if(retire_case==5)model.regs[0][0x54]^=1;
  if(retire_case==6)arm(1,0x4f,5);
  if(retire_case==7)lose_owner=true;
 }
 if(write&&reg==0xe5&&!model.regs[0][0x50]){
  late_notification=false;
  if(retire_case==9)model.regs[0][0x54]^=1;
 }
 return result;
}
}
int main(int argc,char **argv){
 assert(argc==2);const unsigned original=(unsigned)strtoul(argv[1],nullptr,10);assert(original<11);retire_case=original;
 initialize_fixture();spmi.io.read32=retire_read;spmi.io.write32=retire_write;NpAdcNativeReading r={};
 const int begun=np_adc_native_begin(0,&r);
 if(!retire_case){
  assert(begun==1);fixture_ms+=50;model.regs[0][0x4a]=1;
  assert(np_adc_native_poll(&r)==0&&r.converted&&r.quiescent);
 }else {
  assert(begun==-1&&r.error==EIO&&!r.converted&&!r.raw);
  const auto first=adc.first_failure;
  assert(first.valid&&first.error==EIO&&first.status==9&&first.reg==(retire_case==3||retire_case==4||retire_case==10?0x4f:0xe5));
  const bool recovered=retire_case<=4||retire_case==8;
  if(recovered){
   assert(r.quiescent&&!adc.touched&&!adc.uncertain&&!late_notification&&!model.regs[0][0x50]);
   assert(model.clear_writes==(retire_case==3?0u:1u)&&model.cleanup_writes==(retire_case==3?0u:1u));
   assert(model.conversion_writes==(retire_case==2?1u:0u));
   assert(memcmp(&first,&adc.first_failure,sizeof(first))==0);
   const auto conversions=model.conversion_writes;retire_case=0;fixture_ms+=1000;
   assert(np_adc_native_begin(0,&r)==1);fixture_ms+=50;model.regs[0][0x4a]=1;
   assert(np_adc_native_poll(&r)==0&&r.converted&&r.quiescent&&!adc.first_failure.valid);
   assert(model.conversion_writes==conversions+1);
  }else {
   assert(!r.quiescent&&adc.touched&&adc.uncertain);
   const auto writes=notify_calls;NpAdcNativeReading next={};
   assert(np_adc_native_begin(0,&next)==-1&&next.error==EBUSY&&!next.quiescent);
   assert(notify_calls==writes);
   if(original==6){
    // Only the first config read failed. Stop can observe it now and perform
    // the still-unattempted cleanup once; it never repeats the conversion.
    assert(np_adc_native_stop()==0&&notify_calls==writes+1&&!late_notification&&!live_maps());
   }else assert(np_adc_native_stop()!=0&&notify_calls==writes);
   assert(memcmp(&first,&adc.first_failure,sizeof(first))==0);
   if(original==5||original==7||original==10)assert(!model.clear_writes&&!model.cleanup_writes);
  }
 }
 if(original==0||original<=4||original==8)assert(np_adc_native_stop()==0&&!live_maps());
 printf("PASS ADC retirement046 case%u conversions%u cleanup%u notify%u\n",original,model.conversion_writes,model.cleanup_writes,notify_calls);
 dispose_fixture();return 0;
}
