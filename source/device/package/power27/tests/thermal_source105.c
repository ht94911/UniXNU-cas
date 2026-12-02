/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaPowerControl.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
static NpBoardThermal sample(int32_t temperature,uint64_t generation,uint64_t attachment,uint64_t at)
{
 NpBoardThermal b={0};b.enabled=b.derived_valid=1;b.valid_mask=b.attempted_mask=255;
 b.epoch=1;b.attachment=attachment;b.generation=generation;b.begin_ms=at-50;b.end_ms=at;
 b.charger_milli_c=temperature;for(unsigned i=0;i<8;++i)b.sampled_ms[i]=at-8+i;
 return b;
}
static void setup(NpPowerControl *c,uint32_t type,uint32_t power)
{
 np_control_init(c,9);c->stock_continuous=c->buck.stock_continuous=c->buck.stock_current_enabled=1;
 np_control_link(c,1,1);np_control_charger_thermal_enable(c,1);c->stock_support100w=1;
 c->meta[NP_META_TYPE]=(NpMeta){.value=type,.valid=1,.at_ms=10000};
 c->caps.valid=1;c->caps.epoch=1;c->caps.at_ms=10000;c->caps.present_mask=2;
 c->caps.entry[1]=(NpPdEntry){3600,20000,power*50,NP_PD_APDO};
 c->charger_thermal.screen_valid=1;c->charger_thermal.screen_on=0;
 c->charger_thermal.charger_shift_milli_c=8000;
}
int main(int argc,char **argv)
{
 if(argc==3){
  NpPowerControl c;setup(&c,(uint32_t)atoi(argv[1]),(uint32_t)atoi(argv[2]));
  NpBoardThermal b=sample(42000,1,1,10000);
  assert(!np_control_charger_thermal_sample(&c,&b,10001));
  printf("%u %u %u\n",c.charger_thermal_initial_ma,c.charger_thermal_request_ma,c.charger_thermal_device_ma);
  return 0;
 }
 assert(argc==1);NpPowerControl c;setup(&c,11,33);
 NpBoardThermal b=sample(42000,1,1,10000);assert(!np_control_charger_thermal_sample(&c,&b,10001));
 assert(c.charger_thermal_initial_ma==6600&&c.charger_thermal.current_ua==6600000);
 c.charger_thermal_device_ma=5000;c.charger_thermal_request_ma=8000;
 c.charger_thermal_initial_ma=6600;c.charger_thermal_initial_type=11;
 c.meta[NP_META_TYPE]=(NpMeta){.value=12,.valid=1,.at_ms=11000};
 c.caps.entry[1].max_ma=5000;c.caps.at_ms=11000;
 b=sample(42000,2,1,11000);assert(!np_control_charger_thermal_sample(&c,&b,11001));
 assert(c.charger_thermal_initial_ma==15600&&c.charger_thermal.current_ua==8000000);
 /* A type refresh rereads the accepted SIC request, not the previous min. */
 assert(c.charger_thermal_request_ma==8000&&c.charger_thermal_device_ma==8000);
 NpChargerThermalCurrent t=c.charger_thermal;b.valid_mask=254;
 assert(np_control_charger_thermal_sample(&c,&b,11002)==ENODATA&&!c.charger_thermal.valid);
 assert(c.charger_thermal.generation==t.generation&&c.charger_thermal.previous_milli_c[0]==t.previous_milli_c[0]);
 np_control_source_event(&c);assert(!c.charger_thermal_device_ma&&!c.charger_thermal_initial_ma);
 assert(c.charger_thermal.initialized&&c.charger_thermal.previous_milli_c[0]==42000);
 b=sample(42000,1,c.attachment,12000);c.meta[NP_META_TYPE]=(NpMeta){.value=11,.valid=1,.at_ms=12000};
 c.caps.valid=1;c.caps.epoch=1;c.caps.at_ms=12000;c.caps.present_mask=2;
 c.caps.entry[1]=(NpPdEntry){3600,20000,5000,NP_PD_APDO};
 assert(!np_control_charger_thermal_sample(&c,&b,12001));
 assert(c.charger_thermal.current_ua==12400000&&c.charger_thermal_device_ma==12400);
 puts("PASS105 original init/readback/accepted-request min, type change, invalid input and independent thermal history");
 return 0;
}
