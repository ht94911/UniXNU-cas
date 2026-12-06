/* SPDX-License-Identifier: MIT */
/* Apple SDK and arm64e linkage are qualified by Mac CI.
 * End-to-end native Phase 2 pipeline provider:
 *   .metallib -> libnative_metal_translate.a -> libadreno_compile_ir3.a ->
 *   a840_binding_plan -> GPU ISA & bindless descriptor BO upload -> A8XX PM4. */
#import "A840MTLPipelineProvider.h"
#import "A840MTLEncoders.h"
#import "A840MTLResource.h"
#import "A840MTLDiagnostics.h"

#include "Adreno840Caps.h"
#include "Adreno840Regs.h"
#include "AdrenoCompileABI.h"
#include "NativeMetalTranslate.h"
#include "a840_binding_plan.h"
#include "a840_gfx_bind_sds.h"
#include "a840_ir3_io_info.h"
#include "../core/a840_ir3_seed_format.h"
#include "gen/a840_bitfields.h"
#include <array>
#include <sys/mman.h>
#include <unordered_map>

#import <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <atomic>
#include <os/lock.h>
#include <pthread.h>
#include <cstdio>
#include <cstdlib>
#include <stdlib.h>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"

namespace {

/* ---------- Persistent Cross-Process On-Disk Pipeline Cache (sys021 A840PC01) ---------- */

constexpr uint32_t kA840DiskCacheMagic = 0x31304350u; /* "PC01" */
constexpr uint32_t kA840DiskCacheVersion = 1u;
constexpr uint32_t kA840CompactPlanMagic = 0x32504341u; /* "ACP2" */
constexpr uint32_t kA840CompactPlanVersion = 1u;
static_assert(sizeof(NmbSpirvBinding) == 32u, "ACP2 ABI: NmbSpirvBinding");
static_assert(sizeof(NmbSpirvPushField) == 28u, "ACP2 ABI: NmbSpirvPushField");
static_assert(sizeof(NmbSpirvPushConstantRange) == 8u, "ACP2 ABI: NmbSpirvPushConstantRange");
static_assert(sizeof(NmbSpirvVertexInput) == 32u, "ACP2 ABI: NmbSpirvVertexInput");
static_assert(sizeof(NmbSpirvConstexprSampler) == 60u, "ACP2 ABI: NmbSpirvConstexprSampler");
static_assert(sizeof(NmbVertexAttribute) == 16u, "ACP2 ABI: NmbVertexAttribute");
static_assert(sizeof(NmbVertexLayout) == 16u, "ACP2 ABI: NmbVertexLayout");
constexpr size_t kA840DiskCacheMaxFileBytes = 8u * 1024u * 1024u;

static uint32_t a840Crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0u; i < len; ++i) {
        crc ^= static_cast<uint32_t>(data[i]);
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = (crc & 1u) ? 0xedb88320u : 0u;
            crc = (crc >> 1u) ^ mask;
        }
    }
    return ~crc;
}

struct A840BinWriter {
    std::vector<uint8_t> buf;
    void writeRaw(const void *p, size_t n) {
        if (n == 0u) return;
        const auto *b = static_cast<const uint8_t *>(p);
        buf.insert(buf.end(), b, b + n);
    }
    template <typename T>
    void writePod(const T &v) { writeRaw(&v, sizeof(T)); }
    void writeU32(uint32_t v) { writePod(v); }
    void writeStr(const std::string &s) {
        writeU32(static_cast<uint32_t>(s.size()));
        writeRaw(s.data(), s.size());
    }
    template <typename T>
    void writeVec(const std::vector<T> &v) {
        writeU32(static_cast<uint32_t>(v.size()));
        if (!v.empty()) writeRaw(v.data(), v.size() * sizeof(T));
    }
    void writeU32Slice(const uint32_t *words, uint32_t count) {
        writeU32(count);
        if (count > 0u && words) writeRaw(words, static_cast<size_t>(count) * sizeof(uint32_t));
    }
};

struct A840BinReader {
    const uint8_t *ptr;
    size_t len;
    size_t pos;
    bool ok;
    A840BinReader(const uint8_t *p, size_t n) : ptr(p), len(n), pos(0u), ok(true) {}
    bool readRaw(void *dst, size_t n) {
        if (!ok || n > len - pos) { ok = false; return false; }
        if (n > 0u) std::memcpy(dst, ptr + pos, n);
        pos += n;
        return true;
    }
    template <typename T>
    bool readPod(T &v) { return readRaw(&v, sizeof(T)); }
    bool readU32(uint32_t &v) { return readPod(v); }
    bool readStr(std::string &s, uint32_t maxLen = 4096u) {
        uint32_t n = 0u;
        if (!readU32(n) || n > maxLen || n > len - pos) { ok = false; return false; }
        s.assign(reinterpret_cast<const char *>(ptr + pos), n);
        pos += n;
        return true;
    }
    template <typename T>
    bool readVec(std::vector<T> &v, uint32_t maxElems = 262144u) {
        uint32_t n = 0u;
        if (!readU32(n) || n > maxElems) { ok = false; return false; }
        const size_t bytes = static_cast<size_t>(n) * sizeof(T);
        if (bytes > len - pos) { ok = false; return false; }
        v.resize(n);
        if (bytes > 0u) std::memcpy(v.data(), ptr + pos, bytes);
        pos += bytes;
        return true;
    }
};

static std::string a840Sha256Hex(const void *data, size_t len)
{
    uint8_t digest[CC_SHA256_DIGEST_LENGTH] = {};
    CC_SHA256(data, static_cast<CC_LONG>(len), digest);
    static const char kHex[] = "0123456789abcdef";
    std::string out(CC_SHA256_DIGEST_LENGTH * 2u, '0');
    for (size_t i = 0u; i < CC_SHA256_DIGEST_LENGTH; ++i) {
        out[i * 2u] = kHex[(digest[i] >> 4u) & 0xfu];
        out[i * 2u + 1u] = kHex[digest[i] & 0xfu];
    }
    return out;
}

static bool a840EnsureDir(const std::string &path, mode_t mode)
{
    if (path.empty()) return false;
    struct stat st{};
    if (stat(path.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
    size_t slash = path.find_last_of('/');
    if (slash != std::string::npos && slash > 0u) {
        (void)a840EnsureDir(path.substr(0u, slash), mode);
    }
    if (mkdir(path.c_str(), mode) == 0) {
        (void)chmod(path.c_str(), mode);
        return true;
    }
    return (errno == EEXIST) && (stat(path.c_str(), &st) == 0) && S_ISDIR(st.st_mode);
}

static std::string a840AppendCacheSubdir(std::string base)
{
    while (base.size() > 1u && base.back() == '/') base.pop_back();
    if (base.empty()) return {};
    base += "/org.unixnu.nezha.a840-pipe-v1";
    return base;
}

static std::vector<std::string> a840SandboxWritableCacheDirs(void)
{
    /* sys031: prefer persistent cross-reboot dir created by root NezhaShaderCompiler
     * (falls back immediately and pins first writable Sandbox dir if EPERM). */
    std::vector<std::string> dirs;
    auto pushUnique = [&](std::string d) {
        if (d.empty()) return;
        for (const std::string &e : dirs) {
            if (e == d) return;
        }
        dirs.push_back(std::move(d));
    };
    {
        struct stat pst{};
        if (stat("/private/var/db/unixnu/a840-pipe-v2", &pst) == 0 && S_ISDIR(pst.st_mode)) {
            pushUnique(std::string("/private/var/db/unixnu/a840-pipe-v2"));
        }
    }
#ifdef _CS_DARWIN_USER_CACHE_DIR
    char cbuf[1024] = {};
    const size_t n = confstr(_CS_DARWIN_USER_CACHE_DIR, cbuf, sizeof(cbuf));
    if (n > 1u && n < sizeof(cbuf) && cbuf[0] == '/') {
        pushUnique(a840AppendCacheSubdir(std::string(cbuf)));
    }
#endif
    NSString *tmpDir = NSTemporaryDirectory();
    if (tmpDir && tmpDir.length > 0u) {
        pushUnique(a840AppendCacheSubdir(std::string(tmpDir.UTF8String)));
    }
    NSString *userCaches = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).firstObject;
    if (userCaches && userCaches.length > 0u) {
        pushUnique(a840AppendCacheSubdir(std::string(userCaches.UTF8String)));
    }
    char vtmp[96] = {};
    std::snprintf(vtmp, sizeof(vtmp), "/var/tmp/org.unixnu.nezha.a840-pipe-v1-%u", (unsigned)getuid());
    pushUnique(std::string(vtmp));
    return dirs;
}

static inline bool a840IsMapKitProcess(void) { return a840diag::isMapKitProcess(); }
static inline bool a840IsBackboardProcess(void) { return a840diag::isBackboardProcess(); }

static std::vector<std::string> a840DiskCacheReadDirs(void)
{
    std::vector<std::string> dirs;
    const char *envDir = std::getenv("A840_PIPE_CACHE_DIR");
    if (envDir && envDir[0]) {
        dirs.emplace_back(envDir);
        return dirs;
    }
    /* Read-only prewarmed system cache first, then per-process Sandbox-permitted
     * DARWIN_USER_CACHE_DIR (never touch /var/mobile/Library/Caches directly). */
    dirs.emplace_back("/usr/share/nezha/a840-pipe-cache-v1");
    for (std::string &d : a840SandboxWritableCacheDirs()) {
        dirs.push_back(std::move(d));
    }
    return dirs;
}

static std::vector<std::string> a840DiskCacheWriteDirs(void)
{
    std::vector<std::string> dirs;
    const char *envDir = std::getenv("A840_PIPE_CACHE_DIR");
    if (envDir && envDir[0]) {
        dirs.emplace_back(envDir);
        return dirs;
    }
    return a840SandboxWritableCacheDirs();
}

static void a840LogDiskCacheWriteOnce(bool ok, int errVal, const std::string &root)
{
    static std::atomic<bool> sLogged{false};
    if (sLogged.exchange(true, std::memory_order_relaxed)) return;
    char msg[256] = {};
    std::snprintf(msg, sizeof(msg), "A840DCACHE pid=%lu ok=%d err=%d dir=%.160s",
                  static_cast<unsigned long>(getpid()), ok ? 1 : 0, errVal, root.c_str());
    a840diag::reportText(msg);
}

static std::atomic<bool> sDiskCacheWriteDenied{false};
static os_unfair_lock sPinnedWriteDirLock = OS_UNFAIR_LOCK_INIT;
static std::string sPinnedWriteDir;

static void a840PinWorkingWriteDir(const std::string &root, bool usingDefaultDirs)
{
    if (!usingDefaultDirs || root.empty()) return;
    os_unfair_lock_lock(&sPinnedWriteDirLock);
    if (sPinnedWriteDir.empty()) sPinnedWriteDir = root;
    os_unfair_lock_unlock(&sPinnedWriteDirLock);
}

static void a840WriteBytesAtomic(const std::string &hexKey, const std::vector<uint8_t> &fileBytes)
{
    if (hexKey.size() < 4u || fileBytes.empty() || fileBytes.size() > kA840DiskCacheMaxFileBytes) return;
    const char *envDir = std::getenv("A840_PIPE_CACHE_DIR");
    const bool usingDefaultDirs = (!envDir || !envDir[0]);
    if (usingDefaultDirs && sDiskCacheWriteDenied.load(std::memory_order_relaxed)) return;
    const std::string shard = hexKey.substr(0u, 2u);
    static std::atomic<uint64_t> tmpSeq{0u};
    const uint64_t seq = tmpSeq.fetch_add(1u, std::memory_order_relaxed);
    const unsigned long pidVal = static_cast<unsigned long>(getpid());
    int lastErr = 0;
    bool sawDenied = false;
    std::string lastRoot;

    std::vector<std::string> candidateDirs;
    if (usingDefaultDirs) {
        os_unfair_lock_lock(&sPinnedWriteDirLock);
        if (!sPinnedWriteDir.empty()) candidateDirs.push_back(sPinnedWriteDir);
        os_unfair_lock_unlock(&sPinnedWriteDirLock);
    }
    if (candidateDirs.empty()) {
        candidateDirs = a840DiskCacheWriteDirs();
    }

    for (const std::string &root : candidateDirs) {
        lastRoot = root;
        const std::string sub = root + "/" + shard;
        if (!a840EnsureDir(sub, 0755)) {
            lastErr = errno;
            if (lastErr == EPERM || lastErr == EACCES) sawDenied = true;
            continue;
        }
        const std::string finalPath = sub + "/" + hexKey + ".a840pc";
        struct stat st{};
        if (stat(finalPath.c_str(), &st) == 0 && st.st_size > 16) {
            a840PinWorkingWriteDir(root, usingDefaultDirs);
            a840LogDiskCacheWriteOnce(true, 0, root);
            return;
        }
        char tmpSuffix[64] = {};
        std::snprintf(tmpSuffix, sizeof(tmpSuffix), ".tmp.%lu.%llu",
                      pidVal, static_cast<unsigned long long>(seq));
        const std::string tmpPath = finalPath + tmpSuffix;
        const int fd = open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0) {
            lastErr = errno;
            continue;
        }
        size_t written = 0u;
        bool writeOk = true;
        while (written < fileBytes.size()) {
            const ssize_t rc = write(fd, fileBytes.data() + written, fileBytes.size() - written);
            if (rc < 0) {
                if (errno == EINTR) continue;
                lastErr = errno;
                writeOk = false;
                break;
            }
            written += static_cast<size_t>(rc);
        }
        if (close(fd) != 0) {
            lastErr = errno;
            writeOk = false;
        }
        if (writeOk) {
            (void)chmod(tmpPath.c_str(), 0644);
            if (rename(tmpPath.c_str(), finalPath.c_str()) == 0) {
                a840PinWorkingWriteDir(root, usingDefaultDirs);
                a840LogDiskCacheWriteOnce(true, 0, root);
                return;
            }
            lastErr = errno;
        }
        (void)unlink(tmpPath.c_str());
    }
    if (usingDefaultDirs && (sawDenied || lastErr != 0)) {
        sDiskCacheWriteDenied.store(true, std::memory_order_relaxed);
    }
    a840LogDiskCacheWriteOnce(false, lastErr, lastRoot);
}

static bool a840ReadCachedBytes(const std::string &hexKey, std::vector<uint8_t> &out)
{
    if (hexKey.size() < 4u) return false;
    const std::string shard = hexKey.substr(0u, 2u);
    for (const std::string &root : a840DiskCacheReadDirs()) {
        const std::string path = root + "/" + shard + "/" + hexKey + ".a840pc";
        const int fd = open(path.c_str(), O_RDONLY);
        if (fd < 0) continue;
        struct stat st{};
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
            st.st_size <= 16 || static_cast<size_t>(st.st_size) > kA840DiskCacheMaxFileBytes) {
            (void)close(fd);
            continue;
        }
        const size_t total = static_cast<size_t>(st.st_size);
        out.resize(total);
        size_t got = 0u;
        bool readOk = true;
        while (got < total) {
            const ssize_t rc = read(fd, out.data() + got, total - got);
            if (rc < 0) {
                if (errno == EINTR) continue;
                readOk = false;
                break;
            }
            if (rc == 0) { readOk = false; break; }
            got += static_cast<size_t>(rc);
        }
        (void)close(fd);
        if (readOk && got == total) return true;
        out.clear();
    }
    return false;
}

/* ---------- Wave 15 / sys025: Read-Only mmap Prewarmed IR3 Seed Pack + Per-Stage RAM Cache ---------- */
struct A840SeedKey32 {
    uint8_t bytes[32];
    bool operator==(const A840SeedKey32 &o) const { return std::memcmp(bytes, o.bytes, 32u) == 0; }
};
struct A840SeedKey32Hash {
    size_t operator()(const A840SeedKey32 &k) const noexcept {
        uint64_t v = 0u;
        std::memcpy(&v, k.bytes, sizeof(v));
        return static_cast<size_t>(v ^ (v >> 33u));
    }
};

struct A840CachedStageEntry {
    A840CompiledStage stage;
    A840Ir3StageIoInfo io;
    std::vector<uint32_t> isaWords;
    std::vector<uint32_t> constWords;
    std::vector<uint32_t> sdsWords;
};

static A840SeedView gA840SeedView{};
static bool gA840SeedReady = false;

static const A840SeedView *a840GetGlobalSeedView(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *envPath = std::getenv("A840_IR3_SEED_PATH");
        const char *candidates[4] = {
            (envPath && envPath[0]) ? envPath : nullptr,
            "/System/Library/Extensions/NativeAdrenoMetal.ir3seed.bin",
            "/usr/share/nezha/NativeAdrenoMetal.ir3seed.bin",
            nullptr
        };
        const char *openedPath = "";
        size_t mappedBytes = 0u;
        for (int i = 0; i < 3; ++i) {
            const char *path = candidates[i];
            if (!path) continue;
            const int fd = open(path, O_RDONLY);
            if (fd < 0) continue;
            struct stat st{};
            if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
                st.st_size >= (off_t)A840_SEED_HEADER_BYTES &&
                (uint64_t)st.st_size <= (uint64_t)A840_SEED_MAX_FILE_BYTES) {
                const size_t sz = static_cast<size_t>(st.st_size);
                void *ptr = mmap(nullptr, sz, PROT_READ, MAP_PRIVATE, fd, 0);
                (void)close(fd);
                if (ptr != MAP_FAILED) {
                    A840SeedView view{};
                    if (a840_seed_open_view(ptr, sz, &view)) {
                        gA840SeedView = view;
                        gA840SeedReady = true;
                        openedPath = path;
                        mappedBytes = sz;
                        break;
                    }
                    (void)munmap(ptr, sz);
                }
            } else {
                (void)close(fd);
            }
        }
        char msg[160] = {};
        std::snprintf(msg, sizeof(msg), "A840SEED pid=%lu ok=%d n=%u b=%zu %.64s",
                      static_cast<unsigned long>(getpid()),
                      gA840SeedReady ? 1 : 0,
                      gA840SeedReady ? gA840SeedView.entry_count : 0u,
                      mappedBytes, openedPath);
        a840diag::reportText(msg);
    });
    if (a840diag::isIconServicesProcess()) return nullptr; /* sys036: dot-free iconservicesagent path */
    return gA840SeedReady ? &gA840SeedView : nullptr;
}

static bool a840HexToRaw32(const std::string &hex, uint8_t out[32])
{
    if (hex.size() != 64u) return false;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (size_t i = 0u; i < 32u; ++i) {
        const int hi = nibble(hex[i * 2u]);
        const int lo = nibble(hex[i * 2u + 1u]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

static void a840CopyLeWords(const uint8_t *src, uint32_t count, std::vector<uint32_t> &dst)
{
    dst.resize(count);
    for (uint32_t i = 0u; i < count; ++i) {
        dst[i] = a840_seed_rd_u32(src + static_cast<size_t>(i) * 4u);
    }
}

constexpr uint32_t kDescTypeSampler = 0u;
constexpr uint32_t kDescTypeSampledImage = 2u;
constexpr uint32_t kDescTypeStorageImage = 3u;
constexpr uint32_t kDescTypeUniformBuffer = 6u;
constexpr uint32_t kDescTypeStorageBuffer = 7u;
constexpr uint32_t kDescTypeUniformBufferDynamic = 8u;
constexpr uint64_t kKaanapaliChipId = UINT64_C(1141180977); /* 0x44050a31 */
constexpr uint64_t kIdentityAddressBias = UINT64_C(0x80000000);
constexpr size_t kIdentityBindlessSlotBytes = 64u;
constexpr size_t kIdentityMaxPushBytes = 256u;

static uint32_t packNominalLocalSize(MTLSize local)
{
    const uint32_t lx = (local.width >= 1u && local.width <= 1024u) ? static_cast<uint32_t>(local.width) : 1u;
    const uint32_t ly = (local.height >= 1u && local.height <= 1024u) ? static_cast<uint32_t>(local.height) : 1u;
    const uint32_t lz = (local.depth >= 1u && local.depth <= 1024u) ? static_cast<uint32_t>(local.depth) : 1u;
    return (lx - 1u) | ((ly - 1u) << 10u) | ((lz - 1u) << 20u);
}

static void writeFieldBytes(uint8_t *pushBuf, size_t pushCap,
                            uint8_t *argBuf, size_t argCap,
                            const NmbSpirvPushField &pf,
                            const void *src, size_t srcBytes)
{
    uint8_t *dst = pf.in_arg_table ? argBuf : pushBuf;
    const size_t cap = pf.in_arg_table ? argCap : pushCap;
    if (!dst || !src || pf.size_bytes == 0u) return;
    const size_t n = srcBytes < pf.size_bytes ? srcBytes : static_cast<size_t>(pf.size_bytes);
    if (static_cast<size_t>(pf.offset_bytes) + n > cap) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840VAGUARD pf_clip arg=%u k=%u off=%u n=%zu cap=%zu",
                 pf.in_arg_table, pf.kind, pf.offset_bytes, n, cap);
        a840diag::reportText(msg);
        return;
    }
    std::memcpy(dst + pf.offset_bytes, src, n);
}

/* Minimal valid SPIR-V 1.0 empty Fragment shader (`void main() {}`) for
 * vertex-only depth/stencil-only Metal render pipelines (fragmentFunction == nil). */
static const uint32_t kEmptyFragmentSpirv[] = {
    0x07230203u, 0x00010000u, 0x00000000u, 6u, 0u,
    (2u << 16) | 17u, 1u,
    (3u << 16) | 14u, 0u, 1u,
    (5u << 16) | 15u, 4u, 4u, 0x6e69616du, 0u,
    (3u << 16) | 16u, 4u, 7u,
    (2u << 16) | 19u, 1u,
    (3u << 16) | 33u, 2u, 1u,
    (5u << 16) | 54u, 1u, 4u, 0u, 2u,
    (2u << 16) | 248u, 5u,
    (1u << 16) | 253u,
    (1u << 16) | 56u,
};

static A840RtBuffer *allocZeroPageBuffer(A840RtDevice *rt)
{
    if (!rt) return nullptr;
    A840RtBufferDesc desc{};
    desc.size_bytes = 4096u;
    desc.alignment = 4096u;
    desc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_CPU_VISIBLE;
    A840RtBuffer *bo = nullptr;
    if (a840_rt_buffer_create(rt, &desc, &bo) != A840_RT_OK || !bo || !bo->cpu_ptr) {
        if (bo) a840_rt_buffer_release(bo);
        return nullptr;
    }
    std::memset(bo->cpu_ptr, 0, 4096u);
    return bo;
}

struct A840IdentityBindState {
    A840RtBuffer *descBo = nullptr; /* CB-owned transient slab (no release by caller). */
    uint64_t descOffset = 0u;
    uint64_t setOffsets[ADRENO_COMPILE_MAX_BIND_SETS] = {};
    bool setActive[ADRENO_COMPILE_MAX_BIND_SETS] = {};
    uint32_t activeSetCount = 0u;
    uint8_t pushBuf[2][kIdentityMaxPushBytes] = {};
    uint32_t pushVec4Count[2] = {};
    uint64_t vertexInlineVa[32] = {};
    uint32_t vertexInlineLen[32] = {};
    uint32_t unboundBufMask[2] = {};
    uint64_t argHead[2][2] = {};
};

static void encodeDefaultConstexprSampler(uint32_t outWords[A840_SAMP_CONST_DWORDS])
{
    const A840SampDescInput in{
        A840_FILTER_LINEAR, A840_FILTER_LINEAR, A840_MIP_NONE,
        A840_ADDRESS_CLAMP_TO_EDGE, A840_ADDRESS_CLAMP_TO_EDGE, A840_ADDRESS_CLAMP_TO_EDGE,
        1u, 0.0f, 4095.0f / 256.0f, 0.0f, A840_COMPARE_DISABLED, 0u, 0u,
    };
    if (a840_encode_samp_const(&in, outWords) != A840_EMIT_OK) {
        std::memset(outWords, 0, A840_SAMP_CONST_DWORDS * sizeof(uint32_t));
    } else {
        outWords[2] |= 1u; /* FASTBORDERCOLOREN | A6XX_BORDER_COLOR_0_0_0_0 */
    }
}

static uint32_t clampConstexprAnisoPow2(uint32_t raw)
{
    if (raw >= 16u) return 16u;
    if (raw >= 8u) return 8u;
    if (raw >= 4u) return 4u;
    if (raw >= 2u) return 2u;
    return 1u;
}

static void encodeReflectedConstexprSampler(const NmbSpirvConstexprSampler &cs,
                                            uint32_t outWords[A840_SAMP_CONST_DWORDS])
{
    const float kMaxLod = 4095.0f / 256.0f;
    float minLod = (cs.min_lod >= 0.0f) ? cs.min_lod : 0.0f;
    if (minLod > kMaxLod) minLod = kMaxLod;
    float maxLod = (cs.max_lod >= minLod) ? cs.max_lod : minLod;
    if (maxLod > kMaxLod) maxLod = kMaxLod;
    float lodBias = cs.lod_bias;
    if (!(lodBias >= -16.0f)) lodBias = -16.0f;
    if (lodBias > kMaxLod) lodBias = kMaxLod;

    /* VkBorderColor raw 0..5 -> Mesa bcolor_builtin index + A8XX FASTBORDERCOLOR. */
    uint32_t bcolorIdx = 0u;
    uint32_t fastBorder = 0u;
    switch (cs.border_color) {
    case 0u: bcolorIdx = 0u; fastBorder = 0u; break; /* FLOAT_TRANSPARENT_BLACK */
    case 1u: bcolorIdx = 1u; fastBorder = 0u; break; /* INT_TRANSPARENT_BLACK */
    case 2u: bcolorIdx = 2u; fastBorder = 1u; break; /* FLOAT_OPAQUE_BLACK */
    case 3u: bcolorIdx = 3u; fastBorder = 1u; break; /* INT_OPAQUE_BLACK */
    case 4u: bcolorIdx = 4u; fastBorder = 3u; break; /* FLOAT_OPAQUE_WHITE */
    case 5u: bcolorIdx = 5u; fastBorder = 3u; break; /* INT_OPAQUE_WHITE */
    default: bcolorIdx = 0u; fastBorder = 0u; break;
    }

    const A840SampDescInput in{
        cs.min_filter ? A840_FILTER_LINEAR : A840_FILTER_NEAREST,
        cs.mag_filter ? A840_FILTER_LINEAR : A840_FILTER_NEAREST,
        cs.mip_filter <= A840_MIP_LINEAR ? cs.mip_filter : A840_MIP_NONE,
        cs.address_u <= A840_ADDRESS_MIRROR_CLAMP ? cs.address_u : A840_ADDRESS_CLAMP_TO_EDGE,
        cs.address_v <= A840_ADDRESS_MIRROR_CLAMP ? cs.address_v : A840_ADDRESS_CLAMP_TO_EDGE,
        cs.address_w <= A840_ADDRESS_MIRROR_CLAMP ? cs.address_w : A840_ADDRESS_CLAMP_TO_EDGE,
        clampConstexprAnisoPow2(cs.max_aniso),
        minLod,
        maxLod,
        lodBias,
        cs.compare_op <= A840_COMPARE_DISABLED ? cs.compare_op : A840_COMPARE_DISABLED,
        bcolorIdx,
        /* metal2vulkan-v2 (convert.rs:127,151) never uses Vulkan unnormalized samplers;
         * pixel-coordinate samplers are normalized in SPIR-V. Keep hardware unnorm=0. */
        0u,
    };
    if (a840_encode_samp_const(&in, outWords) != A840_EMIT_OK) {
        encodeDefaultConstexprSampler(outWords);
    } else {
        outWords[2] |= 1u | ((fastBorder & 3u) << 1u);
    }
}

static bool stagePushWindow(const A840CompiledStage &stage,
                            const A840Ir3StageIoInfo &io,
                            const uint8_t pushBuf[kIdentityMaxPushBytes],
                            uint32_t fallbackVec4Count,
                            uint32_t *outDstVec4,
                            uint32_t *outCountVec4,
                            uint32_t outWords[kIdentityMaxPushBytes / 4u])
{
    if (stage.constlen_vec4 == 0u) return false;
    uint32_t baseBytes = 0u;
    uint32_t dstVec4 = 0u;
    uint32_t countVec4 = 0u;
    if (io.push_const_size_vec4 > 0u && io.push_const_dst_vec4 < stage.constlen_vec4) {
        baseBytes = io.push_const_base_bytes;
        dstVec4 = io.push_const_dst_vec4;
        const uint32_t avail = stage.constlen_vec4 - dstVec4;
        countVec4 = io.push_const_size_vec4 < avail ? io.push_const_size_vec4 : avail;
    } else if (fallbackVec4Count > 0u) {
        countVec4 = fallbackVec4Count < stage.constlen_vec4 ? fallbackVec4Count : stage.constlen_vec4;
    }
    if (countVec4 == 0u) return false;
    const uint32_t maxVec4 = static_cast<uint32_t>(kIdentityMaxPushBytes / 16u);
    if (countVec4 > maxVec4) countVec4 = maxVec4;
    std::memset(outWords, 0, static_cast<size_t>(countVec4) * 16u);
    if (baseBytes < kIdentityMaxPushBytes) {
        const size_t availBytes = kIdentityMaxPushBytes - baseBytes;
        const size_t copyBytes = static_cast<size_t>(countVec4) * 16u;
        std::memcpy(outWords, pushBuf + baseBytes, availBytes < copyBytes ? availBytes : copyBytes);
    }
    *outDstVec4 = dstVec4;
    *outCountVec4 = countVec4;
    return true;
}

static A840CompileTarget makeKaanapaliTarget()
{
    A840CompileTarget t{};
    t.abi_version = ADRENO_COMPILE_ABI_VERSION;
    t.chip_id = kKaanapaliChipId;
    t.num_slices = 3u;
    t.num_ccu = 6u;
    t.highest_bank_bit = 16u;
    t.ubwc_swizzle = 6u;
    t.macrotile_mode = 1u;
    t.flags = 0u;
    return t;
}

static size_t alignUp(size_t value, size_t alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

static A840RtBuffer *uploadIsaBuffer(A840RtDevice *rt, const uint32_t *words, uint32_t dwords)
{
    if (!rt || !words || dwords == 0u) return nullptr;
    const size_t rawBytes = static_cast<size_t>(dwords) * sizeof(uint32_t);
    const size_t allocBytes = alignUp(rawBytes < 256u ? 256u : rawBytes, 256u);
    A840RtBufferDesc desc{};
    desc.size_bytes = allocBytes;
    desc.alignment = 4096u;
    desc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_SHADER | A840_BUF_USAGE_CPU_VISIBLE;
    A840RtBuffer *bo = nullptr;
    if (a840_rt_buffer_create(rt, &desc, &bo) != A840_RT_OK || !bo) return nullptr;
    if (bo->cpu_ptr) {
        std::memset(bo->cpu_ptr, 0, allocBytes);
        std::memcpy(bo->cpu_ptr, words, rawBytes);
    }
    return bo;
}

static A840RtBuffer *uploadConstDataBuffer(A840RtDevice *rt, const uint32_t *words,
                                           uint32_t dwords, uint32_t constantDataSizeBytes)
{
    if (!rt || !words || dwords == 0u) return nullptr;
    const size_t rawBytes = static_cast<size_t>(dwords) * sizeof(uint32_t);
    const size_t needBytes = (constantDataSizeBytes > rawBytes) ? static_cast<size_t>(constantDataSizeBytes) : rawBytes;
    const size_t allocBytes = alignUp(needBytes < 64u ? 64u : needBytes, 64u);
    A840RtBufferDesc desc{};
    desc.size_bytes = allocBytes;
    desc.alignment = 4096u;
    desc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_SHADER | A840_BUF_USAGE_CPU_VISIBLE;
    A840RtBuffer *bo = nullptr;
    if (a840_rt_buffer_create(rt, &desc, &bo) != A840_RT_OK || !bo) return nullptr;
    if (bo->cpu_ptr) {
        std::memset(bo->cpu_ptr, 0, allocBytes);
        std::memcpy(bo->cpu_ptr, words, rawBytes);
    }
    return bo;
}

static uint32_t log2Pow2U32(uint32_t v)
{
    uint32_t r = 0u;
    while (v > 1u) { v >>= 1u; ++r; }
    return r;
}

/* Live pre-submit VA & descriptor guard (sys018 A840VAGUARD): catches any out-of-range
 * or 49-bit GPU VA before it can reach the A840 SMMU, logs exact shader+slot+VA, and clamps. */
static std::atomic<uint32_t> gVaGuardLogs{0u};

static uint64_t a840GuardGpuVa(A840RtDevice *rt, const char *label, const char *what,
                               uint32_t slot, uint64_t va, uint64_t fallbackVa)
{
    if (!rt || a840_rt_device_va_in_range(rt, va)) return va;
    const uint32_t n = gVaGuardLogs.fetch_add(1u, std::memory_order_relaxed);
    if (n < 32u) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840VAGUARD %.18s %.10s s=%u va=%llx",
                 (label && label[0]) ? label : "?", what ? what : "?",
                 slot, static_cast<unsigned long long>(va));
        a840diag::reportText(msg);
    }
    return fallbackVa;
}

static void a840EncodeDummyTexDescriptor(A840RtDevice *rt, uint64_t zeroVa,
                                         uint32_t outWords[A840_TEX_CONST_DWORDS])
{
    std::memset(outWords, 0, A840_TEX_CONST_DWORDS * sizeof(uint32_t));
    if (!rt || zeroVa == 0u) return;
    A840TexDescInput tin{};
    tin.format_id = A840_FMT6_8_8_8_8_UNORM;
    tin.swap = A840_WZYX;
    tin.type = A840_TEX_2D;
    tin.width = 1u;
    tin.height = 1u;
    tin.depth = 1u;
    tin.mip_levels = 1u;
    tin.samples = 1u;
    tin.pitch = 64u;
    tin.slice_stride = 4096u;
    tin.gpu_va = zeroVa;
    tin.tile_mode = A840_TILE_LINEAR;
    tin.highest_bank_bit = rt->chip_facts.highest_bank_bit;
    tin.swizzle[0] = A840_SWIZZLE_ZERO;
    tin.swizzle[1] = A840_SWIZZLE_ZERO;
    tin.swizzle[2] = A840_SWIZZLE_ZERO;
    tin.swizzle[3] = A840_SWIZZLE_ONE;
    const A840EmitStatus est = a840_encode_tex_const(&tin, outWords);
    if (est != A840_EMIT_OK) {
        outWords[0] = static_cast<uint32_t>(zeroVa);
        outWords[1] = static_cast<uint32_t>(zeroVa >> 32u) |
                      (A840_TEX_2D << A840_TEX_1_TYPE_SHIFT) | (1u << A840_TEX_1_DEPTH_SHIFT);
        outWords[2] = 1u | (1u << A840_TEX_2_HEIGHT_SHIFT);
        outWords[3] = A840_FMT6_8_8_8_8_UNORM | (A840_WZYX << A840_TEX_3_SWAP_SHIFT);
        static std::atomic<uint32_t> sDummyFail{0u};
        if (sDummyFail.fetch_add(1u, std::memory_order_relaxed) == 0u) {
            char msg[96] = {};
            snprintf(msg, sizeof(msg), "A840VAGUARD dummy_enc fail st=%d va=%llx",
                     static_cast<int>(est), static_cast<unsigned long long>(zeroVa));
            a840diag::reportText(msg);
        }
    }
}

/* Wave 42: persistent 4 KiB guard descriptor table (64 valid 64B dummy descriptors backed by
 * zero_page_va) so inactive SP_GFX/CS_BINDLESS_BASE[0..4] slots NEVER hold 0x0 AND never point
 * to an all-zero page whose fetched descriptor would have tex_va=0x0 -> FAR=0! */
static A840RtBuffer *a840GetDummyDescTableBo(A840RtDevice *rt)
{
    if (!rt) return nullptr;
    static std::mutex sLock;
    static std::unordered_map<uint64_t, A840RtBuffer *> sByDev;
    std::lock_guard<std::mutex> hold(sLock);
    auto it = sByDev.find(rt->device_id);
    if (it != sByDev.end() && it->second && it->second->gpu_va != 0u) {
        return it->second;
    }
    A840RtBufferDesc desc{};
    desc.size_bytes = 4096u;
    desc.alignment = 4096u;
    desc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_CPU_VISIBLE;
    A840RtBuffer *bo = nullptr;
    if (a840_rt_buffer_create(rt, &desc, &bo) != A840_RT_OK || !bo || !bo->cpu_ptr || bo->gpu_va == 0u) {
        if (bo) a840_rt_buffer_release(bo);
        return nullptr;
    }
    const uint64_t zp = rt->zero_page_va != 0u ? rt->zero_page_va : bo->gpu_va;
    uint32_t dummyWords[A840_TEX_CONST_DWORDS];
    a840EncodeDummyTexDescriptor(rt, zp, dummyWords);
    auto *dst = static_cast<uint8_t *>(bo->cpu_ptr);
    for (size_t off = 0u; off + 64u <= 4096u; off += 64u) {
        std::memcpy(dst + off, dummyWords, sizeof(dummyWords));
    }
    sByDev[rt->device_id] = bo;
    return bo;
}

static bool a840GuardTexDescriptor(A840RtDevice *rt, const char *label, uint32_t slot,
                                   uint32_t words[A840_TEX_CONST_DWORDS])
{
    if (!rt) return true;
    const uint64_t va = (static_cast<uint64_t>(words[1] & UINT32_C(0x1ffff)) << 32u) |
                        static_cast<uint64_t>(words[0] & ~UINT32_C(0x3f));
    bool flagOk = true;
    if ((words[4] & A840_TEX_4_FLAG) != 0u) {
        const uint64_t flagVa = (static_cast<uint64_t>(words[5] & UINT32_C(0x1ffff)) << 32u) |
                                static_cast<uint64_t>(words[4] & ~UINT32_C(0x3f));
        flagOk = (flagVa != 0u && a840_rt_device_va_in_range(rt, flagVa));
    }
    if (va != 0u && a840_rt_device_va_in_range(rt, va) && flagOk) return true;
    const uint32_t n = gVaGuardLogs.fetch_add(1u, std::memory_order_relaxed);
    if (n < 32u) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840VAGUARD %.18s tex s=%u va=%llx",
                 (label && label[0]) ? label : "?", slot,
                 static_cast<unsigned long long>(va));
        a840diag::reportText(msg);
    }
    const uint64_t zp = rt->zero_page_va;
    a840EncodeDummyTexDescriptor(rt, zp, words);
    return false;
}

static A840RtBuffer *allocPrivateScratch(A840RtDevice *rt, uint32_t privateMemBytes)
{
    if (!rt || privateMemBytes == 0u) return nullptr;
    if (privateMemBytes > (A840_PRIVATE_ITEM_MAX << A840_PRIVATE_ITEM_SHR)) return nullptr;
    uint32_t item = UINT32_C(1) << A840_PRIVATE_ITEM_SHR;
    while (item < privateMemBytes) item *= 2u;
    const size_t need = static_cast<size_t>(item) * A840_LIMIT_FIBERS_PER_SP * A840_LIMIT_NUM_SP_CORES;
    const size_t totalBytes = alignUp(need, 4096u);
    A840RtBufferDesc desc{};
    desc.size_bytes = totalBytes;
    desc.alignment = 4096u;
    desc.usage_flags = A840_BUF_USAGE_READ | A840_BUF_USAGE_WRITE;
    A840RtBuffer *bo = nullptr;
    if (a840_rt_buffer_create(rt, &desc, &bo) != A840_RT_OK) return nullptr;
    return bo;
}

static bool isUboType(uint32_t dtype)
{
    return dtype == kDescTypeUniformBuffer || dtype == kDescTypeUniformBufferDynamic;
}

static const A840BindingLocation *findBindingLocation(const A840BindingPlan *plan,
                                                      uint32_t set, uint32_t binding)
{
    for (uint32_t i = 0u; i < plan->binding_count; ++i) {
        if (plan->bindings[i].set == set && plan->bindings[i].binding == binding)
            return &plan->bindings[i];
    }
    return nullptr;
}

} /* namespace */


@protocol A840OriginalConstantValue <NSObject>
- (MTLDataType)dataType;
- (const void *)data;
- (NSUInteger)index;
- (NSString *)name;
@end

@interface MTLFunctionConstantValues (A840OriginalSPI)
- (NSArray *)newIndexedConstantArray;
- (NSArray *)newNamedConstantArray;
@end

struct A840OwnedConstant {
    uint32_t dataType;
    uint32_t index;
    bool hasName;
    std::string name;
    std::vector<uint8_t> bytes;
};

static bool a840MethodMatchesABI(id object, SEL selector, const char *encoding)
{
    if (!object || !selector || !encoding) return false;
    Method m = class_getInstanceMethod(object_getClass(object), selector);
    return m && method_getTypeEncoding(m) && std::strcmp(method_getTypeEncoding(m), encoding) == 0;
}

static size_t a840ConstantByteLength(uint32_t mtlDataType)
{
    switch (mtlDataType) {
    case 3:  case 29: case 33: return 4u;   /* float, int, uint */
    case 4:  case 30: case 34: return 8u;   /* float2, int2, uint2 */
    case 5:  case 31: case 35: return 12u;  /* float3, int3, uint3 */
    case 6:  case 32: case 36: return 16u;  /* float4, int4, uint4 */
    case 16: case 37: case 41: return 2u;   /* half, short, ushort */
    case 17: case 38: case 42: return 4u;   /* half2, short2, ushort2 */
    case 18: case 39: case 43: return 6u;   /* half3, short3, ushort3 */
    case 19: case 40: case 44: return 8u;   /* half4, short4, ushort4 */
    case 45: case 49: case 53: return 1u;   /* char, uchar, bool */
    case 46: case 50: case 54: return 2u;   /* char2, uchar2, bool2 */
    case 47: case 51: case 55: return 3u;   /* char3, uchar3, bool3 */
    case 48: case 52: case 56: return 4u;   /* char4, uchar4, bool4 */
    case 81: case 85: return 8u;            /* long, ulong */
    case 82: case 86: return 16u;           /* long2, ulong2 */
    case 83: case 87: return 24u;           /* long3, ulong3 */
    case 84: case 88: return 32u;           /* long4, ulong4 */
    default: return 0u;
    }
}

static bool a840ExtractConstantValues(MTLFunctionConstantValues *values,
                                      std::vector<A840OwnedConstant> &out,
                                      NSError **error)
{
    out.clear();
    if (!values) return true;
    if (!a840MethodMatchesABI(values, @selector(newIndexedConstantArray), "@16@0:8") ||
        !a840MethodMatchesABI(values, @selector(newNamedConstantArray), "@16@0:8")) {
        if (error) *error = a840_metal_error(A840_RT_UNSUPPORTED, @"Unsupported MTLFunctionConstantValues SPI");
        return false;
    }
    MTLFunctionConstantValues *snapshot = [values copy];
    NSArray *indexed = [snapshot newIndexedConstantArray];
    NSArray *named = [snapshot newNamedConstantArray];
    for (unsigned group = 0u; group < 2u; ++group) {
        NSArray *arr = group ? named : indexed;
        for (id item in arr) {
            if (!a840MethodMatchesABI(item, @selector(dataType), "Q16@0:8") ||
                !a840MethodMatchesABI(item, @selector(data), "^v16@0:8") ||
                !a840MethodMatchesABI(item, group ? @selector(name) : @selector(index),
                                      group ? "@16@0:8" : "Q16@0:8")) {
                if (error) *error = a840_metal_error(A840_RT_UNSUPPORTED, @"Unsupported constant value element ABI");
                return false;
            }
            id<A840OriginalConstantValue> v = item;
            const uint32_t dt = static_cast<uint32_t>(v.dataType);
            const size_t nbytes = a840ConstantByteLength(dt);
            const void *ptr = v.data;
            if (!nbytes || !ptr) {
                if (error) *error = a840_metal_error(A840_RT_INVALID_ARG, @"Invalid function constant type or null data");
                return false;
            }
            A840OwnedConstant owned{};
            owned.dataType = dt;
            owned.hasName = (group != 0u);
            if (owned.hasName) {
                const char *cname = v.name.UTF8String;
                if (!cname || !cname[0]) continue;
                owned.name = cname;
            } else {
                owned.index = static_cast<uint32_t>(v.index);
            }
            owned.bytes.assign(static_cast<const uint8_t *>(ptr),
                               static_cast<const uint8_t *>(ptr) + nbytes);
            out.push_back(std::move(owned));
        }
    }
    return true;
}

static void a840MarshalConstants(const std::vector<A840OwnedConstant> &owned,
                                 std::vector<NmbFunctionConstant> &ffiOut)
{
    ffiOut.clear();
    ffiOut.reserve(owned.size());
    for (const auto &c : owned) {
        NmbFunctionConstant fc{};
        fc.mtl_data_type = c.dataType;
        fc.index = c.hasName ? 0u : c.index;
        fc.name = c.hasName ? c.name.c_str() : nullptr;
        fc.bytes = c.bytes.data();
        fc.length = c.bytes.size();
        ffiOut.push_back(fc);
    }
}

@interface A840MTLFunction ()
- (const std::vector<A840OwnedConstant> &)ownedConstants;
@end

static NSData *a840ExtractMtlbBitcode(NSData *libData, const char *wantedName)
{
    if (!libData || !wantedName || !wantedName[0]) return nil;
    const uint8_t *raw = static_cast<const uint8_t *>(libData.bytes);
    const size_t rawLen = libData.length;
    size_t airOff = 0u, airLen = 0u;
    if (!nmb_extract_air_slice(raw, rawLen, &airOff, &airLen)) return nil;
    if (airLen < 88u || airOff > rawLen || airLen > rawLen - airOff) return nil;
    const uint8_t *file = raw + airOff;
    if (std::memcmp(file, "MTLB", 4u) != 0) return nil;

    uint64_t listAt = 0u, bitcodeAt = 0u, bitcodeSize = 0u;
    std::memcpy(&listAt, file + 24u, 8u);
    std::memcpy(&bitcodeAt, file + 72u, 8u);
    std::memcpy(&bitcodeSize, file + 80u, 8u);
    if (listAt > airLen - 4u || bitcodeAt > airLen || bitcodeSize > airLen - bitcodeAt) return nil;

    uint32_t count = 0u;
    std::memcpy(&count, file + listAt, 4u);
    size_t at = static_cast<size_t>(listAt) + 4u;
    for (uint32_t i = 0u; i < count; ++i) {
        if (at > airLen - 4u) return nil;
        uint32_t entrySize = 0u;
        std::memcpy(&entrySize, file + at, 4u);
        if (entrySize < 8u || entrySize > airLen - at) return nil;
        const size_t end = at + entrySize;
        std::string entryName;
        uint64_t mdSize = 0u, bcOff = 0u;
        bool hasSize = false, hasOff = false;
        for (size_t t = at + 4u; t + 4u <= end && std::memcmp(file + t, "ENDT", 4u) != 0;) {
            if (t + 6u > end) return nil;
            uint16_t n = 0u;
            std::memcpy(&n, file + t + 4u, 2u);
            const uint8_t *v = file + t + 6u;
            if (n > end - (t + 6u)) return nil;
            if (std::memcmp(file + t, "NAME", 4u) == 0) {
                entryName.assign(reinterpret_cast<const char *>(v), strnlen(reinterpret_cast<const char *>(v), n));
            } else if (std::memcmp(file + t, "MDSZ", 4u) == 0 && n >= 8u) {
                std::memcpy(&mdSize, v, 8u);
                hasSize = true;
            } else if (std::memcmp(file + t, "OFFT", 4u) == 0 && n >= 24u) {
                std::memcpy(&bcOff, v + 16u, 8u);
                hasOff = true;
            }
            t += 6u + n;
        }
        if (entryName == wantedName) {
            if (!hasSize || !hasOff || bcOff > bitcodeSize || mdSize > bitcodeSize - bcOff) return nil;
            return [NSData dataWithBytes:file + bitcodeAt + bcOff length:static_cast<NSUInteger>(mdSize)];
        }
        at = end;
    }
    return nil;
}

@interface A840MTLLibrary (A840HashCacheFwd)
- (BOOL)copyBitCodeHashForFunctionName:(NSString *)name outHash:(uint8_t[32])outHash;
- (void)storeBitCodeHash:(const uint8_t[32])hash forFunctionName:(NSString *)name;
@end


/* ---- wave29-camera (port of d830641/44cf905/6148a48/380f084): MTLB public ARGR/RETR metadata & Camera SPI ---- */
struct A840PublicMetadataReader {
    const uint8_t *bytes;
    size_t length, at = 0;
    bool take(size_t count, const uint8_t **out) {
        if (count > length - at) return false;
        *out = bytes + at;
        at += count;
        return true;
    }
    template <class T> bool word(T *out) {
        const uint8_t *p;
        if (!take(sizeof(T), &p)) return false;
        std::memcpy(out, p, sizeof(T));
        return true;
    }
    NSString *string() {
        const void *end = std::memchr(bytes + at, 0, length - at);
        if (!end) return nil;
        const size_t count = static_cast<size_t>(static_cast<const uint8_t *>(end) - (bytes + at));
        NSString *ans = [[NSString alloc] initWithBytes:bytes + at length:count encoding:NSUTF8StringEncoding];
        at += count + 1;
        return ans;
    }
    static void attach(NSMutableDictionary *json, NSDictionary *details) {
        switch ([details[@"dataType"] unsignedIntValue]) {
        case 1: json[@"struct"] = details; break;
        case 2: json[@"array"] = details; break;
        case 58: json[@"texture"] = details; break;
        case 60: json[@"pointer"] = details; break;
        }
    }
    static bool indirectArguments(NSDictionary *type) {
        const unsigned kind = [type[@"dataType"] unsignedIntValue];
        if (kind == 1) {
            for (NSDictionary *member in type[@"members"]) {
                if (indirectArguments(member[@"details"])) return true;
            }
            return false;
        }
        if (kind == 2) {
            NSDictionary *elem = type[@"struct"] ?: type[@"array"];
            return elem ? indirectArguments(elem) : indirectArguments(@{@"dataType": type[@"elementType"]});
        }
        return (kind >= 57 && kind <= 60) || (kind >= 78 && kind <= 80) || (kind >= 139 && kind <= 141);
    }
    NSDictionary *type(uint8_t kind, unsigned depth = 0) {
        if (depth > length) return nil;
        NSMutableDictionary *json = [NSMutableDictionary dictionaryWithObject:@(kind) forKey:@"dataType"];
        if (kind == 1) {
            uint8_t count;
            if (!word(&count)) return nil;
            NSMutableArray *members = [NSMutableArray array];
            for (unsigned i = 0; i < count; i++) {
                NSString *name = string();
                uint8_t memberKind;
                uint32_t index;
                if (!name || !word(&memberKind) || !word(&index)) return nil;
                NSDictionary *details = type(memberKind, depth + 1);
                if (!details) return nil;
                NSMutableDictionary *member = [NSMutableDictionary dictionaryWithDictionary:@{
                    @"name": name, @"dataType": @(memberKind), @"offset": @0,
                    @"argumentIndex": @(index), @"details": details
                }];
                attach(member, details);
                [members addObject:member];
            }
            json[@"members"] = members;
        } else if (kind == 2) {
            uint32_t count, stride;
            uint8_t element;
            if (!word(&count) || !word(&stride) || !word(&element)) return nil;
            NSDictionary *details = type(element, depth + 1);
            if (!details) return nil;
            json[@"length"] = @(count);
            json[@"stride"] = @(stride);
            json[@"elementType"] = @(element);
            attach(json, details);
        } else if (kind == 58) {
            uint8_t element, flags;
            uint32_t count;
            if (!word(&element) || !word(&count) || !word(&flags)) return nil;
            json[@"elementType"] = @(element);
            json[@"textureType"] = @(flags & 31);
            json[@"access"] = @((flags >> 5) & 3);
            json[@"depth"] = @((flags >> 7) != 0);
            if (count >= 2) {
                return @{@"dataType": @2, @"elementType": @58, @"length": @(count), @"stride": @0, @"texture": json};
            }
        } else if (kind == 60) {
            uint8_t access, alignment, element;
            uint64_t size;
            if (!word(&access) || !word(&alignment) || !word(&size) || !word(&element)) return nil;
            NSDictionary *details = type(element, depth + 1);
            if (!details) return nil;
            json[@"elementType"] = @(element);
            json[@"access"] = @(access);
            json[@"alignment"] = @(alignment);
            json[@"size"] = @(size & 0xffff);
            json[@"argumentBuffer"] = @(indirectArguments(details));
            attach(json, details);
        }
        return json;
    }
};

static NSDictionary *a840PublicFunctionArguments(const uint8_t *file, size_t length,
                                                 NSString *wanted, bool *found)
{
    *found = false;
    if (!file || !wanted || length < 88 || std::memcmp(file, "MTLB", 4) != 0) return nil;
    uint64_t list = 0, listSize = 0, publicAt = 0, publicSize = 0;
    std::memcpy(&list, file + 24, 8);
    std::memcpy(&listSize, file + 32, 8);
    std::memcpy(&publicAt, file + 40, 8);
    std::memcpy(&publicSize, file + 48, 8);
    if (list > length || length - list < 4 || listSize > length - list - 4 ||
        publicAt > length || publicSize > length - publicAt) return nil;
    const size_t listEnd = static_cast<size_t>(list + 4 + listSize);
    uint32_t count = 0;
    std::memcpy(&count, file + list, 4);
    size_t at = static_cast<size_t>(list + 4);
    for (uint32_t i = 0; i < count; i++) {
        if (listEnd - at < 4) return nil;
        uint32_t size = 0;
        std::memcpy(&size, file + at, 4);
        if (size < 8 || size > listEnd - at) return nil;
        A840PublicMetadataReader entry{file + at + 4, size - 4};
        NSString *name = nil;
        uint64_t metadataOffset = 0;
        bool placed = false, ended = false;
        while (entry.at < entry.length) {
            const uint8_t *tag = nullptr;
            if (!entry.take(4, &tag)) return nil;
            if (std::memcmp(tag, "ENDT", 4) == 0) { ended = true; break; }
            uint16_t bytes = 0;
            const uint8_t *value = nullptr;
            if (!entry.word(&bytes) || !entry.take(bytes, &value)) return nil;
            if (std::memcmp(tag, "NAME", 4) == 0) {
                const void *end = std::memchr(value, 0, bytes);
                if (!end) return nil;
                name = [[NSString alloc] initWithBytes:value
                                                length:static_cast<size_t>(static_cast<const uint8_t *>(end) - value)
                                              encoding:NSUTF8StringEncoding];
            } else if (std::memcmp(tag, "OFFT", 4) == 0 && bytes == 24) {
                std::memcpy(&metadataOffset, value, 8);
                placed = true;
            }
        }
        if (!ended) return nil;
        if ([name isEqualToString:wanted]) {
            if (!placed || metadataOffset > publicSize || publicSize - metadataOffset < 4) return nil;
            const uint8_t *block = file + publicAt + metadataOffset;
            uint32_t blockSize = 0;
            std::memcpy(&blockSize, block, 4);
            if (blockSize < 8 || blockSize > publicSize - metadataOffset) return nil;
            A840PublicMetadataReader metadata{block + 4, blockSize - 4};
            NSMutableDictionary *answer = nil;
            while (metadata.at < metadata.length) {
                const uint8_t *tag = nullptr;
                if (!metadata.take(4, &tag)) return nil;
                if (std::memcmp(tag, "ENDT", 4) == 0) return answer;
                uint16_t bytes = 0;
                const uint8_t *value = nullptr;
                if (!metadata.word(&bytes) || !metadata.take(bytes, &value)) return nil;
                if (std::memcmp(tag, "RETR", 4) == 0) {
                    *found = true;
                    if (answer[@"returnType"]) return nil;
                    A840PublicMetadataReader result{value, bytes};
                    uint8_t kind = 0;
                    if (!result.word(&kind)) return nil;
                    NSDictionary *t = result.type(kind);
                    if (!t || result.at != result.length) return nil;
                    if (!answer) answer = [NSMutableDictionary dictionary];
                    answer[@"returnType"] = t;
                    continue;
                }
                if (std::memcmp(tag, "ARGR", 4) != 0) continue;
                *found = true;
                if (answer[@"bindings"]) return nil;
                A840PublicMetadataReader arguments{value, bytes};
                uint8_t argCount = 0;
                if (!arguments.word(&argCount)) return nil;
                NSMutableArray *bindings = [NSMutableArray array];
                for (unsigned j = 0; j < argCount; j++) {
                    NSString *argName = arguments.string();
                    uint8_t kind = 0;
                    if (!argName || !arguments.word(&kind)) return nil;
                    NSDictionary *details = arguments.type(kind);
                    if (!details) return nil;
                    [bindings addObject:@{
                        @"name": argName, @"type": @18, @"index": @0, @"access": @0,
                        @"used": @YES, @"argument": @NO, @"publicType": details
                    }];
                }
                if (arguments.at != arguments.length) return nil;
                if (!answer) answer = [NSMutableDictionary dictionary];
                answer[@"bindings"] = bindings;
            }
            return nil;
        }
        at += size;
    }
    return nil;
}

static NSUInteger a840ReflVal(NSDictionary *json, NSString *key)
{
    return [json[key] unsignedIntegerValue];
}
@class A840MTLStructType, A840MTLArrayType, A840MTLPointerType, A840MTLTextureReferenceType;
static A840MTLStructType *a840ReflStruct(NSDictionary *json);
static A840MTLArrayType *a840ReflArray(NSDictionary *json);
static A840MTLPointerType *a840ReflPointer(NSDictionary *json);
static A840MTLTextureReferenceType *a840ReflTexture(NSDictionary *json);
static MTLType *a840PublicMetaType(NSDictionary *json);

@interface A840MTLTextureReferenceType : MTLTextureReferenceType
@property(nonatomic, strong) NSDictionary *json;
@end
@implementation A840MTLTextureReferenceType
- (MTLDataType)dataType { return MTLDataTypeTexture; }
- (MTLDataType)textureDataType { return (MTLDataType)a840ReflVal(_json, _json[@"elementType"] ? @"elementType" : @"dataType"); }
- (MTLTextureType)textureType { return (MTLTextureType)a840ReflVal(_json, @"textureType"); }
- (MTLBindingAccess)access { return (MTLBindingAccess)a840ReflVal(_json, @"access"); }
- (BOOL)isDepthTexture { return [_json[@"depth"] boolValue]; }
@end

@interface A840MTLPointerType : MTLPointerType
@property(nonatomic, strong) NSDictionary *json;
@end
@implementation A840MTLPointerType
- (MTLDataType)dataType { return MTLDataTypePointer; }
- (MTLDataType)elementType { return (MTLDataType)a840ReflVal(_json, @"elementType"); }
- (MTLBindingAccess)access { return (MTLBindingAccess)a840ReflVal(_json, @"access"); }
- (NSUInteger)alignment { return a840ReflVal(_json, @"alignment"); }
- (NSUInteger)dataSize { return a840ReflVal(_json, @"size"); }
- (BOOL)elementIsArgumentBuffer { return [_json[@"argumentBuffer"] boolValue]; }
- (MTLStructType *)elementStructType { return (MTLStructType *)a840ReflStruct(_json[@"struct"]); }
- (MTLArrayType *)elementArrayType { return (MTLArrayType *)a840ReflArray(_json[@"array"]); }
@end

@interface A840MTLArrayType : MTLArrayType
@property(nonatomic, strong) NSDictionary *json;
@end
@implementation A840MTLArrayType
- (MTLDataType)dataType { return MTLDataTypeArray; }
- (MTLDataType)elementType { return (MTLDataType)a840ReflVal(_json, @"elementType"); }
- (NSUInteger)arrayLength { return a840ReflVal(_json, @"length"); }
- (NSUInteger)stride { return a840ReflVal(_json, @"stride"); }
- (NSUInteger)argumentIndexStride { return a840ReflVal(_json, @"argumentIndexStride"); }
- (MTLStructType *)elementStructType { return (MTLStructType *)a840ReflStruct(_json[@"struct"]); }
- (MTLArrayType *)elementArrayType { return (MTLArrayType *)a840ReflArray(_json[@"array"]); }
- (MTLPointerType *)elementPointerType { return (MTLPointerType *)a840ReflPointer(_json[@"pointer"]); }
- (MTLTextureReferenceType *)elementTextureReferenceType { return (MTLTextureReferenceType *)a840ReflTexture(_json[@"texture"]); }
@end

@interface A840MTLStructMember : MTLStructMember
@property(nonatomic, strong) NSDictionary *json;
@end
@implementation A840MTLStructMember
- (NSString *)name { return _json[@"name"]; }
- (NSUInteger)offset { return a840ReflVal(_json, @"offset"); }
- (MTLDataType)dataType { return (MTLDataType)a840ReflVal(_json, @"dataType"); }
- (NSUInteger)argumentIndex { return a840ReflVal(_json, @"argumentIndex"); }
- (MTLStructType *)structType { return (MTLStructType *)a840ReflStruct(_json[@"struct"]); }
- (MTLArrayType *)arrayType { return (MTLArrayType *)a840ReflArray(_json[@"array"]); }
- (MTLPointerType *)pointerType { return (MTLPointerType *)a840ReflPointer(_json[@"pointer"]); }
- (MTLTextureReferenceType *)textureReferenceType { return (MTLTextureReferenceType *)a840ReflTexture(_json[@"texture"]); }
- (MTLType *)dataTypeDescription { return a840PublicMetaType(_json[@"details"]); }
@end

@interface A840MTLStructType : MTLStructType
@property(nonatomic, strong) NSArray *memberList;
@property(nonatomic, copy) NSString *publicTypeName;
@end
@implementation A840MTLStructType
- (MTLDataType)dataType { return MTLDataTypeStruct; }
- (NSArray<MTLStructMember *> *)members { return _memberList; }
- (NSString *)typeName { return _publicTypeName; }
- (MTLStructMember *)memberByName:(NSString *)name {
    for (A840MTLStructMember *m in _memberList) {
        if ([m.name isEqualToString:name]) return m;
    }
    return nil;
}
@end

@interface A840MTLPublicScalarType : MTLType
@property(nonatomic) MTLDataType rawDataType;
@end
@implementation A840MTLPublicScalarType
- (MTLDataType)dataType { return _rawDataType; }
@end

static A840MTLStructType *a840ReflStruct(NSDictionary *json)
{
    if (![json isKindOfClass:[NSDictionary class]]) return nil;
    NSMutableArray *members = [NSMutableArray array];
    for (NSDictionary *m in json[@"members"]) {
        A840MTLStructMember *member = [A840MTLStructMember new];
        member.json = m;
        [members addObject:member];
    }
    A840MTLStructType *t = [A840MTLStructType new];
    t.memberList = members;
    t.publicTypeName = json[@"typeName"];
    return t;
}
static A840MTLArrayType *a840ReflArray(NSDictionary *json)
{
    if (![json isKindOfClass:[NSDictionary class]]) return nil;
    A840MTLArrayType *t = [A840MTLArrayType new];
    t.json = json;
    return t;
}
static A840MTLPointerType *a840ReflPointer(NSDictionary *json)
{
    if (![json isKindOfClass:[NSDictionary class]]) return nil;
    A840MTLPointerType *t = [A840MTLPointerType new];
    t.json = json;
    return t;
}
static A840MTLTextureReferenceType *a840ReflTexture(NSDictionary *json)
{
    if (![json isKindOfClass:[NSDictionary class]]) return nil;
    A840MTLTextureReferenceType *t = [A840MTLTextureReferenceType new];
    t.json = json;
    return t;
}
static MTLType *a840PublicMetaType(NSDictionary *json)
{
    if (![json isKindOfClass:[NSDictionary class]]) return nil;
    switch ([json[@"dataType"] unsignedIntValue]) {
    case MTLDataTypeStruct: return a840ReflStruct(json);
    case MTLDataTypeArray: return a840ReflArray(json);
    case MTLDataTypeTexture: {
        NSMutableDictionary *tex = [json mutableCopy];
        tex[@"dataType"] = json[@"elementType"];
        return a840ReflTexture(tex);
    }
    case MTLDataTypePointer: return a840ReflPointer(json);
    default: {
        A840MTLPublicScalarType *t = [A840MTLPublicScalarType new];
        t.rawDataType = (MTLDataType)[json[@"dataType"] unsignedLongLongValue];
        return t;
    }
    }
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
@interface A840MTLArgument : MTLArgument
@property(nonatomic, strong) NSDictionary *json;
@property(nonatomic, strong) A840MTLStructType *madeStruct;
@property(nonatomic, strong) MTLType *madePublicType;
@end
@implementation A840MTLArgument
- (NSString *)name { return _json[@"name"]; }
- (MTLArgumentType)type { return (MTLArgumentType)a840ReflVal(_json, @"type"); }
- (MTLBindingAccess)access { return (MTLBindingAccess)a840ReflVal(_json, @"access"); }
- (NSUInteger)index { return a840ReflVal(_json, @"index"); }
- (BOOL)isActive { return [_json[@"used"] boolValue]; }
- (BOOL)isUsed { return self.isActive; }
- (BOOL)isArgument { return [_json[@"argument"] boolValue]; }
- (NSUInteger)bufferAlignment { return a840ReflVal(_json[@"buffer"], @"alignment"); }
- (NSUInteger)bufferDataSize { return a840ReflVal(_json[@"buffer"], @"size"); }
- (MTLDataType)bufferDataType { return (MTLDataType)a840ReflVal(_json[@"buffer"], @"dataType"); }
- (MTLStructType *)bufferStructType {
    if (!_madeStruct) _madeStruct = a840ReflStruct(_json[@"buffer"][@"struct"]);
    return _madeStruct;
}
- (MTLPointerType *)bufferPointerType { return a840ReflPointer(_json[@"buffer"][@"pointer"]); }
- (NSUInteger)threadgroupMemoryAlignment { return a840ReflVal(_json[@"threadgroup"], @"alignment"); }
- (NSUInteger)threadgroupMemoryDataSize { return a840ReflVal(_json[@"threadgroup"], @"size"); }
- (MTLTextureType)textureType { return (MTLTextureType)a840ReflVal(_json[@"texture"], @"textureType"); }
- (MTLDataType)textureDataType { return (MTLDataType)a840ReflVal(_json[@"texture"], @"dataType"); }
- (BOOL)isDepthTexture { return [_json[@"texture"][@"depth"] boolValue]; }
- (NSUInteger)arrayLength { return _json[@"texture"] ? a840ReflVal(_json[@"texture"], @"arrayLength") : 1u; }
- (MTLType *)dataTypeDescription {
    if (!_madePublicType) _madePublicType = a840PublicMetaType(_json[@"publicType"]);
    return _madePublicType;
}
@end
#pragma clang diagnostic pop

static NSArray *a840ReflArguments(NSArray *bindings)
{
    if (![bindings isKindOfClass:[NSArray class]]) return nil;
    NSMutableArray *out = [NSMutableArray arrayWithCapacity:bindings.count];
    for (NSDictionary *b in bindings) {
        A840MTLArgument *arg = [A840MTLArgument new];
        arg.json = b;
        [out addObject:arg];
    }
    return out;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
@interface A840MTLComputePipelineReflection : MTLComputePipelineReflection
@property(nonatomic, strong) NSArray *argumentList;
@end
@implementation A840MTLComputePipelineReflection
- (NSArray *)arguments { return _argumentList ?: @[]; }
- (NSArray *)bindings { return _argumentList ?: @[]; }
@end

@interface A840MTLRenderPipelineReflection : MTLRenderPipelineReflection
@property(nonatomic, strong) NSArray *vertexList;
@property(nonatomic, strong) NSArray *fragmentList;
@end
@implementation A840MTLRenderPipelineReflection
- (NSArray *)vertexArguments { return _vertexList ?: @[]; }
- (NSArray *)fragmentArguments { return _fragmentList ?: @[]; }
- (NSArray *)tileArguments { return @[]; }
- (NSArray *)vertexBindings { return _vertexList ?: @[]; }
- (NSArray *)fragmentBindings { return _fragmentList ?: @[]; }
- (NSArray *)tileBindings { return @[]; }
- (NSArray *)objectBindings { return @[]; }
- (NSArray *)meshBindings { return @[]; }
@end
#pragma clang diagnostic pop

@interface A840MTLFunctionConstant : NSObject
@property(nonatomic, copy) NSString *name;
@property(nonatomic) MTLDataType type;
@property(nonatomic) NSUInteger index;
@property(nonatomic, getter=isRequired) BOOL required;
- (BOOL)required;
@end
@implementation A840MTLFunctionConstant
- (BOOL)required { return self.isRequired; }
@end

@implementation A840MTLFunction {
    NSString *_sourceName;
    NSString *_specializedName;
    MTLFunctionType _type;
    BOOL _specialized;
    std::vector<A840OwnedConstant> _constants;
    uint8_t _bitCodeHash[32];
    BOOL _bitCodeHashReady;
    os_unfair_lock _argLock;
    BOOL _argumentsRead;
    NSArray *_argumentList;
    MTLType *_publicReturnType;
}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
@synthesize label = _label;

- (instancetype)initWithLibrary:(A840MTLLibrary *)library name:(NSString *)name
                   functionType:(MTLFunctionType)functionType
{
    return [self initWithLibrary:library sourceName:name specializedName:nil
                    functionType:functionType constantValues:nil specialized:NO error:nil];
}

- (instancetype)initWithLibrary:(A840MTLLibrary *)library name:(NSString *)name
                   functionType:(MTLFunctionType)functionType
                 constantValues:(MTLFunctionConstantValues *)constantValues
                          error:(NSError **)error
{
    return [self initWithLibrary:library sourceName:name specializedName:nil
                    functionType:functionType constantValues:constantValues
                     specialized:(constantValues != nil) error:error];
}

- (instancetype)initWithLibrary:(A840MTLLibrary *)library
                     sourceName:(NSString *)sourceName
                specializedName:(NSString *)specializedName
                   functionType:(MTLFunctionType)functionType
                 constantValues:(MTLFunctionConstantValues *)constantValues
                    specialized:(BOOL)specialized
                          error:(NSError **)error
{
    if (!(self = [super init])) return nil;
    if (constantValues && !a840ExtractConstantValues(constantValues, _constants, error)) {
        a840diag::noteWkFnFail(sourceName.UTF8String, true, "const_extract");
        return nil;
    }
    _ownerLibrary = library;
    _sourceName = [sourceName copy];
    _specializedName = specializedName.length ? [specializedName copy] : nil;
    _type = functionType;
    _specialized = specialized || !_constants.empty();
    _argLock = OS_UNFAIR_LOCK_INIT;
    return self;
}
- (const std::vector<A840OwnedConstant> &)ownedConstants { return _constants; }
- (id<MTLDevice>)device { return _ownerLibrary.device; }
- (NSString *)name { return _specializedName ?: _sourceName; }
- (NSString *)sourceName { return _sourceName; }
- (NSString *)specializedName { return _specializedName; }
- (BOOL)isSpecialized { return _specialized; }
- (MTLFunctionType)functionType { return _type; }
- (MTLPatchType)patchType { return MTLPatchTypeNone; }
- (NSInteger)patchControlPointCount { return 0; }
- (NSData *)extractBitcodeData
{
    return a840ExtractMtlbBitcode(_ownerLibrary.metallibData, _sourceName.UTF8String);
}
- (const void *)bitCodeHash
{
    if (!_bitCodeHashReady) {
        if (![_ownerLibrary copyBitCodeHashForFunctionName:_sourceName outHash:_bitCodeHash]) {
            NSData *bc = [self extractBitcodeData];
            if (bc && bc.length > 0u) {
                CC_SHA256(bc.bytes, static_cast<CC_LONG>(bc.length), _bitCodeHash);
            } else {
                const char *s = _sourceName.UTF8String ?: "";
                CC_SHA256(s, static_cast<CC_LONG>(std::strlen(s)), _bitCodeHash);
            }
            [_ownerLibrary storeBitCodeHash:_bitCodeHash forFunctionName:_sourceName];
        }
        _bitCodeHashReady = YES;
    }
    return _bitCodeHash;
}
- (NSArray<MTLVertexAttribute *> *)vertexAttributes { return nil; }
- (NSArray<MTLAttribute *> *)stageInputAttributes { return nil; }
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary { return @{}; }
- (MTLFunctionOptions)options { return MTLFunctionOptionNone; }
- (NSArray *)arguments
{
    os_unfair_lock_lock(&_argLock);
    if (!_argumentsRead) {
        NSData *libData = _ownerLibrary.metallibData;
        NSString *fnName = _sourceName ?: _specializedName;
        if (libData.length > 0u && fnName.length > 0u) {
            const uint8_t *rawBytes = static_cast<const uint8_t *>(libData.bytes);
            size_t sliceOff = 0u, sliceLen = libData.length;
            if (!nmb_extract_air_slice(rawBytes, libData.length, &sliceOff, &sliceLen)) {
                sliceOff = 0u;
                sliceLen = libData.length;
            }
            bool found = false;
            NSDictionary *pub = a840PublicFunctionArguments(
                rawBytes + sliceOff, sliceLen, fnName, &found);
            if (found && pub) {
                if (pub[@"bindings"]) _argumentList = a840ReflArguments(pub[@"bindings"]);
                _publicReturnType = a840PublicMetaType(pub[@"returnType"]);
            } else if (!found) {
                /* Wave 33: fall back to AIR !air.visible stitching metadata + resource reflection
                 * (required by CoreImage CIKernelReflection::consolidate in PortraitFilters / cameracaptured). */
                char *jsonStr = nmb_reflect_function_json(rawBytes, libData.length, fnName.UTF8String);
                if (jsonStr) {
                    NSData *jdata = [NSData dataWithBytes:jsonStr length:std::strlen(jsonStr)];
                    nmb_string_free(jsonStr);
                    id parsed = [NSJSONSerialization JSONObjectWithData:jdata options:0 error:nil];
                    if ([parsed isKindOfClass:[NSDictionary class]]) {
                        NSDictionary *dict = (NSDictionary *)parsed;
                        if (dict[@"bindings"]) _argumentList = a840ReflArguments(dict[@"bindings"]);
                        if (dict[@"returnType"]) _publicReturnType = a840PublicMetaType(dict[@"returnType"]);
                    }
                }
            }
        }
        _argumentsRead = YES;
    }
    NSArray *ans = _argumentList;
    os_unfair_lock_unlock(&_argLock);
    return ans;
}
- (MTLType *)returnType
{
    (void)[self arguments];
    os_unfair_lock_lock(&_argLock);
    MTLType *rt = _publicReturnType;
    os_unfair_lock_unlock(&_argLock);
    return rt;
}
/* Wave 34: explicit MTLFunctionSPI selectors required by CoreImage / CMCapture / PortraitFilters */
- (NSArray *)importedLibraries { return @[]; }
- (NSArray *)importedSymbols { return @[]; }
- (NSArray *)relocations { return @[]; }
- (void)setRelocations:(NSArray *)relocations { (void)relocations; }
- (id)precompiledOutput { return nil; }
- (NSString *)filePath { return nil; }
- (NSString *)unpackedFilePath { return nil; }
- (NSInteger)lineNumber { return 0; }
- (NSUInteger)renderTargetArrayLength { return 0u; }
- (NSData *)bitcodeData { return [self extractBitcodeData]; }
- (id)reflectionWithOptions:(MTLPipelineOption)options { (void)options; return nil; }
- (id)reflectionWithOptions:(MTLPipelineOption)options binaryArchives:(NSArray *)archives { (void)options; (void)archives; return nil; }
- (id)functionHandle { return nil; }
A840_SAFE_UNRECOGNIZED_FALLBACK
- (void)doesNotRecognizeSelector:(SEL)selector
{
    a840diag::recordMissingSelector("A840MTLFunction", sel_getName(selector));
    [super doesNotRecognizeSelector:selector];
}
@end

@interface A840MTLLibrary (A840HashCache)
- (BOOL)copyBitCodeHashForFunctionName:(NSString *)name outHash:(uint8_t[32])outHash;
- (void)storeBitCodeHash:(const uint8_t[32])hash forFunctionName:(NSString *)name;
@end


/* Wave 39: Sanitize standalone MTLB containers that fail metal2vulkan-air with Container(MissingTag)
 * (observed on Douyin/Aweme 132 KB & 818 KB default.metallib bundles):
 *   1. Drop non-named entries (e.g. ALIS+SPCI specialized aliases or linker stubs without NAME).
 *   2. Synthesize missing HASH (32-byte SHA-256 of the function's bitcode slice) for older SDK metallibs.
 *   3. Synthesize missing VERS (8-byte AIR/language version) for older Metal 1.x/2.0 metallibs.
 *   4. Adjust MTLB header file_size, section offsets, and extended-header HDYN/ILST offsets cleanly. */
static NSData *a840SanitizeMtlbForMissingTag(const uint8_t *file, size_t airLen, std::string &diagOut)
{
    diagOut.clear();
    if (!file || airLen < 88u || std::memcmp(file, "MTLB", 4u) != 0) return nil;
    uint16_t verMaj = 0u, verMin = 0u;
    std::memcpy(&verMaj, file + 6u, 2u);
    std::memcpy(&verMin, file + 8u, 2u);
    const uint8_t fileType = file[10u];
    uint64_t fileSize = 0u, fnOff = 0u, fnSize = 0u, pubOff = 0u;
    uint64_t privOff = 0u, bcOff = 0u, bcSize = 0u;
    std::memcpy(&fileSize, file + 16u, 8u);
    std::memcpy(&fnOff,    file + 24u, 8u);
    std::memcpy(&fnSize,   file + 32u, 8u);
    std::memcpy(&pubOff,   file + 40u, 8u);
    std::memcpy(&privOff,  file + 56u, 8u);
    std::memcpy(&bcOff,    file + 72u, 8u);
    std::memcpy(&bcSize,   file + 80u, 8u);
    if (fileSize < 88u || fileSize > airLen) fileSize = airLen;
    if (fnOff < 88u || fnOff + 4u > fileSize || fnOff + 4u + fnSize > fileSize) return nil;
    if (bcOff > fileSize || bcSize > fileSize - bcOff) return nil;

    uint32_t count = 0u;
    std::memcpy(&count, file + fnOff, 4u);
    const size_t entriesStart = static_cast<size_t>(fnOff) + 4u;
    const size_t entriesEnd = entriesStart + static_cast<size_t>(fnSize);

    struct EntryInfo {
        size_t start = 0u;
        size_t end = 0u;
        size_t endtPos = 0u;
        bool hasName = false;
        bool hasType = false;
        bool hasHash = false;
        bool hasMdsz = false;
        bool hasOfft = false;
        bool hasVers = false;
        bool mdszNarrow4 = false;
        bool offtNarrow12 = false;
        uint8_t origHash[32] = {};
        uint64_t mdszVal = 0u;
        uint64_t offtPub = 0u;
        uint64_t offtPriv = 0u;
        uint64_t offtBc = 0u;
    };

    std::vector<EntryInfo> entries;
    entries.reserve(count);
    std::vector<uint64_t> bcOffsets;
    bcOffsets.reserve(count);
    std::string firstEntryTags;

    size_t at = entriesStart;
    for (uint32_t i = 0u; i < count; ++i) {
        if (at + 4u > entriesEnd) return nil;
        uint32_t esz = 0u;
        std::memcpy(&esz, file + at, 4u);
        if (esz < 8u || at + esz > entriesEnd) return nil;
        EntryInfo ei;
        ei.start = at;
        ei.end = at + esz;
        ei.endtPos = ei.end;

        std::string tagList;
        size_t t = at + 4u;
        while (t + 4u <= ei.end) {
            if (std::memcmp(file + t, "ENDT", 4u) == 0) {
                ei.endtPos = t;
                break;
            }
            if (t + 6u > ei.end) return nil;
            uint16_t tlen = 0u;
            std::memcpy(&tlen, file + t + 4u, 2u);
            if (t + 6u + tlen > ei.end) return nil;
            const uint8_t *v = file + t + 6u;
            if (firstEntryTags.empty()) {
                char tbuf[16] = {};
                snprintf(tbuf, sizeof(tbuf), "%s%.4s:%u", tagList.empty() ? "" : ",",
                         reinterpret_cast<const char *>(file + t), (unsigned)tlen);
                tagList += tbuf;
            }
            if (std::memcmp(file + t, "NAME", 4u) == 0) {
                ei.hasName = true;
            } else if (std::memcmp(file + t, "TYPE", 4u) == 0) {
                ei.hasType = true;
            } else if (std::memcmp(file + t, "HASH", 4u) == 0 && tlen == 32u) {
                ei.hasHash = true;
                std::memcpy(ei.origHash, v, 32u);
            } else if (std::memcmp(file + t, "MDSZ", 4u) == 0) {
                if (tlen == 8u) {
                    std::memcpy(&ei.mdszVal, v, 8u);
                    ei.hasMdsz = true;
                } else if (tlen == 4u) {
                    uint32_t m32 = 0u;
                    std::memcpy(&m32, v, 4u);
                    ei.mdszVal = m32;
                    ei.hasMdsz = true;
                    ei.mdszNarrow4 = true;
                }
            } else if (std::memcmp(file + t, "OFFT", 4u) == 0) {
                if (tlen >= 24u) {
                    std::memcpy(&ei.offtPub,  v + 0u,  8u);
                    std::memcpy(&ei.offtPriv, v + 8u,  8u);
                    std::memcpy(&ei.offtBc,   v + 16u, 8u);
                    ei.hasOfft = true;
                } else if (tlen == 12u) {
                    uint32_t o0 = 0u, o1 = 0u, o2 = 0u;
                    std::memcpy(&o0, v + 0u, 4u);
                    std::memcpy(&o1, v + 4u, 4u);
                    std::memcpy(&o2, v + 8u, 4u);
                    ei.offtPub = o0; ei.offtPriv = o1; ei.offtBc = o2;
                    ei.hasOfft = true;
                    ei.offtNarrow12 = true;
                }
            } else if (std::memcmp(file + t, "VERS", 4u) == 0 && tlen == 8u) {
                ei.hasVers = true;
            }
            t += 6u + tlen;
        }
        if (firstEntryTags.empty() && !tagList.empty()) {
            firstEntryTags = tagList;
        }
        if (ei.hasName && ei.hasType && ei.hasOfft && ei.offtBc <= bcSize) {
            bcOffsets.push_back(ei.offtBc);
        }
        entries.push_back(ei);
        at = ei.end;
    }

    std::sort(bcOffsets.begin(), bcOffsets.end());
    bcOffsets.erase(std::unique(bcOffsets.begin(), bcOffsets.end()), bcOffsets.end());

    /* Compute LLVM Bitcode Wrapper size at bcOff + relOff if 0x0B17C0DE header is present. */
    auto probeWrapperSize = [&](uint64_t relOff, uint64_t maxSpan) -> uint64_t {
        if (relOff > bcSize || bcSize - relOff < 20u) return 0u;
        const uint8_t *bp = file + bcOff + relOff;
        uint32_t magic = 0u, ver = 0u, boff = 0u, bsz = 0u;
        std::memcpy(&magic, bp + 0u, 4u);
        std::memcpy(&ver,   bp + 4u, 4u);
        std::memcpy(&boff,  bp + 8u, 4u);
        std::memcpy(&bsz,   bp + 12u, 4u);
        if (magic == 0x0B17C0DEu && ver == 0u && boff >= 20u && bsz > 0u) {
            const uint64_t tot = static_cast<uint64_t>(boff) + static_cast<uint64_t>(bsz);
            if (tot <= maxSpan && tot <= bcSize - relOff) return tot;
        }
        return 0u;
    };

    std::vector<uint8_t> newEntries;
    newEntries.reserve(static_cast<size_t>(fnSize) + static_cast<size_t>(count) * 48u + 256u);
    uint32_t keptCount = 0u, droppedCount = 0u, addedMdsz = 0u, addedHash = 0u, addedVers = 0u;

    for (const EntryInfo &ei : entries) {
        /* Drop entries lacking NAME, TYPE, or OFFT (e.g. ALIS+SPCI specialized aliases). */
        if (!ei.hasName || !ei.hasType || !ei.hasOfft || ei.offtBc > bcSize) {
            droppedCount++;
            continue;
        }
        uint64_t mdszVal = ei.mdszVal;
        if (!ei.hasMdsz || mdszVal == 0u || mdszVal > bcSize - ei.offtBc) {
            auto ub = std::upper_bound(bcOffsets.begin(), bcOffsets.end(), ei.offtBc);
            const uint64_t nextOff = (ub != bcOffsets.end()) ? *ub : bcSize;
            const uint64_t spanSize = (nextOff > ei.offtBc) ? (nextOff - ei.offtBc) : (bcSize - ei.offtBc);
            const uint64_t wrapSize = probeWrapperSize(ei.offtBc, spanSize);
            mdszVal = 0u;
            if (ei.hasHash) {
                uint8_t d[32] = {};
                if (wrapSize > 0u) {
                    CC_SHA256(file + bcOff + ei.offtBc, static_cast<CC_LONG>(wrapSize), d);
                    if (std::memcmp(d, ei.origHash, 32u) == 0) mdszVal = wrapSize;
                }
                if (mdszVal == 0u && spanSize > 0u) {
                    CC_SHA256(file + bcOff + ei.offtBc, static_cast<CC_LONG>(spanSize), d);
                    if (std::memcmp(d, ei.origHash, 32u) == 0) mdszVal = spanSize;
                }
            }
            if (mdszVal == 0u) {
                mdszVal = (wrapSize > 0u) ? wrapSize : spanSize;
            }
            if (mdszVal == 0u || mdszVal > bcSize - ei.offtBc) {
                droppedCount++;
                continue;
            }
        }

        /* Compute real SHA-256 of the bitcode slice so mtlb.rs HashMismatch cannot trigger
         * on non-CoreImage libraries whose HASH excluded wrapper or was absent. */
        uint8_t realDigest[32] = {};
        CC_SHA256(file + bcOff + ei.offtBc, static_cast<CC_LONG>(mdszVal), realDigest);
        const bool needPatchHash = (fileType != 1u) && ei.hasHash &&
                                   (std::memcmp(realDigest, ei.origHash, 32u) != 0);

        /* Rebuild entry tag-by-tag so narrow 4B MDSZ / 12B OFFT or mismatched HASH can be rewritten cleanly. */
        std::vector<uint8_t> rebuilt;
        rebuilt.reserve((ei.end - ei.start) + 64u);
        const uint8_t zero4[4] = {0u, 0u, 0u, 0u};
        rebuilt.insert(rebuilt.end(), zero4, zero4 + 4u);

        size_t t = ei.start + 4u;
        bool wroteMdsz = false, wroteHash = false, wroteVers = false;
        while (t + 4u <= ei.endtPos) {
            if (t + 6u > ei.endtPos) break;
            uint16_t tlen = 0u;
            std::memcpy(&tlen, file + t + 4u, 2u);
            if (t + 6u + tlen > ei.endtPos) break;
            if (std::memcmp(file + t, "MDSZ", 4u) == 0) {
                const uint8_t hdr6[6] = {'M','D','S','Z', 8u, 0u};
                const uint8_t *mp = reinterpret_cast<const uint8_t *>(&mdszVal);
                rebuilt.insert(rebuilt.end(), hdr6, hdr6 + 6u);
                rebuilt.insert(rebuilt.end(), mp, mp + 8u);
                wroteMdsz = true;
                if (ei.mdszNarrow4) addedMdsz++;
            } else if (std::memcmp(file + t, "OFFT", 4u) == 0 && ei.offtNarrow12) {
                const uint8_t hdr6[6] = {'O','F','F','T', 24u, 0u};
                uint64_t o3[3] = {ei.offtPub, ei.offtPriv, ei.offtBc};
                const uint8_t *op = reinterpret_cast<const uint8_t *>(o3);
                rebuilt.insert(rebuilt.end(), hdr6, hdr6 + 6u);
                rebuilt.insert(rebuilt.end(), op, op + 24u);
            } else if (std::memcmp(file + t, "HASH", 4u) == 0 && tlen == 32u) {
                const uint8_t hdr6[6] = {'H','A','S','H', 32u, 0u};
                const uint8_t *hp = needPatchHash ? realDigest : (file + t + 6u);
                rebuilt.insert(rebuilt.end(), hdr6, hdr6 + 6u);
                rebuilt.insert(rebuilt.end(), hp, hp + 32u);
                wroteHash = true;
                if (needPatchHash) addedHash++;
            } else {
                if (std::memcmp(file + t, "VERS", 4u) == 0 && tlen == 8u) wroteVers = true;
                rebuilt.insert(rebuilt.end(), file + t, file + t + 6u + tlen);
            }
            t += 6u + tlen;
        }
        if (!wroteMdsz) {
            const uint8_t hdr6[6] = {'M','D','S','Z', 8u, 0u};
            const uint8_t *mp = reinterpret_cast<const uint8_t *>(&mdszVal);
            rebuilt.insert(rebuilt.end(), hdr6, hdr6 + 6u);
            rebuilt.insert(rebuilt.end(), mp, mp + 8u);
            addedMdsz++;
        }
        if (!wroteHash) {
            const uint8_t hdr6[6] = {'H','A','S','H', 32u, 0u};
            rebuilt.insert(rebuilt.end(), hdr6, hdr6 + 6u);
            rebuilt.insert(rebuilt.end(), realDigest, realDigest + 32u);
            addedHash++;
        }
        if (!wroteVers) {
            const uint8_t hdr6[6] = {'V','E','R','S', 8u, 0u};
            const uint16_t maj = verMaj ? verMaj : static_cast<uint16_t>(2u); uint16_t vers[4] = {maj, verMin, maj, verMin};
            const uint8_t *vp = reinterpret_cast<const uint8_t *>(vers);
            rebuilt.insert(rebuilt.end(), hdr6, hdr6 + 6u);
            rebuilt.insert(rebuilt.end(), vp, vp + 8u);
            addedVers++;
        }
        const uint8_t endt[4] = {'E','N','D','T'};
        rebuilt.insert(rebuilt.end(), endt, endt + 4u);
        const uint32_t newEsz = static_cast<uint32_t>(rebuilt.size());
        std::memcpy(rebuilt.data(), &newEsz, 4u);
        newEntries.insert(newEntries.end(), rebuilt.begin(), rebuilt.end());
        keptCount++;
    }

    char summary[192] = {};
    snprintf(summary, sizeof(summary), "v%u.%u ft=%u c=%u k=%u d=%u +m=%u +h=%u +v=%u [%s]",
             (unsigned)verMaj, (unsigned)verMin, (unsigned)fileType,
             count, keptCount, droppedCount, addedMdsz, addedHash, addedVers,
             firstEntryTags.c_str());
    diagOut = summary;

    if (keptCount == 0u) return nil;
    if (droppedCount == 0u && addedMdsz == 0u && addedHash == 0u && addedVers == 0u) return nil;

    const int64_t delta = static_cast<int64_t>(newEntries.size()) - static_cast<int64_t>(fnSize);
    const size_t newFileSize = static_cast<size_t>(static_cast<int64_t>(fileSize) + delta);
    std::vector<uint8_t> out;
    out.reserve(newFileSize);
    out.insert(out.end(), file, file + fnOff);
    const uint8_t *cp = reinterpret_cast<const uint8_t *>(&keptCount);
    out.insert(out.end(), cp, cp + 4u);
    out.insert(out.end(), newEntries.begin(), newEntries.end());
    out.insert(out.end(), file + entriesEnd, file + fileSize);

    auto shiftIfAfter = [entriesEnd, delta](uint64_t off) -> uint64_t {
        return (off >= entriesEnd) ? static_cast<uint64_t>(static_cast<int64_t>(off) + delta) : off;
    };
    const uint64_t newFileSize64 = static_cast<uint64_t>(out.size());
    const uint64_t newFnSize64   = static_cast<uint64_t>(newEntries.size());
    const uint64_t newPubOff     = shiftIfAfter(pubOff);
    const uint64_t newPrivOff    = shiftIfAfter(privOff);
    const uint64_t newBcOff      = shiftIfAfter(bcOff);
    std::memcpy(out.data() + 16u, &newFileSize64, 8u);
    std::memcpy(out.data() + 32u, &newFnSize64,   8u);
    std::memcpy(out.data() + 40u, &newPubOff,     8u);
    std::memcpy(out.data() + 56u, &newPrivOff,    8u);
    std::memcpy(out.data() + 72u, &newBcOff,      8u);

    /* Shift any extended header section offsets (HDYN/ILST/HEND/LSOF) that follow the function list. */
    size_t et = entriesStart + newEntries.size();
    while (et + 4u <= out.size()) {
        if (std::memcmp(out.data() + et, "ENDT", 4u) == 0) break;
        if (et + 6u > out.size()) break;
        uint16_t tlen = 0u;
        std::memcpy(&tlen, out.data() + et + 4u, 2u);
        if (et + 6u + tlen > out.size()) break;
        if (tlen == 16u &&
            (std::memcmp(out.data() + et, "HDYN", 4u) == 0 ||
             std::memcmp(out.data() + et, "ILST", 4u) == 0 ||
             std::memcmp(out.data() + et, "HEND", 4u) == 0 ||
             std::memcmp(out.data() + et, "LSOF", 4u) == 0)) {
            uint64_t secOff = 0u;
            std::memcpy(&secOff, out.data() + et + 6u, 8u);
            secOff = shiftIfAfter(secOff);
            std::memcpy(out.data() + et + 6u, &secOff, 8u);
        }
        et += 6u + tlen;
    }

    return [NSData dataWithBytes:out.data() length:out.size()];
}

@implementation A840MTLLibrary {
    __weak A840MTLDevice *_device;
    NSDictionary<NSString *, NSNumber *> *_functions;
    NSArray<NSString *> *_externNames;
    NSString *_overrideTriple;
    BOOL _shaderValidationEnabled;
    NmbDevice *_parseDevice;
    NmbLibrary *_parsedLib;
    os_unfair_lock _hashLock;
    NSMutableDictionary<NSString *, NSData *> *_bitCodeHashCache;
    NSMutableDictionary<NSString *, A840MTLFunction *> *_specFnCache;
}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
@synthesize label = _label;

- (instancetype)initWithDevice:(A840MTLDevice *)device data:(NSData *)data error:(NSError **)error
{
    if (!(self = [super init])) return nil;
    if (!device || !data || data.length < 4u) {
        if (error) *error = a840_metal_error(A840_RT_INVALID_ARG, @"Invalid metallib data");
        return nil;
    }
    _device = device;
    _metallibData = [data copy];

    _parseDevice = nmb_device_create_a840(0u);
    if (!_parseDevice) {
        if (error) *error = a840_metal_error(A840_RT_STATE_ERROR, @"Failed to create translator device");
        return nil;
    }
    _parsedLib = nmb_library_parse(_parseDevice, static_cast<const uint8_t *>(_metallibData.bytes),
                                   _metallibData.length);
    if (!_parsedLib) {
        const char *origMsg = nmb_last_error();
        std::string origErr = (origMsg && origMsg[0]) ? origMsg : "parse";
        std::string sanDiag;
        if (origErr.find("MissingTag") != std::string::npos ||
            origErr.find("BadTag") != std::string::npos ||
            origErr.find("TrailingBytes") != std::string::npos ||
            origErr.find("HashMismatch") != std::string::npos) {
            NSData *sanitized = a840SanitizeMtlbForMissingTag(
                static_cast<const uint8_t *>(_metallibData.bytes), _metallibData.length, sanDiag);
            if (sanitized && sanitized.length >= 88u) {
                NmbLibrary *retry = nmb_library_parse(
                    _parseDevice, static_cast<const uint8_t *>(sanitized.bytes), sanitized.length);
                if (retry) {
                    _parsedLib = retry;
                    _metallibData = sanitized;
                    char fmsg[128] = {};
                    snprintf(fmsg, sizeof(fmsg), "A840LIB fixed %.12s fns=%zu %.60s",
                             getprogname() ?: "?", nmb_library_function_count(_parsedLib), sanDiag.c_str());
                    a840diag::reportText(fmsg);
                } else {
                    const char *rMsg = nmb_last_error();
                    if (rMsg && rMsg[0]) sanDiag += std::string(" -> ") + rMsg;
                }
            }
        }
        if (!_parsedLib) {
            static std::atomic<uint32_t> sLibFailCount{0u};
            if (sLibFailCount.fetch_add(1u, std::memory_order_relaxed) < 12u) {
                char dmsg[128] = {};
                snprintf(dmsg, sizeof(dmsg), "A840LIB fail %.12s len=%zu %.64s",
                         getprogname() ?: "?", (size_t)_metallibData.length,
                         sanDiag.empty() ? origErr.c_str() : sanDiag.c_str());
                a840diag::reportText(dmsg);
                if (sanDiag.size() > 64u) {
                    char tmsg[128] = {};
                    snprintf(tmsg, sizeof(tmsg), "A840LIB more %.96s", sanDiag.c_str() + 64u);
                    a840diag::reportText(tmsg);
                }
            }
            if (error) {
                NSString *desc = [NSString stringWithUTF8String:origErr.c_str()] ?: @"Failed to parse metallib";
                *error = a840_metal_error(A840_RT_INVALID_ARG, desc);
            }
            return nil;
        }
    } else {
        static std::atomic<uint32_t> sWkLibOk{0u};
        const char *pn = getprogname();
        if (pn && strncmp(pn, "com.apple.WebKit", 16) == 0 &&
            sWkLibOk.fetch_add(1u, std::memory_order_relaxed) < 6u) {
            char okmsg[128] = {};
            snprintf(okmsg, sizeof(okmsg), "A840LIB ok WebKit len=%zu fns=%zu",
                     (size_t)_metallibData.length, nmb_library_function_count(_parsedLib));
            a840diag::reportText(okmsg);
        }
    }

    NSMutableDictionary<NSString *, NSNumber *> *map = [NSMutableDictionary new];
    NSMutableArray<NSString *> *externs = [NSMutableArray new];
    const size_t count = nmb_library_function_count(_parsedLib);
    char nameBuf[512];
    for (size_t i = 0u; i < count; ++i) {
        if (!nmb_library_function_name(_parsedLib, i, nameBuf, sizeof(nameBuf))) continue;
        uint32_t kind = NMB_FUNCTION_KERNEL;
        (void)nmb_library_function_stage_kind(_parsedLib, i, &kind);
        MTLFunctionType ftype = MTLFunctionTypeKernel;
        if (kind == NMB_FUNCTION_VERTEX) ftype = MTLFunctionTypeVertex;
        else if (kind == NMB_FUNCTION_FRAGMENT) ftype = MTLFunctionTypeFragment;
        else if (kind == NMB_FUNCTION_EXPORTED || kind == NMB_FUNCTION_VISIBLE || kind == NMB_FUNCTION_EXTERN) ftype = MTLFunctionTypeVisible;
        else if (kind == NMB_FUNCTION_INTERSECTION) ftype = MTLFunctionTypeIntersection;
        else if (kind == NMB_FUNCTION_MESH) ftype = (MTLFunctionType)7;
        else if (kind == NMB_FUNCTION_OBJECT) ftype = (MTLFunctionType)8;
        NSString *fnName = [NSString stringWithUTF8String:nameBuf];
        if (fnName) {
            map[fnName] = @(ftype);
            if (kind == NMB_FUNCTION_EXTERN) [externs addObject:fnName];
        }
    }
    _functions = [map copy];
    _externNames = [externs copy];
    _hashLock = OS_UNFAIR_LOCK_INIT;
    _bitCodeHashCache = [NSMutableDictionary new];
    _specFnCache = [NSMutableDictionary new];
    return self;
}

- (BOOL)copyBitCodeHashForFunctionName:(NSString *)name outHash:(uint8_t[32])outHash
{
    if (!name || !outHash) return NO;
    os_unfair_lock_lock(&_hashLock);
    NSData *d = _bitCodeHashCache[name];
    if (d && d.length == 32u) {
        std::memcpy(outHash, d.bytes, 32u);
        os_unfair_lock_unlock(&_hashLock);
        return YES;
    }
    os_unfair_lock_unlock(&_hashLock);
    return NO;
}

- (void)storeBitCodeHash:(const uint8_t[32])hash forFunctionName:(NSString *)name
{
    if (!name || !hash) return;
    NSData *d = [NSData dataWithBytes:hash length:32u];
    os_unfair_lock_lock(&_hashLock);
    if (_bitCodeHashCache.count < 1024u) {
        _bitCodeHashCache[name] = d;
    }
    os_unfair_lock_unlock(&_hashLock);
}

- (void)dealloc
{
    if (_parsedLib) nmb_library_destroy(_parsedLib);
    if (_parseDevice) nmb_device_destroy(_parseDevice);
}

- (void *)parsedNmbLibrary { return _parsedLib; }
- (id<MTLDevice>)device { return _device; }
- (NSArray<NSString *> *)functionNames { return _functions.allKeys; }

- (id<MTLFunction>)newFunctionWithName:(NSString *)name
{
    NSNumber *kind = name ? _functions[name] : nil;
    if (!kind) {
        a840diag::noteWkFnFail(name.UTF8String, false, "not_found");
        return nil;
    }
    return [[A840MTLFunction alloc] initWithLibrary:self name:name
                                       functionType:static_cast<MTLFunctionType>(kind.unsignedIntegerValue)];
}
- (MTLLibraryType)type { return MTLLibraryTypeExecutable; }
- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                        constantValues:(MTLFunctionConstantValues *)constantValues
                                 error:(NSError **)error
{
    NSNumber *kind = name ? _functions[name] : nil;
    if (!kind) {
        a840diag::noteWkFnFail(name.UTF8String, constantValues != nil, "not_found_cv");
        if (error) {
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorFunctionNotFound
                                     userInfo:@{NSLocalizedDescriptionKey:
                                                    [NSString stringWithFormat:@"Function not found: %@", name ?: @""]}];
        }
        return nil;
    }
    /* sys032 (NativeMetal PR #50 593c830): reuse library compiled specializations in memory. */
    A840MTLFunction *fn = [[A840MTLFunction alloc] initWithLibrary:self
                                                        sourceName:name
                                                   specializedName:nil
                                                      functionType:static_cast<MTLFunctionType>(kind.unsignedIntegerValue)
                                                    constantValues:constantValues
                                                       specialized:YES
                                                             error:error];
    if (fn) {
        const auto &cs = [fn ownedConstants];
        std::string sk = name.UTF8String ? name.UTF8String : "";
        sk.push_back('#');
        char buf[32];
        for (const auto &c : cs) {
            if (c.hasName) { sk.append(c.name); }
            else { std::snprintf(buf, sizeof(buf), "@%u", c.index); sk.append(buf); }
            std::snprintf(buf, sizeof(buf), ":%u=", static_cast<unsigned>(c.dataType));
            sk.append(buf);
            for (uint8_t b : c.bytes) {
                std::snprintf(buf, sizeof(buf), "%02x", b);
                sk.append(buf);
            }
            sk.push_back(';');
        }
        NSString *cacheKey = [NSString stringWithUTF8String:sk.c_str()];
        if (cacheKey) {
            os_unfair_lock_lock(&_hashLock);
            A840MTLFunction *cached = _specFnCache[cacheKey];
            if (cached) {
                os_unfair_lock_unlock(&_hashLock);
                if (error) *error = nil;
                return cached;
            }
            if (_specFnCache.count < 1024u) {
                _specFnCache[cacheKey] = fn;
            }
            os_unfair_lock_unlock(&_hashLock);
        }
        if (error) *error = nil;
    }
    return fn;
}
static inline dispatch_queue_t a840AsyncCompileQueueLib(void)
{
    qos_class_t qos = qos_class_self();
    if (qos == QOS_CLASS_UNSPECIFIED || qos == QOS_CLASS_USER_INTERACTIVE) {
        qos = QOS_CLASS_USER_INITIATED;
    }
    return dispatch_get_global_queue(qos, 0);
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                        constantValues:(MTLFunctionConstantValues *)constantValues
                       pipelineLibrary:(id)pipelineLibrary
                                 error:(NSError **)error
{
    (void)pipelineLibrary;
    return [self newFunctionWithName:name constantValues:constantValues error:error];
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                        constantValues:(MTLFunctionConstantValues *)constantValues
                         functionCache:(id)functionCache
                                 error:(NSError **)error
{
    (void)functionCache;
    return [self newFunctionWithName:name constantValues:constantValues error:error];
}
- (void)newFunctionWithName:(NSString *)name
             constantValues:(MTLFunctionConstantValues *)constantValues
          completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler
{
    if (!completionHandler) return;
    dispatch_async(a840AsyncCompileQueueLib(), ^{
        NSError *err = nil;
        id<MTLFunction> fn = [self newFunctionWithName:name constantValues:constantValues error:&err];
        completionHandler(fn, err);
    });
}
- (NSArray<NSString *> *)externFunctionNames { return _externNames ?: @[]; }
- (id<MTLFunction>)newExternFunctionWithName:(NSString *)name { return [self newFunctionWithName:name]; }
- (NSString *)overrideTriple { return _overrideTriple; }
- (void)setOverrideTriple:(NSString *)triple { _overrideTriple = [triple copy]; }
- (BOOL)shaderValidationEnabled { return _shaderValidationEnabled; }
- (void)setShaderValidationEnabled:(BOOL)enabled { _shaderValidationEnabled = enabled; }
- (NSString *)installName { return nil; }
- (NSUUID *)libraryIdentifier { return nil; }
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor error:(NSError **)error
{
    if (!descriptor || !descriptor.name.length) {
        if (error) *error = a840_metal_error(A840_RT_INVALID_ARG, @"Function descriptor name required");
        return nil;
    }
    NSNumber *kind = _functions[descriptor.name];
    if (!kind) {
        if (error) {
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorFunctionNotFound
                                     userInfo:@{NSLocalizedDescriptionKey:
                                                    [NSString stringWithFormat:@"Function not found: %@", descriptor.name]}];
        }
        return nil;
    }
    NSString *specName = descriptor.specializedName;
    id<MTLFunction> fn = [[A840MTLFunction alloc] initWithLibrary:self
                                                       sourceName:descriptor.name
                                                  specializedName:specName
                                                     functionType:static_cast<MTLFunctionType>(kind.unsignedIntegerValue)
                                                   constantValues:descriptor.constantValues
                                                      specialized:YES
                                                            error:error];
    if (fn && error) *error = nil;
    return fn;
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler
{
    if (!completionHandler) return;
    dispatch_async(a840AsyncCompileQueueLib(), ^{
        NSError *err = nil;
        id<MTLFunction> fn = [self newFunctionWithDescriptor:descriptor error:&err];
        completionHandler(fn, err);
    });
}
A840_SAFE_UNRECOGNIZED_FALLBACK
- (void)doesNotRecognizeSelector:(SEL)selector
{
    a840diag::recordMissingSelector("A840MTLLibrary", sel_getName(selector));
    [super doesNotRecognizeSelector:selector];
}
@end

@interface A840MTLCompiledPlan : NSObject {
@public
    BOOL isCompute;
    BOOL loadedFromDisk;
    BOOL wkTrace115;
    std::vector<uint32_t> cachedIsaWords[2];
    std::vector<uint32_t> cachedConstWords[2];
    std::vector<uint32_t> cachedSdsWords[2];
    __weak A840MTLDevice *ownerDevice;
    A840RtDevice *rtDevice;
    std::string debugLabel;
    A840CompiledStage stages[2];
    A840Ir3StageIoInfo ioInfo[2];
    uint32_t stageCount;
    A840RtBuffer *codeBuffers[2];
    A840RtBuffer *constDataBuffers[2];
    A840RtBuffer *privateBuffers[2];
    A840BindingPlan bindingPlan;
    std::vector<NmbSpirvPushField> pushFields[2];
    uint32_t argTableBytes[2];
    NmbSpirvPushConstantRange pushRanges[2];
    int32_t sampledImageSet;
    int32_t storageImageSet;
    int32_t samplerSet;
    BOOL usesFetchedColor;
    A840RtBuffer *zeroPageBo;
    NSMutableArray<NSValue *> *transientBuffers;
    A840MTLFunction *computeFunction;
    MTLLinkedFunctions *computeLinkedFunctions;
    A840RtComputePipelineDesc computeDesc;
    A840RtGraphicsProgramDesc graphicsDesc;
    NSMutableDictionary<NSString *, A840MTLCompiledPlan *> *computeVariants;
    /* Base compute SPIR-V + specialization metadata for fast in-memory variant compilation
     * on (localSize, imageblockWidth/Height, threadgroupMemoryLengths). */
    std::vector<uint32_t> baseSpirvWords;
    std::string baseEntryPoint;
    std::vector<NmbSpirvBinding> baseBindings;
    std::vector<NmbSpirvSpecConstant> specConstants;
    uint32_t imageblockCellBytes;
    BOOL usesImageblock;
    BOOL usesMultiRegion;
    BOOL activeMultiRegion;
    uint32_t usedTgMask;
    uint32_t activeImageblock[2];
    uint32_t activeTgLengths[32];
    /* Hardware VFD vertex fetch metadata (packed 1:1 with VFD_DEST_CNTL_0..N-1). */
    uint32_t vfdInputCount;
    uint32_t vfdInputAttrLocations[A840_MAX_VERTEX_INPUTS];
    std::vector<NmbSpirvVertexInput> reflectedVertexInputs;
    std::vector<NmbSpirvConstexprSampler> constexprSamplers;
    uint32_t vertexAttributeCount;
    NmbVertexAttribute vertexAttributes[NMB_MAX_VERTEX_ATTRIBUTES];
    uint32_t vertexLayoutCount;
    NmbVertexLayout vertexLayouts[NMB_MAX_VERTEX_LAYOUTS];
}
@end

@implementation A840MTLCompiledPlan
- (instancetype)init
{
    if ((self = [super init])) {
        argTableBytes[0] = 0u;
        argTableBytes[1] = 0u;
        pushRanges[0] = {};
        pushRanges[1] = {};
        sampledImageSet = -1;
        storageImageSet = -1;
        samplerSet = -1;
        usesFetchedColor = NO;
        zeroPageBo = nullptr;
        transientBuffers = [NSMutableArray new];
        computeVariants = [NSMutableDictionary new];
        imageblockCellBytes = 0u;
        usesImageblock = NO;
        usesMultiRegion = NO;
        activeMultiRegion = NO;
        usedTgMask = 0u;
        activeImageblock[0] = 1u;
        activeImageblock[1] = 1u;
        std::memset(activeTgLengths, 0, sizeof(activeTgLengths));
        vfdInputCount = 0u;
        vertexAttributeCount = 0u;
        vertexLayoutCount = 0u;
    }
    return self;
}
- (NSUInteger)imageblockCellBytes
{
    return static_cast<NSUInteger>(imageblockCellBytes);
}
- (void)dealloc
{
    auto releaseAll = ^{
        if (zeroPageBo) a840_rt_buffer_release(zeroPageBo);
        for (NSValue *val in transientBuffers) {
            auto *bo = static_cast<A840RtBuffer *>(val.pointerValue);
            if (bo) a840_rt_buffer_release(bo);
        }
        for (uint32_t i = 0u; i < 2u; ++i) {
            if (codeBuffers[i]) a840_rt_buffer_release(codeBuffers[i]);
            if (constDataBuffers[i]) a840_rt_buffer_release(constDataBuffers[i]);
            if (privateBuffers[i]) a840_rt_buffer_release(privateBuffers[i]);
            if (!loadedFromDisk) a840_compile_stage_free(&stages[i]);
        }
    };
    (void)ownerDevice;
    releaseAll();
}
@end


static void a840AppendCacheBytes(std::vector<uint8_t> &buf, const void *ptr, size_t len);
static void a840AppendCacheStr(std::vector<uint8_t> &buf, const char *str);

static void a840AppendDiskLinked(std::vector<uint8_t> &buf, MTLLinkedFunctions *linked)
{
    NSArray<id<MTLFunction>> *fns = linked ? linked.functions : nil;
    NSArray<id<MTLFunction>> *priv = linked ? linked.privateFunctions : nil;
    const uint32_t n1 = static_cast<uint32_t>(fns.count);
    const uint32_t n2 = static_cast<uint32_t>(priv.count);
    a840AppendCacheBytes(buf, &n1, sizeof(n1));
    for (id<MTLFunction> f in fns) {
        if ([f isKindOfClass:[A840MTLFunction class]]) {
            A840MTLFunction *af = (A840MTLFunction *)f;
            a840AppendCacheBytes(buf, [af bitCodeHash], 32u);
            a840AppendCacheStr(buf, (af.sourceName ?: af.name).UTF8String);
        }
    }
    a840AppendCacheBytes(buf, &n2, sizeof(n2));
    for (id<MTLFunction> f in priv) {
        if ([f isKindOfClass:[A840MTLFunction class]]) {
            A840MTLFunction *af = (A840MTLFunction *)f;
            a840AppendCacheBytes(buf, [af bitCodeHash], 32u);
            a840AppendCacheStr(buf, (af.sourceName ?: af.name).UTF8String);
        }
    }
}

static bool a840SerializePlanToDisk(const std::string &hexKey, A840MTLCompiledPlan *plan)
{
    if (!plan || plan->stageCount == 0u || plan->stageCount > 2u) return false;
    A840BinWriter w;
    w.buf.reserve(4096u);
    w.writeU32(plan->isCompute ? 1u : 0u);
    w.writeU32(plan->stageCount);
    w.writeStr(plan->debugLabel);
    for (uint32_t s = 0u; s < plan->stageCount; ++s) {
        A840CompiledStage pod = plan->stages[s];
        pod.isa_words = nullptr;
        pod.const_data_words = nullptr;
        pod.sds_state_words = nullptr;
        pod.owner = nullptr;
        w.writePod(pod);
        w.writeU32Slice(plan->stages[s].isa_words, plan->stages[s].isa_dwords);
        w.writeU32Slice(plan->stages[s].const_data_words, plan->stages[s].const_data_dwords);
        w.writeU32Slice(plan->stages[s].sds_state_words, plan->stages[s].sds_state_dwords);
        w.writePod(plan->ioInfo[s]);
        w.writeVec(plan->pushFields[s]);
        w.writeU32(plan->argTableBytes[s]);
        w.writePod(plan->pushRanges[s]);
    }
    w.writePod(plan->bindingPlan);
    w.writePod(plan->sampledImageSet);
    w.writePod(plan->storageImageSet);
    w.writePod(plan->samplerSet);
    w.writeU32(plan->usesFetchedColor ? 1u : 0u);
    w.writeU32(plan->vfdInputCount);
    w.writeRaw(plan->vfdInputAttrLocations, sizeof(plan->vfdInputAttrLocations));
    w.writeVec(plan->reflectedVertexInputs);
    w.writeVec(plan->constexprSamplers);
    w.writeU32(plan->vertexAttributeCount);
    w.writeRaw(plan->vertexAttributes, sizeof(plan->vertexAttributes));
    w.writeU32(plan->vertexLayoutCount);
    w.writeRaw(plan->vertexLayouts, sizeof(plan->vertexLayouts));
    if (plan->isCompute) {
        A840RtComputePipelineDesc cpod = plan->computeDesc;
        cpod.stage = nullptr;
        cpod.code_buffer = nullptr;
        cpod.private_buffer = nullptr;
        w.writePod(cpod);
        w.writeVec(plan->baseSpirvWords);
        w.writeStr(plan->baseEntryPoint);
        w.writeVec(plan->baseBindings);
        w.writeVec(plan->specConstants);
        w.writeU32(plan->imageblockCellBytes);
        w.writeU32(plan->usesImageblock ? 1u : 0u);
        w.writeU32(plan->usesMultiRegion ? 1u : 0u);
        w.writeU32(plan->activeMultiRegion ? 1u : 0u);
        w.writeU32(plan->usedTgMask);
        w.writeRaw(plan->activeImageblock, sizeof(plan->activeImageblock));
        w.writeRaw(plan->activeTgLengths, sizeof(plan->activeTgLengths));
    } else {
        A840GraphicsProgramDesc gpod = plan->graphicsDesc.emit_desc;
        gpod.vs.stage = nullptr;
        gpod.fs.stage = nullptr;
        w.writePod(gpod);
    }

    const uint32_t payloadLen = static_cast<uint32_t>(w.buf.size());
    const uint32_t crc = a840Crc32(w.buf.data(), w.buf.size());
    std::vector<uint8_t> fileBytes;
    fileBytes.resize(16u + w.buf.size());
    uint32_t hdr[4] = {kA840DiskCacheMagic, kA840DiskCacheVersion, payloadLen, crc};
    std::memcpy(fileBytes.data(), hdr, sizeof(hdr));
    std::memcpy(fileBytes.data() + 16u, w.buf.data(), w.buf.size());
    a840WriteBytesAtomic(hexKey, fileBytes);
    return true;
}

static A840MTLCompiledPlan *a840LoadPlanFromBytes(const uint8_t *rawData,
                                                  size_t rawLen,
                                                  BOOL expectCompute,
                                                  A840MTLDevice *device)
{
    if (!device || !device.runtime || !rawData || rawLen <= 16u) return nil;
    uint32_t hdr[4] = {};
    std::memcpy(hdr, rawData, sizeof(hdr));
    if (hdr[0] != kA840DiskCacheMagic || hdr[1] != kA840DiskCacheVersion) return nil;
    const size_t payloadLen = rawLen - 16u;
    if (hdr[2] != payloadLen) return nil;
    if (a840Crc32(rawData + 16u, payloadLen) != hdr[3]) return nil;

    A840BinReader r(rawData + 16u, payloadLen);
    uint32_t isCompU = 0u, stCount = 0u;
    if (!r.readU32(isCompU) || !r.readU32(stCount)) return nil;
    if ((isCompU != 0u) != (expectCompute ? true : false)) return nil;
    if (stCount == 0u || stCount > 2u || (expectCompute && stCount != 1u) || (!expectCompute && stCount != 2u)) {
        return nil;
    }

    A840MTLCompiledPlan *plan = [A840MTLCompiledPlan new];
    plan->loadedFromDisk = YES;
    plan->isCompute = expectCompute;
    plan->ownerDevice = device;
    plan->rtDevice = device.runtime;
    plan->stageCount = stCount;
    if (!r.readStr(plan->debugLabel, 1024u)) return nil;

    for (uint32_t s = 0u; s < stCount; ++s) {
        if (!r.readPod(plan->stages[s])) return nil;
        if (!r.readVec(plan->cachedIsaWords[s], 262144u)) return nil;
        if (!r.readVec(plan->cachedConstWords[s], 262144u)) return nil;
        if (!r.readVec(plan->cachedSdsWords[s], 65536u)) return nil;
        if (plan->cachedIsaWords[s].empty() ||
            plan->cachedIsaWords[s].size() != plan->stages[s].isa_dwords ||
            plan->cachedConstWords[s].size() != plan->stages[s].const_data_dwords ||
            plan->cachedSdsWords[s].size() != plan->stages[s].sds_state_dwords) {
            return nil;
        }
        plan->stages[s].isa_words = plan->cachedIsaWords[s].data();
        plan->stages[s].const_data_words = plan->cachedConstWords[s].empty() ? nullptr : plan->cachedConstWords[s].data();
        plan->stages[s].sds_state_words = plan->cachedSdsWords[s].empty() ? nullptr : plan->cachedSdsWords[s].data();
        plan->stages[s].owner = nullptr;
        if (!r.readPod(plan->ioInfo[s])) return nil;
        if (!r.readVec(plan->pushFields[s], 4096u)) return nil;
        if (!r.readU32(plan->argTableBytes[s])) return nil;
        if (!r.readPod(plan->pushRanges[s])) return nil;
    }

    uint32_t fetchedU = 0u;
    if (!r.readPod(plan->bindingPlan) ||
        !r.readPod(plan->sampledImageSet) ||
        !r.readPod(plan->storageImageSet) ||
        !r.readPod(plan->samplerSet) ||
        !r.readU32(fetchedU) ||
        !r.readU32(plan->vfdInputCount) ||
        plan->vfdInputCount > A840_MAX_VERTEX_INPUTS ||
        !r.readRaw(plan->vfdInputAttrLocations, sizeof(plan->vfdInputAttrLocations)) ||
        !r.readVec(plan->reflectedVertexInputs, 256u) ||
        !r.readVec(plan->constexprSamplers, 256u) ||
        !r.readU32(plan->vertexAttributeCount) ||
        plan->vertexAttributeCount > NMB_MAX_VERTEX_ATTRIBUTES ||
        !r.readRaw(plan->vertexAttributes, sizeof(plan->vertexAttributes)) ||
        !r.readU32(plan->vertexLayoutCount) ||
        plan->vertexLayoutCount > NMB_MAX_VERTEX_LAYOUTS ||
        !r.readRaw(plan->vertexLayouts, sizeof(plan->vertexLayouts))) {
        return nil;
    }
    plan->usesFetchedColor = (fetchedU != 0u);

    if (expectCompute) {
        uint32_t uIb = 0u, uMr = 0u, aMr = 0u;
        if (!r.readPod(plan->computeDesc) ||
            !r.readVec(plan->baseSpirvWords, 262144u) ||
            !r.readStr(plan->baseEntryPoint, 1024u) ||
            !r.readVec(plan->baseBindings, 1024u) ||
            !r.readVec(plan->specConstants, 256u) ||
            !r.readU32(plan->imageblockCellBytes) ||
            !r.readU32(uIb) || !r.readU32(uMr) || !r.readU32(aMr) ||
            !r.readU32(plan->usedTgMask) ||
            !r.readRaw(plan->activeImageblock, sizeof(plan->activeImageblock)) ||
            !r.readRaw(plan->activeTgLengths, sizeof(plan->activeTgLengths))) {
            return nil;
        }
        plan->usesImageblock = (uIb != 0u);
        plan->usesMultiRegion = (uMr != 0u);
        plan->activeMultiRegion = (aMr != 0u);
    } else {
        std::memset(&plan->graphicsDesc, 0, sizeof(plan->graphicsDesc));
        if (!r.readPod(plan->graphicsDesc.emit_desc)) return nil;
    }
    if (!r.ok || r.pos != r.len) return nil;

    /* Upload cached ISA / const UBO / private scratch buffers onto this device's runtime. */
    for (uint32_t s = 0u; s < stCount; ++s) {
        plan->codeBuffers[s] = uploadIsaBuffer(device.runtime,
                                               plan->stages[s].isa_words,
                                               plan->stages[s].isa_dwords);
        if (!plan->codeBuffers[s]) return nil;
        if (plan->ioInfo[s].consts_ubo_idx >= 0 &&
            plan->stages[s].const_data_words &&
            plan->stages[s].const_data_dwords > 0u) {
            plan->constDataBuffers[s] = uploadConstDataBuffer(
                device.runtime, plan->stages[s].const_data_words,
                plan->stages[s].const_data_dwords, plan->ioInfo[s].constant_data_size);
            if (!plan->constDataBuffers[s]) return nil;
        }
        if (plan->stages[s].private_mem_bytes > 0u) {
            plan->privateBuffers[s] = allocPrivateScratch(device.runtime, plan->stages[s].private_mem_bytes);
            if (!plan->privateBuffers[s]) return nil;
        }
    }

    if (expectCompute) {
        plan->computeDesc.stage = &plan->stages[0];
        plan->computeDesc.code_buffer = plan->codeBuffers[0];
        plan->computeDesc.code_offset = 0u;
        plan->computeDesc.private_buffer = plan->privateBuffers[0];
        plan->computeDesc.private_offset = 0u;
    } else {
        plan->graphicsDesc.emit_desc.vs.stage = &plan->stages[0];
        plan->graphicsDesc.emit_desc.fs.stage = &plan->stages[1];
        plan->graphicsDesc.vs_code_buffer = plan->codeBuffers[0];
        plan->graphicsDesc.vs_code_offset = 0u;
        plan->graphicsDesc.vs_private_buffer = plan->privateBuffers[0];
        plan->graphicsDesc.vs_private_offset = 0u;
        plan->graphicsDesc.fs_code_buffer = plan->codeBuffers[1];
        plan->graphicsDesc.fs_code_offset = 0u;
        plan->graphicsDesc.fs_private_buffer = plan->privateBuffers[1];
        plan->graphicsDesc.fs_private_offset = 0u;
    }
    return plan;
}

static A840MTLCompiledPlan *a840LoadPlanFromDisk(const std::string &hexKey,
                                                 BOOL expectCompute,
                                                 A840MTLDevice *device,
                                                 bool *outFromSeed = nullptr)
{
    if (outFromSeed) *outFromSeed = false;
    uint8_t rawKey[32] = {};
    if (a840HexToRaw32(hexKey, rawKey)) {
        const A840SeedView *seed = a840GetGlobalSeedView();
        const uint8_t *payload = nullptr;
        size_t payloadLen = 0u;
        if (seed && a840_seed_lookup(seed, A840_SEED_KIND_FULL_PLAN, rawKey, &payload, &payloadLen)) {
            if (A840MTLCompiledPlan *sp = a840LoadPlanFromBytes(payload, payloadLen, expectCompute, device)) {
                if (outFromSeed) *outFromSeed = true;
                return sp;
            }
        }
    }
    std::vector<uint8_t> fileBytes;
    if (!a840ReadCachedBytes(hexKey, fileBytes)) return nil;
    return a840LoadPlanFromBytes(fileBytes.data(), fileBytes.size(), expectCompute, device);
}

static inline uint64_t a840PipeNowUs(void)
{
    struct timespec ts{};
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * UINT64_C(1000000) + static_cast<uint64_t>(ts.tv_nsec) / 1000u;
}

@implementation A840MTLNativePipelineProvider {
    NmbDevice *_translator;
    os_unfair_lock _cacheLock;
    pthread_mutex_t _compileLock;
    BOOL _compileLockInit;
    NSMutableDictionary<NSData *, A840MTLCompiledPlan *> *_renderCache;
    NSMutableDictionary<NSData *, A840MTLCompiledPlan *> *_computeCache;
    std::atomic<uint64_t> _compileCount;
    std::atomic<uint64_t> _compileTotalUs;
    std::atomic<uint64_t> _diskCacheHits;
    std::atomic<uint64_t> _diskCacheMisses;
    std::atomic<uint64_t> _seedHits;
    std::atomic<uint64_t> _stageRamHits;
    std::atomic<uint64_t> _fullPlanSeedHits;
    std::unordered_map<A840SeedKey32, A840CachedStageEntry, A840SeedKey32Hash> _stageIr3Cache;
}

- (instancetype)init
{
    if (!(self = [super init])) return nil;
    _translator = nmb_device_create_a840(0u);
    if (!_translator) return nil;
    pthread_mutexattr_t mattr;
    if (pthread_mutexattr_init(&mattr) == 0) {
        (void)pthread_mutexattr_settype(&mattr, PTHREAD_MUTEX_RECURSIVE);
        if (pthread_mutex_init(&_compileLock, &mattr) == 0) _compileLockInit = YES;
        (void)pthread_mutexattr_destroy(&mattr);
    }
    _cacheLock = OS_UNFAIR_LOCK_INIT;
    _renderCache = [NSMutableDictionary new];
    _computeCache = [NSMutableDictionary new];
    _compileCount.store(0u, std::memory_order_relaxed);
    _compileTotalUs.store(0u, std::memory_order_relaxed);
    _diskCacheHits.store(0u, std::memory_order_relaxed);
    _diskCacheMisses.store(0u, std::memory_order_relaxed);
    _seedHits.store(0u, std::memory_order_relaxed);
    _stageRamHits.store(0u, std::memory_order_relaxed);
    _fullPlanSeedHits.store(0u, std::memory_order_relaxed);
    (void)a840GetGlobalSeedView();
    return self;
}

/* Compile a single SPIR-V stage with 2-tier IR3 caching (under _compileLock):
 *   Tier 0: in-memory per-stage IR3 cache (_stageIr3Cache) -> <0.02 ms
 *   Tier 1: read-only mmapped prewarmed seed pack (NativeAdrenoMetal.ir3seed.bin) -> <0.03 ms
 *   Tier 2: live Mesa ir3 compilation -> stored into _stageIr3Cache for all future variants! */
- (A840CompileStatus)compileStageCached:(const A840CompileTarget *)target
                                  input:(const A840StageInput *)stageIn
                               intoPlan:(A840MTLCompiledPlan *)plan
                             stageIndex:(uint32_t)slot
                                 errBuf:(char *)errBuf
                                 errCap:(size_t)errCap
{
    A840SeedKey32 key{};
    a840_seed_compute_stage_key(target, stageIn, key.bytes);

    auto bindEntry = [&](const A840CachedStageEntry &ent) {
        plan->loadedFromDisk = YES;
        plan->cachedIsaWords[slot] = ent.isaWords;
        plan->cachedConstWords[slot] = ent.constWords;
        plan->cachedSdsWords[slot] = ent.sdsWords;
        plan->stages[slot] = ent.stage;
        plan->stages[slot].isa_words = plan->cachedIsaWords[slot].empty() ? nullptr : plan->cachedIsaWords[slot].data();
        plan->stages[slot].const_data_words = plan->cachedConstWords[slot].empty() ? nullptr : plan->cachedConstWords[slot].data();
        plan->stages[slot].sds_state_words = plan->cachedSdsWords[slot].empty() ? nullptr : plan->cachedSdsWords[slot].data();
        plan->stages[slot].owner = nullptr;
        plan->ioInfo[slot] = ent.io;
    };

    auto it = _stageIr3Cache.find(key);
    if (it != _stageIr3Cache.end()) {
        bindEntry(it->second);
        _stageRamHits.fetch_add(1u, std::memory_order_relaxed);
        return A840_COMPILE_OK;
    }

    const A840SeedView *seed = a840GetGlobalSeedView();
    const uint8_t *payload = nullptr;
    size_t payloadLen = 0u;
    if (seed && a840_seed_lookup(seed, A840_SEED_KIND_STAGE_IR3, key.bytes, &payload, &payloadLen)) {
        A840CachedStageEntry ent{};
        const uint8_t *isaLe = nullptr, *constLe = nullptr, *sdsLe = nullptr;
        if (a840_seed_decode_stage(payload, payloadLen, &ent.stage, &ent.io, &isaLe, &constLe, &sdsLe)) {
            a840CopyLeWords(isaLe, ent.stage.isa_dwords, ent.isaWords);
            a840CopyLeWords(constLe, ent.stage.const_data_dwords, ent.constWords);
            a840CopyLeWords(sdsLe, ent.stage.sds_state_dwords, ent.sdsWords);
            bindEntry(ent);
            if (_stageIr3Cache.size() < 4096u) {
                _stageIr3Cache.emplace(key, std::move(ent));
            }
            _seedHits.fetch_add(1u, std::memory_order_relaxed);
            return A840_COMPILE_OK;
        }
    }

    if (a840IsBackboardProcess()) {
        static std::atomic<uint32_t> sBbSeedMissLog{0u};
        const uint32_t idx = sBbSeedMissLog.fetch_add(1u, std::memory_order_relaxed);
        if (idx < 6u) {
            char msg[160] = {};
            std::snprintf(msg, sizeof(msg), "A840SDMISS #%u st=%u cm=%u sc=%u loc=%ux%ux%u %.48s",
                          idx, stageIn->stage, stageIn->color_rt_mask, stageIn->sample_count,
                          stageIn->local_size[0], stageIn->local_size[1], stageIn->local_size[2],
                          plan ? plan->debugLabel.c_str() : "?");
            a840diag::reportText(msg);
        }
    }
    A840CompiledStage tmpStage{};
    A840Ir3StageIoInfo tmpIo{};
    const auto cst = a840_compile_stage(target, stageIn, &tmpStage, errBuf, errCap);
    if (cst != A840_COMPILE_OK) {
        return cst;
    }
    if (!a840_ir3_get_stage_io_info(&tmpStage, &tmpIo)) {
        a840_compile_stage_free(&tmpStage);
        return A840_COMPILE_IR3_ERROR;
    }
    A840CachedStageEntry ent{};
    ent.stage = tmpStage;
    ent.stage.isa_words = nullptr;
    ent.stage.const_data_words = nullptr;
    ent.stage.sds_state_words = nullptr;
    ent.stage.owner = nullptr;
    ent.io = tmpIo;
    if (tmpStage.isa_words && tmpStage.isa_dwords > 0u) {
        ent.isaWords.assign(tmpStage.isa_words, tmpStage.isa_words + tmpStage.isa_dwords);
    }
    if (tmpStage.const_data_words && tmpStage.const_data_dwords > 0u) {
        ent.constWords.assign(tmpStage.const_data_words, tmpStage.const_data_words + tmpStage.const_data_dwords);
    }
    if (tmpStage.sds_state_words && tmpStage.sds_state_dwords > 0u) {
        ent.sdsWords.assign(tmpStage.sds_state_words, tmpStage.sds_state_words + tmpStage.sds_state_dwords);
    }
    a840_compile_stage_free(&tmpStage);
    bindEntry(ent);
    if (_stageIr3Cache.size() < 4096u) {
        _stageIr3Cache.emplace(key, std::move(ent));
    }
    return A840_COMPILE_OK;
}

- (void)recordCompileDurationUs:(uint64_t)us forDevice:(A840MTLDevice *)device
{
    const uint64_t n = _compileCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
    const uint64_t totUs = _compileTotalUs.fetch_add(us, std::memory_order_relaxed) + us;
    if (device && device.processRole != A840_SYS_ROLE_RENDER_SERVER &&
        (n == 10u || n == 50u || n == 100u || n == 250u)) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840COMP %s n=%llu t=%llums dc=%llu/%llu sd=%llu/%llu",
                 getprogname() ?: "?", (unsigned long long)n, (unsigned long long)(totUs / 1000u),
                 (unsigned long long)_diskCacheHits.load(std::memory_order_relaxed),
                 (unsigned long long)_diskCacheMisses.load(std::memory_order_relaxed),
                 (unsigned long long)_seedHits.load(std::memory_order_relaxed),
                 (unsigned long long)_stageRamHits.load(std::memory_order_relaxed));
        a840diag::reportText(msg);
    }
}

- (void)compileStatsCount:(uint64_t *)count totalUs:(uint64_t *)totalUs
{
    if (count) *count = _compileCount.load(std::memory_order_relaxed);
    if (totalUs) *totalUs = _compileTotalUs.load(std::memory_order_relaxed);
}

- (void)compileStatsCount:(uint64_t *)count
                  totalUs:(uint64_t *)totalUs
                 diskHits:(uint64_t *)diskHits
               diskMisses:(uint64_t *)diskMisses
{
    if (count) *count = _compileCount.load(std::memory_order_relaxed);
    if (totalUs) *totalUs = _compileTotalUs.load(std::memory_order_relaxed);
    if (diskHits) *diskHits = _diskCacheHits.load(std::memory_order_relaxed);
    if (diskMisses) *diskMisses = _diskCacheMisses.load(std::memory_order_relaxed);
}

- (void)compileStatsCount:(uint64_t *)count
                  totalUs:(uint64_t *)totalUs
                 diskHits:(uint64_t *)diskHits
               diskMisses:(uint64_t *)diskMisses
                 seedHits:(uint64_t *)seedHits
             stageRamHits:(uint64_t *)stageRamHits
{
    if (count) *count = _compileCount.load(std::memory_order_relaxed);
    if (totalUs) *totalUs = _compileTotalUs.load(std::memory_order_relaxed);
    if (diskHits) *diskHits = _diskCacheHits.load(std::memory_order_relaxed);
    if (diskMisses) *diskMisses = _diskCacheMisses.load(std::memory_order_relaxed);
    if (seedHits) *seedHits = _seedHits.load(std::memory_order_relaxed);
    if (stageRamHits) *stageRamHits = _stageRamHits.load(std::memory_order_relaxed);
}
- (uint64_t)fullPlanSeedHits
{
    return _fullPlanSeedHits.load(std::memory_order_relaxed);
}
- (BOOL)loadStageFromSeedKey:(const uint8_t[32])stageKey
                    intoPlan:(A840MTLCompiledPlan *)plan
                  stageIndex:(uint32_t)slot
{
    A840SeedKey32 key{};
    std::memcpy(key.bytes, stageKey, 32u);
    auto bindEntry = [&](const A840CachedStageEntry &ent) {
        plan->loadedFromDisk = YES;
        plan->cachedIsaWords[slot] = ent.isaWords;
        plan->cachedConstWords[slot] = ent.constWords;
        plan->cachedSdsWords[slot] = ent.sdsWords;
        plan->stages[slot] = ent.stage;
        plan->stages[slot].isa_words = plan->cachedIsaWords[slot].empty() ? nullptr : plan->cachedIsaWords[slot].data();
        plan->stages[slot].const_data_words = plan->cachedConstWords[slot].empty() ? nullptr : plan->cachedConstWords[slot].data();
        plan->stages[slot].sds_state_words = plan->cachedSdsWords[slot].empty() ? nullptr : plan->cachedSdsWords[slot].data();
        plan->stages[slot].owner = nullptr;
        plan->ioInfo[slot] = ent.io;
    };
    auto it = _stageIr3Cache.find(key);
    if (it != _stageIr3Cache.end()) {
        bindEntry(it->second);
        _stageRamHits.fetch_add(1u, std::memory_order_relaxed);
        return YES;
    }
    const A840SeedView *seed = a840GetGlobalSeedView();
    const uint8_t *payload = nullptr;
    size_t payloadLen = 0u;
    if (seed && a840_seed_lookup(seed, A840_SEED_KIND_STAGE_IR3, key.bytes, &payload, &payloadLen)) {
        A840CachedStageEntry ent{};
        const uint8_t *isaLe = nullptr, *constLe = nullptr, *sdsLe = nullptr;
        if (a840_seed_decode_stage(payload, payloadLen, &ent.stage, &ent.io, &isaLe, &constLe, &sdsLe)) {
            a840CopyLeWords(isaLe, ent.stage.isa_dwords, ent.isaWords);
            a840CopyLeWords(constLe, ent.stage.const_data_dwords, ent.constWords);
            a840CopyLeWords(sdsLe, ent.stage.sds_state_dwords, ent.sdsWords);
            bindEntry(ent);
            if (_stageIr3Cache.size() < 4096u) {
                _stageIr3Cache.emplace(key, std::move(ent));
            }
            _seedHits.fetch_add(1u, std::memory_order_relaxed);
            return YES;
        }
    }
    return NO;
}

- (BOOL)planUsesUavWrite:(id)planObj
{
    if (![planObj isKindOfClass:[A840MTLCompiledPlan class]]) return NO;
    auto *plan = static_cast<A840MTLCompiledPlan *>(planObj);
    return (plan->ioInfo[0].bindless_uav != 0u ||
            (plan->stageCount > 1u && plan->ioInfo[1].bindless_uav != 0u)) ? YES : NO;
}

- (void)invalidateCachesForDevice:(A840MTLDevice *)device
{
    A840RtDevice *rtDev = device ? device.runtime : nullptr;
    if (_compileLockInit) (void)pthread_mutex_lock(&_compileLock);
    os_unfair_lock_lock(&_cacheLock);
    if (!rtDev) {
        [_renderCache removeAllObjects];
        [_computeCache removeAllObjects];
    } else {
        NSMutableArray<NSData *> *dropR = [NSMutableArray new];
        for (NSData *k in _renderCache) {
            A840MTLCompiledPlan *p = _renderCache[k];
            if (!p || p->rtDevice == rtDev) [dropR addObject:k];
        }
        [_renderCache removeObjectsForKeys:dropR];
        NSMutableArray<NSData *> *dropC = [NSMutableArray new];
        for (NSData *k in _computeCache) {
            A840MTLCompiledPlan *p = _computeCache[k];
            if (!p || p->rtDevice == rtDev) [dropC addObject:k];
        }
        [_computeCache removeObjectsForKeys:dropC];
    }
    os_unfair_lock_unlock(&_cacheLock);
    if (_compileLockInit) (void)pthread_mutex_unlock(&_compileLock);
}

- (void)dealloc
{
    [_renderCache removeAllObjects];
    [_computeCache removeAllObjects];
    if (_compileLockInit) {
        (void)pthread_mutex_destroy(&_compileLock);
        _compileLockInit = NO;
    }
    if (_translator) nmb_device_destroy(_translator);
}

static void a840AppendCacheBytes(std::vector<uint8_t> &buf, const void *ptr, size_t len)
{
    const auto *p = static_cast<const uint8_t *>(ptr);
    buf.insert(buf.end(), p, p + len);
}

static void a840AppendCacheStr(std::vector<uint8_t> &buf, const char *str)
{
    const uint32_t len = str ? static_cast<uint32_t>(std::strlen(str)) : 0u;
    a840AppendCacheBytes(buf, &len, sizeof(len));
    if (len) a840AppendCacheBytes(buf, str, len);
}

static void a840AppendCacheConsts(std::vector<uint8_t> &buf, const std::vector<NmbFunctionConstant> &consts)
{
    const uint32_t n = static_cast<uint32_t>(consts.size());
    a840AppendCacheBytes(buf, &n, sizeof(n));
    for (const auto &c : consts) {
        const uint32_t len32 = static_cast<uint32_t>(c.length);
        a840AppendCacheBytes(buf, &c.index, sizeof(c.index));
        a840AppendCacheBytes(buf, &c.mtl_data_type, sizeof(c.mtl_data_type));
        a840AppendCacheStr(buf, c.name);
        a840AppendCacheBytes(buf, &len32, sizeof(len32));
        if (c.bytes && len32) a840AppendCacheBytes(buf, c.bytes, len32);
    }
}

static void a840AppendCanonConsts(std::vector<uint8_t> &buf, const std::vector<NmbFunctionConstant> &consts)
{
    struct Item {
        uint32_t index;
        uint32_t mtl_data_type;
        std::string name;
        std::vector<uint8_t> bytes;
    };
    std::vector<Item> nz;
    nz.reserve(consts.size());
    for (const auto &c : consts) {
        bool anyNz = false;
        if (c.bytes && c.length > 0u) {
            const auto *p = static_cast<const uint8_t *>(c.bytes);
            for (size_t b = 0u; b < c.length; ++b) {
                if (p[b] != 0u) { anyNz = true; break; }
            }
        }
        if (!anyNz) continue;
        Item it{};
        it.index = c.name ? 0u : c.index;
        it.mtl_data_type = c.mtl_data_type;
        if (c.name) it.name = c.name;
        const auto *p = static_cast<const uint8_t *>(c.bytes);
        it.bytes.assign(p, p + c.length);
        nz.push_back(std::move(it));
    }
    std::sort(nz.begin(), nz.end(), [](const Item &a, const Item &b) {
        if (a.name != b.name) return a.name < b.name;
        if (a.index != b.index) return a.index < b.index;
        return a.mtl_data_type < b.mtl_data_type;
    });
    const uint32_t n = static_cast<uint32_t>(nz.size());
    a840AppendCacheBytes(buf, &n, sizeof(n));
    for (const auto &it : nz) {
        const uint32_t len32 = static_cast<uint32_t>(it.bytes.size());
        a840AppendCacheBytes(buf, &it.index, sizeof(it.index));
        a840AppendCacheBytes(buf, &it.mtl_data_type, sizeof(it.mtl_data_type));
        a840AppendCacheStr(buf, it.name.empty() ? nullptr : it.name.c_str());
        a840AppendCacheBytes(buf, &len32, sizeof(len32));
        if (len32) a840AppendCacheBytes(buf, it.bytes.data(), len32);
    }
}

static void a840ComputeCanonRpSeedKey(const void *vsBitHash, const char *vsName,
                                      BOOL hasFs, const void *fsBitHash, const char *fsName,
                                      const NmbRenderPipelineDescV3 &rdescV3,
                                      const std::vector<NmbFunctionConstant> &vsConsts,
                                      const std::vector<NmbFunctionConstant> &fsConsts,
                                      uint8_t outKey[32])
{
    std::vector<uint8_t> k;
    k.reserve(384u);
    a840AppendCacheStr(k, "A840PC02-RP-CANON");
    a840AppendCacheBytes(k, vsBitHash, 32u);
    a840AppendCacheStr(k, vsName);
    const uint8_t hf = hasFs ? 1u : 0u;
    a840AppendCacheBytes(k, &hf, sizeof(hf));
    if (hasFs && fsBitHash) {
        a840AppendCacheBytes(k, fsBitHash, 32u);
        a840AppendCacheStr(k, fsName);
    }
    const uint32_t sc = rdescV3.base.sample_count;
    const uint32_t df = rdescV3.base.depth_mtl_format;
    const uint32_t sf = rdescV3.base.stencil_mtl_format;
    a840AppendCacheBytes(k, &sc, sizeof(sc));
    a840AppendCacheBytes(k, &df, sizeof(df));
    a840AppendCacheBytes(k, &sf, sizeof(sf));
    uint8_t blendMask = 0u;
    for (uint32_t i = 0u; i < 8u; ++i) {
        const uint32_t pf = rdescV3.color_states[i].pixel_format;
        a840AppendCacheBytes(k, &pf, sizeof(pf));
        if (rdescV3.color_states[i].blending_enabled) blendMask |= static_cast<uint8_t>(1u << i);
    }
    a840AppendCacheBytes(k, &blendMask, sizeof(blendMask));
    const uint32_t vaN = rdescV3.base.vertex_attribute_count;
    const uint32_t vlN = rdescV3.base.vertex_layout_count;
    a840AppendCacheBytes(k, &vaN, sizeof(vaN));
    if (vaN > 0u) a840AppendCacheBytes(k, rdescV3.base.vertex_attributes, vaN * sizeof(NmbVertexAttribute));
    a840AppendCacheBytes(k, &vlN, sizeof(vlN));
    if (vlN > 0u) a840AppendCacheBytes(k, rdescV3.base.vertex_layouts, vlN * sizeof(NmbVertexLayout));
    a840AppendCacheBytes(k, &rdescV3.vs_specialized, sizeof(rdescV3.vs_specialized));
    a840AppendCacheBytes(k, &rdescV3.fs_specialized, sizeof(rdescV3.fs_specialized));
    a840AppendCanonConsts(k, vsConsts);
    a840AppendCanonConsts(k, fsConsts);
    CC_SHA256(k.data(), static_cast<CC_LONG>(k.size()), outKey);
}

- (id<MTLLibrary>)defaultLibraryForDevice:(A840MTLDevice *)device
{
    const char *envPath = std::getenv("A840_DEFAULT_METALLIB");
    NSURL *url = nil;
    if (envPath && envPath[0]) {
        url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:envPath]];
    } else {
        url = [[NSBundle mainBundle] URLForResource:@"default" withExtension:@"metallib"];
    }
    if (!url) return nil;
    return [self libraryWithURL:url forDevice:device error:nil];
}

- (id<MTLLibrary>)libraryWithURL:(NSURL *)url forDevice:(A840MTLDevice *)device error:(NSError **)error
{
    if (!url) {
        if (error) *error = a840_metal_error(A840_RT_INVALID_ARG, @"Library URL is required");
        return nil;
    }
    NSData *data = [NSData dataWithContentsOfURL:url options:0 error:error];
    if (!data) return nil;
    return [[A840MTLLibrary alloc] initWithDevice:device data:data error:error];
}

- (BOOL)captureIdentityReflection:(const NmbSpirvResult *)spv
                         intoPlan:(A840MTLCompiledPlan *)plan
                       stageCount:(uint32_t)stageCount
{
    if (!spv || !plan || stageCount == 0u || stageCount > 2u) return NO;
    bool needsZeroPage = false;
    plan->usesFetchedColor = NO;
    for (uint32_t s = 0u; s < 2u; ++s) {
        plan->pushFields[s].clear();
        plan->argTableBytes[s] = 0u;
        plan->pushRanges[s] = {};
    }
    for (uint32_t s = 0u; s < stageCount; ++s) {
        plan->argTableBytes[s] = nmb_spirv_arg_table_bytes(spv, s);
        nmb_spirv_push_constant_range(spv, s, &plan->pushRanges[s]);
        const size_t pfCount = nmb_spirv_push_field_count(spv, s);
        plan->pushFields[s].reserve(pfCount);
        for (size_t i = 0u; i < pfCount; ++i) {
            NmbSpirvPushField pf{};
            if (nmb_spirv_push_field(spv, s, i, &pf)) {
                if (pf.kind == NMB_PUSH_ZERO_ADDRESS ||
                    pf.kind == NMB_PUSH_BUFFER_ADDRESS ||
                    pf.kind == NMB_PUSH_ARGUMENT_TABLE_ADDRESS ||
                    pf.kind == NMB_PUSH_BUFFER_BOUNDS) {
                    needsZeroPage = true;
                }
                if (pf.kind == NMB_PUSH_FETCHED_COLOR) {
                    plan->usesFetchedColor = YES;
                }
                plan->pushFields[s].push_back(pf);
            }
        }
    }
    const size_t bCount = nmb_spirv_binding_count(spv);
    for (size_t i = 0u; i < bCount; ++i) {
        NmbSpirvBinding b{};
        if (!nmb_spirv_binding(spv, i, &b)) continue;
        if (b.descriptor_set >= ADRENO_COMPILE_MAX_BIND_SETS) continue;
        if (b.binding == 0u && b.descriptor_type == kDescTypeSampledImage && b.texture_index == UINT32_MAX) {
            plan->sampledImageSet = static_cast<int32_t>(b.descriptor_set);
        } else if (b.binding == 0u && b.descriptor_type == kDescTypeStorageImage && b.texture_index == UINT32_MAX) {
            plan->storageImageSet = static_cast<int32_t>(b.descriptor_set);
        } else if (b.binding == 0u && b.descriptor_type == kDescTypeSampler && b.sampler_index == UINT32_MAX) {
            plan->samplerSet = static_cast<int32_t>(b.descriptor_set);
        }
    }
    plan->reflectedVertexInputs.clear();
    const size_t viCount = nmb_spirv_vertex_input_count(spv);
    plan->reflectedVertexInputs.reserve(viCount);
    for (size_t i = 0u; i < viCount; ++i) {
        NmbSpirvVertexInput vi{};
        if (nmb_spirv_vertex_input(spv, i, &vi)) plan->reflectedVertexInputs.push_back(vi);
    }
    plan->constexprSamplers.clear();
    const size_t csSampCount = nmb_spirv_constexpr_sampler_count(spv);
    plan->constexprSamplers.reserve(csSampCount);
    for (size_t i = 0u; i < csSampCount; ++i) {
        NmbSpirvConstexprSampler cs{};
        if (nmb_spirv_constexpr_sampler(spv, i, &cs)) plan->constexprSamplers.push_back(cs);
    }
    if (needsZeroPage && (!plan->rtDevice || plan->rtDevice->zero_page_va == 0u) && !plan->zeroPageBo) {
        plan->zeroPageBo = allocZeroPageBuffer(plan->rtDevice);
        if (!plan->zeroPageBo) return NO;
    }
    return YES;
}

- (BOOL)planUsesIdentityPush:(A840MTLCompiledPlan *)plan
{
    return plan && (!plan->pushFields[0].empty() || !plan->pushFields[1].empty());
}

- (BOOL)planUsesFetchedColor:(id)planObj
{
    if (![planObj isKindOfClass:[A840MTLCompiledPlan class]]) return NO;
    return static_cast<A840MTLCompiledPlan *>(planObj)->usesFetchedColor;
}

- (BOOL)buildIdentityBindStateForPlan:(A840MTLCompiledPlan *)plan
                        renderEncoder:(A840RtRenderEncoder *)renderEnc
                       computeEncoder:(A840RtComputeEncoder *)computeEnc
                        stageBindings:(A840MTLBindings *const *)stageBindings
                           stageCount:(uint32_t)stageCount
                         colorTargets:(id<MTLTexture> const __unsafe_unretained *)colorTargets
                   colorTargetNatives:(A840RtTexture * const *)colorTargetNatives
                     colorTargetCount:(uint32_t)colorTargetCount
                             gridSize:(MTLSize)grid
                      threadgroupSize:(MTLSize)local
                           nonuniform:(BOOL)nonuniform
                               outRes:(A840IdentityBindState *)outRes
{
    if (!plan || !outRes || stageCount == 0u || stageCount > 2u) return NO;
    *outRes = A840IdentityBindState{};

    /* 1. Assign 1-based global bindless slots (slot 0 is reserved null/zeroed) using zero-alloc stack arrays. */
    constexpr uint32_t kMaxUniqueTex = 144u;
    constexpr uint32_t kMaxUniqueSamp = 32u;
    constexpr uint32_t kMaxLevelRuns = 32u;
    __unsafe_unretained A840MTLTexture *uniqueTextures[kMaxUniqueTex];
    A840RtTexture *uniqueTexNatives[kMaxUniqueTex];
    uint32_t uniqueTexCount = 0u;
    __unsafe_unretained A840MTLSamplerState *uniqueSamplers[kMaxUniqueSamp];
    uint32_t uniqueSampCount = 0u;
    uint16_t texSlotMap[2][A840_BIND_MAX_TEXTURES] = {};
    uint16_t sampSlotMap[2][A840_BIND_MAX_SAMPLERS] = {};
    uint16_t levelRunBaseMap[2][A840_BIND_MAX_TEXTURES] = {};
    uint32_t fetchedColorSlots[A840_MAX_COLOR_TARGETS] = {};
    const uint32_t constexprSamplerSlots = plan->constexprSamplers.empty()
                                               ? 1u
                                               : static_cast<uint32_t>(plan->constexprSamplers.size());

    auto addTexSlot = [&](uint32_t s, uint32_t metalIdx, id<MTLTexture> rawTex) {
        if (![rawTex isKindOfClass:[A840MTLTexture class]]) return;
        auto *tex = static_cast<A840MTLTexture *>(rawTex);
        A840RtTexture *rt = tex.native;
        if (!rt) return;
        uint32_t slotIdx = 0u;
        for (uint32_t i = 0u; i < uniqueTexCount; ++i) {
            if (uniqueTextures[i] == tex && uniqueTexNatives[i] == rt) {
                slotIdx = i + 1u;
                break;
            }
        }
        if (slotIdx == 0u) {
            if (uniqueTexCount >= kMaxUniqueTex) return;
            uniqueTextures[uniqueTexCount] = tex;
            uniqueTexNatives[uniqueTexCount] = rt;
            slotIdx = ++uniqueTexCount;
        }
        texSlotMap[s][metalIdx] = static_cast<uint16_t>(slotIdx);
    };

    for (uint32_t s = 0u; s < stageCount; ++s) {
        A840MTLBindings *b = stageBindings[s];
        if (!b) continue;
        uint64_t lo = b->_texMaskLo;
        while (lo) {
            const uint32_t idx = static_cast<uint32_t>(__builtin_ctzll(lo));
            lo &= lo - 1u;
            addTexSlot(s, idx, b->_texs[idx]);
        }
        uint64_t hi = b->_texMaskHi;
        while (hi) {
            const uint32_t idx = 64u + static_cast<uint32_t>(__builtin_ctzll(hi));
            hi &= hi - 1u;
            addTexSlot(s, idx, b->_texs[idx]);
        }
        uint32_t sm = b->_sampMask;
        while (sm) {
            const uint32_t idx = static_cast<uint32_t>(__builtin_ctz(sm));
            sm &= sm - 1u;
            id<MTLSamplerState> rawSamp = b->_samps[idx];
            if (![rawSamp isKindOfClass:[A840MTLSamplerState class]]) continue;
            auto *samp = static_cast<A840MTLSamplerState *>(rawSamp);
            if (!samp.descriptorWords) continue;
            uint32_t slotIdx = 0u;
            for (uint32_t i = 0u; i < uniqueSampCount; ++i) {
                if (uniqueSamplers[i] == samp) {
                    slotIdx = constexprSamplerSlots + i;
                    break;
                }
            }
            if (slotIdx == 0u) {
                if (uniqueSampCount >= kMaxUniqueSamp) continue;
                uniqueSamplers[uniqueSampCount] = samp;
                slotIdx = constexprSamplerSlots + uniqueSampCount;
                uniqueSampCount++;
            }
            sampSlotMap[s][idx] = static_cast<uint16_t>(slotIdx);
        }
    }

    int8_t uniqueTexGmemColorSlot[kMaxUniqueTex];
    std::memset(uniqueTexGmemColorSlot, -1, sizeof(uniqueTexGmemColorSlot));
    const bool gmemActive = (renderEnc != nullptr) && a840_rt_render_is_gmem(renderEnc);
    if (gmemActive && plan->usesFetchedColor) {
        a840_rt_render_note_gmem_fbfetch(renderEnc);
    }
    if (colorTargets && colorTargetCount > 0u) {
        const uint32_t lim = colorTargetCount > A840_MAX_COLOR_TARGETS ? A840_MAX_COLOR_TARGETS : colorTargetCount;
        for (uint32_t c = 0u; c < lim; ++c) {
            id<MTLTexture> rawTex = colorTargets[c];
            if (![rawTex isKindOfClass:[A840MTLTexture class]]) continue;
            auto *tex = static_cast<A840MTLTexture *>(rawTex);
            A840RtTexture *targetRt = (colorTargetNatives && colorTargetNatives[c]) ? colorTargetNatives[c] : tex.native;
            if (!targetRt) continue;
            uint32_t slotIdx = 0u;
            uint32_t gOffCheck = 0u, gPitchCheck = 0u;
            const bool useGmemTile62 = gmemActive &&
                a840_rt_render_get_gmem_color_slice(renderEnc, c, &gOffCheck, &gPitchCheck);
            if (!useGmemTile62) {
                for (uint32_t i = 0u; i < uniqueTexCount; ++i) {
                    if (uniqueTextures[i] == tex && uniqueTexNatives[i] == targetRt &&
                        uniqueTexGmemColorSlot[i] < 0) {
                        slotIdx = i + 1u;
                        break;
                    }
                }
            }
            if (slotIdx == 0u && uniqueTexCount < kMaxUniqueTex) {
                uniqueTextures[uniqueTexCount] = tex;
                uniqueTexNatives[uniqueTexCount] = targetRt;
                if (useGmemTile62) {
                    uniqueTexGmemColorSlot[uniqueTexCount] = static_cast<int8_t>(c);
                }
                slotIdx = ++uniqueTexCount;
            }
            fetchedColorSlots[c] = slotIdx;
        }
    }

    struct StorageLevelRun {
        A840RtTexture *rtTex;
        uint32_t baseSlot;
        uint32_t levelCount;
    };
    StorageLevelRun levelRuns[kMaxLevelRuns];
    uint32_t levelRunCount = 0u;
    uint32_t storageSlotCount = 1u + uniqueTexCount;
    if (plan->storageImageSet >= 0) {
        for (uint32_t s = 0u; s < stageCount; ++s) {
            for (const NmbSpirvPushField &pf : plan->pushFields[s]) {
                if (pf.kind != NMB_PUSH_TEXTURE_LEVEL_BASE || pf.metal_slot >= A840_BIND_MAX_TEXTURES) continue;
                if (levelRunBaseMap[s][pf.metal_slot] != 0u) continue;
                const uint32_t slotNum = texSlotMap[s][pf.metal_slot];
                if (slotNum == 0u) continue;
                A840RtTexture *rtTex = uniqueTexNatives[slotNum - 1u];
                if (!rtTex || rtTex->mip_levels <= 1u) {
                    levelRunBaseMap[s][pf.metal_slot] = static_cast<uint16_t>(slotNum);
                    continue;
                }
                uint32_t existingBase = 0u;
                for (uint32_t r = 0u; r < levelRunCount; ++r) {
                    if (levelRuns[r].rtTex == rtTex) { existingBase = levelRuns[r].baseSlot; break; }
                }
                if (existingBase != 0u) {
                    levelRunBaseMap[s][pf.metal_slot] = static_cast<uint16_t>(existingBase);
                } else if (levelRunCount < kMaxLevelRuns) {
                    const uint32_t base = storageSlotCount;
                    storageSlotCount += rtTex->mip_levels;
                    levelRuns[levelRunCount++] = StorageLevelRun{rtTex, base, rtTex->mip_levels};
                    levelRunBaseMap[s][pf.metal_slot] = static_cast<uint16_t>(base);
                }
            }
        }
    }

    /* 2. Lay out single 64B-aligned transient BO: bindless sets + inline setBytes + arg tables. */
    size_t cursor = 0u;
    if (plan->sampledImageSet >= 0) {
        const size_t setIdx = static_cast<size_t>(plan->sampledImageSet);
        outRes->setOffsets[setIdx] = cursor;
        outRes->setActive[setIdx] = true;
        if (static_cast<uint32_t>(setIdx + 1u) > outRes->activeSetCount) {
            outRes->activeSetCount = static_cast<uint32_t>(setIdx + 1u);
        }
        cursor += static_cast<size_t>(1u + uniqueTexCount) * kIdentityBindlessSlotBytes;
    }
    if (plan->storageImageSet >= 0) {
        const size_t setIdx = static_cast<size_t>(plan->storageImageSet);
        outRes->setOffsets[setIdx] = cursor;
        outRes->setActive[setIdx] = true;
        if (static_cast<uint32_t>(setIdx + 1u) > outRes->activeSetCount) {
            outRes->activeSetCount = static_cast<uint32_t>(setIdx + 1u);
        }
        cursor += static_cast<size_t>(storageSlotCount) * kIdentityBindlessSlotBytes;
    }
    if (plan->samplerSet >= 0) {
        const size_t setIdx = static_cast<size_t>(plan->samplerSet);
        outRes->setOffsets[setIdx] = cursor;
        outRes->setActive[setIdx] = true;
        if (static_cast<uint32_t>(setIdx + 1u) > outRes->activeSetCount) {
            outRes->activeSetCount = static_cast<uint32_t>(setIdx + 1u);
        }
        cursor += static_cast<size_t>(constexprSamplerSlots + uniqueSampCount) * kIdentityBindlessSlotBytes;
    }

    const size_t inlineStart = cursor;
    size_t inlineSlabBytes = 0u;
    for (uint32_t s = 0u; s < stageCount; ++s) {
        A840MTLBindings *b = stageBindings[s];
        if (!b) continue;
        uint32_t im = b->_inlineMask;
        while (im) {
            const uint32_t idx = static_cast<uint32_t>(__builtin_ctz(im));
            im &= im - 1u;
            if (b->_inlineLens[idx] > 0u) inlineSlabBytes += alignUp(b->_inlineLens[idx], 64u);
        }
    }
    cursor += inlineSlabBytes;

    size_t argTableOff[2] = {0u, 0u};
    for (uint32_t s = 0u; s < stageCount; ++s) {
        if (plan->argTableBytes[s] > 0u) {
            argTableOff[s] = cursor;
            cursor += alignUp(plan->argTableBytes[s], 64u);
        }
    }

    const size_t totalBytes = alignUp(cursor ? cursor : 64u, 64u);
    A840RtBuffer *bo = nullptr;
    uint64_t boOff = 0u;
    void *rawCpu = nullptr;
    uint64_t baseVa = 0u;
    const A840RtStatus allocSt = renderEnc
        ? a840_rt_render_alloc_transient(renderEnc, totalBytes, 64u, &bo, &boOff, &rawCpu, &baseVa)
        : a840_rt_compute_alloc_transient(computeEnc, totalBytes, 64u, &bo, &boOff, &rawCpu, &baseVa);
    if (allocSt != A840_RT_OK || !bo || !rawCpu) {
        return NO;
    }
    auto *baseCpu = static_cast<uint8_t *>(rawCpu);
    std::memset(baseCpu, 0, totalBytes);
    outRes->descBo = bo;
    outRes->descOffset = boOff;

    /* 3. Write 64B A8XX hardware descriptors into bindless sets and retain referenced textures.
     * Wave 41: populate slot 0 (used whenever a texture slot is nil/unbound, e.g. WebGL) with a
     * valid 1x1 linear descriptor backed by zero_page_va so A8XX TP never faults at FAR=0x0! */
    {
        const uint64_t slot0ZeroVa = (plan->rtDevice && plan->rtDevice->zero_page_va != 0u)
                                         ? plan->rtDevice->zero_page_va
                                         : (plan->zeroPageBo ? plan->zeroPageBo->gpu_va : baseVa);
        uint32_t dummyWords[A840_TEX_CONST_DWORDS];
        a840EncodeDummyTexDescriptor(plan->rtDevice, slot0ZeroVa, dummyWords);
        if (plan->sampledImageSet >= 0) {
            const size_t setIdx = static_cast<size_t>(plan->sampledImageSet);
            if (outRes->setActive[setIdx]) {
                std::memcpy(baseCpu + outRes->setOffsets[setIdx], dummyWords, sizeof(dummyWords));
            }
        }
        if (plan->storageImageSet >= 0) {
            const size_t setIdx = static_cast<size_t>(plan->storageImageSet);
            if (outRes->setActive[setIdx]) {
                std::memcpy(baseCpu + outRes->setOffsets[setIdx], dummyWords, sizeof(dummyWords));
            }
        }
    }
    for (uint32_t i = 0u; i < uniqueTexCount; ++i) {
        const size_t slotOff = static_cast<size_t>(i + 1u) * kIdentityBindlessSlotBytes;
        A840RtTexture *rtTex = uniqueTexNatives[i];
        if (renderEnc) (void)a840_rt_render_retain_texture(renderEnc, rtTex);
        else if (computeEnc) (void)a840_rt_compute_retain_texture(computeEnc, rtTex);
        if (plan->sampledImageSet >= 0) {
            const size_t setIdx = static_cast<size_t>(plan->sampledImageSet);
            if (outRes->setActive[setIdx]) {
                uint32_t sampWords[A840_TEX_CONST_DWORDS];
                std::memcpy(sampWords, rtTex->tex_const, sizeof(sampWords));
                if (uniqueTexGmemColorSlot[i] >= 0 && renderEnc) {
                    uint32_t gOff = 0u, gPitch = 0u;
                    if (a840_rt_render_get_gmem_color_slice(
                            renderEnc, static_cast<uint32_t>(uniqueTexGmemColorSlot[i]), &gOff, &gPitch)) {
                        /* Mesa 85fda3b36405 tu_cmd_buffer.cc:2905-2950 (CHIP == A8XX):
                         * Patch input/FetchedColor descriptor to on-chip GMEM TILE6_2, WZYX swap,
                         * raw GMEM offset (BASE_HI=0 on A8XX), pitch*8, MIN_LINE_OFFSET=0, UBWC=0. */
                        sampWords[0] = gOff;
                        sampWords[1] = (A840_TEX_2D << A840_TEX_1_TYPE_SHIFT) |
                                       (1u << A840_TEX_1_DEPTH_SHIFT);
                        sampWords[3] = (sampWords[3] & ~(UINT32_C(3) << A840_TEX_3_SWAP_SHIFT)) |
                                       (A840_WZYX << A840_TEX_3_SWAP_SHIFT);
                        sampWords[4] = (sampWords[4] & A840_TEX_4_SRGB) | UINT32_C(2) /* TILE6_2 */;
                        sampWords[5] = 0u;
                        sampWords[6] = gPitch * 8u;
                        sampWords[7] = 0u;
                        sampWords[8] = 0u;
                    } else {
                        (void)a840GuardTexDescriptor(plan->rtDevice, plan->debugLabel.c_str(), i + 1u, sampWords);
                    }
                } else {
                    (void)a840GuardTexDescriptor(plan->rtDevice, plan->debugLabel.c_str(), i + 1u, sampWords);
                }
                std::memcpy(baseCpu + outRes->setOffsets[setIdx] + slotOff, sampWords, sizeof(sampWords));
            }
        }
        if (plan->storageImageSet >= 0) {
            const size_t setIdx = static_cast<size_t>(plan->storageImageSet);
            if (outRes->setActive[setIdx]) {
                uint32_t storWords[A840_TEX_CONST_DWORDS];
                if (a840_rt_texture_encode_storage_level(rtTex, 0u, storWords) != A840_RT_OK) {
                    std::memcpy(storWords, rtTex->tex_const, sizeof(storWords));
                }
                (void)a840GuardTexDescriptor(plan->rtDevice, plan->debugLabel.c_str(), i + 1u, storWords);
                std::memcpy(baseCpu + outRes->setOffsets[setIdx] + slotOff, storWords, sizeof(storWords));
            }
        }
    }
    if (plan->storageImageSet >= 0 && levelRunCount > 0u) {
        const size_t setIdx = static_cast<size_t>(plan->storageImageSet);
        if (outRes->setActive[setIdx]) {
            for (uint32_t r = 0u; r < levelRunCount; ++r) {
                for (uint32_t lvl = 0u; lvl < levelRuns[r].levelCount; ++lvl) {
                    uint32_t lvlWords[A840_TEX_CONST_DWORDS];
                    if (a840_rt_texture_encode_storage_level(levelRuns[r].rtTex, lvl, lvlWords) == A840_RT_OK) {
                        (void)a840GuardTexDescriptor(plan->rtDevice, plan->debugLabel.c_str(),
                                                     levelRuns[r].baseSlot + lvl, lvlWords);
                        const size_t lvlOff = static_cast<size_t>(levelRuns[r].baseSlot + lvl) * kIdentityBindlessSlotBytes;
                        std::memcpy(baseCpu + outRes->setOffsets[setIdx] + lvlOff, lvlWords, sizeof(lvlWords));
                    }
                }
            }
        }
    }
    if (plan->samplerSet >= 0) {
        const size_t setIdx = static_cast<size_t>(plan->samplerSet);
        if (outRes->setActive[setIdx]) {
            uint8_t *sampBase = baseCpu + outRes->setOffsets[setIdx];
            if (plan->constexprSamplers.empty()) {
                uint32_t defaultSamp[A840_SAMP_CONST_DWORDS] = {};
                encodeDefaultConstexprSampler(defaultSamp);
                std::memcpy(sampBase, defaultSamp, A840_SAMP_CONST_DWORDS * sizeof(uint32_t));
            } else {
                for (size_t ci = 0u; ci < plan->constexprSamplers.size(); ++ci) {
                    uint32_t csWords[A840_SAMP_CONST_DWORDS] = {};
                    encodeReflectedConstexprSampler(plan->constexprSamplers[ci], csWords);
                    std::memcpy(sampBase + ci * kIdentityBindlessSlotBytes,
                                csWords, A840_SAMP_CONST_DWORDS * sizeof(uint32_t));
                }
            }
            for (uint32_t i = 0u; i < uniqueSampCount; ++i) {
                const size_t slotOff = static_cast<size_t>(constexprSamplerSlots + i) * kIdentityBindlessSlotBytes;
                const uint32_t *words = uniqueSamplers[i].descriptorWords;
                std::memcpy(sampBase + slotOff, words, A840_SAMP_CONST_DWORDS * sizeof(uint32_t));
            }
        }
    }

    /* 4. Copy inline setBytes data into transient BO and record GPU VAs in stack arrays. */
    uint64_t inlineVaMap[2][A840_BIND_MAX_BUFFERS] = {};
    uint32_t inlineLenMap[2][A840_BIND_MAX_BUFFERS] = {};
    size_t inlineCur = inlineStart;
    for (uint32_t s = 0u; s < stageCount; ++s) {
        A840MTLBindings *b = stageBindings[s];
        if (!b) continue;
        uint32_t im = b->_inlineMask;
        while (im) {
            const uint32_t slotKey = static_cast<uint32_t>(__builtin_ctz(im));
            im &= im - 1u;
            const uint32_t dlen = b->_inlineLens[slotKey];
            if (dlen == 0u) continue;
            const void *srcPtr = b->_inlineBig[slotKey] ? b->_inlineBig[slotKey].bytes : static_cast<const void *>(b->_inlineSmall[slotKey]);
            if (!srcPtr) continue;
            std::memcpy(baseCpu + inlineCur, srcPtr, dlen);
            inlineVaMap[s][slotKey] = baseVa + inlineCur;
            inlineLenMap[s][slotKey] = dlen;
            if (s == 0u && slotKey < 32u) {
                outRes->vertexInlineVa[slotKey] = baseVa + inlineCur;
                outRes->vertexInlineLen[slotKey] = dlen;
            }
            inlineCur += alignUp(dlen, 64u);
        }
    }

    /* 5. Pack metal2vulkan-v2 identity-domain push constants & optional argument table (zero ObjC allocs). */
    const uint64_t zeroVa = (plan->rtDevice && plan->rtDevice->zero_page_va != 0u)
                                ? plan->rtDevice->zero_page_va
                                : (plan->zeroPageBo ? plan->zeroPageBo->gpu_va : baseVa);
    const uint32_t lx = local.width ? static_cast<uint32_t>(local.width) : 1u;
    const uint32_t ly = local.height ? static_cast<uint32_t>(local.height) : 1u;
    const uint32_t lz = local.depth ? static_cast<uint32_t>(local.depth) : 1u;
    const uint32_t tx = nonuniform ? static_cast<uint32_t>(grid.width) : static_cast<uint32_t>(grid.width) * lx;
    const uint32_t ty = nonuniform ? static_cast<uint32_t>(grid.height) : static_cast<uint32_t>(grid.height) * ly;
    const uint32_t tz = nonuniform ? static_cast<uint32_t>(grid.depth) : static_cast<uint32_t>(grid.depth) * lz;
    const uint32_t ragged = (nonuniform && ((tx % lx) != 0u || (ty % ly) != 0u || (tz % lz) != 0u)) ? 1u : 0u;

    for (uint32_t s = 0u; s < stageCount; ++s) {
        A840MTLBindings *b = stageBindings[s];
        uint8_t *argCpu = plan->argTableBytes[s] > 0u ? (baseCpu + argTableOff[s]) : nullptr;
        const size_t argCap = plan->argTableBytes[s];
        uint32_t maxEndBytes = plan->pushRanges[s].offset_bytes + plan->pushRanges[s].size_bytes;

        for (const NmbSpirvPushField &pf : plan->pushFields[s]) {
            if (!pf.in_arg_table && pf.offset_bytes + pf.size_bytes > maxEndBytes) {
                maxEndBytes = pf.offset_bytes + pf.size_bytes;
            }
            switch (pf.kind) {
            case NMB_PUSH_BUFFER_ADDRESS: {
                uint64_t va = zeroVa;
                bool boundOk = false;
                if (b && pf.metal_slot < A840_BIND_MAX_BUFFERS) {
                    id<MTLBuffer> rawBuf = b->_bufs[pf.metal_slot];
                    if ([rawBuf isKindOfClass:[A840MTLBuffer class]]) {
                        auto *mtlBuf = static_cast<A840MTLBuffer *>(rawBuf);
                        auto *nativeBuf = mtlBuf.native;
                        const uint64_t off = b->_bufOffsets[pf.metal_slot];
                        if (nativeBuf && off < nativeBuf->size_bytes) {
                            va = nativeBuf->gpu_va + off;
                            boundOk = true;
                            if (renderEnc) (void)a840_rt_render_retain_buffer(renderEnc, nativeBuf);
                            else if (computeEnc) (void)a840_rt_compute_retain_buffer(computeEnc, nativeBuf);
                        } else if (A840HeapSubAlloc *sub = mtlBuf.heapSubAlloc) {
                            if (off < sub->size_bytes && sub->gpu_va != 0u) {
                                va = sub->gpu_va + off;
                                boundOk = true;
                                if (sub->heap && sub->heap->backing_bo) {
                                    if (renderEnc) (void)a840_rt_render_retain_buffer(renderEnc, sub->heap->backing_bo);
                                    else if (computeEnc) (void)a840_rt_compute_retain_buffer(computeEnc, sub->heap->backing_bo);
                                }
                            }
                        }
                    } else if (inlineVaMap[s][pf.metal_slot] != 0u) {
                        va = inlineVaMap[s][pf.metal_slot];
                        boundOk = true;
                    }
                }
                if (!boundOk && pf.metal_slot < 32u) {
                    outRes->unboundBufMask[s] |= (1u << pf.metal_slot);
                }
                va = a840GuardGpuVa(plan->rtDevice, plan->debugLabel.c_str(), "buf_va", pf.metal_slot, va, zeroVa);
                const uint64_t biased = va - kIdentityAddressBias;
                writeFieldBytes(outRes->pushBuf[s], kIdentityMaxPushBytes, argCpu, argCap, pf, &biased, sizeof(biased));
                break;
            }
            case NMB_PUSH_BUFFER_BOUNDS: {
                uint32_t bounds[2] = {0u, 0u};
                if (b && pf.metal_slot < A840_BIND_MAX_BUFFERS) {
                    id<MTLBuffer> rawBuf = b->_bufs[pf.metal_slot];
                    if ([rawBuf isKindOfClass:[A840MTLBuffer class]]) {
                        auto *mtlBuf = static_cast<A840MTLBuffer *>(rawBuf);
                        auto *nativeBuf = mtlBuf.native;
                        const uint64_t off = b->_bufOffsets[pf.metal_slot];
                        if (nativeBuf && off < nativeBuf->size_bytes) {
                            bounds[0] = static_cast<uint32_t>(off);
                            bounds[1] = static_cast<uint32_t>(nativeBuf->size_bytes);
                        } else if (A840HeapSubAlloc *sub = mtlBuf.heapSubAlloc) {
                            if (off < sub->size_bytes) {
                                bounds[0] = static_cast<uint32_t>(off);
                                bounds[1] = static_cast<uint32_t>(sub->size_bytes);
                            }
                        }
                    } else if (inlineLenMap[s][pf.metal_slot] != 0u) {
                        bounds[0] = 0u;
                        bounds[1] = inlineLenMap[s][pf.metal_slot];
                    }
                }
                writeFieldBytes(outRes->pushBuf[s], kIdentityMaxPushBytes, argCpu, argCap, pf, bounds, sizeof(bounds));
                break;
            }
            case NMB_PUSH_ZERO_ADDRESS: {
                writeFieldBytes(outRes->pushBuf[s], kIdentityMaxPushBytes, argCpu, argCap, pf, &zeroVa, sizeof(zeroVa));
                break;
            }
            case NMB_PUSH_TEXTURE_ID: {
                uint64_t handle = 0u;
                const uint32_t slotIdx = (pf.metal_slot < A840_BIND_MAX_TEXTURES) ? texSlotMap[s][pf.metal_slot] : 0u;
                if (slotIdx > 0u) {
                    A840MTLTexture *tex = uniqueTextures[slotIdx - 1u];
                    const MTLTextureSwizzleChannels sw = tex.swizzle;
                    const uint32_t word = nmb_encode_texture_word_swizzled(
                        static_cast<uint32_t>(tex.pixelFormat),
                        static_cast<uint32_t>(sw.red), static_cast<uint32_t>(sw.green),
                        static_cast<uint32_t>(sw.blue), static_cast<uint32_t>(sw.alpha));
                    handle = static_cast<uint64_t>(slotIdx) | (static_cast<uint64_t>(word) << 32u);
                }
                writeFieldBytes(outRes->pushBuf[s], kIdentityMaxPushBytes, argCpu, argCap, pf, &handle, sizeof(handle));
                break;
            }
            case NMB_PUSH_SAMPLER_ID: {
                uint64_t handle = 0u;
                const uint32_t slotIdx = (pf.metal_slot < A840_BIND_MAX_SAMPLERS) ? sampSlotMap[s][pf.metal_slot] : 0u;
                if (slotIdx >= constexprSamplerSlots) {
                    A840MTLSamplerState *samp = uniqueSamplers[slotIdx - constexprSamplerSlots];
                    MTLSamplerDescriptor *d = samp.descriptor;
                    const uint32_t borderVal = d ? static_cast<uint32_t>(d.borderColor) : 0u;
                    const uint32_t word = d ? nmb_encode_sampler_word(
                        d.normalizedCoordinates ? true : false,
                        static_cast<uint32_t>(d.minFilter),
                        static_cast<uint32_t>(d.magFilter),
                        static_cast<uint32_t>(d.mipFilter),
                        static_cast<uint32_t>(d.sAddressMode),
                        static_cast<uint32_t>(d.tAddressMode),
                        static_cast<uint32_t>(d.rAddressMode),
                        borderVal,
                        static_cast<uint32_t>(d.compareFunction)) : 0u;
                    handle = static_cast<uint64_t>(slotIdx) | (static_cast<uint64_t>(word) << 32u);
                }
                writeFieldBytes(outRes->pushBuf[s], kIdentityMaxPushBytes, argCpu, argCap, pf, &handle, sizeof(handle));
                break;
            }
            case NMB_PUSH_DISPATCH_REGION: {
                const uint32_t region[8] = {
                    0u, 0u, 0u, packNominalLocalSize(local),
                    tx, ty, tz, ragged,
                };
                writeFieldBytes(outRes->pushBuf[s], kIdentityMaxPushBytes, argCpu, argCap, pf, region, sizeof(region));
                break;
            }
            case NMB_PUSH_TEXTURE_LEVELS: {
                uint32_t lvls = 0u;
                const uint32_t slotIdx = (pf.metal_slot < A840_BIND_MAX_TEXTURES) ? texSlotMap[s][pf.metal_slot] : 0u;
                if (slotIdx > 0u) {
                    lvls = static_cast<uint32_t>(uniqueTextures[slotIdx - 1u].mipmapLevelCount);
                }
                writeFieldBytes(outRes->pushBuf[s], kIdentityMaxPushBytes, argCpu, argCap, pf, &lvls, sizeof(lvls));
                break;
            }
            case NMB_PUSH_TEXTURE_LEVEL_BASE: {
                uint32_t baseSlot = 0u;
                if (pf.metal_slot < A840_BIND_MAX_TEXTURES) {
                    baseSlot = levelRunBaseMap[s][pf.metal_slot] ? levelRunBaseMap[s][pf.metal_slot] : texSlotMap[s][pf.metal_slot];
                }
                writeFieldBytes(outRes->pushBuf[s], kIdentityMaxPushBytes, argCpu, argCap, pf, &baseSlot, sizeof(baseSlot));
                break;
            }
            case NMB_PUSH_INTEGER_CHANNELS: {
                uint32_t word = 0u;
                const uint32_t slotIdx = (pf.metal_slot < A840_BIND_MAX_TEXTURES) ? texSlotMap[s][pf.metal_slot] : 0u;
                if (slotIdx > 0u) {
                    word = nmb_encode_integer_channels_word(static_cast<uint32_t>(uniqueTextures[slotIdx - 1u].pixelFormat));
                }
                writeFieldBytes(outRes->pushBuf[s], kIdentityMaxPushBytes, argCpu, argCap, pf, &word, sizeof(word));
                break;
            }
            case NMB_PUSH_BICUBIC_TEXELS: {
                uint32_t word = nmb_encode_bicubic_texels_word(0u);
                const uint32_t slotIdx = (pf.metal_slot < A840_BIND_MAX_TEXTURES) ? texSlotMap[s][pf.metal_slot] : 0u;
                if (slotIdx > 0u) {
                    A840MTLTexture *tex = uniqueTextures[slotIdx - 1u];
                    const MTLTextureSwizzleChannels sw = tex.swizzle;
                    word = nmb_encode_bicubic_texels_word_swizzled(
                        static_cast<uint32_t>(tex.pixelFormat),
                        static_cast<uint32_t>(sw.red), static_cast<uint32_t>(sw.green),
                        static_cast<uint32_t>(sw.blue), static_cast<uint32_t>(sw.alpha));
                }
                writeFieldBytes(outRes->pushBuf[s], kIdentityMaxPushBytes, argCpu, argCap, pf, &word, sizeof(word));
                break;
            }
            case NMB_PUSH_ARGUMENT_TABLE_ADDRESS: {
                uint64_t argVa = plan->argTableBytes[s] > 0u ? (baseVa + argTableOff[s]) : zeroVa;
                argVa = a840GuardGpuVa(plan->rtDevice, plan->debugLabel.c_str(), "arg_va", s, argVa, zeroVa);
                writeFieldBytes(outRes->pushBuf[s], kIdentityMaxPushBytes, argCpu, argCap, pf, &argVa, sizeof(argVa));
                break;
            }
            case NMB_PUSH_RENDER_TARGET_ARRAY_LENGTH:
            case NMB_PUSH_VIEWPORT_COUNT: {
                const uint32_t one = 1u;
                writeFieldBytes(outRes->pushBuf[s], kIdentityMaxPushBytes, argCpu, argCap, pf, &one, sizeof(one));
                break;
            }
            case NMB_PUSH_VERTICES_PER_PRIMITIVE: {
                const uint32_t three = 3u;
                writeFieldBytes(outRes->pushBuf[s], kIdentityMaxPushBytes, argCpu, argCap, pf, &three, sizeof(three));
                break;
            }
            case NMB_PUSH_FETCHED_COLOR: {
                uint64_t handle = 0u;
                if (pf.metal_slot < A840_MAX_COLOR_TARGETS && fetchedColorSlots[pf.metal_slot] > 0u) {
                    const uint32_t slotIdx = fetchedColorSlots[pf.metal_slot];
                    A840MTLTexture *tex = uniqueTextures[slotIdx - 1u];
                    const MTLTextureSwizzleChannels sw = tex.swizzle;
                    const uint32_t word = nmb_encode_texture_word_swizzled(
                        static_cast<uint32_t>(tex.pixelFormat),
                        static_cast<uint32_t>(sw.red), static_cast<uint32_t>(sw.green),
                        static_cast<uint32_t>(sw.blue), static_cast<uint32_t>(sw.alpha));
                    handle = static_cast<uint64_t>(slotIdx) | (static_cast<uint64_t>(word) << 32u);
                }
                writeFieldBytes(outRes->pushBuf[s], kIdentityMaxPushBytes, argCpu, argCap, pf, &handle, sizeof(handle));
                break;
            }
            case NMB_PUSH_CONSTEXPR_SAMPLER: {
                const uint32_t cidx = pf.extra < constexprSamplerSlots ? pf.extra : 0u;
                writeFieldBytes(outRes->pushBuf[s], kIdentityMaxPushBytes, argCpu, argCap, pf, &cidx, sizeof(cidx));
                break;
            }
            case NMB_PUSH_TAIL_WORD:
            case NMB_PUSH_STAGE_IN_REGION:
            case NMB_PUSH_ZERO_U32:
            case NMB_PUSH_ZERO_U64:
            default:
                break;
            }
        }
        if (argCpu && argCap >= 8u) {
            std::memcpy(&outRes->argHead[s][0], argCpu, 8u);
            if (argCap >= 16u) std::memcpy(&outRes->argHead[s][1], argCpu + 8u, 8u);
        }
        if (maxEndBytes > 0u && plan->stages[s].constlen_vec4 > 0u) {
            if (maxEndBytes > kIdentityMaxPushBytes) maxEndBytes = static_cast<uint32_t>(kIdentityMaxPushBytes);
            uint32_t vec4s = (maxEndBytes + 15u) / 16u;
            if (vec4s > plan->stages[s].constlen_vec4) vec4s = plan->stages[s].constlen_vec4;
            outRes->pushVec4Count[s] = vec4s;
        }
    }
    for (uint32_t s = 0u; s < outRes->activeSetCount; ++s) {
        if (outRes->setActive[s]) outRes->setOffsets[s] += boOff;
    }
    return YES;
}

struct A840MarshaledLinked {
    std::vector<NmbLinkedFunction> entries;
    std::vector<std::vector<NmbFunctionConstant>> constStorage;
};

static void a840AppendCacheLinked(std::vector<uint8_t> &buf, const A840MarshaledLinked &linked)
{
    const uint32_t n = static_cast<uint32_t>(linked.entries.size());
    a840AppendCacheBytes(buf, &n, sizeof(n));
    for (size_t i = 0u; i < linked.entries.size(); ++i) {
        const auto &e = linked.entries[i];
        const uintptr_t lp = reinterpret_cast<uintptr_t>(e.library);
        a840AppendCacheBytes(buf, &lp, sizeof(lp));
        a840AppendCacheStr(buf, e.name);
        a840AppendCacheStr(buf, e.specialized_name);
        a840AppendCacheBytes(buf, &e.is_private, sizeof(e.is_private));
        a840AppendCacheBytes(buf, &e.specialized, sizeof(e.specialized));
        if (i < linked.constStorage.size()) a840AppendCacheConsts(buf, linked.constStorage[i]);
    }
}

static bool a840MarshalLinkedFunctions(MTLLinkedFunctions *linked, A840MarshaledLinked &out)
{
    out.entries.clear();
    out.constStorage.clear();
    if (!linked) return true;
    NSArray<id<MTLFunction>> *groups[2] = {linked.functions, linked.privateFunctions};
    size_t total = 0u;
    for (unsigned g = 0u; g < 2u; ++g) total += groups[g].count;
    out.entries.reserve(total);
    out.constStorage.reserve(total);
    for (unsigned g = 0u; g < 2u; ++g) {
        for (id<MTLFunction> rawFn in groups[g]) {
            if (![(id)rawFn isKindOfClass:[A840MTLFunction class]]) return false;
            auto *fn = static_cast<A840MTLFunction *>(rawFn);
            auto *lib = static_cast<NmbLibrary *>(fn.ownerLibrary.parsedNmbLibrary);
            const char *srcName = (fn.sourceName ?: fn.name).UTF8String;
            if (!lib || !srcName || !srcName[0]) return false;
            out.constStorage.emplace_back();
            a840MarshalConstants([fn ownedConstants], out.constStorage.back());
            NmbLinkedFunction lf{};
            lf.library = lib;
            lf.name = srcName;
            lf.specialized_name = fn.specializedName.length ? fn.specializedName.UTF8String : nullptr;
            lf.constants = out.constStorage.back().empty() ? nullptr : out.constStorage.back().data();
            lf.constant_count = out.constStorage.back().size();
            lf.is_private = (g == 1u) ? 1u : 0u;
            lf.specialized = fn.isSpecialized ? 1u : 0u;
            out.entries.push_back(lf);
        }
    }
    return true;
}

static uint32_t a840AlignConstlenForPush(uint32_t rawConstlenVec4,
                                         const NmbSpirvPushConstantRange &push,
                                         const A840Ir3StageIoInfo &io)
{
    uint32_t aligned = (rawConstlenVec4 + 3u) & ~3u;
    if (push.size_bytes > 0u) {
        const uint32_t mask = A840_BINDING_PLAN_SLOT_BYTES - 1u;
        const uint32_t src = push.offset_bytes & ~mask;
        const uint32_t end = (push.offset_bytes + push.size_bytes + mask) & ~mask;
        const uint32_t minVec4 = (end - src) / 16u;
        if (aligned < minVec4) aligned = minVec4;
    }
    if (io.push_const_size_vec4 > 0u && io.push_const_dst_vec4 < A840_BINDING_PLAN_MAX_CONST_VEC4) {
        const uint32_t ioEnd = (io.push_const_dst_vec4 + io.push_const_size_vec4 + 3u) & ~3u;
        if (aligned < ioEnd) aligned = ioEnd;
    }
    if (aligned > A840_BINDING_PLAN_MAX_CONST_VEC4) aligned = A840_BINDING_PLAN_MAX_CONST_VEC4;
    return aligned;
}

- (A840MTLCompiledPlan *)compileComputeFunction:(A840MTLFunction *)fn
                                linkedFunctions:(MTLLinkedFunctions *)linkedFunctions
                                      localSize:(MTLSize)localSize
                                      forDevice:(A840MTLDevice *)device
                                     descriptor:(A840RtComputePipelineDesc *)descriptor
{
    if (!fn || !device || !descriptor) return nil;
    if (localSize.width == 0u || localSize.height == 0u || localSize.depth == 0u ||
        localSize.width > UINT32_MAX || localSize.height > UINT32_MAX || localSize.depth > UINT32_MAX)
        return nil;
    const char *entry = (fn.sourceName ?: fn.name).UTF8String;
    auto *lib = static_cast<NmbLibrary *>(fn.ownerLibrary.parsedNmbLibrary);
    if (!lib || !entry) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PIPE cs-nolib %.40s", entry ?: "?");
        a840diag::reportText(msg);
        return nil;
    }

    std::vector<NmbFunctionConstant> ffiConsts;
    a840MarshalConstants([fn ownedConstants], ffiConsts);
    A840MarshaledLinked ffiLinked{};
    if (!a840MarshalLinkedFunctions(linkedFunctions, ffiLinked)) {
        a840diag::reportText("A840PIPE cs-linked-foreign");
        return nil;
    }

    NmbComputePipelineDesc cdesc{};
    cdesc.local_size[0] = static_cast<uint32_t>(localSize.width);
    cdesc.local_size[1] = static_cast<uint32_t>(localSize.height);
    cdesc.local_size[2] = static_cast<uint32_t>(localSize.depth);
    cdesc.zeroed_threadgroup_memory = 1u;

    std::vector<uint8_t> cacheKeyBytes;
    cacheKeyBytes.reserve(128u);
    const uintptr_t devPtr = reinterpret_cast<uintptr_t>(device.runtime);
    const uintptr_t libPtr = reinterpret_cast<uintptr_t>(lib);
    const uint8_t specFlag = fn.isSpecialized ? 1u : 0u;
    a840AppendCacheBytes(cacheKeyBytes, &devPtr, sizeof(devPtr));
    a840AppendCacheBytes(cacheKeyBytes, &libPtr, sizeof(libPtr));
    a840AppendCacheStr(cacheKeyBytes, entry);
    a840AppendCacheBytes(cacheKeyBytes, &specFlag, sizeof(specFlag));
    a840AppendCacheBytes(cacheKeyBytes, &cdesc, sizeof(cdesc));
    a840AppendCacheConsts(cacheKeyBytes, ffiConsts);
    a840AppendCacheLinked(cacheKeyBytes, ffiLinked);
    NSData *cacheKey = [NSData dataWithBytes:cacheKeyBytes.data() length:cacheKeyBytes.size()];

    /* sys031 (NativeMetal PR #55 7623a07): fast lock-free-of-compile cache hit under _cacheLock
     * so foreground render threads never stall behind 80-150 ms background async shader compiles. */
    {
        os_unfair_lock_lock(&_cacheLock);
        A840MTLCompiledPlan *hit = _computeCache[cacheKey];
        os_unfair_lock_unlock(&_cacheLock);
        if (hit) {
            *descriptor = hit->computeDesc;
            return hit;
        }
    }

    if (_compileLockInit) (void)pthread_mutex_lock(&_compileLock);
    struct CompileUnlockGuard {
        pthread_mutex_t *m;
        ~CompileUnlockGuard() { if (m) (void)pthread_mutex_unlock(m); }
    } compileGuard{_compileLockInit ? &_compileLock : nullptr};

    {
        os_unfair_lock_lock(&_cacheLock);
        A840MTLCompiledPlan *hit = _computeCache[cacheKey];
        os_unfair_lock_unlock(&_cacheLock);
        if (hit) {
            *descriptor = hit->computeDesc;
            return hit;
        }
    }

    std::vector<uint8_t> diskKeyBytes;
    diskKeyBytes.reserve(160u);
    a840AppendCacheStr(diskKeyBytes, "A840PC01-CS");
    a840AppendCacheBytes(diskKeyBytes, [fn bitCodeHash], 32u);
    a840AppendCacheStr(diskKeyBytes, entry);
    a840AppendCacheBytes(diskKeyBytes, &specFlag, sizeof(specFlag));
    a840AppendCacheBytes(diskKeyBytes, &cdesc, sizeof(cdesc));
    a840AppendCacheConsts(diskKeyBytes, ffiConsts);
    a840AppendDiskLinked(diskKeyBytes, linkedFunctions);
    const std::string diskHexKey = a840Sha256Hex(diskKeyBytes.data(), diskKeyBytes.size());
    bool csFromSeed = false;
    if (A840MTLCompiledPlan *diskPlan = a840LoadPlanFromDisk(diskHexKey, YES, device, &csFromSeed)) {
        diskPlan->computeFunction = fn;
        diskPlan->computeLinkedFunctions = [linkedFunctions copy];
        *descriptor = diskPlan->computeDesc;
        os_unfair_lock_lock(&_cacheLock);
        if (_computeCache.count < 2048u) _computeCache[cacheKey] = diskPlan;
        os_unfair_lock_unlock(&_cacheLock);
        if (csFromSeed) _seedHits.fetch_add(1u, std::memory_order_relaxed);
        else _diskCacheHits.fetch_add(1u, std::memory_order_relaxed);
        return diskPlan;
    }
    _diskCacheMisses.fetch_add(1u, std::memory_order_relaxed);

    const uint64_t tCompStartUs = a840PipeNowUs();
    NmbSpirvResult *spv = nmb_compile_compute_spirv_v3(
        _translator, lib, entry,
        ffiConsts.empty() ? nullptr : ffiConsts.data(), ffiConsts.size(),
        ffiLinked.entries.empty() ? nullptr : ffiLinked.entries.data(), ffiLinked.entries.size(),
        fn.isSpecialized ? 1u : 0u,
        &cdesc);
    if (!spv) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PIPE cs %.32s %.64s", entry, nmb_last_error() ?: "err");
        a840diag::reportText(msg);
        return nil;
    }

    size_t spvBytes = 0u;
    const uint32_t *spvWords = nmb_spirv_words(spv, 0u, &spvBytes);
    const char *spvEntry = nmb_spirv_entry_point(spv, 0u);
    if (!spvWords || spvBytes == 0u || !spvEntry) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PIPE cs-nospv %.40s", entry);
        a840diag::reportText(msg);
        nmb_spirv_result_free(spv);
        return nil;
    }

    A840MTLCompiledPlan *plan = [A840MTLCompiledPlan new];
    plan->isCompute = YES;
    plan->ownerDevice = device;
    plan->rtDevice = device.runtime;
    plan->debugLabel = entry;
    plan->stageCount = 1u;
    plan->computeFunction = fn;
    plan->computeLinkedFunctions = [linkedFunctions copy];

    const A840CompileTarget target = makeKaanapaliTarget();
    A840StageInput stageIn{};
    stageIn.abi_version = ADRENO_COMPILE_ABI_VERSION;
    stageIn.stage = A840_STAGE_COMPUTE;
    stageIn.spirv_words = spvWords;
    stageIn.spirv_bytes = spvBytes;
    stageIn.entry_point = spvEntry;
    stageIn.local_size[0] = cdesc.local_size[0];
    stageIn.local_size[1] = cdesc.local_size[1];
    stageIn.local_size[2] = cdesc.local_size[2];
    stageIn.sample_count = 1u;
    stageIn.flags = target.flags;

    char errBuf[256] = {};
    const auto cst = [self compileStageCached:&target input:&stageIn intoPlan:plan stageIndex:0u errBuf:errBuf errCap:sizeof(errBuf)];
    if (cst != A840_COMPILE_OK) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PIPE cs-ir3 %.28s st=%d %.36s", entry, (int)cst, errBuf[0] ? errBuf : "io");
        a840diag::reportText(msg);
        nmb_spirv_result_free(spv);
        return nil;
    }
    const size_t bcount = nmb_spirv_binding_count(spv);
    std::vector<NmbSpirvBinding> bindings(bcount);
    for (size_t i = 0u; i < bcount; ++i)
        (void)nmb_spirv_binding(spv, i, &bindings[i]);
    NmbSpirvPushConstantRange pushRange{};
    (void)nmb_spirv_push_constant_range(spv, 0u, &pushRange);
    plan->stages[0].constlen_vec4 = a840AlignConstlenForPush(plan->stages[0].constlen_vec4, pushRange, plan->ioInfo[0]);
    if (![self captureIdentityReflection:spv intoPlan:plan stageCount:1u]) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PIPE cs-refl %.40s", entry);
        a840diag::reportText(msg);
        nmb_spirv_result_free(spv);
        return nil;
    }
    plan->baseSpirvWords.assign(spvWords, spvWords + (spvBytes / sizeof(uint32_t)));
    plan->baseEntryPoint = spvEntry;
    plan->baseBindings = bindings;
    plan->imageblockCellBytes = nmb_spirv_compute_imageblock_cell_bytes(spv);
    plan->specConstants.clear();
    const size_t specCount = nmb_spirv_spec_constant_count(spv, 0u);
    plan->specConstants.reserve(specCount);
    for (size_t i = 0u; i < specCount; ++i) {
        NmbSpirvSpecConstant sc{};
        if (nmb_spirv_spec_constant(spv, 0u, i, &sc)) {
            plan->specConstants.push_back(sc);
            if (sc.kind == NMB_SPEC_IMAGEBLOCK_WIDTH || sc.kind == NMB_SPEC_IMAGEBLOCK_HEIGHT) {
                plan->usesImageblock = YES;
            } else if (sc.kind == NMB_SPEC_TG_LENGTH && sc.index < 32u) {
                plan->usedTgMask |= (1u << sc.index);
            } else if (sc.kind == NMB_SPEC_MULTI_REGION) {
                plan->usesMultiRegion = YES;
            }
        }
    }
    nmb_spirv_result_free(spv);

    const auto bpst = a840_binding_plan_build(bindings.empty() ? nullptr : bindings.data(),
                                              bindings.size(), &plan->stages[0], 1u,
                                              &pushRange, &plan->bindingPlan);
    if (bpst != A840_BINDING_PLAN_OK) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PIPE cs-bp %.36s st=%d", entry, (int)bpst);
        a840diag::reportText(msg);
        return nil;
    }

    plan->codeBuffers[0] = uploadIsaBuffer(device.runtime, plan->stages[0].isa_words,
                                           plan->stages[0].isa_dwords);
    if (!plan->codeBuffers[0]) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PIPE cs-isa %.40s", entry);
        a840diag::reportText(msg);
        return nil;
    }
    if (plan->ioInfo[0].consts_ubo_idx >= 0 && plan->stages[0].const_data_words &&
        plan->stages[0].const_data_dwords > 0u) {
        plan->constDataBuffers[0] = uploadConstDataBuffer(
            device.runtime, plan->stages[0].const_data_words,
            plan->stages[0].const_data_dwords, plan->ioInfo[0].constant_data_size);
        if (!plan->constDataBuffers[0]) {
            char msg[128] = {};
            snprintf(msg, sizeof(msg), "A840PIPE cs-ubo %.40s", entry);
            a840diag::reportText(msg);
            return nil;
        }
    }
    if (plan->stages[0].private_mem_bytes > 0u) {
        plan->privateBuffers[0] = allocPrivateScratch(device.runtime, plan->stages[0].private_mem_bytes);
        if (!plan->privateBuffers[0]) {
            char msg[128] = {};
            snprintf(msg, sizeof(msg), "A840PIPE cs-pvt %.40s", entry);
            a840diag::reportText(msg);
            return nil;
        }
    }

    std::memset(descriptor, 0, sizeof(*descriptor));
    descriptor->stage = &plan->stages[0];
    descriptor->code_buffer = plan->codeBuffers[0];
    descriptor->code_offset = 0u;
    descriptor->private_buffer = plan->privateBuffers[0];
    descriptor->private_offset = 0u;
    descriptor->bindless_tex = plan->ioInfo[0].bindless_tex != 0u;
    descriptor->bindless_samp = plan->ioInfo[0].bindless_samp != 0u;
    descriptor->bindless_uav = plan->ioInfo[0].bindless_uav != 0u;
    descriptor->bindless_ubo = plan->ioInfo[0].bindless_ubo != 0u;
    descriptor->per_wave_private_memory = (plan->stages[0].flags_out & (1u << 5)) != 0u;
    descriptor->local_id_regid = plan->ioInfo[0].cs_local_id_regid;
    descriptor->wg_id_regid = plan->ioInfo[0].cs_wg_id_regid;
    descriptor->linear_dispatch = true;
    plan->computeDesc = *descriptor;
    os_unfair_lock_lock(&_cacheLock);
    if (_computeCache.count < 2048u) _computeCache[cacheKey] = plan;
    os_unfair_lock_unlock(&_cacheLock);
    (void)a840SerializePlanToDisk(diskHexKey, plan);
    [self recordCompileDurationUs:(a840PipeNowUs() - tCompStartUs) forDevice:device];
    return plan;
}

- (id)prepareCompute:(id<MTLFunction>)function forDevice:(A840MTLDevice *)device
          descriptor:(A840RtComputePipelineDesc *)descriptor
{
    if (![function isKindOfClass:[A840MTLFunction class]] || !device || !descriptor) return nil;
    auto *fn = static_cast<A840MTLFunction *>(function);
    return [self compileComputeFunction:fn linkedFunctions:nil localSize:MTLSizeMake(1, 1, 1)
                              forDevice:device descriptor:descriptor];
}

- (MTLComputePipelineReflection *)reflectComputeWithDescriptor:(MTLComputePipelineDescriptor *)pipelineDescriptor
{
    A840MTLComputePipelineReflection *refl = [A840MTLComputePipelineReflection new];
    refl.argumentList = @[];
    if (!pipelineDescriptor || ![pipelineDescriptor.computeFunction isKindOfClass:[A840MTLFunction class]]) {
        return refl;
    }
    auto *fn = static_cast<A840MTLFunction *>(pipelineDescriptor.computeFunction);
    const auto *lib = static_cast<const NmbLibrary *>([fn.ownerLibrary parsedNmbLibrary]);
    const char *entry = fn.sourceName.UTF8String ?: fn.name.UTF8String;
    if (!lib || !entry) return refl;
    std::vector<NmbFunctionConstant> ffiConsts;
    a840MarshalConstants([fn ownedConstants], ffiConsts);
    A840MarshaledLinked ffiLinked{};
    (void)a840MarshalLinkedFunctions(pipelineDescriptor.linkedFunctions, ffiLinked);
    char *raw = nmb_reflect_compute_json(
        lib, entry,
        ffiConsts.empty() ? nullptr : ffiConsts.data(), ffiConsts.size(),
        ffiLinked.entries.empty() ? nullptr : ffiLinked.entries.data(), ffiLinked.entries.size(),
        fn.isSpecialized ? 1u : 0u);
    if (raw) {
        NSData *data = [NSData dataWithBytes:raw length:strlen(raw)];
        nmb_string_free(raw);
        NSDictionary *json = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
        if ([json isKindOfClass:[NSDictionary class]]) {
            NSArray *args = a840ReflArguments(json[@"bindings"]);
            if (args) refl.argumentList = args;
        }
    }
    return refl;
}

- (MTLRenderPipelineReflection *)reflectRenderWithDescriptor:(MTLRenderPipelineDescriptor *)pipeline
{
    A840MTLRenderPipelineReflection *refl = [A840MTLRenderPipelineReflection new];
    refl.vertexList = @[];
    refl.fragmentList = @[];
    if (!pipeline || ![pipeline.vertexFunction isKindOfClass:[A840MTLFunction class]] || !_translator) {
        return refl;
    }
    auto *vsFn = static_cast<A840MTLFunction *>(pipeline.vertexFunction);
    auto *fsFn = [pipeline.fragmentFunction isKindOfClass:[A840MTLFunction class]]
                     ? static_cast<A840MTLFunction *>(pipeline.fragmentFunction)
                     : nil;
    const auto *vsLib = static_cast<const NmbLibrary *>([vsFn.ownerLibrary parsedNmbLibrary]);
    const auto *fsLib = fsFn ? static_cast<const NmbLibrary *>([fsFn.ownerLibrary parsedNmbLibrary]) : nullptr;
    const char *vsName = vsFn.sourceName.UTF8String ?: vsFn.name.UTF8String;
    const char *fsName = fsFn ? (fsFn.sourceName.UTF8String ?: fsFn.name.UTF8String) : nullptr;
    if (!vsLib || !vsName) return refl;

    NmbRenderPipelineDescV3 rdescV3{};
    NmbRenderPipelineDesc &rdesc = rdescV3.base;
    rdesc.sample_count = pipeline.rasterSampleCount ? static_cast<uint32_t>(pipeline.rasterSampleCount) : 1u;
    rdesc.depth_mtl_format = static_cast<uint32_t>(pipeline.depthAttachmentPixelFormat);
    rdesc.stencil_mtl_format = static_cast<uint32_t>(pipeline.stencilAttachmentPixelFormat);
    rdescV3.has_color_states = 1u;
    rdescV3.rasterization_enabled = pipeline.isRasterizationEnabled ? 1u : 0u;
    rdescV3.alpha_to_coverage_enabled = pipeline.isAlphaToCoverageEnabled ? 1u : 0u;
    rdescV3.alpha_to_one_enabled = pipeline.isAlphaToOneEnabled ? 1u : 0u;
    rdescV3.input_primitive_topology = static_cast<uint32_t>(pipeline.inputPrimitiveTopology);
    rdescV3.vs_specialized = vsFn.isSpecialized ? 1u : 0u;
    rdescV3.fs_specialized = (fsFn && fsFn.isSpecialized) ? 1u : 0u;
    for (NSUInteger i = 0; i < NMB_MAX_COLORS; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *att = pipeline.colorAttachments[i];
        if (!att || att.pixelFormat == MTLPixelFormatInvalid) continue;
        rdesc.color_mtl_formats[i] = static_cast<uint32_t>(att.pixelFormat);
        if (i + 1u > rdesc.color_attachment_count) rdesc.color_attachment_count = static_cast<uint32_t>(i + 1u);
        NmbColorAttachmentDesc &cs = rdescV3.color_states[i];
        cs.pixel_format = static_cast<uint32_t>(att.pixelFormat);
        cs.write_mask = static_cast<uint32_t>(att.writeMask);
        cs.blending_enabled = att.isBlendingEnabled ? 1u : 0u;
        cs.src_rgb_factor = static_cast<uint32_t>(att.sourceRGBBlendFactor);
        cs.dst_rgb_factor = static_cast<uint32_t>(att.destinationRGBBlendFactor);
        cs.rgb_blend_op = static_cast<uint32_t>(att.rgbBlendOperation);
        cs.src_alpha_factor = static_cast<uint32_t>(att.sourceAlphaBlendFactor);
        cs.dst_alpha_factor = static_cast<uint32_t>(att.destinationAlphaBlendFactor);
        cs.alpha_blend_op = static_cast<uint32_t>(att.alphaBlendOperation);
    }
    if (pipeline.vertexDescriptor) {
        MTLVertexDescriptor *vd = pipeline.vertexDescriptor;
        for (NSUInteger a = 0; a < 31u && rdesc.vertex_attribute_count < NMB_MAX_VERTEX_ATTRIBUTES; ++a) {
            MTLVertexAttributeDescriptor *ad = vd.attributes[a];
            if (!ad || ad.format == MTLVertexFormatInvalid) continue;
            NmbVertexAttribute &out = rdesc.vertex_attributes[rdesc.vertex_attribute_count++];
            out.attribute_index = static_cast<uint32_t>(a);
            out.mtl_vertex_format = static_cast<uint32_t>(ad.format);
            out.offset = static_cast<uint32_t>(ad.offset);
            out.buffer_index = static_cast<uint32_t>(ad.bufferIndex);
        }
        for (NSUInteger l = 0; l < 31u && rdesc.vertex_layout_count < NMB_MAX_VERTEX_LAYOUTS; ++l) {
            MTLVertexBufferLayoutDescriptor *ld = vd.layouts[l];
            if (!ld || ld.stride == 0u) continue;
            NmbVertexLayout &out = rdesc.vertex_layouts[rdesc.vertex_layout_count++];
            out.buffer_index = static_cast<uint32_t>(l);
            out.stride = static_cast<uint32_t>(ld.stride);
            out.step_function = static_cast<uint32_t>(ld.stepFunction);
            out.step_rate = static_cast<uint32_t>(ld.stepRate);
        }
    }
    std::vector<NmbFunctionConstant> vsConsts, fsConsts;
    a840MarshalConstants([vsFn ownedConstants], vsConsts);
    if (fsFn) a840MarshalConstants([fsFn ownedConstants], fsConsts);
    A840MarshaledLinked vsLinked{}, fsLinked{};
    (void)a840MarshalLinkedFunctions(pipeline.vertexLinkedFunctions, vsLinked);
    (void)a840MarshalLinkedFunctions(pipeline.fragmentLinkedFunctions, fsLinked);
    rdescV3.vs_linked = vsLinked.entries.empty() ? nullptr : vsLinked.entries.data();
    rdescV3.vs_linked_count = vsLinked.entries.size();
    rdescV3.fs_linked = fsLinked.entries.empty() ? nullptr : fsLinked.entries.data();
    rdescV3.fs_linked_count = fsLinked.entries.size();

    char *raw = nmb_reflect_render_json(
        _translator,
        vsLib, vsName, vsConsts.empty() ? nullptr : vsConsts.data(), vsConsts.size(),
        fsLib, fsName, fsConsts.empty() ? nullptr : fsConsts.data(), fsConsts.size(),
        &rdescV3);
    if (raw) {
        NSData *data = [NSData dataWithBytes:raw length:strlen(raw)];
        nmb_string_free(raw);
        NSDictionary *json = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
        if ([json isKindOfClass:[NSDictionary class]]) {
            NSArray *va = a840ReflArguments(json[@"vertex"]);
            NSArray *fa = a840ReflArguments(json[@"fragment"]);
            if (va) refl.vertexList = va;
            if (fa) refl.fragmentList = fa;
        }
    }
    return refl;
}

- (id)prepareComputeWithDescriptor:(MTLComputePipelineDescriptor *)pipelineDescriptor
                         forDevice:(A840MTLDevice *)device
                        descriptor:(A840RtComputePipelineDesc *)descriptor
{
    if (!pipelineDescriptor || ![pipelineDescriptor.computeFunction isKindOfClass:[A840MTLFunction class]] ||
        !device || !descriptor) {
        return nil;
    }
    auto *fn = static_cast<A840MTLFunction *>(pipelineDescriptor.computeFunction);
    return [self compileComputeFunction:fn linkedFunctions:pipelineDescriptor.linkedFunctions
                              localSize:MTLSizeMake(1, 1, 1)
                              forDevice:device descriptor:descriptor];
}

- (id)prepareComputeVariantForPlan:(id)planObj localSize:(MTLSize)localSize
                         forDevice:(A840MTLDevice *)device
                        descriptor:(A840RtComputePipelineDesc *)descriptor
{
    return [self prepareComputeVariantForPlan:planObj
                                    localSize:localSize
                              imageblockWidth:1u
                             imageblockHeight:1u
                           threadgroupLengths:nullptr
                       threadgroupLengthCount:0u
                                    forDevice:device
                                   descriptor:descriptor];
}

- (id)prepareComputeVariantForPlan:(id)planObj
                         localSize:(MTLSize)localSize
                   imageblockWidth:(uint32_t)imageblockWidth
                  imageblockHeight:(uint32_t)imageblockHeight
                threadgroupLengths:(const uint32_t *)threadgroupLengths
            threadgroupLengthCount:(uint32_t)threadgroupLengthCount
                         forDevice:(A840MTLDevice *)device
                        descriptor:(A840RtComputePipelineDesc *)descriptor
{
    return [self prepareComputeVariantForPlan:planObj
                                    localSize:localSize
                              imageblockWidth:imageblockWidth
                             imageblockHeight:imageblockHeight
                           threadgroupLengths:threadgroupLengths
                       threadgroupLengthCount:threadgroupLengthCount
                                  multiRegion:NO
                                    forDevice:device
                                   descriptor:descriptor];
}

- (id)prepareComputeVariantForPlan:(id)planObj
                         localSize:(MTLSize)localSize
                   imageblockWidth:(uint32_t)imageblockWidth
                  imageblockHeight:(uint32_t)imageblockHeight
                threadgroupLengths:(const uint32_t *)threadgroupLengths
            threadgroupLengthCount:(uint32_t)threadgroupLengthCount
                       multiRegion:(BOOL)multiRegion
                         forDevice:(A840MTLDevice *)device
                        descriptor:(A840RtComputePipelineDesc *)descriptor
{
    if (![planObj isKindOfClass:[A840MTLCompiledPlan class]] || !device || !descriptor) return nil;
    if (_compileLockInit) (void)pthread_mutex_lock(&_compileLock);
    struct VarUnlockGuard {
        pthread_mutex_t *m;
        ~VarUnlockGuard() { if (m) (void)pthread_mutex_unlock(m); }
    } varGuard{_compileLockInit ? &_compileLock : nullptr};
    auto *base = static_cast<A840MTLCompiledPlan *>(planObj);
    if (!base->isCompute || !base->computeFunction) return nil;
    if (localSize.width == 0u || localSize.height == 0u || localSize.depth == 0u ||
        localSize.width > UINT32_MAX || localSize.height > UINT32_MAX || localSize.depth > UINT32_MAX) {
        return nil;
    }
    const uint32_t effIbW = base->usesImageblock ? (imageblockWidth ? imageblockWidth : 1u) : 1u;
    const uint32_t effIbH = base->usesImageblock ? (imageblockHeight ? imageblockHeight : 1u) : 1u;
    const BOOL effMr = (base->usesMultiRegion && multiRegion) ? YES : NO;
    uint32_t effTg[32] = {};
    if (base->usedTgMask != 0u && threadgroupLengths && threadgroupLengthCount > 0u) {
        const uint32_t lim = threadgroupLengthCount < 32u ? threadgroupLengthCount : 32u;
        for (uint32_t i = 0u; i < lim; ++i) {
            if ((base->usedTgMask & (1u << i)) != 0u) effTg[i] = threadgroupLengths[i];
        }
    }
    bool matchesBase =
        base->stages[0].local_size[0] == localSize.width &&
        base->stages[0].local_size[1] == localSize.height &&
        base->stages[0].local_size[2] == localSize.depth &&
        (!base->usesImageblock || (base->activeImageblock[0] == effIbW && base->activeImageblock[1] == effIbH)) &&
        (!base->usesMultiRegion || base->activeMultiRegion == effMr);
    if (matchesBase && base->usedTgMask != 0u) {
        for (uint32_t i = 0u; i < 32u; ++i) {
            if ((base->usedTgMask & (1u << i)) != 0u && base->activeTgLengths[i] != effTg[i]) {
                matchesBase = false;
                break;
            }
        }
    }
    if (matchesBase) {
        *descriptor = base->computeDesc;
        return base;
    }

    NSMutableString *key = [NSMutableString stringWithFormat:@"%lu:%lu:%lu|%u:%u",
                            static_cast<unsigned long>(localSize.width),
                            static_cast<unsigned long>(localSize.height),
                            static_cast<unsigned long>(localSize.depth),
                            effIbW, effIbH];
    if (base->usesMultiRegion) {
        [key appendFormat:@"|mr=%u", effMr ? 1u : 0u];
    }
    if (base->usedTgMask != 0u) {
        for (uint32_t i = 0u; i < 32u; ++i) {
            if ((base->usedTgMask & (1u << i)) != 0u) {
                [key appendFormat:@"|t%u=%u", i, effTg[i]];
            }
        }
    }
    A840MTLCompiledPlan *cached = base->computeVariants[key];
    if (cached) {
        *descriptor = cached->computeDesc;
        return cached;
    }

    std::string varDiskHexKey;
    if (base->computeFunction) {
        std::vector<uint8_t> vk;
        vk.reserve(192u);
        a840AppendCacheStr(vk, "A840PC01-CSV");
        a840AppendCacheBytes(vk, [base->computeFunction bitCodeHash], 32u);
        a840AppendCacheStr(vk, (base->computeFunction.sourceName ?: base->computeFunction.name).UTF8String);
        const uint32_t ls3[3] = {static_cast<uint32_t>(localSize.width),
                                 static_cast<uint32_t>(localSize.height),
                                 static_cast<uint32_t>(localSize.depth)};
        a840AppendCacheBytes(vk, ls3, sizeof(ls3));
        a840AppendCacheBytes(vk, &effIbW, sizeof(effIbW));
        a840AppendCacheBytes(vk, &effIbH, sizeof(effIbH));
        const uint8_t mrByte = effMr ? 1u : 0u;
        a840AppendCacheBytes(vk, &mrByte, sizeof(mrByte));
        a840AppendCacheBytes(vk, &base->usedTgMask, sizeof(base->usedTgMask));
        a840AppendCacheBytes(vk, effTg, sizeof(effTg));
        std::vector<NmbFunctionConstant> baseConsts;
        a840MarshalConstants([base->computeFunction ownedConstants], baseConsts);
        a840AppendCacheConsts(vk, baseConsts);
        a840AppendDiskLinked(vk, base->computeLinkedFunctions);
        varDiskHexKey = a840Sha256Hex(vk.data(), vk.size());
        bool varFromSeed = false;
        if (A840MTLCompiledPlan *diskVar = a840LoadPlanFromDisk(varDiskHexKey, YES, device, &varFromSeed)) {
            diskVar->computeFunction = base->computeFunction;
            diskVar->computeLinkedFunctions = base->computeLinkedFunctions;
            *descriptor = diskVar->computeDesc;
            base->computeVariants[key] = diskVar;
            if (varFromSeed) _seedHits.fetch_add(1u, std::memory_order_relaxed);
            else _diskCacheHits.fetch_add(1u, std::memory_order_relaxed);
            return diskVar;
        }
        _diskCacheMisses.fetch_add(1u, std::memory_order_relaxed);
    }

    /* Fast path: specialize cached base SPIR-V in-memory without re-parsing AIR bitcode! */
    if (!base->baseSpirvWords.empty() && !base->baseEntryPoint.empty()) {
        std::vector<uint32_t> patched = base->baseSpirvWords;
        const uint32_t lsize[3] = {
            static_cast<uint32_t>(localSize.width),
            static_cast<uint32_t>(localSize.height),
            static_cast<uint32_t>(localSize.depth),
        };
        const uint32_t ibSize[2] = {effIbW, effIbH};
        if (nmb_patch_compute_spec_words_v2(patched.data(), patched.size(),
                                            base->specConstants.empty() ? nullptr : base->specConstants.data(),
                                            base->specConstants.size(),
                                            lsize, ibSize, effTg, 32u, effMr ? 1u : 0u)) {
            A840MTLCompiledPlan *variant = [A840MTLCompiledPlan new];
            variant->isCompute = YES;
            variant->ownerDevice = device;
            variant->rtDevice = device.runtime;
            variant->debugLabel = base->debugLabel;
            variant->stageCount = 1u;
            variant->computeFunction = base->computeFunction;
            variant->computeLinkedFunctions = base->computeLinkedFunctions;
            variant->pushFields[0] = base->pushFields[0];
            variant->argTableBytes[0] = base->argTableBytes[0];
            variant->pushRanges[0] = base->pushRanges[0];
            variant->sampledImageSet = base->sampledImageSet;
            variant->storageImageSet = base->storageImageSet;
            variant->samplerSet = base->samplerSet;
            variant->constexprSamplers = base->constexprSamplers;
            variant->imageblockCellBytes = base->imageblockCellBytes;
            variant->usesImageblock = base->usesImageblock;
            variant->usesMultiRegion = base->usesMultiRegion;
            variant->activeMultiRegion = effMr;
            variant->usedTgMask = base->usedTgMask;
            variant->activeImageblock[0] = effIbW;
            variant->activeImageblock[1] = effIbH;
            std::memcpy(variant->activeTgLengths, effTg, sizeof(effTg));

            const A840CompileTarget target = makeKaanapaliTarget();
            A840StageInput stageIn{};
            stageIn.abi_version = ADRENO_COMPILE_ABI_VERSION;
            stageIn.stage = A840_STAGE_COMPUTE;
            stageIn.spirv_words = patched.data();
            stageIn.spirv_bytes = patched.size() * sizeof(uint32_t);
            stageIn.entry_point = base->baseEntryPoint.c_str();
            stageIn.local_size[0] = lsize[0];
            stageIn.local_size[1] = lsize[1];
            stageIn.local_size[2] = lsize[2];
            stageIn.sample_count = 1u;
            stageIn.flags = target.flags;

            char errBuf[256] = {};
            const auto cst = [self compileStageCached:&target input:&stageIn intoPlan:variant stageIndex:0u errBuf:errBuf errCap:sizeof(errBuf)];
            if (cst == A840_COMPILE_OK) {
                variant->stages[0].constlen_vec4 =
                    a840AlignConstlenForPush(variant->stages[0].constlen_vec4, variant->pushRanges[0], variant->ioInfo[0]);
                const auto bpst = a840_binding_plan_build(
                    base->baseBindings.empty() ? nullptr : base->baseBindings.data(),
                    base->baseBindings.size(), &variant->stages[0], 1u,
                    &variant->pushRanges[0], &variant->bindingPlan);
                if (bpst == A840_BINDING_PLAN_OK) {
                    variant->codeBuffers[0] = uploadIsaBuffer(device.runtime, variant->stages[0].isa_words,
                                                              variant->stages[0].isa_dwords);
                    bool constOk = true;
                    if (variant->ioInfo[0].consts_ubo_idx >= 0 &&
                        variant->stages[0].const_data_words &&
                        variant->stages[0].const_data_dwords > 0u) {
                        variant->constDataBuffers[0] = uploadConstDataBuffer(
                            device.runtime, variant->stages[0].const_data_words,
                            variant->stages[0].const_data_dwords,
                            variant->ioInfo[0].constant_data_size);
                        constOk = (variant->constDataBuffers[0] != nullptr);
                    }
                    if (variant->codeBuffers[0] && constOk &&
                        (variant->stages[0].private_mem_bytes == 0u ||
                         (variant->privateBuffers[0] = allocPrivateScratch(device.runtime,
                             variant->stages[0].private_mem_bytes)) != nullptr)) {
                        std::memset(descriptor, 0, sizeof(*descriptor));
                        descriptor->stage = &variant->stages[0];
                        descriptor->code_buffer = variant->codeBuffers[0];
                        descriptor->code_offset = 0u;
                        descriptor->private_buffer = variant->privateBuffers[0];
                        descriptor->private_offset = 0u;
                        descriptor->bindless_tex = variant->ioInfo[0].bindless_tex != 0u;
                        descriptor->bindless_samp = variant->ioInfo[0].bindless_samp != 0u;
                        descriptor->bindless_uav = variant->ioInfo[0].bindless_uav != 0u;
                        descriptor->bindless_ubo = variant->ioInfo[0].bindless_ubo != 0u;
                        descriptor->per_wave_private_memory = (variant->stages[0].flags_out & (1u << 5)) != 0u;
                        descriptor->local_id_regid = variant->ioInfo[0].cs_local_id_regid;
                        descriptor->wg_id_regid = variant->ioInfo[0].cs_wg_id_regid;
                        descriptor->linear_dispatch = true;
                        variant->computeDesc = *descriptor;
                        base->computeVariants[key] = variant;
                        if (!varDiskHexKey.empty()) (void)a840SerializePlanToDisk(varDiskHexKey, variant);
                        return variant;
                    }
                }
            }
        }
    }

    A840MTLCompiledPlan *variant = [self compileComputeFunction:base->computeFunction
                                                linkedFunctions:base->computeLinkedFunctions
                                                      localSize:localSize
                                                      forDevice:device descriptor:descriptor];
    if (!variant) return nil;
    base->computeVariants[key] = variant;
    return variant;
}

- (id)prepareRender:(MTLRenderPipelineDescriptor *)pipeline forDevice:(A840MTLDevice *)device
         descriptor:(A840RtGraphicsProgramDesc *)descriptor
{
    if (!pipeline || !device || !descriptor) return nil;
    if (![pipeline.vertexFunction isKindOfClass:[A840MTLFunction class]]) {
        a840diag::reportText("A840PIPE rp-novs");
        return nil;
    }
    if (pipeline.fragmentFunction != nil && ![pipeline.fragmentFunction isKindOfClass:[A840MTLFunction class]]) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PIPE rp-badfs %.40s", pipeline.vertexFunction.name.UTF8String ?: "?");
        a840diag::reportText(msg);
        return nil;
    }

    const BOOL hasFs = (pipeline.fragmentFunction != nil);
    auto *vsFn = static_cast<A840MTLFunction *>(pipeline.vertexFunction);
    auto *fsFn = hasFs ? static_cast<A840MTLFunction *>(pipeline.fragmentFunction) : nil;
    auto *vsLib = static_cast<NmbLibrary *>(vsFn.ownerLibrary.parsedNmbLibrary);
    auto *fsLib = hasFs ? static_cast<NmbLibrary *>(fsFn.ownerLibrary.parsedNmbLibrary) : nullptr;
    const char *vsName = (vsFn.sourceName ?: vsFn.name).UTF8String;
    const char *fsName = hasFs ? (fsFn.sourceName ?: fsFn.name).UTF8String : nullptr;
    const char *fsLabel = fsName ? fsName : "<empty>";
    if (!vsLib || !vsName || (hasFs && (!fsLib || !fsName))) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PIPE rp-nolib %.24s/%.24s", vsName ?: "?", fsLabel);
        a840diag::reportText(msg);
        return nil;
    }

    NmbRenderPipelineDescV3 rdescV3{};
    NmbRenderPipelineDesc &rdesc = rdescV3.base;
    rdesc.sample_count = pipeline.rasterSampleCount ? static_cast<uint32_t>(pipeline.rasterSampleCount) : 1u;
    rdesc.depth_mtl_format = static_cast<uint32_t>(pipeline.depthAttachmentPixelFormat);
    rdesc.stencil_mtl_format = static_cast<uint32_t>(pipeline.stencilAttachmentPixelFormat);
    rdescV3.has_color_states = 1u;
    rdescV3.rasterization_enabled = pipeline.isRasterizationEnabled ? 1u : 0u;
    rdescV3.alpha_to_coverage_enabled = pipeline.isAlphaToCoverageEnabled ? 1u : 0u;
    rdescV3.alpha_to_one_enabled = pipeline.isAlphaToOneEnabled ? 1u : 0u;
    rdescV3.input_primitive_topology = static_cast<uint32_t>(pipeline.inputPrimitiveTopology);
    uint32_t colorMask = 0u;
    for (uint32_t i = 0u; i < NMB_MAX_COLORS; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *att = pipeline.colorAttachments[i];
        const uint32_t fmt = static_cast<uint32_t>(att.pixelFormat);
        rdesc.color_mtl_formats[i] = fmt;
        if (fmt != 0u) {
            rdesc.color_attachment_count = i + 1u;
            colorMask |= (1u << i);
            NmbColorAttachmentDesc &cs = rdescV3.color_states[i];
            cs.pixel_format = fmt;
            cs.write_mask = hasFs ? (static_cast<uint32_t>(att.writeMask) & 0xfu) : 0u;
            cs.blending_enabled = (hasFs && att.isBlendingEnabled) ? 1u : 0u;
            cs.src_rgb_factor = static_cast<uint32_t>(att.sourceRGBBlendFactor);
            cs.dst_rgb_factor = static_cast<uint32_t>(att.destinationRGBBlendFactor);
            cs.rgb_blend_op = static_cast<uint32_t>(att.rgbBlendOperation);
            cs.src_alpha_factor = static_cast<uint32_t>(att.sourceAlphaBlendFactor);
            cs.dst_alpha_factor = static_cast<uint32_t>(att.destinationAlphaBlendFactor);
            cs.alpha_blend_op = static_cast<uint32_t>(att.alphaBlendOperation);
        }
    }
    if (rdesc.color_attachment_count == 0u &&
        rdesc.depth_mtl_format == 0u &&
        rdesc.stencil_mtl_format == 0u) {
        rdesc.color_attachment_count = 1u;
        rdesc.color_mtl_formats[0] = static_cast<uint32_t>(MTLPixelFormatBGRA8Unorm);
        rdescV3.color_states[0].pixel_format = static_cast<uint32_t>(MTLPixelFormatBGRA8Unorm);
        rdescV3.color_states[0].write_mask = hasFs ? 0xfu : 0u;
        colorMask = 1u;
    }

    if (MTLVertexDescriptor *vd = pipeline.vertexDescriptor) {
        uint32_t attrCount = 0u;
        uint32_t layoutUsedMask = 0u;
        for (uint32_t i = 0u; i < NMB_MAX_VERTEX_ATTRIBUTES; ++i) {
            MTLVertexAttributeDescriptor *a = vd.attributes[i];
            if (!a || a.format == MTLVertexFormatInvalid) continue;
            if (a.bufferIndex >= NMB_MAX_VERTEX_LAYOUTS) continue;
            NmbVertexAttribute &dst = rdesc.vertex_attributes[attrCount++];
            dst.attribute_index = i;
            dst.buffer_index = static_cast<uint32_t>(a.bufferIndex);
            dst.offset = static_cast<uint32_t>(a.offset);
            dst.mtl_vertex_format = static_cast<uint32_t>(a.format);
            layoutUsedMask |= (1u << a.bufferIndex);
        }
        rdesc.vertex_attribute_count = attrCount;

        uint32_t layoutCount = 0u;
        for (uint32_t i = 0u; i < NMB_MAX_VERTEX_LAYOUTS; ++i) {
            MTLVertexBufferLayoutDescriptor *l = vd.layouts[i];
            const BOOL referenced = (layoutUsedMask & (1u << i)) != 0u;
            if (!l || (!referenced && l.stride == 0u)) continue;
            NmbVertexLayout &dst = rdesc.vertex_layouts[layoutCount++];
            dst.buffer_index = i;
            dst.stride = (l.stride == NSUIntegerMax) ? UINT32_MAX : static_cast<uint32_t>(l.stride);
            dst.step_function = static_cast<uint32_t>(l.stepFunction);
            dst.step_rate = static_cast<uint32_t>(l.stepRate ? l.stepRate : 1u);
        }
        rdesc.vertex_layout_count = layoutCount;
    }

    std::vector<NmbFunctionConstant> vsConsts, fsConsts;
    a840MarshalConstants([vsFn ownedConstants], vsConsts);
    if (hasFs) a840MarshalConstants([fsFn ownedConstants], fsConsts);

    A840MarshaledLinked vsLinked{}, fsLinked{};
    if (!a840MarshalLinkedFunctions(pipeline.vertexLinkedFunctions, vsLinked) ||
        (hasFs && !a840MarshalLinkedFunctions(pipeline.fragmentLinkedFunctions, fsLinked))) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PIPE rp-linked %.22s/%.22s", vsName, fsLabel);
        a840diag::reportText(msg);
        return nil;
    }
    rdescV3.vs_linked = vsLinked.entries.empty() ? nullptr : vsLinked.entries.data();
    rdescV3.vs_linked_count = vsLinked.entries.size();
    rdescV3.fs_linked = fsLinked.entries.empty() ? nullptr : fsLinked.entries.data();
    rdescV3.fs_linked_count = fsLinked.entries.size();
    rdescV3.vs_specialized = vsFn.isSpecialized ? 1u : 0u;
    rdescV3.fs_specialized = (hasFs && fsFn.isSpecialized) ? 1u : 0u;

    std::vector<uint8_t> cacheKeyBytes;
    cacheKeyBytes.reserve(256u);
    const uintptr_t devPtr = reinterpret_cast<uintptr_t>(device.runtime);
    const uintptr_t vsLibPtr = reinterpret_cast<uintptr_t>(vsLib);
    const uintptr_t fsLibPtr = reinterpret_cast<uintptr_t>(fsLib);
    a840AppendCacheBytes(cacheKeyBytes, &devPtr, sizeof(devPtr));
    a840AppendCacheBytes(cacheKeyBytes, &vsLibPtr, sizeof(vsLibPtr));
    a840AppendCacheStr(cacheKeyBytes, vsName);
    a840AppendCacheBytes(cacheKeyBytes, &fsLibPtr, sizeof(fsLibPtr));
    a840AppendCacheStr(cacheKeyBytes, fsName);
    a840AppendCacheBytes(cacheKeyBytes, &rdescV3.base, sizeof(rdescV3.base));
    a840AppendCacheBytes(cacheKeyBytes, &rdescV3.has_color_states, sizeof(rdescV3.has_color_states));
    a840AppendCacheBytes(cacheKeyBytes, rdescV3.color_states, sizeof(rdescV3.color_states));
    a840AppendCacheBytes(cacheKeyBytes, &rdescV3.rasterization_enabled, sizeof(rdescV3.rasterization_enabled));
    a840AppendCacheBytes(cacheKeyBytes, &rdescV3.alpha_to_coverage_enabled, sizeof(rdescV3.alpha_to_coverage_enabled));
    a840AppendCacheBytes(cacheKeyBytes, &rdescV3.alpha_to_one_enabled, sizeof(rdescV3.alpha_to_one_enabled));
    a840AppendCacheBytes(cacheKeyBytes, &rdescV3.input_primitive_topology, sizeof(rdescV3.input_primitive_topology));
    a840AppendCacheBytes(cacheKeyBytes, &rdescV3.vs_specialized, sizeof(rdescV3.vs_specialized));
    a840AppendCacheBytes(cacheKeyBytes, &rdescV3.fs_specialized, sizeof(rdescV3.fs_specialized));
    a840AppendCacheConsts(cacheKeyBytes, vsConsts);
    a840AppendCacheConsts(cacheKeyBytes, fsConsts);
    a840AppendCacheLinked(cacheKeyBytes, vsLinked);
    a840AppendCacheLinked(cacheKeyBytes, fsLinked);
    NSData *cacheKey = [NSData dataWithBytes:cacheKeyBytes.data() length:cacheKeyBytes.size()];

    /* sys031 (NativeMetal PR #55 7623a07): fast pipeline cache hit under _cacheLock
     * without waiting for any concurrent background shader compile holding _compileLock. */
    {
        os_unfair_lock_lock(&_cacheLock);
        A840MTLCompiledPlan *hit = _renderCache[cacheKey];
        os_unfair_lock_unlock(&_cacheLock);
        if (hit) {
            *descriptor = hit->graphicsDesc;
            return hit;
        }
    }

    if (_compileLockInit) (void)pthread_mutex_lock(&_compileLock);
    struct RpUnlockGuard {
        pthread_mutex_t *m;
        ~RpUnlockGuard() { if (m) (void)pthread_mutex_unlock(m); }
    } rpGuard{_compileLockInit ? &_compileLock : nullptr};

    {
        os_unfair_lock_lock(&_cacheLock);
        A840MTLCompiledPlan *hit = _renderCache[cacheKey];
        os_unfair_lock_unlock(&_cacheLock);
        if (hit) {
            *descriptor = hit->graphicsDesc;
            return hit;
        }
    }

    std::vector<uint8_t> rpDiskKeyBytes;
    rpDiskKeyBytes.reserve(256u);
    a840AppendCacheStr(rpDiskKeyBytes, "A840PC01-RP");
    a840AppendCacheBytes(rpDiskKeyBytes, [vsFn bitCodeHash], 32u);
    a840AppendCacheStr(rpDiskKeyBytes, vsName);
    const uint8_t hasFsByte = hasFs ? 1u : 0u;
    a840AppendCacheBytes(rpDiskKeyBytes, &hasFsByte, sizeof(hasFsByte));
    if (hasFs && fsFn) {
        a840AppendCacheBytes(rpDiskKeyBytes, [fsFn bitCodeHash], 32u);
        a840AppendCacheStr(rpDiskKeyBytes, fsName);
    }
    a840AppendCacheBytes(rpDiskKeyBytes, &rdescV3.base, sizeof(rdescV3.base));
    a840AppendCacheBytes(rpDiskKeyBytes, &rdescV3.has_color_states, sizeof(rdescV3.has_color_states));
    a840AppendCacheBytes(rpDiskKeyBytes, rdescV3.color_states, sizeof(rdescV3.color_states));
    a840AppendCacheBytes(rpDiskKeyBytes, &rdescV3.rasterization_enabled, sizeof(rdescV3.rasterization_enabled));
    a840AppendCacheBytes(rpDiskKeyBytes, &rdescV3.alpha_to_coverage_enabled, sizeof(rdescV3.alpha_to_coverage_enabled));
    a840AppendCacheBytes(rpDiskKeyBytes, &rdescV3.alpha_to_one_enabled, sizeof(rdescV3.alpha_to_one_enabled));
    a840AppendCacheBytes(rpDiskKeyBytes, &rdescV3.input_primitive_topology, sizeof(rdescV3.input_primitive_topology));
    a840AppendCacheBytes(rpDiskKeyBytes, &rdescV3.vs_specialized, sizeof(rdescV3.vs_specialized));
    a840AppendCacheBytes(rpDiskKeyBytes, &rdescV3.fs_specialized, sizeof(rdescV3.fs_specialized));
    a840AppendCacheConsts(rpDiskKeyBytes, vsConsts);
    a840AppendCacheConsts(rpDiskKeyBytes, fsConsts);
    a840AppendDiskLinked(rpDiskKeyBytes, pipeline.vertexLinkedFunctions);
    if (hasFs) a840AppendDiskLinked(rpDiskKeyBytes, pipeline.fragmentLinkedFunctions);
    const std::string rpDiskHexKey = a840Sha256Hex(rpDiskKeyBytes.data(), rpDiskKeyBytes.size());
    bool rpFromSeed = false;
    auto noteWk115Plan = [&](A840MTLCompiledPlan *p, bool fromDisk) {
        if (!p || !__builtin_expect(a840diag::isWebKitGpuProcess(), 0)) return;
        if (rdesc.color_mtl_formats[0] != 115u && !(rdesc.color_mtl_formats[0] == 0u && rdesc.depth_mtl_format == 252u)) return;
        p->wkTrace115 = YES;
        static std::atomic<uint32_t> sWk115Log{0u};
        const uint32_t idx = sWk115Log.fetch_add(1u, std::memory_order_relaxed);
        if (idx < 8u) {
            uint32_t u64v = 0u, u64f = 0u;
            for (const auto &pf : p->pushFields[0]) if (pf.kind == NMB_PUSH_ZERO_U64) u64v++;
            for (const auto &pf : p->pushFields[1]) if (pf.kind == NMB_PUSH_ZERO_U64) u64f++;
            char msg[192] = {};
            std::snprintf(msg, sizeof(msg),
                          "A840WK_P115#%u dc=%d f=%u d=%u V(c=%u p=%u cu=%d du=%d pb=%u/%u/%u a=%u u64=%u) F(c=%u p=%u cu=%d du=%d pb=%u/%u/%u a=%u u64=%u)",
                          idx, fromDisk ? 1 : 0, rdesc.color_mtl_formats[0], rdesc.depth_mtl_format,
                          p->stages[0].constlen_vec4, p->stages[0].private_mem_bytes,
                          p->ioInfo[0].consts_ubo_idx, p->ioInfo[0].driver_params_ubo_idx,
                          p->ioInfo[0].push_const_base_bytes, p->ioInfo[0].push_const_dst_vec4, p->ioInfo[0].push_const_size_vec4,
                          p->argTableBytes[0], u64v,
                          p->stages[1].constlen_vec4, p->stages[1].private_mem_bytes,
                          p->ioInfo[1].consts_ubo_idx, p->ioInfo[1].driver_params_ubo_idx,
                          p->ioInfo[1].push_const_base_bytes, p->ioInfo[1].push_const_dst_vec4, p->ioInfo[1].push_const_size_vec4,
                          p->argTableBytes[1], u64f);
            a840diag::reportText(msg);
        }
    };
    if (A840MTLCompiledPlan *diskPlan = a840LoadPlanFromDisk(rpDiskHexKey, NO, device, &rpFromSeed)) {
        noteWk115Plan(diskPlan, true);
        *descriptor = diskPlan->graphicsDesc;
        os_unfair_lock_lock(&_cacheLock);
        if (_renderCache.count < 2048u) _renderCache[cacheKey] = diskPlan;
        os_unfair_lock_unlock(&_cacheLock);
        if (rpFromSeed) _seedHits.fetch_add(1u, std::memory_order_relaxed);
        else _diskCacheHits.fetch_add(1u, std::memory_order_relaxed);
        return diskPlan;
    }
    /* sys040: ACP2 compact FULL_PLAN lookup in prewarmed read-only ir3seed v6.
     * Skips BOTH Rust nmb_compile_render_spirv_v3 (60-90 ms) AND Mesa a840_compile_stage! */
    A840MTLCompiledPlan *plan = nil;
    std::vector<NmbSpirvBinding> bindings;
    NmbSpirvPushConstantRange pushRanges[2]{};
    BOOL fromCompactSeed = NO;
    if (rdescV3.vs_linked_count == 0u && rdescV3.fs_linked_count == 0u) {
        const A840SeedView *seed = a840GetGlobalSeedView();
        if (seed) {
            uint8_t canonKey[32] = {};
            a840ComputeCanonRpSeedKey([vsFn bitCodeHash], vsName,
                                      hasFs, hasFs ? [fsFn bitCodeHash] : nullptr, fsName,
                                      rdescV3, vsConsts, fsConsts, canonKey);
            const uint8_t *cpRaw = nullptr;
            size_t cpLen = 0u;
            if (a840_seed_lookup(seed, A840_SEED_KIND_FULL_PLAN, canonKey, &cpRaw, &cpLen) && cpLen > 16u) {
                uint32_t hdr[4] = {};
                std::memcpy(hdr, cpRaw, sizeof(hdr));
                if (hdr[0] == kA840CompactPlanMagic && hdr[1] == kA840CompactPlanVersion &&
                    hdr[2] == cpLen - 16u && a840Crc32(cpRaw + 16u, cpLen - 16u) == hdr[3]) {
                    A840BinReader cr(cpRaw + 16u, cpLen - 16u);
                    uint8_t vsKey[32] = {}, fsKey[32] = {};
                    std::string dbgLbl;
                    std::vector<NmbSpirvBinding> cBindings;
                    std::vector<NmbSpirvPushField> cPf[2];
                    uint32_t cArgB[2] = {};
                    NmbSpirvPushConstantRange cPr[2]{};
                    int32_t cSamp = -1, cStor = -1, cSmp = -1;
                    uint32_t cFbf = 0u, cVaN = 0u, cVlN = 0u;
                    std::vector<NmbSpirvVertexInput> cRvi;
                    std::vector<NmbSpirvConstexprSampler> cCs;
                    NmbVertexAttribute cVa[NMB_MAX_VERTEX_ATTRIBUTES]{};
                    NmbVertexLayout cVl[NMB_MAX_VERTEX_LAYOUTS]{};
                    bool okDec = cr.readRaw(vsKey, 32u) && cr.readRaw(fsKey, 32u) &&
                                 cr.readStr(dbgLbl, 1024u) && cr.readVec(cBindings, 512u);
                    for (uint32_t s = 0u; s < 2u && okDec; ++s) {
                        okDec = cr.readVec(cPf[s], 512u) && cr.readU32(cArgB[s]) && cr.readPod(cPr[s]);
                    }
                    if (okDec) {
                        okDec = cr.readPod(cSamp) && cr.readPod(cStor) && cr.readPod(cSmp) &&
                                cr.readU32(cFbf) && cr.readVec(cRvi, 64u) && cr.readVec(cCs, 64u) &&
                                cr.readU32(cVaN) && cVaN <= NMB_MAX_VERTEX_ATTRIBUTES &&
                                (cVaN == 0u || cr.readRaw(cVa, cVaN * sizeof(NmbVertexAttribute))) &&
                                cr.readU32(cVlN) && cVlN <= NMB_MAX_VERTEX_LAYOUTS &&
                                (cVlN == 0u || cr.readRaw(cVl, cVlN * sizeof(NmbVertexLayout))) &&
                                cr.ok && cr.pos == cr.len;
                    }
                    if (okDec) {
                        A840MTLCompiledPlan *cp = [A840MTLCompiledPlan new];
                        cp->isCompute = NO;
                        cp->ownerDevice = device;
                        cp->rtDevice = device.runtime;
                        cp->debugLabel = std::move(dbgLbl);
                        cp->stageCount = 2u;
                        if ([self loadStageFromSeedKey:vsKey intoPlan:cp stageIndex:0u] &&
                            [self loadStageFromSeedKey:fsKey intoPlan:cp stageIndex:1u]) {
                            bool needsZeroPage = false;
                            for (uint32_t s = 0u; s < 2u; ++s) {
                                cp->pushFields[s] = std::move(cPf[s]);
                                cp->argTableBytes[s] = cArgB[s];
                                cp->pushRanges[s] = cPr[s];
                                pushRanges[s] = cPr[s];
                                cp->stages[s].constlen_vec4 = a840AlignConstlenForPush(cp->stages[s].constlen_vec4, pushRanges[s], cp->ioInfo[s]);
                                for (const auto &pf : cp->pushFields[s]) {
                                    if (pf.kind == NMB_PUSH_ZERO_ADDRESS || pf.kind == NMB_PUSH_BUFFER_ADDRESS ||
                                        pf.kind == NMB_PUSH_ARGUMENT_TABLE_ADDRESS || pf.kind == NMB_PUSH_BUFFER_BOUNDS) {
                                        needsZeroPage = true;
                                    }
                                }
                            }
                            cp->sampledImageSet = cSamp;
                            cp->storageImageSet = cStor;
                            cp->samplerSet = cSmp;
                            cp->usesFetchedColor = (cFbf != 0u);
                            cp->reflectedVertexInputs = std::move(cRvi);
                            cp->constexprSamplers = std::move(cCs);
                            if (needsZeroPage && (!cp->rtDevice || cp->rtDevice->zero_page_va == 0u) && !cp->zeroPageBo) {
                                cp->zeroPageBo = allocZeroPageBuffer(cp->rtDevice);
                            }
                            if (!needsZeroPage || (cp->rtDevice && cp->rtDevice->zero_page_va != 0u) || cp->zeroPageBo) {
                                bindings = std::move(cBindings);
                                plan = cp;
                                fromCompactSeed = YES;
                            }
                        }
                    }
                }
            }
        }
    }

    const uint64_t tRpStartUs = fromCompactSeed ? 0u : a840PipeNowUs();
    if (!fromCompactSeed) {
    _diskCacheMisses.fetch_add(1u, std::memory_order_relaxed);
    NmbSpirvResult *spv = nmb_compile_render_spirv_v3(
        _translator,
        vsLib, vsName, vsConsts.empty() ? nullptr : vsConsts.data(), vsConsts.size(),
        fsLib, fsName, fsConsts.empty() ? nullptr : fsConsts.data(), fsConsts.size(),
        &rdescV3);
    const uint32_t spvStages = spv ? static_cast<uint32_t>(nmb_spirv_stage_count(spv)) : 0u;
    if (!spv || spvStages < (hasFs ? 2u : 1u)) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PIPE rp %.18s/%.18s f=%u,%u d=%u %.38s",
                 vsName, fsLabel, rdesc.color_mtl_formats[0], rdesc.color_mtl_formats[1],
                 rdesc.depth_mtl_format, nmb_last_error() ?: "err");
        a840diag::reportText(msg);
        nmb_spirv_result_free(spv);
        return nil;
    }

    plan = [A840MTLCompiledPlan new];
    plan->isCompute = NO;
    plan->ownerDevice = device;
    plan->rtDevice = device.runtime;
    plan->debugLabel = std::string(vsName) + "/" + std::string(fsLabel);
    plan->stageCount = 2u;

    const uint64_t bbSeedHitsBefore = a840IsBackboardProcess()
                                          ? _seedHits.load(std::memory_order_relaxed)
                                          : 0u;
    const A840CompileTarget target = makeKaanapaliTarget();
    const uint32_t stageKinds[2] = {A840_STAGE_VERTEX, A840_STAGE_FRAGMENT};
    for (uint32_t s = 0u; s < 2u; ++s) {
        size_t spvBytes = 0u;
        const uint32_t *spvWords = nullptr;
        const char *spvEntry = nullptr;
        if (s == 1u && (!hasFs || spvStages < 2u)) {
            spvWords = kEmptyFragmentSpirv;
            spvBytes = sizeof(kEmptyFragmentSpirv);
            spvEntry = "main";
        } else {
            spvWords = nmb_spirv_words(spv, s, &spvBytes);
            spvEntry = nmb_spirv_entry_point(spv, s);
        }
        if (!spvWords || spvBytes == 0u || !spvEntry) {
            char msg[128] = {};
            snprintf(msg, sizeof(msg), "A840PIPE rp-nospv s=%u %.22s/%.22s", s, vsName, fsLabel);
            a840diag::reportText(msg);
            nmb_spirv_result_free(spv);
            return nil;
        }
        A840StageInput stageIn{};
        stageIn.abi_version = ADRENO_COMPILE_ABI_VERSION;
        stageIn.stage = stageKinds[s];
        stageIn.spirv_words = spvWords;
        stageIn.spirv_bytes = spvBytes;
        stageIn.entry_point = spvEntry;
        stageIn.color_rt_mask = (s == 1u && hasFs) ? colorMask : 0u;
        stageIn.sample_count = rdesc.sample_count;
        stageIn.flags = target.flags;

        char errBuf[256] = {};
        const auto cst = [self compileStageCached:&target input:&stageIn intoPlan:plan stageIndex:s errBuf:errBuf errCap:sizeof(errBuf)];
        if (cst != A840_COMPILE_OK) {
            char msg[128] = {};
            snprintf(msg, sizeof(msg), "A840PIPE ir3 s=%u %.18s/%.18s st=%d %.36s",
                     s, vsName, fsLabel, (int)cst, errBuf[0] ? errBuf : "io");
            a840diag::reportText(msg);
            nmb_spirv_result_free(spv);
            return nil;
        }
    }

    const size_t bcount = nmb_spirv_binding_count(spv);
    bindings.resize(bcount);
    for (size_t i = 0u; i < bcount; ++i)
        (void)nmb_spirv_binding(spv, i, &bindings[i]);
    (void)nmb_spirv_push_constant_range(spv, 0u, &pushRanges[0]);
    if (spvStages >= 2u) (void)nmb_spirv_push_constant_range(spv, 1u, &pushRanges[1]);
    for (uint32_t s = 0u; s < 2u; ++s) {
        plan->stages[s].constlen_vec4 = a840AlignConstlenForPush(plan->stages[s].constlen_vec4, pushRanges[s], plan->ioInfo[s]);
    }
    const uint32_t reflStages = spvStages >= 2u ? 2u : 1u;
    if (![self captureIdentityReflection:spv intoPlan:plan stageCount:reflStages]) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PIPE rp-refl %.24s/%.24s", vsName, fsLabel);
        a840diag::reportText(msg);
        nmb_spirv_result_free(spv);
        return nil;
    }
    nmb_spirv_result_free(spv);
    if (__builtin_expect(a840IsBackboardProcess(), 0) &&
        _seedHits.load(std::memory_order_relaxed) < bbSeedHitsBefore + 2u) {
        /* sys032 (NativeMetal PR #42 1412be3): harvest compact untruncated FC manifest for ir3seed v5. */
        static std::atomic<uint32_t> sBbFcLog{0u};
        const uint32_t bidx = sBbFcLog.fetch_add(1u, std::memory_order_relaxed);
        if (bidx < 140u) {
            auto fmtIdx = [](const std::vector<A840OwnedConstant> &cs, char *out, size_t cap) {
                size_t pos = 0u;
                out[0] = '\0';
                for (size_t i = 0u; i < cs.size() && pos + 8u < cap; ++i) {
                    uint32_t v = 0u;
                    const size_t nb = cs[i].bytes.size() < 4u ? cs[i].bytes.size() : 4u;
                    if (nb > 0u) std::memcpy(&v, cs[i].bytes.data(), nb);
                    if (v == 0u) continue;
                    const unsigned keyIdx = cs[i].hasName ? static_cast<unsigned>(i) : cs[i].index;
                    const int n = std::snprintf(out + pos, cap - pos, "%s%u=%x", pos ? "," : "", keyIdx, v);
                    if (n > 0) pos += static_cast<size_t>(n);
                }
            };
            char vcBuf[40] = {}, fcBuf[220] = {};
            fmtIdx([vsFn ownedConstants], vcBuf, sizeof(vcBuf));
            if (hasFs) fmtIdx([fsFn ownedConstants], fcBuf, sizeof(fcBuf));
            else std::snprintf(fcBuf, sizeof(fcBuf), "-");
            const size_t flen = std::strlen(fcBuf);
            char msg[96] = {};
            if (flen <= 42u) {
                std::snprintf(msg, sizeof(msg), "BBFC#%u f%u b%u %.6s V[%s] F[%s]",
                              bidx, static_cast<unsigned>(rdescV3.color_states[0].pixel_format),
                              static_cast<unsigned>(rdescV3.color_states[0].blending_enabled),
                              fsLabel, vcBuf, fcBuf);
                a840diag::reportText(msg);
            } else {
                std::snprintf(msg, sizeof(msg), "BBFC#%u f%u b%u %.6s V[%s] F0[%.40s]",
                              bidx, static_cast<unsigned>(rdescV3.color_states[0].pixel_format),
                              static_cast<unsigned>(rdescV3.color_states[0].blending_enabled),
                              fsLabel, vcBuf, fcBuf);
                a840diag::reportText(msg);
                std::snprintf(msg, sizeof(msg), "BBFC#%u F1[%.64s]", bidx, fcBuf + 40u);
                a840diag::reportText(msg);
            }
        }
    }
    noteWk115Plan(plan, false);
    if (__builtin_expect(a840IsMapKitProcess(), 0)) {
        static std::atomic<uint32_t> sMkPipeLog{0u};
        const uint32_t idx = sMkPipeLog.fetch_add(1u, std::memory_order_relaxed);
        if (idx < 12u) {
            const char *vShort = std::strrchr(vsName, ':');
            const char *fShort = std::strrchr(fsLabel, ':');
            vShort = vShort ? (vShort + 1) : vsName;
            fShort = fShort ? (fShort + 1) : fsLabel;
            char msg[96] = {};
            std::snprintf(msg, sizeof(msg),
                          "A840MK p#%u %.10s/%.9s s%u d%u v%u f%d a%u/%u b%u/%u c%u/%u",
                          idx, vShort, fShort, rdesc.sample_count, rdesc.depth_mtl_format,
                          rdesc.vertex_attribute_count, plan->usesFetchedColor ? 1 : 0,
                          plan->argTableBytes[0], plan->argTableBytes[1],
                          plan->ioInfo[0].push_const_base_bytes, plan->ioInfo[1].push_const_base_bytes,
                          plan->stages[0].constlen_vec4, plan->stages[1].constlen_vec4);
            a840diag::reportText(msg);
        }
    }

    } /* end if (!fromCompactSeed) */

    const auto bpst = a840_binding_plan_build(bindings.empty() ? nullptr : bindings.data(),
                                              bindings.size(), plan->stages, 2u,
                                              pushRanges, &plan->bindingPlan);
    if (bpst != A840_BINDING_PLAN_OK) {
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840PIPE bp %.22s/%.22s st=%d", vsName, fsLabel, (int)bpst);
        a840diag::reportText(msg);
        return nil;
    }

    for (uint32_t s = 0u; s < 2u; ++s) {
        plan->codeBuffers[s] = uploadIsaBuffer(device.runtime, plan->stages[s].isa_words,
                                               plan->stages[s].isa_dwords);
        if (!plan->codeBuffers[s]) {
            char msg[128] = {};
            snprintf(msg, sizeof(msg), "A840PIPE rp-isa s=%u %.22s/%.22s", s, vsName, fsLabel);
            a840diag::reportText(msg);
            return nil;
        }
        if (plan->ioInfo[s].consts_ubo_idx >= 0 &&
            plan->stages[s].const_data_words && plan->stages[s].const_data_dwords > 0u) {
            plan->constDataBuffers[s] = uploadConstDataBuffer(
                device.runtime, plan->stages[s].const_data_words,
                plan->stages[s].const_data_dwords, plan->ioInfo[s].constant_data_size);
            if (!plan->constDataBuffers[s]) {
                char msg[128] = {};
                snprintf(msg, sizeof(msg), "A840PIPE rp-ubo s=%u %.22s/%.22s", s, vsName, fsLabel);
                a840diag::reportText(msg);
                return nil;
            }
        }
        if (plan->stages[s].private_mem_bytes > 0u) {
            plan->privateBuffers[s] = allocPrivateScratch(device.runtime, plan->stages[s].private_mem_bytes);
            if (!plan->privateBuffers[s]) {
                char msg[128] = {};
                snprintf(msg, sizeof(msg), "A840PIPE rp-pvt s=%u %.22s/%.22s", s, vsName, fsLabel);
                a840diag::reportText(msg);
                return nil;
            }
        }
    }

    std::memset(descriptor, 0, sizeof(*descriptor));
    const A840Ir3StageIoInfo &vsIo = plan->ioInfo[0];
    const A840Ir3StageIoInfo &fsIo = plan->ioInfo[1];
    A840GraphicsProgramDesc &ed = descriptor->emit_desc;

    ed.vs.stage = &plan->stages[0];
    ed.vs.bindless_tex = vsIo.bindless_tex != 0u;
    ed.vs.bindless_samp = vsIo.bindless_samp != 0u;
    ed.vs.bindless_uav = vsIo.bindless_uav != 0u;
    ed.vs.bindless_ubo = vsIo.bindless_ubo != 0u;
    ed.vs.per_wave_private_memory = (plan->stages[0].flags_out & (1u << 5)) != 0u;

    ed.fs.stage = &plan->stages[1];
    ed.fs.bindless_tex = fsIo.bindless_tex != 0u;
    ed.fs.bindless_samp = fsIo.bindless_samp != 0u;
    ed.fs.bindless_uav = fsIo.bindless_uav != 0u;
    ed.fs.bindless_ubo = fsIo.bindless_ubo != 0u;
    ed.fs.per_wave_private_memory = (plan->stages[1].flags_out & (1u << 5)) != 0u;

    ed.vertex_id = vsIo.vs_vertex_id_regid;
    ed.instance_id = vsIo.vs_instance_id_regid;
    ed.primitive_id = vsIo.vs_primitive_id_regid;
    ed.view_id = vsIo.vs_view_id_regid;
    ed.position = vsIo.vs_pos_regid;
    ed.point_size = vsIo.vs_psize_regid;

    plan->vertexAttributeCount = rdesc.vertex_attribute_count;
    if (rdesc.vertex_attribute_count > 0u) {
        std::memcpy(plan->vertexAttributes, rdesc.vertex_attributes,
                    rdesc.vertex_attribute_count * sizeof(NmbVertexAttribute));
    }
    plan->vertexLayoutCount = rdesc.vertex_layout_count;
    if (rdesc.vertex_layout_count > 0u) {
        std::memcpy(plan->vertexLayouts, rdesc.vertex_layouts,
                    rdesc.vertex_layout_count * sizeof(NmbVertexLayout));
    }
    /* Mesa NIR VERT_ATTRIB_GENERIC0 == 15; slot - 15 equals Metal [[attribute(N)]]. */
    constexpr uint32_t kNirVertAttribGeneric0 = 15u;
    plan->vfdInputCount = 0u;
    for (uint32_t i = 0u; i < vsIo.input_count && ed.vertex_input_count < A840_MAX_VERTEX_INPUTS; ++i) {
        if (vsIo.inputs[i].sysval || vsIo.inputs[i].compmask == 0u ||
            vsIo.inputs[i].regid >= A840_IR3_REGID_UNUSED) continue;
        ed.vertex_inputs[ed.vertex_input_count].regid = vsIo.inputs[i].regid;
        ed.vertex_inputs[ed.vertex_input_count].component_mask = vsIo.inputs[i].compmask;
        const uint32_t slot = vsIo.inputs[i].slot;
        plan->vfdInputAttrLocations[plan->vfdInputCount++] =
            (slot >= kNirVertAttribGeneric0) ? (slot - kNirVertAttribGeneric0) : slot;
        ++ed.vertex_input_count;
    }
    if (plan->vfdInputCount > 0u && (!plan->rtDevice || plan->rtDevice->zero_page_va == 0u) && !plan->zeroPageBo) {
        plan->zeroPageBo = allocZeroPageBuffer(plan->rtDevice);
    }

    std::vector<const A840Ir3InputSlot *> baryInputs;
    for (uint32_t i = 0u; i < fsIo.input_count; ++i) {
        if (fsIo.inputs[i].bary && fsIo.inputs[i].compmask != 0u)
            baryInputs.push_back(&fsIo.inputs[i]);
    }
    std::sort(baryInputs.begin(), baryInputs.end(),
              [](const A840Ir3InputSlot *a, const A840Ir3InputSlot *b) { return a->inloc < b->inloc; });
    for (const A840Ir3InputSlot *fin : baryInputs) {
        if (ed.varying_count >= ADRENO_COMPILE_MAX_VARYINGS) break;
        uint8_t vsReg = A840_IR3_REGID_UNUSED;
        for (uint32_t j = 0u; j < vsIo.output_count; ++j) {
            if (vsIo.outputs[j].slot == fin->slot) {
                vsReg = vsIo.outputs[j].regid;
                break;
            }
        }
        uint8_t varMode = A840_VARYING_NORMAL;
        if (vsReg >= A840_IR3_REGID_UNUSED) {
            /* Match Mesa ir3_link_shaders (pack_vs_out=true -> regid(63,0)) + tu_pipeline.cc:690-718:
             * FS-only/unwritten slots (VARYING_SLOT_PNTC=25 gl_PointCoord, unwritten LAYER/VIEWPORT,
             * dead varyings) reserve VPC locations + replace/zero mode without emitting a bogus VS output. */
            vsReg = A840_REGID_UNUSED;
            varMode = (fin->slot == 25u) ? A840_VARYING_POINT_COORD : A840_VARYING_ZERO;
        }
        ed.varyings[ed.varying_count].vs_regid = vsReg;
        ed.varyings[ed.varying_count].component_mask = fin->compmask;
        ed.varyings[ed.varying_count].flat = fin->flat != 0u;
        ed.varyings[ed.varying_count].fs_inloc = fin->inloc;
        ed.varyings[ed.varying_count].mode = varMode;
        ed.varyings[ed.varying_count].explicit_inloc = true;
        ++ed.varying_count;
    }

    ed.fs_inputs.face = fsIo.fs_face_regid;
    ed.fs_inputs.sample_id = fsIo.fs_sample_id_regid;
    ed.fs_inputs.sample_mask = fsIo.fs_sample_mask_regid;
    ed.fs_inputs.center_rhw = fsIo.fs_center_rhw_regid;
    ed.fs_inputs.persp_pixel = fsIo.fs_persp_pixel_regid;
    ed.fs_inputs.linear_pixel = fsIo.fs_linear_pixel_regid;
    ed.fs_inputs.persp_centroid = fsIo.fs_persp_centroid_regid;
    ed.fs_inputs.linear_centroid = fsIo.fs_linear_centroid_regid;
    ed.fs_inputs.persp_sample = fsIo.fs_persp_sample_regid;
    ed.fs_inputs.linear_sample = fsIo.fs_linear_sample_regid;
    ed.fs_inputs.frag_coord = (fsIo.fs_frag_coord_regid <= A840_REGID_UNUSED - 4u)
                                  ? fsIo.fs_frag_coord_regid
                                  : A840_REGID_UNUSED;
    ed.fs_inputs.frag_coord_mask = (ed.fs_inputs.frag_coord < A840_REGID_UNUSED)
                                       ? (fsIo.fs_frag_coord_mask ? (fsIo.fs_frag_coord_mask & 0xfu) : 0xfu)
                                       : 0u;
    ed.fs_inputs.shading_rate = fsIo.fs_shading_rate_regid;
    ed.depth_output = fsIo.fs_depth_out_regid;
    ed.stencil_output = fsIo.fs_stencil_out_regid;
    ed.sample_mask_output = fsIo.fs_sample_mask_out_regid;
    ed.pixel_lod = fsIo.fs_pixel_lod != 0u;
    ed.full_quad = fsIo.fs_full_quad != 0u;
    /* Adreno 840 (gen80200) has supports_double_threadsize = false (dual-wave dispatch);
     * keep SP_PS_CNTL_0.THREADSIZE = THREAD64 alongside ir3 IR3_SINGLE_ONLY. */
    ed.fs_thread128 = false;
    for (uint32_t i = 0u; i < A840_MAX_COLOR_TARGETS; ++i) {
        const uint8_t reg = (fsIo.fs_colors[i].regid < A840_REGID_UNUSED)
                                ? fsIo.fs_colors[i].regid
                                : A840_REGID_UNUSED;
        const uint8_t aliased = fsIo.fs_colors[i].aliased_components & 0xfu;
        ed.colors[i].regid = reg;
        ed.colors[i].aliased_components = aliased;
        ed.colors[i].component_mask =
            (reg < A840_REGID_UNUSED || aliased != 0u)
                ? (fsIo.fs_colors[i].compmask ? (fsIo.fs_colors[i].compmask & 0xfu) : 0xfu)
                : 0u;
        ed.colors[i].half_precision = fsIo.fs_colors[i].half_precision != 0u;
    }

    descriptor->vs_code_buffer = plan->codeBuffers[0];
    descriptor->vs_code_offset = 0u;
    descriptor->vs_private_buffer = plan->privateBuffers[0];
    descriptor->vs_private_offset = 0u;
    descriptor->fs_code_buffer = plan->codeBuffers[1];
    descriptor->fs_code_offset = 0u;
    descriptor->fs_private_buffer = plan->privateBuffers[1];
    descriptor->fs_private_offset = 0u;
    plan->graphicsDesc = *descriptor;
    os_unfair_lock_lock(&_cacheLock);
    if (_renderCache.count < 2048u) _renderCache[cacheKey] = plan;
    os_unfair_lock_unlock(&_cacheLock);
    if (fromCompactSeed) {
        _fullPlanSeedHits.fetch_add(1u, std::memory_order_relaxed);
    } else {
        (void)a840SerializePlanToDisk(rpDiskHexKey, plan);
        [self recordCompileDurationUs:(a840PipeNowUs() - tRpStartUs) forDevice:device];
    }
    return plan;
}

- (A840RtBuffer *)buildDescriptorTableForPlan:(A840MTLCompiledPlan *)plan
                               renderEncoder:(A840RtRenderEncoder *)renderEnc
                              computeEncoder:(A840RtComputeEncoder *)computeEnc
                               stageBindings:(A840MTLBindings *const *)stageBindings
                                  stageKinds:(const uint32_t *)stageKinds
                                  stageCount:(uint32_t)stageCount
                                   outOffset:(uint64_t *)outOffset
{
    const A840BindingPlan &bp = plan->bindingPlan;
    size_t tableBytes = alignUp(bp.total_table_bytes, 64u);
    size_t inlineSlabBytes = 0u;
    for (uint32_t s = 0u; s < stageCount; ++s) {
        A840MTLBindings *b = stageBindings[s];
        if (!b) continue;
        for (NSNumber *key in b.inlineBytes) {
            NSData *d = b.inlineBytes[key];
            if (d.length > 0u) inlineSlabBytes += alignUp(d.length, 64u);
        }
    }
    const size_t totalBytes = alignUp((tableBytes + inlineSlabBytes) ? (tableBytes + inlineSlabBytes) : 64u, 64u);
    A840RtBuffer *bo = nullptr;
    uint64_t boOff = 0u;
    void *rawCpu = nullptr;
    uint64_t baseVa = 0u;
    const A840RtStatus allocSt = renderEnc
        ? a840_rt_render_alloc_transient(renderEnc, totalBytes, 64u, &bo, &boOff, &rawCpu, &baseVa)
        : a840_rt_compute_alloc_transient(computeEnc, totalBytes, 64u, &bo, &boOff, &rawCpu, &baseVa);
    if (allocSt != A840_RT_OK || !bo || !rawCpu) {
        return nullptr;
    }
    if (outOffset) *outOffset = boOff;
    auto *baseCpu = static_cast<uint8_t *>(rawCpu);
    std::memset(baseCpu, 0, totalBytes);

    NSMutableDictionary<NSString *, NSNumber *> *inlineVaMap = [NSMutableDictionary new];
    NSMutableDictionary<NSString *, NSNumber *> *inlineLenMap = [NSMutableDictionary new];
    size_t cursor = tableBytes;
    for (uint32_t s = 0u; s < stageCount; ++s) {
        A840MTLBindings *b = stageBindings[s];
        if (!b) continue;
        for (NSNumber *key in b.inlineBytes) {
            NSData *d = b.inlineBytes[key];
            if (!d || d.length == 0u) continue;
            std::memcpy(baseCpu + cursor, d.bytes, d.length);
            NSString *tag = [NSString stringWithFormat:@"%u:%u", stageKinds[s], key.unsignedIntValue];
            inlineVaMap[tag] = @(baseVa + cursor);
            inlineLenMap[tag] = @(d.length);
            cursor += alignUp(d.length, 64u);
        }
    }

    for (uint32_t i = 0u; i < bp.metal_lookup_count; ++i) {
        const A840MetalBindingLocation &loc = bp.metal_lookup[i];
        A840MTLBindings *b = nullptr;
        for (uint32_t s = 0u; s < stageCount; ++s) {
            if (stageKinds[s] == loc.stage) {
                b = stageBindings[s];
                break;
            }
        }
        if (!b) continue;
        if (loc.table_offset_bytes + A840_BINDING_PLAN_SLOT_BYTES > tableBytes) continue;
        auto *dstWords = reinterpret_cast<uint32_t *>(baseCpu + loc.table_offset_bytes);
        const A840BindingLocation *bl = findBindingLocation(&bp, loc.set, loc.binding);
        const uint32_t dtype = bl ? bl->descriptor_type : kDescTypeStorageBuffer;

        const uint64_t legacyZeroVa = (plan->rtDevice && plan->rtDevice->zero_page_va != 0u)
                                          ? plan->rtDevice->zero_page_va
                                          : (plan->zeroPageBo ? plan->zeroPageBo->gpu_va : baseVa);
        if (loc.kind == A840_METAL_SLOT_BUFFER) {
            bool wroteBuf = false;
            id<MTLBuffer> buf = b.buffers[@(loc.metal_index)];
            if ([buf isKindOfClass:[A840MTLBuffer class]]) {
                auto *nativeBuf = static_cast<A840MTLBuffer *>(buf).native;
                const uint64_t off = b.bufferOffsets[@(loc.metal_index)].unsignedLongLongValue;
                if (nativeBuf && nativeBuf->gpu_va != 0u && off < nativeBuf->size_bytes) {
                    const uint64_t va = nativeBuf->gpu_va + off;
                    const uint32_t rem = static_cast<uint32_t>(nativeBuf->size_bytes - off);
                    if (isUboType(dtype)) a840_fdl_encode_ubo_view_a8xx(va, rem, dstWords);
                    else a840_fdl_encode_buffer_view_a8xx(va, rem, 4u, dstWords);
                    wroteBuf = true;
                }
            } else {
                NSString *tag = [NSString stringWithFormat:@"%u:%u", loc.stage, loc.metal_index];
                NSNumber *vaNum = inlineVaMap[tag];
                NSNumber *lenNum = inlineLenMap[tag];
                if (vaNum && lenNum && vaNum.unsignedLongLongValue != 0u) {
                    if (isUboType(dtype))
                        a840_fdl_encode_ubo_view_a8xx(vaNum.unsignedLongLongValue, lenNum.unsignedIntValue, dstWords);
                    else
                        a840_fdl_encode_buffer_view_a8xx(vaNum.unsignedLongLongValue, lenNum.unsignedIntValue, 4u, dstWords);
                    wroteBuf = true;
                }
            }
            if (!wroteBuf && legacyZeroVa != 0u) {
                if (isUboType(dtype)) a840_fdl_encode_ubo_view_a8xx(legacyZeroVa, 64u, dstWords);
                else a840_fdl_encode_buffer_view_a8xx(legacyZeroVa, 64u, 4u, dstWords);
            }
        } else if (loc.kind == A840_METAL_SLOT_TEXTURE) {
            bool wroteTex = false;
            id<MTLTexture> tex = b.textures[@(loc.metal_index)];
            if ([tex isKindOfClass:[A840MTLTexture class]]) {
                auto *nativeTex = static_cast<A840MTLTexture *>(tex).native;
                if (nativeTex) {
                    std::memcpy(dstWords, nativeTex->tex_const, sizeof(nativeTex->tex_const));
                    (void)a840GuardTexDescriptor(plan->rtDevice, plan->debugLabel.c_str(), loc.metal_index, dstWords);
                    wroteTex = true;
                }
            }
            if (!wroteTex) {
                a840EncodeDummyTexDescriptor(plan->rtDevice, legacyZeroVa, dstWords);
            }
        } else if (loc.kind == A840_METAL_SLOT_SAMPLER) {
            id<MTLSamplerState> samp = b.samplers[@(loc.metal_index)];
            if ([samp isKindOfClass:[A840MTLSamplerState class]]) {
                const uint32_t *words = static_cast<A840MTLSamplerState *>(samp).descriptorWords;
                if (words) std::memcpy(dstWords, words, A840_BINDING_PLAN_SAMPLER_BYTES);
            }
        }
    }

    return bo;
}

- (const uint8_t *)resolveBoundBufferCpu:(A840MTLBindings *)bindings
                                  plan:(const A840BindingPlan *)plan
                                 stage:(uint32_t)stage
                                   set:(uint32_t)set
                               binding:(uint32_t)binding
                               outSize:(size_t *)outSize
{
    if (!bindings || !plan || !outSize) return nullptr;
    for (uint32_t i = 0u; i < plan->metal_lookup_count; ++i) {
        const A840MetalBindingLocation &loc = plan->metal_lookup[i];
        if (loc.stage != stage || loc.kind != A840_METAL_SLOT_BUFFER ||
            loc.set != set || loc.binding != binding)
            continue;
        id<MTLBuffer> buf = bindings.buffers[@(loc.metal_index)];
        if ([buf isKindOfClass:[A840MTLBuffer class]]) {
            auto *nativeBuf = static_cast<A840MTLBuffer *>(buf).native;
            const uint64_t off = bindings.bufferOffsets[@(loc.metal_index)].unsignedLongLongValue;
            if (nativeBuf && nativeBuf->cpu_ptr && off < nativeBuf->size_bytes) {
                *outSize = static_cast<size_t>(nativeBuf->size_bytes - off);
                return static_cast<const uint8_t *>(nativeBuf->cpu_ptr) + off;
            }
        }
        NSData *inlineData = bindings.inlineBytes[@(loc.metal_index)];
        if (inlineData && inlineData.length > 0u) {
            *outSize = inlineData.length;
            return static_cast<const uint8_t *>(inlineData.bytes);
        }
    }
    return nullptr;
}

- (A840RtStatus)bindCompute:(A840RtComputeEncoder *)encoder plan:(id)planObj
                    bindings:(A840MTLBindings *)bindings
{
    MTLSize defaultLocal = MTLSizeMake(1, 1, 1);
    if ([planObj isKindOfClass:[A840MTLCompiledPlan class]]) {
        auto *p = static_cast<A840MTLCompiledPlan *>(planObj);
        defaultLocal = MTLSizeMake(p->stages[0].local_size[0] ? p->stages[0].local_size[0] : 1u,
                                   p->stages[0].local_size[1] ? p->stages[0].local_size[1] : 1u,
                                   p->stages[0].local_size[2] ? p->stages[0].local_size[2] : 1u);
    }
    return [self bindCompute:encoder plan:planObj bindings:bindings
                    gridSize:MTLSizeMake(1, 1, 1) threadgroupSize:defaultLocal nonuniform:NO];
}

- (A840RtStatus)emitVfdForPlan:(A840MTLCompiledPlan *)plan
                       encoder:(A840RtRenderEncoder *)encoder
                vertexBindings:(A840MTLBindings *)vertex
                inlineVertexVa:(const uint64_t *)inlineVa
               inlineVertexLen:(const uint32_t *)inlineLen
                    fallbackBo:(A840RtBuffer *)fallbackBo
                        intoCs:(A840CmdStream *)sdsCs
{
    if (!plan || plan->vfdInputCount == 0u) return A840_RT_OK;
    A840GfxVfdBuffer vbs[A840_MAX_VERTEX_INPUTS] = {};
    uint32_t vbMetalIdx[A840_MAX_VERTEX_INPUTS] = {};
    uint32_t vbCount = 0u;
    A840GfxVfdAttr attrs[A840_MAX_VERTEX_INPUTS] = {};
    const uint64_t zeroVa = (plan->rtDevice && plan->rtDevice->zero_page_va != 0u)
                                ? plan->rtDevice->zero_page_va
                                : (plan->zeroPageBo ? plan->zeroPageBo->gpu_va
                                                    : (fallbackBo ? fallbackBo->gpu_va : 0u));

    for (uint32_t i = 0u; i < plan->vfdInputCount; ++i) {
        const uint32_t loc = plan->vfdInputAttrLocations[i];
        const NmbSpirvVertexInput *refVi = nullptr;
        for (const NmbSpirvVertexInput &vi : plan->reflectedVertexInputs) {
            if (vi.location == loc) {
                refVi = &vi;
                break;
            }
        }
        const NmbVertexAttribute *attr = nullptr;
        const NmbVertexLayout *layout = nullptr;
        if (!refVi) {
            for (uint32_t a = 0u; a < plan->vertexAttributeCount; ++a) {
                if (plan->vertexAttributes[a].attribute_index == loc) {
                    attr = &plan->vertexAttributes[a];
                    break;
                }
            }
            if (attr) {
                for (uint32_t l = 0u; l < plan->vertexLayoutCount; ++l) {
                    if (plan->vertexLayouts[l].buffer_index == attr->buffer_index) {
                        layout = &plan->vertexLayouts[l];
                        break;
                    }
                }
            }
        }
        const uint32_t metalBufIdx = refVi ? refVi->metal_buffer_index : (attr ? attr->buffer_index : 0u);
        const uint32_t attrOffset = refVi ? refVi->offset : (attr ? attr->offset : 0u);
        const NmbVertexLayout *dynLayout = layout;
        if (!dynLayout) {
            for (uint32_t l = 0u; l < plan->vertexLayoutCount; ++l) {
                if (plan->vertexLayouts[l].buffer_index == metalBufIdx) {
                    dynLayout = &plan->vertexLayouts[l];
                    break;
                }
            }
        }
        const bool isDynamicStride =
            (refVi && refVi->stride == UINT32_MAX) ||
            (dynLayout && dynLayout->stride == UINT32_MAX);
        const bool hasDynBound = vertex && metalBufIdx < A840_BIND_MAX_BUFFERS &&
            ((vertex->_bufStrideSetMask & (UINT32_C(1) << metalBufIdx)) != 0u);
        const bool isConstStep = !isDynamicStride &&
            (refVi ? (refVi->stride == 0u || (refVi->input_rate == 1u && refVi->divisor == 0u))
                   : (layout && layout->step_function == 0u));
        const bool isInstanced = refVi ? (refVi->input_rate == 1u)
                                       : (layout && layout->step_function == 2u);
        const uint32_t stepRate = refVi ? (isInstanced ? refVi->divisor : 0u)
                                        : (isInstanced ? (layout->step_rate ? layout->step_rate : 1u) : 0u);
        uint32_t resolvedStride = 0u;
        if (!isConstStep) {
            if (hasDynBound) {
                resolvedStride = vertex->_bufStrides[metalBufIdx];
            } else if (refVi) {
                resolvedStride = (refVi->stride != UINT32_MAX) ? refVi->stride : 0u;
            } else if (layout && layout->stride != UINT32_MAX) {
                resolvedStride = layout->stride;
            }
        }

        uint32_t vbSlot = UINT32_MAX;
        for (uint32_t b = 0u; b < vbCount; ++b) {
            if (vbMetalIdx[b] == metalBufIdx && vbs[b].stride_bytes == (resolvedStride > 4095u ? 4095u : resolvedStride)) {
                vbSlot = b;
                break;
            }
        }
        if (vbSlot == UINT32_MAX && vbCount < A840_MAX_VERTEX_INPUTS) {
            vbSlot = vbCount++;
            vbMetalIdx[vbSlot] = metalBufIdx;
            uint64_t va = zeroVa;
            uint32_t sizeBytes = 4096u;
            if (vertex && metalBufIdx < A840_BIND_MAX_BUFFERS) {
                id<MTLBuffer> rawBuf = vertex->_bufs[metalBufIdx];
                if ([(id)rawBuf isKindOfClass:[A840MTLBuffer class]]) {
                    auto *mtlBuf = static_cast<A840MTLBuffer *>(rawBuf);
                    auto *nativeBuf = mtlBuf.native;
                    const uint64_t off = vertex->_bufOffsets[metalBufIdx];
                    if (nativeBuf && off < nativeBuf->size_bytes) {
                        va = nativeBuf->gpu_va + off;
                        const uint64_t rem = nativeBuf->size_bytes - off;
                        sizeBytes = rem > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(rem);
                        const auto retSt = a840_rt_render_retain_buffer(encoder, nativeBuf);
                        if (retSt != A840_RT_OK) return retSt;
                    } else if (A840HeapSubAlloc *sub = mtlBuf.heapSubAlloc) {
                        if (off < sub->size_bytes && sub->gpu_va != 0u) {
                            va = sub->gpu_va + off;
                            const uint64_t rem = sub->size_bytes - off;
                            sizeBytes = rem > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(rem);
                            if (sub->heap && sub->heap->backing_bo) {
                                const auto retSt = a840_rt_render_retain_buffer(encoder, sub->heap->backing_bo);
                                if (retSt != A840_RT_OK) return retSt;
                            }
                        }
                    }
                } else if (inlineVa && inlineLen && metalBufIdx < 32u && inlineVa[metalBufIdx] != 0u) {
                    va = inlineVa[metalBufIdx];
                    sizeBytes = inlineLen[metalBufIdx];
                }
            }
            uint32_t stride = resolvedStride;
            if (stride > 4095u) stride = 4095u;
            va = a840GuardGpuVa(plan->rtDevice, plan->debugLabel.c_str(), "vfd_va", vbSlot, va, zeroVa);
            vbs[vbSlot].gpu_va = va;
            vbs[vbSlot].size_bytes = sizeBytes;
            vbs[vbSlot].stride_bytes = stride;
        }

        uint32_t fmtId = A840_FMT6_32_32_32_32_FLOAT;
        uint32_t swap = A840_WZYX;
        uint8_t isFloat = 1u;
        if (refVi) {
            (void)a840_vfd_map_vk_vertex_format(refVi->vk_format, &fmtId, &swap, &isFloat);
        } else if (attr) {
            (void)a840_vfd_map_mtl_vertex_format(attr->mtl_vertex_format, &fmtId, &swap, &isFloat);
        }
        attrs[i].vb_slot = (vbSlot < A840_MAX_VERTEX_INPUTS) ? vbSlot : 0u;
        attrs[i].offset_bytes = (attrOffset <= 4095u) ? attrOffset : 0u;
        attrs[i].format_id = fmtId;
        attrs[i].swap = swap;
        attrs[i].instanced = isInstanced ? 1u : 0u;
        attrs[i].step_rate = stepRate;
        attrs[i].is_float = isFloat;
    }

    const auto est = a840_gfx_sds_emit_vfd(sdsCs, vbCount, vbs, plan->vfdInputCount, attrs);
    return a840_rt_status_from_emit(est);
}

- (A840RtStatus)emitComputePreambleUbos:(A840RtComputeEncoder *)encoder
                                   plan:(A840MTLCompiledPlan *)plan
                               gridSize:(MTLSize)grid
                        threadgroupSize:(MTLSize)local
                             nonuniform:(BOOL)nonuniform
{
    const A840CompiledStage &stage = plan->stages[0];
    const A840Ir3StageIoInfo &io = plan->ioInfo[0];
    if (io.consts_ubo_idx >= 0 && plan->constDataBuffers[0]) {
        const uint32_t rawBytes = stage.const_data_dwords * 4u;
        const uint32_t effBytes = (io.constant_data_size > rawBytes) ? io.constant_data_size : rawBytes;
        const uint32_t sizeVec4 = (effBytes + 15u) / 16u;
        if (sizeVec4 > 0u) {
            const auto st = a840_rt_compute_set_ubo(encoder, static_cast<uint32_t>(io.consts_ubo_idx),
                                                    plan->constDataBuffers[0], 0u, sizeVec4);
            if (st != A840_RT_OK) return st;
        }
    }
    if (io.driver_params_ubo_idx >= 0 && io.driver_params_ubo_size > 0u) {
        const uint32_t lx = local.width ? static_cast<uint32_t>(local.width) : 1u;
        const uint32_t ly = local.height ? static_cast<uint32_t>(local.height) : 1u;
        const uint32_t lz = local.depth ? static_cast<uint32_t>(local.depth) : 1u;
        const uint32_t gx = nonuniform ? static_cast<uint32_t>((static_cast<uint64_t>(grid.width) + lx - 1u) / lx)
                                       : static_cast<uint32_t>(grid.width);
        const uint32_t gy = nonuniform ? static_cast<uint32_t>((static_cast<uint64_t>(grid.height) + ly - 1u) / ly)
                                       : static_cast<uint32_t>(grid.height);
        const uint32_t gz = nonuniform ? static_cast<uint32_t>((static_cast<uint64_t>(grid.depth) + lz - 1u) / lz)
                                       : static_cast<uint32_t>(grid.depth);
        const uint32_t sg = io.subgroup_size ? io.subgroup_size : 64u;
        const uint32_t sgShift = log2Pow2U32(sg);
        const uint32_t dp[16] = {
            gx, gy, gz, 3u,
            0u, 0u, 0u, sg,
            lx, ly, lz, sgShift,
            0u, 0u, 0u, 0u,
        };
        const uint32_t sizeVec4 = (io.driver_params_ubo_size + 3u) / 4u;
        const size_t allocBytes = alignUp(static_cast<size_t>(sizeVec4) * 16u, 64u);
        A840RtBuffer *dpBo = nullptr;
        uint64_t dpOff = 0u, dpVa = 0u;
        void *dpCpu = nullptr;
        const auto ast = a840_rt_compute_alloc_transient(encoder, allocBytes, 64u, &dpBo, &dpOff, &dpCpu, &dpVa);
        if (ast != A840_RT_OK || !dpBo || !dpCpu) return A840_RT_OOM;
        std::memset(dpCpu, 0, allocBytes);
        const size_t copyBytes = (static_cast<size_t>(io.driver_params_ubo_size) * 4u < sizeof(dp))
                                     ? (static_cast<size_t>(io.driver_params_ubo_size) * 4u)
                                     : sizeof(dp);
        std::memcpy(dpCpu, dp, copyBytes);
        const auto st = a840_rt_compute_set_ubo(encoder, static_cast<uint32_t>(io.driver_params_ubo_idx),
                                                dpBo, dpOff, sizeVec4);
        if (st != A840_RT_OK) return st;
    }
    return A840_RT_OK;
}

- (A840RtStatus)emitRenderStagePreambleUbos:(A840RtRenderEncoder *)encoder
                                       plan:(A840MTLCompiledPlan *)plan
                                 stageIndex:(uint32_t)s
                                  stageKind:(uint32_t)stageKind
                                     intoCs:(A840CmdStream *)sdsCs
{
    const A840CompiledStage &stage = plan->stages[s];
    const A840Ir3StageIoInfo &io = plan->ioInfo[s];
    const uint64_t zeroVa = (plan->rtDevice && plan->rtDevice->zero_page_va != 0u) ? plan->rtDevice->zero_page_va : 0u;
    if (io.consts_ubo_idx >= 0 && !plan->constDataBuffers[s]) {
        static std::atomic<uint32_t> sNullConstUbo{0u};
        if (sNullConstUbo.fetch_add(1u, std::memory_order_relaxed) < 8u) {
            char msg[128] = {};
            std::snprintf(msg, sizeof(msg), "A840VAGUARD c_ubo_null s=%u idx=%d dw=%u sz=%u %.24s",
                          s, io.consts_ubo_idx, stage.const_data_dwords, io.constant_data_size,
                          plan->debugLabel.c_str());
            a840diag::reportText(msg);
        }
        if (zeroVa != 0u) {
            (void)a840_gfx_sds_emit_ubo(sdsCs, stageKind, static_cast<uint32_t>(io.consts_ubo_idx), zeroVa, 1u);
        }
    }
    if (io.consts_ubo_idx >= 0 && plan->constDataBuffers[s]) {
        const uint32_t rawBytes = stage.const_data_dwords * 4u;
        const uint32_t effBytes = (io.constant_data_size > rawBytes) ? io.constant_data_size : rawBytes;
        const uint32_t sizeVec4 = (effBytes + 15u) / 16u;
        if (sizeVec4 > 0u) {
            const auto rst = a840_rt_render_retain_buffer(encoder, plan->constDataBuffers[s]);
            if (rst != A840_RT_OK) return rst;
            const uint64_t uboVa = a840GuardGpuVa(plan->rtDevice, plan->debugLabel.c_str(), "c_ubo",
                                                  static_cast<uint32_t>(io.consts_ubo_idx),
                                                  plan->constDataBuffers[s]->gpu_va, zeroVa);
            const auto est = a840_gfx_sds_emit_ubo(sdsCs, stageKind, static_cast<uint32_t>(io.consts_ubo_idx),
                                                   uboVa, sizeVec4);
            if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
        }
    }
    if (io.driver_params_ubo_idx >= 0 && io.driver_params_ubo_size > 0u) {
        const uint32_t sizeVec4 = (io.driver_params_ubo_size + 3u) / 4u;
        const size_t allocBytes = alignUp(static_cast<size_t>(sizeVec4) * 16u, 64u);
        A840RtBuffer *dpBo = nullptr;
        uint64_t dpOff = 0u, dpVa = 0u;
        void *dpCpu = nullptr;
        const auto ast = a840_rt_render_alloc_transient(encoder, allocBytes, 64u, &dpBo, &dpOff, &dpCpu, &dpVa);
        if (ast != A840_RT_OK || !dpBo || !dpCpu) return A840_RT_OOM;
        std::memset(dpCpu, 0, allocBytes);
        if (stageKind == A840_STAGE_FRAGMENT) {
            const uint32_t sg = io.subgroup_size ? io.subgroup_size : 64u;
            std::memcpy(dpCpu, &sg, sizeof(sg));
        }
        dpVa = a840GuardGpuVa(plan->rtDevice, plan->debugLabel.c_str(), "dp_ubo",
                              static_cast<uint32_t>(io.driver_params_ubo_idx), dpVa, zeroVa);
        const auto est = a840_gfx_sds_emit_ubo(sdsCs, stageKind, static_cast<uint32_t>(io.driver_params_ubo_idx),
                                               dpVa, sizeVec4);
        if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
    }
    return A840_RT_OK;
}

- (A840RtStatus)bindCompute:(A840RtComputeEncoder *)encoder plan:(id)planObj
                    bindings:(A840MTLBindings *)bindings
                    gridSize:(MTLSize)grid
             threadgroupSize:(MTLSize)local
                  nonuniform:(BOOL)nonuniform
{
    if (!encoder || ![planObj isKindOfClass:[A840MTLCompiledPlan class]]) return A840_RT_INVALID_ARG;
    auto *plan = static_cast<A840MTLCompiledPlan *>(planObj);
    if (!plan->isCompute) return A840_RT_INVALID_ARG;

    if ([self planUsesIdentityPush:plan]) {
        A840MTLBindings *stageBindings[1] = {bindings};
        A840IdentityBindState idRes{};
        if (![self buildIdentityBindStateForPlan:plan renderEncoder:nullptr computeEncoder:encoder
                                   stageBindings:stageBindings stageCount:1u
                                    colorTargets:nullptr colorTargetNatives:nullptr colorTargetCount:0u
                                        gridSize:grid threadgroupSize:local nonuniform:nonuniform
                                          outRes:&idRes]) {
            return A840_RT_OOM;
        }
        {
            A840RtBuffer *dummyBo = a840GetDummyDescTableBo(plan->rtDevice);
            A840RtBuffer *fallbackBo = dummyBo ? dummyBo : idRes.descBo;
            A840RtBuffer *setBos[ADRENO_COMPILE_MAX_BIND_SETS] = {};
            uint64_t setOffsets[ADRENO_COMPILE_MAX_BIND_SETS] = {};
            uint32_t sMask = 0u;
            for (uint32_t s = 0u; s < ADRENO_COMPILE_MAX_BIND_SETS; ++s) {
                if (s < idRes.activeSetCount && idRes.setActive[s]) {
                    setBos[s] = idRes.descBo;
                    setOffsets[s] = idRes.setOffsets[s];
                    sMask |= (1u << s);
                } else {
                    setBos[s] = fallbackBo;
                    setOffsets[s] = 0u;
                }
            }
            a840diag::noteWkBind(plan->debugLabel.c_str(), true, true, sMask, 0u);
            if (fallbackBo) {
                const auto st = a840_rt_compute_set_bindless(encoder, ADRENO_COMPILE_MAX_BIND_SETS, setBos, setOffsets);
                if (st != A840_RT_OK) return st;
            }
        }
        const A840CompiledStage &stage = plan->stages[0];
        const A840Ir3StageIoInfo &io = plan->ioInfo[0];
        uint32_t pushDstVec4 = 0u, pushCountVec4 = 0u;
        uint32_t pushWords[kIdentityMaxPushBytes / 4u] = {};
        if (stagePushWindow(stage, io, idRes.pushBuf[0], idRes.pushVec4Count[0],
                            &pushDstVec4, &pushCountVec4, pushWords)) {
            const auto st = a840_rt_compute_set_consts_direct(
                encoder, pushDstVec4, pushCountVec4, stage.constlen_vec4, pushWords);
            if (st != A840_RT_OK) return st;
        }
        if (stage.const_data_words && stage.const_data_dwords > 0u && io.imm_offset_vec4 != UINT32_MAX) {
            const uint32_t countVec4 = (stage.const_data_dwords + 3u) / 4u;
            if (io.imm_offset_vec4 + countVec4 <= stage.constlen_vec4) {
                std::vector<uint32_t> padded(countVec4 * 4u, 0u);
                std::memcpy(padded.data(), stage.const_data_words, stage.const_data_dwords * sizeof(uint32_t));
                const auto st = a840_rt_compute_set_consts_direct(encoder, io.imm_offset_vec4, countVec4,
                                                                  stage.constlen_vec4, padded.data());
                if (st != A840_RT_OK) return st;
            }
        }
        return [self emitComputePreambleUbos:encoder plan:plan gridSize:grid
                             threadgroupSize:local nonuniform:nonuniform];
    }

    const uint32_t stageKind = A840_STAGE_COMPUTE;
    A840MTLBindings *stageBindings[1] = {bindings};
    uint64_t descOff = 0u;
    A840RtBuffer *descBo = [self buildDescriptorTableForPlan:plan renderEncoder:nullptr computeEncoder:encoder
                                               stageBindings:stageBindings stageKinds:&stageKind
                                                  stageCount:1u outOffset:&descOff];
    if (!descBo) return A840_RT_OOM;

    const A840BindingPlan &bp = plan->bindingPlan;
    A840RtBuffer *dummyBo = a840GetDummyDescTableBo(plan->rtDevice);
    A840RtBuffer *setBos[ADRENO_COMPILE_MAX_BIND_SETS] = {};
    uint64_t setOffsets[ADRENO_COMPILE_MAX_BIND_SETS] = {};
    uint32_t sMask = 0u;
    for (uint32_t s = 0u; s < ADRENO_COMPILE_MAX_BIND_SETS; ++s) {
        if (bp.sets[s].table_bytes > 0u) {
            setBos[s] = descBo;
            setOffsets[s] = descOff + bp.sets[s].base_offset_bytes;
            sMask |= (1u << s);
        } else {
            setBos[s] = dummyBo ? dummyBo : descBo;
            setOffsets[s] = dummyBo ? 0u : descOff;
        }
    }
    a840diag::noteWkBind(plan->debugLabel.c_str(), true, false, sMask, 0u);
    {
        const auto st = a840_rt_compute_set_bindless(encoder, ADRENO_COMPILE_MAX_BIND_SETS, setBos, setOffsets);
        if (st != A840_RT_OK) return st;
    }

    const A840CompiledStage &stage = plan->stages[0];
    const A840Ir3StageIoInfo &io = plan->ioInfo[0];
    if (stage.const_data_words && stage.const_data_dwords > 0u && io.imm_offset_vec4 != UINT32_MAX) {
        const uint32_t countVec4 = (stage.const_data_dwords + 3u) / 4u;
        if (io.imm_offset_vec4 + countVec4 <= stage.constlen_vec4) {
            std::vector<uint32_t> padded(countVec4 * 4u, 0u);
            std::memcpy(padded.data(), stage.const_data_words, stage.const_data_dwords * sizeof(uint32_t));
            const auto st = a840_rt_compute_set_consts_direct(encoder, io.imm_offset_vec4, countVec4,
                                                              stage.constlen_vec4, padded.data());
            if (st != A840_RT_OK) return st;
        }
    }

    const A840StageBindingPlan &sbp = bp.stages[0];
    for (uint32_t i = 0u; i < sbp.inline_ubo_count; ++i) {
        const A840InlineUbo &iu = sbp.inline_ubos[i];
        if (iu.source != A840_INLINE_UBO_BINDLESS || iu.copy.size_bytes == 0u) continue;
        size_t avail = 0u;
        const uint8_t *src = [self resolveBoundBufferCpu:bindings plan:&bp stage:A840_STAGE_COMPUTE
                                                     set:iu.set binding:iu.binding outSize:&avail];
        if (!src || iu.copy.src_offset_bytes >= avail) continue;
        const uint32_t dstVec4 = iu.copy.dst_offset_bytes / 16u;
        const uint32_t countVec4 = (iu.copy.size_bytes + 15u) / 16u;
        if (dstVec4 + countVec4 > stage.constlen_vec4) continue;
        std::vector<uint32_t> padded(countVec4 * 4u, 0u);
        const size_t toCopy = (avail - iu.copy.src_offset_bytes) < iu.copy.size_bytes
                                  ? (avail - iu.copy.src_offset_bytes)
                                  : iu.copy.size_bytes;
        std::memcpy(padded.data(), src + iu.copy.src_offset_bytes, toCopy);
        const auto st = a840_rt_compute_set_consts_direct(encoder, dstVec4, countVec4,
                                                          stage.constlen_vec4, padded.data());
        if (st != A840_RT_OK) return st;
    }
    return [self emitComputePreambleUbos:encoder plan:plan gridSize:grid
                         threadgroupSize:local nonuniform:nonuniform];
}

- (A840RtStatus)bindRender:(A840RtRenderEncoder *)encoder plan:(id)planObj
            vertexBindings:(A840MTLBindings *)vertex fragmentBindings:(A840MTLBindings *)fragment
{
    return [self bindRender:encoder plan:planObj vertexBindings:vertex fragmentBindings:fragment
               colorTargets:nullptr colorTargetCount:0u];
}

- (A840RtStatus)bindRender:(A840RtRenderEncoder *)encoder plan:(id)planObj
            vertexBindings:(A840MTLBindings *)vertex fragmentBindings:(A840MTLBindings *)fragment
              colorTargets:(id<MTLTexture> const __unsafe_unretained *)colorTargets
          colorTargetCount:(uint32_t)colorTargetCount
{
    return [self bindRender:encoder plan:planObj vertexBindings:vertex fragmentBindings:fragment
               colorTargets:colorTargets colorTargetNatives:nullptr colorTargetCount:colorTargetCount];
}

- (A840RtStatus)bindRender:(A840RtRenderEncoder *)encoder plan:(id)planObj
            vertexBindings:(A840MTLBindings *)vertex fragmentBindings:(A840MTLBindings *)fragment
              colorTargets:(id<MTLTexture> const __unsafe_unretained *)colorTargets
        colorTargetNatives:(A840RtTexture * const *)colorTargetNatives
          colorTargetCount:(uint32_t)colorTargetCount
{
    if (!encoder || ![planObj isKindOfClass:[A840MTLCompiledPlan class]]) return A840_RT_INVALID_ARG;
    auto *plan = static_cast<A840MTLCompiledPlan *>(planObj);
    if (plan->isCompute || plan->stageCount == 0u || plan->stageCount > 2u) return A840_RT_INVALID_ARG;

    const uint32_t stageKinds[2] = {A840_STAGE_VERTEX, A840_STAGE_FRAGMENT};
    A840MTLBindings *stageBindings[2] = {vertex, fragment};

    uint32_t sdsWords[1024];
    A840CmdStream sdsCs{};
    if (a840_cs_init(&sdsCs, sdsWords, 1024u, nullptr, 0u) != A840_EMIT_OK)
        return A840_RT_STATE_ERROR;

    if ([self planUsesIdentityPush:plan]) {
        A840IdentityBindState idRes{};
        if (![self buildIdentityBindStateForPlan:plan renderEncoder:encoder computeEncoder:nullptr
                                   stageBindings:stageBindings stageCount:plan->stageCount
                                    colorTargets:colorTargets colorTargetNatives:colorTargetNatives
                                colorTargetCount:colorTargetCount
                                        gridSize:MTLSizeMake(1, 1, 1) threadgroupSize:MTLSizeMake(1, 1, 1)
                                      nonuniform:NO outRes:&idRes]) {
            return A840_RT_OOM;
        }
        {
            A840RtBuffer *dummyBo = a840GetDummyDescTableBo(plan->rtDevice);
            if (dummyBo) (void)a840_rt_render_retain_buffer(encoder, dummyBo);
            const uint64_t dummyVa = dummyBo ? dummyBo->gpu_va
                                             : (idRes.descBo ? idRes.descBo->gpu_va : 0u);
            uint64_t setVas[ADRENO_COMPILE_MAX_BIND_SETS] = {};
            uint32_t sMask = 0u;
            for (uint32_t s = 0u; s < ADRENO_COMPILE_MAX_BIND_SETS; ++s) {
                if (s < idRes.activeSetCount && idRes.setActive[s]) {
                    setVas[s] = a840GuardGpuVa(plan->rtDevice, plan->debugLabel.c_str(), "set_va", s,
                                               idRes.descBo->gpu_va + idRes.setOffsets[s], dummyVa);
                    sMask |= (1u << s);
                } else {
                    setVas[s] = dummyVa;
                }
            }
            a840diag::noteWkBind(plan->debugLabel.c_str(), false, true, sMask, plan->vfdInputCount);
            if (dummyVa != 0u || sMask != 0u) {
                const auto est = a840_gfx_sds_emit_bindless(&sdsCs, ADRENO_COMPILE_MAX_BIND_SETS, setVas);
                if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
                /* sys029 (Mesa a6xx.xml:4954): A8XX moved gfx bindless invalidation to 0xab08. */
                const uint32_t blInv = 0xffu;
                const auto invSt = a840_cs_emit_pkt4(&sdsCs, A840_REG_SP_GFX_BINDLESS_INVALIDATE, &blInv, 1u);
                if (invSt != A840_EMIT_OK) return a840_rt_status_from_emit(invSt);
            }
        }
        if (plan->vfdInputCount > 0u) {
            const auto vfdSt = [self emitVfdForPlan:plan encoder:encoder vertexBindings:vertex
                                     inlineVertexVa:idRes.vertexInlineVa inlineVertexLen:idRes.vertexInlineLen
                                         fallbackBo:idRes.descBo intoCs:&sdsCs];
            if (vfdSt != A840_RT_OK) return vfdSt;
        }
        /* sys029 (Mesa a6xx.xml:4937 + NativeMetal PR #33): clear any pending CP_LOAD_STATE6
         * queue before issuing fresh VS/FS ST6_CONSTANTS + ST6_UBO loads on same-pipeline draws. */
        {
            const uint32_t spUpd = A840_UPDATE_VS | A840_UPDATE_FS;
            const auto updSt = a840_cs_emit_pkt4(&sdsCs, A840_REG_SP_UPDATE_CNTL, &spUpd, 1u);
            if (updSt != A840_EMIT_OK) return a840_rt_status_from_emit(updSt);
        }
        for (uint32_t s = 0u; s < 2u; ++s) {
            const A840CompiledStage &stage = plan->stages[s];
            const A840Ir3StageIoInfo &io = plan->ioInfo[s];
            uint32_t pushDstVec4 = 0u, pushCountVec4 = 0u;
            uint32_t pushWords[kIdentityMaxPushBytes / 4u] = {};
            if (stagePushWindow(stage, io, idRes.pushBuf[s], idRes.pushVec4Count[s],
                                &pushDstVec4, &pushCountVec4, pushWords)) {
                /* sys026 defensive invariant: verify every direct push VA field sits inside the uploaded window. */
                if (io.push_const_size_vec4 > 0u) {
                    const uint32_t winBase = io.push_const_base_bytes;
                    const uint32_t winEnd = winBase + pushCountVec4 * 16u;
                    for (const auto &pf : plan->pushFields[s]) {
                        if (pf.in_arg_table == 0u &&
                            (pf.kind == NMB_PUSH_BUFFER_ADDRESS || pf.kind == NMB_PUSH_ARGUMENT_TABLE_ADDRESS)) {
                            const uint32_t fEnd = pf.offset_bytes + (pf.size_bytes ? pf.size_bytes : 8u);
                            if (pf.offset_bytes < winBase || fEnd > winEnd) {
                                static std::atomic<uint32_t> sClipLog{0u};
                                if (sClipLog.fetch_add(1u, std::memory_order_relaxed) < 4u) {
                                    char msg[160] = {};
                                    std::snprintf(msg, sizeof(msg),
                                                  "A840VAGUARD push-clip s=%u off=%u..%u win=%u..%u cl=%u %.32s",
                                                  s, pf.offset_bytes, fEnd, winBase, winEnd,
                                                  stage.constlen_vec4, plan->debugLabel.c_str());
                                    a840diag::reportText(msg);
                                }
                            }
                        }
                    }
                }
                A840GfxConstUpload up{};
                up.stage = stageKinds[s];
                up.dst_vec4 = pushDstVec4;
                up.count_vec4 = pushCountVec4;
                up.constlen_vec4 = stage.constlen_vec4;
                up.words = pushWords;
                const auto est = a840_gfx_sds_emit_consts(&sdsCs, &up);
                if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
            }
            if (stage.const_data_words && stage.const_data_dwords > 0u && io.imm_offset_vec4 != UINT32_MAX) {
                const uint32_t countVec4 = (stage.const_data_dwords + 3u) / 4u;
                if (io.imm_offset_vec4 + countVec4 <= stage.constlen_vec4) {
                    uint32_t stackPadded[256];
                    std::vector<uint32_t> heapPadded;
                    uint32_t *dstWords = stackPadded;
                    if (countVec4 * 4u > 256u) {
                        heapPadded.assign(countVec4 * 4u, 0u);
                        dstWords = heapPadded.data();
                    } else {
                        std::memset(stackPadded, 0, countVec4 * 16u);
                    }
                    std::memcpy(dstWords, stage.const_data_words, stage.const_data_dwords * sizeof(uint32_t));
                    A840GfxConstUpload up{};
                    up.stage = stageKinds[s];
                    up.dst_vec4 = io.imm_offset_vec4;
                    up.count_vec4 = countVec4;
                    up.constlen_vec4 = stage.constlen_vec4;
                    up.words = dstWords;
                    const auto est = a840_gfx_sds_emit_consts(&sdsCs, &up);
                    if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
                }
            }
            const auto uboSt = [self emitRenderStagePreambleUbos:encoder plan:plan
                                                      stageIndex:s stageKind:stageKinds[s] intoCs:&sdsCs];
            if (uboSt != A840_RT_OK) return uboSt;
        }
        if (__builtin_expect(plan->wkTrace115, 0)) {
            static std::atomic<uint32_t> sWk115Bind{0u};
            const uint32_t bi = sWk115Bind.fetch_add(1u, std::memory_order_relaxed);
            if (bi < 8u) {
                uint64_t v0 = 0u, f0 = 0u;
                std::memcpy(&v0, idRes.pushBuf[0], sizeof(v0));
                std::memcpy(&f0, idRes.pushBuf[1], sizeof(f0));
                char msg[160] = {};
                std::snprintf(msg, sizeof(msg),
                              "A840WK_B115#%u id=1 vf=%u ub=%x/%x vp=%u:%u fp=%u:%u v0=%llx f0=%llx a=%llx/%llx",
                              bi, plan->vfdInputCount, idRes.unboundBufMask[0], idRes.unboundBufMask[1],
                              plan->ioInfo[0].push_const_dst_vec4, plan->ioInfo[0].push_const_size_vec4,
                              plan->ioInfo[1].push_const_dst_vec4, plan->ioInfo[1].push_const_size_vec4,
                              (unsigned long long)v0, (unsigned long long)f0,
                              (unsigned long long)idRes.argHead[0][0], (unsigned long long)idRes.argHead[1][0]);
                a840diag::reportText(msg);
            }
        }
        if (__builtin_expect(a840IsMapKitProcess(), 0)) {
            static std::mutex sMkSeenLock;
            static uintptr_t sMkSeenPlans[16] = {};
            static uint32_t sMkSeenCount = 0u;
            static uint32_t sMkUbExtra = 0u;
            static std::atomic<uint32_t> sMkDrawSeq{0u};
            const uint32_t seq = sMkDrawSeq.fetch_add(1u, std::memory_order_relaxed);
            const bool hasUb = (idRes.unboundBufMask[0] | idRes.unboundBufMask[1]) != 0u;
            bool shouldLog = false;
            {
                std::lock_guard<std::mutex> hold(sMkSeenLock);
                const uintptr_t key = reinterpret_cast<uintptr_t>(plan);
                bool seen = false;
                for (uint32_t i = 0u; i < sMkSeenCount; ++i) {
                    if (sMkSeenPlans[i] == key) { seen = true; break; }
                }
                if (!seen && sMkSeenCount < 10u) {
                    sMkSeenPlans[sMkSeenCount++] = key;
                    shouldLog = true;
                } else if (hasUb && sMkUbExtra < 2u) {
                    sMkUbExtra++;
                    shouldLog = true;
                }
            }
            if (shouldLog) {
                const uint32_t fOff = plan->ioInfo[1].push_const_base_bytes;
                uint64_t fsW = 0u;
                if (plan->ioInfo[1].push_const_size_vec4 > 0u && fOff + 8u <= kIdentityMaxPushBytes) {
                    std::memcpy(&fsW, idRes.pushBuf[1] + fOff, sizeof(fsW));
                } else {
                    std::memcpy(&fsW, idRes.pushBuf[0], sizeof(fsW));
                }
                const uint32_t aStage = (plan->argTableBytes[1] > 0u) ? 1u : 0u;
                const char *lbl = plan->debugLabel.c_str();
                const char *colon = std::strchr(lbl, ':');
                const char *shortName = (colon && colon[1] == ':') ? (colon + 2) : lbl;
                char msg[96] = {};
                std::snprintf(msg, sizeof(msg),
                              "A840MK d#%u %.11s f=%llx a=%llx/%llx u=%x/%x",
                              seq, shortName,
                              (unsigned long long)fsW,
                              (unsigned long long)idRes.argHead[aStage][0],
                              (unsigned long long)idRes.argHead[aStage][1],
                              idRes.unboundBufMask[0], idRes.unboundBufMask[1]);
                a840diag::reportText(msg);
            }
        }
        if (sdsCs.used_dwords == 0u) return A840_RT_OK;
        /* sys026: Emit SDS packets directly inline into IB1 (BOTH SYSMEM and GMEM) —
         * zero CP_SET_DRAW_STATE indirect IB2 fetch and zero per-draw transient BO alloc! */
        return a840_rt_render_emit_inline_sds(encoder, sdsWords, sdsCs.used_dwords);
    }

    uint64_t descOff = 0u;
    A840RtBuffer *descBo = [self buildDescriptorTableForPlan:plan renderEncoder:encoder computeEncoder:nullptr
                                               stageBindings:stageBindings stageKinds:stageKinds
                                                  stageCount:2u outOffset:&descOff];
    if (!descBo) return A840_RT_OOM;

    const A840BindingPlan &bp = plan->bindingPlan;
    A840RtBuffer *dummyBo = a840GetDummyDescTableBo(plan->rtDevice);
    if (dummyBo) (void)a840_rt_render_retain_buffer(encoder, dummyBo);
    const uint64_t dummyVa = dummyBo ? dummyBo->gpu_va : (descBo->gpu_va + descOff);
    uint64_t setVas[ADRENO_COMPILE_MAX_BIND_SETS] = {};
    uint32_t sMask = 0u;
    for (uint32_t s = 0u; s < ADRENO_COMPILE_MAX_BIND_SETS; ++s) {
        if (bp.sets[s].table_bytes > 0u) {
            setVas[s] = descBo->gpu_va + descOff + bp.sets[s].base_offset_bytes;
            sMask |= (1u << s);
        } else {
            setVas[s] = dummyVa;
        }
    }
    a840diag::noteWkBind(plan->debugLabel.c_str(), false, false, sMask, plan->vfdInputCount);
    {
        const auto est = a840_gfx_sds_emit_bindless(&sdsCs, ADRENO_COMPILE_MAX_BIND_SETS, setVas);
        if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
        const uint32_t blInv = 0xffu;
        const auto invSt = a840_cs_emit_pkt4(&sdsCs, A840_REG_SP_GFX_BINDLESS_INVALIDATE, &blInv, 1u);
        if (invSt != A840_EMIT_OK) return a840_rt_status_from_emit(invSt);
    }
    if (plan->vfdInputCount > 0u) {
        const auto vfdSt = [self emitVfdForPlan:plan encoder:encoder vertexBindings:vertex
                                 inlineVertexVa:nullptr inlineVertexLen:nullptr
                                     fallbackBo:descBo intoCs:&sdsCs];
        if (vfdSt != A840_RT_OK) return vfdSt;
    }
    {
        const uint32_t spUpd = A840_UPDATE_VS | A840_UPDATE_FS;
        const auto updSt = a840_cs_emit_pkt4(&sdsCs, A840_REG_SP_UPDATE_CNTL, &spUpd, 1u);
        if (updSt != A840_EMIT_OK) return a840_rt_status_from_emit(updSt);
    }

    for (uint32_t s = 0u; s < 2u; ++s) {
        const A840CompiledStage &stage = plan->stages[s];
        const A840Ir3StageIoInfo &io = plan->ioInfo[s];
        if (stage.const_data_words && stage.const_data_dwords > 0u && io.imm_offset_vec4 != UINT32_MAX) {
            const uint32_t countVec4 = (stage.const_data_dwords + 3u) / 4u;
            if (io.imm_offset_vec4 + countVec4 <= stage.constlen_vec4) {
                std::vector<uint32_t> padded(countVec4 * 4u, 0u);
                std::memcpy(padded.data(), stage.const_data_words, stage.const_data_dwords * sizeof(uint32_t));
                A840GfxConstUpload up{};
                up.stage = stageKinds[s];
                up.dst_vec4 = io.imm_offset_vec4;
                up.count_vec4 = countVec4;
                up.constlen_vec4 = stage.constlen_vec4;
                up.words = padded.data();
                const auto est = a840_gfx_sds_emit_consts(&sdsCs, &up);
                if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
            }
        }
        const A840StageBindingPlan &sbp = bp.stages[s];
        for (uint32_t i = 0u; i < sbp.inline_ubo_count; ++i) {
            const A840InlineUbo &iu = sbp.inline_ubos[i];
            if (iu.source != A840_INLINE_UBO_BINDLESS || iu.copy.size_bytes == 0u) continue;
            size_t avail = 0u;
            const uint8_t *src = [self resolveBoundBufferCpu:stageBindings[s] plan:&bp stage:stageKinds[s]
                                                         set:iu.set binding:iu.binding outSize:&avail];
            if (!src || iu.copy.src_offset_bytes >= avail) continue;
            const uint32_t dstVec4 = iu.copy.dst_offset_bytes / 16u;
            const uint32_t countVec4 = (iu.copy.size_bytes + 15u) / 16u;
            if (dstVec4 + countVec4 > stage.constlen_vec4) continue;
            std::vector<uint32_t> padded(countVec4 * 4u, 0u);
            const size_t toCopy = (avail - iu.copy.src_offset_bytes) < iu.copy.size_bytes
                                      ? (avail - iu.copy.src_offset_bytes)
                                      : iu.copy.size_bytes;
            std::memcpy(padded.data(), src + iu.copy.src_offset_bytes, toCopy);
            A840GfxConstUpload up{};
            up.stage = stageKinds[s];
            up.dst_vec4 = dstVec4;
            up.count_vec4 = countVec4;
            up.constlen_vec4 = stage.constlen_vec4;
            up.words = padded.data();
            const auto est = a840_gfx_sds_emit_consts(&sdsCs, &up);
            if (est != A840_EMIT_OK) return a840_rt_status_from_emit(est);
        }
        const auto uboSt = [self emitRenderStagePreambleUbos:encoder plan:plan
                                                  stageIndex:s stageKind:stageKinds[s] intoCs:&sdsCs];
        if (uboSt != A840_RT_OK) return uboSt;
    }

    if (sdsCs.used_dwords == 0u) return A840_RT_OK;
    /* sys026: Direct IB1 inlining on legacy bind path too (zero CP_SET_DRAW_STATE IB2). */
    return a840_rt_render_emit_inline_sds(encoder, sdsWords, sdsCs.used_dwords);
}
@end

#pragma clang diagnostic pop

id<MTLDevice> a840_metal_create_direct_device(NSError **error)
{
    A840IokitTransport *transport = [[A840IokitTransport alloc] initWithDefaultAcceleratorError:error];
    if (!transport) return nil;
    A840MTLNativePipelineProvider *provider = [[A840MTLNativePipelineProvider alloc] init];
    if (!provider) {
        if (error) *error = a840_metal_error(A840_RT_OOM, @"Failed to create native pipeline provider");
        return nil;
    }
    return [[A840MTLDevice alloc] initWithTransport:transport
                                   pipelineProvider:provider error:error];
}

id<MTLDevice> a840_metal_create_mock_device(A840BackendTransport backend, NSError **error)
{
    A840IokitTransport *transport = [[A840IokitTransport alloc] initWithBackend:backend];
    if (!transport) {
        if (error) *error = a840_metal_error(A840_RT_INVALID_ARG, @"Invalid mock backend");
        return nil;
    }
    A840MTLNativePipelineProvider *provider = [[A840MTLNativePipelineProvider alloc] init];
    if (!provider) {
        if (error) *error = a840_metal_error(A840_RT_OOM, @"Failed to create native pipeline provider");
        return nil;
    }
    return [[A840MTLDevice alloc] initWithTransport:transport
                                   pipelineProvider:provider error:error];
}
