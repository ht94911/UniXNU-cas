/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaTsensReadOnly.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL line %u: %s\n", (unsigned)__LINE__, #x); exit(1); \
} } while (0)

static const unsigned counts[7] = { 5, 12, 7, 4, 8, 12, 7 };
static const uint64_t tm[7] = {
    0xc229000, 0xc22a000, 0xc22b000, 0xc22c000, 0xc22d000, 0xc22e000, 0xc22f000
};

typedef struct {
    uint32_t raw[55];
    int errors[55];
    unsigned reads;
} Peer;

static int read_peer(void *v, uint64_t pa, uint32_t *out)
{
    Peer *p = v;
    unsigned flat = 0;
    CHECK(p->reads < 55);
    for (unsigned g = 0; g < 7; ++g) {
        for (unsigned s = 0; s < counts[g]; ++s, ++flat) {
            if (flat != p->reads)
                continue;
            CHECK(pa == tm[g] + 0xa0u + 4u * s);
            CHECK(pa + 4u <= tm[g] + 0x1ffu);
            ++p->reads;
            /* Even a peer which scribbles output on failure cannot publish it. */
            *out = p->raw[flat];
            return p->errors[flat];
        }
    }
    CHECK(0);
    return 99;
}

static void decode_edges(void)
{
    const struct { uint32_t raw; int32_t expected; } cases[] = {
        { 0x00200000, 0 }, { 0x00200001, 1 }, { 0x002000fd, 253 },
        { 0x002003e8, 1000 }, { 0x002007ff, 2047 },
        { 0x00200800, -2048 }, { 0x00200fff, -1 }, { 0x00200f9c, -100 },
        { 0x80200001, 1 }, { 0xffe00fff, -1 }
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        int32_t value = INT32_MIN;
        CHECK(np_tsens_decode(cases[i].raw, &value) == 1);
        CHECK(value == cases[i].expected);
    }
    CHECK(np_tsens_decode(NP_TSENS_VALID_BIT, NULL) == NP_TSENS_ARGUMENT);
}

static void invalid_status(void)
{
    const uint32_t cases[] = { 0, 0xfff, 0x800, 0xffd00fff, 0x80000001 };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        int32_t value = 12345;
        CHECK(np_tsens_decode(cases[i], &value) == 0);
        CHECK(value == 12345);
    }
}

static void complete_layout(void)
{
    Peer p = {0};
    NpTsensSample sample;
    NpTsensReadOps ops = { &p, read_peer };
    for (unsigned i = 0; i < 55; ++i)
        p.raw[i] = NP_TSENS_VALID_BIT | (100u + i);
    CHECK(np_tsens_sample(&ops, &sample) == 0);
    CHECK(p.reads == 55);
    CHECK(sample.read_mask == (UINT64_C(1) << 55) - 1);
    CHECK(sample.valid_mask == sample.read_mask);
    unsigned flat = 0;
    for (unsigned g = 0; g < 7; ++g) {
        CHECK(np_tsens_controllers[g].tm_pa == tm[g]);
        CHECK(np_tsens_controllers[g].srot_pa == UINT64_C(0xc222000) + 0x1000u * g);
        CHECK(np_tsens_controllers[g].region_bytes == 0x1ff);
        CHECK(np_tsens_controllers[g].sensors == counts[g]);
        for (unsigned s = 0; s < counts[g]; ++s, ++flat) {
            const NpTsensReading *r = &sample.readings[flat];
            CHECK(r->controller == g && r->sensor == s);
            CHECK(r->read_ok && r->valid && !r->io_error);
            CHECK(r->raw == p.raw[flat]);
            CHECK(r->deci_c == (int32_t)(100u + flat));
        }
    }
}

static void negative_sample(void)
{
    Peer p = {0};
    NpTsensSample sample;
    NpTsensReadOps ops = { &p, read_peer };
    p.raw[0] = 0x00200fff;
    p.raw[16] = 0x00200f9c;
    p.raw[54] = 0x00200800;
    CHECK(np_tsens_sample(&ops, &sample) == 0);
    CHECK(p.reads == 55);
    CHECK(sample.valid_mask == (UINT64_C(1) | (UINT64_C(1) << 16) | (UINT64_C(1) << 54)));
    CHECK(sample.readings[0].deci_c == -1);
    CHECK(sample.readings[16].deci_c == -100);
    CHECK(sample.readings[54].deci_c == -2048);
    CHECK(sample.readings[1].deci_c == INT32_MIN && !sample.readings[1].valid);
}

static void unavailable_replaces_previous(void)
{
    Peer p = {0};
    NpTsensSample sample;
    NpTsensReadOps ops = { &p, read_peer };
    p.raw[0] = 0x00200000; /* Genuine valid 0.0 C first, unlike an invalid zero. */
    CHECK(np_tsens_sample(&ops, &sample) == 0);
    CHECK(sample.readings[0].valid && sample.readings[0].deci_c == 0);
    memset(&p, 0, sizeof(p));
    CHECK(np_tsens_sample(&ops, &sample) == NP_TSENS_NO_VALID_READING);
    CHECK(p.reads == 55 && sample.valid_mask == 0);
    CHECK(sample.read_mask == (UINT64_C(1) << 55) - 1);
    for (unsigned i = 0; i < 55; ++i)
        CHECK(!sample.readings[i].valid && sample.readings[i].deci_c == INT32_MIN);
}

static void io_failure_is_not_temperature(void)
{
    Peer p = {0};
    NpTsensSample sample;
    NpTsensReadOps ops = { &p, read_peer };
    p.raw[1] = 0x002000fd;
    p.raw[2] = 0x002007ff;
    p.errors[2] = 13;
    p.raw[54] = 0x00200fff;
    p.errors[54] = -5;
    CHECK(np_tsens_sample(&ops, &sample) == 13);
    CHECK(p.reads == 55);
    CHECK(sample.valid_mask == UINT64_C(2));
    CHECK(!(sample.read_mask & (UINT64_C(1) << 2)));
    CHECK(!(sample.read_mask & (UINT64_C(1) << 54)));
    CHECK(!sample.readings[2].read_ok && !sample.readings[2].valid);
    CHECK(sample.readings[2].io_error == 13 && sample.readings[2].deci_c == INT32_MIN);
    CHECK(sample.readings[54].io_error == -5 && sample.readings[54].deci_c == INT32_MIN);
    memset(&p, 0, sizeof(p));
    for (unsigned i = 0; i < 55; ++i)
        p.errors[i] = -9;
    CHECK(np_tsens_sample(&ops, &sample) == -9);
    CHECK(sample.read_mask == 0 && sample.valid_mask == 0 && p.reads == 55);
}

static void bad_arguments_do_not_read(void)
{
    Peer p = {0};
    NpTsensSample sample;
    NpTsensReadOps ops = { &p, read_peer }, missing = { &p, NULL };
    memset(&sample, 0x5a, sizeof(sample));
    NpTsensSample before = sample;
    CHECK(np_tsens_sample(NULL, &sample) == NP_TSENS_ARGUMENT);
    CHECK(np_tsens_sample(&missing, &sample) == NP_TSENS_ARGUMENT);
    CHECK(np_tsens_sample(&ops, NULL) == NP_TSENS_ARGUMENT);
    CHECK(!memcmp(&sample, &before, sizeof(sample)) && p.reads == 0);
}

int main(void)
{
    decode_edges();
    invalid_status();
    complete_layout();
    negative_sample();
    unavailable_replaces_previous();
    io_failure_is_not_temperature();
    bad_arguments_do_not_read();
    puts("PASS7 new TSENS cases: signed12/flags/0.1C, unavailable output, 7 controllers/55 reads, negative samples, invalid replacement, partial/total IO errors, no-IO argument rejection");
    return 0;
}
