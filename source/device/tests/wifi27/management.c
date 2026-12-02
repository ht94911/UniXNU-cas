/* SPDX-License-Identifier: GPL-2.0-only */
/* Production WMI event decoder; all frames and radio state are synthetic. */
#include "PeachWmi.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const unsigned char mac[6] = {2, 0, 0, 0, 0, 1};
static const unsigned char ap[6] = {2, 0, 0, 0, 0, 2};
static unsigned char packet[2048];
static PeachWmi w;
static void put32(unsigned char *p, uint32_t v) { memcpy(p, &v, 4); }
static unsigned char *prepare(unsigned subtype, unsigned bytes)
{
    memset(&w, 0, sizeof(w)); memset(packet, 0, sizeof(packet));
    w.vdev_started = 1; w.vdev_frequency = 2437; w.radio.pdev = 1;
    memcpy(w.mac, mac, 6); memcpy(w.vdev_bssid, ap, 6);
    put32(packet, 0x7001); put32(packet + 4, 44u << 16 | 68u);
    put32(packet + 24, bytes); put32(packet + 68, 1); put32(packet + 72, 2437);
    put32(packet + 76, 17u << 16 | bytes);
    unsigned char *f = packet + 80;
    f[0] = subtype; memcpy(f + 4, mac, 6); memcpy(f + 10, ap, 6); memcpy(f + 16, ap, 6);
    return f;
}
static void check(unsigned bytes, unsigned rejected)
{
    peach_wmi_receive(&w, packet, 80 + bytes);
    assert(!w.error && w.mgmt_observation_count == 1);
    const PeachWmiMgmtObservation *o = &w.mgmt_observations[0];
    assert(o->bytes == bytes && o->rejected == rejected);
    assert(w.mgmt_count == (rejected == 0));
    if (!rejected) {
        PeachWmiMgmt result;
        assert(!peach_wmi_mgmt_rx(&w, &result));
        assert(result.bytes == bytes && !memcmp(result.frame, packet + 80, bytes));
    }
}
int main(void)
{
    const unsigned subtypes[] = {0xb0, 0x10, 0x30, 0xa0, 0xc0};
    for (unsigned i = 0; i < sizeof(subtypes) / sizeof(subtypes[0]); i++) {
        prepare(subtypes[i], 30); check(30, 0);
    }
    prepare(0x10, 30); put32(packet + 28, 7); check(30, PeachWmiMgmtBadStatus);
    assert(w.mgmt_observations[0].firmware_status == 7);
    prepare(0x10, 30); put32(packet + 68, 2); check(30, PeachWmiMgmtBadPdev);
    prepare(0x10, 30)[0] |= 1; check(30, PeachWmiMgmtBadHeader);
    prepare(0x10, 30); put32(packet + 72, 2412); check(30, PeachWmiMgmtWrongChannel);
    prepare(0x10, 30)[10] ^= 2; check(30, PeachWmiMgmtWrongPeer);
    prepare(0x10, 30)[16] ^= 2; check(30, PeachWmiMgmtWrongPeer);
    prepare(0x10, 30)[4] ^= 2; check(30, PeachWmiMgmtWrongDestination);
    /* Multicast may carry deauthentication, never our association response. */
    prepare(0xc0, 26)[4] |= 1; check(26, 0);
    prepare(0x10, 30)[4] |= 1; check(30, PeachWmiMgmtWrongDestination);
    prepare(0x10, 30)[1] = 4; check(30, PeachWmiMgmtFragment);
    prepare(0x10, 30)[22] = 1; check(30, PeachWmiMgmtFragment);
    prepare(0x10, 30)[1] = 0x40; check(30, PeachWmiMgmtProtected);
    prepare(0x10, 29); check(29, PeachWmiMgmtBadLength);
    prepare(0xc0, 25); check(25, PeachWmiMgmtBadLength);
    prepare(0x10, PEACH_WMI_MGMT_BYTES + 1); check(PEACH_WMI_MGMT_BYTES + 1, PeachWmiMgmtBadLength);
    prepare(0x10, PEACH_WMI_MGMT_BYTES); check(PEACH_WMI_MGMT_BYTES, 0);
    prepare(0x10, 30)[1] = 8; check(30, 0); /* Retry flag is valid. */
    prepare(0x10, 30);
    w.mgmt_count = PEACH_WMI_MGMT_FRAMES;
    peach_wmi_receive(&w, packet, 110);
    assert(!w.error && w.mgmt_count == PEACH_WMI_MGMT_FRAMES && w.mgmt_dropped == 1);
    assert(w.mgmt_observations[0].rejected == PeachWmiMgmtQueueFull);
    /* Capping observations does not drop otherwise valid received frames. */
    prepare(0x10, 30);
    for (unsigned i = 0; i < 100; i++) {
        peach_wmi_receive(&w, packet, 110); PeachWmiMgmt result;
        assert(!w.error && !peach_wmi_mgmt_rx(&w, &result));
    }
    assert(w.mgmt_observation_count == PEACH_WMI_MGMT_OBSERVATIONS);
    assert(w.mgmt_observation_dropped == 100 - PEACH_WMI_MGMT_OBSERVATIONS && !w.mgmt_dropped);
    prepare(0x10, 30); w.vdev_stop_sent = 1;
    peach_wmi_receive(&w, packet, 110); assert(!w.mgmt_count && !w.mgmt_observation_count);
    prepare(0x10, 30); w.vdev_started = 0;
    peach_wmi_receive(&w, packet, 110); assert(!w.mgmt_count && !w.mgmt_observation_count);
    prepare(0x10, 23);
    peach_wmi_receive(&w, packet, 103); assert(!w.mgmt_count && !w.mgmt_observation_count);
    puts("PASS production management RX: status/pdev/address/channel/length/fragment/PMF filters, retry flag, queue pressure, bounded observation without packet loss");
}
