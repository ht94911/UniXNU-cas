// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
size_t als_integration_ack(uint8_t *, uint16_t transaction);
size_t als_integration_lookup(uint8_t *, bool present);
size_t als_integration_light(uint8_t *, uint64_t ssc_ticks, uint32_t lux_bits, uint8_t accuracy);
size_t als_integration_no_error(uint8_t *);
#ifdef __cplusplus
}
#endif
