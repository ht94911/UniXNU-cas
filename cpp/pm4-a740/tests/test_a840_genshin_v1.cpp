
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

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    test_t2_a840_compressed_descriptors();
    test_t5_t7_a840_fast_sync_and_ccu_guards();
    test_t8_a840_lrz_regs_and_no_a6xx_regs();
    test_t7_t8_a840_gmem_1tile_and_lrz_default_off();
    printf("ALL A840 ASAN/UBSAN VERIFICATION TESTS PASSED!\n");
    return 0;
}
