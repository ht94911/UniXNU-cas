/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef NEZHA_ANNEXB_H
#define NEZHA_ANNEXB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Parse ISO BMFF 'avcC' extradata -> Annex-B parameter sets (SPS/PPS) + lengthSize (1..4). */
bool nezha_parse_avcc(const uint8_t *avcc, size_t avcc_len,
                      uint8_t *out_param_sets, size_t out_cap, size_t *out_len,
                      uint8_t *out_length_size);

/* Parse ISO BMFF 'hvcC' extradata -> Annex-B parameter sets (VPS/SPS/PPS) + lengthSize (1..4). */
bool nezha_parse_hvcc(const uint8_t *hvcc, size_t hvcc_len,
                      uint8_t *out_param_sets, size_t out_cap, size_t *out_len,
                      uint8_t *out_length_size);

/* Convert a length-prefixed AVCC/HVCC sample into Annex-B (00 00 00 01 start codes).
 * Optionally prepends parameter sets (e.g. on first frame / keyframe). */
bool nezha_sample_to_annexb(const uint8_t *src, size_t src_len, uint8_t length_size,
                            const uint8_t *param_sets, size_t param_len,
                            uint8_t *dst, size_t dst_cap, size_t *out_len);

#endif
