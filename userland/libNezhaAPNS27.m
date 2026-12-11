/* Native APNs compatibility is isolated from the verified account/Store library. */
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <os/log.h>
#include <TargetConditionals.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define RW_POSIX_MODE_IFMT 0170000u
#define RW_POSIX_MODE_IFREG 0100000u
#define RW_POSIX_MODE_IWGRP 0000020u
#define RW_POSIX_MODE_IROTH 0000004u
#define RW_POSIX_MODE_IWOTH 0000002u
#define RW_GRP_AA 1
static bool g_is_apsd;
static int g_apns_hooks;
static int rw_open_retry(const char *p, int f, mode_t m) {
    int fd; do { fd = open(p, f, m); } while (fd < 0 && errno == EINTR); return fd;
}
static int64_t rw_monotonic_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static bool rw_cache_is_fresh(int64_t at, int64_t now, int64_t ttl) {
    return at > 0 && now >= at && ttl > 0 && now - at < ttl;
}
static void rw_log(const char *format, ...) {
    char line[1024];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (length <= 0) return;
    os_log_with_type(OS_LOG_DEFAULT, OS_LOG_TYPE_DEFAULT, "[nezha_apns27] %{public}s", line);
    fputs(line, stderr);
}
static void rw_record_boot_hooks(int group, int count) { (void)group; g_apns_hooks += count; }
static bool rw_hook_method(const char *name, const char *selector, bool is_class, IMP replacement, IMP *original) {
    Class c = objc_getClass(name);
    Method m = is_class ? class_getClassMethod(c, sel_registerName(selector)) :
                          class_getInstanceMethod(c, sel_registerName(selector));
    if (m == NULL) return false;
    *original = method_setImplementation(m, replacement);
    return true;
}
#include "store27_apns_identity.inc"
__attribute__((constructor)) static void nezha_apns_init(void) {
    g_is_apsd = rw_proc_is_apsd_only(getprogname());
    if (!g_is_apsd) return;
    install_apsd_hooks();
    rw_log("nezha_store27[apsd]: loaded (apsd_standalone=1 hooks=%d)\n", g_apns_hooks);
}
