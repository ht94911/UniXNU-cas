/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Sm8850Rpmh.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static uint32_t rsc[0x10000 / 4], db[0x20000 / 4];
static unsigned writes, complete = 1;
static uint64_t tick;
static int read_reg(void *p, unsigned w, uint32_t o, uint32_t *v)
{ (void)p; *v = w ? db[o / 4] : rsc[o / 4]; return 0; }
static int write_reg(void *p, unsigned w, uint32_t o, uint32_t v)
{
    (void)p; assert(!w); rsc[o / 4] = v; writes++;
    if (o >= 0xd00 && (o - 0xd00) % 0x2a0 == 0x24 && (v & (1u << 24)) && complete) {
        rsc[(o + 0x1c) / 4] = 0x10100;
        rsc[(o + 4) / 4] = 1;
    }
    return 0;
}
static uint64_t now_us(void *p) { (void)p; return tick; }
static void sleep_us(void *p, unsigned n) { (void)p; tick += n; }
static void u16(unsigned at, unsigned n) { unsigned char *b = (void *)db; b[at] = n; b[at + 1] = n >> 8; }
static Sm8850Rpmh prepare(unsigned slave)
{
    memset(rsc, 0, sizeof(rsc)); memset(db, 0, sizeof(db)); writes = 0; tick = 0; complete = 1;
    rsc[0] = 4u << 16; rsc[0xc / 4] = 3u << 12 | 1u << 27;
    for (unsigned i = 0; i < 3; i++) rsc[(0xd00 + i * 0x2a0 + 0x28) / 4] = 1;
    rsc[0xd00 / 4] = 0x55;
    db[1] = 0x0c0330db; u16(8, slave); u16(10, 0); u16(12, 24); u16(14, 1);
    memcpy((char *)db + 144, slave == 4 ? "L3G_E0" : "lmx.lvl", slave == 4 ? 6 : 7);
    db[(144 + 16) / 4] = slave << 16;
    if (slave == 3) { u16(164, 8); u16(168, 0); u16(170, 128); u16(172, 256); u16(174, 384); }
    return (Sm8850Rpmh){.read = read_reg, .write = write_reg, .now_us = now_us, .sleep_us = sleep_us,
                       .db_bytes = sizeof(db), .rsc_bytes = sizeof(rsc)};
}
int main(void)
{
    Sm8850Rpmh r = prepare(4);
    uint32_t untouched[0x2a0 * 2 / 4]; memcpy(untouched, &rsc[(0xd00 + 0x10) / 4], sizeof(untouched) - 16);
    assert(!Sm8850RpmhResource(&r, "L3G_E0", 0, 1200));
    unsigned b = 0xd00 + 2 * 0x2a0;
    assert(rsc[(b + 0x38) / 4] == 0x40000 && rsc[(b + 0x3c) / 4] == 1200);
    assert(rsc[0xd00 / 4] == 0x55 && !rsc[(b + 0x24) / 4] && !rsc[(b + 0x2c) / 4]);
    assert(!memcmp(untouched, &rsc[(0xd00 + 0x10) / 4], sizeof(untouched) - 16));
    r = prepare(4); u16(14, 65535);
    assert(Sm8850RpmhResource(&r, "L3G_E0", 0, 1200) && !writes);
    r = prepare(4); db[1] = 0;
    assert(Sm8850RpmhResource(&r, "L3G_E0", 0, 1200) && !writes);
    r = prepare(4);
    assert(Sm8850RpmhResource(&r, "L3G_E0", 12, 1200) && !writes);
    for (unsigned i = 0; i < 3; i++) rsc[(0xd00 + i * 0x2a0 + 0x2c) / 4] = 1;
    assert(Sm8850RpmhResource(&r, "L3G_E0", 0, 1200) && !writes);
    r = prepare(3);
    assert(!Sm8850RpmhArc(&r, "lmx.lvl", 384) && rsc[(b + 0x3c) / 4] == 3);
    r = prepare(3);
    assert(Sm8850RpmhArc(&r, "lmx.lvl", 385) && !writes);
    /* A current Android command-db exposes 20 u16 slots for lmx.lvl:
     * eight levels followed by zero padding. Bytes are not a level count. */
    r = prepare(3);
    const uint16_t lmx[] = {0, 16, 56, 64, 128, 192, 256, 384};
    db[(144 + 16) / 4] = 0x30040;
    u16(164, 40);
    memset((char *)db + 168, 0, 40);
    for (unsigned i = 0; i < sizeof(lmx) / sizeof(lmx[0]); i++) u16(168 + 2 * i, lmx[i]);
    assert(!Sm8850RpmhArc(&r, "lmx.lvl", 384));
    assert(rsc[(b + 0x38) / 4] == 0x30040 && rsc[(b + 0x3c) / 4] == 7);
    /* Qualcomm's 32-level capacity is 64 bytes. The next unsupported level
     * and malformed lengths must still fail without issuing a vote. */
    r = prepare(3); u16(164, 64);
    for (unsigned i = 0; i < 32; i++) u16(168 + 2 * i, i * 32);
    assert(!Sm8850RpmhArc(&r, "lmx.lvl", 992) && rsc[(b + 0x3c) / 4] == 31);
    writes = 0;
    assert(Sm8850RpmhArc(&r, "lmx.lvl", 993) && !writes);
    const unsigned invalid_lengths[] = {0, 39, 65, 66};
    for (unsigned i = 0; i < sizeof(invalid_lengths) / sizeof(invalid_lengths[0]); i++) {
        r = prepare(3); u16(164, invalid_lengths[i]);
        assert(Sm8850RpmhArc(&r, "lmx.lvl", 384) && !writes);
    }
    r = prepare(4); complete = 0;
    assert(Sm8850RpmhResource(&r, "L3G_E0", 0, 1200) && r.poisoned && tick == 100000);
    unsigned previous = writes;
    assert(Sm8850RpmhResource(&r, "L3G_E0", 4, 1) && writes == previous);
    puts("PASS production RPMh: command-db bounds/types, untouched TCS clients, exact ARC vote, busy rejection, bounded timeout and poisoned-transaction refusal");
}
