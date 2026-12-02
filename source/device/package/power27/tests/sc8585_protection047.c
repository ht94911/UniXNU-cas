/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Scalar output compared to actual OS4 register contracts and saved CPREG.
 * This fixture performs no bus operation or pump configuration write. */
#include "NezhaCharge.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv)
{
    assert(argc==4&&strlen(argv[2])==44);
    uint8_t control[22]={0};
    for(unsigned i=0;i<22;++i){
        char word[3]={argv[2][2*i],argv[2][2*i+1],0};
        control[i]=(uint8_t)strtoul(word,NULL,16);
    }
    NpPumpProtection p;
    int result=np_sc8585_protection_decode(&p,(uint8_t)strtoul(argv[1],NULL,0),
        control,(uint8_t)strtoul(argv[3],NULL,0));
    printf("{\"result\":%d,\"valid\":%u,\"faults\":%u,\"bus_error\":%u,"
        "\"battery_ovp_mv\":%u,\"usb_ovp_mv\":%u,\"wpc_ovp_mv\":%u,"
        "\"bus_ovp_mv\":%u,\"bus_ocp_ma\":%u,\"output_ovp_mv\":%u,"
        "\"pmid_ovp_mv\":%u,\"pmid_uvp_mv\":%u,\"watchdog_ms\":%u,"
        "\"soft_start_ms\":%u,\"enabled\":[%u,%u,%u,%u,%u]}\n",
        result,p.valid,p.faults,p.bus_error,p.battery_ovp_mv,p.usb_ovp_mv,p.wpc_ovp_mv,
        p.bus_ovp_mv,p.bus_ocp_ma,p.output_ovp_mv,p.pmid_ovp_mv,p.pmid_uvp_mv,
        p.watchdog_ms,p.soft_start_ms,p.battery_ovp_enabled,p.bus_ocp_enabled,
        p.bus_ucp_enabled,p.pmid_ovp_enabled,p.pmid_uvp_enabled);
    return 0;
}
