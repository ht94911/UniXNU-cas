/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Exercise actual bus feed/stop/exit functions, including consumed flags. */
#include "NezhaGaugeBus.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint8_t bank[256];
static unsigned scenario,writes,disable_writes,adc_writes,reads,opens,closes;
static int acquire(void *p){(void)p;return 0;}
static void release(void *p,int quiet){(void)p;assert(quiet);}
int np_gpi_open(NpGpi *g,uint64_t base,uint32_t size,uint32_t ee,uint32_t id,uint32_t se,uint32_t protocol){
 assert(base==0xa00000&&size==0x60000&&ee==0x10000&&id==1&&se==5&&protocol==3);
 g->open=g->owned=1;++opens;return 0;
}
int np_gpi_close(NpGpi *g){g->open=g->owned=0;++closes;return 0;}
int np_gpi_i2c(NpGpi *g,const PgpiI2cClock *c,uint8_t addr,const uint8_t *w,unsigned nw,uint8_t *out,unsigned nr){
 (void)c;assert(g->open&&addr==0x6e&&nw>=1);
 if(nr){assert(nw==1&&w[0]+nr<=256);++reads;
  if(scenario==6&&w[0]==0x0d)return EIO;
  memcpy(out,bank+w[0],nr);
  if(scenario==3&&w[0]==0x0a)bank[0x0a]=2;
  if(w[0]==1&&nr==22)bank[0x13]=0; /* consuming fault latch */
  return 0;
 }
 assert(nw==2);++writes;
 if(w[0]==0x0b){++disable_writes;
  if(scenario==8)return EIO;
  bank[0x0b]=w[1];bank[0x0a]&=(uint8_t)~2u;
 }else if(w[0]==0x15){++adc_writes;if(scenario==12)return EIO;bank[0x15]=w[1];}
 else{assert(w[0]==0x0d);if(scenario==7)return EIO;bank[0x0d]=w[1];}
 return 0;
}
static void pause(void *p,uint32_t us){(void)p;(void)us;}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],0,10);assert(scenario<14);
 NpGaugeBus b={0};b.acquire=acquire;b.release=release;b.gpii=1;b.pause_us=pause;
 b.clock=(PgpiI2cClock){2,12,11,22,0};
 b.pump_registers_owned=b.pump_initialized=b.pump_adc_owned=b.pump_watchdog_owned=1;
 b.pump_enable_owned=b.pump_enable_attempted=1;b.pump_mode_owned=0x1ff;
 b.pump_watchdog_before=0x28;b.pump_watchdog_expected=0x2c;
 const uint8_t controls[22]={10,0xff,3,10,0x2d,23,0x10,0x64,1,2,0x80,0x48,0x2c,1,0x80,0xff,0,0,0,0,0x88,0};
 memcpy(bank+1,controls,22);bank[0x6e]=0x85;
 const uint8_t regs[9]={1,3,4,5,6,7,8,9,14};
 for(unsigned i=0;i<9;++i)b.pump_mode_expected[i]=bank[regs[i]];
 if(scenario==1)b.pump_enable_owned=0;
 if(scenario==2)bank[0x01]^=1;
 if(scenario==3)bank[0x0a]=0x81;
 if(scenario==4)bank[0x13]=0x10;
 if(scenario==5)bank[0x15]=8;
 uint8_t observed=0,attempted=0;
 if(scenario<8){
  int error=np_pump_bus_watchdog_feed(&b,&observed,&attempted);
  if(!scenario)assert(!error&&attempted&&writes==1&&observed==0x2c&&!b.pump_watchdog_feed_failed);
  else{assert(error&&writes==(scenario==7?1u:0u));
   unsigned oldreads=reads,oldwrites=writes;
   assert(np_pump_bus_watchdog_feed(&b,&observed,&attempted)==EACCES&&reads==oldreads&&writes==oldwrites);}
 }else if(scenario<10){
  if(scenario==9){bank[0x0b]=0;bank[0x0a]=0;}
  int error=np_pump_bus_disable(&b);
  if(scenario==8){assert(error==EIO&&disable_writes==1&&b.pump_enable_owned);
   assert(np_pump_bus_disable(&b)==EIO&&disable_writes==1);
   bank[0x0b]=0;bank[0x0a]=0;
   assert(!np_pump_bus_disable(&b)&&!b.pump_enable_owned&&disable_writes==1);
  }else assert(!error&&!b.pump_enable_owned&&!disable_writes);
 }else{
  bank[0x0b]=bank[0x0a]=0;b.pump_enable_owned=0;bank[0x15]=8;
  b.pump_watchdog_expired=scenario!=11;
  if(scenario==13)bank[0x16]=0x80;
  int error=np_pump_bus_prepare_exit(&b);
  if(scenario==10)assert(!error&&adc_writes==1&&bank[0x15]==0x88&&!b.pump_watchdog_owned);
  else{assert(error&&adc_writes==(scenario==12?1u:0u));
   unsigned oldwrites=writes;assert(np_pump_bus_prepare_exit(&b)&&writes==oldwrites);}
 }
 assert(opens==closes);
 printf("PASS pumpRunning063 case%u writes%u disable%u ADC%u\n",scenario,writes,disable_writes,adc_writes);
}
