// SPDX-License-Identifier: MIT
// Pure-native Metal V2 Compute GPU ISP for Xiaomi 17 Ultra (Adreno 840, iOS 27).
// Zero Turnip/MoltenVK dependencies; uses standard MTLCreateSystemDefaultDevice(),
// precompiled AIR metallib (with runtime source fallback), zero-copy ring buffer
// import via newBufferWithBytesNoCopy: (with automatic shared buffer fallback),
// and safe transparent fallback to CPU camera_isp.c on any failure.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "NezhaCameraGpuIsp.h"
#include "../NezhaCameraControl.h"
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifdef NEZHA_CAMERA_HAS_METALLIB
#include "NezhaCameraGpuIspMetallib.h"
#endif

static pthread_mutex_t g_gpu_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    const void *base;
    size_t bytes;
    id<MTLBuffer> mtl_buf;
    bool nocopy_failed;
} NezhaRingMetalSlot;

static struct {
    bool tried;
    bool ready;
    unsigned failures;
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLComputePipelineState> pipeline;
    id<MTLBuffer> params_buf;
    id<MTLBuffer> lsc_buf;
    id<MTLBuffer> gamma_buf;
    id<MTLBuffer> raw_staging_buf;
    size_t raw_staging_len;
    id<MTLBuffer> out_buf;
    size_t out_len;
    NezhaRingMetalSlot ring_slots[NEZHA_CAMERA_RING_SLOTS];
    uint64_t frames_rendered;
    uint64_t total_gpu_ns;
} g_isp;

static void gpu_log_once(const char *msg)
{
    fprintf(stderr, "nezha-camera-gpu-isp: %s\n", msg);
}

static bool gpu_setup_locked(void)
{
    if (g_isp.tried) return g_isp.ready;
    g_isp.tried = true;

    if (access("/private/var/tmp/nezha-camera-cpu-isp", F_OK) == 0) {
        gpu_log_once("override file present; using CPU ISP");
        return false;
    }

    @autoreleasepool {
        g_isp.device = MTLCreateSystemDefaultDevice();
        if (!g_isp.device) {
            gpu_log_once("MTLCreateSystemDefaultDevice returned nil; using CPU ISP");
            return false;
        }
        NSError *err = nil;
        id<MTLLibrary> lib = nil;
#ifdef NEZHA_CAMERA_HAS_METALLIB
        dispatch_data_t data = dispatch_data_create(g_nezha_gpu_isp_metallib,
            sizeof(g_nezha_gpu_isp_metallib), NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        lib = [g_isp.device newLibraryWithData:data error:&err];
        if (!lib) {
            fprintf(stderr, "nezha-camera-gpu-isp: newLibraryWithData failed: %s\n",
                err ? err.localizedDescription.UTF8String : "unknown");
        }
#endif
        if (!lib) {
            gpu_log_once("no precompiled metallib available; using CPU ISP");
            return false;
        }
        id<MTLFunction> fn = [lib newFunctionWithName:@"nezha_gpu_isp_nv12"];
        if (!fn) {
            gpu_log_once("nezha_gpu_isp_nv12 function missing; using CPU ISP");
            return false;
        }
        g_isp.pipeline = [g_isp.device newComputePipelineStateWithFunction:fn error:&err];
        if (!g_isp.pipeline) {
            fprintf(stderr, "nezha-camera-gpu-isp: pipeline failed: %s\n",
                err ? err.localizedDescription.UTF8String : "unknown");
            return false;
        }
        g_isp.queue = [g_isp.device newCommandQueue];
        g_isp.params_buf = [g_isp.device newBufferWithLength:sizeof(struct NezhaGpuIspParams)
                                                     options:MTLResourceStorageModeShared];
        g_isp.lsc_buf = [g_isp.device newBufferWithLength:(3u * LSC_H * LSC_W * sizeof(float))
                                                  options:MTLResourceStorageModeShared];
        g_isp.gamma_buf = [g_isp.device newBufferWithLength:4096u
                                                    options:MTLResourceStorageModeShared];
        if (!g_isp.queue || !g_isp.params_buf || !g_isp.lsc_buf || !g_isp.gamma_buf) {
            gpu_log_once("failed to allocate Metal ISP state buffers; using CPU ISP");
            return false;
        }
        g_isp.ready = true;
        fprintf(stderr, "nezha-camera-gpu-isp: Adreno 840 Metal Compute ISP ready (maxThreads=%lu)\n",
            (unsigned long)g_isp.pipeline.maxTotalThreadsPerThreadgroup);
    }
    return g_isp.ready;
}

static id<MTLBuffer> acquire_raw_buffer_locked(const uint8_t *raw, size_t raw_bytes)
{
    // 1. Zero-copy path: check if `raw` matches a registered kernel DMA ring slot.
    for (unsigned i = 0; i < NEZHA_CAMERA_RING_SLOTS; ++i) {
        NezhaRingMetalSlot *slot = &g_isp.ring_slots[i];
        if (slot->base == raw && raw_bytes <= slot->bytes) {
            if (slot->mtl_buf) return slot->mtl_buf;
            if (!slot->nocopy_failed && (((uintptr_t)raw & 4095u) == 0u)) {
                size_t aligned = (slot->bytes + 4095u) & ~(size_t)4095u;
                id<MTLBuffer> nb = [g_isp.device newBufferWithBytesNoCopy:(void *)raw
                                                                   length:aligned
                                                                  options:MTLResourceStorageModeShared
                                                              deallocator:nil];
                if (nb) {
                    slot->mtl_buf = nb;
                    return nb;
                }
                slot->nocopy_failed = true;
            }
            break;
        }
    }
    // 2. Fallback path: shared staging MTLBuffer (when legacy read() is used or no-copy refused).
    if (!g_isp.raw_staging_buf || g_isp.raw_staging_len < raw_bytes) {
        size_t alloc_len = (raw_bytes + 4095u) & ~(size_t)4095u;
        g_isp.raw_staging_buf = [g_isp.device newBufferWithLength:alloc_len
                                                          options:MTLResourceStorageModeShared];
        g_isp.raw_staging_len = g_isp.raw_staging_buf ? alloc_len : 0u;
    }
    if (!g_isp.raw_staging_buf) return nil;
    memcpy(g_isp.raw_staging_buf.contents, raw, raw_bytes);
    return g_isp.raw_staging_buf;
}

void nezha_camera_gpu_isp_register_ring_slot(unsigned slot_index, const void *base, size_t bytes)
{
    if (slot_index >= NEZHA_CAMERA_RING_SLOTS) return;
    pthread_mutex_lock(&g_gpu_lock);
    g_isp.ring_slots[slot_index].base = base;
    g_isp.ring_slots[slot_index].bytes = bytes;
    g_isp.ring_slots[slot_index].mtl_buf = nil;
    g_isp.ring_slots[slot_index].nocopy_failed = false;
    pthread_mutex_unlock(&g_gpu_lock);
}

void nezha_camera_gpu_isp_clear_ring_slots(void)
{
    pthread_mutex_lock(&g_gpu_lock);
    for (unsigned i = 0; i < NEZHA_CAMERA_RING_SLOTS; ++i) {
        g_isp.ring_slots[i].base = NULL;
        g_isp.ring_slots[i].bytes = 0u;
        g_isp.ring_slots[i].mtl_buf = nil;
        g_isp.ring_slots[i].nocopy_failed = false;
    }
    pthread_mutex_unlock(&g_gpu_lock);
}

bool nezha_camera_gpu_isp_render_nv12(const struct NezhaCameraPreview *preview,
    const struct NezhaCameraPreviewFrame *frame,
    const uint8_t *raw,
    size_t raw_bytes,
    const struct NezhaCameraPreviewOutput *output,
    bool still)
{
    struct NezhaGpuIspParams params;
    if (!raw || !output || !output->plane[0] || !output->plane[1]) return false;
    if (!nezha_camera_gpu_isp_pack_params(preview, frame, output, still, &params)) return false;

    const size_t y_bytes = (size_t)params.y_stride * params.out_height;
    const size_t uv_bytes = (size_t)params.uv_stride * (params.out_height / 2u);
    const size_t total_out = y_bytes + uv_bytes;
    if (y_bytes > output->capacity[0] || uv_bytes > output->capacity[1]) return false;

    pthread_mutex_lock(&g_gpu_lock);
    if (!gpu_setup_locked() || g_isp.failures >= 4u) {
        pthread_mutex_unlock(&g_gpu_lock);
        return false;
    }

    bool ok = false;
    @autoreleasepool {
        id<MTLBuffer> raw_buf = acquire_raw_buffer_locked(raw, raw_bytes);
        if (!g_isp.out_buf || g_isp.out_len < total_out) {
            size_t alloc_len = (total_out + 4095u) & ~(size_t)4095u;
            g_isp.out_buf = [g_isp.device newBufferWithLength:alloc_len
                                                      options:MTLResourceStorageModeShared];
            g_isp.out_len = g_isp.out_buf ? alloc_len : 0u;
        }
        if (raw_buf && g_isp.out_buf) {
            memcpy(g_isp.params_buf.contents, &params, sizeof(params));
            if (preview->processing.lsc.on) {
                memcpy(g_isp.lsc_buf.contents, preview->processing.lsc.gain,
                    sizeof(preview->processing.lsc.gain));
            }
            const uint8_t *lut = (!still && preview->processing.preview)
                ? preview->processing.preview_gamma : preview->processing.gamma;
            memcpy(g_isp.gamma_buf.contents, lut, 4096u);

            const uint64_t t0 = mach_absolute_time();
            id<MTLCommandBuffer> cb = [g_isp.queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = cb ? [cb computeCommandEncoder] : nil;
            if (enc) {
                [enc setComputePipelineState:g_isp.pipeline];
                [enc setBuffer:raw_buf offset:0 atIndex:0];
                [enc setBuffer:g_isp.params_buf offset:0 atIndex:1];
                [enc setBuffer:g_isp.lsc_buf offset:0 atIndex:2];
                [enc setBuffer:g_isp.gamma_buf offset:0 atIndex:3];
                [enc setBuffer:g_isp.out_buf offset:0 atIndex:4];

                const NSUInteger gw = (params.out_width + 1u) / 2u;
                const NSUInteger gh = (params.out_height + 1u) / 2u;
                const MTLSize tgs = MTLSizeMake((gw + 7u) / 8u, (gh + 7u) / 8u, 1);
                const MTLSize tg = MTLSizeMake(8, 8, 1);
                [enc dispatchThreadgroups:tgs threadsPerThreadgroup:tg];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status == MTLCommandBufferStatusCompleted && !cb.error) {
                    const uint8_t *src = (const uint8_t *)g_isp.out_buf.contents;
                    bool sane = true;
                    if (g_isp.frames_rendered < 2u) {
                        uint32_t out_sum = 0, raw_sum = 0;
                        const size_t mid_y = (size_t)(params.out_height / 2u) * params.y_stride + (params.out_width / 2u);
                        const size_t mid_r = (size_t)(params.raw_height / 2u) * params.raw_stride + (params.raw_stride / 2u);
                        for (size_t k = 0; k < 32u && mid_y + k < y_bytes; ++k) out_sum += src[mid_y + k];
                        for (size_t k = 0; k < 32u && mid_r + k < raw_bytes; ++k) raw_sum += raw[mid_r + k];
                        if (out_sum == 0u && raw_sum > 256u) {
                            fprintf(stderr, "nezha-camera-gpu-isp: empty GPU output (raw_sum=%u); falling back to CPU ISP\n", raw_sum);
                            g_isp.failures = 4u;
                            sane = false;
                        }
                    }
                    if (sane) {
                        memcpy(output->plane[0], src, y_bytes);
                        memcpy(output->plane[1], src + params.uv_offset, uv_bytes);
                        g_isp.frames_rendered++;
                    const uint64_t t1 = mach_absolute_time();
                    static mach_timebase_info_data_t tb;
                    if (!tb.denom) mach_timebase_info(&tb);
                    g_isp.total_gpu_ns += (t1 - t0) * tb.numer / tb.denom;
                    if (g_isp.frames_rendered == 1 || (g_isp.frames_rendered % 300u) == 0u) {
                        fprintf(stderr, "nezha-camera-gpu-isp: rendered=%llu avg_gpu_ms=%.2f %ux%u\n",
                            (unsigned long long)g_isp.frames_rendered,
                            (double)g_isp.total_gpu_ns / (double)g_isp.frames_rendered / 1e6,
                            params.out_width, params.out_height);
                    }
                        ok = true;
                    }
                } else {
                    g_isp.failures++;
                }
            }
        }
    }
    pthread_mutex_unlock(&g_gpu_lock);
    return ok;
}
