// SPDX-License-Identifier: BSD-2-Clause-Patent
// Last EOC observation and exact config ownership on the real Native adapter.
#define main old_adc_cases_not_executed
#include "adc_failure040.cpp"
#undef main

int main(int argc,char **argv) {
    assert(argc==2);const unsigned scenario=(unsigned)strtoul(argv[1],nullptr,10);assert(scenario<8);
    initialize_fixture();NpAdcNativeReading r={};
    assert(np_adc_native_begin(0,&r)==1&&model.conversion_writes==1);
    const uint64_t deadline=adc.async_deadline_ms;
    if(scenario==0)fixture_ms=deadline-1;
    else fixture_ms=deadline+(scenario==6?7:0);
    if(scenario==0){
        assert(np_adc_native_poll(&r)==1&&!r.converted&&!r.raw&&!model.clear_writes);
        fixture_ms=deadline;model.regs[0][0x4a]=1;
    }else if(scenario==1||scenario==2||scenario==3||scenario==4||scenario==5||scenario==6)
        model.regs[0][0x4a]=1;
    if(scenario==3)model.regs[0][0x54]^=1;
    if(scenario==4)arm(1,0x4f,9);
    if(scenario==5)arm(1,0x4a,9);
    if(scenario==2||scenario==7)model.regs[0][0x4a]=0;
    const int result=np_adc_native_poll(&r);
    if(scenario==0||scenario==1||scenario==6){
        assert(result==0&&r.converted&&r.quiescent&&r.raw==0x8234&&!r.error);
        assert(model.conversion_writes==1&&model.clear_writes==1&&model.cleanup_writes==1);
        assert(np_adc_native_stop()==0&&!live_maps());
    }else if(scenario==2||scenario==7){
        assert(result==-1&&r.error==ETIMEDOUT&&!r.converted&&!r.raw&&r.quiescent);
        assert(adc.first_failure.valid&&adc.first_failure.error==ETIMEDOUT);
        assert(model.conversion_writes==1&&model.cleanup_writes==1);
        assert(adc.observed_config_valid&&!adc.observed_config[1]);
        assert(np_adc_native_stop()==0&&!live_maps());
    }else if(scenario==3){
        assert(result==-1&&r.error==EIO&&!r.converted&&!r.raw&&!r.quiescent);
        assert(adc.observed_config_valid&&adc.observed_config[5]!=adc.requested_config[5]);
        assert(!model.clear_writes&&!model.cleanup_writes&&model.conversion_writes==1);
        assert(np_adc_native_stop()==EIO&&live_maps()==5&&!model.clear_writes);
    }else {
        assert(result==-1&&r.error==EIO&&!r.converted&&!r.raw&&r.quiescent);
        assert(adc.first_failure.valid&&adc.first_failure.status==9&&adc.first_failure.error==EIO);
        assert(model.conversion_writes==1&&model.cleanup_writes==1);
        assert(np_adc_native_stop()==0&&!live_maps());
    }
    printf("PASS deadline049 case%u converted=%u error=%d quiescent=%u conversions=%u cleanup=%u\n",
        scenario,r.converted,r.error,r.quiescent,model.conversion_writes,model.cleanup_writes);
    dispose_fixture();return 0;
}
