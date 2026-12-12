#!/usr/bin/env python3
"""Run native Objective-C tests for SRP metadata and transparent error forwarding."""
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
start = source.index("/* BEGIN NEZHA_SRP_REQUEST_METADATA")
end = source.index("/* END NEZHA_SRP_REQUEST_METADATA */", start)
production = source[start:end]

headers = r'''
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static NSMutableArray *fixture_logs;
static void rw_log(const char *format, ...)
{
    char line[8192];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (length < 0 || length >= (int)sizeof(line)) {
        fprintf(stderr, "FAIL metadata logger capacity\n");
        exit(1);
    }
    if (!fixture_logs) fixture_logs = [NSMutableArray new];
    [fixture_logs addObject:[[NSString alloc] initWithBytes:line length:(NSUInteger)length
        encoding:NSUTF8StringEncoding]];
}
'''

fixture = r'''
static NSString *const AH = @"kAppleIDAuthSupportAdditionalHeaders";
static NSString *const MID = @"X-Apple-I-MD-M";
static NSString *const OTP = @"X-Apple-I-MD";
static NSString *const LU = @"X-Apple-I-MD-LU";
static NSString *const RI = @"X-Apple-I-MD-RINFO";
static NSString *const DEV = @"X-Mme-Device-Id";
static NSString *const INFO = @"X-MMe-Client-Info";
static NSString *const TIME = @"X-Apple-I-Client-Time";
static unsigned tests, assertions, native_calls, hook_calls;
static void *last_self, *last_response, *last_error, *last_context, *last_completion;
static SEL last_selector;
static pthread_t last_thread;
static unsigned mode;
static NSException *original_exception;
static dispatch_queue_t callback_queue;
static dispatch_semaphore_t callback_gate;
static dispatch_semaphore_t callback_done;
static char queue_key;

static void check(BOOL condition, const char *reason)
{
    assertions++;
    if (!condition) {
        fprintf(stderr, "FAIL case=%u assertion=%u %s\n", tests + 1, assertions, reason);
        exit(1);
    }
}
static void passed(const char *name)
{
    printf("CASE %u PASS %s\n", ++tests, name);
}
static NSArray *tags(void) { return @[@"mid", @"otp", @"lu", @"rinfo", @"device", @"info", @"time"]; }
static id snapshot(id value)
{
    if ([value isKindOfClass:[NSDictionary class]]) {
        NSMutableDictionary *out = [NSMutableDictionary new];
        for (id key in value) out[key] = snapshot(value[key]);
        return [out copy];
    }
    if ([value isKindOfClass:[NSArray class]]) {
        NSMutableArray *out = [NSMutableArray new];
        for (id item in value) [out addObject:snapshot(item)];
        return [out copy];
    }
    if ([value conformsToProtocol:@protocol(NSCopying)]) return [value copy];
    return value;
}
static void safe_json(NSDictionary *metadata)
{
    NSData *data = [NSJSONSerialization dataWithJSONObject:metadata options:0 error:nil];
    check(data != nil, "metadata is not JSON-safe");
    NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    check([text rangeOfString:@"PRIVATE_"].location == NSNotFound, "fixture content leaked");
    id decoded = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    check([decoded isEqual:metadata], "metadata JSON round trip");
}
static void shape(NSDictionary *metadata, NSString *section, NSString *tag,
    NSInteger kind, NSUInteger length)
{
    id value = metadata[section][tag];
    check([value isKindOfClass:[NSArray class]] && [value count] == 2, "shape contract");
    check([value[0] isKindOfClass:[NSNumber class]] && [value[1] isKindOfClass:[NSNumber class]],
        "shape contains an original object");
    check([value[0] integerValue] == kind && [value[1] unsignedIntegerValue] == length,
        "shape kind or length");
}
static NSDictionary *request(id input)
{
    id before = snapshot(input);
    NSDictionary *metadata = rw_srp_request_metadata(input);
    NSSet *expected = [NSSet setWithArray:@[@"params_kind", @"cpd_kind", @"headers_kind",
        @"cpd_count", @"headers_count", @"cpd", @"headers", @"eq", @"cpd_routing", @"header_routing"]];
    check([metadata isKindOfClass:[NSDictionary class]] &&
        [[NSSet setWithArray:metadata.allKeys] isEqual:expected], "request metadata schema");
    for (NSString *key in @[@"params_kind", @"cpd_kind", @"headers_kind", @"cpd_count",
        @"headers_count", @"cpd_routing", @"header_routing"])
        check([metadata[key] isKindOfClass:[NSNumber class]], "request scalar leaks an object");
    for (NSString *section in @[@"cpd", @"headers", @"eq"]) {
        NSDictionary *values = metadata[section];
        check([values isKindOfClass:[NSDictionary class]] &&
            [[NSSet setWithArray:values.allKeys] isEqual:[NSSet setWithArray:tags()]], "tag schema");
        for (NSString *tag in tags()) {
            id value = values[tag];
            if ([section isEqual:@"eq"]) check([value isKindOfClass:[NSNumber class]], "equality shape");
            else check([value isKindOfClass:[NSArray class]] && [value count] == 2 &&
                [value[0] isKindOfClass:[NSNumber class]] && [value[1] isKindOfClass:[NSNumber class]],
                "field metadata leaks an object");
        }
    }
    check(input == nil || [before isEqual:input], "request input mutated");
    safe_json(metadata);
    return metadata;
}

@interface FixtureResponse : NSObject
@property(nonatomic) NSInteger errorCode;
@end
@implementation FixtureResponse
@end

static NSError *aias(id status)
{
    NSMutableDictionary *info = [@{NSLocalizedDescriptionKey:@"PRIVATE_ERROR_DESCRIPTION"} mutableCopy];
    if (status) info[@"Status"] = status;
    return [NSError errorWithDomain:@"com.apple.AppleIDAuthSupport" code:2 userInfo:info];
}
static NSDictionary *error_metadata(id response, id error)
{
    NSDictionary *before = [error isKindOfClass:[NSError class]] ? snapshot([error userInfo]) : nil;
    NSDictionary *metadata = rw_srp_error_metadata(response, error);
    NSSet *expected = [NSSet setWithArray:@[@"error_is_nserror", @"local_code", @"local_domain_aias",
        @"last_status_kind", @"last_ec_kind", @"last_ec", @"stored_ec_available", @"stored_ec",
        @"last_hsc_kind", @"last_hsc", @"secondary_available", @"secondary_required"]];
    check([metadata isKindOfClass:[NSDictionary class]] &&
        [[NSSet setWithArray:metadata.allKeys] isEqual:expected], "error metadata schema");
    for (id value in metadata.allValues)
        check([value isKindOfClass:[NSNumber class]], "error metadata leaks an original value");
    check(before == nil || [before isEqual:[error userInfo]], "error input mutated");
    safe_json(metadata);
    return metadata;
}
static void inspect_log(NSString *line, NSDictionary *expected)
{
    check([line rangeOfString:@"PRIVATE_"].location == NSNotFound, "log leaked fixture content");
    NSRange begin = [line rangeOfString:@"{"];
    check(begin.location != NSNotFound, "metadata log lacks JSON");
    NSData *data = [[line substringFromIndex:begin.location] dataUsingEncoding:NSUTF8StringEncoding];
    id parsed = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    check([parsed isEqual:expected], "logger changed metadata");
}

typedef void (^FixtureCompletion)(id, id);
@interface FixtureSRPService : NSObject
- (void)_parseFailedServerResponse:(id)response withError:(id)error
    context:(id)context completion:(FixtureCompletion)completion;
@end
@implementation FixtureSRPService
- (void)_parseFailedServerResponse:(id)response withError:(id)error
    context:(id)context completion:(FixtureCompletion)completion
{
    native_calls++;
    last_self = (__bridge void *)self;
    last_response = (__bridge void *)response;
    last_error = (__bridge void *)error;
    last_context = (__bridge void *)context;
    last_completion = (__bridge void *)completion;
    last_selector = _cmd;
    last_thread = pthread_self();
    if (mode == 2) @throw original_exception;
    if (mode == 3) {
        FixtureCompletion saved = [completion copy];
        dispatch_async(callback_queue, ^{
            dispatch_semaphore_wait(callback_gate, DISPATCH_TIME_FOREVER);
            if (saved) saved(response, error);
            dispatch_semaphore_signal(callback_done);
        });
        return;
    }
    if (completion) {
        completion(response, error);
        if (mode == 1) completion(response, error);
    }
}
@end

static void invoke(FixtureSRPService *service, id response, id error, id context,
    FixtureCompletion completion)
{
    unsigned before = native_calls;
    pthread_t thread = pthread_self();
    hook_calls++;
    @try {
        [service _parseFailedServerResponse:response withError:error context:context completion:completion];
    } @finally {
        check(native_calls == before + 1, "original call count");
        check(last_self == (__bridge void *)service, "original receiver");
        check(last_selector == @selector(_parseFailedServerResponse:withError:context:completion:),
            "original selector");
        check(last_response == (__bridge void *)response && last_error == (__bridge void *)error &&
            last_context == (__bridge void *)context && last_completion == (__bridge void *)completion,
            "original four parameters");
        check(pthread_equal(last_thread, thread), "original execution thread");
    }
}

int main(void)
{
    @autoreleasepool {
        NSMutableDictionary *cpd = [@{MID:@"PRIVATE_MID_A", OTP:@"PRIVATE_OTP_A", LU:@"PRIVATE_LOCAL_A",
            RI:@"33883392", DEV:@"PRIVATE_DEVICE_A", INFO:@"PRIVATE_CLIENT_A", TIME:@"PRIVATE_TIME_A",
            @"password":@"PRIVATE_PASSWORD_A", @"unknown":@"PRIVATE_UNUSED_A"} mutableCopy];
        NSMutableDictionary *hdrs = [cpd mutableCopy];
        [hdrs removeObjectForKey:@"password"];
        NSMutableDictionary *params = [@{@"cpd":cpd, AH:hdrs,
            @"Password":@"PRIVATE_OUTER_PASSWORD", @"Username":@"PRIVATE_ACCOUNT"} mutableCopy];
        NSDictionary *meta = request(params);
        check([meta[@"params_kind"] intValue] == 1 && [meta[@"cpd_kind"] intValue] == 1 &&
            [meta[@"headers_kind"] intValue] == 1, "dictionary kinds");
        check([meta[@"cpd_count"] unsignedIntegerValue] == cpd.count &&
            [meta[@"headers_count"] unsignedIntegerValue] == hdrs.count, "dictionary counts");
        NSArray *keys = @[MID, OTP, LU, RI, DEV, INFO, TIME];
        for (NSUInteger i = 0; i < keys.count; i++) {
            shape(meta, @"cpd", tags()[i], 1, [cpd[keys[i]] length]);
            shape(meta, @"headers", tags()[i], 1, [hdrs[keys[i]] length]);
            check([meta[@"eq"][tags()[i]] boolValue], "equal present fields");
        }
        check(params[@"cpd"] == cpd && params[AH] == hdrs, "input dictionary identity");
        passed("request-shape-and-preservation");

        NSMutableDictionary *mixed = [@{@"x-apple-i-md-m":cpd[MID], @"X-APPLE-I-MD":cpd[OTP],
            @"x-apple-i-md-lu":cpd[LU], @"x-apple-i-md-rinfo":cpd[RI],
            @"X-MME-DEVICE-ID":cpd[DEV], @"x-mme-client-info":cpd[INFO],
            @"x-apple-i-client-time":cpd[TIME], @17:@"PRIVATE_NONSTRING_KEY"} mutableCopy];
        meta = request(@{@"cpd":cpd, AH:mixed});
        for (NSString *tag in tags()) check([meta[@"eq"][tag] boolValue], "case-insensitive header lookup");
        mixed[MID] = @"PRIVATE_EXACT_OVERRIDE";
        meta = request(@{@"cpd":cpd, AH:mixed});
        shape(meta, @"headers", @"mid", 1, [mixed[MID] length]);
        check(![meta[@"eq"][@"mid"] boolValue], "exact key must take precedence");
        meta = request(@{@"cpd":cpd, @"AdditionalHeaders":mixed});
        check([meta[@"headers_kind"] intValue] == 0, "native outer key must remain exact");
        passed("case-lookup-and-exact-key-priority");

        const uint8_t bytes[] = {0x42, 0x17, 0x61};
        NSData *data = [NSData dataWithBytes:bytes length:sizeof(bytes)];
        NSDictionary *typed = @{MID:@"汉😀", OTP:@9, LU:data, RI:[NSNull null], DEV:@[@1], TIME:@""};
        NSDictionary *peer = @{MID:[@"汉😀" mutableCopy], OTP:@"9", LU:[data mutableCopy],
            RI:@19, DEV:[@[@1] mutableCopy], TIME:@""};
        meta = request(@{@"cpd":typed, AH:peer});
        shape(meta, @"cpd", @"mid", 1, 3);
        shape(meta, @"cpd", @"otp", 2, 0);
        shape(meta, @"headers", @"otp", 1, 1);
        shape(meta, @"cpd", @"lu", 3, sizeof(bytes));
        shape(meta, @"cpd", @"rinfo", 4, 0);
        shape(meta, @"cpd", @"device", 4, 0);
        shape(meta, @"cpd", @"info", 0, 0);
        shape(meta, @"cpd", @"time", 1, 0);
        check([meta[@"eq"][@"mid"] boolValue] && [meta[@"eq"][@"lu"] boolValue] &&
            [meta[@"eq"][@"device"] boolValue] && [meta[@"eq"][@"time"] boolValue], "isEqual semantics");
        check(![meta[@"eq"][@"otp"] boolValue] && ![meta[@"eq"][@"info"] boolValue],
            "different types or absent fields equality");
        passed("field-types-lengths-and-equality");

        meta = request(nil);
        check([meta[@"params_kind"] intValue] == 0, "nil parameter kind");
        for (id malformed in @[@"PRIVATE_INVALID_PARAMS", @1, data, @[], [NSNull null]]) {
            meta = request(malformed);
            check([meta[@"params_kind"] intValue] == 2 && [meta[@"cpd_count"] intValue] == 0 &&
                [meta[@"headers_count"] intValue] == 0, "non-dictionary parameters");
            for (NSString *tag in tags()) {
                shape(meta, @"cpd", tag, 0, 0);
                shape(meta, @"headers", tag, 0, 0);
                check(![meta[@"eq"][tag] boolValue], "absent equals absent");
            }
        }
        meta = request(@{@"cpd":@"PRIVATE_INVALID_CPD", AH:@[]});
        check([meta[@"cpd_kind"] intValue] == 2 && [meta[@"headers_kind"] intValue] == 2 &&
            [meta[@"cpd_count"] intValue] == 0 && [meta[@"headers_count"] intValue] == 0,
            "invalid nested dictionaries");
        passed("malformed-request-containers");

        const long long routing = 34359738375LL;
        meta = request(@{@"cpd":@{RI:[NSString stringWithFormat:@"%lld", routing]}, AH:@{RI:@(routing)}});
        check([meta[@"cpd_routing"] longLongValue] == routing &&
            [meta[@"header_routing"] longLongValue] == routing, "64-bit routing conversion");
        check(![meta[@"eq"][@"rinfo"] boolValue], "routing value equality must not replace object equality");
        meta = request(@{@"cpd":@{RI:@"PRIVATE_INVALID_NUMBER"}, AH:@{RI:data}});
        check([meta[@"cpd_routing"] longLongValue] == 0 && [meta[@"header_routing"] longLongValue] == 0,
            "invalid routing fallback");
        passed("routing-number-metadata");

        FixtureResponse *response = [FixtureResponse new];
        response.errorCode = -22410;
        NSError *error = aias(@{@"ec":@(-22410), @"em":@"PRIVATE_SERVER_MESSAGE", @"opaque":data});
        NSDictionary *emeta = error_metadata(response, error);
        check([emeta[@"error_is_nserror"] boolValue] && [emeta[@"local_code"] intValue] == 2 &&
            [emeta[@"local_domain_aias"] boolValue], "original local error metadata");
        check([emeta[@"last_status_kind"] intValue] == 1 && [emeta[@"last_ec_kind"] intValue] == 2 &&
            [emeta[@"last_ec"] longLongValue] == -22410 && [emeta[@"stored_ec_available"] boolValue] &&
            [emeta[@"stored_ec"] longLongValue] == -22410 && response.errorCode == -22410,
            "matching current and stored status");
        passed("current-error-status");

        emeta = error_metadata(response, aias(nil));
        check([emeta[@"last_status_kind"] intValue] == 0 && [emeta[@"last_ec_kind"] intValue] == 0 &&
            [emeta[@"last_ec"] intValue] == 0 && [emeta[@"stored_ec"] longLongValue] == -22410 &&
            [emeta[@"stored_ec_available"] boolValue], "missing current Status must not borrow stored ec");
        emeta = error_metadata(response, aias(@{}));
        check([emeta[@"last_status_kind"] intValue] == 1 && [emeta[@"last_ec_kind"] intValue] == 0,
            "empty current Status must remain distinct");
        emeta = error_metadata(response, aias(@"PRIVATE_INVALID_STATUS"));
        check([emeta[@"last_status_kind"] intValue] == 2 && [emeta[@"last_ec_kind"] intValue] == 0,
            "invalid current Status type");
        passed("missing-current-status-with-saved-error");

        emeta = error_metadata(response, aias(@{@"ec":@"-22417", @"em":@"PRIVATE_OTHER_MESSAGE"}));
        check([emeta[@"last_ec_kind"] intValue] == 1 && [emeta[@"last_ec"] longLongValue] == -22417 &&
            [emeta[@"stored_ec"] longLongValue] == -22410, "current and saved ec must remain distinct");
        emeta = error_metadata(response, aias(@{@"ec":data}));
        check([emeta[@"last_ec_kind"] intValue] == 3 && [emeta[@"last_ec"] intValue] == 0,
            "invalid ec value type");
        emeta = error_metadata(response, [NSError errorWithDomain:@"PRIVATE_OTHER_DOMAIN"
            code:23 userInfo:@{@"Status":@{@"ec":@(-4000000001LL)}}]);
        check(![emeta[@"local_domain_aias"] boolValue] && [emeta[@"local_code"] intValue] == 23 &&
            [emeta[@"last_ec"] longLongValue] == -4000000001LL, "other error domain or 64-bit ec");
        passed("different-current-and-saved-errors");

        emeta = error_metadata(nil, nil);
        check(![emeta[@"error_is_nserror"] boolValue] && ![emeta[@"stored_ec_available"] boolValue] &&
            [emeta[@"stored_ec"] intValue] == 0, "nil error and response");
        for (id invalid in @[@"PRIVATE_INVALID_ERROR", @{}, [NSNull null]]) {
            emeta = error_metadata(invalid, invalid);
            check(![emeta[@"error_is_nserror"] boolValue] && ![emeta[@"stored_ec_available"] boolValue] &&
                [emeta[@"last_status_kind"] intValue] == 0, "invalid error or response object");
        }
        emeta = error_metadata(@"PRIVATE_NO_ERRORCODE", error);
        check(![emeta[@"stored_ec_available"] boolValue] && [emeta[@"last_ec"] intValue] == -22410,
            "current status must not depend on stored accessor availability");
        passed("invalid-error-inputs");

        meta = request(params);
        rw_srp_log_metadata("request", meta);
        inspect_log(fixture_logs.lastObject, meta);
        emeta = error_metadata(response, error);
        rw_srp_log_metadata("response", emeta);
        inspect_log(fixture_logs.lastObject, emeta);
        passed("metadata-only-logging");

        Method method = class_getInstanceMethod([FixtureSRPService class],
            @selector(_parseFailedServerResponse:withError:context:completion:));
        check(method != NULL && strcmp(method_getTypeEncoding(method), "v48@0:8@16@24@32@?40") == 0,
            "original Objective-C block ABI");
        orig_ak_srp_failed_response = (void (*)(id, SEL, id, id, id, id))
            method_setImplementation(method, (IMP)hook_ak_srp_failed_response);
        check(orig_ak_srp_failed_response != NULL, "original method IMP");
        FixtureSRPService *service = [FixtureSRPService new];
        NSObject *context = [NSObject new];
        __block unsigned callbacks = 0;
        FixtureCompletion completion = ^(id result, id originalError) {
            callbacks++;
            check(result == response && originalError == error, "callback arguments");
        };
        NSUInteger log_count = fixture_logs.count;
        invoke(service, response, error, context, completion);
        check(callbacks == 1 && fixture_logs.count == log_count + 1, "single callback and metadata log");
        inspect_log(fixture_logs.lastObject, error_metadata(response, error));
        passed("hook-original-forwarding");

        mode = 1;
        callbacks = 0;
        invoke(service, response, error, context, completion);
        check(callbacks == 2, "original callback count changed");
        mode = 0;
        invoke(service, response, error, context, nil);
        check(callbacks == 2 && last_completion == NULL, "nil completion changed");
        passed("callback-count-and-nil-passthrough");

        original_exception = [NSException exceptionWithName:@"FixtureOriginal"
            reason:@"PRIVATE_ORIGINAL_EXCEPTION" userInfo:nil];
        mode = 2;
        BOOL caught = NO;
        @try { invoke(service, response, error, context, completion); }
        @catch (NSException *exception) { caught = exception == original_exception; }
        check(caught && callbacks == 2, "original exception changed or callback fabricated");
        mode = 0;
        passed("original-exception-passthrough");

        callback_queue = dispatch_queue_create("fixture.srp.callback", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_set_specific(callback_queue, &queue_key, &queue_key, NULL);
        callback_gate = dispatch_semaphore_create(0);
        callback_done = dispatch_semaphore_create(0);
        mode = 3;
        callbacks = 0;
        @autoreleasepool {
            NSString *captured = [NSString stringWithFormat:@"PRIVATE_%u", 731u];
            invoke(service, response, error, context, ^(id result, id callbackError) {
                callbacks++;
                check(result == response && callbackError == error && captured.length > 0,
                    "asynchronous callback contents or lifetime");
                check(dispatch_get_specific(&queue_key) == &queue_key, "original callback queue changed");
            });
        }
        dispatch_semaphore_signal(callback_gate);
        check(dispatch_semaphore_wait(callback_done, dispatch_time(DISPATCH_TIME_NOW, 5*NSEC_PER_SEC)) == 0,
            "asynchronous callback timeout");
        dispatch_sync(callback_queue, ^{});
        check(callbacks == 1, "asynchronous callback count");
        mode = 0;
        passed("async-callback-lifetime");

        unsigned remaining = hook_calls < 8 ? 8 - hook_calls : 0;
        log_count = fixture_logs.count;
        for (unsigned i = 0; i < 12; i++) invoke(service, response, error, context, nil);
        check(fixture_logs.count == log_count + remaining, "bounded logs must preserve every native call");
        void (*saved_original)(id, SEL, id, id, id, id) = orig_ak_srp_failed_response;
        orig_ak_srp_failed_response = NULL;
        unsigned before = native_calls;
        [service _parseFailedServerResponse:response withError:error context:context completion:completion];
        check(native_calls == before && callbacks == 1, "missing original must not fabricate execution");
        orig_ak_srp_failed_response = saved_original;
        for (NSString *line in fixture_logs)
            check([line rangeOfString:@"PRIVATE_"].location == NSNotFound, "captured log leaked fixture data");
        passed("log-budget-and-missing-original");

        printf("{\"srp_metadata_tests\":%u,\"status\":\"passed\",\"assertions\":%u}\n", tests, assertions);
    }
    return 0;
}
'''

target = args.work / "srp-request-metadata-test.m"
target.write_text(headers + production + fixture)
clang = subprocess.check_output(
    ["xcrun", "--sdk", "macosx", "--find", "clang"], text=True
).strip()
sdk = subprocess.check_output(
    ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True
).strip()
binary = args.work / "srp-request-metadata-test"
subprocess.run(
    [clang, "-isysroot", sdk, "-O2", "-fobjc-arc", "-fblocks", "-framework",
     "Foundation", str(target), "-o", str(binary)],
    check=True,
)
result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=60)
print(result.stdout, end="")
if result.stderr:
    print(result.stderr, end="")
result.check_returncode()
receipt = json.loads(result.stdout.strip().splitlines()[-1])
if (receipt.get("status") != "passed" or receipt.get("srp_metadata_tests", 0) < 1
        or receipt.get("assertions", 0) < 1):
    raise RuntimeError("SRP metadata runtime fixture did not produce a passing result")
receipt["production_sha256"] = hashlib.sha256(source_bytes).hexdigest()
receipt["production_block_sha256"] = hashlib.sha256(production.encode()).hexdigest()
(args.work / "result.json").write_text(json.dumps(receipt, indent=2) + "\n")
