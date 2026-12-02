// SPDX-License-Identifier: BSD-2-Clause-Patent
// Verify the added selector through the real USB diagnostic registry.
#define NP_TEST_REAL_USB_REGISTRY
#define main prior_policy_cases_not_executed
#include "diagnostic_connector_policy.cpp"
#undef main
#include "QcomXnuUsbDebug.h"
static NpBoardThermal board_observed;
static bool board_busy;
static unsigned board_copies,request_id;
static std::string records;
extern "C" int np_power_board_thermal_copy(NpBoardThermal *p) {
    ++board_copies;if(board_busy)return 0;*p=board_observed;return 1;
}
extern "C" uint64_t qcom_usb_debug_ticks(void){static uint64_t ticks;return ++ticks;}
extern "C" void qcom_usb_debug_get_status(qcom_usb_debug_status *p){memset(p,0,sizeof(*p));p->rx_generation=17;}
static void exchange(const char *label,qud_diag_request r,unsigned expected) {
    r.provider=9;const unsigned id=++request_id;
    assert(qcom_usb_diag_enqueue(0x400,id,&r,17)==QUD_OK);
    qud_diag_view view={};assert(qcom_usb_diag_result(0x400,id,0,&view)==QUD_OK&&view.pending);
    qcom_usb_diag_service();assert(qcom_usb_diag_result(0x400,id,0,&view)==QUD_OK&&!view.pending);
    assert(view.result==expected&&!view.truncated&&view.total<=QUD_DIAG_BYTES);
    if(expected==QUD_OK){assert(strstr(view.data,"\"type\":\"board_inputs\"")&&strstr(view.data,"\"board_valid\":false"));}
    records+="{\"case\":\"";records+=label;records+="\",\"payload\":";
    if(view.total)records.append(view.data,view.total);else records+="null";
    records+="}\n";
}
int main(int argc,char **argv) {
    assert(argc==2);np_power_diagnostic_start();assert(provider.max_arg0==8&&provider.max_arg1==4);
    board_observed.enabled=1;board_observed.generation=1;
    board_observed.attempted_mask=board_observed.valid_mask=0xff;board_observed.derived_valid=1;
    for(unsigned i=0;i<8;++i){board_observed.raw[i]=(uint16_t)(30000+i);board_observed.input_milli_c[i]=30000+(int)i;board_observed.sampled_ms[i]=1000+i;}
    qud_diag_request r={};r.op=QUD_HISTORY;r.arg1=4;
    exchange("H4-actual-registry-complete",r,QUD_OK);assert(board_copies==1);
    board_observed.valid_mask=0xfe;board_observed.errors[0]=ERANGE;board_observed.derived_valid=0;
    exchange("H4-partial-raw-withdrawn-derived",r,QUD_OK);
    board_observed.generation=board_observed.epoch=board_observed.attachment=UINT64_MAX;
    board_observed.begin_ms=board_observed.end_ms=UINT64_MAX;
    for(unsigned i=0;i<8;++i){board_observed.sampled_ms[i]=UINT64_MAX;board_observed.input_milli_c[i]=INT32_MIN;board_observed.errors[i]=INT32_MIN;board_observed.raw[i]=UINT16_MAX;}
    exchange("H4-width-fits-existing-2048",r,QUD_OK);
    r.arg0=1;exchange("H4-arg0-rejected",r,QUD_UNSUPPORTED);r.arg0=0;r.cursor=1;
    exchange("H4-cursor-rejected",r,QUD_UNSUPPORTED);r.cursor=0;board_busy=true;
    exchange("H4-copy-busy",r,QUD_BUSY);board_busy=false;board_observed.enabled=0;
    exchange("H4-disabled",r,QUD_UNSUPPORTED);r.arg1=5;
    exchange("H5-rejected-before-callback",r,QUD_INVALID);
    FILE *out=fopen(argv[1],"wb");assert(out);assert(fwrite(records.data(),1,records.size(),out)==records.size());assert(!fclose(out));
    printf("PASS new H4 registry/schema/partial/capacity/disabled gates; no old selector checks rerun\n");
}
