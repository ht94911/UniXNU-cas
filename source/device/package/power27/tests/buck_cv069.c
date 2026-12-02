/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaPowerControl.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(void){
 NpPowerControl c;np_control_init(&c,9);np_control_link(&c,1,1);
 c.sample.valid=NP_BIT(NP_PRESENT)|NP_BIT(NP_SOC)|NP_BIT(NP_CURRENT)|NP_BIT(NP_VOLTAGE)|NP_BIT(NP_TEMPERATURE)|NP_BIT(NP_EXTERNAL)|NP_BIT(NP_CHARGING)|NP_BIT(NP_USB_VOLTAGE)|NP_BIT(NP_CHARGE_DONE);
 c.sample.gauge.present=1;c.sample.gauge.voltage_mv=4464;c.sample.gauge.current_ma=1664;c.sample.gauge.end_ms=10000;c.sample.charger.end_ms=10000;c.sample.charger.epoch=1;c.sample.external=1;c.sample.charging=0;c.sample.charger.state_raw=7;c.sample.charger.state_valid=1;c.sample.charger.usb_uv=18056000;
 c.pump_at=10000;c.pump_error=0;c.pump.chip=0x85;c.pump.controls_valid=c.pump.switching_valid=1;c.pump.protection.valid=1;c.pump.enable=c.pump.switching=1;c.pump.mode=0;
 for(unsigned i=0;i<NP_META_COUNT;++i){c.meta[i].valid=1;c.meta[i].at_ms=10000;}
 c.meta[NP_META_ENABLED].value=1;c.meta[NP_META_ICL].value=4800;c.meta[NP_META_TYPE].value=11;c.meta[NP_META_TERM].value=4400;
 NpBuckFacts f;np_control_facts(&c,10001,&f);assert(f.pmic_charging==1&&f.charge_enabled==1);
 c.sample.charger.state_raw=6;np_control_facts(&c,10001,&f);assert(f.pmic_charging==1);
 c.sample.charger.state_valid=0;np_control_facts(&c,10001,&f);assert(!f.pmic_charging);
 c.sample.charger.state_valid=1;c.pump.switching=0;np_control_facts(&c,10001,&f);assert(!f.pmic_charging);
 c.pump.switching=1;c.pump.protection.faults=1;np_control_facts(&c,10001,&f);assert(!f.pmic_charging&&f.fault);
 c.pump.protection.faults=0;c.pump_at=6000;np_control_facts(&c,10001,&f);assert(!f.pmic_charging);
 c.pump_at=10000;c.sample.charger.state_raw=9;np_control_facts(&c,10001,&f);assert(!f.pmic_charging);
 c.sample.charger.state_raw=5;np_control_facts(&c,10001,&f);assert(!f.pmic_charging);
 c.sample.charger.state_raw=7;c.mode=8;np_control_facts(&c,10001,&f);assert(!f.pmic_charging);
 puts("PASS rawbuck7/6 with freshownedCP may regulate, unknown/fault/stale/oldmode never gains charging status");return 0;
}
