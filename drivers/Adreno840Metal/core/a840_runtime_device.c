/* SPDX-License-Identifier: MIT */
#if !defined(_XOPEN_SOURCE) && !defined(__APPLE__)
#define _XOPEN_SOURCE 700
#endif
#include "a840_runtime_device.h"

#include <stdlib.h>
#include <string.h>

static uint64_t g_next_device_id = 0u;

static void rt_dev_lock(A840RtDevice *dev)
{
    if (dev && dev->lock_init) {
        (void)pthread_mutex_lock(&dev->lock);
    }
}

static void rt_dev_unlock(A840RtDevice *dev)
{
    if (dev && dev->lock_init) {
        (void)pthread_mutex_unlock(&dev->lock);
    }
}

void a840_rt_device_lock(A840RtDevice *device)
{
    rt_dev_lock(device);
}

void a840_rt_device_unlock(A840RtDevice *device)
{
    rt_dev_unlock(device);
}

void a840_rt_device_bo_cache_stats(const A840RtDevice *device,
                                   uint64_t *hits,
                                   uint64_t *misses,
                                   uint64_t *evictions,
                                   uint64_t *cached_bytes)
{
    if (hits) *hits = device ? device->bo_cache_hits : 0u;
    if (misses) *misses = device ? device->bo_cache_misses : 0u;
    if (evictions) *evictions = device ? device->bo_cache_evictions : 0u;
    if (cached_bytes) *cached_bytes = device ? device->bo_cache_bytes : 0u;
}

/* Exact Mesa fdl6_format_swiz() + util_format_compose_swizzles() (fd6_view.cc:98-135):
 * Formats without an alpha channel force A -> ONE (while A8Unorm keeps {R,G,B,A} because
 * hardware FMT6_A8_UNORM already delivers (0,0,0,A)). Custom view swizzles compose over this. */
static bool mtl_format_lacks_alpha(uint32_t mtl_pixel_format)
{
    switch (mtl_pixel_format) {
    case 10u:  /* R8Unorm */
    case 11u:  /* R8Unorm_sRGB */
    case 12u:  /* R8Snorm */
    case 13u:  /* R8Uint */
    case 14u:  /* R8Sint */
    case 20u:  /* R16Unorm */
    case 22u:  /* R16Snorm */
    case 23u:  /* R16Uint */
    case 24u:  /* R16Sint */
    case 25u:  /* R16Float */
    case 30u:  /* RG8Unorm */
    case 31u:  /* RG8Unorm_sRGB */
    case 32u:  /* RG8Snorm */
    case 33u:  /* RG8Uint */
    case 34u:  /* RG8Sint */
    case 40u:  /* B5G6R5Unorm */
    case 53u:  /* R32Uint */
    case 54u:  /* R32Sint */
    case 55u:  /* R32Float */
    case 60u:  /* RG16Unorm */
    case 62u:  /* RG16Snorm */
    case 63u:  /* RG16Uint */
    case 64u:  /* RG16Sint */
    case 65u:  /* RG16Float */
    case 92u:  /* RG11B10Float */
    case 93u:  /* RGB9E5Float */
    case 103u: /* RG32Uint */
    case 104u: /* RG32Sint */
    case 105u: /* RG32Float */
    case 140u: /* BC4_RUnorm */
    case 141u: /* BC4_RSnorm */
    case 142u: /* BC5_RGUnorm */
    case 143u: /* BC5_RGSnorm */
    case 150u: /* BC6H_RGBFloat */
    case 151u: /* BC6H_RGBUfloat */
    case 170u: /* EAC_R11Unorm */
    case 172u: /* EAC_R11Snorm */
    case 174u: /* EAC_RG11Unorm */
    case 176u: /* EAC_RG11Snorm */
    case 180u: /* ETC2_RGB8 */
    case 181u: /* ETC2_RGB8_sRGB */
    case 250u: /* Depth16Unorm */
    case 252u: /* Depth32Float */
    case 253u: /* Stencil8 */
    case 255u: /* Depth24Unorm_Stencil8 */
    case 260u: /* Depth32Float_Stencil8 */
    case 261u: /* X32_Stencil8 */
    case 262u: /* X24_Stencil8 */
        return true;
    default:
        return false;
    }
}

static void compose_swizzle_pair(const uint32_t base_swiz[4],
                                 const uint32_t top_swiz[4],
                                 uint32_t out_swiz[4])
{
    uint32_t tmp[4];
    uint32_t i;
    for (i = 0u; i < 4u; ++i) {
        tmp[i] = (top_swiz[i] <= A840_SWIZZLE_A) ? base_swiz[top_swiz[i]] : top_swiz[i];
    }
    for (i = 0u; i < 4u; ++i) {
        out_swiz[i] = tmp[i];
    }
}

static void resolve_composed_tex_swizzle(uint32_t mtl_pixel_format,
                                         bool custom_swizzle,
                                         const uint32_t api_swiz[4],
                                         uint32_t out_view_swiz[4],
                                         uint32_t out_hw_swiz[4])
{
    uint32_t fmt_swiz[4] = {A840_SWIZZLE_R, A840_SWIZZLE_G, A840_SWIZZLE_B, A840_SWIZZLE_A};
    uint32_t view_swiz[4] = {A840_SWIZZLE_R, A840_SWIZZLE_G, A840_SWIZZLE_B, A840_SWIZZLE_A};
    uint32_t i;

    if (mtl_format_lacks_alpha(mtl_pixel_format)) {
        fmt_swiz[3] = A840_SWIZZLE_ONE;
    }
    if (custom_swizzle && api_swiz != NULL) {
        for (i = 0u; i < 4u; ++i) {
            view_swiz[i] = api_swiz[i];
        }
    }
    if (out_view_swiz != NULL) {
        for (i = 0u; i < 4u; ++i) {
            out_view_swiz[i] = view_swiz[i];
        }
    }
    compose_swizzle_pair(fmt_swiz, view_swiz, out_hw_swiz);
}

static uint64_t va_limit_48(void)
{
    return UINT64_C(1) << A840_RT_VA_BITS;
}

static bool is_power_of_two_u64(uint64_t v)
{
    return v != 0u && (v & (v - 1u)) == 0u;
}

static uint32_t log2_floor_u64(uint64_t v)
{
    uint32_t r = 0u;
    while (v > 1u) {
        v >>= 1u;
        r++;
    }
    return r;
}

static bool align_up_u64(uint64_t val, uint64_t align, uint64_t *out)
{
    uint64_t rem;
    if (!align || !is_power_of_two_u64(align)) {
        return false;
    }
    rem = val & (align - 1u);
    if (rem == 0u) {
        *out = val;
        return true;
    }
    if (val > UINT64_MAX - (align - rem)) {
        return false;
    }
    *out = val + (align - rem);
    return true;
}

A840RtStatus a840_rt_status_from_emit(A840EmitStatus st)
{
    switch (st) {
    case A840_EMIT_OK:
        return A840_RT_OK;
    case A840_EMIT_INVALID_ARG:
    case A840_EMIT_ALIAS:
        return A840_RT_INVALID_ARG;
    case A840_EMIT_CAPACITY:
        return A840_RT_CAPACITY;
    case A840_EMIT_RANGE_ERROR:
        return A840_RT_RANGE_ERROR;
    case A840_EMIT_ALIGNMENT:
        return A840_RT_ALIGNMENT;
    case A840_EMIT_UNSUPPORTED:
        return A840_RT_UNSUPPORTED;
    default:
        return A840_RT_EMIT_ERROR;
    }
}

/* ---------- Deterministic 48-bit GPU VA Interval Allocator ---------- */

static A840RtStatus ensure_range_cap(A840VaRange **arr, size_t *cap, size_t needed)
{
    size_t new_cap;
    A840VaRange *grown;

    if (needed <= *cap) {
        return A840_RT_OK;
    }
    new_cap = *cap ? *cap : 16u;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2u) {
            new_cap = needed;
            break;
        }
        new_cap *= 2u;
    }
    if (new_cap > SIZE_MAX / sizeof(A840VaRange)) {
        return A840_RT_OOM;
    }
    grown = (A840VaRange *)realloc(*arr, new_cap * sizeof(A840VaRange));
    if (!grown) {
        return A840_RT_OOM;
    }
    *arr = grown;
    *cap = new_cap;
    return A840_RT_OK;
}

A840RtStatus a840_va_allocator_init(A840VaAllocator *alloc, uint64_t base, uint64_t size)
{
    A840RtStatus st;

    if (!alloc) {
        return A840_RT_INVALID_ARG;
    }
    memset(alloc, 0, sizeof(*alloc));

    if (!base || !size ||
        (base % A840_RT_PAGE_BYTES) != 0u ||
        (size % A840_RT_PAGE_BYTES) != 0u) {
        return A840_RT_ALIGNMENT;
    }
    if (base >= va_limit_48() || size > va_limit_48() - base) {
        return A840_RT_RANGE_ERROR;
    }

    st = ensure_range_cap(&alloc->free_ranges, &alloc->free_cap, 16u);
    if (st != A840_RT_OK) {
        return st;
    }
    st = ensure_range_cap(&alloc->alloc_ranges, &alloc->alloc_cap, 16u);
    if (st != A840_RT_OK) {
        free(alloc->free_ranges);
        memset(alloc, 0, sizeof(*alloc));
        return st;
    }

    alloc->base = base;
    alloc->total_size = size;
    alloc->free_ranges[0].start = base;
    alloc->free_ranges[0].size = size;
    alloc->free_count = 1u;
    return A840_RT_OK;
}

void a840_va_allocator_destroy(A840VaAllocator *alloc)
{
    if (!alloc) {
        return;
    }
    free(alloc->free_ranges);
    free(alloc->alloc_ranges);
    memset(alloc, 0, sizeof(*alloc));
}

A840RtStatus a840_va_allocator_alloc(A840VaAllocator *alloc,
                                     uint64_t size,
                                     uint64_t alignment,
                                     uint64_t *out_va)
{
    uint64_t aligned_size;
    size_t i;

    if (!alloc || !out_va || !size || !alloc->total_size) {
        return A840_RT_INVALID_ARG;
    }
    if (alignment == 0u) {
        alignment = A840_RT_PAGE_BYTES;
    }
    if (!is_power_of_two_u64(alignment) || alignment < A840_RT_PAGE_BYTES) {
        return A840_RT_ALIGNMENT;
    }
    if (!align_up_u64(size, A840_RT_PAGE_BYTES, &aligned_size) ||
        aligned_size > alloc->total_size) {
        return A840_RT_RANGE_ERROR;
    }

    for (i = 0; i < alloc->free_count; ++i) {
        uint64_t seg_start = alloc->free_ranges[i].start;
        uint64_t seg_size = alloc->free_ranges[i].size;
        uint64_t seg_end = seg_start + seg_size;
        uint64_t cand = 0u;
        uint64_t cand_end;
        bool has_prefix;
        bool has_suffix;
        A840RtStatus st;

        if (!align_up_u64(seg_start, alignment, &cand)) {
            continue;
        }
        if (cand >= seg_end || cand >= va_limit_48()) {
            continue;
        }
        if (aligned_size > seg_end - cand || aligned_size > va_limit_48() - cand) {
            continue;
        }
        cand_end = cand + aligned_size;
        has_prefix = cand > seg_start;
        has_suffix = cand_end < seg_end;

        /* Pre-grow both arrays so failure leaves state untouched. */
        if (has_prefix && has_suffix) {
            st = ensure_range_cap(&alloc->free_ranges, &alloc->free_cap, alloc->free_count + 1u);
            if (st != A840_RT_OK) {
                return st;
            }
        }
        st = ensure_range_cap(&alloc->alloc_ranges, &alloc->alloc_cap, alloc->alloc_count + 1u);
        if (st != A840_RT_OK) {
            return st;
        }

        if (!has_prefix && !has_suffix) {
            if (i + 1u < alloc->free_count) {
                memmove(&alloc->free_ranges[i], &alloc->free_ranges[i + 1u],
                        (alloc->free_count - i - 1u) * sizeof(A840VaRange));
            }
            alloc->free_count--;
        } else if (has_prefix && !has_suffix) {
            alloc->free_ranges[i].size = cand - seg_start;
        } else if (!has_prefix && has_suffix) {
            alloc->free_ranges[i].start = cand_end;
            alloc->free_ranges[i].size = seg_end - cand_end;
        } else {
            if (i + 1u < alloc->free_count) {
                memmove(&alloc->free_ranges[i + 2u], &alloc->free_ranges[i + 1u],
                        (alloc->free_count - i - 1u) * sizeof(A840VaRange));
            }
            alloc->free_ranges[i].start = seg_start;
            alloc->free_ranges[i].size = cand - seg_start;
            alloc->free_ranges[i + 1u].start = cand_end;
            alloc->free_ranges[i + 1u].size = seg_end - cand_end;
            alloc->free_count++;
        }

        alloc->alloc_ranges[alloc->alloc_count].start = cand;
        alloc->alloc_ranges[alloc->alloc_count].size = aligned_size;
        alloc->alloc_count++;
        alloc->used_bytes += aligned_size;

        *out_va = cand;
        return A840_RT_OK;
    }

    return A840_RT_RANGE_ERROR;
}

A840RtStatus a840_va_allocator_free(A840VaAllocator *alloc, uint64_t va, uint64_t size)
{
    uint64_t aligned_size;
    size_t idx = SIZE_MAX;
    size_t pos;
    size_t i;
    A840RtStatus st;

    if (!alloc || !va || !size) {
        return A840_RT_INVALID_ARG;
    }
    if (!align_up_u64(size, A840_RT_PAGE_BYTES, &aligned_size)) {
        return A840_RT_RANGE_ERROR;
    }

    for (i = 0; i < alloc->alloc_count; ++i) {
        if (alloc->alloc_ranges[i].start == va &&
            alloc->alloc_ranges[i].size == aligned_size) {
            idx = i;
            break;
        }
    }
    if (idx == SIZE_MAX) {
        return A840_RT_INVALID_ARG;
    }

    st = ensure_range_cap(&alloc->free_ranges, &alloc->free_cap, alloc->free_count + 1u);
    if (st != A840_RT_OK) {
        return st;
    }

    /* Remove from alloc list. */
    if (idx + 1u < alloc->alloc_count) {
        memmove(&alloc->alloc_ranges[idx], &alloc->alloc_ranges[idx + 1u],
                (alloc->alloc_count - idx - 1u) * sizeof(A840VaRange));
    }
    alloc->alloc_count--;
    alloc->used_bytes -= aligned_size;

    /* Insert into sorted free list. */
    pos = 0u;
    while (pos < alloc->free_count && alloc->free_ranges[pos].start < va) {
        pos++;
    }
    if (pos < alloc->free_count) {
        memmove(&alloc->free_ranges[pos + 1u], &alloc->free_ranges[pos],
                (alloc->free_count - pos) * sizeof(A840VaRange));
    }
    alloc->free_ranges[pos].start = va;
    alloc->free_ranges[pos].size = aligned_size;
    alloc->free_count++;

    /* Coalesce with next neighbor. */
    if (pos + 1u < alloc->free_count &&
        alloc->free_ranges[pos].start + alloc->free_ranges[pos].size ==
            alloc->free_ranges[pos + 1u].start) {
        alloc->free_ranges[pos].size += alloc->free_ranges[pos + 1u].size;
        if (pos + 2u < alloc->free_count) {
            memmove(&alloc->free_ranges[pos + 1u], &alloc->free_ranges[pos + 2u],
                    (alloc->free_count - pos - 2u) * sizeof(A840VaRange));
        }
        alloc->free_count--;
    }
    /* Coalesce with previous neighbor. */
    if (pos > 0u &&
        alloc->free_ranges[pos - 1u].start + alloc->free_ranges[pos - 1u].size ==
            alloc->free_ranges[pos].start) {
        alloc->free_ranges[pos - 1u].size += alloc->free_ranges[pos].size;
        if (pos + 1u < alloc->free_count) {
            memmove(&alloc->free_ranges[pos], &alloc->free_ranges[pos + 1u],
                    (alloc->free_count - pos - 1u) * sizeof(A840VaRange));
        }
        alloc->free_count--;
    }

    return A840_RT_OK;
}

uint64_t a840_va_allocator_used_bytes(const A840VaAllocator *alloc)
{
    return alloc ? alloc->used_bytes : 0u;
}

uint64_t a840_va_allocator_free_bytes(const A840VaAllocator *alloc)
{
    return alloc ? (alloc->total_size - alloc->used_bytes) : 0u;
}

size_t a840_va_allocator_free_block_count(const A840VaAllocator *alloc)
{
    return alloc ? alloc->free_count : 0u;
}

/* ---------- Runtime Device ---------- */

static bool transport_valid(const A840BackendTransport *t)
{
    if (!t || !t->ops) {
        return false;
    }
    return t->ops->query_caps && t->ops->bo_alloc && t->ops->bo_map &&
           t->ops->bo_unmap && t->ops->bo_free && t->ops->queue_create &&
           t->ops->queue_destroy && t->ops->queue_submit && t->ops->fence_wait;
}

A840RtStatus a840_rt_device_create(const A840BackendTransport *transport,
                                   uint32_t initial_route_categories,
                                   A840RtDevice **out_device)
{
    A840RtDevice *dev;
    A840TransportStatus tst;
    A840RtStatus st;
    A840BoAllocDesc alloc_desc;
    A840BoMapDesc map_desc;
    A840BoMapReply map_reply;

    if (!out_device) {
        return A840_RT_INVALID_ARG;
    }
    *out_device = NULL;
    if (!transport_valid(transport)) {
        return A840_RT_INVALID_ARG;
    }

    dev = (A840RtDevice *)calloc(1u, sizeof(*dev));
    if (!dev) {
        return A840_RT_OOM;
    }
    {
        pthread_mutexattr_t mattr;
        if (pthread_mutexattr_init(&mattr) == 0) {
            (void)pthread_mutexattr_settype(&mattr, PTHREAD_MUTEX_RECURSIVE);
            if (pthread_mutex_init(&dev->lock, &mattr) == 0) {
                dev->lock_init = true;
            }
            (void)pthread_mutexattr_destroy(&mattr);
        }
    }
    dev->transport = *transport;

    tst = dev->transport.ops->query_caps(dev->transport.ctx, &dev->transport_caps);
    if (tst != A840_TRANSPORT_OK) {
        free(dev);
        return A840_RT_TRANSPORT_ERROR;
    }

    dev->chip_facts = *a840_chip_facts_kaanapali_default();
    if (a840_chip_facts_apply_runtime(&dev->chip_facts,
                                      (uint64_t)dev->transport_caps.chip_id,
                                      dev->transport_caps.gmem_bytes,
                                      dev->transport_caps.highest_bank_bit) != 0) {
        free(dev);
        return A840_RT_UNSUPPORTED;
    }
    if (a840_chip_facts_validate(&dev->chip_facts, NULL, 0u) != 0) {
        free(dev);
        return A840_RT_UNSUPPORTED;
    }

    st = a840_va_allocator_init(&dev->va_alloc,
                                dev->transport_caps.va_start,
                                dev->transport_caps.va_size);
    if (st != A840_RT_OK) {
        free(dev);
        return st;
    }

    a840_router_init(&dev->router, initial_route_categories);

    /* Acquire global 64 KiB read-only zero page (ABI v3 preferred, v2 fallback BO). */
    if ((dev->transport_caps.abi_flags & NativeAdrenoParamsV3SharedZeroPage) != 0u &&
        dev->transport.ops->get_zero_page_v3 != NULL) {
        struct NativeAdrenoAbiZeroPageReplyV3 zp_reply;
        memset(&zp_reply, 0, sizeof(zp_reply));
        tst = dev->transport.ops->get_zero_page_v3(dev->transport.ctx, &zp_reply);
        if (tst != A840_TRANSPORT_OK || !zp_reply.gpu_va ||
            (zp_reply.gpu_va % A840_RT_LARGE_ALIGN_BYTES) != 0u ||
            zp_reply.bytes < A840_RT_LARGE_ALIGN_BYTES) {
            a840_va_allocator_destroy(&dev->va_alloc);
            free(dev);
            return A840_RT_TRANSPORT_ERROR;
        }
        dev->zero_page_va = zp_reply.gpu_va;
        dev->zero_page_bytes = zp_reply.bytes;
        dev->zero_page_owned = false;
    } else {
        st = a840_va_allocator_alloc(&dev->va_alloc, A840_RT_LARGE_ALIGN_BYTES,
                                     A840_RT_LARGE_ALIGN_BYTES, &dev->zero_page_va);
        if (st != A840_RT_OK) {
            a840_va_allocator_destroy(&dev->va_alloc);
            free(dev);
            return st;
        }
        memset(&alloc_desc, 0, sizeof(alloc_desc));
        alloc_desc.bytes = A840_RT_LARGE_ALIGN_BYTES;
        alloc_desc.align_log2 = 16u;
        tst = dev->transport.ops->bo_alloc(dev->transport.ctx, &alloc_desc, &dev->zero_page_bo);
        if (tst != A840_TRANSPORT_OK) {
            a840_va_allocator_free(&dev->va_alloc, dev->zero_page_va, A840_RT_LARGE_ALIGN_BYTES);
            a840_va_allocator_destroy(&dev->va_alloc);
            free(dev);
            return A840_RT_TRANSPORT_ERROR;
        }
        memset(&map_desc, 0, sizeof(map_desc));
        map_desc.handle = dev->zero_page_bo;
        map_desc.gpu_va = dev->zero_page_va;
        map_desc.flags = A840_BO_MAP_GPU;
        map_desc.permissions = A840_BO_PERM_READ;
        map_desc.shareability = A840_BO_SHARE_INNER;
        tst = dev->transport.ops->bo_map(dev->transport.ctx, &map_desc, &map_reply);
        if (tst != A840_TRANSPORT_OK) {
            dev->transport.ops->bo_free(dev->transport.ctx, dev->zero_page_bo);
            a840_va_allocator_free(&dev->va_alloc, dev->zero_page_va, A840_RT_LARGE_ALIGN_BYTES);
            a840_va_allocator_destroy(&dev->va_alloc);
            free(dev);
            return A840_RT_TRANSPORT_ERROR;
        }
        dev->zero_page_bytes = A840_RT_LARGE_ALIGN_BYTES;
        dev->zero_page_owned = true;
    }

    /* Allocate global Border Color BO (64 KiB, 64 KiB aligned, GPU RO + CPU RW). */
    st = a840_va_allocator_alloc(&dev->va_alloc, A840_RT_BORDER_COLOR_BYTES,
                                 A840_RT_LARGE_ALIGN_BYTES, &dev->border_color_va);
    if (st != A840_RT_OK) {
        a840_rt_device_destroy(dev);
        return st;
    }
    memset(&alloc_desc, 0, sizeof(alloc_desc));
    alloc_desc.bytes = A840_RT_BORDER_COLOR_BYTES;
    alloc_desc.align_log2 = 16u;
    tst = dev->transport.ops->bo_alloc(dev->transport.ctx, &alloc_desc, &dev->border_color_bo);
    if (tst != A840_TRANSPORT_OK) {
        a840_va_allocator_free(&dev->va_alloc, dev->border_color_va, A840_RT_BORDER_COLOR_BYTES);
        dev->border_color_va = 0u;
        a840_rt_device_destroy(dev);
        return A840_RT_TRANSPORT_ERROR;
    }
    memset(&map_desc, 0, sizeof(map_desc));
    map_desc.handle = dev->border_color_bo;
    map_desc.gpu_va = dev->border_color_va;
    map_desc.flags = A840_BO_MAP_GPU | A840_BO_MAP_CPU;
    map_desc.permissions = A840_BO_PERM_READ;
    map_desc.writeback = 1u;
    map_desc.shareability = A840_BO_SHARE_INNER;
    tst = dev->transport.ops->bo_map(dev->transport.ctx, &map_desc, &map_reply);
    if (tst != A840_TRANSPORT_OK) {
        dev->transport.ops->bo_free(dev->transport.ctx, dev->border_color_bo);
        dev->border_color_bo = 0u;
        a840_va_allocator_free(&dev->va_alloc, dev->border_color_va, A840_RT_BORDER_COLOR_BYTES);
        dev->border_color_va = 0u;
        a840_rt_device_destroy(dev);
        return A840_RT_TRANSPORT_ERROR;
    }
    dev->border_color_bytes = A840_RT_BORDER_COLOR_BYTES;
    dev->border_color_cpu = map_reply.cpu_ptr;
    dev->border_color_cpu_token = map_reply.cpu_token;
    if (dev->border_color_cpu != NULL) {
        /* Zero the entire 64 KiB border color table and populate Mesa's 6 built-in
         * 128-byte bcolor_entry records (tu_util.h:400-470, tu_device.cc:3076-3080):
         *   0 = FLOAT_TRANSPARENT_BLACK (0,0,0,0)
         *   1 = INT_TRANSPARENT_BLACK   (0,0,0,0)
         *   2 = FLOAT_OPAQUE_BLACK      (0,0,0,1)
         *   3 = INT_OPAQUE_BLACK        (0,0,0,1)
         *   4 = FLOAT_OPAQUE_WHITE      (1,1,1,1)
         *   5 = INT_OPAQUE_WHITE        (1,1,1,1)
         * Uninitialized border_color_bo DRAM corrupts CLAMP_TO_BORDER samples. */
        typedef struct A840BcolorEntry {
            uint32_t fp32[4];
            uint64_t ui16;
            uint64_t si16;
            uint64_t fp16;
            uint16_t rgb565;
            uint16_t rgb5a1;
            uint16_t rgba4;
            uint8_t  pad0[2];
            uint32_t ui8;
            uint32_t si8;
            uint32_t rgb10a2;
            uint32_t z24;
            uint64_t srgb;
            uint8_t  pad1[56];
        } A840BcolorEntry;
        _Static_assert(sizeof(A840BcolorEntry) == 128u, "A840BcolorEntry must be 128 bytes");
        A840BcolorEntry *bc = (A840BcolorEntry *)dev->border_color_cpu;
        memset(dev->border_color_cpu, 0, A840_RT_BORDER_COLOR_BYTES);
        /* Entry 2: FLOAT_OPAQUE_BLACK (0.0, 0.0, 0.0, 1.0) */
        bc[2].fp32[3] = 0x3f800000u;
        bc[2].ui16    = UINT64_C(0xffff000000000000);
        bc[2].si16    = UINT64_C(0x7fff000000000000);
        bc[2].fp16    = UINT64_C(0x3c00000000000000);
        bc[2].rgb5a1  = 0x8000u;
        bc[2].rgba4   = 0xf000u;
        bc[2].ui8     = 0xff000000u;
        bc[2].si8     = 0x7f000000u;
        bc[2].rgb10a2 = 0xc0000000u;
        bc[2].srgb    = UINT64_C(0x3c00000000000000);
        /* Entry 3: INT_OPAQUE_BLACK (0, 0, 0, 1) */
        bc[3].fp32[3] = 1u;
        bc[3].fp16    = UINT64_C(0x0001000000000000);
        /* Entry 4: FLOAT_OPAQUE_WHITE (1.0, 1.0, 1.0, 1.0) */
        bc[4].fp32[0] = 0x3f800000u;
        bc[4].fp32[1] = 0x3f800000u;
        bc[4].fp32[2] = 0x3f800000u;
        bc[4].fp32[3] = 0x3f800000u;
        bc[4].ui16    = UINT64_C(0xffffffffffffffff);
        bc[4].si16    = UINT64_C(0x7fff7fff7fff7fff);
        bc[4].fp16    = UINT64_C(0x3c003c003c003c00);
        bc[4].rgb565  = 0xffffu;
        bc[4].rgb5a1  = 0xffffu;
        bc[4].rgba4   = 0xffffu;
        bc[4].ui8     = 0xffffffffu;
        bc[4].si8     = 0x7f7f7f7fu;
        bc[4].rgb10a2 = 0xffffffffu;
        bc[4].z24     = 0x00ffffffu;
        bc[4].srgb    = UINT64_C(0x3c003c003c003c00);
        /* Entry 5: INT_OPAQUE_WHITE (1, 1, 1, 1) */
        bc[5].fp32[0] = 1u;
        bc[5].fp32[1] = 1u;
        bc[5].fp32[2] = 1u;
        bc[5].fp32[3] = 1u;
        bc[5].fp16    = UINT64_C(0x0001000100010001);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }

    dev->device_id = __atomic_add_fetch(&g_next_device_id, 1u, __ATOMIC_SEQ_CST);
    *out_device = dev;
    return A840_RT_OK;
}

static void bo_cache_free_entry_locked(A840RtDevice *device, size_t idx)
{
    A840BoUnmapDesc unmap;
    if (!device || idx >= device->bo_cache_count) {
        return;
    }
    memset(&unmap, 0, sizeof(unmap));
    unmap.handle = device->bo_cache[idx].bo_handle;
    unmap.flags = A840_BO_UNMAP_GPU | (device->bo_cache[idx].cpu_mapped ? A840_BO_UNMAP_CPU : 0u);
    unmap.cpu_token = device->bo_cache[idx].cpu_token;
    device->transport.ops->bo_unmap(device->transport.ctx, &unmap);
    device->transport.ops->bo_free(device->transport.ctx, device->bo_cache[idx].bo_handle);
    a840_va_allocator_free(&device->va_alloc, device->bo_cache[idx].gpu_va, device->bo_cache[idx].alloc_bytes);
    if (device->bo_cache_bytes >= device->bo_cache[idx].alloc_bytes) {
        device->bo_cache_bytes -= device->bo_cache[idx].alloc_bytes;
    } else {
        device->bo_cache_bytes = 0u;
    }
    device->bo_cache_count--;
    if (idx < device->bo_cache_count) {
        device->bo_cache[idx] = device->bo_cache[device->bo_cache_count];
    }
    memset(&device->bo_cache[device->bo_cache_count], 0, sizeof(device->bo_cache[0]));
}

static bool bo_cache_acquire_locked(A840RtDevice *device,
                                    uint64_t alloc_bytes,
                                    uint64_t align,
                                    bool want_cpu_map,
                                    bool want_writable,
                                    uint64_t *out_handle,
                                    uint64_t *out_va,
                                    uint64_t *out_alloc_bytes,
                                    void **out_cpu_ptr,
                                    uint32_t *out_cpu_token)
{
    size_t best = (size_t)-1;
    uint64_t best_bytes = UINT64_MAX;
    uint64_t max_bytes;
    size_t i;

    if (!device || !device->bo_pool_enabled || device->bo_cache_count == 0u ||
        alloc_bytes == 0u || alloc_bytes > A840_RT_BO_CACHE_MAX_ENTRY_BYTES) {
        if (device && device->bo_pool_enabled && alloc_bytes > 0u &&
            alloc_bytes <= A840_RT_BO_CACHE_MAX_ENTRY_BYTES) {
            device->bo_cache_misses++;
        }
        return false;
    }
    max_bytes = alloc_bytes + (alloc_bytes >> 3u);
    if (max_bytes < alloc_bytes) {
        max_bytes = UINT64_MAX;
    }
    for (i = 0u; i < device->bo_cache_count; ++i) {
        const uint64_t eb = device->bo_cache[i].alloc_bytes;
        if (device->bo_cache[i].cpu_mapped != want_cpu_map ||
            device->bo_cache[i].writable != want_writable) {
            continue;
        }
        if (eb < alloc_bytes || eb > max_bytes) {
            continue;
        }
        if (align > A840_RT_PAGE_BYTES && (device->bo_cache[i].gpu_va % align) != 0u) {
            continue;
        }
        if (eb < best_bytes) {
            best = i;
            best_bytes = eb;
            if (eb == alloc_bytes) {
                break;
            }
        }
    }
    if (best == (size_t)-1) {
        device->bo_cache_misses++;
        return false;
    }
    *out_handle = device->bo_cache[best].bo_handle;
    *out_va = device->bo_cache[best].gpu_va;
    *out_alloc_bytes = device->bo_cache[best].alloc_bytes;
    *out_cpu_ptr = device->bo_cache[best].cpu_ptr;
    *out_cpu_token = device->bo_cache[best].cpu_token;
    if (device->bo_cache_bytes >= device->bo_cache[best].alloc_bytes) {
        device->bo_cache_bytes -= device->bo_cache[best].alloc_bytes;
    } else {
        device->bo_cache_bytes = 0u;
    }
    device->bo_cache_count--;
    if (best < device->bo_cache_count) {
        device->bo_cache[best] = device->bo_cache[device->bo_cache_count];
    }
    memset(&device->bo_cache[device->bo_cache_count], 0, sizeof(device->bo_cache[0]));
    device->bo_cache_hits++;
    return true;
}

static size_t bo_cache_pick_victim_locked(const A840RtDevice *device, bool small_only)
{
    size_t victim = (size_t)-1;
    uint64_t oldest = UINT64_MAX;
    size_t i;
    for (i = 0u; i < device->bo_cache_count; ++i) {
        if (small_only && device->bo_cache[i].alloc_bytes >= A840_RT_BO_CACHE_LARGE_THRESHOLD) {
            continue;
        }
        if (device->bo_cache[i].last_used_seq < oldest) {
            oldest = device->bo_cache[i].last_used_seq;
            victim = i;
        }
    }
    return victim;
}

static bool bo_cache_recycle_locked(A840RtDevice *device,
                                    uint64_t bo_handle,
                                    uint64_t gpu_va,
                                    uint64_t alloc_bytes,
                                    uint64_t alignment,
                                    void *cpu_ptr,
                                    uint32_t cpu_token,
                                    bool cpu_mapped,
                                    bool writable)
{
    size_t idx;
    bool is_small;
    if (!device || !device->bo_pool_enabled || bo_handle == 0u || gpu_va == 0u ||
        alloc_bytes < A840_RT_PAGE_BYTES || alloc_bytes > A840_RT_BO_CACHE_MAX_ENTRY_BYTES) {
        return false;
    }
    is_small = (alloc_bytes < A840_RT_BO_CACHE_LARGE_THRESHOLD);
    if (is_small) {
        /* Small textures (<4 MiB) may ONLY evict older small BOs; never kick out
         * 12-25 MiB full-screen framebuffers (fixes sys024 255M->17M pool wipe). */
        for (;;) {
            size_t small_slots = 0u;
            uint64_t small_bytes = 0u;
            size_t i;
            for (i = 0u; i < device->bo_cache_count; ++i) {
                if (device->bo_cache[i].alloc_bytes < A840_RT_BO_CACHE_LARGE_THRESHOLD) {
                    small_slots++;
                    small_bytes += device->bo_cache[i].alloc_bytes;
                }
            }
            if (device->bo_cache_count < A840_RT_BO_CACHE_MAX &&
                small_slots < A840_RT_BO_CACHE_SMALL_MAX_SLOTS &&
                small_bytes + alloc_bytes <= A840_RT_BO_CACHE_SMALL_MAX_BYTES &&
                device->bo_cache_bytes + alloc_bytes <= A840_RT_BO_CACHE_MAX_BYTES) {
                break;
            }
            {
                const size_t victim = bo_cache_pick_victim_locked(device, true);
                if (victim == (size_t)-1) {
                    return false;
                }
                bo_cache_free_entry_locked(device, victim);
                device->bo_cache_evictions++;
            }
        }
    } else {
        while (device->bo_cache_count >= A840_RT_BO_CACHE_MAX ||
               (device->bo_cache_count > 0u &&
                device->bo_cache_bytes + alloc_bytes > A840_RT_BO_CACHE_MAX_BYTES)) {
            size_t victim = bo_cache_pick_victim_locked(device, true);
            if (victim == (size_t)-1) {
                victim = bo_cache_pick_victim_locked(device, false);
            }
            if (victim == (size_t)-1) {
                break;
            }
            bo_cache_free_entry_locked(device, victim);
            device->bo_cache_evictions++;
        }
    }
    if (device->bo_cache_count >= A840_RT_BO_CACHE_MAX ||
        device->bo_cache_bytes + alloc_bytes > A840_RT_BO_CACHE_MAX_BYTES) {
        return false;
    }
    idx = device->bo_cache_count++;
    device->bo_cache[idx].bo_handle = bo_handle;
    device->bo_cache[idx].gpu_va = gpu_va;
    device->bo_cache[idx].alloc_bytes = alloc_bytes;
    device->bo_cache[idx].alignment = alignment ? alignment : A840_RT_PAGE_BYTES;
    device->bo_cache[idx].cpu_ptr = cpu_ptr;
    device->bo_cache[idx].cpu_token = cpu_token;
    device->bo_cache[idx].cpu_mapped = cpu_mapped;
    device->bo_cache[idx].writable = writable;
    device->bo_cache[idx].last_used_seq = ++device->bo_cache_seq;
    device->bo_cache_bytes += alloc_bytes;
    return true;
}

static void drain_bo_pools(A840RtDevice *device)
{
    size_t i;
    bool prev_enabled;
    if (!device) {
        return;
    }
    prev_enabled = device->bo_pool_enabled;
    device->bo_pool_enabled = false;
    for (i = 0u; i < device->ib_pool_count; ++i) {
        a840_rt_buffer_release(device->ib_pool[i]);
        device->ib_pool[i] = NULL;
    }
    device->ib_pool_count = 0u;
    for (i = 0u; i < device->slab_pool_count; ++i) {
        a840_rt_buffer_release(device->slab_pool[i]);
        device->slab_pool[i] = NULL;
    }
    device->slab_pool_count = 0u;
    while (device->bo_cache_count > 0u) {
        bo_cache_free_entry_locked(device, device->bo_cache_count - 1u);
    }
    device->bo_cache_bytes = 0u;
    device->bo_pool_enabled = prev_enabled;
}

void a840_rt_device_drain_bo_cache(A840RtDevice *device)
{
    if (!device) {
        return;
    }
    rt_dev_lock(device);
    while (device->bo_cache_count > 0u) {
        bo_cache_free_entry_locked(device, device->bo_cache_count - 1u);
    }
    device->bo_cache_bytes = 0u;
    rt_dev_unlock(device);
}

void a840_rt_device_trim_bo_cache(A840RtDevice *device, uint64_t target_max_bytes)
{
    if (!device) {
        return;
    }
    rt_dev_lock(device);
    while (device->bo_cache_count > 0u && device->bo_cache_bytes > target_max_bytes) {
        size_t victim = bo_cache_pick_victim_locked(device, true);
        if (victim == (size_t)-1) {
            victim = bo_cache_pick_victim_locked(device, false);
        }
        if (victim == (size_t)-1) {
            break;
        }
        bo_cache_free_entry_locked(device, victim);
    }
    rt_dev_unlock(device);
}

void a840_rt_device_gmem_stats(A840RtDevice *device,
                               uint64_t *out_gmem_passes,
                               uint64_t *out_sysmem_passes,
                               uint64_t *out_multitile_passes)
{
    if (!device) {
        if (out_gmem_passes) *out_gmem_passes = 0u;
        if (out_sysmem_passes) *out_sysmem_passes = 0u;
        if (out_multitile_passes) *out_multitile_passes = 0u;
        return;
    }
    if (out_gmem_passes) *out_gmem_passes = __atomic_load_n(&device->gmem_pass_count, __ATOMIC_RELAXED);
    if (out_sysmem_passes) *out_sysmem_passes = __atomic_load_n(&device->sysmem_pass_count, __ATOMIC_RELAXED);
    if (out_multitile_passes) *out_multitile_passes = __atomic_load_n(&device->gmem_multitile_count, __ATOMIC_RELAXED);
}

void a840_rt_device_gmem_clip_stats(A840RtDevice *device,
                                    uint64_t *out_clipped_passes,
                                    uint64_t *out_tiles_skipped)
{
    if (!device) {
        if (out_clipped_passes) *out_clipped_passes = 0u;
        if (out_tiles_skipped) *out_tiles_skipped = 0u;
        return;
    }
    if (out_clipped_passes) *out_clipped_passes = __atomic_load_n(&device->gmem_clipped_pass_count, __ATOMIC_RELAXED);
    if (out_tiles_skipped) *out_tiles_skipped = __atomic_load_n(&device->gmem_tiles_skipped_count, __ATOMIC_RELAXED);
}

void a840_rt_device_set_bo_pool_enabled(A840RtDevice *device, bool enabled)
{
    if (!device) {
        return;
    }
    rt_dev_lock(device);
    device->bo_pool_enabled = enabled;
    if (!enabled) {
        drain_bo_pools(device);
    }
    rt_dev_unlock(device);
}

bool a840_rt_device_bo_pool_enabled(const A840RtDevice *device)
{
    return device ? device->bo_pool_enabled : false;
}

A840RtStatus a840_rt_device_acquire_pooled_bo(A840RtDevice *device,
                                              uint64_t size_bytes,
                                              bool is_slab,
                                              A840RtBuffer **out_buffer)
{
    A840RtBufferDesc desc;
    A840RtStatus st;
    if (!device || !out_buffer || size_bytes == 0u) {
        return A840_RT_INVALID_ARG;
    }
    *out_buffer = NULL;
    rt_dev_lock(device);
    if (device->bo_pool_enabled) {
        if (is_slab && size_bytes == A840_RT_SLAB_BYTES && device->slab_pool_count > 0u) {
            *out_buffer = device->slab_pool[--device->slab_pool_count];
            device->slab_pool[device->slab_pool_count] = NULL;
            rt_dev_unlock(device);
            return A840_RT_OK;
        }
        if (!is_slab && size_bytes == A840_RT_POOLED_IB_BYTES && device->ib_pool_count > 0u) {
            *out_buffer = device->ib_pool[--device->ib_pool_count];
            device->ib_pool[device->ib_pool_count] = NULL;
            rt_dev_unlock(device);
            return A840_RT_OK;
        }
    }
    memset(&desc, 0, sizeof(desc));
    desc.size_bytes = size_bytes;
    desc.alignment = A840_RT_PAGE_BYTES;
    desc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_CPU_VISIBLE | A840_BUF_USAGE_NO_ZERO;
    st = a840_rt_buffer_create(device, &desc, out_buffer);
    rt_dev_unlock(device);
    return st;
}

void a840_rt_device_recycle_pooled_bo(A840RtDevice *device,
                                      A840RtBuffer *buffer,
                                      bool is_slab)
{
    if (!buffer) {
        return;
    }
    if (device) {
        rt_dev_lock(device);
    }
    if (device && device->bo_pool_enabled &&
        buffer->device == device && buffer->device_id == device->device_id &&
        buffer->refcount == 1u && !buffer->imported && !buffer->parent_buffer) {
        if (is_slab && buffer->size_bytes == A840_RT_SLAB_BYTES &&
            device->slab_pool_count < A840_RT_SLAB_POOL_MAX) {
            device->slab_pool[device->slab_pool_count++] = buffer;
            rt_dev_unlock(device);
            return;
        }
        if (!is_slab && buffer->size_bytes == A840_RT_POOLED_IB_BYTES &&
            device->ib_pool_count < A840_RT_IB_POOL_MAX) {
            device->ib_pool[device->ib_pool_count++] = buffer;
            rt_dev_unlock(device);
            return;
        }
    }
    if (device) {
        rt_dev_unlock(device);
    }
    a840_rt_buffer_release(buffer);
}

void a840_rt_device_destroy(A840RtDevice *device)
{
    A840BoUnmapDesc unmap;

    if (!device) {
        return;
    }
    drain_bo_pools(device);
    if (device->border_color_bo) {
        memset(&unmap, 0, sizeof(unmap));
        unmap.handle = device->border_color_bo;
        unmap.flags = A840_BO_UNMAP_GPU |
                      (device->border_color_cpu ? A840_BO_UNMAP_CPU : 0u);
        unmap.cpu_token = device->border_color_cpu_token;
        device->transport.ops->bo_unmap(device->transport.ctx, &unmap);
        device->transport.ops->bo_free(device->transport.ctx, device->border_color_bo);
        if (device->border_color_va) {
            a840_va_allocator_free(&device->va_alloc, device->border_color_va,
                                   A840_RT_BORDER_COLOR_BYTES);
        }
    }
    if (device->zero_page_owned && device->zero_page_bo) {
        memset(&unmap, 0, sizeof(unmap));
        unmap.handle = device->zero_page_bo;
        unmap.flags = A840_BO_UNMAP_GPU;
        device->transport.ops->bo_unmap(device->transport.ctx, &unmap);
        device->transport.ops->bo_free(device->transport.ctx, device->zero_page_bo);
        if (device->zero_page_va) {
            a840_va_allocator_free(&device->va_alloc, device->zero_page_va,
                                   A840_RT_LARGE_ALIGN_BYTES);
        }
    }
    a840_va_allocator_destroy(&device->va_alloc);
    if (device->lock_init) {
        (void)pthread_mutex_destroy(&device->lock);
        device->lock_init = false;
    }
    free(device);
}

const A840ChipFacts *a840_rt_device_chip_facts(const A840RtDevice *device)
{
    return device ? &device->chip_facts : NULL;
}

const A840TransportCaps *a840_rt_device_caps(const A840RtDevice *device)
{
    return device ? &device->transport_caps : NULL;
}

A840DualPathRouter *a840_rt_device_router(A840RtDevice *device)
{
    return device ? &device->router : NULL;
}

uint64_t a840_rt_device_zero_page_va(const A840RtDevice *device)
{
    return device ? device->zero_page_va : 0u;
}

uint64_t a840_rt_device_border_color_va(const A840RtDevice *device)
{
    return device ? device->border_color_va : 0u;
}

uint64_t a840_rt_device_border_color_bo(const A840RtDevice *device)
{
    return device ? device->border_color_bo : 0u;
}

bool a840_rt_device_owns_buffer(const A840RtDevice *device, const A840RtBuffer *buffer)
{
    return device != NULL && buffer != NULL &&
           buffer->device == device && buffer->device_id == device->device_id;
}

bool a840_rt_device_owns_texture(const A840RtDevice *device, const A840RtTexture *texture)
{
    return device != NULL && texture != NULL &&
           texture->device == device && texture->device_id == device->device_id;
}

bool a840_rt_device_va_in_range(const A840RtDevice *device, uint64_t gpu_va)
{
    if (!device || gpu_va == 0u || gpu_va >= va_limit_48()) {
        return false;
    }
    if (device->zero_page_va != 0u && gpu_va >= device->zero_page_va &&
        gpu_va < device->zero_page_va + (device->zero_page_bytes ? device->zero_page_bytes : A840_RT_LARGE_ALIGN_BYTES)) {
        return true;
    }
    return gpu_va >= device->va_alloc.base &&
           (gpu_va - device->va_alloc.base) < device->va_alloc.total_size;
}

/* ---------- Runtime Buffer ---------- */

A840RtStatus a840_rt_buffer_create(A840RtDevice *device,
                                   const A840RtBufferDesc *desc,
                                   A840RtBuffer **out_buffer)
{
    uint64_t align;
    uint64_t alloc_bytes;
    uint32_t align_log2;
    uint64_t gpu_va = 0u;
    uint64_t bo_handle = 0u;
    A840RtBuffer *buf;
    A840RtStatus st;
    A840TransportStatus tst;
    A840BoMapDesc map_desc;
    A840BoMapReply map_reply;

    if (!out_buffer) {
        return A840_RT_INVALID_ARG;
    }
    *out_buffer = NULL;
    if (!device || !desc || desc->size_bytes == 0u) {
        return A840_RT_INVALID_ARG;
    }

    align = desc->alignment ? desc->alignment : A840_RT_PAGE_BYTES;
    if (!is_power_of_two_u64(align) || align < A840_RT_PAGE_BYTES) {
        return A840_RT_ALIGNMENT;
    }
    align_log2 = log2_floor_u64(align);
    if (align_log2 > 24u) {
        return A840_RT_RANGE_ERROR;
    }
    if (!align_up_u64(desc->size_bytes, A840_RT_PAGE_BYTES, &alloc_bytes) ||
        alloc_bytes > device->transport_caps.max_bo_bytes) {
        return A840_RT_RANGE_ERROR;
    }
    if (desc->host_import) {
        if (!device->transport.ops->bo_import) {
            return A840_RT_UNSUPPORTED;
        }
        if (!desc->host_ptr || ((uintptr_t)desc->host_ptr % A840_RT_PAGE_BYTES) != 0u) {
            return A840_RT_ALIGNMENT;
        }
    }

    rt_dev_lock(device);
    memset(&map_desc, 0, sizeof(map_desc));
    memset(&map_reply, 0, sizeof(map_reply));
    {
        const bool want_cpu_map = !desc->host_import && ((desc->usage_flags & A840_BUF_USAGE_CPU_VISIBLE) != 0u);
        const bool want_writable = (desc->usage_flags & A840_BUF_USAGE_WRITE) != 0u;
        uint64_t cached_alloc_bytes = alloc_bytes;
        bool from_cache = false;
        map_desc.flags = A840_BO_MAP_GPU | (want_cpu_map ? A840_BO_MAP_CPU : 0u);
        if (!desc->host_import &&
            bo_cache_acquire_locked(device, alloc_bytes, align, want_cpu_map, want_writable,
                                    &bo_handle, &gpu_va, &cached_alloc_bytes,
                                    &map_reply.cpu_ptr, &map_reply.cpu_token)) {
            alloc_bytes = cached_alloc_bytes;
            from_cache = true;
            if (want_cpu_map && map_reply.cpu_ptr &&
                (desc->usage_flags & A840_BUF_USAGE_NO_ZERO) == 0u) {
                memset(map_reply.cpu_ptr, 0, (size_t)desc->size_bytes);
            }
        }
        if (!from_cache) {
            st = a840_va_allocator_alloc(&device->va_alloc, alloc_bytes, align, &gpu_va);
            if (st != A840_RT_OK) {
                rt_dev_unlock(device);
                return st;
            }
            if (desc->host_import) {
                A840BoImportDesc imp;
                imp.host_ptr = desc->host_ptr;
                imp.bytes = alloc_bytes;
                tst = device->transport.ops->bo_import(device->transport.ctx, &imp, &bo_handle);
            } else {
                A840BoAllocDesc alloc;
                memset(&alloc, 0, sizeof(alloc));
                alloc.bytes = alloc_bytes;
                alloc.align_log2 = align_log2;
                tst = device->transport.ops->bo_alloc(device->transport.ctx, &alloc, &bo_handle);
            }
            if (tst != A840_TRANSPORT_OK) {
                a840_va_allocator_free(&device->va_alloc, gpu_va, alloc_bytes);
                rt_dev_unlock(device);
                return (tst == A840_TRANSPORT_UNSUPPORTED) ? A840_RT_UNSUPPORTED : A840_RT_TRANSPORT_ERROR;
            }
            map_desc.handle = bo_handle;
            map_desc.gpu_va = gpu_va;
            map_desc.permissions = A840_BO_PERM_READ | (want_writable ? A840_BO_PERM_WRITE : 0u);
            map_desc.writeback = (device->transport_caps.abi_flags & NativeAdrenoParamsV2OwnedCoherent) ? 1u : 0u;
            map_desc.shareability = A840_BO_SHARE_INNER;

            tst = device->transport.ops->bo_map(device->transport.ctx, &map_desc, &map_reply);
            if (tst != A840_TRANSPORT_OK) {
                device->transport.ops->bo_free(device->transport.ctx, bo_handle);
                a840_va_allocator_free(&device->va_alloc, gpu_va, alloc_bytes);
                rt_dev_unlock(device);
                return A840_RT_TRANSPORT_ERROR;
            }
        }
    }

    buf = (A840RtBuffer *)calloc(1u, sizeof(*buf));
    if (!buf) {
        A840BoUnmapDesc unmap;
        memset(&unmap, 0, sizeof(unmap));
        unmap.handle = bo_handle;
        unmap.flags = A840_BO_UNMAP_GPU |
                      ((map_desc.flags & A840_BO_MAP_CPU) ? A840_BO_UNMAP_CPU : 0u);
        unmap.cpu_token = map_reply.cpu_token;
        device->transport.ops->bo_unmap(device->transport.ctx, &unmap);
        device->transport.ops->bo_free(device->transport.ctx, bo_handle);
        a840_va_allocator_free(&device->va_alloc, gpu_va, alloc_bytes);
        rt_dev_unlock(device);
        return A840_RT_OOM;
    }

    buf->device = device;
    buf->device_id = device->device_id;
    buf->refcount = 1u;
    buf->bo_handle = bo_handle;
    buf->gpu_va = gpu_va;
    buf->size_bytes = desc->size_bytes;
    buf->alloc_bytes = alloc_bytes;
    buf->alignment = align;
    buf->usage_flags = desc->usage_flags;
    buf->imported = desc->host_import;
    if (desc->host_import) {
        buf->cpu_ptr = desc->host_ptr;
        buf->cpu_mapped = false;
    } else {
        buf->cpu_ptr = map_reply.cpu_ptr;
        buf->cpu_token = map_reply.cpu_token;
        buf->cpu_mapped = (map_desc.flags & A840_BO_MAP_CPU) != 0u;
    }

    device->live_buffers++;
    rt_dev_unlock(device);
    *out_buffer = buf;
    return A840_RT_OK;
}

void a840_rt_buffer_retain(A840RtBuffer *buffer)
{
    A840RtDevice *dev;
    if (!buffer) {
        return;
    }
    dev = buffer->device;
    rt_dev_lock(dev);
    if (buffer->refcount > 0u) {
        buffer->refcount++;
    }
    rt_dev_unlock(dev);
}

A840RtStatus a840_rt_buffer_create_subview(A840RtDevice *device,
                                           A840RtBuffer *parent,
                                           uint64_t offset,
                                           uint64_t size_bytes,
                                           A840RtBuffer **out_buffer)
{
    A840RtBuffer *sub;

    if (!out_buffer) {
        return A840_RT_INVALID_ARG;
    }
    *out_buffer = NULL;
    if (!device || !parent || size_bytes == 0u || !a840_rt_device_owns_buffer(device, parent)) {
        return A840_RT_INVALID_ARG;
    }
    if (offset > parent->alloc_bytes || size_bytes > parent->alloc_bytes - offset) {
        return A840_RT_RANGE_ERROR;
    }
    sub = (A840RtBuffer *)calloc(1u, sizeof(*sub));
    if (!sub) {
        return A840_RT_OOM;
    }
    rt_dev_lock(device);
    a840_rt_buffer_retain(parent);
    sub->device = device;
    sub->device_id = device->device_id;
    sub->refcount = 1u;
    sub->bo_handle = parent->bo_handle;
    sub->gpu_va = parent->gpu_va + offset;
    sub->size_bytes = size_bytes;
    sub->alloc_bytes = size_bytes;
    sub->alignment = 64u;
    sub->usage_flags = parent->usage_flags;
    sub->cpu_ptr = parent->cpu_ptr ? (void *)((uint8_t *)parent->cpu_ptr + (size_t)offset) : NULL;
    sub->cpu_token = 0u;
    sub->cpu_mapped = false;
    sub->imported = parent->imported;
    sub->parent_buffer = parent;
    sub->parent_offset = offset;
    device->live_buffers++;
    rt_dev_unlock(device);
    *out_buffer = sub;
    return A840_RT_OK;
}

void a840_rt_buffer_release(A840RtBuffer *buffer)
{
    A840RtDevice *dev;
    A840BoUnmapDesc unmap;

    if (!buffer) {
        return;
    }
    dev = buffer->device;
    rt_dev_lock(dev);
    if (buffer->refcount == 0u) {
        rt_dev_unlock(dev);
        return;
    }
    buffer->refcount--;
    if (buffer->refcount > 0u) {
        rt_dev_unlock(dev);
        return;
    }

    if (buffer->parent_buffer != NULL) {
        a840_rt_buffer_release(buffer->parent_buffer);
    } else if (buffer->imported ||
               !bo_cache_recycle_locked(dev, buffer->bo_handle, buffer->gpu_va,
                                        buffer->alloc_bytes, buffer->alignment,
                                        buffer->cpu_ptr, buffer->cpu_token,
                                        buffer->cpu_mapped,
                                        (buffer->usage_flags & A840_BUF_USAGE_WRITE) != 0u)) {
        memset(&unmap, 0, sizeof(unmap));
        unmap.handle = buffer->bo_handle;
        unmap.flags = A840_BO_UNMAP_GPU | (buffer->cpu_mapped ? A840_BO_UNMAP_CPU : 0u);
        unmap.cpu_token = buffer->cpu_token;
        dev->transport.ops->bo_unmap(dev->transport.ctx, &unmap);
        dev->transport.ops->bo_free(dev->transport.ctx, buffer->bo_handle);
        a840_va_allocator_free(&dev->va_alloc, buffer->gpu_va, buffer->alloc_bytes);
    }
    if (dev->live_buffers > 0u) {
        dev->live_buffers--;
    }
    free(buffer);
    rt_dev_unlock(dev);
}

A840RtStatus a840_rt_buffer_write(A840RtBuffer *buffer,
                                  uint64_t offset,
                                  const void *data,
                                  size_t bytes)
{
    if (!buffer || (!data && bytes > 0u)) {
        return A840_RT_INVALID_ARG;
    }
    if (!buffer->cpu_ptr) {
        return A840_RT_STATE_ERROR;
    }
    if (offset > buffer->size_bytes || (uint64_t)bytes > buffer->size_bytes - offset) {
        return A840_RT_RANGE_ERROR;
    }
    if (bytes > 0u) {
        memcpy((uint8_t *)buffer->cpu_ptr + (size_t)offset, data, bytes);
    }
    return A840_RT_OK;
}

/* ---------- Runtime Texture ---------- */

static uint32_t texture_element_bytes(const A840FormatCaps *caps)
{
    if ((caps->flags & A840_FORMAT_SEPARATE_DEPTH_STENCIL_PLANES) != 0u) {
        /* Separate Z32F plane on Adreno hardware (4 bytes/pixel). */
        return 4u;
    }
    return caps->block_bits / 8u;
}

static A840RtStatus compute_separate_stencil_layout(uint32_t width,
                                                    uint32_t height,
                                                    uint32_t mips,
                                                    uint32_t samples,
                                                    uint32_t total_slices,
                                                    uint32_t *out_pitch_bytes,
                                                    uint64_t *out_slice_stride,
                                                    uint64_t *out_total_bytes)
{
    uint32_t eff_cpp = samples ? samples : 1u;
    uint32_t pitch_align_log2;
    uint32_t row_align;
    uint64_t pitch_align;
    uint64_t min_row;
    uint64_t pitch0 = 0u;
    uint64_t chain_bytes = 0u;
    uint64_t slice_stride = 0u;
    uint32_t lvl;

    /* Mesa fd6_layout.c:79-91 tiled S8 (1 Bpp * samples) alignment rules. */
    if (eff_cpp == 1u) {
        pitch_align_log2 = 7u;
        row_align = 32u;
    } else if (eff_cpp == 2u) {
        pitch_align_log2 = 8u;
        row_align = 16u;
    } else {
        pitch_align_log2 = 6u + log2_floor_u64((uint64_t)eff_cpp);
        row_align = 16u;
    }
    pitch_align = UINT64_C(1) << pitch_align_log2;
    min_row = (uint64_t)width * (uint64_t)eff_cpp;
    if (!align_up_u64(min_row, pitch_align, &pitch0) || pitch0 > UINT32_MAX) {
        return A840_RT_RANGE_ERROR;
    }
    for (lvl = 0u; lvl < mips; ++lvl) {
        uint32_t lh = (height >> lvl) ? (height >> lvl) : 1u;
        uint64_t lpitch_raw = (pitch0 >> lvl) ? (pitch0 >> lvl) : 1u;
        uint64_t lpitch = 0u;
        uint64_t lrows;
        if (!align_up_u64(lpitch_raw, pitch_align, &lpitch) || lpitch > UINT32_MAX) {
            return A840_RT_RANGE_ERROR;
        }
        lrows = ((uint64_t)lh + (uint64_t)row_align - 1u) / (uint64_t)row_align * (uint64_t)row_align;
        if (lrows > UINT64_MAX / lpitch || lpitch * lrows > UINT64_MAX - chain_bytes) {
            return A840_RT_RANGE_ERROR;
        }
        chain_bytes += lpitch * lrows;
    }
    if (!align_up_u64(chain_bytes, A840_RT_PAGE_BYTES, &slice_stride)) {
        return A840_RT_RANGE_ERROR;
    }
    if ((uint64_t)total_slices > UINT64_MAX / slice_stride) {
        return A840_RT_RANGE_ERROR;
    }
    *out_pitch_bytes = (uint32_t)pitch0;
    *out_slice_stride = slice_stride;
    *out_total_bytes = slice_stride * (uint64_t)total_slices;
    return A840_RT_OK;
}

static void compute_tiled_alignment(const A840FormatCaps *caps,
                                    uint32_t samples,
                                    uint32_t *out_pitch_align_log2,
                                    uint32_t *out_row_align)
{
    uint32_t elem_bytes = texture_element_bytes(caps);
    uint32_t eff_cpp = elem_bytes * samples;

    if ((caps->flags & A840_FORMAT_COMPRESSED) != 0u) {
        *out_pitch_align_log2 = 8u;
        *out_row_align = 16u;
        return;
    }

    if (eff_cpp == 1u ||
        (samples == 1u && (caps->flags & A840_FORMAT_R8G8_FAULTY_FAST_CLEAR_QUIRK) != 0u)) {
        *out_pitch_align_log2 = 7u;
        *out_row_align = 32u;
    } else if (eff_cpp == 2u) {
        *out_pitch_align_log2 = 8u;
        *out_row_align = 16u;
    } else {
        *out_pitch_align_log2 = 6u + log2_floor_u64((uint64_t)eff_cpp);
        *out_row_align = 16u;
    }
}

A840RtStatus a840_rt_texture_create(A840RtDevice *device,
                                    const A840RtTextureDesc *desc,
                                    A840RtTexture **out_texture)
{
    const A840FormatCaps *caps;
    uint32_t depth;
    uint32_t layers;
    uint32_t mips;
    uint32_t samples;
    uint32_t max_dim;
    uint32_t max_mips;
    uint32_t blocks_x;
    uint32_t blocks_y;
    uint32_t elem_bytes;
    uint32_t pitch_align_log2;
    uint32_t row_align = 1u;
    uint64_t min_row_bytes;
    uint64_t pitch_bytes;
    uint64_t padded_rows;
    uint64_t slice_stride;
    uint32_t total_slices;
    uint64_t alloc_bytes;
    uint64_t stencil_plane_offset = 0u;
    uint32_t stencil_pitch_bytes = 0u;
    uint64_t stencil_slice_stride = 0u;
    uint64_t gpu_va = 0u;
    uint64_t bo_handle = 0u;
    A840TexDescInput tex_in;
    uint32_t tex_const[A840_TEX_CONST_DWORDS];
    A840EmitStatus est;
    A840TransportStatus tst;
    A840BoAllocDesc alloc_desc;
    A840BoMapDesc map_desc;
    A840BoMapReply map_reply;
    A840RtTexture *tex;
    A840RtStatus st;
    uint32_t i;

    if (!out_texture) {
        return A840_RT_INVALID_ARG;
    }
    *out_texture = NULL;
    if (!device || !desc || desc->width == 0u || desc->height == 0u) {
        return A840_RT_INVALID_ARG;
    }

    caps = a840_format_caps_lookup(desc->mtl_pixel_format);
    if (!caps) {
        return A840_RT_UNSUPPORTED;
    }
    if ((caps->flags & A840_FORMAT_REQUIRES_XR_CODEC) != 0u) {
        return A840_RT_UNSUPPORTED;
    }
    if (desc->tile_mode != A840_TILE_LINEAR && desc->tile_mode != A840_TILE_TILED) {
        return A840_RT_UNSUPPORTED;
    }
    if (desc->tex_type > A840_TEX_3D) {
        return A840_RT_INVALID_ARG;
    }

    mips = desc->mip_levels ? desc->mip_levels : 1u;
    samples = desc->samples ? desc->samples : 1u;
    if (!is_power_of_two_u64((uint64_t)samples) || samples > A840_LIMIT_MAX_SAMPLES) {
        return A840_RT_RANGE_ERROR;
    }
    if (samples > 1u && ((caps->msaa & samples) == 0u ||
                         desc->tex_type != A840_TEX_2D || mips != 1u)) {
        return A840_RT_UNSUPPORTED;
    }

    if (desc->tex_type == A840_TEX_1D) {
        if (desc->height != 1u || desc->width > A840_LIMIT_MAX_TEXTURE_SIZE_1D) {
            return A840_RT_RANGE_ERROR;
        }
        depth = 1u;
        layers = desc->array_layers ? desc->array_layers : 1u;
        if (layers > A840_LIMIT_MAX_ARRAY_LAYERS) {
            return A840_RT_RANGE_ERROR;
        }
        total_slices = layers;
        max_dim = desc->width;
        max_mips = (uint32_t)A840_LIMIT_MAX_MIP_LEVELS_2D;
    } else if (desc->tex_type == A840_TEX_2D) {
        if (desc->width > A840_LIMIT_MAX_TEXTURE_SIZE ||
            desc->height > A840_LIMIT_MAX_TEXTURE_SIZE) {
            return A840_RT_RANGE_ERROR;
        }
        depth = 1u;
        layers = desc->array_layers ? desc->array_layers : 1u;
        if (layers > A840_LIMIT_MAX_ARRAY_LAYERS) {
            return A840_RT_RANGE_ERROR;
        }
        total_slices = layers;
        max_dim = desc->width > desc->height ? desc->width : desc->height;
        max_mips = (uint32_t)A840_LIMIT_MAX_MIP_LEVELS_2D;
    } else if (desc->tex_type == A840_TEX_CUBE) {
        if (desc->width != desc->height || desc->width > A840_LIMIT_MAX_TEXTURE_SIZE_CUBE) {
            return A840_RT_RANGE_ERROR;
        }
        depth = 1u;
        layers = desc->array_layers ? desc->array_layers : 6u;
        if ((layers % 6u) != 0u || layers > A840_LIMIT_MAX_ARRAY_LAYERS) {
            return A840_RT_INVALID_ARG;
        }
        total_slices = layers;
        max_dim = desc->width;
        max_mips = (uint32_t)A840_LIMIT_MAX_MIP_LEVELS_2D;
    } else {
        /* A840_TEX_3D */
        depth = desc->depth ? desc->depth : 1u;
        layers = 1u;
        if (desc->width > A840_LIMIT_MAX_TEXTURE_SIZE_3D ||
            desc->height > A840_LIMIT_MAX_TEXTURE_SIZE_3D ||
            depth > A840_LIMIT_MAX_TEXTURE_SIZE_3D) {
            return A840_RT_RANGE_ERROR;
        }
        total_slices = depth;
        max_dim = desc->width > desc->height ? desc->width : desc->height;
        if (depth > max_dim) {
            max_dim = depth;
        }
        max_mips = (uint32_t)A840_LIMIT_MAX_MIP_LEVELS_3D;
    }

    if (mips > max_mips || mips > log2_floor_u64((uint64_t)max_dim) + 1u) {
        return A840_RT_RANGE_ERROR;
    }

    blocks_x = (desc->width + caps->block_width - 1u) / caps->block_width;
    blocks_y = (desc->height + caps->block_height - 1u) / caps->block_height;
    elem_bytes = texture_element_bytes(caps);
    min_row_bytes = (uint64_t)blocks_x * (uint64_t)elem_bytes * (uint64_t)samples;

    if (desc->tile_mode == A840_TILE_LINEAR) {
        pitch_align_log2 = 6u;
        row_align = 1u;
        /* Pad driver-chosen 2D linear render targets to GMEM 16x4 resolve block alignment
         * (a840_emit_gmem.c surface_state: pitch >= rounded(w,16)*cpp, rows >= rounded(h,4)). */
        if (desc->pitch_bytes == 0u &&
            desc->tex_type == A840_TEX_2D &&
            mips == 1u &&
            samples == 1u &&
            (desc->usage_flags & A840_TEX_USAGE_RENDER_TARGET) != 0u &&
            (caps->flags & (A840_FORMAT_COMPRESSED | A840_FORMAT_DEPTH | A840_FORMAT_STENCIL)) == 0u) {
            uint64_t gmem_min_row = ((uint64_t)(desc->width + 15u) & ~UINT64_C(15)) * (uint64_t)elem_bytes;
            if (gmem_min_row > min_row_bytes) {
                min_row_bytes = gmem_min_row;
            }
            row_align = 4u;
        }
    } else {
        compute_tiled_alignment(caps, samples, &pitch_align_log2, &row_align);
    }

    {
        uint64_t pitch_align = UINT64_C(1) << pitch_align_log2;
        if (desc->pitch_bytes != 0u) {
            if ((uint64_t)desc->pitch_bytes < min_row_bytes) {
                return A840_RT_RANGE_ERROR;
            }
            if ((desc->pitch_bytes % pitch_align) != 0u) {
                return A840_RT_ALIGNMENT;
            }
            pitch_bytes = (uint64_t)desc->pitch_bytes;
        } else {
            if (!align_up_u64(min_row_bytes, pitch_align, &pitch_bytes)) {
                return A840_RT_RANGE_ERROR;
            }
        }
    }
    if (pitch_bytes > UINT32_MAX) {
        return A840_RT_RANGE_ERROR;
    }

    /* Exact Adreno 6xx/7xx/8xx FDL mip chain layout (Mesa fd6_layout.c:253-344). */
    {
        uint64_t chain_bytes = 0u;
        uint64_t pitch_align = UINT64_C(1) << pitch_align_log2;
        uint32_t lvl;
        for (lvl = 0u; lvl < mips; ++lvl) {
            uint32_t lw = (desc->width >> lvl) ? (desc->width >> lvl) : 1u;
            uint32_t lh = (desc->height >> lvl) ? (desc->height >> lvl) : 1u;
            uint32_t lby = (lh + caps->block_height - 1u) / caps->block_height;
            uint64_t lpitch_raw = (pitch_bytes >> lvl) ? (pitch_bytes >> lvl) : 1u;
            uint64_t lpitch = 0u;
            uint64_t lrows;
            (void)lw;
            if (!align_up_u64(lpitch_raw, pitch_align, &lpitch) || lpitch > UINT32_MAX) {
                return A840_RT_RANGE_ERROR;
            }
            if (desc->tile_mode != A840_TILE_LINEAR) {
                lrows = ((uint64_t)lby + (uint64_t)row_align - 1u) /
                        (uint64_t)row_align * (uint64_t)row_align;
            } else {
                lrows = (uint64_t)lby;
                /* sys026 (NativeMetal PR #18): Adreno GMEM CCU_RESOLVE writes 16x4 blocks.
                 * Pad driver-owned linear RT / MSAA backing height to 4 rows while keeping
                 * logical desc->height intact so unaligned linear surfaces stay GMEM-eligible. */
                if ((desc->usage_flags & A840_TEX_USAGE_RENDER_TARGET) != 0u ||
                    samples > 1u ||
                    (mips > 1u && lvl == mips - 1u)) {
                    lrows = (lrows + 3u) & ~UINT64_C(3);
                }
            }
            if (lrows > UINT64_MAX / lpitch || lpitch * lrows > UINT64_MAX - chain_bytes) {
                return A840_RT_RANGE_ERROR;
            }
            chain_bytes += lpitch * lrows;
        }
        padded_rows = ((uint64_t)blocks_y + (uint64_t)row_align - 1u) /
                      (uint64_t)row_align * (uint64_t)row_align;
        if (chain_bytes < pitch_bytes * padded_rows) {
            chain_bytes = pitch_bytes * padded_rows;
        }
        if (!align_up_u64(chain_bytes, A840_RT_PAGE_BYTES, &slice_stride)) {
            return A840_RT_RANGE_ERROR;
        }
    }
    if ((uint64_t)total_slices > UINT64_MAX / slice_stride) {
        return A840_RT_RANGE_ERROR;
    }
    alloc_bytes = slice_stride * (uint64_t)total_slices;
    if ((caps->flags & A840_FORMAT_SEPARATE_DEPTH_STENCIL_PLANES) != 0u) {
        uint64_t stencil_total_bytes = 0u;
        st = compute_separate_stencil_layout(desc->width, desc->height, mips, samples, total_slices,
                                             &stencil_pitch_bytes, &stencil_slice_stride, &stencil_total_bytes);
        if (st != A840_RT_OK) {
            return st;
        }
        if (!align_up_u64(alloc_bytes, A840_RT_PAGE_BYTES, &stencil_plane_offset) ||
            stencil_total_bytes > UINT64_MAX - stencil_plane_offset) {
            return A840_RT_RANGE_ERROR;
        }
        alloc_bytes = stencil_plane_offset + stencil_total_bytes;
    }
    if (alloc_bytes > device->transport_caps.max_bo_bytes) {
        return A840_RT_RANGE_ERROR;
    }

    uint32_t view_swiz[4];
    rt_dev_lock(device);
    memset(&map_desc, 0, sizeof(map_desc));
    memset(&map_reply, 0, sizeof(map_reply));
    {
        const bool want_cpu_map = (desc->usage_flags & A840_TEX_USAGE_CPU_VISIBLE) != 0u;
        /* sys034 (NativeMetal PR #21 ddfac71): never hand back un-zeroed recycled
         * MTLStorageModePrivate texture BOs <= 4 MiB (iconservicesagent/CoreImage/
         * RenderBox intermediates); fresh kernel BOs are zero-filled, while > 4 MiB
         * full-screen Private framebuffers stay pooled for backboardd. */
#if defined(__ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__)
        const bool allow_bo_cache = false; /* sys035-bisect: fresh zero-filled BOs on iOS */
#else
        const bool allow_bo_cache = want_cpu_map || (alloc_bytes > (UINT64_C(4) << 20));
#endif
        uint64_t cached_alloc_bytes = alloc_bytes;
        map_desc.flags = A840_BO_MAP_GPU | (want_cpu_map ? A840_BO_MAP_CPU : 0u);
        if (allow_bo_cache &&
            bo_cache_acquire_locked(device, alloc_bytes, A840_RT_PAGE_BYTES,
                                    want_cpu_map, true,
                                    &bo_handle, &gpu_va, &cached_alloc_bytes,
                                    &map_reply.cpu_ptr, &map_reply.cpu_token)) {
            /* sys029 (NativeMetal PR #21 ddfac71): re-initialize recycled texture BOs
             * like fresh kernel BOs so Load passes / partial uploads never see stale pixels. */
            if (want_cpu_map && map_reply.cpu_ptr) {
                memset(map_reply.cpu_ptr, 0, (size_t)alloc_bytes);
            }
            alloc_bytes = cached_alloc_bytes;
        } else {
            st = a840_va_allocator_alloc(&device->va_alloc, alloc_bytes,
                                         A840_RT_PAGE_BYTES, &gpu_va);
            if (st != A840_RT_OK) {
                rt_dev_unlock(device);
                return st;
            }
            memset(&alloc_desc, 0, sizeof(alloc_desc));
            alloc_desc.bytes = alloc_bytes;
            alloc_desc.align_log2 = 12u;
            tst = device->transport.ops->bo_alloc(device->transport.ctx, &alloc_desc, &bo_handle);
            if (tst != A840_TRANSPORT_OK) {
                a840_va_allocator_free(&device->va_alloc, gpu_va, alloc_bytes);
                rt_dev_unlock(device);
                return A840_RT_TRANSPORT_ERROR;
            }
            map_desc.handle = bo_handle;
            map_desc.gpu_va = gpu_va;
            map_desc.permissions = A840_BO_PERM_READ | A840_BO_PERM_WRITE;
            map_desc.writeback = (device->transport_caps.abi_flags & NativeAdrenoParamsV2OwnedCoherent) ? 1u : 0u;
            map_desc.shareability = A840_BO_SHARE_INNER;

            tst = device->transport.ops->bo_map(device->transport.ctx, &map_desc, &map_reply);
            if (tst != A840_TRANSPORT_OK) {
                device->transport.ops->bo_free(device->transport.ctx, bo_handle);
                a840_va_allocator_free(&device->va_alloc, gpu_va, alloc_bytes);
                rt_dev_unlock(device);
                return A840_RT_TRANSPORT_ERROR;
            }
        }
    }

    /* Encode 64-byte A8XX hardware texture descriptor via kits/Adreno840Emit. */
    memset(&tex_in, 0, sizeof(tex_in));
    tex_in.format_id = (desc->tile_mode == A840_TILE_LINEAR) ? caps->a840_fmt_id : caps->tiled_fmt_id;
    tex_in.swap = (desc->tile_mode == A840_TILE_LINEAR) ? caps->swap : caps->tiled_swap;
    tex_in.type = desc->tex_type;
    tex_in.width = desc->width;
    tex_in.height = desc->height;
    tex_in.depth = total_slices;
    tex_in.mip_levels = mips;
    tex_in.samples = samples;
    tex_in.pitch = (uint32_t)pitch_bytes;
    tex_in.slice_stride = slice_stride;
    tex_in.gpu_va = gpu_va;
    tex_in.tile_mode = desc->tile_mode;
    tex_in.tile_all = (desc->tile_mode != A840_TILE_LINEAR) ? 1u : 0u;
    tex_in.highest_bank_bit = device->chip_facts.highest_bank_bit;
    tex_in.srgb = (caps->flags & A840_FORMAT_SRGB) ? 1u : 0u;
    tex_in.pitch_align_log2 = pitch_align_log2;
    if (desc->tex_type == A840_TEX_3D) {
        tex_in.min_slice_stride = (mips == 1u) ? slice_stride : A840_RT_PAGE_BYTES;
    }
    resolve_composed_tex_swizzle(desc->mtl_pixel_format, desc->custom_swizzle,
                                 desc->swizzle, view_swiz, tex_in.swizzle);

    est = a840_encode_tex_const(&tex_in, tex_const);
    if (est != A840_EMIT_OK) {
        A840BoUnmapDesc unmap;
        memset(&unmap, 0, sizeof(unmap));
        unmap.handle = bo_handle;
        unmap.flags = A840_BO_UNMAP_GPU |
                      ((map_desc.flags & A840_BO_MAP_CPU) ? A840_BO_UNMAP_CPU : 0u);
        unmap.cpu_token = map_reply.cpu_token;
        device->transport.ops->bo_unmap(device->transport.ctx, &unmap);
        device->transport.ops->bo_free(device->transport.ctx, bo_handle);
        a840_va_allocator_free(&device->va_alloc, gpu_va, alloc_bytes);
        rt_dev_unlock(device);
        return a840_rt_status_from_emit(est);
    }

    tex = (A840RtTexture *)calloc(1u, sizeof(*tex));
    if (!tex) {
        A840BoUnmapDesc unmap;
        memset(&unmap, 0, sizeof(unmap));
        unmap.handle = bo_handle;
        unmap.flags = A840_BO_UNMAP_GPU |
                      ((map_desc.flags & A840_BO_MAP_CPU) ? A840_BO_UNMAP_CPU : 0u);
        unmap.cpu_token = map_reply.cpu_token;
        device->transport.ops->bo_unmap(device->transport.ctx, &unmap);
        device->transport.ops->bo_free(device->transport.ctx, bo_handle);
        a840_va_allocator_free(&device->va_alloc, gpu_va, alloc_bytes);
        rt_dev_unlock(device);
        return A840_RT_OOM;
    }

    tex->device = device;
    tex->device_id = device->device_id;
    tex->refcount = 1u;
    tex->bo_handle = bo_handle;
    tex->gpu_va = gpu_va;
    tex->alloc_bytes = alloc_bytes;
    tex->cpu_ptr = map_reply.cpu_ptr;
    tex->cpu_token = map_reply.cpu_token;
    tex->cpu_mapped = (map_desc.flags & A840_BO_MAP_CPU) != 0u;
    tex->mtl_pixel_format = desc->mtl_pixel_format;
    tex->format_caps = caps;
    tex->tex_type = desc->tex_type;
    tex->width = desc->width;
    tex->height = desc->height;
    tex->depth = depth;
    tex->array_layers = layers;
    tex->mip_levels = mips;
    tex->samples = samples;
    tex->tile_mode = desc->tile_mode;
    tex->pitch_bytes = (uint32_t)pitch_bytes;
    tex->pitch_align_log2 = pitch_align_log2;
    tex->slice_stride_bytes = slice_stride;
    tex->stencil_plane_offset = stencil_plane_offset;
    tex->stencil_pitch_bytes = stencil_pitch_bytes;
    tex->stencil_slice_stride_bytes = stencil_slice_stride;
    tex->usage_flags = desc->usage_flags;
    tex->format_id = tex_in.format_id;
    tex->swap = tex_in.swap;
    tex->color_format_id = caps->color_fmt_id;
    tex->color_swap = (desc->tile_mode == A840_TILE_LINEAR) ? caps->color_swap : A840_WZYX;
    tex->srgb = tex_in.srgb != 0u;
    for (i = 0; i < 4u; ++i) {
        tex->swizzle[i] = tex_in.swizzle[i];
    }
    memcpy(tex->tex_const, tex_const, sizeof(tex_const));

    for (i = 0u; i < 4u; ++i) {
        tex->view_swizzle[i] = view_swiz[i];
    }
    device->live_textures++;
    rt_dev_unlock(device);
    *out_texture = tex;
    return A840_RT_OK;
}


A840RtStatus a840_rt_texture_create_on_buffer(A840RtDevice *device,
                                              A840RtBuffer *backing_buffer,
                                              uint64_t backing_offset,
                                              const A840RtTextureDesc *desc,
                                              A840RtTexture **out_texture)
{
    const A840FormatCaps *caps;
    uint32_t blocks_x;
    uint32_t elem_bytes;
    uint32_t depth;
    uint32_t array_layers;
    uint32_t total_slices;
    uint32_t mips;
    uint32_t samples;
    uint32_t pitch_align_log2;
    uint32_t row_align;
    uint64_t pitch_align;
    uint64_t base_align;
    uint64_t min_row_bytes;
    uint64_t pitch_bytes;
    uint64_t chain_bytes;
    uint64_t needed_bytes;
    uint64_t slice_stride;
    uint64_t stencil_plane_offset = 0u;
    uint32_t stencil_pitch_bytes = 0u;
    uint64_t stencil_slice_stride = 0u;
    A840TexDescInput tex_in;
    uint32_t tex_const[A840_TEX_CONST_DWORDS];
    A840EmitStatus est;
    A840RtTexture *tex;
    uint32_t i;

    if (!out_texture) {
        return A840_RT_INVALID_ARG;
    }
    *out_texture = NULL;
    if (!device || !backing_buffer || !desc || !a840_rt_device_owns_buffer(device, backing_buffer)) {
        return A840_RT_INVALID_ARG;
    }
    if (desc->width == 0u || desc->height == 0u ||
        desc->tex_type > A840_TEX_3D ||
        (desc->tile_mode != A840_TILE_LINEAR && desc->tile_mode != A840_TILE_TILED)) {
        return A840_RT_UNSUPPORTED;
    }
    if (desc->width > A840_LIMIT_MAX_TEXTURE_SIZE || desc->height > A840_LIMIT_MAX_TEXTURE_SIZE) {
        return A840_RT_RANGE_ERROR;
    }
    base_align = (desc->tile_mode == A840_TILE_LINEAR) ? 64u : A840_RT_PAGE_BYTES;
    if ((backing_offset % base_align) != 0u) {
        return A840_RT_ALIGNMENT;
    }
    caps = a840_format_caps_lookup(desc->mtl_pixel_format);
    if (!caps || (caps->flags & A840_FORMAT_REQUIRES_XR_CODEC) != 0u) {
        return A840_RT_UNSUPPORTED;
    }
    depth = desc->depth ? desc->depth : 1u;
    array_layers = desc->array_layers ? desc->array_layers : (desc->tex_type == A840_TEX_CUBE ? 6u : 1u);
    total_slices = (desc->tex_type == A840_TEX_3D) ? depth : array_layers;
    mips = desc->mip_levels ? desc->mip_levels : 1u;
    samples = desc->samples ? desc->samples : 1u;
    if (mips > 15u ||
        (samples != 1u && samples != 2u && samples != 4u)) {
        return A840_RT_RANGE_ERROR;
    }

    blocks_x = (desc->width + caps->block_width - 1u) / caps->block_width;
    elem_bytes = texture_element_bytes(caps);
    min_row_bytes = (uint64_t)blocks_x * (uint64_t)elem_bytes * (uint64_t)samples;
    if (desc->tile_mode == A840_TILE_LINEAR) {
        pitch_align_log2 = 6u;
        row_align = 1u;
    } else {
        compute_tiled_alignment(caps, samples, &pitch_align_log2, &row_align);
    }
    pitch_align = UINT64_C(1) << pitch_align_log2;
    if (desc->pitch_bytes != 0u) {
        if ((uint64_t)desc->pitch_bytes < min_row_bytes) {
            return A840_RT_RANGE_ERROR;
        }
        if ((desc->pitch_bytes % pitch_align) != 0u) {
            return A840_RT_ALIGNMENT;
        }
        pitch_bytes = (uint64_t)desc->pitch_bytes;
    } else {
        if (!align_up_u64(min_row_bytes, pitch_align, &pitch_bytes)) {
            return A840_RT_RANGE_ERROR;
        }
    }
    if (pitch_bytes > UINT32_MAX) {
        return A840_RT_RANGE_ERROR;
    }
    chain_bytes = 0u;
    for (i = 0u; i < mips; ++i) {
        uint32_t lh = (desc->height >> i) ? (desc->height >> i) : 1u;
        uint32_t lby = (lh + caps->block_height - 1u) / caps->block_height;
        uint64_t lpitch_raw = (pitch_bytes >> i) ? (pitch_bytes >> i) : 1u;
        uint64_t lpitch = 0u;
        uint64_t lrows;
        if (!align_up_u64(lpitch_raw, pitch_align, &lpitch) || lpitch > UINT32_MAX) {
            return A840_RT_RANGE_ERROR;
        }
        if (desc->tile_mode != A840_TILE_LINEAR) {
            lrows = ((uint64_t)lby + (uint64_t)row_align - 1u) / (uint64_t)row_align * (uint64_t)row_align;
        } else {
            lrows = (uint64_t)lby;
            if (mips > 1u && i == mips - 1u) {
                lrows = (lrows + 3u) & ~UINT64_C(3);
            }
        }
        if (lrows > UINT64_MAX / lpitch || lpitch * lrows > UINT64_MAX - chain_bytes) {
            return A840_RT_RANGE_ERROR;
        }
        chain_bytes += lpitch * lrows;
    }
    if (!align_up_u64(chain_bytes, A840_RT_PAGE_BYTES, &slice_stride)) {
        return A840_RT_RANGE_ERROR;
    }
    if (total_slices > 1u) {
        if ((uint64_t)(total_slices - 1u) > UINT64_MAX / slice_stride ||
            chain_bytes > UINT64_MAX - slice_stride * (uint64_t)(total_slices - 1u)) {
            return A840_RT_RANGE_ERROR;
        }
        needed_bytes = slice_stride * (uint64_t)(total_slices - 1u) + chain_bytes;
    } else {
        needed_bytes = chain_bytes;
    }
    if ((caps->flags & A840_FORMAT_SEPARATE_DEPTH_STENCIL_PLANES) != 0u) {
        uint64_t depth_total = slice_stride * (uint64_t)total_slices;
        uint64_t stencil_total = 0u;
        A840RtStatus sst = compute_separate_stencil_layout(desc->width, desc->height, mips, samples, total_slices,
                                                           &stencil_pitch_bytes, &stencil_slice_stride, &stencil_total);
        if (sst != A840_RT_OK) {
            return sst;
        }
        if (!align_up_u64(depth_total, A840_RT_PAGE_BYTES, &stencil_plane_offset) ||
            stencil_total > UINT64_MAX - stencil_plane_offset) {
            return A840_RT_RANGE_ERROR;
        }
        needed_bytes = stencil_plane_offset + stencil_total;
    }
    if (backing_offset > backing_buffer->alloc_bytes ||
        needed_bytes > backing_buffer->alloc_bytes - backing_offset) {
        return A840_RT_RANGE_ERROR;
    }

    memset(&tex_in, 0, sizeof(tex_in));
    tex_in.format_id = (desc->tile_mode == A840_TILE_LINEAR) ? caps->a840_fmt_id : caps->tiled_fmt_id;
    tex_in.swap = (desc->tile_mode == A840_TILE_LINEAR) ? caps->swap : caps->tiled_swap;
    tex_in.type = desc->tex_type;
    tex_in.width = desc->width;
    tex_in.height = desc->height;
    tex_in.depth = total_slices;
    tex_in.mip_levels = mips;
    tex_in.samples = samples;
    tex_in.pitch = (uint32_t)pitch_bytes;
    tex_in.slice_stride = slice_stride;
    tex_in.gpu_va = backing_buffer->gpu_va + backing_offset;
    uint32_t view_swiz[4];
    tex_in.tile_mode = desc->tile_mode;
    tex_in.tile_all = (desc->tile_mode != A840_TILE_LINEAR) ? 1u : 0u;
    tex_in.highest_bank_bit = device->chip_facts.highest_bank_bit;
    tex_in.srgb = (caps->flags & A840_FORMAT_SRGB) ? 1u : 0u;
    tex_in.pitch_align_log2 = pitch_align_log2;
    if (desc->tex_type == A840_TEX_3D) {
        tex_in.min_slice_stride = (mips == 1u) ? slice_stride : A840_RT_PAGE_BYTES;
    }
    resolve_composed_tex_swizzle(desc->mtl_pixel_format, desc->custom_swizzle,
                                 desc->swizzle, view_swiz, tex_in.swizzle);
    est = a840_encode_tex_const(&tex_in, tex_const);
    if (est != A840_EMIT_OK) {
        return a840_rt_status_from_emit(est);
    }

    tex = (A840RtTexture *)calloc(1u, sizeof(*tex));
    if (!tex) {
        return A840_RT_OOM;
    }
    rt_dev_lock(device);
    a840_rt_buffer_retain(backing_buffer);
    tex->device = device;
    tex->device_id = device->device_id;
    tex->refcount = 1u;
    tex->bo_handle = backing_buffer->bo_handle;
    tex->gpu_va = backing_buffer->gpu_va + backing_offset;
    tex->alloc_bytes = needed_bytes;
    tex->cpu_ptr = backing_buffer->cpu_ptr
        ? (void *)((uint8_t *)backing_buffer->cpu_ptr + (size_t)backing_offset)
        : NULL;
    tex->cpu_token = 0u;
    tex->cpu_mapped = false;
    tex->backing_buffer = backing_buffer;
    tex->backing_offset = backing_offset;
    tex->mtl_pixel_format = desc->mtl_pixel_format;
    tex->format_caps = caps;
    tex->tex_type = desc->tex_type;
    tex->width = desc->width;
    tex->height = desc->height;
    tex->depth = (desc->tex_type == A840_TEX_3D) ? depth : 1u;
    tex->array_layers = (desc->tex_type == A840_TEX_3D) ? 1u : array_layers;
    tex->mip_levels = mips;
    tex->samples = samples;
    tex->tile_mode = desc->tile_mode;
    tex->pitch_bytes = (uint32_t)pitch_bytes;
    tex->pitch_align_log2 = pitch_align_log2;
    tex->slice_stride_bytes = slice_stride;
    tex->stencil_plane_offset = stencil_plane_offset;
    tex->stencil_pitch_bytes = stencil_pitch_bytes;
    tex->stencil_slice_stride_bytes = stencil_slice_stride;
    tex->usage_flags = desc->usage_flags;
    tex->format_id = tex_in.format_id;
    tex->swap = tex_in.swap;
    tex->color_format_id = caps->color_fmt_id;
    tex->color_swap = (desc->tile_mode == A840_TILE_LINEAR) ? caps->color_swap : A840_WZYX;
    tex->srgb = tex_in.srgb != 0u;
    for (i = 0; i < 4u; ++i) {
        tex->swizzle[i] = tex_in.swizzle[i];
    }
    memcpy(tex->tex_const, tex_const, sizeof(tex_const));

    for (i = 0u; i < 4u; ++i) {
        tex->view_swizzle[i] = view_swiz[i];
    }
    device->live_textures++;
    rt_dev_unlock(device);
    *out_texture = tex;
    return A840_RT_OK;
}

A840RtStatus a840_rt_texture_create_view(A840RtDevice *device,
                                         A840RtTexture *parent,
                                         uint32_t mtl_pixel_format,
                                         uint32_t tex_type,
                                         uint32_t base_level,
                                         uint32_t level_count,
                                         uint32_t base_slice,
                                         uint32_t slice_count,
                                         bool custom_swizzle,
                                         const uint32_t swizzle[4],
                                         A840RtTexture **out_texture)
{
    const A840FormatCaps *caps;
    A840TexDescInput tex_in;
    uint32_t tex_const[A840_TEX_CONST_DWORDS];
    A840EmitStatus est;
    A840RtTexture *view;
    uint64_t slice_offset;
    uint32_t parent_slices;
    uint32_t i;

    if (!out_texture) {
        return A840_RT_INVALID_ARG;
    }
    *out_texture = NULL;
    if (!device || !parent || parent->device != device || parent->device_id != device->device_id) {
        return A840_RT_WRONG_DEVICE;
    }
    if (level_count == 0u || slice_count == 0u ||
        base_level >= parent->mip_levels || level_count > parent->mip_levels - base_level) {
        return A840_RT_RANGE_ERROR;
    }
    parent_slices = (parent->tex_type == A840_TEX_3D) ? parent->depth : parent->array_layers;
    if (parent_slices == 0u) {
        parent_slices = 1u;
    }
    if (base_slice >= parent_slices || slice_count > parent_slices - base_slice) {
        return A840_RT_RANGE_ERROR;
    }
    if (tex_type > A840_TEX_3D) {
        return A840_RT_INVALID_ARG;
    }
    caps = a840_format_caps_lookup(mtl_pixel_format);
    if (!caps || (caps->flags & A840_FORMAT_REQUIRES_XR_CODEC) != 0u) {
        return A840_RT_UNSUPPORTED;
    }

    uint64_t level_offset = 0u;
    uint32_t level_pitch = parent->pitch_bytes;
    uint64_t view_slice_stride = parent->slice_stride_bytes;
    if (base_level > 0u) {
        uint64_t tail_bytes = 0u;
        uint32_t row_align = 1u;
        uint32_t dummy_log2 = 6u;
        uint64_t pitch_align = UINT64_C(1) << (parent->pitch_align_log2 ? parent->pitch_align_log2 : 6u);
        if (parent->tile_mode != A840_TILE_LINEAR) {
            compute_tiled_alignment(parent->format_caps, parent->samples ? parent->samples : 1u, &dummy_log2, &row_align);
        }
        for (i = 0u; i < base_level + level_count; ++i) {
            uint32_t lh = (parent->height >> i) ? (parent->height >> i) : 1u;
            uint32_t lby = (lh + parent->format_caps->block_height - 1u) / parent->format_caps->block_height;
            uint64_t lpitch_raw = ((uint64_t)parent->pitch_bytes >> i) ? ((uint64_t)parent->pitch_bytes >> i) : 1u;
            uint64_t lpitch = 0u;
            uint64_t lrows;
            if (!align_up_u64(lpitch_raw, pitch_align, &lpitch) || lpitch > UINT32_MAX) {
                return A840_RT_RANGE_ERROR;
            }
            if (parent->tile_mode != A840_TILE_LINEAR) {
                lrows = ((uint64_t)lby + (uint64_t)row_align - 1u) / (uint64_t)row_align * (uint64_t)row_align;
            } else {
                lrows = (uint64_t)lby;
                if (parent->mip_levels > 1u && i == parent->mip_levels - 1u) {
                    lrows = (lrows + 3u) & ~UINT64_C(3);
                }
            }
            if (i < base_level) {
                level_offset += lpitch * lrows;
            } else {
                if (i == base_level) level_pitch = (uint32_t)lpitch;
                tail_bytes += lpitch * lrows;
            }
        }
        if (slice_count == 1u) {
            if (!align_up_u64(tail_bytes, A840_RT_PAGE_BYTES, &view_slice_stride)) {
                view_slice_stride = parent->slice_stride_bytes;
            }
        }
    }
    slice_offset = (uint64_t)base_slice * parent->slice_stride_bytes + level_offset;
    if (slice_offset > parent->alloc_bytes) {
        return A840_RT_RANGE_ERROR;
    }

    memset(&tex_in, 0, sizeof(tex_in));
    tex_in.format_id = (parent->tile_mode == A840_TILE_LINEAR) ? caps->a840_fmt_id : caps->tiled_fmt_id;
    tex_in.swap = (parent->tile_mode == A840_TILE_LINEAR) ? caps->swap : caps->tiled_swap;
    tex_in.type = tex_type;
    tex_in.width = (parent->width >> base_level) ? (parent->width >> base_level) : 1u;
    tex_in.height = (parent->height >> base_level) ? (parent->height >> base_level) : 1u;
    tex_in.depth = slice_count;
    tex_in.mip_levels = level_count;
    tex_in.samples = parent->samples ? parent->samples : 1u;
    tex_in.pitch = level_pitch;
    tex_in.slice_stride = view_slice_stride;
    tex_in.gpu_va = parent->gpu_va + slice_offset;
    uint32_t combined_view_swiz[4];
    uint32_t view_swiz[4];
    tex_in.tile_mode = parent->tile_mode;
    tex_in.tile_all = (parent->tile_mode != A840_TILE_LINEAR) ? 1u : 0u;
    tex_in.highest_bank_bit = device->chip_facts.highest_bank_bit;
    tex_in.srgb = (caps->flags & A840_FORMAT_SRGB) ? 1u : 0u;
    tex_in.pitch_align_log2 = parent->pitch_align_log2;
    if (tex_type == A840_TEX_3D) {
        tex_in.min_slice_stride = (level_count == 1u) ? parent->slice_stride_bytes : A840_RT_PAGE_BYTES;
    }
    if (custom_swizzle && swizzle != NULL) {
        compose_swizzle_pair(parent->view_swizzle, swizzle, combined_view_swiz);
    } else {
        for (i = 0u; i < 4u; ++i) {
            combined_view_swiz[i] = parent->view_swizzle[i];
        }
    }
    resolve_composed_tex_swizzle(mtl_pixel_format, true, combined_view_swiz,
                                 view_swiz, tex_in.swizzle);

    est = a840_encode_tex_const(&tex_in, tex_const);
    if (est != A840_EMIT_OK) {
        return a840_rt_status_from_emit(est);
    }

    view = (A840RtTexture *)calloc(1u, sizeof(*view));
    if (!view) {
        return A840_RT_OOM;
    }
    rt_dev_lock(device);
    a840_rt_texture_retain(parent);
    view->device = device;
    view->device_id = device->device_id;
    view->refcount = 1u;
    view->bo_handle = parent->bo_handle;
    view->gpu_va = parent->gpu_va + slice_offset;
    view->alloc_bytes = parent->alloc_bytes - slice_offset;
    view->cpu_ptr = parent->cpu_ptr ? (void *)((uint8_t *)parent->cpu_ptr + (size_t)slice_offset) : NULL;
    view->cpu_token = 0u;
    view->cpu_mapped = false;
    view->backing_buffer = NULL;
    view->backing_offset = 0u;
    view->parent_texture = parent;
    view->mtl_pixel_format = mtl_pixel_format;
    view->format_caps = caps;
    view->tex_type = tex_type;
    view->width = tex_in.width;
    view->height = tex_in.height;
    view->depth = (tex_type == A840_TEX_3D) ? slice_count : 1u;
    view->array_layers = (tex_type == A840_TEX_3D) ? 1u : slice_count;
    view->mip_levels = level_count;
    view->samples = tex_in.samples;
    view->tile_mode = parent->tile_mode;
    view->pitch_bytes = level_pitch;
    view->pitch_align_log2 = parent->pitch_align_log2;
    view->slice_stride_bytes = view_slice_stride;
    if (parent->stencil_plane_offset > 0u && parent->stencil_pitch_bytes > 0u) {
        uint32_t eff_cpp = parent->samples ? parent->samples : 1u;
        uint32_t sp_align_log2 = (eff_cpp == 1u) ? 7u : (eff_cpp == 2u ? 8u : (6u + log2_floor_u64((uint64_t)eff_cpp)));
        uint32_t sp_row_align = (eff_cpp == 1u) ? 32u : 16u;
        uint64_t sp_pitch_align = UINT64_C(1) << sp_align_log2;
        uint64_t sp_lvl_off = 0u;
        uint32_t sp_lvl_pitch = parent->stencil_pitch_bytes;
        uint64_t sp_tail = 0u;
        uint64_t sp_abs;
        for (i = 0u; i < base_level + level_count; ++i) {
            uint32_t lh = (parent->height >> i) ? (parent->height >> i) : 1u;
            uint64_t lpr = ((uint64_t)parent->stencil_pitch_bytes >> i) ? ((uint64_t)parent->stencil_pitch_bytes >> i) : 1u;
            uint64_t lp = 0u;
            uint64_t lr = ((uint64_t)lh + (uint64_t)sp_row_align - 1u) / (uint64_t)sp_row_align * (uint64_t)sp_row_align;
            if (!align_up_u64(lpr, sp_pitch_align, &lp)) lp = sp_pitch_align;
            if (i < base_level) sp_lvl_off += lp * lr;
            else {
                if (i == base_level) sp_lvl_pitch = (uint32_t)lp;
                sp_tail += lp * lr;
            }
        }
        sp_abs = parent->stencil_plane_offset +
                 (uint64_t)base_slice * parent->stencil_slice_stride_bytes + sp_lvl_off;
        if (sp_abs > slice_offset) {
            view->stencil_plane_offset = sp_abs - slice_offset;
            view->stencil_pitch_bytes = sp_lvl_pitch;
            if (slice_count == 1u && base_level > 0u) {
                uint64_t aligned_sp_tail = 0u;
                view->stencil_slice_stride_bytes = align_up_u64(sp_tail, A840_RT_PAGE_BYTES, &aligned_sp_tail)
                                                       ? aligned_sp_tail
                                                       : parent->stencil_slice_stride_bytes;
            } else {
                view->stencil_slice_stride_bytes = parent->stencil_slice_stride_bytes;
            }
        }
    }
    view->usage_flags = parent->usage_flags;
    view->format_id = tex_in.format_id;
    view->swap = tex_in.swap;
    view->color_format_id = caps->color_fmt_id;
    view->color_swap = (parent->tile_mode == A840_TILE_LINEAR) ? caps->color_swap : A840_WZYX;
    view->srgb = tex_in.srgb != 0u;
    for (i = 0u; i < 4u; ++i) {
        view->swizzle[i] = tex_in.swizzle[i];
        view->view_swizzle[i] = view_swiz[i];
    }
    memcpy(view->tex_const, tex_const, sizeof(tex_const));
    device->live_textures++;
    rt_dev_unlock(device);
    *out_texture = view;
    return A840_RT_OK;
}

void a840_rt_texture_retain(A840RtTexture *texture)
{
    A840RtDevice *dev;
    if (!texture) {
        return;
    }
    dev = texture->device;
    rt_dev_lock(dev);
    if (texture->refcount > 0u) {
        texture->refcount++;
    }
    rt_dev_unlock(dev);
}

void a840_rt_texture_release(A840RtTexture *texture)
{
    A840RtDevice *dev;
    A840BoUnmapDesc unmap;

    if (!texture) {
        return;
    }
    dev = texture->device;
    rt_dev_lock(dev);
    if (texture->refcount == 0u) {
        rt_dev_unlock(dev);
        return;
    }
    texture->refcount--;
    if (texture->refcount > 0u) {
        rt_dev_unlock(dev);
        return;
    }

    if (texture->parent_texture != NULL) {
        a840_rt_texture_release(texture->parent_texture);
    } else if (texture->backing_buffer != NULL) {
        a840_rt_buffer_release(texture->backing_buffer);
#if defined(__ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__)
    } else if (!(false && /* sys035-bisect: no texture BO recycling on iOS */
#else
    } else if (!((texture->cpu_mapped || texture->alloc_bytes > (UINT64_C(4) << 20)) &&
#endif
                 bo_cache_recycle_locked(dev, texture->bo_handle, texture->gpu_va,
                                         texture->alloc_bytes, A840_RT_PAGE_BYTES,
                                         texture->cpu_ptr, texture->cpu_token,
                                         texture->cpu_mapped, true))) {
        memset(&unmap, 0, sizeof(unmap));
        unmap.handle = texture->bo_handle;
        unmap.flags = A840_BO_UNMAP_GPU | (texture->cpu_mapped ? A840_BO_UNMAP_CPU : 0u);
        unmap.cpu_token = texture->cpu_token;
        dev->transport.ops->bo_unmap(dev->transport.ctx, &unmap);
        dev->transport.ops->bo_free(dev->transport.ctx, texture->bo_handle);
        a840_va_allocator_free(&dev->va_alloc, texture->gpu_va, texture->alloc_bytes);
    }
    if (dev->live_textures > 0u) {
        dev->live_textures--;
    }
    free(texture);
    rt_dev_unlock(dev);
}

A840RtStatus a840_rt_texture_as_surface2d(const A840RtTexture *texture,
                                          A840Surface2D *out_surface)
{
    if (!texture || !out_surface) {
        return A840_RT_INVALID_ARG;
    }
    memset(out_surface, 0, sizeof(*out_surface));
    out_surface->bo_handle = texture->bo_handle;
    out_surface->gpu_va = texture->gpu_va;
    out_surface->format_id = texture->color_format_id;
    out_surface->swap = texture->color_swap;
    out_surface->width = texture->width;
    out_surface->height = texture->height;
    out_surface->pitch = texture->pitch_bytes;
    out_surface->tile_mode = texture->tile_mode;
    out_surface->srgb = texture->srgb ? 1u : 0u;
    return A840_RT_OK;
}

A840RtStatus a840_rt_texture_as_attachment(const A840RtTexture *texture,
                                           A840AttachmentStorage *out_storage)
{
    if (!texture || !out_storage) {
        return A840_RT_INVALID_ARG;
    }
    memset(out_storage, 0, sizeof(*out_storage));
    out_storage->data.bo_handle = texture->bo_handle;
    out_storage->data.gpu_va = texture->gpu_va;
    out_storage->pitch_bytes = texture->pitch_bytes;
    out_storage->layer_stride_bytes = texture->slice_stride_bytes;
    out_storage->tile_mode = texture->tile_mode;
    return A840_RT_OK;
}

A840RtStatus a840_rt_texture_as_stencil_attachment(const A840RtTexture *texture,
                                                   A840AttachmentStorage *out_storage)
{
    if (!texture || !out_storage) {
        return A840_RT_INVALID_ARG;
    }
    if (texture->stencil_plane_offset > 0u &&
        texture->stencil_pitch_bytes > 0u &&
        texture->stencil_slice_stride_bytes > 0u) {
        memset(out_storage, 0, sizeof(*out_storage));
        out_storage->data.bo_handle = texture->bo_handle;
        out_storage->data.gpu_va = texture->gpu_va + texture->stencil_plane_offset;
        out_storage->pitch_bytes = texture->stencil_pitch_bytes;
        out_storage->layer_stride_bytes = texture->stencil_slice_stride_bytes;
        out_storage->tile_mode = texture->tile_mode;
        return A840_RT_OK;
    }
    return a840_rt_texture_as_attachment(texture, out_storage);
}

A840RtStatus a840_rt_texture_encode_storage_level(const A840RtTexture *texture,
                                                  uint32_t level,
                                                  uint32_t out_words[A840_TEX_CONST_DWORDS])
{
    uint64_t level_offset = 0u;
    uint32_t level_pitch = 0u;
    uint64_t view_slice_stride = 0u;
    A840TexDescInput tex_in;
    A840EmitStatus est;
    uint32_t i;

    if (!texture || !out_words || !texture->format_caps || !texture->device) {
        return A840_RT_INVALID_ARG;
    }
    if (level >= texture->mip_levels) {
        return A840_RT_RANGE_ERROR;
    }

    level_pitch = texture->pitch_bytes;
    view_slice_stride = texture->slice_stride_bytes;
    if (level > 0u) {
        uint64_t tail_bytes = 0u;
        uint32_t row_align = 1u;
        uint32_t dummy_log2 = 6u;
        uint64_t pitch_align = UINT64_C(1) << (texture->pitch_align_log2 ? texture->pitch_align_log2 : 6u);
        if (texture->tile_mode != A840_TILE_LINEAR) {
            compute_tiled_alignment(texture->format_caps, texture->samples ? texture->samples : 1u,
                                    &dummy_log2, &row_align);
        }
        for (i = 0u; i <= level; ++i) {
            uint32_t lh = (texture->height >> i) ? (texture->height >> i) : 1u;
            uint32_t lby = (lh + texture->format_caps->block_height - 1u) / texture->format_caps->block_height;
            uint64_t lpitch_raw = ((uint64_t)texture->pitch_bytes >> i) ? ((uint64_t)texture->pitch_bytes >> i) : 1u;
            uint64_t lpitch = 0u;
            uint64_t lrows;
            if (!align_up_u64(lpitch_raw, pitch_align, &lpitch) || lpitch > UINT32_MAX) {
                return A840_RT_RANGE_ERROR;
            }
            if (texture->tile_mode != A840_TILE_LINEAR) {
                lrows = ((uint64_t)lby + (uint64_t)row_align - 1u) / (uint64_t)row_align * (uint64_t)row_align;
            } else {
                lrows = (uint64_t)lby;
                if (texture->mip_levels > 1u && i == texture->mip_levels - 1u) {
                    lrows = (lrows + 3u) & ~UINT64_C(3);
                }
            }
            if (i < level) {
                level_offset += lpitch * lrows;
            } else {
                level_pitch = (uint32_t)lpitch;
                tail_bytes = lpitch * lrows;
            }
        }
        if (texture->array_layers <= 1u && texture->tex_type != A840_TEX_3D) {
            if (!align_up_u64(tail_bytes, A840_RT_PAGE_BYTES, &view_slice_stride)) {
                view_slice_stride = texture->slice_stride_bytes;
            }
        }
    }
    if (level_offset > texture->alloc_bytes) {
        return A840_RT_RANGE_ERROR;
    }

    memset(&tex_in, 0, sizeof(tex_in));
    tex_in.format_id = (texture->tile_mode == A840_TILE_LINEAR)
                           ? texture->format_caps->a840_fmt_id
                           : texture->format_caps->tiled_fmt_id;
    tex_in.swap = (texture->tile_mode == A840_TILE_LINEAR)
                      ? texture->format_caps->swap
                      : texture->format_caps->tiled_swap;
    /* Mesa fd6_view.cc:23,503: A8XX storage descriptors map CUBE -> 2D and clear SRGB. */
    tex_in.type = (texture->tex_type == A840_TEX_CUBE) ? A840_TEX_2D : texture->tex_type;
    tex_in.width = (texture->width >> level) ? (texture->width >> level) : 1u;
    tex_in.height = (texture->height >> level) ? (texture->height >> level) : 1u;
    if (texture->tex_type == A840_TEX_3D) {
        tex_in.depth = (texture->depth >> level) ? (texture->depth >> level) : 1u;
    } else {
        tex_in.depth = texture->array_layers ? texture->array_layers : 1u;
    }
    tex_in.mip_levels = 1u;
    tex_in.samples = texture->samples ? texture->samples : 1u;
    tex_in.pitch = level_pitch;
    tex_in.slice_stride = view_slice_stride;
    tex_in.gpu_va = texture->gpu_va + level_offset;
    tex_in.tile_mode = texture->tile_mode;
    tex_in.tile_all = (texture->tile_mode != A840_TILE_LINEAR) ? 1u : 0u;
    tex_in.highest_bank_bit = texture->device->chip_facts.highest_bank_bit;
    tex_in.srgb = 0u;
    tex_in.pitch_align_log2 = texture->pitch_align_log2;
    if (tex_in.type == A840_TEX_3D) {
        tex_in.min_slice_stride = view_slice_stride;
    }
    for (i = 0u; i < 4u; ++i) {
        tex_in.swizzle[i] = texture->swizzle[i];
    }

    est = a840_encode_tex_const(&tex_in, out_words);
    return a840_rt_status_from_emit(est);
}

A840RtStatus a840_rt_texture_get_subresource_layout(const A840RtTexture *texture,
                                                    uint32_t level,
                                                    uint32_t slice,
                                                    uint64_t *out_offset,
                                                    uint32_t *out_pitch_bytes,
                                                    uint32_t *out_width,
                                                    uint32_t *out_height)
{
    uint32_t total_slices;
    uint32_t row_align = 1u;
    uint32_t dummy_log2 = 6u;
    uint64_t pitch_align;
    uint64_t lvl_off = 0u;
    uint32_t lvl_pitch;
    uint32_t i;

    if (!texture || !texture->format_caps) {
        return A840_RT_INVALID_ARG;
    }
    total_slices = (texture->tex_type == A840_TEX_3D) ? texture->depth : texture->array_layers;
    if (total_slices == 0u) total_slices = 1u;
    if (level >= texture->mip_levels || slice >= total_slices) {
        return A840_RT_RANGE_ERROR;
    }
    pitch_align = UINT64_C(1) << (texture->pitch_align_log2 ? texture->pitch_align_log2 : 6u);
    if (texture->tile_mode != A840_TILE_LINEAR) {
        compute_tiled_alignment(texture->format_caps, texture->samples ? texture->samples : 1u, &dummy_log2, &row_align);
    }
    lvl_pitch = texture->pitch_bytes;
    for (i = 0u; i <= level; ++i) {
        uint32_t lh = (texture->height >> i) ? (texture->height >> i) : 1u;
        uint32_t lby = (lh + texture->format_caps->block_height - 1u) / texture->format_caps->block_height;
        uint64_t lpitch_raw = ((uint64_t)texture->pitch_bytes >> i) ? ((uint64_t)texture->pitch_bytes >> i) : 1u;
        uint64_t lpitch = 0u;
        uint64_t lrows;
        if (!align_up_u64(lpitch_raw, pitch_align, &lpitch) || lpitch > UINT32_MAX) {
            return A840_RT_RANGE_ERROR;
        }
        if (texture->tile_mode != A840_TILE_LINEAR) {
            lrows = ((uint64_t)lby + (uint64_t)row_align - 1u) / (uint64_t)row_align * (uint64_t)row_align;
        } else {
            lrows = (uint64_t)lby;
            if (texture->mip_levels > 1u && i == texture->mip_levels - 1u) {
                lrows = (lrows + 3u) & ~UINT64_C(3);
            }
        }
        if (i < level) {
            lvl_off += lpitch * lrows;
        } else {
            lvl_pitch = (uint32_t)lpitch;
        }
    }
    if (out_offset) *out_offset = (uint64_t)slice * texture->slice_stride_bytes + lvl_off;
    if (out_pitch_bytes) *out_pitch_bytes = lvl_pitch;
    if (out_width) *out_width = (texture->width >> level) ? (texture->width >> level) : 1u;
    if (out_height) *out_height = (texture->height >> level) ? (texture->height >> level) : 1u;
    return A840_RT_OK;
}
