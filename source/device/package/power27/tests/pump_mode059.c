/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaGaugeBus.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint8_t bank[256],initial[256];
static unsigned scenario,writes,opens,closes,fail_write,fail_readback;
static uint8_t write_regs[80];
static int acquire(void *p){(void)p;return 0;}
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
  if(fail_readback==writes&&writes){fail_readback=0;return EIO;}
  memcpy(out,bank+w[0],nr);return 0;
 }
 assert(nw==2&&w[0]!=0x0b&&w[0]!=0x0d&&w[0]!=0x15&&w[0]!=0x16&&w[0]!=0x6c&&w[0]!=0x6d);
 assert(writes<sizeof(write_regs));write_regs[writes++]=w[0];
 if(fail_write==writes)return EIO;
 bank[w[0]]=w[1];return 0;
}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],0,10);assert(scenario<8);
 NpGaugeBus b={0};b.acquire=acquire;b.release=release;b.gpii=1;
 b.clock=(PgpiI2cClock){2,12,11,22,0};b.pump_registers_owned=b.pump_initialized=b.pump_adc_owned=1;
 const uint8_t before[22]={0,0xff,0x0f,3,0x25,8,0x10,0x63,1,0x20,0,0x48,0x28,0,0x80,0xff,0,0,0,0,0x88,0};
 memcpy(bank+1,before,22);bank[0x6e]=0x85;bank[0x19]=3;bank[0x1a]=0x20;bank[0x6c]=0xff;bank[0x6d]=0xff;
 memcpy(initial,bank,256);
 if(scenario==1)bank[0x0b]=0x80;
 if(scenario==2){bank[0x19]=6;bank[0x1a]=0;}
 if(scenario==3)fail_write=12;
 if(scenario==4)fail_readback=15;
 if(scenario==7)bank[0x13]=0x10;
 NpPumpModeReading out;int result=np_pump_bus_mode1(&b,&out);
 if(scenario==1||scenario==2||scenario==7){assert(result&&!writes&&!b.pump_mode_attempted&&!b.pump_mode_owned);return 0;}
 if(scenario==3||scenario==4){
  assert(result==EIO&&b.pump_mode_attempted&&b.pump_mode_owned);
  assert(np_pump_bus_mode1(&b,&out)==EACCES);
 }else{
  assert(!result&&out.valid_before==0x7ff&&out.valid_after==0x7ff&&out.owned==0x1ff&&writes==16);
  const uint8_t registers[16]={1,6,7,7,7,8,9,1,5,3,6,4,5,8,9,0x0e};
  assert(!memcmp(write_regs,registers,16));
  assert(bank[1]==10&&bank[5]==0x2d&&bank[3]==3&&bank[6]==23&&bank[0x0e]==1);
  assert(bank[0x6c]==0xff&&bank[0x6d]==0xff&&bank[0x0b]==0);
  if(scenario==5)bank[5]^=4;
  if(scenario==6)fail_write=writes+2;
 }
 const unsigned before_restore=writes;int restored=np_pump_bus_mode_restore(&b);
 if(scenario==5){assert(restored==EIO&&b.pump_mode_owned);}
 else if(scenario==6){
  assert(restored==EIO&&b.pump_mode_owned);unsigned count=writes;
  assert(np_pump_bus_mode_restore(&b)==EIO&&writes==count);
 }else{
  assert(!restored&&!b.pump_mode_owned&&bank[0x0e]==initial[0x0e]);
  static const uint8_t regs[]={1,3,4,5,6,7,8,9,0x0e,0x6c,0x6d};
  for(unsigned i=0;i<sizeof(regs);++i)assert(bank[regs[i]]==initial[regs[i]]);
 }
 assert(writes>=before_restore&&opens==closes&&!bank[0x0b]);
 printf("PASS pumpMode059 case%u stockwrites=%u restore=%d owned=%x\n",scenario,writes,restored,b.pump_mode_owned);
 return 0;
}
