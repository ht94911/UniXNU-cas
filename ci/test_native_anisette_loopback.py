#!/usr/bin/env python3
"""Exercise the actual akd loopback decoder and HTTP boundary without private data."""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import subprocess

parser = argparse.ArgumentParser()
parser.add_argument('--work', type=Path, required=True)
work = parser.parse_args().work
work.mkdir(parents=True, exist_ok=True)
root = Path(__file__).resolve().parents[1]
path = root / 'userland/libNezhaStore27.m'
source = path.read_text()
start = source.index('/* BEGIN NEZHA_NATIVE_ANISETTE_LOOPBACK */')
end = source.index('/* END NEZHA_NATIVE_ANISETTE_LOOPBACK */', start)
production = source[start:end]
assert 'rw_read_cached_nac_conf' not in production
assert 'rw_native_reference_exchange' not in production
daemon = (root / 'userland/nezha-stored.mm').read_text()
assert '#include "store27_native_anisette.h"' in daemon
assert 'path_is_endpoint(path, "/v1/account/native-anisette")' in daemon
job = plistlib.loads((root / 'userland/org.unixnu.nezha.stored.plist').read_bytes())
assert job.get('UserName', 'root') == 'root'

prefix = r'''
#import <Foundation/Foundation.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
static NSData *reply_data;
static long reply_status;
static unsigned requests, checks;
static NSString *last_log;
static id rw_sapd_session(void) { return nil; }
static void check(BOOL value, const char *reason) {
    checks++; if (!value) { fprintf(stderr, "FAIL %s\n", reason); exit(1); }
}
static NSData *rw_sync_http_request(id session, NSMutableURLRequest *request,
    int timeout, size_t bound, long *status, void *unused) {
    (void)session; (void)unused; requests++;
    check([request.URL.host isEqualToString:@"127.0.0.1"] && request.URL.port.intValue == 6969,
        "request must stay on the original loopback service");
    check([request.URL.path isEqualToString:@"/v1/account/native-anisette"] &&
        [request.HTTPMethod isEqualToString:@"GET"], "wrong reference route");
    check(request.HTTPBody == nil && request.cachePolicy == NSURLRequestReloadIgnoringLocalCacheData,
        "configuration or stale response leaked into client request");
    check(timeout == 18 && bound == 65536, "request bounds changed");
    *status = reply_status; return reply_data;
}
static void rw_log(const char *format, ...) {
    char buffer[1024]; va_list args; va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args); va_end(args);
    last_log = [NSString stringWithUTF8String:buffer];
}
'''
fixture = r'''
int main(void) {
    @autoreleasepool {
        NSArray *keys = @[@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-LU", @"X-Apple-I-MD-RINFO"];
        NSDictionary *values = @{@"X-Apple-I-MD":@"fixture-one-time",
            @"X-Apple-I-MD-M":@"fixture-machine", @"X-Apple-I-MD-LU":@"fixture-local-user",
            @"X-Apple-I-MD-RINFO":@"17106176", @"X-Mme-Device-Id":@"must-stay-native",
            @"nonce":@"must-stay-in-root-service"};
        NSDictionary *valid = @{@"source":@"native-macos-aos", @"headers":values};
        NSDictionary *headers = rw_native_reference_http_reply(valid);
        check(headers.count == 4, "whitelist size");
        for (NSString *key in keys) check([headers[key] isEqual:values[key]], "header mismatch");
        check(headers[@"nonce"] == nil && headers[@"X-Mme-Device-Id"] == nil,
            "credential or device identity escaped the whitelist");
        check(rw_native_reference_http_reply(nil) == nil, "nil response accepted");
        check(rw_native_reference_http_reply(@[]) == nil, "array response accepted");
        check(rw_native_reference_http_reply(@{@"source":@"local-profile", @"headers":values}) == nil,
            "reference source changed silently");
        for (NSString *key in keys) {
            NSMutableDictionary *bad = [values mutableCopy]; [bad removeObjectForKey:key];
            check(rw_native_reference_http_reply(@{@"source":@"native-macos-aos", @"headers":bad}) == nil,
                "incomplete paired headers accepted");
        }
        NSMutableDictionary *bad = [values mutableCopy]; bad[keys[0]] = @42;
        check(rw_native_reference_http_reply(@{@"source":@"native-macos-aos", @"headers":bad}) == nil,
            "non-string header accepted");
        reply_data = [NSJSONSerialization dataWithJSONObject:valid options:0 error:nil];
        reply_status = 200;
        check(rw_fetch_native_reference_headers().count == 4 && requests == 1, "loopback result lost");
        check(![last_log containsString:@"fixture-machine"] && ![last_log containsString:@"fixture-one-time"] &&
            ![last_log containsString:@"must-stay"], "private contents logged");
        reply_status = 503;
        check(rw_fetch_native_reference_headers() == nil && requests == 2, "503 retried or treated as success");
        reply_status = 200; reply_data = [@"invalid-json" dataUsingEncoding:NSUTF8StringEncoding];
        check(rw_fetch_native_reference_headers() == nil, "invalid JSON accepted");
        reply_data = nil;
        check(rw_fetch_native_reference_headers() == nil, "empty response accepted");
        printf("LOOPBACK_ASSERTIONS %u\n", checks);
    }
    return 0;
}
'''
unit = work / 'loopback.m'
unit.write_text(prefix + production + fixture)
binary = work / 'loopback-test'
sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
subprocess.run(['xcrun', 'clang', '-isysroot', sdk, '-fobjc-arc', '-O2', str(unit),
    '-framework', 'Foundation', '-o', str(binary)], check=True)
executed = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
print(executed.stdout, end='')
assertions = int(re.search(r'LOOPBACK_ASSERTIONS (\d+)', executed.stdout).group(1))
result = dict(status='passed', native_anisette_loopback_assertions=assertions,
    original_akd_config_read_removed=True, daemon_job_runs_as_root=True,
    client_source_sha256=hashlib.sha256(path.read_bytes()).hexdigest())
(work / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
print('NATIVE_ANISETTE_LOOPBACK_PASS', flush=True)
