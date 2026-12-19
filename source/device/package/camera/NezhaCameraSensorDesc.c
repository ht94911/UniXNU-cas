/* SPDX-License-Identifier: MIT */
#include "NezhaCameraSensorDesc.h"

/* Verified hardware descriptor table for all 4 Xiaomi 17 Ultra (nezha) cameras.
 * All GPIOs, I2C/CCI buses, CSIPHY indices, MCLKs, RPMh rails, chip IDs, and
 * RAW10 mode geometries are verified from live-props.txt and stock Xiaomi .bin modules. */
static const struct NezhaCameraSensorDescriptor kSensors[NEZHA_CAM_SENSOR_COUNT] = {
    /* 0: Rear Wide — OVX10500U 50MP + AK7316 AF */
    [NEZHA_CAM_SENSOR_WIDE] = {
        .sensor_id        = NEZHA_CAM_SENSOR_WIDE,
        .name             = "ovx10500u-wide",
        .width            = 4096u,
        .height           = 3072u,
        .stride           = 5120u,
        .bayer            = 3u, /* BGGR */
        .black_level      = 64u,
        .bus_type         = NezhaBusCci0Master1,
        .slave7           = 0x10u,
        .sda_gpio         = 111u,
        .scl_gpio         = 112u,
        .val_width        = NezhaRegVal8,
        .chip_id_reg      = 0x300bu,
        .chip_id_expected = 0x5058u,
        .stream_reg       = 0x0100u,
        .stream_on_val    = 0x01u,
        .stream_off_val   = 0x00u,
        .mclk_index       = 0u,
        .mclk_gpio        = 89u,
        .reset_gpio       = 106u,
        .power_gpio       = 107u,
        .af_gpio          = 116u,
        .csiphy_index     = 0u,
        .phy_type         = NezhaPhyCphy3Trio,
        .lane_assign      = 0x210u,
        .default_settle   = 36u,
        .actuator_type    = NezhaActuatorAk7316,
        .actuator_slave7  = 0x0cu,
        .line_ns          = 9900u,
        .gain_unity       = 256u,
        .gain_max         = 65280u,
        .frame_lines_min  = 3366u,
        .frame_lines_max  = 0xffffu,
        .exposure_margin  = 10u,
        .rail_count       = 3u,
        .rails            = {
            { "B2B_E0", 3296u, 1u },
            { "B1B_E0", 3400u, 2u },
            { "L5M_E1", 1800u, 3u },
        },
    },
    /* 1: Front — OV50M 50MP (QUP2 SE1 GPIO 4/5 + CSIPHY2 4-lane D-PHY) */
    [NEZHA_CAM_SENSOR_FRONT] = {
        .sensor_id        = NEZHA_CAM_SENSOR_FRONT,
        .name             = "ov50m-front",
        .width            = 4096u,
        .height           = 3072u,
        .stride           = 5120u,
        .bayer            = 2u, /* GBRG */
        .black_level      = 64u,
        .bus_type         = NezhaBusQup2Gpio,
        .slave7           = 0x10u,
        .sda_gpio         = 4u,
        .scl_gpio         = 5u,
        .val_width        = NezhaRegVal8,
        .chip_id_reg      = 0x300bu,
        .chip_id_expected = 0x504du,
        .stream_reg       = 0x0100u,
        .stream_on_val    = 0x01u,
        .stream_off_val   = 0x00u,
        .mclk_index       = 2u,
        .mclk_gpio        = 91u,
        .reset_gpio       = 3u,
        .power_gpio       = 0u,
        .af_gpio          = 0u,
        .csiphy_index     = 2u,
        .phy_type         = NezhaPhyDphy4Lane,
        .lane_assign      = 0x3210u,
        .default_settle   = 42u,
        .actuator_type    = NezhaActuatorNone,
        .actuator_slave7  = 0u,
        .line_ns          = 9800u,
        .gain_unity       = 256u,
        .gain_max         = 15872u,
        .frame_lines_min  = 3400u,
        .frame_lines_max  = 0xffffu,
        .exposure_margin  = 16u,
        .rail_count       = 6u,
        .rails            = {
            { "B1B_E0", 3400u, 1u },
            { "B2B_E0", 3296u, 1u },
            { "L5M_E1", 1800u, 1u }, /* VIO */
            { "L6N_E1", 2840u, 1u }, /* VANA (DT 2840mV) */
            { "L1N_E1", 1160u, 1u }, /* VDIG (DT 1160mV) */
            { "L4N_E1", 2840u, 2u }, /* VAF (DT 2840mV) */
        },
    },
    /* 2: Rear Ultra-Wide — S5KJN5 50MP + AK7316 AF (QUP2 SE0 GPIO 0/1 + CSIPHY4 4-lane D-PHY) */
    [NEZHA_CAM_SENSOR_ULTRA] = {
        .sensor_id        = NEZHA_CAM_SENSOR_ULTRA,
        .name             = "s5kjn5-ultra",
        .width            = 4096u,
        .height           = 3072u,
        .stride           = 5120u,
        .bayer            = 1u, /* GRBG */
        .black_level      = 64u,
        .bus_type         = NezhaBusQup2Gpio,
        .slave7           = 0x3du, /* 8-bit 0x7a */
        .sda_gpio         = 0u,
        .scl_gpio         = 1u,
        .val_width        = NezhaRegVal16,
        .chip_id_reg      = 0x0000u,
        .chip_id_expected = 0x38e5u,
        .stream_reg       = 0x0100u,
        .stream_on_val    = 0x0100u,
        .stream_off_val   = 0x0000u,
        .mclk_index       = 4u,
        .mclk_gpio        = 93u,
        .reset_gpio       = 7u,
        .power_gpio       = 0u,
        .af_gpio          = 0u,
        .csiphy_index     = 4u,
        .phy_type         = NezhaPhyDphy4Lane,
        .lane_assign      = 0x3210u,
        .default_settle   = 42u,
        .actuator_type    = NezhaActuatorAk7316,
        .actuator_slave7  = 0x0cu,
        .line_ns          = 9500u,
        .gain_unity       = 256u,
        .gain_max         = 16384u,
        .frame_lines_min  = 3488u,
        .frame_lines_max  = 0xffffu,
        .exposure_margin  = 16u,
        .rail_count       = 6u,
        .rails            = {
            { "B2B_E0", 3296u, 1u },
            { "L3M_E1", 3200u, 1u }, /* VAF (DT 3200mV) */
            { "L5M_E1", 1800u, 1u }, /* VIO (DT 1800mV) */
            { "L6M_E1", 1800u, 1u }, /* CUSTOM2 (DT 1800mV) */
            { "L4M_E1", 2200u, 1u }, /* VANA (DT 2200mV) */
            { "L2M_E1", 1000u, 2u }, /* VDIG (DT 1000mV) */
        },
    },
    /* 3: Rear Telephoto — S5KHPE 200MP + SEM1218S 75-100mm Continuous Optical Zoom (CCI0 M0 + CSIPHY3 3-trio C-PHY) */
    [NEZHA_CAM_SENSOR_TELE] = {
        .sensor_id        = NEZHA_CAM_SENSOR_TELE,
        .name             = "s5khpe-tele",
        .width            = 4080u,
        .height           = 3072u,
        .stride           = 5104u, /* 4080*5/4 = 5100, 16-byte aligned = 5104 */
        .bayer            = 1u,    /* GRBG */
        .black_level      = 64u,
        .bus_type         = NezhaBusCci0Master0,
        .slave7           = 0x2du, /* 8-bit 0x5a */
        .sda_gpio         = 109u,
        .scl_gpio         = 110u,
        .val_width        = NezhaRegVal16,
        .chip_id_reg      = 0x0000u,
        .chip_id_expected = 0x1b7eu,
        .stream_reg       = 0x0100u,
        .stream_on_val    = 0x0102u,
        .stream_off_val   = 0x0000u,
        .mclk_index       = 3u,
        .mclk_gpio        = 92u,
        .reset_gpio       = 105u,
        .power_gpio       = 113u, /* VANA/VDIG enable */
        .af_gpio          = 0u,
        .csiphy_index     = 3u,
        .phy_type         = NezhaPhyCphy3Trio,
        .lane_assign      = 0x210u,
        .default_settle   = 36u,
        .actuator_type    = NezhaActuatorSem1218s,
        .actuator_slave7  = 0x62u,
        .line_ns          = 9500u,
        .gain_unity       = 256u,
        .gain_max         = 16384u,
        .frame_lines_min  = 3488u,
        .frame_lines_max  = 0xffffu,
        .exposure_margin  = 16u,
        .rail_count       = 4u,
        .rails            = {
            { "B2B_E0", 3296u, 1u },
            { "L5M_E1", 1800u, 1u }, /* VIO */
            { "L3N_E1", 2800u, 2u }, /* CUSTOM1 (DT max 2800mV) */
            { "L5N_E1", 3304u, 3u }, /* VAF/SEM1218S (DT max 3304mV) */
        },
    },
};

const struct NezhaCameraSensorDescriptor *nezha_camera_sensor_desc(uint32_t sensor_id)
{
    if (sensor_id >= NEZHA_CAM_SENSOR_COUNT) return NULL;
    return &kSensors[sensor_id];
}

uint32_t nezha_camera_csiphy_phys(uint32_t csiphy_index)
{
    return 0x09523000u + csiphy_index * 0x2000u;
}

uint32_t nezha_camera_mclk_offset(uint32_t mclk_index)
{
    return 0x4000u + mclk_index * 0x1cu;
}

bool nezha_camera_sensor_probe_id(const struct NezhaCameraSensorDescriptor *desc,
    const struct NezhaCameraSensorBusIo *bus, uint16_t *observed_id)
{
    if (!desc || !bus || !bus->read_reg16) return false;
    uint16_t id = 0u;
    if (desc->val_width == NezhaRegVal16) {
        if (!bus->read_reg16(bus->context, desc->slave7, desc->chip_id_reg, &id, 2u)) return false;
    } else {
        uint16_t hi = 0u, lo = 0u;
        if (!bus->read_reg16(bus->context, desc->slave7, desc->chip_id_reg, &hi, 1u)) return false;
        if (!bus->read_reg16(bus->context, desc->slave7, (uint16_t)(desc->chip_id_reg + 1u), &lo, 1u)) return false;
        id = (uint16_t)(((hi & 0xffu) << 8) | (lo & 0xffu));
    }
    if (observed_id) *observed_id = id;
    return id == desc->chip_id_expected;
}

bool nezha_camera_sensor_set_stream(const struct NezhaCameraSensorDescriptor *desc,
    const struct NezhaCameraSensorBusIo *bus, bool enable)
{
    if (!desc || !bus || !bus->write_reg16) return false;
    /* Samsung S5KJN5 / S5KHPE require selecting page 0x4000 via 0xfcfc before writing 0x0100. */
    if (desc->val_width == NezhaRegVal16) {
        if (!bus->write_reg16(bus->context, desc->slave7, 0xfcfcu, 0x4000u, 2u)) return false;
    }
    const uint16_t val = enable ? desc->stream_on_val : desc->stream_off_val;
    return bus->write_reg16(bus->context, desc->slave7, desc->stream_reg, val, (uint8_t)desc->val_width);
}

bool nezha_camera_sensor_apply_ae(const struct NezhaCameraSensorDescriptor *desc,
    const struct NezhaCameraSensorBusIo *bus,
    uint32_t exposure_lines, uint32_t analog_gain_q8, uint32_t frame_lines)
{
    if (!desc || !bus || !bus->write_reg16) return false;
    if (frame_lines < desc->frame_lines_min) frame_lines = desc->frame_lines_min;
    if (frame_lines > desc->frame_lines_max) frame_lines = desc->frame_lines_max;
    if (exposure_lines < 4u) exposure_lines = 4u;
    if (exposure_lines > frame_lines - desc->exposure_margin) {
        exposure_lines = frame_lines - desc->exposure_margin;
    }
    if (analog_gain_q8 < desc->gain_unity) analog_gain_q8 = desc->gain_unity;
    if (analog_gain_q8 > desc->gain_max) analog_gain_q8 = desc->gain_max;

    if (desc->val_width == NezhaRegVal16) {
        /* Samsung S5KJN5 / S5KHPE 16-bit group-hold AE programming:
         * 0x0104 (8-bit or 16-bit parameter hold) -> 0x0340 (FLL) -> 0x0202 (CIT) -> 0x0204 (gain/8 = 32 unity) -> 0x0104=0 */
        const uint16_t s5k_gain = (uint16_t)(analog_gain_q8 / 8u); /* S5K unity = 32 (0x0020) */
        bool ok = bus->write_reg16(bus->context, desc->slave7, 0x0104u, 0x0100u, 2u);
        ok = ok && bus->write_reg16(bus->context, desc->slave7, 0x0340u, (uint16_t)frame_lines, 2u);
        ok = ok && bus->write_reg16(bus->context, desc->slave7, 0x0202u, (uint16_t)exposure_lines, 2u);
        ok = ok && bus->write_reg16(bus->context, desc->slave7, 0x0204u, s5k_gain < 32u ? 32u : s5k_gain, 2u);
        ok = bus->write_reg16(bus->context, desc->slave7, 0x0104u, 0x0000u, 2u) && ok;
        return ok;
    }

    /* OmniVision OVX10500U / OV50M 8-bit group-hold 0 programming:
     * 0x3208=0x00 (start group 0) -> 0x380e/0x380f (VTS) -> 0x3500..0x3502 (exp) ->
     * 0x3508/0x3509 (analog gain) -> 0x3208=0x10 (end group 0) -> 0x3208=0xa0 (launch). */
    const uint16_t q8 = nezha_camera_control_gain_q8(analog_gain_q8);
    bool ok = bus->write_reg16(bus->context, desc->slave7, 0x3208u, 0x00u, 1u);
    ok = ok && bus->write_reg16(bus->context, desc->slave7, 0x380eu, (uint16_t)((frame_lines >> 8) & 0xffu), 1u);
    ok = ok && bus->write_reg16(bus->context, desc->slave7, 0x380fu, (uint16_t)(frame_lines & 0xffu), 1u);
    ok = ok && bus->write_reg16(bus->context, desc->slave7, 0x3500u, (uint16_t)((exposure_lines >> 16) & 0xffu), 1u);
    ok = ok && bus->write_reg16(bus->context, desc->slave7, 0x3501u, (uint16_t)((exposure_lines >> 8) & 0xffu), 1u);
    ok = ok && bus->write_reg16(bus->context, desc->slave7, 0x3502u, (uint16_t)(exposure_lines & 0xffu), 1u);
    ok = ok && bus->write_reg16(bus->context, desc->slave7, 0x3508u, (uint16_t)((q8 >> 8) & 0xffu), 1u);
    ok = ok && bus->write_reg16(bus->context, desc->slave7, 0x3509u, (uint16_t)(q8 & 0xffu), 1u);
    ok = bus->write_reg16(bus->context, desc->slave7, 0x3208u, 0x10u, 1u) && ok;
    ok = bus->write_reg16(bus->context, desc->slave7, 0x3208u, 0xa0u, 1u) && ok;
    return ok;
}
