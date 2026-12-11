#!/usr/bin/env python3
"""Exercise the production APNs hooks with native Security and Objective-C APIs."""
import argparse
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#import <Foundation/Foundation.h>
#import <Security/Security.h>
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
#include <assert.h>
#define RW_POSIX_MODE_IFMT 0170000u
#define RW_POSIX_MODE_IFREG 0100000u
#define RW_POSIX_MODE_IWGRP 0000020u
#define RW_POSIX_MODE_IROTH 0000004u
#define RW_POSIX_MODE_IWOTH 0000002u
#define RW_GRP_AA 1
static bool g_is_apsd = false;
static int g_hooks = 0;
static int rw_open_retry(const char *p, int f, mode_t m) { return open(p, f, m); }
static int64_t rw_monotonic_ms(void) {
 struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
 return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static bool rw_cache_is_fresh(int64_t at, int64_t now, int64_t ttl) {
 return at > 0 && now >= at && now - at < ttl;
}
static void rw_log(const char *f, ...) { va_list a; va_start(a, f); vfprintf(stderr, f, a); va_end(a); }
static void rw_record_boot_hooks(int group, int count) { (void)group; g_hooks += count; }
static bool rw_hook_method(const char *c, const char *s, bool is_class, IMP fn, IMP *orig) {
 Class cls = objc_getClass(c); SEL sel = sel_registerName(s);
 Method m = is_class ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
 if (!m) return false;
 *orig = method_setImplementation(m, fn); return true;
}
@interface APSIdentityUtilities : NSObject
- (BOOL)baaPushIdentityEnabled;
- (BOOL)useMultiIdentityProvider;
- (BOOL)deviceIdentitySupported;
- (BOOL)albertIdentitySupported;
@end
@implementation APSIdentityUtilities
- (BOOL)baaPushIdentityEnabled { return YES; }
- (BOOL)useMultiIdentityProvider { return YES; }
- (BOOL)deviceIdentitySupported { return YES; }
- (BOOL)albertIdentitySupported { return NO; }
@end
@interface APSKeychainClientIdentityProvider : NSObject
- (void)_copyClientIdentityFromKeychain:(SecIdentityRef *)out;
- (BOOL)hasUnderlyingIdentityChanged;
@end
@implementation APSKeychainClientIdentityProvider
- (void)_copyClientIdentityFromKeychain:(SecIdentityRef *)out { if (out) *out = NULL; }
- (BOOL)hasUnderlyingIdentityChanged { return YES; }
@end
#include "identity.inc"
static void forget_identity(void) {
 if (g_apsd_identity) CFRelease(g_apsd_identity);
 g_apsd_identity = NULL; g_apsd_last_attempt_ms = 0;
}
int main(int argc, const char **argv) {
 assert(argc == 2);
 @autoreleasepool {
  assert(rw_proc_is_apsd_only("apsd"));
  assert(!rw_proc_is_apsd_only("AppStore") && !rw_proc_is_apsd_only("akd"));
  assert(rw_apsd_p12_validate_stat(0100600, 1693));
  assert(!rw_apsd_p12_validate_stat(0100644, 1693));
  assert(!rw_apsd_p12_validate_stat(0100600, 0));
  APSIdentityUtilities *u = [APSIdentityUtilities new];
  APSKeychainClientIdentityProvider *p = [APSKeychainClientIdentityProvider new];
  install_apsd_hooks(); assert(g_hooks == 0);
  g_is_apsd = true; install_apsd_hooks(); assert(g_hooks == 6);
  assert([u baaPushIdentityEnabled] && [u useMultiIdentityProvider]);
  assert([u deviceIdentitySupported] && ![u albertIdentitySupported]);
  assert([p hasUnderlyingIdentityChanged]);
  NSData *fixture = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[1]]];
  assert(fixture.length > 128);
  assert([fixture writeToFile:@RW_APSD_IDENTITY_P12_PRIMARY atomically:NO]);
  assert(chmod(RW_APSD_IDENTITY_P12_PRIMARY, 0600) == 0);
  assert([[@"apnstest" dataUsingEncoding:NSUTF8StringEncoding]
      writeToFile:@RW_APSD_IDENTITY_PASS_PRIMARY atomically:NO]);
  assert(chmod(RW_APSD_IDENTITY_PASS_PRIMARY, 0600) == 0);
  forget_identity();
  assert(![u baaPushIdentityEnabled] && ![u useMultiIdentityProvider]);
  assert(![u deviceIdentitySupported] && [u albertIdentitySupported]);
  assert(![p hasUnderlyingIdentityChanged]);
  SecIdentityRef identity = NULL; [p _copyClientIdentityFromKeychain:&identity];
  assert(identity != NULL);
  SecKeyRef private_key = NULL; SecCertificateRef cert = NULL;
  assert(SecIdentityCopyPrivateKey(identity, &private_key) == errSecSuccess);
  assert(SecIdentityCopyCertificate(identity, &cert) == errSecSuccess);
  SecKeyRef public_key = SecCertificateCopyKey(cert);
  NSData *message = [@"nezha native APNs identity proof" dataUsingEncoding:NSUTF8StringEncoding];
  CFErrorRef error = NULL;
  CFDataRef signature = SecKeyCreateSignature(private_key,
   kSecKeyAlgorithmRSASignatureMessagePKCS1v15SHA1, (__bridge CFDataRef)message, &error);
  assert(signature != NULL && error == NULL);
  assert(SecKeyVerifySignature(public_key, kSecKeyAlgorithmRSASignatureMessagePKCS1v15SHA1,
   (__bridge CFDataRef)message, signature, &error));
  CFRelease(signature); CFRelease(public_key); CFRelease(cert); CFRelease(private_key); CFRelease(identity);
  g_is_apsd = false;
  assert([u baaPushIdentityEnabled] && [u useMultiIdentityProvider]);
  assert([u deviceIdentitySupported] && ![u albertIdentitySupported]);
  forget_identity();
  printf("APNS_NATIVE_TEST_PASS scopes=3 hooks=6 passthrough=1 p12=1 rsa_sha1=1\n");
 }
 return 0;
}
'''

SETUP_HARNESS = r'''
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <algorithm>
#include <vector>
#include <string>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <assert.h>
#include <dlfcn.h>
extern char **environ;
static std::string rw_json_escape(const std::string &v) { return v; }
#include "store27_apns_setup.h"
int main(int argc, const char **argv) {
 assert(argc == 3);
 @autoreleasepool {
  NSData *fixture = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[1]]];
  assert(nezha_apns_valid_p12((const uint8_t *)fixture.bytes, fixture.length, "apnstest"));
  uint8_t invalid[256] = {0}; assert(!nezha_apns_valid_p12(invalid, sizeof(invalid)));
  assert(nezha_apns_write_identity(argv[2], (const uint8_t *)fixture.bytes, fixture.length, getuid(), getgid()));
  struct stat st; assert(stat(argv[2], &st) == 0 && (st.st_mode & 0777) == 0600);
  NSData *written = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[2]]];
  assert([written isEqualToData:fixture]);
  printf("APNS_SETUP_NATIVE_TEST_PASS p12=1 invalid_rejected=1 atomic_file=1 mode600=1\n");
 }
 return 0;
}
'''

def run(args):
    subprocess.run([str(x) for x in args], check=True)

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--work', required=True, type=Path)
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    key, cert, fixture = work / 'fixture.key', work / 'fixture.crt', work / 'fixture.p12'
    run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
         '-subj', '/CN=NezhaAPNsTest', '-keyout', key, '-out', cert])
    run(['openssl', 'pkcs12', '-export', '-inkey', key, '-in', cert, '-out', fixture,
         '-passout', 'pass:apnstest', '-certpbe', 'PBE-SHA1-3DES', '-keypbe', 'PBE-SHA1-3DES', '-macalg', 'sha1'])
    text = (ROOT / 'userland/store27_apns_identity.inc').read_text()
    for name in ('apns_identity.p12', 'apns_identity.pass'):
        for directory in ('/private/var/nezha_store', '/private/var/mobile/Library/ApplePushService'):
            target = work / ('primary-' + name if 'nezha_store' in directory else 'fallback-' + name)
            target.unlink(missing_ok=True)
            text = text.replace(directory + '/' + name, str(target))
    (work / 'identity.inc').write_text(text)
    (work / 'identity.m').write_text(HARNESS)
    cc = subprocess.check_output(['xcrun', '--find', 'clang'], text=True).strip()
    sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
    run([cc, '-isysroot', sdk, '-fobjc-arc', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
         work / 'identity.m', '-framework', 'Foundation', '-framework', 'Security', '-o', work / 'identity-test'])
    run([work / 'identity-test', fixture])
    (work / 'setup.mm').write_text(SETUP_HARNESS)
    run([cc, '-isysroot', sdk, '-x', 'objective-c++', '-std=c++17', '-fobjc-arc', '-O1', '-Wall', '-Wextra', '-Werror',
         '-Wno-unused-function', '-Wno-unused-variable', '-I', ROOT / 'userland', work / 'setup.mm',
         '-framework', 'Foundation', '-framework', 'Security', '-lc++', '-o', work / 'setup-test'])
    run([work / 'setup-test', fixture, work / 'installed.p12'])
    (work / 'result.json').write_text(json.dumps(dict(native_security_passed=True,
        production_hooks=6, rsa_sha1_signature_verified=True, process_passthrough_verified=True,
        setup_atomic_file_verified=True, real_apns_connection_test=False), indent=2) + '\n')

if __name__ == '__main__':
    main()
