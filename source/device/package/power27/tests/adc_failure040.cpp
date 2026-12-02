// SPDX-License-Identifier: BSD-2-Clause-Patent
// New failure-record cases using the actual Native, Gen4 and SPMI functions.
// The only frozen037 execution is this new fixture's success-I/O comparison.
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#ifndef NP_ADC_NATIVE_SOURCE
#define NP_ADC_NATIVE_SOURCE "../gen4-adc/NezhaAdcNative.cpp"
#endif
#include NP_ADC_NATIVE_SOURCE

namespace {
constexpr uint64_t core_pa=0xc400000,map_pa=0xc403000,owner_pa=0xc42a000;
constexpr uint64_t observer_pa=0xc4c0000,writer_pa=0xc900000;
struct Mapping {uintptr_t va;size_t bytes;} fixture_maps[5];
struct Event {char kind;uint64_t address;uint32_t value;int error;};
struct Channel {uint32_t status=1,words[2]={};};
struct Model {
    uint8_t regs[2][256]={};
    Channel observer[2],writer[2];
    std::vector<Event> events;
    unsigned conversion_writes=0,clear_writes=0,cleanup_writes=0;
    unsigned pauses_us=0,status_reads=0;
    unsigned fault_op=0;uint8_t fault_reg=0;uint32_t fault_status=1;
    bool fault_armed=false,status_read_error=false,hold_clear_eoc=false;
} model;
std::vector<std::string> fixture_logs;
uint64_t fixture_ms=100;
unsigned map_count=0,unmap_count=0;
unsigned live_maps() {unsigned n=0;for(const auto &m:fixture_maps)n+=m.va!=0;return n;}
void dispose_fixture() {
    for(auto &m:fixture_maps)if(m.va){free(reinterpret_cast<void *>(m.va));m={};}
    for(auto &win:windows)win.va=0;
    ready=false;spmi.ready=0;
}
int channel_index(uint64_t pa,uint64_t base,unsigned stride,unsigned offset) {
    for(unsigned i=0;i<2;++i)if(pa==base+stride*i+offset)return (int)i;
    return -1;
}
uint32_t command_status(unsigned op,uint8_t reg) {
    if(model.fault_armed&&model.fault_op==op&&model.fault_reg==reg) {
        model.fault_armed=false;return model.fault_status;
    }
    return 1;
}
void command(unsigned index,bool reading,uint32_t cmd) {
    const auto reg=(uint8_t)(cmd>>4);const unsigned n=(cmd&7)+1;
    Channel &c=reading?model.observer[index]:model.writer[index];
    if(reading) {
        c.words[0]=c.words[1]=0;
        for(unsigned i=0;i<n;++i)c.words[i/4]|=(uint32_t)model.regs[index][reg+i]<<(8*(i%4));
    } else {
        for(unsigned i=0;i<n;++i)model.regs[index][reg+i]=(uint8_t)(c.words[i/4]>>(8*(i%4)));
        if(index==0&&reg==0x4b)++model.clear_writes;
        if(index==0&&reg==0xe5) {
            model.regs[0][0x45]=1;model.regs[0][0xe5]=0;
            if(model.regs[0][0x50])++model.conversion_writes;
            else {++model.cleanup_writes;if(!model.hold_clear_eoc)model.regs[0][0x4a]=0;}
        }
    }
    c.status=command_status(reading?1u:2u,reg);
}
int fixture_read(void *,uint64_t pa,uint32_t *out) {
    uint32_t value=0;int index=-1;
    if(pa==core_pa)value=0x80000000u;
    else if(pa==core_pa+4)value=16;
    else if(pa>=map_pa&&pa<map_pa+64) {
        const unsigned i=(unsigned)((pa-map_pa)/4);
        value=i==0?0x90:i==1?0x189:0;
    } else if(pa>=owner_pa&&pa<owner_pa+64)value=0;
    else if((index=channel_index(pa,observer_pa,0x20,8))>=0||
            (index=channel_index(pa,writer_pa,0x200,8))>=0) {
        ++model.status_reads;
        if(model.status_read_error) {
            model.status_read_error=false;*out=0xa5a5a5a5u;
            model.events.push_back({'r',pa,0xa5a5a5a5u,EACCES});return EACCES;
        }
        value=pa>=writer_pa?model.writer[index].status:model.observer[index].status;
    } else if((index=channel_index(pa,observer_pa,0x20,0x18))>=0)value=model.observer[index].words[0];
    else if((index=channel_index(pa,observer_pa,0x20,0x1c))>=0)value=model.observer[index].words[1];
    else assert(false&&"Unexpected ADC read outside its known mappings");
    *out=value;model.events.push_back({'r',pa,value,0});return 0;
}
int fixture_write(void *,uint64_t pa,uint32_t value) {
    model.events.push_back({'w',pa,value,0});int index;
    if((index=channel_index(pa,observer_pa,0x20,0))>=0)command((unsigned)index,true,value);
    else if((index=channel_index(pa,writer_pa,0x200,0))>=0)command((unsigned)index,false,value);
    else if((index=channel_index(pa,writer_pa,0x200,0x10))>=0)model.writer[index].words[0]=value;
    else if((index=channel_index(pa,writer_pa,0x200,0x14))>=0)model.writer[index].words[1]=value;
    else assert(false&&"Unexpected ADC write outside its known mappings");
    return 0;
}
void fixture_pause(void *,unsigned us) {model.pauses_us+=us;model.events.push_back({'p',0,us,0});}
void initialize_fixture() {
    model.regs[0][0x45]=1;model.regs[0][0x5c]=0x34;model.regs[0][0x5d]=0x82;
    model.regs[1][0x46]=0x80;
    assert(np_adc_native_init()==0&&live_maps()==5);
    // The real adapter owns these callback objects. Substitute a local MMIO
    // model only after its real map/owner qualification; no production hook.
    spmi.io={nullptr,fixture_read,fixture_write,fixture_pause};
}
#if NP_DIAG_CURRENT
void arm(unsigned op,uint8_t reg,uint32_t status) {
    model.fault_op=op;model.fault_reg=reg;model.fault_status=status;model.fault_armed=true;
}
#endif
void begin_pending(NpAdcNativeReading &reading) {
    assert(np_adc_native_begin(0,&reading)==1&&model.conversion_writes==1);
    fixture_ms+=50;model.regs[0][0x4a]=1;
}
#if NP_DIAG_CURRENT
void first(unsigned call,unsigned op,uint8_t reg,uint32_t status,int error,bool status_valid=true) {
    const auto &f=adc.first_failure;
    assert(f.valid&&f.call==call&&f.channel==0&&f.error==error);
    assert(f.transfer_valid&&f.ppid==0x90&&f.reg==reg&&f.op==op);
    assert(f.status_valid==status_valid&&f.status==status);
    assert(!fixture_logs.empty()&&fixture_logs[0].find("kind=sample")!=std::string::npos);
}
bool has_log(const char *part) {
    for(const auto &line:fixture_logs)if(line.find(part)!=std::string::npos)return true;
    return false;
}
#endif
void report(unsigned variant) {
    printf("{\"case\":%u,\"maps\":%u,\"unmaps\":%u,\"conversion_writes\":%u,\"clear_writes\":%u,\"cleanup_writes\":%u,\"pause_us\":%u,\"status_reads\":%u,\"log_count\":%zu,\"events\":[",
      variant,map_count,unmap_count,model.conversion_writes,model.clear_writes,model.cleanup_writes,
      model.pauses_us,model.status_reads,fixture_logs.size());
    bool comma=false;
    for(const auto &event:model.events) {
        printf("%s[\"%c\",%llu,%u,%d]",comma?",":"",event.kind,
          (unsigned long long)event.address,event.value,event.error);comma=true;
    }
    printf("],\"logs\":[");comma=false;
    for(const auto &line:fixture_logs) {
        printf("%s\"",comma?",":"");
        for(char c:line) {
            if(c=='\n')printf("\\n");
            else if(c=='\r')printf("\\r");
            else if(c=='\\'||c=='\"')printf("\\%c",c);
            else putchar(c);
        }
        putchar('\"');comma=true;
    }
    printf("]}\n");
}
}
void IOLog(const char *format,...) {
    char text[1024];va_list args;va_start(args,format);
    const int n=vsnprintf(text,sizeof(text),format,args);va_end(args);
    assert(n>0&&(size_t)n<sizeof(text));fixture_logs.emplace_back(text,(size_t)n);
}
extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t pa,vm_size_t bytes,uint32_t) {
    static const uint64_t addresses[]={core_pa,map_pa,owner_pa,observer_pa,writer_pa};
    unsigned i=0;while(i<5&&addresses[i]!=pa)++i;
    assert(i<5&&!fixture_maps[i].va);auto *words=static_cast<uint32_t *>(calloc(1,bytes));assert(words);
    fixture_maps[i]={reinterpret_cast<uintptr_t>(words),bytes};++map_count;
    if(i==0){words[0]=0x80000000u;words[1]=16;}
    if(i==1){words[0]=0x90;words[1]=0x189;}
    return reinterpret_cast<vm_offset_t>(words);
}
extern "C" void ml_io_unmap(vm_offset_t va,vm_size_t bytes) {
    for(auto &m:fixture_maps)if(m.va==va){assert(m.bytes==bytes);free(reinterpret_cast<void *>(va));m={};++unmap_count;return;}
    assert(false);
}
#ifndef NP_ADC_FIXTURE_PAUSE
#define NP_ADC_FIXTURE_PAUSE fixture_pause
#endif
extern "C" void delay(int us) {assert(us>0);NP_ADC_FIXTURE_PAUSE(nullptr,(unsigned)us);}
extern "C" void absolutetime_to_nanoseconds(uint64_t,uint64_t *out) {*out=fixture_ms*1000000;}
int main(int argc,char **argv) {
    assert(argc==2);const auto variant=(unsigned)strtoul(argv[1],nullptr,10);assert(variant<9);
    initialize_fixture();NpAdcNativeReading reading={};
    if(variant==0) {
        begin_pending(reading);assert(np_adc_native_poll(&reading)==0&&reading.converted&&reading.quiescent);
        assert(reading.raw==0x8234&&model.clear_writes==1&&model.cleanup_writes==1);
        assert(np_adc_native_stop()==0&&live_maps()==0&&fixture_logs.empty());
    }
#if NP_DIAG_CURRENT
    else if(variant==6) {
        arm(2,0x4f,3);assert(np_adc_native_begin(0,&reading)==-1&&reading.error==EIO&&!reading.quiescent);
        first(1,2,0x4f,3,EIO);assert(adc.first_failure.touched&&adc.first_failure.uncertain&&!adc.first_failure.async_phase);
        const auto saved=adc.first_failure;assert(np_adc_native_stop()==0&&!live_maps());
        assert(memcmp(&saved,&adc.first_failure,sizeof(saved))==0&&model.conversion_writes==0&&model.clear_writes==0);
        assert(has_log("kind=cleanup call=4 channel=0 error=0"));
    } else {
        begin_pending(reading);
        if(variant==1)arm(1,0x4a,3);
        if(variant==2)model.status_read_error=true;
        if(variant==3||variant==5)arm(2,0x4b,3);
        if(variant==4)model.hold_clear_eoc=true;
        if(variant==7)arm(1,0x5c,9);
        if(variant==8)arm(1,0x4a,0);
        assert(np_adc_native_poll(&reading)==-1&&!reading.converted&&!reading.quiescent&&reading.raw==0);
        const int wanted=variant==2?EACCES:variant==8?ETIMEDOUT:EIO;assert(reading.error==wanted);
        const uint8_t reg=variant==3||variant==5?0x4b:variant==7?0x5c:0x4a;
        first(2,variant==3||variant==5?2:1,reg,variant==2||variant==8?0:variant==4?1:variant==7?9:3,wanted,variant!=2);
        const auto saved=adc.first_failure;
        assert(saved.touched&&saved.uncertain&&saved.async_phase==1);
        assert(saved.cleanup_started==(variant==3||variant==4||variant==5));
        if(variant==4)assert(saved.transfer_error==0);
        if(variant==1) {
            arm(1,0x45,9);assert(np_adc_native_stop()==EIO&&live_maps()==5);
            assert(has_log("kind=cleanup call=4 channel=0 error=5"));
            assert(has_log("ppid=90 reg=45 op=1 bytes=1 transfer_error=-5 status_valid=1 status=9"));
        } else if(variant==3||variant==4) {
            assert(np_adc_native_stop()==EIO&&live_maps()==5&&model.clear_writes==1);
            assert(model.cleanup_writes==(variant==4?1u:0u));
        } else if(variant==5) {
            model.regs[0][0x45]=0x80;model.regs[0][0xe5]=1;
            assert(np_adc_native_stop()==ETIMEDOUT&&model.pauses_us==15000&&live_maps()==5);
            assert(model.clear_writes==1&&model.cleanup_writes==0);
        } else {
            assert(np_adc_native_stop()==0&&live_maps()==0&&model.clear_writes==1&&model.cleanup_writes==1);
            if(variant==8)assert(model.pauses_us==1000);
        }
        assert(memcmp(&saved,&adc.first_failure,sizeof(saved))==0);
        if(live_maps()) {
            const auto before=model.events.size();assert(np_adc_native_begin(0,&reading)==-1&&reading.error==EBUSY);
            assert(model.events.size()==before&&memcmp(&saved,&adc.first_failure,sizeof(saved))==0);
        }
        assert(model.conversion_writes==1&&fixture_logs.size()==2);
    }
#else
    else assert(false&&"Frozen comparison only executes the new success fixture");
#endif
    report(variant);dispose_fixture();return 0;
}
