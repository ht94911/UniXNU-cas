/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_I2C_GPIO_H
#define NEZHA_CAMERA_I2C_GPIO_H

#include "NezhaCameraRegisterIo.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Open-drain TLMM GPIO I2C master for SM8850 QUP2 camera buses:
 *   Front (OV50M):         QUP2 SE1 -> SDA=GPIO 4, SCL=GPIO 5
 *   Ultra-Wide (S5KJN5):   QUP2 SE0 -> SDA=GPIO 0, SCL=GPIO 1
 * Avoids GENI SE firmware/clock dependencies and restores original TLMM
 * pin mux configurations cleanly on release. */
struct NezhaCameraI2cGpio {
    struct NezhaCameraRegisterIo tlmm;
    void (*wait_us)(void *context, unsigned us);
    uint32_t sda_gpio;
    uint32_t scl_gpio;
    uint32_t half_period_us; /* e.g., 2 us (~250 kHz) or 5 us (~100 kHz) */
    uint32_t saved_sda_cfg;
    uint32_t saved_scl_cfg;
    uint32_t saved_sda_out;
    uint32_t saved_scl_out;
    bool acquired;
};

bool nezha_camera_i2c_gpio_acquire(struct NezhaCameraI2cGpio *bus,
    const struct NezhaCameraRegisterIo *tlmm,
    void (*wait_us)(void *context, unsigned us),
    uint32_t sda_gpio, uint32_t scl_gpio, uint32_t half_period_us);

bool nezha_camera_i2c_gpio_release(struct NezhaCameraI2cGpio *bus);

bool nezha_camera_i2c_gpio_write(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    const uint8_t *tx, size_t tx_len);

bool nezha_camera_i2c_gpio_write_read(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len);

/* Convenience register helpers matching OV50M (16/8), S5KJN5 (16/16), AK7316 (8/8, 8/16). */
bool nezha_camera_i2c_gpio_write_reg16_val8(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    uint16_t reg, uint8_t val);
bool nezha_camera_i2c_gpio_write_reg16_val16(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    uint16_t reg, uint16_t val);
bool nezha_camera_i2c_gpio_read_reg16_val8(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    uint16_t reg, uint8_t *val);
bool nezha_camera_i2c_gpio_read_reg16_val16(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    uint16_t reg, uint16_t *val);
bool nezha_camera_i2c_gpio_write_reg8_val8(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    uint8_t reg, uint8_t val);
bool nezha_camera_i2c_gpio_write_reg8_val16(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    uint8_t reg, uint16_t val);

#ifdef __cplusplus
}
#endif
#endif
