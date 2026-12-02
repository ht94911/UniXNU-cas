// SPDX-License-Identifier: BSD-2-Clause-Patent
// New provider9 selector3 and combined SNAPSHOT fields only.
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include "../platform/NezhaPowerDiagnostic.cpp"

static NpConnectorPolicyStatus observed;
static NpPowerControl observed_control;
static NpConnectorThermal observed_raw;
static NpTsensThermal observed_tsens;
static bool policy_busy;
static unsigned policy_copies,other_copies;
extern "C" int np_power_connector_policy_copy(NpConnectorPolicyStatus *p) {
    ++policy_copies;if(policy_busy)return 0;*p=observed;return 1;
}
extern "C" int np_power_control_copy(NpPowerControl *p){++other_copies;*p=observed_control;return 1;}
extern "C" int np_power_connector_copy(NpConnectorThermal *p){++other_copies;*p=observed_raw;return 1;}
extern "C" int np_power_tsens_copy(NpTsensThermal *p){++other_copies;*p=observed_tsens;return 1;}
extern "C" int np_power_auth_copy(NpAuthStatus *p){++other_copies;memset(p,0,sizeof(*p));return 1;}
extern "C" int np_power_log_status(NpPowerLogStatus *p){++other_copies;memset(p,0,sizeof(*p));return 1;}
extern "C" int np_power_identity_copy(NpGaugeIdentity *p){++other_copies;memset(p,0,sizeof(*p));return 1;}
extern "C" int np_power_thermal_copy(NpPackThermal *p){++other_copies;memset(p,0,sizeof(*p));return 1;}
extern "C" int np_power_control_request(unsigned){assert(false);return -1;}
#ifdef NP_TEST_REAL_USB_REGISTRY
static unsigned lifecycle_requests,last_lifecycle;
extern "C" int np_power_lifecycle_request(unsigned value){++lifecycle_requests;last_lifecycle=value;return 1;}
#else
extern "C" int np_power_lifecycle_request(unsigned){assert(false);return -1;}
#endif
extern "C" int nezha_power27_lifecycle(void){return 1;}
extern "C" int np_power_history_copy(uint64_t,unsigned,NpPowerHistoryRecord *,unsigned *,uint64_t *,uint64_t *){assert(false);return -1;}
#ifndef NP_TEST_REAL_USB_REGISTRY
extern "C" int qcom_usb_diag_register(const qud_diag_provider *){return 1;}
#endif
void IOSleep(unsigned){assert(false);}

static void healthy() {
    observed=NpConnectorPolicyStatus{};observed.enabled=1;
    observed.epoch=observed.attachment=UINT64_MAX;observed.now_ms=3000;observed.source_online_at_ms=2990;
    observed.cid=NpMeta{1,0,2980,0,1};observed.otg_plugin=NpMeta{0,0,2970,0,1};
    auto &s=observed.signals;s.usb_online={1,1};s.cid={1,1};s.otg_plugin={0,1};
    auto &v=observed.vote;v.charge_allowed=v.decision_complete=1;v.now_ms=3000;
    v.temperature_valid_mask=v.rate_valid_mask=3;v.temperature_c[0]=40;v.temperature_c[1]=39;
    v.effective_temperature_c=40;v.rate_c_per_s[0]=-3;v.rate_c_per_s[1]=-2;
    v.rate_interval_ms=1000;v.selected_index=0;v.selected_rate_valid=1;v.selected_rate_c_per_s=-3;
    auto &c=v.cohort;c.enabled=1;c.generation=2;c.begin_ms=2500;c.end_ms=2900;
    c.attempted=c.valid_mask=3;c.sampled_ms[0]=2700;c.sampled_ms[1]=2900;
    for(unsigned i=0;i<2;++i){auto &r=c.reading[i];r.raw=30000+i;r.centi_c=4000-(int)i*100;
        r.c1024=40960-(int)i*1024;r.converted=r.quiescent=1;}
    auto &j=observed.jeita;j.valid=j.full_valid=j.enabled=1;j.temperature_c=30;j.row=7;
    j.raw_soc=7800;j.fcc_ma=4000;j.fv_mv=4480;j.iterm_ma=328;
    observed.effective_policy_valid=observed.effective_policy_enabled=1;observed_raw=c;
    np_control_init(&observed_control,5);observed_control.country_cn=1;
    observed_control.epoch=observed.epoch;observed_control.attachment=observed.attachment;
    observed_control.connector_policy_enabled=1;observed_control.jeita.vote=j;
    observed_control.buck.backend=NP_BUCK_OS4_STOCK_POLICY;
    observed_control.buck.stock.actual[1]=4480;observed_control.buck.stock.actual[3]=1;
    for(auto &meta:observed_control.meta)meta=NpMeta{UINT32_MAX,-100,UINT64_MAX,0,1};
    observed_control.meta[NP_META_CID]=observed.cid;observed_control.meta[NP_META_OTG_PLUGIN]=observed.otg_plugin;
    observed_control.source_online=observed_control.source_online_valid=1;
    observed_control.source_online_at_ms=observed.source_online_at_ms;
    NpConnectorThermal previous=c;previous.generation=1;previous.begin_ms=1500;previous.end_ms=1900;
    previous.sampled_ms[0]=1700;previous.sampled_ms[1]=1900;
    previous.reading[0].centi_c=4300;previous.reading[0].c1024=43*1024;
    previous.reading[1].centi_c=4100;previous.reading[1].c1024=41*1024;
    np_control_connector_sample(&observed_control,&previous,previous.end_ms);
    np_control_connector_sample(&observed_control,&c,c.end_ms);
}
static void append(std::string &records,const char *name,const char *data,size_t used) {
    records+="{\"case\":\"";records+=name;records+="\",\"payload\":";records.append(data,used);records+="}\n";
}
static void history_case(std::string &records,const char *name) {
    char data[QUD_DIAG_BYTES+16];memset(data,0x5a,sizeof(data));size_t used=0;unsigned trunc=0;
    qud_diag_request request={};request.op=QUD_HISTORY;request.arg1=3;
    const unsigned before=policy_copies,others=other_copies;
    int result=submit(nullptr,&request,data,QUD_DIAG_BYTES,&used,&trunc);
    if(result!=QUD_OK||trunc)fprintf(stderr,"H3 capacity failure case=%s result=%d used=%zu trunc=%u\n",name,result,used,trunc);
    assert(result==QUD_OK&&!trunc&&used<QUD_DIAG_BYTES);
    assert(policy_copies==before+1&&other_copies==others);
    for(unsigned i=QUD_DIAG_BYTES;i<sizeof(data);++i)assert(data[i]==0x5a);
    append(records,name,data,used);
}
int main(int argc,char **argv) {
    assert(argc==2&&QUD_DIAG_BYTES==2048&&NP_META_SNAPSHOT_COUNT==14);
    std::string records;healthy();history_case(records,"healthy");
    observed.vote.charge_allowed=observed.vote.decision_complete=0;observed.vote.cooldown_wait=1;
    observed.vote.reason=NP_AB_BOARD_UNAVAILABLE|NP_AB_COOLDOWN_WAIT;
    observed.effective_policy_enabled=0;history_case(records,"incomplete");
    observed.vote.temperature_valid_mask=observed.vote.rate_valid_mask=0;
    observed.vote.selected_rate_valid=0;observed.vote.error=-ESTALE;observed.vote.last_error=-EIO;
    observed.vote.cohort.valid_mask=2;observed.vote.cohort.reading[0].converted=0;
    history_case(records,"withdrawn");
    healthy();observed.vote.rate_valid_mask=0;observed.vote.rate_initialized_mask=3;
    observed.vote.rate_c_per_s[0]=observed.vote.rate_c_per_s[1]=observed.vote.selected_rate_c_per_s=0;
    observed.vote.selected_rate_valid=0;observed.vote.selected_rate_initialized=1;
    history_case(records,"initialized");
    healthy();observed.signals.cid.valid=observed.signals.otg_plugin.valid=0;
    observed.cid.at_ms=observed.otg_plugin.at_ms=1;observed.vote.charge_allowed=0;
    observed.vote.decision_complete=0;observed.vote.cooldown_wait=1;observed.effective_policy_enabled=0;
    history_case(records,"raw_stale");
    healthy();observed.now_ms=observed.source_online_at_ms=UINT64_MAX;
    observed.cid=NpMeta{UINT32_MAX,INT32_MIN,UINT64_MAX,0,1};observed.otg_plugin=observed.cid;
    auto &v=observed.vote;v.now_ms=v.rate_interval_ms=UINT64_MAX;
    v.reason=v.cooldown_reason=UINT32_MAX;v.error=v.last_error=INT32_MIN;
    v.temperature_c[0]=INT32_MAX;v.temperature_c[1]=INT32_MIN;v.effective_temperature_c=INT32_MAX;
    v.rate_c_per_s[0]=v.selected_rate_c_per_s=INT64_MIN;v.rate_c_per_s[1]=INT64_MAX;
    auto &c=v.cohort;c.generation=c.begin_ms=c.end_ms=c.sampled_ms[0]=c.sampled_ms[1]=UINT64_MAX;
    c.error=INT32_MIN;for(auto &r:c.reading){r.raw=UINT16_MAX;r.c1024=r.centi_c=r.error=INT32_MIN;}
    auto &j=observed.jeita;j.temperature_c=j.row=j.raw_soc=j.fcc_ma=j.fv_mv=INT32_MIN;j.iterm_ma=INT32_MAX-30;
    history_case(records,"max_width");

    healthy();char data[QUD_DIAG_BYTES+16];memset(data,0x5a,sizeof(data));size_t used=0;unsigned trunc=0;
    observed.vote.charge_allowed=0;observed.vote.cooldown_wait=1;observed.effective_policy_enabled=0;
    observed_control.connector_antiburn.cooldown_wait=1;
    assert(snapshot(nullptr,data,QUD_DIAG_BYTES,&used,&trunc)==QUD_OK&&!trunc);
    append(records,"snapshot_denied",data,used);
    observed.vote.charge_allowed=1;observed.vote.cooldown_wait=0;observed.effective_policy_enabled=1;
    observed_control.connector_antiburn.cooldown_wait=0;
    assert(snapshot(nullptr,data,QUD_DIAG_BYTES,&used,&trunc)==QUD_OK&&!trunc);
    append(records,"snapshot_allowed",data,used);
    for(unsigned i=QUD_DIAG_BYTES;i<sizeof(data);++i)assert(data[i]==0x5a);
    policy_busy=true;assert(snapshot(nullptr,data,QUD_DIAG_BYTES,&used,&trunc)==QUD_BUSY);policy_busy=false;
    ++observed.epoch;assert(snapshot(nullptr,data,QUD_DIAG_BYTES,&used,&trunc)==QUD_BUSY);--observed.epoch;
    qud_diag_request request={};request.op=QUD_HISTORY;request.arg1=2;
    assert(submit(nullptr,&request,data,QUD_DIAG_BYTES,&used,&trunc)==QUD_OK&&strstr(data,"\"thermal_vote\":true"));
    append(records,"h2_enabled",data,used);
    observed.enabled=0;
    assert(submit(nullptr,&request,data,QUD_DIAG_BYTES,&used,&trunc)==QUD_OK&&strstr(data,"\"thermal_vote\":false"));
    append(records,"h2_disabled",data,used);
    request.arg1=3;assert(submit(nullptr,&request,data,QUD_DIAG_BYTES,&used,&trunc)==QUD_UNSUPPORTED);observed.enabled=1;
    policy_busy=true;assert(submit(nullptr,&request,data,QUD_DIAG_BYTES,&used,&trunc)==QUD_BUSY);policy_busy=false;
    request.arg0=1;assert(submit(nullptr,&request,data,QUD_DIAG_BYTES,&used,&trunc)==QUD_UNSUPPORTED);request.arg0=0;
    request.cursor=1;assert(submit(nullptr,&request,data,QUD_DIAG_BYTES,&used,&trunc)==QUD_UNSUPPORTED);request.cursor=0;
    char tiny[48];memset(tiny,0x5a,sizeof(tiny));assert(submit(nullptr,&request,tiny,32,&used,&trunc)==QUD_FAILED&&trunc);
    for(unsigned i=32;i<sizeof(tiny);++i)assert(tiny[i]==0x5a);
    FILE *file=fopen(argv[1],"wb");assert(file);assert(fwrite(records.data(),1,records.size(),file)==records.size());assert(!fclose(file));
    puts("PASS new H3: one status copy, raw/fresh split, original cohort, null/negative/initialized/max-width rates, effective SNAPSHOT, H2 flag and2048-byte bound");
    return 0;
}
