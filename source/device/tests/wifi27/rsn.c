/* SPDX-License-Identifier: GPL-2.0-only */
/* Production RSN code with host crypto/RNG dependencies. No radio is simulated
 * by the cryptographic assertions; transport is provided by the real core. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <openssl/rand.h>
#include "../../package/NezhaWcn7860/qcom/PeachRsn.c"
void read_random(void *p, unsigned n) { assert(RAND_bytes(p, n) == 1); }
static uint64_t ticks;
static uint64_t now_us(void *p) { (void)p; return ticks; }
static PeachHtc htc;
static PeachHtt htt;
static PeachWmi wmi;
static PeachTx tx;
static PeachStation station;
static PeachRsn rsn;
static void setup(void)
{
    memset(&htc, 0, sizeof(htc)); memset(&htt, 0, sizeof(htt)); memset(&wmi, 0, sizeof(wmi));
    memset(&tx, 0, sizeof(tx)); memset(&station, 0, sizeof(station)); memset(&rsn, 0, sizeof(rsn));
    htc.ops.now_us = now_us; htt.htc = &htc; wmi.htc = &htc;
    unsigned char ap[6] = {2, 1, 2, 3, 4, 5};
    memcpy(station.bssid, ap, 6); memcpy(rsn.ap_bssid, ap, 6);
    memcpy(htt.peers[0].mac, ap, 6); htt.peers[0].mapped = 1;
    htt.peers[0].generation = station.peer_generation = 7; htt.peers[0].peer = 3;
    station.wmi = &wmi; station.htt = &htt; station.tx = &tx;
    rsn.station = &station; rsn.phase = PeachRsnConnected;
    wmi.keys[0].installed = 1; wmi.keys[0].generation = 11;
    wmi.mac[0] = 2; wmi.mac[5] = 9;
    tx.prepared = 1;
}
int main(void)
{
    unsigned char pmk[32];
    static const unsigned char expected[32] = {
        0xf4,0x2c,0x6f,0xc5,0x2d,0xf0,0xeb,0xef,0x9e,0xbb,0x4b,0x90,0xb3,0x8a,0x5f,0x90,
        0x2e,0x83,0xfe,0x1b,0x13,0x5a,0x70,0xe2,0x3a,0xed,0x76,0x2e,0x97,0x10,0xa1,0x2e};
    assert(!peach_rsn_pmk("password", 8, "IEEE", 4, pmk));
    assert(!memcmp(pmk, expected, sizeof(pmk))); /* IEEE PSK known-answer */
    assert(peach_rsn_pmk("bad", 3, "IEEE", 4, pmk));
    setup();
    PeachRxInfo info = {.peer = 3, .tid = 0, .encrypted = 1, .cipher = 6, .decrypted = 1, .pn = 1};
    memcpy(info.transmitter, station.bssid, 6);
    unsigned char packet[60] = {0}; memcpy(packet, wmi.mac, 6);
    memcpy(packet + 6, station.bssid, 6); packet[12] = 8;
    assert(peach_rsn_receive(&rsn, packet, sizeof(packet), &info) == 1);
    assert(!peach_rsn_receive(&rsn, packet, sizeof(packet), &info)); /* replay */
    info.pn = 2; assert(peach_rsn_receive(&rsn, packet, sizeof(packet), &info));
    info.tid = 1; info.pn = 1; assert(peach_rsn_receive(&rsn, packet, sizeof(packet), &info));
    info.tid = 17; assert(!peach_rsn_receive(&rsn, packet, sizeof(packet), &info));
    info.tid = 0; info.pn = 0; assert(!peach_rsn_receive(&rsn, packet, sizeof(packet), &info));
    info.pn = 1ull << 48; assert(!peach_rsn_receive(&rsn, packet, sizeof(packet), &info));
    info.pn = 3; info.decrypted = 0; assert(!peach_rsn_receive(&rsn, packet, sizeof(packet), &info));
    info.decrypted = 1; info.key_index = 1; assert(!peach_rsn_receive(&rsn, packet, sizeof(packet), &info));
    for (unsigned n = 4; n < 300; n++) {
        info.key_index = n; info.multicast = 1;
        assert(!peach_rsn_receive(&rsn, packet, sizeof(packet), &info));
    }
    info.key_index = 1; info.multicast = 1; packet[0] = 1;
    wmi.keys[2].installed = 1; wmi.keys[2].generation = 3; wmi.keys[2].rsc = 20;
    info.pn = 20; assert(!peach_rsn_receive(&rsn, packet, sizeof(packet), &info));
    info.pn = 21; assert(peach_rsn_receive(&rsn, packet, sizeof(packet), &info));
    assert(!peach_rsn_receive(&rsn, packet, sizeof(packet), &info));
    wmi.keys[2].generation++; wmi.keys[2].rsc = 30;
    assert(!peach_rsn_receive(&rsn, packet, sizeof(packet), &info));
    info.pn = 31; assert(peach_rsn_receive(&rsn, packet, sizeof(packet), &info));
    htt.peers[0].generation++; info.pn++;
    assert(!peach_rsn_receive(&rsn, packet, sizeof(packet), &info));
    setup(); rsn.phase = PeachRsnKeys; rsn.deadline = 1000;
    wmi.key_pending = 1; tx.authorized = 0;
    assert(peach_rsn_poll(&rsn) == PeachCeProtocol && !tx.authorized); /* no ACK means no data */
    setup(); rsn.phase = PeachRsnM1; rsn.deadline = 1000; ticks = 1000;
    memset(rsn.pmk, 0x55, sizeof(rsn.pmk));
    assert(peach_rsn_poll(&rsn) == PeachMhiTimeout && rsn.phase == PeachRsnFailed);
    assert(!memcmp(rsn.pmk, (unsigned char[32]){0}, 32));
    peach_rsn_clear(&rsn);
    assert(!memcmp(&rsn, &(PeachRsn){0}, sizeof(rsn)));
    puts("PASS production RSN: IEEE PSK vector, peer/key generations, per-TID PN, invalid key indices, no data before WMI ACK, timeout and secret erasure");
}
