/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaGaugeBus.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint8_t bank[256];
static unsigned scenario,writes,opens,closes,waits;static uint64_t ms;
static int acquire(void *p){(void)p;return 0;}
static void release(void *p,int quiet){(void)p;assert(quiet);}
int np_gpi_open(NpGpi *g,uint64_t base,uint32_t size,uint32_t ee,uint32_t id,uint32_t se,uint32_t protocol){
 assert(base==0xa00000&&size==0x60000&&ee==0x10000&&id==1&&se==5&&protocol==3);
 g->open=g->owned=1;++opens;return 0;
}
int np_gpi_close(NpGpi *g){g->open=g->owned=0;++closes;return 0;}
int np_gpi_i2c(NpGpi *g,const PgpiI2cClock *c,uint8_t addr,const uint8_t *w,unsigned nw,uint8_t *out,unsigned nr){
 (void)c;assert(g->open&&addr==0x6e&&nw>=1);
 if(nr){assert(nw==1&&w[0]+nr<=256);memcpy(out,bank+w[0],nr);
  if((scenario==8||scenario==12)&&w[0]==0x0a)bank[0x0a]&=(uint8_t)~0x81u;
  return 0;}
 assert(nw==2&&w[0]==0x0b);++writes;
 if(scenario==5)return EIO;
 if(scenario!=6&&scenario!=10)bank[0x0b]=w[1];
 if(scenario==9)bank[0x0b]|=8;
 return 0;
}
static void pause(void *p,uint32_t us){(void)p;(void)us;}
static uint64_t now(void *p){(void)p;return ms;}
static void settle(void *p,uint32_t delay){
 (void)p;assert(delay==300&&opens==closes);++waits;ms+=delay;
 if(scenario==10)bank[0x0b]=0x80;
 if(scenario==11)bank[0x13]=0x10;
 if(scenario==12)bank[0x0a]=0x81;
}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],0,10);assert(scenario<13);
 NpGaugeBus b={0};b.acquire=acquire;b.release=release;b.gpii=1;b.pause_us=pause;
 b.auth_wait_ms=settle;b.now_ms=now;
 b.clock=(PgpiI2cClock){2,12,11,22,0};b.pump_registers_owned=b.pump_initialized=b.pump_adc_owned=b.pump_watchdog_owned=1;
 b.pump_mode_owned=0x1ff;b.pump_watchdog_before=0x28;b.pump_watchdog_expected=0x2c;
 const uint8_t controls[22]={10,0xff,10,10,0x1d,19,0x10,0x64,1,0,0,0x48,0x2c,0,0x80,0xff,0,0,0,0,0x88,0};
 memcpy(bank+1,controls,22);bank[0x6e]=0x85;bank[0x6c]=255;bank[0x6d]=255;
 const uint8_t regs[11]={1,3,4,5,6,7,8,9,14,108,109};for(unsigned i=0;i<11;++i)b.pump_mode_expected[i]=bank[regs[i]];
 bank[0x19]=11;bank[0x1a]=0x00; /*17600mV*/
 bank[0x21]=0x0d;bank[0x22]=0x48; /*4250mV ->8800 target*/
 if(scenario==1)bank[0x13]=0x10;
 if(scenario==2)bank[0x0d]=0x28;
 if(scenario==3)bank[0x01]^=1;
 if(scenario==4)bank[0x19]=4;
 if(scenario==7)b.pump_mode_owned=0;
 if(scenario==8)bank[0x0a]=0x81;
 NpPump p;int r=np_pump_bus_enable_forward(&b,0,17600,&p);
 if(!scenario||scenario==9||scenario==10){
  assert(!r&&writes==1&&p.enable&&b.pump_enable_owned&&waits==1&&p.enable_settle_ms==300);
  if(scenario==9)assert(p.enable_immediate_raw==0x88&&p.enable_settled_raw==0x88);
  if(scenario==10)assert(p.enable_immediate_raw==0&&p.enable_settled_raw==0x80);
 }
 else if(scenario==5||scenario==6){assert(r==EIO&&writes==1&&b.pump_enable_owned&&b.pump_enable_attempted);}
 else if(scenario==11||scenario==12){assert(r==EIO&&writes==1&&waits==1&&p.enable_settled_valid&&p.protection.faults);
  if(scenario==12)assert(p.enable_first_status==0x81&&p.control[9]==0);}
 else assert(r&&!writes&&!b.pump_enable_attempted);
 if(b.pump_enable_attempted){unsigned n=writes;assert(np_pump_bus_enable_forward(&b,0,17600,&p)==EACCES&&writes==n);}
 assert(opens==closes);
 printf("PASS pumpEnableForward4 case%u writes=%u result=%d owned=%u waits=%u raw=%x/%x faults=%x\n",scenario,writes,r,b.pump_enable_owned,waits,p.enable_immediate_raw,p.enable_settled_raw,p.protection.faults);
}
