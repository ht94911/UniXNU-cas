// SPDX-License-Identifier: MIT
// Adreno 840 Metal Compute ISP Shader for nezha iOS 27 (pure-native Metal V2).
// Each thread computes one 2x2 output block (4 luma Y samples + 1 averaged UV pair)
// directly from packed MIPI RAW10 (5 bytes per 4 pixels), applying:
//   black-level subtraction -> 2x2 Bayer unpack (or bilinear cell interpolation) ->
//   17x13 Lens Shading Correction (LSC) -> AWB + digital gain -> 3x3 CCM ->
//   4096-entry sRGB / preview gamma LUT -> exact BT.601 420v / 420f NV12 output.
#include <metal_stdlib>
using namespace metal;

struct NezhaGpuIspParams {
    uint raw_width;
    uint raw_height;
    uint raw_stride;
    uint bayer;
    uint black;
    uint out_width;
    uint out_height;
    uint y_stride;
    uint uv_stride;
    uint uv_offset;
    uint crop_x0;
    uint crop_y0;
    uint crop_w;
    uint crop_h;
    uint flags;
    uint pad0;
    float4 gain;
    float4 ccm0;
    float4 ccm1;
    float4 ccm2;
};

constant uint LSC_W = 17u;
constant uint LSC_H = 13u;

static inline float4 unpack_bayer_cell(const device uchar *raw, uint stride, uint cx, uint cy, uint black)
{
    uint row_off = cy * 2u * stride + (cx >> 1) * 5u;
    uint o = (cx & 1u) * 2u;
    const device uchar *g0 = raw + row_off;
    const device uchar *g1 = g0 + stride;
    uchar lsb0 = g0[4];
    uchar lsb1 = g1[4];
    int v0 = (int(g0[o]) << 2) | int((lsb0 >> (o * 2u)) & 3u);
    int v1 = (int(g0[o + 1u]) << 2) | int((lsb0 >> (o * 2u + 2u)) & 3u);
    int v2 = (int(g1[o]) << 2) | int((lsb1 >> (o * 2u)) & 3u);
    int v3 = (int(g1[o + 1u]) << 2) | int((lsb1 >> (o * 2u + 2u)) & 3u);
    int blk = int(black);
    return float4(max(0, v0 - blk), max(0, v1 - blk), max(0, v2 - blk), max(0, v3 - blk));
}

static inline float3 cell_to_rgb(float4 v, uint bayer)
{
    uint b = bayer & 3u;
    if (b == 0u) return float3(v.x, 0.5f * (v.y + v.z), v.w); // RGGB
    if (b == 1u) return float3(v.y, 0.5f * (v.x + v.w), v.z); // GRBG
    if (b == 2u) return float3(v.z, 0.5f * (v.x + v.w), v.y); // GBRG
    return float3(v.w, 0.5f * (v.y + v.z), v.x);              // BGGR
}

static inline float3 sample_lsc(const device float *lsc, float u, float v)
{
    float gx = clamp(u, 0.0f, 1.0f) * float(LSC_W - 1u);
    float gy = clamp(v, 0.0f, 1.0f) * float(LSC_H - 1u);
    uint ix = min(uint(gx), LSC_W - 2u);
    uint iy = min(uint(gy), LSC_H - 2u);
    float fx = gx - float(ix);
    float fy = gy - float(iy);
    float w00 = (1.0f - fx) * (1.0f - fy);
    float w10 = fx * (1.0f - fy);
    float w01 = (1.0f - fx) * fy;
    float w11 = fx * fy;
    float3 out = float3(1.0f);
    for (uint c = 0u; c < 3u; ++c) {
        uint base = c * LSC_H * LSC_W;
        uint r0 = base + iy * LSC_W + ix;
        uint r1 = r0 + LSC_W;
        out[c] = lsc[r0] * w00 + lsc[r0 + 1u] * w10 + lsc[r1] * w01 + lsc[r1 + 1u] * w11;
    }
    return out;
}

static inline int3 render_rgb_pixel(const device uchar *raw,
                                    constant NezhaGpuIspParams &p,
                                    const device float *lsc,
                                    const device uchar *gamma_lut,
                                    uint px,
                                    uint py)
{
    uint sx = (p.flags & 2u) ? (p.out_width - 1u - px) : px;
    uint sy = (p.flags & 2u) ? (p.out_height - 1u - py) : py;
    uint cells_w = p.raw_width >> 1;
    uint cells_h = p.raw_height >> 1;

    float fx = float(p.crop_x0) + (float(sx) + 0.5f) * float(p.crop_w) / float(p.out_width) - 0.5f;
    float fy = float(p.crop_y0) + (float(sy) + 0.5f) * float(p.crop_h) / float(p.out_height) - 0.5f;
    uint cx0 = clamp(int(floor(max(0.0f, fx))), 0, int(cells_w - 1u));
    uint cx1 = min(cx0 + 1u, cells_w - 1u);
    float tx = clamp(fx - float(cx0), 0.0f, 1.0f);
    uint cy = clamp(int(floor(max(0.0f, fy) + 0.5f)), 0, int(cells_h - 1u));

    float3 rgb0 = cell_to_rgb(unpack_bayer_cell(raw, p.raw_stride, cx0, cy, p.black), p.bayer);
    float3 rgb1 = (cx1 != cx0) ? cell_to_rgb(unpack_bayer_cell(raw, p.raw_stride, cx1, cy, p.black), p.bayer) : rgb0;
    float3 rgb = mix(rgb0, rgb1, tx);

    if (p.flags & 4u) {
        float u = (cells_w > 1u) ? (float(cx0) / float(cells_w - 1u)) : 0.0f;
        float v = (cells_h > 1u) ? (float(cy) / float(cells_h - 1u)) : 0.0f;
        rgb *= sample_lsc(lsc, u, v);
    }

    // Apply WB + digital gain (pre-multiplied by 4.0 to index 0..4095 LUT)
    rgb *= p.gain.xyz;
    float3 ccm_rgb = float3(
        dot(p.ccm0.xyz, rgb),
        dot(p.ccm1.xyz, rgb),
        dot(p.ccm2.xyz, rgb)
    );
    int ir = clamp(int(ccm_rgb.x + 0.5f), 0, 4095);
    int ig = clamp(int(ccm_rgb.y + 0.5f), 0, 4095);
    int ib = clamp(int(ccm_rgb.z + 0.5f), 0, 4095);
    return int3(int(gamma_lut[ir]), int(gamma_lut[ig]), int(gamma_lut[ib]));
}

kernel void nezha_gpu_isp_nv12(
    const device uchar *raw         [[buffer(0)]],
    constant NezhaGpuIspParams &p   [[buffer(1)]],
    const device float *lsc         [[buffer(2)]],
    const device uchar *gamma_lut   [[buffer(3)]],
    device uchar *out_nv12          [[buffer(4)]],
    uint2 gid                       [[thread_position_in_grid]])
{
    uint x = gid.x * 2u;
    uint y = gid.y * 2u;
    if (x >= p.out_width || y >= p.out_height) return;
    uint x1 = min(x + 1u, p.out_width - 1u);
    uint y1 = min(y + 1u, p.out_height - 1u);

    int3 c00 = render_rgb_pixel(raw, p, lsc, gamma_lut, x,  y);
    int3 c10 = render_rgb_pixel(raw, p, lsc, gamma_lut, x1, y);
    int3 c01 = render_rgb_pixel(raw, p, lsc, gamma_lut, x,  y1);
    int3 c11 = render_rgb_pixel(raw, p, lsc, gamma_lut, x1, y1);

    bool video = (p.flags & 1u) != 0u;
    int ky0 = video ? 16829 : 19595;
    int ky1 = video ? 33039 : 38470;
    int ky2 = video ?  6416 :  7471;
    int oy  = (video ? (16 << 16) : 0) + (1 << 15);

    device uchar *row0 = out_nv12 + y * p.y_stride;
    row0[x] = uchar((ky0 * c00.x + ky1 * c00.y + ky2 * c00.z + oy) >> 16);
    if (x + 1u < p.out_width) {
        row0[x + 1u] = uchar((ky0 * c10.x + ky1 * c10.y + ky2 * c10.z + oy) >> 16);
    }
    if (y + 1u < p.out_height) {
        device uchar *row1 = out_nv12 + (y + 1u) * p.y_stride;
        row1[x] = uchar((ky0 * c01.x + ky1 * c01.y + ky2 * c01.z + oy) >> 16);
        if (x + 1u < p.out_width) {
            row1[x + 1u] = uchar((ky0 * c11.x + ky1 * c11.y + ky2 * c11.z + oy) >> 16);
        }
    }

    int R = c00.x + c10.x + c01.x + c11.x;
    int G = c00.y + c10.y + c01.y + c11.y;
    int B = c00.z + c10.z + c01.z + c11.z;
    int kcb0 = video ?  -9714 : -11058;
    int kcb1 = video ? -19070 : -21710;
    int kcb2 = video ?  28784 :  32768;
    int kcr0 = video ?  28784 :  32768;
    int kcr1 = video ? -24103 : -27439;
    int kcr2 = video ?  -4681 :  -5329;

    int cb = (kcb0 * R + kcb1 * G + kcb2 * B + (128 << 18) + (1 << 17) - 1) >> 18;
    int cr = (kcr0 * R + kcr1 * G + kcr2 * B + (128 << 18) + (1 << 17) - 1) >> 18;
    device uchar *uv = out_nv12 + p.uv_offset + (y >> 1) * p.uv_stride;
    uv[x] = uchar(clamp(cb, 0, 255));
    if (x + 1u < p.out_width) {
        uv[x + 1u] = uchar(clamp(cr, 0, 255));
    }
}
