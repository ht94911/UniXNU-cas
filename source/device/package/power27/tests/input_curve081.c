/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaCccv.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(void){
 NpGaugeIdentity id={.valid=3,.cell_code='F',.device_name="BM6N"};NpCccv c={0};
 NpSnapshot s={0};s.valid=NP_BIT(NP_PRESENT)|NP_BIT(NP_TEMPERATURE)|NP_BIT(NP_VOLTAGE)|NP_BIT(NP_CURRENT)|NP_BIT(NP_CYCLES);
 s.gauge.present=1;s.gauge.raw[2]=3100;s.gauge.voltage_mv=3957;s.gauge.current_ma=-500;s.gauge.cycles=332;s.gauge.end_ms=10000;
 assert(np_cccv_update_profile(&c,&s,&id,1,1,1,1)<0&&!c.valid);
 assert(!np_cccv_prepare_input_suspended(&c,&s,&id,1,1,1,1)&&c.valid&&c.stage==0&&c.current_max_ma==15600);
 s.gauge.voltage_mv=4310;assert(!np_cccv_prepare_input_suspended(&c,&s,&id,1,1,1,1)&&c.stage==2);
 s.gauge.current_ma=3000;s.gauge.voltage_mv=4250;s.gauge.end_ms=12000;
 assert(!np_cccv_update_profile(&c,&s,&id,1,1,2,1)&&c.valid&&c.stage==0);
 s.gauge.current_ma=-500;s.valid&=~NP_BIT(NP_CURRENT);
 assert(np_cccv_prepare_input_suspended(&c,&s,&id,1,1,2,1)<0&&!c.valid);
 s.valid|=NP_BIT(NP_CURRENT);id.cell_code='L';assert(np_cccv_prepare_input_suspended(&c,&s,&id,1,1,2,1)<0);
 id.cell_code='F';s.gauge.raw[2]=3300;assert(np_cccv_prepare_input_suspended(&c,&s,&id,1,1,2,1)<0);
 puts("PASS input curve081: measured negative startup keeps original profile only; no new CV or invalid identity/temperature/current");
}
