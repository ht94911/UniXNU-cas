/* SPDX-License-Identifier: GPL-2.0-only */
/* Actual WMI stop command, event decoder and completion wait. Only HTC
 * transport and the clock are mocked; no hardware completion is claimed. */
#include "PeachWmi.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { Complete, Missing, WrongVdev, TransportError, UnknownEvent };
static PeachWmi wmi;
static PeachHtc htc;
static unsigned mode, polls, sends;
static uint64_t ticks, advance;
static uint64_t now_us(void *c) { (void)c; return ticks; }
static void sleep_us(void *c, unsigned n) { (void)c; ticks += n; }
static void put32(unsigned char *p, uint32_t v) { memcpy(p, &v, 4); }
int peach_htc_send(PeachHtc *h, unsigned service, const void *packet, size_t bytes)
{
    (void)h; const unsigned char *p = packet;
    assert(service == 0x100 && bytes == 12 && !wmi.vdev_stop_sent);
    assert(p[0] == 6 && p[1] == 0x50); sends++; return 0;
}
int peach_htc_poll(PeachHtc *h)
{
    (void)h; assert(wmi.vdev_stop_sent); polls++; ticks += advance;
    if (mode != Missing) {
        unsigned char packet[12] = {0};
        put32(packet, mode == UnknownEvent ? 0xabcdef : 0x5002);
        put32(packet + 4, 41u << 16 | 4u);
        put32(packet + 8, mode == WrongVdev ? 1 : 0);
        peach_wmi_receive(&wmi, packet, sizeof(packet));
    }
    return mode == TransportError ? PeachCeProtocol : 0;
}
static void setup(unsigned m, uint64_t delay)
{
    memset(&wmi, 0, sizeof(wmi)); memset(&htc, 0, sizeof(htc));
    mode = m; advance = delay; polls = sends = 0; ticks = 0;
    htc.ops.now_us = now_us; htc.ops.sleep_us = sleep_us;
    wmi.htc = &htc; wmi.vdev_started = 1;
}
int main(void)
{
    const uint64_t delays[] = {9999999, 10000000, 10001000};
    for (unsigned i = 0; i < sizeof(delays) / sizeof(delays[0]); i++) {
        setup(Complete, delays[i]);
        assert(!peach_wmi_vdev_stop(&wmi));
        assert(wmi.vdev_stopped && !wmi.vdev_started && !wmi.error && polls == 1 && sends == 1);
    }
    setup(Missing, 10000000);
    assert(peach_wmi_vdev_stop(&wmi) == PeachMhiTimeout && !wmi.vdev_stopped && polls == 1);
    setup(UnknownEvent, 10000000);
    assert(peach_wmi_vdev_stop(&wmi) == PeachMhiTimeout && !wmi.vdev_stopped);
    setup(WrongVdev, 10000000);
    assert(peach_wmi_vdev_stop(&wmi) == PeachCeProtocol && !wmi.vdev_stopped);
    setup(TransportError, 10000000);
    assert(peach_wmi_vdev_stop(&wmi) == PeachCeProtocol && wmi.vdev_stopped);
    puts("PASS production WMI wait: validated completion before/at/after poll deadline wins; absent/wrong/unknown events and simultaneous transport errors still fail without replay");
}
