// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the actual Native/SPMI/Gen4 stack. Reuse040's MMIO fixture;
// none of its original case main is executed.
#ifndef NP_ADC_NATIVE_SOURCE
#define NP_ADC_NATIVE_SOURCE "../gen4-adc/NezhaAdcNative.cpp"
#endif
#include NP_ADC_NATIVE_SOURCE
#undef NP_ADC_NATIVE_SOURCE
#define NP_ADC_NATIVE_SOURCE "../gen4-adc/NezhaAdcNative.h"
#define ml_io_map_unmappable old_fixture_map
#define ml_io_unmap old_fixture_unmap
#define main old_adc_failure_cases_not_run
#include "adc_failure040.cpp"
#undef main
#undef ml_io_map_unmappable
#undef ml_io_unmap

namespace {
Mapping bus1_mapping={};
Mapping bus1_writer_mapping={};
bool adc_owner=true,bus1_present=true;
unsigned gpio_reads[3]={};
uint8_t gpio_enable[3]={};
Channel gpio_observer[3];
constexpr unsigned gpio_apid[]={2,3,128}; // CPU, wireless, bus1 charger
constexpr uint16_t specifier[]={0x2747,0x014b,0x274d,0x014d,0x0144,0x0146,0x0147,0x014c};
int gpio_index(uint64_t pa,unsigned offset) {
 for(unsigned i=0;i<3;++i)if(pa==observer_pa+0x20u*gpio_apid[i]+offset)return (int)i;
 return -1;
}
int board_read(void *context,uint64_t pa,uint32_t *out) {
 uint32_t value=0;bool handled=true;int index=-1;
 if(pa==core_pa+8)value=128;
 else if(pa==map_pa+8)value=0x193;
 else if(pa==map_pa+12)value=0x190;
 else if(pa==map_pa+16)value=0x793; // Same local PPID on the wrong bus.
 else if(pa>=map_pa+64&&pa<map_pa+4*144)
  value=pa==map_pa+4*128&&bus1_present?0x793:0;
 else if(pa==owner_pa)value=adc_owner?0:1;
 else if((index=gpio_index(pa,8))>=0)value=gpio_observer[index].status;
 else if((index=gpio_index(pa,0x18))>=0)value=gpio_observer[index].words[0];
 else handled=false;
 if(!handled)return fixture_read(context,pa,out);
 *out=value;model.events.push_back({'r',pa,value,0});return 0;
}
int board_write(void *context,uint64_t pa,uint32_t value) {
 const int index=gpio_index(pa,0);
 if(index<0)return fixture_write(context,pa,value);
 const auto reg=(uint8_t)(value>>4);
 assert(reg==0x46&&(value&7)==0&&(value&(1u<<27)));
 ++gpio_reads[index];gpio_observer[index].words[0]=gpio_enable[index];
 gpio_observer[index].status=command_status(1,reg);
 model.events.push_back({'w',pa,value,0});return 0;
}
void initialize_board() {
 initialize_fixture();spmi.io={nullptr,board_read,board_write,fixture_pause};
}
void no_gpio_writes() {
 for(const auto &event:model.events)
  if(event.kind=='w'&&event.address>=writer_pa&&event.address!=writer_pa+0x200&&
     ((event.address-writer_pa)%0x200)==0)
   assert((uint8_t)(event.value>>4)!=0x46);
}
void check_selected(unsigned channel) {
 assert(model.regs[0][0x4f]==(specifier[channel]>>8));
 assert(model.regs[0][0x50]==0x80&&model.regs[0][0x51]==1);
 assert((model.regs[0][0x52]&0x3c)==0x14);
 assert((model.regs[0][0x53]&0x87)==0x80);
 assert(model.regs[0][0x54]==(specifier[channel]&0xff));
 assert((model.regs[0][0x55]&15)==2);
}
void successful(unsigned channel,NpAdcNativeReading &r) {
 const auto conversions=model.conversion_writes,clears=model.clear_writes,cleanups=model.cleanup_writes;
 assert(np_adc_native_begin(channel,&r)==1);check_selected(channel);
 fixture_ms+=10;assert(np_adc_native_poll(&r)==1&&!r.converted&&!r.error);
 assert(model.conversion_writes==conversions+1);
 fixture_ms+=20;model.regs[0][0x4a]=1;
 assert(np_adc_native_poll(&r)==0&&r.converted&&r.quiescent&&!r.error&&r.raw==0x8234);
 assert(model.clear_writes==clears+1&&model.cleanup_writes==cleanups+1);
}
#if NP_ADC_BOARD043
void first_error(unsigned channel,int error,uint16_t ppid=0,uint8_t reg=0) {
 assert(adc.first_failure.valid&&adc.first_failure.call==1&&
        adc.first_failure.channel==channel&&adc.first_failure.error==error);
 if(ppid)assert(adc.first_failure.ppid==ppid&&adc.first_failure.reg==reg);
}
#endif
}
extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t pa,vm_size_t bytes,uint32_t flags) {
 if(pa==writer_pa+0x2000){
  assert(!bus1_writer_mapping.va&&bytes==0x10000);
  auto *data=calloc(1,bytes);assert(data);
  bus1_writer_mapping={reinterpret_cast<uintptr_t>(data),bytes};++map_count;
  return (vm_offset_t)bus1_writer_mapping.va;
 }
 if(pa==observer_pa&&fixture_maps[3].va) {
  assert(!bus1_mapping.va&&bytes==0x2000);
  auto *data=calloc(1,bytes);assert(data);
  bus1_mapping={reinterpret_cast<uintptr_t>(data),bytes};++map_count;
  return (vm_offset_t)bus1_mapping.va;
 }
 const auto va=old_fixture_map(pa,bytes,flags);
 if(pa==core_pa)reinterpret_cast<uint32_t *>(va)[2]=128;
 return va;
}
extern "C" void ml_io_unmap(vm_offset_t va,vm_size_t bytes) {
 if(va==bus1_writer_mapping.va){
  assert(bytes==bus1_writer_mapping.bytes);free(reinterpret_cast<void *>(va));
  bus1_writer_mapping={};++unmap_count;return;
 }
 if(va==bus1_mapping.va) {
  assert(bytes==bus1_mapping.bytes);free(reinterpret_cast<void *>(va));
  bus1_mapping={};++unmap_count;return;
 }
 old_fixture_unmap(va,bytes);
}

#ifndef NP_ADC_BOARD_MAIN
#define NP_ADC_BOARD_MAIN main
#endif
int NP_ADC_BOARD_MAIN(int argc,char **argv) {
 assert(argc==2);const unsigned variant=(unsigned)strtoul(argv[1],nullptr,10);
 initialize_board();NpAdcNativeReading r={};unsigned tested_channel=0;
 if(variant==0) {
  successful(0,r);successful(1,r);assert(map_count==5&&!bus1_mapping.va);
  assert(np_adc_native_stop()==0&&!live_maps());
 }
#if NP_ADC_BOARD043
 else if(variant<=6) {
  tested_channel=variant+1;successful(tested_channel,r);
  assert(map_count==(tested_channel==2?6u:5u));
  if(tested_channel==2)assert(address(observer_pa+0x20*128+0x1c)!=nullptr);
  assert(gpio_reads[0]==(tested_channel==3)&&gpio_reads[1]==(tested_channel==7)&&
         gpio_reads[2]==(tested_channel==2));
  assert(np_adc_native_stop()==0&&!live_maps()&&!bus1_mapping.va);
 } else if(variant==7) {
  for(unsigned channel=2;channel<8;++channel)successful(channel,r);
  assert(map_count==6&&model.conversion_writes==6);
  assert(np_adc_native_stop()==0&&!live_maps()&&!bus1_mapping.va&&unmap_count==6);
 } else if(variant>=8&&variant<=13) {
  const unsigned index=(variant-8)%3;
  tested_channel=index==0?2:index==1?3:7;
  const unsigned gpio=index==0?2:index==1?0:1;
  if(variant<=10)gpio_enable[gpio]=0x80;else arm(1,0x46,5);
  assert(np_adc_native_begin(tested_channel,&r)==-1&&r.error==EACCES&&!r.converted&&r.quiescent);
  first_error(tested_channel,EACCES,tested_channel==2?0x2793:tested_channel==3?0x193:0x190,0x46);
  assert(!model.conversion_writes&&!model.clear_writes&&!model.cleanup_writes);
  assert(np_adc_native_stop()==0&&!bus1_mapping.va&&!live_maps());
 } else if(variant==14) {
  adc_owner=false;tested_channel=6;
  assert(np_adc_native_begin(tested_channel,&r)==-1&&r.error==EACCES&&r.quiescent&&!r.converted);
  first_error(tested_channel,EACCES);assert(!model.conversion_writes);
  assert(np_adc_native_stop()==0&&!live_maps());
 } else if(variant==15) {
  assert(np_adc_native_begin(4,&r)==1);const auto events=model.events.size();
  assert(np_adc_native_begin(5,&r)==-1&&r.error==EBUSY&&!r.quiescent);
  assert(model.events.size()==events&&model.conversion_writes==1&&!adc.first_failure.valid);
  model.regs[0][0x4a]=1;assert(np_adc_native_stop()==0&&model.clear_writes==1&&model.cleanup_writes==1);
 } else if(variant==16) {
  tested_channel=6;assert(np_adc_native_begin(tested_channel,&r)==1);
  fixture_ms+=50;model.regs[0][0x4a]=1;arm(1,0x5c,9);
  assert(np_adc_native_poll(&r)==-1&&r.error==EIO&&!r.converted&&r.quiescent&&!r.raw);
  assert(adc.first_failure.valid&&adc.first_failure.channel==tested_channel&&adc.first_failure.error==EIO);
  assert(model.conversion_writes==1&&model.clear_writes==1&&model.cleanup_writes==1);
  assert(np_adc_native_stop()==0&&!live_maps());
 } else if(variant==17) {
  tested_channel=6;assert(np_adc_native_begin(tested_channel,&r)==1);
  fixture_ms+=50;model.regs[0][0x4a]=1;model.hold_clear_eoc=true;arm(2,0xe5,9);
  assert(np_adc_native_poll(&r)==-1&&r.error==EIO&&!r.converted&&!r.quiescent);
  const auto saved=adc.first_failure;const auto events=model.events.size();
  assert(np_adc_native_begin(4,&r)==-1&&r.error==EBUSY&&model.events.size()==events);
  assert(np_adc_native_stop()==EIO&&live_maps()==5&&model.conversion_writes==1&&model.cleanup_writes==1);
  assert(memcmp(&saved,&adc.first_failure,sizeof(saved))==0);
 } else if(variant==18) {
  tested_channel=5;assert(np_adc_native_begin(tested_channel,&r)==1);fixture_ms+=500;
  assert(np_adc_native_poll(&r)==-1&&r.error==ETIMEDOUT&&!r.converted&&r.quiescent);
  assert(adc.first_failure.error==ETIMEDOUT&&adc.first_failure.channel==tested_channel);
  successful(3,r);assert(model.conversion_writes==2&&model.clear_writes==1&&model.cleanup_writes==1);
  assert(np_adc_native_stop()==0&&!live_maps());
 } else if(variant==19) {
  const auto events=model.events.size();
  assert(np_adc_native_begin(8,&r)==-1&&r.error==EINVAL&&r.quiescent&&!r.converted);
  assert(model.events.size()==events&&!model.conversion_writes);
  assert(np_adc_native_stop()==0&&!live_maps());
 } else if(variant==20) {
  uint8_t config[7]={0x27,0x80,1,0x14,0x80,0x4c,2};
  const auto events=model.events.size();
  assert(np_adc_spmi_v8_write(&spmi,0x90,0x4f,config,7)==-EINVAL);
  const uint8_t zero=0;assert(np_adc_spmi_v8_write(&spmi,0x2793,0x46,&zero,1)==-EINVAL);
  uint8_t raw[2]={};assert(np_adc_spmi_v8_read(&spmi,0x2793,0x47,raw,1)==-EINVAL);
  assert(np_adc_spmi_v8_read(&spmi,0x2793,0x46,raw,2)==-EINVAL);
  assert(model.events.size()==events&&!model.conversion_writes);
  assert(np_adc_native_stop()==0&&!live_maps());
 } else if(variant==21||variant==22) {
  reinterpret_cast<uint32_t *>(windows[0].va)[2]=variant==21?0:8191;
  tested_channel=2;assert(np_adc_native_begin(tested_channel,&r)==-1&&r.error==ENODEV&&r.quiescent&&!r.converted);
  assert(map_count==5&&!bus1_mapping.va&&!gpio_reads[2]&&!model.conversion_writes);
  assert(np_adc_native_stop()==0&&!live_maps());
 } else if(variant==23) {
  bus1_present=false;tested_channel=2;
  assert(np_adc_native_begin(tested_channel,&r)==-1&&r.error==ENODEV&&r.quiescent&&!r.converted);
  assert(!gpio_reads[2]&&!model.conversion_writes&&map_count==6);
  assert(np_adc_native_stop()==0&&!live_maps()&&!bus1_mapping.va);
 } else assert(false);
#else
 else assert(false&&"Frozen042 executes only the necessary new normal comparison");
#endif
 no_gpio_writes();
 printf("{\"case\":%u,\"channel\":%u,\"error\":%d,\"converted\":%u,\"quiescent\":%u,\"gpio_reads\":[%u,%u,%u],\"first_error\":%d,\"bus1_maps\":%u}\n",
  variant,tested_channel,r.error,r.converted,r.quiescent,gpio_reads[0],gpio_reads[1],gpio_reads[2],adc.first_failure.error,map_count==6);
 report(variant);
 if(bus1_mapping.va){free(reinterpret_cast<void *>(bus1_mapping.va));bus1_mapping={};}
 dispose_fixture();return 0;
}
