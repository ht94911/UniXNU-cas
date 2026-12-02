/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Actual regulator commands, freshness and measured completion, without IO. */
#include "NezhaPowerControl.h"
#include "NezhaMca.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void fresh(NpBuckFacts *f,NpPdCaps *pd,uint64_t now)
{f->now_ms=f->sampled_ms=f->gauge_ms=f->charger_ms=f->pump_ms=now;pd->at_ms=now;}
int main(int argc,char **argv)
{
 assert(argc==2);unsigned test=(unsigned)strtoul(argv[1],0,10);assert(test<15);
 NpPdCaps pd={.epoch=1,.at_ms=10000,.valid=1,.present_mask=3};
 pd.entry[0]=(NpPdEntry){5000,5000,3000,NP_PD_FIXED};
 pd.entry[1]=(NpPdEntry){5000,11000,6100,NP_PD_APDO};
 NpBuckFacts f={0};f.epoch=f.attachment=1;fresh(&f,&pd,10000);f.pd=&pd;
 f.valid=f.online=f.charge_enabled=f.pmic_charging=f.policy_valid=f.policy_enabled=1;
 f.real_type=11;f.pd_state=2;f.data_role=2;f.icl_ma=6100;f.term_mv=4400;
 f.battery_mv=4200;f.battery_ma=3000;f.temperature_centi_c=3000;
 f.policy_fcc=4000;f.policy_fv=4480;f.pump_valid=23;
 f.pump_controls_valid=f.pump_switching_valid=f.pump_enable=f.pump_switching=1;
 f.pump_mode=1;f.pump_die_centi_c=4000;f.vbus_mv=8700;f.pump_bus_mv=8700;
 f.main_buck_bus_valid=1;f.main_buck_bus_ma=f.pump_bus_ma=300;
 NpBuck b={0};b.backend=NP_BUCK_OS4_PPS_CCCV_TEST;b.armed=1;b.epoch=b.attachment=1;
 b.state=NP_BUCK_PUMP_RUN;b.owned=122;b.pump_target_mv=8700;b.lease_until=300000;
 b.cccv=(NpCccv){.epoch=1,.attachment=1,.sampled_ms=10000,.zone=4,.stage=0,
  .voltage_mv=4310,.current_max_ma=15600,.current_min_ma=7872,.rows=2,.valid=1,.initialized=1};
 NpBuckCommand cmd={0};
 if(test==1)b.cccv.sampled_ms=6999;
 if(test==2)f.main_buck_bus_valid=0;
 if(test==3)f.pump_valid&=~1u;
 if(test==4)f.battery_ma=4001;
 if(test==5){b.pump_target_mv=9200;f.vbus_mv=9200;f.pump_bus_mv=9200;}
 if(test==6)pd.entry[1].max_mv=8710;
 if(test==7)b.cccv_gauge_ms=f.gauge_ms;
 if(test==8)b.cccv.attachment=2;
 if(test==9){f.main_buck_bus_ma=8000;f.pump_bus_ma=3000;}
 if(test==10){b.cccv.stage=3;b.cccv.voltage_mv=4454;f.battery_mv=4454;f.policy_fv=4460;}
 if(test==14){
  NpPowerControl c;np_control_init(&c,8);c.sample.valid=NP_BIT(NP_USB_CURRENT);
  c.sample.charger.usb_ua=300000;c.sample.charger.input_current_scope=NP_INPUT_CURRENT_WHOLE_PORT;
  np_control_facts(&c,10000,&f);assert(!f.main_buck_bus_valid);
  c.sample.charger.input_current_scope=NP_INPUT_CURRENT_MAIN_BUCK;
  np_control_facts(&c,10000,&f);assert(f.main_buck_bus_valid&&f.main_buck_bus_ma==300);
  puts("PASS CCCV main-buck current scope; whole-port input cannot be summed twice");return 0;
 }
 int got=np_buck_next(&b,&f,&cmd);
 if(test>=1&&test<=4){assert(b.stop&&b.state==NP_BUCK_PUMP_STOP&&got==1&&cmd.property==NP_BUCK_PUMP_DISABLE);}
 else if(test==5){assert(!got&&!cmd.property&&b.state==NP_BUCK_PUMP_RUN&&!b.stop);}
 else if(test==6){
  assert(b.stop&&b.state==NP_BUCK_PUMP_STOP&&!cmd.property);
  assert(np_buck_next(&b,&f,&cmd)==1&&cmd.property==NP_BUCK_PUMP_DISABLE);
 }
 else if(test==7){assert(!got&&!cmd.property&&b.state==NP_BUCK_PUMP_RUN);}
 else if(test==8){assert(b.stop&&cmd.property==NP_BUCK_PUMP_DISABLE);}
 else if(test==9){assert(b.stop&&b.state==NP_BUCK_PUMP_STOP&&cmd.property==NP_BUCK_PUMP_DISABLE);}
 else {
  assert(got==1&&cmd.property==NP_BUCK_PPS_PD&&(cmd.value&65535u)==40u);
  uint32_t target=(cmd.value>>16)*20;
  assert(target==(test==10?8680u:8720u)&&b.cccv_updates==0);
  NpBuckCommand duplicate;assert(!np_buck_next(&b,&f,&duplicate)&&!duplicate.property);
  if(test==11){assert(np_buck_complete(&b,cmd.id,-ETIMEDOUT,0)==1&&b.stop&&b.state==NP_BUCK_PUMP_STOP);}
  else {
   assert(np_buck_complete(&b,cmd.id,0,0)==1&&b.state==NP_BUCK_PUMP_OBSERVE_REGULATION);
   fresh(&f,&pd,12000);b.cccv.sampled_ms=12000;
   if(test==12){f.charger_ms=f.pump_ms=b.voltage_after_ms;}
   if(test==13)f.attachment=2;
   (void)np_buck_next(&b,&f,&duplicate);
   if(test==13){assert(b.stop&&duplicate.property==NP_BUCK_PUMP_DISABLE);}
   else {
    assert(!duplicate.property&&b.cccv_updates==0);
    if(test==12){
     fresh(&f,&pd,32000);b.cccv.sampled_ms=32000;
     (void)np_buck_next(&b,&f,&duplicate);assert(b.stop&&b.state==NP_BUCK_PUMP_STOP&&!b.cccv_updates);
    } else {
     assert(b.voltage_samples==1);
     (void)np_buck_next(&b,&f,&duplicate);assert(b.voltage_samples==1&&!b.cccv_updates);
     fresh(&f,&pd,12100);b.cccv.sampled_ms=12100;
     (void)np_buck_next(&b,&f,&duplicate);
     assert(b.state==NP_BUCK_PUMP_RUN&&b.cccv_updates==1&&b.pump_target_mv==target);
     np_buck_stop(&b);assert(np_buck_next(&b,&f,&duplicate)==1&&duplicate.property==NP_BUCK_PUMP_DISABLE);
    }
   }
  }
 }
 printf("PASS CCCV control%u; PPS2A, bounded target, one command and distinct post-ACK observations\n",test);
 return 0;
}
