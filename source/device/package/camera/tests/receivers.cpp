/* SPDX-License-Identifier: MIT */
#include "NezhaCameraNativeIrq.h"
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <cassert>
#include <cstdio>

struct Line {void (*fn)(void *); void *owner;};
static Line line[3];
static unsigned attaches;
static event_t notified;
static uint64_t clock_ticks;
extern "C" int armcpu_spi_attach(uint32_t id,bool edge,void (*fn)(void *),void *cookie,
    uint32_t *readback,uint64_t *target)
{
    const unsigned slot=id==633?0:id==635?1:id==463?2:3;
    assert(slot<3 && edge && !line[slot].fn && cookie);
    line[slot]={fn,cookie};*readback=7; *target=0;++attaches;
    return 0;
}
extern "C" int thread_wakeup_prim(event_t event,bool one,wait_result_t result)
{
    assert(event && !one && result==THREAD_AWAKENED);notified=event;return 0;
}
extern "C" thread_t current_thread(void) {return nullptr;}
extern "C" wait_result_t assert_wait_timeout(event_t,int,uint32_t,uint32_t) {assert(false);return 0;}
extern "C" int clear_wait(thread_t,wait_result_t) {assert(false);return 0;}
extern "C" wait_result_t thread_block(thread_continue_t) {assert(false);return 0;}
extern "C" void IOSleep(unsigned) {assert(false);}
extern "C" void IODelay(unsigned) {assert(false);}
extern "C" uint64_t mach_absolute_time(void) {return ++clock_ticks;}
struct Registers {
    unsigned reads,writes;
    uint32_t words[0x3000/4];
};
static uint32_t read_reg(void *ctx,uint32_t off)
{
    auto &r=*static_cast<Registers *>(ctx);
    assert(off<sizeof(r.words) && !(off&3));++r.reads;return r.words[off/4];
}
static void write_reg(void *ctx,uint32_t off,uint32_t value)
{
    auto &r=*static_cast<Registers *>(ctx);++r.writes;
    switch(off) {
        case 0x188:case 0x1a8:case 0x1b8:case 0x22c:r.words[(off-8)/4]&=~value;break;
        case 0x184:case 0x1a4:case 0x1b4:case 0x228:r.words[off/4]=value;break;
        case 0x110:assert(value==1);break;
        default:assert(false);
    }
}
static Registers csid[3],ife[3];
static void inject(unsigned n,uint32_t addr,bool failure=false)
{
    auto &s=csid[n];
    s.words[0x180/4]=(1u<<16)|(1u<<3);
    s.words[0x224/4]=(1u<<23)|(failure?1u<<7:0);
    s.words[0x1a0/4]=1u<<16;
    ife[n].words[0x2c90/4]=addr;
    line[n].fn(line[n].owner);
}
int main()
{
    NezhaCameraNativeIrq *owners[3]={},*other=nullptr;
    NezhaCameraNativeIrqSetup setup{};
    NezhaCameraRegisterIo rx[3]={},tx[3]={};
    event_t wake[3]={};
    for (unsigned i=0;i<3;i++) {
        rx[i]={&csid[i],read_reg,write_reg,nullptr};
        tx[i]={&ife[i],read_reg,write_reg,nullptr};
        assert(nz_receiver_irq_open(i,&owners[i],&rx[i],&tx[i],&setup));
        assert(line[i].owner==owners[i]);
        nz_receiver_irq_wake(owners[i]);wake[i]=notified;
        assert(i==0 || wake[i]!=wake[0]);
        assert(!nz_receiver_irq_open(i,&other,&rx[i],&tx[i],&setup));
        assert(!nz_receiver_irq_open(i+1,&other,&rx[i],&tx[i],&setup));
    }
    assert(!other && attaches==3 && wake[1]!=wake[2]);
    NezhaCamera1080Events event{};
    for(unsigned j=0;j<200;j++) {
        for(unsigned i=3;i--;) {
            inject(i,(1+3*i+j%3)*0x10000u);assert(notified==wake[i]);
        }
        for(unsigned i=0;i<3;i++) {
            assert(nezha_camera_native_irq_next(owners[i],&event) && event.buffer_done);
            assert(event.consumed_address==(1+3*i+j%3)*0x10000u);
            assert(nezha_camera_native_irq_next(owners[i],&event) && !event.buffer_done);
        }
    }
    inject(1,0x40000,true);
    assert(nezha_camera_native_irq_fault(owners[1]) && !nezha_camera_native_irq_fault(owners[0]));
    assert(nezha_camera_native_irq_stop(owners[1]));
    assert(nezha_camera_native_irq_retire(&owners[1]));
    const auto reads=csid[1].reads;
    line[1].fn(line[1].owner);
    assert(csid[1].reads==reads);
    inject(0,0x10000);
    assert(nezha_camera_native_irq_next(owners[0],&event) && event.buffer_done);
    assert(!nz_receiver_irq_open(1,&owners[1],&rx[0],&tx[1],&setup));
    assert(nz_receiver_irq_open(1,&owners[1],&rx[1],&tx[1],&setup) && attaches==3);
    for(auto &o:owners) {assert(nezha_camera_native_irq_stop(o));assert(nezha_camera_native_irq_retire(&o));}
    puts("PASS three IRQ banks, 600 interleaved completions, per-path wakes, isolation, drain and reopen");
}
