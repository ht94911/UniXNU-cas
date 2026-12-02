// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include "../platform/NezhaPowerDiagnostic.cpp"
static NpConnectorThermal observed;
static bool busy;
extern "C" int np_power_connector_copy(NpConnectorThermal *p){if(busy)return 0;*p=observed;return 1;}
extern "C" int np_power_connector_policy_copy(NpConnectorPolicyStatus *p){memset(p,0,sizeof(*p));return 1;}
extern "C" int np_power_tsens_copy(NpTsensThermal *){return 0;}
extern "C" int np_power_control_copy(NpPowerControl *){return 0;}
extern "C" int np_power_auth_copy(NpAuthStatus *){return 0;}
extern "C" int np_power_log_status(NpPowerLogStatus *){return 0;}
extern "C" int np_power_identity_copy(NpGaugeIdentity *){return 0;}
extern "C" int np_power_thermal_copy(NpPackThermal *){return 0;}
extern "C" int np_power_control_request(unsigned){assert(false);return -1;}
extern "C" int np_power_lifecycle_request(unsigned){assert(false);return -1;}
extern "C" int nezha_power27_lifecycle(void){return 1;}
extern "C" int np_power_history_copy(uint64_t,unsigned,NpPowerHistoryRecord *,unsigned *,uint64_t *,uint64_t *){return -1;}
extern "C" int qcom_usb_diag_register(const qud_diag_provider *){return 1;}
void IOSleep(unsigned){}
int main(int argc,char **argv) {
    assert(argc==2);observed.enabled=1;observed.generation=UINT64_MAX;
    observed.begin_ms=UINT64_MAX-1;observed.end_ms=UINT64_MAX;observed.sampled_ms[0]=observed.begin_ms;
    observed.sampled_ms[1]=observed.end_ms;observed.error=INT32_MIN;observed.attempted=3;observed.valid_mask=3;
    for(auto &r:observed.reading){r.raw=UINT16_MAX;r.c1024=r.centi_c=INT32_MIN;r.error=INT32_MIN;r.converted=r.quiescent=1;}
    std::string output;qud_diag_request request={};request.op=QUD_HISTORY;request.arg1=2;
    char data[QUD_DIAG_BYTES+16];memset(data,0x5a,sizeof(data));size_t used=0;unsigned truncated=0;
    assert(submit(nullptr,&request,data,QUD_DIAG_BYTES,&used,&truncated)==QUD_OK&&!truncated&&used<QUD_DIAG_BYTES);
    for(unsigned i=QUD_DIAG_BYTES;i<sizeof(data);++i)assert(data[i]==0x5a);
    output.append(data,used);output+='\n';
    observed.valid_mask=2;observed.reading[0].converted=0;
    assert(submit(nullptr,&request,data,QUD_DIAG_BYTES,&used,&truncated)==QUD_OK&&strstr(data,"null,null"));output.append(data,used);output+='\n';
    busy=true;assert(submit(nullptr,&request,data,QUD_DIAG_BYTES,&used,&truncated)==QUD_BUSY);busy=false;
    observed.enabled=0;assert(submit(nullptr,&request,data,QUD_DIAG_BYTES,&used,&truncated)==QUD_UNSUPPORTED);observed.enabled=1;
    request.arg0=1;assert(submit(nullptr,&request,data,QUD_DIAG_BYTES,&used,&truncated)==QUD_UNSUPPORTED);request.arg0=0;
    request.cursor=1;assert(submit(nullptr,&request,data,QUD_DIAG_BYTES,&used,&truncated)==QUD_UNSUPPORTED);request.cursor=0;
    char tiny[48];memset(tiny,0x5a,sizeof(tiny));assert(submit(nullptr,&request,tiny,32,&used,&truncated)==QUD_FAILED&&truncated);
    for(unsigned i=32;i<sizeof(tiny);++i)assert(tiny[i]==0x5a);
    FILE *out=fopen(argv[1],"wb");assert(out);assert(fwrite(output.data(),1,output.size(),out)==output.size());assert(!fclose(out));
    puts("PASS new connector provider: bounded pair, null/negative/max-width, busy/off/selectors/truncation; no IO");
}
