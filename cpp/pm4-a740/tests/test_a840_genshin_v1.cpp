
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "native_metal/command_batch.h"
#include "pm4_a740/descriptors_a740.h"
#include "pm4_a740/ib_writer.hpp"
#include "pm4_a740/pm4_a740_cabi.h"
#include "pm4_a740/ubwc_a740.h"

using namespace nm::pm4;

static bool ib_contains_reg_write(const std::vector<uint32_t> &words, uint32_t target_reg) {
    size_t i = 0;
    while (i < words.size()) {
        uint32_t hdr = words[i];
        uint32_t pkt_type = (hdr >> 28) & 0xFu;
        if (pkt_type == 4u) {
            uint32_t cnt = hdr & 0x7Fu;
            uint32_t reg = (hdr >> 8) & 0x3FFFFu;
            if (target_reg >= reg && target_reg < reg + cnt) return true;
            i += 1u + cnt;
        } else if (pkt_type == 7u) {
            uint32_t cnt = hdr & 0x7FFFu;
            uint32_t op = (hdr >> 16) & 0x7Fu;
            if (op == 0x5cu) { // CP_CONTEXT_REG_BUNCH: pairs of (reg, val)
                for (uint32_t k = 0; k + 1u < cnt && i + 1u + k < words.size(); k += 2u) {
                    if (words[i + 1u + k] == target_reg) return true;
                }
            }
            i += 1u + cnt;
        } else {
            i += 1u;
        }
    }
    return false;
}

static size_t ib_count_opcode(const std::vector<uint32_t> &words, uint32_t target_opcode) {
    size_t n = 0;
    size_t i = 0;
    while (i < words.size()) {
        uint32_t hdr = words[i];
        uint32_t pkt_type = (hdr >> 28) & 0xFu;
        if (pkt_type == 4u) {
            uint32_t cnt = hdr & 0x7Fu;
            i += 1u + cnt;
        } else if (pkt_type == 7u) {
            uint32_t cnt = hdr & 0x7FFFu;
            uint32_t op = (hdr >> 16) & 0x7Fu;
            if (op == target_opcode) ++n;
            i += 1u + cnt;
        } else {
            i += 1u;
        }
    }
    return n;
}

static void test_t2_a840_compressed_descriptors() {
    const uint32_t fmts[] = {
        NM_FMT_ETC2_RGB8, NM_FMT_ETC2_RGB8_SRGB, NM_FMT_EAC_RGBA8, NM_FMT_EAC_RGBA8_SRGB,
        NM_FMT_EAC_R11_UNORM, NM_FMT_EAC_RG11_SNORM,
        NM_FMT_ASTC_4X4_LDR, NM_FMT_ASTC_4X4_SRGB, NM_FMT_ASTC_4X4_HDR,
        NM_FMT_ASTC_6X6_LDR, NM_FMT_ASTC_8X8_SRGB, NM_FMT_ASTC_12X12_HDR,
    };
    nm_a740_set_descriptor_chip_id(NM_ADRENO840_CHIP_ID);
    uint32_t tested = 0;
    for (uint32_t fmt : fmts) {
        NmA740TextureDescParams p{};
        p.gpu_va = 0x10000000ULL;
        p.width = 128;
        p.height = 128;
        p.depth_or_layers = 1;
        p.mip_levels = 4;
        p.sample_count = 1;
        p.pixel_format = fmt;
        p.layout = NM_LAYOUT_LINEAR;
        p.stride_bytes = 512;
        p.tex_type = NM_A740_TEX_2D;
        uint32_t out[16]{};
        assert(nm_a740_pack_texture_descriptor(&p, out) == NM_EMIT_OK);
        assert(out[0] != 0u);
        assert(out[0] != 0u && out[3] != 0u); // A8XX_TEX_MEMOBJ: dw0=BASE_LO, dw3=FMT

        p.width = 4;
        p.height = 4;
        p.mip_levels = 1;
        p.stride_bytes = 64;
        uint32_t out_small[16]{};
        assert(nm_a740_pack_texture_descriptor(&p, out_small) == NM_EMIT_OK);
        assert(out_small[0] != 0u);
        ++tested;
    }
    printf("[PASS] T2 A840 ETC2/EAC/ASTC descriptors (%u formats x 2 sizes)\n", tested);
}

static void test_t5_t7_a840_fast_sync_and_ccu_guards() {
    IbLimits lim{};
    lim.chip_id = NM_ADRENO840_CHIP_ID;
    lim.max_dwords_per_ib = 4096;
    lim.max_segments = 4;
    lim.emit_ib1_preamble = false;
    IbWriter w(lim);
    assert(w.ensure_budget(512, 0, 0, NM_IB_SEG_CONTAINS_COMPUTE) == NM_EMIT_OK);

    // 1. T5+T7: Fragment->Fragment UCHE FastSync with unrelated dirty CCU must NOT deadlock/drop
    w.mark_dirty(IbWriter::NM_DIRTY_UCHE_WRITE | IbWriter::NM_DIRTY_CCU_COLOR);
    uint32_t b0 = w.word_count();
    assert(w.emit_a740_barrier_ex(true, true, false, NM_STAGE_FRAGMENT, NM_STAGE_FRAGMENT, 0u) == NM_EMIT_OK);
    uint32_t b1 = w.word_count();
    assert(b1 > b0);
    assert((w.dirty_domains() & IbWriter::NM_DIRTY_CCU_COLOR) != 0u);

    // 2. T5: emit_a740_sysmem_pre_color_clear_sync cleans dirty CCU color cleanly
    uint32_t c0 = w.word_count();
    assert(w.emit_a740_sysmem_pre_color_clear_sync() == NM_EMIT_OK);
    uint32_t c1 = w.word_count();
    assert(c1 > c0);
    assert((w.dirty_domains() & IbWriter::NM_DIRTY_CCU_COLOR) == 0u);

    // Second call when clean must emit 0 words
    uint32_t c2 = w.word_count();
    assert(w.emit_a740_sysmem_pre_color_clear_sync() == NM_EMIT_OK);
    assert(w.word_count() == c2);

    SegmentedBatch batch{};
    assert(w.finish(batch) == NM_EMIT_OK);
    std::vector<uint32_t> bar_words(batch.words.begin() + b0, batch.words.begin() + b1);
    size_t wfi_cnt = ib_count_opcode(bar_words, 0x26u); // CP_WAIT_FOR_IDLE
    assert(wfi_cnt == 1u);

    printf("[PASS] T5+T7 A840 broadened SP UCHE FastSync (1-WFI, dirty-CCU safe) & pre-color-clear CCU sync\n");
}

static void test_t8_a840_lrz_regs_and_no_a6xx_regs() {
    IbLimits lim{};
    lim.chip_id = NM_ADRENO840_CHIP_ID;
    lim.max_dwords_per_ib = 4096;
    lim.max_segments = 4;
    lim.emit_ib1_preamble = false;
    IbWriter w(lim);
    assert(w.ensure_budget(512, 0, 0, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);

    NmRenderPassBeginPayload rp{};
    rp.render_width = 1280;
    rp.render_height = 720;
    rp.sample_count = 1;
    rp.has_depth_stencil = 1;
    rp.depth_stencil.va = 0x21000000ULL;
    rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
    rp.depth_stencil.layout = NM_LAYOUT_TILED_6_3;
    rp.depth_stencil.width = 1280;
    rp.depth_stencil.height = 720;
    rp.depth_stencil.stride_bytes = 5120;
    rp.depth_stencil.load_action = NM_LOAD_ACTION_CLEAR;
    rp.depth_stencil.store_action = NM_STORE_ACTION_DONT_CARE;
    float one = 1.0f;
    std::memcpy(&rp.depth_stencil.clear_value[0], &one, sizeof(float));

    // First verify default OFF (unset) returns active=false
    unsetenv("NATIVE_METAL_A840_LRZ");
    NmSysmemLrzState lrz_off{};
    assert(emit_sysmem_lrz_begin(w, 0x20000000ULL, 512u * 1024u, rp, lrz_off) == NM_EMIT_OK);
    assert(!lrz_off.active);

    // Now opt-in via NATIVE_METAL_A840_LRZ=1 and verify exact A8XX registers
    setenv("NATIVE_METAL_A840_LRZ", "1", 1);
    NmSysmemLrzState lrz{};
    assert(emit_sysmem_lrz_begin(w, 0x20000000ULL, 512u * 1024u, rp, lrz) == NM_EMIT_OK);
    unsetenv("NATIVE_METAL_A840_LRZ");
    assert(lrz.active);
    SegmentedBatch batch{};
    assert(w.finish(batch) == NM_EMIT_OK);
    assert(ib_contains_reg_write(batch.words, 0x8104u));
    assert(ib_contains_reg_write(batch.words, 0x8110u));
    assert(!ib_contains_reg_write(batch.words, 0x8106u));
    assert(!ib_contains_reg_write(batch.words, 0x810au));
    printf("[PASS] T8 A840 LRZ writes A8XX 0x8104/0x8110 and NEVER writes A6XX 0x8106/0x810a\n");
}

static std::vector<uint8_t> build_single_rp_batch(const NmRenderPassBeginPayload &rp) {
    std::vector<uint8_t> buf;
    auto push_bytes = [&](const void *p, size_t n) {
        const auto *b = static_cast<const uint8_t *>(p);
        buf.insert(buf.end(), b, b + n);
    };
    const uint32_t cmds_off = sizeof(NmCommandBatchHeader);
    const uint32_t cmds_bytes = 2u * sizeof(NmCommandRecord);
    const uint32_t pay_off = cmds_off + cmds_bytes;

    NmCommandBatchHeader hdr{};
    hdr.magic = NM_COMMAND_BATCH_MAGIC;
    hdr.abi_major = NM_COMMAND_BATCH_ABI_MAJOR;
    hdr.abi_minor = NM_COMMAND_BATCH_ABI_MINOR;
    hdr.header_bytes = sizeof(NmCommandBatchHeader);
    hdr.feature_bits = 1;
    hdr.backend_kind = NM_BACKEND_XNU_ADRENO;
    hdr.flags = NM_BATCH_FLAG_RELEASE_NO_SAMPLING;
    hdr.address_space_generation = 1u;
    hdr.batch_id = 1u;
    hdr.command_count = 2u;
    hdr.commands_offset = cmds_off;
    hdr.commands_bytes = cmds_bytes;
    hdr.resources_offset = pay_off;
    hdr.relocs_offset = pay_off;
    hdr.fences_offset = pay_off;
    hdr.payload_offset = pay_off;
    hdr.payload_bytes = sizeof(rp);
    hdr.total_bytes = pay_off + sizeof(rp);

    NmCommandRecord c0{};
    c0.opcode = NM_CMD_BEGIN_PASS;
    c0.pass_id = 1u;
    c0.payload_offset = 0u;
    c0.payload_bytes = sizeof(rp);
    c0.inline_args[0] = 1u;

    NmCommandRecord c1{};
    c1.opcode = NM_CMD_END_PASS;
    c1.pass_id = 1u;
    c1.inline_args[0] = 1u;

    push_bytes(&hdr, sizeof(hdr));
    push_bytes(&c0, sizeof(c0));
    push_bytes(&c1, sizeof(c1));
    push_bytes(&rp, sizeof(rp));
    uint32_t crc = nm_command_batch_compute_checksum(buf.data(), buf.size());
    std::memcpy(buf.data() + offsetof(NmCommandBatchHeader, checksum), &crc, sizeof(crc));
    return buf;
}

static void test_t7_t8_a840_gmem_1tile_and_lrz_default_off() {
    NmRenderPassBeginPayload rp{};
    rp.render_width = 512;
    rp.render_height = 512;
    rp.sample_count = 1;
    rp.color_count = 1;
    rp.render_mode = NM_RENDER_MODE_GMEM;
    rp.colors[0].va = 0x30000000ULL;
    rp.colors[0].pixel_format = NM_FMT_RGBA8_UNORM;
    rp.colors[0].layout = NM_LAYOUT_TILED_6_3;
    NmA740Tiled63Layout t63{};
    assert(nm_a740_compute_tiled63_layout(512, 512, NM_FMT_RGBA8_UNORM, 1, 1, &t63) == NM_EMIT_OK);
    rp.colors[0].width = 512;
    rp.colors[0].height = 512;
    rp.colors[0].stride_bytes = t63.pixel_pitch;
    rp.colors[0].size_bytes = t63.total_bo_bytes;
    rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
    rp.colors[0].store_action = NM_STORE_ACTION_STORE;

    auto buf = build_single_rp_batch(rp);

    IbLimits lim{};
    lim.chip_id = NM_ADRENO840_CHIP_ID;
    lim.max_dwords_per_ib = 65536;
    lim.max_segments = 16;
    lim.max_bo_refs_per_ib = 256;
    lim.max_relocs_per_ib = 1024;
    lim.enable_gmem_ib2 = true;
    lim.lrz_scratch_va = 0x20000000ULL;
    lim.lrz_scratch_bytes = 512u * 1024u;

    NmPm4PassEmitStats before_stats{};
    nm_pm4_a740_get_pass_emit_stats(&before_stats);

    SegmentedBatch out{};
    {
        assert(nm_command_batch_validate(buf.data(), buf.size(), 1u) == NM_EMIT_OK);
        NmEmitStatus st = emit_command_batch(buf.data(), buf.size(), 1u, lim, out);
        if (st != NM_EMIT_OK) {
            char site[128]{}; uint32_t ci = 0, op = 0;
            nm_pm4_a740_take_last_failure(site, sizeof(site), &ci, &op);
            printf("emit_command_batch failed: st=%d site=%s ci=%u op=%u\n", (int)st, site, ci, op);
        }
        assert(st == NM_EMIT_OK);
    }
    NmPm4PassEmitStats after_gmem{};
    nm_pm4_a740_get_pass_emit_stats(&after_gmem);
    assert(after_gmem.gmem_emitted == before_stats.gmem_emitted + 1u);
    assert(after_gmem.sysmem_emitted == before_stats.sysmem_emitted);

    // Explicit SYSMEM pass with D32F + lrz_scratch_va -> A840 default LRZ must be OFF
    rp.render_mode = NM_RENDER_MODE_SYSMEM;
    rp.has_depth_stencil = 1;
    rp.depth_stencil.va = 0x31000000ULL;
    rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
    rp.depth_stencil.layout = NM_LAYOUT_TILED_6_3;
    NmA740Tiled63Layout dt63{};
    assert(nm_a740_compute_tiled63_layout(512, 512, NM_FMT_DEPTH32_FLOAT, 1, 1, &dt63) == NM_EMIT_OK);
    rp.depth_stencil.width = 512;
    rp.depth_stencil.height = 512;
    rp.depth_stencil.stride_bytes = dt63.pixel_pitch;
    rp.depth_stencil.size_bytes = dt63.total_bo_bytes;
    rp.depth_stencil.load_action = NM_LOAD_ACTION_CLEAR;
    rp.depth_stencil.store_action = NM_STORE_ACTION_DONT_CARE;
    float one = 1.0f;
    std::memcpy(&rp.depth_stencil.clear_value[0], &one, sizeof(float));

    auto buf_sys = build_single_rp_batch(rp);
    SegmentedBatch out_sys{};
    assert(emit_command_batch(buf_sys.data(), buf_sys.size(), 1u, lim, out_sys) == NM_EMIT_OK);
    NmPm4PassEmitStats after_sys{};
    nm_pm4_a740_get_pass_emit_stats(&after_sys);
    assert(after_sys.sysmem_emitted == after_gmem.sysmem_emitted + 1u);
    assert(!ib_contains_reg_write(out_sys.words, 0x8104u));
    assert(!ib_contains_reg_write(out_sys.words, 0x8106u));
    assert(!ib_contains_reg_write(out_sys.words, 0x810au));

    printf("[PASS] T7+T8 A840 1-tile TILED_6_3 stays in 16MiB GMEM (+1 gmem, +0 sysmem) & SYSMEM LRZ defaults OFF\n");
}

static bool ib_contains_event_write7(const std::vector<uint32_t> &words, uint32_t event_id) {
    size_t i = 0;
    while (i < words.size()) {
        const uint32_t hdr = words[i];
        const uint32_t type = (hdr >> 28) & 0xFu;
        if (type == 7u) {
            const uint32_t opcode = (hdr >> 16) & 0x7Fu;
            const uint32_t cnt = hdr & 0x7FFFu;
            if (opcode == CP_EVENT_WRITE7 && cnt >= 1u && i + 1u < words.size()) {
                if ((words[i + 1u] & 0xFFu) == event_id) return true;
            }
            i += 1u + cnt;
        } else if (type == 4u) {
            const uint32_t cnt = hdr & 0x7Fu;
            i += 1u + cnt;
        } else {
            ++i;
        }
    }
    return false;
}

static void test_t11_1_a840_ubwc6_and_indirect_clean_only() {
    nm_a740_set_descriptor_chip_id(NM_ADRENO840_CHIP_ID);
    // 1. All 10 verified 4/8/16-bpp UBWC 6.0 color formats must pack clean A8XX_TEX_MEMOBJ UBWC descriptors.
    const uint16_t safe_fmts[] = {
        NM_FMT_BGRA8_UNORM, NM_FMT_BGRA8_UNORM_SRGB,
        NM_FMT_RGBA8_UNORM, NM_FMT_RGBA8_UNORM_SRGB,
        NM_FMT_RGB10A2_UNORM, NM_FMT_BGR10A2_UNORM,
        NM_FMT_RG11B10_FLOAT, NM_FMT_RGBA16_FLOAT,
        NM_FMT_RGBA16_UNORM, NM_FMT_RGBA32_FLOAT,
    };
    for (uint16_t fmt : safe_fmts) {
        NmA740Ubwc4Layout ubwc{};
        assert(nm_a740_compute_ubwc4_layout(1200, 2608, fmt, 1, 1, 1, &ubwc) == NM_EMIT_OK);
        assert(ubwc.pixel_offset >= 4096u && (ubwc.pixel_offset & 4095u) == 0u);
        NmA740TextureDescParams p{};
        p.gpu_va = 0x40000000ULL;
        p.width = 1200;
        p.height = 2608;
        p.depth_or_layers = 1;
        p.mip_levels = 1;
        p.sample_count = 1;
        p.stride_bytes = ubwc.pixel_pitch;
        p.array_pitch_bytes = ubwc.pixel_layer_size;
        p.pixel_format = fmt;
        p.tex_type = NM_A740_TEX_2D;
        p.layout = NM_LAYOUT_UBWC_4;
        uint32_t dw[16]{};
        assert(nm_a740_pack_texture_descriptor(&p, dw) == NM_EMIT_OK);
        assert((dw[4] & A8XX_TEX_MEMOBJ_4_FLAG) != 0u);
        assert(dw[8] != 0u);
    }

    // 2. A840 UBWC 6.0 GMEM & SYSMEM render pass emission + nm_pm4_a740_get_ubwc_pass_emitted() telemetry.
    NmA740Ubwc4Layout ubwc_rt{};
    assert(nm_a740_compute_ubwc4_layout(512, 512, NM_FMT_BGRA8_UNORM, 1, 1, 1, &ubwc_rt) == NM_EMIT_OK);
    NmRenderPassBeginPayload rp{};
    rp.render_width = 512;
    rp.render_height = 512;
    rp.sample_count = 1;
    rp.color_count = 1;
    rp.render_mode = NM_RENDER_MODE_GMEM;
    rp.colors[0].va = 0x50000000ULL;
    rp.colors[0].width = 512;
    rp.colors[0].height = 512;
    rp.colors[0].stride_bytes = ubwc_rt.pixel_pitch;
    rp.colors[0].size_bytes = ubwc_rt.total_bo_bytes;
    rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp.colors[0].layout = NM_LAYOUT_UBWC_4;
    rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
    rp.colors[0].store_action = NM_STORE_ACTION_STORE;

    IbLimits lim{};
    lim.chip_id = NM_ADRENO840_CHIP_ID;
    lim.max_dwords_per_ib = 65536;
    lim.max_segments = 16;
    lim.max_bo_refs_per_ib = 256;
    lim.max_relocs_per_ib = 1024;
    lim.enable_gmem_ib2 = true;
    lim.emit_ib1_preamble = false;

    const uint64_t ubwc_before = nm_pm4_a740_get_ubwc_pass_emitted();
    auto buf_gmem = build_single_rp_batch(rp);
    SegmentedBatch out_gmem{};
    assert(emit_command_batch(buf_gmem.data(), buf_gmem.size(), 1u, lim, out_gmem) == NM_EMIT_OK);
    assert(nm_pm4_a740_get_ubwc_pass_emitted() == ubwc_before + 1u);

    rp.render_mode = NM_RENDER_MODE_SYSMEM;
    auto buf_sys = build_single_rp_batch(rp);
    SegmentedBatch out_sys{};
    assert(emit_command_batch(buf_sys.data(), buf_sys.size(), 1u, lim, out_sys) == NM_EMIT_OK);
    assert(nm_pm4_a740_get_ubwc_pass_emitted() == ubwc_before + 2u);

    // 3. INDIRECT_READ (resource_hints = 16u) barrier emits CACHE_CLEAN (0x31) WITHOUT CACHE_INVALIDATE7 (0x32).
    IbWriter w(lim);
    assert(w.ensure_budget(64, 0, 0, NM_IB_SEG_CONTAINS_COMPUTE) == NM_EMIT_OK);
    w.mark_dirty(IbWriter::NM_DIRTY_UCHE_WRITE);
    assert(w.emit_a740_barrier_ex(true, true, true, NM_STAGE_COMPUTE, NM_STAGE_TOP_OF_PIPE, 16u) == NM_EMIT_OK);
    SegmentedBatch bar_out{};
    assert(w.finish(bar_out) == NM_EMIT_OK);
    assert(ib_contains_event_write7(bar_out.words, CACHE_CLEAN));
    assert(!ib_contains_event_write7(bar_out.words, CACHE_INVALIDATE7));

    printf("[PASS] T11.1 A840 UBWC 6.0 (10 formats + GMEM/SYSMEM u= counter) & INDIRECT_READ clean-only barrier\n");
}

static uint32_t count_pkt4_reg_writes(const std::vector<uint32_t> &words, uint32_t target_reg, uint32_t *last_val = nullptr) {
    uint32_t hits = 0u;
    size_t i = 0u;
    while (i < words.size()) {
        const uint32_t hdr = words[i];
        const uint32_t type = hdr >> 28u;
        if (type == 4u) {
            const uint32_t cnt = hdr & 0x7Fu;
            const uint32_t reg = (hdr >> 8u) & 0x3FFFFu;
            if (i + 1u + cnt > words.size()) break;
            for (uint32_t k = 0u; k < cnt; ++k) {
                if (reg + k == target_reg) {
                    hits++;
                    if (last_val) *last_val = words[i + 1u + k];
                }
            }
            i += 1u + cnt;
        } else if (type == 7u) {
            const uint32_t cnt = hdr & 0x7FFFu;
            if (i + 1u + cnt > words.size()) break;
            i += 1u + cnt;
        } else {
            break;
        }
    }
    return hits;
}

static uint32_t count_event_write7(const std::vector<uint32_t> &words, enum vgt_event_type ev) {
    uint32_t hits = 0u;
    size_t i = 0u;
    while (i < words.size()) {
        const uint32_t hdr = words[i];
        const uint32_t type = hdr >> 28u;
        if (type == 7u) {
            const uint32_t cnt = hdr & 0x7FFFu;
            const uint32_t op = (hdr >> 16u) & 0x7Fu;
            if (i + 1u + cnt > words.size()) break;
            if (op == CP_EVENT_WRITE7 && cnt >= 1u && (words[i + 1u] & 0xFFu) == static_cast<uint32_t>(ev)) {
                hits++;
            }
            i += 1u + cnt;
        } else if (type == 4u) {
            const uint32_t cnt = hdr & 0x7Fu;
            if (i + 1u + cnt > words.size()) break;
            i += 1u + cnt;
        } else {
            break;
        }
    }
    return hits;
}

static std::vector<uint8_t> build_multi_rp_batch(
    const NmRenderPassBeginPayload &rp1,
    const NmRenderPassBeginPayload &rp2,
    bool insert_barrier,
    bool with_fb_fetch_toggle)
{
    std::vector<uint8_t> payload;
    auto push_pl = [&](const void *data, size_t sz) -> uint32_t {
        const uint32_t off = static_cast<uint32_t>(payload.size());
        const auto *b = static_cast<const uint8_t *>(data);
        payload.insert(payload.end(), b, b + sz);
        return off;
    };

    std::vector<NmCommandRecord> cmds;
    auto add_pass = [&](uint32_t pid, const NmRenderPassBeginPayload &rp, bool fb_toggle) {
        NmCommandRecord bp{};
        bp.opcode = NM_CMD_BEGIN_PASS;
        bp.pass_id = pid;
        bp.inline_args[0] = pid;
        bp.payload_offset = push_pl(&rp, sizeof(rp));
        bp.payload_bytes = sizeof(rp);
        cmds.push_back(bp);

        if (fb_toggle) {
            auto add_bind = [&](uint32_t fb_mask) {
                NmRenderPipelinePayload pl{};
                pl.vs_va = 0x60000000ULL;
                pl.fs_va = 0x60010000ULL + (fb_mask ? 0x1000ULL : 0ULL);
                pl.vs_instrlen = 4u;
                pl.fs_instrlen = 4u;
                pl.fs_flags = (fb_mask & 0xFFu) << 8u;
                pl.mrt0_format = NM_FMT_BGRA8_UNORM;
                pl.color_write_mask = 0xFu;
                pl.sample_count = 1u;
                NmCommandRecord bc{};
                bc.opcode = NM_CMD_BIND_RENDER_PIPELINE;
                bc.pass_id = pid;
                bc.payload_offset = push_pl(&pl, sizeof(pl));
                bc.payload_bytes = sizeof(pl);
                cmds.push_back(bc);

                NmCommandRecord dc{};
                dc.opcode = NM_CMD_DRAW_PRIMITIVES;
                dc.pass_id = pid;
                dc.inline_args[0] = 3u; /* triangles */
                dc.inline_args[1] = (uint64_t{3u} << 32u); /* vstart=0, vcount=3 */
                dc.inline_args[2] = 1u; /* icount=1, binst=0 */
                cmds.push_back(dc);
            };
            add_bind(0u);  /* normal draw: NO_FLUSH */
            add_bind(1u);  /* liquid-glass FB-fetch draw: FLUSH_PER_OVERLAP_AND_OVERWRITE */
            add_bind(0u);  /* normal draw again: NO_FLUSH */
        }

        NmCommandRecord ep{};
        ep.opcode = NM_CMD_END_PASS;
        ep.pass_id = pid;
        ep.inline_args[0] = pid;
        cmds.push_back(ep);
    };

    add_pass(1u, rp1, with_fb_fetch_toggle);
    if (insert_barrier) {
        NmCommandRecord br{};
        br.opcode = NM_CMD_BARRIER;
        br.flags = NM_CMD_FLAG_REQUIRES_CACHE_FLUSH | NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
        cmds.push_back(br);
    }
    add_pass(2u, rp2, false);

    const uint32_t cmds_off = sizeof(NmCommandBatchHeader);
    const uint32_t cmds_bytes = static_cast<uint32_t>(cmds.size() * sizeof(NmCommandRecord));
    const uint32_t pay_off = cmds_off + cmds_bytes;

    NmCommandBatchHeader hdr{};
    hdr.magic = NM_COMMAND_BATCH_MAGIC;
    hdr.abi_major = NM_COMMAND_BATCH_ABI_MAJOR;
    hdr.abi_minor = NM_COMMAND_BATCH_ABI_MINOR;
    hdr.header_bytes = sizeof(NmCommandBatchHeader);
    hdr.feature_bits = 1u;
    hdr.backend_kind = NM_BACKEND_XNU_ADRENO;
    hdr.flags = NM_BATCH_FLAG_RELEASE_NO_SAMPLING;
    hdr.address_space_generation = 1u;
    hdr.batch_id = 1u;
    hdr.command_count = static_cast<uint32_t>(cmds.size());
    hdr.commands_offset = cmds_off;
    hdr.commands_bytes = cmds_bytes;
    hdr.resources_offset = pay_off;
    hdr.relocs_offset = pay_off;
    hdr.fences_offset = pay_off;
    hdr.payload_offset = pay_off;
    hdr.payload_bytes = static_cast<uint32_t>(payload.size());
    hdr.total_bytes = pay_off + hdr.payload_bytes;

    std::vector<uint8_t> out(hdr.total_bytes, 0u);
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    std::memcpy(out.data() + cmds_off, cmds.data(), cmds_bytes);
    if (!payload.empty()) {
        std::memcpy(out.data() + pay_off, payload.data(), payload.size());
    }
    const uint32_t crc = nm_command_batch_compute_checksum(out.data(), out.size());
    std::memcpy(out.data() + offsetof(NmCommandBatchHeader, checksum), &crc, sizeof(crc));
    return out;
}

static void test_t5_a840_gmem_chain_and_scoped_fb_order() {
    nm_a740_set_descriptor_chip_id(NM_ADRENO840_CHIP_ID);
    NmRenderPassBeginPayload rp1{};
    rp1.render_width = 512;
    rp1.render_height = 512;
    rp1.sample_count = 1;
    rp1.color_count = 1;
    rp1.render_mode = NM_RENDER_MODE_GMEM;
    rp1.colors[0].va = 0x51000000ULL;
    rp1.colors[0].width = 512;
    rp1.colors[0].height = 512;
    rp1.colors[0].stride_bytes = 512 * 4;
    rp1.colors[0].size_bytes = 512 * 512 * 4;
    rp1.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp1.colors[0].layout = NM_LAYOUT_LINEAR;
    rp1.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
    rp1.colors[0].store_action = NM_STORE_ACTION_STORE;

    NmRenderPassBeginPayload rp2 = rp1;
    rp2.colors[0].va = 0x52000000ULL;

    IbLimits lim{};
    lim.chip_id = NM_ADRENO840_CHIP_ID;
    lim.max_dwords_per_ib = 65536;
    lim.max_segments = 16;
    lim.max_bo_refs_per_ib = 256;
    lim.max_relocs_per_ib = 1024;
    lim.enable_gmem_ib2 = false; /* inline body so GRAS_SC_CNTL toggles appear directly in IB1 */
    lim.emit_ib1_preamble = false;

    const uint32_t ccu_reg = REG_A8XX_RB_CCU_CACHE_CNTL;
    const uint32_t gras_sc_reg = REG_A8XX_GRAS_SC_CNTL;

    // 1. T5-U1 independent consecutive GMEM passes (no barrier):
    //    RB_CCU_CACHE_CNTL written ONLY TWICE (1 GMEM setup + 1 final SYSMEM restore, NO inter-pass bounce!)
    //    and only 1 CACHE_INVALIDATE7 (at final epilogue, ZERO L2 wipe between independent passes!).
    {
        auto buf = build_multi_rp_batch(rp1, rp2, false, false);
        SegmentedBatch out{};
        assert(emit_command_batch(buf.data(), buf.size(), 1u, lim, out) == NM_EMIT_OK);
        uint32_t last_ccu = 0u;
        const uint32_t ccu_writes = count_pkt4_reg_writes(out.words, ccu_reg, &last_ccu);
        const uint32_t inv_cnt = count_event_write7(out.words, CACHE_INVALIDATE7);
        assert(ccu_writes == 2u);
        assert(last_ccu == NM_A840_CCU_SYSMEM_CNTL);
        assert(inv_cnt <= 1u);
    }

    // 2. T5-U1 dependent consecutive GMEM passes (with NM_CMD_BARRIER between them):
    //    Still only 2 RB_CCU_CACHE_CNTL writes (NO SYSMEM bounce!) and barrier coalesced cleanly.
    {
        auto buf = build_multi_rp_batch(rp1, rp2, true, false);
        SegmentedBatch out{};
        assert(emit_command_batch(buf.data(), buf.size(), 1u, lim, out) == NM_EMIT_OK);
        uint32_t last_ccu = 0u;
        const uint32_t ccu_writes = count_pkt4_reg_writes(out.words, ccu_reg, &last_ccu);
        const uint32_t inv_cnt = count_event_write7(out.words, CACHE_INVALIDATE7);
        assert(ccu_writes == 2u);
        assert(last_ccu == NM_A840_CCU_SYSMEM_CNTL);
        assert(inv_cnt <= 2u);
    }

    // 3. T5-U2 scoped GRAS_SC_CNTL: preamble starts NO_FLUSH, toggles ON for FB-fetch PSO, restores NO_FLUSH for normal PSO!
    {
        auto buf = build_multi_rp_batch(rp1, rp2, false, true);
        SegmentedBatch out{};
        assert(emit_command_batch(buf.data(), buf.size(), 1u, lim, out) == NM_EMIT_OK);
        std::vector<uint32_t> gras_vals;
        size_t i = 0u;
        while (i < out.words.size()) {
            const uint32_t hdr = out.words[i];
            const uint32_t type = hdr >> 28u;
            if (type == 4u) {
                const uint32_t cnt = hdr & 0x7Fu;
                const uint32_t reg = (hdr >> 8u) & 0x3FFFFu;
                for (uint32_t k = 0u; k < cnt && i + 1u + k < out.words.size(); ++k) {
                    if (reg + k == gras_sc_reg) gras_vals.push_back(out.words[i + 1u + k]);
                }
                i += 1u + cnt;
            } else if (type == 7u) {
                i += 1u + (hdr & 0x7FFFu);
            } else {
                break;
            }
        }
        // Pass 1 preamble (NO_FLUSH=0) -> FB-fetch PSO (FLUSH_PER_OVERLAP_AND_OVERWRITE=3) -> normal PSO (NO_FLUSH=0)
        assert(gras_vals.size() >= 3u);
        assert(((gras_vals[0] >> 3u) & 0x3u) == static_cast<uint32_t>(NO_FLUSH));
        assert(((gras_vals[1] >> 3u) & 0x3u) == static_cast<uint32_t>(FLUSH_PER_OVERLAP_AND_OVERWRITE));
        assert(((gras_vals[2] >> 3u) & 0x3u) == static_cast<uint32_t>(NO_FLUSH));
    }

    printf("[PASS] T5-U1/U2 A840 GMEM->GMEM chain (zero CCU bounce, L2 hot) & scoped GRAS_SC_CNTL FB-fetch toggle\n");
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    test_t2_a840_compressed_descriptors();
    test_t5_t7_a840_fast_sync_and_ccu_guards();
    test_t8_a840_lrz_regs_and_no_a6xx_regs();
    test_t7_t8_a840_gmem_1tile_and_lrz_default_off();
    test_t11_1_a840_ubwc6_and_indirect_clean_only();
    test_t5_a840_gmem_chain_and_scoped_fb_order();
    printf("ALL A840 ASAN/UBSAN VERIFICATION TESTS PASSED!\n");
    return 0;
}
