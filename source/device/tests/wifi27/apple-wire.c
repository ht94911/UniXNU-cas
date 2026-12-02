/* SPDX-License-Identifier: GPL-2.0-only */
#include "PeachAppleWire.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
static int cleared(const void *v, size_t n)
{ const unsigned char *p = v; while (n--) if (*p++) return 0; return 1; }
int main(void)
{
    PeachAppleJoin27 j = { .version = 1, .auth_lower = 1, .auth_upper = 0x10 };
    j.network.ssid_bytes = 4; memcpy(j.network.ssid, "test", 4);
    j.network.key_version = 1; j.network.key_bytes = 32; j.network.key_cipher = 6;
    memset(j.network.key, 0xa5, 32);
    PeachAppleDecodedJoin out;
    assert(!peach_apple_decode_join(&j, sizeof(j), &out) && out.modern && out.secured);
    assert(out.network.key_bytes == 32 && !memcmp(out.network.key, j.network.key, 32));
    /* Live24A446 metadata: modern656/version1/mode2/lower1/upper8,
     * key version1/length32/cipher6. All network/key contents are synthetic. */
    j.mode = 2; j.auth_upper = 8;
    assert(!peach_apple_decode_join(&j, sizeof(j), &out) && out.modern && out.secured);
    assert(out.network.key_bytes == 32 && !memcmp(out.network.key, j.network.key, 32));
    j.auth_upper = 0x10;
    unsigned char unaligned[657]; memcpy(unaligned + 1, &j, sizeof(j));
    assert(!peach_apple_decode_join(unaligned + 1, sizeof(j), &out));
    for (unsigned n = 0; n < 700; n++) {
        if (n == 592 || n == 656) continue;
        memset(&out, 0xff, sizeof(out));
        assert(peach_apple_decode_join(&j, n, &out) && cleared(&out, sizeof(out)));
    }
    PeachAppleJoinLegacy old = { .version = 1, .auth_lower = 1, .auth_upper = 8, .network = j.network };
    assert(!peach_apple_decode_join(&old, sizeof(old), &out) && !out.modern);
    for (unsigned n = 0; n <= 65; n++) {
        j.network.key_cipher = 10; j.network.key_bytes = n; memset(j.network.key, 'A', 64);
        int ok = !peach_apple_decode_join(&j, sizeof(j), &out);
        assert(ok == (n >= 8 && n <= 63));
    }
    j.network.key_bytes = 8; j.network.key[0] = 0;
    assert(peach_apple_decode_join(&j, sizeof(j), &out));
    j.auth_upper = 0; j.network.key_bytes = 0;
    assert(!peach_apple_decode_join(&j, sizeof(j), &out) && !out.secured);
    j.network.key_bytes = 32;
    assert(peach_apple_decode_join(&j, sizeof(j), &out)); /* no downgrade */
    j.auth_upper = 0x10; j.network.key_cipher = 6;
    for (unsigned n = 0; n < 34; n++) {
        j.network.ssid_bytes = n;
        assert((!peach_apple_decode_join(&j, sizeof(j), &out)) == (n >= 1 && n <= 32));
    }
    j.network.ssid_bytes = 4; j.network.bssid[0] = 1;
    assert(peach_apple_decode_join(&j, sizeof(j), &out));
    j.network.bssid[0] = 0;
    for (unsigned upper = 1; upper <= 0x80; upper <<= 1) {
        j.auth_upper = upper;
        assert((!peach_apple_decode_join(&j, sizeof(j), &out)) == (upper == 8 || upper == 0x10));
    }
    PeachAppleAssocEvent27 event;
    memset(&event, 0xff, sizeof(event));
    peach_apple_assoc_event(&event, 9, NULL);
    assert(event.result == 9 && event.has_result == 1);
    assert(cleared(&event, 0x214));
    unsigned char bssid[6] = {2, 0, 1, 2, 3, 4};
    peach_apple_assoc_event(&event, 1, bssid);
    assert(!memcmp(event.attempts[0], bssid, 6) && cleared((char *)&event + 6, 0x214 - 6));
    puts("PASS Apple80211 production decoder: exact 592/656 layouts, all length boundaries, alignment, credentials, no downgrade, fully initialized 540-byte events");
}
