#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/sysctl.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mig_errors.h>
#include <CoreFoundation/CoreFoundation.h>

typedef uint32_t io_object_t;
typedef io_object_t io_registry_entry_t;
typedef io_object_t io_iterator_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
typedef char io_name_t[128];

extern kern_return_t bootstrap_check_in(mach_port_t bp, const char *service_name, mach_port_t *sp);
extern kern_return_t bootstrap_look_up(mach_port_t bp, const char *service_name, mach_port_t *sp);
extern int ptrace(int request, pid_t pid, caddr_t addr, int data);
extern kern_return_t IOServiceGetMatchingServices(mach_port_t mainPort, CFDictionaryRef matching, io_iterator_t *existing);
extern io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
extern io_object_t IOIteratorNext(io_iterator_t iterator);
extern kern_return_t IORegistryEntryGetParentEntry(io_registry_entry_t entry, const io_name_t plane, io_registry_entry_t *parent);
extern CFTypeRef IORegistryEntryCreateCFProperty(io_registry_entry_t entry, CFStringRef key, CFAllocatorRef allocator, uint32_t options);
extern kern_return_t IOObjectRelease(io_object_t object);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
extern kern_return_t IOConnectCallStructMethod(mach_port_t connection, uint32_t selector, const void *inputStruct, size_t inputStructCnt, void *outputStruct, size_t *outputStructCnt);
extern io_registry_entry_t IORegistryEntryFromPath(mach_port_t mainPort, const char *path);
extern int proc_pidpath(int pid, void *buffer, uint32_t bufferSize);
typedef struct __SecTask *SecTaskRef;
extern SecTaskRef SecTaskCreateWithAuditToken(CFAllocatorRef allocator, audit_token_t token);
extern CFTypeRef SecTaskCopyValueForEntitlement(SecTaskRef task, CFStringRef entitlement, CFErrorRef *error);

#define DYLD_INTERPOSE(_replacement, _replacee) \
    __attribute__((used)) static struct { const void *replacement; const void *replacee; } _interpose_##_replacee \
    __attribute__((section("__DATA,__interpose"))) = { (const void *)(unsigned long)&_replacement, (const void *)(unsigned long)&_replacee };

#define FAKE_ITER   0x7f001001u
#define FAKE_IFACE  0x7f001002u
#define FAKE_CTRL   0x7f001003u
#define FAKE_PLAT   0x7f001004u
#define FAKE_FPIOK  0x7f001005u
#define FAKE_FPCNN  0x7f001006u
#define FAKE_FPITER 0x7f001007u

static pthread_mutex_t g_svc_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { char name[128]; mach_port_t port; } g_svcs[16];
static int g_svc_cnt = 0;
static int g_iter_state = 0;
static int g_fp_iter_state = 0;

int inproc_fpsd_ready(void) {
    pthread_mutex_lock(&g_svc_lock);
    int r = 0;
    for (int i = 0; i < g_svc_cnt; i++) {
        if (strcmp(g_svcs[i].name, "com.apple.fpsd") == 0) { r = 1; break; }
    }
    pthread_mutex_unlock(&g_svc_lock);
    return r;
}

static int my_ptrace(int req, pid_t pid, caddr_t addr, int data) {
    (void)req; (void)pid; (void)addr; (void)data;
    return 0;
}

static kern_return_t my_bootstrap_check_in(mach_port_t bp, const char *service_name, mach_port_t *sp) {
    (void)bp;
    pthread_mutex_lock(&g_svc_lock);
    mach_port_t p = MACH_PORT_NULL;
    kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p);
    if (kr == KERN_SUCCESS) {
        mach_port_insert_right(mach_task_self(), p, p, MACH_MSG_TYPE_MAKE_SEND);
        if (g_svc_cnt < 16) {
            fprintf(stderr, "[INPROC] bootstrap_check_in(%s) -> port=0x%x\n", service_name ? service_name : "", p);
            strncpy(g_svcs[g_svc_cnt].name, service_name ? service_name : "", 127);
            g_svcs[g_svc_cnt].port = p;
            g_svc_cnt++;
        }
        *sp = p;
    }
    pthread_mutex_unlock(&g_svc_lock);
    return kr;
}

static kern_return_t my_bootstrap_look_up(mach_port_t bp, const char *service_name, mach_port_t *sp) {
    if (service_name) {
        pthread_mutex_lock(&g_svc_lock);
        for (int i = 0; i < g_svc_cnt; i++) {
            if (strcmp(g_svcs[i].name, service_name) == 0) {
                mach_port_t p = g_svcs[i].port;
                mach_port_mod_refs(mach_task_self(), p, MACH_PORT_RIGHT_SEND, 1);
                *sp = p;
                fprintf(stderr, "[INPROC] lookup service=%s route=local rc=0\n", service_name);
                pthread_mutex_unlock(&g_svc_lock);
                return KERN_SUCCESS;
            }
        }
        pthread_mutex_unlock(&g_svc_lock);
    }
    kern_return_t kr = bootstrap_look_up(bp, service_name, sp);
    fprintf(stderr, "[INPROC] lookup service=%s route=system rc=%d\n", service_name ? service_name : "(null)", kr);
    return kr;
}

static kern_return_t my_IOServiceGetMatchingServices(mach_port_t mainPort, CFDictionaryRef matching, io_iterator_t *existing) {
    if (matching) {
        CFTypeRef val = CFDictionaryGetValue(matching, CFSTR("IOProviderClass"));
        if (val && CFGetTypeID(val) == CFStringGetTypeID()) {
            char cls[128] = {0};
            CFStringGetCString((CFStringRef)val, cls, sizeof(cls), kCFStringEncodingUTF8);
            if (strcmp(cls, "IOEthernetInterface") == 0) {
                CFRelease(matching); g_iter_state = 0; *existing = FAKE_ITER; return KERN_SUCCESS;
            }
            if (strstr(cls, "FairPlay")) {
                CFRelease(matching); g_fp_iter_state = 0; *existing = FAKE_FPITER; return KERN_SUCCESS;
            }
        }
    }
    return IOServiceGetMatchingServices(mainPort, matching, existing);
}

static io_service_t my_IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching) {
    if (matching) {
        CFTypeRef val = CFDictionaryGetValue(matching, CFSTR("IOProviderClass"));
        if (val && CFGetTypeID(val) == CFStringGetTypeID()) {
            char cls[128] = {0};
            CFStringGetCString((CFStringRef)val, cls, sizeof(cls), kCFStringEncodingUTF8);
            if (strcmp(cls, "IOPlatformExpertDevice") == 0) { CFRelease(matching); return FAKE_PLAT; }
            if (strstr(cls, "FairPlay")) { CFRelease(matching); return FAKE_FPIOK; }
        }
    }
    return IOServiceGetMatchingService(mainPort, matching);
}

static io_object_t my_IOIteratorNext(io_iterator_t iterator) {
    if (iterator == FAKE_ITER) { if (g_iter_state == 0) { g_iter_state = 1; return FAKE_IFACE; } return 0; }
    if (iterator == FAKE_FPITER) { if (g_fp_iter_state == 0) { g_fp_iter_state = 1; return FAKE_FPIOK; } return 0; }
    return iterator ? IOIteratorNext(iterator) : 0;
}

static kern_return_t my_IORegistryEntryGetParentEntry(io_registry_entry_t entry, const io_name_t plane, io_registry_entry_t *parent) {
    if (entry == FAKE_IFACE) { *parent = FAKE_CTRL; return KERN_SUCCESS; }
    return IORegistryEntryGetParentEntry(entry, plane, parent);
}

static CFTypeRef my_IORegistryEntryCreateCFProperty(io_registry_entry_t entry, CFStringRef key, CFAllocatorRef allocator, uint32_t options) {
    if (key) {
        char kbuf[128] = {0};
        CFStringGetCString(key, kbuf, sizeof(kbuf), kCFStringEncodingUTF8);
        if (strcmp(kbuf, "IOMACAddress") == 0) {
            uint8_t mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
            const char *mh = getenv("FP_MAC_HEX");
            if (mh && strlen(mh) == 12) {
                for (int i = 0; i < 6; i++) { unsigned int v = 0; sscanf(mh + i * 2, "%2x", &v); mac[i] = (uint8_t)v; }
            }
            return CFDataCreate(allocator, mac, 6);
        }
        if (strcmp(kbuf, "IOPlatformUUID") == 0) {
            const char *u = getenv("FP_UUID") ? getenv("FP_UUID") : "00000000-0000-0000-0000-000000000000";
            return CFStringCreateWithCString(allocator, u, kCFStringEncodingUTF8);
        }
        if (strcmp(kbuf, "IOPlatformSerialNumber") == 0) {
            const char *s = getenv("FP_SERIAL") ? getenv("FP_SERIAL") : "C02000000000";
            return CFStringCreateWithCString(allocator, s, kCFStringEncodingUTF8);
        }
        if (strcmp(kbuf, "IOBuiltin") == 0 || strcmp(kbuf, "IOPrimaryInterface") == 0) return kCFBooleanTrue;
        if (strcmp(kbuf, "BSD Name") == 0) return CFSTR("en0");
    }
    if (entry >= FAKE_ITER && entry <= FAKE_FPITER) return NULL;
    return IORegistryEntryCreateCFProperty(entry, key, allocator, options);
}

static kern_return_t my_IOObjectRelease(io_object_t object) {
    if (object >= FAKE_ITER && object <= FAKE_FPITER) return KERN_SUCCESS;
    return IOObjectRelease(object);
}

static kern_return_t my_IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect) {
    if (service == FAKE_FPIOK) { *connect = FAKE_FPCNN; return KERN_SUCCESS; }
    return IOServiceOpen(service, owningTask, type, connect);
}

static kern_return_t my_IOConnectCallStructMethod(mach_port_t connection, uint32_t selector, const void *inS, size_t inCnt, void *outS, size_t *outCnt) {
    (void)selector; (void)inS; (void)inCnt;
    if (connection == FAKE_FPCNN) {
        fprintf(stderr, "[INPROC] IO selector=%u in_bytes=%zu out_capacity=%zu route=adapter\n",
                selector, inCnt, outCnt ? *outCnt : 0);
        if (outS && outCnt && *outCnt > 0) memset(outS, 0, *outCnt);
        return KERN_SUCCESS;
    }
    return IOConnectCallStructMethod(connection, selector, inS, inCnt, outS, outCnt);
}

static io_registry_entry_t my_IORegistryEntryFromPath(mach_port_t mainPort, const char *path) {
    io_registry_entry_t result = IORegistryEntryFromPath(mainPort, path);
    int saved_errno = errno;
    fprintf(stderr, "[INPROC] CONTEXT registry_path=%s present=%d\n", path ? path : "(null)", result != 0);
    errno = saved_errno;
    return result;
}

static int my_proc_pidpath(int pid, void *buffer, uint32_t bufferSize) {
    int result = proc_pidpath(pid, buffer, bufferSize);
    int saved_errno = errno;
    fprintf(stderr, "[INPROC] CONTEXT process_path self=%d rc=%d errno=%d\n",
            pid == getpid(), result, result <= 0 ? saved_errno : 0);
    errno = saved_errno;
    return result;
}

static int my_sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
    int result = sysctlbyname(name, oldp, oldlenp, newp, newlen);
    int saved_errno = errno;
    fprintf(stderr, "[INPROC] CONTEXT sysctl=%s rc=%d bytes=%zu errno=%d\n",
            name ? name : "(null)", result, oldlenp ? *oldlenp : 0, result ? saved_errno : 0);
    errno = saved_errno;
    return result;
}

static SecTaskRef my_SecTaskCreateWithAuditToken(CFAllocatorRef allocator, audit_token_t token) {
    SecTaskRef result = SecTaskCreateWithAuditToken(allocator, token);
    int saved_errno = errno;
    fprintf(stderr, "[INPROC] CONTEXT task self=%d present=%d\n", token.val[5] == (uint32_t)getpid(), result != NULL);
    errno = saved_errno;
    return result;
}

static CFTypeRef my_SecTaskCopyValueForEntitlement(SecTaskRef task, CFStringRef entitlement, CFErrorRef *error) {
    CFTypeRef result = SecTaskCopyValueForEntitlement(task, entitlement, error);
    int saved_errno = errno;
    char name[192] = {0};
    if (entitlement) CFStringGetCString(entitlement, name, sizeof(name), kCFStringEncodingUTF8);
    int boolean = result && CFGetTypeID(result) == CFBooleanGetTypeID() ? CFBooleanGetValue(result) : -1;
    fprintf(stderr, "[INPROC] CONTEXT entitlement=%s present=%d boolean=%d\n", name, result != NULL, boolean);
    errno = saved_errno;
    return result;
}

/* Record only headers and OS results from the two imported components.
 * Request/reply bodies and account data never enter this log. */
static mach_msg_return_t my_mach_msg(mach_msg_header_t *msg, mach_msg_option_t options,
                                    mach_msg_size_t send_size, mach_msg_size_t receive_size,
                                    mach_port_name_t receive_name, mach_msg_timeout_t timeout,
                                    mach_port_name_t notify) {
    Dl_info origin = {0};
    int observed = dladdr(__builtin_return_address(0), &origin) && origin.dli_fname &&
        (strstr(origin.dli_fname, "CoreFP") || strstr(origin.dli_fname, "fairplayd_ios"));
    static unsigned int emitted;
    observed = observed && __sync_fetch_and_add(&emitted, 1) < 64;
    mach_msg_id_t request_id = msg ? msg->msgh_id : 0;
    if (observed)
        fprintf(stderr, "[INPROC] IPC begin id=%d options=0x%x send=%u receive=%u\n",
                request_id, (unsigned int)options, send_size, receive_size);
    if (observed && msg && (options & MACH_SEND_MSG) && (msg->msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
        send_size >= sizeof(*msg) + sizeof(mach_msg_body_t) + sizeof(mach_msg_ool_descriptor_t)) {
        const mach_msg_body_t *body = (const mach_msg_body_t *)(msg + 1);
        const mach_msg_ool_descriptor_t *ool = (const mach_msg_ool_descriptor_t *)(body + 1);
        if (body->msgh_descriptor_count == 1 && ool->type == MACH_MSG_OOL_DESCRIPTOR)
            fprintf(stderr, "[INPROC] IPC shape descriptors=1 ool_bytes=%u copy=%u\n", ool->size, ool->copy);
    }
    mach_msg_return_t result = mach_msg(msg, options, send_size, receive_size,
                                        receive_name, timeout, notify);
    int saved_errno = errno;
    if (observed) {
        int received = result == MACH_MSG_SUCCESS && (options & MACH_RCV_MSG) && msg;
        fprintf(stderr, "[INPROC] IPC end id=%d rc=0x%x reply_id=%d reply_bytes=%u\n",
                request_id, (unsigned int)result, received ? msg->msgh_id : 0,
                received ? msg->msgh_size : 0);
        if (received && msg->msgh_size == sizeof(mig_reply_error_t) &&
            !(msg->msgh_bits & MACH_MSGH_BITS_COMPLEX))
            fprintf(stderr, "[INPROC] IPC mig_error=%d\n", ((mig_reply_error_t *)msg)->RetCode);
    }
    errno = saved_errno;
    return result;
}

static const char *remap_path(const char *path, char *buf, size_t bufsz) {
    if (!path) return path;
    const char *root = getenv("FP_FPSD_ROOT") ? getenv("FP_FPSD_ROOT") : "/var/containers/Bundle/Application/f.app/arm64e_enroll";
    const char *corefp_pfx = "/System/Library/PrivateFrameworks/CoreFP.framework";
    size_t cpl = strlen(corefp_pfx);
    if (strncmp(path, corefp_pfx, cpl) == 0) {
        snprintf(buf, bufsz, "/var/containers/Bundle/Application/f.app/CoreFP.framework%s", path + cpl);
        return buf;
    }
    const char *p1 = "/private/var/db/fpsd";
    const char *p2 = "/var/db/fpsd";
    const char *p3 = "/Users/Shared/SC Info";
    if (strncmp(path, p1, strlen(p1)) == 0) { snprintf(buf, bufsz, "%s%s", root, path + strlen(p1)); return buf; }
    if (strncmp(path, p2, strlen(p2)) == 0) { snprintf(buf, bufsz, "%s%s", root, path + strlen(p2)); return buf; }
    if (strncmp(path, p3, strlen(p3)) == 0) { snprintf(buf, bufsz, "%s/SC Info%s", root, path + strlen(p3)); return buf; }
    return path;
}

/* Keep the original result/errno, including calls whose path needs no remap.
 * Those direct paths were absent from the 007 log and can locate an actual
 * resource or data-directory failure without changing the component logic. */
static int fp_file_path(const char *path) {
    return path && (strstr(path, "CoreFP") || strstr(path, "SC Info") ||
                    strstr(path, "/fpsd") || strstr(path, "arm64e_enroll"));
}

static void log_file_result(const char *api, const char *path, const char *mapped,
                            int result, int saved_errno) {
    /* The existing worker polls this coordination marker ten times a second. */
    if (result < 0 && saved_errno == ENOENT && path &&
        strstr(path, "/arm64e_enroll/go.flag")) return;
    if (result < 0 || mapped != path || fp_file_path(path))
        fprintf(stderr, "[INPROC] FS %s path=%s mapped=%s rc=%d errno=%d\n",
                api, path ? path : "(null)", mapped ? mapped : "(null)",
                result, result < 0 ? saved_errno : 0);
}

static int my_open(const char *path, int oflag, ...) {
    mode_t mode = 0;
    if (oflag & O_CREAT) { va_list ap; va_start(ap, oflag); mode = (mode_t)va_arg(ap, int); va_end(ap); }
    char buf[512];
    const char *mapped = remap_path(path, buf, sizeof(buf));
    int result = open(mapped, oflag, mode);
    int saved_errno = errno;
    log_file_result("open", path, mapped, result, saved_errno);
    errno = saved_errno;
    return result;
}
static int my_stat(const char *path, struct stat *st) {
    char b[512]; const char *mapped = remap_path(path, b, sizeof(b));
    int result = stat(mapped, st); int saved_errno = errno;
    log_file_result("stat", path, mapped, result, saved_errno);
    errno = saved_errno; return result;
}
static int my_lstat(const char *path, struct stat *st) {
    char b[512]; const char *mapped = remap_path(path, b, sizeof(b));
    int result = lstat(mapped, st); int saved_errno = errno;
    log_file_result("lstat", path, mapped, result, saved_errno);
    errno = saved_errno; return result;
}
static int my_mkdir(const char *path, mode_t mode) {
    char b[512]; const char *mapped = remap_path(path, b, sizeof(b));
    int result = mkdir(mapped, mode); int saved_errno = errno;
    log_file_result("mkdir", path, mapped, result, saved_errno);
    errno = saved_errno; return result;
}
static void *my_dlopen(const char *path, int mode) {
    char b[512]; const char *mapped = remap_path(path, b, sizeof(b));
    void *result = dlopen(mapped, mode); int saved_errno = errno;
    log_file_result("dlopen", path, mapped, result ? 0 : -1, saved_errno);
    errno = saved_errno; return result;
}

static CFURLRef my_CFURLCreateFromFileSystemRepresentation(CFAllocatorRef allocator, const UInt8 *bytes,
                                                          CFIndex length, Boolean isDirectory) {
    if (!bytes || length < 0 || length >= 512)
        return CFURLCreateFromFileSystemRepresentation(allocator, bytes, length, isDirectory);
    char path[512], mapped_path[512];
    memcpy(path, bytes, (size_t)length);
    path[length] = 0;
    const char *mapped = remap_path(path, mapped_path, sizeof(mapped_path));
    CFURLRef result = CFURLCreateFromFileSystemRepresentation(allocator, mapped == path ? bytes : (const UInt8 *)mapped,
                                                             mapped == path ? length : (CFIndex)strlen(mapped), isDirectory);
    int saved_errno = errno;
    log_file_result("CFURL", path, mapped, result ? 0 : -1, saved_errno);
    errno = saved_errno;
    return result;
}

static int my_statfs(const char *path, struct statfs *st) {
    char buf[512];
    const char *mapped = remap_path(path, buf, sizeof(buf));
    int result = statfs(mapped, st);
    int saved_errno = errno;
    log_file_result("statfs", path, mapped, result, saved_errno);
    errno = saved_errno;
    return result;
}

static DIR *my_opendir(const char *path) {
    char buf[512];
    const char *mapped = remap_path(path, buf, sizeof(buf));
    DIR *result = opendir(mapped);
    int saved_errno = errno;
    log_file_result("opendir", path, mapped, result ? 0 : -1, saved_errno);
    errno = saved_errno;
    return result;
}

typedef void *xpc_object_t;
typedef void *xpc_connection_t;
typedef void *xpc_type_t;
extern xpc_connection_t xpc_connection_create_mach_service(const char *name, dispatch_queue_t targetq, uint64_t flags);
extern xpc_connection_t xpc_connection_create(const char *name, dispatch_queue_t targetq);
extern void xpc_connection_set_target_queue(xpc_connection_t connection, dispatch_queue_t targetq);
extern xpc_type_t xpc_get_type(xpc_object_t object);
extern const char _xpc_type_connection;

static xpc_connection_t my_xpc_connection_create_mach_service(const char *name, dispatch_queue_t targetq, uint64_t flags) {
    fprintf(stderr, "[INPROC] xpc_create_mach_service(%s, flags=0x%llx)\n", name ? name : "(null)", (unsigned long long)flags);
    if (flags & 1ULL) {
        return xpc_connection_create(NULL, targetq);
    }
    return xpc_connection_create_mach_service(name, targetq, flags);
}

static void my_xpc_connection_set_target_queue(xpc_connection_t conn, dispatch_queue_t targetq) {
    if (!conn || xpc_get_type(conn) != (xpc_type_t)&_xpc_type_connection) {
        fprintf(stderr, "[INPROC] xpc_set_target_queue ignored non-connection %p\n", conn);
        return;
    }
    xpc_connection_set_target_queue(conn, targetq);
}

DYLD_INTERPOSE(my_ptrace, ptrace)
DYLD_INTERPOSE(my_xpc_connection_create_mach_service, xpc_connection_create_mach_service)
DYLD_INTERPOSE(my_xpc_connection_set_target_queue, xpc_connection_set_target_queue)
DYLD_INTERPOSE(my_bootstrap_check_in, bootstrap_check_in)
DYLD_INTERPOSE(my_bootstrap_look_up, bootstrap_look_up)
DYLD_INTERPOSE(my_IOServiceGetMatchingServices, IOServiceGetMatchingServices)
DYLD_INTERPOSE(my_IOServiceGetMatchingService, IOServiceGetMatchingService)
DYLD_INTERPOSE(my_IOIteratorNext, IOIteratorNext)
DYLD_INTERPOSE(my_IORegistryEntryGetParentEntry, IORegistryEntryGetParentEntry)
DYLD_INTERPOSE(my_IORegistryEntryCreateCFProperty, IORegistryEntryCreateCFProperty)
DYLD_INTERPOSE(my_IORegistryEntryFromPath, IORegistryEntryFromPath)
DYLD_INTERPOSE(my_IOObjectRelease, IOObjectRelease)
DYLD_INTERPOSE(my_IOServiceOpen, IOServiceOpen)
DYLD_INTERPOSE(my_IOConnectCallStructMethod, IOConnectCallStructMethod)
DYLD_INTERPOSE(my_mach_msg, mach_msg)
DYLD_INTERPOSE(my_proc_pidpath, proc_pidpath)
DYLD_INTERPOSE(my_sysctlbyname, sysctlbyname)
DYLD_INTERPOSE(my_SecTaskCreateWithAuditToken, SecTaskCreateWithAuditToken)
DYLD_INTERPOSE(my_SecTaskCopyValueForEntitlement, SecTaskCopyValueForEntitlement)
DYLD_INTERPOSE(my_open, open)
DYLD_INTERPOSE(my_stat, stat)
DYLD_INTERPOSE(my_lstat, lstat)
DYLD_INTERPOSE(my_statfs, statfs)
DYLD_INTERPOSE(my_opendir, opendir)
DYLD_INTERPOSE(my_mkdir, mkdir)
DYLD_INTERPOSE(my_dlopen, dlopen)
DYLD_INTERPOSE(my_CFURLCreateFromFileSystemRepresentation, CFURLCreateFromFileSystemRepresentation)
