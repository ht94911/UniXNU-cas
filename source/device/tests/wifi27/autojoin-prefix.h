/* SPDX-License-Identifier: GPL-2.0-only */
/* Host VFS/DT/net sinks are explicit dependencies; production body follows. */
#include <assert.h>
#include <stdio.h>
#include <errno.h>
#include <openssl/sha.h>
#include "NezhaWifiAutoConfig.h"
typedef char *caddr_t;
typedef void *vfs_context_t;
typedef void *vnode_t;
typedef void *DTEntry;
struct vnode_attr { uint64_t va_data_size; unsigned supported; };
#define NULLVP NULL
#define VATTR_INIT(p) memset(p, 0, sizeof(*(p)))
#define VATTR_WANTED(p, field) ((void)(p))
#define VATTR_IS_SUPPORTED(p, field) ((p)->supported)
#define FREAD 1
#define O_NOFOLLOW 2
#define VREG 1
#define UIO_READ 1
#define UIO_SYSSPACE 2
#define IO_NOAUTH 4
#define EAUTH 80
#define kSuccess 0
static unsigned char sample[NEZHA_WIFI_AUTO_MAX_BYTES], digest_input[32];
static uint64_t file_size;
static unsigned digest_size = 32, opens, closes, reads;
static int digest_missing, wrong_type, absent_size, open_error, short_read, close_error;
static unsigned rearm_value, rearm_size = 4;
static int rearm_missing = 1;
static PeachNetInfo test_info;
static PeachNetNetwork test_network;
static unsigned has_bss, requests, scans;
static int request_error;
static PeachNetRequest delivered;
static int SecureDTLookupEntry(void *root, const char *name, DTEntry *out)
{ assert(!root && !strcmp(name, "/chosen")); *out = (void *)1; return 0; }
static int SecureDTGetProperty(DTEntry e, const char *key, const void **out, unsigned *bytes)
{
    assert(e);
    if (!strcmp(key, "nezha-wifi-autojoin-rearm")) {
        *out = &rearm_value; *bytes = rearm_size; return rearm_missing;
    }
    assert(!strcmp(key, "nezha-wifi-autojoin-sha256"));
    *out = digest_input; *bytes = digest_size; return digest_missing;
}
static vfs_context_t vfs_context_kernel(void) { return (void *)1; }
static void *vfs_context_ucred(vfs_context_t c) { return c; }
static void *vfs_context_proc(vfs_context_t c) { return c; }
static int vnode_open(const char *path, int flags, int mode, int x, vnode_t *out, vfs_context_t ctx)
{
    assert(!strcmp(path, NEZHA_WIFI_AUTO_PATH) && flags == (FREAD | O_NOFOLLOW) && !mode && !x && ctx);
    if (open_error) return open_error;
    opens++; *out = (void *)2; return 0;
}
static int vnode_getattr(vnode_t v, struct vnode_attr *a, vfs_context_t c)
{ assert(v && c); a->va_data_size = file_size; a->supported = !absent_size; return 0; }
static int vnode_vtype(vnode_t v) { assert(v); return wrong_type ? 2 : VREG; }
static int vn_rdwr(int op, vnode_t v, caddr_t out, int n, int64_t off, int segment,
                   int flags, void *cred, int *residual, void *proc)
{
    assert(op == UIO_READ && v && n == (int)file_size && n <= (int)sizeof(sample) && !off && segment == UIO_SYSSPACE);
    assert(flags == IO_NOAUTH && cred && proc); memcpy(out, sample, (size_t)n); *residual = short_read; reads++; return 0;
}
static int vnode_close(vnode_t v, int flags, vfs_context_t c)
{ assert(v && c && flags == FREAD); closes++; return close_error; }
static const void *ccsha256_di(void) { return (void *)1; }
static void ccdigest(const void *di, size_t n, const void *input, void *out)
{ assert(di); assert(SHA256(input, n, out)); }
void peach_net_info(PeachNetInfo *p) { *p = test_info; }
void peach_net_network(PeachNetNetwork *p) { *p = test_network; }
int peach_net_bss(unsigned i, PeachWmiBss *b)
{
    if (!has_bss || i) return EIO;
    memset(b, 0, sizeof(*b)); b->ssid_bytes = 4; memcpy(b->ssid, "test", 4); return 0;
}
int peach_net_request(const PeachNetRequest *r)
{
    if (request_error) return request_error;
    delivered = *r;
    if (r->action == PeachControlJoin) requests++; else { assert(r->action == PeachControlScan); scans++; }
    return 0;
}
