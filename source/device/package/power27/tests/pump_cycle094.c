/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Use the production bus for two complete mode/watchdog/enable/stop cycles. */
#include "NezhaGaugeBus.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint8_t bank[256],initial[256];
static unsigned scenario,writes,opens,closes,enable_writes,disable_writes;
static unsigned fail_register=256;
static uint64_t clock_ms;
static int acquire(void *p){(void)p;return 0;}
static void release(void *p,int quiet){(void)p;assert(quiet);}
int np_gpi_open(NpGpi *g,uint64_t base,uint32_t bytes,uint32_t ee,uint32_t id,uint32_t se,uint32_t protocol){
 assert(base==0xa00000&&bytes==0x60000&&ee==0x10000&&id==1&&se==5&&protocol==3);
 g->open=g->owned=1;++opens;return 0;
}
int np_gpi_close(NpGpi *g){g->open=g->owned=0;++closes;return 0;}
int np_gpi_i2c(NpGpi *g,const PgpiI2cClock *clock,uint8_t addr,const uint8_t *p,unsigned np,uint8_t *out,unsigned nout){
 (void)clock;assert(g->open&&addr==0x6e&&np>=1);
 if(nout){assert(np==1&&p[0]+nout<=256);memcpy(out,bank+p[0],nout);return 0;}
 assert(np==2&&p[0]!=0x6c&&p[0]!=0x6d);++writes;
 if(p[0]==fail_register)return EIO;
 bank[p[0]]=p[1];
 if(p[0]==0x0b){
  if(p[1]&0x80){++enable_writes;bank[0x0a]|=2;}
  else{++disable_writes;bank[0x0a]&=(uint8_t)~2u;}
 }
 return 0;
}
static void pause(void *p,uint32_t us){(void)p;clock_ms+=us/1000;}
static void wait_ms(void *p,uint32_t ms){(void)p;assert(opens==closes);clock_ms+=ms;}
static uint64_t now(void *p){(void)p;return clock_ms;}
static void voltage(unsigned mv){unsigned raw=mv*100/625;bank[0x19]=(uint8_t)(raw>>8);bank[0x1a]=(uint8_t)raw;}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],0,10);assert(scenario<5);
 NpGaugeBus b={0};b.acquire=acquire;b.release=release;b.pause_us=pause;b.auth_wait_ms=wait_ms;b.now_ms=now;b.gpii=1;
 b.clock=(PgpiI2cClock){2,12,11,22,0};b.pump_registers_owned=b.pump_initialized=b.pump_adc_owned=1;
 const uint8_t before[22]={0,0xff,0x0f,3,0x25,8,0x10,0x63,1,0x20,0,0x48,0x28,1,0x80,0xff,0,0,0,0,0x88,0};
 memcpy(bank+1,before,22);bank[0x6e]=0x85;bank[0x6c]=bank[0x6d]=0xff;
 bank[0x21]=0x0d;bank[0x22]=0x48;voltage(5000);memcpy(initial,bank,256);
 for(unsigned cycle=0;cycle<2;++cycle){
  if(cycle){assert(!b.pump_mode_owned&&!b.pump_watchdog_owned&&!b.pump_enable_owned);
   assert(!b.pump_mode_attempted&&!b.pump_mode_restore_attempted&&!b.pump_enable_attempted&&!b.pump_disable_attempted);}
  NpPumpModeReading mode={0};assert(!np_pump_bus_forward_mode(&b,0,&mode)&&mode.owned==0x1ff);
  if(cycle==0&&scenario==3){
   fail_register=0x05;assert(np_pump_bus_mode_restore(&b)==EIO);
   unsigned saved=writes;assert(np_pump_bus_forward_mode(&b,0,&mode)==EACCES&&writes==saved&&b.pump_mode_owned);
   puts("PASS failed mode restore retains ownership and prohibits new entry");return 0;
  }
  uint8_t observed,attempted;assert(!np_pump_bus_watchdog(&b,5000,&observed,&attempted));
  voltage(17600);NpPump pump={0};assert(!np_pump_bus_enable_forward(&b,0,17600,&pump)&&pump.enable);
  unsigned saved=writes;assert(np_pump_bus_enable_forward(&b,0,17600,&pump)==EACCES&&writes==saved);
  if(cycle==0&&scenario==2){
   fail_register=0x0b;assert(np_pump_bus_disable(&b)==EIO);saved=writes;
   assert(np_pump_bus_disable(&b)==EIO&&writes==saved&&b.pump_enable_attempted&&b.pump_enable_owned);
   puts("PASS failed stop retains its markers and does not replay CHG_EN clear");return 0;
  }
  assert(!np_pump_bus_disable(&b)&&!b.pump_enable_owned);
  if(cycle==0&&scenario==4){
   fail_register=0x0d;assert(np_pump_bus_prepare_exit(&b)==EIO);saved=writes;
   assert(np_pump_bus_prepare_exit(&b)==EIO&&writes==saved&&b.pump_watchdog_owned);
   puts("PASS failed watchdog restore cannot open a new lifetime");return 0;
  }
  assert(!np_pump_bus_prepare_exit(&b)&&!b.pump_watchdog_owned);
  voltage(scenario==1?0:5000);assert(!np_pump_bus_mode_restore(&b)&&!b.pump_mode_owned);
  const uint8_t regs[]={1,3,4,5,6,7,8,9,0x0e,0x6c,0x6d};
  for(unsigned i=0;i<sizeof(regs);++i)assert(bank[regs[i]]==initial[regs[i]]);
  voltage(5000);
 }
 assert(enable_writes==2&&disable_writes==2&&opens==closes);
 printf("PASS two actual SC8585 cycles: %u enable/%u stop, detached=%u, bank restored\n",enable_writes,disable_writes,scenario==1);
 return 0;
}
