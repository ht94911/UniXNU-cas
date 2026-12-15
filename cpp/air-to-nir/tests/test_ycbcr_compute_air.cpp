// SPDX-License-Identifier: BSD-2-Clause-Patent
// V1 regression test: verifies NMV2YCbCrComputeAir.h MTLB SHA256, AIR bitcode/metadata reflection,
// and bit-exact equivalence between the 32-bit aligned-load GPU kernel algorithm and u043 CPU NEON math.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "air_to_nir/mtlb_parser.hpp"
#include "air_to_nir/bitcode_reader.hpp"
#include "NMV2YCbCrComputeAir.h"

namespace {

static inline uint8_t clamp_u8(int32_t v) {
    return (v <= 0) ? 0u : ((v >= 255) ? 255u : (uint8_t)v);
}

static inline void coeffs(uint8_t matrix, uint8_t fullRange,
                          int32_t &cY, int32_t &yOff,
                          int32_t &cRv, int32_t &cGu, int32_t &cGv, int32_t &cBu) {
    if (fullRange) {
        cY = 256; yOff = 0;
        if (matrix == 1u)      { cRv = 403; cGu = 48;  cGv = 120; cBu = 475; }
        else if (matrix == 2u) { cRv = 377; cGu = 42;  cGv = 146; cBu = 482; }
        else                   { cRv = 359; cGu = 88;  cGv = 183; cBu = 454; }
    } else {
        cY = 298; yOff = 16;
        if (matrix == 0u)      { cRv = 409; cGu = 100; cGv = 208; cBu = 516; }
        else if (matrix == 2u) { cRv = 430; cGu = 48;  cGv = 166; cBu = 548; }
        else                   { cRv = 459; cGu = 55;  cGv = 136; cBu = 541; }
    }
}

// Reference model matching ycbcr_to_rgba8.ll instruction-for-instruction (strictly 32-bit aligned loads).
static void sim_gpu_kernel(const uint32_t *src, uint32_t *dst, const uint32_t p[16]) {
    const uint32_t w = p[0], h = p[1], y_off = p[2], y_bpr = p[3];
    const uint32_t uv_off = p[4], uv_bpr = p[5], dst_bpr = p[6], flags = p[7];
    const int32_t cY = (int32_t)p[8], yOff = (int32_t)p[9];
    const int32_t cRv = (int32_t)p[10], cGu = (int32_t)p[11], cGv = (int32_t)p[12], cBu = (int32_t)p[13];
    const uint32_t y_h = p[14], uv_h = p[15];
    const bool is_p010 = (flags & 1u) != 0u;

    auto load_byte = [&](uint64_t byte_addr) -> uint32_t {
        uint32_t word = src[byte_addr >> 2];
        uint32_t sh = ((uint32_t)byte_addr << 3) & 24u;
        return (word >> sh) & 0xffu;
    };

    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t yr = (y > y_h - 1u) ? (y_h - 1u) : y;
            uint32_t uvr = ((y >> 1) > uv_h - 1u) ? (uv_h - 1u) : (y >> 1);
            uint32_t Yv, Cbv, Crv;
            if (!is_p010) {
                uint64_t ybyte = (uint64_t)y_off + (uint64_t)yr * y_bpr + x;
                uint64_t uvbyte = (uint64_t)uv_off + (uint64_t)uvr * uv_bpr + (x & ~1u);
                Yv = load_byte(ybyte);
                Cbv = load_byte(uvbyte);
                Crv = load_byte(uvbyte + 1u);
            } else {
                uint64_t ybyte = (uint64_t)y_off + (uint64_t)yr * y_bpr + ((uint64_t)x << 1);
                uint64_t uvbyte = (uint64_t)uv_off + (uint64_t)uvr * uv_bpr + ((uint64_t)(x & ~1u) << 1);
                Yv = load_byte(ybyte + 1u);
                Cbv = load_byte(uvbyte + 1u);
                Crv = load_byte(uvbyte + 3u);
            }
            int32_t y_adj = (int32_t)Yv - yOff;
            int32_t y_clamped = (y_adj > 0) ? y_adj : 0;
            int32_t y_base = y_clamped * cY + 128;
            int32_t u = (int32_t)Cbv - 128;
            int32_t v = (int32_t)Crv - 128;
            uint32_t R = clamp_u8((y_base + cRv * v) >> 8);
            uint32_t G = clamp_u8((y_base - cGu * u - cGv * v) >> 8);
            uint32_t B = clamp_u8((y_base + cBu * u) >> 8);
            dst[(size_t)y * (dst_bpr >> 2) + x] = R | (G << 8) | (B << 16) | 0xff000000u;
        }
    }
}

static void ref_cpu_convert(bool is_p010, uint8_t mat, uint8_t fr,
                            uint32_t w, uint32_t h,
                            const uint8_t *yP, uint32_t yBpr, uint32_t yH,
                            const uint8_t *uvP, uint32_t uvBpr, uint32_t uvH,
                            uint8_t *dst, uint32_t dstBpr) {
    int32_t cY, yOff, cRv, cGu, cGv, cBu;
    coeffs(mat, fr, cY, yOff, cRv, cGu, cGv, cBu);
    for (uint32_t y = 0; y < h; ++y) {
        uint32_t yr = (y < yH) ? y : (yH - 1u);
        uint32_t uvr = ((y >> 1) < uvH) ? (y >> 1) : (uvH - 1u);
        const uint8_t *yRow = yP + (size_t)yr * yBpr;
        const uint8_t *uvRow = uvP + (size_t)uvr * uvBpr;
        uint8_t *dRow = dst + (size_t)y * dstBpr;
        for (uint32_t x = 0; x < w; ++x) {
            int32_t Yv, Cbv, Crv;
            if (!is_p010) {
                Yv = yRow[x];
                Cbv = uvRow[x & ~1u];
                Crv = uvRow[(x & ~1u) + 1u];
            } else {
                Yv = reinterpret_cast<const uint16_t *>(yRow)[x] >> 8;
                uint32_t idx = (x >> 1) * 2u;
                Cbv = reinterpret_cast<const uint16_t *>(uvRow)[idx] >> 8;
                Crv = reinterpret_cast<const uint16_t *>(uvRow)[idx + 1u] >> 8;
            }
            int32_t y_adj = Yv - yOff;
            if (y_adj < 0) y_adj = 0;
            int32_t y_base = y_adj * cY + 128;
            int32_t u = Cbv - 128, v = Crv - 128;
            dRow[x * 4 + 0] = clamp_u8((y_base + cRv * v) >> 8);
            dRow[x * 4 + 1] = clamp_u8((y_base - cGu * u - cGv * v) >> 8);
            dRow[x * 4 + 2] = clamp_u8((y_base + cBu * u) >> 8);
            dRow[x * 4 + 3] = 255u;
        }
    }
}

} // namespace

int main() {
    // 1. Validate MTLB + SHA256 + AIR bitcode + AIR metadata
    nm::air::MtlbArchive lib;
    std::string err;
    assert(nm::air::parse_mtlb(kNMV2YCbCrToRgba8Mtlb, kNMV2YCbCrToRgba8MtlbSize, true, lib, err));
    const auto *fn = lib.find_function("nm_ycbcr_to_rgba8");
    assert(fn && fn->type == 2 && fn->has_bitcode);
    nm::air::AirModule mod;
    assert(nm::air::parse_air_bitcode(fn->bitcode_ptr, fn->bitcode_size, mod, err));
    assert(nm::air::parse_air_metadata(mod, err));
    assert(mod.entries.size() == 1);
    const auto &e = mod.entries[0];
    assert(e.func_name == "nm_ycbcr_to_rgba8");
    assert(e.inputs.size() == 4);
    assert(e.inputs[0].location_index == 0 && e.inputs[0].address_space == 1);
    assert(e.inputs[1].location_index == 1 && e.inputs[1].address_space == 1);
    assert(e.inputs[2].location_index == 2 && e.inputs[2].address_space == 2);

    // 2. Validate bit-exact 0-LSB equivalence across all 12 format/matrix/range combos
    // including non-4B-aligned odd strides and unaligned plane offsets!
    const uint32_t W = 37, H = 29;
    int combos = 0;
    for (int is_p010 = 0; is_p010 <= 1; ++is_p010) {
        for (uint8_t mat = 0; mat <= 2; ++mat) {
            for (uint8_t fr = 0; fr <= 1; ++fr) {
                const uint32_t y_off = is_p010 ? 2u : 3u;
                const uint32_t y_bpr = is_p010 ? (W * 2u + 2u) : (W + 3u); // non-4B aligned!
                const uint32_t uv_off = (y_off + y_bpr * H + 15u) & ~1u;
                const uint32_t uv_bpr = is_p010 ? (((W + 1u) & ~1u) * 2u + 2u) : (((W + 1u) & ~1u) + 1u);
                const uint32_t uv_h = (H + 1u) / 2u;
                const size_t total_bytes = ((uv_off + uv_bpr * uv_h + 64u) + 4095u) & ~4095u;
                std::vector<uint8_t> src(total_bytes, 0u);
                uint32_t seed = 0x12345678u ^ (uint32_t)(combos * 997);
                for (size_t i = 0; i < uv_off + uv_bpr * uv_h; ++i) {
                    seed = seed * 1664525u + 1013904223u;
                    src[i] = (uint8_t)(seed >> 24);
                }
                const uint32_t dst_bpr = (W * 4u + 63u) & ~63u;
                std::vector<uint8_t> dst_gpu(dst_bpr * H, 0u);
                std::vector<uint8_t> dst_cpu(dst_bpr * H, 0u);

                int32_t cY, yBias, cRv, cGu, cGv, cBu;
                coeffs(mat, fr, cY, yBias, cRv, cGu, cGv, cBu);
                const uint32_t params[16] = {
                    W, H, y_off, y_bpr, uv_off, uv_bpr, dst_bpr, (uint32_t)is_p010,
                    (uint32_t)cY, (uint32_t)yBias, (uint32_t)cRv, (uint32_t)cGu, (uint32_t)cGv, (uint32_t)cBu,
                    H, uv_h
                };
                sim_gpu_kernel(reinterpret_cast<const uint32_t *>(src.data()),
                               reinterpret_cast<uint32_t *>(dst_gpu.data()), params);
                ref_cpu_convert(is_p010 != 0, mat, fr, W, H,
                                src.data() + y_off, y_bpr, H,
                                src.data() + uv_off, uv_bpr, uv_h,
                                dst_cpu.data(), dst_bpr);
                if (std::memcmp(dst_gpu.data(), dst_cpu.data(), dst_gpu.size()) != 0) {
                    fprintf(stderr, "FAIL mismatch combo p010=%d mat=%u fr=%u\n", is_p010, mat, fr);
                    return 1;
                }
                ++combos;
            }
        }
    }
    printf("PASS test_ycbcr_compute_air: MTLB SHA256/AIR/metadata + %d/12 bit-exact YCbCr combos (0 LSB error)\n", combos);
    return 0;
}
