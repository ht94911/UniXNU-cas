// SPDX-License-Identifier: BSD-2-Clause-Patent
// Execute the real Native/SPMI/Gen4 path using the existing040 MMIO fixture.
#define main original_adc_cases_not_executed
#include "adc_failure040.cpp"
#undef main

namespace {
unsigned cleanup_case,clear_attempts;
bool first_clear_dropped,lose_owner;
int cleanup_read(void *context,uint64_t pa,uint32_t *out) {
    if(lose_owner&&pa==owner_pa){*out=1;return 0;}
    return fixture_read(context,pa,out);
}
int cleanup_write(void *context,uint64_t pa,uint32_t value) {
    const bool clear=pa==writer_pa&&(uint8_t)(value>>4)==0x4b;
    if(clear){
        ++clear_attempts;
        if(clear_attempts==1&&cleanup_case)arm(2,0x4b,cleanup_case==4?3:9);
        if(clear_attempts==2&&(cleanup_case==3||cleanup_case==7))arm(2,0x4b,cleanup_case==7?0:9);
    }
    const int error=fixture_write(context,pa,value);
    if(clear&&clear_attempts==1&&cleanup_case&&cleanup_case!=4){
        first_clear_dropped=true;
        if(cleanup_case==2)model.regs[0][0x4a]=0;
        if(cleanup_case==5)arm(1,0x4a,5);
        if(cleanup_case==6)lose_owner=true;
    }
    return error;
}
void one_request() {
    unsigned requests=0;
    for(const auto &event:model.events)
        if(event.kind=='w'&&event.address==writer_pa&&(uint8_t)(event.value>>4)==0xe5)++requests;
    assert(model.conversion_writes==1&&requests==1+model.cleanup_writes);
}
}

int main(int argc,char **argv) {
    assert(argc==2);cleanup_case=(unsigned)strtoul(argv[1],nullptr,10);assert(cleanup_case<8);
    initialize_fixture();spmi.io.read32=cleanup_read;spmi.io.write32=cleanup_write;
    NpAdcNativeReading reading={};begin_pending(reading);
    const int result=np_adc_native_poll(&reading);
    if(cleanup_case==0){
        assert(result==0&&reading.converted&&reading.quiescent&&!reading.error);
        assert(clear_attempts==1&&model.cleanup_writes==1&&!adc.first_failure.valid);
    } else {
        assert(result==-1&&reading.error==EIO&&!reading.converted&&!reading.raw);
        const auto saved=adc.first_failure;
        assert(saved.valid&&saved.error==EIO&&saved.call==2&&saved.channel==0&&saved.ppid==0x90&&saved.reg==0x4b);
        assert(saved.op==2&&saved.status_valid&&saved.status==(cleanup_case==4?3u:9u));
        assert(saved.touched&&saved.uncertain&&saved.cleanup_started&&saved.async_phase==1);
        assert(fixture_logs[0].find("reg=4b op=2 bytes=1 transfer_error=-5 status_valid=1 status=")!=std::string::npos);
        if(cleanup_case==1||cleanup_case==2){
            assert(reading.quiescent&&!adc.touched&&!adc.uncertain&&!adc.async_phase);
            assert(clear_attempts==(cleanup_case==1?2u:1u)&&model.cleanup_writes==1);
            one_request();
            const auto failed=reading;
            cleanup_case=0;fixture_ms+=1000;
            assert(np_adc_native_begin(0,&reading)==1);
            fixture_ms+=50;model.regs[0][0x4a]=1;
            assert(np_adc_native_poll(&reading)==0&&reading.converted&&reading.quiescent);
            assert(model.conversion_writes==2&&!adc.first_failure.valid);
            reading=failed;
        } else {
            assert(!reading.quiescent&&adc.touched&&adc.uncertain&&adc.cleanup_started);
            assert(clear_attempts==((cleanup_case==3||cleanup_case==7)?2u:1u));
            assert(!model.cleanup_writes);
            const auto writes=model.events.size();NpAdcNativeReading blocked={};
            assert(np_adc_native_begin(0,&blocked)==-1&&blocked.error==EBUSY&&!blocked.quiescent);
            assert(model.events.size()==writes&&memcmp(&saved,&adc.first_failure,sizeof(saved))==0);
        }
    }
    printf("PASS cleanup044 case=%u first_error=%d quiet=%u clear_attempts=%u requests=%u\n",
           (unsigned)strtoul(argv[1],nullptr,10),reading.error,(unsigned)reading.quiescent,clear_attempts,model.conversion_writes);
    dispose_fixture();return 0;
}
