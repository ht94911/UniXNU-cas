/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include "../platform/NezhaPowerBoard.c"
static unsigned scenario,step,watchdog_calls,adc_calls,wake_calls;
int np_pump_bus_disable(NpGaugeBus *b){assert(b&&step==0);++step;return scenario==1?EIO:0;}
int np_pump_bus_watchdog_restore(NpGaugeBus *b){assert(b&&step==1);++step;++watchdog_calls;
 if(scenario==2){return EIO;}b->pump_watchdog_owned=0;return 0;}
int np_pump_bus_restore(NpGaugeBus *b){assert(b&&step==2);++step;++adc_calls;
 if(scenario==3){return EIO;}b->pump_adc_owned=0;return 0;}
void np_soccp_quiesce(NpSoccp *s){(void)s;assert(0&&"No active remote in this fixture");}
static int wake(void *p,uint64_t lease,int on){(void)p;assert(lease==1&&!on&&step==3);
 ++step;++wake_calls;return scenario==4?EIO:0;}
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],0,10);assert(scenario<5);
 NpPowerBoard b={0};b.resources.enable_pump=1;b.resources.pump_wake=wake;b.resources.lease=1;
 b.pump_seen=b.bus.pump_watchdog_owned=b.bus.pump_adc_owned=1;
 int result=quiesce(&b);
 if(!scenario)assert(!result&&step==4&&!b.bus.pump_watchdog_owned&&!b.bus.pump_adc_owned&&b.suspend);
 else assert(result==EIO&&step==scenario);
 if(scenario==1)assert(!watchdog_calls&&!adc_calls&&!wake_calls&&b.bus.pump_watchdog_owned);
 if(scenario==2)assert(watchdog_calls==1&&!adc_calls&&!wake_calls&&b.bus.pump_watchdog_owned);
 if(scenario==3)assert(watchdog_calls==1&&adc_calls==1&&!wake_calls&&b.bus.pump_adc_owned);
 printf("PASS boardWatchdog054 case%u sequence_steps=%u wd=%u adc=%u wake=%u\n",scenario,step,watchdog_calls,adc_calls,wake_calls);
}
