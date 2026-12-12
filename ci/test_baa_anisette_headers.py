#!/usr/bin/env python3
"""Exercise the production BAA header adapter with the Objective-C runtime."""
import argparse
import hashlib
import json
import subprocess
from pathlib import Path


parser = argparse.ArgumentParser()
parser.add_argument("--work", type=Path, required=True)
args = parser.parse_args()
args.work.mkdir(parents=True, exist_ok=True)
root = Path(__file__).resolve().parents[1]
source_bytes = (root / "userland/libNezhaStore27.m").read_bytes()
source = source_bytes.decode("utf-8")
start = source.index("/* BEGIN NEZHA_BAA_ANISETTE_HEADERS")
end = source.index("/* END NEZHA_BAA_ANISETTE_HEADERS */", start)
production = source[start:end]

headers = r'''
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void rw_log(const char *format, ...) { (void)format; }
'''

fixture = r'''
static NSString *const MID = @"X-Apple-I-MD-M";
static NSString *const OTP = @"X-Apple-I-MD";
static NSString *const LU = @"X-Apple-I-MD-LU";
static NSString *const RI = @"X-Apple-I-MD-RINFO";
static unsigned tests, assertions, native_calls;
static BOOL negative_control;
static void *last_self, *last_headers;
static SEL last_selector;
static pthread_t last_thread;
static NSException *next_exception;

static void check(BOOL value, const char *reason)
{
    assertions++;
    if (!value) {
        fprintf(stderr, "FAIL case=%u assertion=%u %s\n", tests + 1, assertions, reason);
        exit(1);
    }
}
static NSString *xpc_test_resolver(NSString *mid)
{
    return [mid isEqualToString:@"LOCAL_MID_MATCH_80"]
        ? @"0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF"
        : nil;
}

static void passed(const char *name)
{
    tests++;
    printf("CASE %u PASS %s\n", tests, name);
}

@interface FixtureDevice : NSObject
+ (instancetype)currentDevice;
- (NSString *)localUserUUID;
@end
@implementation FixtureDevice
+ (instancetype)currentDevice
{
    static FixtureDevice *device;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ device = [FixtureDevice new]; });
    return device;
}
/* Original 24A446 AKDevice implementation at 0x1a8aad0a8 returns nil. */
- (NSString *)localUserUUID { return nil; }
@end

@interface FixtureBAA : NSObject
@property(nonatomic, copy) NSString *machineID;
@property(nonatomic, copy) NSString *oneTimePassword;
@property(nonatomic) uint64_t routingInfo;
- (void)_addAnisetteHeaders:(id)headers;
@end
@implementation FixtureBAA
/* Reproduce the native mutator's MID/OTP/RINFO plus conditional local-user field. */
- (void)_addAnisetteHeaders:(id)headers
{
    native_calls++;
    last_self = (__bridge void *)self;
    last_headers = (__bridge void *)headers;
    last_selector = _cmd;
    last_thread = pthread_self();
    if (next_exception) {
        NSException *exception = next_exception;
        next_exception = nil;
        @throw exception;
    }
    if (![headers isKindOfClass:[NSMutableDictionary class]]) return;
    headers[MID] = self.machineID;
    headers[OTP] = self.oneTimePassword;
    headers[RI] = [NSString stringWithFormat:@"%llu", (unsigned long long)self.routingInfo];
    NSString *local = [[FixtureDevice currentDevice] localUserUUID];
    if (local != nil) headers[LU] = @"fixture-native-local-user-hash";
}
@end

static NSDictionary *source_headers(void)
{
    return @{MID: @"fixture-mid-A", OTP: @"fixture-otp-A", LU: @"fixture-local-A",
        RI: @"33883392", @"ignored-source-header": @"fixture-extra"};
}
static FixtureBAA *new_baa(NSDictionary *headers)
{
    FixtureBAA *object = [FixtureBAA new];
    object.machineID = headers[MID];
    object.oneTimePassword = headers[OTP];
    object.routingInfo = 33883392;
    return object;
}
static NSMutableDictionary *run(FixtureBAA *object, NSDictionary *seed)
{
    NSMutableDictionary *out = seed ? [seed mutableCopy] : [NSMutableDictionary dictionary];
    unsigned before = native_calls;
    [object _addAnisetteHeaders:out];
    check(native_calls == before + 1, "original must run exactly once");
    check(last_self == (__bridge void *)object, "original receiver changed");
    check(last_headers == (__bridge void *)out, "original dictionary changed");
    check(last_selector == @selector(_addAnisetteHeaders:), "original selector changed");
    check(pthread_equal(last_thread, pthread_self()), "original thread changed");
    return out;
}
static void expect_pair(NSDictionary *out, NSDictionary *source)
{
    check([out[MID] isEqual:source[MID]], "MID changed");
    check([out[OTP] isEqual:source[OTP]], "OTP changed");
    check([out[LU] isEqual:source[LU]], "local-user header is not from the same source");
    check([out[RI] isEqual:@"33883392"], "native routing info changed");
}

int main(void)
{
    @autoreleasepool {
        NSDictionary *valid = source_headers();
        FixtureBAA *baa = new_baa(valid);
        NSMutableDictionary *negative = run(baa, nil);
        check([[FixtureDevice currentDevice] localUserUUID] == nil, "negative device UUID");
        check(negative[LU] == nil && negative.count == 3, "old native path must omit MD-LU");
        check([negative[MID] isEqual:valid[MID]] && [negative[OTP] isEqual:valid[OTP]],
            "negative control must retain the valid pair");
        negative_control = YES;
        passed("native-negative-control");

        Method method = class_getInstanceMethod([FixtureBAA class],
            @selector(_addAnisetteHeaders:));
        check(method != NULL, "fixture method missing");
        check(strcmp(method_getTypeEncoding(method), "v24@0:8@16") == 0, "native method ABI");
        orig_baa_add_anisette_headers = (void (*)(id, SEL, id))
            method_setImplementation(method, (IMP)hook_baa_add_anisette_headers);
        check(orig_baa_add_anisette_headers != NULL, "original IMP missing");
        rw_baa_pair_anisette_headers(baa, valid);
        NSMutableDictionary *out = run(baa, nil);
        expect_pair(out, valid);
        check(out.count == 4, "adapter added unrelated source headers");
        passed("paired-object-restores-local-user");

        NSObject *sentinel = [NSObject new];
        NSDictionary *seed = @{@"X-Mme-Device-Id": @"fixture-native-device",
            @"X-Apple-I-Client-Time": @"2000-01-01T00:00:00Z",
            @"sentinel": sentinel, LU: @"fixture-old-local"};
        out = run(baa, seed);
        expect_pair(out, valid);
        check(out[@"sentinel"] == sentinel, "unrelated object identity changed");
        check([out[@"X-Mme-Device-Id"] isEqual:seed[@"X-Mme-Device-Id"]], "device ID changed");
        check([out[@"X-Apple-I-Client-Time"] isEqual:seed[@"X-Apple-I-Client-Time"]],
            "client time changed");
        check([seed[LU] isEqual:@"fixture-old-local"], "caller seed dictionary mutated");
        check(out.count == seed.count + 3, "unrelated header set changed");
        passed("preserves-other-headers");

        FixtureBAA *native = new_baa(valid);
        out = run(native, seed);
        check([out[LU] isEqual:seed[LU]], "unowned native object modified");
        check(run(native, nil)[LU] == nil, "unowned native object gained local-user data");
        passed("unowned-object-passthrough");

        baa.machineID = @"fixture-new-mid";
        out = run(baa, seed);
        check([out[MID] isEqual:@"fixture-new-mid"], "native changed MID lost");
        check([out[LU] isEqual:seed[LU]], "mismatched MID acquired stale local user");
        baa.machineID = valid[MID];
        baa.oneTimePassword = @"fixture-new-otp";
        out = run(baa, nil);
        check([out[OTP] isEqual:@"fixture-new-otp"] && out[LU] == nil,
            "mismatched OTP acquired stale local user");
        baa.oneTimePassword = valid[OTP];
        passed("rejects-changed-mid-or-otp");

        NSArray *bad_values = @[[NSNull null], @"", @42, @[]];
        for (id bad in bad_values) {
            NSMutableDictionary *input = [valid mutableCopy];
            if (bad == [NSNull null]) [input removeObjectForKey:LU];
            else input[LU] = bad;
            rw_baa_pair_anisette_headers(baa, valid);
            rw_baa_pair_anisette_headers(baa, input);
            check(run(baa, nil)[LU] == nil, "invalid local user kept a previous association");
        }
        passed("missing-or-invalid-local-user");

        for (NSString *key in @[MID, OTP]) {
            NSMutableDictionary *input = [valid mutableCopy];
            input[key] = @99;
            rw_baa_pair_anisette_headers(baa, valid);
            rw_baa_pair_anisette_headers(baa, input);
            check(run(baa, nil)[LU] == nil, "invalid pair kept a previous association");
        }
        rw_baa_pair_anisette_headers(baa, valid);
        rw_baa_pair_anisette_headers(baa, nil);
        check(run(baa, nil)[LU] == nil, "nil source kept a previous association");
        rw_baa_pair_anisette_headers(baa, valid);
        rw_baa_pair_anisette_headers(baa, (id)@"fixture-invalid-source");
        check(run(baa, nil)[LU] == nil, "non-dictionary source kept a previous association");
        rw_baa_pair_anisette_headers(nil, valid);
        passed("invalid-pair-and-source");

        __weak NSMutableDictionary *weak_source;
        @autoreleasepool {
            NSMutableString *mid = [@"fixture-mid-A" mutableCopy];
            NSMutableString *otp = [@"fixture-otp-A" mutableCopy];
            NSMutableString *lu = [@"fixture-local-A" mutableCopy];
            NSMutableDictionary *ephemeral = [@{MID:mid, OTP:otp, LU:lu} mutableCopy];
            weak_source = ephemeral;
            rw_baa_pair_anisette_headers(baa, ephemeral);
            [mid setString:@"mutated-mid"];
            [otp setString:@"mutated-otp"];
            [lu setString:@"mutated-local"];
            [ephemeral removeAllObjects];
        }
        check(weak_source == nil, "adapter retained caller's mutable source dictionary");
        for (int i = 0; i < 3; i++) expect_pair(run(baa, nil), valid);
        passed("snapshot-and-repeated-calls");

        NSMutableDictionary *second = [valid mutableCopy];
        second[MID] = @"fixture-mid-B";
        second[OTP] = @"fixture-otp-B";
        second[LU] = @"fixture-local-B";
        FixtureBAA *other = new_baa(second);
        rw_baa_pair_anisette_headers(other, second);
        expect_pair(run(other, nil), second);
        expect_pair(run(baa, nil), valid);
        baa.machineID = second[MID];
        baa.oneTimePassword = second[OTP];
        rw_baa_pair_anisette_headers(baa, second);
        expect_pair(run(baa, nil), second);
        passed("object-isolation-and-repairing");

        __block NSDictionary *async_result;
        dispatch_semaphore_t gate = dispatch_semaphore_create(0);
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        dispatch_queue_t queue = dispatch_queue_create("fixture.baa.headers", DISPATCH_QUEUE_SERIAL);
        @autoreleasepool {
            FixtureBAA *async_baa = new_baa(valid);
            rw_baa_pair_anisette_headers(async_baa, [valid mutableCopy]);
            dispatch_async(queue, ^{
                dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER);
                async_result = run(async_baa, nil);
                dispatch_semaphore_signal(done);
            });
        }
        dispatch_semaphore_signal(gate);
        check(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0,
            "asynchronous original path timed out");
        dispatch_sync(queue, ^{});
        expect_pair(async_result, valid);
        passed("async-retain-lifetime");

        __weak FixtureBAA *weak_object;
        @autoreleasepool {
            FixtureBAA *owned = new_baa(valid);
            weak_object = owned;
            NSMutableDictionary *input = [valid mutableCopy];
            input[@"unrelated-object"] = owned;
            rw_baa_pair_anisette_headers(owned, input);
            expect_pair(run(owned, nil), valid);
        }
        check(weak_object == nil, "association introduced an ownership cycle");
        passed("object-release-lifetime");

        NSArray *immutable = @[@{}, @[], @"fixture-output"];
        for (id destination in immutable) {
            unsigned before = native_calls;
            [baa _addAnisetteHeaders:destination];
            check(native_calls == before + 1 && last_headers == (__bridge void *)destination,
                "invalid destination was not forwarded unchanged");
        }
        unsigned before = native_calls;
        [baa _addAnisetteHeaders:nil];
        check(native_calls == before + 1 && last_headers == NULL, "nil destination forwarding");
        passed("destination-passthrough");

        NSException *expected = [NSException exceptionWithName:@"FixtureOriginal"
            reason:@"fixture exception" userInfo:nil];
        next_exception = expected;
        NSMutableDictionary *untouched = [NSMutableDictionary dictionary];
        before = native_calls;
        BOOL caught = NO;
        @try { [baa _addAnisetteHeaders:untouched]; }
        @catch (NSException *exception) { caught = exception == expected; }
        check(caught && native_calls == before + 1 && untouched.count == 0,
            "original exception was changed or caused a partial adapter write");
        passed("original-exception-passthrough");

        /* Cross-XPC NSSecureCoding deserialized AKBAAAttestationData (no associated object): */
        __atomic_store_n(&g_baa_xpc_local_user_resolver, xpc_test_resolver, __ATOMIC_RELEASE);

        FixtureBAA *xpcBaa = [FixtureBAA new];
        xpcBaa.machineID = @"LOCAL_MID_MATCH_80";
        xpcBaa.oneTimePassword = @"LOCAL_OTP_40";
        xpcBaa.routingInfo = 50660608ULL;
        NSMutableDictionary *xpcOut = [NSMutableDictionary dictionary];
        [xpcBaa _addAnisetteHeaders:xpcOut];
        check([xpcOut[LU] isEqualToString:@"0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF"],
            "cross-XPC matching MID must restore X-Apple-I-MD-LU");
        passed("xpc-local-user-restored-on-matching-mid");

        FixtureBAA *foreignBaa = [FixtureBAA new];
        foreignBaa.machineID = @"FOREIGN_MID_OTHER";
        foreignBaa.oneTimePassword = @"FOREIGN_OTP";
        foreignBaa.routingInfo = 50660608ULL;
        NSMutableDictionary *foreignOut = [NSMutableDictionary dictionary];
        [foreignBaa _addAnisetteHeaders:foreignOut];
        check(foreignOut[LU] == nil, "cross-XPC foreign MID must not receive local X-Apple-I-MD-LU");
        passed("xpc-local-user-skipped-on-foreign-mid");

        NSMutableDictionary *preOut = [NSMutableDictionary dictionaryWithObject:@"EXISTING_LU" forKey:LU];
        [xpcBaa _addAnisetteHeaders:preOut];
        check([preOut[LU] isEqualToString:@"EXISTING_LU"], "cross-XPC fallback must preserve existing X-Apple-I-MD-LU");
        passed("xpc-local-user-preserves-existing-lu");

        __atomic_store_n(&g_baa_xpc_local_user_resolver, NULL, __ATOMIC_RELEASE);

        printf("{\"baa_anisette_header_tests\":%u,\"negative_control_reproduced\":%s,"
            "\"status\":\"passed\",\"assertions\":%u}\n",
            tests, negative_control ? "true" : "false", assertions);
    }
    return 0;
}
'''

target = args.work / "baa-anisette-headers-test.m"
target.write_text(headers + production + fixture)
clang = subprocess.check_output(
    ["xcrun", "--sdk", "macosx", "--find", "clang"], text=True
).strip()
sdk = subprocess.check_output(
    ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True
).strip()
binary = args.work / "baa-anisette-headers-test"
subprocess.run(
    [clang, "-isysroot", sdk, "-O2", "-fobjc-arc", "-fblocks", "-framework",
     "Foundation", str(target), "-o", str(binary)],
    check=True,
)
run_result = subprocess.run(
    [str(binary)], capture_output=True, text=True, timeout=60
)
print(run_result.stdout, end="")
if run_result.stderr:
    print(run_result.stderr, end="")
run_result.check_returncode()
result = json.loads(run_result.stdout.strip().splitlines()[-1])
if (result.get("status") != "passed"
        or result.get("negative_control_reproduced") is not True
        or result.get("baa_anisette_header_tests", 0) < 1
        or result.get("assertions", 0) < 1):
    raise RuntimeError("BAA header runtime fixture did not produce a passing result")
result["production_sha256"] = hashlib.sha256(source_bytes).hexdigest()
result["production_block_sha256"] = hashlib.sha256(production.encode()).hexdigest()
(args.work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
