/* ASan/UBSan macOS host tests for libNezhaIsland27.dylib logic & ObjC runtime hooks. */
#define NEZHA_ISLAND_HOST_TEST 1
#include "NezhaIsland27.m"
#include <assert.h>

@interface MockLayer : NSObject
@property (nonatomic) float opacity;
@property (nonatomic) unsigned disableUpdateMask;
@property (nonatomic, copy) NSString *cornerCurve;
@property (nonatomic) NZFloat cornerRadius;
@property (nonatomic) BOOL masksToBounds;
@property (nonatomic, copy) NSString *name;
@property (nonatomic) BOOL hidden;
@property (nonatomic, strong) NSMutableArray *sublayers;
@end
@implementation MockLayer
- (instancetype)init { self = [super init]; _opacity = 1.0f; _sublayers = [NSMutableArray array]; return self; }
@end

@interface MockView : NSObject
@property (nonatomic, strong) MockLayer *layer;
@property (nonatomic, weak) id window;
@property (nonatomic, strong) id backgroundColor;
@property (nonatomic) BOOL hidden;
@property (nonatomic) NZRect bounds;
@property (nonatomic) NZRect frame;
@property (nonatomic) NZAffineTransform transform;
@end
@implementation MockView
- (instancetype)init { self = [super init]; _layer = [MockLayer new]; return self; }
- (void)layoutSubviews {}
- (void)didMoveToWindow {}
@end

@interface SBSystemApertureWindow : MockView
@property (nonatomic) NZFloat windowLevel;
@end
@implementation SBSystemApertureWindow
@end

@interface _SBGainMapView : MockView
@end
@implementation _SBGainMapView
@end

@interface SBSystemApertureContainerView : MockView
@end
@implementation SBSystemApertureContainerView
@end

@interface UIColor : NSObject
@property (nonatomic) NZFloat r, g, b, a;
+ (id)colorWithRed:(NZFloat)r green:(NZFloat)g blue:(NZFloat)b alpha:(NZFloat)a;
+ (id)clearColor;
@end
@implementation UIColor
+ (id)colorWithRed:(NZFloat)r green:(NZFloat)g blue:(NZFloat)b alpha:(NZFloat)a {
	UIColor *c = [UIColor new]; c.r = r; c.g = g; c.b = b; c.a = a; return c;
}
+ (id)clearColor { return [self colorWithRed:0 green:0 blue:0 alpha:0]; }
@end

int main(void) {
	@autoreleasepool {
		/* 1. Process name guard */
		assert(nz_is_springboard_progname("SpringBoard") == true);
		assert(nz_is_springboard_progname("installd") == false);
		assert(nz_is_springboard_progname("com.apple.MobileInstallationHelperService") == false);
		assert(nz_is_springboard_progname("Preferences") == false);
		assert(nz_is_springboard_progname(NULL) == false);

		/* 2. Boot-arg gating */
		assert(nz_bootargs_allow_island("") == true);
		assert(nz_bootargs_allow_island("debug=0x14e appsync=1 nezha-store=1") == true);
		assert(nz_bootargs_allow_island("debug=0x14e nezha-island=1") == true);
		assert(nz_bootargs_allow_island("debug=0x14e nezha-island=0 appsync=1") == false);
		assert(nz_bootargs_allow_island("island=0") == false);
		assert(nz_bootargs_allow_island("my-island=0") == true);

		/* 3. Window level clamping */
		assert(nz_clamp_island_window_level(1010.0) == 1055.0);
		assert(nz_clamp_island_window_level(1050.0) == 1055.0);
		assert(nz_clamp_island_window_level(1055.0) == 1055.0);
		assert(nz_clamp_island_window_level(2000.0) == 2000.0);

		/* 4. Screenshot/recording exclusion mask */
		assert(nz_compute_capture_mask(0x0u, false) == 0x12u);
		assert(nz_compute_capture_mask(0x100u, false) == 0x112u);
		assert(nz_compute_capture_mask(0x12u, false) == 0x12u);
		assert(nz_compute_capture_mask(0x0u, true) == 0x0u);

		/* 5. Idle pill tracking filter */
		NZSize idle_sz = { 125.0, 37.0 };
		NZRect centered_top = { { 137.5, 11.0 }, { 125.0, 37.0 } };
		NZRect too_low = { { 137.5, 120.0 }, { 125.0, 37.0 } };
		NZRect off_center = { { 220.0, 11.0 }, { 125.0, 37.0 } };
		NZSize expanded_sz = { 360.0, 84.0 };
		assert(nz_should_follow_idle_pill(idle_sz, centered_top, 400.0) == true);
		assert(nz_should_follow_idle_pill(idle_sz, too_low, 400.0) == false);
		assert(nz_should_follow_idle_pill(idle_sz, off_center, 400.0) == false);
		assert(nz_should_follow_idle_pill(expanded_sz, centered_top, 400.0) == false);

		/* 6. Landscape pill auto-hide */
		NZSize portrait = { 400.0, 869.0 };
		NZSize landscape = { 869.0, 400.0 };
		assert(nz_should_hide_pill_for_bounds(portrait, true, false) == false);
		assert(nz_should_hide_pill_for_bounds(landscape, true, false) == true);
		assert(nz_should_hide_pill_for_bounds(landscape, false, false) == false);
		assert(nz_should_hide_pill_for_bounds(portrait, true, true) == true);

		/* 7. Padlock .ca fallback priority */
		NSString *p1 = nz_select_padlock_name(@"lock@3x-d73", ^BOOL(NSString *n) {
			return [n isEqualToString:@"lock@3x-d73"];
		});
		assert([p1 isEqualToString:@"lock@3x-d73"]);
		NSString *p2 = nz_select_padlock_name(@"lock@3x-d73", ^BOOL(NSString *n) {
			return [n isEqualToString:@"lock@3x-812h"] || [n isEqualToString:@"lock@2x-896h"];
		});
		assert([p2 isEqualToString:@"lock@3x-812h"]);
		NSString *p3 = nz_select_padlock_name(@"lock@3x-d73", ^BOOL(NSString *n) {
			return [n isEqualToString:@"lock@2x-896h"];
		});
		assert([p3 isEqualToString:@"lock@2x-896h"]);

		/* 8. ObjC swizzle + runtime behavior */
		assert(nz_replace_method([SBSystemApertureWindow class], @selector(windowLevel), (IMP)nz_window_level, &orig_window_level));
		assert(nz_replace_method([SBSystemApertureWindow class], @selector(layoutSubviews), (IMP)nz_window_layout, &orig_window_layout));
		assert(nz_replace_method([_SBGainMapView class], @selector(layoutSubviews), (IMP)nz_gain_layout, &orig_gain_layout));
		assert(nz_replace_method([SBSystemApertureContainerView class], @selector(layoutSubviews), (IMP)nz_container_layout, &orig_container_layout));

		SBSystemApertureWindow *win = [SBSystemApertureWindow new];
		win.windowLevel = 1010.0;
		win.bounds = (NZRect){ {0, 0}, {400, 869} };
		win.frame = win.bounds;
		assert(win.windowLevel == 1055.0);
		[win layoutSubviews];
		assert(win.layer.disableUpdateMask == 0x12u);

		/* Gain map inside island -> opacity 0; outside island -> untouched */
		_SBGainMapView *gm_in = [_SBGainMapView new];
		gm_in.window = win;
		[gm_in layoutSubviews];
		assert(gm_in.layer.opacity == 0.0f);

		MockView *other_win = [MockView new];
		_SBGainMapView *gm_out = [_SBGainMapView new];
		gm_out.window = other_win;
		[gm_out layoutSubviews];
		assert(gm_out.layer.opacity == 1.0f);

		/* Container styling */
		SBSystemApertureContainerView *cont = [SBSystemApertureContainerView new];
		cont.bounds = (NZRect){ {0, 0}, {126.0, 37.0} };
		[cont layoutSubviews];
		assert(cont.backgroundColor != nil);
		assert([cont.layer.cornerCurve isEqualToString:@"continuous"]);
		assert(fabs(cont.layer.cornerRadius - 18.5) < 1e-6);
		assert(cont.layer.masksToBounds == NO);

		/* Padlock shadow hiding */
		MockLayer *root_l = [MockLayer new];
		MockLayer *sh_l = [MockLayer new];
		sh_l.name = @"shadow";
		MockLayer *body_l = [MockLayer new];
		body_l.name = @"body";
		[root_l.sublayers addObject:sh_l];
		[root_l.sublayers addObject:body_l];
		unsigned cnt = nz_hide_lock_shadow_layers(root_l);
		assert(cnt == 3 && sh_l.hidden == YES && body_l.hidden == NO);

		printf("PASS: all 24 libNezhaIsland27 host ASan/UBSan cases passed\n");
	}
	return 0;
}
