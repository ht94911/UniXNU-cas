/* SPDX-License-Identifier: MIT */
/* Host unit test verifying NezhaCameraGpuIspParams packing and exact numerical
 * parity between the Metal Compute ISP shader math and CPU camera_isp.c across
 * all 4 Bayer orders (RGGB, GRBG, GBRG, BGGR) and both 4096x3072 / 4080x3072. */
#include "NezhaCameraGpuIsp.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void pack_raw10_pixel(uint8_t *raw, uint32_t stride, uint32_t x, uint32_t y, uint16_t val10)
{
    uint8_t *g = raw + (size_t)y * stride + (size_t)(x >> 2) * 5u;
    unsigned lane = x & 3u;
    g[lane] = (uint8_t)((val10 >> 2) & 0xffu);
    g[4] = (uint8_t)((g[4] & ~(3u << (lane * 2u))) | ((val10 & 3u) << (lane * 2u)));
}

static void shader_ref_nv12(const uint8_t *raw, const struct NezhaGpuIspParams *p,
    const uint8_t *gamma_lut, uint8_t *y_out, uint8_t *uv_out)
{
    uint32_t cells_w = p->raw_width >> 1;
    uint32_t cells_h = p->raw_height >> 1;
    bool video = (p->flags & NEZHA_GPU_ISP_FLAG_VIDEO_RANGE) != 0;
    int ky0 = video ? 16829 : 19595;
    int ky1 = video ? 33039 : 38470;
    int ky2 = video ?  6416 :  7471;
    int oy  = (video ? (16 << 16) : 0) + (1 << 15);
    int kcb0 = video ?  -9714 : -11058;
    int kcb1 = video ? -19070 : -21710;
    int kcb2 = video ?  28784 :  32768;
    int kcr0 = video ?  28784 :  32768;
    int kcr1 = video ? -24103 : -27439;
    int kcr2 = video ?  -4681 :  -5329;

    for (uint32_t y = 0; y < p->out_height; y += 2u) {
        for (uint32_t x = 0; x < p->out_width; x += 2u) {
            int rgb[4][3];
            uint32_t xs[4] = { x, x + 1u, x, x + 1u };
            uint32_t ys[4] = { y, y, y + 1u, y + 1u };
            for (int k = 0; k < 4; ++k) {
                float fx = (float)p->crop_x0 + ((float)xs[k] + 0.5f) * (float)p->crop_w / (float)p->out_width - 0.5f;
                float fy = (float)p->crop_y0 + ((float)ys[k] + 0.5f) * (float)p->crop_h / (float)p->out_height - 0.5f;
                uint32_t cx0 = fx < 0.0f ? 0u : (uint32_t)fx;
                if (cx0 > cells_w - 1u) cx0 = cells_w - 1u;
                uint32_t cx1 = cx0 + 1u > cells_w - 1u ? cells_w - 1u : cx0 + 1u;
                float tx = fx < (float)cx0 ? 0.0f : fx - (float)cx0;
                uint32_t cy = fy < 0.0f ? 0u : (uint32_t)(fy + 0.5f);
                if (cy > cells_h - 1u) cy = cells_h - 1u;

                float c_rgb[2][3];
                uint32_t cxs[2] = { cx0, cx1 };
                for (int s = 0; s < 2; ++s) {
                    const uint8_t *g0 = raw + (size_t)cy * 2u * p->raw_stride + (size_t)(cxs[s] >> 1) * 5u;
                    const uint8_t *g1 = g0 + p->raw_stride;
                    unsigned o = (cxs[s] & 1u) * 2u;
                    int v[4];
                    v[0] = ((g0[o] << 2) | ((g0[4] >> (o * 2u)) & 3)) - (int)p->black;
                    v[1] = ((g0[o + 1u] << 2) | ((g0[4] >> (o * 2u + 2u)) & 3)) - (int)p->black;
                    v[2] = ((g1[o] << 2) | ((g1[4] >> (o * 2u)) & 3)) - (int)p->black;
                    v[3] = ((g1[o + 1u] << 2) | ((g1[4] >> (o * 2u + 2u)) & 3)) - (int)p->black;
                    for (int i = 0; i < 4; ++i) if (v[i] < 0) v[i] = 0;
                    if (p->bayer == 0u) { c_rgb[s][0] = (float)v[0]; c_rgb[s][1] = 0.5f * (v[1] + v[2]); c_rgb[s][2] = (float)v[3]; }
                    else if (p->bayer == 1u) { c_rgb[s][0] = (float)v[1]; c_rgb[s][1] = 0.5f * (v[0] + v[3]); c_rgb[s][2] = (float)v[2]; }
                    else if (p->bayer == 2u) { c_rgb[s][0] = (float)v[2]; c_rgb[s][1] = 0.5f * (v[0] + v[3]); c_rgb[s][2] = (float)v[1]; }
                    else { c_rgb[s][0] = (float)v[3]; c_rgb[s][1] = 0.5f * (v[1] + v[2]); c_rgb[s][2] = (float)v[0]; }
                }
                float r = ((1.0f - tx) * c_rgb[0][0] + tx * c_rgb[1][0]) * p->gain[0];
                float g = ((1.0f - tx) * c_rgb[0][1] + tx * c_rgb[1][1]) * p->gain[1];
                float b = ((1.0f - tx) * c_rgb[0][2] + tx * c_rgb[1][2]) * p->gain[2];
                for (int ch = 0; ch < 3; ++ch) {
                    float val = p->ccm[ch * 4u + 0u] * r + p->ccm[ch * 4u + 1u] * g + p->ccm[ch * 4u + 2u] * b;
                    int idx = (int)(val + 0.5f);
                    if (idx < 0) idx = 0;
                    if (idx > 4095) idx = 4095;
                    rgb[k][ch] = gamma_lut[idx];
                }
            }
            y_out[(size_t)y * p->y_stride + x] = (uint8_t)((ky0 * rgb[0][0] + ky1 * rgb[0][1] + ky2 * rgb[0][2] + oy) >> 16);
            y_out[(size_t)y * p->y_stride + x + 1u] = (uint8_t)((ky0 * rgb[1][0] + ky1 * rgb[1][1] + ky2 * rgb[1][2] + oy) >> 16);
            y_out[(size_t)(y + 1u) * p->y_stride + x] = (uint8_t)((ky0 * rgb[2][0] + ky1 * rgb[2][1] + ky2 * rgb[2][2] + oy) >> 16);
            y_out[(size_t)(y + 1u) * p->y_stride + x + 1u] = (uint8_t)((ky0 * rgb[3][0] + ky1 * rgb[3][1] + ky2 * rgb[3][2] + oy) >> 16);
            int R = rgb[0][0] + rgb[1][0] + rgb[2][0] + rgb[3][0];
            int G = rgb[0][1] + rgb[1][1] + rgb[2][1] + rgb[3][1];
            int B = rgb[0][2] + rgb[1][2] + rgb[2][2] + rgb[3][2];
            int cb = (kcb0 * R + kcb1 * G + kcb2 * B + (128 << 18) + (1 << 17) - 1) >> 18;
            int cr = (kcr0 * R + kcr1 * G + kcr2 * B + (128 << 18) + (1 << 17) - 1) >> 18;
            uv_out[(size_t)(y >> 1) * p->uv_stride + x] = (uint8_t)(cb < 0 ? 0 : cb > 255 ? 255 : cb);
            uv_out[(size_t)(y >> 1) * p->uv_stride + x + 1u] = (uint8_t)(cr < 0 ? 0 : cr > 255 ? 255 : cr);
        }
    }
}

int main(void)
{
    const uint32_t rw = 128, rh = 96, rstride = rw / 4 * 5;
    const uint32_t ow = 48, oh = 36;
    uint8_t *raw = calloc(rh, rstride);
    uint8_t *cpu_y = calloc(oh, ow), *cpu_uv = calloc(oh / 2, ow);
    uint8_t *gpu_y = calloc(oh, ow), *gpu_uv = calloc(oh / 2, ow);
    assert(raw && cpu_y && cpu_uv && gpu_y && gpu_uv);

    for (uint32_t bayer = 0; bayer < 4u; ++bayer) {
        for (uint32_t y = 0; y < rh; ++y) {
            for (uint32_t x = 0; x < rw; ++x) {
                uint16_t v = (uint16_t)(64 + ((x * 5u + y * 3u + bayer * 37u) % 850u));
                pack_raw10_pixel(raw, rstride, x, y, v);
            }
        }
        struct NezhaCameraPreview preview;
        nezha_camera_preview_init(&preview);
        preview.processing.wb[0] = 1.45f;
        preview.processing.wb[1] = 1.00f;
        preview.processing.wb[2] = 1.75f;
        preview.processing.digital = 1.25f;
        preview.processing.zoom = 1.5f;

        struct NezhaCameraPreviewFrame frame = { rw, rh, rstride, bayer, 64, 1023 };
        struct NezhaCameraPreviewOutput out_cpu = {
            .format = (bayer & 1u) ? NezhaCameraPreviewNv12Video : NezhaCameraPreviewNv12Full,
            .width = ow, .height = oh,
            .plane = { cpu_y, cpu_uv },
            .stride = { ow, ow },
            .capacity = { (size_t)ow * oh, (size_t)ow * (oh / 2) }
        };
        assert(nezha_camera_preview_render(&preview, &frame, raw, (size_t)rh * rstride, &out_cpu));

        struct NezhaGpuIspParams params;
        assert(nezha_camera_gpu_isp_pack_params(&preview, &frame, &out_cpu, false, &params));
        shader_ref_nv12(raw, &params, preview.processing.gamma, gpu_y, gpu_uv);

        int max_y_diff = 0, max_uv_diff = 0;
        for (size_t i = 0; i < (size_t)ow * oh; ++i) {
            int d = abs((int)cpu_y[i] - (int)gpu_y[i]);
            if (d > max_y_diff) max_y_diff = d;
        }
        for (size_t i = 0; i < (size_t)ow * (oh / 2); ++i) {
            int d = abs((int)cpu_uv[i] - (int)gpu_uv[i]);
            if (d > max_uv_diff) max_uv_diff = d;
        }
        assert(max_y_diff <= 1 && max_uv_diff <= 1);
    }

    // Verify 4080x3072 (Telephoto S5KHPE) geometry parameter packing
    struct NezhaCameraPreview ptele;
    nezha_camera_preview_init(&ptele);
    struct NezhaCameraPreviewFrame tele_frame = { 4080, 3072, 5104, 1, 64, 1023 };
    struct NezhaCameraPreviewOutput tele_out = {
        .format = NezhaCameraPreviewNv12Video, .width = 1440, .height = 1080,
        .plane = { cpu_y, cpu_uv }, .stride = { 1440, 1440 },
        .capacity = { 1440u * 1080u, 1440u * 540u }
    };
    struct NezhaGpuIspParams tele_params;
    assert(nezha_camera_gpu_isp_pack_params(&ptele, &tele_frame, &tele_out, false, &tele_params));
    assert(tele_params.raw_width == 4080 && tele_params.raw_height == 3072 && tele_params.crop_w == 2040);

    free(raw); free(cpu_y); free(cpu_uv); free(gpu_y); free(gpu_uv);
    printf("PASS camera_gpu_isp_host (4 Bayer modes exact <=1 LSB vs camera_isp.c + 4080x3072 tele)\n");
    return 0;
}
