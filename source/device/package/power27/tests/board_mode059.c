/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include "../platform/NezhaPowerBoard.c"
static unsigned scenario,step,mode_calls,adc_calls,wake_calls;
int np_pump_bus_disable(NpGaugeBus *b){assert(b&&step==0);++step;return scenario==1?EIO:0;}
int np_pump_bus_watchdog_restore(NpGaugeBus *b){(void)b;assert(0);return EIO;}
int np_pump_bus_mode_restore(NpGaugeBus *b){assert(b&&step==1);++step;++mode_calls;
 if(scenario==2){return EIO;}b->pump_mode_owned=0;return 0;}
int np_pump_bus_restore(NpGaugeBus *b){assert(b&&step==2);++step;++adc_calls;
 if(scenario==3){return EIO;}b->pump_adc_owned=0;return 0;}
void np_soccp_quiesce(NpSoccp *s){(void)s;assert(0);}
static int wake(void *p,uint64_t lease,int on){(void)p;assert(lease==1&&!on&&step==3);++step;++wake_calls;return 0;}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],0,10);assert(scenario<4);
 NpPowerBoard b={0};b.resources.enable_pump=1;b.resources.pump_wake=wake;b.resources.lease=1;
 b.pump_seen=b.bus.pump_adc_owned=1;b.bus.pump_mode_owned=0x7ff;
 int result=quiesce(&b);
 if(!scenario)assert(!result&&step==4&&!b.bus.pump_mode_owned&&!b.bus.pump_adc_owned&&b.suspend);
 else assert(result==EIO&&step==scenario);
 if(scenario==1)assert(!mode_calls&&!adc_calls&&!wake_calls&&b.bus.pump_mode_owned);
 if(scenario==2)assert(mode_calls==1&&!adc_calls&&!wake_calls&&b.bus.pump_mode_owned);
 if(scenario==3)assert(mode_calls==1&&adc_calls==1&&!wake_calls&&b.bus.pump_adc_owned);
 printf("PASS boardMode059 case%u sequence=%u mode=%u adc=%u wake=%u\n",scenario,step,mode_calls,adc_calls,wake_calls);
}
