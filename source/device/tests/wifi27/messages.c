/* SPDX-License-Identifier: GPL-2.0-only */
#include "PeachWmi.h"
#include "PeachMhiHost.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
static int allocate(void *c, size_t n, PeachMhiDma *m) { (void)c;(void)n;(void)m;return -1; }
static void barrier(void *c) { (void)c; }
static uint64_t ticks;
static uint64_t now_us(void *c) { (void)c; return ticks; }
static void sleep_us(void *c, unsigned n) { (void)c; ticks += n; }
static uint32_t regs[4096 / 4];
static unsigned writes;
static int read32(void *c, uint32_t o, uint32_t *v) { (void)c;assert(o<sizeof(regs));*v=regs[o/4];return 0; }
static int write32(void *c, uint32_t o, uint32_t v) { (void)c;assert(o<sizeof(regs));regs[o/4]=v;writes++;return 0; }
static void sync_dma(void *c,const PeachMhiDma *m,size_t n) { (void)c;assert(m && n<=m->capacity); }
static void p64(void *p,uint64_t v) { memcpy(p,&v,8); }
int main(void)
{
    PeachHtc h = {0}; h.ops.now_us = now_us;
    PeachWmiOps ops = {.allocate=allocate,.barrier=barrier,.iova_base=0x20000000,.iova_bytes=0x10000000};
    PeachWmi w;
    unsigned char packet[256] = {0};
    for (unsigned n=0;n<8;n++) {
        assert(!peach_wmi_init(&w,&h,&ops));peach_wmi_receive(&w,packet,n);assert(w.error);
    }
    for (unsigned n=8;n<=sizeof(packet);n++) {
        memset(packet,0,sizeof(packet));uint32_t id=0x5003,tag=0xffff;
        memcpy(packet,&id,4);memcpy(packet+4,&tag,4);
        assert(!peach_wmi_init(&w,&h,&ops));peach_wmi_receive(&w,packet,n);assert(w.error && !w.key_done);
    }
    /* A syntactically valid unknown event must not authorize a key/port. */
    memset(packet,0,sizeof(packet));uint32_t id=0xabcdef,tag=0x12340004;
    memcpy(packet,&id,4);memcpy(packet+4,&tag,4);
    assert(!peach_wmi_init(&w,&h,&ops));peach_wmi_receive(&w,packet,12);assert(!w.key_done && !w.key_pending);
    /* MHI producer pointers always refer to the owned ring, never a CPU pointer. */
    unsigned char *memory=aligned_alloc(4096,PEACH_MHI_HOST_BYTES);assert(memory);
    PeachMhiIo io={.read32=read32,.write32=write32,.sync=sync_dma,.now_us=now_us,.sleep_us=sleep_us,
                   .bar_bytes=4096,.dma_base=0x20000000,.dma_bytes=0x10000000};
    const uint64_t invalid[]={0,0x20002001,0x20002000+32*16,0xfffffff007004000ull,UINT64_MAX};
    for(unsigned i=0;i<sizeof(invalid)/sizeof(invalid[0]);i++) {
        memset(memory,0,PEACH_MHI_HOST_BYTES);PeachMhiHost host={.memory={memory,0x20000000,PEACH_MHI_HOST_BYTES},.io=&io,.barrier=barrier};
        p64(memory+0x800+28,invalid[i]);writes=0;
        assert(peach_mhi_host_poll(&host,32)==PeachMhiDeviceError && host.poisoned && !writes);
        assert(peach_mhi_host_poll(&host,32)==PeachMhiInvalid && !writes);
    }
    memset(memory,0,PEACH_MHI_HOST_BYTES);PeachMhiHost host={.memory={memory,0x20000000,PEACH_MHI_HOST_BYTES},.io=&io,.barrier=barrier};
    p64(memory+0x800+28,0x20002000);p64(memory+0x800+44+28,0x20003000);
    assert(!peach_mhi_host_poll(&host,32) && !host.poisoned);
    free(memory);
    puts("PASS production WMI/MHI: truncated/oversized TLV input, no fake key completion, owned empty rings, unaligned/outside/kernel-address producer pointers poison without doorbells");
}
