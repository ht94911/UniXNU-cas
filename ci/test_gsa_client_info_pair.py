#!/usr/bin/env python3
"""Verify ARC-safe AIASRequest and NSMutableURLRequest GSA client-info/device pairing."""
from pathlib import Path
import argparse
import hashlib
import json
import subprocess

ROOT = Path(__file__).resolve().parents[1]

HEADERS = r"""
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool g_is_akd = false;
static char g_proc[64] = "akd";
static NSMutableArray *fixture_logs;

static void rw_log(const char *format, ...) {
    char buffer[8192];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    if (n < 0 || n >= (int)sizeof(buffer)) exit(2);
    if (fixture_logs == nil) fixture_logs = [NSMutableArray array];
    [fixture_logs addObject:[[NSString alloc] initWithBytes:buffer length:(NSUInteger)n encoding:NSUTF8StringEncoding]];
}
"""

FIXTURE = r"""
static unsigned cases = 0, assertions = 0;
static int mock_aias_allocs = 0, mock_aias_deallocs = 0;
static NSString *const ADI_UUID = @"B0302114-1234-4567-89AB-CDEF01234567";
static NSString *const ADI_UUID_ALT = @"11111111-2222-4333-8444-555555555555";
static NSString *const IOS_UDID = @"00008140-001A2B3C4D5E6F78";
static NSString *const IOS_CI = @"<iPhone14,4> <iPhone OS;27.0.1;24A446> <com.apple.AuthKit/1 (com.apple.akd/1.0)>";
static NSString *const MAC_CI = @RW_ANI_GSA_CLIENT_INFO;

static void check(BOOL cond, const char *reason) {
    ++assertions;
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", reason);
        exit(1);
    }
}
static void passed(const char *name) {
    ++cases;
    printf("CASE %u PASS %s\n", cases, name);
}
static void reset_state(void) {
    pthread_mutex_lock(&g_srp_local_identity_mu);
    g_srp_local_identity_samples = nil;
    g_srp_local_identity_uuid = nil;
    g_srp_local_identity_changed = NO;
    pthread_mutex_unlock(&g_srp_local_identity_mu);
    __atomic_store_n(&g_gsa_device_id_resolver, NULL, __ATOMIC_RELEASE);
    g_aias_init_log_count = 0;
    g_gsa_req_hdr_log_count = 0;
    g_srp_local_identity_log_count = 0;
    fixture_logs = [NSMutableArray array];
    g_is_akd = false;
    strlcpy(g_proc, "akd", sizeof(g_proc));
}
static void seed_local_adi(NSString *uuid) {
    rw_srp_note_local_anisette_identity(@{
        @"X-Mme-Device-Id": uuid,
        @"X-Apple-I-MD-M": @"synthetic-mid-80",
        @"X-Apple-I-MD": @"synthetic-otp-40",
        @"X-Apple-I-MD-LU": @"synthetic-lu-64",
        @"X-Apple-I-MD-RINFO": @"50660608",
    });
}

@interface MockAIASRequest : NSObject
@property (nonatomic, strong) NSMutableURLRequest *URLRequest;
@property (nonatomic, strong) id capturedData;
@property (nonatomic, copy) NSString *capturedClientInfo;
@property (nonatomic, strong) NSDictionary *capturedAdditionalHeaders;
@property (nonatomic, assign) BOOL rejectedDuplicateHeader;
- (instancetype)initWithURL:(id)url data:(id)data clientInfo:(id)clientInfo
          proxiedClientInfo:(id)proxiedClientInfo companionClientInfo:(id)companionClientInfo
               appleITeamId:(id)appleITeamId appleIClientId:(id)appleIClientId
          additionalHeaders:(id)additionalHeaders;
@end

@implementation MockAIASRequest
+ (instancetype)alloc {
    ++mock_aias_allocs;
    return [super alloc];
}
- (void)dealloc {
    ++mock_aias_deallocs;
}
- (instancetype)initWithURL:(id)url data:(id)data clientInfo:(id)clientInfo
          proxiedClientInfo:(id)proxiedClientInfo companionClientInfo:(id)companionClientInfo
               appleITeamId:(id)appleITeamId appleIClientId:(id)appleIClientId
          additionalHeaders:(id)additionalHeaders {
    (void)proxiedClientInfo; (void)companionClientInfo; (void)appleITeamId; (void)appleIClientId;
    self = [super init];
    if (self) {
        self.capturedData = data;
        self.capturedClientInfo = clientInfo;
        self.capturedAdditionalHeaders = additionalHeaders;
        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
        NSString *ci = clientInfo != nil ? clientInfo : IOS_CI;
        [req setValue:ci forHTTPHeaderField:@"X-MMe-Client-Info"];
        if ([additionalHeaders isKindOfClass:[NSDictionary class]]) {
            for (NSString *k in (NSDictionary *)additionalHeaders) {
                if ([req valueForHTTPHeaderField:k] != nil) {
                    self.rejectedDuplicateHeader = YES;
                } else {
                    [req setValue:additionalHeaders[k] forHTTPHeaderField:k];
                }
            }
        }
        self.URLRequest = req;
    }
    return self;
}
@end

@interface NSMutableURLRequest (FixtureAuthKit)
- (void)ak_addClientInfoHeader;
- (void)ak_addDeviceUDIDHeader;
@end

@implementation NSMutableURLRequest (FixtureAuthKit)
- (void)ak_addClientInfoHeader {
    [self setValue:IOS_CI forHTTPHeaderField:@"X-MMe-Client-Info"];
}
- (void)ak_addDeviceUDIDHeader {
    [self setValue:IOS_UDID forHTTPHeaderField:@"X-Mme-Device-Id"];
}
@end

int main(void) {
    @autoreleasepool {
        SEL aiasSel = @selector(initWithURL:data:clientInfo:proxiedClientInfo:companionClientInfo:appleITeamId:appleIClientId:additionalHeaders:);
        Method mAias = class_getInstanceMethod([MockAIASRequest class], aiasSel);
        check(mAias != NULL, "MockAIASRequest init method present");
        orig_aias_init = (rw_aias_init_fn_t)method_setImplementation(mAias, (IMP)hook_aias_init);

        Method mCi = class_getInstanceMethod([NSMutableURLRequest class], @selector(ak_addClientInfoHeader));
        Method mUdid = class_getInstanceMethod([NSMutableURLRequest class], @selector(ak_addDeviceUDIDHeader));
        check(mCi != NULL && mUdid != NULL, "NSMutableURLRequest mock methods present");
        orig_ak_add_client_info_hdr = (void (*)(id, SEL))method_setImplementation(mCi, (IMP)hook_ak_add_client_info_hdr);
        orig_ak_add_device_udid_hdr = (void (*)(id, SEL))method_setImplementation(mUdid, (IMP)hook_ak_add_device_udid_hdr);

        reset_state();
        NSURL *uGsa = [NSURL URLWithString:@"https://gsa.apple.com/grandslam/GsService2"];
        NSURL *uGsas = [NSURL URLWithString:@"https://gsas.apple.com/grandslam/GsService2"];
        NSURL *uIdmsa = [NSURL URLWithString:@"https://idmsa.apple.com/appleauth/auth/verify/trusteddevice"];
        NSURL *uSubGsa = [NSURL URLWithString:@"https://p42.gsa.apple.com/grandslam/GsService2"];
        NSURL *uLoop = [NSURL URLWithString:@"http://127.0.0.1:6969/"];
        NSURL *uBuy = [NSURL URLWithString:@"https://p25-buy.itunes.apple.com/WebObjects/MZBuy.woa/wa/buyProduct"];
        NSURL *uAuthItunes = [NSURL URLWithString:@"https://auth.itunes.apple.com/auth/v1/native/fast"];
        NSURL *uSetupIcloud = [NSURL URLWithString:@"https://setup.icloud.com/setup/iosbuddy/loginDelegates"];
        check(rw_gsa_should_pair_identity(uGsa, NO), "gsa.apple.com pairs for non-akd");
        check(rw_gsa_should_pair_identity(uGsas, NO), "gsas.apple.com pairs for non-akd");
        check(rw_gsa_should_pair_identity(uIdmsa, NO), "idmsa.apple.com pairs for non-akd");
        check(rw_gsa_should_pair_identity(uSubGsa, NO), "sub.gsa.apple.com pairs for non-akd");
        check(!rw_gsa_should_pair_identity(uBuy, NO), "buy.itunes.apple.com untouched for non-akd");
        check(!rw_gsa_should_pair_identity(uAuthItunes, NO), "auth.itunes.apple.com untouched for non-akd");
        check(rw_gsa_should_pair_identity(uSetupIcloud, NO), "setup.icloud.com pairs for non-akd");
        check(!rw_gsa_should_pair_identity(uLoop, YES), "loopback never paired even for akd");
        check(rw_gsa_should_pair_identity(nil, YES), "akd pairs even before URL set");
        passed("host_and_process_gating");

        reset_state();
        g_is_akd = true;
        seed_local_adi(ADI_UUID);
        NSDictionary *origCpd = @{
            @"X-Mme-Device-Id": IOS_UDID,
            @"X-Apple-I-MD-M": @"mid-1",
            @"X-Apple-I-MD": @"otp-1",
            @"X-Apple-I-MD-RINFO": @"50660608",
        };
        NSDictionary *origData = @{@"o": @"init", @"u": @"user@example.invalid", @"cpd": origCpd};
        NSDictionary *origHdrs = @{
            @"X-Mme-Device-Id": IOS_UDID,
            @"X-Apple-I-MD-M": @"mid-1",
            @"X-Apple-I-MD": @"otp-1",
            @"X-Apple-I-MD-RINFO": @"50660608",
            @"X-MMe-Client-Info": IOS_CI,
        };
        @autoreleasepool {
            MockAIASRequest *r = [[MockAIASRequest alloc] initWithURL:uGsa data:origData clientInfo:IOS_CI
                proxiedClientInfo:nil companionClientInfo:nil appleITeamId:nil appleIClientId:nil additionalHeaders:origHdrs];
            check(r != nil, "AIASRequest created");
            check(!r.rejectedDuplicateHeader, "X-MMe-Client-Info stripped from additionalHeaders");
            check([[r.URLRequest valueForHTTPHeaderField:@"X-MMe-Client-Info"] isEqualToString:MAC_CI], "final HTTP X-MMe-Client-Info is Mac26");
            check([[r.URLRequest valueForHTTPHeaderField:@"X-Mme-Device-Id"] isEqualToString:ADI_UUID], "final HTTP X-Mme-Device-Id is ADI UUID");
            check([r.capturedData[@"cpd"][@"X-Mme-Device-Id"] isEqualToString:ADI_UUID], "cpd X-Mme-Device-Id rewritten");
            check(r.capturedData[@"cpd"][@"X-MMe-Client-Info"] == nil, "cpd X-MMe-Client-Info not added when absent");
            check([origCpd[@"X-Mme-Device-Id"] isEqualToString:IOS_UDID], "caller origCpd immutable");
            check([origHdrs[@"X-MMe-Client-Info"] isEqualToString:IOS_CI], "caller origHdrs immutable");
            check(fixture_logs.count >= 2, "diagnostic log emitted");
            check([fixture_logs.lastObject containsString:@"paired=1"], "log records paired=1");
            check(![fixture_logs.lastObject containsString:ADI_UUID], "log does not leak raw ADI UUID");
        }
        check(mock_aias_allocs == 1 && mock_aias_deallocs == 1, "ARC init/dealloc refcount exact (1/1)");
        passed("aias_srp_round1_pair_and_arc_refcount");

        reset_state();
        g_is_akd = true;
        seed_local_adi(ADI_UUID);
        NSDictionary *dataWithCi = @{
            @"o": @"complete",
            @"cpd": @{@"X-Mme-Device-Id": IOS_UDID, @"X-MMe-Client-Info": IOS_CI},
        };
        NSDictionary *hdrNoDev = @{@"X-Apple-I-MD-M": @"mid-2", @"X-Apple-I-MD": @"otp-2"};
        @autoreleasepool {
            MockAIASRequest *r = [[MockAIASRequest alloc] initWithURL:uGsa data:dataWithCi clientInfo:nil
                proxiedClientInfo:nil companionClientInfo:nil appleITeamId:nil appleIClientId:nil additionalHeaders:hdrNoDev];
            check([[r.URLRequest valueForHTTPHeaderField:@"X-MMe-Client-Info"] isEqualToString:MAC_CI], "nil clientInfo overridden to Mac26");
            check([r.capturedData[@"cpd"][@"X-MMe-Client-Info"] isEqualToString:MAC_CI], "existing cpd X-MMe-Client-Info synced to Mac26");
            check([[r.URLRequest valueForHTTPHeaderField:@"X-Mme-Device-Id"] isEqualToString:ADI_UUID], "missing header device added when MID present");
        }
        check(mock_aias_allocs == 2 && mock_aias_deallocs == 2, "ARC refcount exact (2/2)");
        passed("aias_nil_clientinfo_and_cpd_ci_sync");

        reset_state();
        g_is_akd = true;
        @autoreleasepool {
            MockAIASRequest *r = [[MockAIASRequest alloc] initWithURL:uGsa data:origData clientInfo:IOS_CI
                proxiedClientInfo:nil companionClientInfo:nil appleITeamId:nil appleIClientId:nil
                additionalHeaders:@{@"X-Mme-Device-Id": IOS_UDID}];
            check([[r.URLRequest valueForHTTPHeaderField:@"X-MMe-Client-Info"] isEqualToString:IOS_CI], "absent ADI keeps native clientInfo");
            check([[r.URLRequest valueForHTTPHeaderField:@"X-Mme-Device-Id"] isEqualToString:IOS_UDID], "absent ADI keeps native deviceId");
        }
        seed_local_adi(ADI_UUID);
        seed_local_adi(ADI_UUID_ALT);
        @autoreleasepool {
            MockAIASRequest *r = [[MockAIASRequest alloc] initWithURL:uGsa data:origData clientInfo:IOS_CI
                proxiedClientInfo:nil companionClientInfo:nil appleITeamId:nil appleIClientId:nil
                additionalHeaders:@{@"X-Mme-Device-Id": IOS_UDID}];
            check([[r.URLRequest valueForHTTPHeaderField:@"X-MMe-Client-Info"] isEqualToString:IOS_CI], "changed ADI disables rewrite");
            check([[r.URLRequest valueForHTTPHeaderField:@"X-Mme-Device-Id"] isEqualToString:IOS_UDID], "changed ADI keeps native deviceId");
        }
        check(mock_aias_allocs == 4 && mock_aias_deallocs == 4, "ARC refcount exact (4/4)");
        passed("absent_or_unstable_adi_safe_noop");

        reset_state();
        g_is_akd = false;
        strlcpy(g_proc, "AppStore", sizeof(g_proc));
        seed_local_adi(ADI_UUID);
        NSMutableURLRequest *reqA = [NSMutableURLRequest requestWithURL:uIdmsa];
        [reqA ak_addClientInfoHeader];
        [reqA ak_addDeviceUDIDHeader];
        rw_gsa_apply_paired_headers_to_request(reqA, g_is_akd);
        check([[reqA valueForHTTPHeaderField:@"X-MMe-Client-Info"] isEqualToString:MAC_CI], "order A idmsa clientInfo paired");
        check([[reqA valueForHTTPHeaderField:@"X-Mme-Device-Id"] isEqualToString:ADI_UUID], "order A idmsa deviceId paired");

        NSMutableURLRequest *reqB = [NSMutableURLRequest requestWithURL:uGsa];
        rw_gsa_apply_paired_headers_to_request(reqB, g_is_akd);
        [reqB ak_addClientInfoHeader];
        [reqB ak_addDeviceUDIDHeader];
        check([[reqB valueForHTTPHeaderField:@"X-MMe-Client-Info"] isEqualToString:MAC_CI], "order B gsa clientInfo stays paired");
        check([[reqB valueForHTTPHeaderField:@"X-Mme-Device-Id"] isEqualToString:ADI_UUID], "order B gsa deviceId stays paired");
        passed("nsmutableurlrequest_both_call_orders_on_gsa_idmsa");

        NSMutableURLRequest *reqSetup = [NSMutableURLRequest requestWithURL:uSetupIcloud];
        [reqSetup ak_addClientInfoHeader];
        [reqSetup ak_addDeviceUDIDHeader];
        rw_gsa_apply_paired_headers_to_request(reqSetup, NO);
        check([[reqSetup valueForHTTPHeaderField:@"X-MMe-Client-Info"] isEqualToString:MAC_CI], "setup.icloud.com pairs clientInfo");
        check([[reqSetup valueForHTTPHeaderField:@"X-Mme-Device-Id"] isEqualToString:ADI_UUID], "setup.icloud.com pairs deviceId");

        NSMutableURLRequest *reqAuthItunes = [NSMutableURLRequest requestWithURL:uAuthItunes];
        [reqAuthItunes ak_addClientInfoHeader];
        [reqAuthItunes ak_addDeviceUDIDHeader];
        rw_gsa_apply_paired_headers_to_request(reqAuthItunes, NO);
        check([[reqAuthItunes valueForHTTPHeaderField:@"X-MMe-Client-Info"] isEqualToString:IOS_CI], "auth.itunes.apple.com keeps iOS clientInfo");
        check([[reqAuthItunes valueForHTTPHeaderField:@"X-Mme-Device-Id"] isEqualToString:IOS_UDID], "auth.itunes.apple.com keeps iOS UDID");

        NSMutableURLRequest *reqBuy = [NSMutableURLRequest requestWithURL:uBuy];
        [reqBuy ak_addClientInfoHeader];
        [reqBuy ak_addDeviceUDIDHeader];
        rw_gsa_apply_paired_headers_to_request(reqBuy, NO);
        check([[reqBuy valueForHTTPHeaderField:@"X-MMe-Client-Info"] isEqualToString:IOS_CI], "buy.itunes.apple.com keeps iOS clientInfo");
        check([[reqBuy valueForHTTPHeaderField:@"X-Mme-Device-Id"] isEqualToString:IOS_UDID], "buy.itunes.apple.com keeps iOS UDID");
        passed("non_gsa_hosts_stay_native_ios");

        reset_state();
        g_is_akd = true;
        seed_local_adi(ADI_UUID);
        NSMutableURLRequest *reqAkdNoUrl = [[NSMutableURLRequest alloc] init];
        [reqAkdNoUrl ak_addClientInfoHeader];
        [reqAkdNoUrl ak_addDeviceUDIDHeader];
        check([[reqAkdNoUrl valueForHTTPHeaderField:@"X-MMe-Client-Info"] isEqualToString:MAC_CI], "akd nil-URL clientInfo paired");
        check([[reqAkdNoUrl valueForHTTPHeaderField:@"X-Mme-Device-Id"] isEqualToString:ADI_UUID], "akd nil-URL deviceId paired");

        NSMutableURLRequest *reqLoop = [NSMutableURLRequest requestWithURL:uLoop];
        [reqLoop ak_addClientInfoHeader];
        [reqLoop ak_addDeviceUDIDHeader];
        check([[reqLoop valueForHTTPHeaderField:@"X-MMe-Client-Info"] isEqualToString:IOS_CI], "akd loopback never paired");
        check([[reqLoop valueForHTTPHeaderField:@"X-Mme-Device-Id"] isEqualToString:IOS_UDID], "akd loopback deviceId never paired");
        passed("akd_nil_url_and_loopback_exclusion");

        /* Case 8: rw_gsa_pair_client_info_preserving_app preserves AppleAccount 3rd bracket */
        NSString *aaIosCi = @"<iPhone14,4> <iPhone OS;27.0.1;24A446> <com.apple.AppleAccount/1.0 (com.apple.Preferences/1.0)>";
        NSString *aaMacCi = @"<MacBookPro13,3> <Mac OS X;26.6;25F84> <com.apple.AppleAccount/1.0 (com.apple.Preferences/1.0)>";
        check([rw_gsa_pair_client_info_preserving_app(aaIosCi) isEqualToString:aaMacCi], "preserves AppleAccount 3rd bracket");
        check([rw_gsa_pair_client_info_preserving_app(aaMacCi) isEqualToString:aaMacCi], "idempotent on Mac AppleAccount CI");
        check([rw_gsa_pair_client_info_preserving_app(IOS_CI) isEqualToString:MAC_CI], "preserves AuthKit 3rd bracket");
        check([rw_gsa_pair_client_info_preserving_app(nil) isEqualToString:MAC_CI], "nil falls back to MAC_CI");
        passed("client_info_app_bracket_preservation");

        /* Case 9: AppleAccount setup.icloud.com login request pairs CI + X-Mme-Device-Id + Device-UDID */
        reset_state();
        g_is_akd = false;
        strlcpy(g_proc, "Preferences", sizeof(g_proc));
        seed_local_adi(ADI_UUID);
        NSURL *uLogin = [NSURL URLWithString:@"https://setup.icloud.com/setup/signin/v2/login"];
        NSMutableURLRequest *aaLogin = [NSMutableURLRequest requestWithURL:uLogin];
        [aaLogin setValue:aaIosCi forHTTPHeaderField:@"X-MMe-Client-Info"];
        [aaLogin setValue:IOS_UDID forHTTPHeaderField:@"X-Mme-Device-Id"];
        [aaLogin setValue:IOS_UDID forHTTPHeaderField:@"Device-UDID"];
        rw_gsa_apply_paired_aa_request(aaLogin);
        check([[aaLogin valueForHTTPHeaderField:@"X-MMe-Client-Info"] isEqualToString:aaMacCi], "AA login CI paired preserving app");
        check([[aaLogin valueForHTTPHeaderField:@"X-Mme-Device-Id"] isEqualToString:ADI_UUID], "AA login X-Mme-Device-Id paired");
        check([[aaLogin valueForHTTPHeaderField:@"Device-UDID"] isEqualToString:ADI_UUID], "AA login Device-UDID paired");
        /* Ensure subsequent AKAppleIDSession ak_addAnisetteHeaders preserves AppleAccount 3rd bracket */
        rw_gsa_apply_paired_headers_to_request(aaLogin, NO);
        check([[aaLogin valueForHTTPHeaderField:@"X-MMe-Client-Info"] isEqualToString:aaMacCi], "AKAppleIDSession preserves AppleAccount 3rd bracket");
        passed("appleaccount_setup_icloud_login_pairing");

        /* Case 10: AppleAccount getPhoto (no Device-UDID) pairs CI + X-Mme-Device-Id without adding Device-UDID; non-iCloud untouched */
        NSURL *uPhoto = [NSURL URLWithString:@"https://p42-setup.icloud.com/setup/account/getPhoto"];
        NSMutableURLRequest *aaPhoto = [NSMutableURLRequest requestWithURL:uPhoto];
        [aaPhoto setValue:aaIosCi forHTTPHeaderField:@"X-MMe-Client-Info"];
        rw_gsa_apply_paired_aa_request(aaPhoto);
        check([[aaPhoto valueForHTTPHeaderField:@"X-MMe-Client-Info"] isEqualToString:aaMacCi], "p42-setup CI paired");
        check([[aaPhoto valueForHTTPHeaderField:@"X-Mme-Device-Id"] isEqualToString:ADI_UUID], "p42-setup X-Mme-Device-Id added");
        check([aaPhoto valueForHTTPHeaderField:@"Device-UDID"] == nil, "Device-UDID not added when absent");
        NSMutableURLRequest *aaBuy = [NSMutableURLRequest requestWithURL:uBuy];
        [aaBuy setValue:aaIosCi forHTTPHeaderField:@"X-MMe-Client-Info"];
        [aaBuy setValue:IOS_UDID forHTTPHeaderField:@"X-Mme-Device-Id"];
        rw_gsa_apply_paired_aa_request(aaBuy);
        check([[aaBuy valueForHTTPHeaderField:@"X-MMe-Client-Info"] isEqualToString:aaIosCi], "AA helper ignores buy.itunes.apple.com");
        check([[aaBuy valueForHTTPHeaderField:@"X-Mme-Device-Id"] isEqualToString:IOS_UDID], "AA helper ignores buy deviceId");
        passed("appleaccount_photo_and_non_icloud_exclusion");

        /* Case 11: AAURLSessionContext / AKAppleIDSession addHdrs overrides iPhone CI back to Mac26 on setup.icloud.com */
        reset_state();
        g_is_akd = false;
        strlcpy(g_proc, "Preferences", sizeof(g_proc));
        seed_local_adi(ADI_UUID);
        NSDictionary *origAdd = @{
            @"X-Apple-I-MD-M": @"synthetic-mid-80",
            @"X-Apple-I-MD": @"synthetic-otp-40",
            @"X-Apple-I-MD-LU": @"synthetic-lu-64",
            @"X-Apple-I-MD-RINFO": @"50660608",
            @"X-MMe-Client-Info": aaIosCi,
        };
        NSDictionary *pairedAdd = rw_gsa_pair_appleid_session_headers(origAdd, [NSURL URLWithString:@"https://setup.icloud.com/setup/account/getPhoto"]);
        check([pairedAdd[@"X-MMe-Client-Info"] isEqualToString:aaMacCi], "session addHdrs X-MMe-Client-Info rewritten to Mac26 preserving app");
        check([pairedAdd[@"X-Mme-Device-Id"] isEqualToString:ADI_UUID], "session addHdrs X-Mme-Device-Id set to ADI UUID");
        check([pairedAdd[@"X-Apple-I-MD-M"] isEqualToString:@"synthetic-mid-80"], "session addHdrs preserves X-Apple-I-MD-M");
        check([pairedAdd[@"X-Apple-I-MD-LU"] isEqualToString:@"synthetic-lu-64"], "session addHdrs preserves X-Apple-I-MD-LU");
        check(pairedAdd[@"Device-UDID"] == nil, "session addHdrs does not add Device-UDID when absent");
        check([origAdd[@"X-MMe-Client-Info"] isEqualToString:aaIosCi], "caller origAdd remains immutable");
        passed("aa_session_context_overrides_iphone_ci_on_setup_icloud");

        /* Case 12: Case-insensitive deduplication + partitioned p54-setup.icloud.com + appleid.apple.com */
        NSDictionary *lowerAdd = @{
            @"x-mme-client-info": aaIosCi,
            @"x-mme-device-id": IOS_UDID,
            @"device-udid": IOS_UDID,
        };
        NSDictionary *pairedPart = rw_gsa_pair_appleid_session_headers(lowerAdd, [NSURL URLWithString:@"https://p54-setup.icloud.com/setup/signin/v2/login"]);
        check([pairedPart[@"X-MMe-Client-Info"] isEqualToString:aaMacCi], "partitioned icloud CI paired");
        check(pairedPart[@"x-mme-client-info"] == nil, "lowercase x-mme-client-info removed (no duplicate)");
        check([pairedPart[@"X-Mme-Device-Id"] isEqualToString:ADI_UUID], "partitioned icloud deviceId paired");
        check(pairedPart[@"x-mme-device-id"] == nil, "lowercase x-mme-device-id removed");
        check([pairedPart[@"Device-UDID"] isEqualToString:ADI_UUID], "existing device-udid paired");
        check(pairedPart[@"device-udid"] == nil, "lowercase device-udid removed");
        NSDictionary *pairedAppleId = rw_gsa_pair_appleid_session_headers(origAdd, [NSURL URLWithString:@"https://appleid.apple.com/account/manage"]);
        check([pairedAppleId[@"X-MMe-Client-Info"] isEqualToString:aaMacCi], "appleid.apple.com CI paired");
        passed("aa_session_context_case_insensitive_and_partitioned_icloud");

        /* Case 13: App Store itunes.apple.com, loopback, and missing/unstable ADI remain untouched */
        NSDictionary *untouchedBuy = rw_gsa_pair_appleid_session_headers(origAdd, uBuy);
        check([untouchedBuy[@"X-MMe-Client-Info"] isEqualToString:aaIosCi], "buy.itunes.apple.com addHdrs untouched");
        check(untouchedBuy[@"X-Mme-Device-Id"] == nil, "buy.itunes.apple.com does not gain X-Mme-Device-Id");
        NSDictionary *untouchedAuth = rw_gsa_pair_appleid_session_headers(origAdd, uAuthItunes);
        check([untouchedAuth[@"X-MMe-Client-Info"] isEqualToString:aaIosCi], "auth.itunes.apple.com addHdrs untouched");
        NSDictionary *untouchedLoop = rw_gsa_pair_appleid_session_headers(origAdd, uLoop);
        check([untouchedLoop[@"X-MMe-Client-Info"] isEqualToString:aaIosCi], "loopback addHdrs untouched");
        reset_state();
        NSDictionary *untouchedNoAdi = rw_gsa_pair_appleid_session_headers(origAdd, uLogin);
        check([untouchedNoAdi[@"X-MMe-Client-Info"] isEqualToString:aaIosCi], "missing ADI keeps addHdrs untouched");
        passed("aa_session_context_excludes_itunes_and_loopback_and_missing_adi");

        /* Case 14: iCloudHome (ACSEFoundation), CloudKit gateway, CN iCloud, and account.apple.com outgoing pairing */
        reset_state();
        seed_local_adi(ADI_UUID);
        NSURL *uAcse = [NSURL URLWithString:@"https://p35-acsegateway.icloud.com/v1/home"];
        NSURL *uCk = [NSURL URLWithString:@"https://gateway.icloud.com/ckdatabase/api/client/record/fetch"];
        NSURL *uCkCn = [NSURL URLWithString:@"https://gateway.icloud.com.cn/ckdatabase/api/client/record/fetch"];
        NSURL *uAcct = [NSURL URLWithString:@"https://account.apple.com/account/manage"];
        NSURL *uPay = [NSURL URLWithString:@"https://amp-account.itunes.apple.com/account/v1/payment/summary"];
        check(rw_gsa_should_pair_identity(uAcse, NO), "p35-acsegateway.icloud.com pairs for non-akd");
        check(rw_gsa_should_pair_identity(uCk, NO), "gateway.icloud.com pairs for non-akd");
        check(rw_gsa_should_pair_identity(uCkCn, NO), "gateway.icloud.com.cn pairs for non-akd");
        check(rw_gsa_should_pair_identity(uAcct, NO), "account.apple.com pairs for non-akd");
        check(rw_gsa_should_pair_identity(uPay, NO), "amp-account.itunes.apple.com pairs for payment summary");
        NSMutableURLRequest *acseReq = [NSMutableURLRequest requestWithURL:uAcse];
        acseReq.HTTPMethod = @"POST";
        acseReq.HTTPBody = [@"{\"home\":1}" dataUsingEncoding:NSUTF8StringEncoding];
        [acseReq setValue:@"<iPhone14,4> <iPhone OS;27.0.1;24A446> <com.apple.ACSEFoundation/1.0 (com.apple.Preferences/1)>" forHTTPHeaderField:@"X-MMe-Client-Info"];
        [acseReq setValue:@"00008110-001122334455667E" forHTTPHeaderField:@"X-Mme-Device-Id"];
        [acseReq setValue:@"gs-tok-xyz" forHTTPHeaderField:@"X-Apple-GS-Token"];
        [acseReq setValue:@"MID" forHTTPHeaderField:@"X-Apple-I-MD-M"];
        NSURLRequest *acsePaired = rw_gsa_pair_outgoing_icloud_request(acseReq);
        check([acsePaired.HTTPMethod isEqualToString:@"POST"], "outgoing pair preserves HTTPMethod");
        check(acsePaired.HTTPBody.length == acseReq.HTTPBody.length, "outgoing pair preserves HTTPBody");
        check([[acsePaired valueForHTTPHeaderField:@"X-MMe-Client-Info"] hasPrefix:@RW_ANI_GSA_CLIENT_INFO_PREFIX], "ACSE outgoing X-MMe-Client-Info paired to Mac");
        check([[acsePaired valueForHTTPHeaderField:@"X-MMe-Client-Info"] containsString:@"com.apple.ACSEFoundation/1.0"], "ACSE outgoing preserves app suffix");
        check([[acsePaired valueForHTTPHeaderField:@"X-Mme-Device-Id"] isEqualToString:ADI_UUID], "ACSE outgoing X-Mme-Device-Id paired to 36-char ADI UUID");
        check([[acsePaired valueForHTTPHeaderField:@"X-Apple-GS-Token"] isEqualToString:@"gs-tok-xyz"], "ACSE outgoing preserves X-Apple-GS-Token");
        passed("outgoing_icloud_request_pairs_acse_cloudkit_cn_account");

        /* Case 15: Outgoing pairing ignores unauthenticated icloud requests, itunes.apple.com, loopback, and missing ADI */
        NSURLRequest *plainIcloud = [NSURLRequest requestWithURL:uCk];
        check(rw_gsa_pair_outgoing_icloud_request(plainIcloud) == plainIcloud, "unauthenticated icloud request stays untouched");
        NSMutableURLRequest *buyReq = [NSMutableURLRequest requestWithURL:uBuy];
        [buyReq setValue:aaIosCi forHTTPHeaderField:@"X-MMe-Client-Info"];
        [buyReq setValue:@"MID" forHTTPHeaderField:@"X-Apple-I-MD-M"];
        check(rw_gsa_pair_outgoing_icloud_request(buyReq) == buyReq, "buy.itunes.apple.com outgoing request stays untouched");
        NSMutableURLRequest *loopReq = [NSMutableURLRequest requestWithURL:uLoop];
        [loopReq setValue:aaIosCi forHTTPHeaderField:@"X-MMe-Client-Info"];
        check(rw_gsa_pair_outgoing_icloud_request(loopReq) == loopReq, "loopback outgoing request stays untouched");
        reset_state();
        check(rw_gsa_pair_outgoing_icloud_request(acseReq) == acseReq, "missing ADI leaves outgoing request untouched");
        passed("outgoing_icloud_request_negative_controls");

        /* Case 16: AKAppleIDSession getAppleIDRequestOrHeaders pairing on Personal Info / Security & CloudKit CN */
        reset_state();
        seed_local_adi(ADI_UUID);
        NSURL *uManage = [NSURL URLWithString:@"https://gsa.apple.com/appleid/settings/account/manage"];
        NSURL *uSec = [NSURL URLWithString:@"https://gsa.apple.com/appleid/settings/account/manage/security"];
        NSDictionary *akOut1 = rw_gsa_pair_appleid_session_headers(origAdd, uManage);
        NSDictionary *akOut2 = rw_gsa_pair_appleid_session_headers(origAdd, uSec);
        NSDictionary *akOut3 = rw_gsa_pair_appleid_session_headers(origAdd, uCkCn);
        check([akOut1[@"X-MMe-Client-Info"] hasPrefix:@RW_ANI_GSA_CLIENT_INFO_PREFIX], "manage paired to Mac");
        check([akOut1[@"X-Mme-Device-Id"] isEqualToString:ADI_UUID], "manage devId still paired to 36-char ADI");
        check([akOut2[@"X-MMe-Client-Info"] hasPrefix:@RW_ANI_GSA_CLIENT_INFO_PREFIX], "security paired to Mac");
        check([akOut2[@"X-Mme-Device-Id"] isEqualToString:ADI_UUID], "security devId paired to 36-char ADI");
        check([akOut3[@"X-MMe-Client-Info"] hasPrefix:@RW_ANI_GSA_CLIENT_INFO_PREFIX], "gateway.icloud.com.cn paired to Mac");
        passed("ak_session_pairs_manage_security_and_cn_cloudkit");

        /* Case 17: Auth026 Checkpoint.plist cache seeder (exact st_mtimespec match + idempotent) */
        {
            NSString *tmpDir = [NSTemporaryDirectory() stringByAppendingPathComponent:[[NSUUID UUID] UUIDString]];
            [[NSFileManager defaultManager] createDirectoryAtPath:tmpDir withIntermediateDirectories:YES attributes:nil error:nil];
            NSString *xmlPath = [tmpDir stringByAppendingPathComponent:@"Checkpoint.xml"];
            NSString *cachePath = [tmpDir stringByAppendingPathComponent:@"Caches/Checkpoint.plist"];
            NSDictionary *sampleXml = @{
                @"FamilyID": @(10001),
                @"ImageSpecifications": @[
                    @"901", @{@"FormatId": @(901), @"RenderWidth": @(132), @"RenderHeight": @(132)},
                    @"4035", @{@"FormatId": @(4035), @"RenderWidth": @(1536), @"RenderHeight": @(1536)},
                ],
            };
            NSData *xmlBytes = [NSPropertyListSerialization dataWithPropertyList:sampleXml
                format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
            check([xmlBytes writeToFile:xmlPath atomically:YES], "wrote sample Checkpoint.xml");
            struct timespec fixedTs[2];
            fixedTs[0].tv_sec = 1790433677;
            fixedTs[0].tv_nsec = 123456789;
            fixedTs[1] = fixedTs[0];
            check(utimensat(AT_FDCWD, xmlPath.UTF8String, fixedTs, 0) == 0, "set ns mtime on Checkpoint.xml");

            int err1 = 0;
            unsigned long bytes1 = 0;
            int rc1 = rw_seed_checkpoint_plist_at_paths(xmlPath.UTF8String, cachePath.UTF8String, &err1, &bytes1);
            check(rc1 == 1 && err1 == 0 && bytes1 > 256, "first seed wrote binary Checkpoint.plist");
            struct stat stXml, stCache;
            check(stat(xmlPath.UTF8String, &stXml) == 0 && stat(cachePath.UTF8String, &stCache) == 0, "both stat OK");
            check(rw_checkpoint_mtime_matches(&stXml, &stCache), "exact st_mtimespec match (sec+nsec)");
            NSData *outData = [NSData dataWithContentsOfFile:cachePath];
            NSPropertyListFormat fmt = NSPropertyListXMLFormat_v1_0;
            NSDictionary *outDict = [NSPropertyListSerialization propertyListWithData:outData options:0 format:&fmt error:nil];
            check(fmt == NSPropertyListBinaryFormat_v1_0, "Checkpoint.plist is binary format");
            check([outDict[@"ScreenWidth"] intValue] == 1200 && [outDict[@"ScreenHeight"] intValue] == 2608 && [outDict[@"ScreenScaleFactor"] intValue] == 3, "screen keys populated");
            check([outDict[@"ImageSpecifications"] isKindOfClass:[NSArray class]] && [(NSArray *)outDict[@"ImageSpecifications"] count] == 4, "ImageSpecifications preserved");

            int err2 = 0;
            unsigned long bytes2 = 0;
            int rc2 = rw_seed_checkpoint_plist_at_paths(xmlPath.UTF8String, cachePath.UTF8String, &err2, &bytes2);
            check(rc2 == 0 && err2 == 0 && bytes2 == bytes1, "second seed is 0-write cache hit");
            [[NSFileManager defaultManager] removeItemAtPath:tmpDir error:nil];
            passed("checkpoint_plist_cache_seeder_exact_mtime");
        }

        /* Case 18: Auth026 no-SEP CDP guard & checkpoint seeder process scope */
        check(rw_proc_wants_cdp_nosep_guard("cdpd"), "cdpd wants no-SEP CDP guard");
        check(rw_proc_wants_cdp_nosep_guard("Preferences"), "Preferences wants no-SEP CDP guard");
        check(!rw_proc_wants_cdp_nosep_guard("akd"), "akd does not get CDP guard");
        check(!rw_proc_wants_cdp_nosep_guard("accountsd"), "accountsd does not get CDP guard");
        check(rw_proc_wants_checkpoint_seed("accountsd"), "accountsd seeds Checkpoint.plist");
        check(rw_proc_wants_checkpoint_seed("Preferences"), "Preferences seeds Checkpoint.plist");
        check(rw_proc_wants_checkpoint_seed("cloudphotod"), "cloudphotod seeds Checkpoint.plist");
        check(!rw_proc_wants_checkpoint_seed("akd"), "akd does not seed Checkpoint.plist");
        passed("cdp_nosep_and_checkpoint_process_scope");

        /* Case 19: Auth026 Preferences sidebar refresh service trigger predicate */
        check(rw_aida_service_triggers_sidebar_refresh(@"com.apple.AppleID.Service.Cloud"), "Cloud triggers sidebar refresh");
        check(rw_aida_service_triggers_sidebar_refresh(@"com.apple.AppleID.Service.Store"), "Store triggers sidebar refresh");
        check(rw_aida_service_triggers_sidebar_refresh(@"com.apple.AppleID.Service.GameCenter"), "GameCenter triggers sidebar refresh");
        check(!rw_aida_service_triggers_sidebar_refresh(@"com.apple.AppleID.Service.Messages"), "Messages does not trigger");
        check(!rw_aida_service_triggers_sidebar_refresh(@"com.apple.AppleID.Service.FaceTime"), "FaceTime does not trigger");
        check(!rw_aida_service_triggers_sidebar_refresh(nil), "nil does not trigger");
        passed("preferences_sidebar_refresh_service_predicate");

        /* Case 20: Auth027 AIDA sign-in Cloud result helper */
        check(!rw_aida_signin_result_cloud_ok(nil), "nil results -> false");
        check(!rw_aida_signin_result_cloud_ok(@{}), "empty results -> false");
        check(rw_aida_signin_result_cloud_ok(@{@"com.apple.AppleID.Service.Cloud": @YES}), "Cloud=@YES -> true");
        check(!rw_aida_signin_result_cloud_ok(@{@"com.apple.AppleID.Service.Cloud": @NO}), "Cloud=@NO -> false");
        check(!rw_aida_signin_result_cloud_ok(@{@"com.apple.AppleID.Service.Store": @YES}), "Store only -> false");
        passed("aida_signin_cloud_result_predicate");

        /* Case 21: Auth027 sidebar delegate predicate */
        check(!rw_pref_should_notify_sidebar_delegate(nil), "nil delegate -> false");
        check(!rw_pref_should_notify_sidebar_delegate([NSObject new]), "plain NSObject -> false");
        passed("preferences_sidebar_delegate_predicate");

        /* Case 22: Auth028 Swift ContinuousClock/SuspendingClock deadline delta helper */
        int64_t d_ns = -1LL;
        check(rw_swift_compute_deadline_delta_ns(301LL, 50000000LL, 301LL, 0LL, &d_ns) && d_ns == 50000000LL, "50ms same-sec delta");
        check(rw_swift_compute_deadline_delta_ns(302LL, 30000000LL, 301LL, 980000000LL, &d_ns) && d_ns == 50000000LL, "50ms cross-sec delta");
        check(rw_swift_compute_deadline_delta_ns(301LL, 25000000LL, 301LL, 0LL, &d_ns) && d_ns == 25000000LL, "25ms delta");
        check(rw_swift_compute_deadline_delta_ns(300LL, 0LL, 301LL, 0LL, &d_ns) && d_ns == 0LL, "past deadline clamps to 0");
        check(!rw_swift_compute_deadline_delta_ns(9999999999LL, 0LL, 301LL, 0LL, &d_ns), "distantFuture passes through");
        check(!rw_swift_compute_deadline_delta_ns(-1LL, 0LL, 301LL, 0LL, &d_ns), "negative sec passes through");
        check(!rw_swift_compute_deadline_delta_ns(301LL, 1000000000LL, 301LL, 0LL, &d_ns), "invalid nsec passes through");
        passed("swift_deadline_delta_math");

        /* Case 23: auth029 libswift_Concurrency 24MHz -> real mach_timebase_info rescaling */
        {
            uint64_t cont24 = 0x8000000000000000ULL | 7201200000ULL; /* 300.050s at 24MHz */
            uint64_t cont19 = rw_fix_swift_24mhz_dispatch_time(cont24, 625u, 12u); /* SM8850 19.2MHz */
            check(cont19 == (0x8000000000000000ULL | 5760960000ULL), "19.2MHz ContinuousClock 4/5 exact");
            uint64_t cont19b = rw_fix_swift_24mhz_dispatch_time(cont24, 1250u, 24u);
            check(cont19b == (0x8000000000000000ULL | 5760960000ULL), "19.2MHz 1250/24 exact");
            uint64_t susp19 = rw_fix_swift_24mhz_dispatch_time(7201200000ULL, 625u, 12u);
            check(susp19 == 5760960000ULL, "19.2MHz SuspendingClock 4/5 exact");
            check(rw_fix_swift_24mhz_dispatch_time(cont24, 125u, 3u) == cont24, "24MHz identity unchanged");
            uint64_t wall = (uint64_t)(-(int64_t)1797227980000000000LL);
            check(rw_fix_swift_24mhz_dispatch_time(wall, 625u, 12u) == wall, "dispatch_walltime untouched");
            check(rw_fix_swift_24mhz_dispatch_time(0ULL, 625u, 12u) == 0ULL, "DISPATCH_TIME_NOW untouched");
            check(rw_fix_swift_24mhz_dispatch_time(~0ULL, 625u, 12u) == ~0ULL, "DISPATCH_TIME_FOREVER untouched");
            check(rw_fix_swift_24mhz_dispatch_time(0x8000000000000000ULL, 625u, 12u) == 0x8000000000000000ULL, "zero cont ticks untouched");
            passed("swift_24mhz_dispatch_time_rescale");
        }

        /* Case 24: auth031 MobileSMS LinkServices empty effectiveBundleIdentifiers container guard */
        {
            check(rw_proc_is_mobilesms_only("MobileSMS"), "MobileSMS proc matched");
            check(!rw_proc_is_mobilesms_only("Preferences"), "Preferences not MobileSMS");
            check(!rw_proc_is_mobilesms_only(NULL), "NULL not MobileSMS");

            NSString *fb = @"com.apple.MobileSMS";
            NSOrderedSet *nonEmptyOS = [NSOrderedSet orderedSetWithObject:@"existing"];
            check(rw_mobilesms_ebid_guard_container(nonEmptyOS, fb, NULL) == nonEmptyOS, "non-empty NSOrderedSet passthrough");

            id fixedOS = rw_mobilesms_ebid_guard_container([NSOrderedSet orderedSet], fb, NULL);
            check([fixedOS isKindOfClass:[NSOrderedSet class]] && [(NSOrderedSet *)fixedOS count] == 1 &&
                [[(NSOrderedSet *)fixedOS firstObject] isEqual:fb], "empty NSOrderedSet synthesized");

            id fixedSet = rw_mobilesms_ebid_guard_container([NSSet set], fb, NULL);
            check([fixedSet isKindOfClass:[NSSet class]] && [(NSSet *)fixedSet count] == 1 &&
                [(NSSet *)fixedSet containsObject:fb], "empty NSSet synthesized");

            id fixedArr = rw_mobilesms_ebid_guard_container(@[], fb, NULL);
            check([fixedArr isKindOfClass:[NSArray class]] && [(NSArray *)fixedArr count] == 1 &&
                [[(NSArray *)fixedArr firstObject] isEqual:fb], "empty NSArray synthesized");

            id nilOS = rw_mobilesms_ebid_guard_container(nil, fb, "T@\"NSOrderedSet\",R,C,N");
            check([nilOS isKindOfClass:[NSOrderedSet class]] && [(NSOrderedSet *)nilOS count] == 1, "nil NSOrderedSet attr synthesized");

            id nilSet = rw_mobilesms_ebid_guard_container(nil, fb, "T@\"NSSet\",R,C,N");
            check([nilSet isKindOfClass:[NSSet class]] && [(NSSet *)nilSet count] == 1, "nil NSSet attr synthesized");

            id nilDef = rw_mobilesms_ebid_guard_container(nil, fb, NULL);
            check([nilDef isKindOfClass:[NSArray class]] && [(NSArray *)nilDef count] == 1, "nil default NSArray synthesized");

            passed("mobilesms_linkservices_empty_ebid_guard");
        }

        /* Case 25: auth032 MobileSMS IDSDaemonController non-blocking guard */
        {
            check(rw_mobilesms_should_skip_ids_block(true, false), "MobileSMS disconnected skips IDS blockUntilConnected");
            check(!rw_mobilesms_should_skip_ids_block(true, true), "MobileSMS connected passes through");
            check(!rw_mobilesms_should_skip_ids_block(false, false), "non-MobileSMS never skips IDS block");
            check(!rw_mobilesms_should_skip_ids_block(false, true), "non-MobileSMS connected passes through");
            passed("mobilesms_ids_block_until_connected_guard");
        }

        /* Case 26: auth033 InCallService non-blocking IDS guard */
        {
            check(rw_proc_is_incallservice_only("InCallService"), "InCallService matched");
            check(!rw_proc_is_incallservice_only("MobilePhone"), "MobilePhone not matched");
            check(rw_proc_uses_ids_nonblock_guard("MobileSMS"), "MobileSMS uses IDS nonblock guard");
            check(rw_proc_uses_ids_nonblock_guard("InCallService"), "InCallService uses IDS nonblock guard");
            check(!rw_proc_uses_ids_nonblock_guard("Preferences"), "Preferences does not use IDS nonblock guard");
            passed("incallservice_ids_nonblock_guard");
        }

        printf("ALL_GSA_PAIR_TESTS_PASSED cases=%u assertions=%u\n", cases, assertions);
    }
    return 0;
}
"""


def extract(source: str, marker: str) -> str:
    begin = f"/* BEGIN {marker}"
    end = f"/* END {marker} */"
    s = source.index(begin)
    e = source.index(end, s) + len(end)
    return source[s:e]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True)
    work = parser.parse_args().work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    lib_path = ROOT / "userland/libNezhaStore27.m"
    source = lib_path.read_text(encoding="utf-8")
    parts = [
        HEADERS,
        extract(source, "NEZHA_SRP_REQUEST_METADATA"),
        extract(source, "NEZHA_SRP_LOCAL_ADI_IDENTITY"),
        extract(source, "NEZHA_GSA_CLIENT_INFO_PAIR"),
        FIXTURE,
    ]
    harness_m = work / "test_gsa_client_info_pair.m"
    harness_bin = work / "test_gsa_client_info_pair"
    harness_m.write_text("\n\n".join(parts) + "\n", encoding="utf-8")
    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    clang = subprocess.check_output(["xcrun", "--sdk", "macosx", "--find", "clang"], text=True).strip()
    subprocess.run(
        [clang, "-isysroot", sdk, "-O2", "-fobjc-arc", "-fblocks", "-Wall", "-Wextra",
         "-Wno-unused-function", "-framework", "Foundation", str(harness_m), "-o", str(harness_bin)],
        check=True,
        timeout=90,
    )
    proc = subprocess.run([str(harness_bin)], check=True, capture_output=True, text=True)
    print(proc.stdout, end="", flush=True)
    cases_n = sum(1 for line in proc.stdout.splitlines() if line.startswith("CASE "))
    assert "ALL_GSA_PAIR_TESTS_PASSED" in proc.stdout and cases_n == 26
    result = dict(
        status="passed",
        gsa_client_info_pair_tests=cases_n,
        source_sha256=hashlib.sha256(lib_path.read_bytes()).hexdigest(),
        output=proc.stdout.splitlines(),
    )
    (work / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
