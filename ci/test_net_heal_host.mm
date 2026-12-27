#define NEZHA_NET_HEAL_HOST_TEST 1
#include "nezha_net_heal.h"

#include <cassert>
#include <cstdio>
#include <cstring>

@interface TestNERule : NSObject <NSCoding>
@property (nonatomic, copy) NSString *signingId;
@property (nonatomic, assign) NSInteger cellBehavior;
@property (nonatomic, assign) NSInteger wifiBehavior;
@end

@implementation TestNERule
- (void)encodeWithCoder:(NSCoder *)coder {
	[coder encodeObject:self.signingId forKey:@"SigningIdentifier"];
	[coder encodeInteger:self.cellBehavior forKey:@"CellularBehavior"];
	[coder encodeInteger:self.wifiBehavior forKey:@"WiFiBehavior"];
}
- (instancetype)initWithCoder:(NSCoder *)coder {
	(void)coder;
	return [super init];
}
@end

@interface TestNEPathController : NSObject <NSCoding>
@property (nonatomic, assign) BOOL enabled;
@property (nonatomic, copy) NSArray *rules;
@end

@implementation TestNEPathController
- (void)encodeWithCoder:(NSCoder *)coder {
	[coder encodeBool:self.enabled forKey:@"Enabled"];
	[coder encodeObject:self.rules forKey:@"Rules"];
}
- (instancetype)initWithCoder:(NSCoder *)coder {
	(void)coder;
	return [super init];
}
@end

@interface TestNEConfig : NSObject <NSCoding>
@property (nonatomic, copy) NSString *name;
@property (nonatomic, strong) TestNEPathController *pathController;
@end

@implementation TestNEConfig
- (void)encodeWithCoder:(NSCoder *)coder {
	[coder encodeObject:self.name forKey:@"Name"];
	[coder encodeObject:self.pathController forKey:@"PathController"];
}
- (instancetype)initWithCoder:(NSCoder *)coder {
	(void)coder;
	return [super init];
}
@end

static NSData *
make_ne_plist_data(NSPropertyListFormat fmt)
{
	NSDictionary *r_edge = @{ @"SigningIdentifier": @{ @"CF$UID": @10 }, @"CellularBehavior": @1, @"WiFiBehavior": @1 };
	NSDictionary *r_chrome = @{ @"SigningIdentifier": @{ @"CF$UID": @11 }, @"CellularBehavior": @1, @"WiFiBehavior": @1 };
	NSDictionary *r_ccb = @{ @"SigningIdentifier": @{ @"CF$UID": @12 }, @"CellularBehavior": @1, @"WiFiBehavior": @1 };
	NSDictionary *r_wx = @{ @"SigningIdentifier": @{ @"CF$UID": @13 }, @"CellularBehavior": @2, @"WiFiBehavior": @2 };
	NSDictionary *r_celloff = @{ @"SigningIdentifier": @{ @"CF$UID": @14 }, @"CellularBehavior": @1, @"WiFiBehavior": @2 };
	NSDictionary *r_priv = @{ @"SigningIdentifier": @{ @"CF$UID": @15 }, @"CellularBehavior": @1, @"WiFiBehavior": @1 };

	NSDictionary *cu_rules = @{ @"NS.objects": @[
		@{ @"CF$UID": @5 }, @{ @"CF$UID": @6 }, @{ @"CF$UID": @7 },
		@{ @"CF$UID": @8 }, @{ @"CF$UID": @9 }
	]};
	NSDictionary *priv_rules = @{ @"NS.objects": @[ @{ @"CF$UID": @16 } ] };

	NSDictionary *cu_pc = @{ @"Enabled": @YES, @"Rules": @{ @"CF$UID": @4 } };
	NSDictionary *priv_pc = @{ @"Enabled": @YES, @"Rules": @{ @"CF$UID": @17 } };

	NSDictionary *cu_cfg = @{ @"Name": @{ @"CF$UID": @2 }, @"PathController": @{ @"CF$UID": @3 } };
	NSDictionary *priv_cfg = @{ @"Name": @{ @"CF$UID": @18 }, @"PathController": @{ @"CF$UID": @19 } };

	NSArray *objects = @[
		@"$null",
		cu_cfg,
		@"com.apple.commcenter.ne.cellularusage",
		cu_pc,
		cu_rules,
		r_edge,
		r_chrome,
		r_ccb,
		r_wx,
		r_celloff,
		@"com.microsoft.msedge",
		@"com.google.chrome.ios",
		@"com.ccb.ccbDemo",
		@"com.tencent.xin",
		@"com.user.celloff",
		@"com.privacy.only",
		r_priv,
		priv_rules,
		@"com.apple.preferences.networkprivacy",
		priv_pc,
		priv_cfg,
	];
	NSDictionary *arch = @{
		@"$version": @100000,
		@"$archiver": @"NSKeyedArchiver",
		@"$top": @{ @"root": @{ @"CF$UID": @1 } },
		@"$objects": objects,
	};
	NSError *err = nil;
	NSData *d = [NSPropertyListSerialization dataWithPropertyList:arch format:fmt options:0 error:&err];
	assert(d != nil && err == nil);
	return d;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		assert(argc >= 2);
		std::string workdir(argv[1]);

		/* 1. Boot-args island gate */
		assert(nz_net_bootargs_allow_island(NULL));
		assert(nz_net_bootargs_allow_island(""));
		assert(nz_net_bootargs_allow_island("debug=0x144 -v"));
		assert(!nz_net_bootargs_allow_island("debug=0x144 nezha-island=0 -v"));
		assert(!nz_net_bootargs_allow_island("island=0"));
		assert(nz_net_bootargs_allow_island("nezha-island=1"));

		/* 2. Synthetic NSKeyedArchiver com.apple.networkextension.plist (XML + binary) */
		for (int round = 0; round < 2; round++) {
			NSPropertyListFormat fmt = (round == 0) ? NSPropertyListXMLFormat_v1_0 : NSPropertyListBinaryFormat_v1_0;
			NSData *d = make_ne_plist_data(fmt);
			std::string p = workdir + (round == 0 ? "/ne_xml.plist" : "/ne_bin.plist");
			assert([d writeToFile:@(p.c_str()) atomically:YES]);
			std::vector<std::string> denied;
			size_t total_rules = 0;
			assert(nz_ne_collect_wifi_denied_bundles(p.c_str(), denied, &total_rules));
			assert(total_rules == 5);
			assert(denied.size() == 3);
			assert(denied[0] == "com.ccb.ccbDemo");
			assert(denied[1] == "com.google.chrome.ios");
			assert(denied[2] == "com.microsoft.msedge");
		}

		/* 2b. Real NSKeyedArchiver binary plist with real CFKeyedArchiverUID objects (exact NEConfiguration layout) */
		{
			TestNERule *r1 = [TestNERule new];
			r1.signingId = @"com.ss.iphone.ugc.Aweme";
			r1.cellBehavior = 1;
			r1.wifiBehavior = 1;
			TestNERule *r2 = [TestNERule new];
			r2.signingId = @"com.apple.mobilesafari";
			r2.cellBehavior = 2;
			r2.wifiBehavior = 2;
			TestNERule *r3 = [TestNERule new];
			r3.signingId = @"com.google.ios.youtube";
			r3.cellBehavior = 1;
			r3.wifiBehavior = 1;
			TestNERule *r4 = [TestNERule new];
			r4.signingId = @"com.user.cellonly";
			r4.cellBehavior = 1;
			r4.wifiBehavior = 2;

			TestNEPathController *pc = [TestNEPathController new];
			pc.enabled = YES;
			pc.rules = @[ r1, r2, r3, r4 ];

			TestNEConfig *cfg = [TestNEConfig new];
			cfg.name = @"com.apple.commcenter.ne.cellularusage";
			cfg.pathController = pc;

			NSError *aerr = nil;
			NSData *archived = [NSKeyedArchiver archivedDataWithRootObject:@[ cfg ] requiringSecureCoding:NO error:&aerr];
			assert(archived != nil && aerr == nil);
			std::string p = workdir + "/ne_real_ka.plist";
			assert([archived writeToFile:@(p.c_str()) atomically:YES]);
			std::vector<std::string> denied;
			size_t total_rules = 0;
			assert(nz_ne_collect_wifi_denied_bundles(p.c_str(), denied, &total_rules));
			assert(total_rules == 4);
			assert(denied.size() == 2);
			assert(denied[0] == "com.google.ios.youtube");
			assert(denied[1] == "com.ss.iphone.ugc.Aweme");
		}

		/* 2c. Corrupt / missing networkextension.plist handled cleanly */
		{
			std::vector<std::string> denied;
			assert(!nz_ne_collect_wifi_denied_bundles((workdir + "/missing.plist").c_str(), denied));
			std::string badp = workdir + "/corrupt.plist";
			const char *junk = "not a plist";
			assert(nz_net_atomic_write_bytes(badp.c_str(), (const uint8_t *)junk, strlen(junk), false, NULL, 0644));
			assert(!nz_ne_collect_wifi_denied_bundles(badp.c_str(), denied));
		}

		/* 3. pending_net_unblock.json merge, dedup, sort, save, reload */
		{
			std::string jp = workdir + "/sub/pending_net_unblock.json";
			std::vector<std::string> a = { "com.microsoft.msedge", "com.ccb.ccbDemo", "", "bad\nline" };
			std::vector<std::string> b = { "com.ccb.ccbDemo", "com.google.ios.youtube" };
			auto merged = nz_net_merge_unique_sorted(a, b);
			assert(merged.size() == 3);
			assert(merged[0] == "com.ccb.ccbDemo");
			assert(merged[1] == "com.google.ios.youtube");
			assert(merged[2] == "com.microsoft.msedge");
			assert(nz_net_pending_save(jp.c_str(), merged));
			std::vector<std::string> loaded;
			assert(nz_net_pending_load(jp.c_str(), loaded));
			assert(loaded == merged);
		}

		/* 4. MobileGestalt.plist CH/A detection, ZP/A + Dynamic Island atomic patch + idempotency */
		{
			std::string mgp = workdir + "/mg_cha.plist";
			NSDictionary *mg_cha = @{
				@"CacheData": [NSData dataWithBytes:"ABCD" length:4],
				@"CacheExtra": @{
					NZ_NET_MG_REGION_INFO_KEY: @"CH/A",
					NZ_NET_MG_REGION_CODE_KEY: @"CH",
					NZ_NET_MG_ARTWORK_KEY: @{ NZ_NET_MG_ARTWORK_SUBTYPE: @2532 },
				},
			};
			NSData *d = [NSPropertyListSerialization dataWithPropertyList:mg_cha format:NSPropertyListBinaryFormat_v1_0 options:0 error:nil];
			assert([d writeToFile:@(mgp.c_str()) atomically:YES]);

			bool is_gt = false, updated = false;
			char reg[32] = "";
			assert(nz_net_mg_inspect_and_patch(mgp.c_str(), false, true, NZ_NET_TARGET_SUBTYPE, &is_gt, &updated, reg, sizeof(reg)) == NZ_NET_MG_READY);
			assert(is_gt == true);
			assert(updated == false);
			assert(strcmp(reg, "CH/A") == 0);

			NSDictionary *mg_zpa = @{
				@"CacheData": [NSData dataWithBytes:"WXYZ" length:4],
				@"CacheExtra": @{
					NZ_NET_MG_REGION_INFO_KEY: @"ZP/A",
					NZ_NET_MG_REGION_CODE_KEY: @"ZP",
					NZ_NET_MG_ARTWORK_KEY: @{ NZ_NET_MG_ARTWORK_SUBTYPE: @2532 },
				},
			};
			NSData *d2 = [NSPropertyListSerialization dataWithPropertyList:mg_zpa format:NSPropertyListBinaryFormat_v1_0 options:0 error:nil];
			assert([d2 writeToFile:@(mgp.c_str()) atomically:YES]);

			assert(nz_net_mg_inspect_and_patch(mgp.c_str(), true, true, NZ_NET_TARGET_SUBTYPE, &is_gt, &updated, reg, sizeof(reg)) == NZ_NET_MG_READY);
			assert(is_gt == false);
			assert(updated == true);
			assert(strcmp(reg, "ZP/A") == 0);

			assert(nz_net_mg_inspect_and_patch(mgp.c_str(), true, true, NZ_NET_TARGET_SUBTYPE, &is_gt, &updated, reg, sizeof(reg)) == NZ_NET_MG_READY);
			assert(is_gt == false);
			assert(updated == false);

			NSDictionary *rb = [NSPropertyListSerialization propertyListWithData:[NSData dataWithContentsOfFile:@(mgp.c_str())]
			                                                             options:NSPropertyListImmutable format:NULL error:nil];
			NSDictionary *ce = rb[@"CacheExtra"];
			assert([ce[NZ_NET_MG_ISLAND_BOOL_KEY] boolValue] == YES);
			assert([ce[NZ_NET_MG_ARTWORK_KEY][NZ_NET_MG_ARTWORK_SUBTYPE] longLongValue] == 2868);
			assert([ce[NZ_NET_MG_REGION_INFO_KEY] isEqualToString:@"ZP/A"]);
		}

		/* 5. Live libxpc dlsym table verification (exact symbols & _xpc_type_dictionary match) */
		{
			nz_xpc_api_t xpc;
			assert(nz_xpc_load_api(xpc));
			nz_xpc_object_t req = xpc.dict_create(NULL, NULL, 0);
			assert(req != NULL);
			assert(xpc.get_type(req) == xpc.type_dict);
			xpc.dict_set_string(req, "kRequest", "kCUPolicySet");
			xpc.dict_set_string(req, "kCUPolicyBundleName", "com.microsoft.msedge");
			xpc.dict_set_int64(req, "kCUPolicyKeyDataAllowed", NZ_CC_POLICY_ALWAYS_ALLOW);
			xpc.dict_set_int64(req, "kCUPolicyKeyWiFiAllowed", NZ_CC_POLICY_ALWAYS_ALLOW);
			assert(xpc.dict_get_value(req, "kCUPolicyKeyDataAllowed") != NULL);
			assert(xpc.dict_get_int64(req, "kCUPolicyKeyDataAllowed") == 0);
			assert(xpc.dict_get_int64(req, "kCUPolicyKeyWiFiAllowed") == 0);
			assert(xpc.dict_get_value(req, "kPosixError") == NULL);
			xpc.release(req);
		}

		printf("TEST_NET_HEAL_HOST_PASS groups=5\n");
		return 0;
	}
}
