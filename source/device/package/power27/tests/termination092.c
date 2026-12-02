/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaCccv.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
 const int current[]={722,787,918,1509,2230};
 for(unsigned zone=2;zone<7;++zone){
  NpCccv c={0};NpSnapshot s={0};
  c.valid=1;c.zone=(int)zone;c.profile=1;c.rows=zone==2?4:5;
  c.stage=0;c.last_voltage_mv=4524;c.sampled_ms=1000;
  s.valid=NP_BIT(NP_CURRENT)|NP_BIT(NP_VOLTAGE);
  s.gauge.end_ms=1000;s.gauge.voltage_mv=4519;
  s.gauge.current_ma=current[zone-2]+300;
  for(unsigned count=1;count<=5;++count){
   assert(np_cccv_termination_update(&c,&s)==(count==5));
   assert(c.termination_samples==count);
  }
  ++s.gauge.current_ma;
  assert(!np_cccv_termination_update(&c,&s)&&!c.termination_samples);
  --s.gauge.current_ma;--s.gauge.voltage_mv;
  assert(!np_cccv_termination_update(&c,&s)&&!c.termination_samples);
  ++s.gauge.voltage_mv;s.valid&=~NP_BIT(NP_CURRENT);
  assert(!np_cccv_termination_update(&c,&s)&&!c.termination_samples);
 }
 puts("PASS092 five original terminal observations and exact current/voltage/validity edges");
 return 0;
}
