/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef NEZHA_IRIS_VPU4_CLOCK_H
#define NEZHA_IRIS_VPU4_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void     *ctx;
    uint32_t (*read32)(void *ctx, uint32_t offset);
    void     (*write32)(void *ctx, uint32_t offset, uint32_t val);
    void     (*delay_us)(void *ctx, uint32_t us);
} NezhaIrisMmioIo;

extern uint32_t g_nezha_iris_clk_step;
extern uint32_t g_nezha_iris_clk_reg;
extern uint32_t g_nezha_iris_clk_val;

/* Enable GCC AHB/XO + video_cc critical CBCRs, lock 4 Taycan Eko-T PLLs, set nominal RCG2s */
int nezha_iris_videocc_init_static(const NezhaIrisMmioIo *gcc, const NezhaIrisMmioIo *vcc);
/* Power on IRIS-CTL (MVS0C) GDSC + AXI1 + MVS0C clocks */
int nezha_iris_videocc_power_on_controller(const NezhaIrisMmioIo *gcc, const NezhaIrisMmioIo *vcc);
/* Power on VCODEC (MVS0) + VPP0/1 + APV (MVS0A) GDSCs & clocks (respecting efuse disable mask) */
int nezha_iris_videocc_power_on_hardware(const NezhaIrisMmioIo *gcc, const NezhaIrisMmioIo *vcc, uint32_t efuse);
/* Toggle HW_CONTROL on MVS0 / VPP0 / VPP1 / MVS0A GDSCs for firmware power collapse */
int nezha_iris_videocc_set_hwmode(const NezhaIrisMmioIo *vcc, bool hw_mode, uint32_t efuse);
/* Apply 15 canoe_reg_preset_table entries to Iris VPU 4.0 MMIO */
void nezha_iris_apply_vpu_presets(const NezhaIrisMmioIo *vpu);
/* Program UC/QTBL/SFR registers, assert CTRL_INIT, poll CTRL_STATUS, unmask A2H IRQ */
int nezha_iris_boot_firmware_regs(const NezhaIrisMmioIo *vpu,
                                  uint32_t uc_region_iova, uint32_t uc_region_size,
                                  uint32_t qtbl_iova, uint32_t sfr_iova,
                                  uint32_t *out_ctrl_status);

/* Perform VPU 4.0 AHB/APV bridge sync reset + enable HW_CONTROL on GDSCs (iris_vpu4x_set_hwmode) */
int nezha_iris_vpu4_set_hwmode_ready(const NezhaIrisMmioIo *vpu, const NezhaIrisMmioIo *vcc, uint32_t efuse);
/* Power off VPU 4.0 hardware domains (APV + VCODEC + VPP0/1 LPI/NOC reset + clocks + GDSCs) */
void nezha_iris_vpu4_power_off_hardware(const NezhaIrisMmioIo *gcc, const NezhaIrisMmioIo *vcc,
                                        const NezhaIrisMmioIo *vpu, uint32_t efuse);
/* Power off VPU 4.0 controller domain (CPU NOC LPI + MVS0C clocks + GDSC) */
void nezha_iris_vpu4_power_off_controller(const NezhaIrisMmioIo *gcc, const NezhaIrisMmioIo *vcc,
                                          const NezhaIrisMmioIo *vpu);

#ifdef __cplusplus
}
#endif

#endif
