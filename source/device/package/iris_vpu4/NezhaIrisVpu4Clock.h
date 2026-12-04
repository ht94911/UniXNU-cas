/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8850 (Kaanapali) video_cc@0x020f0000 + GCC video clock & GDSC controller for Iris VPU 4.0. */
#ifndef NEZHA_IRIS_VPU4_CLOCK_H
#define NEZHA_IRIS_VPU4_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t offset);
    void (*write32)(void *ctx, uint32_t offset, uint32_t value);
    void (*delay_us)(void *ctx, uint32_t us);
} NezhaIrisMmioIo;

int nezha_iris_videocc_init_static(const NezhaIrisMmioIo *vcc);
int nezha_iris_videocc_power_on_controller(const NezhaIrisMmioIo *gcc, const NezhaIrisMmioIo *vcc);
int nezha_iris_videocc_power_on_hardware(const NezhaIrisMmioIo *gcc, const NezhaIrisMmioIo *vcc, uint32_t efuse);
int nezha_iris_videocc_set_hwmode(const NezhaIrisMmioIo *vcc, bool hw_mode, uint32_t efuse);

/* Apply SM8850 canoe_reg_preset_table (15 QoS/wrapper registers) to VPU MMIO (0x02000000). */
void nezha_iris_apply_vpu_presets(const NezhaIrisMmioIo *vpu);

/* Program Iris VPU 4.0 UC_REGION / QTBL / SFR / CTRL_INIT and poll CTRL_STATUS.
 * Exact sequence verified against __boot_firmware_iris4 in SM8850 msm_video.ko. */
int nezha_iris_boot_firmware_regs(const NezhaIrisMmioIo *vpu,
                                  uint32_t uc_region_iova, uint32_t uc_region_size,
                                  uint32_t qtbl_iova, uint32_t sfr_iova,
                                  uint32_t *out_ctrl_status);

#ifdef __cplusplus
}
#endif
#endif
