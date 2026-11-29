/* SPDX-License-Identifier: MIT
 * Wave 16 / sys026 E2E C test:
 *  1. SYSMEM + GMEM inline SDS (a840_rt_render_emit_inline_sds & CPU-visible set_sds -> 0 CP_SET_DRAW_STATE!)
 *  2. GRAS_SC_CNTL (0x8230) SINGLE_PRIM_MODE = FLUSH_PER_OVERLAP_AND_OVERWRITE (0x8) when raster_order_feedback=true
 *  3. Deferred store actions (set_color/depth/stencil_store_action) suppress GMEM store & SYSMEM MSAA resolve
 *  4. Driver-owned linear RT 4-row backing height padding (NativeMetal PR #18) while keeping external create_on_buffer tight
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Adreno840Regs.h"
#include "a840_backend_transport.h"
#include "a840_emit_3d.h"
#include "a840_gfx_bind_sds.h"
#include "a840_runtime_cmd.h"
#include "a840_runtime_device.h"
#include "gen/a840_bitfields.h"

static void write_pm4_file(const char *path, const uint32_t *words, size_t n)
{
    FILE *f;
    if (!path || !words || n == 0u) return;
    f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(words, sizeof(uint32_t), n, f) == n);
    fclose(f);
}

static void init_dummy_stage(A840CompiledStage *st, A840ShaderStage stage, const uint32_t *isa)
{
    memset(st, 0, sizeof(*st));
    st->abi_version = ADRENO_COMPILE_ABI_VERSION;
    st->stage = stage;
    st->isa_words = isa;
    st->isa_dwords = 16u;
    st->instruction_groups = 4u;
    st->constlen_vec4 = 4u;
    st->max_full_reg = 4;
    st->max_half_reg = 2;
    st->branchstack = 1u;
    st->max_waves = 8u;
    st->flags_out = 1u;
}

static void init_prog(A840RtGraphicsProgramDesc *gp,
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

static void scan_pm4(const uint32_t *w, size_t n,
                     uint32_t *out_sds_active,
                     uint32_t *out_gras_sc_0,
                     uint32_t *out_gras_sc_rof,
                     uint32_t *out_bindless_inline,
                     uint32_t *out_rb_resolve_ops)
{
    size_t i = 0u;
    *out_sds_active = 0u;
    *out_gras_sc_0 = 0u;
    *out_gras_sc_rof = 0u;
    *out_bindless_inline = 0u;
    *out_rb_resolve_ops = 0u;
    while (i < n) {
        uint32_t hdr = w[i];
        uint32_t type = hdr >> 28;
        if (type == 4u) {
            uint32_t cnt = hdr & 0x7fu;
            uint32_t reg = (hdr >> 8) & 0x3ffffu;
            uint32_t k;
            assert(i + 1u + cnt <= n);
            for (k = 0u; k < cnt; ++k) {
                uint32_t r = reg + k;
                uint32_t v = w[i + 1u + k];
                if (r == A840_REG_GRAS_SC_CNTL) {
                    if (v == 0u) (*out_gras_sc_0)++;
                    else if (v == (UINT32_C(1) << 3)) (*out_gras_sc_rof)++;
                } else if (r == A840_REG_SP_GFX_BINDLESS_BASE_0_DESCRIPTOR) {
                    (*out_bindless_inline)++;
                } else if (r == A840_REG_RB_RESOLVE_OPERATION) {
                    (*out_rb_resolve_ops)++;
                }
            }
            i += 1u + cnt;
        } else if (type == 7u) {
            uint32_t cnt = hdr & 0x7fffu;
            uint32_t op = (hdr >> 16) & 0x7fu;
            assert(i + 1u + cnt <= n);
            if (op == A840_CP_SET_DRAW_STATE && cnt >= 3u) {
                uint32_t word0 = w[i + 1u];
                if ((word0 & (UINT32_C(1) << 18)) == 0u) {
                    (*out_sds_active)++;
                }
            }
            i += 1u + cnt;
        } else {
            assert(0 && "unexpected PM4 packet type");
        }
    }
}

int main(int argc, char **argv)
{
    const char *pm4_out = (argc > 1) ? argv[1] : NULL;
    A840MockTransport *mock = NULL;
    A840BackendTransport tr;
    A840RtDevice *dev = NULL;
    A840RtQueue *q = NULL;
    A840RtBuffer *vs_bo = NULL, *fs_bo = NULL;
    static const uint32_t dummy_isa[16] = {0u};
    A840CompiledStage vs, fs;
    A840RtGraphicsProgramDesc gp;

    assert(a840_mock_transport_create(NULL, &mock) == A840_TRANSPORT_OK);
    assert(mock != NULL);
    tr = a840_mock_transport_interface(mock);
    assert(a840_rt_device_create(&tr, A840_ROUTE_PHASE2_ALL, &dev) == A840_RT_OK);
    assert(a840_rt_queue_create(dev, A840_QUEUE_PRIORITY_NORMAL, &q) == A840_RT_OK);
    a840_rt_set_gmem_caps(true, true, true);

    {
        A840RtBufferDesc bd = {4096u, 4096u,
            A840_BUF_USAGE_READ | A840_BUF_USAGE_WRITE | A840_BUF_USAGE_CPU_VISIBLE, false, NULL};
        assert(a840_rt_buffer_create(dev, &bd, &vs_bo) == A840_RT_OK);
        assert(a840_rt_buffer_create(dev, &bd, &fs_bo) == A840_RT_OK);
        memcpy(vs_bo->cpu_ptr, dummy_isa, sizeof(dummy_isa));
        memcpy(fs_bo->cpu_ptr, dummy_isa, sizeof(dummy_isa));
    }
    init_dummy_stage(&vs, A840_STAGE_VERTEX, dummy_isa);
    init_dummy_stage(&fs, A840_STAGE_FRAGMENT, dummy_isa);
    init_prog(&gp, &vs, vs_bo, &fs, fs_bo);

    /* ---- Test 1 & 2: SYSMEM inline SDS (0 CP_SET_DRAW_STATE) + GRAS_SC_CNTL ROF bit ---- */
    {
        A840RtTextureDesc td = {0};
        td.mtl_pixel_format = 80u; td.tex_type = A840_TEX_2D;
        td.width = 64u; td.height = 64u; td.depth = 1u; td.array_layers = 1u;
        td.mip_levels = 1u; td.samples = 1u; td.tile_mode = A840_TILE_LINEAR;
        td.usage_flags = A840_TEX_USAGE_RENDER_TARGET | A840_TEX_USAGE_SHADER_READ;
        A840RtTexture *tex = NULL;
        assert(a840_rt_texture_create(dev, &td, &tex) == A840_RT_OK);

        A840RtCmdBuffer *cb = NULL;
        assert(a840_rt_cb_create(q, NULL, &cb) == A840_RT_OK);
        A840RtRenderPassDesc rp = {0};
        rp.color_count = 1u; rp.color_targets[0] = tex;
        rp.sample_count = 1u; rp.allow_gmem = false;
        A840RtRenderEncoder *re = NULL;
        assert(a840_rt_cb_begin_render_pass(cb, &rp, &re) == A840_RT_OK);
        assert(!a840_rt_render_is_gmem(re));

        uint32_t sds_words[64];
        A840CmdStream scs;
        assert(a840_cs_init(&scs, sds_words, 64u, NULL, 0u) == A840_EMIT_OK);
        const uint64_t bvas[1] = {vs_bo->gpu_va};
        assert(a840_gfx_sds_emit_bindless(&scs, 1u, bvas) == A840_EMIT_OK);

        A840RtRenderStateDesc rs = {0};
        rs.viewport_count = 1u; rs.viewports[0] = (A840Viewport){0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
        rs.scissor_count = 1u; rs.scissors[0] = (A840Rect2D){0u, 0u, 64u, 64u};
        rs.line_width = 1.0f; rs.sample_mask = 0xffffu; rs.color_blends[0].write_mask = 0xfu;
        rs.raster_order_feedback = false;
        A840RtDrawDesc dd = {0};
        dd.primitive = A840_PRIM_TRIANGLES; dd.index_type = A840_INDEX_NONE;
        dd.count = 3u; dd.instance_count = 1u;

        assert(a840_rt_render_set_program(re, &gp) == A840_RT_OK);
        assert(a840_rt_render_set_state(re, &rs) == A840_RT_OK);
        assert(a840_rt_render_emit_inline_sds(re, sds_words, scs.used_dwords) == A840_RT_OK);
        assert(a840_rt_render_draw(re, &dd) == A840_RT_OK);

        /* Draw 2: enable raster_order_feedback -> GRAS_SC_CNTL must emit 0x8! */
        rs.raster_order_feedback = true;
        assert(a840_rt_render_set_state(re, &rs) == A840_RT_OK);
        assert(a840_rt_render_emit_inline_sds(re, sds_words, scs.used_dwords) == A840_RT_OK);
        assert(a840_rt_render_draw(re, &dd) == A840_RT_OK);

        assert(a840_rt_render_end_pass(re) == A840_RT_OK);
        a840_rt_render_destroy(re);

        size_t prev = 0u, tot = 0u;
        (void)a840_mock_transport_captured_words(mock, &prev);
        assert(a840_rt_cb_commit(cb) == A840_RT_OK);
        assert(a840_rt_cb_wait_until_completed(cb, UINT64_C(1000000000)) == A840_RT_OK);
        const uint32_t *all = a840_mock_transport_captured_words(mock, &tot);
        assert(all != NULL && tot > prev);

        uint32_t sds_act = 0u, gsc0 = 0u, gsc_rof = 0u, bdl = 0u, rbres = 0u;
        scan_pm4(all + prev, tot - prev, &sds_act, &gsc0, &gsc_rof, &bdl, &rbres);
        assert(sds_act == 0u);
        assert(bdl >= 2u);
        assert(gsc0 >= 1u);
        assert(gsc_rof >= 1u);
        write_pm4_file(pm4_out, all + prev, tot - prev);
        a840_rt_cb_release(cb);
        a840_rt_texture_release(tex);
        printf("  [OK] Test 1+2 (sys026 SYSMEM inline SDS: 0 CP_SET_DRAW_STATE, bindless=%u, GRAS_SC_CNTL 0x0=%u 0x8=%u)\n",
               bdl, gsc0, gsc_rof);
    }

    /* ---- Test 3: Deferred store actions suppress GMEM RB_RESOLVE_OPERATION store ---- */
    {
        A840RtTextureDesc td = {0};
        td.mtl_pixel_format = 80u; td.tex_type = A840_TEX_2D;
        td.width = 128u; td.height = 128u; td.depth = 1u; td.array_layers = 1u;
        td.mip_levels = 1u; td.samples = 1u; td.tile_mode = A840_TILE_LINEAR;
        td.usage_flags = A840_TEX_USAGE_RENDER_TARGET | A840_TEX_USAGE_SHADER_READ;
        A840RtTexture *tex = NULL;
        assert(a840_rt_texture_create(dev, &td, &tex) == A840_RT_OK);

        uint32_t ops_store = 0u, ops_dontcare = 0u;
        for (int passIdx = 0; passIdx < 2; ++passIdx) {
            A840RtCmdBuffer *cb = NULL;
            assert(a840_rt_cb_create(q, NULL, &cb) == A840_RT_OK);
            A840RtRenderPassDesc rp = {0};
            rp.color_count = 1u; rp.color_targets[0] = tex;
            rp.color_load_action[0] = A840_RT_LOAD_DONT_CARE;
            rp.color_store_action[0] = A840_RT_STORE_AUTO;
            rp.sample_count = 1u; rp.allow_gmem = true;
            A840RtRenderEncoder *re = NULL;
            assert(a840_rt_cb_begin_render_pass(cb, &rp, &re) == A840_RT_OK);
            assert(a840_rt_render_is_gmem(re));

            A840RtRenderStateDesc rs = {0};
            rs.viewport_count = 1u; rs.viewports[0] = (A840Viewport){0.0f, 0.0f, 128.0f, 128.0f, 0.0f, 1.0f};
            rs.scissor_count = 1u; rs.scissors[0] = (A840Rect2D){0u, 0u, 128u, 128u};
            rs.line_width = 1.0f; rs.sample_mask = 0xffffu; rs.color_blends[0].write_mask = 0xfu;
            A840RtDrawDesc dd = {0};
            dd.primitive = A840_PRIM_TRIANGLES; dd.index_type = A840_INDEX_NONE;
            dd.count = 3u; dd.instance_count = 1u;
            assert(a840_rt_render_set_program(re, &gp) == A840_RT_OK);
            assert(a840_rt_render_set_state(re, &rs) == A840_RT_OK);
            assert(a840_rt_render_draw(re, &dd) == A840_RT_OK);

            /* Deferred store action update AFTER draw, BEFORE end_pass! */
            assert(a840_rt_render_set_color_store_action(
                re, 0u, passIdx == 0 ? A840_RT_STORE_STORE : A840_RT_STORE_DONT_CARE) == A840_RT_OK);
            assert(a840_rt_render_end_pass(re) == A840_RT_OK);
            a840_rt_render_destroy(re);

            size_t prev = 0u, tot = 0u;
            (void)a840_mock_transport_captured_words(mock, &prev);
            assert(a840_rt_cb_commit(cb) == A840_RT_OK);
            assert(a840_rt_cb_wait_until_completed(cb, UINT64_C(1000000000)) == A840_RT_OK);
            const uint32_t *all = a840_mock_transport_captured_words(mock, &tot);
            uint32_t sds_act = 0u, gsc0 = 0u, gsc_rof = 0u, bdl = 0u, rbres = 0u;
            scan_pm4(all + prev, tot - prev, &sds_act, &gsc0, &gsc_rof, &bdl, &rbres);
            if (passIdx == 0) ops_store = rbres; else ops_dontcare = rbres;
            a840_rt_cb_release(cb);
        }
        assert(ops_store >= 1u);
        assert(ops_dontcare == 0u);
        a840_rt_texture_release(tex);
        printf("  [OK] Test 3 (sys026 deferred storeAction: GMEM STORE ops=%u vs DONT_CARE ops=%u)\n",
               ops_store, ops_dontcare);
    }

    /* ---- Test 4: PR #18 4-row linear RT height pad (300x150) vs tight external create_on_buffer ---- */
    {
        A840RtTextureDesc td = {0};
        td.mtl_pixel_format = 80u; td.tex_type = A840_TEX_2D;
        td.width = 300u; td.height = 150u; td.depth = 1u; td.array_layers = 1u;
        td.mip_levels = 1u; td.samples = 1u; td.tile_mode = A840_TILE_LINEAR;
        td.usage_flags = A840_TEX_USAGE_RENDER_TARGET | A840_TEX_USAGE_SHADER_READ;
        A840RtTexture *owned = NULL;
        assert(a840_rt_texture_create(dev, &td, &owned) == A840_RT_OK);
        assert(owned->height == 150u);
        assert(owned->alloc_bytes >= (uint64_t)owned->pitch_bytes * 152u);

        /* Tight external buffer with exact pitch * 150 (NOT 152) must still succeed in create_on_buffer! */
        const uint64_t tight_bytes = ((uint64_t)owned->pitch_bytes * 150u + 4095u) & ~UINT64_C(4095);
        A840RtBufferDesc ext_bd = {tight_bytes, 4096u, A840_BUF_USAGE_READ | A840_BUF_USAGE_WRITE, false, NULL};
        A840RtBuffer *ext_bo = NULL;
        assert(a840_rt_buffer_create(dev, &ext_bd, &ext_bo) == A840_RT_OK);
        A840RtTexture *ext_tex = NULL;
        assert(a840_rt_texture_create_on_buffer(dev, ext_bo, 0u, &td, &ext_tex) == A840_RT_OK);
        assert(ext_tex->height == 150u);
        a840_rt_texture_release(ext_tex);
        a840_rt_buffer_release(ext_bo);
        a840_rt_texture_release(owned);
        printf("  [OK] Test 4 (sys026 PR #18 300x150 linear RT padded to 152 rows; external create_on_buffer tight OK)\n");
    }

    a840_rt_buffer_release(fs_bo);
    a840_rt_buffer_release(vs_bo);
    a840_rt_queue_destroy(q);
    a840_rt_device_destroy(dev);
    a840_mock_transport_destroy(mock);
    printf("SYS026_E2E ALL 4 TESTS PASS!\n");
    return 0;
}
