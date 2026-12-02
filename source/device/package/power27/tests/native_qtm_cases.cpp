// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the actual native adapter with local mappings and the already
// separately tested conversion core's result contract. No hardware access.
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <machine/machine_routines.h>
extern "C" {
#include "NezhaAdcNative.h"
#include "NezhaGen4Adc.h"
#include "NezhaGen4Ntc.h"
#include "NezhaAdcSpmiV8.h"
}

namespace {
struct Mapping { uintptr_t va; size_t bytes; uint64_t pa; } mappings[5];
unsigned map_calls, unmap_calls, fail_at, reads;
uint32_t version=0x80000000u, owner;
int read_error, quiesce_error;
uint16_t code=32000;
unsigned live_maps() {
    unsigned n=0;
    for (const auto &m:mappings) n+=m.va!=0;
    return n;
}
void reset(unsigned failure=0) {
    assert(live_maps()==0);
    map_calls=unmap_calls=reads=0;
    fail_at=failure; version=0x80000000u; owner=0;
    read_error=quiesce_error=0;
}
}

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t pa,vm_size_t bytes,uint32_t) {
    static const uint64_t addresses[]={0xc400000,0xc403000,0xc42a000,0xc4c0000,0xc900000};
    ++map_calls;
    if (map_calls==fail_at) return 0;
    unsigned index=0;
    while (index<5 && addresses[index]!=pa) ++index;
    assert(index<5 && !mappings[index].va && bytes>=0x1000);
    auto *data=static_cast<uint32_t *>(calloc(1,bytes));
    assert(data);
    mappings[index]={reinterpret_cast<uintptr_t>(data),bytes,pa};
    if (index==0) { data[0]=version; data[1]=16; }
    if (index==1) { data[5]=0x90; data[6]=0x189; data[7]=0x91; }
    if (index==2) { data[5]=owner; }
    return reinterpret_cast<vm_offset_t>(data);
}
extern "C" void ml_io_unmap(vm_offset_t va,vm_size_t bytes) {
    for (auto &m:mappings) if (m.va==va) {
        assert(m.bytes==bytes);
        free(reinterpret_cast<void *>(va)); m={}; ++unmap_calls; return;
    }
    assert(false && "Unmap must refer to one of this adapter's live mappings");
}
extern "C" void delay(int us) { assert(us>0); }

extern "C" int np_gen4_adc_init(NpGen4Adc *a,const NpGen4AdcOps *io) {
    assert(a && io && io->owns_adc && io->read && io->write && io->pause_us);
    memset(a,0,sizeof(*a)); a->io=*io; return 0;
}
extern "C" int np_gen4_adc_read(NpGen4Adc *a,unsigned channel,uint16_t *out) {
    assert(a && out && channel==1);
    if (a->touched || a->uncertain) return -EBUSY;
    if (a->io.owns_adc(a->io.context)!=1) return -EACCES;
    ++reads;
    if (read_error) { a->touched=a->uncertain=1; return -read_error; }
    *out=code; ++a->conversions; return 0;
}
extern "C" int np_gen4_adc_quiesce(NpGen4Adc *a) {
    if (!a->touched && !a->uncertain) return 0;
    if (quiesce_error) return -quiesce_error;
    a->touched=a->uncertain=a->cleanup_started=0; return 0;
}


static unsigned prepared,restored;static int prepare_error,restore_error;static bool resolved;
extern "C" int np_adc_spmi_v8_init(NpAdcSpmiV8 *s,const NpAdcSpmiOps *io){memset(s,0,sizeof(*s));s->io=*io;s->ready=1;s->apids=16;return 0;}
extern "C" int np_adc_spmi_v8_owns(void *){return 1;}
extern "C" int np_adc_spmi_v8_read(void *,uint16_t,uint8_t,uint8_t *,unsigned){assert(false);return -EIO;}
extern "C" int np_adc_spmi_v8_write(void *,uint16_t,uint8_t,const uint8_t *,unsigned){assert(false);return -EIO;}
extern "C" uint16_t np_adc_spmi_v8_gpio_ppid(const NpAdcSpmiV8 *) {return 0x189;}
extern "C" int np_adc_spmi_v8_gpio_prepare(NpAdcSpmiV8 *,uint16_t) {return 0;}
extern "C" int np_adc_spmi_v8_qtm_prepare(NpAdcSpmiV8 *s){++prepared;if(prepare_error)return -prepare_error;s->qtm_owned=1;return 0;}
extern "C" int np_adc_spmi_v8_qtm_restore(NpAdcSpmiV8 *s){if(!s->qtm_owned)return 0;if(resolved){s->qtm_owned=0;return 0;}if(restore_error)return -restore_error;++restored;s->qtm_owned=0;return 0;}
int main(){
 assert(np_adc_native_boot_probe_qtm(nullptr)==EINVAL&&map_calls==0);
 reset();NpAdcNativeBootProbe p={};
 assert(np_adc_native_boot_probe_qtm(&p)==0&&p.attempted==2&&p.reading[1].converted&&p.reading[1].raw==code&&!p.reading[0].converted);
 assert(reads==1&&prepared==1&&restored==1&&!live_maps());
 reset();prepared=restored=0;prepare_error=EACCES;
 assert(np_adc_native_boot_probe_qtm(&p)==EACCES&&p.attempted==2&&p.reading[1].error==EACCES&&p.reading[1].quiescent&&reads==0&&!live_maps());
 assert(prepared==1&&restored==0);
 reset();prepare_error=0;prepared=restored=0;restore_error=EIO;
 assert(np_adc_native_boot_probe_qtm(&p)==EIO&&p.stop_error==EIO&&!p.reading[1].quiescent&&reads==1&&live_maps()==5&&prepared==1);
 resolved=true;assert(np_adc_native_stop()==0&&reads==1&&prepared==1&&restored==0&&!live_maps());
 reset();restore_error=0;resolved=false;prepared=restored=0;read_error=EIO;quiesce_error=ETIMEDOUT;
 assert(np_adc_native_boot_probe_qtm(&p)==EIO&&p.stop_error==ETIMEDOUT&&reads==1&&prepared==1&&restored==0&&live_maps()==5);
 quiesce_error=0;assert(np_adc_native_stop()==0&&!live_maps()&&restored==1&&reads==1);
 puts("PASS4 new actual native QTM-only paths: skipped main, inaccessible GPIO, retained restore failure and no restore while ADC remains active; host only");
 return 0;
}
