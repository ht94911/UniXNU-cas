// SPDX-License-Identifier: BSD-2-Clause-Patent
// Actual native adapter with mapped fixture pages; no kernel/phone mapping.
#include <cassert>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include "../platform/NezhaTsensNative.cpp"
alignas(4096) static uint32_t pages[NP_TSENS_CONTROLLER_COUNT][1024];
static unsigned calls,variant;
extern "C" vm_offset_t ml_io_map(vm_offset_t pa,vm_size_t size) {
    assert(size==4096&&calls<NP_TSENS_CONTROLLER_COUNT);
    const unsigned c=calls++;
    assert(pa==np_tsens_controllers[c].tm_pa);
    if(variant==1&&c==2)return 0;
    return reinterpret_cast<vm_offset_t>(pages[c]);
}
void IOSleep(unsigned){}
int main(int argc,char **argv) {
    assert(argc==2);variant=(unsigned)strtoul(argv[1],nullptr,10);assert(variant<3);
    for(unsigned c=0;c<NP_TSENS_CONTROLLER_COUNT;++c)
        for(unsigned s=0;s<np_tsens_controllers[c].sensors;++s)
            pages[c][NP_TSENS_STATUS_OFFSET/4+s]=NP_TSENS_VALID_BIT|(c*100+s);
    NpTsensSample sample={};
    if(variant==2) {
        assert(np_tsens_native_sample(nullptr,&sample)==EACCES&&!sample.read_mask&&!calls);
    }
    assert(np_tsens_native_prepare()==(variant==1?ENXIO:0));
    assert(calls==7&&np_tsens_native_prepare()==EALREADY&&calls==7);
    const int result=np_tsens_native_sample(nullptr,&sample);
    assert(result==(variant==1?ENXIO:0));
    for(unsigned i=0;i<55;++i) {
        const auto &r=sample.readings[i];
        if(variant==1&&r.controller==2)assert(!r.read_ok&&!r.valid&&r.io_error==ENXIO);
        else assert(r.valid&&r.read_ok&&!r.io_error&&r.deci_c==r.controller*100+r.sensor);
    }
    uint32_t raw=0x12345678;
    for(unsigned c=0;c<7;++c) {
        const auto &p=np_tsens_controllers[c];
        assert(read_status(nullptr,p.srot_pa,&raw)==EACCES);
        assert(read_status(nullptr,p.tm_pa,&raw)==EACCES);
        assert(read_status(nullptr,p.tm_pa+NP_TSENS_STATUS_OFFSET+1,&raw)==EACCES);
        assert(read_status(nullptr,p.tm_pa+NP_TSENS_STATUS_OFFSET+4*p.sensors,&raw)==EACCES);
        assert(raw==0x12345678);
    }
    assert(read_status(nullptr,np_tsens_controllers[0].tm_pa+NP_TSENS_STATUS_OFFSET,nullptr)==EACCES);
    printf("PASS native TSENS%u: exact seven TM mappings, missing page and status-only access; no SROT/remap/write\n",variant);
}
