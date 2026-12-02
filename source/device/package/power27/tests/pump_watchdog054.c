/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaGaugeBus.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint8_t bank[256];
static unsigned scenario,writes,open_count,close_count,wd_writes,readback_fail;
static int acquire(void *p){(void)p;return scenario==5?EACCES:0;}
static void release(void *p,int quiet){(void)p;assert(quiet);}
int np_gpi_open(NpGpi *g,uint64_t base,uint32_t size,uint32_t ee,uint32_t id,uint32_t se,uint32_t protocol){
 assert(base==0xa00000&&size==0x60000&&ee==0x10000&&id==1&&se==5&&protocol==3);
 g->open=g->owned=1;++open_count;return 0;
}
int np_gpi_close(NpGpi *g){g->open=g->owned=0;++close_count;return 0;}
int np_gpi_i2c(NpGpi *g,const PgpiI2cClock *c,uint8_t addr,const uint8_t *w,unsigned nw,uint8_t *out,unsigned nr){
 (void)c;assert(g->open&&addr==0x6e);
 if(nr){
  assert(nw==1&&w[0]+nr<=256);
  if(w[0]==0x0d&&readback_fail){readback_fail=0;return EIO;}
  memcpy(out,bank+w[0],nr);return 0;
 }
 assert(nw==2&&w[0]==0x0d);++writes;++wd_writes;
 if(scenario==6&&wd_writes==1)return EIO;
 if(scenario==7&&wd_writes==1)return 0;
 if(scenario==11&&wd_writes==2)return EIO;
 bank[0x0d]=w[1];
 if((scenario==8&&wd_writes==1)||(scenario==12&&wd_writes==2))readback_fail=1;
 return 0;
}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],0,10);assert(scenario<14);
 NpGaugeBus b={0};b.acquire=acquire;b.release=release;b.gpii=1;
 b.clock=(PgpiI2cClock){2,12,11,22,0};b.pump_registers_owned=b.pump_initialized=b.pump_adc_owned=1;
 bank[0x6e]=0x85;bank[0x0d]=0xe8; /* preserve soft-start and both upper bits */
 if(scenario==2)bank[0x0b]=0x80;
 if(scenario==3)bank[0x6e]=0x41;
 if(scenario==4)bank[0x0d]|=3;
 uint8_t observed=0,attempted=0;
 int result=np_pump_bus_watchdog(&b,scenario==1?5000:scenario==13?0:1000,&observed,&attempted);
 if(scenario==2||scenario==3||scenario==4||scenario==5||scenario==13){
  assert(result&& !attempted&&!writes&&!b.pump_watchdog_owned);
 }else {
  assert(attempted&&writes==1&&b.pump_watchdog_owned);
  const unsigned old=writes;
  const uint8_t initial_observed=observed;
  assert(np_pump_bus_watchdog(&b,1000,&observed,&attempted)==EACCES&&!attempted&&writes==old);
  if(scenario==6||scenario==7||scenario==8)assert(result==EIO);
  else assert(!result&&initial_observed==(scenario==1?0xec:0xeb));
  if(scenario==9)bank[0x0d]^=8;
  if(scenario==10)bank[0x0a]=2;
  int restored=np_pump_bus_watchdog_restore(&b);
  if(scenario==9||scenario==10){assert(restored&&writes==old&&b.pump_watchdog_owned);}
  else if(scenario==11){
   assert(restored==EIO&&writes==2&&b.pump_watchdog_owned);
   assert(np_pump_bus_watchdog_restore(&b)==EIO&&writes==2);
  }else if(scenario==12){
   assert(restored==EIO&&writes==2&&b.pump_watchdog_owned);
   assert(!np_pump_bus_watchdog_restore(&b)&&writes==2&&!b.pump_watchdog_owned);
  }else {assert(!restored&&!b.pump_watchdog_owned&&bank[0x0d]==0xe8);}
 }
 assert(open_count==close_count);
 printf("PASS watchdog054 case%u writes=%u owned=%u exact0d=%02x\n",scenario,writes,b.pump_watchdog_owned,bank[0x0d]);
}
