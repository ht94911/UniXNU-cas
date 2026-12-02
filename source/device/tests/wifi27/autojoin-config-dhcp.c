/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <stdio.h>
#include "NezhaWifiAutoConfig.h"
#include "qcom/PeachDhcp.h"

static void rejected(const unsigned char *s, size_t n)
{
    PeachNetRequest r; memset(&r, 0xa5, sizeof(r));
    assert(nezha_wifi_auto_parse(s, n, &r) == EINVAL);
    const unsigned char *p = (const void *)&r;
    for (size_t i = 0; i < sizeof(r); i++) assert(!p[i]);
}
static void be16(unsigned char *p, unsigned n) { p[0] = (unsigned char)(n >> 8); p[1] = (unsigned char)n; }
int main(void)
{
    PeachNetRequest r;
    const unsigned char simple[] = "Test Net\npassword123\n";
    assert(!nezha_wifi_auto_parse(simple, sizeof(simple) - 1, &r));
    assert(r.action == PeachControlJoin && r.join.security == PeachStationWpa2Psk && r.join.ssid_bytes == 8);
    assert(r.passphrase_bytes == 11 && !memcmp(r.passphrase, "password123", 11));
    const unsigned char crlf[] = "\xef\xbb\xbf Test Net \r\npass word\r\n";
    assert(!nezha_wifi_auto_parse(crlf, sizeof(crlf) - 1, &r) && r.join.ssid_bytes == 10 && r.passphrase_bytes == 9);
    assert(!nezha_wifi_auto_parse((const void *)"open\n\n", 6, &r) && r.join.security == PeachStationOpen && !r.passphrase_bytes);
    assert(!nezha_wifi_auto_parse((const void *)"open\n", 5, &r));
    rejected(NULL, 0); rejected((const void *)"\npassword", 9);
    rejected((const void *)"test\nshort", 10); rejected((const void *)"test\npassword\nextra", 19);
    rejected((const void *)"test\npassword\n\n", 15);
    rejected((const void *)"test\rnetwork\npassword", 21);
    rejected((const void *)"test\0net\npassword", 17);
    rejected((const void *)"test\npass\x80word", 14);
    unsigned char max[NEZHA_WIFI_AUTO_MAX_BYTES];
    memcpy(max, "\xef\xbb\xbf", 3); memset(max + 3, 's', 32); memcpy(max + 35, "\r\n", 2);
    memset(max + 37, 'a', 64); memcpy(max + 101, "\r\n", 2);
    assert(!nezha_wifi_auto_parse(max, 103, &r) && !r.passphrase_bytes);
    for (unsigned i = 0; i < 32; i++) assert(r.join.pmk[i] == 0xaa);
    max[100] = 'g'; rejected(max, 103); max[100] = 'a';
    max[35] = 's'; rejected(max, 103); rejected(max, 105);
    /* Every prefix of bounded random data exercises the real parser under ASan. */
    unsigned seed = 1;
    for (unsigned round = 0; round < 2000; round++) {
        for (unsigned i = 0; i < sizeof(max); i++) { seed = seed * 1664525u + 1013904223u; max[i] = (unsigned char)(seed >> 24); }
        for (unsigned n = 0; n <= sizeof(max); n++) (void)nezha_wifi_auto_parse(max, n, &r);
    }
    unsigned char frame[350] = {0}; be16(frame + 12, 0x800);
    unsigned char *ip = frame + 14, *udp = ip + 20, *boot = udp + 8;
    ip[0] = 0x45; ip[9] = 17; be16(udp, 67); be16(udp + 2, 68);
    boot[0] = 2; boot[1] = 1; boot[2] = 6;
    memcpy(boot + 236, "\x63\x82\x53\x63", 4); memcpy(boot + 16, "\x0a\x00\x00\x05", 4);
    unsigned char opts[] = {53,1,5, 1,4,255,255,255,0, 3,4,10,0,0,1, 6,4,10,0,0,2, 255};
    memcpy(boot + 240, opts, sizeof(opts));
    unsigned packet_bytes = 14 + 20 + 8 + 240 + sizeof(opts);
    be16(ip + 2, packet_bytes - 14); be16(udp + 4, packet_bytes - 34);
    PeachDhcpObservation d;
    assert(peach_dhcp_inspect(frame, packet_bytes, &d));
    assert(d.message == 5 && !d.outbound && d.address[3] == 5 && d.router[3] == 1 && d.dns[3] == 2);
    for (unsigned n = 0; n < packet_bytes; n++) assert(!peach_dhcp_inspect(frame, n, &d));
    be16(ip + 6, 0x2000); assert(!peach_dhcp_inspect(frame, packet_bytes, &d)); be16(ip + 6, 0);
    boot[240 + sizeof(opts) - 1] = 0; assert(!peach_dhcp_inspect(frame, packet_bytes, &d)); boot[240 + sizeof(opts) - 1] = 255;
    boot[241] = 255; assert(!peach_dhcp_inspect(frame, packet_bytes, &d)); boot[241] = 1;
    boot[2] = 16; assert(!peach_dhcp_inspect(frame, packet_bytes, &d)); boot[2] = 6;
    be16(udp, 68); be16(udp + 2, 67); boot[0] = 1; boot[242] = 1;
    assert(peach_dhcp_inspect(frame, packet_bytes, &d) && d.outbound && d.message == 1);
    for (unsigned round = 0; round < 10000; round++) {
        for (unsigned i = 0; i < sizeof(frame); i++) { seed = seed * 1664525u + 1013904223u; frame[i] = (unsigned char)(seed >> 24); }
        (void)peach_dhcp_inspect(frame, round % sizeof(frame), &d);
    }
    puts("PASS production configuration and DHCP parsers: boundaries, CRLF/BOM, open/WPA2/PMK, no partial secrets, malformed/truncated/fragmented input");
}
