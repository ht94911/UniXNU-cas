// SPDX-License-Identifier: BSD-2-Clause-Patent
// nezha battery readings (NezhaBattery.c, bq27z561 over GPI DMA I2C) for NezhaBatteryService.cpp.
#pragma once
#include <stdint.h>
#include <stdbool.h>

struct nezha_battery {
	int valid;
	int percent;                 /* 0..100, gauge state of charge */
	int voltage_mv, current_ma;  /* current: positive while charging */
	int temperature_c10;         /* tenths of a degree C */
	int remaining_mah, full_mah, design_mah, cycles, health, flags;
	int charging, external, full;
};

#ifdef __cplusplus
extern "C" {
#endif
bool nezha_battery_get(struct nezha_battery *b, uint32_t *seq);
#ifdef __cplusplus
}
#endif
