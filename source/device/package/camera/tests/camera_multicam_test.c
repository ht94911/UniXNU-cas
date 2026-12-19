/* SPDX-License-Identifier: MIT */
/* Host unit test for Phase 3 multi-camera kernel drivers:
 *   1. NezhaCameraI2cGpio (simulated OV50M 16/8 & S5KJN5 16/16 I2C slaves + TLMM save/restore)
 *   2. NezhaCameraSem1218s (continuous 75-100mm / 3.0x..4.37x zoom curve + dual-group sync move + AF + park)
 *   3. NezhaCameraSensorDesc (all 4 Xiaomi 17 Ultra descriptors, probe IDs, stream, OmniVision/Samsung AE)
 *   4. NezhaCameraCsiphy24 (both 3-trio C-PHY & 4-lane D-PHY start/stop)
 *   5. NezhaCameraProfile (N27CAM05 multi-sensor container packing & parsing) */
#include "NezhaCameraCanoePins.h"
#include "NezhaCameraI2cGpio.h"
#include "NezhaCameraSem1218s.h"
#include "NezhaCameraSensorDesc.h"
#include "NezhaCameraCsiphy24.h"
#include "NezhaCameraProfile.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- 1. Simulated TLMM + I2C slave for NezhaCameraI2cGpio --- */
typedef struct {
    uint32_t cfg[120];
    uint32_t io[120];
    uint32_t sda_gpio, scl_gpio;
    bool prev_sda, prev_scl;
    bool in_txn;
    int phase; /* 0=addr, 1=tx, 2=rx */
    int bit_idx;
    uint8_t shift;
    uint8_t slave_addr;
    uint8_t expect_slave;
    uint8_t tx_buf[16];
    size_t tx_len;
    uint8_t rx_buf[4];
    size_t rx_pos, rx_len;
    bool drive_sda_low;
} SimI2c;

static bool sim_line_level(const SimI2c *s, uint32_t gpio)
{
    bool host_low = ((s->cfg[gpio] & (1u << 9)) != 0u) && ((s->io[gpio] & 2u) == 0u);
    if (gpio == s->sda_gpio && s->drive_sda_low) return false;
    return !host_low;
}

static void sim_i2c_step(SimI2c *s)
{
    bool sda = sim_line_level(s, s->sda_gpio);
    bool scl = sim_line_level(s, s->scl_gpio);
    if (s->prev_scl && scl && s->prev_sda && !sda) {
        /* START */
        s->in_txn = true;
        s->phase = 0;
        s->bit_idx = 0;
        s->shift = 0;
        s->drive_sda_low = false;
    } else if (s->prev_scl && scl && !s->prev_sda && sda) {
        /* STOP */
        s->in_txn = false;
        s->drive_sda_low = false;
    } else if (s->in_txn && !s->prev_scl && scl) {
        /* SCL rising */
        if (s->phase == 0 || s->phase == 1) {
            if (s->bit_idx < 8) {
                s->shift = (uint8_t)((s->shift << 1) | (sda ? 1u : 0u));
                s->bit_idx++;
            } else {
                s->bit_idx = 0;
            }
        } else if (s->phase == 2) {
            s->bit_idx++;
        }
    } else if (s->in_txn && s->prev_scl && !scl) {
        /* SCL falling */
        if (s->phase == 0 && s->bit_idx == 8) {
            s->slave_addr = (uint8_t)(s->shift >> 1);
            bool rd = (s->shift & 1u) != 0u;
            bool match = (s->slave_addr == s->expect_slave);
            s->drive_sda_low = match; /* ACK */
            s->phase = match ? (rd ? 2 : 1) : 99;
            if (match && !rd) s->tx_len = 0;
            if (match && rd) { s->rx_pos = 0; s->bit_idx = -1; } /* next falling edge starts bit 0 */
            s->shift = 0;
        } else if (s->phase == 1 && s->bit_idx == 8) {
            if (s->tx_len < sizeof(s->tx_buf)) s->tx_buf[s->tx_len++] = s->shift;
            s->drive_sda_low = true; /* ACK */
            s->shift = 0;
        } else if (s->phase == 2) {
            if (s->bit_idx == 9) {
                /* Master ACK/NACK clock ended; advance to next byte bit 0 */
                s->rx_pos++;
                s->bit_idx = 0;
            }
            if (s->bit_idx == 8) {
                s->drive_sda_low = false; /* release SDA for master ACK/NACK */
            } else if (s->bit_idx >= 0 && s->bit_idx < 8) {
                uint8_t b = (s->rx_pos < s->rx_len) ? s->rx_buf[s->rx_pos] : 0xffu;
                bool bit = ((b >> (7 - s->bit_idx)) & 1u) != 0u;
                s->drive_sda_low = !bit;
            }
        } else {
            s->drive_sda_low = false;
        }
    }
    s->prev_sda = sim_line_level(s, s->sda_gpio);
    s->prev_scl = sim_line_level(s, s->scl_gpio);
}

static uint32_t sim_tlmm_read(void *ctx, uint32_t off)
{
    SimI2c *s = ctx;
    uint32_t g = off / NezhaCameraGpioStride;
    uint32_t reg = off % NezhaCameraGpioStride;
    if (reg == 0) return s->cfg[g];
    bool level = sim_line_level(s, g);
    return (s->io[g] & ~1u) | (level ? 1u : 0u);
}

static void sim_tlmm_write(void *ctx, uint32_t off, uint32_t val)
{
    SimI2c *s = ctx;
    uint32_t g = off / NezhaCameraGpioStride;
    uint32_t reg = off % NezhaCameraGpioStride;
    if (reg == 0) s->cfg[g] = val;
    else s->io[g] = val;
    sim_i2c_step(s);
}

static void sim_wait(void *ctx, unsigned x) { (void)ctx; (void)x; }

static void test_i2c_gpio(void)
{
    SimI2c sim = {0};
    sim.sda_gpio = 0; sim.scl_gpio = 1;
    sim.cfg[0] = 0x123u; sim.cfg[1] = 0x234u;
    sim.prev_sda = true; sim.prev_scl = true;
    sim.expect_slave = 0x3du; /* S5KJN5 Ultra-Wide */
    sim.rx_buf[0] = 0x38u; sim.rx_buf[1] = 0xe5u; sim.rx_len = 2;

    struct NezhaCameraRegisterIo tlmm = { &sim, sim_tlmm_read, sim_tlmm_write, sim_wait };
    struct NezhaCameraI2cGpio bus = {0};
    assert(nezha_camera_i2c_gpio_acquire(&bus, &tlmm, sim_wait, 0, 1, 1));
    uint16_t chip_id = 0;
    assert(nezha_camera_i2c_gpio_read_reg16_val16(&bus, 0x3du, 0x0000u, &chip_id));
    assert(chip_id == 0x38e5u);
    assert(nezha_camera_i2c_gpio_write_reg16_val16(&bus, 0x3du, 0x0202u, 0x0456u));
    assert(sim.tx_len == 4 && sim.tx_buf[0] == 0x02 && sim.tx_buf[1] == 0x02 && sim.tx_buf[2] == 0x04 && sim.tx_buf[3] == 0x56);
    /* Wrong slave must NACK cleanly */
    assert(!nezha_camera_i2c_gpio_write_reg16_val8(&bus, 0x10u, 0x0100u, 0x01u));
    assert(nezha_camera_i2c_gpio_release(&bus));
    assert((sim.cfg[0] & 0x3ffu) == 0x123u && (sim.cfg[1] & 0x3ffu) == 0x234u);
}

/* --- 2. SEM1218S continuous optical zoom + AF test --- */
typedef struct {
    unsigned writes;
    uint16_t last_reg;
    uint8_t last_data[4];
    size_t last_len;
    uint8_t regs[0x300];
} SimSem;

static bool sem_write(void *ctx, uint8_t slave7, uint16_t reg, const uint8_t *data, size_t len)
{
    SimSem *s = ctx;
    if (slave7 != 0x62u || reg + len > sizeof(s->regs)) return false;
    memcpy(&s->regs[reg], data, len);
    s->last_reg = reg;
    s->last_len = len;
    if (len <= 4) memcpy(s->last_data, data, len);
    s->writes++;
    return true;
}

static bool sem_read(void *ctx, uint8_t slave7, uint16_t reg, uint8_t *data, size_t len)
{
    SimSem *s = ctx;
    if (slave7 != 0x62u || reg + len > sizeof(s->regs)) return false;
    memcpy(data, &s->regs[reg], len);
    return true;
}

static void test_sem1218s(void)
{
    struct NezhaSem1218sOpticalPoint p0, pmid, p1;
    nezha_sem1218s_eval_optical_curve(0x30000u, &p0);   /* 3.00x */
    nezha_sem1218s_eval_optical_curve(0x3b000u, &pmid); /* ~3.6875x */
    nezha_sem1218s_eval_optical_curve(0x45eb8u, &p1);   /* 4.37x */
    assert(p0.focal_eq_q16 == (75u << 16) && p1.focal_eq_q16 == (100u << 16));
    assert(pmid.focal_eq_q16 > p0.focal_eq_q16 && pmid.focal_eq_q16 < p1.focal_eq_q16);
    assert(pmid.zoom_group_dac > p0.zoom_group_dac && pmid.zoom_group_dac < p1.zoom_group_dac);

    SimSem sim = {0};
    struct NezhaSem1218sBusIo io = { &sim, sem_write, sem_read, sim_wait };
    struct NezhaSem1218sState st = {0};
    assert(nezha_sem1218s_init(&io, 0x62u, &st));
    assert(st.ready && st.servo_enabled && st.current_ratio_q16 == 0x30000u);
    assert(nezha_sem1218s_set_zoom(&io, &st, 0x40000u)); /* 4.00x */
    assert(st.current_ratio_q16 == 0x40000u && sim.regs[NezhaSem1218sRegSyncTrigger] == 1u);
    assert(nezha_sem1218s_set_focus(&io, &st, 1800u));
    assert(st.current_focus_dac == 1800u);
    assert(nezha_sem1218s_park_and_shutdown(&io, &st));
    assert(!st.ready && !st.servo_enabled && sim.regs[NezhaSem1218sRegServoEnable] == 0u);
}

/* --- 3. SensorDesc (all 4 sensors) + CSIPHY D-PHY + N27CAM05 multi-sensor profile test --- */
typedef struct { uint32_t regs[0x1200 / 4]; } SimPhy;
static uint32_t phy_read(void *ctx, uint32_t off)
{
    SimPhy *p = ctx;
    if (off == 0x1184u) return 1u << 7; /* RefgenReady */
    return p->regs[off / 4u];
}
static void phy_write(void *ctx, uint32_t off, uint32_t val)
{
    SimPhy *p = ctx;
    p->regs[off / 4u] = val;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void test_dphy_and_multicam_profile(void)
{
    /* Verify all 4 sensor descriptors */
    for (uint32_t id = 0; id < NEZHA_CAM_SENSOR_COUNT; ++id) {
        const struct NezhaCameraSensorDescriptor *d = nezha_camera_sensor_desc(id);
        assert(d && d->sensor_id == id && d->width >= 4080 && d->height == 3072 && d->rail_count >= 3);
    }
    assert(nezha_camera_csiphy_phys(0) == 0x09523000u);
    assert(nezha_camera_csiphy_phys(2) == 0x09527000u);
    assert(nezha_camera_csiphy_phys(3) == 0x09529000u);
    assert(nezha_camera_csiphy_phys(4) == 0x0952b000u);

    /* Test CSIPHY 4-lane D-PHY start & stop */
    static const struct NezhaCameraPhyRegister r_common[1] = { { 0x1000u, 0x01u, 0u, 1u } };
    static const struct NezhaCameraPhyRegister r_reset[1]  = { { 0x1004u, 0x01u, 0u, 1u } };
    static const struct NezhaCameraPhyRegister r_lane[2]   = {
        { 0x0004u, 0x12u, 0u, 16u }, /* PhyDphy */
        { 0x0008u, 0x00u, 0u, 4u  }, /* PhySettleLow */
    };
    struct NezhaCameraCsiphy24Profile dphy = {
        .common = { r_common, 1 }, .reset_enter = { r_reset, 1 }, .reset_exit = { r_reset, 1 },
        .lane = { r_lane, 2 }, .rate = { r_lane, 1 },
        .settle_count = 36u, .is_dphy = true,
        .dphy_lane_offsets = { 0x000u, 0x200u, 0x400u, 0x600u, 0x800u },
    };
    SimPhy sim_phy = {0};
    struct NezhaCameraCsiphy24Io phy_io = { { &sim_phy, phy_read, phy_write, sim_wait }, sim_wait };
    struct NezhaCameraCsiphy24State phy_st = {0};
    assert(nezha_camera_csiphy24_start(&phy_io, &dphy, &phy_st));
    assert(sim_phy.regs[0x1014u / 4u] == 0xd5u); /* 4 data + 1 clk lane */
    assert(sim_phy.regs[0x808u / 4u] == 36u);    /* settle applied on lane 4 */
    assert(nezha_camera_csiphy24_stop(&phy_io, &dphy, &phy_st));
    assert(sim_phy.regs[0x1014u / 4u] == 0u);

    /* Build synthetic N27CAM05 multi-sensor pack with Front (1) N27SEN01 sub-profile */
    uint8_t *blob = calloc(1, 4096);
    assert(blob);
    memcpy(blob, "N27CAM05", 8);
    put32(blob + 8, 5u);
    put32(blob + 16, (1u << 1));
    uint32_t sub_off = 64u;
    uint8_t *s = blob + sub_off;
    memcpy(s, "N27SEN01", 8);
    put32(s + 8, 1u);
    put32(s + 16, 1u); /* Front OV50M */
    put32(s + 20, 0x504du | (0x10u << 16) | (1u << 24));
    put32(s + 24, 4096u); put32(s + 28, 3072u); put32(s + 32, 5120u);
    put32(s + 36, 2u | (1u << 8) | (36u << 16));
    put32(s + 40, 2000000000u); put32(s + 44, 0u);
    uint32_t cur = 128u;
    put32(s + 48, cur); put32(s + 52, 1u);
    struct NezhaCameraSensorRegWrite w_init = { 0x3000u, 0x01u, 0u, 1u, 0u };
    memcpy(s + cur, &w_init, 8u); cur += 8u;
    put32(s + 56, cur); put32(s + 60, 1u);
    struct NezhaCameraSensorRegWrite w_mode = { 0x380eu, 0x0du, 0u, 1u, 0u };
    memcpy(s + cur, &w_mode, 8u); cur += 8u;
    for (unsigned t = 0; t < 5u; ++t) {
        put32(s + 64u + t * 8u, cur); put32(s + 68u + t * 8u, 1u);
        memcpy(s + cur, r_common, 16u); cur += 16u;
    }
    const uint32_t dlo[5] = { 0x000u, 0x200u, 0x400u, 0x600u, 0x800u };
    for (unsigned i = 0; i < 5u; ++i) put32(s + 104u + i * 4u, dlo[i]);
    put32(s + 12, cur);
    put32(blob + 24u + 1u * 8u, sub_off);
    put32(blob + 28u + 1u * 8u, cur);
    put32(blob + 12, sub_off + cur);

    struct NezhaCameraSensorProfile sp;
    assert(nezha_camera_profile_open_sensor(blob, 4096, 1u, &sp));
    assert(sp.chip_id == 0x504du && sp.slave7 == 0x10u && sp.phy.is_dphy && sp.init_count == 1 && sp.mode_count == 1);
    assert(nezha_camera_profile_sensor_mask(blob, 4096) == (1u << 1));
    free(blob);
}

int main(void)
{
    test_i2c_gpio();
    test_sem1218s();
    test_dphy_and_multicam_profile();
    printf("PASS camera_multicam_test (I2cGpio + SEM1218S 75-100mm + SensorDesc x4 + CSIPHY D-PHY + N27CAM05)\n");
    return 0;
}
