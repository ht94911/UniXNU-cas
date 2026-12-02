// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse the 040 MMIO fixture; its old case main is never executed.
#include <cstddef>
#define main adc_failure040_original_cases_not_run
#include "adc_failure040.cpp"
#undef main

static_assert(sizeof(NpAdcSpmiV8)==88&&offsetof(NpAdcSpmiV8,last_transfer)==56);
static_assert(offsetof(NpAdcSpmiV8,qtm_restore_attempted)==45);
namespace {
unsigned gpio_case,prepare_writes,restore_writes,gpio_reads;
bool synchronous_conversion;
int gpio_read(void *context,uint64_t pa,uint32_t *out) {
#if NP_GPIO_CURRENT
    if(gpio_case==16&&restore_writes&&pa==owner_pa+4) {
        *out=1;model.events.push_back({'r',pa,1,0});return 0;
    }
#endif
    return fixture_read(context,pa,out);
}
int gpio_write(void *context,uint64_t pa,uint32_t value) {
    const auto reg=(uint8_t)(value>>4);
    const bool gpio=pa==writer_pa+0x200&&reg==0x46;
#if NP_GPIO_CURRENT
    const uint8_t previous=model.regs[1][0x46];
#endif
    const bool restore=gpio&&(uint8_t)model.writer[1].words[0]==spmi.qtm_before;
    if(pa==observer_pa+0x20&&reg==0x46)++gpio_reads;
    if(gpio) {
        if(restore)++restore_writes;else ++prepare_writes;
#if NP_GPIO_CURRENT
        if(restore&&gpio_case&&restore_writes==1&&gpio_case!=15&&gpio_case!=17)
            arm(2,0x46,gpio_case==8?5:gpio_case==9?3:gpio_case==10||gpio_case==19?0:9);
        if(restore&&restore_writes==2&&(gpio_case==5||gpio_case==6||gpio_case==7||gpio_case==18))
            arm(2,0x46,gpio_case==5||gpio_case==18?9:gpio_case==6?3:0);
#endif
    }
    const int error=fixture_write(context,pa,value);
    if(!error&&synchronous_conversion&&pa==writer_pa&&reg==0xe5&&model.regs[0][0x50])
        model.regs[0][0x4a]=1;
#if NP_GPIO_CURRENT
    if(restore&&gpio_case&&restore_writes==1) {
        // Model either an applied dropped write, or the old value remaining.
        if(gpio_case!=1&&gpio_case!=12&&gpio_case!=8&&gpio_case!=9&&gpio_case!=10&&gpio_case!=17&&gpio_case!=19)
            model.regs[1][0x46]=previous;
        if(gpio_case==3)arm(1,0x46,5);
        if(gpio_case==4)model.regs[1][0x46]=(uint8_t)(spmi.qtm_expected^1u);
        if(gpio_case==15)model.regs[1][0x46]=spmi.qtm_expected;
        if(gpio_case==17)arm(1,0x46,9);
    }
    if(restore&&gpio_case==14&&restore_writes==2)
        model.regs[1][0x46]=spmi.qtm_expected;
    if(restore&&gpio_case==18&&restore_writes==2)
        model.regs[1][0x46]=spmi.qtm_expected;
#endif
    return error;
}
void successful_continuous(unsigned channel,NpAdcNativeReading &reading) {
    assert(np_adc_native_begin(channel,&reading)==1);
    fixture_ms+=50;model.regs[0][0x4a]=1;
    assert(np_adc_native_poll(&reading)==0&&reading.converted&&reading.quiescent&&!reading.error);
    assert(reading.raw==0x8234);
}
void no_sdam_replay(unsigned conversions) {
    unsigned requests=0;
    for(const auto &e:model.events)
        if(e.kind=='w'&&e.address==writer_pa&&(uint8_t)(e.value>>4)==0xe5)++requests;
    assert(model.conversion_writes==conversions&&model.clear_writes==conversions&&
           model.cleanup_writes==conversions&&requests==2*conversions);
}
#if NP_GPIO_CURRENT
void first_failure(const NpGen4AdcFailure &saved,unsigned call,int wanted) {
    assert(saved.valid&&saved.call==call&&saved.channel==1&&saved.error==wanted);
    assert(!saved.touched&&!saved.uncertain&&!saved.cleanup_started&&!saved.async_phase);
    assert(memcmp(&saved,&adc.first_failure,sizeof(saved))==0);
    assert(has_log("qtm_before=a8 qtm_expected=28")&&has_log("qtm_restore_attempted="));
    if(gpio_case!=15) {
        assert(saved.transfer_valid&&saved.ppid==0x189&&saved.reg==0x46&&saved.op==(gpio_case==17?1u:2u)&&saved.bytes==1);
        assert(saved.status_valid&&saved.status==(gpio_case==8?5u:gpio_case==9?3u:gpio_case==10||gpio_case==19?0u:9u));
    }
}
void next_generation(NpAdcNativeReading &reading) {
    gpio_case=0;fixture_ms+=1000;
    successful_continuous(0,reading);successful_continuous(1,reading);
    assert(map_count==5&&!unmap_count&&live_maps()==5&&!adc.first_failure.valid);
    no_sdam_replay(3);
}
#endif
}

int main(int argc,char **argv) {
    assert(argc==2);gpio_case=(unsigned)strtoul(argv[1],nullptr,10);assert(gpio_case<20);
    const unsigned requested=gpio_case;
    initialize_fixture();model.regs[1][0x46]=0xa8;
    spmi.io.read32=gpio_read;spmi.io.write32=gpio_write;
    NpAdcNativeReading reading={};NpGen4AdcFailure saved={};
    bool next=false;int stop_result=-1;
    if(gpio_case==0) {
        successful_continuous(0,reading);successful_continuous(1,reading);
        synchronous_conversion=true;
        assert(np_adc_native_read(1,&reading)==0&&reading.converted&&reading.quiescent);
        NpAdcNativeBootProbe probe={};assert(np_adc_native_boot_probe(&probe)==0&&probe.attempted==3&&!probe.stop_error);
        assert(probe.reading[0].converted&&probe.reading[1].converted&&!live_maps());
        assert(prepare_writes==3&&restore_writes==3&&fixture_logs.size()==4);
        no_sdam_replay(5);stop_result=0;
    }
#if NP_GPIO_CURRENT
    else if(gpio_case==11||gpio_case==12) {
        synchronous_conversion=true;
        if(gpio_case==11)assert(np_adc_native_read(1,&reading)==EIO);
        else {
            NpAdcNativeBootProbe probe={};assert(np_adc_native_boot_probe_qtm(&probe)==EIO&&probe.attempted==2&&!probe.stop_error);
            reading=probe.reading[1];stop_result=probe.stop_error;
        }
        saved=adc.first_failure;first_failure(saved,3,EIO);
        assert(reading.error==EIO&&!reading.converted&&reading.quiescent);
        assert(restore_writes==(requested==11?2u:1u)&&!spmi.qtm_owned&&!spmi.qtm_pending&&spmi.qtm_last==spmi.qtm_before);
        no_sdam_replay(1);
        if(requested==11)stop_result=np_adc_native_stop();
        assert(!stop_result&&!live_maps()&&memcmp(&saved,&adc.first_failure,sizeof(saved))==0);
    } else if(gpio_case==13) {
        assert(np_adc_native_begin(1,&reading)==1);fixture_ms+=50;model.regs[0][0x4a]=1;
        stop_result=np_adc_native_stop();saved=adc.first_failure;first_failure(saved,4,EIO);
        assert(!stop_result&&!live_maps()&&!spmi.qtm_owned&&!spmi.qtm_pending);
        assert(restore_writes==2&&has_log("kind=cleanup call=4 channel=1 error=0"));no_sdam_replay(1);
    } else {
        assert(np_adc_native_begin(1,&reading)==1);fixture_ms+=50;model.regs[0][0x4a]=1;
        assert(np_adc_native_poll(&reading)==-1&&!reading.converted&&reading.raw==0);
        const int wanted=gpio_case==8?EACCES:gpio_case==10||gpio_case==19?ETIMEDOUT:EIO;
        assert(reading.error==wanted);saved=adc.first_failure;first_failure(saved,2,wanted);no_sdam_replay(1);
        assert(map_count==5&&!unmap_count&&live_maps()==5);
        if(gpio_case==1||gpio_case==2) {
            assert(reading.quiescent&&!spmi.qtm_owned&&!spmi.qtm_pending&&spmi.qtm_last==spmi.qtm_before);
            assert(restore_writes==(gpio_case==1?1u:2u));
            const auto failed=reading;next_generation(reading);next=true;reading=failed;
        } else {
            assert(!reading.quiescent&&spmi.qtm_owned);
            const unsigned writes=restore_writes;const size_t events=model.events.size();
            NpAdcNativeReading blocked={};assert(np_adc_native_begin(1,&blocked)==-1&&blocked.error==EBUSY);
            assert(model.events.size()==events);
            if(gpio_case==18)model.regs[1][0x46]=spmi.qtm_before;
            if(gpio_case==19)model.writer[1].status=1;
            stop_result=np_adc_native_stop();
            const bool late_confirm=gpio_case==5||gpio_case==6||gpio_case==8||gpio_case==9||gpio_case>=17;
            if(late_confirm)assert(!stop_result&&!live_maps()&&!spmi.qtm_owned&&!spmi.qtm_pending&&spmi.qtm_last==spmi.qtm_before);
            else assert(stop_result&&live_maps()==5&&spmi.qtm_owned);
            assert(restore_writes==writes&&memcmp(&saved,&adc.first_failure,sizeof(saved))==0);
            assert(writes==((gpio_case==5||gpio_case==6||gpio_case==7||gpio_case==14||gpio_case==18)?2u:1u));
            assert(spmi.qtm_pending==(gpio_case==7||gpio_case==10));no_sdam_replay(1);
        }
    }
#else
    else assert(false&&"Frozen41 runs only this one new normal-path comparison");
#endif
    printf("{\"case\":%u,\"reading_error\":%d,\"reading_converted\":%u,\"reading_quiescent\":%u,\"first_error\":%d,\"stop_result\":%d,\"prepare_writes\":%u,\"restore_writes\":%u,\"GPIO_reads\":%u,\"before\":%u,\"expected\":%u,\"last\":%u,\"owned\":%u,\"pending\":%u,\"attempt\":%u,\"next_generation_completed\":%s}\n",
      requested,reading.error,(unsigned)reading.converted,(unsigned)reading.quiescent,saved.error,stop_result,
      prepare_writes,restore_writes,gpio_reads,spmi.qtm_before,spmi.qtm_expected,spmi.qtm_last,
      spmi.qtm_owned,spmi.qtm_pending,spmi.qtm_restore_attempted,next?"true":"false");
    report(requested);dispose_fixture();return 0;
}
