/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaGaugeBus.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint8_t bank[256];
static unsigned scenario,writes,opens,closes,now_ms,last_feed;
static int acquire(void *p){(void)p;return scenario==5?EACCES:0;}
static void release(void *p,int quiet){(void)p;assert(quiet);}
int np_gpi_open(NpGpi *g,uint64_t base,uint32_t size,uint32_t ee,uint32_t id,uint32_t se,uint32_t protocol){
 assert(base==0xa00000&&size==0x60000&&ee==0x10000&&id==1&&se==5&&protocol==3);
 g->open=g->owned=1;++opens;return 0;
}
int np_gpi_close(NpGpi *g){g->open=g->owned=0;++closes;return 0;}
int np_gpi_i2c(NpGpi *g,const PgpiI2cClock *c,uint8_t addr,const uint8_t *w,unsigned nw,uint8_t *out,unsigned nr){
 (void)c;assert(g->open&&addr==0x6e&&nw>=1);
 if(nr){
  assert(nw==1&&w[0]+nr<=256);
  if(scenario==6&&w[0]==0x0d)return EIO;
  if(scenario==8&&writes&&w[0]==0x0d)return EIO;
  memcpy(out,bank+w[0],nr);return 0;
 }
 assert(nw==2&&w[0]==0x0d&&w[1]==0xec);++writes;
 if(scenario==7)return EIO;
 if(scenario==9)return 0;
 bank[0x0d]=w[1];last_feed=now_ms;return 0;
}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],0,10);assert(scenario<11);
 NpGaugeBus b={0};b.acquire=acquire;b.release=release;b.gpii=1;
 b.clock=(PgpiI2cClock){2,12,11,22,0};
 b.pump_registers_owned=b.pump_initialized=b.pump_adc_owned=b.pump_watchdog_owned=1;
 b.pump_watchdog_before=0xe8;b.pump_watchdog_expected=0xec;
 const uint8_t controls[22]={10,0xff,10,10,0x1d,19,0x10,0x64,1,2,0x80,0x48,0xec,0,0x80,0xff,0,0,0,0,0x88,0};
 memcpy(bank+1,controls,22);bank[0x6e]=0x85;b.pump_enable_owned=1;b.pump_mode_owned=0x1ff;
 const uint8_t regs[9]={1,3,4,5,6,7,8,9,14};for(unsigned i=0;i<9;++i)b.pump_mode_expected[i]=bank[regs[i]];

 if(scenario==1)bank[0x0b]=0;
 if(scenario==2)bank[0x0d]=0x2c;
 if(scenario==3)bank[0x15]=8;
 if(scenario==4)bank[0x13]=0x10;
 if(scenario==9)bank[0x0d]=0xec;
 if(scenario==10)b.pump_watchdog_restore_attempted=1;
 uint8_t observed=0,attempted=0;
 int result=np_pump_bus_watchdog_feed(&b,&observed,&attempted);
 if(!scenario){
  assert(!result&&attempted&&observed==0xec&&writes==1&&!b.pump_watchdog_feed_failed);
  for(unsigned i=1;i<=20;++i){
   now_ms=i*1000;assert(now_ms-last_feed<5000);
   assert(!np_pump_bus_watchdog_feed(&b,&observed,&attempted));
   assert(bank[0x15]==0x88&&!bank[0x13]&&bank[0x0b]==0x80);
  }
  assert(writes==21&&bank[0x0d]==0xec);
  now_ms+=5000;bank[0x15]&=(uint8_t)~0x80u;bank[0x13]|=0x10;
  assert(np_pump_bus_watchdog_feed(&b,&observed,&attempted)==EIO&&!attempted&&writes==21);
 }else if(scenario==9){
  /* Same readback cannot prove a timeout was extended. That is the real
   * device trial's responsibility; this fake bank only proves exact writes. */
  assert(!result&&attempted&&observed==0xec&&writes==1);
 }else{
  assert(result&&writes==(scenario==7||scenario==8?1u:0u));
  const unsigned prior=writes;
  assert(np_pump_bus_watchdog_feed(&b,&observed,&attempted)==EACCES&&!attempted&&writes==prior);
 }
 assert(opens==closes&&bank[0x0b]==(scenario==1?0:0x80));
 printf("PASS pumpFeed057 case%u exactwrites=%u ADC=%02x fault=%02x sticky=%u\n",scenario,writes,bank[0x15],bank[0x13],b.pump_watchdog_feed_failed);
}
