/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaPowerControl.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv){
 assert(argc==2);unsigned variant=(unsigned)strtoul(argv[1],0,10);assert(variant<4);
 NpPowerControl c;np_control_init(&c,6);np_control_connector_policy_enable(&c,1);
 np_control_link(&c,1,1);NpGaugeIdentity id={0};id.valid=3;id.cell_code='F';memcpy(id.device_name,"BM6N",5);
 np_control_profile(&c,&id,1);
 for(unsigned i=0;i<NP_META_COUNT;++i)c.meta[i]=(NpMeta){.at_ms=1000,.valid=1};
 c.meta[NP_META_CID].value=1;c.meta[NP_META_TERM].value=4400;c.meta[NP_META_ICL].value=3000;
 c.meta[NP_META_TYPE].value=11;c.meta[NP_META_DATA_ROLE].value=1;c.meta[NP_META_PD_STATE].value=2;
 NpSnapshot s={0};s.at_ms=1000;s.valid=0x7fff;s.external=s.charging=1;
 s.gauge.present=1;s.gauge.soc=27;s.gauge.voltage_mv=3759;s.gauge.temperature_centi_c=3635;
 s.gauge.raw[2]=3095;s.gauge.remaining_mah=1524;s.gauge.full_mah=5699;
 s.gauge.end_ms=s.charger.end_ms=1000;s.charger.usb_uv=9000000;
 NpPump p={0};p.chip=0x85;p.controls_valid=p.switching_valid=1;p.valid=18;
 p.bus_mv=9000;p.die_centi_c=4000;
 np_control_sample(&c,&s,&p,0,1000);
 NpConnectorThermal t={0};t.enabled=1;t.attempted=t.valid_mask=3;t.generation=1;
 t.begin_ms=1050;t.end_ms=1100;t.sampled_ms[0]=1075;t.sampled_ms[1]=1100;
 for(unsigned i=0;i<2;++i){t.reading[i].converted=t.reading[i].quiescent=1;t.reading[i].centi_c=3400;}
 np_control_connector_sample(&c,&t,1100);
 assert(c.connector_antiburn.vote.charge_allowed&&c.connector_antiburn.last_now_ms==1100);
 s.at_ms=variant==3?1000:variant==1?1100:variant==2?4200:1250;
 s.gauge.end_ms=s.charger.end_ms=s.at_ms;
 np_control_sample(&c,&s,&p,0,1000);
 assert(c.pump_at==1000); /* never restamp an older hardware reading */
 NpBuckFacts f;np_control_facts(&c,s.at_ms,&f);
 if(variant<2){assert(c.connector_antiburn.vote.charge_allowed&&f.policy_enabled);
  assert(c.connector_antiburn.last_error!=NP_AB_BAD_TIME);}
 else if(variant==2){assert(!c.connector_antiburn.vote.charge_allowed&&
  (c.connector_antiburn.vote.reason&NP_AB_TEMP_STALE)&&!f.policy_enabled);}
 else assert(!c.connector_antiburn.vote.charge_allowed&&
  (c.connector_antiburn.vote.reason&NP_AB_TIME_ORDER));
 printf("PASS connectorClock055 case%u policy_enabled=%u pump_ms=%llu snapshot_ms=%llu\n",
  variant,f.policy_enabled,(unsigned long long)c.pump_at,(unsigned long long)s.at_ms);
}
