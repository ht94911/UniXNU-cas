// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse only the retained mapping/QTM fixtures; their old main is not run.
#define main prior_native_cases_not_executed
#define np_gen4_adc_init prior_mock_adc_init
#define np_gen4_adc_read prior_mock_adc_read
#define np_gen4_adc_quiesce prior_mock_adc_quiesce
#define np_adc_spmi_v8_read prior_mock_spmi_read
#define np_adc_spmi_v8_write prior_mock_spmi_write
#include "native_qtm_cases.cpp"
#undef main
#undef np_gen4_adc_init
#undef np_gen4_adc_read
#undef np_gen4_adc_quiesce
#undef np_adc_spmi_v8_read
#undef np_adc_spmi_v8_write
static uint8_t regs[256];
static unsigned submitted,cleanups;
static uint64_t native_ms=100;
extern "C" void absolutetime_to_nanoseconds(uint64_t,uint64_t *out){*out=native_ms*1000000;}
extern "C" int np_adc_spmi_v8_read(void *context,uint16_t id,uint8_t reg,uint8_t *out,unsigned n) {
    if(id==0x189){assert(reg==0x46&&n==1);*out=static_cast<NpAdcSpmiV8 *>(context)->qtm_owned?0:0x80;return 0;}
    assert(id==0x90&&reg+n<=256);memcpy(out,regs+reg,n);return 0;
}
extern "C" int np_adc_spmi_v8_write(void *,uint16_t id,uint8_t reg,const uint8_t *bytes,unsigned n) {
    assert(id==0x90&&reg+n<=256);memcpy(regs+reg,bytes,n);
    if(reg==0xe5){regs[0xe5]=0;regs[0x45]=1;if(regs[0x50])++submitted;else{++cleanups;regs[0x4a]=0;}}
    return 0;
}
int main(int argc,char **argv) {
    assert(argc==2);const unsigned variant=(unsigned)strtoul(argv[1],nullptr,10);assert(variant<5);
    reset(variant==4?1:0);regs[0x45]=1;regs[0x5c]=0x34;regs[0x5d]=0x82;
    NpAdcNativeReading r={};
    if(variant==4){assert(np_adc_native_begin(0,&r)==-1&&r.error==ENOMEM&&r.quiescent&&!submitted&&!live_maps());return 0;}
    if(variant==2){
        regs[0x4a]=1;assert(np_adc_native_begin(1,&r)==-1&&r.error==EBUSY&&r.quiescent&&!r.converted);
        assert(prepared==1&&restored==1&&!submitted);assert(np_adc_native_stop()==0&&!live_maps());return 0;
    }
    const unsigned channel=variant==3?1:0;
    assert(np_adc_native_begin(channel,&r)==1&&!r.converted&&submitted==1);
    if(variant==1){
        assert(np_adc_native_begin(1,&r)==-1&&r.error==EBUSY&&!r.quiescent&&prepared==0&&submitted==1);
    }
    native_ms+=50;assert(np_adc_native_poll(&r)==1&&!r.converted&&submitted==1);
    regs[0x4a]=1;native_ms+=50;
    if(variant==3)restore_error=EIO;
    const int result=np_adc_native_poll(&r);
    if(variant==3){
        assert(result==-1&&r.error==EIO&&!r.quiescent&&!r.converted&&cleanups==1&&prepared==1&&restored==0);
        assert(np_adc_native_stop()==EIO&&live_maps()==5&&submitted==1);
        resolved=true;assert(np_adc_native_stop()==0&&!live_maps()&&submitted==1&&cleanups==1);return 0;
    }
    assert(result==0&&r.converted&&r.quiescent&&r.raw==0x8234&&cleanups==1);
    if(!variant){
        assert(np_adc_native_begin(1,&r)==1&&prepared==1&&submitted==2);regs[0x4a]=1;native_ms+=50;
        assert(np_adc_native_poll(&r)==0&&r.converted&&r.quiescent&&restored==1&&cleanups==2);
    }
    assert(np_adc_native_stop()==0&&!live_maps());
    printf("PASS new native continuation%u: one submission, exact QTM restore and validated publication\n",variant);
}
