#pragma once
/* One-time APNs identity provisioning for the existing Nezha enrollment API. */
#include <TargetConditionals.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <spawn.h>
#include <atomic>

static const char *const kNezhaApnsIdentity =
    "/private/var/mobile/Library/ApplePushService/apns_identity.p12";
static const char *const kNezhaApnsIdentityMirror =
    "/private/var/nezha_store/apns_identity.p12";
static const char *const kNezhaApnsLog = "/private/var/nezha_store/apsd.log";
static bool g_apns_bootstrap_only = false;
static std::atomic<bool> g_apns_bootstrap_finished(false);
static int g_apns_restart_rc = -1;

static bool nezha_apns_identity_file_present(void)
{
    struct stat st;
    return lstat(kNezhaApnsIdentity, &st) == 0 && S_ISREG(st.st_mode) &&
        (st.st_mode & 0777) == 0600 && st.st_size >= 128 && st.st_size <= 65536;
}

static bool nezha_apns_valid_p12(const uint8_t *bytes, size_t count, const char *passphrase = "")
{
    if (bytes == NULL || count < 128 || count > 65536) return false;
    @autoreleasepool {
        NSData *data = [NSData dataWithBytes:bytes length:count];
        NSString *password = [NSString stringWithUTF8String:passphrase];
        if (password == nil) return false;
        NSMutableDictionary *options = [@{(__bridge id)kSecImportExportPassphrase: password} mutableCopy];
#if TARGET_OS_OSX
        options[(__bridge id)kSecImportToMemoryOnly] = @YES;
#endif
        CFArrayRef items = NULL;
        OSStatus rc = SecPKCS12Import((__bridge CFDataRef)data,
            (__bridge CFDictionaryRef)options, &items);
        bool valid = false;
        if (rc == errSecSuccess && items != NULL) {
            for (CFIndex i = 0; i < CFArrayGetCount(items); ++i) {
                CFTypeRef entry = CFArrayGetValueAtIndex(items, i);
                if (CFGetTypeID(entry) != CFDictionaryGetTypeID()) continue;
                CFTypeRef value = CFDictionaryGetValue((CFDictionaryRef)entry, kSecImportItemIdentity);
                if (value == NULL || CFGetTypeID(value) != SecIdentityGetTypeID()) continue;
                SecCertificateRef cert = NULL;
                SecKeyRef key = NULL;
                OSStatus a = SecIdentityCopyCertificate((SecIdentityRef)value, &cert);
                OSStatus b = SecIdentityCopyPrivateKey((SecIdentityRef)value, &key);
                valid = a == errSecSuccess && b == errSecSuccess && cert != NULL && key != NULL;
                if (cert != NULL) CFRelease(cert);
                if (key != NULL) CFRelease(key);
                if (valid) break;
            }
        }
        if (items != NULL) CFRelease(items);
        return valid;
    }
}

static bool nezha_apns_write_identity(const char *path, const uint8_t *bytes,
                                     size_t count, uid_t owner, gid_t group)
{
    std::string temporary = std::string(path) + ".new-XXXXXX";
    std::vector<char> filename(temporary.begin(), temporary.end());
    filename.push_back('\0');
    int fd = mkstemp(filename.data());
    if (fd < 0) return false;
    bool ok = fchmod(fd, 0600) == 0 && fchown(fd, owner, group) == 0;
    size_t offset = 0;
    while (ok && offset < count) {
        ssize_t n = write(fd, bytes + offset, count - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = false; break; }
        offset += (size_t)n;
    }
    if (ok) ok = fsync(fd) == 0;
    close(fd);
    if (ok) ok = rename(filename.data(), path) == 0;
    if (!ok) unlink(filename.data());
    return ok;
}

static bool nezha_apns_install_identity(const std::vector<uint8_t> &body, const std::string &passphrase)
{
    if (passphrase.size() > 256 || passphrase.find_first_of("\r\n") != std::string::npos ||
        passphrase.find('\0') != std::string::npos ||
        !nezha_apns_valid_p12(body.data(), body.size(), passphrase.c_str())) return false;
    const char *directory = "/private/var/mobile/Library/ApplePushService";
    if (mkdir(directory, 0700) == 0) {
        if (chown(directory, 501, 501) != 0) return false;
    } else if (errno != EEXIST) return false;
    if (mkdir("/private/var/nezha_store", 0755) != 0 && errno != EEXIST) return false;
    if (!nezha_apns_write_identity(kNezhaApnsIdentity, body.data(), body.size(), 501, 501)) return false;
    if (!nezha_apns_write_identity(kNezhaApnsIdentityMirror, body.data(), body.size(), 501, 501)) return false;
    if (!nezha_apns_write_identity("/private/var/mobile/Library/ApplePushService/apns_identity.pass",
            (const uint8_t *)passphrase.data(), passphrase.size(), 501, 501)) return false;
    if (!nezha_apns_write_identity("/private/var/nezha_store/apns_identity.pass",
            (const uint8_t *)passphrase.data(), passphrase.size(), 501, 501)) return false;
    int log = open(kNezhaApnsLog, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (log >= 0) { (void)fchmod(log, 0600); close(log); }
    return true;
}

static int nezha_apns_launchctl(char *const args[])
{
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO,
        "/private/var/nezha_store/apns-control.log", O_WRONLY | O_CREAT | O_APPEND, 0600);
    posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
    pid_t pid = -1;
    int rc = posix_spawn(&pid, args[0], &actions, NULL, args, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) return rc;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return errno;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int nezha_apns_restart(void)
{
    char *bootstrap[] = {(char *)"/bin/launchctl", (char *)"bootstrap", (char *)"system",
        (char *)"/System/Library/LaunchDaemons/com.apple.apsd.plist", NULL};
    (void)nezha_apns_launchctl(bootstrap);
    char *kickstart[] = {(char *)"/bin/launchctl", (char *)"kickstart", (char *)"-k",
                        (char *)"system/com.apple.apsd", NULL};
    return nezha_apns_launchctl(kickstart);
}

static pid_t nezha_apns_pid(void)
{
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0};
    size_t size = 0;
    if (sysctl(mib, 4, NULL, &size, NULL, 0) != 0 || size == 0 || size > 8u * 1024u * 1024u) return -1;
    std::vector<uint8_t> bytes(size);
    if (sysctl(mib, 4, bytes.data(), &size, NULL, 0) != 0) return -1;
    const struct kinfo_proc *rows = (const struct kinfo_proc *)bytes.data();
    for (size_t i = 0; i < size / sizeof(*rows); ++i) {
        if (strncmp(rows[i].kp_proc.p_comm, "apsd", sizeof(rows[i].kp_proc.p_comm)) == 0)
            return rows[i].kp_proc.p_pid;
    }
    return -1;
}

static std::string nezha_apns_status_json(void)
{
    struct stat st;
    size_t log_bytes = stat(kNezhaApnsLog, &st) == 0 && st.st_size > 0 ? (size_t)st.st_size : 0;
    std::string tail;
    int fd = open(kNezhaApnsLog, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0) {
        size_t length = std::min(log_bytes, (size_t)16384);
        if (log_bytes > length) (void)lseek(fd, (off_t)(log_bytes - length), SEEK_SET);
        tail.resize(length);
        ssize_t got = read(fd, tail.data(), length);
        tail.resize(got > 0 ? (size_t)got : 0);
        close(fd);
    }
    bool loaded = tail.find("loaded standalone P12 identity") != std::string::npos;
    bool hooked = tail.find("apsd_standalone=1") != std::string::npos;
    char result[512];
    snprintf(result, sizeof(result),
        "{\"identity_file_present\":%s,\"apsd_pid\":%d,\"identity_loaded_log\":%s,"
        "\"hook_banner_present\":%s,\"apsd_log_bytes\":%zu,\"restart_rc\":%d}",
        nezha_apns_identity_file_present() ? "true" : "false", (int)nezha_apns_pid(),
        loaded ? "true" : "false", hooked ? "true" : "false", log_bytes, g_apns_restart_rc);
    return result;
}

static std::string nezha_apns_control_json(void)
{
    char *print[] = {(char *)"/bin/launchctl", (char *)"print", (char *)"system/com.apple.apsd", NULL};
    int rc = nezha_apns_launchctl(print);
    int fd = open("/private/var/nezha_store/apns-control.log", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    std::string text;
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_size > 0) {
            size_t length = std::min((size_t)st.st_size, (size_t)8192);
            if ((size_t)st.st_size > length) (void)lseek(fd, st.st_size - length, SEEK_SET);
            text.resize(length);
            ssize_t n = read(fd, text.data(), length);
            text.resize(n > 0 ? (size_t)n : 0);
        }
        close(fd);
    }
    return "{\"print_rc\":" + std::to_string(rc) + ",\"output\":\"" + rw_json_escape(text) + "\"}";
}
