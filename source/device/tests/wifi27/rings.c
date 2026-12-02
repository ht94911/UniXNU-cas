/* SPDX-License-Identifier: GPL-2.0-only */
/* Execute production SRNG/TX code. Only MMIO, DMA memory and time are fake. */
#include "PeachTx.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
struct Register { uint32_t address, value; };
static struct Register regs[512];
static unsigned count, writes;
static uint64_t tick;
static int read32(void *c, uint32_t off, uint32_t *v)
{
    (void)c; *v = 0;
    for (unsigned i = 0; i < count; i++) if (regs[i].address == off) *v = regs[i].value;
    return 0;
}
static int write32(void *c, uint32_t off, uint32_t v)
{
    (void)c; writes++;
    for (unsigned i = 0; i < count; i++) if (regs[i].address == off) { regs[i].value = v; return 0; }
    assert(count < 512); regs[count++] = (struct Register){off, v}; return 0;
}
static void barrier(void *c) { (void)c; }
static int health(void *c) { (void)c; return 0; }
static uint64_t now_us(void *c) { (void)c; return tick; }
static PeachSrngOps ops = {.read32 = read32, .write32 = write32, .barrier = barrier, .health = health};
static PeachMhiDma memory(size_t n, uint64_t iova)
{
    void *p = aligned_alloc(4096, (n + 4095) & ~(size_t)4095);
    assert(p); return (PeachMhiDma){p, iova, n};
}
static PeachSrng rings[PeachSrngKinds];
static PeachHtc htc;
static PeachHtt htt;
static PeachTx tx;
static void setup(void)
{
    count = writes = 0; tick = 0;
    memset(&htc, 0, sizeof(htc)); memset(&htt, 0, sizeof(htt)); memset(&tx, 0, sizeof(tx));
    htc.started = 1; htc.ops.now_us = now_us; htt.htc = &htc;
    htt.confirmed = 1; htt.metadata_version = 1;
    for (unsigned k = 0; k < PeachSrngKinds; k++) {
        size_t n = peach_srng_bytes(k, 128);
        assert(n && !peach_srng_prepare(&rings[k], k, 128, memory(n, 0x100000 + k * 0x10000), &ops));
    }
    assert(!peach_tx_prepare(&tx, rings, &htt, memory(PEACH_TX_DMA_BYTES, 0x400000), 0, 1));
    assert(!peach_srng_start_host(&rings[PeachSrngTclTx]));
    assert(!peach_srng_start_host(&rings[PeachSrngTxCompletion]));
    assert(!peach_tx_start(&tx));
    PeachHttPeer *p = &htt.peers[0];
    p->mapped = p->ast_valid = p->hash_valid = 1; p->generation = 1;
    p->peer = 3; p->ast = 4; p->hash = 5; p->mac[0] = 2; p->mac[5] = 8;
    assert(!peach_tx_bind(&tx, 0, p->mac));
}
static void cleanup(void)
{
    for (unsigned k = 0; k < PeachSrngKinds; k++) free(rings[k].memory.bytes);
    free(tx.memory.bytes);
}
static void complete(unsigned slot, uint32_t cookie, unsigned dropped)
{
    PeachSrng *r = &rings[PeachSrngTxCompletion];
    uint32_t d[8] = {(uint32_t)(tx.memory.iova + slot * PEACH_TX_BUFFER_BYTES + 2),
        5u << 8 | cookie << 12, dropped ? 1u << 13 : 0, 0, 0, 0, 0, 3u | r->loop << 28};
    memcpy((char *)r->descriptors.bytes + r->rp * 32, d, sizeof(d));
    *(uint32_t *)r->head.bytes = ((r->rp + 1) % r->entries) * r->dwords;
    /* Consuming a source descriptor alone does NOT return packet ownership. */
    *(uint32_t *)rings[PeachSrngTclTx].tail.bytes = rings[PeachSrngTclTx].wp * rings[PeachSrngTclTx].dwords;
}
int main(void)
{
    for (unsigned k = 0; k < PeachSrngKinds; k++) {
        assert(!peach_srng_bytes(k, 0) && !peach_srng_bytes(k, 3));
        assert(!peach_srng_bytes(k, 65536));
        PeachSrng r; PeachMhiDma m = memory(peach_srng_bytes(k, 4), 0x100000);
        PeachMhiDma bad = m; bad.capacity--;
        assert(peach_srng_prepare(&r, k, 4, bad, &ops));
        bad = m; bad.iova = 0x100000000ull - 64;
        assert(peach_srng_prepare(&r, k, 4, bad, &ops));
        free(m.bytes);
    }
    unsigned char packet[60] = {2, 0, 1, 2, 3, 4}; packet[12] = 8;
    setup();
    assert(peach_tx_send(&tx, packet, sizeof(packet), 0) == PeachMhiInvalid);
    assert(!peach_tx_authorize(&tx, 1));
    for (unsigned i = 0; i < 300; i++) {
        unsigned slot = tx.next;
        assert(!peach_tx_send(&tx, packet, sizeof(packet), 0));
        assert(tx.in_flight == 1 && tx.owned[slot]);
        complete(slot, tx.cookies[slot], i & 1);
        assert(!peach_tx_poll(&tx) && !tx.in_flight && !tx.owned[slot]);
    }
    assert(tx.acked == 150 && tx.dropped == 150 && tx.submitted == 300);
    uint32_t stale = tx.cookies[0];
    while (tx.next != 0) {
        unsigned slot = tx.next; assert(!peach_tx_send(&tx, packet, 60, 0));
        complete(slot, tx.cookies[slot], 0); assert(!peach_tx_poll(&tx));
    }
    assert(!peach_tx_send(&tx, packet, 60, 0) && tx.cookies[0] != stale);
    complete(0, stale, 0);
    assert(peach_tx_poll(&tx) == PeachCeProtocol && tx.owned[0] && tx.in_flight == 1);
    cleanup();
    setup(); assert(!peach_tx_authorize(&tx, 1));
    for (unsigned i = 0; i < PEACH_TX_BUFFERS; i++) assert(!peach_tx_send(&tx, packet, 60, 0));
    assert(peach_tx_send(&tx, packet, 60, 0) == PeachCeFull && tx.in_flight == PEACH_TX_BUFFERS);
    *(uint32_t *)rings[PeachSrngTclTx].tail.bytes = rings[PeachSrngTclTx].wp * 8;
    assert(peach_tx_send(&tx, packet, 60, 0) == PeachCeFull); /* no speculative reuse */
    tick = 10000001;
    assert(peach_tx_poll(&tx) == PeachMhiTimeout && tx.in_flight == PEACH_TX_BUFFERS);
    cleanup();
    setup(); assert(!peach_tx_authorize(&tx, 1));
    *(uint32_t *)rings[PeachSrngTclTx].tail.bytes = 1; /* non-DWORD-count pointer */
    assert(peach_tx_send(&tx, packet, 60, 0) == PeachCeProtocol && tx.in_flight == 1);
    unsigned old_writes = writes;
    assert(peach_tx_send(&tx, packet, 60, 0) == PeachCeProtocol && writes == old_writes);
    cleanup();
    puts("PASS production SRNG/TX: bounds, 300 completions/wraps, stale-cookie quarantine, full queue, source consumption versus ownership, timeout, poisoned ring refuses writes");
}
