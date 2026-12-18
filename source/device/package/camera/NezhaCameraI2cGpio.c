/* SPDX-License-Identifier: MIT */
#include "NezhaCameraI2cGpio.h"
#include "NezhaCameraCanoePins.h"

enum {
    TlmmCfgMask      = 0x3ffu,
    TlmmPullUp       = 3u,       /* bits[1:0] = 3 (pull-up) */
    TlmmFuncGpio     = 0u << 2,  /* bits[5:2] = 0 (GPIO) */
    TlmmDrive4mA     = 1u << 6,  /* bits[8:6] = 1 (4 mA) */
    TlmmOe           = 1u << 9,
    TlmmExtPresent   = 1u << 11,
    TlmmExtEnable    = 1u << 12,
    TlmmInBit        = 1u << 0,
    TlmmOutBit       = 1u << 1,
    TlmmClockStretchLimit = 200u,
};

static uint32_t gpio_base(uint32_t gpio)
{
    return gpio * NezhaCameraGpioStride;
}

static void delay_half(const struct NezhaCameraI2cGpio *bus)
{
    if (bus->wait_us && bus->half_period_us) {
        bus->wait_us(bus->tlmm.context, bus->half_period_us);
    }
}

static void set_line_low(const struct NezhaCameraI2cGpio *bus, uint32_t gpio)
{
    const uint32_t off = gpio_base(gpio);
    const uint32_t out = bus->tlmm.read(bus->tlmm.context, off + 4u);
    bus->tlmm.write(bus->tlmm.context, off + 4u, out & ~TlmmOutBit);
    const uint32_t cfg = bus->tlmm.read(bus->tlmm.context, off);
    const uint32_t ext = (cfg & TlmmExtPresent) ? TlmmExtEnable : 0u;
    const uint32_t next = (cfg & ~(TlmmCfgMask | TlmmExtEnable)) | TlmmPullUp | TlmmFuncGpio | TlmmDrive4mA | TlmmOe | ext;
    bus->tlmm.write(bus->tlmm.context, off, next);
}

static void release_line_high(const struct NezhaCameraI2cGpio *bus, uint32_t gpio)
{
    const uint32_t off = gpio_base(gpio);
    const uint32_t cfg = bus->tlmm.read(bus->tlmm.context, off);
    const uint32_t ext = (cfg & TlmmExtPresent) ? TlmmExtEnable : 0u;
    const uint32_t next = (cfg & ~(TlmmCfgMask | TlmmExtEnable)) | TlmmPullUp | TlmmFuncGpio | TlmmDrive4mA | ext;
    bus->tlmm.write(bus->tlmm.context, off, next);
}

static bool read_line(const struct NezhaCameraI2cGpio *bus, uint32_t gpio)
{
    const uint32_t off = gpio_base(gpio);
    return (bus->tlmm.read(bus->tlmm.context, off + 4u) & TlmmInBit) != 0u;
}

static bool wait_scl_high(const struct NezhaCameraI2cGpio *bus)
{
    release_line_high(bus, bus->scl_gpio);
    for (unsigned i = 0; i < TlmmClockStretchLimit; ++i) {
        if (read_line(bus, bus->scl_gpio)) return true;
        delay_half(bus);
    }
    return read_line(bus, bus->scl_gpio);
}

static bool i2c_start(const struct NezhaCameraI2cGpio *bus)
{
    release_line_high(bus, bus->sda_gpio);
    if (!wait_scl_high(bus)) return false;
    delay_half(bus);
    set_line_low(bus, bus->sda_gpio);
    delay_half(bus);
    set_line_low(bus, bus->scl_gpio);
    delay_half(bus);
    return true;
}

static void i2c_stop(const struct NezhaCameraI2cGpio *bus)
{
    set_line_low(bus, bus->sda_gpio);
    delay_half(bus);
    (void)wait_scl_high(bus);
    delay_half(bus);
    release_line_high(bus, bus->sda_gpio);
    delay_half(bus);
}

static bool i2c_write_byte(const struct NezhaCameraI2cGpio *bus, uint8_t byte)
{
    for (unsigned bit = 0; bit < 8u; ++bit) {
        if (byte & (0x80u >> bit)) release_line_high(bus, bus->sda_gpio);
        else set_line_low(bus, bus->sda_gpio);
        delay_half(bus);
        if (!wait_scl_high(bus)) return false;
        delay_half(bus);
        set_line_low(bus, bus->scl_gpio);
    }
    /* Read ACK bit (slave pulls SDA low). */
    release_line_high(bus, bus->sda_gpio);
    delay_half(bus);
    if (!wait_scl_high(bus)) return false;
    const bool ack = !read_line(bus, bus->sda_gpio);
    delay_half(bus);
    set_line_low(bus, bus->scl_gpio);
    return ack;
}

static bool i2c_read_byte(const struct NezhaCameraI2cGpio *bus, bool send_ack, uint8_t *out)
{
    uint8_t val = 0u;
    release_line_high(bus, bus->sda_gpio);
    for (unsigned bit = 0; bit < 8u; ++bit) {
        delay_half(bus);
        if (!wait_scl_high(bus)) return false;
        val = (uint8_t)((val << 1) | (read_line(bus, bus->sda_gpio) ? 1u : 0u));
        delay_half(bus);
        set_line_low(bus, bus->scl_gpio);
    }
    if (send_ack) set_line_low(bus, bus->sda_gpio);
    else release_line_high(bus, bus->sda_gpio);
    delay_half(bus);
    if (!wait_scl_high(bus)) return false;
    delay_half(bus);
    set_line_low(bus, bus->scl_gpio);
    release_line_high(bus, bus->sda_gpio);
    *out = val;
    return true;
}

bool nezha_camera_i2c_gpio_acquire(struct NezhaCameraI2cGpio *bus,
    const struct NezhaCameraRegisterIo *tlmm,
    void (*wait_us)(void *context, unsigned us),
    uint32_t sda_gpio, uint32_t scl_gpio, uint32_t half_period_us)
{
    if (!bus || !tlmm || !tlmm->read || !tlmm->write || bus->acquired ||
        sda_gpio == scl_gpio || sda_gpio > NezhaCameraGpioLast || scl_gpio > NezhaCameraGpioLast) {
        return false;
    }
    const uint32_t sda_off = gpio_base(sda_gpio);
    const uint32_t scl_off = gpio_base(scl_gpio);
    const uint32_t scfg = tlmm->read(tlmm->context, sda_off);
    const uint32_t ccfg = tlmm->read(tlmm->context, scl_off);
    const uint32_t sout = tlmm->read(tlmm->context, sda_off + 4u);
    const uint32_t cout = tlmm->read(tlmm->context, scl_off + 4u);
    if (scfg == UINT32_MAX || ccfg == UINT32_MAX || sout == UINT32_MAX || cout == UINT32_MAX) {
        return false;
    }
    bus->tlmm = *tlmm;
    bus->wait_us = wait_us;
    bus->sda_gpio = sda_gpio;
    bus->scl_gpio = scl_gpio;
    bus->half_period_us = half_period_us ? half_period_us : 2u;
    bus->saved_sda_cfg = scfg;
    bus->saved_scl_cfg = ccfg;
    bus->saved_sda_out = sout & TlmmOutBit;
    bus->saved_scl_out = cout & TlmmOutBit;
    bus->acquired = true;
    release_line_high(bus, sda_gpio);
    release_line_high(bus, scl_gpio);
    /* Bus recovery: pulse up to 9 clocks if a slave was holding SDA low. */
    for (unsigned i = 0; i < 9u && !read_line(bus, sda_gpio); ++i) {
        set_line_low(bus, scl_gpio);
        delay_half(bus);
        release_line_high(bus, scl_gpio);
        delay_half(bus);
    }
    i2c_stop(bus);
    return true;
}

bool nezha_camera_i2c_gpio_release(struct NezhaCameraI2cGpio *bus)
{
    if (!bus) return false;
    if (!bus->acquired) return true;
    const uint32_t mask = TlmmCfgMask | TlmmExtEnable;
    const uint32_t sda_off = gpio_base(bus->sda_gpio);
    const uint32_t scl_off = gpio_base(bus->scl_gpio);

    uint32_t cur = bus->tlmm.read(bus->tlmm.context, sda_off);
    bus->tlmm.write(bus->tlmm.context, sda_off, (cur & ~mask) | (bus->saved_sda_cfg & mask));
    cur = bus->tlmm.read(bus->tlmm.context, sda_off + 4u);
    bus->tlmm.write(bus->tlmm.context, sda_off + 4u, (cur & ~TlmmOutBit) | bus->saved_sda_out);

    cur = bus->tlmm.read(bus->tlmm.context, scl_off);
    bus->tlmm.write(bus->tlmm.context, scl_off, (cur & ~mask) | (bus->saved_scl_cfg & mask));
    cur = bus->tlmm.read(bus->tlmm.context, scl_off + 4u);
    bus->tlmm.write(bus->tlmm.context, scl_off + 4u, (cur & ~TlmmOutBit) | bus->saved_scl_out);

    bus->acquired = false;
    return true;
}

bool nezha_camera_i2c_gpio_write(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    const uint8_t *tx, size_t tx_len)
{
    if (!bus || !bus->acquired || slave7 > 0x7fu || (!tx && tx_len)) return false;
    bool ok = i2c_start(bus) && i2c_write_byte(bus, (uint8_t)(slave7 << 1));
    for (size_t i = 0; ok && i < tx_len; ++i) {
        ok = i2c_write_byte(bus, tx[i]);
    }
    i2c_stop(bus);
    return ok;
}

bool nezha_camera_i2c_gpio_write_read(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len)
{
    if (!bus || !bus->acquired || slave7 > 0x7fu || (!tx && tx_len) || (!rx && rx_len)) return false;
    bool ok = i2c_start(bus);
    if (ok && tx_len) {
        ok = i2c_write_byte(bus, (uint8_t)(slave7 << 1));
        for (size_t i = 0; ok && i < tx_len; ++i) ok = i2c_write_byte(bus, tx[i]);
        if (ok && rx_len) ok = i2c_start(bus); /* Repeated START */
    }
    if (ok && rx_len) {
        ok = i2c_write_byte(bus, (uint8_t)((slave7 << 1) | 1u));
        for (size_t i = 0; ok && i < rx_len; ++i) {
            ok = i2c_read_byte(bus, i + 1u < rx_len, &rx[i]);
        }
    }
    i2c_stop(bus);
    return ok;
}

bool nezha_camera_i2c_gpio_write_reg16_val8(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    uint16_t reg, uint8_t val)
{
    const uint8_t tx[3] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xffu), val };
    return nezha_camera_i2c_gpio_write(bus, slave7, tx, sizeof(tx));
}

bool nezha_camera_i2c_gpio_write_reg16_val16(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    uint16_t reg, uint16_t val)
{
    const uint8_t tx[4] = {
        (uint8_t)(reg >> 8), (uint8_t)(reg & 0xffu),
        (uint8_t)(val >> 8), (uint8_t)(val & 0xffu),
    };
    return nezha_camera_i2c_gpio_write(bus, slave7, tx, sizeof(tx));
}

bool nezha_camera_i2c_gpio_read_reg16_val8(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    uint16_t reg, uint8_t *val)
{
    if (!val) return false;
    const uint8_t tx[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xffu) };
    return nezha_camera_i2c_gpio_write_read(bus, slave7, tx, sizeof(tx), val, 1u);
}

bool nezha_camera_i2c_gpio_read_reg16_val16(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    uint16_t reg, uint16_t *val)
{
    if (!val) return false;
    const uint8_t tx[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xffu) };
    uint8_t rx[2] = {0, 0};
    if (!nezha_camera_i2c_gpio_write_read(bus, slave7, tx, sizeof(tx), rx, sizeof(rx))) return false;
    *val = (uint16_t)(((uint16_t)rx[0] << 8) | rx[1]);
    return true;
}

bool nezha_camera_i2c_gpio_write_reg8_val8(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    uint8_t reg, uint8_t val)
{
    const uint8_t tx[2] = { reg, val };
    return nezha_camera_i2c_gpio_write(bus, slave7, tx, sizeof(tx));
}

bool nezha_camera_i2c_gpio_write_reg8_val16(struct NezhaCameraI2cGpio *bus, uint8_t slave7,
    uint8_t reg, uint16_t val)
{
    const uint8_t tx[3] = { reg, (uint8_t)(val >> 8), (uint8_t)(val & 0xffu) };
    return nezha_camera_i2c_gpio_write(bus, slave7, tx, sizeof(tx));
}
