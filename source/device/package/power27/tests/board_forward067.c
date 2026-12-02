/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include "../platform/NezhaPowerBoard.c"
static unsigned calls,scenario;
static int lease(void *context,uint64_t id){(void)context;assert(id==1);return scenario!=1;}
int np_pump_bus_forward_mode(NpGaugeBus *b,unsigned mode,NpPumpModeReading *out){
 assert(b&&mode==0);++calls;out->valid_after=0x7ff;return scenario==4?EIO:0;
}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],0,10);assert(scenario<5);
 NpPowerBoard b={0};b.resources.lease=1;b.resources.lease_valid=lease;b.resources.enable_pump=1;
 if(scenario==2)b.suspend=1;
 if(scenario==3)b.resources.enable_pump=0;
 NpPumpModeReading out={0};out.valid_after=123;
 int result=forward_mode(&b,0,&out);
 if(scenario>=1&&scenario<=3)assert(result==EACCES&&!calls&&!out.valid_after);
 else assert(calls==1&&out.valid_after==0x7ff&&result==(scenario==4?EIO:0));
 printf("PASS board forward067 case%u calls%u result%d\n",scenario,calls,result);
 return 0;
}
