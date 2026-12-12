#!/usr/bin/env python3
"""Mac CI: fixture-only server protocol and the extracted production TCP client."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import time


parser = argparse.ArgumentParser()
parser.add_argument("--work", type=Path, required=True)
args = parser.parse_args()
args.work.mkdir(parents=True, exist_ok=True)
root = Path(__file__).resolve().parents[1]
server_source = root / "tools/macos_anisette_reference.m"
client_source = root / "userland/store27_native_anisette.h"
production_bytes = client_source.read_bytes()
source = production_bytes.decode("utf-8")
start = source.index("/* BEGIN NEZHA_NATIVE_ANISETTE_REFERENCE */")
end = source.index("/* END NEZHA_NATIVE_ANISETTE_REFERENCE */", start)
production = source[start:end]
transport = []
for name in ("rw_nac_read_all", "rw_nac_write_all"):
    begin = source.index("static bool\n" + name + "(")
    finish = source.index("\n}\n", begin) + 3
    transport.append(source[begin:finish])

headers = r'''
#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "store27_nac_config.h"
static uint64_t g_nac_req_seq;
static rw_nac_signer_conf_t fixture_conf;
static NSString *last_log;
static void rw_read_cached_nac_conf(rw_nac_signer_conf_t *out) { *out = fixture_conf; }
static void rw_log(const char *format, ...)
{
    char text[2048];
    va_list args;
    va_start(args, format);
    int count = vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (count < 0 || count >= (int)sizeof(text)) exit(3);
    last_log = [[NSString alloc] initWithBytes:text length:(NSUInteger)count encoding:NSUTF8StringEncoding];
}
'''

fixture = r'''
static unsigned tests, assertions;
static NSString *const NONCE = @"fixture-reference-nonce-keep-private";
static NSArray *header_keys(void)
{
    return @[@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-LU", @"X-Apple-I-MD-RINFO"];
}
static void check(BOOL value, const char *reason)
{
    assertions++;
    if (!value) {
        fprintf(stderr, "FAIL client_case=%u assertion=%u %s\n", tests + 1, assertions, reason);
        exit(1);
    }
}
static void passed(void) { printf("CLIENT_CASE %u PASS\n", ++tests); }
static NSMutableDictionary *valid_reply(void)
{
    NSMutableDictionary *values = [@{
        @"X-Apple-I-MD":@"PRIVATE_OTP", @"X-Apple-I-MD-M":@"PRIVATE_MID",
        @"X-Apple-I-MD-LU":@"PRIVATE_LOCAL", @"X-Apple-I-MD-RINFO":@"84215040",
        @"X-Mme-Device-Id":@"PRIVATE_DEVICE", @"X-MMe-Client-Info":@"PRIVATE_INFO"} mutableCopy];
    return [@{@"op":@"anisette-headers-reply", @"source":@"native-macos-aos",
        @"nonce":NONCE, @"request":@41, @"generated":@1000, @"headers":values} mutableCopy];
}
static NSDictionary *parse_unchanged(id reply, NSString *nonce, uint64_t request, double now)
{
    NSData *before = reply ? [NSJSONSerialization dataWithJSONObject:reply
        options:NSJSONWritingFragmentsAllowed error:nil] : nil;
    id snapshot = before ? [NSJSONSerialization JSONObjectWithData:before
        options:NSJSONReadingFragmentsAllowed error:nil] : nil;
    NSDictionary *out = rw_native_reference_reply(reply, nonce, request, now);
    check(reply == nil || [reply isEqual:snapshot], "reply input mutated");
    return out;
}
int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc != 2) return 2;
        long port = strtol(argv[1], NULL, 10);
        check(port > 2 && port <= 65535, "fixture port");
        NSMutableDictionary *reply = valid_reply();
        NSDictionary *out = parse_unchanged(reply, NONCE, 41, 1000);
        check(out != nil && out.count == 4, "valid reply must return only four headers");
        for (NSString *key in header_keys()) check([out[key] isEqual:reply[@"headers"][key]], "header mismatch");
        check(out[@"X-Mme-Device-Id"] == nil && out[@"X-MMe-Client-Info"] == nil, "phone identity exported");
        passed();

        for (NSArray *change in @[
            @[@"op", @"unknown"], @[@"source", @"other-source"], @[@"nonce", @"PRIVATE_WRONG"],
            @[@"request", @42], @[@"request", @"41"], @[@"generated", @"1000"],
            @[@"headers", @[]], @[@"op", @1], @[@"source", @1], @[@"nonce", @1]]) {
            NSMutableDictionary *bad = valid_reply();
            bad[change[0]] = change[1];
            check(parse_unchanged(bad, NONCE, 41, 1000) == nil, "invalid envelope accepted");
        }
        check(parse_unchanged(nil, NONCE, 41, 1000) == nil, "nil reply accepted");
        check(parse_unchanged(@[], NONCE, 41, 1000) == nil, "array reply accepted");
        for (NSString *key in @[@"op", @"nonce", @"request", @"source", @"generated", @"headers"]) {
            NSMutableDictionary *bad = valid_reply();
            [bad removeObjectForKey:key];
            check(parse_unchanged(bad, NONCE, 41, 1000) == nil, "missing envelope field accepted");
        }
        passed();

        reply = valid_reply(); reply[@"request"] = @41.5;
        check(parse_unchanged(reply, NONCE, 41, 1000) == nil, "fractional request matched integer");
        reply = valid_reply(); reply[@"request"] = @YES;
        check(parse_unchanged(reply, NONCE, 1, 1000) == nil, "boolean request matched integer");
        passed();

        for (NSNumber *stamp in @[@910, @1030]) {
            reply = valid_reply(); reply[@"generated"] = stamp;
            check(parse_unchanged(reply, NONCE, 41, 1000) != nil, "inclusive freshness boundary");
        }
        for (NSNumber *stamp in @[@909.5, @1030.5]) {
            reply = valid_reply(); reply[@"generated"] = stamp;
            check(parse_unchanged(reply, NONCE, 41, 1000) == nil, "stale or future reply accepted");
        }
        passed();

        for (NSString *key in header_keys()) {
            for (id value in @[@"", @7, @[], [NSNull null]]) {
                reply = valid_reply(); reply[@"headers"][key] = value;
                check(parse_unchanged(reply, NONCE, 41, 1000) == nil, "bad header field accepted");
            }
            reply = valid_reply(); [reply[@"headers"] removeObjectForKey:key];
            check(parse_unchanged(reply, NONCE, 41, 1000) == nil, "missing header field accepted");
        }
        passed();

        reply = valid_reply();
        NSMutableString *mutable = [@"PRIVATE_ORIGINAL_MID" mutableCopy];
        reply[@"headers"][@"X-Apple-I-MD-M"] = mutable;
        out = parse_unchanged(reply, NONCE, 41, 1000);
        [mutable setString:@"PRIVATE_CHANGED_MID"];
        check([out[@"X-Apple-I-MD-M"] isEqual:@"PRIVATE_ORIGINAL_MID"], "returned strings were not copied");
        passed();

        memset(&fixture_conf, 0, sizeof(fixture_conf));
        fixture_conf.bridge_enabled = true;
        fixture_conf.address = htonl(INADDR_LOOPBACK);
        fixture_conf.port = (uint16_t)(port - 2);
        strlcpy(fixture_conf.nonce, NONCE.UTF8String, sizeof(fixture_conf.nonce));
        out = rw_fetch_native_reference_headers();
        check(out != nil && out.count == 4, "production TCP client/reference service round trip");
        check([out[@"X-Apple-I-MD"] length] == 40 && [out[@"X-Apple-I-MD-M"] length] == 80 &&
            [out[@"X-Apple-I-MD-LU"] length] == 48 && [out[@"X-Apple-I-MD-RINFO"] isEqual:@"84215040"],
            "native-reference fixture shapes");
        check(fixture_conf.port == port - 2 && g_nac_req_seq == 1, "port+2 mutated original configuration");
        check([last_log rangeOfString:NONCE].location == NSNotFound &&
            [last_log rangeOfString:@"PRIVATE_"].location == NSNotFound, "client log leaked fixture data");
        passed();

        rw_nac_signer_conf_t direct = fixture_conf;
        direct.port = (uint16_t)port;
        check(rw_native_reference_exchange(&direct) != nil && g_nac_req_seq == 2, "direct TCP exchange");
        strlcpy(direct.nonce, "fixture-wrong-nonce", sizeof(direct.nonce));
        check(rw_native_reference_exchange(&direct) == nil, "server nonce error was accepted");
        passed();

        uint64_t sequence = g_nac_req_seq;
        check(rw_native_reference_exchange(NULL) == nil, "null configuration");
        direct.bridge_enabled = false;
        check(rw_native_reference_exchange(&direct) == nil, "disabled configuration");
        direct.bridge_enabled = true; direct.port = 0;
        check(rw_native_reference_exchange(&direct) == nil, "zero port");
        direct.port = (uint16_t)port; direct.nonce[0] = '\0';
        check(rw_native_reference_exchange(&direct) == nil, "empty nonce");
        fixture_conf.port = 65534;
        check(rw_fetch_native_reference_headers() == nil && g_nac_req_seq == sequence, "port overflow guard");
        passed();

        printf("{\"client_tests\":%u,\"assertions\":%u,\"status\":\"passed\"}\n", tests, assertions);
    }
    return 0;
}
'''

objc_path = args.work / "native-anisette-client-test.m"
objc_path.write_text(headers + "\n".join(transport) + production + fixture)
clang = subprocess.check_output(["xcrun", "--sdk", "macosx", "--find", "clang"], text=True).strip()
sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
common = [clang, "-isysroot", sdk, "-O2", "-fobjc-arc", "-framework", "Foundation"]
server = args.work / "native-anisette-fixture"
production_server = args.work / "native-anisette-production"
client = args.work / "native-anisette-client-test"
subprocess.run(common + [str(server_source), "-o", str(production_server)], check=True)
subprocess.run(common + ["-DNEZHA_REFERENCE_TEST=1", str(server_source), "-o", str(server)], check=True)
subprocess.run(common + ["-I", str(root / "userland"), str(objc_path), "-o", str(client)], check=True)

NONCE = "fixture-reference-nonce-keep-private"
nonce_file = args.work / "fixture.nonce"
nonce_file.write_text(NONCE + "\n")
os.chmod(nonce_file, 0o600)
nonce_before = nonce_file.read_bytes()
assertions = 0
tests = 0


def check(condition, reason):
    global assertions
    assertions += 1
    if not condition:
        raise AssertionError(reason)


def passed():
    global tests
    tests += 1
    print(f"SERVER_CASE {tests} PASS")


def read_exact(connection, size):
    data = bytearray()
    while len(data) < size:
        chunk = connection.recv(size - len(data))
        if not chunk:
            return None
        data.extend(chunk)
    return bytes(data)


def wire(payload, fragmented=False, raw_length=None):
    body = payload if isinstance(payload, bytes) else json.dumps(payload).encode()
    length = len(body) if raw_length is None else raw_length
    with socket.create_connection(("127.0.0.1", port), timeout=3) as connection:
        frame = struct.pack(">I", length) + body
        if fragmented:
            for piece in (frame[:1], frame[1:3], frame[3:9], frame[9:]):
                connection.sendall(piece)
                time.sleep(0.005)
        else:
            connection.sendall(frame)
        connection.shutdown(socket.SHUT_WR)
        prefix = read_exact(connection, 4)
        if prefix is None:
            return None
        count = struct.unpack(">I", prefix)[0]
        check(0 < count <= 32768, "reply frame bound")
        data = read_exact(connection, count)
        check(data is not None, "complete response frame")
        check(connection.recv(1) == b"", "one request per connection")
        return json.loads(data)


guard = subprocess.run([str(production_server), "--fixture"], capture_output=True, text=True, timeout=5)
check(guard.returncode == 2, "production binary admitted fixture flag")
passed()
self_test = subprocess.run([str(server), "--fixture", "--metadata-self-test"],
    capture_output=True, text=True, timeout=5)
check(self_test.returncode == 0, "fixture metadata self-test")
self_metadata = json.loads(self_test.stdout)
check(self_metadata["status"] == "passed" and self_metadata["fixture"] is True, "fixture status")
check(sorted(v[1] for v in self_metadata["header_shapes"].values()) == [8, 40, 48, 80],
    "self-test emits only shapes")
check("headers" not in self_metadata and NONCE not in self_test.stdout, "self-test value leak")
passed()

with socket.socket() as reservation:
    reservation.bind(("127.0.0.1", 0))
    port = reservation.getsockname()[1]
process = subprocess.Popen([str(server), "--fixture", "--port", str(port),
    "--nonce-file", str(nonce_file)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
client_result = None
received_headers = {}
try:
    deadline = time.monotonic() + 10
    while True:
        if process.poll() is not None:
            raise AssertionError("fixture server exited before listening")
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                break
        except OSError:
            if time.monotonic() >= deadline:
                raise AssertionError("fixture server readiness timeout")
            time.sleep(0.05)

    now = int(time.time())
    reply = wire({"op":"anisette-headers", "nonce":NONCE, "request":7}, fragmented=True)
    check(reply["op"] == "anisette-headers-reply" and reply["nonce"] == NONCE and reply["request"] == 7,
        "success envelope correlation")
    check(reply["source"] == "native-macos-aos" and
        isinstance(reply["generated"], int) and now - 1 <= reply["generated"] <= time.time() + 1,
        "source/fresh generation timestamp")
    received_headers = reply["headers"]
    check(set(received_headers) == {"X-Apple-I-MD", "X-Apple-I-MD-M", "X-Apple-I-MD-LU", "X-Apple-I-MD-RINFO"},
        "reply must contain exactly the four reference fields")
    check(sorted(map(len, received_headers.values())) == [8, 40, 48, 80], "native reference shapes")
    passed()

    reply = wire({"op":"anisette-headers", "nonce":"fixture-wrong-nonce", "request":8})
    check(reply["error"] == "auth:bad_nonce" and "nonce" not in reply and "headers" not in reply,
        "wrong nonce response")
    passed()
    reply = wire({"op":"unknown", "nonce":NONCE, "request":9})
    check(reply["error"] == "proto:unknown_op" and reply["request"] == 9 and "headers" not in reply,
        "unknown operation response")
    passed()
    for malformed in ({"nonce":NONCE, "request":10}, {"op":1, "nonce":NONCE, "request":10},
            {"op":"anisette-headers", "nonce":NONCE, "request":"10"},
            {"op":"anisette-headers", "nonce":NONCE, "request":True},
            {"op":"anisette-headers", "nonce":NONCE}):
        reply = wire(malformed)
        check(reply["op"] == "error" and reply["error"] == "proto:invalid_request" and "headers" not in reply,
            "invalid request structure")
    passed()
    for malformed in ([], b"{broken", {"op":"anisette-headers", "request":11}):
        reply = wire(malformed)
        check(reply["op"] == "error" and "headers" not in reply and "nonce" not in reply,
            "malformed or unauthenticated frame")
    passed()
    for length, body in ((0, b""), (1500001, b""), (12, b"{}")):
        check(wire(body, raw_length=length) is None, "invalid or incomplete frame accepted")
    passed()
    large_request = (1 << 53) + 1
    reply = wire({"op":"anisette-headers", "nonce":NONCE, "request":large_request})
    check(reply["request"] == large_request, "request number precision")
    passed()

    client_run = subprocess.run([str(client), str(port)], capture_output=True, text=True, timeout=30)
    check(client_run.returncode == 0, "native client fixture failed")
    client_result = json.loads(client_run.stdout.strip().splitlines()[-1])
    check(client_result["status"] == "passed" and client_result["client_tests"] > 0, "client fixture result")
    check(NONCE not in client_run.stdout + client_run.stderr and
        "PRIVATE_" not in client_run.stdout + client_run.stderr, "client fixture output privacy")
    print(client_run.stdout, end="")
finally:
    process.terminate()
    try:
        stdout, stderr = process.communicate(timeout=5)
    except subprocess.TimeoutExpired:
        process.kill()
        stdout, stderr = process.communicate(timeout=5)
        raise AssertionError("fixture server termination timeout")

check(process.returncode == 0, "fixture server clean termination")
check(nonce_file.read_bytes() == nonce_before, "existing nonce file changed")
check(NONCE not in stdout + stderr, "server logged nonce")
for key, value in received_headers.items():
    if key != "X-Apple-I-MD-RINFO":
        check(value not in stdout + stderr, "server logged raw header")
passed()
receipt = {"native_anisette_reference_tests":tests + client_result["client_tests"],
    "status":"passed", "assertions":assertions + client_result["assertions"],
    "server_tests":tests, "client_tests":client_result["client_tests"], "fixture_only":True,
    "native_aos_called":False, "production_sha256":hashlib.sha256(production_bytes).hexdigest(),
    "server_source_sha256":hashlib.sha256(server_source.read_bytes()).hexdigest()}
(args.work / "result.json").write_text(json.dumps(receipt, indent=2) + "\n")
print(json.dumps(receipt))
