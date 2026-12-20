/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_LIGHT_PROTOCOL_H
#define NEZHA_LIGHT_PROTOCOL_H
#include <stdint.h>
/* Darwin _IOWR('N',0x39,NzLightRequest), no raw register interface. */
#define NZ_LIGHT_IO 0xc0184e39UL
#define NZ_LIGHT_DEVICE "/dev/nezha-light"
struct NzLightRequest {
    uint32_t version, op, level, duration_ms;
    uint32_t owner, active_level;
};
enum { NzQueryLight, NzSystemLight, NzViewfinderLight, NzShutterLight };
#endif
