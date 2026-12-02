/* SPDX-License-Identifier: MIT */
/* Apple SDK and arm64e linkage are qualified by Mac CI.
 * Wave 12.1 iOS 27 full-system zero-fallback Metal plugin bundle entry:
 *   IOAcceleratorES -> MetalPluginName -> NSBundle -> principal class ->
 *   NativeAdrenoMetalDevice : _MTLDevice -initWithAcceleratorPort:
 * Gated strictly on sibling NativeAdrenoMetal.publish marker; zero fallback. */
#import <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#import "A840MTLDevice.h"
#import "A840MTLDiagnostics.h"
#import "A840MTLPipelineProvider.h"
#import "A840MTLScanoutBridge.h"
#import "A840MTLSystemSPI.h"
#include "Adreno840Regs.h"
#include "AdrenoCompileABI.h"
#include "a840_emit_ops.h"
#include "a840_gfx_bind_sds.h"
#include "a840_ir3_io_info.h"
#include "gen/a840_bitfields.h"
#include "../core/a840_production_router.h"
#include "../core/a840_runtime_cmd.h"
#include "../core/a840_runtime_device.h"
#include "../core/a840_system_frontend_core.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if TARGET_OS_OSX
@interface IOGPUMetalDevice : NSObject
@end
@interface NativeAdrenoMetalDevice : IOGPUMetalDevice
- (id)initWithAcceleratorPort:(unsigned)port;
@end
#else
@interface NativeAdrenoMetalDevice : _MTLDevice
- (id)initWithAcceleratorPort:(unsigned)port;
@end
#endif

namespace {

constexpr uint32_t kNativeOpenType = 16711u; /* 'AG' */

static void a840SetQuartzCoreEdrEnv(void)
{
    /* Match iPhone 24A446 public display policy (zero raw offsets): hold EDR headroom at 1
     * so QuartzCore stays on 8-bit linear BGRA scanout and does not emit XR10/luma_boost passes. */
    setenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION", "1", 1);
    setenv("CA_DISPLAY_EDR_HEADROOM", "1", 1);
    setenv("CA_FP16_MIN_HEADROOM", "1e30", 1);
    setenv("CA_ALLOW_EDR_MIRRORING", "0", 1);
}

__attribute__((constructor))
static void a840EarlyQuartzCoreEnvConstructor(void)
{
    a840SetQuartzCoreEdrEnv();
}

static BOOL resolveSiblingPath(const char *siblingName, char *outPath, size_t outCap)
{
    if (!siblingName || !outPath || outCap == 0u) return NO;
    Dl_info info{};
    if (!dladdr(reinterpret_cast<const void *>(&resolveSiblingPath), &info) || !info.dli_fname) {
        return NO;
    }
    snprintf(outPath, outCap, "%s", info.dli_fname);
    char *slash = strrchr(outPath, '/');
    if (!slash) return NO;
    *slash = '\0';
    slash = strrchr(outPath, '/');
    if (!slash) return NO;
    snprintf(slash + 1, outCap - static_cast<size_t>((slash + 1) - outPath), "%s", siblingName);
    return access(outPath, R_OK) == 0 ? YES : NO;
}

static BOOL isProcessAllowedByClientsFile(const char *procName)
{
    if (!procName || !procName[0]) return NO;
    char clientsPath[1024] = {};
    if (!resolveSiblingPath("NativeAdrenoMetal.clients", clientsPath, sizeof(clientsPath))) {
        return YES;
    }
    /* Match working NativeAdrenoMetalPlugin.mm: when no explicit .clients allowlist
     * is deployed, allow all client processes (PosterBoard, CollectionsPoster,
     * UnityPoster, SBRendererService, SpringBoard, Apps) to open native Adreno Metal. */
    FILE *f = fopen(clientsPath, "r");
    if (!f) return YES;
    char text[1024] = {};
    const size_t n = fread(text, 1u, sizeof(text) - 1u, f);
    fclose(f);
    text[n] = '\0';
    char *save = nullptr;
    for (char *tok = strtok_r(text, " ,\t\r\n", &save); tok; tok = strtok_r(nullptr, " ,\t\r\n", &save)) {
        if (strcmp(tok, "*") == 0 || strcmp(tok, procName) == 0) return YES;
        const size_t len = strlen(tok);
        if (len > 0u && tok[len - 1u] == '*' && strncmp(procName, tok, len - 1u) == 0) return YES;
    }
    return NO;
}

static BOOL resolvePublishPolicy(A840SysPublishPolicy *outPolicy)
{
    if (!outPolicy) return NO;
    Dl_info info{};
    if (!dladdr(reinterpret_cast<const void *>(&resolvePublishPolicy), &info) || !info.dli_fname) {
        return NO;
    }
    A840SysPublishPolicy probe{};
    (void)a840_sys_resolve_publish_marker(info.dli_fname, getprogname(), true, &probe);
    const bool markerReadable = (probe.marker_path[0] != '\0') && (access(probe.marker_path, R_OK) == 0);
    return a840_sys_resolve_publish_marker(info.dli_fname, getprogname(), markerReadable, outPolicy) == A840_SYS_OK;
}


/* ============================================================================
 * Wave 12.17 (sys018) One-Shot Silicon Self-Test Probe (A840PROBE)
 * Runs ONCE at backboardd init (< 15 ms, 2 s hard timeout per CB, zero leaks)
 * to verify 2D blit/clear, 3D alias.rt, 3D R8Unorm swizzle + consts_ubo, and
 * Compute SLM + driver_params_ubo + consts_ubo directly on Adreno 840 silicon.
 * ============================================================================ */
/* Auto-generated SPIR-V 1.0 binaries for sys018 A840PROBE silicon self-test. */

static const uint32_t kProbeTriVsSpv[134] = {
    0x07230203u, 0x00010000u, 0x00000000u, 0x0000001au, 0x00000000u, 0x00020011u, 0x00000001u, 0x0003000eu,
    0x00000000u, 0x00000001u, 0x0007000fu, 0x00000000u, 0x0000000eu, 0x6e69616du, 0x00000000u, 0x00000008u,
    0x00000009u, 0x00040047u, 0x00000008u, 0x0000000bu, 0x0000002au, 0x00040047u, 0x00000009u, 0x0000000bu,
    0x00000000u, 0x00020013u, 0x00000001u, 0x00030021u, 0x00000002u, 0x00000001u, 0x00040015u, 0x00000003u,
    0x00000020u, 0x00000000u, 0x00030016u, 0x00000004u, 0x00000020u, 0x00040017u, 0x00000005u, 0x00000004u,
    0x00000004u, 0x00040020u, 0x00000006u, 0x00000001u, 0x00000003u, 0x00040020u, 0x00000007u, 0x00000003u,
    0x00000005u, 0x0004003bu, 0x00000006u, 0x00000008u, 0x00000001u, 0x0004003bu, 0x00000007u, 0x00000009u,
    0x00000003u, 0x0004002bu, 0x00000003u, 0x0000000au, 0x00000001u, 0x0004002bu, 0x00000003u, 0x0000000bu,
    0x00000002u, 0x0004002bu, 0x00000004u, 0x0000000cu, 0x00000000u, 0x0004002bu, 0x00000004u, 0x0000000du,
    0x3f800000u, 0x00050036u, 0x00000001u, 0x0000000eu, 0x00000000u, 0x00000002u, 0x000200f8u, 0x0000000fu,
    0x0004003du, 0x00000003u, 0x00000010u, 0x00000008u, 0x000500c7u, 0x00000003u, 0x00000011u, 0x00000010u,
    0x0000000au, 0x000500c4u, 0x00000003u, 0x00000012u, 0x00000011u, 0x0000000bu, 0x00040070u, 0x00000004u,
    0x00000013u, 0x00000012u, 0x00050083u, 0x00000004u, 0x00000014u, 0x00000013u, 0x0000000du, 0x000500c7u,
    0x00000003u, 0x00000015u, 0x00000010u, 0x0000000bu, 0x000500c4u, 0x00000003u, 0x00000016u, 0x00000015u,
    0x0000000au, 0x00040070u, 0x00000004u, 0x00000017u, 0x00000016u, 0x00050083u, 0x00000004u, 0x00000018u,
    0x00000017u, 0x0000000du, 0x00070050u, 0x00000005u, 0x00000019u, 0x00000014u, 0x00000018u, 0x0000000cu,
    0x0000000du, 0x0003003eu, 0x00000009u, 0x00000019u, 0x000100fdu, 0x00010038u,
};

static const uint32_t kProbeAliasFsSpv[78] = {
    0x07230203u, 0x00010000u, 0x00000000u, 0x0000000eu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0003000eu,
    0x00000000u, 0x00000001u, 0x0006000fu, 0x00000004u, 0x0000000cu, 0x6e69616du, 0x00000000u, 0x00000006u,
    0x00030010u, 0x0000000cu, 0x00000007u, 0x00040047u, 0x00000006u, 0x0000001eu, 0x00000000u, 0x00020013u,
    0x00000001u, 0x00030021u, 0x00000002u, 0x00000001u, 0x00030016u, 0x00000003u, 0x00000020u, 0x00040017u,
    0x00000004u, 0x00000003u, 0x00000004u, 0x00040020u, 0x00000005u, 0x00000003u, 0x00000004u, 0x0004003bu,
    0x00000005u, 0x00000006u, 0x00000003u, 0x0004002bu, 0x00000003u, 0x00000007u, 0x3e800000u, 0x0004002bu,
    0x00000003u, 0x00000008u, 0x3f000000u, 0x0004002bu, 0x00000003u, 0x00000009u, 0x3f400000u, 0x0004002bu,
    0x00000003u, 0x0000000au, 0x3f800000u, 0x0007002cu, 0x00000004u, 0x0000000bu, 0x00000007u, 0x00000008u,
    0x00000009u, 0x0000000au, 0x00050036u, 0x00000001u, 0x0000000cu, 0x00000000u, 0x00000002u, 0x000200f8u,
    0x0000000du, 0x0003003eu, 0x00000006u, 0x0000000bu, 0x000100fdu, 0x00010038u,
};

static const uint32_t kProbeSwizConstsFsSpv[641] = {
    0x07230203u, 0x00010000u, 0x00000000u, 0x00000081u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0003000eu,
    0x00000000u, 0x00000001u, 0x0007000fu, 0x00000004u, 0x0000006cu, 0x6e69616du, 0x00000000u, 0x00000010u,
    0x00000011u, 0x00030010u, 0x0000006cu, 0x00000007u, 0x00040047u, 0x0000000eu, 0x00000022u, 0x00000000u,
    0x00040047u, 0x0000000eu, 0x00000021u, 0x00000000u, 0x00040047u, 0x0000000fu, 0x00000022u, 0x00000001u,
    0x00040047u, 0x0000000fu, 0x00000021u, 0x00000000u, 0x00040047u, 0x00000010u, 0x0000000bu, 0x0000000fu,
    0x00040047u, 0x00000011u, 0x0000001eu, 0x00000000u, 0x00020013u, 0x00000001u, 0x00030021u, 0x00000002u,
    0x00000001u, 0x00040015u, 0x00000003u, 0x00000020u, 0x00000000u, 0x00030016u, 0x00000004u, 0x00000020u,
    0x00040017u, 0x00000005u, 0x00000004u, 0x00000002u, 0x00040017u, 0x00000006u, 0x00000004u, 0x00000004u,
    0x00090019u, 0x00000007u, 0x00000004u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u,
    0x00000000u, 0x0002001au, 0x00000008u, 0x0003001bu, 0x00000009u, 0x00000007u, 0x00040020u, 0x0000000au,
    0x00000000u, 0x00000007u, 0x00040020u, 0x0000000bu, 0x00000000u, 0x00000008u, 0x00040020u, 0x0000000cu,
    0x00000001u, 0x00000006u, 0x00040020u, 0x0000000du, 0x00000003u, 0x00000006u, 0x0004003bu, 0x0000000au,
    0x0000000eu, 0x00000000u, 0x0004003bu, 0x0000000bu, 0x0000000fu, 0x00000000u, 0x0004003bu, 0x0000000cu,
    0x00000010u, 0x00000001u, 0x0004003bu, 0x0000000du, 0x00000011u, 0x00000003u, 0x0004002bu, 0x00000003u,
    0x00000012u, 0x00000010u, 0x0004001cu, 0x00000013u, 0x00000006u, 0x00000012u, 0x0004002bu, 0x00000004u,
    0x00000014u, 0x3f000000u, 0x0004002bu, 0x00000004u, 0x00000015u, 0x3e800000u, 0x0004002bu, 0x00000004u,
    0x00000016u, 0x3f400000u, 0x0004002bu, 0x00000004u, 0x00000017u, 0x3f800000u, 0x0007002cu, 0x00000006u,
    0x00000018u, 0x00000014u, 0x00000015u, 0x00000016u, 0x00000017u, 0x0004002bu, 0x00000004u, 0x00000019u,
    0x3f080000u, 0x0004002bu, 0x00000004u, 0x0000001au, 0x3e900000u, 0x0004002bu, 0x00000004u, 0x0000001bu,
    0x3f380000u, 0x0004002bu, 0x00000004u, 0x0000001cu, 0x3f800000u, 0x0007002cu, 0x00000006u, 0x0000001du,
    0x00000019u, 0x0000001au, 0x0000001bu, 0x0000001cu, 0x0004002bu, 0x00000004u, 0x0000001eu, 0x3f100000u,
    0x0004002bu, 0x00000004u, 0x0000001fu, 0x3ea00000u, 0x0004002bu, 0x00000004u, 0x00000020u, 0x3f300000u,
    0x0004002bu, 0x00000004u, 0x00000021u, 0x3f800000u, 0x0007002cu, 0x00000006u, 0x00000022u, 0x0000001eu,
    0x0000001fu, 0x00000020u, 0x00000021u, 0x0004002bu, 0x00000004u, 0x00000023u, 0x3f180000u, 0x0004002bu,
    0x00000004u, 0x00000024u, 0x3eb00000u, 0x0004002bu, 0x00000004u, 0x00000025u, 0x3f280000u, 0x0004002bu,
    0x00000004u, 0x00000026u, 0x3f800000u, 0x0007002cu, 0x00000006u, 0x00000027u, 0x00000023u, 0x00000024u,
    0x00000025u, 0x00000026u, 0x0004002bu, 0x00000004u, 0x00000028u, 0x3f200000u, 0x0004002bu, 0x00000004u,
    0x00000029u, 0x3ec00000u, 0x0004002bu, 0x00000004u, 0x0000002au, 0x3f200000u, 0x0004002bu, 0x00000004u,
    0x0000002bu, 0x3f800000u, 0x0007002cu, 0x00000006u, 0x0000002cu, 0x00000028u, 0x00000029u, 0x0000002au,
    0x0000002bu, 0x0004002bu, 0x00000004u, 0x0000002du, 0x3f280000u, 0x0004002bu, 0x00000004u, 0x0000002eu,
    0x3ed00000u, 0x0004002bu, 0x00000004u, 0x0000002fu, 0x3f180000u, 0x0004002bu, 0x00000004u, 0x00000030u,
    0x3f800000u, 0x0007002cu, 0x00000006u, 0x00000031u, 0x0000002du, 0x0000002eu, 0x0000002fu, 0x00000030u,
    0x0004002bu, 0x00000004u, 0x00000032u, 0x3f300000u, 0x0004002bu, 0x00000004u, 0x00000033u, 0x3ee00000u,
    0x0004002bu, 0x00000004u, 0x00000034u, 0x3f100000u, 0x0004002bu, 0x00000004u, 0x00000035u, 0x3f800000u,
    0x0007002cu, 0x00000006u, 0x00000036u, 0x00000032u, 0x00000033u, 0x00000034u, 0x00000035u, 0x0004002bu,
    0x00000004u, 0x00000037u, 0x3f380000u, 0x0004002bu, 0x00000004u, 0x00000038u, 0x3ef00000u, 0x0004002bu,
    0x00000004u, 0x00000039u, 0x3f080000u, 0x0004002bu, 0x00000004u, 0x0000003au, 0x3f800000u, 0x0007002cu,
    0x00000006u, 0x0000003bu, 0x00000037u, 0x00000038u, 0x00000039u, 0x0000003au, 0x0004002bu, 0x00000004u,
    0x0000003cu, 0x3f000000u, 0x0004002bu, 0x00000004u, 0x0000003du, 0x3f000000u, 0x0004002bu, 0x00000004u,
    0x0000003eu, 0x3f000000u, 0x0004002bu, 0x00000004u, 0x0000003fu, 0x3f800000u, 0x0007002cu, 0x00000006u,
    0x00000040u, 0x0000003cu, 0x0000003du, 0x0000003eu, 0x0000003fu, 0x0004002bu, 0x00000004u, 0x00000041u,
    0x3f080000u, 0x0004002bu, 0x00000004u, 0x00000042u, 0x3f080000u, 0x0004002bu, 0x00000004u, 0x00000043u,
    0x3ef00000u, 0x0004002bu, 0x00000004u, 0x00000044u, 0x3f800000u, 0x0007002cu, 0x00000006u, 0x00000045u,
    0x00000041u, 0x00000042u, 0x00000043u, 0x00000044u, 0x0004002bu, 0x00000004u, 0x00000046u, 0x3f100000u,
    0x0004002bu, 0x00000004u, 0x00000047u, 0x3f100000u, 0x0004002bu, 0x00000004u, 0x00000048u, 0x3ee00000u,
    0x0004002bu, 0x00000004u, 0x00000049u, 0x3f800000u, 0x0007002cu, 0x00000006u, 0x0000004au, 0x00000046u,
    0x00000047u, 0x00000048u, 0x00000049u, 0x0004002bu, 0x00000004u, 0x0000004bu, 0x3f180000u, 0x0004002bu,
    0x00000004u, 0x0000004cu, 0x3f180000u, 0x0004002bu, 0x00000004u, 0x0000004du, 0x3ed00000u, 0x0004002bu,
    0x00000004u, 0x0000004eu, 0x3f800000u, 0x0007002cu, 0x00000006u, 0x0000004fu, 0x0000004bu, 0x0000004cu,
    0x0000004du, 0x0000004eu, 0x0004002bu, 0x00000004u, 0x00000050u, 0x3f200000u, 0x0004002bu, 0x00000004u,
    0x00000051u, 0x3f200000u, 0x0004002bu, 0x00000004u, 0x00000052u, 0x3ec00000u, 0x0004002bu, 0x00000004u,
    0x00000053u, 0x3f800000u, 0x0007002cu, 0x00000006u, 0x00000054u, 0x00000050u, 0x00000051u, 0x00000052u,
    0x00000053u, 0x0004002bu, 0x00000004u, 0x00000055u, 0x3f280000u, 0x0004002bu, 0x00000004u, 0x00000056u,
    0x3f280000u, 0x0004002bu, 0x00000004u, 0x00000057u, 0x3eb00000u, 0x0004002bu, 0x00000004u, 0x00000058u,
    0x3f800000u, 0x0007002cu, 0x00000006u, 0x00000059u, 0x00000055u, 0x00000056u, 0x00000057u, 0x00000058u,
    0x0004002bu, 0x00000004u, 0x0000005au, 0x3f300000u, 0x0004002bu, 0x00000004u, 0x0000005bu, 0x3f300000u,
    0x0004002bu, 0x00000004u, 0x0000005cu, 0x3ea00000u, 0x0004002bu, 0x00000004u, 0x0000005du, 0x3f800000u,
    0x0007002cu, 0x00000006u, 0x0000005eu, 0x0000005au, 0x0000005bu, 0x0000005cu, 0x0000005du, 0x0004002bu,
    0x00000004u, 0x0000005fu, 0x3f380000u, 0x0004002bu, 0x00000004u, 0x00000060u, 0x3f380000u, 0x0004002bu,
    0x00000004u, 0x00000061u, 0x3e900000u, 0x0004002bu, 0x00000004u, 0x00000062u, 0x3f800000u, 0x0007002cu,
    0x00000006u, 0x00000063u, 0x0000005fu, 0x00000060u, 0x00000061u, 0x00000062u, 0x0013002cu, 0x00000013u,
    0x00000064u, 0x00000018u, 0x0000001du, 0x00000022u, 0x00000027u, 0x0000002cu, 0x00000031u, 0x00000036u,
    0x0000003bu, 0x00000040u, 0x00000045u, 0x0000004au, 0x0000004fu, 0x00000054u, 0x00000059u, 0x0000005eu,
    0x00000063u, 0x00040020u, 0x00000065u, 0x00000006u, 0x00000013u, 0x00040020u, 0x00000066u, 0x00000006u,
    0x00000006u, 0x0005003bu, 0x00000065u, 0x00000067u, 0x00000006u, 0x00000064u, 0x0004002bu, 0x00000003u,
    0x00000068u, 0x0000000fu, 0x0004002bu, 0x00000004u, 0x00000069u, 0x00000000u, 0x0004002bu, 0x00000004u,
    0x0000006au, 0x3f000000u, 0x0005002cu, 0x00000005u, 0x0000006bu, 0x0000006au, 0x0000006au, 0x00050036u,
    0x00000001u, 0x0000006cu, 0x00000000u, 0x00000002u, 0x000200f8u, 0x0000006du, 0x0004003du, 0x00000006u,
    0x0000006eu, 0x00000010u, 0x00050051u, 0x00000004u, 0x0000006fu, 0x0000006eu, 0x00000000u, 0x0004006eu,
    0x00000003u, 0x00000070u, 0x0000006fu, 0x000500c7u, 0x00000003u, 0x00000071u, 0x00000070u, 0x00000068u,
    0x00050041u, 0x00000066u, 0x00000072u, 0x00000067u, 0x00000071u, 0x0004003du, 0x00000006u, 0x00000073u,
    0x00000072u, 0x0004003du, 0x00000007u, 0x00000074u, 0x0000000eu, 0x0004003du, 0x00000008u, 0x00000075u,
    0x0000000fu, 0x00050056u, 0x00000009u, 0x00000076u, 0x00000074u, 0x00000075u, 0x00070058u, 0x00000006u,
    0x00000077u, 0x00000076u, 0x0000006bu, 0x00000002u, 0x00000069u, 0x00050051u, 0x00000004u, 0x00000078u,
    0x00000077u, 0x00000000u, 0x00050051u, 0x00000004u, 0x00000079u, 0x00000077u, 0x00000003u, 0x00050051u,
    0x00000004u, 0x0000007au, 0x00000073u, 0x00000000u, 0x00050051u, 0x00000004u, 0x0000007bu, 0x00000073u,
    0x00000001u, 0x00050051u, 0x00000004u, 0x0000007cu, 0x00000073u, 0x00000002u, 0x00050051u, 0x00000004u,
    0x0000007du, 0x00000073u, 0x00000003u, 0x00050085u, 0x00000004u, 0x0000007eu, 0x00000078u, 0x0000007au,
    0x00050085u, 0x00000004u, 0x0000007fu, 0x00000079u, 0x0000007du, 0x00070050u, 0x00000006u, 0x00000080u,
    0x0000007eu, 0x0000007bu, 0x0000007cu, 0x0000007fu, 0x0003003eu, 0x00000011u, 0x00000080u, 0x000100fdu,
    0x00010038u,
};

static const uint32_t kProbeGmemFetchFsSpv[155] = {
    0x07230203u, 0x00010000u, 0x00000000u, 0x0000001cu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0003000eu,
    0x00000000u, 0x00000001u, 0x0007000fu, 0x00000004u, 0x00000013u, 0x6e69616du, 0x00000000u, 0x0000000du,
    0x0000000eu, 0x00030010u, 0x00000013u, 0x00000007u, 0x00040047u, 0x0000000cu, 0x00000022u, 0x00000000u,
    0x00040047u, 0x0000000cu, 0x00000021u, 0x00000000u, 0x00040047u, 0x0000000du, 0x0000000bu, 0x0000000fu,
    0x00040047u, 0x0000000eu, 0x0000001eu, 0x00000000u, 0x00020013u, 0x00000001u, 0x00030021u, 0x00000002u,
    0x00000001u, 0x00030016u, 0x00000003u, 0x00000020u, 0x00040017u, 0x0000001bu, 0x00000003u, 0x00000002u,
    0x00040017u, 0x00000004u, 0x00000003u, 0x00000004u, 0x00040015u, 0x00000005u, 0x00000020u, 0x00000001u,
    0x00040017u, 0x00000006u, 0x00000005u, 0x00000002u, 0x00090019u, 0x00000008u, 0x00000003u, 0x00000001u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x00040020u, 0x00000009u, 0x00000000u,
    0x00000008u, 0x00040020u, 0x0000000au, 0x00000001u, 0x00000004u, 0x00040020u, 0x0000000bu, 0x00000003u,
    0x00000004u, 0x0004003bu, 0x00000009u, 0x0000000cu, 0x00000000u, 0x0004003bu, 0x0000000au, 0x0000000du,
    0x00000001u, 0x0004003bu, 0x0000000bu, 0x0000000eu, 0x00000003u, 0x0004002bu, 0x00000005u, 0x0000000fu,
    0x00000000u, 0x0004002bu, 0x00000003u, 0x00000010u, 0x3e800000u, 0x0004002bu, 0x00000003u, 0x00000011u,
    0x00000000u, 0x0007002cu, 0x00000004u, 0x00000012u, 0x00000010u, 0x00000010u, 0x00000011u, 0x00000011u,
    0x00050036u, 0x00000001u, 0x00000013u, 0x00000000u, 0x00000002u, 0x000200f8u, 0x00000014u, 0x0004003du,
    0x00000004u, 0x00000015u, 0x0000000du, 0x0007004fu, 0x0000001bu, 0x00000016u, 0x00000015u, 0x00000015u,
    0x00000000u, 0x00000001u, 0x0004006eu, 0x00000006u, 0x00000017u, 0x00000016u, 0x0004003du, 0x00000008u,
    0x00000018u, 0x0000000cu, 0x0007005fu, 0x00000004u, 0x00000019u, 0x00000018u, 0x00000017u, 0x00000002u,
    0x0000000fu, 0x00050081u, 0x00000004u, 0x0000001au, 0x00000019u, 0x00000012u, 0x0003003eu, 0x0000000eu,
    0x0000001au, 0x000100fdu, 0x00010038u,
};

static const uint32_t kProbeCsSlmUboSpv[695] = {
    0x07230203u, 0x00010000u, 0x00000000u, 0x0000008cu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0003000eu,
    0x00000000u, 0x00000001u, 0x0008000fu, 0x00000005u, 0x00000072u, 0x6e69616du, 0x00000000u, 0x00000013u,
    0x00000014u, 0x00000015u, 0x00060010u, 0x00000072u, 0x00000011u, 0x00000008u, 0x00000008u, 0x00000001u,
    0x00040047u, 0x00000012u, 0x00000022u, 0x00000000u, 0x00040047u, 0x00000012u, 0x00000021u, 0x00000000u,
    0x00040047u, 0x00000013u, 0x0000000bu, 0x0000001cu, 0x00040047u, 0x00000014u, 0x0000000bu, 0x0000001du,
    0x00040047u, 0x00000015u, 0x0000000bu, 0x00000018u, 0x00020013u, 0x00000001u, 0x00030021u, 0x00000002u,
    0x00000001u, 0x00040015u, 0x00000003u, 0x00000020u, 0x00000000u, 0x00040015u, 0x00000004u, 0x00000020u,
    0x00000001u, 0x00030016u, 0x00000005u, 0x00000020u, 0x00040017u, 0x00000006u, 0x00000003u, 0x00000002u,
    0x00040017u, 0x00000007u, 0x00000003u, 0x00000003u, 0x00040017u, 0x00000008u, 0x00000005u, 0x00000004u,
    0x00090019u, 0x00000009u, 0x00000005u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000002u,
    0x00000004u, 0x0004002bu, 0x00000003u, 0x0000000au, 0x00000040u, 0x0004001cu, 0x0000000bu, 0x00000003u,
    0x0000000au, 0x00040020u, 0x0000000cu, 0x00000004u, 0x0000000bu, 0x00040020u, 0x0000000du, 0x00000004u,
    0x00000003u, 0x00040020u, 0x0000000eu, 0x00000000u, 0x00000009u, 0x00040020u, 0x0000000fu, 0x00000001u,
    0x00000007u, 0x00040020u, 0x00000010u, 0x00000001u, 0x00000003u, 0x0004003bu, 0x0000000cu, 0x00000011u,
    0x00000004u, 0x0004003bu, 0x0000000eu, 0x00000012u, 0x00000000u, 0x0004003bu, 0x0000000fu, 0x00000013u,
    0x00000001u, 0x0004003bu, 0x00000010u, 0x00000014u, 0x00000001u, 0x0004003bu, 0x0000000fu, 0x00000015u,
    0x00000001u, 0x0004002bu, 0x00000003u, 0x00000016u, 0x00000010u, 0x0004001cu, 0x00000017u, 0x00000008u,
    0x00000016u, 0x0004002bu, 0x00000005u, 0x00000018u, 0x3f000000u, 0x0004002bu, 0x00000005u, 0x00000019u,
    0x3e800000u, 0x0004002bu, 0x00000005u, 0x0000001au, 0x3f400000u, 0x0004002bu, 0x00000005u, 0x0000001bu,
    0x3f800000u, 0x0007002cu, 0x00000008u, 0x0000001cu, 0x00000018u, 0x00000019u, 0x0000001au, 0x0000001bu,
    0x0004002bu, 0x00000005u, 0x0000001du, 0x3f080000u, 0x0004002bu, 0x00000005u, 0x0000001eu, 0x3e900000u,
    0x0004002bu, 0x00000005u, 0x0000001fu, 0x3f380000u, 0x0004002bu, 0x00000005u, 0x00000020u, 0x3f800000u,
    0x0007002cu, 0x00000008u, 0x00000021u, 0x0000001du, 0x0000001eu, 0x0000001fu, 0x00000020u, 0x0004002bu,
    0x00000005u, 0x00000022u, 0x3f100000u, 0x0004002bu, 0x00000005u, 0x00000023u, 0x3ea00000u, 0x0004002bu,
    0x00000005u, 0x00000024u, 0x3f300000u, 0x0004002bu, 0x00000005u, 0x00000025u, 0x3f800000u, 0x0007002cu,
    0x00000008u, 0x00000026u, 0x00000022u, 0x00000023u, 0x00000024u, 0x00000025u, 0x0004002bu, 0x00000005u,
    0x00000027u, 0x3f180000u, 0x0004002bu, 0x00000005u, 0x00000028u, 0x3eb00000u, 0x0004002bu, 0x00000005u,
    0x00000029u, 0x3f280000u, 0x0004002bu, 0x00000005u, 0x0000002au, 0x3f800000u, 0x0007002cu, 0x00000008u,
    0x0000002bu, 0x00000027u, 0x00000028u, 0x00000029u, 0x0000002au, 0x0004002bu, 0x00000005u, 0x0000002cu,
    0x3f200000u, 0x0004002bu, 0x00000005u, 0x0000002du, 0x3ec00000u, 0x0004002bu, 0x00000005u, 0x0000002eu,
    0x3f200000u, 0x0004002bu, 0x00000005u, 0x0000002fu, 0x3f800000u, 0x0007002cu, 0x00000008u, 0x00000030u,
    0x0000002cu, 0x0000002du, 0x0000002eu, 0x0000002fu, 0x0004002bu, 0x00000005u, 0x00000031u, 0x3f280000u,
    0x0004002bu, 0x00000005u, 0x00000032u, 0x3ed00000u, 0x0004002bu, 0x00000005u, 0x00000033u, 0x3f180000u,
    0x0004002bu, 0x00000005u, 0x00000034u, 0x3f800000u, 0x0007002cu, 0x00000008u, 0x00000035u, 0x00000031u,
    0x00000032u, 0x00000033u, 0x00000034u, 0x0004002bu, 0x00000005u, 0x00000036u, 0x3f300000u, 0x0004002bu,
    0x00000005u, 0x00000037u, 0x3ee00000u, 0x0004002bu, 0x00000005u, 0x00000038u, 0x3f100000u, 0x0004002bu,
    0x00000005u, 0x00000039u, 0x3f800000u, 0x0007002cu, 0x00000008u, 0x0000003au, 0x00000036u, 0x00000037u,
    0x00000038u, 0x00000039u, 0x0004002bu, 0x00000005u, 0x0000003bu, 0x3f380000u, 0x0004002bu, 0x00000005u,
    0x0000003cu, 0x3ef00000u, 0x0004002bu, 0x00000005u, 0x0000003du, 0x3f080000u, 0x0004002bu, 0x00000005u,
    0x0000003eu, 0x3f800000u, 0x0007002cu, 0x00000008u, 0x0000003fu, 0x0000003bu, 0x0000003cu, 0x0000003du,
    0x0000003eu, 0x0004002bu, 0x00000005u, 0x00000040u, 0x3f000000u, 0x0004002bu, 0x00000005u, 0x00000041u,
    0x3f000000u, 0x0004002bu, 0x00000005u, 0x00000042u, 0x3f000000u, 0x0004002bu, 0x00000005u, 0x00000043u,
    0x3f800000u, 0x0007002cu, 0x00000008u, 0x00000044u, 0x00000040u, 0x00000041u, 0x00000042u, 0x00000043u,
    0x0004002bu, 0x00000005u, 0x00000045u, 0x3f080000u, 0x0004002bu, 0x00000005u, 0x00000046u, 0x3f080000u,
    0x0004002bu, 0x00000005u, 0x00000047u, 0x3ef00000u, 0x0004002bu, 0x00000005u, 0x00000048u, 0x3f800000u,
    0x0007002cu, 0x00000008u, 0x00000049u, 0x00000045u, 0x00000046u, 0x00000047u, 0x00000048u, 0x0004002bu,
    0x00000005u, 0x0000004au, 0x3f100000u, 0x0004002bu, 0x00000005u, 0x0000004bu, 0x3f100000u, 0x0004002bu,
    0x00000005u, 0x0000004cu, 0x3ee00000u, 0x0004002bu, 0x00000005u, 0x0000004du, 0x3f800000u, 0x0007002cu,
    0x00000008u, 0x0000004eu, 0x0000004au, 0x0000004bu, 0x0000004cu, 0x0000004du, 0x0004002bu, 0x00000005u,
    0x0000004fu, 0x3f180000u, 0x0004002bu, 0x00000005u, 0x00000050u, 0x3f180000u, 0x0004002bu, 0x00000005u,
    0x00000051u, 0x3ed00000u, 0x0004002bu, 0x00000005u, 0x00000052u, 0x3f800000u, 0x0007002cu, 0x00000008u,
    0x00000053u, 0x0000004fu, 0x00000050u, 0x00000051u, 0x00000052u, 0x0004002bu, 0x00000005u, 0x00000054u,
    0x3f200000u, 0x0004002bu, 0x00000005u, 0x00000055u, 0x3f200000u, 0x0004002bu, 0x00000005u, 0x00000056u,
    0x3ec00000u, 0x0004002bu, 0x00000005u, 0x00000057u, 0x3f800000u, 0x0007002cu, 0x00000008u, 0x00000058u,
    0x00000054u, 0x00000055u, 0x00000056u, 0x00000057u, 0x0004002bu, 0x00000005u, 0x00000059u, 0x3f280000u,
    0x0004002bu, 0x00000005u, 0x0000005au, 0x3f280000u, 0x0004002bu, 0x00000005u, 0x0000005bu, 0x3eb00000u,
    0x0004002bu, 0x00000005u, 0x0000005cu, 0x3f800000u, 0x0007002cu, 0x00000008u, 0x0000005du, 0x00000059u,
    0x0000005au, 0x0000005bu, 0x0000005cu, 0x0004002bu, 0x00000005u, 0x0000005eu, 0x3f300000u, 0x0004002bu,
    0x00000005u, 0x0000005fu, 0x3f300000u, 0x0004002bu, 0x00000005u, 0x00000060u, 0x3ea00000u, 0x0004002bu,
    0x00000005u, 0x00000061u, 0x3f800000u, 0x0007002cu, 0x00000008u, 0x00000062u, 0x0000005eu, 0x0000005fu,
    0x00000060u, 0x00000061u, 0x0004002bu, 0x00000005u, 0x00000063u, 0x3f380000u, 0x0004002bu, 0x00000005u,
    0x00000064u, 0x3f380000u, 0x0004002bu, 0x00000005u, 0x00000065u, 0x3e900000u, 0x0004002bu, 0x00000005u,
    0x00000066u, 0x3f800000u, 0x0007002cu, 0x00000008u, 0x00000067u, 0x00000063u, 0x00000064u, 0x00000065u,
    0x00000066u, 0x0013002cu, 0x00000017u, 0x00000068u, 0x0000001cu, 0x00000021u, 0x00000026u, 0x0000002bu,
    0x00000030u, 0x00000035u, 0x0000003au, 0x0000003fu, 0x00000044u, 0x00000049u, 0x0000004eu, 0x00000053u,
    0x00000058u, 0x0000005du, 0x00000062u, 0x00000067u, 0x00040020u, 0x00000069u, 0x00000006u, 0x00000017u,
    0x00040020u, 0x0000006au, 0x00000006u, 0x00000008u, 0x0005003bu, 0x00000069u, 0x0000006bu, 0x00000006u,
    0x00000068u, 0x0004002bu, 0x00000003u, 0x0000006cu, 0x0000000fu, 0x0004002bu, 0x00000003u, 0x0000006du,
    0x0000003fu, 0x0004002bu, 0x00000003u, 0x0000006eu, 0x00000002u, 0x0004002bu, 0x00000003u, 0x0000006fu,
    0x00000108u, 0x0004002bu, 0x00000005u, 0x00000070u, 0x42800000u, 0x0004002bu, 0x00000005u, 0x00000071u,
    0x41800000u, 0x00050036u, 0x00000001u, 0x00000072u, 0x00000000u, 0x00000002u, 0x000200f8u, 0x00000073u,
    0x0004003du, 0x00000007u, 0x00000074u, 0x00000013u, 0x00050051u, 0x00000003u, 0x00000075u, 0x00000074u,
    0x00000000u, 0x00050051u, 0x00000003u, 0x00000076u, 0x00000074u, 0x00000001u, 0x0004003du, 0x00000003u,
    0x00000077u, 0x00000014u, 0x0004003du, 0x00000007u, 0x00000078u, 0x00000015u, 0x00050051u, 0x00000003u,
    0x00000079u, 0x00000078u, 0x00000000u, 0x000500c6u, 0x00000003u, 0x0000007au, 0x00000077u, 0x0000006du,
    0x00050080u, 0x00000003u, 0x0000007bu, 0x0000007au, 0x00000079u, 0x00050041u, 0x0000000du, 0x0000007cu,
    0x00000011u, 0x00000077u, 0x0003003eu, 0x0000007cu, 0x0000007bu, 0x000400e0u, 0x0000006eu, 0x0000006eu,
    0x0000006fu, 0x00050041u, 0x0000000du, 0x0000007du, 0x00000011u, 0x0000007au, 0x0004003du, 0x00000003u,
    0x0000007eu, 0x0000007du, 0x000500c7u, 0x00000003u, 0x0000007fu, 0x0000007eu, 0x0000006du, 0x00040070u,
    0x00000005u, 0x00000080u, 0x0000007fu, 0x00050088u, 0x00000005u, 0x00000081u, 0x00000080u, 0x00000070u,
    0x000500c7u, 0x00000003u, 0x00000082u, 0x00000075u, 0x0000006cu, 0x00050041u, 0x0000006au, 0x00000083u,
    0x0000006bu, 0x00000082u, 0x0004003du, 0x00000008u, 0x00000084u, 0x00000083u, 0x00050051u, 0x00000005u,
    0x00000085u, 0x00000084u, 0x00000001u, 0x00050051u, 0x00000005u, 0x00000086u, 0x00000084u, 0x00000003u,
    0x00040070u, 0x00000005u, 0x00000087u, 0x00000079u, 0x00050088u, 0x00000005u, 0x00000088u, 0x00000087u,
    0x00000071u, 0x00070050u, 0x00000008u, 0x00000089u, 0x00000081u, 0x00000085u, 0x00000088u, 0x00000086u,
    0x00050050u, 0x00000006u, 0x0000008au, 0x00000075u, 0x00000076u, 0x0004003du, 0x00000009u, 0x0000008bu,
    0x00000012u, 0x00040063u, 0x0000008bu, 0x0000008au, 0x00000089u, 0x000100fdu, 0x00010038u,
};


static A840CompileTarget a840ProbeTarget(void)
{
    A840CompileTarget t{};
    t.abi_version = ADRENO_COMPILE_ABI_VERSION;
    t.chip_id = A840_KAANAPALI_CHIP_ID;
    t.num_slices = 3u;
    t.num_ccu = 6u;
    t.highest_bank_bit = 16u;
    t.ubwc_swizzle = 6u;
    t.macrotile_mode = 1u;
    return t;
}

static A840RtBuffer *a840ProbeUploadBuf(A840RtDevice *rt, const void *src, size_t bytes)
{
    if (!rt || !src || bytes == 0u) return nullptr;
    const size_t allocBytes = (bytes < 64u ? 64u : ((bytes + 63u) & ~size_t(63u)));
    A840RtBufferDesc desc{};
    desc.size_bytes = allocBytes;
    desc.alignment = 4096u;
    desc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_SHADER | A840_BUF_USAGE_CPU_VISIBLE;
    A840RtBuffer *bo = nullptr;
    if (a840_rt_buffer_create(rt, &desc, &bo) != A840_RT_OK || !bo) return nullptr;
    if (bo->cpu_ptr) {
        memset(bo->cpu_ptr, 0, allocBytes);
        memcpy(bo->cpu_ptr, src, bytes);
    }
    return bo;
}

static bool a840ProbeCompile(A840RtDevice *rt, uint32_t stage, const uint32_t *spv, size_t nwords,
                             A840CompiledStage *outStage, A840Ir3StageIoInfo *outIo,
                             A840RtBuffer **outCode, A840RtBuffer **outConst)
{
    *outCode = nullptr;
    *outConst = nullptr;
    memset(outStage, 0, sizeof(*outStage));
    memset(outIo, 0, sizeof(*outIo));
    A840CompileTarget tgt = a840ProbeTarget();
    A840StageInput in{};
    in.abi_version = ADRENO_COMPILE_ABI_VERSION;
    in.stage = stage;
    in.spirv_words = spv;
    in.spirv_bytes = nwords * sizeof(uint32_t);
    in.entry_point = "main";
    if (stage == A840_STAGE_COMPUTE) {
        in.local_size[0] = 8u;
        in.local_size[1] = 8u;
        in.local_size[2] = 1u;
    }
    in.sample_count = 1u;
    char err[128] = {};
    if (a840_compile_stage(&tgt, &in, outStage, err, sizeof(err)) != A840_COMPILE_OK) return false;
    (void)a840_ir3_get_stage_io_info(outStage, outIo);
    *outCode = a840ProbeUploadBuf(rt, outStage->isa_words,
                                  static_cast<size_t>(outStage->isa_dwords) * sizeof(uint32_t));
    if (!*outCode) {
        a840_compile_stage_free(outStage);
        return false;
    }
    if (outIo->consts_ubo_idx >= 0 && outStage->const_data_words && outStage->const_data_dwords > 0u) {
        const size_t rawB = static_cast<size_t>(outStage->const_data_dwords) * sizeof(uint32_t);
        const size_t needB = outIo->constant_data_size > rawB ? outIo->constant_data_size : rawB;
        *outConst = a840ProbeUploadBuf(rt, outStage->const_data_words, needB);
        if (!*outConst) {
            a840_rt_buffer_release(*outCode);
            *outCode = nullptr;
            a840_compile_stage_free(outStage);
            return false;
        }
    }
    return true;
}

/* sys027: Minimal SPIR-V 1.5 PhysicalStorageBuffer64 fragment shader matching MapKit
 * DaVinci::ground_fragment: push_const offset=64 -> argTableAddr -> *(argTableAddr+8)
 * (biased -0x80000000) -> +0x80000000 -> load vec4 -> location 0 (verified via Mesa ir3:
 * cl=12, push_base=64, push_dst=0, push_sz=4, shps/shpe preamble + ldg + alias.rt). */
static const uint32_t kProbeArgTablePush64FsSpv[] = {
    0x07230203u, 0x00010500u, 0x00000000u, 0x00000021u, 0x00000000u, 0x00020011u, 0x00000001u, 0x00020011u,
    0x0000000bu, 0x00020011u, 0x000014e3u, 0x0003000eu, 0x000014e4u, 0x00000001u, 0x0007000fu, 0x00000004u,
    0x00000016u, 0x6e69616du, 0x00000000u, 0x00000008u, 0x00000012u, 0x00030010u, 0x00000016u, 0x00000007u,
    0x00040047u, 0x00000008u, 0x0000001eu, 0x00000000u, 0x00030047u, 0x00000009u, 0x00000002u, 0x00050048u,
    0x00000009u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u, 0x00000009u, 0x00000001u, 0x00000023u,
    0x00000008u, 0x00030047u, 0x0000000cu, 0x00000002u, 0x00050048u, 0x0000000cu, 0x00000000u, 0x00000023u,
    0x00000000u, 0x00030047u, 0x0000000fu, 0x00000002u, 0x00050048u, 0x0000000fu, 0x00000000u, 0x00000023u,
    0x00000040u, 0x00020013u, 0x00000001u, 0x00030021u, 0x00000002u, 0x00000001u, 0x00030016u, 0x00000003u,
    0x00000020u, 0x00040017u, 0x00000004u, 0x00000003u, 0x00000004u, 0x00040015u, 0x00000005u, 0x00000020u,
    0x00000000u, 0x00040015u, 0x00000006u, 0x00000040u, 0x00000000u, 0x00040020u, 0x00000007u, 0x00000003u,
    0x00000004u, 0x0004003bu, 0x00000007u, 0x00000008u, 0x00000003u, 0x0004001eu, 0x00000009u, 0x00000006u,
    0x00000006u, 0x00040020u, 0x0000000au, 0x000014e5u, 0x00000009u, 0x00040020u, 0x0000000bu, 0x000014e5u,
    0x00000006u, 0x0003001eu, 0x0000000cu, 0x00000004u, 0x00040020u, 0x0000000du, 0x000014e5u, 0x0000000cu,
    0x00040020u, 0x0000000eu, 0x000014e5u, 0x00000004u, 0x0003001eu, 0x0000000fu, 0x00000006u, 0x00040020u,
    0x00000010u, 0x00000009u, 0x0000000fu, 0x00040020u, 0x00000011u, 0x00000009u, 0x00000006u, 0x0004003bu,
    0x00000010u, 0x00000012u, 0x00000009u, 0x0004002bu, 0x00000005u, 0x00000013u, 0x00000000u, 0x0004002bu,
    0x00000005u, 0x00000014u, 0x00000001u, 0x0005002bu, 0x00000006u, 0x00000015u, 0x80000000u, 0x00000000u,
    0x00050036u, 0x00000001u, 0x00000016u, 0x00000000u, 0x00000002u, 0x000200f8u, 0x00000017u, 0x00050041u,
    0x00000011u, 0x00000018u, 0x00000012u, 0x00000013u, 0x0004003du, 0x00000006u, 0x00000019u, 0x00000018u,
    0x00040078u, 0x0000000au, 0x0000001au, 0x00000019u, 0x00050041u, 0x0000000bu, 0x0000001bu, 0x0000001au,
    0x00000014u, 0x0006003du, 0x00000006u, 0x0000001cu, 0x0000001bu, 0x00000002u, 0x00000008u, 0x00050080u,
    0x00000006u, 0x0000001du, 0x0000001cu, 0x00000015u, 0x00040078u, 0x0000000du, 0x0000001eu, 0x0000001du,
    0x00050041u, 0x0000000eu, 0x0000001fu, 0x0000001eu, 0x00000013u, 0x0006003du, 0x00000004u, 0x00000020u,
    0x0000001fu, 0x00000002u, 0x00000010u, 0x0003003eu, 0x00000008u, 0x00000020u, 0x000100fdu, 0x00010038u,
};

static A840RtTexture *a840ProbeCreateLinearTex(A840RtDevice *rt, uint32_t mtlFmt, uint32_t w, uint32_t h,
                                               uint32_t usage, uint8_t fillByte)
{
    A840RtTextureDesc td{};
    td.mtl_pixel_format = mtlFmt;
    td.tex_type = A840_TEX_2D;
    td.width = w;
    td.height = h;
    td.depth = 1u;
    td.array_layers = 1u;
    td.mip_levels = 1u;
    td.samples = 1u;
    td.tile_mode = A840_TILE_LINEAR;
    td.usage_flags = usage | A840_TEX_USAGE_CPU_VISIBLE;
    A840RtTexture *tex = nullptr;
    if (a840_rt_texture_create(rt, &td, &tex) != A840_RT_OK || !tex) return nullptr;
    if (tex->cpu_ptr && tex->alloc_bytes > 0u) {
        memset(tex->cpu_ptr, fillByte, static_cast<size_t>(tex->alloc_bytes));
    }
    return tex;
}

static void a840ProbeFillGraphicsDesc(const A840CompiledStage *vs, const A840Ir3StageIoInfo *vsIo, A840RtBuffer *vsBo,
                                      const A840CompiledStage *fs, const A840Ir3StageIoInfo *fsIo, A840RtBuffer *fsBo,
                                      A840RtGraphicsProgramDesc *out)
{
    memset(out, 0, sizeof(*out));
    A840GraphicsProgramDesc &ed = out->emit_desc;
    ed.vs.stage = vs;
    ed.vs.bindless_tex = vsIo->bindless_tex != 0u;
    ed.vs.bindless_samp = vsIo->bindless_samp != 0u;
    ed.vs.bindless_uav = vsIo->bindless_uav != 0u;
    ed.vs.bindless_ubo = vsIo->bindless_ubo != 0u;
    ed.fs.stage = fs;
    ed.fs.bindless_tex = fsIo->bindless_tex != 0u;
    ed.fs.bindless_samp = fsIo->bindless_samp != 0u;
    ed.fs.bindless_uav = fsIo->bindless_uav != 0u;
    ed.fs.bindless_ubo = fsIo->bindless_ubo != 0u;
    ed.vertex_id = vsIo->vs_vertex_id_regid < A840_REGID_UNUSED ? vsIo->vs_vertex_id_regid : A840_REGID_UNUSED;
    ed.instance_id = A840_REGID_UNUSED;
    ed.primitive_id = A840_REGID_UNUSED;
    ed.view_id = A840_REGID_UNUSED;
    ed.position = vsIo->vs_pos_regid < A840_REGID_UNUSED ? vsIo->vs_pos_regid : A840_REGID_UNUSED;
    ed.point_size = A840_REGID_UNUSED;
    ed.fs_inputs.face = A840_REGID_UNUSED;
    ed.fs_inputs.sample_id = A840_REGID_UNUSED;
    ed.fs_inputs.sample_mask = A840_REGID_UNUSED;
    ed.fs_inputs.center_rhw = A840_REGID_UNUSED;
    ed.fs_inputs.persp_pixel = A840_REGID_UNUSED;
    ed.fs_inputs.linear_pixel = A840_REGID_UNUSED;
    ed.fs_inputs.persp_centroid = A840_REGID_UNUSED;
    ed.fs_inputs.linear_centroid = A840_REGID_UNUSED;
    ed.fs_inputs.persp_sample = A840_REGID_UNUSED;
    ed.fs_inputs.linear_sample = A840_REGID_UNUSED;
    ed.fs_inputs.frag_coord = fsIo->fs_frag_coord_regid < A840_REGID_UNUSED ? fsIo->fs_frag_coord_regid : A840_REGID_UNUSED;
    ed.fs_inputs.frag_coord_mask = fsIo->fs_frag_coord_mask;
    ed.fs_inputs.shading_rate = A840_REGID_UNUSED;
    ed.depth_output = A840_REGID_UNUSED;
    ed.sample_mask_output = A840_REGID_UNUSED;
    ed.stencil_output = A840_REGID_UNUSED;
    for (uint32_t i = 0u; i < A840_MAX_COLOR_TARGETS; ++i) {
        ed.colors[i].regid = A840_REGID_UNUSED;
    }
    const uint8_t reg0 = fsIo->fs_colors[0].regid < A840_REGID_UNUSED ? fsIo->fs_colors[0].regid : A840_REGID_UNUSED;
    const uint8_t ac0 = fsIo->fs_colors[0].aliased_components & 0xfu;
    ed.colors[0].regid = reg0;
    ed.colors[0].aliased_components = ac0;
    ed.colors[0].component_mask = (reg0 < A840_REGID_UNUSED || ac0 != 0u) ? 0xfu : 0u;
    ed.colors[0].half_precision = fsIo->fs_colors[0].half_precision != 0u;
    ed.fs_thread128 = false;
    out->vs_code_buffer = vsBo;
    out->fs_code_buffer = fsBo;
}

static bool a840ProbeCloseU8(uint8_t got, int exp, int tol)
{
    const int d = static_cast<int>(got) - exp;
    return (d >= -tol && d <= tol);
}

static uint8_t a840ProbeF2U8(float v)
{
    if (v <= 0.0f) return 0u;
    if (v >= 1.0f) return 255u;
    return static_cast<uint8_t>(v * 255.0f + 0.5f);
}

static void a840RunSiliconProbe(A840MTLDevice *device)
{
    if (!device || !device.runtime) return;
    A840RtDevice *rt = device.runtime;
    constexpr uint32_t kDim = 32u;
    constexpr uint64_t kTimeoutNs = UINT64_C(2000000000);
    A840RtQueue *q = nullptr;
    if (a840_rt_queue_create(rt, A840_QUEUE_PRIORITY_NORMAL, &q) != A840_RT_OK || !q) {
        a840diag::reportText("A840PROBE INIT_FAIL queue");
        return;
    }

    /* Shared fullscreen triangle VS */
    A840CompiledStage vsSt{};
    A840Ir3StageIoInfo vsIo{};
    A840RtBuffer *vsBo = nullptr, *vsConst = nullptr;
    const bool vsOk = a840ProbeCompile(rt, A840_STAGE_VERTEX, kProbeTriVsSpv,
                                       sizeof(kProbeTriVsSpv) / sizeof(uint32_t),
                                       &vsSt, &vsIo, &vsBo, &vsConst);

    /* ---- T1_2D: RenderPass 2D clear (0.25,0.50,0.75,1.0) + 2D Blit src -> dst ---- */
    {
        A840RtTexture *src = a840ProbeCreateLinearTex(rt, 80u, kDim, kDim,
                                                      A840_TEX_USAGE_RENDER_TARGET | A840_TEX_USAGE_SHADER_READ, 0x11u);
        A840RtTexture *dst = a840ProbeCreateLinearTex(rt, 80u, kDim, kDim,
                                                      A840_TEX_USAGE_RENDER_TARGET | A840_TEX_USAGE_SHADER_READ, 0x22u);
        A840RtCmdBuffer *cb = nullptr;
        A840RtStatus st = (src && dst) ? a840_rt_cb_create(q, nullptr, &cb) : A840_RT_OOM;
        if (st == A840_RT_OK) {
            A840RtRenderPassDesc rp{};
            rp.color_count = 1u;
            rp.color_targets[0] = src;
            rp.color_clear[0] = true;
            rp.color_clear_values[0][0] = 0x40u;
            rp.color_clear_values[0][1] = 0x80u;
            rp.color_clear_values[0][2] = 0xbfu;
            rp.color_clear_values[0][3] = 0xffu;
            rp.color_clear_is_f32[0] = true;
            rp.color_clear_rgba_f32[0][0] = 0.25f;
            rp.color_clear_rgba_f32[0][1] = 0.50f;
            rp.color_clear_rgba_f32[0][2] = 0.75f;
            rp.color_clear_rgba_f32[0][3] = 1.00f;
            rp.sample_count = 1u;
            A840RtRenderEncoder *re = nullptr;
            st = a840_rt_cb_begin_render_pass(cb, &rp, &re);
            if (st == A840_RT_OK) {
                st = a840_rt_render_end_pass(re);
                a840_rt_render_destroy(re);
            }
            if (st == A840_RT_OK) {
                A840RtBlitEncoder *be = nullptr;
                st = a840_rt_cb_begin_blit(cb, &be);
                if (st == A840_RT_OK) {
                    const A840Rect2D r{0u, 0u, kDim, kDim};
                    st = a840_rt_blit_2d(be, src, &r, dst, &r, A840_FILTER_NEAREST);
                    if (st == A840_RT_OK) st = a840_rt_blit_end(be);
                    a840_rt_blit_destroy(be);
                }
            }
            if (st == A840_RT_OK) st = a840_rt_cb_commit(cb);
            if (st == A840_RT_OK) st = a840_rt_cb_wait_until_completed(cb, kTimeoutNs);
        }
        uint32_t matched = 0u, px0 = 0u, pxm = 0u;
        if (st == A840_RT_OK && dst && dst->cpu_ptr) {
            const auto *base = static_cast<const uint8_t *>(dst->cpu_ptr);
            for (uint32_t y = 0u; y < kDim; ++y) {
                const auto *row = reinterpret_cast<const uint32_t *>(base + static_cast<size_t>(y) * dst->pitch_bytes);
                for (uint32_t x = 0u; x < kDim; ++x) {
                    const uint32_t px = row[x];
                    if (x == 0u && y == 0u) px0 = px;
                    if (x == 16u && y == 16u) pxm = px;
                    if (a840ProbeCloseU8(px & 0xffu, 0xbf, 2) &&
                        a840ProbeCloseU8((px >> 8) & 0xffu, 0x80, 2) &&
                        a840ProbeCloseU8((px >> 16) & 0xffu, 0x40, 2) &&
                        a840ProbeCloseU8((px >> 24) & 0xffu, 0xff, 2)) {
                        ++matched;
                    }
                }
            }
        }
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PROBE T1_2D ok=%d m=%u/%u px=%08x/%08x st=%d",
                 (st == A840_RT_OK && matched == kDim * kDim) ? 1 : 0,
                 matched, kDim * kDim, px0, pxm, static_cast<int>(st));
        a840diag::reportText(msg);
        if (cb) a840_rt_cb_release(cb);
        if (dst) a840_rt_texture_release(dst);
        if (src) a840_rt_texture_release(src);
    }

    /* ---- T2_ALIAS: 3D Fullscreen Triangle + alias.rt Constant FS ---- */
    {
        A840CompiledStage fsSt{};
        A840Ir3StageIoInfo fsIo{};
        A840RtBuffer *fsBo = nullptr, *fsConst = nullptr;
        A840RtTexture *dst = a840ProbeCreateLinearTex(rt, 80u, kDim, kDim, A840_TEX_USAGE_RENDER_TARGET, 0x33u);
        A840RtCmdBuffer *cb = nullptr;
        const bool fsOk = vsOk && a840ProbeCompile(rt, A840_STAGE_FRAGMENT, kProbeAliasFsSpv,
                                                   sizeof(kProbeAliasFsSpv) / sizeof(uint32_t),
                                                   &fsSt, &fsIo, &fsBo, &fsConst);
        A840RtStatus st = (fsOk && dst) ? a840_rt_cb_create(q, nullptr, &cb) : A840_RT_STATE_ERROR;
        if (st == A840_RT_OK) {
            A840RtRenderPassDesc rp{};
            rp.color_count = 1u;
            rp.color_targets[0] = dst;
            rp.color_clear[0] = true;
            rp.color_clear_is_f32[0] = true;
            rp.sample_count = 1u;
            A840RtRenderEncoder *re = nullptr;
            st = a840_rt_cb_begin_render_pass(cb, &rp, &re);
            if (st == A840_RT_OK) {
                A840RtGraphicsProgramDesc gp{};
                a840ProbeFillGraphicsDesc(&vsSt, &vsIo, vsBo, &fsSt, &fsIo, fsBo, &gp);
                A840RtRenderStateDesc rs{};
                rs.viewport_count = 1u;
                rs.viewports[0] = {0.0f, 0.0f, static_cast<float>(kDim), static_cast<float>(kDim), 0.0f, 1.0f};
                rs.scissor_count = 1u;
                rs.scissors[0] = {0u, 0u, kDim, kDim};
                rs.line_width = 1.0f;
                rs.sample_mask = 0xffffu;
                rs.color_blends[0].write_mask = 0xfu;
                A840RtDrawDesc dd{};
                dd.primitive = A840_PRIM_TRIANGLES;
                dd.index_type = A840_INDEX_NONE;
                dd.count = 3u;
                dd.instance_count = 1u;
                st = a840_rt_render_set_program(re, &gp);
                if (st == A840_RT_OK) st = a840_rt_render_set_state(re, &rs);
                if (st == A840_RT_OK) st = a840_rt_render_draw(re, &dd);
                if (st == A840_RT_OK) st = a840_rt_render_end_pass(re);
                a840_rt_render_destroy(re);
            }
            if (st == A840_RT_OK) st = a840_rt_cb_commit(cb);
            if (st == A840_RT_OK) st = a840_rt_cb_wait_until_completed(cb, kTimeoutNs);
        }
        uint32_t matched = 0u, px0 = 0u, pxm = 0u;
        if (st == A840_RT_OK && dst && dst->cpu_ptr) {
            const auto *base = static_cast<const uint8_t *>(dst->cpu_ptr);
            for (uint32_t y = 0u; y < kDim; ++y) {
                const auto *row = reinterpret_cast<const uint32_t *>(base + static_cast<size_t>(y) * dst->pitch_bytes);
                for (uint32_t x = 0u; x < kDim; ++x) {
                    const uint32_t px = row[x];
                    if (x == 0u && y == 0u) px0 = px;
                    if (x == 16u && y == 16u) pxm = px;
                    if (a840ProbeCloseU8(px & 0xffu, 0xbf, 2) &&
                        a840ProbeCloseU8((px >> 8) & 0xffu, 0x80, 2) &&
                        a840ProbeCloseU8((px >> 16) & 0xffu, 0x40, 2) &&
                        a840ProbeCloseU8((px >> 24) & 0xffu, 0xff, 2)) {
                        ++matched;
                    }
                }
            }
        }
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PROBE T2_ALIAS ok=%d m=%u/%u ac=0x%x px=%08x/%08x st=%d",
                 (st == A840_RT_OK && matched == kDim * kDim) ? 1 : 0,
                 matched, kDim * kDim, static_cast<unsigned>(fsIo.fs_colors[0].aliased_components),
                 px0, pxm, static_cast<int>(st));
        a840diag::reportText(msg);
        if (cb) a840_rt_cb_release(cb);
        if (dst) a840_rt_texture_release(dst);
        if (fsConst) a840_rt_buffer_release(fsConst);
        if (fsBo) a840_rt_buffer_release(fsBo);
        if (fsOk) a840_compile_stage_free(&fsSt);
    }

    /* ---- T3_SWIZ: 3D Bindless R8Unorm (A=1 fdl6_format_swiz) + consts_ubo (ST6_UBO=2) ---- */
    {
        A840CompiledStage fsSt{};
        A840Ir3StageIoInfo fsIo{};
        A840RtBuffer *fsBo = nullptr, *fsConst = nullptr;
        A840RtTexture *r8Tex = a840ProbeCreateLinearTex(rt, 10u, kDim, kDim, A840_TEX_USAGE_SHADER_READ, 0x80u);
        A840RtTexture *dst = a840ProbeCreateLinearTex(rt, 80u, kDim, kDim, A840_TEX_USAGE_RENDER_TARGET, 0x44u);
        A840RtBuffer *descBo = nullptr;
        A840RtBuffer *sdsBo = nullptr;
        A840RtCmdBuffer *cb = nullptr;
        const bool fsOk = vsOk && a840ProbeCompile(rt, A840_STAGE_FRAGMENT, kProbeSwizConstsFsSpv,
                                                   sizeof(kProbeSwizConstsFsSpv) / sizeof(uint32_t),
                                                   &fsSt, &fsIo, &fsBo, &fsConst);
        A840RtStatus st = (fsOk && r8Tex && dst && fsConst && fsIo.consts_ubo_idx >= 0)
                              ? a840_rt_cb_create(q, nullptr, &cb)
                              : A840_RT_STATE_ERROR;
        if (st == A840_RT_OK) {
            uint8_t descMem[128] = {};
            memcpy(descMem, r8Tex->tex_const, sizeof(r8Tex->tex_const));
            A840SampDescInput si{};
            si.min_filter = A840_FILTER_NEAREST;
            si.mag_filter = A840_FILTER_NEAREST;
            si.mip_filter = A840_MIP_NONE;
            si.address_s = A840_ADDRESS_CLAMP_TO_EDGE;
            si.address_t = A840_ADDRESS_CLAMP_TO_EDGE;
            si.address_r = A840_ADDRESS_CLAMP_TO_EDGE;
            si.max_aniso = 1u;
            si.compare_func = A840_COMPARE_DISABLED;
            uint32_t sampW[A840_SAMP_CONST_DWORDS] = {};
            if (a840_encode_samp_const(&si, sampW) == A840_EMIT_OK) {
                memcpy(descMem + 64u, sampW, sizeof(sampW));
            }
            descBo = a840ProbeUploadBuf(rt, descMem, sizeof(descMem));
            uint32_t sdsWords[64] = {};
            A840CmdStream sdsCs{};
            if (descBo && a840_cs_init(&sdsCs, sdsWords, 64u, nullptr, 0u) == A840_EMIT_OK) {
                const uint64_t setVas[2] = {descBo->gpu_va, descBo->gpu_va + 64u};
                const uint32_t uboBytes = fsIo.constant_data_size ? fsIo.constant_data_size : fsSt.const_data_dwords * 4u;
                const uint32_t uboVec4 = (uboBytes + 15u) / 16u;
                if (a840_gfx_sds_emit_bindless(&sdsCs, 2u, setVas) == A840_EMIT_OK &&
                    a840_gfx_sds_emit_ubo(&sdsCs, A840_STAGE_FRAGMENT,
                                          static_cast<uint32_t>(fsIo.consts_ubo_idx),
                                          fsConst->gpu_va, uboVec4) == A840_EMIT_OK) {
                    sdsBo = a840ProbeUploadBuf(rt, sdsWords, sdsCs.used_dwords * sizeof(uint32_t));
                }
            }
            if (!descBo || !sdsBo) st = A840_RT_OOM;
            if (st == A840_RT_OK) {
                A840RtRenderPassDesc rp{};
                rp.color_count = 1u;
                rp.color_targets[0] = dst;
                rp.color_clear[0] = true;
                rp.color_clear_is_f32[0] = true;
                rp.sample_count = 1u;
                A840RtRenderEncoder *re = nullptr;
                st = a840_rt_cb_begin_render_pass(cb, &rp, &re);
                if (st == A840_RT_OK) {
                    A840RtGraphicsProgramDesc gp{};
                    a840ProbeFillGraphicsDesc(&vsSt, &vsIo, vsBo, &fsSt, &fsIo, fsBo, &gp);
                    A840RtRenderStateDesc rs{};
                    rs.viewport_count = 1u;
                    rs.viewports[0] = {0.0f, 0.0f, static_cast<float>(kDim), static_cast<float>(kDim), 0.0f, 1.0f};
                    rs.scissor_count = 1u;
                    rs.scissors[0] = {0u, 0u, kDim, kDim};
                    rs.line_width = 1.0f;
                    rs.sample_mask = 0xffffu;
                    rs.color_blends[0].write_mask = 0xfu;
                    A840RtSdsGroupDesc grp{};
                    grp.group_id = 0u;
                    grp.enable_mask = A840_SDS_SYSMEM;
                    grp.state_dwords = static_cast<uint32_t>(sdsCs.used_dwords);
                    grp.state_buffer = sdsBo;
                    A840RtDrawDesc dd{};
                    dd.primitive = A840_PRIM_TRIANGLES;
                    dd.index_type = A840_INDEX_NONE;
                    dd.count = 3u;
                    dd.instance_count = 1u;
                    st = a840_rt_render_set_program(re, &gp);
                    if (st == A840_RT_OK) st = a840_rt_render_set_state(re, &rs);
                    if (st == A840_RT_OK) st = a840_rt_render_retain_texture(re, r8Tex);
                    if (st == A840_RT_OK) st = a840_rt_render_retain_buffer(re, descBo);
                    if (st == A840_RT_OK) st = a840_rt_render_retain_buffer(re, fsConst);
                    if (st == A840_RT_OK) st = a840_rt_render_set_sds(re, &grp, 1u);
                    if (st == A840_RT_OK) st = a840_rt_render_draw(re, &dd);
                    if (st == A840_RT_OK) st = a840_rt_render_end_pass(re);
                    a840_rt_render_destroy(re);
                }
                if (st == A840_RT_OK) st = a840_rt_cb_commit(cb);
                if (st == A840_RT_OK) st = a840_rt_cb_wait_until_completed(cb, kTimeoutNs);
            }
        }
        uint32_t matched = 0u, px0 = 0u, px1 = 0u;
        if (st == A840_RT_OK && dst && dst->cpu_ptr) {
            const auto *base = static_cast<const uint8_t *>(dst->cpu_ptr);
            for (uint32_t y = 0u; y < kDim; ++y) {
                const auto *row = reinterpret_cast<const uint32_t *>(base + static_cast<size_t>(y) * dst->pitch_bytes);
                for (uint32_t x = 0u; x < kDim; ++x) {
                    const uint32_t px = row[x];
                    if (x == 0u && y == 0u) px0 = px;
                    if (x == 1u && y == 0u) px1 = px;
                    const uint32_t k = x & 15u;
                    const int expR = a840ProbeF2U8((128.0f / 255.0f) * (0.50f + 0.03125f * static_cast<float>(k & 7u)));
                    const int expG = a840ProbeF2U8(0.25f + 0.03125f * static_cast<float>(k));
                    const int expB = a840ProbeF2U8(0.75f - 0.03125f * static_cast<float>(k));
                    if (a840ProbeCloseU8(px & 0xffu, expB, 2) &&
                        a840ProbeCloseU8((px >> 8) & 0xffu, expG, 2) &&
                        a840ProbeCloseU8((px >> 16) & 0xffu, expR, 2) &&
                        a840ProbeCloseU8((px >> 24) & 0xffu, 255, 2)) {
                        ++matched;
                    }
                }
            }
        }
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PROBE T3_SWIZ ok=%d m=%u/%u cu=%d px=%08x/%08x st=%d",
                 (st == A840_RT_OK && matched == kDim * kDim) ? 1 : 0,
                 matched, kDim * kDim, fsIo.consts_ubo_idx, px0, px1, static_cast<int>(st));
        a840diag::reportText(msg);
        if (cb) a840_rt_cb_release(cb);
        if (sdsBo) a840_rt_buffer_release(sdsBo);
        if (descBo) a840_rt_buffer_release(descBo);
        if (dst) a840_rt_texture_release(dst);
        if (r8Tex) a840_rt_texture_release(r8Tex);
        if (fsConst) a840_rt_buffer_release(fsConst);
        if (fsBo) a840_rt_buffer_release(fsBo);
        if (fsOk) a840_compile_stage_free(&fsSt);
    }

    /* ---- T4_CS: Compute (8,8,1) SLM + Barrier + driver_params_ubo + consts_ubo + stib ---- */
    {
        A840CompiledStage csSt{};
        A840Ir3StageIoInfo csIo{};
        A840RtBuffer *csBo = nullptr, *csConst = nullptr;
        A840RtTexture *dst = a840ProbeCreateLinearTex(rt, 70u, kDim, kDim, A840_TEX_USAGE_SHADER_WRITE, 0x55u);
        A840RtBuffer *descBo = nullptr;
        A840RtCmdBuffer *cb = nullptr;
        const bool csOk = a840ProbeCompile(rt, A840_STAGE_COMPUTE, kProbeCsSlmUboSpv,
                                           sizeof(kProbeCsSlmUboSpv) / sizeof(uint32_t),
                                           &csSt, &csIo, &csBo, &csConst);
        A840RtStatus st = (csOk && dst && csConst && csIo.consts_ubo_idx >= 0 && csIo.driver_params_ubo_idx >= 0)
                              ? a840_rt_cb_create(q, nullptr, &cb)
                              : A840_RT_STATE_ERROR;
        if (st == A840_RT_OK) {
            uint32_t storW[A840_TEX_CONST_DWORDS] = {};
            if (a840_rt_texture_encode_storage_level(dst, 0u, storW) == A840_RT_OK) {
                descBo = a840ProbeUploadBuf(rt, storW, sizeof(storW));
            }
            if (!descBo) st = A840_RT_OOM;
        }
        if (st == A840_RT_OK) {
            A840RtComputeEncoder *ce = nullptr;
            st = a840_rt_cb_begin_compute(cb, &ce);
            if (st == A840_RT_OK) {
                A840RtComputePipelineDesc cp{};
                cp.stage = &csSt;
                cp.code_buffer = csBo;
                cp.bindless_tex = csIo.bindless_tex != 0u;
                cp.bindless_samp = csIo.bindless_samp != 0u;
                cp.bindless_uav = csIo.bindless_uav != 0u;
                cp.bindless_ubo = csIo.bindless_ubo != 0u;
                cp.local_id_regid = csIo.cs_local_id_regid < A840_REGID_UNUSED ? csIo.cs_local_id_regid : A840_REGID_UNUSED;
                cp.wg_id_regid = csIo.cs_wg_id_regid < A840_REGID_UNUSED ? csIo.cs_wg_id_regid : A840_REGID_UNUSED;
                A840RtBuffer *tables[1] = {descBo};
                const uint64_t offs[1] = {0u};
                const uint32_t cuBytes = csIo.constant_data_size ? csIo.constant_data_size : csSt.const_data_dwords * 4u;
                const uint32_t cuVec4 = (cuBytes + 15u) / 16u;
                const uint32_t dpVec4 = (csIo.driver_params_ubo_size + 3u) / 4u;
                const uint32_t dpWords[16] = {4u, 4u, 1u, 3u, 0u, 0u, 0u, 64u, 8u, 8u, 1u, 6u, 0u, 0u, 0u, 0u};
                A840RtBuffer *dpBo = nullptr;
                uint64_t dpOff = 0u, dpVa = 0u;
                void *dpCpu = nullptr;
                st = a840_rt_compute_set_pipeline(ce, &cp);
                if (st == A840_RT_OK) st = a840_rt_compute_retain_texture(ce, dst);
                if (st == A840_RT_OK) st = a840_rt_compute_set_bindless(ce, 1u, tables, offs);
                if (st == A840_RT_OK) {
                    st = a840_rt_compute_set_ubo(ce, static_cast<uint32_t>(csIo.consts_ubo_idx), csConst, 0u, cuVec4);
                }
                if (st == A840_RT_OK) {
                    const size_t dpAlloc = static_cast<size_t>(dpVec4) * 16u < 64u ? 64u : static_cast<size_t>(dpVec4) * 16u;
                    st = a840_rt_compute_alloc_transient(ce, dpAlloc, 64u, &dpBo, &dpOff, &dpCpu, &dpVa);
                    (void)dpVa;
                    if (st == A840_RT_OK && dpBo && dpCpu) {
                        memset(dpCpu, 0, dpAlloc);
                        memcpy(dpCpu, dpWords, sizeof(dpWords) < dpAlloc ? sizeof(dpWords) : dpAlloc);
                        st = a840_rt_compute_set_ubo(ce, static_cast<uint32_t>(csIo.driver_params_ubo_idx),
                                                     dpBo, dpOff, dpVec4);
                    }
                }
                if (st == A840_RT_OK) st = a840_rt_compute_dispatch_threadgroups(ce, kDim / 8u, kDim / 8u, 1u);
                if (st == A840_RT_OK) st = a840_rt_compute_end(ce);
                a840_rt_compute_destroy(ce);
            }
            if (st == A840_RT_OK) st = a840_rt_cb_commit(cb);
            if (st == A840_RT_OK) st = a840_rt_cb_wait_until_completed(cb, kTimeoutNs);
        }
        uint32_t matched = 0u, px0 = 0u, px1 = 0u;
        if (st == A840_RT_OK && dst && dst->cpu_ptr) {
            const auto *base = static_cast<const uint8_t *>(dst->cpu_ptr);
            for (uint32_t y = 0u; y < kDim; ++y) {
                const auto *row = reinterpret_cast<const uint32_t *>(base + static_cast<size_t>(y) * dst->pitch_bytes);
                for (uint32_t x = 0u; x < kDim; ++x) {
                    const uint32_t px = row[x];
                    if (x == 0u && y == 0u) px0 = px;
                    if (x == 1u && y == 0u) px1 = px;
                    const uint32_t lid = (y & 7u) * 8u + (x & 7u);
                    const uint32_t k = x & 15u;
                    const int expR = a840ProbeF2U8(static_cast<float>((lid + 4u) & 63u) / 64.0f);
                    const int expG = a840ProbeF2U8(0.25f + 0.03125f * static_cast<float>(k));
                    const int expB = a840ProbeF2U8(4.0f / 16.0f);
                    if (a840ProbeCloseU8(px & 0xffu, expR, 2) &&
                        a840ProbeCloseU8((px >> 8) & 0xffu, expG, 2) &&
                        a840ProbeCloseU8((px >> 16) & 0xffu, expB, 2) &&
                        a840ProbeCloseU8((px >> 24) & 0xffu, 255, 2)) {
                        ++matched;
                    }
                }
            }
        }
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PROBE T4_CS ok=%d m=%u/%u cu=%d dp=%d px=%08x/%08x st=%d",
                 (st == A840_RT_OK && matched == kDim * kDim) ? 1 : 0,
                 matched, kDim * kDim, csIo.consts_ubo_idx, csIo.driver_params_ubo_idx,
                 px0, px1, static_cast<int>(st));
        a840diag::reportText(msg);
        if (cb) a840_rt_cb_release(cb);
        if (descBo) a840_rt_buffer_release(descBo);
        if (dst) a840_rt_texture_release(dst);
        if (csConst) a840_rt_buffer_release(csConst);
        if (csBo) a840_rt_buffer_release(csBo);
        if (csOk) a840_compile_stage_free(&csSt);
    }

    /* Enable all GMEM paths for silicon probing; gates will be finalized from real readbacks. */
    a840_rt_set_gmem_caps(true, true, true);
    bool t5aOk = false, t5bOk = false, t7Ok = false, t6aOk = false, t6bOk = false;
    bool gmemChainOk = true;

    /* ---- T5a_GMEM & T5b_GMEM: two back-to-back 1-tile GMEM passes (proves clean PC/SQE handoff!) ---- */
    for (int t5Idx = 0; t5Idx < 2; ++t5Idx) {
        if (t5Idx == 1 && !gmemChainOk) break;
        A840CompiledStage fsSt{};
        A840Ir3StageIoInfo fsIo{};
        A840RtBuffer *fsBo = nullptr, *fsConst = nullptr;
        A840RtTexture *dst = a840ProbeCreateLinearTex(rt, 80u, kDim, kDim, A840_TEX_USAGE_RENDER_TARGET,
                                                      t5Idx == 0 ? 0x22u : 0x55u);
        A840RtCmdBuffer *cb = nullptr;
        const bool fsOk = vsOk && a840ProbeCompile(rt, A840_STAGE_FRAGMENT, kProbeAliasFsSpv,
                                                   sizeof(kProbeAliasFsSpv) / sizeof(uint32_t),
                                                   &fsSt, &fsIo, &fsBo, &fsConst);
        A840RtStatus st = (fsOk && dst) ? a840_rt_cb_create(q, nullptr, &cb) : A840_RT_STATE_ERROR;
        bool wasGmem = false;
        if (st == A840_RT_OK) {
            A840RtRenderPassDesc rp{};
            rp.color_count = 1u;
            rp.color_targets[0] = dst;
            rp.color_clear[0] = true;
            rp.color_clear_is_f32[0] = true;
            rp.color_clear_rgba_f32[0][0] = 0.1f;
            rp.color_clear_rgba_f32[0][1] = 0.2f;
            rp.color_clear_rgba_f32[0][2] = 0.3f;
            rp.color_clear_rgba_f32[0][3] = 1.0f;
            rp.sample_count = 1u;
            rp.allow_gmem = true;
            rp.color_load_action[0] = A840_RT_LOAD_CLEAR;
            rp.color_store_action[0] = A840_RT_STORE_STORE;
            A840RtRenderEncoder *re = nullptr;
            st = a840_rt_cb_begin_render_pass(cb, &rp, &re);
            if (st == A840_RT_OK) {
                wasGmem = a840_rt_render_is_gmem(re) && !a840_rt_render_is_gmem_multitile(re);
                A840RtGraphicsProgramDesc gp{};
                a840ProbeFillGraphicsDesc(&vsSt, &vsIo, vsBo, &fsSt, &fsIo, fsBo, &gp);
                A840RtRenderStateDesc rs{};
                rs.viewport_count = 1u;
                rs.viewports[0] = {0.0f, 0.0f, static_cast<float>(kDim), static_cast<float>(kDim), 0.0f, 1.0f};
                rs.scissor_count = 1u;
                rs.scissors[0] = {0u, 0u, kDim, kDim};
                rs.line_width = 1.0f;
                rs.sample_mask = 0xffffu;
                rs.color_blends[0].write_mask = 0xfu;
                A840RtDrawDesc dd{};
                dd.primitive = A840_PRIM_TRIANGLES;
                dd.index_type = A840_INDEX_NONE;
                dd.count = 3u;
                dd.instance_count = 1u;
                st = a840_rt_render_set_program(re, &gp);
                if (st == A840_RT_OK) st = a840_rt_render_set_state(re, &rs);
                if (st == A840_RT_OK) st = a840_rt_render_draw(re, &dd);
                if (st == A840_RT_OK) st = a840_rt_render_end_pass(re);
                a840_rt_render_destroy(re);
            }
            if (st == A840_RT_OK) st = a840_rt_cb_commit(cb);
            if (st == A840_RT_OK) st = a840_rt_cb_wait_until_completed(cb, kTimeoutNs);
        }
        uint32_t matched = 0u, px0 = 0u, pxm = 0u;
        if (st == A840_RT_OK && dst && dst->cpu_ptr) {
            const auto *base = static_cast<const uint8_t *>(dst->cpu_ptr);
            for (uint32_t y = 0u; y < kDim; ++y) {
                const auto *row = reinterpret_cast<const uint32_t *>(base + static_cast<size_t>(y) * dst->pitch_bytes);
                for (uint32_t x = 0u; x < kDim; ++x) {
                    const uint32_t px = row[x];
                    if (x == 0u && y == 0u) px0 = px;
                    if (x == 16u && y == 16u) pxm = px;
                    if (a840ProbeCloseU8(px & 0xffu, 0xbf, 2) &&
                        a840ProbeCloseU8((px >> 8) & 0xffu, 0x80, 2) &&
                        a840ProbeCloseU8((px >> 16) & 0xffu, 0x40, 2) &&
                        a840ProbeCloseU8((px >> 24) & 0xffu, 0xff, 2)) {
                        ++matched;
                    }
                }
            }
        }
        const bool passOk = (st == A840_RT_OK && wasGmem && matched == kDim * kDim);
        if (t5Idx == 0) t5aOk = passOk;
        else t5bOk = passOk;
        gmemChainOk = (st == A840_RT_OK);
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PROBE %s ok=%d m=%u/%u gm=%d px=%08x/%08x st=%d",
                 t5Idx == 0 ? "T5a_GMEM" : "T5b_GMEM", passOk ? 1 : 0,
                 matched, kDim * kDim, wasGmem ? 1 : 0, px0, pxm, static_cast<int>(st));
        a840diag::reportText(msg);
        if (cb) a840_rt_cb_release(cb);
        if (dst) a840_rt_texture_release(dst);
        if (fsConst) a840_rt_buffer_release(fsConst);
        if (fsBo) a840_rt_buffer_release(fsBo);
        if (fsOk) a840_compile_stage_free(&fsSt);
    }

    /* ---- T7_GMEM_2T: 2-tile 1200x2608 RGBA16F HDR GMEM replay via CP_INDIRECT_BUFFER ---- */
    if (gmemChainOk) {
        A840CompiledStage fsSt{};
        A840Ir3StageIoInfo fsIo{};
        A840RtBuffer *fsBo = nullptr, *fsConst = nullptr;
        const uint32_t kW = 1200u, kH = 2608u;
        A840RtTexture *dst = a840ProbeCreateLinearTex(rt, 115u /* RGBA16Float */, kW, kH, A840_TEX_USAGE_RENDER_TARGET, 0x00u);
        A840RtCmdBuffer *cb = nullptr;
        const bool fsOk = vsOk && a840ProbeCompile(rt, A840_STAGE_FRAGMENT, kProbeAliasFsSpv,
                                                   sizeof(kProbeAliasFsSpv) / sizeof(uint32_t),
                                                   &fsSt, &fsIo, &fsBo, &fsConst);
        A840RtStatus st = (fsOk && dst) ? a840_rt_cb_create(q, nullptr, &cb) : A840_RT_STATE_ERROR;
        uint32_t tx = 0u, ty = 0u;
        bool wasMulti = false;
        if (st == A840_RT_OK) {
            A840RtRenderPassDesc rp{};
            rp.color_count = 1u;
            rp.color_targets[0] = dst;
            rp.color_clear[0] = true;
            rp.color_clear_is_f32[0] = true;
            rp.sample_count = 1u;
            rp.allow_gmem = true;
            rp.color_load_action[0] = A840_RT_LOAD_CLEAR;
            rp.color_store_action[0] = A840_RT_STORE_STORE;
            A840RtRenderEncoder *re = nullptr;
            st = a840_rt_cb_begin_render_pass(cb, &rp, &re);
            if (st == A840_RT_OK) {
                wasMulti = a840_rt_render_is_gmem_multitile(re);
                (void)a840_rt_render_get_gmem_plan_dims(re, nullptr, nullptr, &tx, &ty);
                A840RtGraphicsProgramDesc gp{};
                a840ProbeFillGraphicsDesc(&vsSt, &vsIo, vsBo, &fsSt, &fsIo, fsBo, &gp);
                A840RtRenderStateDesc rs{};
                rs.viewport_count = 1u;
                rs.viewports[0] = {0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH), 0.0f, 1.0f};
                rs.scissor_count = 1u;
                rs.scissors[0] = {0u, 0u, kW, kH};
                rs.line_width = 1.0f;
                rs.sample_mask = 0xffffu;
                rs.color_blends[0].write_mask = 0xfu;
                A840RtDrawDesc dd{};
                dd.primitive = A840_PRIM_TRIANGLES;
                dd.index_type = A840_INDEX_NONE;
                dd.count = 3u;
                dd.instance_count = 1u;
                st = a840_rt_render_set_program(re, &gp);
                if (st == A840_RT_OK) st = a840_rt_render_set_state(re, &rs);
                if (st == A840_RT_OK) st = a840_rt_render_draw(re, &dd);
                if (st == A840_RT_OK) st = a840_rt_render_end_pass(re);
                a840_rt_render_destroy(re);
            }
            if (st == A840_RT_OK) st = a840_rt_cb_commit(cb);
            if (st == A840_RT_OK) st = a840_rt_cb_wait_until_completed(cb, kTimeoutNs);
        }
        uint32_t matched = 0u;
        uint16_t t0r = 0u, t1r = 0u;
        if (st == A840_RT_OK && dst && dst->cpu_ptr) {
            const auto *base = static_cast<const uint8_t *>(dst->cpu_ptr);
            /* Verify 8 points in EACH of all 4 tiles of 1200x2608 (tile=1152x1792 -> 2x2):
             * (0,0) x<1152,y<1792; (1,0) x>=1152,y<1792; (0,1) x<1152,y>=1792; (1,1) x>=1152,y>=1792. */
            for (uint32_t k = 0u; k < 32u; ++k) {
                const uint32_t quad = k >> 3u;
                const uint32_t sub = k & 7u;
                const uint32_t x = (quad & 1u) ? (1160u + sub * 4u) : (64u + sub * 128u);
                const uint32_t y = (quad & 2u) ? (1856u + sub * 96u) : (64u + sub * 200u);
                const auto *px = reinterpret_cast<const uint16_t *>(base + static_cast<size_t>(y) * dst->pitch_bytes + static_cast<size_t>(x) * 8u);
                if (k == 0u) t0r = px[0];
                if (k == 16u) t1r = px[0];
                /* RGBA(0.25, 0.50, 0.75, 1.0) in FP16 = (0x3400, 0x3800, 0x3a00, 0x3c00) */
                if (px[0] == 0x3400u && px[1] == 0x3800u && px[2] == 0x3a00u && px[3] == 0x3c00u) {
                    ++matched;
                }
            }
        }
        t7Ok = (st == A840_RT_OK && wasMulti && matched == 32u);
        gmemChainOk = (st == A840_RT_OK);
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PROBE T7_GMEM_2T ok=%d m=%u/32 t=%ux%u mt=%d r=%04x/%04x st=%d",
                 t7Ok ? 1 : 0,
                 matched, tx, ty, wasMulti ? 1 : 0, t0r, t1r, static_cast<int>(st));
        a840diag::reportText(msg);
        if (cb) a840_rt_cb_release(cb);
        if (dst) a840_rt_texture_release(dst);
        if (fsConst) a840_rt_buffer_release(fsConst);
        if (fsBo) a840_rt_buffer_release(fsBo);
        if (fsOk) a840_compile_stage_free(&fsSt);
    }

    /* ---- T6a_GMEM_TEX: 1-tile GMEM + inline bindless linear R8 texture + consts_ubo (no TILE6_2) ---- */
    if (gmemChainOk) {
        A840CompiledStage fsSt{};
        A840Ir3StageIoInfo fsIo{};
        A840RtBuffer *fsBo = nullptr, *fsConst = nullptr;
        A840RtTexture *r8Tex = a840ProbeCreateLinearTex(rt, 10u, kDim, kDim, A840_TEX_USAGE_SHADER_READ, 0x80u);
        A840RtTexture *dst = a840ProbeCreateLinearTex(rt, 80u, kDim, kDim, A840_TEX_USAGE_RENDER_TARGET, 0x44u);
        A840RtBuffer *descBo = nullptr, *sdsBo = nullptr;
        A840RtCmdBuffer *cb = nullptr;
        const bool fsOk = vsOk && a840ProbeCompile(rt, A840_STAGE_FRAGMENT, kProbeSwizConstsFsSpv,
                                                   sizeof(kProbeSwizConstsFsSpv) / sizeof(uint32_t),
                                                   &fsSt, &fsIo, &fsBo, &fsConst);
        A840RtStatus st = (fsOk && r8Tex && dst && fsConst && fsIo.consts_ubo_idx >= 0)
                              ? a840_rt_cb_create(q, nullptr, &cb)
                              : A840_RT_STATE_ERROR;
        bool wasGmem = false;
        if (st == A840_RT_OK) {
            uint8_t descMem[128] = {};
            memcpy(descMem, r8Tex->tex_const, sizeof(r8Tex->tex_const));
            A840SampDescInput si{};
            si.min_filter = A840_FILTER_NEAREST;
            si.mag_filter = A840_FILTER_NEAREST;
            si.mip_filter = A840_MIP_NONE;
            si.address_s = A840_ADDRESS_CLAMP_TO_EDGE;
            si.address_t = A840_ADDRESS_CLAMP_TO_EDGE;
            si.address_r = A840_ADDRESS_CLAMP_TO_EDGE;
            si.max_aniso = 1u;
            si.compare_func = A840_COMPARE_DISABLED;
            uint32_t sampW[A840_SAMP_CONST_DWORDS] = {};
            if (a840_encode_samp_const(&si, sampW) == A840_EMIT_OK) {
                memcpy(descMem + 64u, sampW, sizeof(sampW));
            }
            descBo = a840ProbeUploadBuf(rt, descMem, sizeof(descMem));
            uint32_t sdsWords[64] = {};
            A840CmdStream sdsCs{};
            if (descBo && a840_cs_init(&sdsCs, sdsWords, 64u, nullptr, 0u) == A840_EMIT_OK) {
                const uint64_t setVas[2] = {descBo->gpu_va, descBo->gpu_va + 64u};
                const uint32_t uboBytes = fsIo.constant_data_size ? fsIo.constant_data_size : fsSt.const_data_dwords * 4u;
                const uint32_t uboVec4 = (uboBytes + 15u) / 16u;
                if (a840_gfx_sds_emit_bindless(&sdsCs, 2u, setVas) == A840_EMIT_OK &&
                    a840_gfx_sds_emit_ubo(&sdsCs, A840_STAGE_FRAGMENT,
                                          static_cast<uint32_t>(fsIo.consts_ubo_idx),
                                          fsConst->gpu_va, uboVec4) == A840_EMIT_OK) {
                    sdsBo = a840ProbeUploadBuf(rt, sdsWords, sdsCs.used_dwords * sizeof(uint32_t));
                }
            }
            if (!descBo || !sdsBo) {
                st = A840_RT_OOM;
            } else {
                A840RtRenderPassDesc rp{};
                rp.color_count = 1u;
                rp.color_targets[0] = dst;
                rp.color_clear[0] = true;
                rp.color_clear_is_f32[0] = true;
                rp.sample_count = 1u;
                rp.allow_gmem = true;
                rp.color_load_action[0] = A840_RT_LOAD_CLEAR;
                rp.color_store_action[0] = A840_RT_STORE_STORE;
                A840RtRenderEncoder *re = nullptr;
                st = a840_rt_cb_begin_render_pass(cb, &rp, &re);
                if (st == A840_RT_OK) {
                    wasGmem = a840_rt_render_is_gmem(re) && !a840_rt_render_is_gmem_multitile(re);
                    A840RtGraphicsProgramDesc gp{};
                    a840ProbeFillGraphicsDesc(&vsSt, &vsIo, vsBo, &fsSt, &fsIo, fsBo, &gp);
                    A840RtRenderStateDesc rs{};
                    rs.viewport_count = 1u;
                    rs.viewports[0] = {0.0f, 0.0f, static_cast<float>(kDim), static_cast<float>(kDim), 0.0f, 1.0f};
                    rs.scissor_count = 1u;
                    rs.scissors[0] = {0u, 0u, kDim, kDim};
                    rs.line_width = 1.0f;
                    rs.sample_mask = 0xffffu;
                    rs.color_blends[0].write_mask = 0xfu;
                    A840RtSdsGroupDesc grp{};
                    grp.group_id = 0u;
                    grp.enable_mask = A840_SDS_SYSMEM | A840_SDS_GMEM;
                    grp.state_dwords = static_cast<uint32_t>(sdsCs.used_dwords);
                    grp.state_buffer = sdsBo;
                    A840RtDrawDesc dd{};
                    dd.primitive = A840_PRIM_TRIANGLES;
                    dd.index_type = A840_INDEX_NONE;
                    dd.count = 3u;
                    dd.instance_count = 1u;
                    st = a840_rt_render_set_program(re, &gp);
                    if (st == A840_RT_OK) st = a840_rt_render_set_state(re, &rs);
                    if (st == A840_RT_OK) st = a840_rt_render_retain_texture(re, r8Tex);
                    if (st == A840_RT_OK) st = a840_rt_render_retain_buffer(re, descBo);
                    if (st == A840_RT_OK) st = a840_rt_render_retain_buffer(re, fsConst);
                    if (st == A840_RT_OK) st = a840_rt_render_set_sds(re, &grp, 1u);
                    if (st == A840_RT_OK) st = a840_rt_render_draw(re, &dd);
                    if (st == A840_RT_OK) st = a840_rt_render_end_pass(re);
                    a840_rt_render_destroy(re);
                }
                if (st == A840_RT_OK) st = a840_rt_cb_commit(cb);
                if (st == A840_RT_OK) st = a840_rt_cb_wait_until_completed(cb, kTimeoutNs);
            }
        }
        uint32_t matched = 0u, px0 = 0u, px1 = 0u;
        if (st == A840_RT_OK && dst && dst->cpu_ptr) {
            const auto *base = static_cast<const uint8_t *>(dst->cpu_ptr);
            for (uint32_t y = 0u; y < kDim; ++y) {
                const auto *row = reinterpret_cast<const uint32_t *>(base + static_cast<size_t>(y) * dst->pitch_bytes);
                for (uint32_t x = 0u; x < kDim; ++x) {
                    const uint32_t px = row[x];
                    if (x == 0u && y == 0u) px0 = px;
                    if (x == 1u && y == 0u) px1 = px;
                    const uint32_t k = x & 15u;
                    const int expR = a840ProbeF2U8((128.0f / 255.0f) * (0.50f + 0.03125f * static_cast<float>(k & 7u)));
                    const int expG = a840ProbeF2U8(0.25f + 0.03125f * static_cast<float>(k));
                    const int expB = a840ProbeF2U8(0.75f - 0.03125f * static_cast<float>(k));
                    const int expA = a840ProbeF2U8(1.0f);
                    if (a840ProbeCloseU8(px & 0xffu, expB, 3) &&
                        a840ProbeCloseU8((px >> 8) & 0xffu, expG, 3) &&
                        a840ProbeCloseU8((px >> 16) & 0xffu, expR, 3) &&
                        a840ProbeCloseU8((px >> 24) & 0xffu, expA, 2)) {
                        ++matched;
                    }
                }
            }
        }
        t6aOk = (st == A840_RT_OK && wasGmem && matched == kDim * kDim);
        gmemChainOk = (st == A840_RT_OK);
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PROBE T6a_GMEM_TEX ok=%d m=%u/%u gm=%d px=%08x/%08x st=%d",
                 t6aOk ? 1 : 0,
                 matched, kDim * kDim, wasGmem ? 1 : 0, px0, px1, static_cast<int>(st));
        a840diag::reportText(msg);
        if (cb) a840_rt_cb_release(cb);
        if (sdsBo) a840_rt_buffer_release(sdsBo);
        if (descBo) a840_rt_buffer_release(descBo);
        if (dst) a840_rt_texture_release(dst);
        if (r8Tex) a840_rt_texture_release(r8Tex);
        if (fsConst) a840_rt_buffer_release(fsConst);
        if (fsBo) a840_rt_buffer_release(fsBo);
        if (fsOk) a840_compile_stage_free(&fsSt);
    }

    /* ---- T6b_GMEM_FETCH_192: real icon-scale (192x192 = 36,864 px) 2-draw GMEM FetchedColor probe ----
     * sys030: sys029 proved 32x32 fb_lite (UCHE_INV only) missed dirty RB CCU cachelines on 180x180
     * multi-layer desktop icons (32px x 8px black-dot artifact). Test 192x192 directly with Mesa
     * single-WFI CCU_FLUSH_COLOR | UCHE_INV (zero WAIT_MEM_WRITES) and keep fb_lite=false! */
    bool t6bLiteOk = false;
    if (gmemChainOk) {
        const uint32_t kDim6b = 192u;
        A840CompiledStage fsSt{};
        A840Ir3StageIoInfo fsIo{};
        A840RtBuffer *fsBo = nullptr, *fsConst = nullptr;
        const bool fsOk = vsOk && a840ProbeCompile(rt, A840_STAGE_FRAGMENT, kProbeGmemFetchFsSpv,
                                                   sizeof(kProbeGmemFetchFsSpv) / sizeof(uint32_t),
                                                   &fsSt, &fsIo, &fsBo, &fsConst);
        /* sys040: iconservicesagent is permanently locked to pure SYSMEM (ico_gm=0, 100% zero icon dots).
         * Re-enable silicon-gated mode=0 (UCHE_INV-only fb_lite) for backboardd GMEM FetchedColor glass passes! */
        for (int mode = 0; mode < 2 && fsOk; ++mode) {
            const uint32_t interMask = (mode == 0)
                                           ? A840_CACHE_UCHE_INV
                                           : (A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV);
            A840RtTexture *dst = a840ProbeCreateLinearTex(rt, 80u, kDim6b, kDim6b, A840_TEX_USAGE_RENDER_TARGET, 0x11u);
            A840RtBuffer *descBo = nullptr, *sdsBo = nullptr;
            A840RtCmdBuffer *cb = nullptr;
            A840RtStatus st = dst ? a840_rt_cb_create(q, nullptr, &cb) : A840_RT_STATE_ERROR;
            bool wasGmem = false;
            if (st == A840_RT_OK) {
                A840RtRenderPassDesc rp{};
                rp.color_count = 1u;
                rp.color_targets[0] = dst;
                rp.color_clear[0] = true;
                rp.color_clear_is_f32[0] = true;
                rp.color_clear_rgba_f32[0][0] = 0.25f;
                rp.color_clear_rgba_f32[0][1] = 0.50f;
                rp.color_clear_rgba_f32[0][2] = 0.75f;
                rp.color_clear_rgba_f32[0][3] = 1.00f;
                rp.sample_count = 1u;
                rp.allow_gmem = true;
                rp.uses_fbfetch = true;
                rp.color_load_action[0] = A840_RT_LOAD_CLEAR;
                rp.color_store_action[0] = A840_RT_STORE_STORE;
                A840RtRenderEncoder *re = nullptr;
                st = a840_rt_cb_begin_render_pass(cb, &rp, &re);
                if (st == A840_RT_OK) {
                    uint32_t gOff = 0u, gPitch = 0u;
                    wasGmem = a840_rt_render_is_gmem(re) &&
                              a840_rt_render_get_gmem_color_slice(re, 0u, &gOff, &gPitch);
                    a840_rt_render_note_gmem_fbfetch(re);
                    uint32_t tw[A840_TEX_CONST_DWORDS];
                    memcpy(tw, dst->tex_const, sizeof(tw));
                    tw[0] = gOff;
                    tw[1] = (A840_TEX_2D << A840_TEX_1_TYPE_SHIFT) | (1u << A840_TEX_1_DEPTH_SHIFT);
                    tw[3] = (tw[3] & ~(UINT32_C(3) << A840_TEX_3_SWAP_SHIFT)) |
                            (A840_WZYX << A840_TEX_3_SWAP_SHIFT);
                    tw[4] = (tw[4] & A840_TEX_4_SRGB) | UINT32_C(2) /* TILE6_2 */;
                    tw[5] = 0u;
                    tw[6] = gPitch * 8u;
                    tw[7] = 0u;
                    tw[8] = 0u;
                    descBo = a840ProbeUploadBuf(rt, tw, sizeof(tw));
                    uint32_t sdsWords[64] = {};
                    A840CmdStream sdsCs{};
                    if (descBo && a840_cs_init(&sdsCs, sdsWords, 64u, nullptr, 0u) == A840_EMIT_OK) {
                        const uint64_t setVas[1] = {descBo->gpu_va};
                        if (a840_gfx_sds_emit_bindless(&sdsCs, 1u, setVas) == A840_EMIT_OK) {
                            sdsBo = a840ProbeUploadBuf(rt, sdsWords, sdsCs.used_dwords * sizeof(uint32_t));
                        }
                    }
                    if (!descBo || !sdsBo) {
                        st = A840_RT_OOM;
                    } else {
                        if (a840_rt_render_consume_gmem_blit_clean(re)) {
                            st = a840_rt_render_barrier(re, A840_RT_CACHE_CCU_RESOLVE_CLEAN | A840_CACHE_UCHE_INV,
                                                        false, true);
                        }
                        A840RtGraphicsProgramDesc gp{};
                        a840ProbeFillGraphicsDesc(&vsSt, &vsIo, vsBo, &fsSt, &fsIo, fsBo, &gp);
                        A840RtRenderStateDesc rs{};
                        rs.viewport_count = 1u;
                        rs.viewports[0] = {0.0f, 0.0f, static_cast<float>(kDim6b), static_cast<float>(kDim6b), 0.0f, 1.0f};
                        rs.scissor_count = 1u;
                        rs.scissors[0] = {0u, 0u, kDim6b, kDim6b};
                        rs.line_width = 1.0f;
                        rs.sample_mask = 0xffffu;
                        rs.color_blends[0].write_mask = 0xfu;
                        A840RtSdsGroupDesc grp{};
                        grp.group_id = 0u;
                        grp.enable_mask = A840_SDS_SYSMEM | A840_SDS_GMEM;
                        grp.state_dwords = static_cast<uint32_t>(sdsCs.used_dwords);
                        grp.state_buffer = sdsBo;
                        A840RtDrawDesc dd{};
                        dd.primitive = A840_PRIM_TRIANGLES;
                        dd.index_type = A840_INDEX_NONE;
                        dd.count = 3u;
                        dd.instance_count = 1u;
                        if (st == A840_RT_OK) st = a840_rt_render_set_program(re, &gp);
                        if (st == A840_RT_OK) st = a840_rt_render_set_state(re, &rs);
                        if (st == A840_RT_OK) st = a840_rt_render_retain_buffer(re, descBo);
                        if (st == A840_RT_OK) st = a840_rt_render_set_sds(re, &grp, 1u);
                        if (st == A840_RT_OK) st = a840_rt_render_draw(re, &dd);
                        if (st == A840_RT_OK) st = a840_rt_render_barrier(re, interMask, false, true);
                        if (st == A840_RT_OK) st = a840_rt_render_draw(re, &dd);
                        if (st == A840_RT_OK) st = a840_rt_render_end_pass(re);
                    }
                    a840_rt_render_destroy(re);
                }
                if (st == A840_RT_OK) st = a840_rt_cb_commit(cb);
                if (st == A840_RT_OK) st = a840_rt_cb_wait_until_completed(cb, kTimeoutNs);
            }
            uint32_t matched = 0u, px0 = 0u, pxm = 0u;
            if (st == A840_RT_OK && dst && dst->cpu_ptr) {
                const auto *base = static_cast<const uint8_t *>(dst->cpu_ptr);
                for (uint32_t y = 0u; y < kDim6b; ++y) {
                    const auto *row = reinterpret_cast<const uint32_t *>(base + static_cast<size_t>(y) * dst->pitch_bytes);
                    for (uint32_t x = 0u; x < kDim6b; ++x) {
                        const uint32_t px = row[x];
                        if (x == 0u && y == 0u) px0 = px;
                        if (x == 96u && y == 96u) pxm = px;
                        /* 2x (+0.25,+0.25,0,0) on (0.25,0.50,0.75,1.0) = (0.75,1.00,0.75,1.0) -> BGRA 0xffbfffbf */
                        if (a840ProbeCloseU8(px & 0xffu, 0xbf, 3) &&
                            a840ProbeCloseU8((px >> 8) & 0xffu, 0xff, 3) &&
                            a840ProbeCloseU8((px >> 16) & 0xffu, 0xbf, 3) &&
                            a840ProbeCloseU8((px >> 24) & 0xffu, 0xff, 2)) {
                            ++matched;
                        }
                    }
                }
            }
            const bool passOk = (st == A840_RT_OK && wasGmem && matched == kDim6b * kDim6b);
            char msg[128] = {};
            snprintf(msg, sizeof(msg), "A840PROBE T6b_GMEM_FETCH_192 ok=%d m=%u/%u gm=%d px=%08x/%08x st=%d",
                     passOk ? 1 : 0, matched, kDim6b * kDim6b, wasGmem ? 1 : 0, px0, pxm, static_cast<int>(st));
            a840diag::reportText(msg);
            if (cb) a840_rt_cb_release(cb);
            if (sdsBo) a840_rt_buffer_release(sdsBo);
            if (descBo) a840_rt_buffer_release(descBo);
            if (dst) a840_rt_texture_release(dst);
            if (mode == 0 && passOk) {
                t6bLiteOk = true;
                t6bOk = true;
                break;
            } else if (mode == 1 && passOk) {
                t6bOk = true;
            }
        }
        /* ---- T6c_ICON_180_TILED: exact iOS 27 icon geometry (180x180 unaligned TILE6_3 + 3-draw GMEM FetchedColor) ---- */
        if (fsOk && fsBo && t6bOk) {
            constexpr uint32_t kDim6c = 180u;
            A840RtTexture *tiledDst = nullptr;
            A840RtTexture *linRead = a840ProbeCreateLinearTex(
                rt, 80u, kDim6c, kDim6c, A840_TEX_USAGE_RENDER_TARGET | A840_TEX_USAGE_SHADER_READ, 0x22u);
            A840RtBuffer *descBo = nullptr, *sdsBo = nullptr;
            A840RtCmdBuffer *cb = nullptr;
            A840RtStatus st = A840_RT_STATE_ERROR;
            bool wasGmem = false;
            A840RtTextureDesc td{};
            td.mtl_pixel_format = 80u;
            td.tex_type = A840_TEX_2D;
            td.width = kDim6c; td.height = kDim6c; td.depth = 1u;
            td.array_layers = 1u; td.mip_levels = 1u; td.samples = 1u;
            td.tile_mode = A840_TILE_TILED;
            td.usage_flags = A840_TEX_USAGE_RENDER_TARGET | A840_TEX_USAGE_SHADER_READ;
            if (linRead &&
                a840_rt_texture_create(rt, &td, &tiledDst) == A840_RT_OK && tiledDst &&
                a840_rt_cb_create(q, nullptr, &cb) == A840_RT_OK && cb) {
                st = A840_RT_OK;
                A840RtRenderPassDesc rp{};
                rp.color_count = 1u;
                rp.color_targets[0] = tiledDst;
                rp.color_clear[0] = true;
                rp.color_clear_is_f32[0] = true;
                rp.color_clear_rgba_f32[0][0] = 0.00f;
                rp.color_clear_rgba_f32[0][1] = 0.25f;
                rp.color_clear_rgba_f32[0][2] = 0.75f;
                rp.color_clear_rgba_f32[0][3] = 1.00f;
                rp.sample_count = 1u;
                rp.allow_gmem = true;
                rp.uses_fbfetch = true;
                rp.color_load_action[0] = A840_RT_LOAD_CLEAR;
                rp.color_store_action[0] = A840_RT_STORE_STORE;
                A840RtRenderEncoder *re = nullptr;
                st = a840_rt_cb_begin_render_pass(cb, &rp, &re);
                if (st == A840_RT_OK && re) {
                    uint32_t gOff = 0u, gPitch = 0u;
                    wasGmem = a840_rt_render_is_gmem(re) &&
                              a840_rt_render_get_gmem_color_slice(re, 0u, &gOff, &gPitch);
                    a840_rt_render_note_gmem_fbfetch(re);
                    uint32_t tw[A840_TEX_CONST_DWORDS];
                    memcpy(tw, tiledDst->tex_const, sizeof(tw));
                    tw[0] = gOff;
                    tw[1] = (A840_TEX_2D << A840_TEX_1_TYPE_SHIFT) | (1u << A840_TEX_1_DEPTH_SHIFT);
                    tw[3] = (tw[3] & ~(UINT32_C(3) << A840_TEX_3_SWAP_SHIFT)) |
                            (A840_WZYX << A840_TEX_3_SWAP_SHIFT);
                    tw[4] = (tw[4] & A840_TEX_4_SRGB) | UINT32_C(2) /* TILE6_2 */;
                    tw[5] = 0u; tw[6] = gPitch * 8u; tw[7] = 0u; tw[8] = 0u;
                    descBo = a840ProbeUploadBuf(rt, tw, sizeof(tw));
                    uint32_t sdsWords[64] = {};
                    A840CmdStream sdsCs{};
                    if (descBo && a840_cs_init(&sdsCs, sdsWords, 64u, nullptr, 0u) == A840_EMIT_OK) {
                        const uint64_t setVas[1] = {descBo->gpu_va};
                        if (a840_gfx_sds_emit_bindless(&sdsCs, 1u, setVas) == A840_EMIT_OK) {
                            sdsBo = a840ProbeUploadBuf(rt, sdsWords, sdsCs.used_dwords * sizeof(uint32_t));
                        }
                    }
                    if (!descBo || !sdsBo) {
                        st = A840_RT_OOM;
                    } else {
                        if (a840_rt_render_consume_gmem_blit_clean(re)) {
                            st = a840_rt_render_barrier(re, A840_RT_CACHE_CCU_RESOLVE_CLEAN | A840_CACHE_UCHE_INV,
                                                        false, true);
                        }
                        A840RtGraphicsProgramDesc gp{};
                        a840ProbeFillGraphicsDesc(&vsSt, &vsIo, vsBo, &fsSt, &fsIo, fsBo, &gp);
                        A840RtRenderStateDesc rs{};
                        rs.viewport_count = 1u;
                        rs.viewports[0] = {0.0f, 0.0f, static_cast<float>(kDim6c), static_cast<float>(kDim6c), 0.0f, 1.0f};
                        rs.scissor_count = 1u;
                        rs.scissors[0] = {0u, 0u, kDim6c, kDim6c};
                        rs.line_width = 1.0f;
                        rs.sample_mask = 0xffffu;
                        rs.color_blends[0].write_mask = 0xfu;
                        rs.raster_order_feedback = true;
                        A840RtSdsGroupDesc grp{};
                        grp.group_id = 0u;
                        grp.enable_mask = A840_SDS_SYSMEM | A840_SDS_GMEM;
                        grp.state_dwords = static_cast<uint32_t>(sdsCs.used_dwords);
                        grp.state_buffer = sdsBo;
                        A840RtDrawDesc dd{};
                        dd.primitive = A840_PRIM_TRIANGLES;
                        dd.index_type = A840_INDEX_NONE;
                        dd.count = 3u;
                        dd.instance_count = 1u;
                        const uint32_t interMask = (A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV);
                        if (st == A840_RT_OK) st = a840_rt_render_set_program(re, &gp);
                        if (st == A840_RT_OK) st = a840_rt_render_set_state(re, &rs);
                        if (st == A840_RT_OK) st = a840_rt_render_retain_buffer(re, descBo);
                        if (st == A840_RT_OK) st = a840_rt_render_set_sds(re, &grp, 1u);
                        /* 3 consecutive FetchedColor draws (+0.25,+0.25,0,0 each -> (0.75,1.00,0.75,1.0) = 0xffbfffbf) */
                        if (st == A840_RT_OK) st = a840_rt_render_draw(re, &dd);
                        if (st == A840_RT_OK) st = a840_rt_render_barrier(re, interMask, false, true);
                        if (st == A840_RT_OK) st = a840_rt_render_draw(re, &dd);
                        if (st == A840_RT_OK) st = a840_rt_render_barrier(re, interMask, false, true);
                        if (st == A840_RT_OK) st = a840_rt_render_draw(re, &dd);
                        if (st == A840_RT_OK) st = a840_rt_render_end_pass(re);
                    }
                    a840_rt_render_destroy(re);
                }
                if (st == A840_RT_OK) {
                    A840RtBlitEncoder *be = nullptr;
                    st = a840_rt_cb_begin_blit(cb, &be);
                    if (st == A840_RT_OK && be) {
                        A840Rect2D r{0u, 0u, kDim6c, kDim6c};
                        st = a840_rt_blit_barrier(be, A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV, true, true);
                        if (st == A840_RT_OK) st = a840_rt_blit_2d(be, tiledDst, &r, linRead, &r, A840_FILTER_NEAREST);
                        if (st == A840_RT_OK) st = a840_rt_blit_end(be);
                        a840_rt_blit_destroy(be);
                    }
                }
                if (st == A840_RT_OK) st = a840_rt_cb_commit(cb);
                if (st == A840_RT_OK) st = a840_rt_cb_wait_until_completed(cb, kTimeoutNs);
            }
            uint32_t matched = 0u, badX = 999u, badY = 999u, badPx = 0u;
            if (st == A840_RT_OK && linRead && linRead->cpu_ptr) {
                const auto *base = static_cast<const uint8_t *>(linRead->cpu_ptr);
                for (uint32_t y = 0u; y < kDim6c; ++y) {
                    const auto *row = reinterpret_cast<const uint32_t *>(base + static_cast<size_t>(y) * linRead->pitch_bytes);
                    for (uint32_t x = 0u; x < kDim6c; ++x) {
                        const uint32_t px = row[x];
                        if (a840ProbeCloseU8(px & 0xffu, 0xbf, 3) &&
                            a840ProbeCloseU8((px >> 8) & 0xffu, 0xff, 3) &&
                            a840ProbeCloseU8((px >> 16) & 0xffu, 0xbf, 3) &&
                            a840ProbeCloseU8((px >> 24) & 0xffu, 0xff, 2)) {
                            ++matched;
                        } else if (badX == 999u) {
                            badX = x; badY = y; badPx = px;
                        }
                    }
                }
            }
            const bool passOk = (st == A840_RT_OK && wasGmem && matched == kDim6c * kDim6c);
            char msg[128] = {};
            snprintf(msg, sizeof(msg), "A840PROBE T6c_ICON_180_TILED ok=%d m=%u/%u gm=%d bad=%u,%u:%08x st=%d",
                     passOk ? 1 : 0, matched, kDim6c * kDim6c, wasGmem ? 1 : 0, badX, badY, badPx, static_cast<int>(st));
            a840diag::reportText(msg);
            if (cb) a840_rt_cb_release(cb);
            if (sdsBo) a840_rt_buffer_release(sdsBo);
            if (descBo) a840_rt_buffer_release(descBo);
            if (linRead) a840_rt_texture_release(linRead);
            if (tiledDst) a840_rt_texture_release(tiledDst);
        }

        if (fsConst) a840_rt_buffer_release(fsConst);
        if (fsBo) a840_rt_buffer_release(fsBo);
        if (fsOk) a840_compile_stage_free(&fsSt);
    }

    /* ---- T6d_ICON_220_LIN_FP16 & T6e_ICON_220_LIN_RG16 (sys034): exact iconservicesagent
     * linear GMEM targets (220x220 f=115 RGBA16Float & f=65 RG16Float, t=0 LINEAR, gm=1)
     * verified directly via CPU readback with NO manual post-pass blit barrier! ---- */
    if (gmemChainOk) {
        A840CompiledStage fsSt{};
        A840Ir3StageIoInfo fsIo{};
        A840RtBuffer *fsBo = nullptr, *fsConst = nullptr;
        const bool fsOk = vsOk && a840ProbeCompile(rt, A840_STAGE_FRAGMENT, kProbeAliasFsSpv,
                                                   sizeof(kProbeAliasFsSpv) / sizeof(uint32_t),
                                                   &fsSt, &fsIo, &fsBo, &fsConst);
        const uint32_t kIconDim = 220u;
        const uint32_t kFmts[2] = { 115u /* RGBA16Float */, 65u /* RG16Float */ };
        const char *const kNames[2] = { "T6d_ICON_220_LIN_FP16", "T6e_ICON_220_LIN_RG16" };
        for (uint32_t ti = 0u; ti < 2u; ++ti) {
            A840RtTexture *dst = a840ProbeCreateLinearTex(
                rt, kFmts[ti], kIconDim, kIconDim, A840_TEX_USAGE_RENDER_TARGET, 0x22u);
            A840RtCmdBuffer *cb = nullptr;
            A840RtStatus st = (fsOk && dst) ? a840_rt_cb_create(q, nullptr, &cb) : A840_RT_STATE_ERROR;
            bool wasGmem = false;
            if (st == A840_RT_OK) {
                A840RtRenderPassDesc rp{};
                rp.color_count = 1u;
                rp.color_targets[0] = dst;
                rp.color_clear[0] = true;
                rp.color_clear_is_f32[0] = true;
                rp.sample_count = 1u;
                rp.allow_gmem = true;
                rp.color_load_action[0] = A840_RT_LOAD_CLEAR;
                rp.color_store_action[0] = A840_RT_STORE_STORE;
                A840RtRenderEncoder *re = nullptr;
                st = a840_rt_cb_begin_render_pass(cb, &rp, &re);
                if (st == A840_RT_OK && re) {
                    wasGmem = a840_rt_render_is_gmem(re);
                    A840RtGraphicsProgramDesc gp{};
                    a840ProbeFillGraphicsDesc(&vsSt, &vsIo, vsBo, &fsSt, &fsIo, fsBo, &gp);
                    A840RtRenderStateDesc rs{};
                    rs.viewport_count = 1u;
                    rs.viewports[0] = {0.0f, 0.0f, static_cast<float>(kIconDim), static_cast<float>(kIconDim), 0.0f, 1.0f};
                    rs.scissor_count = 1u;
                    rs.scissors[0] = {0u, 0u, kIconDim, kIconDim};
                    rs.line_width = 1.0f;
                    rs.sample_mask = 0xffffu;
                    rs.color_blends[0].write_mask = 0xfu;
                    A840RtDrawDesc dd{};
                    dd.primitive = A840_PRIM_TRIANGLES;
                    dd.index_type = A840_INDEX_NONE;
                    dd.count = 3u;
                    dd.instance_count = 1u;
                    st = a840_rt_render_set_program(re, &gp);
                    if (st == A840_RT_OK) st = a840_rt_render_set_state(re, &rs);
                    if (st == A840_RT_OK) st = a840_rt_render_draw(re, &dd);
                    if (st == A840_RT_OK) st = a840_rt_render_end_pass(re);
                    a840_rt_render_destroy(re);
                }
                /* Intentionally NO manual blit barrier after end_pass: tests real GMEM epilogue! */
                if (st == A840_RT_OK) st = a840_rt_cb_commit(cb);
                if (st == A840_RT_OK) st = a840_rt_cb_wait_until_completed(cb, kTimeoutNs);
            }
            uint32_t matched = 0u, badX = 999u, badY = 999u, badPx = 0u;
            if (st == A840_RT_OK && dst && dst->cpu_ptr) {
                const auto *base = static_cast<const uint8_t *>(dst->cpu_ptr);
                const size_t bpp = (kFmts[ti] == 115u) ? 8u : 4u;
                for (uint32_t y = 0u; y < kIconDim; ++y) {
                    const uint8_t *row = base + static_cast<size_t>(y) * dst->pitch_bytes;
                    for (uint32_t x = 0u; x < kIconDim; ++x) {
                        const auto *px = reinterpret_cast<const uint16_t *>(row + static_cast<size_t>(x) * bpp);
                        const bool ok = (kFmts[ti] == 115u)
                            ? (px[0] == 0x3400u && px[1] == 0x3800u && px[2] == 0x3a00u && px[3] == 0x3c00u)
                            : (px[0] == 0x3400u && px[1] == 0x3800u);
                        if (ok) {
                            ++matched;
                        } else if (badX == 999u) {
                            badX = x; badY = y;
                            badPx = (static_cast<uint32_t>(px[1]) << 16u) | static_cast<uint32_t>(px[0]);
                        }
                    }
                }
            }
            const bool passOk = (st == A840_RT_OK && wasGmem && matched == kIconDim * kIconDim);
            char msg[128] = {};
            snprintf(msg, sizeof(msg), "A840PROBE %s ok=%d m=%u/%u gm=%d bad=%u,%u:%08x st=%d",
                     kNames[ti], passOk ? 1 : 0, matched, kIconDim * kIconDim,
                     wasGmem ? 1 : 0, badX, badY, badPx, static_cast<int>(st));
            a840diag::reportText(msg);
            if (cb) a840_rt_cb_release(cb);
            if (dst) a840_rt_texture_release(dst);
        }
        if (fsConst) a840_rt_buffer_release(fsConst);
        if (fsBo) a840_rt_buffer_release(fsBo);
        if (fsOk) a840_compile_stage_free(&fsSt);
    }

    /* ---- T8_SYS_TO_GMEM: SYSMEM CP_SET_DRAW_STATE(Group 0 -> R8=0x00) followed immediately by
     * 1-tile GMEM inline SDS (R8=0x80). Verifies DISABLE_ALL_GROUPS prevents stale SYSMEM Group 0
     * from clobbering inline GMEM bindings/push constants (root cause of MapKit 0x80000000 fault). ---- */
    bool t8Ok = false;
    if (gmemChainOk) {
        A840CompiledStage fsSt{};
        A840Ir3StageIoInfo fsIo{};
        A840RtBuffer *fsBo = nullptr, *fsConst = nullptr;
        A840RtTexture *r8Zero = a840ProbeCreateLinearTex(rt, 10u, kDim, kDim, A840_TEX_USAGE_SHADER_READ, 0x00u);
        A840RtTexture *r8Half = a840ProbeCreateLinearTex(rt, 10u, kDim, kDim, A840_TEX_USAGE_SHADER_READ, 0x80u);
        A840RtTexture *dstSys = a840ProbeCreateLinearTex(rt, 80u, kDim, kDim, A840_TEX_USAGE_RENDER_TARGET, 0x11u);
        A840RtTexture *dstGm = a840ProbeCreateLinearTex(rt, 80u, kDim, kDim, A840_TEX_USAGE_RENDER_TARGET, 0x11u);
        A840RtBuffer *descSys = nullptr, *sdsSys = nullptr, *descGm = nullptr, *sdsGm = nullptr;
        A840RtCmdBuffer *cbSys = nullptr, *cbGm = nullptr;
        const bool fsOk = vsOk && a840ProbeCompile(rt, A840_STAGE_FRAGMENT, kProbeSwizConstsFsSpv,
                                                   sizeof(kProbeSwizConstsFsSpv) / sizeof(uint32_t),
                                                   &fsSt, &fsIo, &fsBo, &fsConst);
        A840RtStatus st = (fsOk && r8Zero && r8Half && dstSys && dstGm && fsConst && fsIo.consts_ubo_idx >= 0)
                              ? A840_RT_OK
                              : A840_RT_STATE_ERROR;
        bool wasSys = false, wasGm = false;
        if (st == A840_RT_OK) {
            A840SampDescInput si{};
            si.min_filter = A840_FILTER_NEAREST;
            si.mag_filter = A840_FILTER_NEAREST;
            si.mip_filter = A840_MIP_NONE;
            si.address_s = A840_ADDRESS_CLAMP_TO_EDGE;
            si.address_t = A840_ADDRESS_CLAMP_TO_EDGE;
            si.address_r = A840_ADDRESS_CLAMP_TO_EDGE;
            si.max_aniso = 1u;
            si.compare_func = A840_COMPARE_DISABLED;
            uint32_t sampW[A840_SAMP_CONST_DWORDS] = {};
            (void)a840_encode_samp_const(&si, sampW);
            const uint32_t uboBytes = fsIo.constant_data_size ? fsIo.constant_data_size : fsSt.const_data_dwords * 4u;
            const uint32_t uboVec4 = (uboBytes + 15u) / 16u;

            uint8_t d0[128] = {}, d1[128] = {};
            memcpy(d0, r8Zero->tex_const, sizeof(r8Zero->tex_const));
            memcpy(d0 + 64u, sampW, sizeof(sampW));
            memcpy(d1, r8Half->tex_const, sizeof(r8Half->tex_const));
            memcpy(d1 + 64u, sampW, sizeof(sampW));
            descSys = a840ProbeUploadBuf(rt, d0, sizeof(d0));
            descGm = a840ProbeUploadBuf(rt, d1, sizeof(d1));

            uint32_t w0[64] = {}, w1[64] = {};
            A840CmdStream c0{}, c1{};
            if (descSys && a840_cs_init(&c0, w0, 64u, nullptr, 0u) == A840_EMIT_OK) {
                const uint64_t vas0[2] = {descSys->gpu_va, descSys->gpu_va + 64u};
                if (a840_gfx_sds_emit_bindless(&c0, 2u, vas0) == A840_EMIT_OK &&
                    a840_gfx_sds_emit_ubo(&c0, A840_STAGE_FRAGMENT, static_cast<uint32_t>(fsIo.consts_ubo_idx),
                                          fsConst->gpu_va, uboVec4) == A840_EMIT_OK) {
                    sdsSys = a840ProbeUploadBuf(rt, w0, c0.used_dwords * sizeof(uint32_t));
                }
            }
            if (descGm && a840_cs_init(&c1, w1, 64u, nullptr, 0u) == A840_EMIT_OK) {
                const uint64_t vas1[2] = {descGm->gpu_va, descGm->gpu_va + 64u};
                if (a840_gfx_sds_emit_bindless(&c1, 2u, vas1) == A840_EMIT_OK &&
                    a840_gfx_sds_emit_ubo(&c1, A840_STAGE_FRAGMENT, static_cast<uint32_t>(fsIo.consts_ubo_idx),
                                          fsConst->gpu_va, uboVec4) == A840_EMIT_OK) {
                    sdsGm = a840ProbeUploadBuf(rt, w1, c1.used_dwords * sizeof(uint32_t));
                }
            }
            if (!descSys || !sdsSys || !descGm || !sdsGm) {
                st = A840_RT_OOM;
            } else {
                A840RtGraphicsProgramDesc gp{};
                a840ProbeFillGraphicsDesc(&vsSt, &vsIo, vsBo, &fsSt, &fsIo, fsBo, &gp);
                A840RtRenderStateDesc rs{};
                rs.viewport_count = 1u;
                rs.viewports[0] = {0.0f, 0.0f, static_cast<float>(kDim), static_cast<float>(kDim), 0.0f, 1.0f};
                rs.scissor_count = 1u;
                rs.scissors[0] = {0u, 0u, kDim, kDim};
                rs.line_width = 1.0f;
                rs.sample_mask = 0xffffu;
                rs.color_blends[0].write_mask = 0xfu;
                A840RtDrawDesc dd{};
                dd.primitive = A840_PRIM_TRIANGLES;
                dd.index_type = A840_INDEX_NONE;
                dd.count = 3u;
                dd.instance_count = 1u;

                /* Pass 1: SYSMEM with CP_SET_DRAW_STATE Group 0 -> r8Zero */
                st = a840_rt_cb_create(q, nullptr, &cbSys);
                if (st == A840_RT_OK) {
                    A840RtRenderPassDesc rp{};
                    rp.color_count = 1u; rp.color_targets[0] = dstSys;
                    rp.color_clear[0] = true; rp.color_clear_is_f32[0] = true;
                    rp.sample_count = 1u; rp.allow_gmem = false;
                    A840RtRenderEncoder *re = nullptr;
                    st = a840_rt_cb_begin_render_pass(cbSys, &rp, &re);
                    if (st == A840_RT_OK) {
                        wasSys = !a840_rt_render_is_gmem(re);
                        A840RtSdsGroupDesc g0{};
                        g0.group_id = 0u; g0.enable_mask = A840_SDS_SYSMEM | A840_SDS_GMEM;
                        g0.state_dwords = static_cast<uint32_t>(c0.used_dwords); g0.state_buffer = sdsSys;
                        st = a840_rt_render_set_program(re, &gp);
                        if (st == A840_RT_OK) st = a840_rt_render_set_state(re, &rs);
                        if (st == A840_RT_OK) st = a840_rt_render_retain_texture(re, r8Zero);
                        if (st == A840_RT_OK) st = a840_rt_render_retain_buffer(re, descSys);
                        if (st == A840_RT_OK) st = a840_rt_render_retain_buffer(re, fsConst);
                        if (st == A840_RT_OK) st = a840_rt_render_set_sds(re, &g0, 1u);
                        if (st == A840_RT_OK) st = a840_rt_render_draw(re, &dd);
                        if (st == A840_RT_OK) st = a840_rt_render_end_pass(re);
                        a840_rt_render_destroy(re);
                    }
                    if (st == A840_RT_OK) st = a840_rt_cb_commit(cbSys);
                    if (st == A840_RT_OK) st = a840_rt_cb_wait_until_completed(cbSys, kTimeoutNs);
                }

                /* Pass 2: GMEM inline SDS -> r8Half (must NOT be clobbered by stale Group 0!) */
                if (st == A840_RT_OK) st = a840_rt_cb_create(q, nullptr, &cbGm);
                if (st == A840_RT_OK) {
                    A840RtRenderPassDesc rp{};
                    rp.color_count = 1u; rp.color_targets[0] = dstGm;
                    rp.color_clear[0] = true; rp.color_clear_is_f32[0] = true;
                    rp.sample_count = 1u; rp.allow_gmem = true;
                    rp.color_load_action[0] = A840_RT_LOAD_CLEAR;
                    rp.color_store_action[0] = A840_RT_STORE_STORE;
                    A840RtRenderEncoder *re = nullptr;
                    st = a840_rt_cb_begin_render_pass(cbGm, &rp, &re);
                    if (st == A840_RT_OK) {
                        wasGm = a840_rt_render_is_gmem(re);
                        A840RtSdsGroupDesc g1{};
                        g1.group_id = 0u; g1.enable_mask = A840_SDS_SYSMEM | A840_SDS_GMEM;
                        g1.state_dwords = static_cast<uint32_t>(c1.used_dwords); g1.state_buffer = sdsGm;
                        st = a840_rt_render_set_program(re, &gp);
                        if (st == A840_RT_OK) st = a840_rt_render_set_state(re, &rs);
                        if (st == A840_RT_OK) st = a840_rt_render_retain_texture(re, r8Half);
                        if (st == A840_RT_OK) st = a840_rt_render_retain_buffer(re, descGm);
                        if (st == A840_RT_OK) st = a840_rt_render_retain_buffer(re, fsConst);
                        if (st == A840_RT_OK) st = a840_rt_render_set_sds(re, &g1, 1u);
                        if (st == A840_RT_OK) st = a840_rt_render_draw(re, &dd);
                        if (st == A840_RT_OK) st = a840_rt_render_end_pass(re);
                        a840_rt_render_destroy(re);
                    }
                    if (st == A840_RT_OK) st = a840_rt_cb_commit(cbGm);
                    if (st == A840_RT_OK) st = a840_rt_cb_wait_until_completed(cbGm, kTimeoutNs);
                }
            }
        }
        uint32_t matched = 0u, px0 = 0u, px1 = 0u;
        if (st == A840_RT_OK && dstGm && dstGm->cpu_ptr) {
            const auto *base = static_cast<const uint8_t *>(dstGm->cpu_ptr);
            for (uint32_t y = 0u; y < kDim; ++y) {
                const auto *row = reinterpret_cast<const uint32_t *>(base + static_cast<size_t>(y) * dstGm->pitch_bytes);
                for (uint32_t x = 0u; x < kDim; ++x) {
                    const uint32_t px = row[x];
                    if (x == 0u && y == 0u) px0 = px;
                    if (x == 1u && y == 0u) px1 = px;
                    const uint32_t k = x & 15u;
                    const int expR = a840ProbeF2U8((128.0f / 255.0f) * (0.50f + 0.03125f * static_cast<float>(k & 7u)));
                    const int expG = a840ProbeF2U8(0.25f + 0.03125f * static_cast<float>(k));
                    const int expB = a840ProbeF2U8(0.75f - 0.03125f * static_cast<float>(k));
                    if (a840ProbeCloseU8(px & 0xffu, expB, 3) &&
                        a840ProbeCloseU8((px >> 8) & 0xffu, expG, 3) &&
                        a840ProbeCloseU8((px >> 16) & 0xffu, expR, 3) &&
                        a840ProbeCloseU8((px >> 24) & 0xffu, 255, 2)) {
                        ++matched;
                    }
                }
            }
        }
        t8Ok = (st == A840_RT_OK && wasSys && wasGm && matched == kDim * kDim);
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PROBE T8_SYS_TO_GMEM ok=%d m=%u/%u sg=%d/%d px=%08x/%08x st=%d",
                 t8Ok ? 1 : 0, matched, kDim * kDim, wasSys ? 1 : 0, wasGm ? 1 : 0, px0, px1, static_cast<int>(st));
        a840diag::reportText(msg);
        if (cbGm) a840_rt_cb_release(cbGm);
        if (cbSys) a840_rt_cb_release(cbSys);
        if (sdsGm) a840_rt_buffer_release(sdsGm);
        if (descGm) a840_rt_buffer_release(descGm);
        if (sdsSys) a840_rt_buffer_release(sdsSys);
        if (descSys) a840_rt_buffer_release(descSys);
        if (dstGm) a840_rt_texture_release(dstGm);
        if (dstSys) a840_rt_texture_release(dstSys);
        if (r8Half) a840_rt_texture_release(r8Half);
        if (r8Zero) a840_rt_texture_release(r8Zero);
        if (fsConst) a840_rt_buffer_release(fsConst);
        if (fsBo) a840_rt_buffer_release(fsBo);
        if (fsOk) a840_compile_stage_free(&fsSt);
    }

    {
        const bool allowGmem = t5aOk && t5bOk && t6aOk && t8Ok;
        const bool allowMulti = allowGmem && t7Ok;
        const bool allowFetch = allowGmem && t6bOk;
        a840_rt_set_gmem_caps(allowGmem, allowMulti, allowFetch);
        a840_rt_set_gmem_fb_lite(t6bLiteOk);
        char gmsg[128] = {};
        snprintf(gmsg, sizeof(gmsg), "A840GMEM_GATES gm=%d mt=%d fb=%d fl=%d ico_gm=0",
                 allowGmem ? 1 : 0, allowMulti ? 1 : 0, allowFetch ? 1 : 0, t6bLiteOk ? 1 : 0);
        a840diag::reportText(gmsg);
    }

    /* ---- T9a_4XMSAA_D32S8 (sys027): Real-silicon test of MapKit's 4x MSAA + Depth32Float_Stencil8
     * (260) SYSMEM clear + depth test/write + 2D MSAA resolve to linear BGRA8. ---- */
    {
        A840CompiledStage fsSt{};
        A840Ir3StageIoInfo fsIo{};
        A840RtBuffer *fsBo = nullptr, *fsConst = nullptr;
        A840RtTexture *msaaColor = nullptr, *msaaDs = nullptr;
        A840RtTexture *resolveDst = a840ProbeCreateLinearTex(rt, 80u, kDim, kDim, A840_TEX_USAGE_RENDER_TARGET, 0x11u);
        {
            A840RtTextureDesc md{};
            md.mtl_pixel_format = 80u;
            md.tex_type = A840_TEX_2D;
            md.width = kDim; md.height = kDim; md.depth = 1u;
            md.array_layers = 1u; md.mip_levels = 1u; md.samples = 4u;
            md.tile_mode = A840_TILE_TILED;
            md.usage_flags = A840_TEX_USAGE_RENDER_TARGET;
            (void)a840_rt_texture_create(rt, &md, &msaaColor);
        }
        {
            A840RtTextureDesc dd{};
            dd.mtl_pixel_format = 260u; /* MTLPixelFormatDepth32Float_Stencil8 */
            dd.tex_type = A840_TEX_2D;
            dd.width = kDim; dd.height = kDim; dd.depth = 1u;
            dd.array_layers = 1u; dd.mip_levels = 1u; dd.samples = 4u;
            dd.tile_mode = A840_TILE_TILED;
            dd.usage_flags = A840_TEX_USAGE_RENDER_TARGET;
            (void)a840_rt_texture_create(rt, &dd, &msaaDs);
        }
        A840RtCmdBuffer *cb = nullptr;
        const bool fsOk = vsOk && a840ProbeCompile(rt, A840_STAGE_FRAGMENT, kProbeAliasFsSpv,
                                                   sizeof(kProbeAliasFsSpv) / sizeof(uint32_t),
                                                   &fsSt, &fsIo, &fsBo, &fsConst);
        A840RtStatus st = (fsOk && msaaColor && msaaDs && resolveDst)
                              ? a840_rt_cb_create(q, nullptr, &cb)
                              : A840_RT_STATE_ERROR;
        if (st == A840_RT_OK) {
            A840RtRenderPassDesc rp{};
            rp.color_count = 1u;
            rp.color_targets[0] = msaaColor;
            rp.color_resolve_targets[0] = resolveDst;
            rp.color_load_action[0] = A840_RT_LOAD_CLEAR;
            rp.color_store_action[0] = A840_RT_STORE_RESOLVE;
            rp.color_clear[0] = true;
            rp.color_clear_is_f32[0] = true;
            rp.color_clear_rgba_f32[0][3] = 1.0f;
            rp.color_clear_values[0][3] = 0xffu;
            rp.depth_target = msaaDs;
            rp.depth_load_action = A840_RT_LOAD_CLEAR;
            rp.depth_store_action = A840_RT_STORE_DONT_CARE;
            rp.depth_clear = true;
            rp.depth_clear_value = 1.0f;
            rp.stencil_target = msaaDs;
            rp.stencil_load_action = A840_RT_LOAD_CLEAR;
            rp.stencil_store_action = A840_RT_STORE_DONT_CARE;
            rp.stencil_clear = true;
            rp.stencil_clear_value = 0u;
            rp.sample_count = 4u;
            rp.has_msaa_resolve = true;
            rp.allow_gmem = false;
            A840RtRenderEncoder *re = nullptr;
            st = a840_rt_cb_begin_render_pass(cb, &rp, &re);
            if (st == A840_RT_OK) {
                A840RtGraphicsProgramDesc gp{};
                a840ProbeFillGraphicsDesc(&vsSt, &vsIo, vsBo, &fsSt, &fsIo, fsBo, &gp);
                A840RtRenderStateDesc rs{};
                rs.viewport_count = 1u; rs.scissor_count = 1u;
                rs.viewports[0] = {0.0f, 0.0f, static_cast<float>(kDim), static_cast<float>(kDim), 0.0f, 1.0f};
                rs.scissors[0] = {0u, 0u, kDim, kDim};
                rs.line_width = 1.0f;
                rs.sample_mask = 0xffffu;
                rs.depth_test = true;
                rs.depth_write = true;
                rs.depth_compare = 1u; /* LESS */
                rs.color_blends[0].write_mask = 0xfu;
                A840RtDrawDesc dd{};
                dd.primitive = A840_PRIM_TRIANGLES;
                dd.index_type = A840_INDEX_NONE;
                dd.count = 3u; dd.instance_count = 1u;
                st = a840_rt_render_set_program(re, &gp);
                if (st == A840_RT_OK) st = a840_rt_render_set_state(re, &rs);
                if (st == A840_RT_OK) st = a840_rt_render_draw(re, &dd);
                if (st == A840_RT_OK) st = a840_rt_render_end_pass(re);
                a840_rt_render_destroy(re);
            }
            if (st == A840_RT_OK) st = a840_rt_cb_commit(cb);
            if (st == A840_RT_OK) st = a840_rt_cb_wait_until_completed(cb, kTimeoutNs);
        }
        int pSt = 0;
        {
            A840RtBufferDesc pd{};
            pd.size_bytes = 4096u;
            pd.alignment = 4096u;
            pd.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_CPU_VISIBLE;
            A840RtBuffer *pb = nullptr;
            pSt = static_cast<int>(a840_rt_buffer_create(rt, &pd, &pb));
            if (pb) a840_rt_buffer_release(pb);
        }
        uint32_t matched = 0u, px0 = 0u, pxm = 0u;
        if (st == A840_RT_OK && resolveDst && resolveDst->cpu_ptr) {
            const auto *base = static_cast<const uint8_t *>(resolveDst->cpu_ptr);
            for (uint32_t y = 0u; y < kDim; ++y) {
                const auto *row = reinterpret_cast<const uint32_t *>(base + static_cast<size_t>(y) * resolveDst->pitch_bytes);
                for (uint32_t x = 0u; x < kDim; ++x) {
                    const uint32_t px = row[x];
                    if (x == 0u && y == 0u) px0 = px;
                    if (x == 16u && y == 16u) pxm = px;
                    if (a840ProbeCloseU8(px & 0xffu, 0xbf, 3) &&
                        a840ProbeCloseU8((px >> 8) & 0xffu, 0x80, 3) &&
                        a840ProbeCloseU8((px >> 16) & 0xffu, 0x40, 3) &&
                        a840ProbeCloseU8((px >> 24) & 0xffu, 0xff, 2)) {
                        ++matched;
                    }
                }
            }
        }
        const bool t9aOk = (st == A840_RT_OK && pSt == 0 && matched == kDim * kDim);
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PROBE T9a_4XMSAA_D32S8 ok=%d m=%u/%u px=%08x/%08x st=%d p=%d",
                 t9aOk ? 1 : 0, matched, kDim * kDim, px0, pxm, static_cast<int>(st), pSt);
        a840diag::reportText(msg);
        if (cb) a840_rt_cb_release(cb);
        if (resolveDst) a840_rt_texture_release(resolveDst);
        if (msaaDs) a840_rt_texture_release(msaaDs);
        if (msaaColor) a840_rt_texture_release(msaaColor);
        if (fsConst) a840_rt_buffer_release(fsConst);
        if (fsBo) a840_rt_buffer_release(fsBo);
        if (fsOk) a840_compile_stage_free(&fsSt);
    }

    /* ---- T9b_ARGTABLE_PUSH64 (sys027): Real-silicon test of push_const_base=64 + inline SDS
     * CP_LOAD_STATE6_FRAG + shps preamble + argTable[+8] -> (+0x80000000) -> ldg vec4. ---- */
    {
        A840CompiledStage fsSt{};
        A840Ir3StageIoInfo fsIo{};
        A840RtBuffer *fsBo = nullptr, *fsConst = nullptr;
        A840RtTexture *dst = a840ProbeCreateLinearTex(rt, 80u, kDim, kDim, A840_TEX_USAGE_RENDER_TARGET, 0x11u);
        const float rgba[4] = {0.25f, 0.50f, 0.75f, 1.0f};
        A840RtBuffer *dataBo = a840ProbeUploadBuf(rt, rgba, sizeof(rgba));
        A840RtBuffer *argBo = nullptr;
        if (dataBo) {
            const uint64_t argWords[4] = {0u, dataBo->gpu_va - UINT64_C(0x80000000), 0u, 0u};
            argBo = a840ProbeUploadBuf(rt, argWords, sizeof(argWords));
        }
        A840RtCmdBuffer *cb = nullptr;
        const bool fsOk = vsOk && a840ProbeCompile(rt, A840_STAGE_FRAGMENT, kProbeArgTablePush64FsSpv,
                                                   sizeof(kProbeArgTablePush64FsSpv) / sizeof(uint32_t),
                                                   &fsSt, &fsIo, &fsBo, &fsConst);
        A840RtStatus st = (fsOk && dst && dataBo && argBo && fsIo.push_const_size_vec4 > 0u)
                              ? a840_rt_cb_create(q, nullptr, &cb)
                              : A840_RT_STATE_ERROR;
        if (st == A840_RT_OK) {
            A840RtRenderPassDesc rp{};
            rp.color_count = 1u;
            rp.color_targets[0] = dst;
            rp.color_load_action[0] = A840_RT_LOAD_CLEAR;
            rp.color_store_action[0] = A840_RT_STORE_STORE;
            rp.color_clear[0] = true;
            rp.sample_count = 1u;
            rp.allow_gmem = false;
            A840RtRenderEncoder *re = nullptr;
            st = a840_rt_cb_begin_render_pass(cb, &rp, &re);
            if (st == A840_RT_OK) {
                A840RtGraphicsProgramDesc gp{};
                a840ProbeFillGraphicsDesc(&vsSt, &vsIo, vsBo, &fsSt, &fsIo, fsBo, &gp);
                A840RtRenderStateDesc rs{};
                rs.viewport_count = 1u; rs.scissor_count = 1u;
                rs.viewports[0] = {0.0f, 0.0f, static_cast<float>(kDim), static_cast<float>(kDim), 0.0f, 1.0f};
                rs.scissors[0] = {0u, 0u, kDim, kDim};
                rs.line_width = 1.0f;
                rs.sample_mask = 0xffffu;
                rs.color_blends[0].write_mask = 0xfu;
                uint32_t pushWords[16] = {};
                const uint64_t argVa = argBo->gpu_va;
                memcpy(pushWords, &argVa, sizeof(argVa));
                uint32_t sdsWords[64] = {};
                A840CmdStream sdsCs{};
                if (a840_cs_init(&sdsCs, sdsWords, 64u, nullptr, 0u) == A840_EMIT_OK) {
                    A840GfxConstUpload up{};
                    up.stage = A840_STAGE_FRAGMENT;
                    up.dst_vec4 = fsIo.push_const_dst_vec4;
                    up.count_vec4 = fsIo.push_const_size_vec4 < 4u ? fsIo.push_const_size_vec4 : 4u;
                    up.constlen_vec4 = fsSt.constlen_vec4;
                    up.words = pushWords;
                    if (a840_gfx_sds_emit_consts(&sdsCs, &up) != A840_EMIT_OK) st = A840_RT_STATE_ERROR;
                } else {
                    st = A840_RT_STATE_ERROR;
                }
                A840RtDrawDesc dd{};
                dd.primitive = A840_PRIM_TRIANGLES;
                dd.index_type = A840_INDEX_NONE;
                dd.count = 3u; dd.instance_count = 1u;
                if (st == A840_RT_OK) st = a840_rt_render_set_program(re, &gp);
                if (st == A840_RT_OK) st = a840_rt_render_set_state(re, &rs);
                if (st == A840_RT_OK) st = a840_rt_render_retain_buffer(re, dataBo);
                if (st == A840_RT_OK) st = a840_rt_render_retain_buffer(re, argBo);
                if (st == A840_RT_OK) st = a840_rt_render_emit_inline_sds(re, sdsWords, sdsCs.used_dwords);
                if (st == A840_RT_OK) st = a840_rt_render_draw(re, &dd);
                if (st == A840_RT_OK) st = a840_rt_render_end_pass(re);
                a840_rt_render_destroy(re);
            }
            if (st == A840_RT_OK) st = a840_rt_cb_commit(cb);
            if (st == A840_RT_OK) st = a840_rt_cb_wait_until_completed(cb, kTimeoutNs);
        }
        int pSt = 0;
        {
            A840RtBufferDesc pd{};
            pd.size_bytes = 4096u;
            pd.alignment = 4096u;
            pd.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_CPU_VISIBLE;
            A840RtBuffer *pb = nullptr;
            pSt = static_cast<int>(a840_rt_buffer_create(rt, &pd, &pb));
            if (pb) a840_rt_buffer_release(pb);
        }
        uint32_t matched = 0u, px0 = 0u;
        if (st == A840_RT_OK && dst && dst->cpu_ptr) {
            const auto *base = static_cast<const uint8_t *>(dst->cpu_ptr);
            for (uint32_t y = 0u; y < kDim; ++y) {
                const auto *row = reinterpret_cast<const uint32_t *>(base + static_cast<size_t>(y) * dst->pitch_bytes);
                for (uint32_t x = 0u; x < kDim; ++x) {
                    const uint32_t px = row[x];
                    if (x == 0u && y == 0u) px0 = px;
                    if (a840ProbeCloseU8(px & 0xffu, 0xbf, 3) &&
                        a840ProbeCloseU8((px >> 8) & 0xffu, 0x80, 3) &&
                        a840ProbeCloseU8((px >> 16) & 0xffu, 0x40, 3) &&
                        a840ProbeCloseU8((px >> 24) & 0xffu, 0xff, 2)) {
                        ++matched;
                    }
                }
            }
        }
        const bool t9bOk = (st == A840_RT_OK && pSt == 0 && matched == kDim * kDim);
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PROBE T9b_ARG_PUSH64 ok=%d m=%u/%u pb=%u px=%08x st=%d p=%d",
                 t9bOk ? 1 : 0, matched, kDim * kDim, fsIo.push_const_base_bytes, px0, static_cast<int>(st), pSt);
        a840diag::reportText(msg);
        if (cb) a840_rt_cb_release(cb);

        /* T10_MULTIDRAW_SYSMEM (sys029): 4 back-to-back draws in ONE SYSMEM pass on same
         * argTable+0x80000000 shader with mid-pass render_set_state + SP_GFX_BINDLESS_INVALIDATE
         * (0xab08) + SP_UPDATE_CNTL (0xab1f) + changing push constants! */
        if (t9bOk && dst && fsBo && dataBo && argBo) {
            A840RtBuffer *dataBo2 = nullptr, *argBo2 = nullptr;
            A840RtBufferDesc bd2{};
            bd2.size_bytes = 4096u; bd2.alignment = 4096u;
            bd2.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_CPU_VISIBLE;
            A840RtStatus st10 = a840_rt_buffer_create(rt, &bd2, &dataBo2);
            if (st10 == A840_RT_OK) st10 = a840_rt_buffer_create(rt, &bd2, &argBo2);
            if (st10 == A840_RT_OK && dataBo2 && dataBo2->cpu_ptr && argBo2 && argBo2->cpu_ptr) {
                const float rgba2[4] = {0.75f, 0.25f, 0.50f, 1.0f}; /* BGRA -> 0xffbf4080 */
                memcpy(dataBo2->cpu_ptr, rgba2, sizeof(rgba2));
                const uint64_t biased2 = dataBo2->gpu_va - UINT64_C(0x80000000);
                memset(argBo2->cpu_ptr, 0, 64u);
                memcpy(static_cast<uint8_t *>(argBo2->cpu_ptr) + 8u, &biased2, sizeof(biased2));
            }
            A840RtCmdBuffer *cb10 = nullptr;
            if (st10 == A840_RT_OK) st10 = a840_rt_cb_create(q, nullptr, &cb10);
            if (st10 == A840_RT_OK) {
                A840RtRenderPassDesc rp10{};
                rp10.color_count = 1u;
                rp10.color_targets[0] = dst;
                rp10.color_load_action[0] = A840_RT_LOAD_CLEAR;
                rp10.color_store_action[0] = A840_RT_STORE_STORE;
                rp10.color_clear[0] = true;
                rp10.sample_count = 1u; rp10.allow_gmem = false;
                A840RtRenderEncoder *re10 = nullptr;
                st10 = a840_rt_cb_begin_render_pass(cb10, &rp10, &re10);
                if (st10 == A840_RT_OK) {
                    A840RtGraphicsProgramDesc gp10{};
                    a840ProbeFillGraphicsDesc(&vsSt, &vsIo, vsBo, &fsSt, &fsIo, fsBo, &gp10);
                    A840RtRenderStateDesc rs10{};
                    rs10.viewport_count = 1u; rs10.scissor_count = 1u;
                    rs10.viewports[0] = {0.0f, 0.0f, static_cast<float>(kDim), static_cast<float>(kDim), 0.0f, 1.0f};
                    rs10.scissors[0] = {0u, 0u, kDim, kDim};
                    rs10.line_width = 1.0f; rs10.sample_mask = 0xffffu;
                    rs10.color_blends[0].write_mask = 0xfu;
                    A840RtDrawDesc dd10{};
                    dd10.primitive = A840_PRIM_TRIANGLES; dd10.index_type = A840_INDEX_NONE;
                    dd10.count = 3u; dd10.instance_count = 1u;
                    if (st10 == A840_RT_OK) st10 = a840_rt_render_set_program(re10, &gp10);
                    if (st10 == A840_RT_OK) st10 = a840_rt_render_retain_buffer(re10, dataBo);
                    if (st10 == A840_RT_OK) st10 = a840_rt_render_retain_buffer(re10, argBo);
                    if (st10 == A840_RT_OK) st10 = a840_rt_render_retain_buffer(re10, dataBo2);
                    if (st10 == A840_RT_OK) st10 = a840_rt_render_retain_buffer(re10, argBo2);
                    for (uint32_t d = 0u; d < 4u && st10 == A840_RT_OK; ++d) {
                        if (d == 0u || d == 1u || d == 3u) {
                            rs10.cull_back = (d == 1u);
                            st10 = a840_rt_render_set_state(re10, &rs10);
                        }
                        uint32_t pw[16] = {};
                        const uint64_t av = (d & 1u) ? argBo2->gpu_va : argBo->gpu_va;
                        memcpy(pw, &av, sizeof(av));
                        uint32_t sw[64] = {};
                        A840CmdStream scs{};
                        if (st10 == A840_RT_OK && a840_cs_init(&scs, sw, 64u, nullptr, 0u) == A840_EMIT_OK) {
                            const uint32_t blInv = 0xffu;
                            const uint32_t spUpd = A840_UPDATE_VS | A840_UPDATE_FS;
                            (void)a840_cs_emit_pkt4(&scs, A840_REG_SP_GFX_BINDLESS_INVALIDATE, &blInv, 1u);
                            (void)a840_cs_emit_pkt4(&scs, A840_REG_SP_UPDATE_CNTL, &spUpd, 1u);
                            A840GfxConstUpload up{};
                            up.stage = A840_STAGE_FRAGMENT;
                            up.dst_vec4 = fsIo.push_const_dst_vec4;
                            up.count_vec4 = fsIo.push_const_size_vec4 < 4u ? fsIo.push_const_size_vec4 : 4u;
                            up.constlen_vec4 = fsSt.constlen_vec4;
                            up.words = pw;
                            if (a840_gfx_sds_emit_consts(&scs, &up) != A840_EMIT_OK) st10 = A840_RT_STATE_ERROR;
                        } else if (st10 == A840_RT_OK) {
                            st10 = A840_RT_STATE_ERROR;
                        }
                        if (st10 == A840_RT_OK) st10 = a840_rt_render_emit_inline_sds(re10, sw, scs.used_dwords);
                        if (st10 == A840_RT_OK) st10 = a840_rt_render_draw(re10, &dd10);
                    }
                    if (st10 == A840_RT_OK) st10 = a840_rt_render_end_pass(re10);
                    a840_rt_render_destroy(re10);
                }
                if (st10 == A840_RT_OK) st10 = a840_rt_cb_commit(cb10);
                if (st10 == A840_RT_OK) st10 = a840_rt_cb_wait_until_completed(cb10, kTimeoutNs);
            }
            uint32_t m10 = 0u, px10 = 0u;
            if (st10 == A840_RT_OK && dst->cpu_ptr) {
                const auto *base = static_cast<const uint8_t *>(dst->cpu_ptr);
                for (uint32_t y = 0u; y < kDim; ++y) {
                    const auto *row = reinterpret_cast<const uint32_t *>(base + static_cast<size_t>(y) * dst->pitch_bytes);
                    for (uint32_t x = 0u; x < kDim; ++x) {
                        const uint32_t px = row[x];
                        if (x == 0u && y == 0u) px10 = px;
                        if (a840ProbeCloseU8(px & 0xffu, 0x80, 3) &&
                            a840ProbeCloseU8((px >> 8) & 0xffu, 0x40, 3) &&
                            a840ProbeCloseU8((px >> 16) & 0xffu, 0xbf, 3) &&
                            a840ProbeCloseU8((px >> 24) & 0xffu, 0xff, 2)) {
                            ++m10;
                        }
                    }
                }
            }
            const bool t10Ok = (st10 == A840_RT_OK && m10 == kDim * kDim);
            char msg10[128] = {};
            snprintf(msg10, sizeof(msg10), "A840PROBE T10_MULTIDRAW_SYSMEM ok=%d m=%u/%u px=%08x st=%d",
                     t10Ok ? 1 : 0, m10, kDim * kDim, px10, static_cast<int>(st10));
            a840diag::reportText(msg10);
            if (cb10) a840_rt_cb_release(cb10);
            if (argBo2) a840_rt_buffer_release(argBo2);
            if (dataBo2) a840_rt_buffer_release(dataBo2);
        }
        if (argBo) a840_rt_buffer_release(argBo);
        if (dataBo) a840_rt_buffer_release(dataBo);
        if (dst) a840_rt_texture_release(dst);
        if (fsConst) a840_rt_buffer_release(fsConst);
        if (fsBo) a840_rt_buffer_release(fsBo);
        if (fsOk) a840_compile_stage_free(&fsSt);
    }

    if (vsConst) a840_rt_buffer_release(vsConst);
    if (vsBo) a840_rt_buffer_release(vsBo);
    if (vsOk) a840_compile_stage_free(&vsSt);
    a840_rt_queue_destroy(q);
}

static id<MTLDevice> createSystemDeviceForPort(unsigned port, const A840SysPublishPolicy *policy)
{
    if (!port || !policy || !policy->allow_device_creation) return nil;
    const char *procName = getprogname() ?: "";
    const BOOL isRenderServer = (policy->proc_role == A840_SYS_ROLE_RENDER_SERVER);
    const BOOL isHwTest = (strcmp(procName, "NezhaGpuTest") == 0);
    if (!isRenderServer && !isHwTest && !isProcessAllowedByClientsFile(procName)) {
        return nil;
    }

    a840diag::installExceptionHandler();

    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_LOCAL);
    if (!iokit) return nil;
    auto retainFn = reinterpret_cast<int (*)(unsigned)>(dlsym(iokit, "IOObjectRetain"));
    auto openFn = reinterpret_cast<kern_return_t (*)(mach_port_t, task_port_t, uint32_t, mach_port_t *)>(
        dlsym(iokit, "IOServiceOpen"));
    auto entryIdFn = reinterpret_cast<kern_return_t (*)(mach_port_t, uint64_t *)>(
        dlsym(iokit, "IORegistryEntryGetRegistryEntryID"));
    if (!openFn) return nil;

    /* Retain accelerator port for progress markers and backboardd GOP scanout loop. */
    if (retainFn) retainFn(port);
    a840diag::setAcceleratorPort(port);
    if (isRenderServer || isHwTest) a840diag::markPort(port, 0x6800u);

    /* Ensure plain linear 8-bit BGRA IOSurfaces/framebuffers (no Apple-proprietary AFBC/XR10/EDR compression). */
    a840SetQuartzCoreEdrEnv();
    CFPreferencesSetAppValue(CFSTR("CAEnableFramebufferCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
    CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
    if (isRenderServer) {
        CFPreferencesSetAppValue(CFSTR("CAEnableDeepFramebuffer"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
        a840diag::reportText("PUB iPhone24A446: a840-native EDR=1");
    }

    uint64_t registryID = A840_KAANAPALI_CHIP_ID;
    if (entryIdFn) {
        (void)entryIdFn(port, &registryID);
    }

    mach_port_t connection = MACH_PORT_NULL;
    if (openFn(port, mach_task_self(), kNativeOpenType, &connection) != KERN_SUCCESS ||
        connection == MACH_PORT_NULL) {
        a840diag::markPort(port, 0x68f1u);
        return nil;
    }

    NSError *error = nil;
    A840IokitTransport *transport = [[A840IokitTransport alloc] initWithConnection:connection
                                                                    takesOwnership:YES
                                                                             error:&error];
    if (!transport) {
        a840diag::markPort(port, 0x68f2u);
        return nil;
    }

    A840MTLNativePipelineProvider *provider = [[A840MTLNativePipelineProvider alloc] init];
    if (!provider) return nil;

    A840MTLDevice *device = [[A840MTLDevice alloc] initWithTransport:transport
                                                    pipelineProvider:provider
                                                         processRole:policy->proc_role
                                                          registryID:registryID
                                                               error:&error];
    if (!device) {
        a840diag::markPort(port, 0x68f2u);
        return nil;
    }
    a840_mtl_install_phase3_hwtest_adapters();
    if (isRenderServer || isHwTest) a840diag::markPort(port, 0x6802u);

    if (isRenderServer) {
        static dispatch_once_t sProbeOnce;
        dispatch_once(&sProbeOnce, ^{
            a840RunSiliconProbe(device);
        });
        [device.scanoutBridge startGopScanoutLoopWithAcceleratorPort:port];
    }
    if (isRenderServer || isHwTest) a840diag::markPort(port, 0x6803u);
    return device;
}

} /* namespace */

@implementation NativeAdrenoMetalDevice

- (void)initLimits {}
- (void)initFeatureQueries {}
- (void)initGPUFamilySupport {}
- (void)initWorkarounds {}

- (id)initWithAcceleratorPort:(unsigned)port
{
    self = [super init];
    if (!self || !port) return nil;
    static id<MTLDevice> sCachedDevice = nil;
    static BOOL sAttempted = NO;
    @synchronized ([NativeAdrenoMetalDevice class]) {
        if (sAttempted) return sCachedDevice;
        sAttempted = YES;
        A840SysPublishPolicy policy{};
        if (!resolvePublishPolicy(&policy)) {
            return nil;
        }
        sCachedDevice = createSystemDeviceForPort(port, &policy);
        return sCachedDevice;
    }
}

@end

@interface Adreno840MetalPrincipal : NSObject
+ (id<MTLDevice>)createDirectDevice:(NSError **)error;
@end

@implementation Adreno840MetalPrincipal
+ (id<MTLDevice>)createDirectDevice:(NSError **)error
{
    a840_mtl_install_phase3_hwtest_adapters();
    return a840_metal_create_direct_device(error);
}
@end

extern "C" __attribute__((visibility("default")))
const char *a840_metal_bundle_version(void)
{
    return a840_prod_bundle_footprint().bundle_version;
}

extern "C" __attribute__((visibility("default")))
A840ProdBundleFootprint a840_metal_bundle_footprint(void)
{
    return a840_prod_bundle_footprint();
}
