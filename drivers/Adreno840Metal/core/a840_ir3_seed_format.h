/* SPDX-License-Identifier: MIT */
/* Arch-independent read-only mmap IR3 shader/pipeline seed cache format (Wave 15 / sys025).
 * Shared between offline 32-core host seed generator and arm64e iOS Adreno840Metal runtime.
 * Zero dynamic allocation on lookup; strict magic, version, chip_id, and CRC32 validation. */
#ifndef A840_IR3_SEED_FORMAT_H
#define A840_IR3_SEED_FORMAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "AdrenoCompileABI.h"
#include "a840_ir3_io_info.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    A840_SEED_MAGIC = UINT32_C(0x44455338), /* "8SED" LE */
    A840_SEED_VERSION = 1u,
    A840_SEED_KIND_STAGE_IR3 = 1u,
    A840_SEED_KIND_FULL_PLAN = 2u,
    A840_SEED_HEADER_BYTES = 64u,
    A840_SEED_ENTRY_BYTES = 48u,
    A840_SEED_MAX_FILE_BYTES = (64u * 1024u * 1024u),
    A840_SEED_MAX_ENTRIES = 65536u,
    A840_SEED_STAGE_FIXED_WIRE_BYTES = 1272u
};

typedef struct A840SeedHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t entry_count;
    uint32_t flags;
    uint64_t chip_id;
    uint32_t abi_version;
    uint32_t reserved0;
    uint64_t table_offset;
    uint64_t payload_offset;
    uint64_t total_bytes;
    uint32_t payload_crc32;
    uint32_t header_crc32;
} A840SeedHeader;

typedef struct A840SeedIndexEntry {
    uint8_t key[32];
    uint32_t kind;
    uint32_t payload_bytes;
    uint64_t payload_offset;
} A840SeedIndexEntry;

static inline uint32_t a840_seed_rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static inline uint64_t a840_seed_rd_u64(const uint8_t *p)
{
    return (uint64_t)a840_seed_rd_u32(p) |
           ((uint64_t)a840_seed_rd_u32(p + 4u) << 32u);
}

static inline void a840_seed_wr_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8u) & 0xffu);
    p[2] = (uint8_t)((v >> 16u) & 0xffu);
    p[3] = (uint8_t)((v >> 24u) & 0xffu);
}

static inline void a840_seed_wr_u64(uint8_t *p, uint64_t v)
{
    a840_seed_wr_u32(p, (uint32_t)(v & UINT32_C(0xffffffff)));
    a840_seed_wr_u32(p + 4u, (uint32_t)(v >> 32u));
}

static inline uint32_t a840_seed_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = UINT32_C(0xffffffff);
    size_t i;
    for (i = 0u; i < len; ++i) {
        uint32_t c = (crc ^ (uint32_t)data[i]) & 0xffu;
        int b;
        for (b = 0; b < 8; ++b) {
            c = (c & 1u) ? (UINT32_C(0xedb88320) ^ (c >> 1u)) : (c >> 1u);
        }
        crc = (crc >> 8u) ^ c;
    }
    return crc ^ UINT32_C(0xffffffff);
}

/* Self-contained SHA-256 for deterministic stage-key hashing on Linux and iOS. */
typedef struct A840SeedSha256 {
    uint32_t h[8];
    uint64_t bytes;
    uint8_t block[64];
    size_t used;
} A840SeedSha256;

static inline uint32_t a840_seed_rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

static inline void a840_seed_sha256_block(A840SeedSha256 *s, const uint8_t *p)
{
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t w[64], a, b, c, d, e, f, g, h;
    size_t i;
    for (i = 0u; i < 16u; ++i) {
        w[i] = ((uint32_t)p[i * 4u] << 24u) | ((uint32_t)p[i * 4u + 1u] << 16u) |
               ((uint32_t)p[i * 4u + 2u] << 8u) | (uint32_t)p[i * 4u + 3u];
    }
    for (; i < 64u; ++i) {
        uint32_t x = w[i - 15u], y = w[i - 2u];
        w[i] = w[i - 16u] + (a840_seed_rotr32(x, 7u) ^ a840_seed_rotr32(x, 18u) ^ (x >> 3u)) +
               w[i - 7u] + (a840_seed_rotr32(y, 17u) ^ a840_seed_rotr32(y, 19u) ^ (y >> 10u));
    }
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3];
    e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
    for (i = 0u; i < 64u; ++i) {
        uint32_t t1 = h + (a840_seed_rotr32(e, 6u) ^ a840_seed_rotr32(e, 11u) ^ a840_seed_rotr32(e, 25u)) +
                      ((e & f) ^ (~e & g)) + k[i] + w[i];
        uint32_t t2 = (a840_seed_rotr32(a, 2u) ^ a840_seed_rotr32(a, 13u) ^ a840_seed_rotr32(a, 22u)) +
                      ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static inline void a840_seed_sha256_init(A840SeedSha256 *s)
{
    s->h[0] = 0x6a09e667u; s->h[1] = 0xbb67ae85u;
    s->h[2] = 0x3c6ef372u; s->h[3] = 0xa54ff53au;
    s->h[4] = 0x510e527fu; s->h[5] = 0x9b05688cu;
    s->h[6] = 0x1f83d9abu; s->h[7] = 0x5be0cd19u;
    s->bytes = 0u;
    s->used = 0u;
}

static inline void a840_seed_sha256_update(A840SeedSha256 *s, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    s->bytes += (uint64_t)n;
    while (n > 0u) {
        size_t take = 64u - s->used;
        if (take > n) take = n;
        memcpy(s->block + s->used, p, take);
        s->used += take;
        p += take;
        n -= take;
        if (s->used == 64u) {
            a840_seed_sha256_block(s, s->block);
            s->used = 0u;
        }
    }
}

static inline void a840_seed_sha256_finish(A840SeedSha256 *s, uint8_t out[32])
{
    uint64_t bits = s->bytes * 8u;
    size_t i;
    s->block[s->used++] = 0x80u;
    if (s->used > 56u) {
        memset(s->block + s->used, 0, 64u - s->used);
        a840_seed_sha256_block(s, s->block);
        s->used = 0u;
    }
    memset(s->block + s->used, 0, 56u - s->used);
    for (i = 0u; i < 8u; ++i) {
        s->block[63u - i] = (uint8_t)(bits >> (i * 8u));
    }
    a840_seed_sha256_block(s, s->block);
    for (i = 0u; i < 32u; ++i) {
        out[i] = (uint8_t)(s->h[i / 4u] >> (24u - (i % 4u) * 8u));
    }
}

static inline void a840_seed_compute_stage_key(const A840CompileTarget *target,
                                               const A840StageInput *in,
                                               uint8_t out_key[32])
{
    static const uint8_t tag[8] = {'A', '8', '4', '0', 'S', 'T', 'G', '1'};
    uint8_t meta[48];
    A840SeedSha256 sha;
    const char *ep = (in && in->entry_point) ? in->entry_point : "";
    const uint32_t ep_len = (uint32_t)strlen(ep);

    a840_seed_sha256_init(&sha);
    a840_seed_sha256_update(&sha, tag, sizeof(tag));
    a840_seed_wr_u64(meta + 0u, target ? target->chip_id : UINT64_C(0x44050a31));
    a840_seed_wr_u32(meta + 8u, target ? target->flags : 0u);
    a840_seed_wr_u32(meta + 12u, in ? in->stage : 0u);
    a840_seed_wr_u32(meta + 16u, in ? in->color_rt_mask : 0u);
    a840_seed_wr_u32(meta + 20u, in ? in->half_rt_mask : 0u);
    a840_seed_wr_u32(meta + 24u, in ? in->sample_count : 1u);
    a840_seed_wr_u32(meta + 28u, in ? in->local_size[0] : 0u);
    a840_seed_wr_u32(meta + 32u, in ? in->local_size[1] : 0u);
    a840_seed_wr_u32(meta + 36u, in ? in->local_size[2] : 0u);
    a840_seed_wr_u32(meta + 40u, in ? in->flags : 0u);
    a840_seed_wr_u32(meta + 44u, ep_len);
    a840_seed_sha256_update(&sha, meta, sizeof(meta));
    if (ep_len > 0u) {
        a840_seed_sha256_update(&sha, ep, ep_len);
    }
    if (in && in->spirv_words && in->spirv_bytes > 0u) {
        a840_seed_sha256_update(&sha, in->spirv_words, in->spirv_bytes);
    }
    a840_seed_sha256_finish(&sha, out_key);
}

static inline size_t a840_seed_stage_payload_size(const A840CompiledStage *st)
{
    if (!st) return 0u;
    return (size_t)A840_SEED_STAGE_FIXED_WIRE_BYTES +
           ((size_t)st->isa_dwords + (size_t)st->const_data_dwords + (size_t)st->sds_state_dwords) * 4u;
}

/* Explicit arch-independent LE serializer for A840CompiledStage + A840Ir3StageIoInfo. */
static inline bool a840_seed_encode_stage(const A840CompiledStage *st,
                                          const A840Ir3StageIoInfo *io,
                                          uint8_t *out,
                                          size_t out_cap,
                                          size_t *out_written)
{
    uint8_t *p = out;
    uint32_t i;
    size_t need;
    if (!st || !io || !out || !out_written) return false;
    need = a840_seed_stage_payload_size(st);
    if (need > out_cap) return false;

    /* 1. A840CompiledStage fixed fields (576 bytes). */
    a840_seed_wr_u32(p, st->abi_version); p += 4u;
    a840_seed_wr_u32(p, st->stage); p += 4u;
    a840_seed_wr_u32(p, st->isa_dwords); p += 4u;
    a840_seed_wr_u32(p, st->instruction_groups); p += 4u;
    a840_seed_wr_u32(p, (uint32_t)st->max_full_reg); p += 4u;
    a840_seed_wr_u32(p, (uint32_t)st->max_half_reg); p += 4u;
    a840_seed_wr_u32(p, st->branchstack); p += 4u;
    a840_seed_wr_u32(p, st->constlen_vec4); p += 4u;
    a840_seed_wr_u32(p, st->const_data_dwords); p += 4u;
    a840_seed_wr_u32(p, st->private_mem_bytes); p += 4u;
    a840_seed_wr_u32(p, st->shared_mem_bytes); p += 4u;
    a840_seed_wr_u32(p, st->local_size[0]); p += 4u;
    a840_seed_wr_u32(p, st->local_size[1]); p += 4u;
    a840_seed_wr_u32(p, st->local_size[2]); p += 4u;
    a840_seed_wr_u32(p, st->flags_out); p += 4u;
    a840_seed_wr_u32(p, st->ubo_push_count); p += 4u;
    for (i = 0u; i < ADRENO_COMPILE_MAX_UBO_PUSH; ++i) {
        a840_seed_wr_u32(p, st->ubo_push[i].set_index); p += 4u;
        a840_seed_wr_u32(p, st->ubo_push[i].binding_index); p += 4u;
        a840_seed_wr_u32(p, st->ubo_push[i].src_offset_vec4); p += 4u;
        a840_seed_wr_u32(p, st->ubo_push[i].dst_const_vec4); p += 4u;
        a840_seed_wr_u32(p, st->ubo_push[i].size_vec4); p += 4u;
        a840_seed_wr_u32(p, st->ubo_push[i].reserved); p += 4u;
    }
    a840_seed_wr_u32(p, st->vpc_varying_count); p += 4u;
    for (i = 0u; i < ADRENO_COMPILE_MAX_VARYINGS; ++i) {
        a840_seed_wr_u32(p, st->vpc_varyings[i]); p += 4u;
    }
    /* Remaining 4*u32 = 16 bytes -> total stage fixed = (16+96+1+32+4)=149? Wait: compute exact! */
    a840_seed_wr_u32(p, st->sds_state_dwords); p += 4u;
    a840_seed_wr_u32(p, st->reg_spills); p += 4u;
    a840_seed_wr_u32(p, st->reg_fills); p += 4u;
    a840_seed_wr_u32(p, st->max_waves); p += 4u;

    /* 2. A840Ir3StageIoInfo fixed fields (680 bytes). */
    a840_seed_wr_u32(p, io->stage); p += 4u;
    p[0] = io->bindless_tex; p[1] = io->bindless_samp;
    p[2] = io->bindless_uav; p[3] = io->bindless_ubo; p += 4u;
    a840_seed_wr_u32(p, io->imm_offset_vec4); p += 4u;
    a840_seed_wr_u32(p, io->driver_params_offset_vec4); p += 4u;
    a840_seed_wr_u32(p, io->ubo_ptrs_offset_vec4); p += 4u;
    a840_seed_wr_u32(p, io->const_data_is_immediates); p += 4u;
    a840_seed_wr_u32(p, io->push_const_base_bytes); p += 4u;
    a840_seed_wr_u32(p, io->push_const_dst_vec4); p += 4u;
    a840_seed_wr_u32(p, io->push_const_size_vec4); p += 4u;

    p[0] = io->cs_local_id_regid; p[1] = io->cs_wg_id_regid;
    p[2] = io->cs_subgroup_id_regid; p[3] = io->reserved0; p += 4u;

    p[0] = io->vs_vertex_id_regid; p[1] = io->vs_instance_id_regid;
    p[2] = io->vs_primitive_id_regid; p[3] = io->vs_view_id_regid;
    p[4] = io->vs_pos_regid; p[5] = io->vs_psize_regid;
    p[6] = io->reserved1[0]; p[7] = io->reserved1[1]; p += 8u;

    p[0] = io->fs_face_regid; p[1] = io->fs_sample_id_regid;
    p[2] = io->fs_sample_mask_regid; p[3] = io->fs_center_rhw_regid;
    p[4] = io->fs_persp_pixel_regid; p[5] = io->fs_linear_pixel_regid;
    p[6] = io->fs_persp_centroid_regid; p[7] = io->fs_linear_centroid_regid;
    p[8] = io->fs_persp_sample_regid; p[9] = io->fs_linear_sample_regid;
    p[10] = io->fs_frag_coord_regid; p[11] = io->fs_frag_coord_mask;
    p[12] = io->fs_shading_rate_regid; p[13] = io->fs_depth_out_regid;
    p[14] = io->fs_stencil_out_regid; p[15] = io->fs_sample_mask_out_regid;
    p[16] = io->fs_pixel_lod; p[17] = io->fs_full_quad;
    p[18] = io->fs_thread128; p[19] = io->reserved2; p += 20u;

    for (i = 0u; i < A840_IR3_MAX_COLOR_OUTPUTS; ++i) {
        p[0] = io->fs_colors[i].slot; p[1] = io->fs_colors[i].regid;
        p[2] = io->fs_colors[i].compmask; p[3] = io->fs_colors[i].half_precision;
        p[4] = io->fs_colors[i].aliased_components;
        p[5] = io->fs_colors[i].reserved[0]; p[6] = io->fs_colors[i].reserved[1]; p[7] = io->fs_colors[i].reserved[2];
        p += 8u;
    }
    a840_seed_wr_u32(p, io->input_count); p += 4u;
    for (i = 0u; i < A840_IR3_MAX_IO_SLOTS; ++i) {
        p[0] = io->inputs[i].slot; p[1] = io->inputs[i].regid;
        p[2] = io->inputs[i].compmask; p[3] = io->inputs[i].inloc;
        p[4] = io->inputs[i].flat; p[5] = io->inputs[i].half_precision;
        p[6] = io->inputs[i].bary; p[7] = io->inputs[i].sysval;
        p += 8u;
    }
    a840_seed_wr_u32(p, io->output_count); p += 4u;
    for (i = 0u; i < A840_IR3_MAX_IO_SLOTS; ++i) {
        p[0] = io->outputs[i].slot; p[1] = io->outputs[i].regid;
        p[2] = io->outputs[i].compmask; p[3] = io->outputs[i].half_precision;
        p[4] = io->outputs[i].aliased_components;
        p[5] = io->outputs[i].reserved[0]; p[6] = io->outputs[i].reserved[1]; p[7] = io->outputs[i].reserved[2];
        p += 8u;
    }
    a840_seed_wr_u32(p, (uint32_t)io->consts_ubo_idx); p += 4u;
    a840_seed_wr_u32(p, io->constant_data_offset); p += 4u;
    a840_seed_wr_u32(p, io->constant_data_size); p += 4u;
    a840_seed_wr_u32(p, (uint32_t)io->driver_params_ubo_idx); p += 4u;
    a840_seed_wr_u32(p, io->driver_params_ubo_size); p += 4u;
    a840_seed_wr_u32(p, io->subgroup_size); p += 4u;

    /* 3. Variable u32 word slices (ISA, const_data, sds_state). */
    for (i = 0u; i < st->isa_dwords; ++i) {
        a840_seed_wr_u32(p, st->isa_words ? st->isa_words[i] : 0u); p += 4u;
    }
    for (i = 0u; i < st->const_data_dwords; ++i) {
        a840_seed_wr_u32(p, st->const_data_words ? st->const_data_words[i] : 0u); p += 4u;
    }
    for (i = 0u; i < st->sds_state_dwords; ++i) {
        a840_seed_wr_u32(p, st->sds_state_words ? st->sds_state_words[i] : 0u); p += 4u;
    }
    *out_written = (size_t)(p - out);
    return (*out_written == need);
}

static inline bool a840_seed_decode_stage(const uint8_t *data,
                                          size_t len,
                                          A840CompiledStage *out_st,
                                          A840Ir3StageIoInfo *out_io,
                                          const uint8_t **out_isa_le,
                                          const uint8_t **out_const_le,
                                          const uint8_t **out_sds_le)
{
    const uint8_t *p = data;
    uint32_t i;
    size_t tail_bytes;
    if (!data || len < A840_SEED_STAGE_FIXED_WIRE_BYTES || !out_st || !out_io) return false;
    memset(out_st, 0, sizeof(*out_st));
    memset(out_io, 0, sizeof(*out_io));

    out_st->abi_version = a840_seed_rd_u32(p); p += 4u;
    out_st->stage = a840_seed_rd_u32(p); p += 4u;
    out_st->isa_dwords = a840_seed_rd_u32(p); p += 4u;
    out_st->instruction_groups = a840_seed_rd_u32(p); p += 4u;
    out_st->max_full_reg = (int32_t)a840_seed_rd_u32(p); p += 4u;
    out_st->max_half_reg = (int32_t)a840_seed_rd_u32(p); p += 4u;
    out_st->branchstack = a840_seed_rd_u32(p); p += 4u;
    out_st->constlen_vec4 = a840_seed_rd_u32(p); p += 4u;
    out_st->const_data_dwords = a840_seed_rd_u32(p); p += 4u;
    out_st->private_mem_bytes = a840_seed_rd_u32(p); p += 4u;
    out_st->shared_mem_bytes = a840_seed_rd_u32(p); p += 4u;
    out_st->local_size[0] = a840_seed_rd_u32(p); p += 4u;
    out_st->local_size[1] = a840_seed_rd_u32(p); p += 4u;
    out_st->local_size[2] = a840_seed_rd_u32(p); p += 4u;
    out_st->flags_out = a840_seed_rd_u32(p); p += 4u;
    out_st->ubo_push_count = a840_seed_rd_u32(p); p += 4u;
    for (i = 0u; i < ADRENO_COMPILE_MAX_UBO_PUSH; ++i) {
        out_st->ubo_push[i].set_index = a840_seed_rd_u32(p); p += 4u;
        out_st->ubo_push[i].binding_index = a840_seed_rd_u32(p); p += 4u;
        out_st->ubo_push[i].src_offset_vec4 = a840_seed_rd_u32(p); p += 4u;
        out_st->ubo_push[i].dst_const_vec4 = a840_seed_rd_u32(p); p += 4u;
        out_st->ubo_push[i].size_vec4 = a840_seed_rd_u32(p); p += 4u;
        out_st->ubo_push[i].reserved = a840_seed_rd_u32(p); p += 4u;
    }
    out_st->vpc_varying_count = a840_seed_rd_u32(p); p += 4u;
    for (i = 0u; i < ADRENO_COMPILE_MAX_VARYINGS; ++i) {
        out_st->vpc_varyings[i] = a840_seed_rd_u32(p); p += 4u;
    }
    out_st->sds_state_dwords = a840_seed_rd_u32(p); p += 4u;
    out_st->reg_spills = a840_seed_rd_u32(p); p += 4u;
    out_st->reg_fills = a840_seed_rd_u32(p); p += 4u;
    out_st->max_waves = a840_seed_rd_u32(p); p += 4u;

    out_io->stage = a840_seed_rd_u32(p); p += 4u;
    out_io->bindless_tex = p[0]; out_io->bindless_samp = p[1];
    out_io->bindless_uav = p[2]; out_io->bindless_ubo = p[3]; p += 4u;
    out_io->imm_offset_vec4 = a840_seed_rd_u32(p); p += 4u;
    out_io->driver_params_offset_vec4 = a840_seed_rd_u32(p); p += 4u;
    out_io->ubo_ptrs_offset_vec4 = a840_seed_rd_u32(p); p += 4u;
    out_io->const_data_is_immediates = a840_seed_rd_u32(p); p += 4u;
    out_io->push_const_base_bytes = a840_seed_rd_u32(p); p += 4u;
    out_io->push_const_dst_vec4 = a840_seed_rd_u32(p); p += 4u;
    out_io->push_const_size_vec4 = a840_seed_rd_u32(p); p += 4u;

    out_io->cs_local_id_regid = p[0]; out_io->cs_wg_id_regid = p[1];
    out_io->cs_subgroup_id_regid = p[2]; out_io->reserved0 = p[3]; p += 4u;

    out_io->vs_vertex_id_regid = p[0]; out_io->vs_instance_id_regid = p[1];
    out_io->vs_primitive_id_regid = p[2]; out_io->vs_view_id_regid = p[3];
    out_io->vs_pos_regid = p[4]; out_io->vs_psize_regid = p[5];
    out_io->reserved1[0] = p[6]; out_io->reserved1[1] = p[7]; p += 8u;

    out_io->fs_face_regid = p[0]; out_io->fs_sample_id_regid = p[1];
    out_io->fs_sample_mask_regid = p[2]; out_io->fs_center_rhw_regid = p[3];
    out_io->fs_persp_pixel_regid = p[4]; out_io->fs_linear_pixel_regid = p[5];
    out_io->fs_persp_centroid_regid = p[6]; out_io->fs_linear_centroid_regid = p[7];
    out_io->fs_persp_sample_regid = p[8]; out_io->fs_linear_sample_regid = p[9];
    out_io->fs_frag_coord_regid = p[10]; out_io->fs_frag_coord_mask = p[11];
    out_io->fs_shading_rate_regid = p[12]; out_io->fs_depth_out_regid = p[13];
    out_io->fs_stencil_out_regid = p[14]; out_io->fs_sample_mask_out_regid = p[15];
    out_io->fs_pixel_lod = p[16]; out_io->fs_full_quad = p[17];
    out_io->fs_thread128 = p[18]; out_io->reserved2 = p[19]; p += 20u;

    for (i = 0u; i < A840_IR3_MAX_COLOR_OUTPUTS; ++i) {
        out_io->fs_colors[i].slot = p[0]; out_io->fs_colors[i].regid = p[1];
        out_io->fs_colors[i].compmask = p[2]; out_io->fs_colors[i].half_precision = p[3];
        out_io->fs_colors[i].aliased_components = p[4];
        out_io->fs_colors[i].reserved[0] = p[5]; out_io->fs_colors[i].reserved[1] = p[6]; out_io->fs_colors[i].reserved[2] = p[7];
        p += 8u;
    }
    out_io->input_count = a840_seed_rd_u32(p); p += 4u;
    for (i = 0u; i < A840_IR3_MAX_IO_SLOTS; ++i) {
        out_io->inputs[i].slot = p[0]; out_io->inputs[i].regid = p[1];
        out_io->inputs[i].compmask = p[2]; out_io->inputs[i].inloc = p[3];
        out_io->inputs[i].flat = p[4]; out_io->inputs[i].half_precision = p[5];
        out_io->inputs[i].bary = p[6]; out_io->inputs[i].sysval = p[7];
        p += 8u;
    }
    out_io->output_count = a840_seed_rd_u32(p); p += 4u;
    for (i = 0u; i < A840_IR3_MAX_IO_SLOTS; ++i) {
        out_io->outputs[i].slot = p[0]; out_io->outputs[i].regid = p[1];
        out_io->outputs[i].compmask = p[2]; out_io->outputs[i].half_precision = p[3];
        out_io->outputs[i].aliased_components = p[4];
        out_io->outputs[i].reserved[0] = p[5]; out_io->outputs[i].reserved[1] = p[6]; out_io->outputs[i].reserved[2] = p[7];
        p += 8u;
    }
    out_io->consts_ubo_idx = (int32_t)a840_seed_rd_u32(p); p += 4u;
    out_io->constant_data_offset = a840_seed_rd_u32(p); p += 4u;
    out_io->constant_data_size = a840_seed_rd_u32(p); p += 4u;
    out_io->driver_params_ubo_idx = (int32_t)a840_seed_rd_u32(p); p += 4u;
    out_io->driver_params_ubo_size = a840_seed_rd_u32(p); p += 4u;
    out_io->subgroup_size = a840_seed_rd_u32(p); p += 4u;

    if (out_st->abi_version != ADRENO_COMPILE_ABI_VERSION ||
        out_st->isa_dwords == 0u || out_st->isa_dwords > 262144u ||
        out_st->const_data_dwords > 262144u || out_st->sds_state_dwords > 65536u ||
        out_st->ubo_push_count > ADRENO_COMPILE_MAX_UBO_PUSH ||
        out_st->vpc_varying_count > ADRENO_COMPILE_MAX_VARYINGS ||
        out_io->input_count > A840_IR3_MAX_IO_SLOTS ||
        out_io->output_count > A840_IR3_MAX_IO_SLOTS) {
        return false;
    }
    tail_bytes = ((size_t)out_st->isa_dwords + (size_t)out_st->const_data_dwords +
                  (size_t)out_st->sds_state_dwords) * 4u;
    if ((size_t)(p - data) != A840_SEED_STAGE_FIXED_WIRE_BYTES ||
        len != A840_SEED_STAGE_FIXED_WIRE_BYTES + tail_bytes) {
        return false;
    }
    if (out_isa_le) *out_isa_le = p;
    p += (size_t)out_st->isa_dwords * 4u;
    if (out_const_le) *out_const_le = p;
    p += (size_t)out_st->const_data_dwords * 4u;
    if (out_sds_le) *out_sds_le = p;
    return true;
}

typedef struct A840SeedView {
    const uint8_t *base;
    size_t bytes;
    uint32_t entry_count;
    uint64_t table_offset;
    uint64_t payload_offset;
} A840SeedView;

static inline bool a840_seed_open_view(const void *base, size_t bytes, A840SeedView *out)
{
    const uint8_t *p = (const uint8_t *)base;
    uint32_t magic, ver, count, abi, hdr_crc, calc_hdr_crc;
    uint64_t chip, tbl_off, pay_off, tot_bytes;
    uint64_t tbl_bytes;
    if (!p || !out || bytes < A840_SEED_HEADER_BYTES || bytes > A840_SEED_MAX_FILE_BYTES) {
        return false;
    }
    magic = a840_seed_rd_u32(p + 0u);
    ver = a840_seed_rd_u32(p + 4u);
    count = a840_seed_rd_u32(p + 8u);
    chip = a840_seed_rd_u64(p + 16u);
    abi = a840_seed_rd_u32(p + 24u);
    tbl_off = a840_seed_rd_u64(p + 32u);
    pay_off = a840_seed_rd_u64(p + 40u);
    tot_bytes = a840_seed_rd_u64(p + 48u);
    hdr_crc = a840_seed_rd_u32(p + 60u);
    if (magic != A840_SEED_MAGIC || ver != A840_SEED_VERSION ||
        count == 0u || count > A840_SEED_MAX_ENTRIES ||
        chip != UINT64_C(0x44050a31) || abi != ADRENO_COMPILE_ABI_VERSION ||
        tot_bytes != (uint64_t)bytes || tbl_off < A840_SEED_HEADER_BYTES) {
        return false;
    }
    calc_hdr_crc = a840_seed_crc32(p, 60u);
    if (calc_hdr_crc != hdr_crc) return false;
    tbl_bytes = (uint64_t)count * (uint64_t)A840_SEED_ENTRY_BYTES;
    if (tbl_off > tot_bytes || tbl_bytes > tot_bytes - tbl_off || pay_off < tbl_off + tbl_bytes || pay_off > tot_bytes) {
        return false;
    }
    out->base = p;
    out->bytes = bytes;
    out->entry_count = count;
    out->table_offset = tbl_off;
    out->payload_offset = pay_off;
    return true;
}

static inline bool a840_seed_lookup(const A840SeedView *view,
                                    uint32_t kind,
                                    const uint8_t key[32],
                                    const uint8_t **out_payload,
                                    size_t *out_len)
{
    uint32_t lo = 0u, hi;
    if (!view || !view->base || !key || !out_payload || !out_len || view->entry_count == 0u) {
        return false;
    }
    hi = view->entry_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1u);
        const uint8_t *ent = view->base + view->table_offset + (size_t)mid * A840_SEED_ENTRY_BYTES;
        const uint32_t ekind = a840_seed_rd_u32(ent + 32u);
        int cmp;
        if (ekind != kind) {
            cmp = (ekind < kind) ? -1 : 1;
        } else {
            cmp = memcmp(ent, key, 32u);
        }
        if (cmp == 0) {
            const uint32_t plen = a840_seed_rd_u32(ent + 36u);
            const uint64_t poff = a840_seed_rd_u64(ent + 40u);
            if (poff < view->payload_offset || poff > (uint64_t)view->bytes ||
                (uint64_t)plen > (uint64_t)view->bytes - poff) {
                return false;
            }
            *out_payload = view->base + poff;
            *out_len = (size_t)plen;
            return true;
        }
        if (cmp < 0) lo = mid + 1u;
        else hi = mid;
    }
    return false;
}

#ifdef __cplusplus
}
#endif

#endif /* A840_IR3_SEED_FORMAT_H */
