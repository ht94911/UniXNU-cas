#!/usr/bin/env python3
"""Exercise source pairing, immutable request copies and native callback semantics."""
from pathlib import Path
import argparse
import hashlib
import json
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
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
static NSMutableArray *fixture_logs;
static void rw_log(const char *format, ...) {
    char buffer[8192]; va_list args; va_start(args, format);
    int n = vsnprintf(buffer, sizeof(buffer), format, args); va_end(args);
    if (n < 0 || n >= (int)sizeof(buffer)) exit(2);
    if (fixture_logs == nil) fixture_logs = [NSMutableArray array];
    [fixture_logs addObject:[[NSString alloc] initWithBytes:buffer length:(NSUInteger)n encoding:NSUTF8StringEncoding]];
}
'''
FIXTURE = r'''
static unsigned cases, assertions, native_calls, callback_calls;
static BOOL deferred, native_saw_nil;
static id native_parameters, native_error;
static void (^pending)(id, id);
static pthread_t native_delivery_thread;
static NSString *const UUID1 = @"A1B2C3D4-E5F6-47A8-9123-456789ABCDEF";
static NSString *const UUID2 = @"11111111-2222-4333-8444-555555555555";
static NSString *const DEV = @"X-Mme-Device-Id";
static NSString *const MID = @"X-Apple-I-MD-M";
static NSString *const OTP = @"X-Apple-I-MD";
static NSString *const LU = @"X-Apple-I-MD-LU";
static NSString *const RI = @"X-Apple-I-MD-RINFO";
static NSString *const AH = @"kAppleIDAuthSupportAdditionalHeaders";
static void check(BOOL condition, const char *reason) {
    __atomic_add_fetch(&assertions, 1, __ATOMIC_RELAXED);
    if (!condition) { fprintf(stderr, "FAIL %s\n", reason); exit(1); }
}
static void passed(const char *name) { ++cases; printf("CASE %u PASS %s\n", cases, name); }
static void reset(void) {
    check(pending == nil, "consume earlier callback first");
    pthread_mutex_lock(&g_srp_local_identity_mu);
    g_srp_local_identity_samples = nil;
    g_srp_local_identity_uuid = nil;
    g_srp_local_identity_changed = NO;
    pthread_mutex_unlock(&g_srp_local_identity_mu);
    native_calls = callback_calls = 0;
    deferred = native_saw_nil = NO;
    native_parameters = native_error = nil;
    fixture_logs = [NSMutableArray array];
    g_srp_local_identity_log_count = g_ak_srp_parameters_log_count = 0;
}
static NSMutableDictionary *sample(NSString *otp) {
    return [@{DEV:UUID1, MID:@"synthetic-mid", OTP:otp, LU:@"synthetic-lu", RI:@"42"} mutableCopy];
}
static NSMutableDictionary *parameters(NSDictionary *material) {
    NSMutableDictionary *cpd = [material mutableCopy], *headers = [material mutableCopy];
    cpd[DEV] = headers[DEV] = @"native-device-id-00000001";
    cpd[@"ptkn"] = @"optional-push-field";
    cpd[@"other"] = @[@"unchanged-object"];
    headers[@"Other-Header"] = @"unchanged-header";
    return [@{@"cpd":cpd, AH:headers, @"outer":@[@"unchanged-outer"]} mutableCopy];
}
@interface FixtureHelper : NSObject
- (void)_authenticationParameters:(void (^)(id,id))completion;
@end
@implementation FixtureHelper
- (void)_authenticationParameters:(void (^)(id,id))completion {
    ++native_calls; native_saw_nil = completion == nil;
    if (completion == nil) return;
    if (deferred) pending = [completion copy];
    else { native_delivery_thread = pthread_self(); completion(native_parameters, native_error); }
}
@end
@interface FixtureResponse : NSObject
- (NSInteger)errorCode;
- (BOOL)isSecondaryActionRequired;
@end
@implementation FixtureResponse
- (NSInteger)errorCode { return -22410; }
- (BOOL)isSecondaryActionRequired { return YES; }
@end

int main(void) { @autoreleasepool {
    FixtureHelper *helper = [FixtureHelper new];
    SEL selector = @selector(_authenticationParameters:);
    orig_ak_srp_parameters = (void (*)(id,SEL,id))class_getMethodImplementation([FixtureHelper class], selector);
    reset();
    NSDictionary *material = sample(@"synthetic-otp");
    NSMutableDictionary *input = parameters(material);
    id baseline = rw_srp_parameters_without_push_token(input);
    check([baseline[@"cpd"][DEV] isEqual:@"native-device-id-00000001"] &&
        ![baseline[@"cpd"][DEV] isEqual:material[DEV]], "baseline preserves the separate native device field");
    passed("negative control reproduces the unchanged native device field");

    reset(); input = parameters(material);
    rw_srp_note_local_anisette_identity(material);
    NSDictionary *before = [input copy], *beforeCPD = [input[@"cpd"] copy], *beforeHeaders = [input[AH] copy];
    id output = rw_srp_parameters_with_local_adi_identity(input);
    check(output != input && output[@"cpd"] != input[@"cpd"] && output[AH] != input[AH], "three dictionaries copied");
    check([output[@"cpd"][DEV] isEqual:UUID1] && [output[AH][DEV] isEqual:UUID1], "both device fields use the paired profile UUID");
    check([input isEqual:before] && [input[@"cpd"] isEqual:beforeCPD] && [input[AH] isEqual:beforeHeaders], "original dictionaries immutable");
    check(output[@"outer"] == input[@"outer"] && output[@"cpd"][@"other"] == input[@"cpd"][@"other"], "other objects retain identity");
    for (NSString *key in rw_srp_local_identity_pair_keys()) check([output[@"cpd"][key] isEqual:material[key]] && [output[AH][key] isEqual:material[key]], "Anisette values preserved");
    passed("valid paired source changes copied device fields and preserves every other input");

    reset(); input = parameters(material);
    check(rw_srp_parameters_with_local_adi_identity(input) == input, "uncaptured source passes through");
    passed("absence of a validated local sample leaves the request untouched");

    for (NSString *key in rw_srp_local_identity_pair_keys()) {
        reset(); rw_srp_note_local_anisette_identity(material); input = parameters(material);
        input[@"cpd"][key] = @"different-value";
        check(rw_srp_parameters_with_local_adi_identity(input) == input, "different cpd pair passes through");
        passed([[NSString stringWithFormat:@"foreign CPD %@ is not combined with the source UUID", key] UTF8String]);
    }
    reset(); rw_srp_note_local_anisette_identity(material); input = parameters(material);
    input[AH][OTP] = @"different-header-otp";
    check(rw_srp_parameters_with_local_adi_identity(input) == input, "header pair must match too");
    passed("matching client data alone is insufficient when the HTTP header pair differs");

    reset(); NSMutableDictionary *bad = sample(@"synthetic-otp"); bad[DEV] = @"short-id";
    rw_srp_note_local_anisette_identity(bad); input = parameters(material);
    check(g_srp_local_identity_samples.count == 0 && rw_srp_parameters_with_local_adi_identity(input) == input, "invalid UUID rejected");
    passed("source UUID format is validated before capture");
    reset(); bad = sample(@"synthetic-otp"); bad[LU] = @42;
    rw_srp_note_local_anisette_identity(bad);
    check(g_srp_local_identity_samples.count == 0, "non-string source field rejected");
    passed("incomplete or differently typed source material leaves the cache empty");

    reset(); rw_srp_note_local_anisette_identity(material); input = parameters(material);
    [input[AH] removeObjectForKey:DEV];
    check(rw_srp_parameters_with_local_adi_identity(input) == input && input[AH][DEV] == nil, "missing native device field is not invented");
    passed("missing native header remains missing");

    reset(); rw_srp_note_local_anisette_identity(material); input = parameters(material);
    input[@"cpd"][DEV] = input[AH][DEV] = UUID1;
    check(rw_srp_parameters_with_local_adi_identity(input) == input, "already matching device returns original object");
    passed("an already paired request keeps its exact object identity");

    reset(); rw_srp_note_local_anisette_identity(material); input = parameters(material);
    for (NSString *key in @[@"cpd", AH]) {
        id dictionary = input[key]; dictionary[@"x-mme-device-id"] = dictionary[DEV]; [dictionary removeObjectForKey:DEV];
    }
    output = rw_srp_parameters_with_local_adi_identity(input);
    check([output[@"cpd"][@"x-mme-device-id"] isEqual:UUID1] && [output[AH][@"x-mme-device-id"] isEqual:UUID1] && output[AH][DEV] == nil, "native key spelling preserved");
    passed("case-insensitive lookup preserves existing HTTP key spelling");

    reset(); NSMutableString *mutableOTP = [@"synthetic-otp" mutableCopy]; bad = sample(mutableOTP);
    rw_srp_note_local_anisette_identity(bad); [mutableOTP appendString:@"-mutated"]; bad[DEV] = UUID2;
    input = parameters(material); output = rw_srp_parameters_with_local_adi_identity(input);
    check([output[AH][DEV] isEqual:UUID1] && [output[AH][OTP] isEqual:@"synthetic-otp"], "captured strings copied");
    passed("later caller mutation cannot change captured source material");

    reset(); rw_srp_note_local_anisette_identity(material); bad = sample(@"synthetic-otp"); bad[DEV] = UUID2;
    rw_srp_note_local_anisette_identity(bad); rw_srp_note_local_anisette_identity(material); input = parameters(material);
    check(g_srp_local_identity_changed && g_srp_local_identity_samples == nil && rw_srp_parameters_with_local_adi_identity(input) == input, "source identity change disables the comparison for this process");
    passed("source identity change never selects a new device during the same process");

    reset();
    for (unsigned i = 0; i < 10; ++i) rw_srp_note_local_anisette_identity(sample([NSString stringWithFormat:@"otp-%u",i]));
    input = parameters(sample(@"otp-0"));
    check(g_srp_local_identity_samples.count == 8 && rw_srp_parameters_with_local_adi_identity(input) == input, "old source evicted within eight entries");
    input = parameters(sample(@"otp-9")); output = rw_srp_parameters_with_local_adi_identity(input);
    check([output[AH][DEV] isEqual:UUID1], "latest retained source remains usable");
    passed("bounded sample lifetime retains recent paired requests only");

    reset(); rw_srp_note_local_anisette_identity(material); native_parameters = parameters(material);
    __block id delivered = nil; __block BOOL sameThread = NO;
    hook_ak_srp_parameters(helper, selector, ^(id p,id e) {
        ++callback_calls; delivered = p; sameThread = pthread_equal(pthread_self(),native_delivery_thread);
        check(e == nil && [p[@"cpd"][DEV] isEqual:UUID1] && [p[AH][DEV] isEqual:UUID1] && p[@"cpd"][@"ptkn"] == nil, "combined compatibility callback");
    });
    check(native_calls == 1 && callback_calls == 1 && delivered != nil && sameThread && native_parameters[@"cpd"][@"ptkn"] != nil, "one native call and original native delivery thread");
    passed("production callback applies both existing and new changes once on the native thread");

    reset(); rw_srp_note_local_anisette_identity(material); native_parameters = parameters(material);
    native_error = [NSError errorWithDomain:@"Fixture" code:9 userInfo:nil];
    hook_ak_srp_parameters(helper, selector, ^(id p,id e) {
        ++callback_calls; check(p == native_parameters && e == native_error, "native error and parameters forwarded exactly");
    });
    check(native_calls == 1 && callback_calls == 1, "error callback forwarded once");
    passed("native failure changes neither the original error nor its parameter objects");

    reset(); hook_ak_srp_parameters(helper, selector, nil);
    check(native_calls == 1 && native_saw_nil && callback_calls == 0, "nil completion forwarded to native method once");
    passed("nil completion remains native nil completion");

    reset(); rw_srp_note_local_anisette_identity(material); native_parameters = parameters(material); deferred = YES;
    dispatch_queue_t queue = dispatch_queue_create("fixture.srp.native.delivery", DISPATCH_QUEUE_SERIAL);
    static char queueKey; dispatch_queue_set_specific(queue, &queueKey, &queueKey, NULL);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    hook_ak_srp_parameters(helper, selector, ^(id p,id e) {
        ++callback_calls;
        check(dispatch_get_specific(&queueKey) == &queueKey && pthread_equal(pthread_self(),native_delivery_thread), "native asynchronous queue and thread preserved");
        check(e == nil && [p[AH][DEV] isEqual:UUID1] && native_parameters[@"cpd"][@"ptkn"] != nil, "deferred input stays immutable");
        dispatch_semaphore_signal(done);
    });
    check(pending != nil && native_calls == 1 && callback_calls == 0, "native method retains deferred block");
    dispatch_async(queue, ^{ native_delivery_thread = pthread_self(); void (^cb)(id,id) = pending; pending = nil; cb(native_parameters,native_error); });
    check(dispatch_semaphore_wait(done,dispatch_time(DISPATCH_TIME_NOW,3LL*NSEC_PER_SEC)) == 0 && callback_calls == 1, "deferred native completion finishes once");
    passed("asynchronous callback retains source pairing, original queue and block lifetime");

    reset(); g_srp_local_identity_log_count = 8;
    dispatch_apply(32, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0), ^(size_t i) { @autoreleasepool {
        NSDictionary *s = sample([NSString stringWithFormat:@"concurrent-otp-%zu",i]);
        rw_srp_note_local_anisette_identity(s); id p = parameters(s); id o = rw_srp_parameters_with_local_adi_identity(p);
        check(o == p || ([o[AH][DEV] isEqual:UUID1] && [o[@"cpd"][OTP] isEqual:s[OTP]] && [o[AH][OTP] isEqual:s[OTP]]), "concurrent snapshots never combine foreign pairs");
        check([p[AH][DEV] isEqual:@"native-device-id-00000001"], "concurrent native input remains immutable");
    }});
    check(g_srp_local_identity_samples.count <= 8 && !g_srp_local_identity_changed, "concurrent source remains stable and bounded");
    passed("concurrent capture and parameter reads cannot create a mixed source pair");

    reset(); rw_srp_note_local_anisette_identity(material);
    NSString *logs = [fixture_logs componentsJoinedByString:@"\n"];
    check(![logs containsString:UUID1] && ![logs containsString:@"synthetic-mid"] && ![logs containsString:@"synthetic-otp"] && ![logs containsString:@"synthetic-lu"], "only shape metadata emitted");
    passed("diagnostic messages omit source identities and authentication values");

    FixtureResponse *response = [FixtureResponse new];
    NSError *error = [NSError errorWithDomain:@"com.apple.AppleIDAuthSupport" code:2 userInfo:@{@"Status":@{@"ec":@-22410,@"hsc":@409}}];
    NSDictionary *metadata = rw_srp_error_metadata(response,error);
    check([metadata[@"last_hsc"] intValue] == 409 && [metadata[@"secondary_available"] boolValue] && [metadata[@"secondary_required"] boolValue] && [metadata[@"stored_ec"] intValue] == -22410, "native challenge flag and status metadata captured without changing response");
    passed("native second-factor flag and transport status are independently recorded");

    printf("{\"srp_local_adi_identity_tests\":%u,\"assertions\":%u,\"negative_control_reproduced\":true,\"status\":\"passed\"}\n",cases,assertions);
} return 0; }
'''

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    source = (ROOT / 'userland/libNezhaStore27.m').read_text()
    production = ''
    for marker in ('NEZHA_SRP_REQUEST_METADATA', 'NEZHA_SRP_LOCAL_ADI_IDENTITY', 'NEZHA_SRP_PARAMETERS_APNS_COMPAT'):
        start = source.index('/* BEGIN ' + marker)
        end = source.index('/* END ' + marker + ' */', start) + len('/* END ' + marker + ' */')
        production += source[start:end] + '\n'
    target, binary = args.work / 'srp-local-adi-identity-test.m', args.work / 'srp-local-adi-identity-test'
    target.write_text(HEADERS + production + FIXTURE)
    sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
    clang = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--find', 'clang'], text=True).strip()
    subprocess.run([clang, '-isysroot', sdk, '-O2', '-fobjc-arc', '-fblocks', '-Wall', '-Wextra',
        '-Wno-unused-function', '-framework', 'Foundation', str(target), '-o', str(binary)], check=True, timeout=90)
    run = subprocess.run([str(binary)], text=True, capture_output=True, timeout=30)
    sys.stdout.write(run.stdout); sys.stderr.write(run.stderr); run.check_returncode()
    reports = [json.loads(line) for line in run.stdout.splitlines() if line.startswith('{')]
    assert len(reports) == 1 and reports[0]['status'] == 'passed' and reports[0]['srp_local_adi_identity_tests'] >= 20
    reports[0]['production_sha256'] = hashlib.sha256(production.encode()).hexdigest()
    (args.work / 'result.json').write_text(json.dumps(reports[0], indent=2) + '\n')

if __name__ == '__main__':
    main()
