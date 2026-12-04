/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaAnnexB.h"
#include <string.h>

static bool append_nalu(uint8_t *dst, size_t dst_cap, size_t *pos, const uint8_t *nalu, size_t nalu_len)
{
    static const uint8_t sc[4] = { 0x00, 0x00, 0x00, 0x01 };
    if (!nalu_len || *pos + 4u + nalu_len > dst_cap) {
        return false;
    }
    memcpy(dst + *pos, sc, 4u);
    *pos += 4u;
    memcpy(dst + *pos, nalu, nalu_len);
    *pos += nalu_len;
    return true;
}

bool nezha_parse_avcc(const uint8_t *avcc, size_t avcc_len,
                      uint8_t *out_param_sets, size_t out_cap, size_t *out_len,
                      uint8_t *out_length_size)
{
    if (!avcc || avcc_len < 7u || !out_param_sets || !out_len || !out_length_size) {
        return false;
    }
    if (avcc[0] != 1u) {
        return false;
    }
    uint8_t len_size = (uint8_t)((avcc[4] & 0x03u) + 1u);
    if (len_size < 1u || len_size > 4u) {
        return false;
    }
    size_t p = 5u;
    size_t out_pos = 0u;

    /* SPS */
    uint8_t num_sps = avcc[p++] & 0x1fu;
    for (uint8_t i = 0; i < num_sps; ++i) {
        if (p + 2u > avcc_len) return false;
        uint16_t n = (uint16_t)(((uint16_t)avcc[p] << 8) | avcc[p + 1u]);
        p += 2u;
        if (p + n > avcc_len) return false;
        if (!append_nalu(out_param_sets, out_cap, &out_pos, avcc + p, n)) return false;
        p += n;
    }

    /* PPS */
    if (p >= avcc_len) return false;
    uint8_t num_pps = avcc[p++];
    for (uint8_t i = 0; i < num_pps; ++i) {
        if (p + 2u > avcc_len) return false;
        uint16_t n = (uint16_t)(((uint16_t)avcc[p] << 8) | avcc[p + 1u]);
        p += 2u;
        if (p + n > avcc_len) return false;
        if (!append_nalu(out_param_sets, out_cap, &out_pos, avcc + p, n)) return false;
        p += n;
    }

    *out_length_size = len_size;
    *out_len = out_pos;
    return out_pos > 0u;
}

bool nezha_parse_hvcc(const uint8_t *hvcc, size_t hvcc_len,
                      uint8_t *out_param_sets, size_t out_cap, size_t *out_len,
                      uint8_t *out_length_size)
{
    if (!hvcc || hvcc_len < 23u || !out_param_sets || !out_len || !out_length_size) {
        return false;
    }
    uint8_t len_size = (uint8_t)((hvcc[21] & 0x03u) + 1u);
    if (len_size < 1u || len_size > 4u) {
        return false;
    }
    uint8_t num_arrays = hvcc[22];
    size_t p = 23u;
    size_t out_pos = 0u;

    for (uint8_t a = 0; a < num_arrays; ++a) {
        if (p + 3u > hvcc_len) return false;
        p++; /* array_completeness + NAL_unit_type */
        uint16_t num_nalus = (uint16_t)(((uint16_t)hvcc[p] << 8) | hvcc[p + 1u]);
        p += 2u;
        for (uint16_t i = 0; i < num_nalus; ++i) {
            if (p + 2u > hvcc_len) return false;
            uint16_t n = (uint16_t)(((uint16_t)hvcc[p] << 8) | hvcc[p + 1u]);
            p += 2u;
            if (p + n > hvcc_len) return false;
            if (!append_nalu(out_param_sets, out_cap, &out_pos, hvcc + p, n)) return false;
            p += n;
        }
    }

    *out_length_size = len_size;
    *out_len = out_pos;
    return out_pos > 0u;
}

bool nezha_sample_to_annexb(const uint8_t *src, size_t src_len, uint8_t length_size,
                            const uint8_t *param_sets, size_t param_len,
                            uint8_t *dst, size_t dst_cap, size_t *out_len)
{
    if (!src || !src_len || length_size < 1u || length_size > 4u || !dst || !out_len) {
        return false;
    }
    size_t out_pos = 0u;
    if (param_sets && param_len) {
        if (param_len > dst_cap) return false;
        memcpy(dst, param_sets, param_len);
        out_pos = param_len;
    }

    /* Already Annex-B? (starts with 00 00 00 01 or 00 00 01) */
    if ((src_len >= 4u && src[0] == 0 && src[1] == 0 && src[2] == 0 && src[3] == 1) ||
        (src_len >= 3u && src[0] == 0 && src[1] == 0 && src[2] == 1)) {
        if (out_pos + src_len > dst_cap) return false;
        memcpy(dst + out_pos, src, src_len);
        *out_len = out_pos + src_len;
        return true;
    }

    size_t p = 0u;
    while (p + length_size <= src_len) {
        uint32_t nalu_len = 0u;
        for (uint8_t b = 0; b < length_size; ++b) {
            nalu_len = (nalu_len << 8) | src[p + b];
        }
        p += length_size;
        if (nalu_len == 0u) continue;
        if (p + nalu_len > src_len) return false;
        if (!append_nalu(dst, dst_cap, &out_pos, src + p, nalu_len)) return false;
        p += nalu_len;
    }
    *out_len = out_pos;
    return out_pos > 0u;
}
