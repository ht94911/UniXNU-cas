// SPDX-License-Identifier: BSD-2-Clause-Patent
// Execute the actual runtime wire gate using the existing mock OS callbacks.
#define main old_runtime_cases_not_executed
#include "runtime_control.cpp"
#undef main

int main(int argc,char **argv){
 assert(argc==2);unsigned scenario=(unsigned)strtoul(argv[1],nullptr,10);assert(scenario<24);
 test_mode=100;NpPowerOps ops={};ops.now_ms=now;ops.poll_link=poll;ops.send_mca=send;
 ops.read_gauge=gauge_read;ops.read_pump=pump_read;ops.quiesce=quiet;ops.resume=quiet;
 ops.schema_verified=1;ops.mca_reply_timeout_ms=1000;ops.control_mode=6;
 ops.property_online=0x20001;ops.property_status=0x2001;ops.property_input_uv=0x20002;ops.property_input_ua=0x20004;
 ops.status_valid_mask=0x1ff;ops.status_charging_mask=0x11f;ops.status_done=5;
 if(scenario==0){assert(np_power27_bind(&ops)==-1);puts("PASS mode6 requires OVP owner callback");return 0;}
 ops.set_pump_usb_ovp=usb_ovp;assert(!np_power27_bind(&ops));persistentLog=1;
 np_control_link(&control,1,1);control.allow_control=1;
 NpGaugeIdentity identity={};identity.valid=3;identity.cell_code='F';memcpy(identity.device_name,"BM6N",5);
 np_control_profile(&control,&identity,1);
 for(auto &m:control.meta){m.valid=1;m.at_ms=test_ms;}
 control.meta[NP_META_ICL].value=3000;control.meta[NP_META_TERM].value=4400;
 control.meta[NP_META_ENABLED].value=1;control.meta[NP_META_TYPE].value=11;
 control.meta[NP_META_DATA_ROLE].value=1;control.meta[NP_META_PD_STATE].value=2;
 control.caps.valid=1;control.caps.epoch=1;control.caps.at_ms=test_ms;control.caps.present_mask=3;
 control.caps.entry[0]={5000,5000,3000,NP_PD_FIXED};control.caps.entry[1]={5000,11000,3000,NP_PD_APDO};
 NpSnapshot sample={};sample.valid=0x7fff;sample.external=sample.charging=1;
 sample.gauge.present=1;sample.gauge.soc=50;sample.gauge.voltage_mv=4300;sample.gauge.temperature_centi_c=3000;
 sample.gauge.current_ma=500;sample.gauge.end_ms=sample.charger.end_ms=test_ms;sample.charger.usb_uv=5000000;
 sample.gauge.raw[2]=3030;sample.gauge.remaining_mah=4500;sample.gauge.full_mah=5700;
 NpPump pump={};pump.chip=0x85;pump.valid=18;pump.controls_valid=pump.switching_valid=1;
 pump.bus_mv=5000;pump.die_centi_c=3000;
 np_control_sample(&control,&sample,&pump,0,test_ms);
 np_control_connector_policy_enable(&control,1);
 NpConnectorThermal connector={};connector.enabled=1;connector.generation=1;
 connector.begin_ms=test_ms-2;connector.end_ms=test_ms;connector.attempted=connector.valid_mask=3;
 connector.sampled_ms[0]=test_ms-1;connector.sampled_ms[1]=test_ms;
 for(auto &r:connector.reading){r.converted=r.quiescent=1;r.centi_c=3000;}
 np_control_connector_sample(&control,&connector,test_ms);
 auto &b=control.buck;b.armed=1;b.stop=0;b.epoch=b.attachment=1;b.owned=6;b.lease_until=test_ms+300000;
 b.state=NP_BUCK_PD_REQUEST_9V;b.baseline_icl=b.target_icl=3000;b.target_fcc=1500;b.usb_ovp_baseline=15;
 auth.enabled=auth.battery_ok=auth.verified=1;auth.epoch=auth.attachment=1;auth.state=NP_AUTH_DONE;
 if(scenario==9||scenario==10||scenario==13||scenario==14||scenario==17||scenario==18){
  b.owned|=8;control.sample.charger.usb_uv=9000000;control.pump.bus_mv=9000;
  control.meta[NP_META_PPS].value=(450u<<16)|40;
  if(scenario==9||scenario==13||scenario==17)b.state=NP_BUCK_SET_FCC;
  else{b.state=NP_BUCK_PD_REQUEST_5V;auth.enabled=auth.battery_ok=auth.verified=0;}
 }
 assert(np_control_next(&control,test_ms,&auxiliaryCommand)==1&&auxiliaryCommand.write);
 if(scenario<=8||scenario==11||scenario==12||scenario==15||scenario==16||scenario>=19)assert(auxiliaryCommand.property==NP_BUCK_PPS_PD&&auxiliaryCommand.value==((450u<<16)|40));
 np_mca_link(&mca,1);uint8_t bytes[4];np_put32(bytes,auxiliaryCommand.value);
 assert(np_mca_begin(&mca,auxiliaryCommand.property,NP_MCA_WRITE,bytes,4,auxiliaryCommand.reply_bytes,request)==NP_MCA_REQUEST);
 auxiliaryActive=outgoing=true;
 if(scenario==2||scenario==9)auth.verified=0;
 if(scenario==3)auth.epoch=2;
 if(scenario==4)auth.attachment=2;
 if(scenario==5)request[20]^=1;
 if(scenario==6)control.meta[NP_META_PD_STATE].value=0;
 if(scenario==7)control.epoch=2;
 if(scenario==8)auth.enabled=0;
 if(scenario==11)control.caps.entry[1].max_ma=1500;
 if(scenario>=12&&scenario<16){
  uint8_t bank[22]={};bank[0x13-1]=0x40;
  assert(!np_sc8585_protection_decode(&control.pump.protection,0x85,bank,0));
  if(scenario==15){
   pumpSample.protection=control.pump.protection;invalidate(NP_FAULT_REMOTE_RESET);
   NpPowerControl copy={};assert(np_power_control_copy(&copy));
   assert(!pumpSample.protection.valid&&!copy.pump.protection.valid);
  }
 }
 if(scenario>=16&&scenario<=18)control.adc_error=ETIMEDOUT;
 if(scenario==19){sample.gauge.temperature_centi_c=3650;sample.gauge.raw[2]=3095;np_control_sample(&control,&sample,&pump,0,test_ms);}
 if(scenario==20){sample.gauge.temperature_centi_c=5500;sample.gauge.raw[2]=3280;np_control_sample(&control,&sample,&pump,0,test_ms);}
 if(scenario==21){np_control_profile(&control,&identity,0);np_control_sample(&control,&sample,&pump,0,test_ms);}
 if(scenario==22){np_control_connector_invalidate(&control,EIO);}
 if(scenario==23){sample.gauge.temperature_centi_c=3650;sample.gauge.raw[2]=3095;np_control_sample(&control,&sample,&pump,0,test_ms);control.meta[NP_META_TERM].value=4480;}
 const int allowed=np_power27_write_allowed(request,sizeof(request));
 assert(allowed==(scenario==1||scenario==10||scenario==14||scenario==18||scenario==19));
 printf("PASS runtime PPS046 scenario%u property=%x allowed=%d\n",scenario,auxiliaryCommand.property,allowed);
 return 0;
}
