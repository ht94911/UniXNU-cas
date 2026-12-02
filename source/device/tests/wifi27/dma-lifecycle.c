/* SPDX-License-Identifier: GPL-2.0-only */
/* Actual production helpers; registers/time are explicitly simulated. */
#include "NezhaWifiDma.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t r[NezhaWifiStopRegisterCount];
    uint64_t now, l2_at, d3_at;
    unsigned reset, d3, l2, masks, gpio, writes, operations, fail_at;
    unsigned hold_reset, hold_ready, hold_l2, hold_d3, hold_master, frozen, after_env;
} Fake;
static int op(Fake *f) { return ++f->operations == f->fail_at ? EIO : 0; }
static int rd(void *c, unsigned r, uint32_t *v)
{
    Fake *f = c; int e = op(f); if (e) return e;
    assert(r < NezhaWifiStopRegisterCount);
    /* No MMIO to the function BAR is allowed after entering D3hot. */
    if (f->d3 && (f->r[NezhaWifiStopPciPmControl] & 3) == 3)
        assert(r != NezhaWifiStopMhiControl && r != NezhaWifiStopMhiStatus && r != NezhaWifiStopExecEnv);
    if (r == NezhaWifiStopMhiControl && f->reset && !f->hold_reset) {
        f->r[r] &= ~2u; f->r[NezhaWifiStopExecEnv] = f->after_env;
    }
    if (r == NezhaWifiStopMhiStatus && f->hold_ready) f->r[r] = 0;
    if (r == NezhaWifiStopPmStatus && f->l2 && f->d3 && !f->hold_l2 &&
        (f->r[NezhaWifiStopPciPmControl] & 3) == 3 &&
        f->now >= f->d3_at + 10000 && f->now >= f->l2_at + 2000)
        f->r[r] = (f->r[r] & ~(7u << 7)) | (3u << 7);
    *v = f->r[r]; return 0;
}
static int wr(void *c, unsigned r, uint32_t v)
{
    Fake *f = c; int e = op(f); if (e) return e;
    assert(r == NezhaWifiStopMhiControl || r == NezhaWifiStopElbiControl || r == NezhaWifiStopPciPmControl);
    if (r == NezhaWifiStopMhiControl) { assert(v & 2); f->reset = 1; }
    else if (r == NezhaWifiStopPciPmControl) {
        assert((v & 3) == 3 && !(v & (1u << 15)) && f->reset && f->masks == 1);
        assert(!(f->r[NezhaWifiStopPciCommand] & 4));
        f->d3 = 1; f->d3_at = f->now;
        /* PME_Status is W1C: a zero write preserves the latched status. */
        v |= f->r[r] & (1u << 15);
        if (f->hold_d3) v &= ~3u;
    } else { assert(v == 16 && f->masks == 1 && !(f->r[NezhaWifiStopPciCommand] & 4)); f->l2 = 1; f->l2_at = f->now; }
    f->r[r] = v; f->writes++; return 0;
}
static int mask(void *c)
{
    Fake *f = c; int e = op(f); if (e) return e;
    f->masks++;
    if (!f->hold_master) f->r[NezhaWifiStopPciCommand] &= ~4u;
    return 0;
}
static int gpio(void *c)
{
    Fake *f = c; int e = op(f); if (e) return e;
    assert(f->masks && f->l2 && (f->r[NezhaWifiStopPmStatus] & (7u << 7)) == (3u << 7));
    f->gpio++; return 0;
}
static uint64_t now(void *c) { return ((Fake *)c)->now; }
static void sleep_us(void *c, unsigned us) { Fake *f=c; if (!f->frozen) f->now += us; }
static Fake good(void)
{
    Fake f={0}; f.r[NezhaWifiStopMhiControl]=0x200; f.r[NezhaWifiStopMhiStatus]=0x101;
    f.r[NezhaWifiStopExecEnv]=2; f.r[NezhaWifiStopPciCommand]=6; f.after_env=2;
    f.r[NezhaWifiStopPmStatus]=0x800; /* Actual007 timeout value: still L0. */
    f.r[NezhaWifiStopPciPmControl]=0x8000;
    return f;
}
static int stop(Fake *f, NezhaWifiStopProof *p)
{
    const NezhaWifiStopOps o={f,rd,wr,mask,gpio,now,sleep_us};
    return NezhaWifiStopDma(&o,p,10000);
}
static void stop_tests(void)
{
    NezhaWifiStopProof p; Fake f=good(); assert(!stop(&f,&p));
    assert(p.completed && p.phase==8 && f.gpio==1 && f.writes==3 && f.masks==1 && f.d3==1);
    assert(p.pm_control_before==0x8000 && p.pm_control==0x8003);
    assert(f.l2_at >= f.d3_at+10000);
    unsigned operations=f.operations;
    for (unsigned i=1;i<=operations;i++) {
        f=good();f.fail_at=i; assert(stop(&f,&p)); assert(!p.completed);
    }
    f=good();f.r[NezhaWifiStopExecEnv]=3;assert(stop(&f,&p)==EBUSY && !f.writes && !f.gpio);
    f=good();f.r[NezhaWifiStopMhiControl]|=2;assert(stop(&f,&p)==EBUSY && !f.writes);
    f=good();f.r[NezhaWifiStopPmStatus]=3u<<7;assert(stop(&f,&p)==EBUSY && !f.writes);
    f=good();f.r[NezhaWifiStopPciPmControl]|=3;assert(stop(&f,&p)==EBUSY && !f.writes);
    f=good();f.r[NezhaWifiStopMhiControl]=UINT32_MAX;assert(stop(&f,&p)==EIO && !f.writes);
    f=good();f.hold_reset=1;assert(stop(&f,&p)==ETIMEDOUT && !f.masks && !p.completed);
    f=good();f.hold_ready=1;assert(stop(&f,&p)==ETIMEDOUT && !f.masks);
    f=good();f.hold_master=1;assert(stop(&f,&p)==EBUSY && !f.l2);
    f=good();f.hold_d3=1;assert(stop(&f,&p)==ETIMEDOUT && !f.l2 && !f.gpio);
    f=good();f.hold_l2=1;assert(stop(&f,&p)==ETIMEDOUT && !f.gpio);
    f=good();f.hold_reset=1;f.frozen=1;assert(stop(&f,&p)==ETIMEDOUT && f.operations<20);
    f=good();f.after_env=3;assert(stop(&f,&p)==EIO && !f.masks);
    f=good();f.r[NezhaWifiStopMhiStatus]|=4;assert(stop(&f,&p)==EIO && !f.masks);
    f=good();f.after_env=0;assert(!stop(&f,&p) && p.completed);
    printf("PASS actual stop helper: D3hot before L2, no post-D3 BAR access, W1C status preserved, every operation failure\n");
}
static void pool_tests(void)
{
    unsigned char *memory=malloc(32768);assert(memory);memset(memory,0x5a,32768);
    unsigned char unrelated[128];memset(unrelated,0xa6,sizeof(unrelated));
    NezhaWifiDmaRecord entries[5]={0};NezhaWifiDmaPool p={.records=entries,.capacity=5};
    unsigned n;assert(!NezhaWifiDmaTrack(&p,memory,16384,&n));assert(!NezhaWifiDmaPublish(&p,n,0x20000000));
    assert(!NezhaWifiDmaTrack(&p,memory+16384,8192,&n));assert(!NezhaWifiDmaPublish(&p,n,0x22000000));
    assert(!NezhaWifiDmaTrack(&p,memory+24576,4096,&n));assert(!NezhaWifiDmaPublish(&p,n,0x23000000));
    assert(!NezhaWifiDmaTrack(&p,memory+28672,4096,&n)); /* failed/unpublished allocation */
    assert(NezhaWifiDmaTrack(&p,memory,4096,&n)==EINVAL);
    NezhaWifiDmaRecord out;
    assert(NezhaWifiDmaTake(&p,4096,4096,&out)==ENOENT);
    NezhaWifiStopProof proof={0};assert(NezhaWifiDmaRecycle(&p,&proof,memory+16384,8192)==EINVAL);
    Fake invalid=good();assert(!stop(&invalid,&proof));proof.environment=3;
    assert(NezhaWifiDmaRecycle(&p,&proof,memory+16384,8192)==EINVAL&&!proof.consumed);
    invalid=good();assert(!stop(&invalid,&proof));proof.pm_control=0;
    assert(NezhaWifiDmaRecycle(&p,&proof,memory+16384,8192)==EINVAL&&!proof.consumed);
    invalid=good();assert(!stop(&invalid,&proof));proof.pm_control_before=3;
    assert(NezhaWifiDmaRecycle(&p,&proof,memory+16384,8192)==EINVAL&&!proof.consumed);
    for (unsigned cycle=0;cycle<256;cycle++) {
        Fake f=good();assert(!stop(&f,&proof));
        assert(!NezhaWifiDmaRecycle(&p,&proof,memory+16400,4096));
        assert(NezhaWifiDmaRecycle(&p,&proof,memory+16400,4096)==EINVAL); /* consumed */
        assert(!NezhaWifiDmaTake(&p,16384,16384,&out));assert(out.address==memory && out.iova==0x20000000);
        memset(out.address,0,16384);
        assert(!NezhaWifiDmaTake(&p,4096,4096,&out));assert(out.address==memory+24576 && out.iova==0x23000000);
        memset(out.address,0,4096);
        assert(NezhaWifiDmaTake(&p,8192,8192,&out)==ENOENT); /* CAL */
        assert(NezhaWifiDmaTake(&p,4096,4096,&out)==ENOENT); /* unpublished */
        assert(p.count==4 && entries[3].in_use && !entries[3].published);
        for(unsigned i=16384;i<24576;i++) assert(memory[i]==0x5a);
        for(unsigned i=0;i<sizeof(unrelated);i++) assert(unrelated[i]==0xa6);
    }
    assert(p.generations==256 && p.reuses==512);
    NezhaWifiDmaQuarantine(&p);Fake f=good();assert(!stop(&f,&proof));
    assert(!NezhaWifiDmaRecycle(&p,&proof,memory+16384,8192));
    assert(NezhaWifiDmaTake(&p,16384,16384,&out)==ENOENT);
    assert(NezhaWifiDmaTake(&p,4096,4096,&out)==ENOENT);
    f=good();assert(!stop(&f,&proof));unsigned before=p.generations;
    assert(NezhaWifiDmaRecycle(&p,&proof,unrelated,sizeof(unrelated))==EINVAL && p.generations==before);
    assert(NezhaWifiDmaTake(&p,4096,3,&out)==EINVAL);
    assert(NezhaWifiDmaPublish(&p,3,0x20000000)==EINVAL);
    assert(NezhaWifiDmaTrack(&p,(void *)(UINTPTR_MAX-2),4,&n)==EINVAL);
    free(memory);
    printf("PASS actual pool helper: 256 cycles, constant high-water, identical addresses, CAL/unpublished/quarantine retained\n");
}
int main(void) { stop_tests();pool_tests();return 0; }
