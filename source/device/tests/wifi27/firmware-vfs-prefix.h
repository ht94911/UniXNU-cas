/* SPDX-License-Identifier: GPL-2.0-only */
/* Explicit host mocks for VFS/DT/allocation/SHA dependencies only. */
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <openssl/sha.h>
#include "NezhaWifiPlatform.h"
typedef char *caddr_t;
typedef void *vfs_context_t;
typedef void *vnode_t;
typedef void *DTEntry;
struct vnode_attr {uint64_t va_data_size; unsigned supported;};
#define NULLVP NULL
#define VATTR_INIT(p) memset(p, 0, sizeof(*(p)))
#define VATTR_WANTED(p, field) ((void)(p))
#define VATTR_IS_SUPPORTED(p, field) ((p)->supported)
#define FREAD 1
#define O_NOFOLLOW 2
#define VREG 1
#define Z_WAITOK 1
#define UIO_READ 1
#define UIO_SYSSPACE 2
#define IO_NOAUTH 4
#define EAUTH 80
#define kSuccess 0
static uint8_t sample[512], manifest_data[NEZHA_WIFI_FIRMWARE_FILES * 32];
static unsigned manifest_size = sizeof(manifest_data), opens, closes, allocations;
static int open_error, attr_error, short_read, close_error, wrong_type, absent_size, alloc_error;
static uint64_t file_size = sizeof(sample);
static int SecureDTLookupEntry(void *root, const char *name, DTEntry *out)
{ assert(!root && !strcmp(name, "/chosen")); *out = (void *)1; return 0; }
static int SecureDTGetProperty(DTEntry e, const char *key, const void **out, unsigned *bytes)
{ assert(e && !strcmp(key,"nezha-wifi-firmware-sha256")); *out = manifest_data; *bytes = manifest_size; return 0; }
static vfs_context_t vfs_context_kernel(void) { return (void *)1; }
static void *vfs_context_ucred(vfs_context_t c) { return c; }
static void *vfs_context_proc(vfs_context_t c) { return c; }
static int vnode_open(const char *path, int flags, int mode, int x, vnode_t *out, vfs_context_t ctx)
{
    assert(flags == (FREAD | O_NOFOLLOW) && !mode && !x && ctx);
    assert(!strncmp(path, NEZHA_WIFI_FIRMWARE_ROOT "/peach/", sizeof(NEZHA_WIFI_FIRMWARE_ROOT "/peach/") - 1));
    if (open_error) return open_error;
    opens++; *out = (void *)2; return 0;
}
static int vnode_getattr(vnode_t v, struct vnode_attr *a, vfs_context_t c)
{ assert(v && c); a->va_data_size = file_size; a->supported = !absent_size; return attr_error; }
static int vnode_vtype(vnode_t v) { assert(v); return wrong_type ? 2 : VREG; }
static void *kalloc_data(size_t n, int flags)
{ assert(n && flags == Z_WAITOK); if (alloc_error) return NULL; allocations++; return malloc(n); }
static void kfree_data(void *p, size_t n) { assert(p && n && allocations); allocations--; free(p); }
static int vn_rdwr(int operation, vnode_t v, caddr_t out, int n, int64_t off, int segment,
                   int flags, void *cred, int *residual, void *proc)
{
    assert(operation == UIO_READ && v && n == sizeof(sample) && !off && segment == UIO_SYSSPACE);
    assert(flags == IO_NOAUTH && cred && proc); memcpy(out, sample, sizeof(sample));
    *residual = short_read; return 0;
}
static int vnode_close(vnode_t v, int flags, vfs_context_t c)
{ assert(v && c && flags == FREAD); closes++; return close_error; }
static const void *ccsha256_di(void) { return (void *)1; }
static void ccdigest(const void *di, size_t n, const void *input, void *out)
{ assert(di); assert(SHA256(input, n, out)); }
