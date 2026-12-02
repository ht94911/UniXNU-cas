/* SPDX-License-Identifier: GPL-2.0-only */
/* Production STA state machine with explicit clock/WMI/peer/queue mocks.
 * These fault cases distinguish TX completion, auth and association failures;
 * they are not firmware or over-the-air acceptance evidence. */
#include "PeachStation.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { Good, AuthTimeout, AssocTimeout, TxTimeout, AssocRejected, ProgressError, NoTxAck,
       AuthAtDeadline, AssocAtDeadline, AssocRejectAtDeadline, AssocBadAtDeadline,
       AssocWithDuplicateAtDeadline };
static PeachStation station;
static PeachWmi wmi;
static PeachHtc htc;
static PeachHtt htt;
static PeachRx rx;
static PeachTx tx;
static PeachHttPeer peer;
static PeachWmiMgmt response;
static unsigned mode, pending, delayed, auth_tx, assoc_tx, authorizations, revocations;
static uint64_t ticks;
static uint64_t now_us(void *c) { (void)c; return ticks; }
static void sleep_us(void *c, unsigned n) { (void)c; ticks += n; }
static void put16(unsigned char *p, unsigned v) { p[0] = v; p[1] = v >> 8; }
int peach_htc_poll(PeachHtc *h)
{
    (void)h;
    if (delayed) {
        delayed = 0; ticks += 1000000;
        pending = mode == AssocWithDuplicateAtDeadline ? 2 : 1;
    }
    return mode == ProgressError ? PeachCeProtocol : 0;
}
const PeachHttPeer *peach_htt_peer(const PeachHtt *h, unsigned v, const unsigned char m[6])
{ (void)h; (void)v; (void)m; return &peer; }
int peach_tx_authorize(PeachTx *t, unsigned enabled)
{ (void)t; if (enabled) authorizations++; else revocations++; return 0; }
int peach_tx_bind(PeachTx *t, unsigned v, const unsigned char m[6])
{ (void)v; (void)m; t->bound = 1; return 0; }
int peach_tx_unbind(PeachTx *t) { t->bound = 0; return 0; }
PeachMhiDma peach_rx_queue(const PeachRx *r, unsigned tid)
{ (void)r; (void)tid; return (PeachMhiDma){0}; }
int peach_rx_new_queues(PeachRx *r, PeachMhiDma d) { (void)r; (void)d; return 0; }
int peach_wmi_peer_create(PeachWmi *w, const unsigned char m[6], unsigned t)
{ (void)w; (void)m; (void)t; return 0; }
int peach_wmi_vdev_start(PeachWmi *w, unsigned i, unsigned pmf)
{ assert(!pmf); w->vdev_started = 1; memcpy(w->vdev_bssid, w->bss[i].bssid, 6); return 0; }
int peach_wmi_peer_queue(PeachWmi *w, const PeachHtt *h, const unsigned char m[6], unsigned tid, PeachMhiDma q)
{ (void)w; (void)h; (void)m; (void)tid; (void)q; return 0; }
int peach_wmi_wmm(PeachWmi *w, const unsigned char *ies, size_t n)
{ (void)w; (void)ies; (void)n; return 0; }
int peach_wmi_peer_assoc(PeachWmi *w, const PeachHtt *h, const PeachWmiAssociation *a)
{ (void)w; (void)h; assert(a->aid == 1); return 0; }
int peach_wmi_vdev_up(PeachWmi *w) { (void)w; return 0; }
int peach_wmi_retire_unkeyed(PeachWmi *w, PeachHtt *h, uint32_t g)
{ (void)w; (void)h; (void)g; return 0; }
int peach_wmi_mgmt_tx(PeachWmi *w, const void *packet, size_t bytes)
{
    const unsigned char *f = packet;
    assert(bytes >= 30 && !pending && !memcmp(f + 4, w->vdev_bssid, 6));
    const unsigned is_auth = f[0] == 0xb0;
    if (is_auth) auth_tx++; else { assert(!f[0]); assoc_tx++; }
    if (mode == TxTimeout) return PeachMhiTimeout;
    if ((is_auth && mode == AuthTimeout) || (!is_auth && mode == AssocTimeout) || mode == ProgressError)
        return 0;
    memset(&response, 0, sizeof(response));
    response.bytes = is_auth ? 30 : 36;
    response.frame[0] = is_auth ? 0xb0 : 0x10;
    memcpy(response.frame + 4, w->mac, 6);
    if (is_auth) put16(response.frame + 26, 2);
    else {
        put16(response.frame + 24, 17); put16(response.frame + 28, 1);
        if (mode == AssocRejected || mode == AssocRejectAtDeadline) put16(response.frame + 26, 13);
        static const unsigned char rates[] = {1, 4, 0x82, 0x84, 0x8b, 0x96};
        memcpy(response.frame + 30, rates, sizeof(rates));
    }
    pending = 1;
    if ((is_auth && mode == AuthAtDeadline) || (!is_auth && mode >= AssocAtDeadline)) {
        pending = 0; delayed = 1;
        if (mode == AssocBadAtDeadline) response.bytes = 29;
    }
    return mode == NoTxAck ? PeachMhiDeviceError : 0;
}
int peach_wmi_mgmt_rx(PeachWmi *w, PeachWmiMgmt *out)
{
    (void)w; if (!pending) return PeachWmiNoFrame;
    *out = response;
    if (pending == 2) { out->frame[0] = 0xb0; out->bytes = 30; }
    pending--; return 0;
}
static void setup(unsigned m)
{
    memset(&wmi, 0, sizeof(wmi)); memset(&htc, 0, sizeof(htc)); memset(&htt, 0, sizeof(htt));
    memset(&rx, 0, sizeof(rx)); memset(&tx, 0, sizeof(tx)); memset(&peer, 0, sizeof(peer));
    mode = m; pending = delayed = auth_tx = assoc_tx = authorizations = revocations = 0; ticks = 0;
    htc.ops.now_us = now_us; htc.ops.sleep_us = sleep_us; wmi.htc = &htc;
    wmi.ready = htt.confirmed = rx.started = tx.started = 1;
    peer.generation = 7; peer.ast_valid = peer.hash_valid = 1;
    wmi.mac[0] = 2; wmi.mac[5] = 1;
    wmi.regulatory[0].valid = 1; wmi.regulatory[0].generation = wmi.scan_reg_generation = 7;
    wmi.bss_count = wmi.scan_done = 1;
    PeachWmiBss *b = &wmi.bss[0];
    b->frequency = 2437; b->beacon_interval = 100; b->dtim_period = 1; b->capability = 17;
    b->bssid[0] = 2; b->bssid[5] = 2; b->ssid_bytes = 4; memcpy(b->ssid, "TEST", 4);
    static const unsigned char ies[] = {1,4,0x82,0x84,0x8b,0x96,48,20,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,2,0,0};
    b->ie_bytes = sizeof(ies); memcpy(b->ies, ies, sizeof(ies));
    assert(!peach_station_init(&station, &wmi, &htt, &rx, &tx));
}
static void failed(unsigned m, int error, unsigned phase, unsigned operation, unsigned auth, unsigned assoc)
{
    setup(m); assert(peach_station_associate(&station, 0, PeachStationWpa2Psk) == error);
    assert(station.phase == PeachStationFailed && station.error == error);
    assert(station.failed_phase == phase && station.failed_operation == operation);
    assert(station.auth_attempts == auth && station.assoc_attempts == assoc);
    assert(auth_tx == auth && assoc_tx == assoc && !authorizations && revocations);
}
int main(void)
{
    failed(AuthTimeout, PeachMhiTimeout, PeachStationAuth, PeachStationStepAuthResponse, 3, 0);
    assert(ticks == 3000000 && !station.responses_seen);
    failed(AssocTimeout, PeachMhiTimeout, PeachStationAssoc, PeachStationStepAssocResponse, 1, 1);
    assert(ticks == 1000000 && station.responses_seen == 1 && station.last_response_subtype == 0xb0);
    failed(TxTimeout, PeachMhiTimeout, PeachStationAuth, PeachStationStepAuthTx, 1, 0);
    assert(!ticks && !station.responses_seen);
    failed(AssocRejected, PeachMhiDeviceError, PeachStationAssoc, PeachStationStepAssocResponse, 1, 1);
    assert(station.on_air_status == 13 && station.last_response_subtype == 0x10);
    /* Nested progress failure must retain the auth phase, not Failed (6). */
    failed(ProgressError, PeachCeProtocol, PeachStationAuth, PeachStationStepAuthResponse, 1, 0);
    for (unsigned i = 0; i < 2; i++) {
        setup(i ? NoTxAck : Good);
        assert(!peach_station_associate(&station, 0, PeachStationWpa2Psk));
        assert(station.phase == PeachStationAwaitKeys && station.operation == PeachStationStepMonitor);
        assert(!station.error && !station.failed_phase && !station.failed_operation);
        assert(!authorizations && tx.bound && station.responses_seen == 2);
    }
    /* A response can be queued by the same progress call that crosses the
     * deadline. It must be consumed before reporting 'no response'. */
    const unsigned late[] = {AssocAtDeadline, AuthAtDeadline, AssocWithDuplicateAtDeadline};
    for (unsigned i = 0; i < sizeof(late) / sizeof(late[0]); i++) {
        setup(late[i]);
        assert(!peach_station_associate(&station, 0, PeachStationWpa2Psk));
        assert(station.phase == PeachStationAwaitKeys && !authorizations);
        assert(auth_tx == 1 && assoc_tx == 1 && !pending && !delayed);
        assert(ticks >= 1000000 && ticks <= 1001000);
    }
    failed(AssocRejectAtDeadline, PeachMhiDeviceError, PeachStationAssoc, PeachStationStepAssocResponse, 1, 1);
    assert(station.on_air_status == 13);
    failed(AssocBadAtDeadline, PeachCeProtocol, PeachStationAssoc, PeachStationStepAssocResponse, 1, 1);
    puts("PASS production STA: deadline-edge responses/rejections/malformed frames and duplicate drain, distinct auth/association/TX timeouts, nested failure provenance, unchanged attempts/waits, no data authorization before keys");
}
