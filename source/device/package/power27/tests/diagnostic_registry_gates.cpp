// SPDX-License-Identifier: BSD-2-Clause-Patent
// This main uses the actual selected USB registry, never direct submit().
#define NP_TEST_REAL_USB_REGISTRY
#define main old_H3_cases_not_executed
#include "diagnostic_connector_policy.cpp"
#undef main
#include "QcomXnuUsbDebug.h"
static constexpr uint64_t session=0x400;
static constexpr uint32_t usb_generation=17;
static unsigned request_id,cases;
static uint64_t ticks;
extern "C" uint64_t qcom_usb_debug_ticks(void){return ++ticks;}
extern "C" void qcom_usb_debug_get_status(qcom_usb_debug_status *out) {
    memset(out,0,sizeof(*out));out->rx_generation=usb_generation;
}
static std::string records;
static void exchange(const char *label,qud_diag_request request,unsigned expected,const char *type=nullptr) {
    request.provider=9;const unsigned id=++request_id;
    assert(qcom_usb_diag_enqueue(session,id,&request,usb_generation)==QUD_OK);
    qud_diag_view view={};assert(qcom_usb_diag_result(session,id,0,&view)==QUD_OK&&view.pending);
    qcom_usb_diag_service();assert(qcom_usb_diag_result(session,id,0,&view)==QUD_OK&&!view.pending);
    if(view.result!=expected)fprintf(stderr,"Registry gate %s: result=%u expected=%u\n",label,view.result,expected);
    assert(view.result==expected&&view.provider==9&&view.provider_version==1&&view.total<=QUD_DIAG_BYTES&&!view.truncated);
    if(type){assert(view.total&&strstr(view.data,type));}
    records+="{\"case\":\"";records+=label;records+="\",\"result\":"+std::to_string(view.result);
    records+=",\"payload\":";if(view.total)records.append(view.data,view.total);else records+="null";
    records+="}\n";++cases;
}
int main(int argc,char **argv) {
    assert(argc==2);healthy();observed_tsens.enabled=1;observed_tsens.generation=2;
    observed_tsens.begin_ms=100;observed_tsens.end_ms=200;
    np_power_diagnostic_start();assert(provider.max_arg0==8&&provider.max_arg1==3);
    qud_diag_request request={};request.op=QUD_HISTORY;request.arg1=1;
    unsigned copied=other_copies;exchange("H1-registry-to-callback",request,QUD_OK,"\"type\":\"tsens\"");assert(other_copies==copied+1);
    request.arg1=2;copied=other_copies;exchange("H2-registry-to-callback",request,QUD_OK,"\"type\":\"connectors\"");assert(other_copies==copied+1);
    request.arg1=3;copied=policy_copies;exchange("H3-registry-to-callback",request,QUD_OK,"\"type\":\"connector_policy\"");assert(policy_copies==copied+1);
    request.arg1=4;copied=policy_copies;unsigned others=other_copies;
    exchange("selector4-rejected-before-callback",request,QUD_INVALID);assert(policy_copies==copied&&other_copies==others);
    request.arg1=2;request.arg0=1;exchange("H2-nonzero-arg0-handler-reject",request,QUD_UNSUPPORTED);
    request.arg0=0;request.cursor=1;exchange("H2-cursor-handler-reject",request,QUD_UNSUPPORTED);
    request.arg1=3;exchange("H3-cursor-handler-reject",request,QUD_UNSUPPORTED);
    request.cursor=0;request.arg0=1;exchange("H3-nonzero-arg0-handler-reject",request,QUD_UNSUPPORTED);
    request.arg0=7;request.arg1=1;exchange("H1-controller7-handler-reject",request,QUD_UNSUPPORTED);
    request.arg0=0;request.arg1=3;observed.enabled=0;
    exchange("H3-feature-off-handler-reject",request,QUD_UNSUPPORTED);observed.enabled=1;
    request.op=QUD_CONFIG;request.arg0=2;request.arg1=1;
    exchange("CONFIG-arg1-preserved-zero-only",request,QUD_UNSUPPORTED);assert(lifecycle_requests==0);
    request.arg1=0;exchange("CONFIG2-valid-registry-to-callback",request,QUD_OK,"\"queued\":true");assert(lifecycle_requests==1&&last_lifecycle==0);
    FILE *file=fopen(argv[1],"wb");assert(file);assert(fwrite(records.data(),1,records.size(),file)==records.size());assert(!fclose(file));
    printf("PASS %u new registry gates: actual enqueue/service/result-to-PowerDiagnostic, selectors1/2/3 and retained handler restrictions\n",cases);
}
