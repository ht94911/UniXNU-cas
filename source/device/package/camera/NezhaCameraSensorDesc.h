/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_SENSOR_DESC_H
#define NEZHA_CAMERA_SENSOR_DESC_H

#include "NezhaCameraControl.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum NezhaCameraBusType {
    NezhaBusCci0Master1 = 0, /* Rear Wide OVX10500U + AK7316 */
    NezhaBusCci0Master0 = 1, /* Rear Tele S5KHPE + SEM1218S */
    NezhaBusQup2Gpio    = 2, /* Front OV50M (GPIO 4/5) & Ultra S5KJN5 (GPIO 0/1) */
};

enum NezhaCameraPhyType {
    NezhaPhyCphy3Trio = 0, /* CSIPHY0 (Wide), CSIPHY3 (Tele) */
    NezhaPhyDphy4Lane = 1, /* CSIPHY2 (Front), CSIPHY4 (Ultra) */
};

enum NezhaCameraActuatorType {
    NezhaActuatorNone     = 0,
    NezhaActuatorAk7316   = 1, /* Wide & Ultra-Wide */
    NezhaActuatorSem1218s = 2, /* Telephoto 75-100mm continuous optical zoom + AF/OIS */
};

enum NezhaCameraRegWidth {
    NezhaRegVal8  = 1, /* OVX10500U, OV50M */
    NezhaRegVal16 = 2, /* S5KJN5, S5KHPE */
};

struct NezhaCameraRailVote {
    const char *vrm_name; /* RPMh VRM resource name (e.g. "bob2", "ldom5") */
    uint32_t mv;
    uint32_t delay_ms;
};

struct NezhaCameraSensorDescriptor {
    uint32_t sensor_id;
    const char *name;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t bayer;          /* 0=RGGB, 1=GRBG, 2=GBRG, 3=BGGR */
    uint32_t black_level;

    /* Control bus */
    enum NezhaCameraBusType bus_type;
    uint8_t slave7;
    uint32_t sda_gpio;
    uint32_t scl_gpio;
    enum NezhaCameraRegWidth val_width;

    /* Identity & streaming */
    uint16_t chip_id_reg;
    uint16_t chip_id_expected;
    uint16_t stream_reg;
    uint16_t stream_on_val;
    uint16_t stream_off_val;

    /* Clocks, GPIOs & PHY */
    uint32_t mclk_index;     /* 0, 2, 3, 4 -> CAMBISTMCLKCC + 0x4000 + idx*0x1000 */
    uint32_t mclk_gpio;      /* 89, 91, 93, 92 */
    uint32_t reset_gpio;     /* 106, 3, 7, 105 */
    uint32_t power_gpio;     /* 107 (Wide), 0 (Front/Ultra), 113 (Tele) */
    uint32_t af_gpio;        /* 116 (Wide), 0 otherwise */
    uint32_t csiphy_index;   /* 0, 2, 4, 3 -> 0x09523000 + idx*0x2000 */
    enum NezhaCameraPhyType phy_type;
    uint32_t lane_assign;    /* 0x210 for 3-trio C-PHY, 0x3210 for 4-lane D-PHY */
    uint32_t default_settle; /* Verified stock settle count */

    /* Actuator / Zoom */
    enum NezhaCameraActuatorType actuator_type;
    uint8_t actuator_slave7;

    /* AE control bounds */
    uint32_t line_ns;
    uint32_t gain_unity;
    uint32_t gain_max;
    uint32_t frame_lines_min;
    uint32_t frame_lines_max;
    uint32_t exposure_margin;

    /* Verified RPMh rail startup sequence */
    uint32_t rail_count;
    struct NezhaCameraRailVote rails[6];
};

struct NezhaCameraSensorBusIo {
    void *context;
    bool (*write_reg16)(void *context, uint8_t slave7, uint16_t reg, uint16_t val, uint8_t val_bytes);
    bool (*read_reg16)(void *context, uint8_t slave7, uint16_t reg, uint16_t *val, uint8_t val_bytes);
    void (*wait_ms)(void *context, unsigned ms);
};

const struct NezhaCameraSensorDescriptor *nezha_camera_sensor_desc(uint32_t sensor_id);

uint32_t nezha_camera_csiphy_phys(uint32_t csiphy_index);
uint32_t nezha_camera_mclk_offset(uint32_t mclk_index);

/* Bus-agnostic sensor probe, stream control, and AE/gain programming
 * supporting OVX10500U, OV50M (OmniVision 8-bit) and S5KJN5, S5KHPE (Samsung 16-bit). */
bool nezha_camera_sensor_probe_id(const struct NezhaCameraSensorDescriptor *desc,
    const struct NezhaCameraSensorBusIo *bus, uint16_t *observed_id);

bool nezha_camera_sensor_set_stream(const struct NezhaCameraSensorDescriptor *desc,
    const struct NezhaCameraSensorBusIo *bus, bool enable);

bool nezha_camera_sensor_apply_ae(const struct NezhaCameraSensorDescriptor *desc,
    const struct NezhaCameraSensorBusIo *bus,
    uint32_t exposure_lines, uint32_t analog_gain_q8, uint32_t frame_lines);

#ifdef __cplusplus
}
#endif
#endif
