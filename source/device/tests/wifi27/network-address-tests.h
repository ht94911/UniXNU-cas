/* SPDX-License-Identifier: GPL-2.0-only */
static void put16(unsigned char *p, unsigned n) { p[0] = (unsigned char)(n >> 8); p[1] = (unsigned char)n; }
int main(void)
{
    PeachNetNetwork n;
    for (unsigned i = 0; i < 3; i++) addresses[i].sin_family = AF_INET;
    memcpy(&addresses[0].sin_addr, "\xa9\xfe\x01\x02", 4);
    peach_net_network(&n); assert(!n.valid_ipv4 && n.ipv4[0] == 169 && allocations == frees);
    memcpy(&addresses[1].sin_addr, "\x7f\x00\x00\x01", 4);
    memcpy(&addresses[2].sin_addr, "\xc0\xa8\x01\x09", 4);
    peach_net_network(&n); assert(n.valid_ipv4 && n.ipv4[0] == 192 && n.ipv4[3] == 9 && allocations == frees);
    net_data_blocked = 1; peach_net_network(&n); assert(!n.valid_ipv4 && !n.ipv4[0]); net_data_blocked = 0;
    net_online = 0; peach_net_network(&n); assert(!n.valid_ipv4); net_online = 1;
    list_error = ENXIO; peach_net_network(&n); assert(!n.valid_ipv4 && allocations == frees); list_error = 0;
    unsigned char p[286] = {0}; unsigned char *ip = p + 14, *udp = ip + 20, *boot = udp + 8;
    put16(p + 12, 0x800); ip[0] = 0x45; ip[9] = 17; put16(ip + 2, sizeof(p) - 14);
    put16(udp, 68); put16(udp + 2, 67); put16(udp + 4, sizeof(p) - 34);
    boot[0] = 1; boot[1] = 1; boot[2] = 6; memcpy(boot + 28, net_mac, 6); boot[4] = 7;
    memcpy(boot + 236, "\x63\x82\x53\x63", 4); boot[240] = 53; boot[241] = 1; boot[242] = 1; boot[243] = 255;
    observe_frame(0, p, sizeof(p)); assert(net_observed.dhcp_tx == 1 && net_dhcp_xid_valid && net_dhcp_xid[0] == 7);
    put16(udp, 67); put16(udp + 2, 68); boot[0] = 2; boot[242] = 5;
    memcpy(boot + 16, "\x0a\x00\x00\x09", 4);
    boot[4] = 8; observe_frame(1, p, sizeof(p)); assert(!net_observed.dhcp_ack && !net_observed.dhcp_rx);
    boot[4] = 7; boot[28] ^= 1; observe_frame(1, p, sizeof(p)); assert(!net_observed.dhcp_ack);
    boot[28] ^= 1; observe_frame(1, p, sizeof(p)); assert(net_observed.dhcp_ack && net_observed.dhcp_rx == 1);
    peach_net_network(&n); assert(n.offered[0] == 10 && n.ipv4[0] == 192 && n.valid_ipv4); /* independent facts */
    boot[242] = 6; observe_frame(1, p, sizeof(p)); assert(!net_observed.dhcp_ack && net_observed.dhcp_rx_type == 6);
    assert(net_observed.tx_frames == 1 && net_observed.rx_frames == 4 && allocations == frees);
    puts("PASS production IPv4/packet observation: real KPI list ownership, link/address gates, DHCP client/xid/direction and ACK separated from installed IP");
}
