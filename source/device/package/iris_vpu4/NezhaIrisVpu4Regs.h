/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8850 (Kaanapali / Xiaomi 17 Ultra nezha) Qualcomm Iris VPU 4.0 & video_cc registers.
 * Verified against Xiaomi 17 Ultra Android DT (qcom,canoe-vidc-v2 / qcom,canoe-videocc-v2),
 * Xiaomi msm_video.ko (__boot_firmware_iris4, ubwc_config_canoe), and upstream Linux
 * drivers/clk/qcom/videocc-kaanapali.c + drivers/media/platform/qcom/iris/iris_vpu4x.c. */
#ifndef NEZHA_IRIS_VPU4_REGS_H
#define NEZHA_IRIS_VPU4_REGS_H

#include <stdint.h>

/* Physical MMIO bases on SM8850 */
#define NEZHA_IRIS_VPU_PHYS             0x02000000ULL
#define NEZHA_IRIS_VPU_SIZE             0x000F0000ULL
#define NEZHA_VIDEO_CC_PHYS             0x020F0000ULL
#define NEZHA_VIDEO_CC_SIZE             0x00010000ULL
#define NEZHA_GCC_PHYS                  0x00100000ULL

/* Firmware carveout & QTEE PAS (vpu40_2v.mbn -> vfw-4.0) */
#define NEZHA_IRIS_FW_PHYS              0x9A600000ULL
#define NEZHA_IRIS_FW_SIZE              0x00800000ULL  /* 8 MiB */
#define NEZHA_IRIS_PAS_ID               9u             /* QCOM_SCM_PAS_VIDEO_ID */
#define NEZHA_IRIS_GIC_SPI              174u           /* DT 0xae -> GIC IRQ 206 */

/* Apps SMMU Bank 11 unified non-secure video streams (count=4) */
#define NEZHA_IRIS_SMMU_BANK            11u
#define NEZHA_IRIS_SMMU_ASID            0xFE03u
#define NEZHA_IRIS_SMMU_LEDGER_RES      14u
#define NEZHA_IRIS_SMMU_SID_NONSEC_0    0x1940u
#define NEZHA_IRIS_SMMU_SID_NONSEC_1    0x1A20u
#define NEZHA_IRIS_SMMU_SID_NONSEC_2    0x1944u
#define NEZHA_IRIS_SMMU_SID_PIXEL       0x1943u
#define NEZHA_IRIS_DMA_MASK             0xDFFFFFFFULL  /* < 0xE0000000 */
#define NEZHA_IRIS_UC_REGION_SIZE       0x00300000u    /* 3 MiB (__boot_firmware_iris4) */

/* GCC video clock & reset offsets (relative to NEZHA_GCC_PHYS) */
#define GCC_VIDEO_BCR                   0x32000u
#define GCC_QMIP_VIDEO_CVP_AHB_CBCR     0x32008u
#define GCC_QMIP_VIDEO_VCODEC_AHB_CBCR  0x3200Cu
#define GCC_QMIP_VIDEO_V_CPU_AHB_CBCR   0x32010u
#define GCC_QMIP_VIDEO_CV_CPU_AHB_CBCR  0x32014u
#define GCC_VIDEO_AXI0_CBCR             0x32018u  /* BIT(0) enable, BIT(2) ARES */
#define GCC_VIDEO_AXI1_CBCR             0x3202Cu  /* BIT(0) enable, BIT(2) ARES */
#define GCC_VIDEO_XO_CBCR               0x32040u  /* BIT(2) ARES */

/* video_cc@0x020f0000 Taycan Eko-T PLLs */
#define VIDEO_CC_PLL0_OFFS              0x0000u   /* 360 MHz: L=0x12, ALPHA=0xc000 */
#define VIDEO_CC_PLL1_OFFS              0x1000u   /* 480 MHz: L=0x19, ALPHA=0x0 */
#define VIDEO_CC_PLL2_OFFS              0x2000u   /* 480 MHz: L=0x19, ALPHA=0x0 */
#define VIDEO_CC_PLL3_OFFS              0x3000u   /* 480 MHz: L=0x19, ALPHA=0x0 */

/* video_cc RCG2s */
#define VIDEO_CC_MVS0A_CMD_RCGR         0x8000u
#define VIDEO_CC_MVS0B_CMD_RCGR         0x8018u
#define VIDEO_CC_MVS0_CMD_RCGR          0x8030u
#define VIDEO_CC_MVS0C_CMD_RCGR         0x8048u
#define VIDEO_CC_AHB_CMD_RCGR           0x8060u
#define VIDEO_CC_XO_CMD_RCGR            0x8194u

/* video_cc GDSCs & CFG3 (set bits 25:21 = 0x1F before enabling!) */
#define VIDEO_CC_MVS0A_GDSCR            0x807Cu   /* APV */
#define VIDEO_CC_MVS0A_GDSC_CFG3        0x8088u
#define VIDEO_CC_MVS0_GDSCR             0x80A8u   /* VCODEC (parent: MVS0C) */
#define VIDEO_CC_MVS0_GDSC_CFG3         0x80B4u
#define VIDEO_CC_MVS0_VPP1_GDSCR        0x80F4u   /* VPP1 */
#define VIDEO_CC_MVS0_VPP1_GDSC_CFG3    0x8100u
#define VIDEO_CC_MVS0_VPP0_GDSCR        0x8120u   /* VPP0 */
#define VIDEO_CC_MVS0_VPP0_GDSC_CFG3    0x812Cu
#define VIDEO_CC_MVS0C_GDSCR            0x814Cu   /* IRIS-CTL */
#define VIDEO_CC_MVS0C_GDSC_CFG3        0x8158u
#define VIDEO_CC_SPARE1                 0x9F24u   /* set BIT(0) for clk_on sync */
#define VIDEO_CC_GDSC_ACCU_CFG_MASK     (0x1Fu << 21)

/* video_cc CBCRs */
#define VIDEO_CC_MVS0A_CBCR             0x8090u
#define VIDEO_CC_MVS0A_FREERUN_CBCR     0x80A0u
#define VIDEO_CC_MVS0B_CBCR             0x80BCu
#define VIDEO_CC_MVS0B_FREERUN_CBCR     0x80CCu
#define VIDEO_CC_MVS0_CBCR              0x80D0u
#define VIDEO_CC_MVS0_FREERUN_CBCR      0x80E0u
#define VIDEO_CC_MVS0_FREERUN_MEM_CBCR  0x80E4u
#define VIDEO_CC_MVS0_VPP1_CBCR         0x8108u
#define VIDEO_CC_MVS0_VPP1_FREERUN_CBCR 0x8118u
#define VIDEO_CC_MVS0_VPP0_CBCR         0x8134u
#define VIDEO_CC_MVS0_VPP0_FREERUN_CBCR 0x8144u
#define VIDEO_CC_MVS0C_CBCR             0x8164u
#define VIDEO_CC_MVS0C_FREERUN_CBCR     0x8174u
#define VIDEO_CC_AHB_CBCR               0x817Cu
#define VIDEO_CC_XO_CBCR                0x81ACu
#define VIDEO_CC_TS_XO_CBCR             0x81B0u
#define VIDEO_CC_MVS0_SHIFT_CBCR        0x81B4u
#define VIDEO_CC_MVS0C_SHIFT_CBCR       0x81B8u
#define VIDEO_CC_SLEEP_CBCR             0x81BCu

/* Iris VPU 4.0 MMIO registers (relative to NEZHA_IRIS_VPU_PHYS = 0x02000000) */
#define IRIS_VCODEC_SS_IDLE_STATUSN     0x000070u
#define IRIS_AON_MVP_NOC_RESET_REQ      0x01F000u
#define IRIS_AON_MVP_NOC_RESET_ACK      0x01F004u
#define IRIS_AON_MVP_NOC_RESET_SYNCRST  0x01F008u

#define IRIS_CPU_CS_A2HSOFTINTCLR       0x0A001Cu  /* BIT(0) clear Xtensa->Host IRQ */
#define IRIS_CPU_CS_CTRL_INIT           0x0A0048u  /* BIT(0) trigger FW boot */
#define IRIS_CPU_CS_CTRL_STATUS         0x0A004Cu  /* BIT(0) ready, bits[3:1] error */
#define IRIS_CPU_CS_QTBL_INFO           0x0A0050u  /* 0x1 = QTBL_ENABLE */
#define IRIS_CPU_CS_QTBL_ADDR           0x0A0054u  /* 32-bit IOVA of queue table */
#define IRIS_CPU_CS_SFR_ADDR            0x0A0060u  /* 32-bit IOVA of 4K SFR buffer */
#define IRIS_CPU_CS_UC_REGION_ADDR      0x0A0064u  /* 32-bit IOVA of UC region */
#define IRIS_CPU_CS_UC_REGION_SIZE      0x0A0068u  /* 0x300000 (3 MiB) */
#define IRIS_CPU_CS_H2XSOFTINTEN        0x0A0148u  /* BIT(0) enable Host->Xtensa IRQ */
#define IRIS_CPU_IC_SOFTINT             0x0A0150u  /* BIT(0) ring FW doorbell */
#define IRIS_CPU_CS_AHB_BRIDGE_SYNCRST  0x0A0160u
#define IRIS_CPU_CS_X2RPMH              0x0A0168u  /* write 0x0 after boot */
#define IRIS_CPU_CS_APV_BRIDGE_SYNCRST  0x0A0174u

#define IRIS_WRAPPER_EFUSE_MONITOR      0x0B0008u  /* bits 27=APV, 28=VPP1, 29=VPP0 disable */
#define IRIS_WRAPPER_INTR_STATUS        0x0B000Cu  /* BIT(2) A2H, BIT(3) WD */
#define IRIS_WRAPPER_INTR_MASK          0x0B0010u  /* clear BIT(2)|BIT(3) to unmask */
#define IRIS_WRAPPER_VPU_SPARE_0        0x0B0078u  /* write 0x1 before CTRL_INIT */
#define IRIS_WRAPPER_CORE_PWR_STATUS    0x0B0080u
#define IRIS_WRAPPER_CORE_CLK_CONFIG    0x0B0088u
#define IRIS_WRAPPER_TZ_CPU_STATUS      0x0C0010u

/* Canoe / SM8850 UBWC config (verified from Xiaomi 17 Ultra msm_video.ko ubwc_config_canoe) */
#define NEZHA_IRIS_UBWC_MAX_CHANNELS    8u
#define NEZHA_IRIS_UBWC_MAL_LENGTH      32u
#define NEZHA_IRIS_UBWC_HBB             16u
#define NEZHA_IRIS_UBWC_SWZL_LVL1       0u
#define NEZHA_IRIS_UBWC_SWZL_LVL2       1u
#define NEZHA_IRIS_UBWC_SWZL_LVL3       1u
#define NEZHA_IRIS_UBWC_BANK_SPREADING  1u


/* ---- Extended SM8850 (Canoe / Kaanapali) integration constants ---- */
#define NEZHA_IRIS_GIC_SPI          174u
#define NEZHA_IRIS_PAS_ID           9u

#define NEZHA_IRIS_SMMU_PA          0x15000000ULL
#define NEZHA_IRIS_SMMU_SIZE        0x00100000ULL
#define NEZHA_IRIS_SID_NS0          0x1940u
#define NEZHA_IRIS_SID_NS1          0x1a20u
#define NEZHA_IRIS_SID_NS2          0x1944u
#define NEZHA_IRIS_SID_NS_PXL       0x1943u

/* Non-secure IOVA layout inside cb-ns (0x25800000 + 0xda400000, < 0xE0000000) */
#define NEZHA_IRIS_IOVA_UC_REGION   0x26000000ULL  /* 3 MiB: QTBL + 3 queues + 4K SFR */
#define NEZHA_IRIS_IOVA_BITSTREAM   0x26400000ULL  /* 4 MiB: 2 x 2 MiB bitstream slots */
#define NEZHA_IRIS_BITSTREAM_SIZE   0x00400000ULL
#define NEZHA_IRIS_IOVA_INTERNAL    0x26800000ULL  /* 16 MiB: BIN/LINE/COMV/NON_COMV/PERSIST */
#define NEZHA_IRIS_INTERNAL_SIZE    0x01000000ULL
#define NEZHA_IRIS_IOVA_OUTPUT      0x28000000ULL  /* 32 MiB: NV12 DPB/output frame slots */
#define NEZHA_IRIS_OUTPUT_SIZE      0x02000000ULL

/* QTEE video CP boundaries (tz_cp_config_vpu3 / canoe_context_bank_table_v2) */
#define NEZHA_IRIS_CP_START         0x00000000u
#define NEZHA_IRIS_CP_SIZE          0x25800000u
#define NEZHA_IRIS_CP_NONPXL_START  0x01000000u
#define NEZHA_IRIS_CP_NONPXL_SIZE   0x24800000u

/* Boot/IRQ registers verified against __boot_firmware_iris4 & __interrupt_init_iris4 */
#ifndef IRIS_CPU_CS_BASE_OFFS
#define IRIS_CPU_CS_BASE_OFFS       0x000a0000u
#endif
#ifndef IRIS_WRAPPER_BASE_OFFS
#define IRIS_WRAPPER_BASE_OFFS      0x000b0000u
#endif
#define IRIS_CPU_IC_SOFTINT_REG     (IRIS_CPU_CS_BASE_OFFS + 0x00150u)
#define IRIS_CTRL_INIT_REG          (IRIS_CPU_CS_BASE_OFFS + 0x0048u)
#define IRIS_CTRL_STATUS_REG        (IRIS_CPU_CS_BASE_OFFS + 0x004cu)
#define IRIS_QTBL_INFO_REG          (IRIS_CPU_CS_BASE_OFFS + 0x0050u)
#define IRIS_QTBL_ADDR_REG          (IRIS_CPU_CS_BASE_OFFS + 0x0054u)
#define IRIS_CPU_CS_SCIACMDARG3_REG (IRIS_CPU_CS_BASE_OFFS + 0x0058u)
#define IRIS_SFR_ADDR_REG           (IRIS_CPU_CS_BASE_OFFS + 0x005cu)
#define IRIS_SFR_ADDR_V4_REG        (IRIS_CPU_CS_BASE_OFFS + 0x0060u)
#define IRIS_UC_REGION_ADDR_REG     (IRIS_CPU_CS_BASE_OFFS + 0x0064u)
#define IRIS_UC_REGION_SIZE_REG     (IRIS_CPU_CS_BASE_OFFS + 0x0068u)
#define IRIS_CPU_CS_H2XSOFTINTEN_REG (IRIS_CPU_CS_BASE_OFFS + 0x0148u)
#define IRIS_CPU_CS_X2RPMH_REG      (IRIS_CPU_CS_BASE_OFFS + 0x0168u)
#define IRIS_CPU_CS_A2HSOFTINTCLR_REG (IRIS_CPU_CS_BASE_OFFS + 0x01c4u)
#define IRIS_CTRL_ERROR_MASK        0x000000feu
#define IRIS_WRAPPER_INTR_STATUS_REG (IRIS_WRAPPER_BASE_OFFS + 0x000cu)
#define IRIS_WRAPPER_INTR_MASK_REG  (IRIS_WRAPPER_BASE_OFFS + 0x0010u)
#define IRIS_WRAPPER_INTR_CLEAR_REG (IRIS_WRAPPER_BASE_OFFS + 0x0014u)
#define IRIS_WRAPPER_VPU_SPARE0_REG (IRIS_WRAPPER_BASE_OFFS + 0x0078u)
#define IRIS_INTR_A2H_BIT           (1u << 2)
#define IRIS_INTR_A2HWD_BIT         (1u << 3)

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

/* Firmware slot header (4096 bytes) injected locally into __DATA_CONST,__neziris */
#define NEZHA_IRIS_FW_SLOT_MAGIC    0x303452495a4e534euULL  /* "NSNZIR40" */
#define NEZHA_IRIS_FW_SLOT_BYTES    2621440u                /* 2.5 MiB */
#define NEZHA_IRIS_FW_HEADER_BYTES  4096u

struct nezha_iris_fw_header {
    uint64_t magic;
    uint32_t version;
    uint32_t payload_bytes;
    uint32_t flags;
    uint32_t reserved;
    uint8_t  sha256[32];
};

#endif
