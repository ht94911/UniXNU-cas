/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "NezhaGen4Adc.h"
static unsigned variant,submitted,cleanups,pauses,writes;
static int owner=1;
static unsigned char regs[256];
static int owns(void *p){(void)p;return owner;}
static int rd(void *p,uint16_t id,uint8_t reg,uint8_t *v,unsigned n) {
 (void)p;
 if(id==0x189){assert(reg==0x46&&n==1);*v=0;return 0;}
 assert(id==0x90&&reg+n<=256);memcpy(v,regs+reg,n);return 0;
}
static int wr(void *p,uint16_t id,uint8_t reg,const uint8_t *v,unsigned n) {
 (void)p;assert(id==0x90&&reg+n<=256);++writes;memcpy(regs+reg,v,n);
 if(reg==0xe5) {
  assert(n==1&&*v==1);regs[0xe5]=0;regs[0x45]=1;
  if(regs[0x50]){++submitted;if(variant==1)return -EIO;}
  else {++cleanups;if(variant!=4)regs[0x4a]=0;if(variant==3||variant==4)return -EIO;}
 }
 return 0;
}
static void wait(void *p,unsigned us){(void)p;(void)us;++pauses;}
int main(int argc,char **argv) {
 assert(argc==2);variant=(unsigned)strtoul(argv[1],NULL,10);assert(variant<7);
 regs[0x45]=1;regs[0x5c]=0x34;regs[0x5d]=0x82;
 NpGen4Adc a;const NpGen4AdcOps io={NULL,owns,rd,wr,wait,NULL};
 assert(np_gen4_adc_init(&a,&io)==0);
 if(variant==6){regs[0x4a]=1;assert(np_gen4_adc_begin(&a,0,100)==-EBUSY&&!writes);return 0;}
 int result=np_gen4_adc_begin(&a,1,100);
 if(variant==1) {
  assert(result==-EIO&&a.uncertain&&submitted==1);
  const unsigned old=writes;assert(np_gen4_adc_begin(&a,1,200)==-EBUSY&&writes==old);
  regs[0x4a]=1;assert(np_gen4_adc_quiesce(&a)==0&&cleanups==1&&submitted==1);return 0;
 }
 assert(result==0&&submitted==1&&a.touched&&a.async_phase);
 uint16_t out=0xbeef;
 assert(np_gen4_adc_poll(&a,120,&out)==1&&out==0xbeef&&!pauses);
 assert(np_gen4_adc_poll(&a,200,&out)==1&&out==0xbeef&&submitted==1&&!pauses);
 if(variant==2) {
  assert(np_gen4_adc_poll(&a,600,&out)==-ETIMEDOUT&&out==0xbeef&&a.uncertain);
  regs[0x4a]=1;assert(np_gen4_adc_quiesce(&a)==0&&cleanups==1&&submitted==1);return 0;
 }
 if(variant==5) {
  owner=0;assert(np_gen4_adc_poll(&a,250,&out)==-EACCES&&a.uncertain&&out==0xbeef);
  const unsigned old=writes;assert(np_gen4_adc_quiesce(&a)==-EACCES&&writes==old&&a.uncertain);return 0;
 }
 regs[0x4a]=1;result=np_gen4_adc_poll(&a,250,&out);
 if(variant==3||variant==4) {
  assert(result==-EIO&&out==0xbeef&&cleanups==1&&a.cleanup_started&&a.uncertain);
  const unsigned old=writes;result=np_gen4_adc_quiesce(&a);
  assert(writes==old&&cleanups==1&&submitted==1);
  assert(variant==3?(result==0&&!a.async_phase):(result==-EIO&&a.uncertain));return 0;
 }
 assert(result==0&&out==0x8234&&a.conversions==1&&!a.touched&&!a.async_phase&&cleanups==1);
 assert(np_gen4_adc_poll(&a,300,&out)==-ENOENT&&submitted==1);
 printf("PASS new asynchronous ADC0: pending EOC preserves one request and output; bounded cleanup\n");
}
