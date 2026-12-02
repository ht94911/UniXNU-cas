/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaAdcSpmiV8.h"
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/errno.h>
#define CORE UINT64_C(0xc400000)
#define MAP UINT64_C(0xc403000)
#define OWNER UINT64_C(0xc42a000)
#define OBS UINT64_C(0xc4c0000)
#define WR UINT64_C(0xc900000)
static uint32_t map[4096],owner[4096],bus1_count=2048;
static unsigned map_reads,owner_reads,commands,last_channel;
static int map_error,owner_error;
_Static_assert(sizeof(NpAdcSpmiV8)==88,"private cache layout");
_Static_assert(offsetof(NpAdcSpmiV8,last_transfer)==56,"existing transfer offset");
static int rd(void *v,uint64_t pa,uint32_t *out) {
 (void)v;
 if(pa==CORE)*out=0x80000001;
 else if(pa==CORE+4)*out=2048;
 else if(pa==CORE+8)*out=bus1_count;
 else if(pa>=MAP&&pa<MAP+sizeof(map)){
  ++map_reads;if(map_error)return -EACCES;*out=map[(pa-MAP)/4];
 } else if(pa>=OWNER&&pa<OWNER+sizeof(owner)){
  ++owner_reads;if(owner_error)return -EACCES;*out=owner[(pa-OWNER)/4];
 } else if(pa>=OBS&&pa<OBS+0x20*4096){
  unsigned off=(unsigned)((pa-OBS)%0x20);assert(off==8||off==0x18||off==0x1c);
  *out=off==8?1:0xb9;
 } else if(pa>=WR&&pa<WR+0x200*4096){assert((pa-WR)%0x200==8);*out=1;}
 else assert(0&&"out-of-scope read");
 return 0;
}
static int wr(void *v,uint64_t pa,uint32_t value) {
 (void)v;(void)value;
 if(pa>=OBS&&pa<OBS+0x20*4096){assert((pa-OBS)%0x20==0);last_channel=(unsigned)((pa-OBS)/0x20);++commands;}
 else if(pa>=WR&&pa<WR+0x200*4096){
  unsigned off=(unsigned)((pa-WR)%0x200);assert(off==0||off==0x10||off==0x14);
  if(!off){last_channel=(unsigned)((pa-WR)/0x200);++commands;}
 } else assert(0&&"out-of-scope write");
 return 0;
}
static void pause_us(void *v,unsigned us){(void)v;(void)us;assert(0&&"status already done");}
int main(int argc,char **argv) {
 assert(argc==2);unsigned test=(unsigned)strtoul(argv[1],NULL,10);assert(test<11);
 const uint16_t ppids[]={0x90,0x91,0x189,0x190,0x193,0x2793};
 const unsigned channels[]={700,701,702,703,704,2500};
 for(unsigned i=0;i<6;++i)map[channels[i]]=ppids[i]&0x1fff;
 map[705]=0x793; /* same local PPID on the wrong bus */
 NpAdcSpmiV8 s;const NpAdcSpmiOps io={NULL,rd,wr,pause_us};assert(!np_adc_spmi_v8_init(&s,&io));
 uint8_t byte=0;
 for(unsigned i=0;i<6;++i){assert(!np_adc_spmi_v8_read(&s,ppids[i],i<2?0x4a:0x46,&byte,1));assert(last_channel==channels[i]);}
 const unsigned initial_map_reads=map_reads,initial_commands=commands;
 if(test==0){
  for(unsigned n=0;n<100;++n)for(unsigned i=0;i<6;++i){
   assert(!np_adc_spmi_v8_read(&s,ppids[i],i<2?0x4a:0x46,&byte,1)&&last_channel==channels[i]);
  }
  assert(map_reads-initial_map_reads==600&&commands-initial_commands==600);
 } else if(test==1){
  owner[700]=1;assert(!np_adc_spmi_v8_owns(&s));byte=1;
  assert(np_adc_spmi_v8_write(&s,0x90,0x4b,&byte,1)==-EACCES&&commands==initial_commands);
 } else if(test==2){
  map[700]=0;assert(np_adc_spmi_v8_read(&s,0x90,0x4a,&byte,1)==-ENODEV&&commands==initial_commands);
 } else if(test==3){
  map[700]=0;map[710]=0x90;assert(!np_adc_spmi_v8_read(&s,0x90,0x4a,&byte,1)&&last_channel==710);
 } else if(test==4){
  owner[700]=1;map[710]=0x90;byte=1;
  assert(!np_adc_spmi_v8_write(&s,0x90,0x4b,&byte,1)&&last_channel==710);
 } else if(test==5){
  bus1_count=100;assert(np_adc_spmi_v8_read(&s,0x2793,0x46,&byte,1)==-ENODEV&&commands==initial_commands);
 } else if(test==6||test==7){
  map_error=test==6;owner_error=test==7;
  assert(np_adc_spmi_v8_read(&s,0x90,0x4a,&byte,1)==-EACCES&&commands==initial_commands);
 } else if(test==8){
  owner[2500]=1;assert(np_adc_spmi_v8_gpio_prepare(&s,0x2793)==-EACCES);
  assert(commands==initial_commands+1&&!s.qtm_owned);
 } else if(test==9){
  map[700]=0;map[720]=0x90;assert(!np_adc_spmi_v8_init(&s,&io));
  assert(!np_adc_spmi_v8_read(&s,0x90,0x4a,&byte,1)&&last_channel==720);
 } else {
  assert(np_adc_spmi_v8_read(&s,0x793,0x46,&byte,1)==-EINVAL&&commands==initial_commands);
 }
 printf("PASS cache045 case=%u warm_map_reads=%u later_map_reads=%u commands=%u owner_reads=%u\n",
        test,initial_map_reads,map_reads-initial_map_reads,commands,owner_reads);
 return 0;
}
