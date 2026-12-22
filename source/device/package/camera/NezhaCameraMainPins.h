/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_MAIN_PINS_H
#define NEZHA_CAMERA_MAIN_PINS_H

#include "NezhaCameraRegisterIo.h"
#include "NezhaCameraGpioI2c.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { NezhaCameraMainPinCount = 6 };

enum NezhaCameraMainRail {
    NezhaCameraMainBob2,
    NezhaCameraMainBob1,
    NezhaCameraMainVio,
};

enum NezhaCameraPinStep {
    NezhaCameraPinRead, NezhaCameraPinDrive, NezhaCameraPinRail, NezhaCameraPinClock,
};

struct NezhaCameraPinObserver {
    void *context;
    bool (*before)(void *context, enum NezhaCameraPinStep step, unsigned item, unsigned value);
};

struct NezhaCameraMainRailIo {
    void *context;
    bool (*acquire)(void *context, enum NezhaCameraMainRail rail, unsigned millivolts);
    /* Also resolves an attempted acquisition with an uncertain result. */
    bool (*release)(void *context, enum NezhaCameraMainRail rail);
};

struct NezhaCameraMainPins {
    struct NezhaCameraPinObserver observe;
    uint32_t pin_control[NezhaCameraMainPinCount];
    uint32_t pin_output[NezhaCameraMainPinCount];
    uint32_t mclk_config;
    /* One saved pin bank per physical module. Index 0 retains the original
     * wide-camera map, the other values are validated physical IDs. */
    unsigned module;
    unsigned pins_changed;
    unsigned rails_requested;
    bool reset_held;
    bool mclk_rate_owned;
    bool mclk_gate_owned;
    bool running;
};

/* Caller supplies an exclusive TLMM view covering only the needed
 * physical pin pages and an MCLK view at the module-specific RCG. */
bool nz_secondary_hold(const struct NezhaCameraRegisterIo *,unsigned,struct NezhaCameraMainPins *);
bool nz_secondary_pin(const struct NezhaCameraRegisterIo *,const struct NezhaCameraRegisterIo *,
    struct NezhaCameraMainPins *,bool clock,bool active);
bool nz_secondary_gpio_bus(const struct NezhaCameraRegisterIo *,struct NezhaCameraMainPins *,
    struct NzGpioI2c *,void (*)(void *,unsigned));
bool nz_secondary_clock_live(const struct NezhaCameraRegisterIo *mclk,
    const struct NezhaCameraMainPins *state);
bool nz_secondary_bus_mux(const struct NezhaCameraRegisterIo *,struct NezhaCameraMainPins *);
bool nz_secondary_tele_ldo(const struct NezhaCameraRegisterIo *,struct NezhaCameraMainPins *,bool);
bool nz_secondary_restore(const struct NezhaCameraRegisterIo *,struct NezhaCameraMainPins *);

/* The owner supplies the stock nezha TLMM and MCLK0 apertures, with MCLK0
 * registers relative to CAMBISTMCLKCC + 0x4000. Acquire the six board pins
 * and the clock exclusively. Start with a zeroed state. */
bool nezha_camera_main_hold_reset(const struct NezhaCameraRegisterIo *tlmm,
    struct NezhaCameraMainPins *state);

/* Apply the stock module's rail, MCLK and reset order after holding reset.
 * The rail owner acknowledges each vote and owns restoration of its vote. */
bool nezha_camera_main_start_pins(const struct NezhaCameraRegisterIo *tlmm,
    const struct NezhaCameraRegisterIo *mclk, const struct NezhaCameraMainRailIo *rails,
    struct NezhaCameraMainPins *state);

/* The caller has drained capture and CCI before shutdown. A timeout leaves
 * the sensor in reset and retains the clock and pin ownership for recovery. */
bool nezha_camera_main_restore_pins(const struct NezhaCameraRegisterIo *tlmm,
    const struct NezhaCameraRegisterIo *mclk, const struct NezhaCameraMainRailIo *rails,
    struct NezhaCameraMainPins *state);

#ifdef __cplusplus
}
#endif
#endif
