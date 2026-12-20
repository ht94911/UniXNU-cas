/* SPDX-License-Identifier: MIT
 * Host / Metal ABI. Based on the approach in ios-hyper 7c86b4b gpu_isp.h.
 * No host pointers, bools, host-sized types or vector alignment. */
#ifndef NEZHA_ISP_SHARED_H
#define NEZHA_ISP_SHARED_H
typedef unsigned int NzU;
typedef unsigned short NzPair;
enum { NzWorkers = 1024, NzGroup = 64 };
struct NzParams {
    NzU sw, sh, pitch, red, black;
    NzU width, height, yStride, uvStride, video, bgra;
    NzU left, top, cw, ch, rotate, shading;
    NzU ax, ay, aw, ah;
    float matrix[9], balance[3], grid[3*17*13];
    NzU lut[1024];
};
struct NzMeter {
    NzU bins[64], r, g, b, greys, neutrals;
    float gr, gb, nr, nb, steps, level;
};
#ifndef __METAL_VERSION__
#include "NezhaCameraPreview.h"
_Static_assert(sizeof(NzU)==4 && sizeof(NzPair)==2, "word sizes");
_Static_assert(sizeof(struct NzParams)==(21+9+3+663+1024)*4, "Metal parameters");
_Static_assert(sizeof(struct NzMeter)==75*4, "Metal metering");
bool nz_isp_params(struct NzParams *, const struct NezhaCameraPreview *,
    const struct NezhaCameraPreviewFrame *, size_t, const struct NezhaCameraPreviewOutput *,
    bool, const float *);
bool nz_isp_reduce(const struct NzParams *, const struct NzMeter *, struct isp_stats *,
    float *, float *);
bool nz_metal_render(const struct NezhaCameraPreview *, const struct NezhaCameraPreviewFrame *,
    const uint8_t *, size_t, const struct NezhaCameraPreviewOutput *, bool);
bool nz_metal_measure(struct NezhaCameraPreview *, const struct NezhaCameraPreviewFrame *,
    const uint8_t *, size_t, const float *, struct isp_stats *, float *, float *);
#endif
#endif
