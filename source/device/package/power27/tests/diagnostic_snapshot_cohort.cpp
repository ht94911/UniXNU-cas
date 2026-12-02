// SPDX-License-Identifier: BSD-2-Clause-Patent
// Execute one snapshot race case; the retained H3 fixture main is unused.
#define main prior_h3_cases_not_executed
#include "diagnostic_connector_policy.cpp"
#undef main

int main(int argc,char **argv) {
    assert(argc==2||argc==3);healthy();
    observed_control.sample.gauge.current_ma=-1234;
    observed_control.sample.gauge.temperature_centi_c=3030;
    observed_control.meta[NP_META_ENABLED]=NpMeta{1,0,2995,0,1};
    observed_control.buck.stock.actual[1]=4480;observed_control.buck.stock.actual[3]=1;
    // A same-epoch/attachment update between the two copies changes both
    // JEITA and connector policy. Its current clock is the only reused input.
    auto &later=observed.jeita;later.temperature_c=55;later.row=11;later.raw_soc=9900;
    later.fcc_ma=0;later.fv_mv=4060;later.iterm_ma=731;later.enabled=0;later.full=1;
    observed.vote.charge_allowed=0;observed.vote.latch=1;observed.vote.effective_temperature_c=66;
    observed.effective_policy_enabled=0;
    const bool pump_mode=argc==3;
    if(pump_mode){observed_control.mode=7;observed_control.buck.backend=NP_BUCK_OS4_PPS_PUMP_TEST;}
    NpBuckFacts original={};np_control_facts(&observed_control,observed.now_ms,&original);
    assert(original.policy_valid&&original.policy_enabled);
    char data[QUD_DIAG_BYTES+16];memset(data,0x5a,sizeof(data));size_t used=0;unsigned trunc=0;
    assert(snapshot(nullptr,data,QUD_DIAG_BYTES,&used,&trunc)==QUD_OK&&!trunc&&used<QUD_DIAG_BYTES);
    if(!pump_mode&&!strstr(data,"\"policy\":[1,1,30,7,7800,4000,4480,358,1,0,0,4480,null,1]"))
        fprintf(stderr,"Snapshot mixed generations: %s\n",data);
    if(!pump_mode)assert(strstr(data,"\"policy\":[1,1,30,7,7800,4000,4480,358,1,0,0,4480,null,1]"));
    else assert(strstr(data,"\"mode\":7")&&strstr(data,"\"status_readback_supported\":false")&&
        strstr(data,"ACK_APDO_dual_voltage"));
    assert(strstr(data,"\"ma\":-1234,\"temp\":3030")&&strstr(data,"[1,1,0,2995]"));
    assert(policy_copies==1);for(unsigned i=QUD_DIAG_BYTES;i<sizeof(data);++i)assert(data[i]==0x5a);
    FILE *file=fopen(argv[1],"wb");assert(file);assert(fwrite(data,1,used,file)==used);assert(!fclose(file));
    puts("PASS new snapshot race: one original Control cohort supplies JEITA/effective enable/telemetry/meta/actual11/13; later policy copy supplies clock only");
}
