/* SPDX-License-Identifier: MIT */
/* Standalone NezhaShaderCompiler iOS 27 AF_UNIX Daemon (W08-L2 + W12-L2).
 *
 * Pure C11, zero Vulkan/Turnip/bridge headers or symbols, Darwin/iOS 27
 * compatible (POSIX AF_UNIX, poll(2), pthread, sigaction, SO_NOSIGPIPE /
 * SIG_IGN, zero Linux-only headers or macros).
 *
 * Integrates:
 *   - L0 read-only precompiled A840PK01 pack.bin (--pack <path>)
 *   - L1 atomic corruption-proof LRU shared cache (--cache-dir <dir>,
 *     --max-cache-mb <N>, default 128 MiB) via A840SystemCacheStore
 *   - Multi-priority deduplicating compile service (backboardd FG_SYNC /
 *     P0_URGENT preempts BG_ASYNC and WARMUP_LOW) backed by real Mesa ir3
 *   - Offline deterministic 6-domain system pack.bin generator CLI
 *     (--build-system-pack <out_path>)
 */
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif

#include "a840_shader_compiler_ir3_backend.h"
#include "a840_shader_compiler_service.h"
#include "a840_system_cache_store.h"
#include "../pack/a840_system_pack_builder.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

enum {
    DAEMON_DEFAULT_WORKERS = 2u,
    DAEMON_DEFAULT_CACHE_ENTRIES = 1024u,
    DAEMON_DEFAULT_CACHE_BYTES = 64u * 1024u * 1024u,
    DAEMON_DEFAULT_MAX_DISK_MB = 128u,
    DAEMON_MAX_CLIENTS = 64u,
    DAEMON_POLL_MS = 50,
    DAEMON_BACKLOG = 32
};

#define DAEMON_DEFAULT_STACK_KEY UINT64_C(0x8400a84024a44601)

static volatile sig_atomic_t g_stop_requested = 0;

static void handle_stop_signal(int sig)
{
    (void)sig;
    g_stop_requested = 1;
}

typedef struct DaemonOptions {
    const char *socket_path;
    const char *pack_path;
    const char *cache_dir;
    const char *build_pack_path;
    uint32_t workers;
    size_t max_cache_bytes;
    uint64_t stack_key;
    bool once_mode;
    bool selftest_mode;
} DaemonOptions;

typedef struct DaemonCompileCtx {
    A840ScIr3Backend *backend;
    A840SystemCacheStore *cache_store;
} DaemonCompileCtx;

typedef struct ClientConn {
    int fd;
    pthread_mutex_t write_mutex;
    pthread_mutex_t state_mutex;
    pthread_cond_t state_cond;
    uint32_t pending_replies;
    bool closed;
    A840ScService *service;
    A840SystemCacheStore *cache_store;
    uint64_t stack_key;
    uint64_t abi_fingerprint;
    pthread_t thread;
    bool active;
} ClientConn;

typedef struct ReplyCtx {
    ClientConn *conn;
    bool track_pending;
} ReplyCtx;

static void configure_socket_darwin_safe(int fd)
{
    if (fd < 0)
        return;
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

static bool write_all_fd(int fd, const uint8_t *buf, size_t len)
{
    size_t sent = 0u;
    while (sent < len) {
        ssize_t n = write(fd, buf + sent, len - sent);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, DAEMON_POLL_MS);
            if (pr < 0 && errno != EINTR)
                return false;
            if (g_stop_requested)
                return false;
            continue;
        }
        return false;
    }
    return true;
}

static int read_exact_fd(int fd, uint8_t *buf, size_t len)
{
    size_t got = 0u;
    while (got < len) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, DAEMON_POLL_MS);
        if (pr < 0) {
            if (errno == EINTR) {
                if (g_stop_requested)
                    return -1;
                continue;
            }
            return -1;
        }
        if (pr == 0) {
            if (g_stop_requested)
                return -1;
            continue;
        }
        ssize_t n = read(fd, buf + got, len - got);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n == 0)
            return (got == 0u) ? 0 : -1;
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            continue;
        return -1;
    }
    return 1;
}

/* Wrapper compile callback: invokes real Mesa ir3 backend, then atomically
 * stores validated A840PR01 blob into the shared L1 LRU system cache store.
 */
static A840ScStatus daemon_compile_callback(void *user_ctx, uint32_t worker_id,
    const A840ScFrameHeader *request, const uint8_t *payload,
    uint8_t **out_record_blob, size_t *out_record_bytes)
{
    DaemonCompileCtx *ctx = (DaemonCompileCtx *)user_ctx;
    A840ScStatus st = a840_sc_ir3_compile_callback(ctx->backend, worker_id,
        request, payload, out_record_blob, out_record_bytes);
    if (st == A840_SC_OK && ctx->cache_store &&
        out_record_blob && *out_record_blob && out_record_bytes && *out_record_bytes > 0u) {
        (void)a840_system_cache_put_blob(ctx->cache_store, &request->pipeline_key,
            *out_record_blob, *out_record_bytes);
    }
    return st;
}

static void client_reply_callback(void *user_ctx, const uint8_t *frame,
    size_t frame_bytes)
{
    ReplyCtx *rctx = (ReplyCtx *)user_ctx;
    ClientConn *conn = rctx->conn;

    pthread_mutex_lock(&conn->write_mutex);
    if (!conn->closed && conn->fd >= 0 && frame && frame_bytes > 0u) {
        if (!write_all_fd(conn->fd, frame, frame_bytes))
            conn->closed = true;
    }
    pthread_mutex_unlock(&conn->write_mutex);

    if (rctx->track_pending) {
        pthread_mutex_lock(&conn->state_mutex);
        if (conn->pending_replies > 0u)
            --conn->pending_replies;
        if (conn->pending_replies == 0u)
            pthread_cond_broadcast(&conn->state_cond);
        pthread_mutex_unlock(&conn->state_mutex);
    }
    free(rctx);
}

/* Fast-path L0 pack.bin + L1 shared disk cache hit directly from the daemon
 * listener thread before touching the compile worker queue.
 */
static bool try_fast_cache_reply(ClientConn *conn, const uint8_t *frame,
    size_t frame_len)
{
    if (!conn->cache_store)
        return false;

    A840ScFrameHeader hdr;
    const uint8_t *payload = NULL;
    memset(&hdr, 0, sizeof(hdr));
    if (a840_sc_decode_frame(frame, frame_len, conn->stack_key,
                             conn->abi_fingerprint, &hdr, &payload) != A840_SC_OK)
        return false;

    if (hdr.msg_type != A840_SC_MSG_COMPILE_REQUEST &&
        hdr.msg_type != A840_SC_MSG_PREWARM_HINT)
        return false;

    uint8_t *blob = NULL;
    size_t blob_bytes = 0u;
    A840SystemCacheTier tier = A840_CACHE_TIER_MISS;
    if (a840_system_cache_lookup_blob(conn->cache_store, &hdr.pipeline_key,
                                      &blob, &blob_bytes, &tier) != A840_SYS_CACHE_OK)
        return false;

    A840ScFrameHeader reply_hdr;
    memset(&reply_hdr, 0, sizeof(reply_hdr));
    reply_hdr.magic = A840_SC_PROTO_MAGIC;
    reply_hdr.version = A840_SC_PROTO_VERSION;
    reply_hdr.msg_type = A840_SC_MSG_COMPILE_REPLY;
    reply_hdr.priority_class = hdr.priority_class;
    reply_hdr.stack_key = conn->stack_key;
    reply_hdr.abi_fingerprint = conn->abi_fingerprint;
    reply_hdr.pipeline_key = hdr.pipeline_key;
    reply_hdr.request_id = hdr.request_id;
    reply_hdr.client_pid = hdr.client_pid;
    reply_hdr.status = A840_SC_OK;
    reply_hdr.payload_bytes = (uint32_t)blob_bytes;

    size_t wire_cap = A840_SC_HEADER_BYTES + blob_bytes;
    uint8_t *wire = (uint8_t *)malloc(wire_cap);
    size_t wire_len = 0u;
    bool sent = false;
    if (wire && a840_sc_encode_frame(&reply_hdr, blob, wire, wire_cap, &wire_len) == A840_SC_OK) {
        pthread_mutex_lock(&conn->write_mutex);
        if (!conn->closed && conn->fd >= 0) {
            if (!write_all_fd(conn->fd, wire, wire_len))
                conn->closed = true;
            else
                sent = true;
        }
        pthread_mutex_unlock(&conn->write_mutex);
    }
    free(wire);
    free(blob);
    return sent;
}

static void *client_thread_main(void *arg)
{
    ClientConn *conn = (ClientConn *)arg;
    uint8_t hdr_buf[A840_SC_HEADER_BYTES];

    for (;;) {
        int r = read_exact_fd(conn->fd, hdr_buf, sizeof(hdr_buf));
        if (r <= 0)
            break;

        size_t total_len = 0u;
        A840ScStatus pst = a840_sc_peek_frame_length(hdr_buf, sizeof(hdr_buf), &total_len);
        if (pst != A840_SC_OK || total_len < A840_SC_HEADER_BYTES)
            break;

        uint8_t *frame = (uint8_t *)malloc(total_len);
        if (!frame)
            break;
        memcpy(frame, hdr_buf, sizeof(hdr_buf));

        if (total_len > A840_SC_HEADER_BYTES) {
            int br = read_exact_fd(conn->fd, frame + A840_SC_HEADER_BYTES,
                total_len - A840_SC_HEADER_BYTES);
            if (br <= 0) {
                free(frame);
                break;
            }
        }

        /* Fast L0 pack.bin / L1 shared disk cache hit path */
        if (try_fast_cache_reply(conn, frame, total_len)) {
            free(frame);
            continue;
        }

        uint32_t msg_type = (uint32_t)frame[8] |
                            ((uint32_t)frame[9] << 8) |
                            ((uint32_t)frame[10] << 16) |
                            ((uint32_t)frame[11] << 24);
        bool expects_reply = (msg_type == A840_SC_MSG_COMPILE_REQUEST ||
                              msg_type == A840_SC_MSG_PREWARM_HINT ||
                              msg_type == A840_SC_MSG_PING_STATUS);

        ReplyCtx *rctx = NULL;
        if (expects_reply) {
            rctx = (ReplyCtx *)calloc(1, sizeof(*rctx));
            if (!rctx) {
                free(frame);
                break;
            }
            rctx->conn = conn;
            rctx->track_pending = true;
            pthread_mutex_lock(&conn->state_mutex);
            ++conn->pending_replies;
            pthread_mutex_unlock(&conn->state_mutex);
        }

        A840ScStatus hst = a840_sc_service_handle_frame(conn->service,
            frame, total_len,
            expects_reply ? client_reply_callback : NULL,
            rctx);
        free(frame);

        if (expects_reply &&
            (hst == A840_SC_INVALID_ARG || hst == A840_SC_PROTO_ERROR ||
             hst == A840_SC_TRUNCATED || hst == A840_SC_PAYLOAD_TOO_LARGE ||
             hst == A840_SC_STACK_MISMATCH || hst == A840_SC_ABI_MISMATCH ||
             hst == A840_SC_HASH_MISMATCH || hst == A840_SC_RESERVED_NONZERO ||
             hst == A840_SC_UNKNOWN_PRIORITY || hst == A840_SC_UNKNOWN_MSG_TYPE)) {
            pthread_mutex_lock(&conn->state_mutex);
            if (conn->pending_replies > 0u)
                --conn->pending_replies;
            if (conn->pending_replies == 0u)
                pthread_cond_broadcast(&conn->state_cond);
            pthread_mutex_unlock(&conn->state_mutex);
            free(rctx);
            break;
        }
    }

    pthread_mutex_lock(&conn->state_mutex);
    while (conn->pending_replies > 0u)
        pthread_cond_wait(&conn->state_cond, &conn->state_mutex);
    pthread_mutex_unlock(&conn->state_mutex);

    pthread_mutex_lock(&conn->write_mutex);
    conn->closed = true;
    if (conn->fd >= 0) {
        (void)close(conn->fd);
        conn->fd = -1;
    }
    pthread_mutex_unlock(&conn->write_mutex);
    return NULL;
}

static const uint32_t k_selftest_compute_spv[] = {
    0x07230203u, 0x00010000u, 0x0008000au, 0x00000006u, 0x00000000u,
    0x00020011u, 0x00000001u,
    0x0003000eu, 0x00000000u, 0x00000001u,
    0x0005000fu, 0x00000005u, 0x00000004u, 0x6e69616du, 0x00000000u,
    0x00060010u, 0x00000004u, 0x00000011u, 0x00000001u, 0x00000001u, 0x00000001u,
    0x00020013u, 0x00000002u,
    0x00030021u, 0x00000003u, 0x00000002u,
    0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u,
    0x000200f8u, 0x00000005u,
    0x000100fdu,
    0x00010038u
};

typedef struct SelftestResult {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    bool done;
    A840ScStatus status;
    uint8_t *blob;
    size_t bytes;
} SelftestResult;

static void selftest_completion(void *user_ctx, const A840ScFrameHeader *reply_hdr,
    const uint8_t *record_blob, size_t record_bytes)
{
    SelftestResult *res = (SelftestResult *)user_ctx;
    pthread_mutex_lock(&res->mutex);
    res->status = (A840ScStatus)reply_hdr->status;
    if (res->status == A840_SC_OK && record_blob && record_bytes > 0u) {
        res->blob = (uint8_t *)malloc(record_bytes);
        if (res->blob) {
            memcpy(res->blob, record_blob, record_bytes);
            res->bytes = record_bytes;
        } else {
            res->status = A840_SC_OOM;
        }
    }
    res->done = true;
    pthread_cond_signal(&res->cond);
    pthread_mutex_unlock(&res->mutex);
}

static A840SystemCacheStore *create_daemon_cache_store(const DaemonOptions *opts,
    uint64_t abi_fp)
{
    if (!opts->pack_path && !opts->cache_dir)
        return NULL;
    A840SystemCacheConfig ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.stack_key = opts->stack_key;
    ccfg.abi_fingerprint = abi_fp;
    ccfg.role = A840_CACHE_ROLE_RENDER_SERVER;
    ccfg.pack_path = opts->pack_path;
    ccfg.shared_cache_dir = opts->cache_dir;
    ccfg.max_cache_bytes = opts->max_cache_bytes;
    ccfg.isolate_by_abi = true;
    ccfg.quarantine_corrupt = true;

    A840SystemCacheStore *store = NULL;
    A840SystemCacheStatus cst = a840_system_cache_create(&ccfg, &store);
    if (cst != A840_SYS_CACHE_OK) {
        fprintf(stderr, "NezhaShaderCompiler: cache store init failed: %s\n",
                a840_system_cache_status_string(cst));
        return NULL;
    }
    return store;
}

static int run_build_system_pack(const DaemonOptions *opts)
{
    const uint64_t abi_fp = a840_compile_abi_fingerprint();
    A840SystemPackBuildConfig bcfg;
    memset(&bcfg, 0, sizeof(bcfg));
    bcfg.stack_key = opts->stack_key;
    bcfg.abi_fingerprint = abi_fp;
    bcfg.tier = 0u;
    bcfg.domain_mask = A840_SYSDOMAIN_ALL_MASK;
    bcfg.attach_sds_blocks = true;
    bcfg.verify_after_build = true;
    bcfg.bench_iters = 200u;

    A840SystemPackBuildReport rep;
    memset(&rep, 0, sizeof(rep));
    A840SystemPackStatus st = a840_system_pack_build_to_file(&bcfg,
        opts->build_pack_path, &rep);
    if (st != A840_SYSPACK_OK) {
        fprintf(stderr, "NezhaShaderCompiler --build-system-pack failed: %s\n",
                a840_system_pack_status_string(st));
        return EXIT_FAILURE;
    }

    char hex[65];
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0u; i < 32u; ++i) {
        hex[i * 2u] = digits[(rep.pack_sha256[i] >> 4) & 0xfu];
        hex[i * 2u + 1u] = digits[rep.pack_sha256[i] & 0xfu];
    }
    hex[64] = '\0';

    printf("PASS NezhaShaderCompiler --build-system-pack: entries=%u stages=%u "
           "fbfetch=%u xr10=%u/%u sds=%u ubo1=%u bytes=%zu p99_us=%.3f sha256=%s\n",
           rep.total_entries, rep.total_stages, rep.fbfetch_stages,
           rep.xr10_safe_entries, rep.xr10_checked_entries,
           rep.sds_attached_stages, rep.unbound_ubo_block1_count,
           rep.pack_bytes, rep.lookup_p99_us, hex);
    return EXIT_SUCCESS;
}

static int run_selftest(const DaemonOptions *opts)
{
    const uint64_t abi_fp = a840_compile_abi_fingerprint();
    A840SystemCacheStore *cache_store = create_daemon_cache_store(opts, abi_fp);
    if ((opts->pack_path || opts->cache_dir) && !cache_store)
        return EXIT_FAILURE;

    A840ScIr3BackendConfig bcfg;
    memset(&bcfg, 0, sizeof(bcfg));
    bcfg.stack_key = opts->stack_key;
    bcfg.abi_fingerprint = abi_fp;
    bcfg.default_compile_flags = A840_COMPILE_FLAG_EARLY_PREAMBLE;
    bcfg.enable_translate = true;

    A840ScIr3Backend *backend = NULL;
    A840ScStatus st = a840_sc_ir3_backend_create(&bcfg, &backend);
    if (st != A840_SC_OK) {
        a840_system_cache_destroy(cache_store);
        fprintf(stderr, "NezhaShaderCompiler selftest: backend_create failed: %s\n",
                a840_sc_status_string(st));
        return EXIT_FAILURE;
    }

    DaemonCompileCtx cctx;
    cctx.backend = backend;
    cctx.cache_store = cache_store;

    A840ScServiceConfig scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.stack_key = opts->stack_key;
    scfg.abi_fingerprint = abi_fp;
    scfg.worker_count = opts->workers;
    scfg.mem_cache_entries = 64u;
    scfg.mem_cache_bytes = 4u * 1024u * 1024u;
    scfg.disk_cache_dir = NULL;
    scfg.compile_fn = daemon_compile_callback;
    scfg.user_ctx = &cctx;

    A840ScService *svc = NULL;
    st = a840_sc_service_create(&scfg, &svc);
    if (st != A840_SC_OK) {
        a840_sc_ir3_backend_destroy(backend);
        a840_system_cache_destroy(cache_store);
        fprintf(stderr, "NezhaShaderCompiler selftest: service_create failed: %s\n",
                a840_sc_status_string(st));
        return EXIT_FAILURE;
    }

    A840ScIr3CompilePayload p;
    memset(&p, 0, sizeof(p));
    p.magic = A840_SC_IR3_PAYLOAD_MAGIC;
    p.version = A840_SC_IR3_PAYLOAD_VERSION;
    p.pipeline_kind = A840_SC_IR3_PIPELINE_COMPUTE;
    p.source_kind = A840_SC_IR3_SRC_SPIRV;
    p.compile_flags = A840_COMPILE_FLAG_EARLY_PREAMBLE;
    p.sample_count = 1u;
    p.local_size[0] = 1u;
    p.local_size[1] = 1u;
    p.local_size[2] = 1u;
    p.stage0_bytes = (uint32_t)sizeof(k_selftest_compute_spv);
    memcpy(p.entry_name, "main", 5u);

    uint8_t encoded[A840_SC_IR3_PAYLOAD_HEADER_BYTES + sizeof(k_selftest_compute_spv)];
    size_t encoded_len = 0u;
    st = a840_sc_ir3_payload_encode(&p, k_selftest_compute_spv, NULL,
        encoded, sizeof(encoded), &encoded_len);
    if (st != A840_SC_OK) {
        a840_sc_service_destroy(svc);
        a840_sc_ir3_backend_destroy(backend);
        a840_system_cache_destroy(cache_store);
        fprintf(stderr, "NezhaShaderCompiler selftest: payload_encode failed\n");
        return EXIT_FAILURE;
    }

    A840PipelineKey key;
    st = a840_sc_ir3_payload_key(encoded, encoded_len, &key);
    if (st != A840_SC_OK) {
        a840_sc_service_destroy(svc);
        a840_sc_ir3_backend_destroy(backend);
        a840_system_cache_destroy(cache_store);
        return EXIT_FAILURE;
    }

    A840ScFrameHeader req;
    memset(&req, 0, sizeof(req));
    req.magic = A840_SC_PROTO_MAGIC;
    req.version = A840_SC_PROTO_VERSION;
    req.msg_type = A840_SC_MSG_COMPILE_REQUEST;
    req.priority_class = A840_SC_PRIO_FG_SYNC;
    req.stack_key = opts->stack_key;
    req.abi_fingerprint = abi_fp;
    req.pipeline_key = key;
    req.request_id = 1u;
    req.client_pid = (uint32_t)getpid();
    req.payload_bytes = (uint32_t)encoded_len;

    SelftestResult res;
    memset(&res, 0, sizeof(res));
    pthread_mutex_init(&res.mutex, NULL);
    pthread_cond_init(&res.cond, NULL);

    st = a840_sc_service_submit(svc, &req, encoded, selftest_completion, &res);
    if (st == A840_SC_OK) {
        pthread_mutex_lock(&res.mutex);
        while (!res.done)
            pthread_cond_wait(&res.cond, &res.mutex);
        pthread_mutex_unlock(&res.mutex);
    }

    int exit_code = EXIT_FAILURE;
    if (st == A840_SC_OK && res.status == A840_SC_OK && res.blob && res.bytes > 0u) {
        A840PipelineRecord rec;
        memset(&rec, 0, sizeof(rec));
        A840RecordStatus rst = a840_record_deserialize(res.blob, res.bytes,
            opts->stack_key, abi_fp, &key, &rec);
        bool cache_ok = true;
        if (cache_store && opts->cache_dir) {
            A840PipelineRecord cached;
            memset(&cached, 0, sizeof(cached));
            A840SystemCacheTier tier = A840_CACHE_TIER_MISS;
            if (a840_system_cache_lookup(cache_store, &key, &cached, &tier) != A840_SYS_CACHE_OK ||
                tier != A840_CACHE_TIER_L1_SHARED) {
                cache_ok = false;
            }
            a840_record_free(&cached);
        }
        if (rst == A840_RECORD_OK && rec.stage_count == 1u &&
            rec.stages[0].isa_dwords > 0u && cache_ok) {
            printf("PASS NezhaShaderCompiler --self-test: A840PR01=%zu bytes, "
                   "isa_dwords=%u, workers=%u, pack=%s, abi=0x%016" PRIx64 "\n",
                   res.bytes, rec.stages[0].isa_dwords, opts->workers,
                   (cache_store && a840_system_cache_has_pack(cache_store)) ? "mounted" : "none",
                   abi_fp);
            exit_code = EXIT_SUCCESS;
        }
        a840_record_free(&rec);
    } else {
        fprintf(stderr, "NezhaShaderCompiler selftest failed: submit=%s reply=%s\n",
                a840_sc_status_string(st), a840_sc_status_string(res.status));
    }

    free(res.blob);
    pthread_cond_destroy(&res.cond);
    pthread_mutex_destroy(&res.mutex);
    a840_sc_service_destroy(svc);
    a840_sc_ir3_backend_destroy(backend);
    a840_system_cache_destroy(cache_store);
    return exit_code;
}

static bool parse_u32(const char *s, uint32_t *out)
{
    if (!s || !s[0])
        return false;
    errno = 0;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 0);
    if (errno != 0 || !end || *end != '\0' || v > UINT32_MAX)
        return false;
    *out = (uint32_t)v;
    return true;
}

static bool parse_u64(const char *s, uint64_t *out)
{
    if (!s || !s[0])
        return false;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno != 0 || !end || *end != '\0')
        return false;
    *out = (uint64_t)v;
    return true;
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s [--socket <unix_path>] [--pack <pack.bin>] [--cache-dir <dir>]\n"
        "          [--max-cache-mb <N>] [--workers <1..8>] [--stack-key <u64>]\n"
        "          [--once] [--self-test] [--build-system-pack <out_pack.bin>]\n",
        prog);
}

static int create_unix_listener(const char *socket_path)
{
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    size_t plen = strlen(socket_path);
    if (plen == 0u || plen >= sizeof(addr.sun_path)) {
        fprintf(stderr, "NezhaShaderCompiler: socket path invalid or too long\n");
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("NezhaShaderCompiler: socket");
        return -1;
    }
    configure_socket_darwin_safe(fd);

    (void)unlink(socket_path);
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, socket_path, plen + 1u);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("NezhaShaderCompiler: bind");
        (void)close(fd);
        return -1;
    }
    (void)chmod(socket_path, 0600);
    if (listen(fd, DAEMON_BACKLOG) != 0) {
        perror("NezhaShaderCompiler: listen");
        (void)close(fd);
        (void)unlink(socket_path);
        return -1;
    }
    return fd;
}


/* sys031 (UniXNU e23dc5a / 471976d): Apple IconServices persists rendered icon bitmaps on
 * Data27 across boots, so icons rendered by an older GPU build stay corrupted after the
 * driver is fixed. Once per build stamp, clear ONLY the IconServices render caches (never
 * user data) and prepare a world-writable persistent disk IR3 cache dir on Data27. */
#if defined(__APPLE__)
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
#endif

#define A840_ICON_CACHE_BUILD_ID "a840-sys036-icon-refresh-v6"

static void a840_sc_report_console_and_iokit(const char *line)
{
    if (!line || !line[0]) return;
    fprintf(stderr, "%s\n", line);
    int cfd = open("/dev/console", O_WRONLY | O_NOCTTY);
    if (cfd >= 0) {
        size_t len = strlen(line);
        if (write(cfd, line, len) < 0) {}
        if (write(cfd, "\n", 1u) < 0) {}
        (void)close(cfd);
    }
#if defined(__APPLE__)
    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_LOCAL);
    if (iokit) {
        typedef void *(*MatchFn)(const char *);
        typedef unsigned (*GetSvcFn)(unsigned, void *);
        typedef int (*OpenFn)(unsigned, unsigned, uint32_t, unsigned *);
        typedef int (*CloseFn)(unsigned);
        MatchFn matchFn = (MatchFn)dlsym(iokit, "IOServiceMatching");
        GetSvcFn getSvcFn = (GetSvcFn)dlsym(iokit, "IOServiceGetMatchingService");
        OpenFn openFn = (OpenFn)dlsym(iokit, "IOServiceOpen");
        CloseFn closeFn = (CloseFn)dlsym(iokit, "IOServiceClose");
        if (matchFn && getSvcFn && openFn && closeFn) {
            void *matching = matchFn("IOAcceleratorES");
            unsigned svc = matching ? getSvcFn(0u, matching) : 0u;
            if (svc) {
                unsigned conn = 0u;
                if (openFn(svc, mach_task_self(), 0x4147C02Eu, &conn) == 0 && conn) {
                    (void)closeFn(conn);
                }
                size_t slen = strnlen(line, 88u);
                for (size_t i = 0u; i < slen; i += 2u) {
                    unsigned a = ((unsigned char)line[i]) & 0x7fu;
                    unsigned b = (i + 1u < slen) ? (((unsigned char)line[i + 1u]) & 0x7fu) : 0u;
                    conn = 0u;
                    if (openFn(svc, mach_task_self(), 0x41478000u | (a << 7u) | b, &conn) == 0 && conn) {
                        (void)closeFn(conn);
                    }
                }
            }
        }
        (void)dlclose(iokit);
    }
#endif
}

static unsigned a840_sc_pkill_proc(const char *proc_name)
{
#if defined(__APPLE__)
    if (!proc_name || !proc_name[0]) return 0u;
    char *argv_pkill[] = { (char *)"/usr/bin/pkill", (char *)"-TERM", (char *)"-x", (char *)proc_name, NULL };
    pid_t pid = 0;
    if (posix_spawn(&pid, "/usr/bin/pkill", NULL, NULL, argv_pkill, environ) == 0 && pid > 0) {
        int st = 0;
        (void)waitpid(pid, &st, 0);
        return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 1u : 0u;
    }
#else
    (void)proc_name;
#endif
    return 0u;
}

static void a840_mkdir_p_mode(const char *path, mode_t mode)
{
    char buf[PATH_MAX];
    size_t len = strlen(path);
    if (len == 0u || len >= sizeof(buf)) return;
    memcpy(buf, path, len + 1u);
    for (size_t i = 1u; i < len; ++i) {
        if (buf[i] == '/') {
            buf[i] = '\0';
            (void)mkdir(buf, 0755);
            buf[i] = '/';
        }
    }
    (void)mkdir(buf, mode);
    (void)chmod(buf, mode);
}

static uint32_t a840_rm_tree_bounded(const char *path, unsigned depth)
{
    struct stat st;
    if (depth > 8u || lstat(path, &st) != 0) return 0u;
    if (!S_ISDIR(st.st_mode)) {
        return (unlink(path) == 0) ? 1u : 0u;
    }
    uint32_t removed = 0u;
    DIR *dir = opendir(path);
    if (dir) {
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            char child[PATH_MAX];
            int n = snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
            if (n > 0 && (size_t)n < sizeof(child)) {
                removed += a840_rm_tree_bounded(child, depth + 1u);
            }
        }
        (void)closedir(dir);
    }
    if (rmdir(path) == 0) removed++;
    return removed;
}

static bool a840_strcasestr_ascii(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; ++p) {
        size_t i = 0u;
        while (i < nlen && p[i]) {
            unsigned char ca = (unsigned char)p[i];
            unsigned char cb = (unsigned char)needle[i];
            if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
            if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
            if (ca != cb) break;
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

static bool a840_name_is_icon_cache_entry(const char *name)
{
    return a840_strcasestr_ascii(name, "icon") ||
           a840_strcasestr_ascii(name, "springboard") ||
           a840_strcasestr_ascii(name, "mappedimagecache") ||
           a840_strcasestr_ascii(name, "imagecache");
}

static uint32_t a840_wipe_icon_cache_parent(const char *parent_dir, uint32_t *logged_dirs,
                                            char *summary_buf, size_t summary_cap)
{
    DIR *dir = opendir(parent_dir);
    if (!dir) return 0u;
    uint32_t total = 0u;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (!a840_name_is_icon_cache_entry(de->d_name)) continue;
        char full[PATH_MAX];
        int n = snprintf(full, sizeof(full), "%s/%s", parent_dir, de->d_name);
        if (n <= 0 || (size_t)n >= sizeof(full)) continue;
        uint32_t rm = a840_rm_tree_bounded(full, 0u);
        total += rm;
        if (rm > 0u) {
            if (logged_dirs) (*logged_dirs)++;
            if (summary_buf && summary_cap > 4u) {
                size_t cur = strlen(summary_buf);
                if (cur + 12u < summary_cap) {
                    const char *name = de->d_name;
                    if (strncmp(name, "com.apple.", 10u) == 0) name += 10u;
                    (void)snprintf(summary_buf + cur, summary_cap - cur, "%s%.12s:%u",
                                   cur > 0u ? "," : "", name, rm);
                }
            }
        }
    }
    (void)closedir(dir);
    return total;
}

#if defined(__APPLE__)
/* sys037: zero-overhead root-daemon full-system CPU top profiler (every 15s) using XNU
 * proc_listallpids / proc_pidinfo(PROC_PIDTASKINFO) / proc_name resolved via dlsym so
 * iOS arm64e SDK builds cleanly with zero private headers. */
typedef struct {
    uint64_t pti_virtual_size;
    uint64_t pti_resident_size;
    uint64_t pti_total_user;
    uint64_t pti_total_system;
    uint64_t pti_threads_user;
    uint64_t pti_threads_system;
    int32_t  pti_policy;
    int32_t  pti_faults;
    int32_t  pti_pageins;
    int32_t  pti_cow_faults;
    int32_t  pti_messages_sent;
    int32_t  pti_messages_received;
    int32_t  pti_syscalls_mach;
    int32_t  pti_syscalls_unix;
    int32_t  pti_csw;
    int32_t  pti_threadnum;
    int32_t  pti_numrunning;
    int32_t  pti_priority;
} A840ProcTaskInfo;

typedef struct {
    int32_t pid;
    uint64_t cpu_ns;
} A840TopPrevEntry;

static void a840_top_sample_if_due(void)
{
    typedef int (*listallpids_fn)(void *, int);
    typedef int (*pidinfo_fn)(int, int, uint64_t, void *, int);
    typedef int (*procname_fn)(int, void *, uint32_t);
    static int s_init = 0;
    static listallpids_fn s_list = NULL;
    static pidinfo_fn s_info = NULL;
    static procname_fn s_name = NULL;
    static mach_timebase_info_data_t s_tb = {1u, 1u};
    static uint64_t s_prev_wall_ns = 0u;
    static A840TopPrevEntry s_prev[1024];
    static size_t s_prev_count = 0u;

    if (!s_init) {
        s_init = 1;
        s_list = (listallpids_fn)dlsym(RTLD_DEFAULT, "proc_listallpids");
        s_info = (pidinfo_fn)dlsym(RTLD_DEFAULT, "proc_pidinfo");
        s_name = (procname_fn)dlsym(RTLD_DEFAULT, "proc_name");
        if (mach_timebase_info(&s_tb) != KERN_SUCCESS || s_tb.denom == 0u) {
            s_tb.numer = 1u;
            s_tb.denom = 1u;
        }
    }
    if (!s_list || !s_info || !s_name) return;

    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return;
    const uint64_t now_ns = (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
    if (s_prev_wall_ns != 0u && now_ns >= s_prev_wall_ns &&
        (now_ns - s_prev_wall_ns) < UINT64_C(10000000000)) {
        return;
    }
    const uint64_t wall_ns = (s_prev_wall_ns != 0u && now_ns > s_prev_wall_ns)
                             ? (now_ns - s_prev_wall_ns) : 0u;

    int32_t pids[1024];
    /* proc_listallpids() returns NUMBER OF PIDS (not bytes!) on Darwin. */
    int ncount = s_list(pids, (int)sizeof(pids));
    if (ncount <= 0) return;
    size_t npids = (size_t)ncount;
    if (npids > 1024u) npids = 1024u;

    A840TopPrevEntry cur[1024];
    size_t cur_count = 0u;
    int32_t top_pid[4] = {-1, -1, -1, -1};
    uint64_t top_ns[4] = {0u, 0u, 0u, 0u};
    uint64_t sum_user_ns = 0u;
    uint64_t kern_delta_ns = 0u;

    for (size_t i = 0u; i < npids; ++i) {
        int32_t pid = pids[i];
        if (pid < 0) continue;
        A840ProcTaskInfo ti;
        memset(&ti, 0, sizeof(ti));
        int r = s_info(pid, 4 /* PROC_PIDTASKINFO */, 0u, &ti, (int)sizeof(ti));
        if (r < (int)sizeof(ti)) continue;
        const uint64_t raw_ticks = ti.pti_total_user + ti.pti_total_system;
        const uint64_t cpu_ns = (raw_ticks / (uint64_t)s_tb.denom) * (uint64_t)s_tb.numer +
                                ((raw_ticks % (uint64_t)s_tb.denom) * (uint64_t)s_tb.numer) / (uint64_t)s_tb.denom;
        if (cur_count < 1024u) {
            cur[cur_count].pid = pid;
            cur[cur_count].cpu_ns = cpu_ns;
            cur_count++;
        }
        if (wall_ns == 0u) continue;
        uint64_t prev_cpu = 0u;
        int found = 0;
        for (size_t j = 0u; j < s_prev_count; ++j) {
            if (s_prev[j].pid == pid) {
                prev_cpu = s_prev[j].cpu_ns;
                found = 1;
                break;
            }
        }
        uint64_t delta = found ? ((cpu_ns >= prev_cpu) ? (cpu_ns - prev_cpu) : 0u) : cpu_ns;
        if (pid == 0) {
            kern_delta_ns = delta;
            continue;
        }
        sum_user_ns += delta;
        for (int k = 0; k < 4; ++k) {
            if (delta > top_ns[k]) {
                for (int m = 3; m > k; --m) {
                    top_ns[m] = top_ns[m - 1];
                    top_pid[m] = top_pid[m - 1];
                }
                top_ns[k] = delta;
                top_pid[k] = pid;
                break;
            }
        }
    }

    if (wall_ns > 0u) {
        const uint64_t u_pct = (sum_user_ns * 100u) / wall_ns;
        const uint64_t k_pct = (kern_delta_ns * 100u) / wall_ns;
        char n0[24] = "-", n1[24] = "-", n2[24] = "-", n3[24] = "-";
        char *names[4] = {n0, n1, n2, n3};
        uint64_t pcts[4] = {0u, 0u, 0u, 0u};
        for (int k = 0; k < 4; ++k) {
            if (top_pid[k] > 0) {
                char tmp[64];
                memset(tmp, 0, sizeof(tmp));
                if (s_name(top_pid[k], tmp, (uint32_t)sizeof(tmp)) > 0 && tmp[0]) {
                    snprintf(names[k], 24u, "%.9s", tmp);
                } else {
                    snprintf(names[k], 24u, "p%d", top_pid[k]);
                }
                pcts[k] = (top_ns[k] * 100u) / wall_ns;
            }
        }
        char msg[120];
        snprintf(msg, sizeof(msg), "A840TOP %zu/%zu u=%llu k=%llu %s(%d):%llu %s(%d):%llu %s(%d):%llu %s(%d):%llu",
                 cur_count, npids, (unsigned long long)u_pct, (unsigned long long)k_pct,
                 n0, top_pid[0], (unsigned long long)pcts[0],
                 n1, top_pid[1], (unsigned long long)pcts[1],
                 n2, top_pid[2], (unsigned long long)pcts[2],
                 n3, top_pid[3], (unsigned long long)pcts[3]);
        a840_sc_report_console_and_iokit(msg);
    }

    memcpy(s_prev, cur, cur_count * sizeof(A840TopPrevEntry));
    s_prev_count = cur_count;
    s_prev_wall_ns = now_ns;
}
#endif

static void a840_refresh_stale_icon_caches_once(void)
{
    a840_mkdir_p_mode("/private/var/db/unixnu", 0755);
    a840_mkdir_p_mode("/private/var/db/unixnu/a840-pipe-v2", 0777);

    const char *stamp_path = "/private/var/db/unixnu/a840-icon-cache-build";
    char cur[128];
    memset(cur, 0, sizeof(cur));
    int fd = open(stamp_path, O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, cur, sizeof(cur) - 1u);
        (void)close(fd);
        if (n > 0) {
            while (n > 0 && (cur[n - 1] == '\n' || cur[n - 1] == '\r')) cur[--n] = '\0';
            if (strcmp(cur, A840_ICON_CACHE_BUILD_ID) == 0) {
                char msg[96];
                snprintf(msg, sizeof(msg), "A840ICONCACHE refreshed=0 build=%s", A840_ICON_CACHE_BUILD_ID);
                a840_sc_report_console_and_iokit(msg);
                return;
            }
        }
    }

    uint32_t removed = 0u;
    uint32_t logged_dirs = 0u;
    char dir_summary[48];
    dir_summary[0] = '\0';
    static const char *const kCacheParents[] = {
        "/Library/Caches",
        "/private/var/mobile/Library/Caches"
    };
    for (size_t i = 0u; i < sizeof(kCacheParents) / sizeof(kCacheParents[0]); ++i) {
        removed += a840_wipe_icon_cache_parent(kCacheParents[i], &logged_dirs, dir_summary, sizeof(dir_summary));
    }

    static const char *const kContainerRoots[] = {
        "/private/var/containers/Shared/SystemGroup",
        "/private/var/containers/Data/System"
    };
    for (size_t r = 0u; r < sizeof(kContainerRoots) / sizeof(kContainerRoots[0]); ++r) {
        DIR *sg = opendir(kContainerRoots[r]);
        if (!sg) continue;
        struct dirent *de;
        while ((de = readdir(sg)) != NULL) {
            if (de->d_name[0] == '.') continue;
            char p[PATH_MAX];
            int n = snprintf(p, sizeof(p), "%s/%s/Library/Caches", kContainerRoots[r], de->d_name);
            if (n > 0 && (size_t)n < sizeof(p)) {
                removed += a840_wipe_icon_cache_parent(p, &logged_dirs, dir_summary, sizeof(dir_summary));
            }
        }
        (void)closedir(sg);
    }

    DIR *vf = opendir("/private/var/folders");
    if (vf) {
        struct dirent *d1;
        while ((d1 = readdir(vf)) != NULL) {
            if (d1->d_name[0] == '.') continue;
            if (strcmp(d1->d_name, "zz") == 0) continue;
            char p1[PATH_MAX];
            int n1 = snprintf(p1, sizeof(p1), "/private/var/folders/%s", d1->d_name);
            if (n1 <= 0 || (size_t)n1 >= sizeof(p1)) continue;
            DIR *sub1 = opendir(p1);
            if (!sub1) continue;
            struct dirent *d2;
            while ((d2 = readdir(sub1)) != NULL) {
                if (d2->d_name[0] == '.') continue;
                char p2[PATH_MAX];
                int n2 = snprintf(p2, sizeof(p2), "%s/%s/C", p1, d2->d_name);
                if (n2 > 0 && (size_t)n2 < sizeof(p2)) {
                    removed += a840_wipe_icon_cache_parent(p2, &logged_dirs, dir_summary, sizeof(dir_summary));
                }
            }
            (void)closedir(sub1);
        }
        (void)closedir(vf);
    }

    unsigned killed = 0u;
    if (removed > 0u) {
        killed += a840_sc_pkill_proc("iconservicesagent");
        killed += a840_sc_pkill_proc("iconservicesd");
    }

    int wfd = open(stamp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (wfd >= 0) {
        const char line[] = A840_ICON_CACHE_BUILD_ID "\n";
        if (write(wfd, line, sizeof(line) - 1u) < 0) {}
        (void)close(wfd);
    }
    char msg[96];
    snprintf(msg, sizeof(msg), "A840ICONCACHE rm=%u k=%u d=%u [%.40s] s36",
             removed, killed, logged_dirs, dir_summary[0] ? dir_summary : "none");
    a840_sc_report_console_and_iokit(msg);
}

int main(int argc, char **argv)
{
    DaemonOptions opts;
    memset(&opts, 0, sizeof(opts));
    opts.workers = DAEMON_DEFAULT_WORKERS;
    opts.stack_key = DAEMON_DEFAULT_STACK_KEY;
    opts.max_cache_bytes = (size_t)DAEMON_DEFAULT_MAX_DISK_MB * 1024u * 1024u;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            opts.socket_path = argv[++i];
        } else if (strcmp(argv[i], "--pack") == 0 && i + 1 < argc) {
            opts.pack_path = argv[++i];
        } else if (strcmp(argv[i], "--cache-dir") == 0 && i + 1 < argc) {
            opts.cache_dir = argv[++i];
        } else if (strcmp(argv[i], "--max-cache-mb") == 0 && i + 1 < argc) {
            uint32_t mb = 0u;
            if (!parse_u32(argv[++i], &mb) || mb == 0u || mb > 4096u) {
                fprintf(stderr, "NezhaShaderCompiler: --max-cache-mb must be in 1..4096\n");
                return EXIT_FAILURE;
            }
            opts.max_cache_bytes = (size_t)mb * 1024u * 1024u;
        } else if (strcmp(argv[i], "--max-cache-bytes") == 0 && i + 1 < argc) {
            uint64_t b = 0u;
            if (!parse_u64(argv[++i], &b) || b == 0u) {
                fprintf(stderr, "NezhaShaderCompiler: --max-cache-bytes must be nonzero\n");
                return EXIT_FAILURE;
            }
            opts.max_cache_bytes = (size_t)b;
        } else if (strcmp(argv[i], "--workers") == 0 && i + 1 < argc) {
            if (!parse_u32(argv[++i], &opts.workers) ||
                opts.workers < A840_SC_MIN_WORKERS ||
                opts.workers > A840_SC_MAX_WORKERS) {
                fprintf(stderr, "NezhaShaderCompiler: --workers must be in 1..8\n");
                return EXIT_FAILURE;
            }
        } else if (strcmp(argv[i], "--stack-key") == 0 && i + 1 < argc) {
            if (!parse_u64(argv[++i], &opts.stack_key) || opts.stack_key == 0u) {
                fprintf(stderr, "NezhaShaderCompiler: --stack-key must be nonzero u64\n");
                return EXIT_FAILURE;
            }
        } else if (strcmp(argv[i], "--build-system-pack") == 0 && i + 1 < argc) {
            opts.build_pack_path = argv[++i];
        } else if (strcmp(argv[i], "--once") == 0) {
            opts.once_mode = true;
        } else if (strcmp(argv[i], "--self-test") == 0 || strcmp(argv[i], "--selftest") == 0) {
            opts.selftest_mode = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        } else {
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_stop_signal;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)signal(SIGPIPE, SIG_IGN);

    if (opts.build_pack_path)
        return run_build_system_pack(&opts);

    if (opts.selftest_mode)
        return run_selftest(&opts);

    if (!opts.once_mode)
        a840_refresh_stale_icon_caches_once();

    if (!opts.socket_path || !opts.socket_path[0]) {
        fprintf(stderr,
                "NezhaShaderCompiler: --socket <unix_path>, --self-test, or --build-system-pack is required\n");
        return EXIT_FAILURE;
    }

    const uint64_t abi_fp = a840_compile_abi_fingerprint();
    A840SystemCacheStore *cache_store = create_daemon_cache_store(&opts, abi_fp);
    if (!cache_store && opts.pack_path) {
        fprintf(stderr, "NezhaShaderCompiler: retrying without --pack (%s) after ABI/load mismatch\n",
                opts.pack_path);
        DaemonOptions fallback_opts = opts;
        fallback_opts.pack_path = NULL;
        cache_store = create_daemon_cache_store(&fallback_opts, abi_fp);
    }
    if (opts.cache_dir && !cache_store) {
        a840_sc_report_console_and_iokit("A840SC cache_store_init_failed fallback=memonly");
    }

    A840ScIr3BackendConfig bcfg;
    memset(&bcfg, 0, sizeof(bcfg));
    bcfg.stack_key = opts.stack_key;
    bcfg.abi_fingerprint = abi_fp;
    bcfg.default_compile_flags = A840_COMPILE_FLAG_EARLY_PREAMBLE;
    bcfg.enable_translate = true;

    A840ScIr3Backend *backend = NULL;
    A840ScStatus st = a840_sc_ir3_backend_create(&bcfg, &backend);
    if (st != A840_SC_OK) {
        fprintf(stderr, "NezhaShaderCompiler: backend init failed: %s\n",
                a840_sc_status_string(st));
        a840_system_cache_destroy(cache_store);
        return EXIT_FAILURE;
    }

    DaemonCompileCtx cctx;
    cctx.backend = backend;
    cctx.cache_store = cache_store;

    A840ScServiceConfig scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.stack_key = opts.stack_key;
    scfg.abi_fingerprint = abi_fp;
    scfg.worker_count = opts.workers;
    scfg.mem_cache_entries = DAEMON_DEFAULT_CACHE_ENTRIES;
    scfg.mem_cache_bytes = DAEMON_DEFAULT_CACHE_BYTES;
    scfg.disk_cache_dir = NULL;
    scfg.compile_fn = daemon_compile_callback;
    scfg.user_ctx = &cctx;

    A840ScService *svc = NULL;
    st = a840_sc_service_create(&scfg, &svc);
    if (st != A840_SC_OK) {
        fprintf(stderr, "NezhaShaderCompiler: service init failed: %s\n",
                a840_sc_status_string(st));
        a840_sc_ir3_backend_destroy(backend);
        a840_system_cache_destroy(cache_store);
        return EXIT_FAILURE;
    }

    int listen_fd = create_unix_listener(opts.socket_path);
    if (listen_fd < 0) {
        char smsg[96];
        snprintf(smsg, sizeof(smsg), "A840SC sock_fail e=%d try=/tmp", errno);
        a840_sc_report_console_and_iokit(smsg);
        opts.socket_path = "/tmp/org.unixnu.nezha.shader-compiler.sock";
        listen_fd = create_unix_listener(opts.socket_path);
    }
    if (listen_fd < 0) {
        char smsg[96];
        snprintf(smsg, sizeof(smsg), "A840SC sock_tmp_fail e=%d", errno);
        a840_sc_report_console_and_iokit(smsg);
        a840_sc_service_destroy(svc);
        a840_sc_ir3_backend_destroy(backend);
        a840_system_cache_destroy(cache_store);
        return EXIT_FAILURE;
    }
    a840_sc_report_console_and_iokit("A840SC READY");

    ClientConn *clients = (ClientConn *)calloc(DAEMON_MAX_CLIENTS, sizeof(ClientConn));
    if (!clients) {
        (void)close(listen_fd);
        (void)unlink(opts.socket_path);
        a840_sc_service_destroy(svc);
        a840_sc_ir3_backend_destroy(backend);
        a840_system_cache_destroy(cache_store);
        return EXIT_FAILURE;
    }
    for (size_t i = 0; i < DAEMON_MAX_CLIENTS; ++i)
        clients[i].fd = -1;

    size_t accepted_count = 0u;
    while (!g_stop_requested) {
        for (size_t i = 0; i < DAEMON_MAX_CLIENTS; ++i) {
            if (!clients[i].active)
                continue;
            pthread_mutex_lock(&clients[i].write_mutex);
            bool done = clients[i].closed;
            pthread_mutex_unlock(&clients[i].write_mutex);
            if (done) {
                pthread_join(clients[i].thread, NULL);
                pthread_cond_destroy(&clients[i].state_cond);
                pthread_mutex_destroy(&clients[i].state_mutex);
                pthread_mutex_destroy(&clients[i].write_mutex);
                clients[i].active = false;
            }
        }

        if (opts.once_mode && accepted_count > 0u) {
            bool any_active = false;
            for (size_t i = 0; i < DAEMON_MAX_CLIENTS; ++i) {
                if (clients[i].active) {
                    any_active = true;
                    break;
                }
            }
            if (!any_active)
                break;
        }

#if defined(__APPLE__)
        if (!opts.once_mode)
            a840_top_sample_if_due();
#endif
        struct pollfd pfd;
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, DAEMON_POLL_MS);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pr == 0 || (pfd.revents & POLLIN) == 0)
            continue;
        if (opts.once_mode && accepted_count > 0u)
            continue;

        int cfd = accept(listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            break;
        }
        configure_socket_darwin_safe(cfd);

        size_t slot = DAEMON_MAX_CLIENTS;
        for (size_t i = 0; i < DAEMON_MAX_CLIENTS; ++i) {
            if (!clients[i].active) {
                slot = i;
                break;
            }
        }
        if (slot == DAEMON_MAX_CLIENTS) {
            (void)close(cfd);
            continue;
        }

        ClientConn *c = &clients[slot];
        memset(c, 0, sizeof(*c));
        c->fd = cfd;
        c->service = svc;
        c->cache_store = cache_store;
        c->stack_key = opts.stack_key;
        c->abi_fingerprint = abi_fp;
        pthread_mutex_init(&c->write_mutex, NULL);
        pthread_mutex_init(&c->state_mutex, NULL);
        pthread_cond_init(&c->state_cond, NULL);

        if (pthread_create(&c->thread, NULL, client_thread_main, c) != 0) {
            pthread_cond_destroy(&c->state_cond);
            pthread_mutex_destroy(&c->state_mutex);
            pthread_mutex_destroy(&c->write_mutex);
            (void)close(cfd);
            c->fd = -1;
            continue;
        }
        c->active = true;
        ++accepted_count;
    }

    (void)close(listen_fd);
    (void)unlink(opts.socket_path);

    g_stop_requested = 1;
    for (size_t i = 0; i < DAEMON_MAX_CLIENTS; ++i) {
        if (!clients[i].active)
            continue;
        pthread_mutex_lock(&clients[i].write_mutex);
        if (clients[i].fd >= 0)
            (void)shutdown(clients[i].fd, SHUT_RDWR);
        pthread_mutex_unlock(&clients[i].write_mutex);
        pthread_join(clients[i].thread, NULL);
        pthread_cond_destroy(&clients[i].state_cond);
        pthread_mutex_destroy(&clients[i].state_mutex);
        pthread_mutex_destroy(&clients[i].write_mutex);
        clients[i].active = false;
    }

    free(clients);
    a840_sc_service_destroy(svc);
    a840_sc_ir3_backend_destroy(backend);
    a840_system_cache_destroy(cache_store);
    return EXIT_SUCCESS;
}
