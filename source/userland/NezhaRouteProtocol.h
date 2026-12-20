/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_ROUTE_PROTOCOL_H
#define NEZHA_ROUTE_PROTOCOL_H
#include <stdint.h>
/* Darwin _IOWR('N',0x3a,...). The existing reader remains valid when
 * querying an older single-camera kernel returns ENOTTY. */
#define NZ_ROUTE_IOCTL 0xc0184e3aUL
#define NZ_ROUTE_TAG 0x4e5a5231u
enum { NzRouteQuery, NzRouteSelect };
struct NzRouteCommand {
    uint32_t version, op, lens, available;
    uint64_t token;
};
#endif
