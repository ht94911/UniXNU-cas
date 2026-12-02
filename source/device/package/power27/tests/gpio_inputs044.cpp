// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse043's real Native/SPMI/ADC fixture; its original main is not executed.
#define NP_ADC_BOARD_MAIN original_board_cases_not_executed
#include "board_adc043.cpp"
#undef NP_ADC_BOARD_MAIN

namespace {
Channel gpio_writer[3];
unsigned gpio_owners[3]={},gpio_writes[3]={};
uint8_t original_gpio[3]={};
unsigned gpio_input_case;
bool lose_gpio_owner;
int gpio_writer_index(uint64_t pa,unsigned offset) {
 for(unsigned i=0;i<3;++i)if(pa==writer_pa+0x200u*gpio_apid[i]+offset)return (int)i;
 return -1;
}
int input_read(void *context,uint64_t pa,uint32_t *out) {
 for(unsigned i=0;i<3;++i){
  if(pa==owner_pa+4*gpio_apid[i]){*out=lose_gpio_owner?1:gpio_owners[i];return 0;}
  if(pa==writer_pa+0x200u*gpio_apid[i]+8){*out=gpio_writer[i].status;return 0;}
 }
 return board_read(context,pa,out);
}
int input_write(void *context,uint64_t pa,uint32_t value) {
 int index=gpio_writer_index(pa,0x10);
 if(index>=0){gpio_writer[index].words[0]=value;model.events.push_back({'w',pa,value,0});return 0;}
 index=gpio_writer_index(pa,0);
 if(index<0){
  const int error=board_write(context,pa,value);
  if(gpio_input_case==9&&pa==writer_pa&&(uint8_t)(value>>4)==0xe5&&!model.regs[0][0x50])lose_gpio_owner=true;
  return error;
 }
 assert((uint8_t)(value>>4)==0x46&&(value&7)==0);
 const auto byte=(uint8_t)gpio_writer[index].words[0];
 assert(byte==original_gpio[index]||byte==(uint8_t)(original_gpio[index]&~0x80));
 assert(gpio_owners[index]==0&&!lose_gpio_owner);
 ++gpio_writes[index];
 const bool restoring=byte==original_gpio[index];
 const bool dropped=restoring&&((gpio_writes[index]==2&&(gpio_input_case==5||gpio_input_case==6||gpio_input_case==7))||
                               (gpio_writes[index]==3&&gpio_input_case==7));
 if(!dropped||gpio_input_case==6)gpio_enable[index]=byte;
 gpio_writer[index].status=dropped?9:1;
 model.events.push_back({'w',pa,value,0});return 0;
}
}

int main(int argc,char **argv) {
 assert(argc==2);gpio_input_case=(unsigned)strtoul(argv[1],nullptr,10);assert(gpio_input_case<10);
 initialize_board();spmi.io.read32=input_read;spmi.io.write32=input_write;
 const unsigned channel=gpio_input_case==0||gpio_input_case==4||gpio_input_case==6?2:gpio_input_case==2?3:7;
 const unsigned index=channel==2?2:channel==3?0:1;
 gpio_enable[index]=original_gpio[index]=gpio_input_case==2||gpio_input_case==4?0x28:0xa8;
 if(gpio_input_case==2||gpio_input_case==3||gpio_input_case==4)gpio_owners[index]=1;
 if(gpio_input_case==8)arm(1,0x46,5);
 NpAdcNativeReading reading={};int result=np_adc_native_begin(channel,&reading);
 if(gpio_input_case==3||gpio_input_case==8){
  assert(result==-1&&reading.error==EACCES&&reading.quiescent&&!reading.converted);
  assert(!gpio_writes[index]&&!model.conversion_writes&&!spmi.qtm_owned);
 } else {
  assert(result==1&&gpio_enable[index]==(uint8_t)(original_gpio[index]&~0x80));
  fixture_ms+=50;model.regs[0][0x4a]=1;result=np_adc_native_poll(&reading);
  if(gpio_input_case>=5){
   assert(result==-1&&reading.error==(gpio_input_case==9?EACCES:EIO)&&!reading.converted);
   assert(adc.first_failure.valid&&adc.first_failure.error==reading.error);
   assert(adc.first_failure.channel==channel);
   if(gpio_input_case==5||gpio_input_case==6){
    assert(reading.quiescent&&!spmi.qtm_owned&&gpio_enable[index]==original_gpio[index]);
    assert(gpio_writes[index]==(gpio_input_case==5?3u:2u));
   } else assert(!reading.quiescent&&spmi.qtm_owned&&gpio_enable[index]!=(uint8_t)original_gpio[index]);
  } else {
   assert(result==0&&reading.converted&&reading.quiescent&&gpio_enable[index]==original_gpio[index]);
   assert(gpio_writes[index]==(gpio_input_case==2||gpio_input_case==4?0u:2u));
  }
  assert(model.conversion_writes==1&&model.clear_writes==1&&model.cleanup_writes==1);
 }
 if(gpio_input_case==7||gpio_input_case==9){
  const auto writes=gpio_writes[index];assert(np_adc_native_stop()!=0&&gpio_writes[index]==writes);
 } else assert(np_adc_native_stop()==0&&!live_maps()&&!bus1_mapping.va&&!bus1_writer_mapping.va);
 printf("PASS gpio044 case=%u channel=%u errno=%d quiet=%u writes=%u original=%02x final=%02x owner=%u\n",
        gpio_input_case,channel,reading.error,(unsigned)reading.quiescent,gpio_writes[index],original_gpio[index],gpio_enable[index],gpio_owners[index]);
 if(bus1_mapping.va){free(reinterpret_cast<void *>(bus1_mapping.va));bus1_mapping={};}
 if(bus1_writer_mapping.va){free(reinterpret_cast<void *>(bus1_writer_mapping.va));bus1_writer_mapping={};}
 dispose_fixture();return 0;
}
