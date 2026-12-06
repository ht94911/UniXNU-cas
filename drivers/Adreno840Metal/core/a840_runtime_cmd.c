/* SPDX-License-Identifier: MIT */
#include "a840_runtime_cmd.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Mesa adreno_pm4.xml:142-154 A7XX/A8XX event IDs beyond frozen a840_bitfields.h. */
enum {
    A840_RT_EVENT_CCU_INVALIDATE_DEPTH = UINT32_C(0x18),
    A840_RT_EVENT_CCU_RESOLVE_CLEAN    = UINT32_C(0x1a),
    A840_RT_EVENT_CCU_RESOLVE          = UINT32_C(0x1e),
    A840_RT_EVENT_CCU_END_RESOLVE_GRP  = UINT32_C(0x1f),
    A840_RT_EVENT_CACHE_CLEAN          = UINT32_C(0x31),
    A840_RT_ZMODE_LATE_Z               = UINT32_C(1),
    A840_RT_BLIT_EVENT_CLEAR           = UINT32_C(2),
    A840_RT_A2D_SRC_SAMPLES_SHIFT      = 14u,
    A840_RT_A2D_SRC_SAMPLES_AVERAGE    = UINT32_C(1) << 18u
};

#include "Adreno840Regs.h"
#include "gen/a840_bitfields.h"
#include "a840_emit_msaa_tess_vis.h"
#include "a840_emit_gmem.h"

/* Silicon-verified runtime GMEM capability gates (sys023). Default all true
 * so offline unit tests & macOS selftest exercise full GMEM; live iOS
 * backboardd probe updates these based on silicon readback results. */
static bool g_a840_allow_gmem = true;
static bool g_a840_allow_gmem_multitile = true;
static bool g_a840_allow_gmem_fbfetch = true;
/* sys030: Disabled by default — sys029 desktop screenshot proved omitting CCU_FLUSH_COLOR
 * leaves dirty RB CCU cachelines unflushed to GMEM SRAM (32px x 8px black-dot artifact on
 * multi-layer FetchedColor icons). Mesa single-WFI CCU_FLUSH_COLOR|UCHE_INV is coherent. */
static bool g_a840_gmem_fb_lite = false;

void a840_rt_set_gmem_caps(bool allow_gmem, bool allow_multitile, bool allow_fbfetch)
{
    __atomic_store_n(&g_a840_allow_gmem, allow_gmem, __ATOMIC_RELAXED);
    __atomic_store_n(&g_a840_allow_gmem_multitile, allow_multitile, __ATOMIC_RELAXED);
    __atomic_store_n(&g_a840_allow_gmem_fbfetch, allow_fbfetch, __ATOMIC_RELAXED);
}

void a840_rt_get_gmem_caps(bool *out_gmem, bool *out_multitile, bool *out_fbfetch)
{
    if (out_gmem) *out_gmem = __atomic_load_n(&g_a840_allow_gmem, __ATOMIC_RELAXED);
    if (out_multitile) *out_multitile = __atomic_load_n(&g_a840_allow_gmem_multitile, __ATOMIC_RELAXED);
    if (out_fbfetch) *out_fbfetch = __atomic_load_n(&g_a840_allow_gmem_fbfetch, __ATOMIC_RELAXED);
}

void a840_rt_set_gmem_fb_lite(bool allow_fb_lite)
{
    __atomic_store_n(&g_a840_gmem_fb_lite, allow_fb_lite, __ATOMIC_RELAXED);
}

bool a840_rt_get_gmem_fb_lite(void)
{
    return __atomic_load_n(&g_a840_gmem_fb_lite, __ATOMIC_RELAXED);
}

typedef struct CmdCallbackEntry {
    A840RtCmdCallback fn;
    void *user_data;
} CmdCallbackEntry;

struct A840RtQueue {
    A840RtDevice *device;
    uint64_t device_id;
    uint64_t queue_handle;
    uint32_t priority;

    A840RtBuffer *ts_buffer;
    uint64_t next_ts_slot;
    uint64_t next_completion_marker;

    A840RtCmdBuffer *pending_head;
    A840RtCmdBuffer *pending_tail;
    size_t pending_count;
};

struct A840RtCmdBuffer {
    A840RtQueue *queue;
    A840RtDevice *device;
    uint64_t device_id;
    uint32_t refcount;

    A840CmdBufferState state;
    A840EncoderKind active_encoder;
    void *active_encoder_ptr;

    A840RtBuffer *ib_buffer;
    A840Reloc *relocs;
    size_t ib_capacity_dwords;
    size_t reloc_capacity;
    bool auto_grow_ib;
    bool auto_grow_relocs;
    A840CmdStream cs;

    uint64_t submit_fence;
    uint64_t completion_marker;
    uint64_t ts_slot_va;
    A840RouteDecision last_route;

    A840RtBuffer **retained_buffers;
    size_t retained_buffer_count;
    size_t retained_buffer_cap;

    A840RtTexture **retained_textures;
    size_t retained_texture_count;
    size_t retained_texture_cap;

    A840RtBuffer **transient_slabs;
    size_t transient_slab_count;
    size_t transient_slab_cap;
    uint64_t transient_cursor;

    CmdCallbackEntry *scheduled_handlers;
    size_t scheduled_count;
    size_t scheduled_cap;

    CmdCallbackEntry *completed_handlers;
    size_t completed_count;
    size_t completed_cap;

    A840RtCmdBuffer *next_pending;
    bool in_pending_list;
};

struct A840RtBlitEncoder {
    A840RtCmdBuffer *cb;
    bool ended;
    bool did_2d_op;
};

struct A840RtComputeEncoder {
    A840RtCmdBuffer *cb;
    bool ended;
    bool has_pipeline;
    bool did_dispatch;
    A840CompiledStage bound_stage;
};

struct A840RtRenderEncoder {
    A840RtCmdBuffer *cb;
    bool ended;
    bool has_program;
    bool has_state;
    bool prim_restart_known;
    bool prim_restart_enabled;
    uint32_t restart_index_cached;
    uint32_t sample_count;
    uint32_t fs_flags_out;
    uint32_t color_count;
    A840RtTexture *color_targets[A840_MAX_COLOR_TARGETS];
    A840RtTexture *color_resolve_targets[A840_MAX_COLOR_TARGETS];
    A840RtTexture *depth_target;
    A840RtTexture *stencil_target;
    uint8_t color_store_action[A840_MAX_COLOR_TARGETS];
    uint8_t depth_store_action;
    uint8_t stencil_store_action;
    bool used_indirect_sds;
    /* sys021: real Adreno 840 on-chip GMEM tile rendering state. */
    bool using_gmem;
    bool gmem_multitile;
    bool gmem_need_blit_clean;
    bool gmem_any_load_or_clear;
    bool gmem_has_fbfetch;
    A840GmemPlan gmem_plan;
    A840GmemBinding gmem_bindings[A840_GMEM_PLANES];
    A840RtBuffer *gmem_draw_ib_bo;
    A840CmdStream draw_cs;
    /* sys030 (NativeMetal PR #37 bd1636b): per-pass scissor union for GMEM load/store clipping & tile skipping. */
    bool gmem_cur_sc_valid;
    bool gmem_scissor_valid;
    bool gmem_scissor_disqualified;
    uint32_t gmem_cur_sc_x0;
    uint32_t gmem_cur_sc_y0;
    uint32_t gmem_cur_sc_x1;
    uint32_t gmem_cur_sc_y1;
    uint32_t gmem_clip_x0;
    uint32_t gmem_clip_y0;
    uint32_t gmem_clip_x1;
    uint32_t gmem_clip_y1;
    uint32_t gmem_draw_count;
};

/* ---------- Internal Helpers ---------- */

static A840RtStatus ensure_ptr_cap(void **arr, size_t *cap, size_t elem_size, size_t needed)
{
    size_t new_cap;
    void *grown;

    if (needed <= *cap) {
        return A840_RT_OK;
    }
    new_cap = *cap ? *cap : 8u;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2u) {
            new_cap = needed;
            break;
        }
        new_cap *= 2u;
    }
    if (new_cap > SIZE_MAX / elem_size) {
        return A840_RT_OOM;
    }
    grown = realloc(*arr, new_cap * elem_size);
    if (!grown) {
        return A840_RT_OOM;
    }
    *arr = grown;
    *cap = new_cap;
    return A840_RT_OK;
}

static A840RtStatus pre_reserve_buffers(A840RtCmdBuffer *cb, size_t extra)
{
    void *ptr = cb->retained_buffers;
    A840RtStatus st;
    if (extra > SIZE_MAX - cb->retained_buffer_count) {
        return A840_RT_OOM;
    }
    st = ensure_ptr_cap(&ptr, &cb->retained_buffer_cap,
                        sizeof(A840RtBuffer *), cb->retained_buffer_count + extra);
    cb->retained_buffers = (A840RtBuffer **)ptr;
    return st;
}

static A840RtStatus pre_reserve_textures(A840RtCmdBuffer *cb, size_t extra)
{
    void *ptr = cb->retained_textures;
    A840RtStatus st;
    if (extra > SIZE_MAX - cb->retained_texture_count) {
        return A840_RT_OOM;
    }
    st = ensure_ptr_cap(&ptr, &cb->retained_texture_cap,
                        sizeof(A840RtTexture *), cb->retained_texture_count + extra);
    cb->retained_textures = (A840RtTexture **)ptr;
    return st;
}

static void retain_buffer_reserved(A840RtCmdBuffer *cb, A840RtBuffer *buf)
{
    size_t i;
    if (!cb || !buf) {
        return;
    }
    for (i = 0; i < cb->retained_buffer_count; ++i) {
        if (cb->retained_buffers[i] == buf) {
            return;
        }
    }
    a840_rt_buffer_retain(buf);
    cb->retained_buffers[cb->retained_buffer_count++] = buf;
}

static void retain_texture_reserved(A840RtCmdBuffer *cb, A840RtTexture *tex)
{
    size_t i;
    if (!cb || !tex) {
        return;
    }
    for (i = 0; i < cb->retained_texture_count; ++i) {
        if (cb->retained_textures[i] == tex) {
            return;
        }
    }
    a840_rt_texture_retain(tex);
    cb->retained_textures[cb->retained_texture_count++] = tex;
}

static void release_all_retained(A840RtCmdBuffer *cb)
{
    size_t i;
    for (i = 0; i < cb->retained_buffer_count; ++i) {
        a840_rt_buffer_release(cb->retained_buffers[i]);
    }
    cb->retained_buffer_count = 0u;
    for (i = 0; i < cb->retained_texture_count; ++i) {
        a840_rt_texture_release(cb->retained_textures[i]);
    }
    cb->retained_texture_count = 0u;
    /* Recycle transient slabs ONLY if the CB never ran or actually completed
     * (never recycle in-flight/timed-out BOs back into the userspace pool). */
    {
        const bool safe_to_recycle =
            (cb->state == A840_CB_COMPLETED || cb->state == A840_CB_RECORDING);
        for (i = 0; i < cb->transient_slab_count; ++i) {
            if (safe_to_recycle) {
                a840_rt_device_recycle_pooled_bo(cb->device, cb->transient_slabs[i], true);
            } else {
                a840_rt_buffer_release(cb->transient_slabs[i]);
            }
            cb->transient_slabs[i] = NULL;
        }
    }
    cb->transient_slab_count = 0u;
    cb->transient_cursor = 0u;
}

static A840RtStatus check_buffer_range(const A840RtDevice *dev,
                                       const A840RtBuffer *buf,
                                       uint64_t offset,
                                       uint64_t bytes)
{
    if (!buf) {
        return A840_RT_INVALID_ARG;
    }
    if (!a840_rt_device_owns_buffer(dev, buf)) {
        return A840_RT_WRONG_DEVICE;
    }
    if (offset > buf->size_bytes || bytes > buf->size_bytes - offset) {
        return A840_RT_RANGE_ERROR;
    }
    return A840_RT_OK;
}

static A840RtStatus check_private_buffer(const A840RtDevice *dev,
                                         uint32_t private_mem_bytes,
                                         const A840RtBuffer *buf,
                                         uint64_t offset)
{
    uint32_t item;
    uint64_t need;

    if (private_mem_bytes == 0u) {
        if (buf != NULL && !a840_rt_device_owns_buffer(dev, buf)) {
            return A840_RT_WRONG_DEVICE;
        }
        return A840_RT_OK;
    }
    if (private_mem_bytes > (A840_PRIVATE_ITEM_MAX << A840_PRIVATE_ITEM_SHR)) {
        return A840_RT_RANGE_ERROR;
    }
    item = UINT32_C(1) << A840_PRIVATE_ITEM_SHR;
    while (item < private_mem_bytes) {
        item *= 2u;
    }
    need = (uint64_t)item * A840_LIMIT_FIBERS_PER_SP * A840_LIMIT_NUM_SP_CORES;
    return check_buffer_range(dev, buf, offset, need);
}

static A840RtStatus check_texture_owner(const A840RtDevice *dev, const A840RtTexture *tex)
{
    if (!tex) {
        return A840_RT_INVALID_ARG;
    }
    if (!a840_rt_device_owns_texture(dev, tex)) {
        return A840_RT_WRONG_DEVICE;
    }
    return A840_RT_OK;
}

static A840RtStatus ensure_cb_headroom(A840RtCmdBuffer *cb,
                                       size_t need_dwords,
                                       size_t need_relocs)
{
    if (!cb) {
        return A840_RT_INVALID_ARG;
    }

    if (cb->auto_grow_ib && need_dwords > cb->cs.capacity_dwords - cb->cs.used_dwords) {
        size_t target = cb->cs.used_dwords + need_dwords;
        size_t new_cap = cb->ib_capacity_dwords ? cb->ib_capacity_dwords : A840_RT_DEFAULT_IB_DWORDS;
        A840RtBufferDesc ib_desc;
        A840RtBuffer *new_ib = NULL;
        A840RtStatus st;

        if (target < cb->cs.used_dwords || target > A840_RT_MAX_AUTO_IB_DWORDS) {
            return A840_RT_CAPACITY;
        }
        while (new_cap < target && new_cap < A840_RT_MAX_AUTO_IB_DWORDS) {
            new_cap = (new_cap <= A840_RT_MAX_AUTO_IB_DWORDS / 2u)
                          ? (new_cap * 2u)
                          : A840_RT_MAX_AUTO_IB_DWORDS;
        }
        (void)ib_desc;
        st = a840_rt_device_acquire_pooled_bo(cb->device,
                                              (uint64_t)new_cap * sizeof(uint32_t),
                                              false, &new_ib);
        if (st != A840_RT_OK) {
            return st;
        }
        if (cb->cs.used_dwords > 0u) {
            memcpy(new_ib->cpu_ptr, cb->ib_buffer->cpu_ptr, cb->cs.used_dwords * sizeof(uint32_t));
        }
        a840_rt_device_recycle_pooled_bo(cb->device, cb->ib_buffer, false);
        cb->ib_buffer = new_ib;
        cb->ib_capacity_dwords = new_cap;
        cb->cs.words = (uint32_t *)new_ib->cpu_ptr;
        cb->cs.capacity_dwords = new_cap;
    }

    if (cb->auto_grow_relocs && need_relocs > cb->cs.reloc_capacity - cb->cs.reloc_count) {
        size_t target = cb->cs.reloc_count + need_relocs;
        size_t new_cap = cb->reloc_capacity ? cb->reloc_capacity : A840_RT_DEFAULT_RELOC_CAPACITY;
        A840Reloc *new_relocs;

        if (target < cb->cs.reloc_count || target > A840_RT_MAX_AUTO_RELOC_CAPACITY) {
            return A840_RT_CAPACITY;
        }
        while (new_cap < target && new_cap < A840_RT_MAX_AUTO_RELOC_CAPACITY) {
            new_cap = (new_cap <= A840_RT_MAX_AUTO_RELOC_CAPACITY / 2u)
                          ? (new_cap * 2u)
                          : A840_RT_MAX_AUTO_RELOC_CAPACITY;
        }
        new_relocs = (A840Reloc *)realloc(cb->relocs, new_cap * sizeof(A840Reloc));
        if (!new_relocs) {
            return A840_RT_OOM;
        }
        cb->relocs = new_relocs;
        cb->reloc_capacity = new_cap;
        cb->cs.relocs = new_relocs;
        cb->cs.reloc_capacity = new_cap;
    }

    return A840_RT_OK;
}

static A840EmitStatus emit_rt_cache_events(A840CmdStream *cs, uint32_t mask)
{
    static const uint32_t flags[] = {
        A840_RT_CACHE_CCU_RESOLVE_CLEAN,
        A840_CACHE_CCU_FLUSH_COLOR,
        A840_CACHE_CCU_FLUSH_DEPTH,
        A840_RT_CACHE_UCHE_CLEAN,
        A840_CACHE_CCU_INV_COLOR,
        A840_RT_CACHE_CCU_INV_DEPTH,
        A840_CACHE_UCHE_INV
    };
    static const uint32_t events[] = {
        A840_RT_EVENT_CCU_RESOLVE_CLEAN,
        A840_EVENT_CCU_FLUSH_COLOR,
        A840_EVENT_CCU_FLUSH_DEPTH,
        A840_RT_EVENT_CACHE_CLEAN,
        A840_EVENT_CCU_INVALIDATE_COLOR,
        A840_RT_EVENT_CCU_INVALIDATE_DEPTH,
        A840_EVENT_CACHE_INVALIDATE7
    };
    size_t i;
    for (i = 0u; i < sizeof(flags) / sizeof(flags[0]); ++i) {
        if ((mask & flags[i]) != 0u) {
            const uint32_t ev = events[i];
            const A840EmitStatus est = a840_cs_emit_pkt7(cs, A840_CP_EVENT_WRITE7, &ev, 1u);
            if (est != A840_EMIT_OK) {
                return est;
            }
        }
    }
    return A840_EMIT_OK;
}

static A840RtStatus emit_a2d_scissor_for_rect(A840CmdStream *cs,
                                              uint32_t x, uint32_t y,
                                              uint32_t width, uint32_t height)
{
    const uint32_t x1 = (width > 0u) ? (x + width - 1u) : x;
    const uint32_t y1 = (height > 0u) ? (y + height - 1u) : y;
    const uint32_t scissor[2] = {
        (x & 0x3fffu) | ((y & 0x3fffu) << 16),
        (x1 & 0x3fffu) | ((y1 & 0x3fffu) << 16)
    };
    return a840_rt_status_from_emit(
        a840_cs_emit_pkt4(cs, A840_REG_GRAS_A2D_SCISSOR_TL, scissor, 2u));
}

static A840RtStatus emit_barrier_tx(A840CmdStream *cs,
                                    uint32_t cache_mask,
                                    bool wait_mem_writes,
                                    bool wfi)
{
    static const uint32_t valid_mask =
        A840_CACHE_UCHE_INV | A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_CCU_FLUSH_DEPTH |
        A840_CACHE_CCU_INV_COLOR | A840_RT_CACHE_CCU_INV_DEPTH |
        A840_RT_CACHE_CCU_RESOLVE_CLEAN | A840_RT_CACHE_UCHE_CLEAN;
    size_t saved_words = cs->used_dwords;
    size_t saved_relocs = cs->reloc_count;
    const uint32_t flush_bits = cache_mask &
        (A840_RT_CACHE_CCU_RESOLVE_CLEAN | A840_CACHE_CCU_FLUSH_COLOR |
         A840_CACHE_CCU_FLUSH_DEPTH | A840_RT_CACHE_UCHE_CLEAN);
    const uint32_t inv_bits = cache_mask &
        (A840_CACHE_CCU_INV_COLOR | A840_RT_CACHE_CCU_INV_DEPTH | A840_CACHE_UCHE_INV);
    A840EmitStatus est;

    if ((cache_mask & ~valid_mask) != 0u) {
        return A840_RT_RANGE_ERROR;
    }

    /* On Adreno 840 (Mesa tu_cmd_buffer.cc:386-414 & a840_emit_gmem.c:398-400):
     * - GMEM resolve-clean + UCHE inv (wait_mem_writes=false) uses Mesa's exact
     *   order: CACHE_INVALIDATE7 -> CCU_RESOLVE_CLEAN -> WFI, with ZERO
     *   CP_WAIT_MEM_WRITES inside GMEM mode.
     * - Other flush+inv combinations drain flush via (optional wait_mem_writes)
     *   + WFI before invalidation. */
    if (flush_bits != 0u && inv_bits != 0u) {
        if (!wait_mem_writes &&
            flush_bits == A840_RT_CACHE_CCU_RESOLVE_CLEAN &&
            inv_bits == A840_CACHE_UCHE_INV) {
            est = emit_rt_cache_events(cs, inv_bits);
            if (est == A840_EMIT_OK) {
                est = emit_rt_cache_events(cs, flush_bits);
            }
            if (est == A840_EMIT_OK && wfi) {
                est = a840_emit_wfi(cs);
            }
        } else {
            /* sys031: always drain CCU_FLUSH_COLOR via WFI before UCHE_INV (matches sys024
             * clean icon coherency; avoids UCHE_INV racing in-flight RB/CCU color drains). */
            est = emit_rt_cache_events(cs, flush_bits);
            if (est == A840_EMIT_OK && wait_mem_writes) {
                est = a840_emit_wait_mem_writes(cs);
            }
            if (est == A840_EMIT_OK) {
                est = a840_emit_wfi(cs);
            }
            if (est == A840_EMIT_OK) {
                est = emit_rt_cache_events(cs, inv_bits);
            }
            if (est == A840_EMIT_OK && wfi) {
                est = a840_emit_wfi(cs);
            }
        }
        if (est != A840_EMIT_OK) {
            cs->used_dwords = saved_words;
            cs->reloc_count = saved_relocs;
            return a840_rt_status_from_emit(est);
        }
        return A840_RT_OK;
    }

    if (cache_mask != 0u) {
        est = emit_rt_cache_events(cs, cache_mask);
        if (est != A840_EMIT_OK) {
            cs->used_dwords = saved_words;
            cs->reloc_count = saved_relocs;
            return a840_rt_status_from_emit(est);
        }
    }
    if (wait_mem_writes) {
        est = a840_emit_wait_mem_writes(cs);
        if (est != A840_EMIT_OK) {
            cs->used_dwords = saved_words;
            cs->reloc_count = saved_relocs;
            return a840_rt_status_from_emit(est);
        }
    }
    if (wfi) {
        est = a840_emit_wfi(cs);
        if (est != A840_EMIT_OK) {
            cs->used_dwords = saved_words;
            cs->reloc_count = saved_relocs;
            return a840_rt_status_from_emit(est);
        }
    }
    return A840_RT_OK;
}

static void fire_callbacks(A840RtCmdBuffer *cb,
                           const CmdCallbackEntry *entries,
                           size_t count)
{
    size_t i;
    a840_rt_cb_retain(cb);
    for (i = 0; i < count; ++i) {
        if (entries[i].fn) {
            entries[i].fn(cb, entries[i].user_data);
        }
    }
    a840_rt_cb_release(cb);
}

static void complete_pending_head(A840RtQueue *queue)
{
    A840RtCmdBuffer *cb = queue->pending_head;
    if (!cb) {
        return;
    }
    queue->pending_head = cb->next_pending;
    if (!queue->pending_head) {
        queue->pending_tail = NULL;
    }
    cb->next_pending = NULL;
    cb->in_pending_list = false;
    queue->pending_count--;

    cb->state = A840_CB_COMPLETED;
    fire_callbacks(cb, cb->completed_handlers, cb->completed_count);
    release_all_retained(cb);
    a840_rt_cb_release(cb);
}

static void drain_queue_up_to_fence(A840RtQueue *queue, uint64_t up_to_fence)
{
    while (queue->pending_head && queue->pending_head->submit_fence <= up_to_fence) {
        complete_pending_head(queue);
    }
}

/* ---------- Queue API ---------- */

A840RtStatus a840_rt_queue_create(A840RtDevice *device,
                                  uint32_t priority,
                                  A840RtQueue **out_queue)
{
    A840RtQueue *q;
    A840TransportStatus tst;
    A840RtBufferDesc ts_desc;
    A840RtStatus st;

    if (!out_queue) {
        return A840_RT_INVALID_ARG;
    }
    *out_queue = NULL;
    if (!device) {
        return A840_RT_INVALID_ARG;
    }

    q = (A840RtQueue *)calloc(1u, sizeof(*q));
    if (!q) {
        return A840_RT_OOM;
    }

    tst = device->transport.ops->queue_create(device->transport.ctx, priority, &q->queue_handle);
    if (tst != A840_TRANSPORT_OK) {
        free(q);
        return (tst == A840_TRANSPORT_INVALID_ARG) ? A840_RT_INVALID_ARG : A840_RT_TRANSPORT_ERROR;
    }

    memset(&ts_desc, 0, sizeof(ts_desc));
    ts_desc.size_bytes = A840_RT_PAGE_BYTES;
    ts_desc.alignment = A840_RT_PAGE_BYTES;
    ts_desc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_WRITE | A840_BUF_USAGE_CPU_VISIBLE;
    st = a840_rt_buffer_create(device, &ts_desc, &q->ts_buffer);
    if (st != A840_RT_OK) {
        device->transport.ops->queue_destroy(device->transport.ctx, q->queue_handle);
        free(q);
        return st;
    }

    q->device = device;
    q->device_id = device->device_id;
    q->priority = priority;
    a840_rt_device_lock(device);
    device->live_queues++;
    a840_rt_device_unlock(device);

    *out_queue = q;
    return A840_RT_OK;
}

void a840_rt_queue_destroy(A840RtQueue *queue)
{
    A840RtDevice *dev;
    if (!queue) {
        return;
    }
    dev = queue->device;
    a840_rt_queue_poll_completions(queue);
    a840_rt_device_lock(dev);
    while (queue->pending_head) {
        A840RtCmdBuffer *cb = queue->pending_head;
        queue->pending_head = cb->next_pending;
        cb->next_pending = NULL;
        cb->in_pending_list = false;
        queue->pending_count--;
        cb->state = A840_CB_ERROR;
        release_all_retained(cb);
        a840_rt_cb_release(cb);
    }
    queue->pending_tail = NULL;
    a840_rt_device_unlock(dev);

    a840_rt_buffer_release(queue->ts_buffer);
    dev->transport.ops->queue_destroy(dev->transport.ctx, queue->queue_handle);
    a840_rt_device_lock(dev);
    if (dev->live_queues > 0u) {
        dev->live_queues--;
    }
    a840_rt_device_unlock(dev);
    free(queue);
}

uint64_t a840_rt_queue_handle(const A840RtQueue *queue)
{
    return queue ? queue->queue_handle : 0u;
}

size_t a840_rt_queue_pending_count(const A840RtQueue *queue)
{
    return queue ? queue->pending_count : 0u;
}

A840RtStatus a840_rt_queue_poll_completions(A840RtQueue *queue)
{
    if (!queue) {
        return A840_RT_INVALID_ARG;
    }
    for (;;) {
        A840RtDevice *dev = queue->device;
        uint64_t fence = 0u;
        uint64_t qh = 0u;
        A840BackendTransport tr;
        A840TransportStatus tst;

        a840_rt_device_lock(dev);
        if (!queue->pending_head) {
            a840_rt_device_unlock(dev);
            return A840_RT_OK;
        }
        fence = queue->pending_head->submit_fence;
        qh = queue->queue_handle;
        tr = dev->transport;
        a840_rt_device_unlock(dev);

        /* Pass NULL for out_ticks: avoids redundant synchronous A840_WIRE_GET_TIMESTAMP (method 7) ioctl. */
        tst = tr.ops->fence_wait(tr.ctx, qh, fence, 0u, NULL);
        if (tst == A840_TRANSPORT_OK) {
            a840_rt_device_lock(dev);
            drain_queue_up_to_fence(queue, fence);
            a840_rt_device_unlock(dev);
        } else if (tst == A840_TRANSPORT_TIMEOUT) {
            break;
        } else {
            return A840_RT_TRANSPORT_ERROR;
        }
    }
    return A840_RT_OK;
}

A840RtStatus a840_rt_queue_wait_idle(A840RtQueue *queue, uint64_t timeout_ns)
{
    A840RtCmdBuffer *tail;
    A840RtStatus st;
    if (!queue) {
        return A840_RT_INVALID_ARG;
    }
    a840_rt_device_lock(queue->device);
    tail = queue->pending_tail;
    if (!tail) {
        a840_rt_device_unlock(queue->device);
        return A840_RT_OK;
    }
    a840_rt_cb_retain(tail);
    a840_rt_device_unlock(queue->device);
    st = a840_rt_cb_wait_until_completed(tail, timeout_ns);
    a840_rt_cb_release(tail);
    return st;
}

/* ---------- Command Buffer API ---------- */

A840RtStatus a840_rt_cb_create(A840RtQueue *queue,
                               const A840RtCmdBufferDesc *desc,
                               A840RtCmdBuffer **out_cb)
{
    size_t ib_dwords;
    size_t reloc_cap;
    A840RtCmdBuffer *cb;
    A840RtBufferDesc ib_desc;
    A840RtStatus st;
    A840EmitStatus est;

    if (!out_cb) {
        return A840_RT_INVALID_ARG;
    }
    *out_cb = NULL;
    if (!queue) {
        return A840_RT_INVALID_ARG;
    }

    ib_dwords = (desc && desc->ib_capacity_dwords) ? desc->ib_capacity_dwords : A840_RT_DEFAULT_IB_DWORDS;
    reloc_cap = (desc && desc->reloc_capacity) ? desc->reloc_capacity : A840_RT_DEFAULT_RELOC_CAPACITY;
    if (ib_dwords > SIZE_MAX / sizeof(uint32_t) || reloc_cap > SIZE_MAX / sizeof(A840Reloc)) {
        return A840_RT_RANGE_ERROR;
    }

    cb = (A840RtCmdBuffer *)calloc(1u, sizeof(*cb));
    if (!cb) {
        return A840_RT_OOM;
    }

    cb->relocs = (A840Reloc *)calloc(reloc_cap, sizeof(A840Reloc));
    if (!cb->relocs) {
        free(cb);
        return A840_RT_OOM;
    }

    (void)ib_desc;
    st = a840_rt_device_acquire_pooled_bo(queue->device,
                                          (uint64_t)ib_dwords * sizeof(uint32_t),
                                          false, &cb->ib_buffer);
    if (st != A840_RT_OK) {
        free(cb->relocs);
        free(cb);
        return st;
    }

    est = a840_cs_init(&cb->cs, (uint32_t *)cb->ib_buffer->cpu_ptr, ib_dwords,
                       cb->relocs, reloc_cap);
    if (est != A840_EMIT_OK) {
        a840_rt_buffer_release(cb->ib_buffer);
        free(cb->relocs);
        free(cb);
        return a840_rt_status_from_emit(est);
    }

    cb->queue = queue;
    cb->device = queue->device;
    cb->device_id = queue->device_id;
    cb->refcount = 1u;
    cb->state = A840_CB_RECORDING;
    cb->active_encoder = A840_ENCODER_NONE;
    cb->ib_capacity_dwords = ib_dwords;
    cb->reloc_capacity = reloc_cap;
    cb->auto_grow_ib = !(desc && desc->ib_capacity_dwords);
    cb->auto_grow_relocs = !(desc && desc->reloc_capacity);

    *out_cb = cb;
    return A840_RT_OK;
}

void a840_rt_cb_retain(A840RtCmdBuffer *cb)
{
    if (!cb) {
        return;
    }
    a840_rt_device_lock(cb->device);
    if (cb->refcount > 0u) {
        cb->refcount++;
    }
    a840_rt_device_unlock(cb->device);
}

void a840_rt_cb_release(A840RtCmdBuffer *cb)
{
    A840RtDevice *dev;
    if (!cb) {
        return;
    }
    dev = cb->device;
    a840_rt_device_lock(dev);
    if (cb->refcount == 0u) {
        a840_rt_device_unlock(dev);
        return;
    }
    cb->refcount--;
    if (cb->refcount > 0u) {
        a840_rt_device_unlock(dev);
        return;
    }
    release_all_retained(cb);
    free(cb->retained_buffers);
    free(cb->retained_textures);
    free(cb->transient_slabs);
    free(cb->scheduled_handlers);
    free(cb->completed_handlers);
    if (cb->state == A840_CB_COMPLETED || cb->state == A840_CB_RECORDING) {
        a840_rt_device_recycle_pooled_bo(dev, cb->ib_buffer, false);
    } else {
        a840_rt_buffer_release(cb->ib_buffer);
    }
    free(cb->relocs);
    free(cb);
    a840_rt_device_unlock(dev);
}

A840CmdBufferState a840_rt_cb_state(const A840RtCmdBuffer *cb)
{
    return cb ? cb->state : A840_CB_ERROR;
}

size_t a840_rt_cb_used_dwords(const A840RtCmdBuffer *cb)
{
    return cb ? cb->cs.used_dwords : 0u;
}

const uint32_t *a840_rt_cb_words(const A840RtCmdBuffer *cb)
{
    return cb ? cb->cs.words : NULL;
}

size_t a840_rt_cb_reloc_count(const A840RtCmdBuffer *cb)
{
    return cb ? cb->cs.reloc_count : 0u;
}

uint64_t a840_rt_cb_submit_fence(const A840RtCmdBuffer *cb)
{
    return cb ? cb->submit_fence : 0u;
}

uint64_t a840_rt_cb_completion_marker(const A840RtCmdBuffer *cb)
{
    return cb ? cb->completion_marker : 0u;
}

A840RouteDecision a840_rt_cb_last_route(const A840RtCmdBuffer *cb)
{
    A840RouteDecision empty;
    memset(&empty, 0, sizeof(empty));
    return cb ? cb->last_route : empty;
}

size_t a840_rt_cb_retained_buffer_count(const A840RtCmdBuffer *cb)
{
    return cb ? cb->retained_buffer_count : 0u;
}

size_t a840_rt_cb_retained_texture_count(const A840RtCmdBuffer *cb)
{
    return cb ? cb->retained_texture_count : 0u;
}

A840RtStatus a840_rt_cb_add_scheduled_handler(A840RtCmdBuffer *cb,
                                              A840RtCmdCallback fn,
                                              void *user_data)
{
    void *ptr;
    A840RtStatus st;
    if (!cb || !fn) {
        return A840_RT_INVALID_ARG;
    }
    if (cb->state != A840_CB_RECORDING) {
        return A840_RT_STATE_ERROR;
    }
    ptr = cb->scheduled_handlers;
    st = ensure_ptr_cap(&ptr, &cb->scheduled_cap,
                        sizeof(CmdCallbackEntry), cb->scheduled_count + 1u);
    cb->scheduled_handlers = (CmdCallbackEntry *)ptr;
    if (st != A840_RT_OK) {
        return st;
    }
    cb->scheduled_handlers[cb->scheduled_count].fn = fn;
    cb->scheduled_handlers[cb->scheduled_count].user_data = user_data;
    cb->scheduled_count++;
    return A840_RT_OK;
}

A840RtStatus a840_rt_cb_add_completed_handler(A840RtCmdBuffer *cb,
                                              A840RtCmdCallback fn,
                                              void *user_data)
{
    void *ptr;
    A840RtStatus st;
    if (!cb || !fn) {
        return A840_RT_INVALID_ARG;
    }
    if (cb->state != A840_CB_RECORDING) {
        return A840_RT_STATE_ERROR;
    }
    ptr = cb->completed_handlers;
    st = ensure_ptr_cap(&ptr, &cb->completed_cap,
                        sizeof(CmdCallbackEntry), cb->completed_count + 1u);
    cb->completed_handlers = (CmdCallbackEntry *)ptr;
    if (st != A840_RT_OK) {
        return st;
    }
    cb->completed_handlers[cb->completed_count].fn = fn;
    cb->completed_handlers[cb->completed_count].user_data = user_data;
    cb->completed_count++;
    return A840_RT_OK;
}

A840RtStatus a840_rt_cb_encode_barrier(A840RtCmdBuffer *cb,
                                       uint32_t cache_mask,
                                       bool wait_mem_writes,
                                       bool wfi)
{
    if (!cb) {
        return A840_RT_INVALID_ARG;
    }
    if (cb->state != A840_CB_RECORDING || cb->active_encoder != A840_ENCODER_NONE) {
        return A840_RT_STATE_ERROR;
    }
    {
        A840RtStatus hst = ensure_cb_headroom(cb, 24u, 0u);
        if (hst != A840_RT_OK) return hst;
    }
    return emit_barrier_tx(&cb->cs, cache_mask, wait_mem_writes, wfi);
}

A840RtStatus a840_rt_cb_alloc_transient(A840RtCmdBuffer *cb,
                                        size_t size_bytes,
                                        size_t alignment,
                                        A840RtBuffer **out_buffer,
                                        uint64_t *out_offset,
                                        void **out_cpu_ptr,
                                        uint64_t *out_gpu_va)
{
    size_t eff_align = alignment ? alignment : 64u;
    uint64_t aligned_off = 0u;
    A840RtBuffer *slab = NULL;
    A840RtStatus st;

    if (!cb || size_bytes == 0u || !out_buffer || !out_offset || !out_cpu_ptr || !out_gpu_va) {
        return A840_RT_INVALID_ARG;
    }
    if (cb->state != A840_CB_RECORDING) {
        return A840_RT_STATE_ERROR;
    }
    if ((eff_align & (eff_align - 1u)) != 0u) {
        return A840_RT_ALIGNMENT;
    }
    if (eff_align < 64u) {
        eff_align = 64u;
    }

    if (cb->transient_slab_count > 0u) {
        A840RtBuffer *cur = cb->transient_slabs[cb->transient_slab_count - 1u];
        const uint64_t mask = (uint64_t)eff_align - 1u;
        if (cb->transient_cursor <= UINT64_MAX - mask) {
            const uint64_t off = (cb->transient_cursor + mask) & ~mask;
            if (off <= cur->size_bytes && (uint64_t)size_bytes <= cur->size_bytes - off) {
                slab = cur;
                aligned_off = off;
                cb->transient_cursor = off + (uint64_t)size_bytes;
            }
        }
    }

    if (!slab) {
        uint64_t alloc_bytes = A840_RT_SLAB_BYTES;
        void *ptr;
        if ((uint64_t)size_bytes > alloc_bytes) {
            alloc_bytes = ((uint64_t)size_bytes + (A840_RT_PAGE_BYTES - 1u)) &
                          ~((uint64_t)A840_RT_PAGE_BYTES - 1u);
        }
        ptr = cb->transient_slabs;
        st = ensure_ptr_cap(&ptr, &cb->transient_slab_cap,
                            sizeof(A840RtBuffer *), cb->transient_slab_count + 1u);
        cb->transient_slabs = (A840RtBuffer **)ptr;
        if (st != A840_RT_OK) {
            return st;
        }
        st = a840_rt_device_acquire_pooled_bo(cb->device, alloc_bytes, true, &slab);
        if (st != A840_RT_OK || !slab || !slab->cpu_ptr) {
            if (slab) {
                a840_rt_buffer_release(slab);
            }
            return (st != A840_RT_OK) ? st : A840_RT_OOM;
        }
        cb->transient_slabs[cb->transient_slab_count++] = slab;
        aligned_off = 0u;
        cb->transient_cursor = (uint64_t)size_bytes;
    }

    *out_buffer = slab;
    *out_offset = aligned_off;
    *out_cpu_ptr = (uint8_t *)slab->cpu_ptr + aligned_off;
    *out_gpu_va = slab->gpu_va + aligned_off;
    return A840_RT_OK;
}

A840RtStatus a840_rt_cb_encode_mem_write64(A840RtCmdBuffer *cb,
                                           A840RtBuffer *dst_buffer,
                                           uint64_t dst_offset,
                                           uint64_t value)
{
    A840RtStatus st;
    A840EmitStatus est;

    if (!cb) {
        return A840_RT_INVALID_ARG;
    }
    if (cb->state != A840_CB_RECORDING || cb->active_encoder != A840_ENCODER_NONE) {
        return A840_RT_STATE_ERROR;
    }
    st = check_buffer_range(cb->device, dst_buffer, dst_offset, sizeof(uint64_t));
    if (st != A840_RT_OK) {
        return st;
    }
    st = pre_reserve_buffers(cb, 1u);
    if (st != A840_RT_OK) {
        return st;
    }
    st = ensure_cb_headroom(cb, A840_EMIT_MEM_WRITE64_MAX_DWORDS, 1u);
    if (st != A840_RT_OK) {
        return st;
    }
    est = a840_emit_mem_write64(&cb->cs, dst_buffer->bo_handle,
                                dst_buffer->gpu_va + dst_offset, value);
    if (est != A840_EMIT_OK) {
        return a840_rt_status_from_emit(est);
    }
    retain_buffer_reserved(cb, dst_buffer);
    return A840_RT_OK;
}

A840RtStatus a840_rt_cb_encode_timestamp(A840RtCmdBuffer *cb,
                                         A840RtBuffer *dst_buffer,
                                         uint64_t dst_offset,
                                         uint64_t payload,
                                         bool sample_gpu_clock)
{
    A840RtStatus st;
    A840EmitStatus est;
    uint32_t event_id;

    if (!cb) {
        return A840_RT_INVALID_ARG;
    }
    if (cb->state != A840_CB_RECORDING || cb->active_encoder != A840_ENCODER_NONE) {
        return A840_RT_STATE_ERROR;
    }
    st = check_buffer_range(cb->device, dst_buffer, dst_offset, sizeof(uint64_t));
    if (st != A840_RT_OK) {
        return st;
    }
    st = pre_reserve_buffers(cb, 1u);
    if (st != A840_RT_OK) {
        return st;
    }
    st = ensure_cb_headroom(cb, A840_EMIT_TIMESTAMP_EVENT_MAX_DWORDS, 1u);
    if (st != A840_RT_OK) {
        return st;
    }
    event_id = A840_EVENT_RB_DONE_TS | (sample_gpu_clock ? A840_TIMESTAMP_GPU_CLOCK : 0u);
    est = a840_emit_timestamp_event(&cb->cs, event_id, dst_buffer->bo_handle,
                                    dst_buffer->gpu_va + dst_offset, payload);
    if (est != A840_EMIT_OK) {
        return a840_rt_status_from_emit(est);
    }
    retain_buffer_reserved(cb, dst_buffer);
    return A840_RT_OK;
}

A840RtStatus a840_rt_cb_commit(A840RtCmdBuffer *cb)
{
    A840RtQueue *q;
    uint64_t slot_count;
    uint64_t slot_idx;
    uint64_t slot_va;
    uint64_t marker;
    size_t saved_words;
    size_t saved_relocs;
    A840EmitStatus est;
    A840RtStatus st;
    A840SubmitIb ib;
    A840SubmitDesc submit;
    A840SubmitReply reply;
    A840TransportStatus tst;

    if (!cb) {
        return A840_RT_INVALID_ARG;
    }
    a840_rt_device_lock(cb->device);
    if (cb->state != A840_CB_RECORDING ||
        cb->active_encoder != A840_ENCODER_NONE ||
        cb->cs.used_dwords == 0u) {
        a840_rt_device_unlock(cb->device);
        return A840_RT_STATE_ERROR;
    }

    q = cb->queue;
    slot_count = q->ts_buffer->alloc_bytes / sizeof(uint64_t);
    slot_idx = q->next_ts_slot % slot_count;
    slot_va = q->ts_buffer->gpu_va + slot_idx * sizeof(uint64_t);
    marker = q->next_completion_marker + 1u;

    st = pre_reserve_buffers(cb, 1u);
    if (st != A840_RT_OK) {
        a840_rt_device_unlock(cb->device);
        return st;
    }

    st = ensure_cb_headroom(cb, A840_EMIT_TIMESTAMP_EVENT_MAX_DWORDS, 1u);
    if (st != A840_RT_OK) {
        a840_rt_device_unlock(cb->device);
        return st;
    }
    saved_words = cb->cs.used_dwords;
    saved_relocs = cb->cs.reloc_count;
    est = a840_emit_timestamp_event(&cb->cs, A840_EVENT_RB_DONE_TS,
                                    q->ts_buffer->bo_handle, slot_va, marker);
    if (est != A840_EMIT_OK) {
        /* Transactional rollback: preserve CS & RECORDING state. */
        cb->cs.used_dwords = saved_words;
        cb->cs.reloc_count = saved_relocs;
        a840_rt_device_unlock(cb->device);
        return a840_rt_status_from_emit(est);
    }

    retain_buffer_reserved(cb, q->ts_buffer);

    memset(&ib, 0, sizeof(ib));
    ib.bo_handle = cb->ib_buffer->bo_handle;
    ib.gpu_va = cb->ib_buffer->gpu_va;
    ib.bytes = (uint64_t)cb->cs.used_dwords * sizeof(uint32_t);

    memset(&submit, 0, sizeof(submit));
    submit.queue = q->queue_handle;
    submit.ibs = &ib;
    submit.ib_count = 1u;
    submit.relocs = cb->cs.relocs;
    submit.reloc_count = (uint32_t)cb->cs.reloc_count;

    memset(&reply, 0, sizeof(reply));
    cb->state = A840_CB_COMMITTED;
    tst = cb->device->transport.ops->queue_submit(cb->device->transport.ctx, &submit, &reply);
    if (tst != A840_TRANSPORT_OK) {
        cb->cs.used_dwords = saved_words;
        cb->cs.reloc_count = saved_relocs;
        cb->state = A840_CB_ERROR;
        a840_rt_device_unlock(cb->device);
        return A840_RT_TRANSPORT_ERROR;
    }

    q->next_ts_slot++;
    q->next_completion_marker = marker;
    cb->submit_fence = reply.fence;
    cb->completion_marker = marker;
    cb->ts_slot_va = slot_va;

    /* Enqueue on queue's FIFO pending list and retain a queue-owned reference. */
    a840_rt_cb_retain(cb);
    cb->next_pending = NULL;
    cb->in_pending_list = true;
    if (q->pending_tail) {
        q->pending_tail->next_pending = cb;
    } else {
        q->pending_head = cb;
    }
    q->pending_tail = cb;
    q->pending_count++;

    cb->state = A840_CB_SCHEDULED;
    fire_callbacks(cb, cb->scheduled_handlers, cb->scheduled_count);

    {
        /* Avoid synchronous WaitFence(0) timeout ioctl spam on normal 2-4 deep pipelined frames;
         * the retire queue drains fences asynchronously and only deep backlogs auto-poll here. */
        const bool should_poll = (q->pending_count >= 16u);
        a840_rt_device_unlock(cb->device);
        if (should_poll) {
            a840_rt_queue_poll_completions(q);
        }
    }
    return A840_RT_OK;
}

A840RtStatus a840_rt_cb_get_wait_info(const A840RtCmdBuffer *cb, A840RtWaitInfo *out_info)
{
    A840RtDevice *dev;
    if (!cb || !out_info) {
        return A840_RT_INVALID_ARG;
    }
    memset(out_info, 0, sizeof(*out_info));
    dev = cb->device;
    a840_rt_device_lock(dev);
    if (cb->state == A840_CB_COMPLETED) {
        out_info->already_completed = true;
        a840_rt_device_unlock(dev);
        return A840_RT_OK;
    }
    if (cb->state != A840_CB_SCHEDULED) {
        a840_rt_device_unlock(dev);
        return A840_RT_STATE_ERROR;
    }
    out_info->transport = dev->transport;
    out_info->queue_handle = cb->queue->queue_handle;
    out_info->submit_fence = cb->submit_fence;
    out_info->already_completed = false;
    a840_rt_device_unlock(dev);
    return A840_RT_OK;
}

A840RtStatus a840_rt_cb_complete_waited(A840RtCmdBuffer *cb)
{
    A840RtDevice *dev;
    if (!cb) {
        return A840_RT_INVALID_ARG;
    }
    dev = cb->device;
    a840_rt_device_lock(dev);
    if (cb->state == A840_CB_COMPLETED) {
        a840_rt_device_unlock(dev);
        return A840_RT_OK;
    }
    if (cb->state != A840_CB_SCHEDULED) {
        a840_rt_device_unlock(dev);
        return A840_RT_STATE_ERROR;
    }
    drain_queue_up_to_fence(cb->queue, cb->submit_fence);
    a840_rt_device_unlock(dev);
    return A840_RT_OK;
}

A840RtStatus a840_rt_cb_wait_until_completed(A840RtCmdBuffer *cb, uint64_t timeout_ns)
{
    A840RtWaitInfo wi;
    A840RtStatus st;
    A840TransportStatus tst;

    st = a840_rt_cb_get_wait_info(cb, &wi);
    if (st != A840_RT_OK) {
        return st;
    }
    if (wi.already_completed) {
        return A840_RT_OK;
    }

    /* Pass NULL for out_ticks: eliminates 49% KMD ioctl overhead (A840_WIRE_GET_TIMESTAMP method 7). */
    tst = wi.transport.ops->fence_wait(wi.transport.ctx,
                                       wi.queue_handle,
                                       wi.submit_fence, timeout_ns, NULL);
    if (tst == A840_TRANSPORT_TIMEOUT) {
        return A840_RT_TIMEOUT;
    }
    if (tst != A840_TRANSPORT_OK) {
        return A840_RT_TRANSPORT_ERROR;
    }

    return a840_rt_cb_complete_waited(cb);
}

/* ---------- Blit Encoder ---------- */

static A840RtStatus check_blit_active(const A840RtBlitEncoder *enc)
{
    if (!enc || !enc->cb) {
        return A840_RT_INVALID_ARG;
    }
    if (enc->ended || enc->cb->state != A840_CB_RECORDING ||
        enc->cb->active_encoder != A840_ENCODER_BLIT ||
        enc->cb->active_encoder_ptr != enc) {
        return A840_RT_STATE_ERROR;
    }
    return A840_RT_OK;
}

A840RtStatus a840_rt_cb_begin_blit(A840RtCmdBuffer *cb, A840RtBlitEncoder **out_enc)
{
    A840RtBlitEncoder *enc;

    if (!out_enc) {
        return A840_RT_INVALID_ARG;
    }
    *out_enc = NULL;
    if (!cb) {
        return A840_RT_INVALID_ARG;
    }
    if (cb->state != A840_CB_RECORDING || cb->active_encoder != A840_ENCODER_NONE) {
        return A840_RT_STATE_ERROR;
    }

    enc = (A840RtBlitEncoder *)calloc(1u, sizeof(*enc));
    if (!enc) {
        return A840_RT_OOM;
    }
    enc->cb = cb;
    cb->active_encoder = A840_ENCODER_BLIT;
    cb->active_encoder_ptr = enc;

    *out_enc = enc;
    return A840_RT_OK;
}

A840RtStatus a840_rt_blit_copy_buffer(A840RtBlitEncoder *enc,
                                      A840RtBuffer *src_buffer,
                                      uint64_t src_offset,
                                      A840RtBuffer *dst_buffer,
                                      uint64_t dst_offset,
                                      uint32_t bytes)
{
    A840RtCmdBuffer *cb;
    A840RtStatus st;
    A840BlitRouteQuery rq;
    A840RouteDecision dec;
    A840EmitStatus est;

    st = check_blit_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    cb = enc->cb;

    st = check_buffer_range(cb->device, src_buffer, src_offset, (uint64_t)bytes);
    if (st != A840_RT_OK) {
        return st;
    }
    st = check_buffer_range(cb->device, dst_buffer, dst_offset, (uint64_t)bytes);
    if (st != A840_RT_OK) {
        return st;
    }

    memset(&rq, 0, sizeof(rq));
    rq.is_buffer_copy = true;
    dec = a840_router_eval_blit(&cb->device->router, &rq);
    cb->last_route = dec;
    if (dec.path != A840_ROUTE_PATH_RAW) {
        return A840_RT_FALLBACK_REQUIRED;
    }

    st = pre_reserve_buffers(cb, 2u);
    if (st != A840_RT_OK) {
        return st;
    }

    st = ensure_cb_headroom(cb, A840_EMIT_BUFFER_COPY_MAX_DWORDS, 2u);
    if (st != A840_RT_OK) {
        return st;
    }
    est = a840_emit_buffer_copy(&cb->cs,
                                src_buffer->bo_handle, src_buffer->gpu_va + src_offset,
                                dst_buffer->bo_handle, dst_buffer->gpu_va + dst_offset,
                                bytes);
    if (est != A840_EMIT_OK) {
        return a840_rt_status_from_emit(est);
    }
    retain_buffer_reserved(cb, src_buffer);
    retain_buffer_reserved(cb, dst_buffer);
    return A840_RT_OK;
}

A840RtStatus a840_rt_blit_copy_buffer_texture_raw(A840RtBlitEncoder *enc,
                                                  A840RtBuffer *buffer,
                                                  uint64_t buffer_offset,
                                                  uint32_t buffer_row_bytes,
                                                  A840RtTexture *texture,
                                                  uint32_t tex_level,
                                                  uint32_t tex_slice,
                                                  uint32_t tex_bx,
                                                  uint32_t tex_by,
                                                  uint32_t blocks_x,
                                                  uint32_t blocks_y,
                                                  bool buffer_to_texture)
{
    A840RtCmdBuffer *cb;
    A840RtStatus st;
    A840BlitRouteQuery rq;
    A840RouteDecision dec;
    uint64_t sub_off = 0u;
    uint32_t sub_pitch = 0u, sub_w = 0u, sub_h = 0u;
    uint32_t block_bytes;
    uint64_t row_bytes, buf_total, tex_start, tex_end;

    st = check_blit_active(enc);
    if (st != A840_RT_OK) return st;
    cb = enc->cb;
    if (!buffer || !texture || !texture->format_caps || blocks_x == 0u || blocks_y == 0u) {
        return A840_RT_INVALID_ARG;
    }
    if (texture->tile_mode != A840_TILE_LINEAR) {
        return A840_RT_UNSUPPORTED;
    }
    block_bytes = texture->format_caps->block_bits / 8u;
    if (block_bytes == 0u) return A840_RT_UNSUPPORTED;

    st = a840_rt_texture_get_subresource_layout(texture, tex_level, tex_slice,
                                                &sub_off, &sub_pitch, &sub_w, &sub_h);
    if (st != A840_RT_OK) return st;

    row_bytes = (uint64_t)blocks_x * (uint64_t)block_bytes;
    if (buffer_row_bytes == 0u) buffer_row_bytes = (uint32_t)row_bytes;
    if ((uint64_t)buffer_row_bytes < row_bytes ||
        (uint64_t)tex_bx * (uint64_t)block_bytes + row_bytes > (uint64_t)sub_pitch) {
        return A840_RT_RANGE_ERROR;
    }
    buf_total = (uint64_t)(blocks_y - 1u) * (uint64_t)buffer_row_bytes + row_bytes;
    st = check_buffer_range(cb->device, buffer, buffer_offset, buf_total);
    if (st != A840_RT_OK) return st;

    tex_start = sub_off + (uint64_t)tex_by * (uint64_t)sub_pitch + (uint64_t)tex_bx * (uint64_t)block_bytes;
    tex_end = tex_start + (uint64_t)(blocks_y - 1u) * (uint64_t)sub_pitch + row_bytes;
    if (tex_end > texture->alloc_bytes) return A840_RT_RANGE_ERROR;
    if ((buffer_offset & 3u) != 0u || (buffer_row_bytes & 3u) != 0u ||
        (row_bytes & 3u) != 0u || (tex_start & 3u) != 0u || (sub_pitch & 3u) != 0u) {
        return A840_RT_ALIGNMENT;
    }

    memset(&rq, 0, sizeof(rq));
    rq.is_buffer_copy = true;
    dec = a840_router_eval_blit(&cb->device->router, &rq);
    cb->last_route = dec;
    if (dec.path != A840_ROUTE_PATH_RAW) return A840_RT_FALLBACK_REQUIRED;

    st = pre_reserve_buffers(cb, 1u);
    if (st != A840_RT_OK) return st;
    st = pre_reserve_textures(cb, 1u);
    if (st != A840_RT_OK) return st;

    /* Fast path: tightly matching row pitch -> single GPU CP_MEMCPY for the entire mip level. */
    if (buffer_row_bytes == sub_pitch && tex_bx == 0u && row_bytes == (uint64_t)sub_pitch &&
        (uint64_t)blocks_y * (uint64_t)sub_pitch <= UINT32_MAX) {
        const uint32_t total = blocks_y * sub_pitch;
        A840EmitStatus est;
        st = ensure_cb_headroom(cb, A840_EMIT_BUFFER_COPY_MAX_DWORDS, 2u);
        if (st != A840_RT_OK) return st;
        est = buffer_to_texture
            ? a840_emit_buffer_copy(&cb->cs, buffer->bo_handle, buffer->gpu_va + buffer_offset,
                                    texture->bo_handle, texture->gpu_va + tex_start, total)
            : a840_emit_buffer_copy(&cb->cs, texture->bo_handle, texture->gpu_va + tex_start,
                                    buffer->bo_handle, buffer->gpu_va + buffer_offset, total);
        if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    } else {
        uint32_t r;
        for (r = 0u; r < blocks_y; ++r) {
            const uint64_t bva = buffer->gpu_va + buffer_offset + (uint64_t)r * (uint64_t)buffer_row_bytes;
            const uint64_t tva = texture->gpu_va + tex_start + (uint64_t)r * (uint64_t)sub_pitch;
            A840EmitStatus est;
            st = ensure_cb_headroom(cb, A840_EMIT_BUFFER_COPY_MAX_DWORDS, 2u);
            if (st != A840_RT_OK) return st;
            est = buffer_to_texture
                ? a840_emit_buffer_copy(&cb->cs, buffer->bo_handle, bva,
                                        texture->bo_handle, tva, (uint32_t)row_bytes)
                : a840_emit_buffer_copy(&cb->cs, texture->bo_handle, tva,
                                        buffer->bo_handle, bva, (uint32_t)row_bytes);
            if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
        }
    }
    retain_buffer_reserved(cb, buffer);
    retain_texture_reserved(cb, texture);
    (void)a840_rt_blit_barrier(enc, A840_CACHE_UCHE_INV, true, true);
    return A840_RT_OK;
}

A840RtStatus a840_rt_blit_clear_2d(A840RtBlitEncoder *enc,
                                   A840RtTexture *dst_texture,
                                   const A840Rect2D *rect,
                                   const uint32_t color[4])
{
    A840RtCmdBuffer *cb;
    A840RtStatus st;
    A840BlitRouteQuery rq;
    A840RouteDecision dec;
    A840Clear2DDesc clear_desc;
    A840EmitStatus est;

    st = check_blit_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (!rect || !color) {
        return A840_RT_INVALID_ARG;
    }
    cb = enc->cb;

    st = check_texture_owner(cb->device, dst_texture);
    if (st != A840_RT_OK) {
        return st;
    }

    memset(&rq, 0, sizeof(rq));
    rq.is_clear = true;
    rq.dst_mtl_format = dst_texture->mtl_pixel_format;
    rq.tex_type = dst_texture->tex_type;
    rq.dst_tile_mode = dst_texture->tile_mode;
    dec = a840_router_eval_blit(&cb->device->router, &rq);
    cb->last_route = dec;
    if (dec.path != A840_ROUTE_PATH_RAW) {
        return A840_RT_FALLBACK_REQUIRED;
    }

    st = pre_reserve_textures(cb, 1u);
    if (st != A840_RT_OK) {
        return st;
    }

    memset(&clear_desc, 0, sizeof(clear_desc));
    a840_rt_texture_as_surface2d(dst_texture, &clear_desc.dst);
    clear_desc.rect = *rect;
    memcpy(clear_desc.color, color, sizeof(clear_desc.color));

    st = ensure_cb_headroom(cb, A840_EMIT_2D_CLEAR_MAX_DWORDS + 3u, 2u);
    if (st != A840_RT_OK) {
        return st;
    }
    {
        const size_t saved_words = cb->cs.used_dwords;
        const size_t saved_relocs = cb->cs.reloc_count;
        st = emit_a2d_scissor_for_rect(&cb->cs, rect->x, rect->y, rect->width, rect->height);
        if (st != A840_RT_OK) {
            cb->cs.used_dwords = saved_words;
            cb->cs.reloc_count = saved_relocs;
            return st;
        }
        est = a840_emit_2d_clear(&cb->cs, &clear_desc);
        if (est != A840_EMIT_OK) {
            cb->cs.used_dwords = saved_words;
            cb->cs.reloc_count = saved_relocs;
            return a840_rt_status_from_emit(est);
        }
    }
    enc->did_2d_op = true;
    retain_texture_reserved(cb, dst_texture);
    return A840_RT_OK;
}

A840RtStatus a840_rt_blit_2d(A840RtBlitEncoder *enc,
                             A840RtTexture *src_texture,
                             const A840Rect2D *src_rect,
                             A840RtTexture *dst_texture,
                             const A840Rect2D *dst_rect,
                             uint32_t filter)
{
    A840RtCmdBuffer *cb;
    A840RtStatus st;
    A840BlitRouteQuery rq;
    A840RouteDecision dec;
    A840Blit2DDesc blit_desc;
    A840EmitStatus est;

    st = check_blit_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (!src_rect || !dst_rect) {
        return A840_RT_INVALID_ARG;
    }
    cb = enc->cb;

    st = check_texture_owner(cb->device, src_texture);
    if (st != A840_RT_OK) {
        return st;
    }
    st = check_texture_owner(cb->device, dst_texture);
    if (st != A840_RT_OK) {
        return st;
    }

    memset(&rq, 0, sizeof(rq));
    rq.src_mtl_format = src_texture->mtl_pixel_format;
    rq.dst_mtl_format = dst_texture->mtl_pixel_format;
    rq.tex_type = (src_texture->tex_type == A840_TEX_3D || dst_texture->tex_type == A840_TEX_3D)
                      ? A840_TEX_3D
                      : dst_texture->tex_type;
    rq.src_tile_mode = src_texture->tile_mode;
    rq.dst_tile_mode = dst_texture->tile_mode;
    rq.filter = filter;
    dec = a840_router_eval_blit(&cb->device->router, &rq);
    cb->last_route = dec;
    if (dec.path != A840_ROUTE_PATH_RAW) {
        return A840_RT_FALLBACK_REQUIRED;
    }

    /* Check whether src and dst share overlapping VA storage (same texture or
     * aliased views). Metal allows same-texture blits (e.g. QuartzCore warmup_shaders
     * copying (0,0,8x8) -> (8,8,8x8) within one 776x24 texture), whereas the raw
     * hardware 2D emitter strictly rejects overlapping storage (A840_EMIT_ALIAS). */
    {
        const uint64_t src_end = src_texture->gpu_va + src_texture->alloc_bytes;
        const uint64_t dst_end = dst_texture->gpu_va + dst_texture->alloc_bytes;
        const bool aliased = (src_texture == dst_texture) ||
                             (src_texture->alloc_bytes > 0u && dst_texture->alloc_bytes > 0u &&
                              src_texture->gpu_va < dst_end && dst_texture->gpu_va < src_end);
        if (aliased) {
            A840RtTextureDesc scratch_desc;
            A840RtTexture *scratch = NULL;
            A840Rect2D scratch_rect;
            A840Blit2DDesc step1, step2;
            size_t saved_words, saved_relocs;

            if (src_rect->width == 0u || src_rect->height == 0u ||
                dst_rect->width == 0u || dst_rect->height == 0u ||
                src_rect->x > src_texture->width || src_rect->width > src_texture->width - src_rect->x ||
                src_rect->y > src_texture->height || src_rect->height > src_texture->height - src_rect->y ||
                dst_rect->x > dst_texture->width || dst_rect->width > dst_texture->width - dst_rect->x ||
                dst_rect->y > dst_texture->height || dst_rect->height > dst_texture->height - dst_rect->y) {
                return A840_RT_RANGE_ERROR;
            }
            if (src_texture == dst_texture &&
                src_rect->x == dst_rect->x && src_rect->y == dst_rect->y &&
                src_rect->width == dst_rect->width && src_rect->height == dst_rect->height) {
                st = pre_reserve_textures(cb, 1u);
                if (st != A840_RT_OK) {
                    return st;
                }
                retain_texture_reserved(cb, src_texture);
                return A840_RT_OK;
            }

            memset(&scratch_desc, 0, sizeof(scratch_desc));
            scratch_desc.mtl_pixel_format = dst_texture->mtl_pixel_format;
            scratch_desc.tex_type = A840_TEX_2D;
            scratch_desc.width = dst_rect->width;
            scratch_desc.height = dst_rect->height;
            scratch_desc.depth = 1u;
            scratch_desc.array_layers = 1u;
            scratch_desc.mip_levels = 1u;
            scratch_desc.samples = 1u;
            scratch_desc.tile_mode = A840_TILE_LINEAR;
            scratch_desc.usage_flags = A840_TEX_USAGE_SHADER_READ | A840_TEX_USAGE_RENDER_TARGET;

            st = a840_rt_texture_create(cb->device, &scratch_desc, &scratch);
            if (st != A840_RT_OK) {
                return st;
            }
            st = pre_reserve_textures(cb, 3u);
            if (st != A840_RT_OK) {
                a840_rt_texture_release(scratch);
                return st;
            }

            scratch_rect.x = 0u;
            scratch_rect.y = 0u;
            scratch_rect.width = dst_rect->width;
            scratch_rect.height = dst_rect->height;

            memset(&step1, 0, sizeof(step1));
            a840_rt_texture_as_surface2d(src_texture, &step1.src);
            a840_rt_texture_as_surface2d(scratch, &step1.dst);
            step1.src_rect = *src_rect;
            step1.dst_rect = scratch_rect;
            step1.filter = filter;

            memset(&step2, 0, sizeof(step2));
            a840_rt_texture_as_surface2d(scratch, &step2.src);
            a840_rt_texture_as_surface2d(dst_texture, &step2.dst);
            step2.src_rect = scratch_rect;
            step2.dst_rect = *dst_rect;
            step2.filter = A840_FILTER_NEAREST;

            st = ensure_cb_headroom(cb, 2u * (A840_EMIT_2D_BLIT_MAX_DWORDS + 3u) + 24u, 8u);
            if (st != A840_RT_OK) {
                a840_rt_texture_release(scratch);
                return st;
            }
            saved_words = cb->cs.used_dwords;
            saved_relocs = cb->cs.reloc_count;
            st = emit_a2d_scissor_for_rect(&cb->cs, 0u, 0u, scratch_rect.width, scratch_rect.height);
            if (st != A840_RT_OK) {
                cb->cs.used_dwords = saved_words;
                cb->cs.reloc_count = saved_relocs;
                a840_rt_texture_release(scratch);
                return st;
            }
            est = a840_emit_2d_blit(&cb->cs, &step1);
            if (est != A840_EMIT_OK) {
                cb->cs.used_dwords = saved_words;
                cb->cs.reloc_count = saved_relocs;
                a840_rt_texture_release(scratch);
                return a840_rt_status_from_emit(est);
            }
            st = emit_barrier_tx(&cb->cs,
                                 A840_RT_CACHE_CCU_RESOLVE_CLEAN | A840_CACHE_CCU_FLUSH_COLOR |
                                 A840_CACHE_CCU_INV_COLOR | A840_CACHE_UCHE_INV,
                                 true, true);
            if (st != A840_RT_OK) {
                cb->cs.used_dwords = saved_words;
                cb->cs.reloc_count = saved_relocs;
                a840_rt_texture_release(scratch);
                return st;
            }
            st = emit_a2d_scissor_for_rect(&cb->cs, dst_rect->x, dst_rect->y, dst_rect->width, dst_rect->height);
            if (st != A840_RT_OK) {
                cb->cs.used_dwords = saved_words;
                cb->cs.reloc_count = saved_relocs;
                a840_rt_texture_release(scratch);
                return st;
            }
            est = a840_emit_2d_blit(&cb->cs, &step2);
            if (est != A840_EMIT_OK) {
                cb->cs.used_dwords = saved_words;
                cb->cs.reloc_count = saved_relocs;
                a840_rt_texture_release(scratch);
                return a840_rt_status_from_emit(est);
            }
            enc->did_2d_op = true;
            retain_texture_reserved(cb, src_texture);
            retain_texture_reserved(cb, dst_texture);
            retain_texture_reserved(cb, scratch);
            a840_rt_texture_release(scratch);
            return A840_RT_OK;
        }
    }

    st = pre_reserve_textures(cb, 2u);
    if (st != A840_RT_OK) {
        return st;
    }

    memset(&blit_desc, 0, sizeof(blit_desc));
    a840_rt_texture_as_surface2d(src_texture, &blit_desc.src);
    a840_rt_texture_as_surface2d(dst_texture, &blit_desc.dst);
    blit_desc.src_rect = *src_rect;
    blit_desc.dst_rect = *dst_rect;
    blit_desc.filter = filter;

    st = ensure_cb_headroom(cb, A840_EMIT_2D_BLIT_MAX_DWORDS + 3u, 4u);
    if (st != A840_RT_OK) {
        return st;
    }
    {
        const size_t saved_words = cb->cs.used_dwords;
        const size_t saved_relocs = cb->cs.reloc_count;
        st = emit_a2d_scissor_for_rect(&cb->cs, dst_rect->x, dst_rect->y, dst_rect->width, dst_rect->height);
        if (st != A840_RT_OK) {
            cb->cs.used_dwords = saved_words;
            cb->cs.reloc_count = saved_relocs;
            return st;
        }
        est = a840_emit_2d_blit(&cb->cs, &blit_desc);
        if (est != A840_EMIT_OK) {
            cb->cs.used_dwords = saved_words;
            cb->cs.reloc_count = saved_relocs;
            return a840_rt_status_from_emit(est);
        }
    }
    enc->did_2d_op = true;
    retain_texture_reserved(cb, src_texture);
    retain_texture_reserved(cb, dst_texture);
    return A840_RT_OK;
}

A840RtStatus a840_rt_blit_barrier(A840RtBlitEncoder *enc,
                                  uint32_t cache_mask,
                                  bool wait_mem_writes,
                                  bool wfi)
{
    A840RtStatus st = check_blit_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    st = ensure_cb_headroom(enc->cb, 24u, 0u);
    if (st != A840_RT_OK) {
        return st;
    }
    st = emit_barrier_tx(&enc->cb->cs, cache_mask, wait_mem_writes, wfi);
    if (st == A840_RT_OK &&
        (cache_mask & (A840_RT_CACHE_CCU_RESOLVE_CLEAN | A840_CACHE_CCU_FLUSH_COLOR)) != 0u &&
        (cache_mask & A840_CACHE_UCHE_INV) != 0u) {
        enc->did_2d_op = false;
    }
    return st;
}

A840RtStatus a840_rt_blit_end(A840RtBlitEncoder *enc)
{
    A840RtStatus st = check_blit_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    /* Flush A8XX 2D blit cache + CCU and invalidate UCHE/TPL1 before any
     * subsequent render/compute/scanout pass reads the blitted texture. */
    if (enc->did_2d_op) {
        st = ensure_cb_headroom(enc->cb, 24u, 0u);
        if (st != A840_RT_OK) {
            return st;
        }
        st = emit_barrier_tx(&enc->cb->cs,
                             A840_RT_CACHE_CCU_RESOLVE_CLEAN | A840_CACHE_CCU_FLUSH_COLOR |
                             A840_RT_CACHE_UCHE_CLEAN | A840_CACHE_CCU_INV_COLOR |
                             A840_CACHE_UCHE_INV,
                             true, true);
        if (st != A840_RT_OK) {
            return st;
        }
        enc->did_2d_op = false;
    }
    enc->ended = true;
    enc->cb->active_encoder = A840_ENCODER_NONE;
    enc->cb->active_encoder_ptr = NULL;
    return A840_RT_OK;
}

void a840_rt_blit_destroy(A840RtBlitEncoder *enc)
{
    if (!enc) {
        return;
    }
    if (!enc->ended && enc->cb && enc->cb->active_encoder_ptr == enc) {
        enc->cb->active_encoder = A840_ENCODER_NONE;
        enc->cb->active_encoder_ptr = NULL;
    }
    free(enc);
}

/* ---------- Compute Encoder ---------- */

static A840RtStatus check_compute_active(const A840RtComputeEncoder *enc)
{
    if (!enc || !enc->cb) {
        return A840_RT_INVALID_ARG;
    }
    if (enc->ended || enc->cb->state != A840_CB_RECORDING ||
        enc->cb->active_encoder != A840_ENCODER_COMPUTE ||
        enc->cb->active_encoder_ptr != enc) {
        return A840_RT_STATE_ERROR;
    }
    return A840_RT_OK;
}

A840RtStatus a840_rt_cb_begin_compute(A840RtCmdBuffer *cb, A840RtComputeEncoder **out_enc)
{
    A840RtComputeEncoder *enc;

    if (!out_enc) {
        return A840_RT_INVALID_ARG;
    }
    *out_enc = NULL;
    if (!cb) {
        return A840_RT_INVALID_ARG;
    }
    if (cb->state != A840_CB_RECORDING || cb->active_encoder != A840_ENCODER_NONE) {
        return A840_RT_STATE_ERROR;
    }

    enc = (A840RtComputeEncoder *)calloc(1u, sizeof(*enc));
    if (!enc) {
        return A840_RT_OOM;
    }
    enc->cb = cb;
    cb->active_encoder = A840_ENCODER_COMPUTE;
    cb->active_encoder_ptr = enc;

    *out_enc = enc;
    return A840_RT_OK;
}

A840RtStatus a840_rt_compute_set_pipeline(A840RtComputeEncoder *enc,
                                          const A840RtComputePipelineDesc *desc)
{
    A840RtCmdBuffer *cb;
    A840RtStatus st;
    A840ComputeRouteQuery rq;
    A840RouteDecision dec;
    A840ComputePipelineDesc emit_desc;
    A840EmitStatus est;
    uint64_t code_bytes;

    st = check_compute_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (!desc) {
        return A840_RT_INVALID_ARG;
    }
    cb = enc->cb;

    memset(&rq, 0, sizeof(rq));
    rq.has_compiled_kernel = (desc->stage != NULL);
    rq.has_valid_local_size = desc->stage != NULL &&
                              desc->stage->local_size[0] != 0u &&
                              desc->stage->local_size[1] != 0u &&
                              desc->stage->local_size[2] != 0u;
    dec = a840_router_eval_compute(&cb->device->router, &rq);
    cb->last_route = dec;
    if (dec.path != A840_ROUTE_PATH_RAW) {
        return A840_RT_FALLBACK_REQUIRED;
    }

    code_bytes = (uint64_t)desc->stage->isa_dwords * sizeof(uint32_t);
    if (code_bytes == 0u) {
        return A840_RT_RANGE_ERROR;
    }
    st = check_buffer_range(cb->device, desc->code_buffer, desc->code_offset, code_bytes);
    if (st != A840_RT_OK) {
        return st;
    }
    st = check_private_buffer(cb->device, desc->stage->private_mem_bytes,
                              desc->private_buffer, desc->private_offset);
    if (st != A840_RT_OK) {
        return st;
    }

    st = pre_reserve_buffers(cb, 2u);
    if (st != A840_RT_OK) {
        return st;
    }

    memset(&emit_desc, 0, sizeof(emit_desc));
    emit_desc.shader.stage = desc->stage;
    emit_desc.shader.code.bo_handle = desc->code_buffer->bo_handle;
    emit_desc.shader.code.gpu_va = desc->code_buffer->gpu_va + desc->code_offset;
    if (desc->private_buffer != NULL) {
        emit_desc.shader.private_memory.bo_handle = desc->private_buffer->bo_handle;
        emit_desc.shader.private_memory.gpu_va = desc->private_buffer->gpu_va + desc->private_offset;
    }
    emit_desc.shader.textures = desc->textures;
    emit_desc.shader.samplers = desc->samplers;
    emit_desc.shader.uavs = desc->uavs;
    emit_desc.shader.per_wave_private_memory = desc->per_wave_private_memory;
    emit_desc.shader.bindless_tex = desc->bindless_tex;
    emit_desc.shader.bindless_samp = desc->bindless_samp;
    emit_desc.shader.bindless_uav = desc->bindless_uav;
    emit_desc.shader.bindless_ubo = desc->bindless_ubo;
    emit_desc.local_id_regid = desc->local_id_regid;
    emit_desc.wg_id_regid = desc->wg_id_regid;
    emit_desc.round_robin = desc->round_robin;
    emit_desc.linear_dispatch = desc->linear_dispatch;

    st = ensure_cb_headroom(cb, A840_EMIT_COMPUTE_PIPELINE_MAX_DWORDS, 2u);
    if (st != A840_RT_OK) {
        return st;
    }
    est = a840_emit_compute_pipeline(&cb->cs, &emit_desc);
    if (est != A840_EMIT_OK) {
        return a840_rt_status_from_emit(est);
    }

    retain_buffer_reserved(cb, desc->code_buffer);
    if (desc->private_buffer != NULL) {
        retain_buffer_reserved(cb, desc->private_buffer);
    }
    enc->bound_stage = *desc->stage;
    enc->has_pipeline = true;
    return A840_RT_OK;
}

A840RtStatus a840_rt_compute_set_bindless(A840RtComputeEncoder *enc,
                                          uint32_t count,
                                          A840RtBuffer *const *tables,
                                          const uint64_t *offsets)
{
    A840RtCmdBuffer *cb;
    A840RtStatus st;
    A840BindlessTableDesc emit_desc;
    A840EmitStatus est;
    uint32_t i;

    st = check_compute_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (count > ADRENO_COMPILE_MAX_BIND_SETS || (count > 0u && !tables)) {
        return A840_RT_INVALID_ARG;
    }
    cb = enc->cb;

    memset(&emit_desc, 0, sizeof(emit_desc));
    emit_desc.count = count;
    for (i = 0; i < count; ++i) {
        if (tables[i] != NULL) {
            uint64_t off = offsets ? offsets[i] : 0u;
            st = check_buffer_range(cb->device, tables[i], off, 64u);
            if (st != A840_RT_OK) {
                return st;
            }
            emit_desc.tables[i].bo_handle = tables[i]->bo_handle;
            emit_desc.tables[i].gpu_va = tables[i]->gpu_va + off;
        }
    }

    st = pre_reserve_buffers(cb, count);
    if (st != A840_RT_OK) {
        return st;
    }

    st = ensure_cb_headroom(cb, A840_EMIT_COMPUTE_BINDLESS_MAX_DWORDS, count);
    if (st != A840_RT_OK) {
        return st;
    }
    est = a840_emit_compute_bindless(&cb->cs, &emit_desc);
    if (est != A840_EMIT_OK) {
        return a840_rt_status_from_emit(est);
    }
    for (i = 0; i < count; ++i) {
        if (tables[i] != NULL) {
            retain_buffer_reserved(cb, tables[i]);
        }
    }
    return A840_RT_OK;
}

A840RtStatus a840_rt_compute_retain_buffer(A840RtComputeEncoder *enc,
                                           A840RtBuffer *buffer)
{
    A840RtStatus st = check_compute_active(enc);
    if (st != A840_RT_OK) return st;
    if (!buffer) return A840_RT_INVALID_ARG;
    if (!a840_rt_device_owns_buffer(enc->cb->device, buffer)) return A840_RT_WRONG_DEVICE;
    st = pre_reserve_buffers(enc->cb, 1u);
    if (st != A840_RT_OK) return st;
    retain_buffer_reserved(enc->cb, buffer);
    return A840_RT_OK;
}

A840RtStatus a840_rt_compute_retain_texture(A840RtComputeEncoder *enc,
                                            A840RtTexture *texture)
{
    A840RtStatus st = check_compute_active(enc);
    if (st != A840_RT_OK) return st;
    if (!texture) return A840_RT_INVALID_ARG;
    if (!a840_rt_device_owns_texture(enc->cb->device, texture)) return A840_RT_WRONG_DEVICE;
    st = pre_reserve_textures(enc->cb, 1u);
    if (st != A840_RT_OK) return st;
    retain_texture_reserved(enc->cb, texture);
    return A840_RT_OK;
}

A840RtStatus a840_rt_compute_set_consts_direct(A840RtComputeEncoder *enc,
                                               uint32_t dst_vec4,
                                               uint32_t count_vec4,
                                               uint32_t constlen_vec4,
                                               const uint32_t *words)
{
    A840RtStatus st;
    A840ConstUploadDesc emit_desc;
    A840EmitStatus est;

    st = check_compute_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    memset(&emit_desc, 0, sizeof(emit_desc));
    emit_desc.source = A840_CONST_DIRECT;
    emit_desc.dst_vec4 = dst_vec4;
    emit_desc.count_vec4 = count_vec4;
    emit_desc.constlen_vec4 = constlen_vec4;
    emit_desc.words = words;

    st = ensure_cb_headroom(enc->cb, A840_EMIT_COMPUTE_CONSTS_MAX_DWORDS, 0u);
    if (st != A840_RT_OK) {
        return st;
    }
    est = a840_emit_compute_consts(&enc->cb->cs, &emit_desc);
    return a840_rt_status_from_emit(est);
}

A840RtStatus a840_rt_compute_set_consts_indirect(A840RtComputeEncoder *enc,
                                                 uint32_t dst_vec4,
                                                 uint32_t count_vec4,
                                                 uint32_t constlen_vec4,
                                                 A840RtBuffer *src_buffer,
                                                 uint64_t src_offset)
{
    A840RtCmdBuffer *cb;
    A840RtStatus st;
    A840ConstUploadDesc emit_desc;
    A840EmitStatus est;

    st = check_compute_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    cb = enc->cb;
    st = check_buffer_range(cb->device, src_buffer, src_offset, (uint64_t)count_vec4 * 16u);
    if (st != A840_RT_OK) {
        return st;
    }
    st = pre_reserve_buffers(cb, 1u);
    if (st != A840_RT_OK) {
        return st;
    }

    memset(&emit_desc, 0, sizeof(emit_desc));
    emit_desc.source = A840_CONST_INDIRECT;
    emit_desc.dst_vec4 = dst_vec4;
    emit_desc.count_vec4 = count_vec4;
    emit_desc.constlen_vec4 = constlen_vec4;
    emit_desc.address.bo_handle = src_buffer->bo_handle;
    emit_desc.address.gpu_va = src_buffer->gpu_va + src_offset;

    st = ensure_cb_headroom(cb, 8u, 1u);
    if (st != A840_RT_OK) {
        return st;
    }
    est = a840_emit_compute_consts(&cb->cs, &emit_desc);
    if (est != A840_EMIT_OK) {
        return a840_rt_status_from_emit(est);
    }
    retain_buffer_reserved(cb, src_buffer);
    return A840_RT_OK;
}

A840RtStatus a840_rt_compute_set_ubo(A840RtComputeEncoder *enc,
                                     uint32_t dst_off,
                                     A840RtBuffer *ubo_buffer,
                                     uint64_t ubo_offset,
                                     uint32_t size_vec4s)
{
    A840RtCmdBuffer *cb;
    A840RtStatus st;
    A840EmitStatus est;
    uint64_t gpu_va;
    uint32_t payload[5];
    size_t saved_words;
    size_t saved_relocs;

    st = check_compute_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (dst_off > A840_LOAD_DST_MAX || size_vec4s == 0u || size_vec4s > UINT32_C(0x7fff)) {
        return A840_RT_RANGE_ERROR;
    }
    cb = enc->cb;
    if (!ubo_buffer || !a840_rt_device_owns_buffer(cb->device, ubo_buffer)) {
        return A840_RT_INVALID_ARG;
    }
    if (ubo_offset > ubo_buffer->alloc_bytes ||
        (uint64_t)size_vec4s * 16u > ubo_buffer->alloc_bytes - ubo_offset) {
        return A840_RT_RANGE_ERROR;
    }
    gpu_va = ubo_buffer->gpu_va + ubo_offset;
    if (gpu_va == 0u || (gpu_va & UINT64_C(0xf)) != 0u || gpu_va >= (UINT64_C(1) << 48)) {
        return A840_RT_ALIGNMENT;
    }
    st = pre_reserve_buffers(cb, 1u);
    if (st != A840_RT_OK) {
        return st;
    }
    st = ensure_cb_headroom(cb, 6u, 1u);
    if (st != A840_RT_OK) {
        return st;
    }
    saved_words = cb->cs.used_dwords;
    saved_relocs = cb->cs.reloc_count;
    /* Mesa adreno_pm4.xml:822 ST6_UBO = 2, SS6_DIRECT = 0, SB6_CS_SHADER = 13. */
    payload[0] = (dst_off << A840_LOAD_DST_SHIFT) |
                 (UINT32_C(2) << A840_LOAD_TYPE_SHIFT) |
                 (A840_LOAD_DIRECT << A840_LOAD_SOURCE_SHIFT) |
                 (A840_LOAD_CS_SHADER << A840_LOAD_BLOCK_SHIFT) |
                 (UINT32_C(1) << A840_LOAD_UNITS_SHIFT);
    payload[1] = 0u;
    payload[2] = 0u;
    payload[3] = (uint32_t)(gpu_va & UINT32_C(0xffffffff));
    payload[4] = (uint32_t)((gpu_va >> 32) & UINT32_C(0x1ffff)) |
                 ((size_vec4s & UINT32_C(0x7fff)) << 17u);
    est = a840_cs_emit_pkt7(&cb->cs, A840_CP_LOAD_STATE6_FRAG, payload, 5u);
    if (est != A840_EMIT_OK) {
        cb->cs.used_dwords = saved_words;
        cb->cs.reloc_count = saved_relocs;
        return a840_rt_status_from_emit(est);
    }
    if (cb->cs.relocs) {
        if (cb->cs.reloc_count >= cb->cs.reloc_capacity) {
            cb->cs.used_dwords = saved_words;
            cb->cs.reloc_count = saved_relocs;
            return A840_RT_CAPACITY;
        }
        {
            A840Reloc *rel = &cb->cs.relocs[cb->cs.reloc_count++];
            rel->dword_offset = (uint32_t)(saved_words + 4u);
            rel->flags = A840_RELOC_READ | A840_RELOC_SHADER;
            rel->bo_handle = ubo_buffer->bo_handle;
            rel->gpu_va = gpu_va;
        }
    }
    retain_buffer_reserved(cb, ubo_buffer);
    return A840_RT_OK;
}

static A840RtStatus compute_dispatch_common(A840RtComputeEncoder *enc,
                                            A840DispatchMode mode,
                                            uint32_t x,
                                            uint32_t y,
                                            uint32_t z)
{
    A840RtCmdBuffer *cb;
    A840RtStatus st;
    A840ComputeRouteQuery rq;
    A840RouteDecision dec;
    A840DispatchDesc emit_desc;
    A840EmitStatus est;

    st = check_compute_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (!enc->has_pipeline) {
        return A840_RT_STATE_ERROR;
    }
    cb = enc->cb;

    memset(&rq, 0, sizeof(rq));
    rq.has_compiled_kernel = true;
    rq.has_valid_local_size = true;
    dec = a840_router_eval_compute(&cb->device->router, &rq);
    cb->last_route = dec;
    if (dec.path != A840_ROUTE_PATH_RAW) {
        return A840_RT_FALLBACK_REQUIRED;
    }

    memset(&emit_desc, 0, sizeof(emit_desc));
    emit_desc.stage = &enc->bound_stage;
    emit_desc.mode = mode;
    emit_desc.size[0] = x;
    emit_desc.size[1] = y;
    emit_desc.size[2] = z;

    st = ensure_cb_headroom(cb, A840_EMIT_COMPUTE_DISPATCH_MAX_DWORDS + 24u, 1u);
    if (st != A840_RT_OK) {
        return st;
    }
    {
        size_t saved_words = cb->cs.used_dwords;
        size_t saved_relocs = cb->cs.reloc_count;
        est = a840_emit_compute_dispatch(&cb->cs, &emit_desc);
        if (est != A840_EMIT_OK) {
            return a840_rt_status_from_emit(est);
        }
        /* Serial Metal compute encoders: clean UCHE UAV writes to DRAM and invalidate UCHE
         * between dispatches. Color CCU is unused by compute and invalidated once at compute_end. */
        st = emit_barrier_tx(&cb->cs,
                             A840_RT_CACHE_UCHE_CLEAN | A840_CACHE_UCHE_INV,
                             true, true);
        if (st != A840_RT_OK) {
            cb->cs.used_dwords = saved_words;
            cb->cs.reloc_count = saved_relocs;
            return st;
        }
        enc->did_dispatch = true;
    }
    return A840_RT_OK;
}

A840RtStatus a840_rt_compute_dispatch_threadgroups(A840RtComputeEncoder *enc,
                                                   uint32_t groups_x,
                                                   uint32_t groups_y,
                                                   uint32_t groups_z)
{
    return compute_dispatch_common(enc, A840_DISPATCH_UNIFORM, groups_x, groups_y, groups_z);
}

A840RtStatus a840_rt_compute_dispatch_threads(A840RtComputeEncoder *enc,
                                              uint32_t threads_x,
                                              uint32_t threads_y,
                                              uint32_t threads_z)
{
    return compute_dispatch_common(enc, A840_DISPATCH_NON_UNIFORM, threads_x, threads_y, threads_z);
}

A840RtStatus a840_rt_compute_dispatch_indirect(A840RtComputeEncoder *enc,
                                               A840RtBuffer *indirect_buffer,
                                               uint64_t offset)
{
    A840RtCmdBuffer *cb;
    A840RtStatus st;
    A840ComputeRouteQuery rq;
    A840RouteDecision dec;

    st = check_compute_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    cb = enc->cb;
    st = check_buffer_range(cb->device, indirect_buffer, offset, 3u * sizeof(uint32_t));
    if (st != A840_RT_OK) {
        return st;
    }

    memset(&rq, 0, sizeof(rq));
    rq.has_compiled_kernel = enc->has_pipeline;
    rq.has_valid_local_size = enc->has_pipeline;
    rq.is_indirect_dispatch = true;
    dec = a840_router_eval_compute(&cb->device->router, &rq);
    cb->last_route = dec;
    /* Phase 2 strictly routes indirect compute dispatch to fallback predicate. */
    return A840_RT_FALLBACK_REQUIRED;
}

A840RtStatus a840_rt_compute_alloc_transient(A840RtComputeEncoder *enc,
                                             size_t size_bytes,
                                             size_t alignment,
                                             A840RtBuffer **out_buffer,
                                             uint64_t *out_offset,
                                             void **out_cpu_ptr,
                                             uint64_t *out_gpu_va)
{
    A840RtStatus st = check_compute_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    return a840_rt_cb_alloc_transient(enc->cb, size_bytes, alignment,
                                      out_buffer, out_offset, out_cpu_ptr, out_gpu_va);
}

A840RtStatus a840_rt_compute_barrier(A840RtComputeEncoder *enc,
                                     uint32_t cache_mask,
                                     bool wait_mem_writes,
                                     bool wfi)
{
    A840RtStatus st = check_compute_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    st = ensure_cb_headroom(enc->cb, 24u, 0u);
    if (st != A840_RT_OK) {
        return st;
    }
    return emit_barrier_tx(&enc->cb->cs, cache_mask, wait_mem_writes, wfi);
}

A840RtStatus a840_rt_compute_end(A840RtComputeEncoder *enc)
{
    A840RtStatus st = check_compute_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (enc->did_dispatch) {
        st = ensure_cb_headroom(enc->cb, 24u, 0u);
        if (st != A840_RT_OK) {
            return st;
        }
        st = emit_barrier_tx(&enc->cb->cs, A840_CACHE_CCU_INV_COLOR, false, true);
        if (st != A840_RT_OK) {
            return st;
        }
        enc->did_dispatch = false;
    }
    enc->ended = true;
    enc->cb->active_encoder = A840_ENCODER_NONE;
    enc->cb->active_encoder_ptr = NULL;
    return A840_RT_OK;
}

void a840_rt_compute_destroy(A840RtComputeEncoder *enc)
{
    if (!enc) {
        return;
    }
    if (!enc->ended && enc->cb && enc->cb->active_encoder_ptr == enc) {
        enc->cb->active_encoder = A840_ENCODER_NONE;
        enc->cb->active_encoder_ptr = NULL;
    }
    free(enc);
}

/* ---------- Basic Sysmem 3D Render Encoder ---------- */

static A840RtStatus emit_sysmem_render_begin(A840CmdStream *cs,
                                             uint32_t fb_w,
                                             uint32_t fb_h)
{
    /* Match Mesa tu6_sysmem_render_begin<A8XX> (tu_cmd_buffer.cc:3281-3320):
     * Direct-to-sysmem rendering requires window scissor, zero window offsets,
     * A8XX bin size = 0 / FORCE_LRZ_WRITE_DIS, RB_BUFFER_CNTL = all sysmem,
     * RB_CLEAR_TARGET = SYSMEM, CP_SET_MARKER(DIRECT_RENDER),
     * CP_SKIP_IB2_ENABLE_GLOBAL(0), CP_SET_VISIBILITY_OVERRIDE(1), CP_SET_MODE(0).
     */
    const uint32_t w = fb_w ? fb_w : 1u;
    const uint32_t h = fb_h ? fb_h : 1u;
    const uint32_t br = ((w - 1u) & 0x3fffu) | (((h - 1u) & 0x3fffu) << 16);
    const uint32_t scissor[2] = { 0u, br };
    const uint32_t zero = 0u;
    const uint32_t zero8[8] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    const uint32_t bin_cntl = UINT32_C(1) << 31; /* RENDERING_PASS | FORCE_LRZ_WRITE_DIS */
    const uint32_t sysmem_mask = UINT32_C(0x3ff); /* Z|S|RT0..RT7 in sysmem */
    const uint32_t direct_mode = A840_MODE_DIRECT_RENDER;
    const uint32_t vis_override = 1u;
    A840EmitStatus est;

    est = a840_cs_emit_pkt4(cs, A840_REG_GRAS_SC_WINDOW_SCISSOR_TL, scissor, 2u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_GRAS_A2D_SCISSOR_TL, scissor, 2u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);

    est = a840_cs_emit_pkt4(cs, A840_REG_RB_WINDOW_OFFSET, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_RESOLVE_WINDOW_OFFSET, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_SP_WINDOW_OFFSET, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_TPL1_WINDOW_OFFSET, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_TPL1_A2D_WINDOW_OFFSET, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);

    est = a840_cs_emit_pkt4(cs, A840_REG_GRAS_SC_BIN_CNTL, &bin_cntl, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_CNTL, &bin_cntl, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_TPL1_BIN_SIZE, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_TPL1_A2D_BIN_SIZE, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_SP_BIN_SIZE, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_MRT_GMEM_DIMENSION_0_REG, zero8, 8u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_DEPTH_GMEM_DIMENSION, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);

    est = a840_cs_emit_pkt4(cs, A840_REG_RB_BUFFER_CNTL, &sysmem_mask, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_CLEAR_TARGET, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);

    est = a840_cs_emit_pkt7(cs, A840_CP_SET_MARKER, &direct_mode, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    {
        /* Mesa 85fda3b36405 tu_cmd_buffer.cc:2138 + a840_context_init.c:378:
         * Clear all 32 hardware SDS groups at pass entry so stale SDS pointers
         * from prior passes/CBs never leak across render pass boundaries. */
        const uint32_t disable_sds[3] = { UINT32_C(1) << 18, 0u, 0u };
        est = a840_cs_emit_pkt7(cs, A840_CP_SET_DRAW_STATE, disable_sds, 3u);
        if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    }
    est = a840_cs_emit_pkt7(cs, A840_CP_SKIP_IB2_ENABLE_GLOBAL, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt7(cs, A840_CP_SET_VISIBILITY_OVERRIDE, &vis_override, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt7(cs, A840_CP_SET_MODE, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_GRAS_BIN_FOVEAT, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_BIN_FOVEAT, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    return A840_RT_OK;
}

static A840RtStatus check_render_active(const A840RtRenderEncoder *enc)
{
    if (!enc || !enc->cb) {
        return A840_RT_INVALID_ARG;
    }
    if (enc->ended || enc->cb->state != A840_CB_RECORDING ||
        enc->cb->active_encoder != A840_ENCODER_RENDER_3D ||
        enc->cb->active_encoder_ptr != enc) {
        return A840_RT_STATE_ERROR;
    }
    return A840_RT_OK;
}

static uint32_t depth_format_from_mtl(uint32_t mtl_pixel_format)
{
    switch (mtl_pixel_format) {
    case 250u: /* Depth16Unorm */
        return A840_DEPTH_16;
    case 252u: /* Depth32Float */
    case 260u: /* Depth32Float_Stencil8 (separate depth plane) */
        return A840_DEPTH_32;
    case 255u: /* Depth24Unorm_Stencil8 (packed 24_8) */
        return A840_DEPTH_24_8;
    default:
        return A840_DEPTH_NONE;
    }
}

static uint32_t msaa_samples_hw_code(uint32_t samples)
{
    if (samples == 4u) return 2u;
    if (samples == 2u) return 1u;
    return 0u;
}

static uint16_t float32_to_fp16(float f)
{
    uint32_t u = 0u;
    uint32_t sign, exp, mant;
    memcpy(&u, &f, sizeof(u));
    sign = (u >> 16) & 0x8000u;
    exp = (u >> 23) & 0xffu;
    mant = u & 0x7fffffu;
    if (exp == 0xffu) {
        return (uint16_t)(sign | 0x7c00u | (mant ? 0x0200u : 0u));
    }
    if (exp < 113u) {
        if (exp < 103u) return (uint16_t)sign;
        mant |= 0x800000u;
        mant >>= (126u - exp);
        return (uint16_t)(sign | (mant >> 13));
    }
    if (exp > 142u) {
        return (uint16_t)(sign | 0x7c00u);
    }
    return (uint16_t)(sign | ((exp - 112u) << 10) | ((mant + 0x1000u) >> 13));
}

static uint32_t float32_to_unorm(float f, uint32_t max_val)
{
    if (!isfinite(f) || f <= 0.0f) return 0u;
    if (f >= 1.0f) return max_val;
    return (uint32_t)(f * (float)max_val + 0.5f);
}

static float linear_to_srgb_f32(float c)
{
    if (!isfinite(c) || c <= 0.0f) return 0.0f;
    if (c >= 1.0f) return 1.0f;
    if (c <= 0.0031308f) return c * 12.92f;
    return 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
}

static uint32_t float32_to_snorm8(float f)
{
    int32_t v;
    if (!isfinite(f)) return 0u;
    if (f < -1.0f) f = -1.0f;
    if (f > 1.0f) f = 1.0f;
    v = (int32_t)(f * 127.0f + (f >= 0.0f ? 0.5f : -0.5f));
    return (uint32_t)(v & 0xff);
}

static bool rt_a2d_format_params(uint32_t fmt_id,
                                 uint32_t *out_ifmt,
                                 uint32_t *out_type,
                                 uint32_t *out_half)
{
    switch (fmt_id) {
    case A840_FMT6_A8_UNORM:
    case A840_FMT6_8_UNORM:
    case A840_FMT6_8_SNORM:
    case A840_FMT6_4_4_4_4_UNORM:
    case A840_FMT6_5_5_5_1_UNORM:
    case A840_FMT6_1_5_5_5_UNORM:
    case A840_FMT6_5_6_5_UNORM:
    case A840_FMT6_8_8_UNORM:
    case A840_FMT6_8_8_SNORM:
    case A840_FMT6_8_8_8_8_UNORM:
    case A840_FMT6_8_8_8_X8_UNORM:
    case A840_FMT6_8_8_8_8_SNORM:
        *out_ifmt = A840_R2D_UNORM8; *out_type = A840_OUTPUT_IFMT_2D_FLOAT; *out_half = 0u; return true;
    case A840_FMT6_8_UINT:
    case A840_FMT6_8_8_UINT:
    case A840_FMT6_8_8_8_8_UINT:
        *out_ifmt = A840_R2D_INT8; *out_type = A840_OUTPUT_IFMT_2D_UINT; *out_half = 0u; return true;
    case A840_FMT6_8_SINT:
    case A840_FMT6_8_8_SINT:
    case A840_FMT6_8_8_8_8_SINT:
        *out_ifmt = A840_R2D_INT8; *out_type = A840_OUTPUT_IFMT_2D_SINT; *out_half = 0u; return true;
    case A840_FMT6_16_FLOAT:
    case A840_FMT6_16_16_FLOAT:
    case A840_FMT6_16_16_16_16_FLOAT:
    case A840_FMT6_10_10_10_2_UNORM:
    case A840_FMT6_10_10_10_2_UNORM_DEST:
    case A840_FMT6_11_11_10_FLOAT:
    case A840_FMT6_9_9_9_E5_FLOAT:
        *out_ifmt = A840_R2D_FLOAT16; *out_type = A840_OUTPUT_IFMT_2D_FLOAT; *out_half = 1u; return true;
    case A840_FMT6_16_UINT:
    case A840_FMT6_16_16_UINT:
    case A840_FMT6_16_16_16_16_UINT:
    case A840_FMT6_10_10_10_2_UINT:
        *out_ifmt = A840_R2D_INT16; *out_type = A840_OUTPUT_IFMT_2D_UINT; *out_half = 0u; return true;
    case A840_FMT6_16_SINT:
    case A840_FMT6_16_16_SINT:
    case A840_FMT6_16_16_16_16_SINT:
        *out_ifmt = A840_R2D_INT16; *out_type = A840_OUTPUT_IFMT_2D_SINT; *out_half = 0u; return true;
    case A840_FMT6_16_UNORM:
    case A840_FMT6_16_SNORM:
    case A840_FMT6_16_16_UNORM:
    case A840_FMT6_16_16_SNORM:
    case A840_FMT6_16_16_16_16_UNORM:
    case A840_FMT6_16_16_16_16_SNORM:
    case A840_FMT6_32_FLOAT:
    case A840_FMT6_32_32_FLOAT:
    case A840_FMT6_32_32_32_32_FLOAT:
        *out_ifmt = A840_R2D_FLOAT32; *out_type = A840_OUTPUT_IFMT_2D_FLOAT; *out_half = 0u; return true;
    case A840_FMT6_32_UINT:
    case A840_FMT6_32_32_UINT:
    case A840_FMT6_32_32_32_32_UINT:
        *out_ifmt = A840_R2D_INT32; *out_type = A840_OUTPUT_IFMT_2D_UINT; *out_half = 0u; return true;
    case A840_FMT6_32_SINT:
    case A840_FMT6_32_32_SINT:
    case A840_FMT6_32_32_32_32_SINT:
        *out_ifmt = A840_R2D_INT32; *out_type = A840_OUTPUT_IFMT_2D_SINT; *out_half = 0u; return true;
    default:
        return false;
    }
}

static void pack_generic_clear_color(uint32_t fmt_id,
                                     bool srgb,
                                     bool is_f32,
                                     const float clear_f32[4],
                                     const uint32_t clear_words[4],
                                     uint32_t out_dw[4])
{
    float f[4];
    unsigned i;
    out_dw[0] = out_dw[1] = out_dw[2] = out_dw[3] = 0u;
    for (i = 0u; i < 4u; ++i) {
        if (is_f32 && clear_f32) {
            f[i] = clear_f32[i];
        } else {
            memcpy(&f[i], &clear_words[i], sizeof(float));
        }
        if (srgb && i < 3u) {
            f[i] = linear_to_srgb_f32(f[i]);
        }
    }
    switch (fmt_id) {
    case A840_FMT6_A8_UNORM:
        out_dw[0] = float32_to_unorm(f[3], 255u);
        break;
    case A840_FMT6_8_UNORM:
        out_dw[0] = float32_to_unorm(f[0], 255u);
        break;
    case A840_FMT6_8_SNORM:
        out_dw[0] = float32_to_snorm8(f[0]);
        break;
    case A840_FMT6_8_8_UNORM:
        out_dw[0] = float32_to_unorm(f[0], 255u) | (float32_to_unorm(f[1], 255u) << 8);
        break;
    case A840_FMT6_8_8_SNORM:
        out_dw[0] = float32_to_snorm8(f[0]) | (float32_to_snorm8(f[1]) << 8);
        break;
    case A840_FMT6_8_8_8_8_UNORM:
    case A840_FMT6_8_8_8_X8_UNORM:
        out_dw[0] = float32_to_unorm(f[0], 255u) |
                    (float32_to_unorm(f[1], 255u) << 8) |
                    (float32_to_unorm(f[2], 255u) << 16) |
                    (float32_to_unorm(f[3], 255u) << 24);
        break;
    case A840_FMT6_8_8_8_8_SNORM:
        out_dw[0] = float32_to_snorm8(f[0]) |
                    (float32_to_snorm8(f[1]) << 8) |
                    (float32_to_snorm8(f[2]) << 16) |
                    (float32_to_snorm8(f[3]) << 24);
        break;
    case A840_FMT6_10_10_10_2_UNORM:
    case A840_FMT6_10_10_10_2_UNORM_DEST:
        out_dw[0] = float32_to_unorm(f[0], 1023u) |
                    (float32_to_unorm(f[1], 1023u) << 10) |
                    (float32_to_unorm(f[2], 1023u) << 20) |
                    (float32_to_unorm(f[3], 3u) << 30);
        break;
    case A840_FMT6_16_UNORM:
        out_dw[0] = float32_to_unorm(f[0], 65535u);
        break;
    case A840_FMT6_16_16_UNORM:
        out_dw[0] = float32_to_unorm(f[0], 65535u) | (float32_to_unorm(f[1], 65535u) << 16);
        break;
    case A840_FMT6_16_16_16_16_UNORM:
        out_dw[0] = float32_to_unorm(f[0], 65535u) | (float32_to_unorm(f[1], 65535u) << 16);
        out_dw[1] = float32_to_unorm(f[2], 65535u) | (float32_to_unorm(f[3], 65535u) << 16);
        break;
    case A840_FMT6_16_FLOAT:
        out_dw[0] = (uint32_t)float32_to_fp16(f[0]);
        break;
    case A840_FMT6_16_16_FLOAT:
        out_dw[0] = (uint32_t)float32_to_fp16(f[0]) | ((uint32_t)float32_to_fp16(f[1]) << 16);
        break;
    case A840_FMT6_16_16_16_16_FLOAT:
        out_dw[0] = (uint32_t)float32_to_fp16(f[0]) | ((uint32_t)float32_to_fp16(f[1]) << 16);
        out_dw[1] = (uint32_t)float32_to_fp16(f[2]) | ((uint32_t)float32_to_fp16(f[3]) << 16);
        break;
    case A840_FMT6_8_UINT:
    case A840_FMT6_8_SINT:
        out_dw[0] = clear_words[0] & 0xffu;
        break;
    case A840_FMT6_8_8_UINT:
    case A840_FMT6_8_8_SINT:
        out_dw[0] = (clear_words[0] & 0xffu) | ((clear_words[1] & 0xffu) << 8);
        break;
    case A840_FMT6_8_8_8_8_UINT:
    case A840_FMT6_8_8_8_8_SINT:
        out_dw[0] = (clear_words[0] & 0xffu) | ((clear_words[1] & 0xffu) << 8) |
                    ((clear_words[2] & 0xffu) << 16) | ((clear_words[3] & 0xffu) << 24);
        break;
    case A840_FMT6_16_UINT:
    case A840_FMT6_16_SINT:
        out_dw[0] = clear_words[0] & 0xffffu;
        break;
    case A840_FMT6_16_16_UINT:
    case A840_FMT6_16_16_SINT:
        out_dw[0] = (clear_words[0] & 0xffffu) | ((clear_words[1] & 0xffffu) << 16);
        break;
    case A840_FMT6_16_16_16_16_UINT:
    case A840_FMT6_16_16_16_16_SINT:
        out_dw[0] = (clear_words[0] & 0xffffu) | ((clear_words[1] & 0xffffu) << 16);
        out_dw[1] = (clear_words[2] & 0xffffu) | ((clear_words[3] & 0xffffu) << 16);
        break;
    default:
        memcpy(out_dw, clear_words, 4u * sizeof(uint32_t));
        break;
    }
}

/* Mesa tu_clear_blit.cc:2270-2398 A7XX/A8XX generic BLIT_EVENT_CLEAR for tiled
 * sysmem surfaces (supports 1x/2x/4x MSAA color, depth, and separate stencil). */
static A840RtStatus emit_generic_sysmem_clear(A840CmdStream *cs,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t samples,
                                              uint32_t fmt_id,
                                              uint32_t swap,
                                              uint32_t tile_mode,
                                              uint64_t bo_handle,
                                              uint64_t gpu_va,
                                              uint32_t pitch_bytes,
                                              bool is_depth_or_stencil,
                                              bool sample_0,
                                              uint32_t clear_mask,
                                              uint32_t buffer_id,
                                              const uint32_t packed_clear[4])
{
    uint32_t hw_samples = msaa_samples_hw_code(samples);
    uint32_t hw_tile = (tile_mode == A840_TILE_LINEAR) ? A840_TILE6_LINEAR : A840_TILE6_3;
    uint32_t zero = 0u;
    uint32_t rect_words[2];
    uint32_t gmem_info = hw_samples << 3u;
    uint32_t op = A840_RT_BLIT_EVENT_CLEAR |
                  (sample_0 ? (UINT32_C(1) << 2u) : 0u) |
                  (is_depth_or_stencil ? (UINT32_C(1) << 3u) : 0u) |
                  ((clear_mask & 0xfu) << 4u) |
                  ((buffer_id & 0xfu) << 12u);
    uint32_t sys_info = hw_tile |
                        (hw_samples << 3u) |
                        ((swap & 3u) << 5u) |
                        ((fmt_id & 0xffu) << 7u);
    uint32_t pitch_reg = pitch_bytes >> A840_MRT_PITCH_SHR;
    uint32_t zero3[3] = {0u, 0u, 0u};
    uint32_t ev_resolve = A840_RT_EVENT_CCU_RESOLVE;
    A840EmitStatus est;

    if (!width || !height || (pitch_bytes & 63u) != 0u) {
        return A840_RT_RANGE_ERROR;
    }
    rect_words[0] = 0u;
    rect_words[1] = ((width - 1u) & A840_2D_COORD_MAX) |
                    (((height - 1u) & A840_2D_COORD_MAX) << A840_2D_COORD_Y_SHIFT);

    est = a840_cs_emit_pkt4(cs, A840_REG_RB_RESOLVE_CNTL_1, rect_words, 2u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_RESOLVE_CLEAR_COLOR_DW0, packed_clear, 4u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_RESOLVE_GMEM_BUFFER_INFO, &gmem_info, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_RESOLVE_CNTL_0, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_RESOLVE_OPERATION, &op, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_RESOLVE_SYSTEM_BUFFER_INFO, &sys_info, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_reg64_va(cs, A840_REG_RB_RESOLVE_SYSTEM_BUFFER_BASE,
                                bo_handle, gpu_va, A840_RELOC_WRITE);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_RESOLVE_SYSTEM_BUFFER_PITCH, &pitch_reg, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_RESOLVE_SYSTEM_FLAG_BUFFER_BASE, zero3, 3u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_RESOLVE_GMEM_BUFFER_BASE, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt7(cs, A840_CP_EVENT_WRITE7, &ev_resolve, 1u);
    return a840_rt_status_from_emit(est);
}

/* Mesa tu_clear_blit.cc:3948-4015 A8XX sysmem 2D MSAA resolve (2x/4x tiled -> 1x dst). */
static A840RtStatus emit_sysmem_msaa_resolve_2d(A840CmdStream *cs,
                                                const A840RtTexture *src,
                                                const A840RtTexture *dst)
{
    uint32_t w, h;
    uint32_t ifmt = 0u, out_type = 0u, half = 0u;
    uint32_t src_ifmt = 0u, src_type = 0u, src_half = 0u;
    uint32_t eff_ifmt;
    uint32_t blt_cntl;
    uint32_t tpl1_blt = A840_A6XX_TEX_2D << A840_2D_TPL1_TYPE_SHIFT;
    uint32_t sp_out;
    uint32_t zero = 0u;
    uint32_t zero3[3] = {0u, 0u, 0u};
    uint32_t dst_rect[2];
    uint32_t src_coords[4];
    uint32_t dst_tile, dst_info, dst_pitch;
    uint32_t src_tile, src_info, src_size, src_pitch;
    uint32_t hw_samples;
    uint32_t blit_op = A840_BLIT_OP_SCALE;
    A840EmitStatus est;
    A840RtStatus st;

    if (!cs || !src || !dst || src->samples <= 1u || dst->samples > 1u) {
        return A840_RT_INVALID_ARG;
    }
    w = src->width < dst->width ? src->width : dst->width;
    h = src->height < dst->height ? src->height : dst->height;
    if (!w || !h || w > A840_2D_COORD_MAX + 1u || h > A840_2D_COORD_MAX + 1u) {
        return A840_RT_RANGE_ERROR;
    }
    if (!rt_a2d_format_params(dst->color_format_id, &ifmt, &out_type, &half) ||
        !rt_a2d_format_params(src->color_format_id, &src_ifmt, &src_type, &src_half)) {
        return A840_RT_UNSUPPORTED;
    }
    eff_ifmt = dst->srgb ? A840_R2D_UNORM8_SRGB : ifmt;
    blt_cntl = (dst->color_format_id << A840_2D_FORMAT_SHIFT) |
               (UINT32_C(15) << A840_2D_MASK_SHIFT) |
               (eff_ifmt << A840_2D_IFMT_SHIFT);
    {
        uint32_t sp_fmt = (dst->color_format_id == A840_FMT6_10_10_10_2_UNORM_DEST)
                              ? A840_FMT6_16_16_16_16_FLOAT
                              : dst->color_format_id;
        sp_out = (out_type << A840_2D_SP_TYPE_SHIFT) |
                 (sp_fmt << A840_2D_SP_FORMAT_SHIFT) |
                 (UINT32_C(15) << A840_2D_SP_MASK_SHIFT) |
                 (src_half ? A840_2D_SP_HALF_PRECISION : 0u) |
                 (dst->srgb ? A840_2D_SP_SRGB : 0u);
    }

    st = emit_a2d_scissor_for_rect(cs, 0u, 0u, w, h);
    if (st != A840_RT_OK) return st;

    est = a840_cs_emit_pkt4(cs, A840_REG_RB_A2D_PIXEL_CNTL, &zero, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_A2D_BLT_CNTL, &blt_cntl, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_GRAS_A2D_BLT_CNTL, &blt_cntl, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_TPL1_A2D_BLT_CNTL, &tpl1_blt, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_SP_A2D_OUTPUT_INFO, &sp_out, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);

    dst_rect[0] = 0u;
    dst_rect[1] = (w - 1u) | ((h - 1u) << A840_2D_COORD_Y_SHIFT);
    est = a840_cs_emit_pkt4(cs, A840_REG_GRAS_A2D_DEST_TL, dst_rect, 2u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);

    src_coords[0] = 0u;
    src_coords[1] = (w - 1u) << A840_2D_SRC_COORD_SHIFT;
    src_coords[2] = 0u;
    src_coords[3] = (h - 1u) << A840_2D_SRC_COORD_SHIFT;
    est = a840_cs_emit_pkt4(cs, A840_REG_GRAS_A2D_SRC_XMIN, src_coords, 4u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);

    dst_tile = (dst->tile_mode == A840_TILE_LINEAR) ? A840_TILE6_LINEAR : A840_TILE6_3;
    dst_info = dst->color_format_id |
               (dst_tile << A840_2D_DST_TILE_SHIFT) |
               (dst->color_swap << A840_2D_DST_SWAP_SHIFT) |
               (dst->srgb ? A840_2D_DST_SRGB : 0u);
    dst_pitch = dst->pitch_bytes >> A840_2D_DST_PITCH_SHR;
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_A2D_DEST_BUFFER_INFO, &dst_info, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_reg64_va(cs, A840_REG_RB_A2D_DEST_BUFFER_BASE,
                                dst->bo_handle, dst->gpu_va, A840_RELOC_WRITE);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_A2D_DEST_BUFFER_PITCH, &dst_pitch, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_A2D_DEST_FLAG_BUFFER_BASE, zero3, 3u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);

    hw_samples = msaa_samples_hw_code(src->samples);
    src_tile = (src->tile_mode == A840_TILE_LINEAR) ? A840_TILE6_LINEAR : A840_TILE6_3;
    src_info = ((src->color_format_id == A840_FMT6_10_10_10_2_UNORM_DEST)
                    ? A840_FMT6_10_10_10_2_UNORM
                    : src->color_format_id) |
               (src_tile << A840_2D_SRC_TILE_SHIFT) |
               (src->color_swap << A840_2D_SRC_SWAP_SHIFT) |
               (src->srgb ? A840_2D_SRC_SRGB : 0u) |
               (hw_samples << A840_RT_A2D_SRC_SAMPLES_SHIFT) |
               (out_type == A840_OUTPUT_IFMT_2D_FLOAT ? A840_RT_A2D_SRC_SAMPLES_AVERAGE : 0u) |
               A840_2D_SRC_UNK20 | A840_2D_SRC_UNK22;
    src_size = src->width | (src->height << A840_2D_SRC_HEIGHT_SHIFT);
    src_pitch = src->pitch_bytes << A840_2D_SRC_PITCH_SHIFT;
    est = a840_cs_emit_pkt4(cs, A840_REG_TPL1_A2D_SRC_TEXTURE_INFO, &src_info, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_TPL1_A2D_SRC_TEXTURE_SIZE, &src_size, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_reg64_va(cs, A840_REG_TPL1_A2D_SRC_TEXTURE_BASE,
                                src->bo_handle, src->gpu_va, A840_RELOC_READ);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_TPL1_A2D_SRC_TEXTURE_PITCH, &src_pitch, 1u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt4(cs, A840_REG_TPL1_A2D_SRC_TEXTURE_FLAG_BASE, zero3, 3u);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    est = a840_cs_emit_pkt7(cs, A840_CP_BLIT, &blit_op, 1u);
    return a840_rt_status_from_emit(est);
}

static A840CmdStream *render_target_cs(A840RtRenderEncoder *enc)
{
    return enc->gmem_multitile ? &enc->draw_cs : &enc->cb->cs;
}

static A840RtStatus ensure_render_headroom(A840RtRenderEncoder *enc,
                                           size_t extra_dwords,
                                           size_t extra_relocs)
{
    if (!enc->gmem_multitile) {
        return ensure_cb_headroom(enc->cb, extra_dwords, extra_relocs);
    }
    if (extra_dwords <= enc->draw_cs.capacity_dwords - enc->draw_cs.used_dwords) {
        return A840_RT_OK;
    }
    {
        size_t need_dw = enc->draw_cs.used_dwords + extra_dwords;
        size_t new_dw = enc->draw_cs.capacity_dwords ? enc->draw_cs.capacity_dwords * 2u : 65536u;
        A840RtBufferDesc bdesc;
        A840RtBuffer *new_bo = NULL;
        A840RtStatus st;
        while (new_dw < need_dw) {
            if (new_dw > (SIZE_MAX / 2u) || new_dw >= (UINT32_C(1) << 19)) {
                return A840_RT_RANGE_ERROR;
            }
            new_dw *= 2u;
        }
        if (new_dw >= (UINT32_C(1) << 20)) {
            return A840_RT_RANGE_ERROR;
        }
        memset(&bdesc, 0, sizeof(bdesc));
        bdesc.size_bytes = (uint64_t)new_dw * sizeof(uint32_t);
        bdesc.alignment = A840_RT_PAGE_BYTES;
        bdesc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_CPU_VISIBLE;
        st = a840_rt_buffer_create(enc->cb->device, &bdesc, &new_bo);
        if (st != A840_RT_OK || !new_bo || !new_bo->cpu_ptr) {
            if (new_bo) a840_rt_buffer_release(new_bo);
            return st != A840_RT_OK ? st : A840_RT_OOM;
        }
        if (enc->draw_cs.used_dwords > 0u) {
            memcpy(new_bo->cpu_ptr, enc->draw_cs.words,
                   enc->draw_cs.used_dwords * sizeof(uint32_t));
        }
        st = pre_reserve_buffers(enc->cb, 1u);
        if (st != A840_RT_OK) {
            a840_rt_buffer_release(new_bo);
            return st;
        }
        retain_buffer_reserved(enc->cb, new_bo);
        if (enc->gmem_draw_ib_bo) {
            a840_rt_buffer_release(enc->gmem_draw_ib_bo);
        }
        enc->gmem_draw_ib_bo = new_bo;
        enc->draw_cs.words = (uint32_t *)new_bo->cpu_ptr;
        enc->draw_cs.capacity_dwords = (size_t)(new_bo->size_bytes / sizeof(uint32_t));
        return A840_RT_OK;
    }
}

static uint32_t gmem_round_up(uint32_t v, uint32_t a)
{
    return (v + a - 1u) / a * a;
}

static bool gmem_plane_format_supported(uint32_t color_fmt_id,
                                        unsigned slot,
                                        uint32_t cpp,
                                        bool srgb,
                                        bool *out_rg8_quirk)
{
    uint32_t aspect = (slot == A840_GMEM_DEPTH) ? A840_FORMAT_DEPTH :
                      (slot == A840_GMEM_STENCIL) ? A840_FORMAT_STENCIL : 0u;
    size_t i;
    for (i = 0u; i < A840_FORMAT_CAPS_COUNT; ++i) {
        const A840FormatCaps *f = &a840_format_caps_data[i];
        if ((!!(f->flags & A840_FORMAT_SRGB) == srgb) &&
            f->color_fmt_id == color_fmt_id &&
            f->renderable &&
            f->block_bits == (uint64_t)cpp * 8u &&
            (f->flags & (A840_FORMAT_DEPTH | A840_FORMAT_STENCIL | A840_FORMAT_COMPRESSED)) == aspect) {
            if (out_rg8_quirk) {
                *out_rg8_quirk = (f->flags & A840_FORMAT_R8G8_FAULTY_FAST_CLEAR_QUIRK) != 0u;
            }
            return true;
        }
    }
    return false;
}

static bool gmem_surface_eligible(uint32_t width,
                                  uint32_t height,
                                  uint64_t va,
                                  uint64_t avail_bytes,
                                  uint32_t pitch,
                                  bool tiled,
                                  uint32_t cpp,
                                  uint32_t samples,
                                  bool is_ds,
                                  bool rg8_quirk)
{
    uint32_t eff_cpp = cpp * samples;
    uint32_t pitch_align;
    uint32_t height_align;
    uint32_t padded_w;
    uint32_t padded_h;
    uint32_t va_align;
    uint64_t need_bytes;

    if (eff_cpp == 0u || eff_cpp > 64u || (eff_cpp & (eff_cpp - 1u)) != 0u) {
        return false;
    }
    if (!tiled && is_ds) {
        return false;
    }
    pitch_align = (tiled && rg8_quirk) ? 128u : (tiled ? 64u * (eff_cpp < 4u ? eff_cpp * 2u : eff_cpp) : 64u);
    height_align = tiled ? ((eff_cpp == 1u || rg8_quirk) ? 32u : 16u) : A840_LIMIT_GMEM_ALIGN_H;
    padded_w = gmem_round_up(width, A840_LIMIT_GMEM_ALIGN_W);
    padded_h = gmem_round_up(height, height_align);
    if (pitch == 0u || (pitch % pitch_align) != 0u ||
        pitch < padded_w * eff_cpp ||
        (pitch >> A840_MRT_PITCH_SHR) > A840_MRT_PITCH_MAX) {
        return false;
    }
    va_align = tiled ? 4096u : 64u;
    if (va == 0u || (va % va_align) != 0u) {
        return false;
    }
    need_bytes = (uint64_t)padded_h * (uint64_t)pitch;
    if (need_bytes == 0u || need_bytes > avail_bytes) {
        return false;
    }
    return true;
}

static bool a840_rt_try_build_gmem_plan(const A840RtRenderPassDesc *pass,
                                        A840GmemPlan *out_plan,
                                        A840GmemBinding out_bindings[A840_GMEM_PLANES],
                                        bool *out_any_load_or_clear)
{
    A840GmemPass gpass;
    A840GmemBinding gbind[A840_GMEM_PLANES];
    uint32_t w = 0u, h = 0u;
    uint32_t i;
    bool any_att = false;
    bool any_lc = false;

    if (!pass || !pass->allow_gmem || pass->prefer_sysmem ||
        !__atomic_load_n(&g_a840_allow_gmem, __ATOMIC_RELAXED)) {
        return false;
    }
    if ((pass->uses_fbfetch || pass->uses_programmable_blend) &&
        !__atomic_load_n(&g_a840_allow_gmem_fbfetch, __ATOMIC_RELAXED)) {
        return false;
    }
    if (pass->uses_tessellation || pass->uses_vertex_amplification ||
        pass->uses_icb || pass->has_ycbcr_attachment) {
        return false;
    }

    memset(&gpass, 0, sizeof(gpass));
    memset(gbind, 0, sizeof(gbind));

    for (i = 0u; i < pass->color_count; ++i) {
        const A840RtTexture *ct = pass->color_targets[i];
        const A840RtTexture *rt = pass->color_resolve_targets[i];
        if (ct) {
            if (!w) { w = ct->width; h = ct->height; }
            else if (ct->width != w || ct->height != h) return false;
        }
        if (rt) {
            if (!w) { w = rt->width; h = rt->height; }
            else if (rt->width != w || rt->height != h) return false;
        }
    }
    if (pass->depth_target) {
        if (!w) { w = pass->depth_target->width; h = pass->depth_target->height; }
        else if (pass->depth_target->width != w || pass->depth_target->height != h) return false;
    }
    if (pass->stencil_target) {
        if (!w) { w = pass->stencil_target->width; h = pass->stencil_target->height; }
        else if (pass->stencil_target->width != w || pass->stencil_target->height != h) return false;
    }
    if (!w || !h || w > 16384u || h > 16384u) {
        return false;
    }

    gpass.width = w;
    gpass.height = h;
    gpass.draw_count = 2u;
    gpass.uses_fbfetch = pass->uses_fbfetch || pass->uses_programmable_blend;
    gpass.has_msaa_resolve = pass->has_msaa_resolve;

    for (i = 0u; i < pass->color_count; ++i) {
        const A840RtTexture *ct = pass->color_targets[i];
        const A840RtTexture *rt = pass->color_resolve_targets[i];
        uint32_t cpp;
        bool rg8_quirk = false;
        A840GmemLoad ld;
        A840GmemStore st;
        bool memless = pass->color_memoryless[i];

        if (!ct) continue;
        if (!ct->format_caps || !ct->format_caps->renderable ||
            ct->tile_mode == A840_TILE_UBWC ||
            ct->samples != 1u ||
            (ct->format_caps->block_bits % 8u) != 0u) {
            return false;
        }
        cpp = ct->format_caps->block_bits / 8u;
        if (cpp == 0u || (cpp & (cpp - 1u)) != 0u || cpp * ct->samples > 64u) {
            return false;
        }
        if (!gmem_plane_format_supported(ct->color_format_id, i, cpp, ct->srgb != 0u, &rg8_quirk)) {
            return false;
        }

        if (pass->color_load_action[i] == A840_RT_LOAD_DONT_CARE) {
            ld = A840_LOAD_DONT_CARE;
        } else if (pass->color_load_action[i] == A840_RT_LOAD_CLEAR ||
                   (pass->color_load_action[i] == A840_RT_LOAD_AUTO && pass->color_clear[i])) {
            ld = A840_LOAD_CLEAR;
        } else {
            ld = memless ? A840_LOAD_DONT_CARE : A840_LOAD_LOAD;
        }

        if (pass->color_store_action[i] == A840_RT_STORE_STORE_AND_RESOLVE) {
            return false;
        } else if (rt && ct->samples > 1u &&
                   (pass->color_store_action[i] == A840_RT_STORE_RESOLVE ||
                    pass->color_store_action[i] == A840_RT_STORE_AUTO)) {
            st = A840_STORE_RESOLVE;
            gpass.has_msaa_resolve = true;
        } else if (memless || pass->color_store_action[i] == A840_RT_STORE_DONT_CARE) {
            st = A840_STORE_DONT_CARE;
        } else {
            st = A840_STORE_STORE;
        }

        if (!memless && (ld == A840_LOAD_LOAD || st == A840_STORE_STORE)) {
            if (!gmem_surface_eligible(w, h, ct->gpu_va, ct->alloc_bytes, ct->pitch_bytes,
                                       ct->tile_mode != A840_TILE_LINEAR, cpp, ct->samples,
                                       false, rg8_quirk)) {
                return false;
            }
        }
        if (st == A840_STORE_RESOLVE) {
            if (!rt || rt->samples != 1u || rt->tile_mode == A840_TILE_UBWC ||
                rt->color_format_id != ct->color_format_id ||
                !gmem_surface_eligible(w, h, rt->gpu_va, rt->alloc_bytes, rt->pitch_bytes,
                                       rt->tile_mode != A840_TILE_LINEAR, cpp, 1u,
                                       false, rg8_quirk)) {
                return false;
            }
        }

        gpass.attachments[i].cpp = cpp;
        gpass.attachments[i].samples = ct->samples;
        gpass.attachments[i].load = ld;
        gpass.attachments[i].store = st;
        gpass.attachments[i].memoryless = memless && (st != A840_STORE_RESOLVE);
        gpass.attachments[i].ubwc = false;

        gbind[i].format = ct->color_format_id;
        gbind[i].srgb = ct->srgb != 0u;
        gbind[i].sample_zero = false;
        if (ld == A840_LOAD_CLEAR) {
            pack_generic_clear_color(ct->color_format_id, ct->srgb != 0u,
                                     pass->color_clear_is_f32[i],
                                     pass->color_clear_rgba_f32[i],
                                     pass->color_clear_values[i],
                                     gbind[i].clear);
        }
        gbind[i].image.data.bo = ct->bo_handle;
        gbind[i].image.data.va = ct->gpu_va;
        gbind[i].image.data.bytes = ct->alloc_bytes;
        gbind[i].image.pitch = ct->pitch_bytes;
        gbind[i].image.tiled = (ct->tile_mode != A840_TILE_LINEAR);
        gbind[i].image.swap = gbind[i].image.tiled ? A840_WZYX : ct->color_swap;
        if (st == A840_STORE_RESOLVE && rt) {
            gbind[i].resolve.data.bo = rt->bo_handle;
            gbind[i].resolve.data.va = rt->gpu_va;
            gbind[i].resolve.data.bytes = rt->alloc_bytes;
            gbind[i].resolve.pitch = rt->pitch_bytes;
            gbind[i].resolve.tiled = (rt->tile_mode != A840_TILE_LINEAR);
            gbind[i].resolve.swap = gbind[i].resolve.tiled ? A840_WZYX : rt->color_swap;
        }
        if (ld == A840_LOAD_LOAD || ld == A840_LOAD_CLEAR) any_lc = true;
        any_att = true;
    }

    if (pass->depth_target) {
        const A840RtTexture *dt = pass->depth_target;
        uint32_t d_fmt = 0u, d_cpp = 0u;
        bool rg8_quirk = false;
        A840GmemLoad ld;
        A840GmemStore st;
        bool memless = pass->depth_memoryless;

        if (dt->tile_mode != A840_TILE_TILED ||
            dt->samples != 1u) {
            return false;
        }
        if (dt->mtl_pixel_format == 252u || dt->mtl_pixel_format == 260u) {
            d_fmt = A840_FMT6_32_FLOAT;
            d_cpp = 4u;
        } else if (dt->mtl_pixel_format == 250u) {
            d_fmt = A840_FMT6_16_UNORM;
            d_cpp = 2u;
        } else {
            return false;
        }
        if (!gmem_plane_format_supported(d_fmt, A840_GMEM_DEPTH, d_cpp, false, &rg8_quirk)) {
            return false;
        }
        if (pass->depth_load_action == A840_RT_LOAD_DONT_CARE) {
            ld = A840_LOAD_DONT_CARE;
        } else if (pass->depth_load_action == A840_RT_LOAD_CLEAR ||
                   (pass->depth_load_action == A840_RT_LOAD_AUTO && pass->depth_clear)) {
            ld = A840_LOAD_CLEAR;
        } else {
            ld = memless ? A840_LOAD_DONT_CARE : A840_LOAD_LOAD;
        }
        if (memless || pass->depth_store_action == A840_RT_STORE_DONT_CARE) {
            st = A840_STORE_DONT_CARE;
        } else if (pass->depth_store_action == A840_RT_STORE_RESOLVE ||
                   pass->depth_store_action == A840_RT_STORE_STORE_AND_RESOLVE) {
            return false;
        } else {
            st = A840_STORE_STORE;
        }
        {
            uint64_t d_avail = (dt->stencil_plane_offset > 0u && dt->stencil_plane_offset < dt->alloc_bytes)
                                   ? dt->stencil_plane_offset
                                   : dt->alloc_bytes;
            if (!memless && (ld == A840_LOAD_LOAD || st == A840_STORE_STORE)) {
                if (!gmem_surface_eligible(w, h, dt->gpu_va, d_avail, dt->pitch_bytes,
                                           true, d_cpp, dt->samples, true, rg8_quirk)) {
                    return false;
                }
            }
            gpass.attachments[A840_GMEM_DEPTH].cpp = d_cpp;
            gpass.attachments[A840_GMEM_DEPTH].samples = dt->samples;
            gpass.attachments[A840_GMEM_DEPTH].load = ld;
            gpass.attachments[A840_GMEM_DEPTH].store = st;
            gpass.attachments[A840_GMEM_DEPTH].memoryless = memless;
            gpass.attachments[A840_GMEM_DEPTH].ubwc = false;

            gbind[A840_GMEM_DEPTH].format = d_fmt;
            gbind[A840_GMEM_DEPTH].srgb = false;
            gbind[A840_GMEM_DEPTH].sample_zero = true;
            if (ld == A840_LOAD_CLEAR) {
                float clamped = pass->depth_clear_value;
                if (!isfinite(clamped)) clamped = 1.0f;
                if (d_fmt == A840_FMT6_32_FLOAT) {
                    memcpy(&gbind[A840_GMEM_DEPTH].clear[0], &clamped, sizeof(float));
                } else {
                    if (clamped < 0.0f) clamped = 0.0f;
                    else if (clamped > 1.0f) clamped = 1.0f;
                    gbind[A840_GMEM_DEPTH].clear[0] = float32_to_unorm(clamped, 65535u);
                }
            }
            gbind[A840_GMEM_DEPTH].image.data.bo = dt->bo_handle;
            gbind[A840_GMEM_DEPTH].image.data.va = dt->gpu_va;
            gbind[A840_GMEM_DEPTH].image.data.bytes = d_avail;
            gbind[A840_GMEM_DEPTH].image.pitch = dt->pitch_bytes;
            gbind[A840_GMEM_DEPTH].image.tiled = true;
            gbind[A840_GMEM_DEPTH].image.swap = A840_WZYX;
        }
        any_att = true;
    }

    if (pass->stencil_target) {
        const A840RtTexture *stex = pass->stencil_target;
        bool rg8_quirk = false;
        A840GmemLoad ld;
        A840GmemStore st;
        bool memless = pass->stencil_memoryless;
        uint64_t s_va;
        uint32_t s_pitch;
        uint64_t s_avail;

        if (stex->tile_mode != A840_TILE_TILED ||
            stex->samples != 1u ||
            (stex->mtl_pixel_format != 253u && stex->mtl_pixel_format != 260u)) {
            return false;
        }
        if (!gmem_plane_format_supported(A840_FMT6_8_UINT, A840_GMEM_STENCIL, 1u, false, &rg8_quirk)) {
            return false;
        }
        s_va = stex->gpu_va + stex->stencil_plane_offset;
        s_pitch = (stex->stencil_plane_offset > 0u && stex->stencil_pitch_bytes > 0u)
                      ? stex->stencil_pitch_bytes
                      : stex->pitch_bytes;
        if (stex->stencil_plane_offset >= stex->alloc_bytes) {
            return false;
        }
        s_avail = stex->alloc_bytes - stex->stencil_plane_offset;

        if (pass->stencil_load_action == A840_RT_LOAD_DONT_CARE) {
            ld = A840_LOAD_DONT_CARE;
        } else if (pass->stencil_load_action == A840_RT_LOAD_CLEAR ||
                   (pass->stencil_load_action == A840_RT_LOAD_AUTO && pass->stencil_clear)) {
            ld = A840_LOAD_CLEAR;
        } else {
            ld = memless ? A840_LOAD_DONT_CARE : A840_LOAD_LOAD;
        }
        if (memless || pass->stencil_store_action == A840_RT_STORE_DONT_CARE) {
            st = A840_STORE_DONT_CARE;
        } else if (pass->stencil_store_action == A840_RT_STORE_RESOLVE ||
                   pass->stencil_store_action == A840_RT_STORE_STORE_AND_RESOLVE) {
            return false;
        } else {
            st = A840_STORE_STORE;
        }
        if (!memless && (ld == A840_LOAD_LOAD || st == A840_STORE_STORE)) {
            if (!gmem_surface_eligible(w, h, s_va, s_avail, s_pitch,
                                       true, 1u, stex->samples, true, rg8_quirk)) {
                return false;
            }
        }
        gpass.attachments[A840_GMEM_STENCIL].cpp = 1u;
        gpass.attachments[A840_GMEM_STENCIL].samples = stex->samples;
        gpass.attachments[A840_GMEM_STENCIL].load = ld;
        gpass.attachments[A840_GMEM_STENCIL].store = st;
        gpass.attachments[A840_GMEM_STENCIL].memoryless = memless;
        gpass.attachments[A840_GMEM_STENCIL].ubwc = false;

        gbind[A840_GMEM_STENCIL].format = A840_FMT6_8_UINT;
        gbind[A840_GMEM_STENCIL].srgb = false;
        gbind[A840_GMEM_STENCIL].sample_zero = true;
        gbind[A840_GMEM_STENCIL].clear[0] = pass->stencil_clear_value & 0xffu;
        gbind[A840_GMEM_STENCIL].image.data.bo = stex->bo_handle;
        gbind[A840_GMEM_STENCIL].image.data.va = s_va;
        gbind[A840_GMEM_STENCIL].image.data.bytes = s_avail;
        gbind[A840_GMEM_STENCIL].image.pitch = s_pitch;
        gbind[A840_GMEM_STENCIL].image.tiled = true;
        gbind[A840_GMEM_STENCIL].image.swap = A840_WZYX;
        any_att = true;
    }

    if (!any_att) {
        return false;
    }
    if (a840_gmem_plan(&gpass, out_plan) != A840_EMIT_OK ||
        out_plan->path != A840_PATH_GMEM ||
        out_plan->tiles_x == 0u || out_plan->tiles_y == 0u ||
        (uint64_t)out_plan->tiles_x * (uint64_t)out_plan->tiles_y > 8u) {
        return false;
    }
    if ((uint64_t)out_plan->tiles_x * (uint64_t)out_plan->tiles_y > 1u &&
        !__atomic_load_n(&g_a840_allow_gmem_multitile, __ATOMIC_RELAXED)) {
        return false;
    }
    memcpy(out_bindings, gbind, sizeof(gbind));
    if (out_any_load_or_clear) *out_any_load_or_clear = any_lc;
    return true;
}

/* Overwrite a 2-dword PKT7 CP_SET_MARKER(expected_marker) at cs->words[at]
 * in-place with PKT7 CP_NOP(n=1, 0), preserving all relocation offsets. */
static void nop_leading_pkt7_marker(A840CmdStream *cs, size_t at, uint32_t expected_marker)
{
    uint32_t exp_w[2] = {0u, 0u};
    uint32_t nop_w[2] = {0u, 0u};
    uint32_t zero = 0u;
    A840CmdStream tmp;
    if (!cs || !cs->words || at + 2u > cs->used_dwords) {
        return;
    }
    if (a840_cs_init(&tmp, exp_w, 2u, NULL, 0u) != A840_EMIT_OK ||
        a840_cs_emit_pkt7(&tmp, A840_CP_SET_MARKER, &expected_marker, 1u) != A840_EMIT_OK) {
        return;
    }
    if (cs->words[at] != exp_w[0] || cs->words[at + 1u] != exp_w[1]) {
        return;
    }
    if (a840_cs_init(&tmp, nop_w, 2u, NULL, 0u) != A840_EMIT_OK ||
        a840_cs_emit_pkt7(&tmp, A840_CP_NOP, &zero, 1u) != A840_EMIT_OK) {
        return;
    }
    cs->words[at] = nop_w[0];
    cs->words[at + 1u] = nop_w[1];
}

/* Mesa 85fda3b36405 tu_cmd_buffer.cc:598-751 + a840_context_init.c:62-71 exact
 * A8XX (Kaanapali gen80200, 18 MiB GMEM, 6 CCU) cache/VPC GMEM<->SYSMEM switch.
 * Always flushes CCU before invalidating CCU (tu_cmd_buffer.cc:369-383). */
static A840EmitStatus emit_gmem_cache_mode(A840CmdStream *cs, bool gmem)
{
    const uint32_t th_br = 1u | (1u << 27); /* CP_SET_THREAD_BR | CONCURRENT_BIN_DISABLE */
    const uint32_t th_both = 3u;            /* CP_SET_THREAD_BOTH */
    const uint32_t ev_fl_c = A840_EVENT_CCU_FLUSH_COLOR;
    const uint32_t ev_fl_d = A840_EVENT_CCU_FLUSH_DEPTH;
    const uint32_t ev_clean = A840_RT_EVENT_CACHE_CLEAN;
    const uint32_t ev_inv_c = A840_EVENT_CCU_INVALIDATE_COLOR;
    const uint32_t ev_inv_d = A840_RT_EVENT_CCU_INVALIDATE_DEPTH;
    const uint32_t ev_uche_inv = A840_EVENT_CACHE_INVALIDATE7;
    const uint32_t ccu_cntl = gmem ? UINT32_C(0x0fccd14c) : UINT32_C(0xced00ff0);
    const uint32_t attr_sz = gmem ? UINT32_C(49152) : UINT32_C(131072);
    const uint32_t attr_base = gmem ? UINT32_C(18382848) : UINT32_C(17891328);
    const uint32_t pos_sz = gmem ? UINT32_C(24576) : UINT32_C(65536);
    const uint32_t pos_base = gmem ? UINT32_C(18235392) : UINT32_C(17498112);
    const uint32_t bv_base = UINT32_C(18677760);
    const uint32_t bv_sz = UINT32_C(32768);
    A840EmitStatus est;

    /* sys034 (NativeMetal gmem_a740.cpp:2099-2145 + c2df896): MUST wait for
     * CCU/UCHE flushes to land in memory (CP_WAIT_MEM_WRITES + WFI) BEFORE
     * invalidating CCU and relocating RB_CCU_CACHE_CNTL; otherwise CCU_INV
     * drops in-flight dirty color cachelines (causing periodic 32px icon dots). */
    est = a840_cs_emit_pkt7(cs, A840_CP_THREAD_CONTROL, &th_br, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt7(cs, A840_CP_EVENT_WRITE7, &ev_fl_c, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt7(cs, A840_CP_EVENT_WRITE7, &ev_fl_d, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt7(cs, A840_CP_EVENT_WRITE7, &ev_clean, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_emit_wait_mem_writes(cs);
    if (est != A840_EMIT_OK) return est;
    est = a840_emit_wfi(cs);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt7(cs, A840_CP_EVENT_WRITE7, &ev_inv_c, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt7(cs, A840_CP_EVENT_WRITE7, &ev_inv_d, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt7(cs, A840_CP_EVENT_WRITE7, &ev_uche_inv, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_emit_wfi(cs);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_CCU_CACHE_CNTL, &ccu_cntl, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt7(cs, A840_CP_THREAD_CONTROL, &th_both, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_VPC_ATTR_BUF_GMEM_SIZE, &attr_sz, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_VPC_ATTR_BUF_GMEM_BASE, &attr_base, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_PC_ATTR_BUF_GMEM_SIZE, &attr_sz, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_VPC_POS_BUF_GMEM_SIZE, &pos_sz, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_VPC_POS_BUF_GMEM_BASE, &pos_base, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_PC_POS_BUF_GMEM_SIZE, &pos_sz, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_VPC_BV_POS_BUF_GMEM_BASE, &bv_base, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_VPC_BV_POS_BUF_GMEM_SIZE, &bv_sz, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_PC_BV_POS_BUF_GMEM_SIZE, &bv_sz, 1u);
    if (est != A840_EMIT_OK) return est;
    return a840_cs_emit_pkt7(cs, A840_CP_THREAD_CONTROL, &th_br, 1u);
}

/* Mesa 85fda3b36405 tu6_tile_render_begin<A8XX> for !use_hw_binning
 * (tu_cmd_buffer.cc:3527-3555): NO RM6_BIN_VISIBILITY, NO BINNING_PASS,
 * NO VSC_PIPE_CONFIG, NO BV-only RM7_BIN_VISIBILITY_END on BR thread! */
static A840EmitStatus emit_gmem_nonbinning_begin(A840CmdStream *cs)
{
    const uint32_t zero = 0u;
    const uint32_t one = 1u;
    A840EmitStatus est;

    est = emit_gmem_cache_mode(cs, true);
    if (est != A840_EMIT_OK) return est;
    {
        /* CRITICAL (sys024 / Mesa tu_cmd_buffer.cc:2138 / a840_context_init.c:378):
         * Disable ALL 32 hardware CP_SET_DRAW_STATE groups on GMEM entry!
         * Prior SYSMEM passes bind Group 0 via CP_SET_DRAW_STATE while GMEM
         * inlines push constants/bindless bases into IB1/IB2 without emitting
         * CP_SET_DRAW_STATE; without DISABLE_ALL_GROUPS, Adreno 840 SQE re-runs
         * stale SYSMEM Group 0 on GMEM draws, clobbering push constants -> 0x80000000 fault. */
        const uint32_t disable_sds[3] = { UINT32_C(1) << 18, 0u, 0u };
        est = a840_cs_emit_pkt7(cs, A840_CP_SET_DRAW_STATE, disable_sds, 3u);
        if (est != A840_EMIT_OK) return est;
    }
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_BUFFER_CNTL, &zero, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_CLEAR_TARGET, &one, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt7(cs, A840_CP_SKIP_IB2_ENABLE_GLOBAL, &zero, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_GRAS_BIN_FOVEAT, &zero, 1u);
    if (est != A840_EMIT_OK) return est;
    return a840_cs_emit_pkt4(cs, A840_REG_RB_BIN_FOVEAT, &zero, 1u);
}

/* Mesa 85fda3b36405 tu_cmd_buffer.cc:3732: RM6_BIN_END_OF_DRAWS (0x85) is ONLY
 * emitted when use_hw_binning is true. Wrap frozen a840_emit_gmem_tile_store()
 * and NOP its leading 0x85 marker while keeping RM6_BIN_RESOLVE|USES_GMEM (0x86). */
static A840EmitStatus emit_gmem_nonbinning_tile_store(A840CmdStream *cs,
                                                      const A840GmemPlan *plan,
                                                      const A840GmemBinding *bindings)
{
    const size_t store_start = cs->used_dwords;
    A840EmitStatus est = a840_emit_gmem_tile_store(cs, plan, bindings);
    if (est == A840_EMIT_OK) {
        nop_leading_pkt7_marker(cs, store_start, UINT32_C(0x85));
    }
    return est;
}

/* Clean non-binning GMEM pass epilogue: WFI -> RM6_BIN_RENDER_END ->
 * CCU_RESOLVE_CLEAN -> SYSMEM CCU/VPC restore -> RB_CLEAR_TARGET=0 /
 * RB_BUFFER_CNTL=0x3ff -> reset tile window offsets to (0,0) for any
 * subsequent 2D blit in the same CB. */
static A840EmitStatus emit_gmem_nonbinning_pass_end(A840CmdStream *cs)
{
    const uint32_t ev_rc = A840_RT_EVENT_CCU_RESOLVE_CLEAN;
    const uint32_t zero = 0u;
    const uint32_t bin_cntl_sysmem = UINT32_C(1) << 31; /* RENDERING_PASS | FORCE_LRZ_WRITE_DIS */
    const uint32_t sysmem_bufs = UINT32_C(0x3ff);
    A840EmitStatus est;

    {
        const uint32_t disable_sds[3] = { UINT32_C(1) << 18, 0u, 0u };
        est = a840_cs_emit_pkt7(cs, A840_CP_SET_DRAW_STATE, disable_sds, 3u);
        if (est != A840_EMIT_OK) return est;
    }
    est = a840_emit_gmem_tile_end(cs);
    if (est != A840_EMIT_OK) return est;
    /* sys034 (NativeMetal gmem_a740.cpp:2100-2185 + c2df896): drain resolve writes
     * completely to DRAM before switching CCU back to SYSMEM, then restore
     * CP_SET_VISIBILITY_OVERRIDE(0) and SYSMEM bin/resolve registers. */
    est = a840_cs_emit_pkt7(cs, A840_CP_EVENT_WRITE7, &ev_rc, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_emit_wait_mem_writes(cs);
    if (est != A840_EMIT_OK) return est;
    est = a840_emit_wfi(cs);
    if (est != A840_EMIT_OK) return est;
    est = emit_gmem_cache_mode(cs, false);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt7(cs, A840_CP_SET_VISIBILITY_OVERRIDE, &zero, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_CLEAR_TARGET, &zero, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_BUFFER_CNTL, &sysmem_bufs, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_GRAS_SC_BIN_CNTL, &bin_cntl_sysmem, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_CNTL, &bin_cntl_sysmem, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_RESOLVE_CNTL_3, &zero, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_TPL1_BIN_SIZE, &zero, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_TPL1_A2D_BIN_SIZE, &zero, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_SP_BIN_SIZE, &zero, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_WINDOW_OFFSET, &zero, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_RB_RESOLVE_WINDOW_OFFSET, &zero, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_SP_WINDOW_OFFSET, &zero, 1u);
    if (est != A840_EMIT_OK) return est;
    est = a840_cs_emit_pkt4(cs, A840_REG_TPL1_WINDOW_OFFSET, &zero, 1u);
    if (est != A840_EMIT_OK) return est;
    return a840_cs_emit_pkt4(cs, A840_REG_TPL1_A2D_WINDOW_OFFSET, &zero, 1u);
}

A840RtStatus a840_rt_cb_begin_render_pass(A840RtCmdBuffer *cb,
                                          const A840RtRenderPassDesc *pass,
                                          A840RtRenderEncoder **out_enc)
{
    A840RenderRouteQuery rq;
    A840RouteDecision dec;
    A840RtRenderEncoder *enc;
    A840RtStatus st;
    size_t saved_words;
    size_t saved_relocs;
    bool did_clear = false;
    uint32_t i;

    if (!out_enc) {
        return A840_RT_INVALID_ARG;
    }
    *out_enc = NULL;
    if (!cb || !pass) {
        return A840_RT_INVALID_ARG;
    }
    if (cb->state != A840_CB_RECORDING || cb->active_encoder != A840_ENCODER_NONE) {
        return A840_RT_STATE_ERROR;
    }
    if (pass->color_count > A840_MAX_COLOR_TARGETS) {
        return A840_RT_RANGE_ERROR;
    }

    memset(&rq, 0, sizeof(rq));
    rq.color_attachment_count = pass->color_count;
    rq.sample_count = pass->sample_count ? pass->sample_count : 1u;
    rq.has_memoryless_attachment = pass->has_memoryless_attachment;
    rq.has_msaa_resolve = pass->has_msaa_resolve;
    rq.uses_fbfetch = pass->uses_fbfetch && !pass->allow_gmem;
    rq.uses_programmable_blend = pass->uses_programmable_blend && !pass->allow_gmem;
    rq.uses_tessellation = pass->uses_tessellation;
    rq.uses_vertex_amplification = pass->uses_vertex_amplification;
    rq.uses_indirect_draw = pass->uses_indirect_draw;
    rq.uses_icb = pass->uses_icb;
    rq.has_ycbcr_attachment = pass->has_ycbcr_attachment;

    for (i = 0; i < pass->color_count; ++i) {
        A840RtTexture *ct = pass->color_targets[i];
        A840RtTexture *rt = pass->color_resolve_targets[i];
        if (ct != NULL) {
            st = check_texture_owner(cb->device, ct);
            if (st != A840_RT_OK) {
                return st;
            }
            rq.color_mtl_formats[i] = ct->mtl_pixel_format;
            rq.color_tile_modes[i] = ct->tile_mode;
            if (ct->samples > rq.sample_count) {
                rq.sample_count = ct->samples;
            }
        }
        if (rt != NULL) {
            st = check_texture_owner(cb->device, rt);
            if (st != A840_RT_OK) {
                return st;
            }
            if (rt->samples > 1u) {
                return A840_RT_UNSUPPORTED;
            }
            rq.has_msaa_resolve = true;
        }
    }
    if (pass->depth_target != NULL) {
        st = check_texture_owner(cb->device, pass->depth_target);
        if (st != A840_RT_OK) {
            return st;
        }
        rq.depth_mtl_format = pass->depth_target->mtl_pixel_format;
        rq.depth_tile_mode = pass->depth_target->tile_mode;
        if (pass->depth_target->samples > rq.sample_count) {
            rq.sample_count = pass->depth_target->samples;
        }
    }
    if (pass->stencil_target != NULL) {
        st = check_texture_owner(cb->device, pass->stencil_target);
        if (st != A840_RT_OK) {
            return st;
        }
        if ((pass->stencil_target->format_caps->flags & A840_FORMAT_STENCIL) == 0u ||
            pass->stencil_target->tile_mode != A840_TILE_TILED) {
            return A840_RT_UNSUPPORTED;
        }
    }

    dec = a840_router_eval_render(&cb->device->router, &rq);
    cb->last_route = dec;
    if (dec.path != A840_ROUTE_PATH_RAW) {
        return A840_RT_FALLBACK_REQUIRED;
    }

    st = pre_reserve_textures(cb, (size_t)pass->color_count * 2u + 2u);
    if (st != A840_RT_OK) {
        return st;
    }

    enc = (A840RtRenderEncoder *)calloc(1u, sizeof(*enc));
    if (!enc) {
        return A840_RT_OOM;
    }

    saved_words = cb->cs.used_dwords;
    saved_relocs = cb->cs.reloc_count;

    if (a840_rt_try_build_gmem_plan(pass, &enc->gmem_plan, enc->gmem_bindings,
                                    &enc->gmem_any_load_or_clear)) {
        const uint32_t tile_count = enc->gmem_plan.tiles_x * enc->gmem_plan.tiles_y;
        if (tile_count == 1u) {
            st = ensure_cb_headroom(cb, 896u, 32u);
            if (st == A840_RT_OK) {
                A840EmitStatus est = emit_gmem_nonbinning_begin(&cb->cs);
                if (est == A840_EMIT_OK) est = a840_emit_gmem_tile_select(&cb->cs, &enc->gmem_plan, 0u, 0u, NULL);
                if (est == A840_EMIT_OK) est = a840_emit_gmem_tile_load(&cb->cs, &enc->gmem_plan, enc->gmem_bindings);
                if (est == A840_EMIT_OK) est = a840_emit_gmem_tile_clear(&cb->cs, &enc->gmem_plan, enc->gmem_bindings);
                if (est == A840_EMIT_OK) {
                    enc->using_gmem = true;
                    enc->gmem_multitile = false;
                    enc->gmem_need_blit_clean = enc->gmem_any_load_or_clear;
                } else {
                    cb->cs.used_dwords = saved_words;
                    cb->cs.reloc_count = saved_relocs;
                }
            }
        } else {
            A840RtBuffer *draw_bo = NULL;
            if (a840_rt_device_acquire_pooled_bo(cb->device, A840_RT_SLAB_BYTES, true, &draw_bo) == A840_RT_OK &&
                draw_bo && draw_bo->cpu_ptr) {
                if (pre_reserve_buffers(cb, 1u) == A840_RT_OK &&
                    a840_cs_init(&enc->draw_cs, (uint32_t *)draw_bo->cpu_ptr,
                                 (size_t)(draw_bo->size_bytes / sizeof(uint32_t)),
                                 NULL, 0u) == A840_EMIT_OK) {
                    retain_buffer_reserved(cb, draw_bo);
                    enc->gmem_draw_ib_bo = draw_bo;
                    enc->using_gmem = true;
                    enc->gmem_multitile = true;
                    enc->gmem_need_blit_clean = enc->gmem_any_load_or_clear;
                } else {
                    a840_rt_buffer_release(draw_bo);
                }
            }
        }
    }

    if (!enc->using_gmem) {
    st = ensure_cb_headroom(cb,
                            ((size_t)pass->color_count + 3u) * (A840_EMIT_2D_CLEAR_MAX_DWORDS + 32u) + 208u,
                            ((size_t)pass->color_count + 3u) * 2u + 4u);
    if (st != A840_RT_OK) {
        free(enc);
        return st;
    }

    /* Transactionally emit A8XX sysmem render begin FIRST (programming RB_CLEAR_TARGET=SYSMEM,
     * RB_RESOLVE_WINDOW_OFFSET=0, RB_BUFFER_CNTL=0x3ff, GRAS_SC_WINDOW_SCISSOR, and
     * CP_SET_MARKER(DIRECT_RENDER)), then emit optional sysmem generic/2D clears. */
    saved_words = cb->cs.used_dwords;
    saved_relocs = cb->cs.reloc_count;
    {
        uint32_t fb_w = 0u, fb_h = 0u;
        for (i = 0; i < pass->color_count; ++i) {
            if (pass->color_targets[i] != NULL) {
                fb_w = pass->color_targets[i]->width;
                fb_h = pass->color_targets[i]->height;
                break;
            }
        }
        if (fb_w == 0u && pass->depth_target != NULL) {
            fb_w = pass->depth_target->width;
            fb_h = pass->depth_target->height;
        }
        if (fb_w == 0u && pass->stencil_target != NULL) {
            fb_w = pass->stencil_target->width;
            fb_h = pass->stencil_target->height;
        }
        st = emit_sysmem_render_begin(&cb->cs, fb_w, fb_h);
        if (st != A840_RT_OK) {
            cb->cs.used_dwords = saved_words;
            cb->cs.reloc_count = saved_relocs;
            free(enc);
            return st;
        }
    }
    {
        bool did_color_clear = false;
        bool did_ds_clear = false;
        bool did_generic_clear = false;
        for (i = 0; i < pass->color_count; ++i) {
            A840RtTexture *ct = pass->color_targets[i];
            if (ct != NULL && pass->color_clear[i]) {
                if (ct->samples > 1u) {
                    uint32_t packed[4];
                    uint32_t ifmt = 0u, otype = 0u, half = 0u;
                    bool is_int = rt_a2d_format_params(ct->color_format_id, &ifmt, &otype, &half) &&
                                  (otype != A840_OUTPUT_IFMT_2D_FLOAT);
                    pack_generic_clear_color(ct->color_format_id, ct->srgb != 0u,
                                             pass->color_clear_is_f32[i],
                                             pass->color_clear_rgba_f32[i],
                                             pass->color_clear_values[i], packed);
                    st = emit_generic_sysmem_clear(&cb->cs, ct->width, ct->height, ct->samples,
                                                   ct->color_format_id, ct->color_swap, ct->tile_mode,
                                                   ct->bo_handle, ct->gpu_va, ct->pitch_bytes,
                                                   false, is_int, 0xfu, i & 7u, packed);
                    if (st != A840_RT_OK) {
                        cb->cs.used_dwords = saved_words;
                        cb->cs.reloc_count = saved_relocs;
                        free(enc);
                        return st;
                    }
                    did_generic_clear = true;
                } else {
                    A840Clear2DDesc cdesc;
                    A840EmitStatus est;
                    memset(&cdesc, 0, sizeof(cdesc));
                    a840_rt_texture_as_surface2d(ct, &cdesc.dst);
                    cdesc.rect.x = 0u;
                    cdesc.rect.y = 0u;
                    cdesc.rect.width = ct->width;
                    cdesc.rect.height = ct->height;
                    memcpy(cdesc.color, pass->color_clear_values[i], sizeof(cdesc.color));
                    st = emit_a2d_scissor_for_rect(&cb->cs, 0u, 0u, ct->width, ct->height);
                    if (st != A840_RT_OK) {
                        cb->cs.used_dwords = saved_words;
                        cb->cs.reloc_count = saved_relocs;
                        free(enc);
                        return st;
                    }
                    est = a840_emit_2d_clear(&cb->cs, &cdesc);
                    if (est != A840_EMIT_OK) {
                        cb->cs.used_dwords = saved_words;
                        cb->cs.reloc_count = saved_relocs;
                        free(enc);
                        return a840_rt_status_from_emit(est);
                    }
                }
                did_color_clear = true;
            }
        }
        if (pass->depth_target != NULL && pass->depth_clear) {
            A840RtTexture *dt = pass->depth_target;
            uint32_t d_fmt = 0u;
            uint32_t d_col[4] = {0u, 0u, 0u, 0u};
            uint32_t d_packed[4] = {0u, 0u, 0u, 0u};
            uint32_t d_cmask = 1u;
            if (dt->mtl_pixel_format == 252u || dt->mtl_pixel_format == 260u) {
                float clamped = pass->depth_clear_value;
                if (!isfinite(clamped)) clamped = 1.0f;
                d_fmt = A840_FMT6_32_FLOAT;
                memcpy(&d_col[0], &clamped, sizeof(float));
                d_packed[0] = d_col[0];
            } else if (dt->mtl_pixel_format == 250u) {
                float clamped = pass->depth_clear_value;
                if (!isfinite(clamped) || clamped < 0.0f) clamped = 0.0f;
                else if (clamped > 1.0f) clamped = 1.0f;
                d_fmt = A840_FMT6_16_UNORM;
                memcpy(&d_col[0], &clamped, sizeof(float));
                d_packed[0] = float32_to_unorm(clamped, 65535u);
            } else if (dt->mtl_pixel_format == 255u) {
                float clamped = pass->depth_clear_value;
                uint32_t z24;
                if (!isfinite(clamped) || clamped < 0.0f) clamped = 0.0f;
                else if (clamped > 1.0f) clamped = 1.0f;
                z24 = (uint32_t)(clamped * 16777215.0f + 0.5f);
                if (z24 > 0xffffffu) z24 = 0xffffffu;
                d_fmt = A840_FMT6_8_8_8_8_UNORM;
                d_col[0] = z24 & 0xffu;
                d_col[1] = (z24 >> 8) & 0xffu;
                d_col[2] = (z24 >> 16) & 0xffu;
                d_col[3] = pass->stencil_clear ? (pass->stencil_clear_value & 0xffu) : 0u;
                d_packed[0] = (z24 & 0xffffffu) | ((d_col[3] & 0xffu) << 24u);
                d_cmask = pass->stencil_clear ? 3u : 1u;
            }
            if (d_fmt != 0u) {
                if (dt->samples > 1u || (dt->mtl_pixel_format == 255u && !pass->stencil_clear)) {
                    st = emit_generic_sysmem_clear(&cb->cs, dt->width, dt->height, dt->samples,
                                                   d_fmt, A840_WZYX, dt->tile_mode,
                                                   dt->bo_handle, dt->gpu_va, dt->pitch_bytes,
                                                   true, true, d_cmask, 8u, d_packed);
                    if (st != A840_RT_OK) {
                        cb->cs.used_dwords = saved_words;
                        cb->cs.reloc_count = saved_relocs;
                        free(enc);
                        return st;
                    }
                    did_generic_clear = true;
                } else {
                    A840Clear2DDesc cdesc;
                    A840EmitStatus est;
                    memset(&cdesc, 0, sizeof(cdesc));
                    a840_rt_texture_as_surface2d(dt, &cdesc.dst);
                    cdesc.dst.format_id = d_fmt;
                    cdesc.dst.swap = A840_WZYX;
                    cdesc.dst.srgb = 0u;
                    cdesc.rect.x = 0u;
                    cdesc.rect.y = 0u;
                    cdesc.rect.width = dt->width;
                    cdesc.rect.height = dt->height;
                    memcpy(cdesc.color, d_col, sizeof(d_col));
                    st = emit_a2d_scissor_for_rect(&cb->cs, 0u, 0u, dt->width, dt->height);
                    if (st != A840_RT_OK) {
                        cb->cs.used_dwords = saved_words;
                        cb->cs.reloc_count = saved_relocs;
                        free(enc);
                        return st;
                    }
                    est = a840_emit_2d_clear(&cb->cs, &cdesc);
                    if (est != A840_EMIT_OK) {
                        cb->cs.used_dwords = saved_words;
                        cb->cs.reloc_count = saved_relocs;
                        free(enc);
                        return a840_rt_status_from_emit(est);
                    }
                }
                did_ds_clear = true;
            }
        }
        if (pass->stencil_target != NULL && pass->stencil_clear) {
            A840RtTexture *stex = pass->stencil_target;
            if (stex->mtl_pixel_format == 253u || stex->mtl_pixel_format == 260u) {
                /* Always clear separate S8 plane (including D32S8 Plane 1 when stencil_target == depth_target). */
                uint64_t s_va = stex->gpu_va + stex->stencil_plane_offset;
                uint32_t s_pitch = (stex->stencil_plane_offset > 0u && stex->stencil_pitch_bytes > 0u)
                                       ? stex->stencil_pitch_bytes
                                       : stex->pitch_bytes;
                if (stex->samples > 1u) {
                    uint32_t s_packed[4] = {pass->stencil_clear_value & 0xffu, 0u, 0u, 0u};
                    st = emit_generic_sysmem_clear(&cb->cs, stex->width, stex->height, stex->samples,
                                                   A840_FMT6_8_UINT, A840_WZYX, stex->tile_mode,
                                                   stex->bo_handle, s_va, s_pitch,
                                                   true, true, 2u, 9u, s_packed);
                    if (st != A840_RT_OK) {
                        cb->cs.used_dwords = saved_words;
                        cb->cs.reloc_count = saved_relocs;
                        free(enc);
                        return st;
                    }
                    did_generic_clear = true;
                } else {
                    A840Clear2DDesc cdesc;
                    A840EmitStatus est;
                    memset(&cdesc, 0, sizeof(cdesc));
                    a840_rt_texture_as_surface2d(stex, &cdesc.dst);
                    cdesc.dst.gpu_va = s_va;
                    cdesc.dst.pitch = s_pitch;
                    cdesc.dst.format_id = A840_FMT6_8_UINT;
                    cdesc.dst.swap = A840_WZYX;
                    cdesc.dst.srgb = 0u;
                    cdesc.rect.x = 0u;
                    cdesc.rect.y = 0u;
                    cdesc.rect.width = stex->width;
                    cdesc.rect.height = stex->height;
                    cdesc.color[0] = pass->stencil_clear_value & 0xffu;
                    st = emit_a2d_scissor_for_rect(&cb->cs, 0u, 0u, stex->width, stex->height);
                    if (st != A840_RT_OK) {
                        cb->cs.used_dwords = saved_words;
                        cb->cs.reloc_count = saved_relocs;
                        free(enc);
                        return st;
                    }
                    est = a840_emit_2d_clear(&cb->cs, &cdesc);
                    if (est != A840_EMIT_OK) {
                        cb->cs.used_dwords = saved_words;
                        cb->cs.reloc_count = saved_relocs;
                        free(enc);
                        return a840_rt_status_from_emit(est);
                    }
                }
                did_ds_clear = true;
            } else if (stex->mtl_pixel_format == 255u &&
                       !(pass->depth_target == stex && pass->depth_clear)) {
                uint32_t s_packed[4] = {(pass->stencil_clear_value & 0xffu) << 24u, 0u, 0u, 0u};
                st = emit_generic_sysmem_clear(&cb->cs, stex->width, stex->height, stex->samples,
                                               A840_FMT6_8_8_8_8_UNORM, A840_WZYX, stex->tile_mode,
                                               stex->bo_handle, stex->gpu_va, stex->pitch_bytes,
                                               true, true, 2u, 8u, s_packed);
                if (st != A840_RT_OK) {
                    cb->cs.used_dwords = saved_words;
                    cb->cs.reloc_count = saved_relocs;
                    free(enc);
                    return st;
                }
                did_generic_clear = true;
                did_ds_clear = true;
            }
        }
        if (did_generic_clear) {
            uint32_t ev_end = A840_RT_EVENT_CCU_END_RESOLVE_GRP;
            A840EmitStatus est = a840_cs_emit_pkt7(&cb->cs, A840_CP_EVENT_WRITE7, &ev_end, 1u);
            if (est != A840_EMIT_OK) {
                cb->cs.used_dwords = saved_words;
                cb->cs.reloc_count = saved_relocs;
                free(enc);
                return a840_rt_status_from_emit(est);
            }
        }
        did_clear = did_color_clear || did_ds_clear;
        if (did_clear) {
            uint32_t clear_mask = A840_RT_CACHE_CCU_RESOLVE_CLEAN | A840_CACHE_UCHE_INV;
            if (did_color_clear) {
                clear_mask |= A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_CCU_INV_COLOR;
            }
            if (did_ds_clear) {
                clear_mask |= A840_CACHE_CCU_FLUSH_DEPTH | A840_RT_CACHE_CCU_INV_DEPTH;
            }
            st = emit_barrier_tx(&cb->cs, clear_mask, true, true);
            if (st != A840_RT_OK) {
                cb->cs.used_dwords = saved_words;
                cb->cs.reloc_count = saved_relocs;
                free(enc);
                return st;
            }
        }
    }

    } /* !enc->using_gmem */

    enc->cb = cb;
    enc->sample_count = rq.sample_count;
    enc->color_count = pass->color_count;
    for (i = 0; i < pass->color_count; ++i) {
        enc->color_targets[i] = pass->color_targets[i];
        if (pass->color_targets[i] != NULL) {
            retain_texture_reserved(cb, pass->color_targets[i]);
        }
        enc->color_resolve_targets[i] = pass->color_resolve_targets[i];
        if (pass->color_resolve_targets[i] != NULL) {
            retain_texture_reserved(cb, pass->color_resolve_targets[i]);
        }
    }
    enc->depth_target = pass->depth_target;
    if (pass->depth_target != NULL) {
        retain_texture_reserved(cb, pass->depth_target);
    }
    enc->stencil_target = pass->stencil_target;
    if (pass->stencil_target != NULL) {
        retain_texture_reserved(cb, pass->stencil_target);
    }
    for (i = 0u; i < A840_MAX_COLOR_TARGETS; ++i) {
        enc->color_store_action[i] = pass->color_store_action[i];
    }
    enc->depth_store_action = pass->depth_store_action;
    enc->stencil_store_action = pass->stencil_store_action;
    enc->used_indirect_sds = false;

    cb->active_encoder = A840_ENCODER_RENDER_3D;
    cb->active_encoder_ptr = enc;

    *out_enc = enc;
    return A840_RT_OK;
}

A840RtStatus a840_rt_render_set_program(A840RtRenderEncoder *enc,
                                        const A840RtGraphicsProgramDesc *desc)
{
    A840RtCmdBuffer *cb;
    A840RtStatus st;
    A840GraphicsProgramDesc emit_desc;
    A840EmitStatus est;
    uint64_t vs_bytes;
    uint64_t fs_bytes;

    st = check_render_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (!desc || !desc->emit_desc.vs.stage || !desc->emit_desc.fs.stage) {
        return A840_RT_INVALID_ARG;
    }
    cb = enc->cb;

    vs_bytes = (uint64_t)desc->emit_desc.vs.stage->isa_dwords * sizeof(uint32_t);
    fs_bytes = (uint64_t)desc->emit_desc.fs.stage->isa_dwords * sizeof(uint32_t);
    if (!vs_bytes || !fs_bytes) {
        return A840_RT_RANGE_ERROR;
    }

    st = check_buffer_range(cb->device, desc->vs_code_buffer, desc->vs_code_offset, vs_bytes);
    if (st != A840_RT_OK) {
        return st;
    }
    st = check_buffer_range(cb->device, desc->fs_code_buffer, desc->fs_code_offset, fs_bytes);
    if (st != A840_RT_OK) {
        return st;
    }
    st = check_private_buffer(cb->device, desc->emit_desc.vs.stage->private_mem_bytes,
                              desc->vs_private_buffer, desc->vs_private_offset);
    if (st != A840_RT_OK) {
        return st;
    }
    st = check_private_buffer(cb->device, desc->emit_desc.fs.stage->private_mem_bytes,
                              desc->fs_private_buffer, desc->fs_private_offset);
    if (st != A840_RT_OK) {
        return st;
    }

    st = pre_reserve_buffers(cb, 4u);
    if (st != A840_RT_OK) {
        return st;
    }

    emit_desc = desc->emit_desc;
    emit_desc.vs.code.bo_handle = desc->vs_code_buffer->bo_handle;
    emit_desc.vs.code.gpu_va = desc->vs_code_buffer->gpu_va + desc->vs_code_offset;
    if (desc->vs_private_buffer != NULL) {
        emit_desc.vs.private_memory.bo_handle = desc->vs_private_buffer->bo_handle;
        emit_desc.vs.private_memory.gpu_va = desc->vs_private_buffer->gpu_va + desc->vs_private_offset;
    } else {
        emit_desc.vs.private_memory.bo_handle = 0u;
        emit_desc.vs.private_memory.gpu_va = 0u;
    }

    emit_desc.fs.code.bo_handle = desc->fs_code_buffer->bo_handle;
    emit_desc.fs.code.gpu_va = desc->fs_code_buffer->gpu_va + desc->fs_code_offset;
    if (desc->fs_private_buffer != NULL) {
        emit_desc.fs.private_memory.bo_handle = desc->fs_private_buffer->bo_handle;
        emit_desc.fs.private_memory.gpu_va = desc->fs_private_buffer->gpu_va + desc->fs_private_offset;
    } else {
        emit_desc.fs.private_memory.bo_handle = 0u;
        emit_desc.fs.private_memory.gpu_va = 0u;
    }

    st = ensure_render_headroom(enc, A840_EMIT_3D_PROGRAM_MAX_DWORDS, 4u);
    if (st != A840_RT_OK) {
        return st;
    }
    est = a840_emit_3d_program(render_target_cs(enc), &emit_desc);
    if (est != A840_EMIT_OK) {
        return a840_rt_status_from_emit(est);
    }

    retain_buffer_reserved(cb, desc->vs_code_buffer);
    retain_buffer_reserved(cb, desc->fs_code_buffer);
    if (desc->vs_private_buffer != NULL) {
        retain_buffer_reserved(cb, desc->vs_private_buffer);
    }
    if (desc->fs_private_buffer != NULL) {
        retain_buffer_reserved(cb, desc->fs_private_buffer);
    }
    enc->fs_flags_out = desc->emit_desc.fs.stage->flags_out;
    enc->has_program = true;
    return A840_RT_OK;
}

A840RtStatus a840_rt_render_set_state(A840RtRenderEncoder *enc,
                                      const A840RtRenderStateDesc *desc)
{
    A840RtCmdBuffer *cb;
    A840RtStatus st;
    A840RenderStateDesc emit_desc;
    A840EmitStatus est;
    uint32_t i;

    st = check_render_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (!desc) {
        return A840_RT_INVALID_ARG;
    }
    cb = enc->cb;

    memset(&emit_desc, 0, sizeof(emit_desc));
    emit_desc.viewport_count = desc->viewport_count;
    emit_desc.scissor_count = desc->scissor_count;
    memcpy(emit_desc.viewports, desc->viewports, sizeof(emit_desc.viewports));
    memcpy(emit_desc.scissors, desc->scissors, sizeof(emit_desc.scissors));
    emit_desc.line_width = desc->line_width;
    emit_desc.cull_front = desc->cull_front;
    emit_desc.cull_back = desc->cull_back;
    emit_desc.front_clockwise = desc->front_clockwise;
    emit_desc.depth_test = desc->depth_test;
    emit_desc.depth_write = desc->depth_write;
    emit_desc.depth_clamp = desc->depth_clamp;
    emit_desc.stencil_test = desc->stencil_test;
    emit_desc.raster_order_feedback = desc->raster_order_feedback;
    emit_desc.depth_compare = desc->depth_compare;
    emit_desc.front = desc->front;
    emit_desc.back = desc->back;
    emit_desc.sample_mask = desc->sample_mask;
    memcpy(emit_desc.blend_color, desc->blend_color, sizeof(emit_desc.blend_color));

    for (i = 0; i < enc->color_count; ++i) {
        const A840RtTexture *ct = enc->color_targets[i];
        if (ct != NULL) {
            a840_rt_texture_as_attachment(ct, &emit_desc.colors[i].storage);
            emit_desc.colors[i].format = ct->color_format_id;
            emit_desc.colors[i].swap = ct->color_swap;
            emit_desc.colors[i].srgb = ct->srgb;
            emit_desc.colors[i].blend = desc->color_blends[i];
        }
    }

    if (enc->depth_target != NULL) {
        uint32_t dfmt = depth_format_from_mtl(enc->depth_target->mtl_pixel_format);
        if (dfmt == A840_DEPTH_NONE) {
            return A840_RT_UNSUPPORTED;
        }
        emit_desc.depth_format = dfmt;
        a840_rt_texture_as_attachment(enc->depth_target, &emit_desc.depth);
    } else {
        emit_desc.depth_format = A840_DEPTH_NONE;
    }

    if (enc->stencil_target != NULL &&
        !(enc->depth_target == enc->stencil_target && enc->stencil_target->mtl_pixel_format == 255u)) {
        a840_rt_texture_as_stencil_attachment(enc->stencil_target, &emit_desc.stencil);
    }

    {
    A840CmdStream *rcs;
    (void)cb;
    st = ensure_render_headroom(enc,
                                A840_EMIT_3D_RENDER_STATE_MAX_DWORDS + A840_EMIT_MSAA_STATE_MAX_DWORDS + 48u,
                                20u);
    if (st != A840_RT_OK) {
        return st;
    }
    {
        const size_t state_start = render_target_cs(enc)->used_dwords;
        rcs = render_target_cs(enc);
        est = a840_emit_3d_render_state(rcs, &emit_desc);
        if (est != A840_EMIT_OK) {
            return a840_rt_status_from_emit(est);
        }
        /* sys029: kits/a840_emit_3d.c unconditionally prepends CP_SET_MARKER(RM6_DIRECT_RENDER=1).
         * Both emit_sysmem_render_begin() and emit_gmem_nonbinning_begin() ALREADY set the pass
         * render mode once at pass begin (Mesa Turnip never emits CP_SET_MARKER mid-pass).
         * Emitting it mid-SYSMEM pass on state transitions corrupts SQE multi-draw state! */
        nop_leading_pkt7_marker(rcs, state_start, UINT32_C(1));
    }
    if (enc->using_gmem) {
        static const uint32_t kGmemBases[A840_GMEM_PLANES] = {
            A840_REG_RB_MRT_0_BASE_GMEM, A840_REG_RB_MRT_1_BASE_GMEM,
            A840_REG_RB_MRT_2_BASE_GMEM, A840_REG_RB_MRT_3_BASE_GMEM,
            A840_REG_RB_MRT_4_BASE_GMEM, A840_REG_RB_MRT_5_BASE_GMEM,
            A840_REG_RB_MRT_6_BASE_GMEM, A840_REG_RB_MRT_7_BASE_GMEM,
            A840_REG_RB_DEPTH_GMEM_BASE, A840_REG_RB_STENCIL_GMEM_BASE
        };
        for (i = 0u; i < A840_GMEM_PLANES; ++i) {
            if (enc->gmem_plan.pass.attachments[i].cpp != 0u) {
                uint32_t off = enc->gmem_plan.planes[i].offset;
                est = a840_cs_emit_pkt4(rcs, kGmemBases[i], &off, 1u);
                if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
            }
        }
    }
    {
        bool need_late_z = (desc->stencil_test && enc->depth_target == NULL) ||
                           ((desc->depth_write || desc->stencil_test) && enc->has_program &&
                            (((enc->fs_flags_out & 1u) == 0u) || ((enc->fs_flags_out & 2u) != 0u)));
        if (need_late_z) {
            uint32_t late_z = A840_RT_ZMODE_LATE_Z;
            est = a840_cs_emit_pkt4(rcs, A840_REG_GRAS_SU_DEPTH_PLANE_CNTL, &late_z, 1u);
            if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
            est = a840_cs_emit_pkt4(rcs, A840_REG_RB_DEPTH_PLANE_CNTL, &late_z, 1u);
            if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
        }
    }
    {
        uint32_t zero = 0u;
        est = a840_cs_emit_pkt4(rcs, A840_REG_VPC_PC_CNTL, &zero, 1u);
        if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
        enc->prim_restart_known = true;
        enc->prim_restart_enabled = false;
    }
    if (enc->sample_count > 1u) {
        A840MsaaStateDesc msaa_desc;
        memset(&msaa_desc, 0, sizeof(msaa_desc));
        msaa_desc.sample_count = enc->sample_count;
        est = a840_emit_msaa_state(rcs, &msaa_desc);
        if (est != A840_EMIT_OK) {
            return a840_rt_status_from_emit(est);
        }
    } else {
        uint32_t zero = 0u;
        est = a840_cs_emit_pkt4(rcs, A840_REG_RB_PS_SAMPLEFREQ_CNTL, &zero, 1u);
        if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
        est = a840_cs_emit_pkt4(rcs, A840_REG_GRAS_LRZ_PS_SAMPLEFREQ_CNTL, &zero, 1u);
        if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    }
    }
    if (enc->using_gmem) {
        if (desc->scissor_count == 1u && desc->viewport_count <= 1u) {
            const A840Rect2D *sr = &desc->scissors[0];
            enc->gmem_cur_sc_valid = true;
            enc->gmem_cur_sc_x0 = sr->x;
            enc->gmem_cur_sc_y0 = sr->y;
            enc->gmem_cur_sc_x1 = sr->x + sr->width;
            enc->gmem_cur_sc_y1 = sr->y + sr->height;
        } else {
            enc->gmem_cur_sc_valid = false;
            enc->gmem_scissor_disqualified = true;
        }
    }
    enc->has_state = true;
    return A840_RT_OK;
}

A840RtStatus a840_rt_render_set_scissors(A840RtRenderEncoder *enc,
                                         const A840Rect2D *scissors,
                                         uint32_t count)
{
    uint32_t regs[2u * A840_MAX_VIEWPORTS];
    uint32_t i;
    A840RtStatus st;
    A840EmitStatus est;

    st = check_render_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (!scissors || count == 0u || count > A840_MAX_VIEWPORTS) {
        return A840_RT_RANGE_ERROR;
    }
    if (!enc->has_state) {
        return A840_RT_STATE_ERROR;
    }
    for (i = 0u; i < count; ++i) {
        const A840Rect2D *r = &scissors[i];
        uint32_t *pair = &regs[2u * i];
        if (!r->width || !r->height) {
            pair[0] = (1u & 0xffffu) | ((1u & 0xffffu) << 16);
            pair[1] = 0u;
            continue;
        }
        if (r->x > INT16_MAX || r->y > INT16_MAX ||
            r->width - 1u > (uint32_t)INT16_MAX - r->x ||
            r->height - 1u > (uint32_t)INT16_MAX - r->y) {
            return A840_RT_RANGE_ERROR;
        }
        pair[0] = (r->x & 0xffffu) | ((r->y & 0xffffu) << 16);
        pair[1] = ((r->x + r->width - 1u) & 0xffffu) | (((r->y + r->height - 1u) & 0xffffu) << 16);
    }
    st = ensure_render_headroom(enc, 1u + 2u * count, 0u);
    if (st != A840_RT_OK) {
        return st;
    }
    est = a840_cs_emit_pkt4(render_target_cs(enc), A840_REG_GRAS_SC_SCREEN_SCISSOR_0_TL, regs, 2u * count);
    if (est == A840_EMIT_OK && enc->using_gmem) {
        if (count == 1u) {
            enc->gmem_cur_sc_valid = true;
            enc->gmem_cur_sc_x0 = scissors[0].x;
            enc->gmem_cur_sc_y0 = scissors[0].y;
            enc->gmem_cur_sc_x1 = scissors[0].x + scissors[0].width;
            enc->gmem_cur_sc_y1 = scissors[0].y + scissors[0].height;
        } else {
            enc->gmem_cur_sc_valid = false;
            enc->gmem_scissor_disqualified = true;
        }
    }
    return a840_rt_status_from_emit(est);
}

A840RtStatus a840_rt_render_set_blend_color(A840RtRenderEncoder *enc,
                                            const float rgba[4])
{
    uint32_t words[4];
    unsigned i;
    A840RtStatus st;
    A840EmitStatus est;

    st = check_render_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (!rgba) {
        return A840_RT_INVALID_ARG;
    }
    if (!enc->has_state) {
        return A840_RT_STATE_ERROR;
    }
    for (i = 0u; i < 4u; ++i) {
        if (!isfinite(rgba[i])) {
            return A840_RT_RANGE_ERROR;
        }
        memcpy(&words[i], &rgba[i], sizeof(uint32_t));
    }
    st = ensure_render_headroom(enc, 5u, 0u);
    if (st != A840_RT_OK) {
        return st;
    }
    est = a840_cs_emit_pkt4(render_target_cs(enc), A840_REG_RB_BLEND_CONSTANT_RED_FP32, words, 4u);
    return a840_rt_status_from_emit(est);
}

A840RtStatus a840_rt_render_set_stencil_ref(A840RtRenderEncoder *enc,
                                            uint8_t front_ref,
                                            uint8_t back_ref)
{
    uint32_t word;
    A840RtStatus st;
    A840EmitStatus est;

    st = check_render_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (!enc->has_state) {
        return A840_RT_STATE_ERROR;
    }
    word = (uint32_t)front_ref | ((uint32_t)back_ref << A840_STENCIL_BACK_BYTE_SHIFT);
    st = ensure_render_headroom(enc, 2u, 0u);
    if (st != A840_RT_OK) {
        return st;
    }
    est = a840_cs_emit_pkt4(render_target_cs(enc), A840_REG_RB_STENCIL_REF_CNTL, &word, 1u);
    return a840_rt_status_from_emit(est);
}

A840RtStatus a840_rt_render_barrier(A840RtRenderEncoder *enc,
                                    uint32_t cache_mask,
                                    bool wait_mem_writes,
                                    bool wfi)
{
    A840RtStatus st = check_render_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (enc->using_gmem && (cache_mask & A840_RT_CACHE_UCHE_CLEAN) != 0u) {
        /* UAV/storage writes can have side effects outside the scissor rect; disqualify clip. */
        enc->gmem_scissor_disqualified = true;
    }
    st = ensure_render_headroom(enc, 24u, 0u);
    if (st != A840_RT_OK) {
        return st;
    }
    return emit_barrier_tx(render_target_cs(enc), cache_mask, wait_mem_writes, wfi);
}

A840RtStatus a840_rt_render_alloc_transient(A840RtRenderEncoder *enc,
                                            size_t size_bytes,
                                            size_t alignment,
                                            A840RtBuffer **out_buffer,
                                            uint64_t *out_offset,
                                            void **out_cpu_ptr,
                                            uint64_t *out_gpu_va)
{
    A840RtStatus st = check_render_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    return a840_rt_cb_alloc_transient(enc->cb, size_bytes, alignment,
                                      out_buffer, out_offset, out_cpu_ptr, out_gpu_va);
}

A840RtStatus a840_rt_render_retain_buffer(A840RtRenderEncoder *enc,
                                          A840RtBuffer *buffer)
{
    A840RtStatus st = check_render_active(enc);
    if (st != A840_RT_OK) return st;
    if (!buffer) return A840_RT_INVALID_ARG;
    if (!a840_rt_device_owns_buffer(enc->cb->device, buffer)) return A840_RT_WRONG_DEVICE;
    st = pre_reserve_buffers(enc->cb, 1u);
    if (st != A840_RT_OK) return st;
    retain_buffer_reserved(enc->cb, buffer);
    return A840_RT_OK;
}

A840RtStatus a840_rt_render_retain_texture(A840RtRenderEncoder *enc,
                                           A840RtTexture *texture)
{
    A840RtStatus st = check_render_active(enc);
    if (st != A840_RT_OK) return st;
    if (!texture) return A840_RT_INVALID_ARG;
    if (!a840_rt_device_owns_texture(enc->cb->device, texture)) return A840_RT_WRONG_DEVICE;
    st = pre_reserve_textures(enc->cb, 1u);
    if (st != A840_RT_OK) return st;
    retain_texture_reserved(enc->cb, texture);
    return A840_RT_OK;
}

A840RtStatus a840_rt_render_set_sds(A840RtRenderEncoder *enc,
                                    const A840RtSdsGroupDesc *groups,
                                    size_t count)
{
    A840RtCmdBuffer *cb;
    A840RtStatus st;
    A840SdsGroupDesc emit_groups[ADRENO840_MAX_SDS_SLOTS];
    A840EmitStatus est;
    size_t i;

    st = check_render_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (count > ADRENO840_MAX_SDS_SLOTS || (count > 0u && !groups)) {
        return A840_RT_RANGE_ERROR;
    }
    cb = enc->cb;

    memset(emit_groups, 0, sizeof(emit_groups));
    for (i = 0; i < count; ++i) {
        emit_groups[i].group_id = groups[i].group_id;
        emit_groups[i].enable_mask = groups[i].enable_mask;
        emit_groups[i].state_dwords = groups[i].state_dwords;
        if (groups[i].state_dwords > 0u) {
            st = check_buffer_range(cb->device, groups[i].state_buffer, groups[i].state_offset,
                                    (uint64_t)groups[i].state_dwords * sizeof(uint32_t));
            if (st != A840_RT_OK) {
                return st;
            }
            emit_groups[i].state.bo_handle = groups[i].state_buffer->bo_handle;
            emit_groups[i].state.gpu_va = groups[i].state_buffer->gpu_va + groups[i].state_offset;
        }
    }

    st = pre_reserve_buffers(cb, count);
    if (st != A840_RT_OK) {
        return st;
    }

    /* sys026: Inline CPU-visible SDS packets (PKT4 SP_GFX_BINDLESS_BASE_* +
     * PKT7 CP_LOAD_STATE6_*) directly into IB1 for BOTH SYSMEM and GMEM!
     * Eliminates CP_SET_DRAW_STATE (0x43) indirect IB2 fetches across both
     * render paths (kills the 4/5 MapKit SYSMEM IB2 SMMU fault path and saves
     * SQE draw-state-cache overhead). Non-CPU-visible SDS BOs still fall back
     * to CP_SET_DRAW_STATE cleanly. */
    {
        bool can_inline = true;
        size_t total_inline_dw = 0u;
        for (i = 0; i < count; ++i) {
            if (groups[i].state_dwords > 0u) {
                if (!groups[i].state_buffer || !groups[i].state_buffer->cpu_ptr ||
                    (groups[i].state_offset % 4u) != 0u) {
                    can_inline = false;
                    break;
                }
                {
                    /* Verify valid PKT4/PKT7 packet framing before inlining into IB1. */
                    const uint32_t *sw = (const uint32_t *)((const uint8_t *)groups[i].state_buffer->cpu_ptr + groups[i].state_offset);
                    uint32_t wi = 0u, wn = groups[i].state_dwords;
                    while (wi < wn) {
                        uint32_t hdr = sw[wi];
                        uint32_t ptype = hdr >> 28;
                        uint32_t pcnt;
                        if (ptype == 4u) pcnt = hdr & 0x7fu;
                        else if (ptype == 7u) pcnt = hdr & 0x7fffu;
                        else { can_inline = false; break; }
                        if (pcnt > wn - 1u - wi) { can_inline = false; break; }
                        wi += 1u + pcnt;
                    }
                    if (!can_inline || wi != wn) { can_inline = false; break; }
                }
                if (total_inline_dw > SIZE_MAX - groups[i].state_dwords) {
                    return A840_RT_RANGE_ERROR;
                }
                total_inline_dw += groups[i].state_dwords;
            }
        }
        if (can_inline) {
            if (total_inline_dw > 0u) {
                A840CmdStream *rcs;
                st = ensure_render_headroom(enc, total_inline_dw, 0u);
                if (st != A840_RT_OK) {
                    return st;
                }
                rcs = render_target_cs(enc);
                for (i = 0; i < count; ++i) {
                    if (groups[i].state_dwords > 0u) {
                        const uint8_t *src =
                            (const uint8_t *)groups[i].state_buffer->cpu_ptr + groups[i].state_offset;
                        memcpy(rcs->words + rcs->used_dwords, src,
                               (size_t)groups[i].state_dwords * sizeof(uint32_t));
                        rcs->used_dwords += groups[i].state_dwords;
                    }
                }
            }
            for (i = 0; i < count; ++i) {
                if (groups[i].state_dwords > 0u && groups[i].state_buffer != NULL) {
                    retain_buffer_reserved(cb, groups[i].state_buffer);
                }
            }
            return A840_RT_OK;
        }
    }

    if (!enc->using_gmem) {
        /* Never tag a SYSMEM SDS group with A840_SDS_GMEM so it can never
         * fire during a subsequent GMEM render pass even defensively. */
        for (i = 0; i < count; ++i) {
            emit_groups[i].enable_mask &= ~A840_SDS_GMEM;
            if (emit_groups[i].enable_mask == 0u) {
                emit_groups[i].enable_mask = A840_SDS_SYSMEM;
            }
        }
    }
    st = ensure_render_headroom(enc, A840_EMIT_SDS_GROUP_MAX_DWORDS, count);
    if (st != A840_RT_OK) {
        return st;
    }
    est = a840_emit_sds_group(render_target_cs(enc), emit_groups, count);
    if (est != A840_EMIT_OK) {
        return a840_rt_status_from_emit(est);
    }
    enc->used_indirect_sds = true;
    for (i = 0; i < count; ++i) {
        if (groups[i].state_dwords > 0u && groups[i].state_buffer != NULL) {
            retain_buffer_reserved(cb, groups[i].state_buffer);
        }
    }
    return A840_RT_OK;
}

A840RtStatus a840_rt_render_emit_inline_sds(A840RtRenderEncoder *enc,
                                            const uint32_t *words,
                                            size_t dwords)
{
    A840RtStatus st;
    A840CmdStream *rcs;

    st = check_render_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (dwords == 0u) {
        return A840_RT_OK;
    }
    if (!words) {
        return A840_RT_INVALID_ARG;
    }
    st = ensure_render_headroom(enc, dwords, 0u);
    if (st != A840_RT_OK) {
        return st;
    }
    rcs = render_target_cs(enc);
    memcpy(rcs->words + rcs->used_dwords, words, dwords * sizeof(uint32_t));
    rcs->used_dwords += dwords;
    return A840_RT_OK;
}

A840RtStatus a840_rt_render_set_color_store_action(A840RtRenderEncoder *enc,
                                                   uint32_t index,
                                                   uint8_t store_action)
{
    A840RtStatus st = check_render_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (index >= A840_MAX_COLOR_TARGETS) {
        return A840_RT_RANGE_ERROR;
    }
    enc->color_store_action[index] = store_action;
    if (enc->using_gmem && index < A840_GMEM_COLORS &&
        enc->gmem_plan.pass.attachments[index].cpp != 0u) {
        A840GmemStore gs = A840_STORE_STORE;
        if (store_action == A840_RT_STORE_DONT_CARE) {
            gs = A840_STORE_DONT_CARE;
        } else if (store_action == A840_RT_STORE_RESOLVE &&
                   enc->color_resolve_targets[index] != NULL &&
                   enc->color_targets[index] != NULL &&
                   enc->color_targets[index]->samples > 1u) {
            gs = A840_STORE_RESOLVE;
            enc->gmem_plan.pass.has_msaa_resolve = true;
        }
        enc->gmem_plan.pass.attachments[index].store = gs;
    }
    return A840_RT_OK;
}

A840RtStatus a840_rt_render_set_depth_store_action(A840RtRenderEncoder *enc,
                                                   uint8_t store_action)
{
    A840RtStatus st = check_render_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    enc->depth_store_action = store_action;
    if (enc->using_gmem && enc->gmem_plan.pass.attachments[A840_GMEM_DEPTH].cpp != 0u) {
        enc->gmem_plan.pass.attachments[A840_GMEM_DEPTH].store =
            (store_action == A840_RT_STORE_DONT_CARE) ? A840_STORE_DONT_CARE : A840_STORE_STORE;
    }
    return A840_RT_OK;
}

A840RtStatus a840_rt_render_set_stencil_store_action(A840RtRenderEncoder *enc,
                                                     uint8_t store_action)
{
    A840RtStatus st = check_render_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    enc->stencil_store_action = store_action;
    if (enc->using_gmem && enc->gmem_plan.pass.attachments[A840_GMEM_STENCIL].cpp != 0u) {
        enc->gmem_plan.pass.attachments[A840_GMEM_STENCIL].store =
            (store_action == A840_RT_STORE_DONT_CARE) ? A840_STORE_DONT_CARE : A840_STORE_STORE;
    }
    return A840_RT_OK;
}

A840RtStatus a840_rt_render_draw(A840RtRenderEncoder *enc,
                                 const A840RtDrawDesc *desc)
{
    A840RtCmdBuffer *cb;
    A840RtStatus st;
    A840DrawDesc emit_desc;
    A840EmitStatus est;

    st = check_render_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }
    if (!desc) {
        return A840_RT_INVALID_ARG;
    }
    if (!enc->has_program || !enc->has_state) {
        return A840_RT_STATE_ERROR;
    }
    cb = enc->cb;

    memset(&emit_desc, 0, sizeof(emit_desc));
    emit_desc.primitive = desc->primitive;
    emit_desc.index_type = desc->index_type;
    emit_desc.use_visibility = desc->use_visibility;
    emit_desc.count = desc->count;
    emit_desc.instance_count = desc->instance_count;
    emit_desc.first_instance = desc->first_instance;
    emit_desc.first_vertex = desc->first_vertex;
    emit_desc.base_vertex = desc->base_vertex;
    emit_desc.first_index = desc->first_index;
    emit_desc.index_capacity = desc->index_capacity;

    if (desc->index_type != A840_INDEX_NONE) {
        uint64_t idx_bytes = (uint64_t)desc->index_capacity * (uint64_t)desc->index_type;
        st = check_buffer_range(cb->device, desc->index_buffer, desc->index_offset, idx_bytes);
        if (st != A840_RT_OK) {
            return st;
        }
        st = pre_reserve_buffers(cb, 1u);
        if (st != A840_RT_OK) {
            return st;
        }
        emit_desc.index_buffer.bo_handle = desc->index_buffer->bo_handle;
        emit_desc.index_buffer.gpu_va = desc->index_buffer->gpu_va + desc->index_offset;
    }

    st = ensure_render_headroom(enc, A840_EMIT_3D_DRAW_MAX_DWORDS + 8u, 1u);
    if (st != A840_RT_OK) {
        return st;
    }
    {
        A840CmdStream *rcs = render_target_cs(enc);
        bool want_restart = (desc->index_type != A840_INDEX_NONE) &&
                            (desc->primitive == A840_PRIM_LINE_STRIP ||
                             desc->primitive == A840_PRIM_TRIANGLE_STRIP);
        if (want_restart) {
            uint32_t want_idx = (desc->index_type == A840_INDEX_UINT16)
                                    ? UINT32_C(0xffff)
                                    : UINT32_C(0xffffffff);
            if (enc->restart_index_cached != want_idx) {
                est = a840_cs_emit_pkt4(rcs, A840_REG_PC_RESTART_INDEX, &want_idx, 1u);
                if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
                enc->restart_index_cached = want_idx;
            }
        }
        if (!enc->prim_restart_known || enc->prim_restart_enabled != want_restart) {
            uint32_t pc_cntl = want_restart ? 1u : 0u;
            est = a840_cs_emit_pkt4(rcs, A840_REG_PC_CNTL, &pc_cntl, 1u);
            if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
            est = a840_cs_emit_pkt4(rcs, A840_REG_VPC_PC_CNTL, &pc_cntl, 1u);
            if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
            enc->prim_restart_known = true;
            enc->prim_restart_enabled = want_restart;
        }
        est = a840_emit_3d_draw(rcs, &emit_desc);
    }
    if (est != A840_EMIT_OK) {
        return a840_rt_status_from_emit(est);
    }
    if (desc->index_type != A840_INDEX_NONE) {
        retain_buffer_reserved(cb, desc->index_buffer);
    }
    if (enc->using_gmem) {
        enc->gmem_draw_count++;
        if (!enc->gmem_scissor_disqualified) {
            if (!enc->gmem_cur_sc_valid) {
                enc->gmem_scissor_disqualified = true;
            } else if (enc->gmem_cur_sc_x1 > enc->gmem_cur_sc_x0 &&
                       enc->gmem_cur_sc_y1 > enc->gmem_cur_sc_y0) {
                if (!enc->gmem_scissor_valid) {
                    enc->gmem_clip_x0 = enc->gmem_cur_sc_x0;
                    enc->gmem_clip_y0 = enc->gmem_cur_sc_y0;
                    enc->gmem_clip_x1 = enc->gmem_cur_sc_x1;
                    enc->gmem_clip_y1 = enc->gmem_cur_sc_y1;
                    enc->gmem_scissor_valid = true;
                } else {
                    if (enc->gmem_cur_sc_x0 < enc->gmem_clip_x0) enc->gmem_clip_x0 = enc->gmem_cur_sc_x0;
                    if (enc->gmem_cur_sc_y0 < enc->gmem_clip_y0) enc->gmem_clip_y0 = enc->gmem_cur_sc_y0;
                    if (enc->gmem_cur_sc_x1 > enc->gmem_clip_x1) enc->gmem_clip_x1 = enc->gmem_cur_sc_x1;
                    if (enc->gmem_cur_sc_y1 > enc->gmem_clip_y1) enc->gmem_clip_y1 = enc->gmem_cur_sc_y1;
                }
            }
        }
    }
    return A840_RT_OK;
}

A840RtStatus a840_rt_render_end_pass(A840RtRenderEncoder *enc)
{
    A840RtStatus st;
    uint32_t flush_mask = 0u;
    uint32_t i;

    st = check_render_active(enc);
    if (st != A840_RT_OK) {
        return st;
    }

    if (enc->using_gmem) {
        A840RtCmdBuffer *cb = enc->cb;
        A840EmitStatus est;
        /* sys030 (NativeMetal PR #37 bd1636b): derive 16x4-aligned scissor clip rect when every
         * stored non-memoryless attachment is Load+Store, no MSAA resolve, and no UBWC. */
        bool clip_active = false;
        uint32_t clip_x0 = 0u, clip_y0 = 0u, clip_x1 = 0u, clip_y1 = 0u;
        const uint32_t pass_w = enc->gmem_plan.pass.width;
        const uint32_t pass_h = enc->gmem_plan.pass.height;
        const uint32_t aligned_pass_w = (pass_w + A840_LIMIT_GMEM_ALIGN_W - 1u) & ~(A840_LIMIT_GMEM_ALIGN_W - 1u);
        const uint32_t aligned_pass_h = (pass_h + A840_LIMIT_GMEM_ALIGN_H - 1u) & ~(A840_LIMIT_GMEM_ALIGN_H - 1u);
        if (!enc->gmem_scissor_disqualified && enc->gmem_draw_count > 0u &&
            !enc->gmem_plan.pass.has_msaa_resolve) {
            bool all_stored_loaded = true;
            for (i = 0u; i < A840_GMEM_PLANES; ++i) {
                const A840GmemAttachment *att = &enc->gmem_plan.pass.attachments[i];
                if (!att->cpp) continue;
                if (att->ubwc) { all_stored_loaded = false; break; }
                if (!att->memoryless && att->store != A840_STORE_DONT_CARE &&
                    att->load != A840_LOAD_LOAD) {
                    all_stored_loaded = false;
                    break;
                }
            }
            if (all_stored_loaded) {
                if (!enc->gmem_scissor_valid) {
                    /* All draws had empty scissor -> empty clip skips all load/store work! */
                    clip_active = true;
                    clip_x0 = clip_x1 = 0u;
                    clip_y0 = clip_y1 = 0u;
                } else {
                    uint32_t sx0 = enc->gmem_clip_x0 < pass_w ? enc->gmem_clip_x0 : pass_w;
                    uint32_t sy0 = enc->gmem_clip_y0 < pass_h ? enc->gmem_clip_y0 : pass_h;
                    uint32_t sx1 = enc->gmem_clip_x1 < pass_w ? enc->gmem_clip_x1 : pass_w;
                    uint32_t sy1 = enc->gmem_clip_y1 < pass_h ? enc->gmem_clip_y1 : pass_h;
                    if (sx0 >= sx1 || sy0 >= sy1) {
                        clip_active = true;
                        clip_x0 = clip_x1 = 0u;
                        clip_y0 = clip_y1 = 0u;
                    } else {
                        clip_x0 = sx0 & ~(A840_LIMIT_GMEM_ALIGN_W - 1u);
                        clip_y0 = sy0 & ~(A840_LIMIT_GMEM_ALIGN_H - 1u);
                        clip_x1 = (sx1 + A840_LIMIT_GMEM_ALIGN_W - 1u) & ~(A840_LIMIT_GMEM_ALIGN_W - 1u);
                        clip_y1 = (sy1 + A840_LIMIT_GMEM_ALIGN_H - 1u) & ~(A840_LIMIT_GMEM_ALIGN_H - 1u);
                        if (clip_x1 > aligned_pass_w) clip_x1 = aligned_pass_w;
                        if (clip_y1 > aligned_pass_h) clip_y1 = aligned_pass_h;
                        if (clip_x0 > 0u || clip_y0 > 0u ||
                            clip_x1 < aligned_pass_w || clip_y1 < aligned_pass_h) {
                            clip_active = true;
                        }
                    }
                }
            }
        }
        if (clip_active) {
            __atomic_fetch_add(&cb->device->gmem_clipped_pass_count, 1u, __ATOMIC_RELAXED);
        }
        if (!enc->gmem_multitile) {
            st = ensure_cb_headroom(cb, 640u, 24u);
            if (st != A840_RT_OK) {
                return st;
            }
            if (clip_active && clip_x0 < clip_x1 && clip_y0 < clip_y1) {
                const uint32_t rc[2] = {
                    (clip_x0 & 0xffffu) | ((clip_y0 & 0xffffu) << 16),
                    ((clip_x1 - 1u) & 0xffffu) | (((clip_y1 - 1u) & 0xffffu) << 16),
                };
                est = a840_cs_emit_pkt4(&cb->cs, A840_REG_RB_RESOLVE_CNTL_1, rc, 2u);
                if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
            }
            if (!clip_active || (clip_x0 < clip_x1 && clip_y0 < clip_y1)) {
                est = emit_gmem_nonbinning_tile_store(&cb->cs, &enc->gmem_plan, enc->gmem_bindings);
                if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
            } else {
                __atomic_fetch_add(&cb->device->gmem_tiles_skipped_count, 1u, __ATOMIC_RELAXED);
            }
            est = emit_gmem_nonbinning_pass_end(&cb->cs);
            if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
            st = emit_barrier_tx(&cb->cs, A840_CACHE_UCHE_INV, false, true);
            if (st != A840_RT_OK) return st;
        } else {
            uint32_t tx, ty;
            uint32_t total_tiles = enc->gmem_plan.tiles_x * enc->gmem_plan.tiles_y;
            uint32_t replayed_tiles = 0u;
            uint32_t skipped_tiles = 0u;
            for (ty = 0u; ty < enc->gmem_plan.tiles_y; ++ty) {
                for (tx = 0u; tx < enc->gmem_plan.tiles_x; ++tx) {
                    A840GmemTile t;
                    if (a840_gmem_tile(&enc->gmem_plan, tx, ty, &t) != A840_EMIT_OK) continue;
                    if (clip_active) {
                        uint32_t t_rx1 = (t.x + t.width + A840_LIMIT_GMEM_ALIGN_W - 1u) & ~(A840_LIMIT_GMEM_ALIGN_W - 1u);
                        uint32_t t_ry1 = (t.y + t.height + A840_LIMIT_GMEM_ALIGN_H - 1u) & ~(A840_LIMIT_GMEM_ALIGN_H - 1u);
                        if (clip_x0 >= clip_x1 || clip_y0 >= clip_y1 ||
                            t.x >= clip_x1 || t_rx1 <= clip_x0 ||
                            t.y >= clip_y1 || t_ry1 <= clip_y0) {
                            skipped_tiles++;
                            continue;
                        }
                    }
                    replayed_tiles++;
                }
            }
            if (skipped_tiles > 0u) {
                __atomic_fetch_add(&cb->device->gmem_tiles_skipped_count, skipped_tiles, __ATOMIC_RELAXED);
            }
            if (replayed_tiles > 0u) {
                uint32_t replayed_idx = 0u;
                st = ensure_cb_headroom(cb, 640u + (size_t)replayed_tiles * 768u, 32u + (size_t)replayed_tiles * 24u);
                if (st != A840_RT_OK) {
                    return st;
                }
                est = emit_gmem_nonbinning_begin(&cb->cs);
                if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
                for (ty = 0u; ty < enc->gmem_plan.tiles_y; ++ty) {
                    for (tx = 0u; tx < enc->gmem_plan.tiles_x; ++tx) {
                        A840GmemTile t;
                        if (a840_gmem_tile(&enc->gmem_plan, tx, ty, &t) != A840_EMIT_OK) {
                            return A840_RT_STATE_ERROR;
                        }
                        uint32_t rx0 = t.x;
                        uint32_t ry0 = t.y;
                        uint32_t rx1 = (t.x + t.width + A840_LIMIT_GMEM_ALIGN_W - 1u) & ~(A840_LIMIT_GMEM_ALIGN_W - 1u);
                        uint32_t ry1 = (t.y + t.height + A840_LIMIT_GMEM_ALIGN_H - 1u) & ~(A840_LIMIT_GMEM_ALIGN_H - 1u);
                        if (clip_active) {
                            if (clip_x0 >= clip_x1 || clip_y0 >= clip_y1 ||
                                rx0 >= clip_x1 || rx1 <= clip_x0 ||
                                ry0 >= clip_y1 || ry1 <= clip_y0) {
                                continue;
                            }
                            if (clip_x0 > rx0) rx0 = clip_x0;
                            if (clip_y0 > ry0) ry0 = clip_y0;
                            if (clip_x1 < rx1) rx1 = clip_x1;
                            if (clip_y1 < ry1) ry1 = clip_y1;
                        }
                        est = a840_emit_gmem_tile_select(&cb->cs, &enc->gmem_plan, tx, ty, NULL);
                        if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
                        if (clip_active) {
                            const uint32_t rc[2] = {
                                (rx0 & 0xffffu) | ((ry0 & 0xffffu) << 16),
                                ((rx1 - 1u) & 0xffffu) | (((ry1 - 1u) & 0xffffu) << 16),
                            };
                            est = a840_cs_emit_pkt4(&cb->cs, A840_REG_RB_RESOLVE_CNTL_1, rc, 2u);
                            if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
                        }
                        est = a840_emit_gmem_tile_load(&cb->cs, &enc->gmem_plan, enc->gmem_bindings);
                        if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
                        est = a840_emit_gmem_tile_clear(&cb->cs, &enc->gmem_plan, enc->gmem_bindings);
                        if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
                        if (enc->draw_cs.used_dwords > 0u && enc->gmem_draw_ib_bo) {
                            uint64_t ib_va = enc->gmem_draw_ib_bo->gpu_va;
                            uint32_t ib_pkt[3];
                            size_t reloc_at;
                            if (replayed_idx > 0u) {
                                /* NativeMetal 9a5ddbd: clear any residual SDS groups before replaying IB2 on tiles k >= 1. */
                                const uint32_t disable_sds[3] = { UINT32_C(1) << 18, 0u, 0u };
                                est = a840_cs_emit_pkt7(&cb->cs, A840_CP_SET_DRAW_STATE, disable_sds, 3u);
                                if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
                            }
                            if (enc->gmem_has_fbfetch && enc->gmem_any_load_or_clear) {
                                st = emit_barrier_tx(&cb->cs,
                                                     A840_RT_CACHE_CCU_RESOLVE_CLEAN | A840_CACHE_UCHE_INV,
                                                     false, true);
                                if (st != A840_RT_OK) return st;
                            }
                            ib_pkt[0] = (uint32_t)ib_va;
                            ib_pkt[1] = (uint32_t)(ib_va >> 32);
                            ib_pkt[2] = (uint32_t)enc->draw_cs.used_dwords;
                            reloc_at = cb->cs.used_dwords + 1u;
                            est = a840_cs_emit_pkt7(&cb->cs, A840_CP_INDIRECT_BUFFER, ib_pkt, 3u);
                            if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
                            if (cb->cs.relocs && cb->cs.reloc_count < cb->cs.reloc_capacity) {
                                A840Reloc *r = &cb->cs.relocs[cb->cs.reloc_count++];
                                r->dword_offset = (uint32_t)reloc_at;
                                r->flags = A840_RELOC_READ;
                                r->bo_handle = enc->gmem_draw_ib_bo->bo_handle;
                                r->gpu_va = ib_va;
                            }
                        }
                        est = emit_gmem_nonbinning_tile_store(&cb->cs, &enc->gmem_plan, enc->gmem_bindings);
                        if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
                        replayed_idx++;
                        if (replayed_idx < replayed_tiles) {
                            est = a840_emit_gmem_tile_end(&cb->cs);
                            if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
                        }
                    }
                }
                est = emit_gmem_nonbinning_pass_end(&cb->cs);
                if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
                st = emit_barrier_tx(&cb->cs, A840_CACHE_UCHE_INV, false, true);
                if (st != A840_RT_OK) return st;
            }
            (void)total_tiles;
            __atomic_fetch_add(&cb->device->gmem_multitile_count, 1u, __ATOMIC_RELAXED);
        }
        __atomic_fetch_add(&cb->device->gmem_pass_count, 1u, __ATOMIC_RELAXED);
        enc->ended = true;
        cb->active_encoder = A840_ENCODER_NONE;
        cb->active_encoder_ptr = NULL;
        return A840_RT_OK;
    }

    for (i = 0; i < enc->color_count; ++i) {
        if (enc->color_targets[i] != NULL) {
            flush_mask |= A840_CACHE_CCU_FLUSH_COLOR | A840_RT_CACHE_UCHE_CLEAN |
                          A840_CACHE_CCU_INV_COLOR | A840_CACHE_UCHE_INV;
            break;
        }
    }
    if (enc->depth_target != NULL || enc->stencil_target != NULL) {
        flush_mask |= A840_CACHE_CCU_FLUSH_DEPTH | A840_RT_CACHE_UCHE_CLEAN |
                      A840_RT_CACHE_CCU_INV_DEPTH | A840_CACHE_UCHE_INV;
    }

    {
        uint32_t resolve_count = 0u;
        for (i = 0; i < enc->color_count; ++i) {
            const uint8_t csa = enc->color_store_action[i];
            const bool want_resolve = (csa == A840_RT_STORE_RESOLVE ||
                                       csa == A840_RT_STORE_STORE_AND_RESOLVE ||
                                       csa == A840_RT_STORE_AUTO);
            if (want_resolve &&
                enc->color_targets[i] != NULL &&
                enc->color_resolve_targets[i] != NULL &&
                enc->color_targets[i]->samples > 1u) {
                resolve_count++;
            }
        }
        st = ensure_cb_headroom(enc->cb, 56u + (size_t)resolve_count * 64u, (size_t)resolve_count * 2u);
        if (st != A840_RT_OK) {
            return st;
        }
        if (enc->used_indirect_sds) {
            const uint32_t disable_sds[3] = { UINT32_C(1) << 18, 0u, 0u };
            A840EmitStatus dest = a840_cs_emit_pkt7(&enc->cb->cs, A840_CP_SET_DRAW_STATE, disable_sds, 3u);
            if (dest != A840_EMIT_OK) {
                return a840_rt_status_from_emit(dest);
            }
        }
        st = emit_barrier_tx(&enc->cb->cs, flush_mask, true, true);
        if (st != A840_RT_OK) {
            return st;
        }
        if (resolve_count > 0u) {
            for (i = 0; i < enc->color_count; ++i) {
                const uint8_t csa = enc->color_store_action[i];
                const bool want_resolve = (csa == A840_RT_STORE_RESOLVE ||
                                           csa == A840_RT_STORE_STORE_AND_RESOLVE ||
                                           csa == A840_RT_STORE_AUTO);
                A840RtTexture *src = enc->color_targets[i];
                A840RtTexture *dst = enc->color_resolve_targets[i];
                if (want_resolve && src != NULL && dst != NULL && src->samples > 1u) {
                    st = emit_sysmem_msaa_resolve_2d(&enc->cb->cs, src, dst);
                    if (st != A840_RT_OK) {
                        return st;
                    }
                }
            }
            st = emit_barrier_tx(&enc->cb->cs,
                                 A840_RT_CACHE_CCU_RESOLVE_CLEAN | A840_CACHE_CCU_FLUSH_COLOR |
                                 A840_RT_CACHE_UCHE_CLEAN | A840_CACHE_CCU_INV_COLOR |
                                 A840_CACHE_UCHE_INV,
                                 true, true);
            if (st != A840_RT_OK) {
                return st;
            }
        }
    }

    __atomic_fetch_add(&enc->cb->device->sysmem_pass_count, 1u, __ATOMIC_RELAXED);
    enc->ended = true;
    enc->cb->active_encoder = A840_ENCODER_NONE;
    enc->cb->active_encoder_ptr = NULL;
    return A840_RT_OK;
}

void a840_rt_render_destroy(A840RtRenderEncoder *enc)
{
    if (!enc) {
        return;
    }
    if (!enc->ended && enc->cb && enc->cb->active_encoder_ptr == enc) {
        enc->cb->active_encoder = A840_ENCODER_NONE;
        enc->cb->active_encoder_ptr = NULL;
    }
    if (enc->gmem_draw_ib_bo) {
        a840_rt_buffer_release(enc->gmem_draw_ib_bo);
        enc->gmem_draw_ib_bo = NULL;
    }
    free(enc);
}

bool a840_rt_render_is_gmem(const A840RtRenderEncoder *enc)
{
    return enc ? enc->using_gmem : false;
}

bool a840_rt_render_is_gmem_multitile(const A840RtRenderEncoder *enc)
{
    return enc ? (enc->using_gmem && enc->gmem_multitile) : false;
}

bool a840_rt_render_has_ib2_headroom(const A840RtRenderEncoder *enc)
{
    if (!enc || !enc->using_gmem || !enc->gmem_multitile) {
        return true;
    }
    return enc->draw_cs.capacity_dwords > 0u &&
           (enc->draw_cs.used_dwords * 4u) < (enc->draw_cs.capacity_dwords * 3u);
}

bool a840_rt_render_get_gmem_plan_dims(const A840RtRenderEncoder *enc,
                                       uint32_t *out_tile_w,
                                       uint32_t *out_tile_h,
                                       uint32_t *out_tiles_x,
                                       uint32_t *out_tiles_y)
{
    if (!enc || !enc->using_gmem) return false;
    if (out_tile_w) *out_tile_w = enc->gmem_plan.tile_w;
    if (out_tile_h) *out_tile_h = enc->gmem_plan.tile_h;
    if (out_tiles_x) *out_tiles_x = enc->gmem_plan.tiles_x;
    if (out_tiles_y) *out_tiles_y = enc->gmem_plan.tiles_y;
    return true;
}

bool a840_rt_render_get_gmem_color_slice(const A840RtRenderEncoder *enc,
                                         uint32_t slot,
                                         uint32_t *out_offset,
                                         uint32_t *out_pitch)
{
    if (!enc || !enc->using_gmem || slot >= A840_GMEM_COLORS) return false;
    if (enc->gmem_plan.pass.attachments[slot].cpp == 0u) return false;
    if (out_offset) *out_offset = enc->gmem_plan.planes[slot].offset;
    if (out_pitch) *out_pitch = enc->gmem_plan.planes[slot].pitch;
    return true;
}

void a840_rt_render_note_gmem_fbfetch(A840RtRenderEncoder *enc)
{
    if (enc && enc->using_gmem) {
        enc->gmem_has_fbfetch = true;
    }
}

bool a840_rt_render_consume_gmem_blit_clean(A840RtRenderEncoder *enc)
{
    if (!enc || !enc->using_gmem || enc->gmem_multitile || !enc->gmem_need_blit_clean) {
        return false;
    }
    enc->gmem_need_blit_clean = false;
    return true;
}

A840RtStatus a840_rt_render_gmem_flush_to_sysmem(A840RtRenderEncoder *enc)
{
    A840RtStatus st = check_render_active(enc);
    A840EmitStatus est;
    const uint32_t gmem_render_marker = UINT32_C(0x84); /* RM6_BIN_RENDER_START | USES_GMEM */
    if (st != A840_RT_OK) return st;
    if (!enc->using_gmem || enc->gmem_multitile) return A840_RT_OK;
    st = ensure_cb_headroom(enc->cb, 384u, 20u);
    if (st != A840_RT_OK) return st;
    est = emit_gmem_nonbinning_tile_store(&enc->cb->cs, &enc->gmem_plan, enc->gmem_bindings);
    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    st = emit_barrier_tx(&enc->cb->cs,
                         A840_RT_CACHE_CCU_RESOLVE_CLEAN | A840_CACHE_UCHE_INV,
                         false, true);
    if (st != A840_RT_OK) return st;
    est = a840_cs_emit_pkt7(&enc->cb->cs, A840_CP_SET_MARKER, &gmem_render_marker, 1u);
    return a840_rt_status_from_emit(est);
}
