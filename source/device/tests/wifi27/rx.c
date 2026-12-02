/* SPDX-License-Identifier: ISC */
/* Execute the production RX decoder, with an owned synthetic DMA buffer.
 * This does not simulate RF reception or firmware initialization. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../../package/NezhaWcn7860/qcom/PeachRx.c"
static unsigned delivered;
static void fence(void *c) { (void)c; }
static int healthy(void *c) { (void)c; return 0; }
static int receive(void *c, const void *p, size_t n, const PeachRxInfo *info)
{
    (void)c; assert(p && n == 60 && info->peer == 3 && info->tid == 16);
    assert(info->transmitter[0] == 2); delivered++; return 0;
}
static void put(unsigned char *p, unsigned off, uint32_t v) { memcpy(p + off, &v, 4); }
static void prepare(PeachRx *r, PeachSrng *rings, unsigned char *p, uint32_t d[8])
{
    memset(r, 0, sizeof(*r)); memset(rings, 0, sizeof(*rings) * PeachSrngKinds);
    memset(p, 0, PEACH_RX_BUFFER_BYTES); memset(d, 0, 32); delivered = 0;
    r->rings = rings; rings[PeachSrngReoRx].ops.health = healthy; rings[PeachSrngReoRx].ops.barrier = fence;
    r->buffers = (PeachMhiDma){p, 0x24000000, PEACH_RX_BUFFER_BYTES};
    r->owned[0] = 1; r->cookies[0] = 256; r->in_flight = 1; r->peer_metadata_version = 2;
    d[0] = 0x24000000; d[1] = 8u << 8 | 256u << 12; d[4] = 60u << 3 | 2u << 29; d[7] = 2;
    put(p, 0, 197u << 1 | 128u << 10);
    put(p, 128, 0x80000000u); put(p, 80, 2u << 8); put(p, 76, 60);
    put(p, 140, 194u << 1 | 120u << 10);
    put(p, 144 + 0x20, 0x10009); put(p, 144 + 0x28, 3u << 16); put(p, 144 + 0x24, 3);
    p[144 + 0x42] = 2; p[264] = 2; p[276] = 8;
}
int main(void)
{
    PeachRx r; PeachSrng rings[PeachSrngKinds]; uint32_t d[8];
    unsigned char *p = aligned_alloc(4096, PEACH_RX_BUFFER_BYTES); assert(p);
    prepare(&r, rings, p, d);
    assert(!reap_reo(&r, d, receive, NULL) && delivered == 1 && !r.owned[0] && !r.in_flight && r.repost == 1);
    assert(reap_reo(&r, d, receive, NULL) == PeachCeProtocol && delivered == 1); /* duplicate ownership */
    prepare(&r, rings, p, d); d[1] ^= 1u << 20;
    assert(reap_reo(&r, d, receive, NULL) == PeachCeProtocol && r.owned[0] && r.in_flight == 1 && !delivered);
    prepare(&r, rings, p, d); d[0] += 4096;
    assert(reap_reo(&r, d, receive, NULL) == PeachCeProtocol && r.owned[0] && !delivered);
    prepare(&r, rings, p, d); put(p, 140, 0);
    assert(reap_reo(&r, d, receive, NULL) == PeachCeProtocol && r.owned[0] && !delivered);
    prepare(&r, rings, p, d); put(p, 144 + 0x24, 3u | 1u << 13);
    assert(!reap_reo(&r, d, receive, NULL) && !delivered && !r.owned[0] && r.discarded == 1);
    for (unsigned length = 0; length < 4100; length++) {
        if (length == 60) continue;
        prepare(&r, rings, p, d); d[4] = length << 3 | 2u << 29;
        assert(!reap_reo(&r, d, receive, NULL) && !delivered && !r.owned[0]);
    }
    prepare(&r, rings, p, d); put(p, 144 + 0x20, 0x10009 | 0x40000); /* encrypted without decrypt completion */
    assert(!reap_reo(&r, d, receive, NULL) && !delivered && r.discarded == 1);
    free(p);
    puts("PASS production RX: valid borrow/release, duplicate/stale-cookie/wrong-address quarantine, invalid TLV, ML-peer drop, 4099 invalid length cases, encryption metadata refusal");
}
