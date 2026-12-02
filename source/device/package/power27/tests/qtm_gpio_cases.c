/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Execute the actual v8 helper; this model is not a GPIO hardware proof. */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "../gen4-adc/NezhaAdcSpmiV8.h"
#define CORE 0xc400000ull
#define MAP 0xc403000ull
#define OWNER 0xc42a000ull
#define OBS (0xc4c0000ull+0x20u)
#define WR (0xc900000ull+0x200u)
static unsigned gpio=0x84,owner,commands,mode,delayed,read_denied,suppress_restore;
static uint32_t fifo,status=1;
static int rd(void *v,uint64_t p,uint32_t *out)
{
 (void)v;
 if(p==CORE)*out=0x80000001;
 else if(p==CORE+4)*out=2;
 else if(p==MAP)*out=0x90;
 else if(p==MAP+4)*out=0x189;
 else if(p==OWNER)*out=0;
 else if(p==OWNER+4)*out=owner;
 else if(p==OBS+8)*out=read_denied?5:1;
 else if(p==OBS+0x18)*out=gpio;
 else if(p==WR+8)*out=status;
 else assert(!"Unexpected read outside GPIO2 transport");
 return 0;
}
static int wr(void *v,uint64_t p,uint32_t value)
{
 (void)v;
 if(p==OBS)assert(value==((1u<<27)|(0x46u<<4)));
 else if(p==WR+0x10)fifo=value;
 else if(p==WR){
  assert(value==(0x46u<<4));++commands;
  assert(fifo==4||fifo==0x84);
  if((mode==4&&commands==1)||(mode==5&&commands==2)) {status=0;delayed=1;}
  else if(suppress_restore&&commands==2)status=9;
  else {gpio=fifo;status=1;}
 }else assert(!"Unexpected write outside GPIO2 EN_CTL");
 return 0;
}
static void pause_us(void *v,unsigned us){(void)v;assert(us==1);}
int main(int argc,char **argv)
{
 assert(argc==2);mode=(unsigned)atoi(argv[1]);
 if(mode==1)gpio=4;
 if(mode==2)owner=1;
 if(mode==7)suppress_restore=1;
 if(mode==9)read_denied=1;
 NpAdcSpmiV8 s;NpAdcSpmiOps io={0,rd,wr,pause_us};
 assert(np_adc_spmi_v8_init(&s,&io)==0);
 if(mode==2||mode==9){
  assert(np_adc_spmi_v8_qtm_prepare(&s)==-EACCES&&!commands&&!s.qtm_owned);
  assert(np_adc_spmi_v8_qtm_restore(&s)==0);
 }else if(mode==4){
  assert(np_adc_spmi_v8_qtm_prepare(&s)==-ETIMEDOUT&&s.qtm_owned&&s.qtm_pending&&commands==1);
  assert(np_adc_spmi_v8_qtm_restore(&s)==-ETIMEDOUT&&commands==1&&delayed);
  gpio=fifo;status=1;delayed=0;
  assert(np_adc_spmi_v8_qtm_restore(&s)==0&&gpio==0x84&&commands==2&&!s.qtm_owned);
 }else{
  assert(np_adc_spmi_v8_qtm_prepare(&s)==0&&gpio==4);
  if(mode==3){
   owner=1;assert(np_adc_spmi_v8_qtm_restore(&s)==-EACCES&&s.qtm_owned&&commands==1);
   owner=0;assert(np_adc_spmi_v8_qtm_restore(&s)==0&&commands==2);
  }else if(mode==5){
   assert(np_adc_spmi_v8_qtm_restore(&s)==-ETIMEDOUT&&s.qtm_owned&&s.qtm_pending&&commands==2);
   assert(np_adc_spmi_v8_qtm_restore(&s)==-ETIMEDOUT&&commands==2);
   gpio=fifo;status=1;delayed=0;
   assert(np_adc_spmi_v8_qtm_restore(&s)==0&&commands==2&&!s.qtm_owned);
  }else if(mode==6){
   gpio=5;assert(np_adc_spmi_v8_qtm_restore(&s)==-EIO&&s.qtm_owned&&commands==1);
   assert(np_adc_spmi_v8_qtm_restore(&s)==-EIO&&commands==1);
  }else if(mode==7){
   assert(np_adc_spmi_v8_qtm_restore(&s)==-EIO&&s.qtm_owned&&s.qtm_restore_attempted&&commands==2);
   assert(np_adc_spmi_v8_qtm_restore(&s)==-EIO&&commands==2);
   gpio=0x84;assert(np_adc_spmi_v8_qtm_restore(&s)==0&&commands==2&&!s.qtm_owned);
  }else{
   if(mode==8){uint8_t value=0;assert(np_adc_spmi_v8_write(&s,0x189,0x46,&value,1)==-EINVAL&&commands==1);}
   assert(np_adc_spmi_v8_qtm_restore(&s)==0&&!s.qtm_owned&&!s.qtm_pending);
   assert(gpio==(mode==1?4u:0x84u)&&commands==(mode==1?0u:2u));
  }
 }
 printf("PASS QTM GPIO case %u: exact EN_CTL bit, owner, readback and no command replay\n",mode);
 return 0;
}
