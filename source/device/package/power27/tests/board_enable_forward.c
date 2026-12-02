/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include "../platform/NezhaPowerBoard.c"
static unsigned scenario,enables,disables;
static int lease(void *p,uint64_t v){(void)p;assert(v==1);return scenario!=1;}
static void wait_ms(void *p,uint32_t ms){(void)p;(void)ms;}
int np_pump_bus_enable_forward(NpGaugeBus *b,unsigned mode,uint32_t mv,NpPump *out){
 assert(b&&mode==0&&mv==17600&&out);++enables;out->enable=1;return scenario==4?EIO:0;}
int np_pump_bus_disable(NpGaugeBus *b){assert(b);++disables;return scenario==4?EIO:0;}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],0,10);assert(scenario<5);
 NpPowerBoard b={0};b.resources.lease_valid=lease;b.resources.lease=1;b.resources.enable_pump=1;
 b.resources.auth_wait_ms=wait_ms;
 if(scenario==2)b.suspend=1;
 if(scenario==3)b.resources.enable_pump=0;
 NpPump p={0};p.valid=0xff;
 int enabled=enable_forward(&b,0,17600,&p);int disabled=disable_pump(&b);
 if(scenario>=1&&scenario<=3)assert(enabled==EACCES&&disabled==EACCES&&!enables&&!disables&&!p.valid);
 else assert(enables==1&&disables==1&&enabled==(scenario==4?EIO:0)&&disabled==enabled);
 printf("PASS boardEnableForward case%u enablecalls=%u disablecalls=%u\n",scenario,enables,disables);
}
