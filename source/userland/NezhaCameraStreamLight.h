/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_STREAM_LIGHT_H
#define NEZHA_CAMERA_STREAM_LIGHT_H
#include "NezhaLightProtocol.h"
#include <stdbool.h>
#include <stdint.h>
bool nz_capture_light_command(unsigned,unsigned,unsigned,struct NzLightRequest *);
/* The kernel reports DMA completion in Mach absolute ticks. Full-frame
 * readout and integration can each take one period of this 30 fps mode. */
static inline uint64_t nz_light_exposed_after(uint64_t now,uint32_t numer,uint32_t denom)
{
    if (!numer || !denom) return 0;
    const uint64_t divisor=30ULL*numer;
    const uint64_t wait=(2000000000ULL*denom+divisor-1)/divisor;
    return wait>UINT64_MAX-now ? 0 : now+wait;
}
uint64_t nz_light_still_time(void);
void nz_photo_flash_setting(int);
bool nz_photo_flash_requested(void);
#endif
