/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Execute the actual policy with064's measured load droop and boundary cases. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../core/NezhaBuck.c"
int main(int argc,char **argv){
 assert(argc==2);unsigned scenario=(unsigned)strtoul(argv[1],0,10);assert(scenario<8);
 NpPdCaps caps={0};caps.valid=1;caps.epoch=1;caps.at_ms=10000;caps.present_mask=3;
 caps.entry[0]=(NpPdEntry){5000,5000,3000,NP_PD_FIXED};caps.entry[1]=(NpPdEntry){5000,11000,6100,NP_PD_APDO};
 NpBuckFacts f={0};f.epoch=f.attachment=1;f.now_ms=f.sampled_ms=f.pump_ms=f.gauge_ms=f.charger_ms=10000;
 f.valid=f.online=f.charge_enabled=f.pmic_charging=f.policy_valid=f.policy_enabled=1;
 f.real_type=11;f.pd_state=2;f.data_role=2;f.battery_mv=4343;f.battery_ma=481;
 f.temperature_centi_c=3725;f.term_mv=4400;f.icl_ma=6100;f.pd=&caps;
 f.policy_fcc=4000;f.policy_fv=4470;f.pump_valid=23;f.pump_controls_valid=f.pump_switching_valid=1;
 f.pump_enable=f.pump_switching=1;f.pump_mode=1;f.pump_die_centi_c=4100;
 f.vbus_mv=8756;f.pump_bus_mv=8800;
 NpBuck b={0};b.backend=NP_BUCK_OS4_PPS_PUMP_TEST;b.armed=1;b.epoch=b.attachment=1;
 b.pump_target_mv=8980;b.pump_enabled_ms=9000;b.state=NP_BUCK_PUMP_RUN;b.lease_until=100000;
 if(scenario==1)f.vbus_mv=8479;
 if(scenario==2)f.vbus_mv=9481;
 if(scenario==3){f.vbus_mv=9480;f.pump_bus_mv=8480;}
 if(scenario==4)f.pump_faults=NP_PUMP_WD_TIMEOUT;
 if(scenario==5){f.pump_ms=6999;}
 if(scenario==6){b.state=NP_BUCK_PUMP_OBSERVE_PPS;f.pump_enable=f.pump_switching=0;f.pump_known_off=1;}
 if(scenario==7){f.vbus_mv=8480;f.pump_bus_mv=8980;}
 if(scenario<6||scenario==7){
  unsigned reason=pump_qualify(&b,&f);
  if(!scenario||scenario==7)assert(reason==NP_BUCK_READY);
  else assert(reason!=NP_BUCK_READY);
 }else{
  b.voltage_after_ms=8000;NpBuckCommand out={0};np_buck_pump_next(&b,&f,&out);
  assert(b.state==NP_BUCK_PUMP_OBSERVE_PPS&&!b.voltage_samples&&!out.property);
 }
 printf("PASS pumpVoltage065 case%u PMIC%u CP%d target%u\n",scenario,f.vbus_mv,f.pump_bus_mv,b.pump_target_mv);
}
