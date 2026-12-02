// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include "../platform/NezhaPowerDiagnostic.cpp"
static NpTsensThermal observed;
static bool busy;
extern "C" int np_power_connector_copy(NpConnectorThermal *p){memset(p,0,sizeof(*p));return 1;}
extern "C" int np_power_connector_policy_copy(NpConnectorPolicyStatus *p){memset(p,0,sizeof(*p));return 1;}
extern "C" int np_power_tsens_copy(NpTsensThermal *p){if(busy)return 0;*p=observed;return 1;}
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
    observed.begin_ms=UINT64_MAX-1;observed.end_ms=UINT64_MAX;observed.error=INT32_MIN;
    for(unsigned i=0;i<55;++i) {
        auto &r=observed.sample.readings[i];r.raw=UINT32_MAX;r.deci_c=-15;r.read_ok=r.valid=1;r.io_error=INT32_MIN;
    }
    std::string output;
    qud_diag_request request={};request.op=QUD_HISTORY;request.arg1=1;
    for(unsigned group=0;group<7;++group) {
        request.arg0=group;char data[QUD_DIAG_BYTES+16];memset(data,0x5a,sizeof(data));size_t used=0;unsigned truncated=0;
        assert(submit(nullptr,&request,data,QUD_DIAG_BYTES,&used,&truncated)==QUD_OK);
        assert(!truncated&&used<QUD_DIAG_BYTES);for(unsigned i=QUD_DIAG_BYTES;i<sizeof(data);++i)assert(data[i]==0x5a);
        output.append(data,used);output+='\n';
    }
    observed.sample.readings[0].valid=observed.sample.readings[0].read_ok=0;observed.sample.readings[0].deci_c=INT32_MIN;
    request.arg0=0;char data[QUD_DIAG_BYTES];size_t used=0;unsigned truncated=0;
    assert(submit(nullptr,&request,data,sizeof(data),&used,&truncated)==QUD_OK&&strstr(data,"null"));
    output.append(data,used);output+='\n';
    busy=true;assert(submit(nullptr,&request,data,sizeof(data),&used,&truncated)==QUD_BUSY);busy=false;
    observed.enabled=0;assert(submit(nullptr,&request,data,sizeof(data),&used,&truncated)==QUD_UNSUPPORTED);observed.enabled=1;
    request.arg0=7;assert(submit(nullptr,&request,data,sizeof(data),&used,&truncated)==QUD_UNSUPPORTED);request.arg0=0;
    request.cursor=1;assert(submit(nullptr,&request,data,sizeof(data),&used,&truncated)==QUD_UNSUPPORTED);request.cursor=0;
    request.arg1=2;assert(submit(nullptr,&request,data,sizeof(data),&used,&truncated)==QUD_UNSUPPORTED);request.arg1=1;
    char tiny[48];memset(tiny,0x5a,sizeof(tiny));assert(submit(nullptr,&request,tiny,32,&used,&truncated)==QUD_FAILED&&truncated);
    for(unsigned i=32;i<sizeof(tiny);++i)assert(tiny[i]==0x5a);
    FILE *out=fopen(argv[1],"wb");assert(out);assert(fwrite(output.data(),1,output.size(),out)==output.size());assert(!fclose(out));
    puts("PASS new TSENS provider: 7 bounded groups, negative/null/max-width, busy/off/invalid selector/truncation; no MMIO or control");
}
