/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaIrisVpu4Clock.h"
#include "NezhaIrisVpu4Regs.h"

#define BIT(n)                  (1u << (n))
#define CBCR_ENABLE             BIT(0)
#define CBCR_ARES               BIT(2)
#define CBCR_CLK_OFF            BIT(31)
#define GDSCR_SW_COLLAPSE       BIT(0)
#define GDSCR_HW_CONTROL        BIT(1)
#define GDSCR_RETAIN_FF         BIT(11)
#define CFG_GDSCR_PWR_UP        BIT(16)
#define RCG_CMD_UPDATE          BIT(0)
#define PLL_MODE_OUTCTRL        BIT(0)
#define PLL_MODE_RESET_N        BIT(2)
#define PLL_MODE_LOCK_DET       BIT(31)
#define PLL_OUT_MASK            0x7u /* PLLOUT_MAIN | PLLOUT_EVEN | PLLOUT_ODD */

uint32_t g_nezha_iris_clk_step = 0u;
uint32_t g_nezha_iris_clk_reg  = 0u;
uint32_t g_nezha_iris_clk_val  = 0u;

static void set_bits(const NezhaIrisMmioIo *io, uint32_t reg, uint32_t bits)
{
    io->write32(io->ctx, reg, io->read32(io->ctx, reg) | bits);
}

static void clr_bits(const NezhaIrisMmioIo *io, uint32_t reg, uint32_t bits)
{
    io->write32(io->ctx, reg, io->read32(io->ctx, reg) & ~bits);
}

static int poll_bits(const NezhaIrisMmioIo *io, uint32_t step, uint32_t reg, uint32_t mask, uint32_t expect, uint32_t max_us)
{
    uint32_t last = 0u;
    for (uint32_t t = 0; t <= max_us; t += 10u) {
        last = io->read32(io->ctx, reg);
        if ((last & mask) == expect) return 0;
        io->delay_us(io->ctx, 10u);
    }
    g_nezha_iris_clk_step = step;
    g_nezha_iris_clk_reg  = reg;
    g_nezha_iris_clk_val  = last;
    return -60; /* ETIMEDOUT */
}

static int enable_cbcr(const NezhaIrisMmioIo *io, uint32_t step, uint32_t reg, bool wait_on)
{
    set_bits(io, reg, CBCR_ENABLE);
    if (!wait_on) return 0;
    return poll_bits(io, step, reg, CBCR_CLK_OFF, 0u, 10000u);
}

static int enable_gdsc(const NezhaIrisMmioIo *vcc, uint32_t step, uint32_t gdscr)
{
    uint32_t cfg = gdscr + 4u;
    if ((vcc->read32(vcc->ctx, cfg) & CFG_GDSCR_PWR_UP) == 0u) {
        clr_bits(vcc, gdscr, GDSCR_SW_COLLAPSE);
        int rc = poll_bits(vcc, step, cfg, CFG_GDSCR_PWR_UP, CFG_GDSCR_PWR_UP, 50000u);
        if (rc) return rc;
        vcc->delay_us(vcc->ctx, 100u);
    }
    set_bits(vcc, gdscr, GDSCR_RETAIN_FF);
    return 0;
}

static int enable_taycan_pll(const NezhaIrisMmioIo *vcc, uint32_t step, uint32_t base, uint32_t l_val, uint32_t alpha_val)
{
    uint32_t mode = vcc->read32(vcc->ctx, base + 0x00u);
    if ((mode & PLL_MODE_LOCK_DET) != 0u && (mode & PLL_MODE_OUTCTRL) != 0u) {
        set_bits(vcc, base + 0x18u, PLL_OUT_MASK);
        return 0;
    }
    /* Follow Linux clk_lucid_evo_pll_configure + clk_trion_pll_enable + NezhaCameraCamcc.c */
    clr_bits(vcc, base + 0x00u, PLL_MODE_OUTCTRL | PLL_MODE_RESET_N);
    vcc->write32(vcc->ctx, base + 0x10u, (0x48u << 16) | l_val); /* L + CAL_L */
    vcc->write32(vcc->ctx, base + 0x14u, alpha_val);             /* ALPHA */
    vcc->write32(vcc->ctx, base + 0x20u, 0x25c400e7u);           /* CONFIG_CTL */
    vcc->write32(vcc->ctx, base + 0x24u, 0x0a8062e0u);           /* CONFIG_CTL_HI */
    vcc->write32(vcc->ctx, base + 0x28u, 0xf51dea20u);           /* CONFIG_CTL_HI1 */
    vcc->write32(vcc->ctx, base + 0x18u, 0x00000008u);           /* USER_CTL */
    vcc->write32(vcc->ctx, base + 0x1Cu, 0x00000002u);           /* USER_CTL_HI */
    /* Reset-deassert & RUN */
    set_bits(vcc, base + 0x00u, PLL_MODE_RESET_N);
    vcc->write32(vcc->ctx, base + 0x04u, 0x1u);                  /* OPMODE = RUN */
    int rc = poll_bits(vcc, step, base + 0x00u, PLL_MODE_LOCK_DET, PLL_MODE_LOCK_DET, 50000u);
    if (rc) return rc;
    /* Enable PLL outputs (PLLOUT_MAIN | EVEN | ODD) then global OUTCTRL */
    set_bits(vcc, base + 0x18u, PLL_OUT_MASK);
    set_bits(vcc, base + 0x00u, PLL_MODE_OUTCTRL);
    return 0;
}

static int set_rcg2(const NezhaIrisMmioIo *vcc, uint32_t step, uint32_t cmd_rcgr, uint32_t src_sel, uint32_t hid_div)
{
    uint32_t cfg = ((src_sel & 0x7u) << 8) | (hid_div & 0x1Fu);
    vcc->write32(vcc->ctx, cmd_rcgr + 4u, cfg);
    set_bits(vcc, cmd_rcgr, RCG_CMD_UPDATE);
    return poll_bits(vcc, step, cmd_rcgr, RCG_CMD_UPDATE, 0u, 10000u);
}

int nezha_iris_videocc_init_static(const NezhaIrisMmioIo *gcc, const NezhaIrisMmioIo *vcc)
{
    int rc;
    g_nezha_iris_clk_step = 0u;
    g_nezha_iris_clk_reg  = 0u;
    g_nezha_iris_clk_val  = 0u;

    /* 0. Enable critical GCC interface clocks BEFORE touching VIDEO_CC@0x020f0000 (per gcc-kaanapali.c) */
    if (gcc) {
        if ((rc = enable_cbcr(gcc, 1u, GCC_VIDEO_AHB_CBCR, true))) return rc;
        if ((rc = enable_cbcr(gcc, 2u, GCC_VIDEO_XO_CBCR, true))) return rc;
    }

    /* 1. clk_kaanapali_regs_configure() */
    set_bits(vcc, VIDEO_CC_SPARE1, BIT(0));
    set_bits(vcc, VIDEO_CC_MVS0A_GDSC_CFG3, VIDEO_CC_GDSC_ACCU_CFG_MASK);
    set_bits(vcc, VIDEO_CC_MVS0_GDSC_CFG3, VIDEO_CC_GDSC_ACCU_CFG_MASK);
    set_bits(vcc, VIDEO_CC_MVS0_VPP1_GDSC_CFG3, VIDEO_CC_GDSC_ACCU_CFG_MASK);
    set_bits(vcc, VIDEO_CC_MVS0_VPP0_GDSC_CFG3, VIDEO_CC_GDSC_ACCU_CFG_MASK);
    set_bits(vcc, VIDEO_CC_MVS0C_GDSC_CFG3, VIDEO_CC_GDSC_ACCU_CFG_MASK);

    /* 2. Critical video_cc CBCRs */
    if ((rc = set_rcg2(vcc, 10u, VIDEO_CC_AHB_CMD_RCGR, 0u, 1u))) return rc;
    if ((rc = set_rcg2(vcc, 11u, VIDEO_CC_XO_CMD_RCGR, 0u, 1u))) return rc;
    if ((rc = enable_cbcr(vcc, 12u, VIDEO_CC_AHB_CBCR, true))) return rc;
    if ((rc = enable_cbcr(vcc, 13u, VIDEO_CC_SLEEP_CBCR, true))) return rc;
    if ((rc = enable_cbcr(vcc, 14u, VIDEO_CC_XO_CBCR, true))) return rc;
    if ((rc = enable_cbcr(vcc, 15u, VIDEO_CC_TS_XO_CBCR, true))) return rc;

    /* 3. Lock SM8850 Nominal PLLs (videocc-kaanapali.c taycan_eko_t_vco [249.6..2500 MHz]):
     *    PLL0 = 800 MHz (L=0x29, ALPHA=0xaaaa) -> MVS0C /1 = 800 MHz (Nominal; min valid is 360 MHz!)
     *    PLL1/2/3 = 1066 MHz (L=0x37, ALPHA=0x8555) -> MVS0/MVS0B/MVS0A /2 = 533 MHz (Nominal).
     *    If any Nominal PLL lock times out, fall back automatically to videocc-kaanapali.c LowSVS_D1
     *    defaults: PLL0=360 MHz (L=0x12, ALPHA=0xc000) /1 = 360 MHz, PLL1/2/3=480 MHz /2 = 240 MHz. */
    if (enable_taycan_pll(vcc, 20u, VIDEO_CC_PLL0_OFFS, 0x29u, 0xaaaau) != 0) {
        if ((rc = enable_taycan_pll(vcc, 20u, VIDEO_CC_PLL0_OFFS, 0x12u, 0xc000u))) return rc;
    }
    if (enable_taycan_pll(vcc, 21u, VIDEO_CC_PLL1_OFFS, 0x37u, 0x8555u) != 0) {
        if ((rc = enable_taycan_pll(vcc, 21u, VIDEO_CC_PLL1_OFFS, 0x19u, 0x0u))) return rc;
    }
    if (enable_taycan_pll(vcc, 22u, VIDEO_CC_PLL2_OFFS, 0x37u, 0x8555u) != 0) {
        if ((rc = enable_taycan_pll(vcc, 22u, VIDEO_CC_PLL2_OFFS, 0x19u, 0x0u))) return rc;
    }
    if (enable_taycan_pll(vcc, 23u, VIDEO_CC_PLL3_OFFS, 0x37u, 0x8555u) != 0) {
        if ((rc = enable_taycan_pll(vcc, 23u, VIDEO_CC_PLL3_OFFS, 0x19u, 0x0u))) return rc;
    }

    /* 4. Exact videocc-kaanapali.c RCG2 dividers:
     *    MVS0C uses hid_div = 1 (div = (1+1)/2 = 1 -> 800 MHz Nominal / 360 MHz LowSVS_D1; NEVER /2=180 MHz!)
     *    MVS0 / MVS0A / MVS0B use hid_div = 3 (div = (3+1)/2 = 2 -> 533 MHz Nominal / 240 MHz LowSVS_D1). */
    if ((rc = set_rcg2(vcc, 30u, VIDEO_CC_MVS0C_CMD_RCGR, 1u, 1u))) return rc; /* PLL0/1 = 800/360 MHz */
    if ((rc = set_rcg2(vcc, 31u, VIDEO_CC_MVS0_CMD_RCGR,  1u, 3u))) return rc; /* PLL1/2 = 533/240 MHz */
    if ((rc = set_rcg2(vcc, 32u, VIDEO_CC_MVS0A_CMD_RCGR, 1u, 3u))) return rc; /* PLL3/2 = 533/240 MHz */
    if ((rc = set_rcg2(vcc, 33u, VIDEO_CC_MVS0B_CMD_RCGR, 1u, 3u))) return rc; /* PLL2/2 = 533/240 MHz */
    return 0;
}

int nezha_iris_videocc_power_on_controller(const NezhaIrisMmioIo *gcc, const NezhaIrisMmioIo *vcc)
{
    int rc;
    if ((rc = enable_cbcr(gcc, 40u, GCC_QMIP_VIDEO_VCODEC_AHB_CBCR, false))) return rc;
    if ((rc = enable_cbcr(gcc, 41u, GCC_QMIP_VIDEO_V_CPU_AHB_CBCR, false))) return rc;
    if ((rc = enable_gdsc(vcc, 42u, VIDEO_CC_MVS0C_GDSCR))) return rc;
    if ((rc = enable_cbcr(gcc, 43u, GCC_VIDEO_AXI1_CBCR, false))) return rc;
    if ((rc = enable_cbcr(vcc, 44u, VIDEO_CC_MVS0C_FREERUN_CBCR, true))) return rc;
    if ((rc = enable_cbcr(vcc, 45u, VIDEO_CC_MVS0C_CBCR, true))) return rc;
    return 0;
}

int nezha_iris_videocc_power_on_hardware(const NezhaIrisMmioIo *gcc, const NezhaIrisMmioIo *vcc, uint32_t efuse)
{
    int rc;
    /* Keep SM8850 HW_CTRL_TRIGGER GDSCs explicitly in SW-ON mode (matching msm_vidc_iris4.c gdsc_sw_ctrl) */
    clr_bits(vcc, VIDEO_CC_MVS0_GDSCR, GDSCR_HW_CONTROL);
    if (!(efuse & BIT(29))) clr_bits(vcc, VIDEO_CC_MVS0_VPP0_GDSCR, GDSCR_HW_CONTROL);
    if (!(efuse & BIT(28))) clr_bits(vcc, VIDEO_CC_MVS0_VPP1_GDSCR, GDSCR_HW_CONTROL);
    if (!(efuse & BIT(27))) clr_bits(vcc, VIDEO_CC_MVS0A_GDSCR, GDSCR_HW_CONTROL);
    if ((rc = enable_gdsc(vcc, 50u, VIDEO_CC_MVS0_GDSCR))) return rc;
    if (!(efuse & BIT(29))) { if ((rc = enable_gdsc(vcc, 51u, VIDEO_CC_MVS0_VPP0_GDSCR))) return rc; }
    if (!(efuse & BIT(28))) { if ((rc = enable_gdsc(vcc, 52u, VIDEO_CC_MVS0_VPP1_GDSCR))) return rc; }
    if ((rc = enable_cbcr(gcc, 53u, GCC_VIDEO_AXI0_CBCR, false))) return rc;
    set_bits(vcc, VIDEO_CC_MVS0_FREERUN_MEM_CBCR, CBCR_ENABLE);
    if ((rc = enable_cbcr(vcc, 54u, VIDEO_CC_MVS0_FREERUN_CBCR, true))) return rc;
    if ((rc = enable_cbcr(vcc, 55u, VIDEO_CC_MVS0_CBCR, true))) return rc;
    if ((rc = enable_cbcr(vcc, 551u, VIDEO_CC_MVS0B_FREERUN_CBCR, true))) return rc;
    if ((rc = enable_cbcr(vcc, 552u, VIDEO_CC_MVS0B_CBCR, true))) return rc;
    if (!(efuse & BIT(29))) {
        if ((rc = enable_cbcr(vcc, 56u, VIDEO_CC_MVS0_VPP0_FREERUN_CBCR, true))) return rc;
        if ((rc = enable_cbcr(vcc, 57u, VIDEO_CC_MVS0_VPP0_CBCR, true))) return rc;
    }
    if (!(efuse & BIT(28))) {
        if ((rc = enable_cbcr(vcc, 58u, VIDEO_CC_MVS0_VPP1_FREERUN_CBCR, true))) return rc;
        if ((rc = enable_cbcr(vcc, 59u, VIDEO_CC_MVS0_VPP1_CBCR, true))) return rc;
    }
    if (!(efuse & BIT(27))) {
        if ((rc = enable_gdsc(vcc, 60u, VIDEO_CC_MVS0A_GDSCR))) return rc;
        if ((rc = enable_cbcr(vcc, 61u, VIDEO_CC_MVS0A_FREERUN_CBCR, true))) return rc;
        if ((rc = enable_cbcr(vcc, 62u, VIDEO_CC_MVS0A_CBCR, true))) return rc;
    }
    return 0;
}

int nezha_iris_videocc_set_hwmode(const NezhaIrisMmioIo *vcc, bool hw_mode, uint32_t efuse)
{
    uint32_t gdscs[4] = { VIDEO_CC_MVS0_GDSCR, VIDEO_CC_MVS0_VPP0_GDSCR, VIDEO_CC_MVS0_VPP1_GDSCR, VIDEO_CC_MVS0A_GDSCR };
    uint32_t dis_bits[4] = { 0u, BIT(29), BIT(28), BIT(27) };
    for (int i = 0; i < 4; ++i) {
        if (dis_bits[i] && (efuse & dis_bits[i])) continue;
        if (hw_mode) set_bits(vcc, gdscs[i], GDSCR_HW_CONTROL);
        else clr_bits(vcc, gdscs[i], GDSCR_HW_CONTROL);
    }
    return 0;
}

/* canoe_reg_preset_table from SM8850 msm_video.ko (15 entries) */
struct nezha_iris_reg_preset {
    uint32_t reg;
    uint32_t val;
    uint32_t mask;
};

static const struct nezha_iris_reg_preset nezha_iris_canoe_presets[] = {
    { 0x0b0088u, 0x00000000u, 0xffffffffu },
    { 0x013030u, 0x33332211u, 0xffffffffu },
    { 0x013034u, 0x44444444u, 0xffffffffu },
    { 0x013038u, 0x00001001u, 0xffffffffu },
    { 0x013040u, 0x00000000u, 0xffffffffu },
    { 0x013048u, 0x0000ffffu, 0xffffffffu },
    { 0x013430u, 0x33332211u, 0xffffffffu },
    { 0x013434u, 0x44444444u, 0xffffffffu },
    { 0x013438u, 0x00001001u, 0xffffffffu },
    { 0x013440u, 0x00000000u, 0xffffffffu },
    { 0x013448u, 0x0000ffffu, 0xffffffffu },
    { 0x013830u, 0x33332211u, 0xffffffffu },
    { 0x013834u, 0x44444444u, 0xffffffffu },
    { 0x013838u, 0x00001010u, 0xffffffffu },
    { 0x0a013cu, 0x00000099u, 0xffffffffu },
};

void nezha_iris_apply_vpu_presets(const NezhaIrisMmioIo *vpu)
{
    unsigned i;
    if (!vpu || !vpu->read32 || !vpu->write32) {
        return;
    }
    for (i = 0; i < (unsigned)(sizeof(nezha_iris_canoe_presets) / sizeof(nezha_iris_canoe_presets[0])); ++i) {
        uint32_t r = nezha_iris_canoe_presets[i].reg;
        uint32_t v = nezha_iris_canoe_presets[i].val;
        uint32_t m = nezha_iris_canoe_presets[i].mask;
        if (m == 0xffffffffu) {
            vpu->write32(vpu->ctx, r, v);
        } else {
            uint32_t cur = vpu->read32(vpu->ctx, r);
            vpu->write32(vpu->ctx, r, (cur & ~m) | (v & m));
        }
    }
}

int nezha_iris_boot_firmware_regs(const NezhaIrisMmioIo *vpu,
                                  uint32_t uc_region_iova, uint32_t uc_region_size,
                                  uint32_t qtbl_iova, uint32_t sfr_iova,
                                  uint32_t *out_ctrl_status)
{
    uint32_t status = 0;
    uint32_t mask_val;
    unsigned tries;

    if (!vpu || !vpu->read32 || !vpu->write32 || !vpu->delay_us) {
        return -1;
    }

    vpu->write32(vpu->ctx, IRIS_UC_REGION_ADDR_REG, uc_region_iova);
    vpu->write32(vpu->ctx, IRIS_UC_REGION_SIZE_REG, uc_region_size);
    vpu->write32(vpu->ctx, IRIS_QTBL_ADDR_REG, qtbl_iova);
    vpu->write32(vpu->ctx, IRIS_QTBL_INFO_REG, 1u);
    /* Verified against Xiaomi SM8850 msm_vidc_iris4.c:56-92, 304-345 & Linux iris_vpu_common.c:30,66:
     *   0xA005C (HFI_SFR_ADDR_IRIS4 / SCIBCMD)      = sfr_iova | VIDEO_ARCH_LX(1)
     *   0xA0060 (HFI_MMAP_ADDR_IRIS4 / SCIBCMDARG0) = 0 (never point at 4K SFR page!)
     *   0xB0078 (WRAPPER_SPARE_0)                   = 1 for qcom,canoe-vidc-v2 WA. */
    vpu->write32(vpu->ctx, IRIS_CPU_CS_MMAP_ADDR, 0u);
    if (sfr_iova) {
        vpu->write32(vpu->ctx, IRIS_SFR_ADDR_V4_REG, sfr_iova | 1u);
    }
    vpu->write32(vpu->ctx, IRIS_WRAPPER_VPU_SPARE0_REG, 1u);

    vpu->write32(vpu->ctx, IRIS_CTRL_INIT_REG, 1u);

    for (tries = 0; tries < 1000u; ++tries) {
        status = vpu->read32(vpu->ctx, IRIS_CTRL_STATUS_REG);
        if (status != 0u) {
            break;
        }
        vpu->delay_us(vpu->ctx, 100u);
    }
    if (out_ctrl_status) {
        *out_ctrl_status = status;
    }
    if (status == 0u) {
        return -110;
    }
    if ((status & IRIS_CTRL_ERROR_MASK) != 0u) {
        return -22;
    }

    vpu->write32(vpu->ctx, IRIS_CPU_CS_H2XSOFTINTEN_REG, 1u);
    vpu->write32(vpu->ctx, IRIS_CPU_CS_X2RPMH_REG, 0u);

    mask_val = vpu->read32(vpu->ctx, IRIS_WRAPPER_INTR_MASK_REG);
    mask_val &= ~(IRIS_INTR_A2H_BIT | IRIS_INTR_A2HWD_BIT);
    vpu->write32(vpu->ctx, IRIS_WRAPPER_INTR_MASK_REG, mask_val);
    return 0;
}

static void disable_cbcr(const NezhaIrisMmioIo *io, uint32_t reg)
{
    if (!io) return;
    clr_bits(io, reg, CBCR_ENABLE);
}

static void disable_gdsc(const NezhaIrisMmioIo *vcc, uint32_t gdscr)
{
    if (!vcc) return;
    clr_bits(vcc, gdscr, GDSCR_HW_CONTROL);
    set_bits(vcc, gdscr, GDSCR_SW_COLLAPSE);
    (void)poll_bits(vcc, 90u, gdscr + 4u, CFG_GDSCR_PWR_UP, 0u, 20000u);
}

static void vpu4_ahb_sync_reset(const NezhaIrisMmioIo *vpu, uint32_t reg)
{
    vpu->write32(vpu->ctx, reg, IRIS_BRIDGE_SW_RESET | IRIS_BRIDGE_HW_RESET_DISABLE);
    vpu->write32(vpu->ctx, reg, IRIS_BRIDGE_HW_RESET_DISABLE);
    vpu->write32(vpu->ctx, reg, 0u);
}

static void vpu4_lpi_handshake(const NezhaIrisMmioIo *vpu, uint32_t step,
                               uint32_t ctl_reg, uint32_t st_reg, uint32_t retry_mask)
{
    /* Exact match to Xiaomi SM8850 msm_vidc_iris4.c:486-527, 647-688, 814-898:
     * MUST unconditionally clear ctl_reg back to 0 at exit! AON_WRAPPER LPI controls
     * sit in the Always-On domain; leaving bit 0 set isolates MVP_NOC across PM resume! */
    vpu->write32(vpu->ctx, ctl_reg, IRIS_LPI_REQ_POWER_DOWN_PREP);
    uint32_t val = vpu->read32(vpu->ctx, st_reg);
    for (uint32_t count = 0u; count < 1000u && !(val & IRIS_LPI_STATUS_DONE) && (val & retry_mask); ++count) {
        vpu->write32(vpu->ctx, ctl_reg, 0u);
        vpu->delay_us(vpu->ctx, 15u);
        vpu->write32(vpu->ctx, ctl_reg, IRIS_LPI_REQ_POWER_DOWN_PREP);
        val = vpu->read32(vpu->ctx, st_reg);
    }
    (void)poll_bits(vpu, step, st_reg, IRIS_LPI_STATUS_DONE, IRIS_LPI_STATUS_DONE, 2000u);
    vpu->write32(vpu->ctx, ctl_reg, 0u);
}

static void vpu4_mvp_noc_lpi_handshake(const NezhaIrisMmioIo *vpu)
{
    vpu4_lpi_handshake(vpu, 901u, IRIS_AON_MVP_NOC_LPI_CONTROL, IRIS_AON_MVP_NOC_LPI_STATUS,
                       IRIS_LPI_STATUS_DENY | IRIS_LPI_STATUS_ACTIVE);
}

static void vpu4_power_off_apv(const NezhaIrisMmioIo *vcc, const NezhaIrisMmioIo *vpu)
{
    uint32_t clk_cfg = vpu->read32(vpu->ctx, IRIS_WRAPPER_CORE_CLK_CONFIG);
    if (clk_cfg & IRIS_VPU4_APV_CLK_HALT)
        vpu->write32(vpu->ctx, IRIS_WRAPPER_CORE_CLK_CONFIG, 0u);

    vpu4_mvp_noc_lpi_handshake(vpu);

    vpu->write32(vpu->ctx, IRIS_AON_MVP_NOC_RESET_REQ, IRIS_VPU4_APV_NOC_RESET_MASK);
    if (poll_bits(vpu, 91u, IRIS_AON_MVP_NOC_RESET_ACK,
                  IRIS_VPU4_APV_NOC_RESET_MASK, IRIS_VPU4_APV_NOC_RESET_MASK, 2000u) == 0) {
        vpu->write32(vpu->ctx, IRIS_AON_MVP_NOC_RESET_SYNCRST, IRIS_VPU4_APV_NOC_RESET_MASK);
        vpu->write32(vpu->ctx, IRIS_AON_MVP_NOC_RESET_SYNCRST, 0u);
        vpu->write32(vpu->ctx, IRIS_AON_MVP_NOC_RESET_REQ, 0u);
        (void)poll_bits(vpu, 92u, IRIS_AON_MVP_NOC_RESET_ACK, 0xFFFFFFFFu, 0u, 2000u);
        vpu4_ahb_sync_reset(vpu, IRIS_CPU_CS_APV_BRIDGE_SYNCRST);
    }

    disable_cbcr(vcc, VIDEO_CC_MVS0A_CBCR);
    disable_cbcr(vcc, VIDEO_CC_MVS0A_FREERUN_CBCR);
    disable_gdsc(vcc, VIDEO_CC_MVS0A_GDSCR);
}

int nezha_iris_vpu4_set_hwmode_ready(const NezhaIrisMmioIo *vpu, const NezhaIrisMmioIo *vcc, uint32_t efuse)
{
    /* SM8850 MVS0/VPP0/VPP1/MVS0A are HW_CTRL_TRIGGER GDSCs (videocc-kaanapali.c:636-685).
     * Per Xiaomi venus_hfi.c:606-627, switching GDSCR_HW_CONTROL without a HW trigger vote
     * collapses the hardware domains (hanging VCODEC at idle=0x2fff -> 0x05000003).
     * Likewise, AHB/APV bridge sync resets are power-off-only (msm_vidc_iris4.c:729).
     * Keep all GDSCs firmly in SW-ON mode (INTRA_PC=0); idle power collapse handles power saving. */
    if (!vpu || !vcc) return -22;
    return nezha_iris_videocc_set_hwmode(vcc, false, efuse);
}

void nezha_iris_vpu4_power_off_hardware(const NezhaIrisMmioIo *gcc, const NezhaIrisMmioIo *vcc,
                                        const NezhaIrisMmioIo *vpu, uint32_t efuse)
{
    if (!vcc || !vpu) return;
    (void)nezha_iris_videocc_set_hwmode(vcc, false, efuse);

    if (!(efuse & IRIS_VPU4_EFUSE_DISABLE_APV))
        vpu4_power_off_apv(vcc, vpu);

    uint32_t pwr = vpu->read32(vpu->ctx, IRIS_WRAPPER_CORE_PWR_STATUS);
    if (pwr & IRIS_VPU4_CORE_PWR_ON) {
        uint32_t clk_cfg = vpu->read32(vpu->ctx, IRIS_WRAPPER_CORE_CLK_CONFIG);
        if (clk_cfg & IRIS_VPU4_CORE_CLK_HALT)
            vpu->write32(vpu->ctx, IRIS_WRAPPER_CORE_CLK_CONFIG, 0u);

        (void)poll_bits(vpu, 93u, IRIS_VCODEC_SS_IDLE_STATUSN,
                        IRIS_VPU4_IDLE_BITS, IRIS_VPU4_IDLE_BITS, 20000u);
        vpu4_mvp_noc_lpi_handshake(vpu);

        vpu->write32(vpu->ctx, IRIS_AON_MVP_NOC_RESET_REQ, IRIS_VPU4_MVP_NOC_RESET_MASK);
        if (poll_bits(vpu, 94u, IRIS_AON_MVP_NOC_RESET_ACK,
                      IRIS_VPU4_MVP_NOC_RESET_MASK, IRIS_VPU4_MVP_NOC_RESET_MASK, 2000u) == 0) {
            vpu->write32(vpu->ctx, IRIS_AON_MVP_NOC_RESET_SYNCRST, IRIS_VPU4_MVP_NOC_RESET_MASK);
            vpu->write32(vpu->ctx, IRIS_AON_MVP_NOC_RESET_SYNCRST, 0u);
            vpu->write32(vpu->ctx, IRIS_AON_MVP_NOC_RESET_REQ, 0u);
            (void)poll_bits(vpu, 95u, IRIS_AON_MVP_NOC_RESET_ACK, 0xFFFFFFFFu, 0u, 2000u);
            vpu4_ahb_sync_reset(vpu, IRIS_CPU_CS_AHB_BRIDGE_SYNCRST);
        }
    }

    /* Exact Xiaomi SM8850 msm_vidc_iris4.c:746-795 order:
     * collapse VPP1/VPP0/MVS0 GDSCs before disabling branch clocks, and keep
     * GCC_VIDEO_AXI0 + MVS0_FREERUN alive until power_off_controller finishes LPI + MVS0C off! */
    (void)gcc;
    if (!(efuse & IRIS_VPU4_EFUSE_DISABLE_VPP1)) {
        disable_gdsc(vcc, VIDEO_CC_MVS0_VPP1_GDSCR);
        disable_cbcr(vcc, VIDEO_CC_MVS0_VPP1_CBCR);
        disable_cbcr(vcc, VIDEO_CC_MVS0_VPP1_FREERUN_CBCR);
    }
    if (!(efuse & IRIS_VPU4_EFUSE_DISABLE_VPP0)) {
        disable_gdsc(vcc, VIDEO_CC_MVS0_VPP0_GDSCR);
        disable_cbcr(vcc, VIDEO_CC_MVS0_VPP0_CBCR);
        disable_cbcr(vcc, VIDEO_CC_MVS0_VPP0_FREERUN_CBCR);
    }
    disable_gdsc(vcc, VIDEO_CC_MVS0_GDSCR);
    disable_cbcr(vcc, VIDEO_CC_MVS0_CBCR);
    disable_cbcr(vcc, VIDEO_CC_MVS0B_CBCR);
    disable_cbcr(vcc, VIDEO_CC_MVS0B_FREERUN_CBCR);
}

void nezha_iris_vpu4_power_off_controller(const NezhaIrisMmioIo *gcc, const NezhaIrisMmioIo *vcc,
                                          const NezhaIrisMmioIo *vpu)
{
    if (!vcc || !vpu) return;
    /* Exact Xiaomi SM8850 msm_vidc_iris4.c:809-988 controller power-off sequence */
    vpu->write32(vpu->ctx, IRIS_CPU_CS_X2RPMH, 0x3u);

    vpu4_lpi_handshake(vpu, 96u, IRIS_WRAPPER_CPU_NOC_LPI_CTL, IRIS_WRAPPER_CPU_NOC_LPI_ST,
                       IRIS_LPI_STATUS_DENY);
    vpu4_lpi_handshake(vpu, 97u, IRIS_AON_MVP_CTL_NOC_LPI_CTL, IRIS_AON_MVP_CTL_NOC_LPI_ST,
                       IRIS_LPI_STATUS_DENY | IRIS_LPI_STATUS_ACTIVE);

    vpu->write32(vpu->ctx, IRIS_WRAPPER_DBG_BRIDGE_LPI_CTL, 0u);
    (void)poll_bits(vpu, 98u, IRIS_WRAPPER_DBG_BRIDGE_LPI_ST, 0xFFFFFFFFu, 0u, 2000u);

    disable_gdsc(vcc, VIDEO_CC_MVS0C_GDSCR);
    set_bits(vpu, IRIS_AON_MVP_NOC_ARCG_CONTROL, BIT(0));

    if (gcc) {
        disable_cbcr(gcc, GCC_VIDEO_AXI1_CBCR);
        disable_cbcr(gcc, GCC_VIDEO_AXI0_CBCR);
    }
    disable_cbcr(vcc, VIDEO_CC_MVS0C_FREERUN_CBCR);
    disable_cbcr(vcc, VIDEO_CC_MVS0_FREERUN_CBCR);
    disable_cbcr(vcc, VIDEO_CC_MVS0_FREERUN_MEM_CBCR);
    disable_cbcr(vcc, VIDEO_CC_MVS0C_CBCR);

    /* Exact SM8850 2-pipe ARES reset pulse (msm_vidc_iris4.c:955-987,
     * verified bit 2 in mainline gcc-kaanapali.c & videocc-kaanapali.c). */
    if (gcc) {
        set_bits(gcc, GCC_VIDEO_AXI1_CBCR, CBCR_ARES);
        set_bits(gcc, GCC_VIDEO_AXI0_CBCR, CBCR_ARES);
    }
    set_bits(vcc, VIDEO_CC_MVS0C_FREERUN_CBCR, CBCR_ARES);
    set_bits(vcc, VIDEO_CC_MVS0_FREERUN_CBCR, CBCR_ARES);
    vpu->delay_us(vpu->ctx, 450u);
    clr_bits(vcc, VIDEO_CC_MVS0_FREERUN_CBCR, CBCR_ARES);
    clr_bits(vcc, VIDEO_CC_MVS0C_FREERUN_CBCR, CBCR_ARES);
    if (gcc) {
        clr_bits(gcc, GCC_VIDEO_AXI0_CBCR, CBCR_ARES);
        clr_bits(gcc, GCC_VIDEO_AXI1_CBCR, CBCR_ARES);
    }
}
