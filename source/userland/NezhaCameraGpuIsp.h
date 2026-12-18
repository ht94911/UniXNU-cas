/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_GPU_ISP_H
#define NEZHA_CAMERA_GPU_ISP_H

#include "NezhaCameraPreview.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Shared GPU ISP parameter block passed to Metal compute shader (buffer 1). */
struct NezhaGpuIspParams {
    uint32_t raw_width;
    uint32_t raw_height;
    uint32_t raw_stride;
    uint32_t bayer;          /* 0=RGGB, 1=GRBG, 2=GBRG, 3=BGGR */
    uint32_t black;          /* 64 */
    uint32_t out_width;
    uint32_t out_height;
    uint32_t y_stride;
    uint32_t uv_stride;
    uint32_t uv_offset;      /* byte offset of UV plane in output buffer */
    uint32_t crop_x0;        /* Bayer cell crop origin X */
    uint32_t crop_y0;        /* Bayer cell crop origin Y */
    uint32_t crop_w;         /* Bayer cell crop width */
    uint32_t crop_h;         /* Bayer cell crop height */
    uint32_t flags;          /* bit0=video_range, bit1=turned, bit2=lsc_on, bit3=still_demosaic */
    uint32_t pad0;
    float    gain[4];        /* wb[0..2] * digital * 4.0f (scaled to LUT_WHITE=3836), [3]=0 */
    float    ccm[12];        /* 3 rows of 4 floats (xyz = row, w = 0) */
};

enum {
    NEZHA_GPU_ISP_FLAG_VIDEO_RANGE = 1u << 0,
    NEZHA_GPU_ISP_FLAG_TURNED      = 1u << 1,
    NEZHA_GPU_ISP_FLAG_LSC_ON      = 1u << 2,
    NEZHA_GPU_ISP_FLAG_STILL       = 1u << 3,
};

/* Pack exact crop/color parameters matching camera_isp.c (host-testable). */
bool nezha_camera_gpu_isp_pack_params(const struct NezhaCameraPreview *preview,
    const struct NezhaCameraPreviewFrame *frame,
    const struct NezhaCameraPreviewOutput *output,
    bool still,
    struct NezhaGpuIspParams *out_params);

/* Run Adreno 840 Metal Compute ISP directly from zero-copy RAW10 buffer into
 * output NV12 planes (420v or 420f). Returns true if GPU rendered the frame;
 * returns false cleanly if Metal is unavailable or disabled so caller falls
 * back seamlessly to CPU camera_isp.c. */
bool nezha_camera_gpu_isp_render_nv12(const struct NezhaCameraPreview *preview,
    const struct NezhaCameraPreviewFrame *frame,
    const uint8_t *raw,
    size_t raw_bytes,
    const struct NezhaCameraPreviewOutput *output,
    bool still);

/* Notify GPU ISP when kernel zero-copy ring mappings are created/torn down so
 * MTLBuffers wrapping those page-aligned WC slots can be cached across frames. */
void nezha_camera_gpu_isp_register_ring_slot(unsigned slot_index, const void *base, size_t bytes);
void nezha_camera_gpu_isp_clear_ring_slots(void);

#ifdef __cplusplus
}
#endif
#endif
