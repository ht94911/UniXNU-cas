#!/usr/bin/env python3
"""Exercise the production SRP completion wrapper with the native macOS runtime."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BEGIN = "/* BEGIN NEZHA_SRP_PARAMETERS_APNS_COMPAT"
END = "/* END NEZHA_SRP_PARAMETERS_APNS_COMPAT */"

HEADERS = r'''
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <dispatch/dispatch.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void rw_log(const char *format, ...) { (void)format; }
'''

FIXTURE = r'''
typedef void (^FixtureCompletion)(id, id);
static unsigned checks, cases;
static unsigned nativeCalls, callbackCalls, probeDeallocations;
static BOOL deferred, sawNilCompletion;
static __weak id observedSelf;
static SEL observedSelector;
static id nativeParameters, nativeError;
static FixtureCompletion pending;
static pthread_t deliveryThread;
static char deliveryQueueKey;

static void check(BOOL condition, const char *message) {
    ++checks;
    if (!condition) {
        fprintf(stderr, "FAIL %s\n", message);
        exit(1);
    }
}

static void passed(const char *name) {
    ++cases;
    printf("CASE %u PASS %s\n", cases, name);
}

@interface FixtureLifetimeProbe : NSObject
@property(nonatomic) NSUInteger marker;
@end
@implementation FixtureLifetimeProbe
- (void)dealloc { ++probeDeallocations; }
@end

@interface FixtureSRPHelper : NSObject
- (void)_authenticationParameters:(FixtureCompletion)completion;
@end
@implementation FixtureSRPHelper
- (void)_authenticationParameters:(FixtureCompletion)completion {
    ++nativeCalls;
    observedSelf = self;
    observedSelector = _cmd;
    sawNilCompletion = completion == nil;
    if (completion == nil) return;
    if (deferred) {
        pending = [completion copy];
    } else {
        deliveryThread = pthread_self();
        completion(nativeParameters, nativeError);
    }
}
@end

static void reset_native(void) {
    check(pending == nil, "previous native completion must have been consumed");
    nativeCalls = callbackCalls = 0;
    deferred = sawNilCompletion = NO;
    observedSelf = nil;
    observedSelector = NULL;
    nativeParameters = nativeError = nil;
}

static void check_native_call(FixtureSRPHelper *helper) {
    check(nativeCalls == 1, "original implementation must run exactly once");
    check(observedSelf == helper, "original receiver must survive forwarding");
    check(observedSelector == @selector(_authenticationParameters:),
          "original selector must survive forwarding");
}

int main(void) {
    @autoreleasepool {
        NSObject *opaque = [NSObject new], *nested = [NSObject new];
        NSMutableDictionary *headers = [@{@"fixture-header": opaque} mutableCopy];
        NSMutableDictionary *cpd = [@{@"ptkn": @"fixture-push-token",
            @"keep": nested, @"number": @7} mutableCopy];
        NSMutableDictionary *parameters = [@{@"cpd": cpd,
            @"kAppleIDAuthSupportAdditionalHeaders": headers,
            @"unrelated": opaque} mutableCopy];
        NSDictionary *originalCPD = [cpd copy];
        NSDictionary *originalParameters = [parameters copy];

        id filtered = rw_srp_parameters_without_push_token(parameters);
        check([filtered isKindOfClass:[NSDictionary class]] && filtered != parameters,
              "present optional key requires an independent outer dictionary");
        id filteredCPD = filtered[@"cpd"];
        check([filteredCPD isKindOfClass:[NSDictionary class]] && filteredCPD != cpd,
              "present optional key requires an independent cpd dictionary");
        check(filteredCPD[@"ptkn"] == nil && cpd[@"ptkn"] != nil,
              "only the copy may lose the optional push-token key");
        check([filteredCPD isEqualToDictionary:@{@"keep": nested, @"number": @7}],
              "every unrelated cpd entry must remain");
        check([filtered count] == [parameters count] &&
              filtered[@"unrelated"] == opaque &&
              filtered[@"kAppleIDAuthSupportAdditionalHeaders"] == headers &&
              filteredCPD[@"keep"] == nested,
              "header and unrelated object identities must remain");
        check([cpd isEqualToDictionary:originalCPD] &&
              [parameters isEqualToDictionary:originalParameters] &&
              parameters[@"cpd"] == cpd,
              "both original dictionaries must remain unchanged");
        passed("two-level copy removes only cpd.ptkn and preserves all other objects");

        NSMutableDictionary *emptyCPD = [NSMutableDictionary new];
        NSDictionary *withoutCPD = @{@"other": opaque};
        NSDictionary *withoutToken = @{@"cpd": emptyCPD, @"other": opaque};
        check(rw_srp_parameters_without_push_token(withoutCPD) == withoutCPD,
              "absent cpd must preserve original object identity");
        check(rw_srp_parameters_without_push_token(withoutToken) == withoutToken &&
              withoutToken[@"cpd"] == emptyCPD,
              "absent ptkn must preserve outer and inner object identities");
        passed("missing optional keys return the original object");

        check(rw_srp_parameters_without_push_token(nil) == nil,
              "nil parameters must stay nil");
        for (id value in @[[NSNull null], @7, @"fixture-string", @[@"fixture-array"]]) {
            check(rw_srp_parameters_without_push_token(value) == value,
                  "non-dictionary parameters must pass through unchanged");
        }
        passed("nil and non-dictionary parameters pass through");

        for (id value in @[[NSNull null], @7, @"fixture-string", @[@"fixture-array"]]) {
            NSDictionary *badCPD = @{@"cpd": value, @"other": opaque};
            check(rw_srp_parameters_without_push_token(badCPD) == badCPD,
                  "non-dictionary cpd must preserve the whole original reply");
        }
        passed("unexpected cpd types preserve the original reply");

        NSDictionary *nullToken = @{@"cpd": @{@"ptkn": [NSNull null], @"keep": nested}};
        NSDictionary *nullFiltered = rw_srp_parameters_without_push_token(nullToken);
        check(nullFiltered != nullToken && [nullFiltered[@"cpd"] count] == 1 &&
              nullFiltered[@"cpd"][@"keep"] == nested &&
              nullFiltered[@"cpd"][@"ptkn"] == nil &&
              nullToken[@"cpd"][@"ptkn"] == [NSNull null],
              "optional-key removal depends on key presence, not token value type");
        passed("a present NSNull token is removed only from the copy");

        Method method = class_getInstanceMethod([FixtureSRPHelper class],
                                                @selector(_authenticationParameters:));
        check(method != NULL &&
              strcmp(method_getTypeEncoding(method), "v24@0:8@?16") == 0,
              "fixture must use the observed 24A446 void-plus-block ABI");
        orig_ak_srp_parameters = (void (*)(id, SEL, id))method_getImplementation(method);
        method_setImplementation(method, (IMP)hook_ak_srp_parameters);
        FixtureSRPHelper *helper = [FixtureSRPHelper new];

        reset_native();
        nativeParameters = parameters;
        __block id syncParameters = nil, syncError = nil;
        __block BOOL sameThread = NO;
        [helper _authenticationParameters:^(id reply, id error) {
            ++callbackCalls;
            syncParameters = reply;
            syncError = error;
            sameThread = pthread_equal(deliveryThread, pthread_self()) != 0;
        }];
        check_native_call(helper);
        check(callbackCalls == 1 && sameThread && syncError == nil,
              "synchronous completion must retain its count, thread and nil error");
        check(syncParameters != parameters && syncParameters[@"cpd"][@"ptkn"] == nil &&
              syncParameters[@"kAppleIDAuthSupportAdditionalHeaders"] == headers &&
              [cpd isEqualToDictionary:originalCPD],
              "wrapper must filter successful parameters without mutating native objects");
        passed("runtime-installed wrapper preserves native invocation and synchronous completion");

        NSError *failure = [NSError errorWithDomain:@"FixtureNativeSRP" code:-22410
                                           userInfo:@{@"fixture-detail": opaque}];
        for (id error in @[failure, [NSNull null]]) {
            reset_native();
            nativeParameters = parameters;
            nativeError = error;
            __block id errorParameters = nil, observedError = nil;
            [helper _authenticationParameters:^(id reply, id returnedError) {
                ++callbackCalls;
                errorParameters = reply;
                observedError = returnedError;
            }];
            check_native_call(helper);
            check(callbackCalls == 1 && errorParameters == parameters && observedError == error,
                  "any non-nil native error and its original parameters must pass through");
            check(errorParameters[@"cpd"] == cpd &&
                  [cpd isEqualToDictionary:originalCPD],
                  "an error reply must not be filtered or mutated");
        }
        passed("NSError and opaque error identities preserve the entire original reply");

        reset_native();
        nativeParameters = parameters;
        [helper _authenticationParameters:nil];
        check_native_call(helper);
        check(sawNilCompletion && callbackCalls == 0 && pending == nil,
              "nil completion must reach the original as nil without a synthetic callback");
        passed("nil completion is forwarded unchanged");

        for (id value in @[withoutToken, @"fixture-string", @{@"cpd": [NSNull null]}]) {
            reset_native();
            nativeParameters = value;
            __block id observed = nil;
            [helper _authenticationParameters:^(id reply, id error) {
                ++callbackCalls;
                observed = reply;
                check(error == nil, "successful passthrough must keep its nil error");
            }];
            check_native_call(helper);
            check(callbackCalls == 1 && observed == value,
                  "successful unmodified replies must retain exact object identity");
        }
        reset_native();
        [helper _authenticationParameters:^(id reply, id error) {
            ++callbackCalls;
            check(reply == nil && error == nil, "nil native reply must not become a dictionary");
        }];
        check_native_call(helper);
        check(callbackCalls == 1, "nil native reply must retain its completion count");
        passed("successful passthrough and nil replies preserve native values");

        reset_native();
        deferred = YES;
        nativeParameters = parameters;
        probeDeallocations = 0;
        __weak FixtureLifetimeProbe *weakProbe = nil;
        __block BOOL onDeliveryQueue = NO, deferredSameThread = NO, capturedProbeAlive = NO;
        __block id delayedParameters = nil, delayedError = nil;
        @autoreleasepool {
            FixtureLifetimeProbe *probe = [FixtureLifetimeProbe new];
            probe.marker = 73;
            weakProbe = probe;
            [helper _authenticationParameters:^(id reply, id error) {
                ++callbackCalls;
                capturedProbeAlive = probe.marker == 73;
                delayedParameters = reply;
                delayedError = error;
                onDeliveryQueue = dispatch_get_specific(&deliveryQueueKey) == &deliveryQueueKey;
                deferredSameThread = pthread_equal(deliveryThread, pthread_self()) != 0;
            }];
            probe = nil;
        }
        check_native_call(helper);
        check(callbackCalls == 0 && pending != nil && weakProbe != nil &&
              probeDeallocations == 0,
              "deferred completion must keep captured objects alive after the caller returns");
        dispatch_queue_t queue = dispatch_queue_create("fixture.srp.delivery", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_set_specific(queue, &deliveryQueueKey, &deliveryQueueKey, NULL);
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        dispatch_async(queue, ^{
            @autoreleasepool {
                FixtureCompletion completion = pending;
                pending = nil;
                deliveryThread = pthread_self();
                completion(nativeParameters, nativeError);
                completion = nil;
            }
            dispatch_semaphore_signal(done);
        });
        check(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 3LL * NSEC_PER_SEC)) == 0,
              "the delayed native completion must finish within the bounded fixture");
        check_native_call(helper);
        check(callbackCalls == 1 && capturedProbeAlive && onDeliveryQueue && deferredSameThread,
              "delayed completion must retain lifetime, native thread, queue and exactly-once delivery");
        check(delayedError == nil && delayedParameters != parameters &&
              delayedParameters[@"cpd"][@"ptkn"] == nil &&
              delayedParameters[@"kAppleIDAuthSupportAdditionalHeaders"] == headers &&
              [cpd isEqualToDictionary:originalCPD],
              "delayed success must apply only the same optional-key transformation");
        check(pending == nil && weakProbe == nil && probeDeallocations == 1,
              "captured objects must be released after native completion consumption");
        passed("delayed completion survives caller scope and retains native delivery semantics");

        printf("{\"srp_parameters_tests\":%u,\"assertions\":%u,\"status\":\"passed\"}\n",
               cases, checks);
    }
    return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True)
    work = parser.parse_args().work.resolve()
    source = (ROOT / "userland/libNezhaStore27.m").read_text(encoding="utf-8")
    if source.count(BEGIN) != 1 or source.count(END) != 1:
        raise RuntimeError("Expected one production SRP compatibility marker pair")
    start = source.index(BEGIN)
    end = source.index(END, start) + len(END)
    production = source[start:end]
    metadata_begin = source.index("/* BEGIN NEZHA_SRP_REQUEST_METADATA")
    metadata_end = source.index("/* END NEZHA_SRP_REQUEST_METADATA */", metadata_begin)
    local_begin = source.index("/* BEGIN NEZHA_SRP_LOCAL_ADI_IDENTITY")
    local_end = source.index("/* END NEZHA_SRP_LOCAL_ADI_IDENTITY */", local_begin)
    production = source[metadata_begin:metadata_end] + source[local_begin:local_end] + production
    work.mkdir(parents=True, exist_ok=True)
    target = work / "srp-parameters-test.m"
    binary = work / "srp-parameters-test"
    target.write_text(HEADERS + production + FIXTURE, encoding="utf-8")
    sdk = subprocess.check_output(
        ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True
    ).strip()
    clang = subprocess.check_output(
        ["xcrun", "--sdk", "macosx", "--find", "clang"], text=True
    ).strip()
    subprocess.run(
        [clang, "-isysroot", sdk, "-O2", "-fobjc-arc", "-fblocks",
         "-framework", "Foundation", str(target), "-o", str(binary)],
        check=True, timeout=60,
    )
    completed = subprocess.run(
        [str(binary)], text=True, capture_output=True, timeout=20
    )
    sys.stdout.write(completed.stdout)
    sys.stderr.write(completed.stderr)
    completed.check_returncode()
    lines = [line for line in completed.stdout.splitlines() if line.startswith("{")]
    if len(lines) != 1:
        raise RuntimeError("Native fixture did not return exactly one count receipt")
    result = json.loads(lines[0])
    if result.get("status") != "passed" or result.get("srp_parameters_tests") != 10:
        raise RuntimeError("Native fixture did not pass all ten SRP parameter cases")
    result["production_sha256"] = hashlib.sha256(production.encode("utf-8")).hexdigest()
    (work / "result.json").write_text(
        json.dumps(result, indent=2) + "\n", encoding="utf-8"
    )


if __name__ == "__main__":
    main()
