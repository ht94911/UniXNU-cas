/* SPDX-License-Identifier: MIT
 * Host ASan/UBSan unit tests for libNezhaIsland27.dylib v2 (32 test cases, pure Foundation + ObjC runtime).
 */
#define NEZHA_ISLAND_HOST_TEST 1
#include "NezhaIsland27.m"

#include <assert.h>

@interface MockLayer : NSObject
@property (nonatomic) float opacity;
@property (nonatomic) unsigned disableUpdateMask;
@property (nonatomic) NZFloat cornerRadius;
@property (nonatomic, copy) NSString *cornerCurve;
@property (nonatomic) BOOL masksToBounds;
@property (nonatomic) BOOL hidden;
@property (nonatomic, copy) NSString *name;
@property (nonatomic, strong) NSArray *sublayers;
@end

@implementation MockLayer
@end

@interface MockScreen : NSObject
@property (nonatomic, strong) id coordinateSpace;
@property (nonatomic) NZRect bounds;
@end

@implementation MockScreen
@end

@interface MockView : NSObject
@property (nonatomic) NZRect bounds;
@property (nonatomic) NZRect frame;
@property (nonatomic) NZFloat alpha;
@property (nonatomic) BOOL hidden;
@property (nonatomic) BOOL userInteractionEnabled;
@property (nonatomic, strong) id backgroundColor;
@property (nonatomic, strong) MockLayer *layer;
@property (nonatomic, weak) id window;
@property (nonatomic, weak) id superview;
@property (nonatomic, strong) NSArray *subviews;
@property (nonatomic, strong) MockScreen *screen;
@property (nonatomic) NZFloat windowLevel;
@property (nonatomic) NZAffineTransform transform;
- (NZRect)convertRect:(NZRect)r toCoordinateSpace:(id)cs;
- (NZRect)convertRect:(NZRect)r fromCoordinateSpace:(id)cs;
@end

@implementation MockView
- (instancetype)init {
	self = [super init];
	if (self) {
		_layer = [MockLayer new];
		_layer.opacity = 1.0f;
		_alpha = 1.0;
	}
	return self;
}
- (NZRect)convertRect:(NZRect)r toCoordinateSpace:(__unused id)cs {
	return (NZRect){ { _frame.origin.x + r.origin.x, _frame.origin.y + r.origin.y }, r.size };
}
- (NZRect)convertRect:(NZRect)r fromCoordinateSpace:(__unused id)cs {
	return r;
}
@end

@interface SBSystemApertureWindow : MockView
@end
@implementation SBSystemApertureWindow
@end

@interface UIColor : NSObject
@property (nonatomic) NZFloat r, g, b, a;
+ (id)colorWithRed:(NZFloat)r green:(NZFloat)g blue:(NZFloat)b alpha:(NZFloat)a;
+ (id)clearColor;
@end
@implementation UIColor
+ (id)colorWithRed:(NZFloat)r green:(NZFloat)g blue:(NZFloat)b alpha:(NZFloat)a {
	UIColor *c = [UIColor new];
	c.r = r; c.g = g; c.b = b; c.a = a;
	return c;
}
+ (id)clearColor {
	return [self colorWithRed:0 green:0 blue:0 alpha:0];
}
@end

static int g_passed = 0;
#define CHECK(expr) do { \
	if (!(expr)) { \
		fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); \
		exit(1); \
	} \
	g_passed++; \
} while (0)

int main(void) {
	@autoreleasepool {
		/* 1-6: boot-arg, process & machine gating */
		CHECK(nz_bootargs_allow_island(NULL) == true);
		CHECK(nz_bootargs_allow_island("qcom-usb-debug=1 appsync=1") == true);
		CHECK(nz_bootargs_allow_island("qcom-usb-debug=1 nezha-island=0 appsync=1") == false);
		CHECK(nz_bootargs_allow_island("island=0") == false);
		CHECK(nz_is_springboard_progname("SpringBoard") == true && nz_is_springboard_progname("installd") == false);
		CHECK(nz_is_stored_progname("nezha-stored") == true && nz_machine_wants_island("iPhone19,3") == true && nz_machine_wants_island("iPhone14,4") == false);

		/* 7-8: window level clamp */
		CHECK(nz_clamp_island_window_level(1010.0) == 1055.0);
		CHECK(nz_clamp_island_window_level(2000.0) == 2000.0);

		/* 9-12: idle pill tracking heuristics */
		CHECK(nz_should_follow_idle_pill((NZSize){126.0, 37.0}, (NZRect){{157.0, 11.0}, {126.0, 37.0}}, 440.0) == true);
		CHECK(nz_should_follow_idle_pill((NZSize){380.0, 37.0}, (NZRect){{30.0, 11.0}, {380.0, 37.0}}, 440.0) == false);
		CHECK(nz_should_follow_idle_pill((NZSize){126.0, 37.0}, (NZRect){{157.0, 45.0}, {126.0, 37.0}}, 440.0) == false);
		CHECK(nz_should_follow_idle_pill((NZSize){126.0, 37.0}, (NZRect){{10.0, 11.0}, {126.0, 37.0}}, 440.0) == false);

		/* 13-19: unified pill visibility (aperture gating + landscape orientations + fullscreen suppression) */
		NZSize port = {400.0, 869.0};
		NZSize land = {869.0, 400.0};
		NZSize idle_c = {126.0, 37.0};
		/* 13: hidden when real aperture never seen */
		CHECK(nz_compute_pill_hidden(false, false, true, false, 1.0, port, port, 1, 1, false, false, 1.0, idle_c) == true);
		/* 14: visible in portrait when aperture seen and healthy */
		CHECK(nz_compute_pill_hidden(true, false, true, false, 1.0, port, port, 1, 1, true, false, 1.0, idle_c) == false);
		/* 15: hidden when activeInterfaceOrientation is landscape (3 or 4), even if window bounds stay portrait! */
		CHECK(nz_compute_pill_hidden(true, false, true, false, 1.0, port, port, 3, 1, true, false, 1.0, idle_c) == true);
		CHECK(nz_compute_pill_hidden(true, false, true, false, 1.0, port, port, 4, 1, true, false, 1.0, idle_c) == true);
		/* 17: hidden when window or screen bounds are landscape */
		CHECK(nz_compute_pill_hidden(true, false, true, false, 1.0, land, port, 1, 1, true, false, 1.0, idle_c) == true);
		/* 18: hidden when fullscreen game suppresses SBSystemApertureWindow or ContainerView */
		CHECK(nz_compute_pill_hidden(true, false, true, true, 1.0, port, port, 1, 1, true, false, 1.0, idle_c) == true);
		CHECK(nz_compute_pill_hidden(true, false, true, false, 1.0, port, port, 1, 1, true, false, 0.0, idle_c) == true);

		/* 20-21: capture exclusion mask */
		CHECK(nz_compute_capture_mask(0x0u, false) == 0x12u);
		CHECK(nz_compute_capture_mask(0x04u, true) == 0x04u);

		/* 22-24: padlock .ca fallback */
		CHECK([nz_select_padlock_name(@"lock@3x-d73", ^BOOL(NSString *n) { return [n isEqualToString:@"lock@3x-d73"]; }) isEqualToString:@"lock@3x-d73"]);
		CHECK([nz_select_padlock_name(@"lock@3x-v64", ^BOOL(NSString *n) { return [n isEqualToString:@"lock@3x-812h"]; }) isEqualToString:@"lock@3x-812h"]);
		CHECK([nz_select_padlock_name(@"lock@3x-v64", ^BOOL(__unused NSString *n) { return NO; }) isEqualToString:@"lock@3x-v64"]);

		/* 25-26: gain map layer & capture exclusion ObjC runtime calls */
		SBSystemApertureWindow *isl_win = [SBSystemApertureWindow new];
		isl_win.layer.disableUpdateMask = 0;
		nz_leave_out_of_captures(isl_win, "test-win");
		CHECK(isl_win.layer.disableUpdateMask == 0x12u);

		MockView *gm_in = [MockView new];
		gm_in.window = isl_win;
		nz_hide_gain_layer_if_island(gm_in);
		MockView *other_win = [MockView new];
		MockView *gm_out = [MockView new];
		gm_out.window = other_win;
		nz_hide_gain_layer_if_island(gm_out);
		CHECK(gm_in.layer.opacity == 0.0f && gm_out.layer.opacity == 1.0f);

		/* 27: padlock shadow layer recursion */
		MockLayer *root_l = [MockLayer new];
		MockLayer *sh = [MockLayer new]; sh.name = @"shadow";
		MockLayer *body = [MockLayer new]; body.name = @"shackle";
		root_l.sublayers = @[sh, body];
		unsigned visited = nz_hide_lock_shadow_layers(root_l);
		CHECK(visited == 3 && sh.hidden == YES && body.hidden == NO);

		/* 28-32: MobileGestalt CacheExtra atomic updater tests */
		NSString *tmpDir = [NSTemporaryDirectory() stringByAppendingPathComponent:
		    [NSString stringWithFormat:@"nz_mg_test_%d", (int)getpid()]];
		[[NSFileManager defaultManager] createDirectoryAtPath:tmpDir withIntermediateDirectories:YES attributes:nil error:nil];
		NSString *mgPath = [tmpDir stringByAppendingPathComponent:@"com.apple.MobileGestalt.plist"];

		/* 28: missing file -> NOT_READY */
		long long old_sub = -1;
		CHECK(nz_patch_mg_cache_file(mgPath.UTF8String, true, 2868, &old_sub) == NZ_MG_NOT_READY);

		/* 29: missing CacheData -> NOT_READY */
		NSDictionary *badPl = @{ @"CacheVersion": @"24A446" };
		NSData *badData = [NSPropertyListSerialization dataWithPropertyList:badPl format:NSPropertyListBinaryFormat_v1_0 options:0 error:nil];
		[badData writeToFile:mgPath atomically:YES];
		CHECK(nz_patch_mg_cache_file(mgPath.UTF8String, true, 2868, &old_sub) == NZ_MG_NOT_READY);

		/* 30: valid MobileGestalt plist without DeviceSupportsDynamicIsland -> UPDATED, preserves other keys */
		NSDictionary *goodPl = @{
			@"CacheVersion": @"24A446",
			@"CacheData": [NSData dataWithBytes:"ABCD" length:4],
			@"CacheExtra": @{
				@"h9jDsbgj7xIVeIQ8S3/X3Q": @"iPhone19,3",
				NZ_MG_ARTWORK_KEY: @{
					NZ_MG_ARTWORK_SUBTYPE: @2340,
					@"ArtworkDeviceScaleFactor": @3,
				},
			},
		};
		NSData *goodData = [NSPropertyListSerialization dataWithPropertyList:goodPl format:NSPropertyListBinaryFormat_v1_0 options:0 error:nil];
		[goodData writeToFile:mgPath atomically:YES];
		CHECK(nz_patch_mg_cache_file(mgPath.UTF8String, true, 2868, &old_sub) == NZ_MG_UPDATED && old_sub == 2340);

		NSDictionary *after1 = [NSDictionary dictionaryWithContentsOfFile:mgPath];
		NSDictionary *ce1 = after1[@"CacheExtra"];
		CHECK([ce1[NZ_MG_ISLAND_BOOL_KEY] boolValue] == YES &&
		      [ce1[NZ_MG_ARTWORK_KEY][NZ_MG_ARTWORK_SUBTYPE] longLongValue] == 2868 &&
		      [ce1[@"h9jDsbgj7xIVeIQ8S3/X3Q"] isEqualToString:@"iPhone19,3"] &&
		      [ce1[NZ_MG_ARTWORK_KEY][@"ArtworkDeviceScaleFactor"] integerValue] == 3);

		/* 31: second call is idempotent UNCHANGED; disable removes key cleanly */
		CHECK(nz_patch_mg_cache_file(mgPath.UTF8String, true, 2868, &old_sub) == NZ_MG_UNCHANGED && old_sub == 2868);
		CHECK(nz_patch_mg_cache_file(mgPath.UTF8String, false, 2868, &old_sub) == NZ_MG_UPDATED);
		NSDictionary *after2 = [NSDictionary dictionaryWithContentsOfFile:mgPath];
		CHECK(after2[@"CacheExtra"][NZ_MG_ISLAND_BOOL_KEY] == nil &&
		      [after2[@"CacheExtra"][@"h9jDsbgj7xIVeIQ8S3/X3Q"] isEqualToString:@"iPhone19,3"]);

		[[NSFileManager defaultManager] removeItemAtPath:tmpDir error:nil];

		printf("PASS: all %d libNezhaIsland27 v2 host ASan/UBSan cases passed\n", g_passed);
	}
	return 0;
}
