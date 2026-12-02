// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real input gate/key read and ADC/GPIO transactions on one local bus model.
#include <atomic>
#include <chrono>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
struct IOLock {std::mutex lock;};
static std::atomic<unsigned> allocated,freed,acquires,releases,active,collisions;
static thread_local unsigned lock_depth;
static std::atomic<bool> allocation_fail;
static std::atomic<unsigned> allocation_barrier,allocation_entered;
static IOLock *IOLockAlloc(){
 if(allocation_fail)return nullptr;
 if(allocation_barrier){
  ++allocation_entered;
  while(allocation_entered<allocation_barrier)std::this_thread::yield();
 }
 ++allocated;return new IOLock;
}
static void IOLockFree(IOLock *p){++freed;delete p;}
static void IOLockLock(IOLock *p){assert(p&&!lock_depth);p->lock.lock();lock_depth=1;++acquires;}
static void IOLockUnlock(IOLock *p){assert(p&&lock_depth==1);lock_depth=0;++releases;p->lock.unlock();}
using vm_offset_t=uintptr_t;
constexpr uint16_t FK_NO_APID=0xffff;
static vm_offset_t fk_obs;
static uint32_t fk_last_status;
void delay(int n){assert(n==1&&lock_depth==1);}
extern "C" {
#include NP_SPMI_INPUT_FRAGMENT
#include "NezhaAdcSpmiV8.h"
}
namespace {
std::atomic<unsigned> phase;
unsigned mode,read_error,write_error,status_value=1,commands;
uint32_t mmio[0x40000/4]={};
static int read32(void *,uint64_t pa,uint32_t *out){
 const bool bus=pa>=0xc4c0000&&pa<0xc900000;
 if(bus&&lock_depth!=1)++collisions;
 if(pa==0xc400000){*out=0x80000000;return 0;}
 if(pa==0xc400004){*out=2;return 0;}
 if(pa==0xc403000){*out=0x90;return 0;}
 if(pa==0xc403004){*out=0x189;return 0;}
 if(pa==0xc42a000||pa==0xc42a004){*out=0;return 0;}
 if(pa==0xc4c0008||pa==0xc900008||pa==0xc900208){
  assert(lock_depth==1);*out=status_value;return read_error?EACCES:0;
 }
 if(pa==0xc4c0018){assert(lock_depth==1);*out=0x1;return read_error?EACCES:0;}
 if(pa==0xc4c001c){assert(lock_depth==1);*out=0x2;return 0;}
 if(pa==0xc4c0028){assert(lock_depth==1);*out=1;return 0;}
 if(pa==0xc4c0038){assert(lock_depth==1);*out=0;return 0;}
 assert(false&&"Outside actualADC mapping");return EINVAL;
}
static int write32(void *,uint64_t pa,uint32_t){
 assert(lock_depth==1);
 if(pa==0xc4c0000||pa==0xc4c0020||pa==0xc900000||pa==0xc900200){
  ++commands;
  if(mode==1&&pa==0xc4c0000&&phase==0){
   phase=1;while(phase!=2)std::this_thread::yield();
   std::this_thread::sleep_for(std::chrono::milliseconds(10));
   assert(mmio[0x40/4]==0);phase=3;
  }
 }
 return write_error?EIO:0;
}
static void pause(void *,unsigned n){assert(n==1&&lock_depth==1);}
}
int main(int argc,char **argv){
 assert(argc==2);mode=(unsigned)strtoul(argv[1],nullptr,10);assert(mode<9);
 fk_obs=reinterpret_cast<vm_offset_t>(mmio);mmio[(0x40+8)/4]=1;mmio[(0x40+0x18)/4]=0xa5;
 if(mode==0){
  allocation_fail=true;uint8_t out=0x5a;
  assert(!fk_read(2,0x10,&out)&&out==0x5a&&allocated==0&&mmio[0x40/4]==0);
  NpAdcSpmiV8 adc={};NpAdcSpmiOps io={nullptr,read32,write32,pause};assert(!np_adc_spmi_v8_init(&adc,&io));
  assert(np_adc_spmi_v8_read(&adc,0x90,0x4a,&out,1)==-ENOMEM&&!commands);
  assert(acquires==releases&&active==0);puts("PASS shared051 allocation refusal has no SPMI command");return 0;
 }
 NpAdcSpmiV8 adc={};NpAdcSpmiOps io={nullptr,read32,write32,pause};assert(!np_adc_spmi_v8_init(&adc,&io));
 if(mode==1){
  uint8_t observed=0,out=0;std::thread a([&]{assert(!np_adc_spmi_v8_read(&adc,0x90,0x4a,&out,1));});
  while(phase!=1)std::this_thread::yield();
  std::thread key([&]{phase=2;assert(fk_read(2,0x10,&observed));});
  a.join();key.join();assert(phase==3&&out==1&&observed==0xa5&&!collisions);
 }else if(mode==2){
  allocation_barrier=32;
  std::vector<std::thread> threads;
  for(unsigned i=0;i<32;++i)threads.emplace_back([i]{
   NpAdcSpmiV8 a={};NpAdcSpmiOps io={nullptr,read32,write32,pause};assert(!np_adc_spmi_v8_init(&a,&io));
   for(unsigned n=0;n<100;++n){
    if(i&1){uint8_t out=0;assert(fk_read(2,0x10,&out)&&out==0xa5);}
    else {uint8_t out=0;assert(!np_adc_spmi_v8_read(&a,0x90,0x4a,&out,1)&&out==1);}
   }
  });
  for(auto &t:threads){t.join();}
  assert(!collisions&&allocated==32&&freed==31);
 }else if(mode==3){
  status_value=9;uint8_t out=0x5a;
  assert(np_adc_spmi_v8_read(&adc,0x90,0x4a,&out,1)==-EIO&&out==0x5a);
  assert(adc.last_transfer.status==9&&adc.last_transfer.error==-EIO);
 }else if(mode==4){
  read_error=1;uint8_t out=0x5a;assert(np_adc_spmi_v8_read(&adc,0x90,0x4a,&out,1)==-EACCES&&out==0x5a);
 }else if(mode==5){
  write_error=1;uint8_t byte=1;assert(np_adc_spmi_v8_write(&adc,0x90,0x4b,&byte,1)==-EIO);
 }else if(mode==6){
  mmio[(0x40+8)/4]=9;uint8_t out=0x5a;assert(!fk_read(2,0x10,&out)&&out==0x5a);
 }else if(mode==7){
  mmio[(0x40+8)/4]=0;uint8_t out=0x5a;assert(!fk_read(2,0x10,&out)&&out==0x5a);
 }else {
  uint8_t byte=1;assert(np_adc_spmi_v8_read(&adc,0xffff,0x4a,&byte,1)==-EINVAL);
  assert(np_adc_spmi_v8_write(&adc,0x189,0x46,&byte,1)==-EINVAL&&!commands);
 }
 assert(acquires==releases&&!lock_depth);
 assert(nezha_spmi_bus_acquire()==0);nezha_spmi_bus_release();
 assert(acquires==releases);
 printf("PASS shared051 case%u acquisitions=%u commands=%u one_live_lock=%u\n",mode,
  (unsigned)acquires,commands,(unsigned)(allocated-freed));
 // A kernel lifetime lock is intentionally kept there; free the local fixture only.
 IOLockFree(nz_spmi_bus_lock);nz_spmi_bus_lock=nullptr;return 0;
}
