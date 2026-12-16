/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C SM8850 VPU 4.0 HFIv2 encoder sizing, property packet builders, Annex-B -> AVCC/HVCC
 * converter, ISO 14496-15 avcC/hvcC builders, Base64 + VTPV 'sbuf' atom serializer,
 * and 'Eemt' 16 KiB fragmentation state machine.
 * Compiled standalone with -Oz -mgeneral-regs-only; ZERO static __DATA. */
#include "NezhaIrisVpu4EncHfi.h"
#include <string.h>

/* ---------------- Small internal helpers ---------------- */

static uint32_t enc_align_up(uint32_t v, uint32_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

static uint32_t enc_max_u32(uint32_t a, uint32_t b)
{
    return a > b ? a : b;
}

/* Allow landscape (up to 4096x2304) and portrait (up to 2304x4096, e.g. 1904x3040)
 * within the SM8850 VPU 4.0 4K macroblock area budget (36,864 MBs = 4096*2304 px). */
static int enc_dims_valid(uint32_t w, uint32_t h)
{
    return (w >= 64u && h >= 64u && w <= 4096u && h <= 4096u &&
            (uint64_t)w * (uint64_t)h <= 4096ULL * 2304ULL);
}

static void enc_wr_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xffu);
    p[1] = (uint8_t)(v & 0xffu);
}

static void enc_wr_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xffu);
    p[1] = (uint8_t)((v >> 16) & 0xffu);
    p[2] = (uint8_t)((v >> 8) & 0xffu);
    p[3] = (uint8_t)(v & 0xffu);
}

static void enc_wr_be64(uint8_t *p, uint64_t v)
{
    enc_wr_be32(p + 0u, (uint32_t)(v >> 32));
    enc_wr_be32(p + 4u, (uint32_t)(v & 0xffffffffu));
}

static void enc_wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void enc_wr_le64(uint8_t *p, uint64_t v)
{
    enc_wr_le32(p + 0u, (uint32_t)(v & 0xffffffffu));
    enc_wr_le32(p + 4u, (uint32_t)(v >> 32));
}

/* ---------------- 1. Exact SM8850 VPU 4.0 (iris_vpu33_buf_size) Encoder Sizing ---------------- */

static uint32_t enc_size_bin_bitstream(uint32_t w, uint32_t h, uint32_t rc_mode)
{
    const uint32_t ah32 = enc_align_up(h, 32u);
    const uint32_t aw32 = enc_align_up(w, 32u);
    uint64_t fs = (uint64_t)w * (uint64_t)h * 3ULL;
    const uint32_t mbs = (enc_align_up(ah32, 16u) * enc_align_up(aw32, 16u)) / 256u;

    /* NUM_MBS_720P = (1280/16)*(736/16) = 3680; NUM_MBS_4K = (4096/16)*(2304/16) = 36864 */
    if (mbs < 3680u)
        fs <<= 1;
    else if (mbs <= 36864u)
        fs >>= 2;
    else
        fs >>= 3;

    if (rc_mode == NEZHA_IRIS_ENC_RC_OFF || rc_mode == NEZHA_IRIS_ENC_RC_CQ)
        fs <<= 1;

    fs = (fs * 5ULL) / 4ULL;
    return enc_align_up((uint32_t)fs, 4096u);
}

static uint32_t enc_size_bin(uint32_t w, uint32_t h, uint32_t stage,
                             uint32_t lcu, uint32_t rc_mode)
{
    /* Exact Linux iris_vpu_buffer.c hfi_buffer_bin_enc() with num_vpp_pipes = 2 (SM8850):
     * since num_vpp_pipes <= 2, size_single_pipe = bitbin_size (not / 2). */
    const uint32_t pipes = NEZHA_IRIS_NUM_VPP_PIPES;
    const uint32_t aw = enc_align_up(w, lcu);
    const uint32_t ah = enc_align_up(h, lcu);
    uint32_t bs = enc_align_up(enc_size_bin_bitstream(w, h, rc_mode), 256u);
    uint32_t total_bufs, bitbin;
    if (stage == IRIS_HFI_STAGE_2) {
        total_bufs = 3u;
        bitbin = enc_align_up((uint32_t)(((uint64_t)bs * 17ULL) / 10ULL), 256u);
    } else {
        total_bufs = 1u;
        bitbin = enc_align_up(aw * ah * 3u, 256u);
    }
    uint32_t single = (pipes > 2u) ? (bitbin / 2u) : bitbin;
    single = enc_align_up(single, 256u);
    const uint32_t sao = (64u * (((w + 32u) * (h + 32u)) >> 10)) + 384u;
    single = enc_align_up(sao + single, 256u);
    return enc_align_up(single * pipes, 256u) * total_bufs + 512u;
}

static uint32_t enc_size_comv(uint32_t w, uint32_t h, uint32_t lcu, int is_hevc)
{
    /* Exact Xiaomi SM8850 hfi_buffer_iris4.h HFI_BUFFER_COMV_ENC (colloc_mv + colloc_rc) */
    const uint32_t mb_w = (w + 15u) >> 4;
    const uint32_t mb_h = (h + 15u) >> 4;
    const uint32_t w_lcu = (w + lcu - 1u) / lcu;
    const uint32_t h_lcu = (h + lcu - 1u) / lcu;
    const uint32_t num_lcu = w_lcu * h_lcu;
    const uint32_t mv_one = is_hevc
        ? (16u * ((num_lcu << 2) + 32u))
        : (3u * 16u * (num_lcu + 32u));
    const uint32_t colloc_mv = enc_align_up(mv_one, 256u) * IRIS_HFI_ENC_COMV_COUNT;
    const uint32_t colloc_rc = enc_align_up(((mb_w + 7u) >> 3) * 16u * 2u * mb_h, 256u) * 6u;
    const uint32_t legacy = enc_align_up(num_lcu * (is_hevc ? 256u : 64u), 256u) * IRIS_HFI_ENC_COMV_COUNT + 512u;
    return enc_max_u32(colloc_mv + colloc_rc, legacy);
}

static uint32_t enc_size_non_comv(uint32_t w, uint32_t h, uint32_t lcu, int is_hevc)
{
    /* Ensure >= Xiaomi SM8850 HFI_BUFFER_NON_COMV_H264E/H265E at all resolutions (128x128..4K) */
    const uint32_t pipes = NEZHA_IRIS_NUM_VPP_PIPES;
    const uint32_t wc = enc_align_up(w, lcu);
    const uint32_t hc = enc_align_up(h, lcu);
    const uint32_t mbs = (wc >> 4) * (hc >> 4);
    const uint32_t bse_slice = ((((8192u << 2) + 7u) & ~7u) * 3u);
    const uint32_t slice_cmd = enc_align_up(20480u, 256u);
    const uint32_t sps_pps   = 2048u + 4096u;
    const uint32_t lambda    = 256u * 11u;
    const uint32_t roi       = enc_align_up(mbs * 2u, 256u);
    uint32_t frc = is_hevc ? (wc * hc * 3u / 8u) : (wc * hc / 2u);
    frc = enc_align_up(frc, 256u) * pipes;
    const uint32_t sz = enc_align_up(bse_slice + slice_cmd + sps_pps + lambda + roi + frc + 4096u, 256u);
    return enc_max_u32(sz, 229376u);
}

static uint32_t enc_vpu4x_calc_fe_tlb(uint32_t size_per_lcu, int is_ten_bit)
{
    return is_ten_bit ? (128u * (size_per_lcu + 1u)) : (size_per_lcu * 64u);
}

static uint32_t enc_size_line_vpu4x(uint32_t wc, uint32_t hc, uint32_t lcu, int is_hevc)
{
    /* Exact Linux iris_vpu_buffer.c hfi_vpu4x_buffer_line_enc(is_ten_bit=0, num_vpp_pipes=2) */
    const uint32_t pipes = NEZHA_IRIS_NUM_VPP_PIPES;
    const uint32_t w_lcu = (wc + lcu - 1u) / lcu;
    const int is_ten_bit = 0;

    /* 1. size_se_lb */
    const uint32_t se_tlb = enc_align_up(wc, 256u);
    uint32_t se_llb = is_hevc
        ? (((hc + 31u) / 32u) * 4u * 16u)
        : (((hc + 15u) / 16u) * 5u * 16u);
    se_llb = enc_align_up(se_llb, 32u);
    if (pipes > 1u)
        se_llb = enc_align_up(se_llb + 512u, 256u) * pipes;
    const uint32_t se_lb = enc_align_up(se_tlb + se_llb, 256u);

    /* 2. size_te_lb */
    const uint32_t te_llb_col_rc = enc_align_up((32u * w_lcu) / pipes, 256u) * pipes;
    const uint32_t te_tlb_recon  = enc_align_up((is_ten_bit ? 3u : 2u) * wc, 256u);
    uint32_t te_llb_recon = ((1u + (uint32_t)is_ten_bit) * 3u * hc + pipes - 1u) / pipes;
    te_llb_recon = enc_align_up(te_llb_recon, 256u) * pipes;
    const uint32_t te_lb = enc_align_up(te_llb_recon + te_llb_col_rc + te_tlb_recon, 256u);

    /* 3. size_fe_lb */
    const uint32_t log2_lcu = is_hevc ? 5u : 4u;
    const uint32_t num_cu_h_pipe = ((hc >> log2_lcu) + pipes - 1u) / pipes;
    const uint32_t num_cu_w = wc >> log2_lcu;

    const uint32_t fb_llb_db_ctrl = enc_align_up(
        enc_align_up(enc_vpu4x_calc_fe_tlb(2u, 1), 256u) * num_cu_h_pipe, 256u) * pipes;
    const uint32_t fb_llb_db_luma = enc_align_up(
        enc_align_up(enc_vpu4x_calc_fe_tlb(1u << (log2_lcu - 3u), is_ten_bit), 256u) * num_cu_h_pipe, 256u) * pipes;
    const uint32_t fb_llb_db_chroma = enc_align_up(
        enc_align_up(enc_vpu4x_calc_fe_tlb((1u << (log2_lcu - 4u)) * 2u, is_ten_bit), 256u) * num_cu_h_pipe, 256u) * pipes;

    const uint32_t fe_ctrl1 = enc_align_up(enc_vpu4x_calc_fe_tlb(1u, 1), 256u);
    const uint32_t fb_tlb_db_ctrl  = fe_ctrl1 * num_cu_w;
    const uint32_t fb_llb_sao_ctrl = fe_ctrl1 * num_cu_h_pipe * pipes;
    const uint32_t fb_tlb_sao_ctrl = fe_ctrl1 * num_cu_w;

    const uint32_t fb_tlb_db_luma = enc_align_up(
        enc_vpu4x_calc_fe_tlb((1u << (log2_lcu - 3u)) + 1u, is_ten_bit), 256u) * num_cu_w;
    const uint32_t fb_tlb_db_chroma = enc_align_up(
        enc_vpu4x_calc_fe_tlb(2u * ((1u << (log2_lcu - 4u)) + 1u), is_ten_bit), 256u) * num_cu_w;

    const uint32_t fb_llb_sao_luma   = 256u * pipes;
    const uint32_t fb_llb_sao_chroma = 256u * pipes;
    const uint32_t fb_tlb_sao_luma   = 256u;
    const uint32_t fb_tlb_sao_chroma = 256u;
    const uint32_t fb_lb_top_sdc     = enc_align_up(16u * (wc >> 5), 256u);
    const uint32_t fb_lb_se_ctrl     = enc_align_up(2020u * (wc >> 5), 256u);

    const uint32_t fe_lb = fb_llb_db_ctrl + fb_llb_db_luma + fb_llb_db_chroma +
                           fb_tlb_db_ctrl + fb_tlb_db_luma + fb_tlb_db_chroma +
                           fb_llb_sao_ctrl + fb_llb_sao_luma + fb_llb_sao_chroma +
                           fb_tlb_sao_ctrl + fb_tlb_sao_luma + fb_tlb_sao_chroma +
                           fb_lb_top_sdc + fb_lb_se_ctrl;

    /* 4. size_md_lb */
    const uint32_t md_tlb = enc_align_up(wc, 256u);
    uint32_t md_llb = is_hevc
        ? (((hc + 31u) / 32u) * 4u * 16u)
        : (((hc + 15u) / 16u) * 5u * 16u);
    md_llb = enc_align_up(md_llb, 32u);
    if (pipes > 1u)
        md_llb = enc_align_up(md_llb + 512u, 256u) * pipes;
    md_llb = enc_align_up(md_llb, 256u);
    const uint32_t md_lb = enc_align_up(md_tlb + md_llb, 256u);

    /* 5. size_dma_opb_lb */
    const uint32_t opb_tlb_y = ((wc + 15u) / 16u) * 128u;
    const uint32_t opb_tlb_uv = opb_tlb_y;
    uint32_t opb_wr2_y = enc_align_up((128u * 6u * hc) / 8u, 256u) * pipes;
    uint32_t opb_wr2_uv = opb_wr2_y;
    if (opb_wr2_y < (opb_tlb_y << 1)) opb_wr2_y = opb_tlb_y << 1;
    if (opb_wr2_uv < (opb_tlb_uv << 1)) opb_wr2_uv = opb_tlb_uv << 1;
    const uint32_t dma_opb_lb = enc_align_up(opb_tlb_y + opb_tlb_uv + opb_wr2_y + opb_wr2_uv, 256u);

    /* 6. dse_lb_size */
    const uint32_t dse_lb = enc_align_up(256u + 16u * (wc >> 4), 256u);

    /* 7. SIZE_VPSS_LB_ENC(pipes, hc, wc) — official Xiaomi SM8850 hfi_buffer_iris4.h L2246/L2675:
     * vpss_top_lb = (wc + 1) << 3; vpss_left_lb = (hc << 3) * pipes.
     * Take max with swapped (hc/wc) so both portrait (h > w, e.g. 1200x2608 where Linux's swapped
     * call order undershot vpu40_2v.mbn golden size by 11,264 B) and landscape are always >= FW. */
    const uint32_t m = enc_max_u32(wc, hc);
    const uint32_t t4  = ((((m * 2u) + 3u) >> 2) << 4) + 256u;
    const uint32_t l4  = (((8192u + 3u) >> 2) << 5) + 64u;
    const uint32_t td2 = (((m + 3u) >> 2) << 4) + 256u;
    const uint32_t ld2 = ((((m * 2u) + 3u) >> 2) << 5) + 64u;
    const uint32_t vpss_lb_a = ((wc + 1u) << 3) + ((hc << 3) * pipes);
    const uint32_t vpss_lb_b = ((hc + 1u) << 3) + ((wc << 3) * pipes);
    const uint32_t vpss = enc_align_up((l4 + ld2) * 2u * pipes + (t4 + td2) * 2u +
                                       enc_max_u32(vpss_lb_a, vpss_lb_b), 256u);

    return se_lb + te_lb + fe_lb + md_lb + dma_opb_lb + dse_lb + vpss;
}

static uint32_t enc_size_dpb_ubwc8(uint32_t w, uint32_t h)
{
    /* hfi_buffer_scratch2_enc(w, h, num_ref=1, ten_bit=false) */
    const uint32_t ah32  = enc_align_up(h, 32u);
    const uint32_t ch32  = enc_align_up(h >> 1, 32u);
    const uint32_t aw128 = enc_align_up(w, 128u);
    const uint32_t mstr  = enc_align_up((w + 31u) / 32u, 64u);
    const uint32_t mh    = enc_align_up((h + 7u) / 8u, 16u);
    const uint32_t msz   = enc_align_up(mstr * mh, 4096u);
    const uint32_t one   = (ah32 + ch32) * aw128 + 2u * msz;
    return one * 4u + 4096u; /* num_ref(1) + 3 = 4 */
}

static uint32_t enc_size_output_bitstream(uint32_t w, uint32_t h, uint32_t rc_mode)
{
    const uint32_t aw = enc_align_up(w, 32u);
    const uint32_t ah = enc_align_up(h, 32u);
    const uint64_t area = (uint64_t)aw * (uint64_t)ah;
    uint64_t bs = area * 3ULL;
    const uint64_t yuv = (area * 3ULL) >> 1;

    if (area > 4096ULL * 2176ULL)
        bs >>= 3;
    else if (area > 1280ULL * 720ULL)
        bs >>= 2;

    if ((rc_mode == NEZHA_IRIS_ENC_RC_OFF || rc_mode == NEZHA_IRIS_ENC_RC_CQ) && bs < yuv)
        bs <<= 1;

    return enc_align_up((uint32_t)bs, 4096u);
}

int nezha_iris_vpu40_enc_buf_sizes(uint32_t hfi_codec, uint32_t width, uint32_t height,
                                   uint32_t stage, uint32_t rc_mode,
                                   NezhaIrisEncBufSizes *out)
{
    if (!out) return -22;
    memset(out, 0, sizeof(*out));
    if (hfi_codec != IRIS_HFI_CODEC_ENC_AVC && hfi_codec != IRIS_HFI_CODEC_ENC_HEVC)
        return -22;
    if (!enc_dims_valid(width, height))
        return -22;

    const int is_hevc = (hfi_codec == IRIS_HFI_CODEC_ENC_HEVC);
    const uint32_t lcu = is_hevc ? 32u : 16u;
    const uint32_t cw = enc_align_up(width, lcu);
    const uint32_t ch = enc_align_up(height, lcu);
    const uint32_t eff_stage = (stage == IRIS_HFI_STAGE_1) ? IRIS_HFI_STAGE_1 : IRIS_HFI_STAGE_2;

    out->coded_w = cw;
    out->coded_h = ch;
    out->arp = IRIS_HFI_ENC_ARP_BYTES;
    out->bin = enc_size_bin(cw, ch, eff_stage, lcu, rc_mode);
    out->comv = enc_size_comv(cw, ch, lcu, is_hevc);
    out->non_comv = enc_size_non_comv(cw, ch, lcu, is_hevc);
    out->line = enc_size_line_vpu4x(cw, ch, lcu, is_hevc);
    out->dpb = enc_size_dpb_ubwc8(cw, ch);
    out->bitstream = enc_size_output_bitstream(cw, ch, rc_mode);
    out->bitstream_count = IRIS_HFI_ENC_BITSTREAM_COUNT;

    /* Match VTPV 'Epba' BytesPerRowAlignment=256 so 1080p (1920 -> 2048) matches IOSurface zero-copy
     * natively at PORT_RAW START (vpu40_2v.mbn ignores LINEAR_STRIDE_SCAN changes after START). */
    out->nv12_stride = enc_align_up(width, 256u);
    out->nv12_scan_y = enc_align_up(height, 32u);
    out->nv12_scan_uv = out->nv12_scan_y / 2u;
    out->nv12_size = enc_align_up(out->nv12_stride * (out->nv12_scan_y + out->nv12_scan_uv), 4096u);
    return 0;
}

/* ---------------- 2. Parameter & Color Packing Helpers ---------------- */

uint32_t nezha_iris_enc_pack_color_info(uint32_t primaries, uint32_t transfer,
                                        uint32_t matrix, uint8_t full_range)
{
    uint32_t cdp = 0u;
    uint32_t vstp = 0u;
    uint32_t p = 2u, t = 2u, m = 2u; /* H.273 unspecified = 2 */
    const uint32_t video_format = 5u; /* UNSPECIFIED_COLOR_FORMAT */

    if ((primaries != 0u && primaries != 2u) ||
        (transfer != 0u && transfer != 2u) ||
        (matrix != 0u && matrix != 2u)) {
        cdp = 1u;
        vstp = 1u;
        p = primaries ? primaries : 2u;
        t = transfer ? transfer : 2u;
        m = matrix ? matrix : 2u;
    }
    const uint32_t fr = full_range ? 1u : 0u;
    if (fr)
        vstp = 1u;

    return (m & 0xffu) |
           ((t & 0xffu) << 8) |
           ((p & 0xffu) << 16) |
           ((cdp & 1u) << 24) |
           ((fr & 1u) << 25) |
           ((video_format & 7u) << 26) |
           ((vstp & 1u) << 29);
}

uint32_t nezha_iris_enc_select_stage(uint32_t rc_mode)
{
    if (rc_mode == NEZHA_IRIS_ENC_RC_CBR_CFR || rc_mode == NEZHA_IRIS_ENC_RC_CBR_VFR)
        return IRIS_HFI_STAGE_1;
    return IRIS_HFI_STAGE_2;
}

uint32_t nezha_iris_enc_fps_q16(uint32_t fps_num, uint32_t fps_den)
{
    if (fps_num == 0u) fps_num = 30u;
    if (fps_den == 0u) fps_den = 1u;
    uint64_t q16 = ((uint64_t)fps_num << 16) / (uint64_t)fps_den;
    if (q16 < (1ULL << 16)) q16 = (1ULL << 16);
    if (q16 > (240ULL << 16)) q16 = (240ULL << 16);
    return (uint32_t)q16;
}

uint32_t nezha_iris_enc_default_level(uint32_t codec, uint32_t width, uint32_t height,
                                      uint32_t fps_num, uint32_t fps_den)
{
    const uint64_t pixels = (uint64_t)width * (uint64_t)height;
    const uint32_t fps = (fps_num && fps_den) ? (fps_num / fps_den) : 30u;
    const uint32_t max_dim = enc_max_u32(width, height);

    if (codec == NEZHA_IRIS_ENC_CODEC_HEVC) {
        /* V4L2/HFI HEVC level enum: 3=3.0, 4=3.1, 5=4.0, 6=4.1, 7=5.0, 8=5.1, 9=5.2, 10=6.0 */
        if (pixels > 4096ULL * 2176ULL) return 10u; /* 6.0 (exceeds L5.x MaxLumaPs 8,912,896) */
        if (pixels > 1920ULL * 1088ULL || max_dim > 2048u) {
            if (fps > 60u) return 9u; /* 5.2 (e.g. 120 Hz portrait 1904x3040) */
            return (fps > 30u) ? 8u : 7u; /* 5.1 / 5.0 */
        }
        if (pixels > 1280ULL * 736ULL) return (fps > 30u) ? 6u : 5u; /* 4.1 / 4.0 */
        return 4u; /* 3.1 */
    }
    /* V4L2/HFI H.264 level enum: 8=3.0, 9=3.1, 10=3.2, 11=4.0, 12=4.1, 13=4.2, 14=5.0, 15=5.1, 16=5.2 */
    if (pixels > 1920ULL * 1088ULL || max_dim > 2048u) return (fps > 30u) ? 16u : 15u; /* 5.2 / 5.1 */
    if (pixels > 1280ULL * 736ULL)  return (fps > 30u) ? 13u : 12u; /* 4.2 / 4.1 */
    return 9u; /* 3.1 */
}

/* ---------------- 3. HFIv2 Encoder Property Packet Builders ---------------- */

static void enc_hfi_begin(IrisHfiHeader *hdr, uint32_t session_id, uint32_t header_id)
{
    memset(hdr, 0, sizeof(*hdr));
    hdr->size = (uint32_t)sizeof(IrisHfiHeader);
    hdr->session_id = session_id;
    hdr->header_id = header_id;
    hdr->num_packets = 0u;
}

static int enc_hfi_append(IrisHfiHeader *hdr, uint32_t cap, uint32_t type,
                          uint32_t flags, uint32_t payload_info, uint32_t port,
                          uint32_t packet_id, const void *payload, uint32_t payload_bytes)
{
    const uint32_t pkt_bytes = (uint32_t)sizeof(IrisHfiPacket) + payload_bytes;
    if ((pkt_bytes & 3u) != 0u || hdr->size + pkt_bytes > cap)
        return -28;

    uint8_t *dst = (uint8_t *)hdr + hdr->size;
    IrisHfiPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.size = pkt_bytes;
    pkt.type = type;
    pkt.flags = flags;
    pkt.payload_info = payload_info;
    pkt.port = port;
    pkt.packet_id = packet_id;
    memcpy(dst, &pkt, sizeof(pkt));
    if (payload_bytes && payload)
        memcpy(dst + sizeof(pkt), payload, payload_bytes);
    hdr->num_packets++;
    hdr->size += pkt_bytes;
    return 0;
}

static int enc_hfi_add_u32(NezhaIrisHfi *hfi, IrisHfiHeader *hdr, uint32_t cap,
                           uint32_t prop, uint32_t port, uint32_t pinfo, uint32_t val)
{
    return enc_hfi_append(hdr, cap, prop, 0u, pinfo, port,
                          hfi->packet_id++, &val, (uint32_t)sizeof(val));
}

static int enc_hfi_add_u64(NezhaIrisHfi *hfi, IrisHfiHeader *hdr, uint32_t cap,
                           uint32_t prop, uint32_t port, uint32_t lo, uint32_t hi)
{
    const uint32_t pay[2] = { lo, hi };
    return enc_hfi_append(hdr, cap, prop, 0u, IRIS_HFI_PAYLOAD_64_PACKED, port,
                          hfi->packet_id++, pay, (uint32_t)sizeof(pay));
}

static uint32_t enc_clamp_bitrate(uint32_t br)
{
    if (br == 0u) br = 4000000u;
    if (br > 220000000u) br = 220000000u;
    return br;
}

uint32_t nezha_iris_enc_hfi_build_port_none(NezhaIrisHfi *hfi, uint32_t session_id,
                                            const NezhaIrisEncConfig *cfg,
                                            void *buf, uint32_t cap)
{
    if (!hfi || !cfg || !buf || !session_id) return 0u;
    if (cfg->codec != NEZHA_IRIS_ENC_CODEC_H264 && cfg->codec != NEZHA_IRIS_ENC_CODEC_HEVC)
        return 0u;
    if (cap < sizeof(IrisHfiHeader) + 3u * (sizeof(IrisHfiPacket) + 4u))
        return 0u;

    const uint32_t hfi_codec = (cfg->codec == NEZHA_IRIS_ENC_CODEC_HEVC)
        ? IRIS_HFI_CODEC_ENC_HEVC : IRIS_HFI_CODEC_ENC_AVC;
    const uint32_t stage = nezha_iris_enc_select_stage(cfg->rcMode);

    IrisHfiHeader *hdr = (IrisHfiHeader *)buf;
    enc_hfi_begin(hdr, session_id, hfi->header_id++);
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_CODEC, IRIS_HFI_PORT_NONE,
                        IRIS_HFI_PAYLOAD_U32_ENUM, hfi_codec) != 0)
        return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_STAGE, IRIS_HFI_PORT_NONE,
                        IRIS_HFI_PAYLOAD_U32, stage) != 0)
        return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_PIPE, IRIS_HFI_PORT_NONE,
                        IRIS_HFI_PAYLOAD_U32, NEZHA_IRIS_NUM_VPP_PIPES) != 0)
        return 0u;
    return hdr->size;
}

uint32_t nezha_iris_enc_hfi_build_port_raw(NezhaIrisHfi *hfi, uint32_t session_id,
                                           const NezhaIrisEncConfig *cfg,
                                           uint32_t nv12_stride, uint32_t nv12_scan_y,
                                           void *buf, uint32_t cap)
{
    if (!hfi || !cfg || !buf || !session_id) return 0u;
    if (!enc_dims_valid(cfg->width, cfg->height))
        return 0u;
    if (nv12_stride < cfg->width || nv12_scan_y < cfg->height)
        return 0u;

    const uint32_t raw_res = (cfg->width << 16) | cfg->height;
    const uint32_t y_ss  = (nv12_stride << 16) | nv12_scan_y;
    const uint32_t uv_ss = (nv12_stride << 16) | (nv12_scan_y / 2u);
    const uint32_t color = nezha_iris_enc_pack_color_info(
        cfg->colorPrimaries, cfg->transferFn, cfg->ycbcrMatrix, cfg->fullRange);

    IrisHfiHeader *hdr = (IrisHfiHeader *)buf;
    if (cap < sizeof(IrisHfiHeader)) return 0u;
    enc_hfi_begin(hdr, session_id, hfi->header_id++);

    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_COLOR_FORMAT, IRIS_HFI_PORT_RAW,
                        IRIS_HFI_PAYLOAD_U32_ENUM, IRIS_HFI_COLOR_FMT_NV12) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_RAW_RESOLUTION, IRIS_HFI_PORT_RAW,
                        IRIS_HFI_PAYLOAD_32_PACKED, raw_res) != 0) return 0u;
    if (enc_hfi_add_u64(hfi, hdr, cap, IRIS_HFI_PROP_CROP_OFFSETS, IRIS_HFI_PORT_RAW,
                        0u, 0u) != 0) return 0u;
    if (enc_hfi_add_u64(hfi, hdr, cap, IRIS_HFI_PROP_LINEAR_STRIDE_SCAN, IRIS_HFI_PORT_RAW,
                        y_ss, uv_ss) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_SIGNAL_COLOR_INFO, IRIS_HFI_PORT_RAW,
                        IRIS_HFI_PAYLOAD_32_PACKED, color) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_BUF_HOST_MAX_COUNT, IRIS_HFI_PORT_RAW,
                        IRIS_HFI_PAYLOAD_U32, IRIS_HFI_ENC_HOST_MAX_COUNT) != 0) return 0u;
    /* NOTE: TOTAL_BITRATE, TOTAL_PEAK_BITRATE, and MAX_GOP_FRAMES MUST be sent AFTER
     * build_port_bitstream (BITSTREAM_RES, FRAME_RATE, RATE_CONTROL, TIME_DELTA_RC) and
     * PORT_RAW START (matches Linux iris_venc_streamon_output), otherwise VPU40 RC init
     * ignores/overwrites the initial target bitrate! */

    return hdr->size;
}

uint32_t nezha_iris_enc_hfi_build_port_bitstream(NezhaIrisHfi *hfi, uint32_t session_id,
                                                 const NezhaIrisEncConfig *cfg,
                                                 void *buf, uint32_t cap)
{
    if (!hfi || !cfg || !buf || !session_id) return 0u;
    if (cfg->codec != NEZHA_IRIS_ENC_CODEC_H264 && cfg->codec != NEZHA_IRIS_ENC_CODEC_HEVC)
        return 0u;
    if (!enc_dims_valid(cfg->width, cfg->height))
        return 0u;
    if (cap < sizeof(IrisHfiHeader)) return 0u;

    const int is_hevc = (cfg->codec == NEZHA_IRIS_ENC_CODEC_HEVC);
    const uint32_t align = is_hevc ? 32u : 16u;
    const uint32_t cw = enc_align_up(cfg->width, align);
    const uint32_t ch = enc_align_up(cfg->height, align);
    const uint32_t bs_res = (cw << 16) | ch;
    const uint32_t crop_rb = ((cw - cfg->width) << 16) | (ch - cfg->height);
    const uint32_t fps_q16 = nezha_iris_enc_fps_q16(cfg->fpsNum, cfg->fpsDen);
    const uint32_t prof = is_hevc ? NEZHA_IRIS_ENC_HEVC_PROF_MAIN : cfg->profile;
    const uint32_t lvl = cfg->level
        ? cfg->level
        : nezha_iris_enc_default_level(cfg->codec, cfg->width, cfg->height,
                                       cfg->fpsNum, cfg->fpsDen);

    IrisHfiHeader *hdr = (IrisHfiHeader *)buf;
    enc_hfi_begin(hdr, session_id, hfi->header_id++);

    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_BITSTREAM_RES, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_32_PACKED, bs_res) != 0) return 0u;
    if (enc_hfi_add_u64(hfi, hdr, cap, IRIS_HFI_PROP_CROP_OFFSETS, IRIS_HFI_PORT_BITSTREAM,
                        0u, crop_rb) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_FRAME_RATE, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_Q16, fps_q16) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_PROFILE, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32_ENUM, prof) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_LEVEL, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32_ENUM, lvl) != 0) return 0u;
    if (is_hevc) {
        if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_TIER, IRIS_HFI_PORT_BITSTREAM,
                            IRIS_HFI_PAYLOAD_U32_ENUM, 0u /* HFI_H265_TIER_MAIN */) != 0) return 0u;
    }
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_RATE_CONTROL, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32_ENUM, cfg->rcMode) != 0) return 0u;
    /* CRITICAL: disable time-delta RC so variable PTS intervals never wedge VPU40 RC! */
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_TIME_DELTA_RC, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32, 0u) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_MAX_B_FRAMES, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32, 0u) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_SEQ_HEADER_MODE, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32_ENUM, IRIS_HFI_SEQ_HDR_PREFIX_WITH_SYNC) != 0) return 0u;
    if (!is_hevc) {
        const uint32_t cabac = (prof == NEZHA_IRIS_ENC_H264_PROF_BASELINE ||
                                prof == NEZHA_IRIS_ENC_H264_PROF_CONSTRAINED_BL) ? 0u : 1u;
        if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_CABAC_SESSION, IRIS_HFI_PORT_BITSTREAM,
                            IRIS_HFI_PAYLOAD_U32, cabac) != 0) return 0u;
    }
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_BUF_HOST_MAX_COUNT, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32, IRIS_HFI_ENC_HOST_MAX_COUNT) != 0) return 0u;

    return hdr->size;
}

uint32_t nezha_iris_enc_hfi_build_rc_caps(NezhaIrisHfi *hfi, uint32_t session_id,
                                          const NezhaIrisEncConfig *cfg,
                                          void *buf, uint32_t cap)
{
    if (!hfi || !cfg || !buf || !session_id) return 0u;
    if (cfg->codec != NEZHA_IRIS_ENC_CODEC_H264 && cfg->codec != NEZHA_IRIS_ENC_CODEC_HEVC)
        return 0u;
    if (cap < sizeof(IrisHfiHeader)) return 0u;

    const int is_hevc = (cfg->codec == NEZHA_IRIS_ENC_CODEC_HEVC);
    const uint32_t prof = is_hevc ? NEZHA_IRIS_ENC_HEVC_PROF_MAIN : cfg->profile;
    const uint32_t lvl = cfg->level
        ? cfg->level
        : nezha_iris_enc_default_level(cfg->codec, cfg->width, cfg->height,
                                       cfg->fpsNum, cfg->fpsDen);
    const uint32_t fps_q16 = nezha_iris_enc_fps_q16(cfg->fpsNum, cfg->fpsDen);
    const uint32_t bitrate = enc_clamp_bitrate(cfg->bitrate ? cfg->bitrate : 4000000u);
    const uint32_t gop = cfg->gopFrames ? cfg->gopFrames : 60u;
    const int is_cbr = (cfg->rcMode == NEZHA_IRIS_ENC_RC_CBR_CFR ||
                        cfg->rcMode == NEZHA_IRIS_ENC_RC_CBR_VFR);
    const uint32_t default_vbr_peak = enc_clamp_bitrate(bitrate + (bitrate / 2u));
    const uint32_t peak = is_cbr
        ? enc_clamp_bitrate(cfg->peakBitrate >= bitrate ? cfg->peakBitrate : bitrate)
        : (cfg->peakBitrate ? enc_clamp_bitrate(cfg->peakBitrate >= bitrate ? cfg->peakBitrate : bitrate)
                            : default_vbr_peak);
    /* Full 8-bit QP range [1..51] for I/P/B (enable mask 7 << 24) so VPU40 RC can compress
     * high-entropy content down to 1 Mbps as well as expand up to 10+ Mbps cleanly. */
    const uint32_t min_qp = 1u | (1u << 8) | (1u << 16) | (7u << 24);
    const uint32_t max_qp = 51u | (51u << 8) | (51u << 16) | (7u << 24);

    /* Constant-QP fallback for RC_OFF mode only (vpu40_2v.mbn encRCOffFrameQPCalc). */
    const uint32_t fps = (cfg->fpsNum && cfg->fpsDen)
        ? enc_max_u32(1u, cfg->fpsNum / cfg->fpsDen) : 30u;
    const uint64_t pps = (uint64_t)(cfg->width ? cfg->width : 1280u) *
                         (uint64_t)(cfg->height ? cfg->height : 720u) * (uint64_t)fps;
    const uint64_t bpp_x1000 = pps ? (((uint64_t)bitrate * 1000ULL) / pps) : 100ULL;
    uint32_t iqp, pqp;
    if (bpp_x1000 <= 25ULL)      { iqp = 46u; pqp = 48u; }
    else if (bpp_x1000 <= 50ULL) { iqp = 44u; pqp = 46u; }
    else if (bpp_x1000 <= 80ULL) { iqp = 34u; pqp = 36u; }
    else if (bpp_x1000 <= 120ULL){ iqp = 30u; pqp = 32u; }
    else if (bpp_x1000 <= 200ULL){ iqp = 26u; pqp = 28u; }
    else                         { iqp = 22u; pqp = 24u; }
    const uint32_t init_qp = iqp | (pqp << 8) | (pqp << 16) | (7u << 24);

    IrisHfiHeader *hdr = (IrisHfiHeader *)buf;
    enc_hfi_begin(hdr, session_id, hfi->header_id++);

    /* Matches Linux iris_venc_streamon_input/output apply_caps() + vpu40_2v.mbn validation table:
     * TOTAL_BITRATE, TOTAL_PEAK_BITRATE, MAX_GOP_FRAMES -> PORT_RAW;
     * FRAME_RATE, PROFILE, LEVEL, SEQ_HEADER_MODE, RATE_CONTROL, TIME_DELTA_RC,
     * BITRATE_BOOST, MAINTAIN_MIN_QUALITY, CABAC, MAX_B, MIN/MAX_QP -> PORT_BITSTREAM. */
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_FRAME_RATE, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_Q16, fps_q16) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_PROFILE, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32_ENUM, prof) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_LEVEL, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32_ENUM, lvl) != 0) return 0u;
    if (is_hevc) {
        if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_TIER, IRIS_HFI_PORT_BITSTREAM,
                            IRIS_HFI_PAYLOAD_U32_ENUM, 0u /* HFI_H265_TIER_MAIN */) != 0) return 0u;
    }
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_SEQ_HEADER_MODE, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32_ENUM, IRIS_HFI_SEQ_HDR_PREFIX_WITH_SYNC) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_TOTAL_BITRATE, IRIS_HFI_PORT_RAW,
                        IRIS_HFI_PAYLOAD_U32, bitrate) != 0) return 0u;
    if (peak > 0u) {
        if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_TOTAL_PEAK_BITRATE, IRIS_HFI_PORT_RAW,
                            IRIS_HFI_PAYLOAD_U32, peak) != 0) return 0u;
    }
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_RATE_CONTROL, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32_ENUM, cfg->rcMode) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_TIME_DELTA_RC, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32, 0u) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_CONTENT_ADAPTIVE_CODING, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32, 0u) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_BITRATE_BOOST, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32, 0u) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_MAINTAIN_MIN_QUALITY, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32, 0u) != 0) return 0u;
    if (is_cbr) {
        /* 500 ms HRD VBV buffer (>= 100 ms vpu40_2v.mbn multi-pipe floor) allows dynamic
         * bitrate step increases to ramp promptly while keeping full 4-pipe throughput. */
        if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_VBV_DELAY, IRIS_HFI_PORT_BITSTREAM,
                            IRIS_HFI_PAYLOAD_U32, 500u) != 0) return 0u;
    }
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_MAX_GOP_FRAMES, IRIS_HFI_PORT_RAW,
                        IRIS_HFI_PAYLOAD_U32, gop) != 0) return 0u;
    if (!is_hevc) {
        const uint32_t cabac = (prof == NEZHA_IRIS_ENC_H264_PROF_BASELINE ||
                                prof == NEZHA_IRIS_ENC_H264_PROF_CONSTRAINED_BL) ? 0u : 1u;
        if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_CABAC_SESSION, IRIS_HFI_PORT_BITSTREAM,
                            IRIS_HFI_PAYLOAD_U32, cabac) != 0) return 0u;
    }
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_MAX_B_FRAMES, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_U32, 0u) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_MIN_QP_PACKED, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_32_PACKED, min_qp) != 0) return 0u;
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_MAX_QP_PACKED, IRIS_HFI_PORT_BITSTREAM,
                        IRIS_HFI_PAYLOAD_32_PACKED, max_qp) != 0) return 0u;
    /* Supply bitrate-scaled initial I/P/B QP for all RC modes so Frame 0 starts near
     * steady-state QP instead of blowing firmware default QP (~24) on low-bitrate streams. */
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_QP_PACKED, IRIS_HFI_PORT_RAW,
                        IRIS_HFI_PAYLOAD_32_PACKED, init_qp) != 0) return 0u;

    return hdr->size;
}

uint32_t nezha_iris_enc_hfi_build_comv_count(NezhaIrisHfi *hfi, uint32_t session_id,
                                             uint32_t comv_count,
                                             void *buf, uint32_t cap)
{
    if (!hfi || !buf || !session_id || comv_count == 0u) return 0u;
    if (cap < sizeof(IrisHfiHeader) + sizeof(IrisHfiPacket) + 4u) return 0u;
    IrisHfiHeader *hdr = (IrisHfiHeader *)buf;
    enc_hfi_begin(hdr, session_id, hfi->header_id++);
    if (enc_hfi_add_u32(hfi, hdr, cap, IRIS_HFI_PROP_COMV_BUFFER_COUNT,
                        IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, comv_count) != 0)
        return 0u;
    return hdr->size;
}

uint32_t nezha_iris_enc_hfi_build_dyn_param(NezhaIrisHfi *hfi, uint32_t session_id,
                                            uint32_t param_id, uint64_t value,
                                            void *buf, uint32_t cap)
{
    if (!hfi || !buf || !session_id) return 0u;
    if (cap < sizeof(IrisHfiHeader) + sizeof(IrisHfiPacket) + 4u) return 0u;

    uint32_t prop = 0u, port = IRIS_HFI_PORT_RAW, pinfo = IRIS_HFI_PAYLOAD_U32;
    uint32_t v32 = (uint32_t)value;

    switch (param_id) {
    case NEZHA_IRIS_ENC_PARAM_BITRATE:
        prop = IRIS_HFI_PROP_TOTAL_BITRATE;
        if (v32 == 0u) return 0u;
        v32 = enc_clamp_bitrate(v32);
        break;
    case NEZHA_IRIS_ENC_PARAM_PEAK_BITRATE:
        prop = IRIS_HFI_PROP_TOTAL_PEAK_BITRATE;
        if (v32 == 0u) return 0u;
        v32 = enc_clamp_bitrate(v32);
        break;
    case NEZHA_IRIS_ENC_PARAM_GOP_FRAMES:
        prop = IRIS_HFI_PROP_MAX_GOP_FRAMES;
        if (v32 == 0u) return 0u;
        break;
    case NEZHA_IRIS_ENC_PARAM_FRAME_RATE_Q16:
        prop = IRIS_HFI_PROP_FRAME_RATE;
        port = IRIS_HFI_PORT_BITSTREAM;
        pinfo = IRIS_HFI_PAYLOAD_Q16;
        if (v32 == 0u) return 0u;
        break;
    case NEZHA_IRIS_ENC_PARAM_REQUEST_SYNC_FRAME:
        prop = IRIS_HFI_PROP_REQ_SYNC_FRAME;
        pinfo = IRIS_HFI_PAYLOAD_U32_ENUM;
        v32 = (v32 == IRIS_HFI_SYNC_FRAME_NO_SEQ_HDR)
            ? IRIS_HFI_SYNC_FRAME_NO_SEQ_HDR : IRIS_HFI_SYNC_FRAME_WITH_SEQ_HDR;
        break;
    default:
        return 0u;
    }

    IrisHfiHeader *hdr = (IrisHfiHeader *)buf;
    enc_hfi_begin(hdr, session_id, hfi->header_id++);
    if (enc_hfi_add_u32(hfi, hdr, cap, prop, port, pinfo, v32) != 0)
        return 0u;
    return hdr->size;
}

/* ---------------- 4. Annex-B -> AVCC/HVCC 4B-BE Converter ---------------- */

/* Find next 3-byte (00 00 01) or 4-byte (00 00 00 01) start code at/after pos.
 * Sets *sc_start (start of start code) and *sc_len (3 or 4). Returns 1 if found, 0 if not. */
static int find_start_code(const uint8_t *buf, uint32_t len, uint32_t pos,
                           uint32_t *sc_start, uint32_t *sc_len)
{
    uint32_t i = pos;
    while (i + 3u <= len) {
        if (buf[i] == 0x00u && buf[i + 1u] == 0x00u) {
            if (buf[i + 2u] == 0x01u) {
                *sc_start = i;
                *sc_len = 3u;
                return 1;
            }
            if (i + 4u <= len && buf[i + 2u] == 0x00u && buf[i + 3u] == 0x01u) {
                *sc_start = i;
                *sc_len = 4u;
                return 1;
            }
        }
        ++i;
    }
    return 0;
}

int nezha_iris_enc_annexb_to_avcc(uint32_t codec, const uint8_t *src, uint32_t src_len,
                                  uint8_t *dst, uint32_t dst_cap,
                                  NezhaIrisEncNaluInfo *info)
{
    if (!info) return -22;
    memset(info, 0, sizeof(*info));
    if (!src || src_len < 4u) return -22;
    if (codec != NEZHA_IRIS_ENC_CODEC_H264 && codec != NEZHA_IRIS_ENC_CODEC_HEVC)
        return -22;

    uint32_t sc_start = 0u, sc_len = 0u;
    if (!find_start_code(src, src_len, 0u, &sc_start, &sc_len))
        return -22;

    uint32_t dst_pos = 0u;
    uint32_t nal_start = sc_start + sc_len;
    const int is_hevc = (codec == NEZHA_IRIS_ENC_CODEC_HEVC);

    while (nal_start <= src_len) {
        uint32_t next_sc = src_len;
        uint32_t next_sc_len = 0u;
        const int has_next = find_start_code(src, src_len, nal_start, &next_sc, &next_sc_len);
        uint32_t nal_end = has_next ? next_sc : src_len;

        /* Trim trailing 0x00 bytes before a 3-byte start code (handles 00 00 00 00 01 padding) */
        while (nal_end > nal_start && has_next && src[nal_end - 1u] == 0x00u)
            --nal_end;

        const uint32_t nal_len = nal_end - nal_start;
        if (nal_len == 0u)
            return -22;

        info->nal_count++;
        int is_ps = 0;

        if (is_hevc) {
            if (nal_len < 2u) return -22;
            const uint8_t ntype = (uint8_t)((src[nal_start] >> 1) & 0x3fu);
            if (ntype == 32u) {
                info->has_vps = 1u;
                info->vps_off = nal_start;
                info->vps_len = nal_len;
                is_ps = 1;
            } else if (ntype == 33u) {
                info->has_sps = 1u;
                info->sps_off = nal_start;
                info->sps_len = nal_len;
                is_ps = 1;
            } else if (ntype == 34u) {
                info->has_pps = 1u;
                info->pps_off = nal_start;
                info->pps_len = nal_len;
                is_ps = 1;
            } else if (ntype == 35u) {
                is_ps = 1; /* Strip HEVC AUD so parameter sets stay adjacent to IDR */
            } else if (ntype == 19u || ntype == 20u || ntype == 21u) {
                info->is_keyframe = 1u;
            }
        } else {
            const uint8_t ntype = (uint8_t)(src[nal_start] & 0x1fu);
            if (ntype == 7u) {
                info->has_sps = 1u;
                info->sps_off = nal_start;
                info->sps_len = nal_len;
                is_ps = 1;
            } else if (ntype == 8u) {
                info->has_pps = 1u;
                info->pps_off = nal_start;
                info->pps_len = nal_len;
                is_ps = 1;
            } else if (ntype == 9u) {
                is_ps = 1; /* Strip H.264 AUD so SPS+PPS stay adjacent to IDR */
            } else if (ntype == 5u) {
                info->is_keyframe = 1u;
            }
        }

        if (!is_ps) {
            if (dst) {
                if (nal_len > dst_cap || dst_pos > dst_cap - 4u || nal_len > dst_cap - dst_pos - 4u)
                    return -28;
                enc_wr_be32(dst + dst_pos, nal_len);
                memcpy(dst + dst_pos + 4u, src + nal_start, nal_len);
            }
            dst_pos += 4u + nal_len;
        }

        if (!has_next)
            break;
        nal_start = next_sc + next_sc_len;
        if (nal_start == src_len)
            return -22; /* dangling start code with truncated NALU */
    }

    info->avcc_len = dst_pos;
    return (info->nal_count > 0u) ? 0 : -22;
}

/* ---------------- 5. RBSP Unescape & ISO 14496-15 avcC / hvcC Builders ---------------- */

uint32_t nezha_iris_enc_rbsp_unescape(const uint8_t *nal, uint32_t nal_len,
                                      uint8_t *rbsp, uint32_t rbsp_cap)
{
    if (!nal || !rbsp || nal_len == 0u || rbsp_cap == 0u) return 0u;
    uint32_t out = 0u;
    uint32_t zeros = 0u;

    for (uint32_t i = 0u; i < nal_len; ++i) {
        const uint8_t b = nal[i];
        if (zeros >= 2u && b == 0x03u) {
            zeros = 0u;
            continue;
        }
        if (out >= rbsp_cap) return 0u;
        rbsp[out++] = b;
        if (b == 0x00u) zeros++;
        else zeros = 0u;
    }
    return out;
}

uint32_t nezha_iris_enc_build_avcc(const uint8_t *sps, uint32_t sps_len,
                                   const uint8_t *pps, uint32_t pps_len,
                                   uint8_t *out, uint32_t cap)
{
    if (!sps || !pps || !out) return 0u;
    if (sps_len < 4u || sps_len > 65535u || pps_len < 1u || pps_len > 65535u) return 0u;
    const uint8_t prof_idc = sps[1];
    const int has_high_ext = (prof_idc == 100u || prof_idc == 110u || prof_idc == 122u || prof_idc == 244u);
    const uint32_t total = 11u + sps_len + pps_len + (has_high_ext ? 4u : 0u);
    if (total > cap) return 0u;

    uint32_t pos = 0u;
    out[pos++] = 1u;       /* configurationVersion */
    out[pos++] = sps[1];   /* AVCProfileIndication */
    out[pos++] = sps[2];   /* profile_compatibility */
    out[pos++] = sps[3];   /* AVCLevelIndication */
    out[pos++] = 0xffu;    /* 6 bits '111111' | lengthSizeMinusOne=3 (4B) */
    out[pos++] = 0xe1u;    /* 3 bits '111' | numOfSequenceParameterSets=1 */
    enc_wr_be16(out + pos, (uint16_t)sps_len);
    pos += 2u;
    memcpy(out + pos, sps, sps_len);
    pos += sps_len;
    out[pos++] = 1u;       /* numOfPictureParameterSets=1 */
    enc_wr_be16(out + pos, (uint16_t)pps_len);
    pos += 2u;
    memcpy(out + pos, pps, pps_len);
    pos += pps_len;
    if (has_high_ext) {
        /* ISO 14496-15 §5.3.3.1.2 High/High10/422/444 extension (4:2:0, 8-bit luma/chroma, 0 SPS ext) */
        out[pos++] = 0xfdu; /* 6 bits '111111' | chroma_format=1 (4:2:0) */
        out[pos++] = 0xf8u; /* 5 bits '11111'  | bit_depth_luma_minus8=0 */
        out[pos++] = 0xf8u; /* 5 bits '11111'  | bit_depth_chroma_minus8=0 */
        out[pos++] = 0x00u; /* numOfSequenceParameterSetExt=0 */
    }
    return pos;
}

/* Minimal bitreader for HEVC SPS RBSP metadata extraction. */
typedef struct HevcBits {
    const uint8_t *buf;
    uint32_t       bit_len;
    uint32_t       bit_pos;
} HevcBits;

static int hb_read_bits(HevcBits *b, uint32_t n, uint32_t *out)
{
    if (n > 32u || b->bit_pos + n > b->bit_len) return 0;
    uint32_t v = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        const uint32_t idx = b->bit_pos++;
        v = (v << 1) | ((b->buf[idx >> 3] >> (7u - (idx & 7u))) & 1u);
    }
    if (out) *out = v;
    return 1;
}

static int hb_read_ue(HevcBits *b, uint32_t *out)
{
    uint32_t zeros = 0u;
    uint32_t bit = 0u;
    while (zeros < 31u) {
        if (!hb_read_bits(b, 1u, &bit)) return 0;
        if (bit) break;
        zeros++;
    }
    if (zeros >= 31u) return 0;
    uint32_t rem = 0u;
    if (zeros > 0u && !hb_read_bits(b, zeros, &rem)) return 0;
    if (out) *out = ((1u << zeros) - 1u) + rem;
    return 1;
}

uint32_t nezha_iris_enc_build_hvcc(const uint8_t *vps, uint32_t vps_len,
                                   const uint8_t *sps, uint32_t sps_len,
                                   const uint8_t *pps, uint32_t pps_len,
                                   uint8_t *out, uint32_t cap)
{
    if (!vps || !sps || !pps || !out) return 0u;
    if (vps_len < 2u || vps_len > 65535u ||
        sps_len < 15u || sps_len > 65535u ||
        pps_len < 2u || pps_len > 65535u)
        return 0u;

    const uint32_t total = 23u + (5u + vps_len) + (5u + sps_len) + (5u + pps_len);
    if (total > cap) return 0u;

    /* Unescape HEVC SPS payload (past 2-byte NAL header) to obtain real profile_tier_level. */
    uint8_t rbsp[256];
    const uint32_t unesc_in = (sps_len - 2u < sizeof(rbsp)) ? (sps_len - 2u) : (uint32_t)sizeof(rbsp);
    const uint32_t rbsp_len = nezha_iris_enc_rbsp_unescape(sps + 2u, unesc_in, rbsp, (uint32_t)sizeof(rbsp));
    if (rbsp_len < 13u) return 0u;

    const uint8_t max_sub_layers_m1 = (uint8_t)((rbsp[0] >> 1) & 0x07u);
    const uint8_t temporal_nesting  = (uint8_t)(rbsp[0] & 0x01u);
    const uint8_t num_temp_layers   = (uint8_t)(max_sub_layers_m1 + 1u);

    /* Extract chroma_format_idc & bit depths from RBSP after profile_tier_level (defaults 4:2:0 8-bit). */
    uint32_t chroma_fmt = 1u;
    uint32_t bd_luma_m8 = 0u;
    uint32_t bd_chroma_m8 = 0u;
    {
        HevcBits hb = { rbsp, rbsp_len * 8u, 13u * 8u };
        int ok = 1;
        uint8_t sl_prof[7];
        uint8_t sl_lvl[7];
        memset(sl_prof, 0, sizeof(sl_prof));
        memset(sl_lvl, 0, sizeof(sl_lvl));
        for (uint8_t i = 0u; ok && i < max_sub_layers_m1 && i < 7u; ++i) {
            uint32_t p = 0u, l = 0u;
            ok = hb_read_bits(&hb, 1u, &p) && hb_read_bits(&hb, 1u, &l);
            sl_prof[i] = (uint8_t)p;
            sl_lvl[i] = (uint8_t)l;
        }
        if (ok && max_sub_layers_m1 > 0u) {
            for (uint8_t i = max_sub_layers_m1; ok && i < 8u; ++i)
                ok = hb_read_bits(&hb, 2u, NULL);
        }
        for (uint8_t i = 0u; ok && i < max_sub_layers_m1 && i < 7u; ++i) {
            if (sl_prof[i]) {
                ok = hb_read_bits(&hb, 32u, NULL) &&
                     hb_read_bits(&hb, 32u, NULL) &&
                     hb_read_bits(&hb, 24u, NULL);
            }
            if (ok && sl_lvl[i])
                ok = hb_read_bits(&hb, 8u, NULL);
        }
        uint32_t tmp = 0u, cf = 1u, cwf = 0u, bl = 0u, bc = 0u;
        if (ok && hb_read_ue(&hb, &tmp) && hb_read_ue(&hb, &cf)) {
            if (cf == 3u) ok = hb_read_bits(&hb, 1u, &tmp);
            if (ok && hb_read_ue(&hb, &tmp) && hb_read_ue(&hb, &tmp) && hb_read_bits(&hb, 1u, &cwf)) {
                if (cwf) {
                    ok = hb_read_ue(&hb, &tmp) && hb_read_ue(&hb, &tmp) &&
                         hb_read_ue(&hb, &tmp) && hb_read_ue(&hb, &tmp);
                }
                if (ok && hb_read_ue(&hb, &bl) && hb_read_ue(&hb, &bc)) {
                    chroma_fmt = cf & 3u;
                    bd_luma_m8 = bl & 7u;
                    bd_chroma_m8 = bc & 7u;
                }
            }
        }
    }

    uint32_t pos = 0u;
    out[pos++] = 1u; /* configurationVersion */
    /* Bytes 1..12: general_profile_space|tier|profile_idc (1B), compat (4B), constraint (6B), level_idc (1B) */
    memcpy(out + pos, rbsp + 1u, 12u);
    pos += 12u;
    out[pos++] = 0xf0u; /* 4 bits '1111' | min_spatial_segmentation_idc[11:8]=0 */
    out[pos++] = 0x00u; /* min_spatial_segmentation_idc[7:0]=0 */
    out[pos++] = 0xfcu; /* 6 bits '111111' | parallelismType=0 */
    out[pos++] = (uint8_t)(0xfcu | (chroma_fmt & 3u));
    out[pos++] = (uint8_t)(0xf8u | (bd_luma_m8 & 7u));
    out[pos++] = (uint8_t)(0xf8u | (bd_chroma_m8 & 7u));
    out[pos++] = 0x00u; /* avgFrameRate[15:8]=0 */
    out[pos++] = 0x00u; /* avgFrameRate[7:0]=0 */
    out[pos++] = (uint8_t)(((num_temp_layers & 7u) << 3) |
                           ((temporal_nesting & 1u) << 2) |
                           3u); /* lengthSizeMinusOne=3 (4B) */
    out[pos++] = 3u; /* numOfArrays = 3 (VPS, SPS, PPS) */

    /* Array 0: VPS (type 32) */
    out[pos++] = 0x80u | 32u;
    enc_wr_be16(out + pos, 1u); pos += 2u;
    enc_wr_be16(out + pos, (uint16_t)vps_len); pos += 2u;
    memcpy(out + pos, vps, vps_len); pos += vps_len;

    /* Array 1: SPS (type 33) */
    out[pos++] = 0x80u | 33u;
    enc_wr_be16(out + pos, 1u); pos += 2u;
    enc_wr_be16(out + pos, (uint16_t)sps_len); pos += 2u;
    memcpy(out + pos, sps, sps_len); pos += sps_len;

    /* Array 2: PPS (type 34) */
    out[pos++] = 0x80u | 34u;
    enc_wr_be16(out + pos, 1u); pos += 2u;
    enc_wr_be16(out + pos, (uint16_t)pps_len); pos += 2u;
    memcpy(out + pos, pps, pps_len); pos += pps_len;

    return pos;
}

/* ---------------- 6. Compact Base64 Encoder ---------------- */

uint32_t nezha_iris_enc_base64(const uint8_t *src, uint32_t src_len,
                               char *dst, uint32_t dst_cap)
{
    static const char kB64[65] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!dst || dst_cap == 0u) return 0u;
    if (src_len == 0u) {
        dst[0] = '\0';
        return 0u;
    }
    if (!src) return 0u;
    if (src_len > (UINT32_MAX - 2u) / 4u * 3u) return 0u;

    const uint32_t need = ((src_len + 2u) / 3u) * 4u;
    if (need + 1u > dst_cap) return 0u;

    uint32_t i = 0u, o = 0u;
    while (i + 3u <= src_len) {
        const uint32_t v = ((uint32_t)src[i] << 16) |
                           ((uint32_t)src[i + 1u] << 8) |
                           (uint32_t)src[i + 2u];
        dst[o++] = kB64[(v >> 18) & 0x3fu];
        dst[o++] = kB64[(v >> 12) & 0x3fu];
        dst[o++] = kB64[(v >> 6) & 0x3fu];
        dst[o++] = kB64[v & 0x3fu];
        i += 3u;
    }
    const uint32_t rem = src_len - i;
    if (rem == 1u) {
        const uint32_t v = (uint32_t)src[i] << 16;
        dst[o++] = kB64[(v >> 18) & 0x3fu];
        dst[o++] = kB64[(v >> 12) & 0x3fu];
        dst[o++] = '=';
        dst[o++] = '=';
    } else if (rem == 2u) {
        const uint32_t v = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1u] << 8);
        dst[o++] = kB64[(v >> 18) & 0x3fu];
        dst[o++] = kB64[(v >> 12) & 0x3fu];
        dst[o++] = kB64[(v >> 6) & 0x3fu];
        dst[o++] = '=';
    }
    dst[o] = '\0';
    return o;
}

/* ---------------- 7. VTPV Serialized 'sbuf' Atom Builder ---------------- */

typedef struct AtomBuf {
    uint8_t *buf;
    uint32_t cap;
    uint32_t pos;
    int      err;
} AtomBuf;

static uint32_t ab_open(AtomBuf *a, uint32_t fourcc)
{
    if (a->err || a->cap - a->pos < 8u) {
        a->err = 1;
        return 0u;
    }
    const uint32_t start = a->pos;
    enc_wr_be32(a->buf + start + 0u, 8u);
    enc_wr_be32(a->buf + start + 4u, fourcc);
    a->pos += 8u;
    return start;
}

static void ab_close(AtomBuf *a, uint32_t start)
{
    if (a->err) return;
    enc_wr_be32(a->buf + start, a->pos - start);
}

static void ab_write(AtomBuf *a, const void *data, uint32_t len)
{
    if (a->err || len == 0u) return;
    if (len > a->cap - a->pos) {
        a->err = 1;
        return;
    }
    memcpy(a->buf + a->pos, data, len);
    a->pos += len;
}

static void ab_atom_bytes(AtomBuf *a, uint32_t fourcc, const void *data, uint32_t len)
{
    const uint32_t s = ab_open(a, fourcc);
    ab_write(a, data, len);
    ab_close(a, s);
}

static void ab_atom_le32(AtomBuf *a, uint32_t fourcc, uint32_t val)
{
    uint8_t b[4];
    enc_wr_le32(b, val);
    ab_atom_bytes(a, fourcc, b, 4u);
}

static void ab_atom_strk_plist(AtomBuf *a, const char *str)
{
    static const char kPfx[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><string>";
    static const char kSfx[] = "</string></plist>";
    const uint32_t s = ab_open(a, 0x7374726bu /* 'strk' */);
    ab_write(a, kPfx, (uint32_t)(sizeof(kPfx) - 1u));
    ab_write(a, str, (uint32_t)strlen(str));
    ab_write(a, kSfx, (uint32_t)(sizeof(kSfx) - 1u));
    ab_close(a, s);
}

static void ab_atom_datv_plist(AtomBuf *a, const uint8_t *raw, uint32_t raw_len)
{
    static const char kPfx[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><data>";
    static const char kSfx[] = "</data></plist>";
    const uint32_t s = ab_open(a, 0x64617476u /* 'datv' */);
    ab_write(a, kPfx, (uint32_t)(sizeof(kPfx) - 1u));
    if (!a->err) {
        if (raw_len > (UINT32_MAX - 2u) / 4u * 3u) {
            a->err = 1;
        } else {
            const uint32_t b64_len = ((raw_len + 2u) / 3u) * 4u;
            if (b64_len + 1u > a->cap - a->pos) {
                a->err = 1;
            } else {
                const uint32_t wrote = nezha_iris_enc_base64(
                    raw, raw_len, (char *)(a->buf + a->pos), a->cap - a->pos);
                if (wrote != b64_len) a->err = 1;
                else a->pos += wrote;
            }
        }
    }
    ab_write(a, kSfx, (uint32_t)(sizeof(kSfx) - 1u));
    ab_close(a, s);
}

static void ab_write_cmtime(uint8_t dst[24], const NezhaIrisCmTime *t)
{
    enc_wr_le64(dst + 0u, (uint64_t)t->value);
    enc_wr_le32(dst + 8u, (uint32_t)t->timescale);
    enc_wr_le32(dst + 12u, t->flags);
    enc_wr_le64(dst + 16u, (uint64_t)t->epoch);
}

uint32_t nezha_iris_enc_build_sbuf(const NezhaIrisSbufParams *p, uint8_t *out, uint32_t cap)
{
    if (!p || !out || cap < 64u) return 0u;
    if (p->codec != NEZHA_IRIS_ENC_CODEC_H264 && p->codec != NEZHA_IRIS_ENC_CODEC_HEVC)
        return 0u;
    if (p->width == 0u || p->height == 0u || !p->sdat || p->sdat_len == 0u)
        return 0u;
    if (p->include_fdsc && (!p->config_box || p->config_len == 0u))
        return 0u;

    AtomBuf a = { out, cap, 0u, 0 };
    const uint32_t s_sbuf = ab_open(&a, 0x73627566u /* 'sbuf' */);

    /* 1. Optional 'fdsc' (CMVideoFormatDescription) on first frame / config change */
    if (p->include_fdsc) {
        const int is_hevc = (p->codec == NEZHA_IRIS_ENC_CODEC_HEVC);
        const uint32_t s_fdsc = ab_open(&a, 0x66647363u /* 'fdsc' */);
        ab_atom_le32(&a, 0x6d646961u /* 'mdia' */, 0x76696465u /* 'vide' */);
        {
            uint8_t vdim[8];
            enc_wr_le32(vdim + 0u, p->width);
            enc_wr_le32(vdim + 4u, p->height);
            ab_atom_bytes(&a, 0x7664696du /* 'vdim' */, vdim, 8u);
        }
        ab_atom_le32(&a, 0x636f6463u /* 'codc' */,
                     is_hevc ? 0x68766331u /* 'hvc1' */ : 0x61766331u /* 'avc1' */);

        /* 'extn' -> 'dict' -> 'keyv' [ 'strk'(SampleDescriptionExtensionAtoms),
         *                              'dict' -> 'keyv' [ 'strk'(avcC|hvcC), 'datv'(base64) ] ] */
        const uint32_t s_extn = ab_open(&a, 0x6578746eu /* 'extn' */);
        const uint32_t s_d1   = ab_open(&a, 0x64696374u /* 'dict' */);
        const uint32_t s_kv1  = ab_open(&a, 0x6b657976u /* 'keyv' */);
        ab_atom_strk_plist(&a, "SampleDescriptionExtensionAtoms");
        {
            const uint32_t s_d2  = ab_open(&a, 0x64696374u /* 'dict' */);
            const uint32_t s_kv2 = ab_open(&a, 0x6b657976u /* 'keyv' */);
            ab_atom_strk_plist(&a, is_hevc ? "hvcC" : "avcC");
            ab_atom_datv_plist(&a, p->config_box, p->config_len);
            ab_close(&a, s_kv2);
            ab_close(&a, s_d2);
        }
        ab_close(&a, s_kv1);
        ab_close(&a, s_d1);
        ab_close(&a, s_extn);
        ab_close(&a, s_fdsc);
    }

    /* 2. 'stia': 72-byte LE CMSampleTimingInfo */
    {
        uint8_t stia[72];
        ab_write_cmtime(stia + 0u,  &p->timing.duration);
        ab_write_cmtime(stia + 24u, &p->timing.pts);
        ab_write_cmtime(stia + 48u, &p->timing.dts);
        ab_atom_bytes(&a, 0x73746961u /* 'stia' */, stia, 72u);
    }

    /* 3. 'sdat': 4B-BE length-prefixed AVCC/HVCC NALUs */
    ab_atom_bytes(&a, 0x73646174u /* 'sdat' */, p->sdat, p->sdat_len);

    /* 4. 'nsmp': 4B LE uint32_t = 1 */
    ab_atom_le32(&a, 0x6e736d70u /* 'nsmp' */, 1u);

    /* 5. 'ssiz': 4B LE uint32_t = sdat_len */
    ab_atom_le32(&a, 0x7373697au /* 'ssiz' */, p->sdat_len);

    /* 6. Optional 'sary' on non-keyframe P-frames: NotSync = true */
    if (!p->is_keyframe) {
        static const char kTruePlist[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><true/></plist>";
        const uint32_t s_sary = ab_open(&a, 0x73617279u /* 'sary' */);
        const uint32_t s_aray = ab_open(&a, 0x61726179u /* 'aray' */);
        const uint32_t s_dict = ab_open(&a, 0x64696374u /* 'dict' */);
        const uint32_t s_keyv = ab_open(&a, 0x6b657976u /* 'keyv' */);
        ab_atom_strk_plist(&a, "NotSync");
        ab_atom_bytes(&a, 0x62756c76u /* 'bulv' */, kTruePlist, (uint32_t)(sizeof(kTruePlist) - 1u));
        ab_close(&a, s_keyv);
        ab_close(&a, s_dict);
        ab_close(&a, s_aray);
        ab_close(&a, s_sary);
    }

    ab_close(&a, s_sbuf);
    return a.err ? 0u : a.pos;
}

/* ---------------- 8. VTPV 'Eemt' 16 KiB Fragmentation State Helper ---------------- */

static uint32_t vtpv_add_para(uint8_t *buf, uint32_t pos, uint32_t cap,
                              uint32_t key, uint32_t type,
                              const void *pay, uint32_t pay_len)
{
    if (pay_len > cap || pos > cap - 16u || pay_len > cap - pos - 16u)
        return 0u;
    enc_wr_be32(buf + pos + 0u, 16u + pay_len);
    enc_wr_be32(buf + pos + 4u, 0x70617261u /* 'para' */);
    enc_wr_be32(buf + pos + 8u, key);
    enc_wr_be32(buf + pos + 12u, type);
    if (pay_len && pay)
        memcpy(buf + pos + 16u, pay, pay_len);
    return pos + 16u + pay_len;
}

int nezha_iris_enc_eemt_init(NezhaIrisEemtChunker *ch,
                             const uint8_t guest_uuid[16],
                             uint64_t frame_id,
                             int32_t err,
                             uint32_t encode_info_flags,
                             const uint8_t *release_uuid,
                             const uint8_t *sbuf,
                             uint32_t sbuf_len)
{
    if (!ch || !guest_uuid) return -22;
    if (sbuf_len > 0u && !sbuf) return -22;
    memset(ch, 0, sizeof(*ch));
    memcpy(ch->guest_uuid, guest_uuid, 16u);
    ch->frame_id = frame_id;
    ch->err = err;
    ch->encode_info_flags = encode_info_flags;
    if (release_uuid) {
        ch->has_release_uuid = 1u;
        memcpy(ch->release_uuid, release_uuid, 16u);
    }
    ch->sbuf = sbuf;
    ch->sbuf_len = sbuf_len;
    return 0;
}

uint32_t nezha_iris_enc_eemt_next(NezhaIrisEemtChunker *ch,
                                  uint64_t final_reply_id,
                                  uint8_t *out_pkt,
                                  uint32_t out_cap,
                                  uint8_t *out_is_final)
{
    if (out_is_final) *out_is_final = 0u;
    if (!ch || !out_pkt || ch->done) return 0u;

    const uint32_t limit = (out_cap < NEZHA_IRIS_EEMT_MAX_ENTRY)
        ? out_cap : NEZHA_IRIS_EEMT_MAX_ENTRY;
    /* Chunk 0 metadata: 48(vtpv) + 24(',frm') + 20(',err') + 20(',efl') + 32(',uui'?) */
    const uint32_t meta_bytes = (ch->chunk_idx == 0u)
        ? (NEZHA_IRIS_VTPV_HDR_BYTES + 24u + 20u + 20u + (ch->has_release_uuid ? 32u : 0u))
        : NEZHA_IRIS_VTPV_HDR_BYTES;

    if (ch->sbuf_len == 0u) {
        if (limit < meta_bytes) return 0u;
    } else {
        if (limit < meta_bytes + 17u) return 0u; /* Need room for ',sbf' header + >=1 byte */
    }

    uint32_t take = 0u;
    uint8_t is_final = 1u;
    if (ch->sbuf_len > 0u) {
        const uint32_t rem = ch->sbuf_len - ch->offset;
        uint32_t avail = limit - meta_bytes - 16u;
        if (avail > NEZHA_IRIS_EEMT_CHUNK_LIMIT)
            avail = NEZHA_IRIS_EEMT_CHUNK_LIMIT;
        take = (rem <= avail) ? rem : avail;
        is_final = (ch->offset + take >= ch->sbuf_len) ? 1u : 0u;
    }

    const uint32_t flags = is_final
        ? NEZHA_IRIS_VTPV_FLAG_H2G_REPLY
        : NEZHA_IRIS_VTPV_FLAG_MORE_FRAGS;
    const uint64_t rid = is_final ? final_reply_id : 0u;

    memset(out_pkt, 0, NEZHA_IRIS_VTPV_HDR_BYTES);
    enc_wr_be32(out_pkt + 0x00u, NEZHA_IRIS_VTPV_HDR_BYTES);
    enc_wr_be32(out_pkt + 0x04u, 0x76747076u /* 'vtpv' */);
    enc_wr_be32(out_pkt + 0x08u, 0x45656d74u /* 'Eemt' */);
    enc_wr_be32(out_pkt + 0x0cu, flags);
    memcpy(out_pkt + 0x10u, ch->guest_uuid, 16u);
    enc_wr_be64(out_pkt + 0x20u, rid);
    enc_wr_be64(out_pkt + 0x28u, 0u);

    uint32_t pos = NEZHA_IRIS_VTPV_HDR_BYTES;
    if (ch->chunk_idx == 0u) {
        uint8_t b8[8], b4[4];
        enc_wr_be64(b8, ch->frame_id);
        pos = vtpv_add_para(out_pkt, pos, limit, 0x2c66726du /* ',frm' */,
                            0x3d733634u /* '=s64' */, b8, 8u);
        if (!pos) return 0u;

        enc_wr_be32(b4, (uint32_t)ch->err);
        pos = vtpv_add_para(out_pkt, pos, limit, 0x2c657272u /* ',err' */,
                            0x3d733332u /* '=s32' */, b4, 4u);
        if (!pos) return 0u;

        enc_wr_be32(b4, ch->encode_info_flags);
        pos = vtpv_add_para(out_pkt, pos, limit, 0x2c65666cu /* ',efl' */,
                            0x3d753332u /* '=u32' */, b4, 4u);
        if (!pos) return 0u;

        if (ch->has_release_uuid) {
            pos = vtpv_add_para(out_pkt, pos, limit, 0x2c757569u /* ',uui' */,
                                0x3d757569u /* '=uui' */, ch->release_uuid, 16u);
            if (!pos) return 0u;
        }
    }

    if (take > 0u) {
        pos = vtpv_add_para(out_pkt, pos, limit, 0x2c736266u /* ',sbf' */,
                            0x3d736266u /* '=sbf' */, ch->sbuf + ch->offset, take);
        if (!pos) return 0u;
        ch->offset += take;
    }

    ch->chunk_idx++;
    if (is_final) ch->done = 1u;
    if (out_is_final) *out_is_final = is_final;
    return pos;
}
