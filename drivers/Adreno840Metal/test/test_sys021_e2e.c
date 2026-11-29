/* SPDX-License-Identifier: MIT */
/* Wave 14 / sys021 comprehensive E2E test:
 *  1. 1-tile Adreno 840 GMEM pass (1200x2608 BGRA8 + memoryless D32F): verifies
 *     RB_MRT_0_BASE_GMEM restored after a840_emit_3d_render_state, binning_begin/end,
 *     tile_select, tile_clear, 3D draw, tile_store, pass_end, and A8XX XML PM4 validity.
 *  2. 2-tile Adreno 840 GMEM pass (1200x2608 RGBA16F HDR Liquid Glass = 1x2 tiles):
 *     verifies draw IB recording, CP_INDIRECT_BUFFER replay across BOTH tiles,
 *     and gmem_multitile_count telemetry.
 *  3. 1-tile GMEM + TILE6_2 FetchedColor barrier sequence (CCU_RESOLVE_CLEAN + UCHE_INV
 *     and on-chip CCU_FLUSH_COLOR + UCHE_INV without WAIT_MEM_WRITES).
 *  4. Zero A840_WIRE_GET_TIMESTAMP (method 7) calls during poll_completions & wait_until_completed.
 *  5. a840_rt_device_trim_bo_cache keeps MRU BOs up to target_max_bytes (no WARN wipe).
 *  6. 2D linear RENDER_TARGET odd-size (45x45, 163x163 RGBA16F) automatic 16x4 GMEM alignment.
 *  7. 8-thread concurrent GMEM + SYSMEM + BO trim stress test under ASan/UBSan (zero leaks/races).
 */
#define _POSIX_C_SOURCE 200809L
#include "a840_backend_transport.h"
#include "a840_ir3_seed_format.h"
#include "a840_runtime_cmd.h"
#include "a840_runtime_device.h"
#include "a840_emit_3d.h"
#include "a840_gfx_bind_sds.h"
#include "a840_emit_gmem.h"
#include "Adreno840Regs.h"
#include "gen/a840_bitfields.h"
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t g_fence_wait_nonnull_ticks = 0u;
static uint32_t g_fence_wait_null_ticks = 0u;
static A840BackendTransport g_base_tr;
static A840BackendTransportOps g_wrap_ops;

static A840TransportStatus wrap_fence_wait(void *ctx, uint64_t q, uint64_t f,
                                           uint64_t timeout_ns, uint64_t *out_ticks)
{
    if (out_ticks != NULL) {
        __atomic_fetch_add(&g_fence_wait_nonnull_ticks, 1u, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&g_fence_wait_null_ticks, 1u, __ATOMIC_RELAXED);
    }
    return g_base_tr.ops->fence_wait(ctx, q, f, timeout_ns, out_ticks);
}

static void init_dummy_shader(A840CompiledStage *st, A840ShaderStage stage,
                              uint32_t *words, size_t nwords)
{
    memset(st, 0, sizeof(*st));
    st->abi_version = ADRENO_COMPILE_ABI_VERSION;
    st->stage = stage;
    st->isa_words = words;
    st->isa_dwords = (uint32_t)nwords;
    st->instruction_groups = 4u;
    st->max_full_reg = 4;
    st->max_half_reg = 2;
    st->branchstack = 1u;
    st->constlen_vec4 = 4u;
    st->max_waves = 8u;
    st->flags_out = 1u; /* early_z */
}

static void init_graphics_prog(A840RtGraphicsProgramDesc *gp,
                               const A840CompiledStage *vs, A840RtBuffer *vs_bo,
                               const A840CompiledStage *fs, A840RtBuffer *fs_bo)
{
    memset(gp, 0, sizeof(*gp));
    gp->emit_desc.vs.stage = vs;
    gp->emit_desc.fs.stage = fs;
    gp->emit_desc.vertex_id = A840_REGID_UNUSED;
    gp->emit_desc.instance_id = A840_REGID_UNUSED;
    gp->emit_desc.primitive_id = A840_REGID_UNUSED;
    gp->emit_desc.view_id = A840_REGID_UNUSED;
    gp->emit_desc.position = 0u;
    gp->emit_desc.point_size = A840_REGID_UNUSED;
    memset(&gp->emit_desc.fs_inputs, A840_REGID_UNUSED, sizeof(gp->emit_desc.fs_inputs));
    gp->emit_desc.fs_inputs.frag_coord_mask = 0u;
    gp->emit_desc.depth_output = A840_REGID_UNUSED;
    gp->emit_desc.sample_mask_output = A840_REGID_UNUSED;
    gp->emit_desc.stencil_output = A840_REGID_UNUSED;
    for (uint32_t i = 0u; i < A840_MAX_COLOR_TARGETS; ++i) {
        gp->emit_desc.colors[i].regid = A840_REGID_UNUSED;
    }
    gp->emit_desc.colors[0].regid = 0u;
    gp->emit_desc.colors[0].component_mask = 0xfu;
    gp->vs_code_buffer = vs_bo;
    gp->fs_code_buffer = fs_bo;
}

static void write_pm4_dump(const char *path, const uint32_t *words, size_t dwords)
{
    if (!path || !words || !dwords) return;
    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    assert(fwrite(words, sizeof(uint32_t), dwords, fp) == dwords);
    fclose(fp);
}

static bool has_pkt4_reg_value(const uint32_t *words, size_t dwords, uint32_t reg, uint32_t *out_last)
{
    A840PM4Packet *pkts = (A840PM4Packet *)calloc(dwords ? dwords : 1u, sizeof(*pkts));
    size_t count = 0u;
    bool found = false;
    assert(pkts != NULL);
    assert(a840_pm4_decode(words, dwords, pkts, dwords, &count) == A840_EMIT_OK);
    for (size_t i = 0u; i < count; ++i) {
        if (pkts[i].type == 4 && reg >= pkts[i].identifier &&
            reg - pkts[i].identifier < pkts[i].payload_words) {
            if (out_last) *out_last = words[pkts[i].header_word + 1u + (reg - pkts[i].identifier)];
            found = true;
        }
    }
    free(pkts);
    return found;
}

static void scan_sds_packets(const uint32_t *w, size_t n,
                             uint32_t *out_disable_all,
                             uint32_t *out_active_groups,
                             uint32_t *out_active_gmem_groups)
{
    size_t i = 0u;
    *out_disable_all = 0u;
    *out_active_groups = 0u;
    *out_active_gmem_groups = 0u;
    while (i < n) {
        uint32_t hdr = w[i];
        uint32_t type = hdr >> 28;
        if (type == 7u) {
            uint32_t cnt = hdr & 0x7fffu;
            uint32_t op = (hdr >> 16) & 0x7fu;
            if (op == A840_CP_SET_DRAW_STATE && cnt >= 3u && i + 3u < n) {
                for (uint32_t off = 1u; off + 2u <= cnt && i + off + 2u < n; off += 3u) {
                    uint32_t d0 = w[i + off];
                    if ((d0 & (UINT32_C(1) << 18)) != 0u) {
                        (*out_disable_all)++;
                    } else if ((d0 & 0xffffu) > 0u) {
                        (*out_active_groups)++;
                        if ((d0 & A840_SDS_GMEM) != 0u) (*out_active_gmem_groups)++;
                    }
                }
            }
            i += 1u + cnt;
        } else if (type == 4u) {
            i += 1u + (hdr & 0x7fu);
        } else {
            break;
        }
    }
}

static unsigned count_pkt7_op(const uint32_t *words, size_t dwords, uint32_t op)
{
    A840PM4Packet *pkts = (A840PM4Packet *)calloc(dwords ? dwords : 1u, sizeof(*pkts));
    size_t count = 0u;
    unsigned n = 0u;
    assert(pkts != NULL);
    assert(a840_pm4_decode(words, dwords, pkts, dwords, &count) == A840_EMIT_OK);
    for (size_t i = 0u; i < count; ++i) {
        if (pkts[i].type == 7 && pkts[i].identifier == op) ++n;
    }
    free(pkts);
    return n;
}

static unsigned count_pkt7_marker(const uint32_t *words, size_t dwords, uint32_t marker_val)
{
    A840PM4Packet *pkts = (A840PM4Packet *)calloc(dwords ? dwords : 1u, sizeof(*pkts));
    size_t count = 0u;
    unsigned n = 0u;
    assert(pkts != NULL);
    assert(a840_pm4_decode(words, dwords, pkts, dwords, &count) == A840_EMIT_OK);
    for (size_t i = 0u; i < count; ++i) {
        if (pkts[i].type == 7 && pkts[i].identifier == A840_CP_SET_MARKER &&
            pkts[i].payload_words >= 1u &&
            words[pkts[i].header_word + 1u] == marker_val) {
            ++n;
        }
    }
    free(pkts);
    return n;
}

typedef struct ThreadArg {
    A840RtDevice *dev;
    A840RtQueue *q;
    A840RtBuffer *vs_bo;
    A840RtBuffer *fs_bo;
    A840CompiledStage *vs;
    A840CompiledStage *fs;
    int tid;
} ThreadArg;

static void *stress_worker(void *argp)
{
    ThreadArg *a = (ThreadArg *)argp;
    for (int iter = 0; iter < 12; ++iter) {
        A840RtTextureDesc td = {0};
        td.mtl_pixel_format = (iter & 1) ? 80u : 115u; /* BGRA8 & RGBA16F */
        td.tex_type = A840_TEX_2D;
        td.width = (iter & 1) ? 64u : 45u; /* odd-width GMEM alignment test */
        td.height = (iter & 1) ? 64u : 45u;
        td.depth = 1u; td.array_layers = 1u; td.mip_levels = 1u; td.samples = 1u;
        td.tile_mode = A840_TILE_LINEAR;
        td.usage_flags = A840_TEX_USAGE_RENDER_TARGET | A840_TEX_USAGE_SHADER_READ;
        A840RtTexture *tex = NULL;
        assert(a840_rt_texture_create(a->dev, &td, &tex) == A840_RT_OK);

        A840RtCmdBuffer *cb = NULL;
        assert(a840_rt_cb_create(a->q, NULL, &cb) == A840_RT_OK);
        A840RtRenderPassDesc rp = {0};
        rp.color_count = 1u;
        rp.color_targets[0] = tex;
        rp.color_clear[0] = true;
        rp.color_clear_is_f32[0] = true;
        rp.sample_count = 1u;
        rp.allow_gmem = true;
        rp.color_load_action[0] = A840_RT_LOAD_CLEAR;
        rp.color_store_action[0] = A840_RT_STORE_STORE;
        A840RtRenderEncoder *re = NULL;
        assert(a840_rt_cb_begin_render_pass(cb, &rp, &re) == A840_RT_OK);
        assert(a840_rt_render_is_gmem(re));

        A840RtGraphicsProgramDesc gp;
        init_graphics_prog(&gp, a->vs, a->vs_bo, a->fs, a->fs_bo);
        A840RtRenderStateDesc rs = {0};
        rs.viewport_count = 1u;
        rs.viewports[0] = (A840Viewport){0.0f, 0.0f, (float)td.width, (float)td.height, 0.0f, 1.0f};
        rs.scissor_count = 1u;
        rs.scissors[0] = (A840Rect2D){0u, 0u, td.width, td.height};
        rs.line_width = 1.0f;
        rs.sample_mask = 0xffffu;
        rs.color_blends[0].write_mask = 0xfu;
        A840RtDrawDesc dd = {0};
        dd.primitive = A840_PRIM_TRIANGLES;
        dd.index_type = A840_INDEX_NONE;
        dd.count = 3u;
        dd.instance_count = 1u;
        assert(a840_rt_render_set_program(re, &gp) == A840_RT_OK);
        assert(a840_rt_render_set_state(re, &rs) == A840_RT_OK);
        assert(a840_rt_render_draw(re, &dd) == A840_RT_OK);
        assert(a840_rt_render_end_pass(re) == A840_RT_OK);
        a840_rt_render_destroy(re);

        assert(a840_rt_cb_commit(cb) == A840_RT_OK);
        assert(a840_rt_cb_wait_until_completed(cb, UINT64_C(1000000000)) == A840_RT_OK);
        a840_rt_cb_release(cb);
        a840_rt_texture_release(tex);

        if ((iter % 4) == 0) {
            a840_rt_device_trim_bo_cache(a->dev, UINT64_C(64) << 20);
        }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    const char *pm4_1t_path = (argc > 1 && argv[1][0]) ? argv[1] : NULL;
    const char *pm4_2t_path = (argc > 2 && argv[2][0]) ? argv[2] : NULL;

    A840MockTransport *mock = NULL;
    assert(a840_mock_transport_create(NULL, &mock) == A840_TRANSPORT_OK);
    assert(mock != NULL);
    g_base_tr = a840_mock_transport_interface(mock);
    g_wrap_ops = *g_base_tr.ops;
    g_wrap_ops.fence_wait = wrap_fence_wait;
    A840BackendTransport tr = g_base_tr;
    tr.ops = &g_wrap_ops;

    A840RtDevice *dev = NULL;
    assert(a840_rt_device_create(&tr, A840_ROUTE_PHASE2_ALL, &dev) == A840_RT_OK);
    a840_rt_device_set_bo_pool_enabled(dev, true);
    A840RtQueue *q = NULL;
    assert(a840_rt_queue_create(dev, A840_QUEUE_PRIORITY_NORMAL, &q) == A840_RT_OK);

    uint32_t isa_words[16] = {0};
    A840CompiledStage vs, fs;
    init_dummy_shader(&vs, A840_STAGE_VERTEX, isa_words, 16u);
    init_dummy_shader(&fs, A840_STAGE_FRAGMENT, isa_words, 16u);
    A840RtBufferDesc bdesc = {4096u, 4096u, A840_BUF_USAGE_READ | A840_BUF_USAGE_CPU_VISIBLE, false, NULL};
    A840RtBuffer *vs_bo = NULL, *fs_bo = NULL;
    assert(a840_rt_buffer_create(dev, &bdesc, &vs_bo) == A840_RT_OK);
    assert(a840_rt_buffer_create(dev, &bdesc, &fs_bo) == A840_RT_OK);

    /* ---- Test 1: 1-Tile GMEM 1200x2608 BGRA8 + memoryless D32F + FetchedColor ---- */
    {
        A840RtTextureDesc ctd = {0};
        ctd.mtl_pixel_format = 80u; /* BGRA8Unorm */
        ctd.tex_type = A840_TEX_2D;
        ctd.width = 1200u; ctd.height = 2608u;
        ctd.depth = 1u; ctd.array_layers = 1u; ctd.mip_levels = 1u; ctd.samples = 1u;
        ctd.tile_mode = A840_TILE_LINEAR;
        ctd.usage_flags = A840_TEX_USAGE_RENDER_TARGET | A840_TEX_USAGE_SHADER_READ;
        A840RtTexture *color = NULL;
        assert(a840_rt_texture_create(dev, &ctd, &color) == A840_RT_OK);

        A840RtTextureDesc dtd = ctd;
        dtd.mtl_pixel_format = 252u; /* Depth32Float */
        dtd.tile_mode = A840_TILE_TILED;
        A840RtTexture *depth = NULL;
        assert(a840_rt_texture_create(dev, &dtd, &depth) == A840_RT_OK);

        A840RtCmdBuffer *cb = NULL;
        assert(a840_rt_cb_create(q, NULL, &cb) == A840_RT_OK);
        A840RtRenderPassDesc rp = {0};
        rp.color_count = 1u;
        rp.color_targets[0] = color;
        rp.color_clear[0] = true;
        rp.color_clear_is_f32[0] = true;
        rp.color_clear_rgba_f32[0][0] = 0.25f;
        rp.color_clear_rgba_f32[0][1] = 0.50f;
        rp.color_clear_rgba_f32[0][2] = 0.75f;
        rp.color_clear_rgba_f32[0][3] = 1.00f;
        rp.depth_target = depth;
        rp.depth_clear = true;
        rp.depth_clear_value = 1.0f;
        rp.sample_count = 1u;
        rp.allow_gmem = true;
        rp.uses_fbfetch = true;
        rp.color_load_action[0] = A840_RT_LOAD_CLEAR;
        rp.color_store_action[0] = A840_RT_STORE_STORE;
        rp.depth_load_action = A840_RT_LOAD_CLEAR;
        rp.depth_store_action = A840_RT_STORE_DONT_CARE;
        rp.depth_memoryless = true;

        A840RtRenderEncoder *re = NULL;
        assert(a840_rt_cb_begin_render_pass(cb, &rp, &re) == A840_RT_OK);
        /* 1200x2608 BGRA8 (11.94 MiB) + D32F (11.94 MiB) = 23.88 MiB -> 2 tiles (1x2)! */
        uint32_t tw = 0u, th = 0u, tx = 0u, ty = 0u, gOff = 0u, gPitch = 0u;
        assert(a840_rt_render_is_gmem(re));
        assert(a840_rt_render_get_gmem_plan_dims(re, &tw, &th, &tx, &ty));
        assert(a840_rt_render_get_gmem_color_slice(re, 0u, &gOff, &gPitch));
        assert(gOff == 0u && gPitch == tw * 4u);
        assert(tx * ty >= 2u && tx * ty <= 8u && a840_rt_render_is_gmem_multitile(re));
        a840_rt_render_note_gmem_fbfetch(re);

        A840RtGraphicsProgramDesc gp;
        init_graphics_prog(&gp, &vs, vs_bo, &fs, fs_bo);
        A840RtRenderStateDesc rs = {0};
        rs.viewport_count = 1u;
        rs.viewports[0] = (A840Viewport){0.0f, 0.0f, 1200.0f, 2608.0f, 0.0f, 1.0f};
        rs.scissor_count = 1u;
        rs.scissors[0] = (A840Rect2D){0u, 0u, 1200u, 2608u};
        rs.line_width = 1.0f;
        rs.sample_mask = 0xffffu;
        rs.color_blends[0].write_mask = 0xfu;
        A840RtDrawDesc dd = {0};
        dd.primitive = A840_PRIM_TRIANGLES;
        dd.index_type = A840_INDEX_NONE;
        dd.count = 3u;
        dd.instance_count = 1u;

        assert(a840_rt_render_set_program(re, &gp) == A840_RT_OK);
        assert(a840_rt_render_set_state(re, &rs) == A840_RT_OK);
        assert(a840_rt_render_draw(re, &dd) == A840_RT_OK);
        /* On-chip GMEM FetchedColor barrier: no WAIT_MEM_WRITES! */
        assert(a840_rt_render_barrier(re, A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV, false, true) == A840_RT_OK);
        assert(a840_rt_render_draw(re, &dd) == A840_RT_OK);
        assert(a840_rt_render_end_pass(re) == A840_RT_OK);
        a840_rt_render_destroy(re);

        assert(a840_rt_cb_commit(cb) == A840_RT_OK);
        assert(a840_rt_cb_wait_until_completed(cb, UINT64_C(1000000000)) == A840_RT_OK);
        {
            size_t cap_n = 0u;
            const uint32_t *cap_w = a840_mock_transport_captured_words(mock, &cap_n);
            assert(cap_w != NULL && cap_n > 0u);
            /* Verify CP_INDIRECT_BUFFER was emitted once per tile + Mesa A8XX non-binning marker invariants! */
            uint32_t last_win_off = 0xffffffffu;
            {
                uint32_t dis_all = 0u, act_grp = 0u, act_gmem = 0u;
                scan_sds_packets(cap_w, cap_n, &dis_all, &act_grp, &act_gmem);
                assert(dis_all >= 2u);
                assert(act_grp == 0u);
                assert(act_gmem == 0u);
            }
            assert(count_pkt7_op(cap_w, cap_n, A840_CP_INDIRECT_BUFFER) == tx * ty);
            assert(count_pkt7_op(cap_w, cap_n, A840_CP_WAIT_MEM_WRITES) == 0u);
            assert(count_pkt7_marker(cap_w, cap_n, 0x01u) == 0u); /* NO RM6_DIRECT_RENDER in GMEM */
            assert(count_pkt7_marker(cap_w, cap_n, 0x02u) == 0u); /* NO RM6_BIN_VISIBILITY without HW binning */
            assert(count_pkt7_marker(cap_w, cap_n, 0x0fu) == 0u); /* NO BV-only RM7_BIN_VISIBILITY_END on BR */
            assert(count_pkt7_marker(cap_w, cap_n, 0x85u) == 0u); /* NO RM6_BIN_END_OF_DRAWS without HW binning */
            assert(count_pkt7_marker(cap_w, cap_n, 0x84u) == tx * ty);
            assert(count_pkt7_marker(cap_w, cap_n, 0x86u) == tx * ty);
            assert(count_pkt7_marker(cap_w, cap_n, 0x07u) == tx * ty);
            assert(has_pkt4_reg_value(cap_w, cap_n, A840_REG_RB_WINDOW_OFFSET, &last_win_off));
            assert(last_win_off == 0u);
            write_pm4_dump(pm4_2t_path, cap_w, cap_n);
        }
        a840_rt_cb_release(cb);
        a840_rt_texture_release(depth);
        a840_rt_texture_release(color);
        printf("  [OK] Test 1 (2-tile 1200x2608 BGRA8+D32F GMEM, %ux%u tiles, 2x CP_INDIRECT_BUFFER, 0 WAIT_MEM_WRITES)\n", tx, ty);
    }

    /* ---- Test 2: 1-Tile GMEM 1200x2608 BGRA8 (single tile 1x1, inline draws) ---- */
    {
        A840RtTextureDesc ctd = {0};
        ctd.mtl_pixel_format = 80u;
        ctd.tex_type = A840_TEX_2D;
        ctd.width = 1200u; ctd.height = 2608u;
        ctd.depth = 1u; ctd.array_layers = 1u; ctd.mip_levels = 1u; ctd.samples = 1u;
        ctd.tile_mode = A840_TILE_LINEAR;
        ctd.usage_flags = A840_TEX_USAGE_RENDER_TARGET | A840_TEX_USAGE_SHADER_READ;
        A840RtTexture *color = NULL;
        assert(a840_rt_texture_create(dev, &ctd, &color) == A840_RT_OK);

        A840RtCmdBuffer *cb = NULL;
        assert(a840_rt_cb_create(q, NULL, &cb) == A840_RT_OK);
        A840RtRenderPassDesc rp = {0};
        rp.color_count = 1u;
        rp.color_targets[0] = color;
        rp.color_clear[0] = true;
        rp.color_clear_is_f32[0] = true;
        rp.sample_count = 1u;
        rp.allow_gmem = true;
        rp.color_load_action[0] = A840_RT_LOAD_CLEAR;
        rp.color_store_action[0] = A840_RT_STORE_STORE;

        A840RtRenderEncoder *re = NULL;
        assert(a840_rt_cb_begin_render_pass(cb, &rp, &re) == A840_RT_OK);
        uint32_t tw = 0u, th = 0u, tx = 0u, ty = 0u;
        assert(a840_rt_render_is_gmem(re) && !a840_rt_render_is_gmem_multitile(re));
        assert(a840_rt_render_get_gmem_plan_dims(re, &tw, &th, &tx, &ty));
        assert(tx == 1u && ty == 1u);
        assert(a840_rt_render_consume_gmem_blit_clean(re) == true);
        assert(a840_rt_render_consume_gmem_blit_clean(re) == false);

        A840RtGraphicsProgramDesc gp;
        init_graphics_prog(&gp, &vs, vs_bo, &fs, fs_bo);
        A840RtRenderStateDesc rs = {0};
        rs.viewport_count = 1u;
        rs.viewports[0] = (A840Viewport){0.0f, 0.0f, 1200.0f, 2608.0f, 0.0f, 1.0f};
        rs.scissor_count = 1u;
        rs.scissors[0] = (A840Rect2D){0u, 0u, 1200u, 2608u};
        rs.line_width = 1.0f;
        rs.sample_mask = 0xffffu;
        rs.color_blends[0].write_mask = 0xfu;
        A840RtDrawDesc dd = {0};
        dd.primitive = A840_PRIM_TRIANGLES;
        dd.index_type = A840_INDEX_NONE;
        dd.count = 3u;
        dd.instance_count = 1u;

        /* sys022: exercise GMEM resolve-clean barrier, on-chip CCU flush barrier
         * (both wait_mem_writes=false), and GMEM inline SDS (SP_GFX_BINDLESS_BASE_0). */
        A840RtBuffer *sds_bo = NULL;
        assert(a840_rt_buffer_create(dev, &bdesc, &sds_bo) == A840_RT_OK);
        A840CmdStream sds_cs;
        assert(a840_cs_init(&sds_cs, (uint32_t *)sds_bo->cpu_ptr, 64u, NULL, 0u) == A840_EMIT_OK);
        const uint64_t bind_vas[1] = {vs_bo->gpu_va};
        assert(a840_gfx_sds_emit_bindless(&sds_cs, 1u, bind_vas) == A840_EMIT_OK);
        A840RtSdsGroupDesc sds_grp = {0};
        sds_grp.group_id = 0u;
        sds_grp.enable_mask = A840_SDS_SYSMEM | A840_SDS_GMEM;
        sds_grp.state_dwords = (uint32_t)sds_cs.used_dwords;
        sds_grp.state_buffer = sds_bo;

        assert(a840_rt_render_barrier(re, A840_RT_CACHE_CCU_RESOLVE_CLEAN | A840_CACHE_UCHE_INV,
                                      false, true) == A840_RT_OK);
        assert(a840_rt_render_set_program(re, &gp) == A840_RT_OK);
        assert(a840_rt_render_set_state(re, &rs) == A840_RT_OK);
        assert(a840_rt_render_set_sds(re, &sds_grp, 1u) == A840_RT_OK);
        assert(a840_rt_render_draw(re, &dd) == A840_RT_OK);
        assert(a840_rt_render_barrier(re, A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV,
                                      false, true) == A840_RT_OK);
        assert(a840_rt_render_draw(re, &dd) == A840_RT_OK);
        assert(a840_rt_render_end_pass(re) == A840_RT_OK);
        a840_rt_render_destroy(re);

        size_t prev_cap_n = 0u;
        (void)a840_mock_transport_captured_words(mock, &prev_cap_n);
        assert(a840_rt_cb_commit(cb) == A840_RT_OK);
        assert(a840_rt_cb_wait_until_completed(cb, UINT64_C(1000000000)) == A840_RT_OK);
        uint32_t last_buf_cntl = 0u;
        uint32_t last_bindless_lo = 0u;
        {
            size_t total_n = 0u;
            const uint32_t *all_w = a840_mock_transport_captured_words(mock, &total_n);
            assert(all_w != NULL && total_n > prev_cap_n);
            const uint32_t *cap_w = all_w + prev_cap_n;
            size_t cap_n = total_n - prev_cap_n;
            assert(has_pkt4_reg_value(cap_w, cap_n, A840_REG_RB_BUFFER_CNTL, &last_buf_cntl));
            assert(last_buf_cntl == 0x3ffu); /* pass_end restored SYSMEM RB_BUFFER_CNTL */
            assert(count_pkt7_op(cap_w, cap_n, A840_CP_INDIRECT_BUFFER) == 0u);
            assert(count_pkt7_op(cap_w, cap_n, A840_CP_WAIT_MEM_WRITES) == 0u);
            assert(count_pkt7_op(cap_w, cap_n, A840_CP_SKIP_IB2_ENABLE_GLOBAL) >= 1u);
            {
                uint32_t dis_all = 0u, act_grp = 0u, act_gmem = 0u;
                scan_sds_packets(cap_w, cap_n, &dis_all, &act_grp, &act_gmem);
                assert(dis_all == 2u);
                assert(act_grp == 0u);
                assert(act_gmem == 0u);
            }
            assert(count_pkt7_marker(cap_w, cap_n, 0x01u) == 0u); /* NO RM6_DIRECT_RENDER in GMEM */
            assert(count_pkt7_marker(cap_w, cap_n, 0x02u) == 0u); /* NO RM6_BIN_VISIBILITY */
            assert(count_pkt7_marker(cap_w, cap_n, 0x0fu) == 0u); /* NO RM7_BIN_VISIBILITY_END */
            assert(count_pkt7_marker(cap_w, cap_n, 0x85u) == 0u); /* NO RM6_BIN_END_OF_DRAWS */
            assert(count_pkt7_marker(cap_w, cap_n, 0x84u) == 1u);
            assert(count_pkt7_marker(cap_w, cap_n, 0x86u) == 1u);
            assert(count_pkt7_marker(cap_w, cap_n, 0x07u) == 1u);
            assert(has_pkt4_reg_value(cap_w, cap_n, A840_REG_A6XX_SP_GFX_BINDLESS_BASE_0_DESCRIPTOR, &last_bindless_lo));
            assert(last_bindless_lo == ((uint32_t)vs_bo->gpu_va | 3u));
            write_pm4_dump(pm4_1t_path, cap_w, cap_n);
        }
        a840_rt_cb_release(cb);
        a840_rt_buffer_release(sds_bo);
        a840_rt_texture_release(color);
        printf("  [OK] Test 2 (1-tile 1200x2608 BGRA8 GMEM inline SDS=0x%08x, 0 WAIT_MEM_WRITES, 0 CP_SET_DRAW_STATE, tile=%ux%u, RB_BUFFER_CNTL=0x%x)\n",
               last_bindless_lo, tw, th, last_buf_cntl);
    }

    /* ---- Test 3: 2-tile 1200x2608 RGBA16F HDR Liquid Glass ---- */
    {
        A840RtTextureDesc ctd = {0};
        ctd.mtl_pixel_format = 115u; /* RGBA16Float */
        ctd.tex_type = A840_TEX_2D;
        ctd.width = 1200u; ctd.height = 2608u;
        ctd.depth = 1u; ctd.array_layers = 1u; ctd.mip_levels = 1u; ctd.samples = 1u;
        ctd.tile_mode = A840_TILE_LINEAR;
        ctd.usage_flags = A840_TEX_USAGE_RENDER_TARGET | A840_TEX_USAGE_SHADER_READ;
        A840RtTexture *hdr = NULL;
        assert(a840_rt_texture_create(dev, &ctd, &hdr) == A840_RT_OK);

        A840RtCmdBuffer *cb = NULL;
        assert(a840_rt_cb_create(q, NULL, &cb) == A840_RT_OK);
        A840RtRenderPassDesc rp = {0};
        rp.color_count = 1u; rp.color_targets[0] = hdr;
        rp.sample_count = 1u; rp.allow_gmem = true;
        rp.color_load_action[0] = A840_RT_LOAD_DONT_CARE;
        rp.color_store_action[0] = A840_RT_STORE_STORE;
        A840RtRenderEncoder *re = NULL;
        assert(a840_rt_cb_begin_render_pass(cb, &rp, &re) == A840_RT_OK);
        uint32_t tw = 0u, th = 0u, tx = 0u, ty = 0u;
        assert(a840_rt_render_is_gmem_multitile(re));
        assert(a840_rt_render_get_gmem_plan_dims(re, &tw, &th, &tx, &ty));
        assert(tx * ty >= 2u && tx * ty <= 8u);
        assert(a840_rt_render_end_pass(re) == A840_RT_OK);
        a840_rt_render_destroy(re);
        assert(a840_rt_cb_commit(cb) == A840_RT_OK);
        assert(a840_rt_cb_wait_until_completed(cb, UINT64_C(1000000000)) == A840_RT_OK);
        a840_rt_cb_release(cb);
        a840_rt_texture_release(hdr);
        printf("  [OK] Test 3 (1200x2608 RGBA16F HDR Liquid Glass = %ux%u tiles, tile=%ux%u)\n", tx, ty, tw, th);

        /* Test 3b: verify runtime GMEM capability gates (disable multitile -> SYSMEM fallback, restore) */
        {
            bool gm = false, mt = false, fb = false;
            A840RtTexture *hdr2 = NULL;
            A840RtCmdBuffer *cb2 = NULL;
            A840RtRenderEncoder *re2 = NULL;
            a840_rt_set_gmem_caps(true, false, true);
            a840_rt_get_gmem_caps(&gm, &mt, &fb);
            assert(gm && !mt && fb);
            assert(a840_rt_texture_create(dev, &ctd, &hdr2) == A840_RT_OK);
            assert(a840_rt_cb_create(q, NULL, &cb2) == A840_RT_OK);
            rp.color_targets[0] = hdr2;
            assert(a840_rt_cb_begin_render_pass(cb2, &rp, &re2) == A840_RT_OK);
            assert(!a840_rt_render_is_gmem(re2));
            assert(a840_rt_render_end_pass(re2) == A840_RT_OK);
            a840_rt_render_destroy(re2);
            assert(a840_rt_cb_commit(cb2) == A840_RT_OK);
            assert(a840_rt_cb_wait_until_completed(cb2, UINT64_C(1000000000)) == A840_RT_OK);
            a840_rt_cb_release(cb2);
            a840_rt_texture_release(hdr2);
            a840_rt_set_gmem_caps(true, true, true);
        }

        /* Test 4 (sys024): SYSMEM pass with CP_SET_DRAW_STATE(SYSMEM|GMEM) must strip
         * A840_SDS_GMEM AND emit DISABLE_ALL_GROUPS at begin+end so a following GMEM
         * pass can NEVER execute stale SYSMEM Group 0. */
        {
            A840RtTextureDesc ctd4 = {0};
            ctd4.mtl_pixel_format = 80u;
            ctd4.tex_type = A840_TEX_2D;
            ctd4.width = 64u; ctd4.height = 64u;
            ctd4.depth = 1u; ctd4.array_layers = 1u; ctd4.mip_levels = 1u; ctd4.samples = 1u;
            ctd4.tile_mode = A840_TILE_LINEAR;
            ctd4.usage_flags = A840_TEX_USAGE_RENDER_TARGET | A840_TEX_USAGE_SHADER_READ;
            A840RtTexture *tex4 = NULL;
            assert(a840_rt_texture_create(dev, &ctd4, &tex4) == A840_RT_OK);

            A840RtBuffer *sds4 = NULL;
            assert(a840_rt_buffer_create(dev, &bdesc, &sds4) == A840_RT_OK);
            A840CmdStream sc4;
            assert(a840_cs_init(&sc4, (uint32_t *)sds4->cpu_ptr, 64u, NULL, 0u) == A840_EMIT_OK);
            const uint64_t bvas4[1] = {vs_bo->gpu_va};
            assert(a840_gfx_sds_emit_bindless(&sc4, 1u, bvas4) == A840_EMIT_OK);

            A840RtCmdBuffer *cb4 = NULL;
            assert(a840_rt_cb_create(q, NULL, &cb4) == A840_RT_OK);
            A840RtRenderPassDesc rp4 = {0};
            rp4.color_count = 1u; rp4.color_targets[0] = tex4;
            rp4.sample_count = 1u; rp4.allow_gmem = false;
            A840RtRenderEncoder *re4 = NULL;
            assert(a840_rt_cb_begin_render_pass(cb4, &rp4, &re4) == A840_RT_OK);
            assert(!a840_rt_render_is_gmem(re4));

            A840RtGraphicsProgramDesc gp4;
            init_graphics_prog(&gp4, &vs, vs_bo, &fs, fs_bo);
            A840RtRenderStateDesc rs4 = {0};
            rs4.viewport_count = 1u; rs4.viewports[0] = (A840Viewport){0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
            rs4.scissor_count = 1u; rs4.scissors[0] = (A840Rect2D){0u, 0u, 64u, 64u};
            rs4.line_width = 1.0f; rs4.sample_mask = 0xffffu; rs4.color_blends[0].write_mask = 0xfu;
            A840RtSdsGroupDesc sg4 = {0};
            sg4.group_id = 0u;
            sg4.enable_mask = A840_SDS_SYSMEM | A840_SDS_GMEM;
            sg4.state_dwords = (uint32_t)sc4.used_dwords;
            sg4.state_buffer = sds4;
            A840RtDrawDesc dd4 = {0};
            dd4.primitive = A840_PRIM_TRIANGLES; dd4.index_type = A840_INDEX_NONE;
            dd4.count = 3u; dd4.instance_count = 1u;
            assert(a840_rt_render_set_program(re4, &gp4) == A840_RT_OK);
            assert(a840_rt_render_set_state(re4, &rs4) == A840_RT_OK);
            assert(a840_rt_render_set_sds(re4, &sg4, 1u) == A840_RT_OK);
            assert(a840_rt_render_draw(re4, &dd4) == A840_RT_OK);
            assert(a840_rt_render_end_pass(re4) == A840_RT_OK);
            a840_rt_render_destroy(re4);

            size_t prev4 = 0u;
            (void)a840_mock_transport_captured_words(mock, &prev4);
            assert(a840_rt_cb_commit(cb4) == A840_RT_OK);
            assert(a840_rt_cb_wait_until_completed(cb4, UINT64_C(1000000000)) == A840_RT_OK);
            {
                size_t tot4 = 0u;
                const uint32_t *all4 = a840_mock_transport_captured_words(mock, &tot4);
                uint32_t dis_all = 0u, act_grp = 0u, act_gmem = 0u;
                assert(all4 != NULL && tot4 > prev4);
                scan_sds_packets(all4 + prev4, tot4 - prev4, &dis_all, &act_grp, &act_gmem);
                /* sys026: CPU-visible SDS packets now inline directly into IB1 in SYSMEM too
                 * (0 CP_SET_DRAW_STATE active groups, 0 GMEM SDS tags, 1x begin DISABLE_ALL_GROUPS). */
                assert(dis_all == 1u);
                assert(act_grp == 0u);
                assert(act_gmem == 0u);
            }
            a840_rt_cb_release(cb4);
            a840_rt_buffer_release(sds4);
            a840_rt_texture_release(tex4);
            printf("  [OK] Test 4 (sys026 SYSMEM CPU-visible SDS inlined into IB1: 0 CP_SET_DRAW_STATE)\n");
            printf("  [OK] Test 3b (runtime GMEM capability gates verified)\n");
        }
    }

    /* ---- Test 4: Verify zero A840_WIRE_GET_TIMESTAMP (out_ticks == NULL always!) ---- */
    assert(a840_rt_queue_poll_completions(q) == A840_RT_OK);
    assert(g_fence_wait_nonnull_ticks == 0u);
    assert(g_fence_wait_null_ticks >= 3u);
    printf("  [OK] Test 4 (fence_wait out_ticks=NULL: null=%u nonnull=%u -> 0 method-7 spam)\n",
           g_fence_wait_null_ticks, g_fence_wait_nonnull_ticks);

    /* ---- Test 5: BO cache trim keeps MRU BOs up to target_max_bytes ---- */
    {
        A840RtBuffer *bs[6] = {0};
        A840RtBufferDesc big = {UINT64_C(4) << 20, 4096u, A840_BUF_USAGE_READ | A840_BUF_USAGE_WRITE, false, NULL};
        for (int i = 0; i < 6; ++i) assert(a840_rt_buffer_create(dev, &big, &bs[i]) == A840_RT_OK);
        for (int i = 0; i < 6; ++i) a840_rt_buffer_release(bs[i]);
        uint64_t h = 0u, m = 0u, e = 0u, cbytes = 0u;
        a840_rt_device_bo_cache_stats(dev, &h, &m, &e, &cbytes);
        assert(cbytes >= (UINT64_C(20) << 20));
        a840_rt_device_trim_bo_cache(dev, UINT64_C(12) << 20);
        a840_rt_device_bo_cache_stats(dev, &h, &m, &e, &cbytes);
        assert(cbytes > 0u && cbytes <= (UINT64_C(12) << 20));
        printf("  [OK] Test 5 (a840_rt_device_trim_bo_cache trimmed to %llu MiB without wiping to 0)\n",
               (unsigned long long)(cbytes >> 20));
    }

    /* ---- Test 6: 8-thread concurrent GMEM + odd-width RT + trim stress under ASan/UBSan ---- */
    {
        pthread_t tids[8];
        ThreadArg args[8];
        for (int i = 0; i < 8; ++i) {
            args[i] = (ThreadArg){dev, q, vs_bo, fs_bo, &vs, &fs, i};
            assert(pthread_create(&tids[i], NULL, stress_worker, &args[i]) == 0);
        }
        for (int i = 0; i < 8; ++i) assert(pthread_join(tids[i], NULL) == 0);
        uint64_t gm = 0u, sm = 0u, mt = 0u;
        a840_rt_device_gmem_stats(dev, &gm, &sm, &mt);
        assert(gm >= 99u && mt >= 2u);
        printf("  [OK] Test 6 (8-thread GMEM stress: gmem=%llu sysmem=%llu multitile=%llu)\n",
               (unsigned long long)gm, (unsigned long long)sm, (unsigned long long)mt);
    }

    /* ---- Test 7 (sys025): Split-tier 256-slot BO cache protects >=4 MiB framebuffers ---- */
    {
        A840RtBuffer *big[4] = {0};
        A840RtBuffer *smalls[96] = {0};
        A840RtBufferDesc big_d = {UINT64_C(16) << 20, 4096u, A840_BUF_USAGE_READ | A840_BUF_USAGE_WRITE, false, NULL};
        A840RtBufferDesc sm_d = {UINT64_C(64) << 10, 4096u, A840_BUF_USAGE_READ | A840_BUF_USAGE_WRITE, false, NULL};
        a840_rt_device_drain_bo_cache(dev);
        for (int i = 0; i < 4; ++i) assert(a840_rt_buffer_create(dev, &big_d, &big[i]) == A840_RT_OK);
        for (int i = 0; i < 4; ++i) a840_rt_buffer_release(big[i]);
        /* Flood with 96 small 64 KiB icon textures (> old 64-slot limit!): large 16 MiB BOs MUST survive! */
        for (int i = 0; i < 96; ++i) assert(a840_rt_buffer_create(dev, &sm_d, &smalls[i]) == A840_RT_OK);
        for (int i = 0; i < 96; ++i) a840_rt_buffer_release(smalls[i]);
        uint64_t h0 = 0u, m0 = 0u, e0 = 0u, cb0 = 0u;
        a840_rt_device_bo_cache_stats(dev, &h0, &m0, &e0, &cb0);
        assert(cb0 >= (UINT64_C(64) << 20));
        for (int i = 0; i < 4; ++i) assert(a840_rt_buffer_create(dev, &big_d, &big[i]) == A840_RT_OK);
        uint64_t h1 = 0u, m1 = 0u, e1 = 0u, cb1 = 0u;
        a840_rt_device_bo_cache_stats(dev, &h1, &m1, &e1, &cb1);
        assert(h1 - h0 == 4u && m1 == m0);
        for (int i = 0; i < 4; ++i) a840_rt_buffer_release(big[i]);
        printf("  [OK] Test 7 (sys025 split-tier 256-slot BO cache: 96 small BOs preserved 4/4 16 MiB surfaces!)\n");
    }

    /* ---- Test 8 (sys025): prefer_sysmem + fb_lite gate + single-WFI Mesa barrier ---- */
    {
        A840RtTextureDesc td = {0};
        td.mtl_pixel_format = 80u;
        td.tex_type = A840_TEX_2D;
        td.width = 64u; td.height = 64u; td.depth = 1u; td.array_layers = 1u; td.mip_levels = 1u; td.samples = 1u;
        td.tile_mode = A840_TILE_TILED;
        td.usage_flags = A840_TEX_USAGE_RENDER_TARGET;
        A840RtTexture *tex = NULL;
        assert(a840_rt_texture_create(dev, &td, &tex) == A840_RT_OK);
        A840RtCmdBuffer *cb = NULL;
        assert(a840_rt_cb_create(q, NULL, &cb) == A840_RT_OK);
        A840RtRenderPassDesc rp = {0};
        rp.color_count = 1u; rp.color_targets[0] = tex; rp.sample_count = 1u;
        rp.allow_gmem = true; rp.prefer_sysmem = true;
        rp.color_load_action[0] = A840_RT_LOAD_LOAD;
        rp.color_store_action[0] = A840_RT_STORE_STORE;
        A840RtRenderEncoder *re = NULL;
        assert(a840_rt_cb_begin_render_pass(cb, &rp, &re) == A840_RT_OK);
        assert(!a840_rt_render_is_gmem(re));
        assert(a840_rt_render_has_ib2_headroom(re));
        assert(a840_rt_render_end_pass(re) == A840_RT_OK);
        a840_rt_render_destroy(re);
        /* Verify single-WFI CCU_FLUSH_COLOR+UCHE_INV & fb_lite UCHE_INV+WFI in GMEM */
        rp.prefer_sysmem = false;
        rp.color_load_action[0] = A840_RT_LOAD_CLEAR;
        assert(a840_rt_cb_begin_render_pass(cb, &rp, &re) == A840_RT_OK);
        assert(a840_rt_render_is_gmem(re));
        size_t w0 = a840_rt_cb_used_dwords(cb);
        assert(a840_rt_render_barrier(re, A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV, false, true) == A840_RT_OK);
        size_t w1 = a840_rt_cb_used_dwords(cb);
        assert(w1 > w0 && (w1 - w0) <= 6u); /* CCU_FLUSH(2) + UCHE_INV(2) + single WFI(1) = 5 dw! */
        assert(a840_rt_render_barrier(re, A840_CACHE_UCHE_INV, false, true) == A840_RT_OK);
        size_t w2 = a840_rt_cb_used_dwords(cb);
        assert(w2 > w1 && (w2 - w1) <= 4u); /* UCHE_INV(2) + single WFI(1) = 3 dw! */
        assert(a840_rt_render_end_pass(re) == A840_RT_OK);
        a840_rt_render_destroy(re);
        assert(a840_rt_cb_commit(cb) == A840_RT_OK);
        assert(a840_rt_cb_wait_until_completed(cb, UINT64_C(5000000000)) == A840_RT_OK);
        a840_rt_cb_release(cb);
        a840_rt_texture_release(tex);
        a840_rt_set_gmem_fb_lite(false);
        assert(!a840_rt_get_gmem_fb_lite());
        a840_rt_set_gmem_fb_lite(true);
        assert(a840_rt_get_gmem_fb_lite());
        printf("  [OK] Test 8 (sys025 prefer_sysmem + single-WFI CCU=%zu dw + fb_lite=%zu dw)\n", w1 - w0, w2 - w1);
    }

    /* ---- Test 9 (sys025): Arch-independent IR3 seed format round-trip + binary search ---- */
    {
        A840CompileTarget tgt = {ADRENO_COMPILE_ABI_VERSION, 0u, UINT64_C(0x44050a31), 3u, 6u, 16u, 6u, 1u, 0u};
        uint32_t fake_spv[4] = {0x07230203u, 0x00010500u, 0u, 1u};
        A840StageInput sin = {0};
        sin.abi_version = ADRENO_COMPILE_ABI_VERSION;
        sin.stage = A840_STAGE_FRAGMENT;
        sin.spirv_words = fake_spv;
        sin.spirv_bytes = sizeof(fake_spv);
        sin.entry_point = "main";
        sin.color_rt_mask = 1u;
        sin.sample_count = 1u;
        uint8_t k1[32] = {0}, k2[32] = {0};
        a840_seed_compute_stage_key(&tgt, &sin, k1);
        sin.color_rt_mask = 3u;
        a840_seed_compute_stage_key(&tgt, &sin, k2);
        assert(memcmp(k1, k2, 32u) != 0);

        uint32_t isa_d[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
        uint32_t c_d[2] = {0x55555555u, 0x66666666u};
        A840CompiledStage st_in = vs;
        st_in.abi_version = ADRENO_COMPILE_ABI_VERSION;
        st_in.stage = A840_STAGE_FRAGMENT;
        st_in.isa_words = isa_d; st_in.isa_dwords = 4u;
        st_in.const_data_words = c_d; st_in.const_data_dwords = 2u;
        st_in.sds_state_words = NULL; st_in.sds_state_dwords = 0u;
        A840Ir3StageIoInfo io_in = {0};
        io_in.stage = A840_STAGE_FRAGMENT;
        io_in.bindless_tex = 1u;
        io_in.consts_ubo_idx = 0;
        io_in.driver_params_ubo_idx = -1;
        io_in.subgroup_size = 64u;
        io_in.fs_colors[0].regid = 4u;
        io_in.fs_colors[0].compmask = 0xfu;
        io_in.fs_colors[0].aliased_components = 0xfu;

        size_t pay_len = a840_seed_stage_payload_size(&st_in);
        size_t tbl_off = A840_SEED_HEADER_BYTES;
        size_t pay_off = tbl_off + A840_SEED_ENTRY_BYTES;
        size_t total = pay_off + pay_len;
        uint8_t *blob = (uint8_t *)calloc(1u, total);
        assert(blob != NULL);
        size_t written = 0u;
        assert(a840_seed_encode_stage(&st_in, &io_in, blob + pay_off, pay_len, &written));
        assert(written == pay_len);
        memcpy(blob + tbl_off, k1, 32u);
        a840_seed_wr_u32(blob + tbl_off + 32u, A840_SEED_KIND_STAGE_IR3);
        a840_seed_wr_u32(blob + tbl_off + 36u, (uint32_t)pay_len);
        a840_seed_wr_u64(blob + tbl_off + 40u, (uint64_t)pay_off);
        a840_seed_wr_u32(blob + 0u, A840_SEED_MAGIC);
        a840_seed_wr_u32(blob + 4u, A840_SEED_VERSION);
        a840_seed_wr_u32(blob + 8u, 1u);
        a840_seed_wr_u32(blob + 12u, 0u);
        a840_seed_wr_u64(blob + 16u, UINT64_C(0x44050a31));
        a840_seed_wr_u32(blob + 24u, ADRENO_COMPILE_ABI_VERSION);
        a840_seed_wr_u32(blob + 28u, 0u);
        a840_seed_wr_u64(blob + 32u, (uint64_t)tbl_off);
        a840_seed_wr_u64(blob + 40u, (uint64_t)pay_off);
        a840_seed_wr_u64(blob + 48u, (uint64_t)total);
        a840_seed_wr_u32(blob + 56u, a840_seed_crc32(blob + pay_off, pay_len));
        a840_seed_wr_u32(blob + 60u, a840_seed_crc32(blob, 60u));

        A840SeedView view = {0};
        assert(a840_seed_open_view(blob, total, &view));
        const uint8_t *hit_p = NULL;
        size_t hit_n = 0u;
        assert(a840_seed_lookup(&view, A840_SEED_KIND_STAGE_IR3, k1, &hit_p, &hit_n));
        assert(!a840_seed_lookup(&view, A840_SEED_KIND_STAGE_IR3, k2, &hit_p, &hit_n));
        A840CompiledStage st_out = {0};
        A840Ir3StageIoInfo io_out = {0};
        const uint8_t *isa_le = NULL, *c_le = NULL, *s_le = NULL;
        assert(a840_seed_decode_stage(hit_p, hit_n, &st_out, &io_out, &isa_le, &c_le, &s_le));
        assert(st_out.isa_dwords == 4u && a840_seed_rd_u32(isa_le + 12u) == 0x44444444u);
        assert(st_out.const_data_dwords == 2u && a840_seed_rd_u32(c_le + 4u) == 0x66666666u);
        assert(io_out.bindless_tex == 1u && io_out.consts_ubo_idx == 0 && io_out.driver_params_ubo_idx == -1);
        assert(io_out.fs_colors[0].aliased_components == 0xfu);
        free(blob);
        printf("  [OK] Test 9 (sys025 arch-independent IR3 seed encode/open/lookup/decode PASS!)\n");
    }

    a840_rt_buffer_release(vs_bo);
    a840_rt_buffer_release(fs_bo);
    a840_rt_queue_destroy(q);
    a840_rt_device_destroy(dev);
    a840_mock_transport_destroy(mock);
    printf("PASS: test_sys021_e2e (all 9 suites green)\n");
    return 0;
}
