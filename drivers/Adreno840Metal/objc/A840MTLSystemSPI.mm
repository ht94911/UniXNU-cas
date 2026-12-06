#include <objc/message.h>
/* SPDX-License-Identifier: MIT */
/* Apple SDK and arm64e linkage are qualified by Mac CI.
 * Wave 12 iOS 27 System Metal Device SPI implementation (zero fallback). */
#import "A840MTLSystemSPI.h"
#import "A840MTLCommand.h"
#import "A840MTLHeapAndEvents.h"
#import "A840MTLLibraryAndArchive.h"
#import "A840MTLResource.h"
#import "A840MTLPipelineProvider.h"
#import "A840MTLDiagnostics.h"
#include <cstdlib>
#include <cstring>
#include <stdio.h>

#include "../core/a840_system_frontend_core.h"
#include <dlfcn.h>
#include <atomic>
#include <string.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
#pragma clang diagnostic ignored "-Wobjc-protocol-method-implementation"

/* A840MTLSurfaceBoBox and bounded coherent RO IOSurface idle LRU live on A840MTLDevice. */

static NSUInteger readTextureDescriptorRotation(MTLTextureDescriptor *descriptor)
{
    if (!descriptor) return 0u;
    SEL rotSel = NSSelectorFromString(@"rotation");
    if ([descriptor respondsToSelector:rotSel]) {
        const NSUInteger r = ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, rotSel);
        if (r <= 4u) return r;
    }
    /* iOS 27 MTLTextureDescriptorInternal descriptorPrivate+0x48 (verified in sensors016). */
    SEL privSel = NSSelectorFromString(@"descriptorPrivate");
    if ([descriptor respondsToSelector:privSel]) {
        const uint8_t *priv = ((const uint8_t *(*)(id, SEL))objc_msgSend)(descriptor, privSel);
        if (priv) {
            uint64_t r = 0u;
            memcpy(&r, priv + 0x48, sizeof(r));
            if (r <= 4u) return (NSUInteger)r;
        }
    }
    return 0u;
}

static bool isB3a8Surface(IOSurfaceRef surface)
{
    return surface && IOSurfaceGetPixelFormat(surface) == 0x62336138u /* 'b3a8' */;
}

static bool computeB3a8Planes(IOSurfaceRef surface, size_t allocSize, size_t planes[4])
{
    if (!isB3a8Surface(surface) || IOSurfaceGetPlaneCount(surface) != 2u) return false;
    if (IOSurfaceGetBytesPerRowOfPlane(surface, 0u) && IOSurfaceGetBytesPerRowOfPlane(surface, 1u)) {
        return false;
    }
    const size_t w = IOSurfaceGetWidth(surface);
    const size_t h = IOSurfaceGetHeight(surface);
    const size_t row0 = (w * 4u + 63u) & ~(size_t)63u;
    const size_t row1 = (w + 63u) & ~(size_t)63u;
    if (!w || !h || row0 * h + row1 * h > allocSize) return false;
    planes[0] = 0u;
    planes[1] = row0;
    planes[2] = row0 * h;
    planes[3] = row1;
    return true;
}

static bool a840IsTwoPlaneYcbcrFormat(uint32_t rawFmt)
{
    return (rawFmt >= 500u && rawFmt <= 510u) ||
           (rawFmt >= 520u && rawFmt <= 530u) ||
           (rawFmt >= 540u && rawFmt <= 548u);
}

static bool a840IsTwoPlaneYcbcrSrgbFormat(uint32_t rawFmt)
{
    return (rawFmt >= 520u && rawFmt <= 530u);
}

static uint32_t readIOSurfaceYcbcrMatrix(IOSurfaceRef surface)
{
    if (!surface) return 0u;
    CFTypeRef val = IOSurfaceCopyValue(surface, CFSTR("IOSurfaceYCbCrMatrix"));
    if (!val) return 0u;
    uint32_t matrix = 0u;
    if (CFGetTypeID(val) == CFStringGetTypeID()) {
        CFStringRef s = (CFStringRef)val;
        if (CFStringCompare(s, CFSTR("ITU_R_709_2"), 0) == kCFCompareEqualTo) {
            matrix = 1u;
        } else if (CFStringCompare(s, CFSTR("ITU_R_2020"), 0) == kCFCompareEqualTo) {
            matrix = 2u;
        }
    }
    CFRelease(val);
    return matrix;
}

static A840YcbcrFormat detectIOSurfaceYcbcr(IOSurfaceRef surface, MTLPixelFormat requestedFormat)
{
    if (!surface) return A840_YCBCR_NONE;
    const uint32_t rawFmt = (uint32_t)requestedFormat;
    /* Only multi-plane composite YCbCr / RGB420 pixel formats (500..548) are multi-plane YCbCr.
     * Single-plane raw binds (R8Unorm, RG8Unorm, R32Uint f=53, R16Unorm, RG16Unorm) address one
     * plane directly and must NOT trigger multi-plane even-dimension constraints. */
    if (isB3a8Surface(surface) || !a840IsTwoPlaneYcbcrFormat(rawFmt)) {
        return A840_YCBCR_NONE;
    }
    const size_t planes = IOSurfaceGetPlaneCount(surface);
    if (planes < 2u) return A840_YCBCR_NONE;
    const uint32_t fourcc = IOSurfaceGetPixelFormat(surface);
    if (fourcc == 0x78343230u /* 'x420' */ || fourcc == 0x78663230u /* 'xf20' */ ||
        fourcc == 0x70343230u /* 'p420' */ || fourcc == 0x70663230u /* 'pf20' */ ||
        (rawFmt >= 505u && rawFmt <= 510u) ||
        (rawFmt >= 525u && rawFmt <= 530u) ||
        (rawFmt >= 543u && rawFmt <= 548u)) {
        return A840_YCBCR_P010;
    }
    return A840_YCBCR_NV12;
}

@implementation A840MTLDevice (A840MTLSystemSPI)

static BOOL a840SupportsFamilyForCaller(NSInteger fam, void *callerAddr)
{
    Dl_info caller{};
    const char *callerPath = (callerAddr && dladdr(callerAddr, &caller) && caller.dli_fname)
                                 ? caller.dli_fname : nullptr;
    if (fam >= 1003 && fam < 2000 && callerPath && strstr(callerPath, "/RenderBox.framework/")) {
        return NO;
    }
    /* Unlock GLES 3.0 / WebGL 2.0 (Apple4 + Common3 + Mac1/2) for WebKit/Safari ANGLE processes,
     * while keeping WebGPU.framework on Apple1..3 so navigator.gpu.requestAdapter() cleanly returns null
     * and Three.js WebGPURenderer automatically falls back to proven ANGLE WebGL 2.0 (Adreno840Metal
     * only implements MTLArgumentBuffersTier1, not WebGPU bind-group argument encoders). */
    static bool sIsWebKit = false;
    static dispatch_once_t sWkOnce;
    dispatch_once(&sWkOnce, ^{
        const char *pn = getprogname();
        sIsWebKit = pn && (strncmp(pn, "com.apple.WebKit", 16) == 0 ||
                           strcmp(pn, "MobileSafari") == 0 ||
                           strcmp(pn, "SafariViewService") == 0);
    });
    if (sIsWebKit) {
        const bool isWebGPU = (callerPath != nullptr) && (strstr(callerPath, "/WebGPU.framework/") != nullptr);
        const BOOL ok = isWebGPU
            ? ((fam == 1001 || fam == 1002 || fam == 1003 || fam == 3001 || fam == 3002) ? YES : NO)
            : ((fam == 1001 || fam == 1002 || fam == 1003 || fam == 1004 ||
                fam == 2001 || fam == 2002 ||
                fam == 3001 || fam == 3002 || fam == 3003) ? YES : NO);
        if (fam == 1004 || fam == 2002 || fam == 3003) {
            static std::atomic<uint32_t> sWkFamLog{0u};
            const uint32_t n = sWkFamLog.fetch_add(1u, std::memory_order_relaxed);
            if (n < 12u) {
                const char *base = callerPath ? strrchr(callerPath, '/') : nullptr;
                char fmsg[128] = {};
                snprintf(fmsg, sizeof(fmsg), "A840WK_FAM#%u fam=%ld caller=%.36s -> %d",
                         n, (long)fam, base ? (base + 1) : (callerPath ? callerPath : "unknown"), ok ? 1 : 0);
                a840diag::reportText(fmsg);
            }
        }
        return ok;
    }
    /* Match proven iOS 27 QuartzCore/SpringBoard compatibility set (Apple1..3, Common1..2).
     * Advertising Apple4+ causes QuartzCore to select XR10/YCbCr12/tile paths unsupported on 8-bit GOP scanout. */
    return (fam == 1001 || fam == 1002 || fam == 1003 || fam == 3001 || fam == 3002) ? YES : NO;
}

- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily
{
    return a840SupportsFamilyForCaller((NSInteger)gpuFamily, __builtin_return_address(0));
}

- (BOOL)supportsFeatureSet:(MTLFeatureSet)featureSet
{
    static const uint8_t kFamilies[] = {1, 2, 1, 2, 3, 1, 2, 3, 1, 2, 3, 4, 1, 2, 3, 4, 5};
    if ((NSUInteger)featureSet >= sizeof(kFamilies)) return NO;
    return a840SupportsFamilyForCaller((NSInteger)(1000u + kFamilies[(NSUInteger)featureSet]),
                                       __builtin_return_address(0));
}
- (BOOL)supportsPrimitiveType:(NSUInteger)type
{
    return type <= 4u;
}

- (BOOL)supportsTextureSampleCount:(NSUInteger)sampleCount
{
    return a840_sys_supports_sample_count((uint32_t)sampleCount) ? YES : NO;
}

- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count
{
    return count == 1u;
}

- (BOOL)supportsTextureWriteRoundingMode:(NSUInteger)mode
{
    return mode <= 2u;
}

- (BOOL)supportsRasterizationRateMapWithLayerCount:(NSUInteger)layerCount
{
    (void)layerCount;
    return NO;
}

- (BOOL)hasUnifiedMemory { return self.systemCaps.has_unified_memory ? YES : NO; }
- (BOOL)isLowPower { return NO; }
/* Private iOS 27 Metal SPI limits & flags (aligned with iOS 27 system capability contract). */
- (NSUInteger)gpuCoreCount { return 8u; }
- (NSUInteger)maxVertexAmplificationCount { return 1u; }
- (NSUInteger)minConstantBufferAlignmentBytes { return 4u; }
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes { return A840_SYS_IOSURFACE_RO_ALIGN; }
- (NSUInteger)deviceLinearTextureAlignmentBytes { return A840_SYS_IOSURFACE_RO_ALIGN; }
- (NSUInteger)linearTextureAlignmentBytes { return A840_SYS_IOSURFACE_RO_ALIGN; }
- (NSUInteger)maxVertexBuffers { return 31u; }
- (NSUInteger)maxFragmentBuffers { return 31u; }
- (NSUInteger)maxComputeBuffers { return 31u; }
- (NSUInteger)maxTileBuffers { return 0u; }
- (NSUInteger)maxVertexTextures { return 128u; }
- (NSUInteger)maxFragmentTextures { return 128u; }
- (NSUInteger)maxComputeTextures { return 128u; }
- (NSUInteger)maxTileTextures { return 0u; }
- (NSUInteger)maxVertexSamplers { return 16u; }
- (NSUInteger)maxFragmentSamplers { return 16u; }
- (NSUInteger)maxComputeSamplers { return 16u; }
- (NSUInteger)maxTileSamplers { return 0u; }
- (NSUInteger)maxComputeLocalMemorySizes { return 31u; }
- (NSUInteger)maxComputeThreadgroupMemory { return (NSUInteger)self.systemCaps.max_threadgroup_memory_bytes; }
- (NSUInteger)maxComputeThreadgroupMemoryAlignmentBytes { return 16u; }
- (NSUInteger)maxPredicatedNestingDepth { return 0u; }
- (NSUInteger)maxRasterizationRateLayerCount { return 0u; }
- (NSUInteger)maxTextureWidth1D { return 16384u; }
- (NSUInteger)maxTextureWidth2D { return 16384u; }
- (NSUInteger)maxTextureHeight2D { return 16384u; }
- (NSUInteger)maxTextureWidth3D { return 2048u; }
- (NSUInteger)maxTextureHeight3D { return 2048u; }
- (NSUInteger)maxTextureDepth3D { return 2048u; }
- (NSUInteger)maxTextureDimensionCube { return 16384u; }
- (NSUInteger)maxTextureLayers { return 2048u; }
- (NSUInteger)maxTotalComputeThreadsPerThreadgroup { return A840_LIMIT_THREADSIZE_BASE * A840_LIMIT_MAX_WAVES; }
- (NSUInteger)maxViewportCount { return 16u; }
- (BOOL)isFramebufferReadSupported { return YES; }
/* sys026: match sys018/sys019 (0/2 MapKit faults) & upstream NativeMetal:15935 (NO);
 * QuartzCore/RenderBox/Liquid Glass use isFramebufferReadSupported=YES. */
- (BOOL)supportsProgrammableBlending { return NO; }
- (BOOL)isLargeMRTSupported { return YES; }
- (BOOL)isRGB10A2GammaSupported { return NO; }
- (BOOL)supportsBufferWithAddressRanges { return NO; }
- (BOOL)supportsBufferWithIOSurface { return NO; }
- (BOOL)supportsCommandBufferJump { return NO; }
- (BOOL)supportsComputeCompressedTextureWrite { return NO; }
- (BOOL)supportsConditionalLoadStore { return NO; }
/* sys026: match sys018/sys019 (0/2 MapKit faults); encoder methods remain implemented. */
- (BOOL)supportsDynamicAttributeStride { return NO; }
- (BOOL)supportsExtendedXR10Formats { return NO; }
- (BOOL)supportsYCBCRFormats12 { return NO; }
- (BOOL)supportsYCBCRPackedFormats12 { return NO; }
- (BOOL)supportsMemorylessRenderTargets { return NO; }
- (BOOL)supportsFloat16BCubicFiltering { return NO; }
- (BOOL)supportsHeapWithAddressRanges { return NO; }
- (BOOL)supportsImageBlocks { return NO; }
- (BOOL)supportsMemoryOrderAtomics { return NO; }
- (BOOL)supportsNativeHardwareFP16 { return YES; }
- (BOOL)supportsNonSquareTileShaders { return NO; }
- (BOOL)supportsProgrammableSamplePositions { return NO; }
- (BOOL)supportsResourceDetachBacking { return NO; }
- (BOOL)supportsSharedTextureHandles { return NO; }
- (BOOL)supportsSIMDGroup { return YES; }
- (BOOL)supportsSIMDReduction { return YES; }
- (BOOL)supportsSIMDShuffleAndFill { return YES; }
- (BOOL)supportsSamplerReductionMode { return YES; }
- (BOOL)supportsTexture2DMultisampleArray { return YES; }
- (BOOL)supportsTileShaders { return NO; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isRemovable { return NO; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (BOOL)supports32BitFloatFiltering { return self.systemCaps.supports_32bit_float_filtering ? YES : NO; }
- (BOOL)supports32BitMSAA { return self.systemCaps.supports_32bit_msaa ? YES : NO; }
- (BOOL)supportsQueryTextureLOD { return self.systemCaps.supports_query_texture_lod ? YES : NO; }
- (BOOL)supportsBCTextureCompression { return NO; }
- (BOOL)supportsPullModelInterpolation { return NO; }
- (BOOL)supportsDynamicLibraries { return NO; }
- (BOOL)supportsRenderDynamicLibraries { return NO; }
- (BOOL)supportsRaytracing { return NO; }
- (BOOL)supportsPrimitiveMotionBlur { return NO; }
- (BOOL)supportsFunctionPointers { return NO; }
- (BOOL)supportsShaderBarycentricCoordinates { return NO; }
- (BOOL)areProgrammableSamplePositionsSupported { return NO; }
- (BOOL)areRasterOrderGroupsSupported { return NO; }
- (BOOL)supportsRasterOrderGroups { return NO; }
- (BOOL)areBarycentricCoordsSupported { return NO; }

/* sys026: match upstream NativeMetal:15911 (Tier1; no MTLArgumentEncoder). */
- (MTLArgumentBuffersTier)argumentBuffersSupport { return MTLArgumentBuffersTier1; }
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTier2; }
- (uint64_t)recommendedMaxWorkingSetSize { return self.systemCaps.recommended_max_working_set_bytes; }

- (NSUInteger)currentAllocatedSize
{
    if (!self.runtime) return 0u;
    a840_rt_device_lock(self.runtime);
    const NSUInteger used = (NSUInteger)a840_va_allocator_used_bytes(&self.runtime->va_alloc);
    a840_rt_device_unlock(self.runtime);
    return used;
}

- (NSUInteger)maxThreadgroupMemoryLength { return (NSUInteger)self.systemCaps.max_threadgroup_memory_bytes; }
- (NSUInteger)maxArgumentBufferSamplerCount { return 16u; }
- (NSUInteger)sparseTileSizeInBytes { return (NSUInteger)self.systemCaps.sparse_tile_bytes; }
/* Advertise 16-byte IOSurface alignment (matching AdrenoMetal PR #74 / NativeMetal 8fb1a7ef)
 * so CoreImage and IconFoundation SF Symbols (160B/288B strides) bind cleanly; surfaces whose
 * stride or plane offset is not 64-byte aligned use a transparent 64B-pitched GPU shadow texture. */
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes { return 16u; }
- (NSUInteger)iosurfaceTextureAlignmentBytes { return 16u; }
- (uint64_t)dedicatedMemorySize { return 0u; }
- (uint64_t)sharedMemorySize { return self.systemCaps.recommended_max_working_set_bytes; }
- (NSUInteger)maxColorAttachments { return (NSUInteger)self.systemCaps.max_color_attachments; }
- (NSUInteger)maxVertexAttributes { return (NSUInteger)self.systemCaps.max_vertex_attributes; }

- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format
{
    (void)format;
    return A840_SYS_IOSURFACE_RO_ALIGN;
}

- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format
{
    (void)format;
    return A840_SYS_IOSURFACE_RO_ALIGN;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                 iosurface:(IOSurfaceRef)iosurface
                                     plane:(NSUInteger)plane
{
    if (!descriptor || !iosurface || !self.systemFrontend) return nil;
    if (descriptor.width == 0u || descriptor.height == 0u ||
        descriptor.width > UINT32_MAX || descriptor.height > UINT32_MAX) {
        return nil;
    }

    const size_t planeCount = IOSurfaceGetPlaneCount(iosurface);
    if (planeCount > 0u && plane >= planeCount) return nil;

    A840SysIOSurfaceDesc sdesc{};
    sdesc.iosurface_id = (uint64_t)IOSurfaceGetID(iosurface);
    sdesc.plane_index = (uint32_t)plane;
    sdesc.mtl_pixel_format = (uint32_t)descriptor.pixelFormat;
    sdesc.ycbcr_format = detectIOSurfaceYcbcr(iosurface, descriptor.pixelFormat);
    /* Metal descriptor.width/height are authoritative (VideoToolbox/CMCapture binds packed
     * R32Uint f=53 over NV12 Y/UV planes with descriptor.width = planeWidth/4 or /2). */
    sdesc.width = (uint32_t)descriptor.width;
    sdesc.height = (uint32_t)descriptor.height;
    const size_t iosAllocSize = IOSurfaceGetAllocSize(iosurface);
    size_t b3a8Layout[4] = {};
    const bool hasB3a8Layout = computeB3a8Planes(iosurface, iosAllocSize, b3a8Layout);
    const uint32_t backingFmt = a840_canonical_backing_pixel_format_plane(sdesc.mtl_pixel_format, (uint32_t)plane);

    sdesc.bytes_per_row = (uint32_t)(planeCount > 0u ? IOSurfaceGetBytesPerRowOfPlane(iosurface, plane)
                                                     : IOSurfaceGetBytesPerRow(iosurface));
    if (sdesc.bytes_per_row == 0u && hasB3a8Layout && plane < 2u) {
        sdesc.bytes_per_row = (uint32_t)b3a8Layout[plane == 0u ? 1u : 3u];
    }
    if (sdesc.bytes_per_row == 0u && sdesc.width > 0u) {
        const A840FormatCaps *fc = a840_format_caps_lookup(backingFmt);
        const uint32_t bpp = (fc && fc->block_bits >= 8u) ? (fc->block_bits / 8u) : ((plane == 0u) ? 4u : 1u);
        sdesc.bytes_per_row = ((sdesc.width * bpp) + 63u) & ~63u;
    }
    sdesc.alloc_size = (uint64_t)iosAllocSize;
    sdesc.usage_flags = A840_TEX_USAGE_SHADER_READ | A840_TEX_USAGE_CPU_VISIBLE;
    if (descriptor.usage & MTLTextureUsageShaderWrite) sdesc.usage_flags |= A840_TEX_USAGE_SHADER_WRITE;
    if (descriptor.usage & MTLTextureUsageRenderTarget) sdesc.usage_flags |= A840_TEX_USAGE_RENDER_TARGET;
    sdesc.is_cross_process = true;
    sdesc.for_scanout = (self.processRole == A840_SYS_ROLE_RENDER_SERVER) ||
                        ((descriptor.usage & MTLTextureUsageRenderTarget) != 0);
    sdesc.request_ubwc6 = (sdesc.ycbcr_format == A840_YCBCR_NONE) &&
                          (descriptor.storageMode == MTLStorageModePrivate);
    sdesc.framebuffer_only = false;

    void *basePtr = IOSurfaceGetBaseAddress(iosurface);
    const size_t allocSize = iosAllocSize;
    const size_t pageBytes = A840_RT_PAGE_BYTES;
    const uintptr_t baseAddr = reinterpret_cast<uintptr_t>(basePtr);
    uintptr_t planePtr = planeCount > 0u
        ? reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddressOfPlane(iosurface, plane))
        : baseAddr;
    if (hasB3a8Layout && plane < 2u && (planePtr < baseAddr || (planePtr - baseAddr) >= allocSize)) {
        planePtr = baseAddr + b3a8Layout[plane == 0u ? 0u : 2u];
    }
    const size_t planeOffset = (basePtr && planePtr >= baseAddr && (planePtr - baseAddr) < allocSize)
        ? static_cast<size_t>(planePtr - baseAddr) : 0u;
    const bool hasValidCpuSurface =
        basePtr != nullptr &&
        allocSize > 0u &&
        planePtr >= baseAddr &&
        planeOffset < allocSize;
    const bool canImportZeroCopy =
        hasValidCpuSurface &&
        (baseAddr & (pageBytes - 1u)) == 0u &&
        (planeOffset % 64u) == 0u &&
        (sdesc.bytes_per_row % 64u) == 0u;
    sdesc.external_backing = hasValidCpuSurface;

    A840SysSurfaceHandle surfHandle = A840_SYS_INVALID_HANDLE;
    A840SysSurfaceInfo surfInfo{};
    const A840SysStatus bindSt = a840_sys_bind_iosurface(self.systemFrontend, &sdesc, &surfHandle, &surfInfo);
    if (bindSt != A840_SYS_OK) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840SURF bind st=%d f=%u %ux%u p=%u/%zu r=%u",
                 (int)bindSt, sdesc.mtl_pixel_format, sdesc.width, sdesc.height,
                 sdesc.plane_index, planeCount, sdesc.bytes_per_row);
        a840diag::reportText(msg);
        return nil;
    }

    A840RtTextureDesc rtdesc{};
    rtdesc.mtl_pixel_format = backingFmt;
    rtdesc.tex_type = A840_TEX_2D;
    rtdesc.width = sdesc.width;
    rtdesc.height = sdesc.height;
    rtdesc.depth = 1u;
    rtdesc.array_layers = 1u;
    rtdesc.mip_levels = 1u;
    rtdesc.samples = 1u;
    rtdesc.tile_mode = A840_TILE_LINEAR;
    rtdesc.pitch_bytes = sdesc.bytes_per_row;
    rtdesc.usage_flags = sdesc.usage_flags;
    a840_fill_rt_swizzle_from_mtl(descriptor.swizzle, &rtdesc.custom_swizzle, rtdesc.swizzle);

    A840RtTexture *rtTex = nullptr;
    A840MTLSurfaceBoBox *surfBoBox = nil;

    const MTLTextureUsage texUsage = descriptor.usage;
    const BOOL explicitGpuWrite =
        ((texUsage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)) != 0u);

    /* Two-plane YCbCr / RGB8_420_2P composite sampling (f=500..548, plane 0):
     * QuartzCore/Camera samples plane 0 expecting 4-channel RGBA (converted RGB for 500..530,
     * or raw (Cr, Y, Cb, 1) codes for 540..548). Back with a CPU-visible linear RGBA8 texture
     * populated on demand from both IOSurface planes instead of single-channel R8Unorm. */
    size_t ycbcrChromaOff = 0u;
    size_t ycbcrChromaRow = 0u;
    BOOL useYcbcr2Plane = NO;
    if (plane == 0u && planeCount >= 2u && !explicitGpuWrite && hasValidCpuSurface &&
        a840IsTwoPlaneYcbcrFormat(sdesc.mtl_pixel_format)) {
        const uintptr_t p1Ptr = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddressOfPlane(iosurface, 1u));
        const size_t p1Row = IOSurfaceGetBytesPerRowOfPlane(iosurface, 1u);
        if (p1Ptr >= baseAddr && (p1Ptr - baseAddr) < allocSize && p1Row > 0u) {
            ycbcrChromaOff = (size_t)(p1Ptr - baseAddr);
            ycbcrChromaRow = p1Row;
            useYcbcr2Plane = YES;
        }
    }

    A840RtStatus importBoSt = A840_RT_UNSUPPORTED;
    A840RtStatus importTexSt = A840_RT_UNSUPPORTED;
    const NSUInteger descRotation = readTextureDescriptorRotation(descriptor);
    BOOL needsRowShadow = NO;
    BOOL ycbcrGpuBacked = NO;
    BOOL rotatedGpuBacked = NO;
    uint32_t rotStoredW = rtdesc.width;
    uint32_t rotStoredH = rtdesc.height;
    if (!useYcbcr2Plane && descRotation >= 1u && descRotation <= 4u && plane == 0u && planeCount <= 1u &&
        canImportZeroCopy && [self ensureRotateComputePlan:nil descriptor:nil]) {
        const A840FormatCaps *rfc = a840_format_caps_lookup(backingFmt);
        const uint32_t rbpp = (rfc && (rfc->flags & A840_FORMAT_COMPRESSED) == 0u) ? (rfc->block_bits / 8u) : 0u;
        const bool quarterTurn = (descRotation == 1u || descRotation == 3u || descRotation == 4u);
        rotStoredW = quarterTurn ? rtdesc.height : rtdesc.width;
        rotStoredH = quarterTurn ? rtdesc.width : rtdesc.height;
        if ((rbpp == 4u || rbpp == 8u || rbpp == 16u) &&
            (planeOffset & 3u) == 0u && (sdesc.bytes_per_row & 3u) == 0u &&
            sdesc.bytes_per_row >= rotStoredW * rbpp &&
            planeOffset + (size_t)rotStoredH * (size_t)sdesc.bytes_per_row <= allocSize) {
            const uint64_t alignedAlloc = ((uint64_t)allocSize + pageBytes - 1u) & ~(uint64_t)(pageBytes - 1u);
            surfBoBox = [self acquireOrImportSurfaceBoForIOSurface:iosurface
                                                           basePtr:basePtr
                                                      alignedAlloc:alignedAlloc
                                                       gpuWritable:YES
                                                  explicitGpuWrite:YES
                                                         outStatus:&importBoSt];
            if (surfBoBox && surfBoBox.native) {
                rtTex = [self acquirePooledRotatedTextureWidth:rtdesc.width
                                                        height:rtdesc.height
                                                        format:backingFmt];
                if (rtTex) {
                    rotatedGpuBacked = YES;
                    static std::atomic<uint32_t> gRotLogCount{0u};
                    const uint32_t rn = gRotLogCount.fetch_add(1u, std::memory_order_relaxed);
                    if (rn < 8u) {
                        char rmsg[128] = {};
                        snprintf(rmsg, sizeof(rmsg), "A840ROT#%u rot=%u %ux%u -> %ux%u r=%u f=%u",
                                 rn, (unsigned)descRotation, rtdesc.width, rtdesc.height,
                                 rotStoredW, rotStoredH, (unsigned)sdesc.bytes_per_row, backingFmt);
                        a840diag::reportText(rmsg);
                    }
                } else {
                    [self releaseSurfaceBoBox:surfBoBox];
                    surfBoBox = nil;
                }
            }
        }
    }
    if (rotatedGpuBacked) {
        /* Handled by zero-copy IOSurface BO + pooled LINEAR GPU backing + rotate_surface compute. */
    } else if (useYcbcr2Plane) {
        /* Wave 36: prefer zero-copy GPU compute conversion + pooled GPU-only RGBA8Unorm texture
         * (~0.25 ms on Adreno 840 GPU vs ~500 ms scalar CPU loop). */
        if (canImportZeroCopy && [self ensureYcbcrComputePlan:nil descriptor:nil]) {
            const uint64_t alignedAlloc = ((uint64_t)allocSize + pageBytes - 1u) & ~(uint64_t)(pageBytes - 1u);
            surfBoBox = [self acquireOrImportSurfaceBoForIOSurface:iosurface
                                                           basePtr:basePtr
                                                      alignedAlloc:alignedAlloc
                                                       gpuWritable:YES
                                                  explicitGpuWrite:NO
                                                         outStatus:&importBoSt];
            if (surfBoBox && surfBoBox.native) {
                rtTex = [self acquirePooledYcbcrTextureWidth:rtdesc.width
                                                      height:rtdesc.height
                                                      format:(uint32_t)MTLPixelFormatRGBA8Unorm];
                if (rtTex) {
                    ycbcrGpuBacked = YES;
                } else {
                    [self releaseSurfaceBoBox:surfBoBox];
                    surfBoBox = nil;
                }
            }
        }
        if (!rtTex) {
            /* CPU fallback only for unaligned IOSurfaces or builds without embedded YCbCr metallib. */
            rtdesc.mtl_pixel_format = a840IsTwoPlaneYcbcrSrgbFormat(sdesc.mtl_pixel_format)
                ? (uint32_t)MTLPixelFormatRGBA8Unorm_sRGB
                : (uint32_t)MTLPixelFormatRGBA8Unorm;
            rtdesc.pitch_bytes = 0u;
            rtdesc.usage_flags = A840_TEX_USAGE_SHADER_READ | A840_TEX_USAGE_CPU_VISIBLE;
            const A840RtStatus texSt = a840_rt_texture_create(self.runtime, &rtdesc, &rtTex);
            if (texSt != A840_RT_OK) {
                char msg[128] = {};
                snprintf(msg, sizeof(msg), "A840SURF ycbcr st=%d f=%u %ux%u",
                         (int)texSt, sdesc.mtl_pixel_format, rtdesc.width, rtdesc.height);
                a840diag::reportText(msg);
                (void)a840_sys_unbind_iosurface(self.systemFrontend, surfHandle);
                return nil;
            }
        }
        static std::atomic<uint32_t> gYcbcrLogCount{0u};
        const uint32_t n = gYcbcrLogCount.fetch_add(1u, std::memory_order_relaxed);
        if (n < 8u) {
            char ymsg[128] = {};
            snprintf(ymsg, sizeof(ymsg), "A840YCBCR#%u gpu=%d f=%u os=%08x %ux%u y=%zu/%u uv=%zu/%zu",
                     n, ycbcrGpuBacked ? 1 : 0, sdesc.mtl_pixel_format,
                     (unsigned)IOSurfaceGetPixelFormat(iosurface),
                     rtdesc.width, rtdesc.height, planeOffset, sdesc.bytes_per_row,
                     ycbcrChromaOff, ycbcrChromaRow);
            a840diag::reportText(ymsg);
        }
    } else if (canImportZeroCopy) {
        const uint64_t alignedAlloc = ((uint64_t)allocSize + pageBytes - 1u) & ~(uint64_t)(pageBytes - 1u);
        /* For multi-plane surfaces (Camera/VideoToolbox NV12/P010) and WebKit/Safari processes
         * (com.apple.WebKit.GPU frequently binds the same single-plane IOSurface as both ShaderRead
         * and RenderTarget concurrently), import RW first so views share one RW BO without RO/RW
         * aliasClass conflict (0xe00002c2 / bo=9), while keeping single-plane coherent RO idle LRU
         * intact for backboardd, SpringBoard, and all other apps/tests. */
        const char *pn = getprogname();
        const BOOL isWebKit = (pn != nullptr) && (strncmp(pn, "com.apple.WebKit", 16) == 0 ||
                                                  strcmp(pn, "MobileSafari") == 0 ||
                                                  strcmp(pn, "SafariViewService") == 0);
        const BOOL gpuWritable = (texUsage == MTLTextureUsageUnknown) || explicitGpuWrite ||
                                 (planeCount >= 2u) || isWebKit;
        surfBoBox = [self acquireOrImportSurfaceBoForIOSurface:iosurface
                                                       basePtr:basePtr
                                                  alignedAlloc:alignedAlloc
                                                   gpuWritable:gpuWritable
                                              explicitGpuWrite:explicitGpuWrite
                                                     outStatus:&importBoSt];
        if (surfBoBox && surfBoBox.native) {
            importTexSt = a840_rt_texture_create_on_buffer(
                self.runtime, surfBoBox.native, (uint64_t)planeOffset, &rtdesc, &rtTex);
            if (importTexSt != A840_RT_OK) {
                rtTex = nullptr;
                [self releaseSurfaceBoBox:surfBoBox];
                surfBoBox = nil;
            }
        }
    }
    if (!rtTex) {
        if (canImportZeroCopy) {
            char nmsg[128] = {};
            snprintf(nmsg, sizeof(nmsg), "A840SURF nocopy c=1 bo=%d tx=%d f=%u %ux%u r=%u",
                     (int)importBoSt, (int)importTexSt,
                     rtdesc.mtl_pixel_format, rtdesc.width, rtdesc.height, rtdesc.pitch_bytes);
            a840diag::reportText(nmsg);
        }
        /* Let runtime compute 64B-aligned GPU pitch for shadow backing (handles 16B/32B IOSurface rows). */
        rtdesc.pitch_bytes = 0u;
        rtdesc.usage_flags |= A840_TEX_USAGE_CPU_VISIBLE;
        const A840RtStatus texSt = a840_rt_texture_create(self.runtime, &rtdesc, &rtTex);
        if (texSt != A840_RT_OK) {
            char msg[128] = {};
            snprintf(msg, sizeof(msg), "A840SURF tex st=%d f=%u %ux%u r=%u",
                     (int)texSt, rtdesc.mtl_pixel_format, rtdesc.width, rtdesc.height, sdesc.bytes_per_row);
            a840diag::reportText(msg);
            (void)a840_sys_unbind_iosurface(self.systemFrontend, surfHandle);
            return nil;
        }
        needsRowShadow = hasValidCpuSurface ? YES : NO;
    }

    A840MTLTexture *tex = [[A840MTLTexture alloc] initWithOwner:self
                                                         native:rtTex
                                                     descriptor:descriptor
                                                      iosurface:iosurface
                                                          plane:plane
                                                  surfaceHandle:surfHandle];
    if (tex && surfBoBox) {
        tex.surfaceBoBox = surfBoBox;
    } else if (surfBoBox) {
        [self releaseSurfaceBoBox:surfBoBox];
    }
    if (tex && useYcbcr2Plane) {
        [tex configureYcbcr2PlaneFormat:sdesc.mtl_pixel_format
                                 ostype:IOSurfaceGetPixelFormat(iosurface)
                             lumaOffset:planeOffset
                                lumaRow:sdesc.bytes_per_row
                           chromaOffset:ycbcrChromaOff
                              chromaRow:ycbcrChromaRow
                                 matrix:readIOSurfaceYcbcrMatrix(iosurface)
                              gpuBacked:ycbcrGpuBacked];
    } else if (tex && rotatedGpuBacked) {
        [tex configureRotatedSurfaceRotation:descRotation
                                 planeOffset:planeOffset
                                    rowBytes:sdesc.bytes_per_row
                                 storedWidth:rotStoredW
                                storedHeight:rotStoredH];
    } else if (tex && needsRowShadow) {
        [tex configureRowShadowPlaneOffset:planeOffset rowBytes:sdesc.bytes_per_row];
    }
    if (tex && plane == 0u && isB3a8Surface(iosurface) &&
        (sdesc.mtl_pixel_format == 550u || sdesc.mtl_pixel_format == 551u) &&
        canImportZeroCopy) {
        size_t p1Row = planeCount >= 2u ? IOSurfaceGetBytesPerRowOfPlane(iosurface, 1u) : 0u;
        uintptr_t p1Ptr = planeCount >= 2u
            ? reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddressOfPlane(iosurface, 1u))
            : 0u;
        size_t p1Off = (p1Ptr >= baseAddr && (p1Ptr - baseAddr) < allocSize) ? (size_t)(p1Ptr - baseAddr) : 0u;
        if (hasB3a8Layout) {
            if (p1Off == 0u) p1Off = b3a8Layout[2];
            if (p1Row == 0u) p1Row = b3a8Layout[3];
        }
        if (p1Off > 0u && p1Row > 0u) {
            [tex configureB3a8Plane0Offset:(size_t)(planePtr - baseAddr)
                                 plane0Row:sdesc.bytes_per_row
                              plane1Offset:p1Off
                                 plane1Row:p1Row];
        }
    }
    return tex;
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)descriptor
{
    if (!descriptor) return nil;
    return [[A840MTLDepthStencilState alloc] initWithOwner:self descriptor:descriptor];
}

- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCommandBufferCount
{
    return [[A840MTLCommandQueue alloc] initWithOwner:self maxCommandBufferCount:maxCommandBufferCount];
}

- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)descriptor
{
    const NSUInteger maxCount = descriptor ? descriptor.maxCommandBufferCount : 64u;
    return [[A840MTLCommandQueue alloc] initWithOwner:self maxCommandBufferCount:maxCount];
}

- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor
{
    if (!descriptor || descriptor.size == 0u) return nil;
    return [[A840MTLHeap alloc] initWithOwner:self descriptor:descriptor];
}

- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
    (void)options;
    const NSUInteger align = A840_HEAP_MIN_ALIGN_BYTES;
    const NSUInteger size = (length + align - 1u) & ~(align - 1u);
    return MTLSizeAndAlign{size, align};
}

- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc
{
    if (!desc || !desc.width || !desc.height) return MTLSizeAndAlign{0u, A840_RT_PAGE_BYTES};
    const uint32_t backingFmt = a840_canonical_backing_pixel_format((uint32_t)desc.pixelFormat);
    const A840FormatCaps *caps = a840_format_caps_lookup(backingFmt);
    const uint32_t samples = (uint32_t)(desc.sampleCount ? desc.sampleCount : 1u);
    const uint32_t mips = (uint32_t)(desc.mipmapLevelCount ? desc.mipmapLevelCount : 1u);
    const uint32_t depth = (uint32_t)(desc.depth ? desc.depth : 1u);
    uint32_t layers = (uint32_t)(desc.arrayLength ? desc.arrayLength : 1u);
    if (desc.textureType == MTLTextureTypeCube || desc.textureType == MTLTextureTypeCubeArray) layers *= 6u;
    const uint32_t slices = (desc.textureType == MTLTextureType3D) ? depth : layers;
    const bool isDs = caps && ((caps->flags & (A840_FORMAT_DEPTH | A840_FORMAT_STENCIL)) != 0u);
    const bool tiled = isDs || samples > 1u;
    const uint32_t bw = (caps && caps->block_width) ? caps->block_width : 1u;
    const uint32_t bh = (caps && caps->block_height) ? caps->block_height : 1u;
    const uint32_t elemB = caps ? (((caps->flags & A840_FORMAT_SEPARATE_DEPTH_STENCIL_PLANES) != 0u)
                                       ? 4u : (caps->block_bits / 8u)) : 4u;
    uint64_t pAlign = 64u, rAlign = 1u;
    if (tiled) {
        const uint32_t effCpp = elemB * samples;
        if (caps && (caps->flags & A840_FORMAT_COMPRESSED) != 0u) { pAlign = 256u; rAlign = 16u; }
        else if (effCpp <= 1u || (samples == 1u && caps && (caps->flags & A840_FORMAT_R8G8_FAULTY_FAST_CLEAR_QUIRK) != 0u)) { pAlign = 128u; rAlign = 32u; }
        else if (effCpp == 2u) { pAlign = 256u; rAlign = 16u; }
        else { uint32_t fl = 0u, t = effCpp; while (t > 1u) { t >>= 1u; fl++; } pAlign = UINT64_C(1) << (6u + fl); rAlign = 16u; }
    }
    const uint64_t bx0 = ((uint64_t)desc.width + bw - 1u) / bw;
    const uint64_t pitch0 = ((bx0 * elemB * samples) + pAlign - 1u) & ~(pAlign - 1u);
    uint64_t chain = 0u;
    for (uint32_t l = 0u; l < mips; ++l) {
        const uint64_t lh = ((uint64_t)desc.height >> l) ? ((uint64_t)desc.height >> l) : 1u;
        const uint64_t by = (lh + bh - 1u) / bh;
        const uint64_t pr = (pitch0 >> l) ? (pitch0 >> l) : 1u;
        const uint64_t lp = (pr + pAlign - 1u) & ~(pAlign - 1u);
        uint64_t lr = tiled ? ((by + rAlign - 1u) & ~(rAlign - 1u)) : by;
        if (!tiled && mips > 1u && l == mips - 1u) lr = (lr + 3u) & ~UINT64_C(3);
        chain += lp * lr;
    }
    uint64_t total = ((chain + A840_RT_PAGE_BYTES - 1u) & ~(uint64_t)(A840_RT_PAGE_BYTES - 1u)) * slices;
    if (caps && (caps->flags & A840_FORMAT_SEPARATE_DEPTH_STENCIL_PLANES) != 0u) {
        const uint64_t spAlign = (samples <= 1u) ? 128u : 256u;
        const uint64_t srAlign = (samples <= 1u) ? 32u : 16u;
        const uint64_t sp0 = (((uint64_t)desc.width * samples) + spAlign - 1u) & ~(spAlign - 1u);
        uint64_t sChain = 0u;
        for (uint32_t l = 0u; l < mips; ++l) {
            const uint64_t lh = ((uint64_t)desc.height >> l) ? ((uint64_t)desc.height >> l) : 1u;
            const uint64_t pr = (sp0 >> l) ? (sp0 >> l) : 1u;
            const uint64_t lp = (pr + spAlign - 1u) & ~(spAlign - 1u);
            const uint64_t lr = (lh + srAlign - 1u) & ~(srAlign - 1u);
            sChain += lp * lr;
        }
        total += ((sChain + A840_RT_PAGE_BYTES - 1u) & ~(uint64_t)(A840_RT_PAGE_BYTES - 1u)) * slices;
    }
    const NSUInteger aligned = (NSUInteger)((total + A840_RT_PAGE_BYTES - 1u) & ~(uint64_t)(A840_RT_PAGE_BYTES - 1u));
    return MTLSizeAndAlign{aligned ? aligned : A840_RT_PAGE_BYTES, A840_RT_PAGE_BYTES};
}

- (id<MTLEvent>)newEvent
{
    return [[A840MTLEvent alloc] initWithOwner:self];
}

- (id<MTLSharedEvent>)newSharedEvent
{
    return [[A840MTLSharedEvent alloc] initWithOwner:self initialValue:0u machPort:0u];
}

- (id<MTLSharedEvent>)newSharedEventWithOptions:(NSUInteger)options
{
    (void)options;
    return [self newSharedEvent];
}

- (id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)sharedEventHandle
{
    if (!sharedEventHandle) return nil;
    A840MTLSharedEvent *existing = [A840MTLSharedEvent lookupSharedEventForHandle:sharedEventHandle];
    if (existing) return existing;
    return [[A840MTLSharedEvent alloc] initWithOwner:self handle:sharedEventHandle];
}
- (id<MTLSharedEvent>)newSharedEventWithMachPort:(uint32_t)machPort
{
    A840MTLSharedEvent *existing = [A840MTLSharedEvent lookupSharedEventForPort:machPort];
    if (existing) return existing;
    return [[A840MTLSharedEvent alloc] initWithOwner:self initialValue:0u machPort:machPort];
}
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)samplingPoint { (void)samplingPoint; return NO; }
- (NSArray<id<MTLCounterSet>> *)counterSets { return @[]; }

- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)descriptor
                                                       maxCommandCount:(NSUInteger)maxCount
                                                               options:(MTLResourceOptions)options
{
    if (!descriptor || maxCount == 0u || maxCount > UINT32_MAX) return nil;
    return [[A840MTLIndirectCommandBuffer alloc] initWithOwner:self
                                                    descriptor:descriptor
                                               maxCommandCount:maxCount
                                                       options:options];
}

- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)descriptor
                                                 error:(NSError **)error
{
    return [[A840MTLBinaryArchive alloc] initWithOwner:self descriptor:descriptor error:error];
}

- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error
{
    return [A840MTLStitchedLibraryLoader libraryWithDispatchData:data device:self error:error];
}

- (id<MTLLibrary>)newLibraryWithFile:(NSString *)filepath error:(NSError **)error
{
    if (!filepath.length) {
        if (error) *error = a840_metal_error(A840_RT_INVALID_ARG, @"Library filepath is required");
        return nil;
    }
    return [self newLibraryWithURL:[NSURL fileURLWithPath:filepath] error:error];
}

- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source
                               options:(MTLCompileOptions *)options
                                 error:(NSError **)error
{
    return [A840MTLStitchedLibraryLoader libraryWithSource:source options:options device:self error:error];
}

- (void)newLibraryWithSource:(NSString *)source
                     options:(MTLCompileOptions *)options
           completionHandler:(MTLNewLibraryCompletionHandler)completionHandler
{
    if (!completionHandler) return;
    NSError *err = nil;
    id<MTLLibrary> lib = [self newLibraryWithSource:source options:options error:&err];
    completionHandler(lib, err);
}

- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                                             error:(NSError **)error
{
    return [A840MTLStitchedLibraryLoader libraryWithStitchedDescriptor:descriptor device:self error:error];
}

- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                          destinationBinaryArchive:(id<MTLBinaryArchive>)archive
                                             error:(NSError **)error
{
    (void)archive;
    return [self newLibraryWithStitchedDescriptor:descriptor error:error];
}

- (void)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                       completionHandler:(MTLNewLibraryCompletionHandler)completionHandler
{
    if (!completionHandler) return;
    NSError *err = nil;
    id<MTLLibrary> lib = [self newLibraryWithStitchedDescriptor:descriptor error:&err];
    completionHandler(lib, err);
}

- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error
{
    NSURL *url = [bundle URLForResource:@"default" withExtension:@"metallib"];
    if (!url) {
        if (error) *error = a840_metal_error(A840_RT_INVALID_ARG, @"Bundle contains no default.metallib");
        return nil;
    }
    return [self newLibraryWithURL:url error:error];
}

- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer
                                   length:(NSUInteger)length
                                  options:(MTLResourceOptions)options
                              deallocator:(void (^)(void *pointer, NSUInteger length))deallocator
{
    /* NativeMetal PR #3: accept arbitrary non-4KiB-aligned pointers and lengths via enclosing-page
     * host_import + linear subview (fixes iconservicesagent blank icons / silent zero buffers). */
    if (!pointer || !length) return nil;
    const uintptr_t rawAddr = reinterpret_cast<uintptr_t>(pointer);
    const uintptr_t pageMask = static_cast<uintptr_t>(A840_RT_PAGE_BYTES) - 1u;
    const uintptr_t pageBase = rawAddr & ~pageMask;
    const uint64_t headSlack = static_cast<uint64_t>(rawAddr - pageBase);
    if (headSlack > UINT64_MAX - static_cast<uint64_t>(length)) return nil;
    const uint64_t span = headSlack + static_cast<uint64_t>(length);
    if (span > UINT64_MAX - static_cast<uint64_t>(pageMask)) return nil;
    const uint64_t pinBytes = (span + static_cast<uint64_t>(pageMask)) & ~static_cast<uint64_t>(pageMask);

    A840RtBufferDesc rootDesc{};
    rootDesc.size_bytes = (headSlack == 0u) ? static_cast<uint64_t>(length) : pinBytes;
    rootDesc.alignment = A840_RT_PAGE_BYTES;
    rootDesc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_WRITE | A840_BUF_USAGE_CPU_VISIBLE;
    rootDesc.host_import = true;
    rootDesc.host_ptr = reinterpret_cast<void *>(pageBase);

    A840RtBuffer *rootBo = nullptr;
    A840RtStatus st = a840_rt_buffer_create(self.runtime, &rootDesc, &rootBo);
    if (st != A840_RT_OK) {
        [self purgeIdleSurfaceBoCache];
        st = a840_rt_buffer_create(self.runtime, &rootDesc, &rootBo);
    }
    if (st != A840_RT_OK) {
        /* Retry read-only import if enclosing pages are mapped read-only (e.g. mmap RO asset). */
        rootDesc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_CPU_VISIBLE;
        st = a840_rt_buffer_create(self.runtime, &rootDesc, &rootBo);
    }

    A840RtBuffer *buffer = nullptr;
    if (st == A840_RT_OK && rootBo) {
        if (headSlack == 0u) {
            buffer = rootBo;
        } else {
            if (a840_rt_buffer_create_subview(self.runtime, rootBo, headSlack,
                                              static_cast<uint64_t>(length), &buffer) != A840_RT_OK) {
                buffer = nullptr;
            }
            a840_rt_buffer_release(rootBo);
        }
    }
    if (!buffer) {
        A840RtBufferDesc fbDesc{};
        fbDesc.size_bytes = length;
        fbDesc.alignment = A840_RT_PAGE_BYTES;
        fbDesc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_WRITE | A840_BUF_USAGE_CPU_VISIBLE;
        fbDesc.host_import = false;
        fbDesc.host_ptr = nullptr;
        if (a840_rt_buffer_create(self.runtime, &fbDesc, &buffer) != A840_RT_OK || !buffer) {
            return nil;
        }
        (void)a840_rt_buffer_write(buffer, 0u, pointer, length);
    }
    return [[A840MTLBuffer alloc] initWithOwner:self
                                         native:buffer
                                        options:options
                                  noCopyPointer:pointer
                                    deallocator:deallocator];
}

@end
#pragma clang diagnostic pop
