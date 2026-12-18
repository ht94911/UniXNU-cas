/* SPDX-License-Identifier: MIT */
#include "NezhaCameraGpuIsp.h"
#include <string.h>

bool nezha_camera_gpu_isp_pack_params(const struct NezhaCameraPreview *preview,
    const struct NezhaCameraPreviewFrame *frame,
    const struct NezhaCameraPreviewOutput *output,
    bool still,
    struct NezhaGpuIspParams *p)
{
    if (!preview || !frame || !output || !p) return false;
    if (frame->width < 4 || frame->height < 4 || (frame->width & 3u) || (frame->height & 1u)) return false;
    if (output->width < 2 || output->height < 2 || (output->width & 1u) || (output->height & 1u)) return false;
    if (output->format != NezhaCameraPreviewNv12Full && output->format != NezhaCameraPreviewNv12Video) return false;

    const struct isp *isp = &preview->processing;
    const uint32_t w = frame->width / 2u;
    const uint32_t h = frame->height / 2u;
    uint32_t cw = w, ch = h;
    if ((uint64_t)w * output->height < (uint64_t)h * output->width) {
        ch = (uint32_t)((uint64_t)w * output->height / output->width);
    } else {
        cw = (uint32_t)((uint64_t)h * output->width / output->height);
    }
    const float zoom = (!still && isp->zoom > 1.0f) ? isp->zoom : 1.0f;
    cw = (uint32_t)(cw / zoom);
    ch = (uint32_t)(ch / zoom);
    if (cw < 2u) cw = 2u;
    if (ch < 2u) ch = 2u;
    if (cw > w) cw = w;
    if (ch > h) ch = h;

    memset(p, 0, sizeof(*p));
    p->raw_width  = frame->width;
    p->raw_height = frame->height;
    p->raw_stride = frame->stride;
    p->bayer      = frame->bayer & 3u;
    p->black      = frame->black;
    p->out_width  = output->width;
    p->out_height = output->height;
    p->y_stride   = (uint32_t)output->stride[0];
    p->uv_stride  = (uint32_t)output->stride[1];
    p->uv_offset  = (uint32_t)((size_t)output->stride[0] * output->height);
    p->crop_x0    = (w - cw) / 2u;
    p->crop_y0    = (h - ch) / 2u;
    p->crop_w     = cw;
    p->crop_h     = ch;
    p->flags      = 0u;
    if (output->format == NezhaCameraPreviewNv12Video) p->flags |= NEZHA_GPU_ISP_FLAG_VIDEO_RANGE;
    if (isp->turned) p->flags |= NEZHA_GPU_ISP_FLAG_TURNED;
    if (isp->lsc.on) p->flags |= NEZHA_GPU_ISP_FLAG_LSC_ON;
    if (still)       p->flags |= NEZHA_GPU_ISP_FLAG_STILL;

    const float scale = isp->digital * 4.0f; /* LUT_WHITE (3836) / WHITE (959) == 4.0 */
    p->gain[0] = isp->wb[0] * scale;
    p->gain[1] = isp->wb[1] * scale;
    p->gain[2] = isp->wb[2] * scale;
    p->gain[3] = 0.0f;

    for (unsigned r = 0; r < 3u; ++r) {
        p->ccm[r * 4u + 0u] = isp->ccm[r][0];
        p->ccm[r * 4u + 1u] = isp->ccm[r][1];
        p->ccm[r * 4u + 2u] = isp->ccm[r][2];
        p->ccm[r * 4u + 3u] = 0.0f;
    }
    return true;
}
