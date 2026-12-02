// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse the040 MMIO fixture; its original case main is compiled but never run.
#define main adc_failure040_original_cases_not_run
#include "adc_failure040.cpp"
#undef main

namespace {
unsigned recovery_case;
bool after_dropped_status;
int recovery_read(void *context,uint64_t pa,uint32_t *out) {
    const int error=fixture_read(context,pa,out);
    if(!error&&pa==writer_pa+8&&*out==9&&!after_dropped_status) {
        after_dropped_status=true;
        if(recovery_case==3)model.status_read_error=true;
        if(recovery_case==5)arm(2,0x46,5);
    }
    return error;
}
int recovery_write(void *context,uint64_t pa,uint32_t value) {
    const int error=fixture_write(context,pa,value);
    if(!error&&recovery_case==2&&pa==writer_pa&&
       (uint8_t)(value>>4)==0xe5&&model.writer[0].status==9) {
        model.regs[0][0x45]=0x80;model.regs[0][0xe5]=1;
    }
    return error;
}
void successful_sample(unsigned channel,NpAdcNativeReading &reading) {
    assert(np_adc_native_begin(channel,&reading)==1);
    fixture_ms+=50;model.regs[0][0x4a]=1;
    assert(np_adc_native_poll(&reading)==0&&reading.converted&&reading.quiescent&&!reading.error);
    assert(reading.raw==0x8234);
}
void check_first(const NpGen4AdcFailure &saved) {
    assert(saved.valid&&saved.call==2&&saved.channel==1&&saved.error==EIO);
    assert(saved.touched&&saved.uncertain&&saved.cleanup_started&&saved.async_phase==1);
    assert(saved.transfer_valid&&saved.ppid==0x90&&saved.reg==0xe5&&saved.op==2&&saved.bytes==1);
    assert(saved.transfer_error==-EIO&&saved.status_valid&&saved.status==9);
    assert(fixture_logs[0].find("kind=sample call=2 channel=1 error=5")!=std::string::npos);
    assert(memcmp(&saved,&adc.first_failure,sizeof(saved))==0);
}
void check_no_cleanup_replay() {
    assert(model.conversion_writes==1&&model.clear_writes==1&&model.cleanup_writes==1);
    unsigned requests=0;
    for(const auto &event:model.events)
        if(event.kind=='w'&&event.address==writer_pa&&(uint8_t)(event.value>>4)==0xe5)++requests;
    assert(requests==2); // original conversion and original cleanup, each once
}
void check_retained(const NpGen4AdcFailure &saved) {
    assert(live_maps()==5&&map_count==5&&!unmap_count&&spmi.qtm_owned);
    const size_t before=model.events.size();NpAdcNativeReading blocked={};
    assert(np_adc_native_begin(1,&blocked)==-1&&blocked.error==EBUSY&&!blocked.quiescent);
    assert(model.events.size()==before&&memcmp(&saved,&adc.first_failure,sizeof(saved))==0);
}
}

int main(int argc,char **argv) {
    assert(argc==2);recovery_case=(unsigned)strtoul(argv[1],nullptr,10);assert(recovery_case<6);
    initialize_fixture();NpAdcNativeReading reading={};NpGen4AdcFailure saved={};
    bool next_generation_completed=false;
    if(recovery_case==0) {
        successful_sample(0,reading);successful_sample(1,reading);
        assert(model.conversion_writes==2&&model.clear_writes==2&&model.cleanup_writes==2);
        assert(!spmi.qtm_owned&&!spmi.qtm_pending&&model.regs[1][0x46]==0x80);
        assert(np_adc_native_stop()==0&&!live_maps()&&fixture_logs.empty());
    } else {
        spmi.io.read32=recovery_read;spmi.io.write32=recovery_write;
        assert(np_adc_native_begin(1,&reading)==1&&spmi.qtm_owned&&model.regs[1][0x46]==0);
        fixture_ms+=50;model.regs[0][0x4a]=1;
        if(recovery_case==4)model.hold_clear_eoc=true;
        arm(2,0xe5,9);
        assert(np_adc_native_poll(&reading)==-1&&reading.error==EIO&&!reading.converted&&reading.raw==0);
        saved=adc.first_failure;check_first(saved);check_no_cleanup_replay();
        assert(model.regs[0][0x50]==0&&live_maps()==5&&map_count==5&&!unmap_count);
        if(recovery_case==1) {
            assert(reading.quiescent&&!adc.touched&&!adc.uncertain&&!adc.async_phase);
            assert(!spmi.qtm_owned&&!spmi.qtm_pending&&model.regs[1][0x46]==0x80);
            assert(has_log("kind=cleanup call=2 channel=1 error=0")&&fixture_logs.size()==2);
            const auto failed=reading;
            fixture_ms+=1000;
            successful_sample(0,reading);successful_sample(1,reading);
            next_generation_completed=true;
            assert(map_count==5&&!unmap_count&&live_maps()==5&&!adc.first_failure.valid);
            assert(model.conversion_writes==3&&model.clear_writes==3&&model.cleanup_writes==3);
            assert(fixture_logs.size()==2);
            reading=failed; // report the failed cohort separately from the next generation
        } else {
            assert(!reading.quiescent&&adc.first_failure.error==EIO);
            check_retained(saved);
            if(recovery_case==2) {
                assert(adc.touched&&adc.uncertain&&model.pauses_us==15000);
                assert(has_log("kind=cleanup call=2 channel=1 error=110"));
            } else if(recovery_case==3) {
                assert(adc.touched&&adc.uncertain);
                assert(has_log("kind=cleanup call=2 channel=1 error=13"));
            } else if(recovery_case==4) {
                assert(adc.touched&&adc.uncertain&&adc.cleanup_started&&model.regs[0][0x4a]==1);
                assert(has_log("kind=cleanup call=2 channel=1 error=5"));
            } else {
                assert(!adc.touched&&!adc.uncertain&&spmi.qtm_restore_attempted&&spmi.qtm_owned);
                assert(has_log("kind=cleanup call=2 channel=1 error=0"));
                assert(has_log("kind=cleanup call=2 channel=1 error=13")&&fixture_logs.size()==3);
            }
            assert(has_log("first_valid=1 first_error=5"));check_no_cleanup_replay();
        }
    }
    printf("{\"case\":%u,\"reading_error\":%d,\"reading_quiescent\":%u,\"reading_converted\":%u,\"first_error\":%d,\"first_cleanup_started\":%u,\"next_generation_completed\":%s,\"qtm_owned\":%u}\n",
      recovery_case,reading.error,(unsigned)reading.quiescent,(unsigned)reading.converted,saved.error,
      (unsigned)saved.cleanup_started,next_generation_completed?"true":"false",(unsigned)spmi.qtm_owned);
    report(recovery_case);dispose_fixture();return 0;
}
