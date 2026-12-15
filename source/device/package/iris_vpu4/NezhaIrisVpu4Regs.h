/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8850 (Kaanapali / Canoe / Xiaomi 17 Ultra nezha) Qualcomm Iris VPU 4.0, video_cc,
 * Apps SMMU Bank 11 dynamic IOVA layout, and HFIv2 decode/encode wire constants.
 * Verified against Xiaomi 17 Ultra Android DT (qcom,canoe-vidc-v2 / qcom,canoe-videocc-v2),
 * Xiaomi msm_video.ko (__boot_firmware_iris4, ubwc_config_canoe), and upstream Linux
 * drivers/clk/qcom/videocc-kaanapali.c + drivers/media/platform/qcom/iris/iris_vpu4x.c. */
#ifndef NEZHA_IRIS_VPU4_REGS_H
#define NEZHA_IRIS_VPU4_REGS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Physical MMIO bases on SM8850 */
#define NEZHA_IRIS_VPU_PHYS             0x02000000ULL
#define NEZHA_IRIS_VPU_SIZE             0x000F0000ULL
#define NEZHA_VIDEO_CC_PHYS             0x020F0000ULL
#define NEZHA_VIDEO_CC_SIZE             0x00010000ULL
#define NEZHA_GCC_PHYS                  0x00100000ULL

/* Aliases matching SM8850 physical address names */
#define NEZHA_IRIS_VPU_PA               NEZHA_IRIS_VPU_PHYS
#define NEZHA_IRIS_VIDEO_CC_PA          NEZHA_VIDEO_CC_PHYS
#define NEZHA_IRIS_VIDEO_CC_SIZE        NEZHA_VIDEO_CC_SIZE
#define NEZHA_IRIS_GCC_PA               NEZHA_GCC_PHYS
#define NEZHA_IRIS_GCC_SIZE             0x001F0000ULL
#define NEZHA_IRIS_FW_CARVEOUT_PA       NEZHA_IRIS_FW_PHYS
#define NEZHA_IRIS_FW_CARVEOUT_SIZE     NEZHA_IRIS_FW_SIZE

/* Firmware carveout & QTEE PAS (vpu40_2v.mbn -> vfw-4.0, 2 VPP pipes) */
#define NEZHA_IRIS_FW_PHYS              0x9A600000ULL
#define NEZHA_IRIS_FW_SIZE              0x00800000ULL  /* 8 MiB */
#define NEZHA_IRIS_PAS_ID               9u             /* QCOM_SCM_PAS_VIDEO_ID */
#define NEZHA_IRIS_GIC_SPI              174u           /* DT 0xae -> GIC INTID 206 */
#define NEZHA_IRIS_GIC_INTID            (32u + NEZHA_IRIS_GIC_SPI) /* 206 */
#define NEZHA_IRIS_NUM_VPP_PIPES        2u             /* Kaanapali / vpu40_2v.mbn */

/* Apps SMMU Bank 11 unified non-secure video streams (count=4) */
#define NEZHA_IRIS_SMMU_PA              0x15000000ULL
#define NEZHA_IRIS_SMMU_SIZE            0x00100000ULL
#define NEZHA_IRIS_SMMU_BANK            11u
#define NEZHA_IRIS_SMMU_ASID            0xFE03u
#define NEZHA_IRIS_SMMU_LEDGER_RES      14u
#define NEZHA_IRIS_SMMU_SID_NONSEC_0    0x1940u
#define NEZHA_IRIS_SMMU_SID_NONSEC_1    0x1A20u
#define NEZHA_IRIS_SMMU_SID_NONSEC_2    0x1944u
#define NEZHA_IRIS_SMMU_SID_PIXEL       0x1943u
#define NEZHA_IRIS_SID_NS0              NEZHA_IRIS_SMMU_SID_NONSEC_0
#define NEZHA_IRIS_SID_NS1              NEZHA_IRIS_SMMU_SID_NONSEC_1
#define NEZHA_IRIS_SID_NS2              NEZHA_IRIS_SMMU_SID_NONSEC_2
#define NEZHA_IRIS_SID_NS_PXL           NEZHA_IRIS_SMMU_SID_PIXEL
#define NEZHA_IRIS_DMA_MASK             0xDFFFFFFFULL  /* < 0xE0000000 */
#define NEZHA_IRIS_UC_REGION_SIZE       0x00300000u    /* 3 MiB (__boot_firmware_iris4) */

/* Non-secure dynamic IOVA layout inside SM8850 cb-ns (0x25800000 + 0xDA400000, all < 0xE0000000):
 *   L1[0] 0x26000000..0x262FFFFF : 3 MiB UC_REGION (QTBL + 3 x 1 MiB HFI rings + 4K SFR)
 *   L1[1] 0x40000000..0x7FFFFFFF : 1 GiB dynamic multi-session internal/bitstream/DPB/enc pool (4 MiB granule)
 *   L1[2] 0x80000000..0xBFFFFFFF : up to 32 x 32 MiB zero-copy IOSurface decode-out / encode-in slots */
#define NEZHA_IRIS_IOVA_UC_REGION       0x26000000ULL
#define NEZHA_IRIS_DYN_IOVA_BASE        0x40000000ULL
#define NEZHA_IRIS_INT_IOVA_BASE        0x40000000ULL
#define NEZHA_IRIS_INT_IOVA_SIZE        0x40000000ULL  /* 1 GiB (512 L3 pages) */
#define NEZHA_IRIS_INT_GRANULE          0x00400000ULL  /* 4 MiB allocation granule */
#define NEZHA_IRIS_INT_CHUNKS           256u           /* 1 GiB / 4 MiB */
#define NEZHA_IRIS_OUT_IOVA_BASE        0x80000000ULL
#define NEZHA_IRIS_OUT_SLOT_SIZE        0x02000000ULL  /* 32 MiB per zero-copy IOSurface slot */
#define NEZHA_IRIS_OUT_SLOTS_MAX        32u            /* 32 x 32 MiB = 1 GiB (L1[2]) */
#define NEZHA_IRIS_OUT_SLOTS_FALLBACK   16u            /* Fallback if memory is tight */

/* QTEE video CP boundaries (msm_vidc_mem_protect_video_regions_v2 + canoe_context_bank_table_v2) */
#define NEZHA_IRIS_CP_V2_TYPE_NONPXL    0x00000001u
#define NEZHA_IRIS_CP_V2_TYPE_NONSEC    0x00000005u
#define NEZHA_IRIS_CP_START             0x00000000u
#define NEZHA_IRIS_CP_SIZE              0x25800000u
#define NEZHA_IRIS_CP_NONPXL_START      0x01000000u
#define NEZHA_IRIS_CP_NONPXL_SIZE       0x24800000u
#define NEZHA_IRIS_CP_NONSEC_START      0x25800000u
#define NEZHA_IRIS_CP_NONSEC_SIZE       0xDA400000u

/* GCC video clock & reset offsets (relative to NEZHA_GCC_PHYS) */
#define GCC_VIDEO_BCR                   0x32000u
#define GCC_VIDEO_AHB_CBCR              0x32004u
#define GCC_QMIP_VIDEO_CVP_AHB_CBCR     0x32008u
#define GCC_QMIP_VIDEO_VCODEC_AHB_CBCR  0x3200Cu
#define GCC_QMIP_VIDEO_V_CPU_AHB_CBCR   0x32010u
#define GCC_QMIP_VIDEO_CV_CPU_AHB_CBCR  0x32014u
#define GCC_VIDEO_AXI0_CBCR             0x32018u
#define GCC_VIDEO_AXI1_CBCR             0x3202Cu
#define GCC_VIDEO_XO_CBCR               0x32040u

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
#define IRIS_CPU_CS_BASE_OFFS           0x000A0000u
#define IRIS_WRAPPER_BASE_OFFS          0x000B0000u
#define IRIS_WRAPPER_TZ_BASE_OFFS       0x000C0000u
#define IRIS_AON_BASE_OFFS              0x000E0000u

#define IRIS_VCODEC_SS_IDLE_STATUSN     0x000070u
#define IRIS_NOC_ERL_ERRVLD_LOW         0x01A010u  /* NOC_ERL_ERRORLOGGER_MAIN_ERRORLOGGER_ERRVLD_LOW */
#define IRIS_NOC_ERL_ERRLOG0_LOW        0x01A020u
#define IRIS_NOC_ERL_ERRLOG0_HIGH       0x01A024u
#define IRIS_NOC_ERL_ERRLOG1_LOW        0x01A028u
#define IRIS_NOC_ERL_ERRLOG1_HIGH       0x01A02Cu
#define IRIS_NOC_ERL_ERRLOG2_LOW        0x01A030u
#define IRIS_NOC_ERL_ERRLOG2_HIGH       0x01A034u
#define IRIS_NOC_ERL_ERRLOG3_LOW        0x01A038u
#define IRIS_NOC_ERL_ERRLOG3_HIGH       0x01A03Cu
#define IRIS_AON_MVP_NOC_RESET_REQ      0x01F000u
#define IRIS_AON_MVP_NOC_RESET_ACK      0x01F004u
#define IRIS_AON_MVP_NOC_RESET_SYNCRST  0x01F008u

#define IRIS_CPU_CS_A2HSOFTINTCLR       0x0A001Cu  /* BIT(0) clear Xtensa->Host IRQ */
#define IRIS_CPU_CS_CTRL_INIT           0x0A0048u  /* BIT(0) trigger FW boot */
#define IRIS_CPU_CS_CTRL_STATUS         0x0A004Cu  /* BIT(0) ready, bits[3:1] error */
#define IRIS_CPU_CS_QTBL_INFO           0x0A0050u  /* 0x1 = QTBL_ENABLE */
#define IRIS_CPU_CS_QTBL_ADDR           0x0A0054u  /* 32-bit IOVA of queue table */
#define IRIS_CPU_CS_SCIACMDARG3_REG     0x0A0058u
#define IRIS_SFR_ADDR_REG               0x0A005Cu  /* HFI_SFR_ADDR_IRIS4 (SCIBCMD): write sfr_iova | VIDEO_ARCH_LX(1) */
#define IRIS_CPU_CS_SFR_ADDR            IRIS_SFR_ADDR_REG
#define IRIS_SFR_ADDR_V4_REG            IRIS_SFR_ADDR_REG
#define IRIS_CPU_CS_MMAP_ADDR           0x0A0060u  /* HFI_MMAP_ADDR_IRIS4 (SCIBCMDARG0): leave 0 unless MMAP buf allocated */
#define IRIS_CPU_CS_UC_REGION_ADDR      0x0A0064u  /* 32-bit IOVA of UC region */
#define IRIS_CPU_CS_UC_REGION_SIZE      0x0A0068u  /* 0x300000 (3 MiB) */
#define IRIS_CPU_CS_H2XSOFTINTEN        0x0A0148u  /* BIT(0) enable Host->Xtensa IRQ */
#define IRIS_CPU_IC_SOFTINT             0x0A0150u  /* BIT(0) ring FW doorbell */
#define IRIS_CPU_CS_AHB_BRIDGE_SYNCRST  0x0A0160u
#define IRIS_CPU_CS_X2RPMH              0x0A0168u  /* 0x0 on boot; 0x3 on PC */
#define IRIS_CPU_CS_APV_BRIDGE_SYNCRST  0x0A0174u

#define IRIS_WRAPPER_EFUSE_MONITOR      0x0B0008u  /* bits 27=APV, 28=VPP1, 29=VPP0 disable */
#define IRIS_WRAPPER_INTR_STATUS        0x0B000Cu  /* BIT(2) A2H, BIT(3) WD */
#define IRIS_WRAPPER_INTR_MASK          0x0B0010u  /* clear BIT(2)|BIT(3) to unmask */
#define IRIS_WRAPPER_INTR_CLEAR         0x0B0014u
#define IRIS_WRAPPER_DBG_BRIDGE_LPI_CTL 0x0B0054u
#define IRIS_WRAPPER_DBG_BRIDGE_LPI_ST  0x0B0058u
#define IRIS_WRAPPER_CPU_NOC_LPI_CTL    0x0B005Cu
#define IRIS_WRAPPER_CPU_NOC_LPI_ST     0x0B0060u
#define IRIS_WRAPPER_VPU_SPARE_0        0x0B0078u  /* write 0x1 before CTRL_INIT */
#define IRIS_WRAPPER_CORE_PWR_STATUS    0x0B0080u  /* BIT(1) CORE_PWR_ON */
#define IRIS_WRAPPER_CORE_CLK_CONFIG    0x0B0088u  /* BIT(0) CORE_CLK_HALT, BIT(1) APV_CLK_HALT */
#define IRIS_WRAPPER_TZ_CPU_STATUS      0x0C0010u  /* BIT(0) CPU_WFI */
#define IRIS_WRAPPER_TZ_CTL_AXI_CLK_CFG 0x0C0014u
#define IRIS_WRAPPER_TZ_QNS4PDXFIFO_RST 0x0C0018u
#define IRIS_AON_MVP_NOC_LPI_CONTROL    0x0E0000u  /* Verified from Linux iris_vpu_register_defines.h */
#define IRIS_AON_MVP_NOC_LPI_STATUS     0x0E0004u
#define IRIS_AON_MVP_NOC_ARCG_CONTROL   0x0E0010u  /* AON_WRAPPER_MVP_NOC_ARCG_CONTROL_IRIS4 */
#define IRIS_AON_MVP_CTL_NOC_LPI_CTL    0x0E002Cu  /* AON_WRAPPER_MVP_VIDEO_CTL_NOC_LPI_CONTROL */
#define IRIS_AON_MVP_CTL_NOC_LPI_ST     0x0E0030u  /* AON_WRAPPER_MVP_VIDEO_CTL_NOC_LPI_STATUS */

/* VPU 4.0 power-collapse bitmasks (Linux iris_vpu4x.c) */
#define IRIS_VPU4_MVP_NOC_RESET_MASK    0x00070103u
#define IRIS_VPU4_APV_NOC_RESET_MASK    0x00080200u
#define IRIS_VPU4_IDLE_BITS             0x00007103u
#define IRIS_VPU4_CORE_PWR_ON           (1u << 1)
#define IRIS_VPU4_CORE_CLK_HALT         (1u << 0)
#define IRIS_VPU4_APV_CLK_HALT          (1u << 1)
#define IRIS_VPU4_EFUSE_DISABLE_APV     (1u << 27)
#define IRIS_VPU4_EFUSE_DISABLE_VPP1    (1u << 28)
#define IRIS_VPU4_EFUSE_DISABLE_VPP0    (1u << 29)
#define IRIS_BRIDGE_SW_RESET            (1u << 0)
#define IRIS_BRIDGE_HW_RESET_DISABLE    (1u << 1)
#define IRIS_LPI_REQ_POWER_DOWN_PREP    (1u << 0)
#define IRIS_LPI_STATUS_DONE            (1u << 0)
#define IRIS_LPI_STATUS_DENY            (1u << 1)
#define IRIS_LPI_STATUS_ACTIVE          (1u << 2)
#define IRIS_INTR_A2H_BIT               (1u << 2)
#define IRIS_INTR_A2HWD_BIT             (1u << 3)
#define IRIS_CTRL_ERROR_MASK            0x000000FEu
#define IRIS_CTRL_STATUS_PC_READY       0x00000100u
#define IRIS_CTRL_INIT_IDLE_MSG_MASK    0x40000000u

/* Compatibility aliases */
#define IRIS_CPU_IC_SOFTINT_REG         IRIS_CPU_IC_SOFTINT
#define IRIS_CTRL_INIT_REG              IRIS_CPU_CS_CTRL_INIT
#define IRIS_CTRL_STATUS_REG            IRIS_CPU_CS_CTRL_STATUS
#define IRIS_QTBL_INFO_REG              IRIS_CPU_CS_QTBL_INFO
#define IRIS_QTBL_ADDR_REG              IRIS_CPU_CS_QTBL_ADDR
#define IRIS_UC_REGION_ADDR_REG         IRIS_CPU_CS_UC_REGION_ADDR
#define IRIS_UC_REGION_SIZE_REG         IRIS_CPU_CS_UC_REGION_SIZE
#define IRIS_CPU_CS_H2XSOFTINTEN_REG    IRIS_CPU_CS_H2XSOFTINTEN
#define IRIS_CPU_CS_X2RPMH_REG          IRIS_CPU_CS_X2RPMH
#define IRIS_CPU_CS_A2HSOFTINTCLR_REG   IRIS_CPU_CS_A2HSOFTINTCLR
#define IRIS_WRAPPER_INTR_STATUS_REG    IRIS_WRAPPER_INTR_STATUS
#define IRIS_WRAPPER_INTR_MASK_REG      IRIS_WRAPPER_INTR_MASK
#define IRIS_WRAPPER_INTR_CLEAR_REG     IRIS_WRAPPER_INTR_CLEAR
#define IRIS_WRAPPER_VPU_SPARE0_REG     IRIS_WRAPPER_VPU_SPARE_0

/* Canoe / SM8850 UBWC config (verified from Xiaomi 17 Ultra msm_video.ko ubwc_config_canoe) */
#define NEZHA_IRIS_UBWC_MAX_CHANNELS    8u
#define NEZHA_IRIS_UBWC_MAL_LENGTH      32u
#define NEZHA_IRIS_UBWC_HBB             16u
#define NEZHA_IRIS_UBWC_SWZL_LVL1       0u
#define NEZHA_IRIS_UBWC_SWZL_LVL2       1u
#define NEZHA_IRIS_UBWC_SWZL_LVL3       1u
#define NEZHA_IRIS_UBWC_BANK_SPREADING  1u

/* Firmware slot header (4096 bytes) injected locally into __DATA_CONST,__neziris */
#define NEZHA_IRIS_FW_SLOT_MAGIC        0x303452495a4e534eULL  /* "NSNZIR40" */
#define NEZHA_IRIS_FW_SLOT_BYTES        2621440u               /* 2.5 MiB */
#define NEZHA_IRIS_FW_HEADER_BYTES      4096u

struct nezha_iris_fw_header {
    uint64_t magic;
    uint32_t version;
    uint32_t payload_bytes;
    uint32_t flags;
    uint32_t reserved;
    uint8_t  sha256[32];
};

/* ---------- SM8850 3 MiB UC_REGION Layout (fits strictly inside IRIS_CPU_CS_UC_REGION_SIZE = 0x300000) ---------- */
#define NEZHA_IRIS_IOVA_MIN             0x25800000ULL
#define NEZHA_IRIS_IOVA_MAX             0xE0000000ULL
#define IRIS_VIDEO_ARCH_LX              1u
#define NEZHA_IRIS_QTBL_BYTES           (456u + 3u * 0x00080000u)
#define NEZHA_IRIS_SFR_OFFSET           0x002FF000u  /* Last 4 KiB inside 3 MiB UC_REGION */
#define NEZHA_IRIS_SFR_BYTES            0x00001000u
#define NEZHA_IRIS_UC_ALLOC_BYTES       NEZHA_IRIS_UC_REGION_SIZE

#define IRIS_HFI_NUM_QUEUES         3u
#define IRIS_HFI_Q_CMD              0u
#define IRIS_HFI_Q_MSG              1u
#define IRIS_HFI_Q_DBG              2u
#define IRIS_HFI_QUEUE_BYTES        0x00080000u  /* 512 KiB per ring; 3 rings + QTBL + SFR fit strictly inside SM8850 3 MiB UC_REGION */
#define IRIS_HFI_QUEUE_DWORDS       (IRIS_HFI_QUEUE_BYTES / 4u)
#define IRIS_HFI_QHDR_TYPE_DFLT     0x0101u
#define IRIS_HFI_CORE_PKT_MAX       4096u

/* HFI Gen2 command & property IDs (verified from Linux iris_hfi_gen2_defines.h) */
#define IRIS_HFI_CMD_BEGIN          0x01000000u
#define IRIS_HFI_CMD_INIT           0x01000001u
#define IRIS_HFI_CMD_POWER_COLLAPSE 0x01000002u
#define IRIS_HFI_CMD_OPEN           0x01000003u
#define IRIS_HFI_CMD_CLOSE          0x01000004u
#define IRIS_HFI_CMD_START          0x01000005u
#define IRIS_HFI_CMD_STOP           0x01000006u
#define IRIS_HFI_CMD_DRAIN          0x01000007u
#define IRIS_HFI_CMD_RESUME         0x01000008u
#define IRIS_HFI_CMD_BUFFER         0x01000009u
#define IRIS_HFI_CMD_SUBSCRIBE_MODE 0x0100000bu
#define IRIS_HFI_CMD_SETTINGS_CHANGE 0x0100000cu
#define IRIS_HFI_CMD_PAUSE          0x01000011u
#define IRIS_HFI_CMD_END            0x01ffffffu

#define IRIS_HFI_PROP_BEGIN         0x03000000u
#define IRIS_HFI_PROP_IMAGE_VERSION 0x03000001u
#define IRIS_HFI_PROP_INTRA_PC      0x03000002u
#define IRIS_HFI_PROP_UBWC_CHANNELS 0x03000003u
#define IRIS_HFI_PROP_UBWC_MAL      0x03000004u
#define IRIS_HFI_PROP_UBWC_HBB      0x03000005u
#define IRIS_HFI_PROP_UBWC_SWZL_L1  0x03000006u
#define IRIS_HFI_PROP_UBWC_SWZL_L2  0x03000007u
#define IRIS_HFI_PROP_UBWC_SWZL_L3  0x03000008u
#define IRIS_HFI_PROP_UBWC_SPREAD   0x03000009u
#define IRIS_HFI_PROP_DEBUG_CONFIG  0x0300000au
#define IRIS_HFI_PROP_DEBUG_LOG_LEVEL 0x0300000bu
/* Verified live on SM8850 vpu40_2v.mbn: 0x1=VFW_L, 0x2=VFW_M, 0x4=VFW_H, 0x8=VFW_E, 0x10=VFW_F */
#define IRIS_HFI_DEBUG_LOG_LOW      0x00000001u
#define IRIS_HFI_DEBUG_LOG_MEDIUM   0x00000002u
#define IRIS_HFI_DEBUG_LOG_HIGH     0x00000004u
#define IRIS_HFI_DEBUG_LOG_ERROR    0x00000008u
#define IRIS_HFI_DEBUG_LOG_FATAL    0x00000010u
#define IRIS_HFI_DEBUG_LOG_PERF     0x00000020u

/* Session properties (iris_hfi_gen2_defines.h) */
#define IRIS_HFI_PROP_CODEC               0x03000100u
#define IRIS_HFI_PROP_COLOR_FORMAT        0x03000101u
#define IRIS_HFI_PROP_BITSTREAM_RES       0x03000103u
#define IRIS_HFI_PROP_LINEAR_STRIDE_SCAN  0x03000104u
#define IRIS_HFI_PROP_CROP_OFFSETS        0x03000105u
#define IRIS_HFI_PROP_PROFILE             0x03000107u
#define IRIS_HFI_PROP_LEVEL               0x03000108u
#define IRIS_HFI_PROP_TIER                0x03000109u
#define IRIS_HFI_PROP_STAGE               0x0300010au
#define IRIS_HFI_PROP_PIPE                0x0300010bu
#define IRIS_HFI_PROP_FRAME_RATE          0x0300010cu
#define IRIS_HFI_PROP_BIT_DEPTH           0x0300010fu
#define IRIS_HFI_PROP_CODED_FRAMES        0x03000120u
#define IRIS_HFI_PROP_CABAC_SESSION       0x03000121u
#define IRIS_HFI_PROP_BUF_HOST_MAX_COUNT  0x03000123u
#define IRIS_HFI_PROP_BUF_FW_MIN_OUT_CNT  0x03000124u
#define IRIS_HFI_PROP_PIC_ORDER_CNT_TYPE  0x03000128u
#define IRIS_HFI_PROP_RATE_CONTROL        0x0300012au
#define IRIS_HFI_PROP_TIME_DELTA_RC       0x0300012bu
#define IRIS_HFI_PROP_CONTENT_ADAPTIVE_CODING 0x0300012cu
#define IRIS_HFI_PROP_BITRATE_BOOST       0x0300012du
#define IRIS_HFI_PROP_QP_PACKED           0x0300012eu
#define IRIS_HFI_PROP_MIN_QP_PACKED       0x0300012fu
#define IRIS_HFI_PROP_MAX_QP_PACKED       0x03000130u
#define IRIS_HFI_PROP_TOTAL_BITRATE       0x0300013bu
#define IRIS_HFI_PROP_REQ_SYNC_FRAME      0x03000145u
#define IRIS_HFI_PROP_MAX_GOP_FRAMES      0x03000146u
#define IRIS_HFI_PROP_MAX_B_FRAMES        0x03000147u
#define IRIS_HFI_PROP_SEQ_HEADER_MODE     0x03000149u
#define IRIS_HFI_PROP_SIGNAL_COLOR_INFO   0x03000155u
#define IRIS_HFI_PROP_DECODE_ORDER_OUTPUT 0x0300015bu
#define IRIS_HFI_PROP_PICTURE_TYPE        0x03000162u
#define IRIS_HFI_PROP_DEC_DEFAULT_HEADER  0x03000168u
#define IRIS_HFI_PROP_DEC_START_RAP       0x03000169u
#define IRIS_HFI_PROP_NO_OUTPUT           0x0300016au
#define IRIS_HFI_PROP_WORST_COMP_RATIO    0x03000174u
#define IRIS_HFI_PROP_WORST_COMPLEXITY    0x03000175u
#define IRIS_HFI_PROP_VBV_DELAY           0x03000176u
#define IRIS_HFI_PROP_RAW_RESOLUTION      0x03000178u
#define IRIS_HFI_PROP_TOTAL_PEAK_BITRATE  0x0300017cu
#define IRIS_HFI_PROP_MAINTAIN_MIN_QUALITY 0x0300017du
#define IRIS_HFI_PROP_AV1_FILM_GRAIN      0x03000180u
#define IRIS_HFI_PROP_AV1_SUPER_BLOCK     0x03000181u
#define IRIS_HFI_PROP_AV1_OP_POINT        0x03000182u
#define IRIS_HFI_PROP_OPB_ENABLE          0x03000184u
#define IRIS_HFI_PROP_AV1_TILE_ROWS_COLS  0x03000187u
#define IRIS_HFI_PROP_AV1_DRAP_CONFIG     0x03000189u
#define IRIS_HFI_PROP_UBWC_STRIDE_SCAN    0x03000190u
#define IRIS_HFI_PROP_COMV_BUFFER_COUNT   0x03000193u
#define IRIS_HFI_PROP_AV1_UNIFORM_TILES   0x03000197u
#define IRIS_HFI_PROP_END                 0x03ffffffu

#define IRIS_HFI_SESS_ERR_BEGIN     0x04000000u
#define IRIS_HFI_SESS_ERR_END       0x04ffffffu

#define IRIS_HFI_SYS_ERROR_BASE     0x05000000u
#define IRIS_HFI_SYS_ERROR_WD       0x05000001u
#define IRIS_HFI_SYS_ERROR_END      0x05ffffffu

#define IRIS_HFI_INFO_BEGIN         0x06000000u
#define IRIS_HFI_INFO_DATA_CORRUPT  0x06000002u
#define IRIS_HFI_INFO_BUF_OVERFLOW  0x06000004u
#define IRIS_HFI_INFO_DRAIN_LAST    0x06000006u
#define IRIS_HFI_INFO_PSC_LAST      0x06000007u
#define IRIS_HFI_INFO_END           0x06ffffffu

/* Subscribe modes, codec enums, color formats, bit depths */
#define IRIS_HFI_MODE_PSC           0x00000001u
#define IRIS_HFI_MODE_PROPERTY      0x00000002u
#define IRIS_HFI_CODEC_DEC_AVC      1u
#define IRIS_HFI_CODEC_ENC_AVC      2u
#define IRIS_HFI_CODEC_DEC_HEVC     3u
#define IRIS_HFI_CODEC_ENC_HEVC     4u
#define IRIS_HFI_CODEC_DEC_VP9      5u
#define IRIS_HFI_CODEC_DEC_AV1      7u
#define IRIS_HFI_COLOR_FMT_NV12     1u
#define IRIS_HFI_COLOR_FMT_NV12_UBWC 2u
#define IRIS_HFI_COLOR_FMT_P010     3u
#define IRIS_HFI_COLOR_FMT_TP10_UBWC 4u
#define IRIS_HFI_BIT_DEPTH_8        0x00080008u
#define IRIS_HFI_BIT_DEPTH_10       0x000a000au
#define IRIS_HFI_CODED_PROGRESSIVE  0x00000001u

/* HFI buffer types */
#define IRIS_HFI_BUF_BITSTREAM      0x01u
#define IRIS_HFI_BUF_RAW            0x02u
#define IRIS_HFI_BUF_PARTIAL        0x05u
#define IRIS_HFI_BUF_DPB            0x06u
#define IRIS_HFI_BUF_BIN            0x07u
#define IRIS_HFI_BUF_LINE           0x08u
#define IRIS_HFI_BUF_ARP            0x09u
#define IRIS_HFI_BUF_COMV           0x0au
#define IRIS_HFI_BUF_NON_COMV       0x0bu
#define IRIS_HFI_BUF_PERSIST        0x0cu
#define IRIS_HFI_BUF_VPSS           0x0du

/* HFI buffer flags */
#define IRIS_HFI_BUF_HOST_RELEASE       0x00000001u
#define IRIS_HFI_BUF_HOST_CODEC_CONFIG  0x00000100u
#define IRIS_HFI_BUF_HOST_CB_NON_SECURE       0x00000200u
#define IRIS_HFI_BUF_HOST_CB_NON_SECURE_PIXEL 0x00002000u
#define IRIS_HFI_BUF_FW_RELEASE_DONE    0x00000001u
#define IRIS_HFI_BUF_FW_LAST            0x10000000u
#define IRIS_HFI_BUF_FW_PSC_LAST        0x20000000u

/* HFI packet flags (iris_hfi_common.h / iris_hfi_gen2_defines.h) */
#define IRIS_HFI_HOST_INTR_REQ      0x00000001u
#define IRIS_HFI_HOST_RESP_REQ      0x00000002u
#define IRIS_HFI_HOST_NON_DISC      0x00000004u
#define IRIS_HFI_HOST_GET_PROP      0x00000008u

#define IRIS_HFI_FW_SUCCESS         0x00000001u
#define IRIS_HFI_FW_INFO            0x00000002u
#define IRIS_HFI_FW_SESS_ERROR      0x00000004u
#define IRIS_HFI_FW_SYS_ERROR       0x00000008u

/* HFI payload types (iris_hfi_common.h) */
#define IRIS_HFI_PAYLOAD_NONE       0x00u
#define IRIS_HFI_PAYLOAD_U32        0x01u
#define IRIS_HFI_PAYLOAD_U64        0x03u
#define IRIS_HFI_PAYLOAD_STRUCTURE  0x05u
#define IRIS_HFI_PAYLOAD_BLOB       0x06u
#define IRIS_HFI_PAYLOAD_STRING     0x07u
#define IRIS_HFI_PAYLOAD_Q16        0x08u
#define IRIS_HFI_PAYLOAD_U32_ENUM   0x09u
#define IRIS_HFI_PAYLOAD_32_PACKED  0x0au
#define IRIS_HFI_PAYLOAD_U32_ARRAY  0x0bu
#define IRIS_HFI_PAYLOAD_64_PACKED  0x0du

/* HFI port IDs */
#define IRIS_HFI_PORT_NONE          0u
#define IRIS_HFI_PORT_BITSTREAM     1u
#define IRIS_HFI_PORT_RAW           2u

typedef struct IrisHfiQueueHeader {
    uint32_t status;
    uint32_t start_addr;
    uint16_t queue_type;
    uint16_t header_type;
    uint32_t q_size;
    uint32_t pkt_size;
    uint32_t pkt_drop_cnt;
    uint32_t rx_wm;
    uint32_t tx_wm;
    uint32_t rx_req;
    uint32_t tx_req;
    uint32_t rx_irq_status;
    uint32_t tx_irq_status;
    uint32_t read_idx;
    uint32_t write_idx;
} IrisHfiQueueHeader;

typedef struct IrisHfiQueueTableHeader {
    uint32_t version;
    uint32_t size;
    uint32_t qhdr0_offset;
    uint32_t qhdr_size;
    uint32_t num_q;
    uint32_t num_active_q;
    uint64_t device_addr;
    char     name[256];
    IrisHfiQueueHeader q_hdr[IRIS_HFI_NUM_QUEUES];
} IrisHfiQueueTableHeader;

typedef struct IrisHfiHeader {
    uint32_t size;
    uint32_t session_id;
    uint32_t header_id;
    uint32_t reserved[4];
    uint32_t num_packets;
} IrisHfiHeader;

typedef struct IrisHfiPacket {
    uint32_t size;
    uint32_t type;
    uint32_t flags;
    uint32_t payload_info;
    uint32_t port;
    uint32_t packet_id;
    uint32_t reserved[2];
} IrisHfiPacket;

typedef struct IrisHfiDebugHeader {
    uint32_t size;
    uint32_t debug_level;
    uint32_t reserved[2];
} IrisHfiDebugHeader;

typedef struct IrisHfiBuffer {
    uint32_t type;
    uint32_t index;
    uint64_t base_address;
    uint32_t addr_offset;
    uint32_t buffer_size;
    uint32_t data_offset;
    uint32_t data_size;
    uint64_t timestamp;
    uint32_t flags;
    uint32_t reserved[5];
} IrisHfiBuffer;

#ifdef __cplusplus
static_assert(sizeof(IrisHfiQueueHeader) == 56u, "IrisHfiQueueHeader must be 56 bytes");
static_assert(sizeof(IrisHfiQueueTableHeader) == 456u, "IrisHfiQueueTableHeader must be 456 bytes");
static_assert(sizeof(IrisHfiHeader) == 32u, "IrisHfiHeader must be 32 bytes");
static_assert(sizeof(IrisHfiPacket) == 32u, "IrisHfiPacket must be 32 bytes");
static_assert(sizeof(IrisHfiDebugHeader) == 16u, "IrisHfiDebugHeader must be 16 bytes");
static_assert(sizeof(IrisHfiBuffer) == 64u, "IrisHfiBuffer must be 64 bytes");
static_assert(NEZHA_IRIS_OUT_SLOT_SIZE >= (24ULL << 20), "OUT_SLOT_SIZE must fit 4K P010 (23.9 MiB)");
static_assert(NEZHA_IRIS_INT_IOVA_BASE + NEZHA_IRIS_INT_IOVA_SIZE == NEZHA_IRIS_OUT_IOVA_BASE,
              "Dynamic INT and OUT IOVA arenas must be contiguous");
static_assert(NEZHA_IRIS_OUT_IOVA_BASE + (uint64_t)NEZHA_IRIS_OUT_SLOTS_MAX * NEZHA_IRIS_OUT_SLOT_SIZE <= NEZHA_IRIS_IOVA_MAX,
              "Dynamic OUT IOVA arena must stay within NEZHA_IRIS_IOVA_MAX");
#else
_Static_assert(sizeof(IrisHfiQueueHeader) == 56u, "IrisHfiQueueHeader must be 56 bytes");
_Static_assert(sizeof(IrisHfiQueueTableHeader) == 456u, "IrisHfiQueueTableHeader must be 456 bytes");
_Static_assert(sizeof(IrisHfiHeader) == 32u, "IrisHfiHeader must be 32 bytes");
_Static_assert(sizeof(IrisHfiPacket) == 32u, "IrisHfiPacket must be 32 bytes");
_Static_assert(sizeof(IrisHfiDebugHeader) == 16u, "IrisHfiDebugHeader must be 16 bytes");
_Static_assert(sizeof(IrisHfiBuffer) == 64u, "IrisHfiBuffer must be 64 bytes");
_Static_assert(NEZHA_IRIS_OUT_SLOT_SIZE >= (24ULL << 20), "OUT_SLOT_SIZE must fit 4K P010 (23.9 MiB)");
_Static_assert(NEZHA_IRIS_INT_IOVA_BASE + NEZHA_IRIS_INT_IOVA_SIZE == NEZHA_IRIS_OUT_IOVA_BASE,
               "Dynamic INT and OUT IOVA arenas must be contiguous");
_Static_assert(NEZHA_IRIS_OUT_IOVA_BASE + (uint64_t)NEZHA_IRIS_OUT_SLOTS_MAX * NEZHA_IRIS_OUT_SLOT_SIZE <= NEZHA_IRIS_IOVA_MAX,
               "Dynamic OUT IOVA arena must stay within NEZHA_IRIS_IOVA_MAX");
#endif

#ifdef __cplusplus
}
#endif

#endif /* NEZHA_IRIS_VPU4_REGS_H */
