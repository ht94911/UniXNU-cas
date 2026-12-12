/*
 * Native AOSKit reference for the Nezha SRP generation-source comparison.
 * Transport helpers and nonce protocol follow scripts/apns/macos_nac_relay.m
 * from nx789j-hakios-ios26. This service always binds IPv4 loopback.
 *
 * Frame: [u32 big-endian byte length] [UTF-8 JSON], one request per connection.
 * Request: op="anisette-headers", nonce=<existing shared token>, request=<number>.
 * Reply: op="anisette-headers-reply", same nonce/request, generated=<Unix seconds>,
 * source="native-macos-aos", headers=<only MID, OTP, LU, RINFO>.
 *
 * Native fields follow AltServer-AnisetteDataManager.swift:135-145:
 * retrieveOTPHeadersForDSID:@"-2"; LU = base64(machineUDID UTF-8).
 * Routing "84215040" is that reference implementation's comparison convention;
 * it is not claimed to be returned by AOSKit. No serial/model fallback is used.
 * No account login, password lookup, profile replacement, or device-ID export.
 */
#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define REF_DEFAULT_PORT 19839u
#define REF_MAX_FRAME_BYTES 1500000u
#define REF_MIN_NONCE_LEN 8u
#define REF_MAX_NONCE_LEN 128u
static NSString *const MID = @"X-Apple-I-MD-M";
static NSString *const OTP = @"X-Apple-I-MD";
static NSString *const LU = @"X-Apple-I-MD-LU";
static NSString *const RINFO = @"X-Apple-I-MD-RINFO";
static volatile sig_atomic_t g_stop;

static void on_signal(int signal_number) { (void)signal_number; g_stop = 1; }

static bool read_all(int fd, void *buffer, size_t length)
{
    uint8_t *bytes = buffer;
    size_t offset = 0;
    while (offset < length) {
        ssize_t count = read(fd, bytes + offset, length - offset);
        if (count < 0 && errno == EINTR) { if (g_stop) return false; continue; }
        if (count <= 0) return false;
        offset += (size_t)count;
    }
    return true;
}

static bool write_all(int fd, const void *buffer, size_t length)
{
    const uint8_t *bytes = buffer;
    size_t offset = 0;
    while (offset < length) {
        ssize_t count = write(fd, bytes + offset, length - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        offset += (size_t)count;
    }
    return true;
}

static bool send_json_frame(int fd, NSDictionary *object)
{
    NSData *json = [NSJSONSerialization dataWithJSONObject:object options:0 error:nil];
    if (json.length == 0 || json.length > REF_MAX_FRAME_BYTES) return false;
    uint32_t length = htonl((uint32_t)json.length);
    return write_all(fd, &length, sizeof(length)) && write_all(fd, json.bytes, json.length);
}

static bool valid_nonce(NSString *token)
{
    NSData *bytes = [token dataUsingEncoding:NSUTF8StringEncoding];
    if (bytes.length < REF_MIN_NONCE_LEN || bytes.length > REF_MAX_NONCE_LEN) return false;
    const uint8_t *s = bytes.bytes;
    for (NSUInteger i = 0; i < bytes.length; i++) {
        unsigned char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.' || c == ':')) return false;
    }
    return true;
}

static bool ct_nonce_equal(NSString *provided, NSString *expected)
{
    if (![provided isKindOfClass:[NSString class]] || expected == nil) return false;
    NSData *a = [provided dataUsingEncoding:NSUTF8StringEncoding];
    NSData *b = [expected dataUsingEncoding:NSUTF8StringEncoding];
    if (a.length == 0 || a.length != b.length) return false;
    const uint8_t *ap = a.bytes, *bp = b.bytes;
    uint8_t difference = 0;
    for (NSUInteger i = 0; i < a.length; i++) difference |= ap[i] ^ bp[i];
    return difference == 0;
}

/* Read the existing nonce-only file; never generate, print, or replace it. */
static NSString *read_nonce_file(const char *path)
{
    if (path == NULL) return nil;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return nil;
    struct stat state;
    if (fstat(fd, &state) != 0 || !S_ISREG(state.st_mode) || state.st_size <= 0 ||
        state.st_size > 256) { close(fd); return nil; }
    NSMutableData *data = [NSMutableData dataWithLength:(NSUInteger)state.st_size];
    bool ok = data != nil && read_all(fd, data.mutableBytes, data.length);
    close(fd);
    if (!ok) return nil;
    NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    NSString *token = [text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    return valid_nonce(token) ? token : nil;
}

static Class load_aos(NSString **status)
{
    const char *paths[] = {
        "/System/Library/PrivateFrameworks/AOSKit.framework/AOSKit",
        "/System/Library/PrivateFrameworks/AOSKit.framework/Versions/A/AOSKit",
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++)
        if (dlopen(paths[i], RTLD_NOW | RTLD_GLOBAL) != NULL) break;
    Class cls = NSClassFromString(@"AOSUtilities");
    if (cls == Nil) { *status = @"native:class_unavailable"; return Nil; }
    Method otp = class_getClassMethod(cls, sel_registerName("retrieveOTPHeadersForDSID:"));
    Method udid = class_getClassMethod(cls, sel_registerName("machineUDID"));
    if (otp == NULL || udid == NULL) { *status = @"native:selector_unavailable"; return Nil; }
    const char *encoding = method_getTypeEncoding(otp);
    if (encoding == NULL || strcmp(encoding, "@24@0:8@16") != 0) {
        *status = @"native:abi_mismatch"; return Nil;
    }
    *status = @"ready";
    return cls;
}

#if defined(NEZHA_REFERENCE_TEST) && NEZHA_REFERENCE_TEST
static NSDictionary *fixture_headers(void)
{
    uint8_t mid[60], otp[28];
    memset(mid, 0x41, sizeof(mid));
    memset(otp, 0x42, sizeof(otp));
    NSString *fakeID = @"11111111-2222-3333-4444-555555555555";
    return @{MID:[[NSData dataWithBytes:mid length:sizeof(mid)] base64EncodedStringWithOptions:0],
        OTP:[[NSData dataWithBytes:otp length:sizeof(otp)] base64EncodedStringWithOptions:0],
        LU:[[fakeID dataUsingEncoding:NSUTF8StringEncoding] base64EncodedStringWithOptions:0],
        RINFO:@"84215040"};
}
#endif

static NSDictionary *reference_headers(Class utilities, bool fixture, NSString **status)
{
#if defined(NEZHA_REFERENCE_TEST) && NEZHA_REFERENCE_TEST
    if (fixture) { *status = @"ok"; return fixture_headers(); }
#else
    (void)fixture;
#endif
    if (utilities == Nil) return nil;
    @try {
        id raw = ((id (*)(id, SEL, id))objc_msgSend)((id)utilities,
            sel_registerName("retrieveOTPHeadersForDSID:"), @"-2");
        id udid = ((id (*)(id, SEL))objc_msgSend)((id)utilities, sel_registerName("machineUDID"));
        id mid = [raw isKindOfClass:[NSDictionary class]] ? raw[@"X-Apple-MD-M"] : nil;
        id otp = [raw isKindOfClass:[NSDictionary class]] ? raw[@"X-Apple-MD"] : nil;
        if (![mid isKindOfClass:[NSString class]] || [mid length] == 0 ||
            ![otp isKindOfClass:[NSString class]] || [otp length] == 0 ||
            ![udid isKindOfClass:[NSString class]] || [udid length] == 0) {
            *status = @"native:invalid_fields"; return nil;
        }
        NSData *udidBytes = [udid dataUsingEncoding:NSUTF8StringEncoding];
        if (udidBytes.length == 0) { *status = @"native:invalid_local_user"; return nil; }
        *status = @"ok";
        return @{MID:[mid copy], OTP:[otp copy],
            LU:[udidBytes base64EncodedStringWithOptions:0], RINFO:@"84215040"};
    } @catch (NSException *exception) {
        (void)exception;
        *status = @"native:exception";
        return nil;
    }
}

static NSDictionary *metadata(NSDictionary *headers, NSString *status, bool fixture)
{
    NSMutableDictionary *shapes = [NSMutableDictionary new];
    for (NSString *key in @[MID, OTP, LU, RINFO]) {
        id value = headers[key];
        BOOL string = [value isKindOfClass:[NSString class]];
        shapes[key] = @[@(string ? 1 : 0), @(string ? [value length] : 0)];
    }
    return @{@"status":headers ? @"passed" : @"failed", @"provider_status":status ?: @"unavailable",
        @"fixture":@(fixture), @"header_shapes":shapes, @"routing_is_reference_constant":@YES};
}

static void send_error(int fd, NSString *nonce, NSNumber *request, NSString *reason)
{
    NSMutableDictionary *reply = [@{@"op":@"error", @"request":request ?: @0, @"error":reason} mutableCopy];
    if (nonce != nil) reply[@"nonce"] = nonce;
    (void)send_json_frame(fd, reply);
    fprintf(stderr, "[anisette-reference] status=%s\n", reason.UTF8String);
}

static void handle_client(int fd, Class utilities, bool fixture, NSString *expectedNonce)
{
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval timeout = {10, 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    uint32_t length = 0;
    if (!read_all(fd, &length, sizeof(length))) return;
    length = ntohl(length);
    if (length == 0 || length > REF_MAX_FRAME_BYTES) {
        fprintf(stderr, "[anisette-reference] status=invalid_frame\n"); return;
    }
    NSMutableData *data = [NSMutableData dataWithLength:length];
    if (data == nil || !read_all(fd, data.mutableBytes, data.length)) return;
    id parsed = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![parsed isKindOfClass:[NSDictionary class]]) {
        send_error(fd, nil, nil, @"proto:invalid_request"); return;
    }
    NSDictionary *request = parsed;
    id number = request[@"request"];
    BOOL numberOK = [number isKindOfClass:[NSNumber class]] &&
        CFGetTypeID((__bridge CFTypeRef)number) != CFBooleanGetTypeID();
    NSNumber *requestID = numberOK ? number : @0;
    if (!ct_nonce_equal(request[@"nonce"], expectedNonce)) {
        send_error(fd, nil, requestID, @"auth:bad_nonce"); return;
    }
    id op = request[@"op"];
    if (!numberOK || ![op isKindOfClass:[NSString class]]) {
        send_error(fd, expectedNonce, requestID, @"proto:invalid_request"); return;
    }
    if (![op isEqualToString:@"anisette-headers"]) {
        send_error(fd, expectedNonce, requestID, @"proto:unknown_op"); return;
    }
    NSString *status = @"native:unavailable";
    NSDictionary *headers = reference_headers(utilities, fixture, &status);
    if (headers == nil) { send_error(fd, expectedNonce, requestID, status); return; }
    BOOL sent = send_json_frame(fd, @{@"op":@"anisette-headers-reply", @"nonce":expectedNonce,
        @"request":requestID, @"source":@"native-macos-aos", @"generated":@((long long)time(NULL)),
        @"headers":headers});
    fprintf(stderr, "[anisette-reference] status=reply mid_len=%lu otp_len=%lu lu_len=%lu sent=%d\n",
        (unsigned long)[headers[MID] length], (unsigned long)[headers[OTP] length],
        (unsigned long)[headers[LU] length], sent ? 1 : 0);
}

static void usage(void)
{
    fprintf(stderr, "Usage: macos_anisette_reference [--port 19839] --nonce-file PATH\n"
        "       macos_anisette_reference --metadata-self-test\n");
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        uint16_t port = REF_DEFAULT_PORT;
        const char *noncePath = NULL;
        bool selfTest = false, fixture = false;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--metadata-self-test") == 0) selfTest = true;
            else if (strcmp(argv[i], "--nonce-file") == 0 && i + 1 < argc) noncePath = argv[++i];
            else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
                char *end = NULL;
                const char *value = argv[++i];
                errno = 0;
                unsigned long parsed = strtoul(value, &end, 10);
                if (errno || end == value || *end || parsed == 0 || parsed > 65535) { usage(); return 2; }
                port = (uint16_t)parsed;
            }
#if defined(NEZHA_REFERENCE_TEST) && NEZHA_REFERENCE_TEST
            else if (strcmp(argv[i], "--fixture") == 0) fixture = true;
#endif
            else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
                usage(); return 0;
            } else { usage(); return 2; }
        }
        NSString *nonce = selfTest ? nil : read_nonce_file(noncePath);
        if (!selfTest && nonce == nil) {
            fprintf(stderr, "[anisette-reference] status=invalid_nonce_file\n"); return 2;
        }
        NSString *status = @"ready";
        Class utilities = fixture ? Nil : load_aos(&status);
        if (selfTest) {
            NSDictionary *headers = reference_headers(utilities, fixture, &status);
            NSData *json = [NSJSONSerialization dataWithJSONObject:metadata(headers, status, fixture)
                options:0 error:nil];
            if (json) { (void)write_all(STDOUT_FILENO, json.bytes, json.length); (void)write_all(STDOUT_FILENO, "\n", 1); }
            return headers != nil ? 0 : 1;
        }
        if (!fixture && utilities == Nil) {
            fprintf(stderr, "[anisette-reference] status=%s\n", status.UTF8String); return 1;
        }
        struct sigaction action;
        memset(&action, 0, sizeof(action));
        action.sa_handler = on_signal;
        sigemptyset(&action.sa_mask);
        sigaction(SIGINT, &action, NULL);
        sigaction(SIGTERM, &action, NULL);
        signal(SIGPIPE, SIG_IGN);
        int listener = socket(AF_INET, SOCK_STREAM, 0);
        if (listener < 0) { fprintf(stderr, "[anisette-reference] status=socket_failed\n"); return 1; }
        int reuse = 1;
        (void)setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        struct sockaddr_in address;
        memset(&address, 0, sizeof(address));
        address.sin_len = sizeof(address);
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(listener, (struct sockaddr *)&address, sizeof(address)) != 0 || listen(listener, 16) != 0) {
            close(listener); fprintf(stderr, "[anisette-reference] status=listen_failed\n"); return 1;
        }
        fprintf(stderr, "[anisette-reference] status=listening port=%u fixture=%d\n", port, fixture ? 1 : 0);
        while (!g_stop) {
            int client = accept(listener, NULL, NULL);
            if (client < 0) { if (errno == EINTR) continue; break; }
            @autoreleasepool { handle_client(client, utilities, fixture, nonce); }
            close(client);
        }
        close(listener);
        fprintf(stderr, "[anisette-reference] status=stopped\n");
        return 0;
    }
}
