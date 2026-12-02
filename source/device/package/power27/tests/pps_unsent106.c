/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Replay105's last queued PPS on the actual Control/Buck path. */
#define NP_STOCK_CURRENT_MAIN retained_stock_current106_main
#include "stock_current083.c"
#undef NP_STOCK_CURRENT_MAIN
void np_test_pps_captured105(NpPowerControl *c)
{
 controller(c);NpBuckFacts f;NpPdCaps pd;running(&c->buck,&f,&pd);
 c->stock_continuous=c->buck.stock_continuous=1;
 c->buck.normal_fallback=0;c->allow_control=c->adapter_verified=1;
 c->buck.pump_request_ma=4950;c->buck.pump_target_mv=c->buck.confirmed_vbus_mv=15740;
 c->buck.voltage_samples=2;
 c->buck.cccv_gauge_ms=933789;c->buck.cccv_boost_done=1;
 c->buck.last_boost_ms=930246;c->buck.last_buck_ms=918483;
 c->buck.lease_until=UINT64_MAX;c->buck.input_suspend_confirmed=1;
 c->buck.cccv.cycles=337;c->caps=pd;c->caps.at_ms=933684;
 for(unsigned i=0;i<NP_META_COUNT;++i){c->meta[i].at_ms=935141;c->meta[i].valid=1;}
 c->meta[NP_META_ICL].value=3000;c->meta[NP_META_TERM].value=4470;
 c->meta[NP_META_TYPE].value=11;c->meta[NP_META_DATA_ROLE].value=2;
 c->meta[NP_META_PD_STATE].value=2;c->sample.generation=498;
 c->sample.gauge.end_ms=934831;c->sample.charger.end_ms=c->sample.at_ms=935141;
 c->sample.charger.usb_uv=15622000;c->sample.charger.usb_ua=0;
 c->sample.charger.input_current_scope=NP_INPUT_CURRENT_MAIN_BUCK;
 c->sample.charger.state_raw=7;c->sample.charger.state_valid=1;
 c->sample.gauge.voltage_mv=3791;c->sample.gauge.current_ma=3183;
 c->sample.gauge.temperature_centi_c=3935;c->sample.gauge.cycles=337;
 c->sample.gauge.raw[2]=3125;c->sample.gauge.soc=15;
 c->sample.gauge.full_mah=5528;c->sample.gauge.remaining_mah=804;
 c->pump=(NpPump){.chip=0x85,.valid=23,.controls_valid=1,.switching_valid=1,
   .enable=1,.switching=1,.mode=0,.bus_mv=15675,.bus_ma=986,
   .battery_mv=3832,.die_centi_c=4650};
 c->pump.protection.valid=c->pump.protection.bus_ocp_enabled=1;
 c->pump.protection.bus_ocp_ma=4950;c->pump_at=934834;c->pump_error=0;
 c->ffc_enabled=c->ffc_valid=c->ffc_active=c->ffc_owned=1;
 c->charger_thermal=(NpChargerThermalCurrent){.epoch=1,.attachment=1,
  .generation=824,.sampled_ms=934101,.current_ua=4189408,.stage=4,
  .initialized=1,.valid=1,.screen_valid=1,.screen_on=0,.charger_shift_milli_c=8000};
 c->charger_thermal_begin_ms=933367;c->charger_thermal_initial_ma=15600;
 c->charger_thermal_initial_type=12;c->charger_thermal_device_ma=c->charger_thermal_request_ma=4189;
 np_control_profile(c,&(NpGaugeIdentity){.cell_code='F',.device_name="BM6N",.valid=3},1);
 np_control_sample(c,&c->sample,&c->pump,0,934834);
}
#ifndef NP_PPS_UNSENT_MAIN
#define NP_PPS_UNSENT_MAIN main
#endif
int NP_PPS_UNSENT_MAIN(int argc,char **argv)
{
 assert(argc==2);const int fixed=atoi(argv[1]);NpPowerControl c;np_test_pps_captured105(&c);
 NpAuxCommand a;assert(np_control_next(&c,935141,&a)==1);
 assert(a.property==NP_BUCK_PPS_PD&&a.value==51642467&&c.buck.cccv_delta_mv==20);
 assert(np_control_write_allowed(&c,&a,935141));
 c.charger_thermal.sampled_ms=935142;c.charger_thermal_begin_ms=934407;
 c.charger_thermal.current_ua=4119028;c.charger_thermal_request_ma=c.charger_thermal_device_ma=4119;
 assert(!np_control_write_allowed(&c,&a,935193));
 assert(c.pending&&c.buck.pending&&!c.buck.wire_accepted);
 if(fixed){
  const uint32_t owned=np_buck_all_owned(&c.buck),changes=c.buck.changes;
  const uint64_t next=c.buck.next_id;
  assert(np_control_replan_unsent_pps(&c,&a,935193)==1);
  assert(!c.pending&&!c.buck.pending&&!c.buck.stop&&!c.buck.failures);
  assert(c.buck.state==NP_BUCK_PUMP_RUN&&!c.buck.unverified_effect);
  assert(c.buck.pump_target_mv==15740&&c.buck.pump_request_ma==4950);
  assert(np_buck_all_owned(&c.buck)==owned&&c.buck.changes==changes);
  assert(c.ffc_active&&c.adapter_verified&&c.buck.next_id==next);
  assert(!np_control_replan_unsent_pps(&c,&a,935194));
  assert(!np_control_write_allowed(&c,&a,935194));
  puts("PASS106 cancels the unsent105 plan without a failure or pump/FFC/input shutdown");return 0;
 }
 assert(np_control_complete(&c,&a,-2,0,0,935193)==1);
 assert(c.buck.stop&&c.buck.failures==1&&c.buck.state==NP_BUCK_PUMP_STOP);
 puts("REPRODUCED105 actual queued15760mV: 4189->4119mA turns+20 to0, guardreject maps-2 and stops healthy4:1");return 0;
}
