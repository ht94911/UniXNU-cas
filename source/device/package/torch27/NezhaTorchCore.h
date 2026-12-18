/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef NEZHA_TORCH_CORE_H
#define NEZHA_TORCH_CORE_H

#include <stdbool.h>
#include <stdint.h>
#include "Sm8850SpmiV8/Sm8850SpmiV8.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Xiaomi 17 Ultra (nezha) live.dtb verified PMH0101 flash & temp-alarm PPIDs:
 *   /soc/arbiter@c400000/spmi@c426000/pmh0101@1/led-controller@ee00  -> 0x1ee
 *   /soc/arbiter@c400000/spmi@c426000/pmh0101@1/pmh0101-temp-alarm@a00 -> 0x10a
 *   led-0: led-sources = <1 4> (0-based mask 0x09), led-max-microamp = 500 mA
 *   led-1: led-sources = <2 3> (0-based mask 0x06), led-max-microamp = 500 mA
 * Default safe torch current cap: 125 mA total (12.5 mA/step -> max code 9). */
enum {
    NEZHA_TORCH_SPMI_BUS          = 0u,
    NEZHA_TORCH_FLASH_PPID        = 0x01eeu,
    NEZHA_TORCH_ALARM_PPID        = 0x010au,
    NEZHA_TORCH_EXPECTED_TYPE     = 0x18u,
    NEZHA_TORCH_EXPECTED_SUBTYPE  = 0x07u,

    NEZHA_TORCH_REG_REV1          = 0x00u,
    NEZHA_TORCH_REG_TYPE          = 0x04u,
    NEZHA_TORCH_REG_SUBTYPE       = 0x05u,
    NEZHA_TORCH_REG_STATUS1       = 0x06u,
    NEZHA_TORCH_REG_STATUS2       = 0x07u,
    NEZHA_TORCH_REG_INT_RT_STS    = 0x10u,
    NEZHA_TORCH_REG_SAFETY_TIMER0 = 0x3eu,
    NEZHA_TORCH_REG_ITARGET0      = 0x42u,
    NEZHA_TORCH_REG_MODULE_EN     = 0x46u,
    NEZHA_TORCH_REG_IRESOLUTION   = 0x49u,
    NEZHA_TORCH_REG_STROBE_CTRL0  = 0x4au,
    NEZHA_TORCH_REG_EN_LED_CTRL   = 0x4eu,

    NEZHA_TORCH_STATUS2_OTST1     = 0x20u,
    NEZHA_TORCH_STATUS2_OTST2     = 0x10u,
    NEZHA_TORCH_STATUS2_VPH_LOW   = 0x01u,

    NEZHA_TORCH_ALARM_REG_SUBTYPE = 0x05u,
    NEZHA_TORCH_ALARM_REG_STATUS  = 0x08u,

    NEZHA_TORCH_MAX_TOTAL_UA      = 125000u,
    NEZHA_TORCH_IRES_UA           = 12500u,
    NEZHA_TORCH_MAX_BATTERY_C10   = 450,    /* 45.0 C */
    NEZHA_TORCH_DEFAULT_MAX_SECS  = 60u,
    NEZHA_TORCH_HARD_MAX_SECS     = 120u,
    NEZHA_TORCH_DARK_RETRIES      = 5u,
};

typedef enum {
    NEZHA_TORCH_OK = 0,
    NEZHA_TORCH_ERR_ARG = -1,
    NEZHA_TORCH_ERR_SPMI = -2,
    NEZHA_TORCH_ERR_OWNER = -3,
    NEZHA_TORCH_ERR_IDENTITY = -4,
    NEZHA_TORCH_ERR_READBACK = -5,
    NEZHA_TORCH_ERR_FAULT = -6,
    NEZHA_TORCH_ERR_THERMAL = -7,
    NEZHA_TORCH_ERR_TIMEOUT = -8,
    NEZHA_TORCH_ERR_BROKEN = -9,
} NezhaTorchStatus;

typedef struct {
    void *context;
    /* Returns true if battery telemetry is valid and fills temp_c10 (tenths of C). */
    bool (*read_battery_temp_c10)(void *context, int *temp_c10);
    uint64_t (*now_ms)(void *context);
    void (*sleep_ms)(void *context, unsigned ms);
} NezhaTorchHostOps;

typedef struct {
    Sm8850SpmiV8 *spmi;
    NezhaTorchHostOps host;
    Sm8850SpmiChannel flash_ch;
    Sm8850SpmiChannel alarm_ch;
    uint8_t channel_mask;       /* 4-bit mask of PMH0101 LED channels (default 0x01 or 0x09) */
    uint8_t flash_type;
    uint8_t flash_subtype;
    uint8_t alarm_subtype;
    uint32_t max_on_ms;
    uint32_t active_permille;   /* 0..1000 */
    uint64_t lit_since_ms;
    bool flash_found;
    bool flash_writable;
    bool alarm_found;
    bool configured;
    bool lit;
    bool broken;
    bool battery_seen_valid;
    bool timed_out_latched;
    NezhaTorchStatus last_fault;
    uint8_t last_status1;
    uint8_t last_status2;
    uint8_t last_alarm_stage;
    int last_battery_c10;
} NezhaTorchCore;

/* Initialize and validate PMH0101 flash + temp-alarm channels (read-only). */
NezhaTorchStatus nezha_torch_core_init(NezhaTorchCore *ctx, Sm8850SpmiV8 *spmi,
    const NezhaTorchHostOps *host, uint8_t channel_mask, uint32_t max_secs);

/* Inspect hardware faults, PMIC temp alarm stage, and battery temperature. */
NezhaTorchStatus nezha_torch_core_check_fault(NezhaTorchCore *ctx);

/* Set torch brightness in permille [0..1000]. 0 turns off and clears timeout latch. */
NezhaTorchStatus nezha_torch_core_set_level(NezhaTorchCore *ctx, uint32_t permille);

/* Periodic watchdog tick while lit (recommended every 100 ms). */
NezhaTorchStatus nezha_torch_core_watchdog(NezhaTorchCore *ctx);

/* Unconditional emergency/shutdown turn-off (ignores broken, retries 5x). */
NezhaTorchStatus nezha_torch_core_off(NezhaTorchCore *ctx);

#ifdef __cplusplus
}
#endif
#endif
