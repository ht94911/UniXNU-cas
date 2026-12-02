/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Send/ACK ownership boundaries for the actual105 PPS replan. */
#include "NezhaPowerControl.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void np_test_pps_captured105(NpPowerControl *);
int main(int argc,char **argv) {
 assert(argc==2);unsigned mode=(unsigned)atoi(argv[1]);assert(mode<14);
 NpPowerControl c;np_test_pps_captured105(&c);NpAuxCommand a;
 assert(np_control_next(&c,935141,&a)==1&&a.value==51642467);
 c.charger_thermal.sampled_ms=935142;c.charger_thermal_begin_ms=934407;
 c.charger_thermal.current_ua=4119028;c.charger_thermal_request_ma=c.charger_thermal_device_ma=4119;
 if(mode==1)c.buck.wire_accepted=1;
 if(mode==2)c.stock_continuous=0;
 if(mode==3)c.stopping=1;
 if(mode==4)c.buck.state=NP_BUCK_PUMP_REQUEST_PPS;
 if(mode==5)c.adapter_verified=0;
 if(mode==6)c.buck.voltage_samples=1;
 if(mode==7)a.value+=1;
 if(mode==8)a.id+=1;
 if(mode==9)c.attachment+=1;
 if(mode==10)c.buck.confirmed_vbus_mv-=20;
 if(mode==11)c.charger_thermal_device_ma=4189;
 if(mode==12)c.buck.failures=1;
 uint64_t now=mode==13?c.buck.command.deadline_ms:935193;
 NpPowerControl previous=c;
 int got=np_control_replan_unsent_pps(&c,&a,now);
 if(mode){assert(!got&&!memcmp(&c,&previous,sizeof(c)));}
 else {assert(got==1&&c.buck.state==NP_BUCK_PUMP_RUN&&!c.buck.failures);
  assert(c.ffc_active&&c.buck.pump_target_mv==15740&&c.buck.pump_request_ma==4950);
  // A new sample sees a real fault and still takes the original exit.
  c.pump.protection.faults=1;c.sample.gauge.end_ms=c.sample.charger.end_ms=935300;
  assert(np_control_next(&c,935300,&a)==1&&a.control==2&&a.property==NP_BUCK_PUMP_DISABLE);
  assert(c.buck.stop&&c.buck.owned);}
 printf("PASS106 PPSunsent boundary%u: accepted/deadline/source/identity/protection retained\n",mode);return 0;
}
