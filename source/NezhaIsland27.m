/* SPDX-License-Identifier: MIT
 *
 * libNezhaIsland27.dylib — iPhone 18 Pro Max Dynamic Island presentation for UniXNU nezha (iOS 27 / 24A446).
 * Adapted from melvincarroz/ios-hyper (ec316f3, components/island/sb_island.m) for UniXNU/nezha:
 *   - Zero UIKit/QuartzCore link dependency (pure ObjC runtime + Foundation only), so weakly linking from
 *     UniXNUAppSync.dylib has zero framework-load side effects in installd or MobileInstallationHelperService.
 *   - Strictly gated to SpringBoard (strcmp(getprogname(), "SpringBoard") == 0); disabled via boot-arg
 *     nezha-island=0 or island=0.
 *   - Keeps SBSystemApertureWindow above SBCoverSheetWindow (level >= 1055), hides HDR gain-map square layers
 *     on 8-bit sRGB scanout, draws an idle black pill window following Apple's idle aperture (hidden in
 *     landscape by default on Xiaomi 17 Ultra's punch-hole panel), excludes both windows from screenshots and
 *     screen recordings via CALayer disableUpdateMask |= 0x12, and provides @3x/@2x padlock .ca fallback plus
 *     first-lock-screen padlock state replay.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <fcntl.h>
#include <math.h>
#include <os/log.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef double NZFloat;
typedef struct { NZFloat x, y; } NZPoint;
typedef struct { NZFloat width, height; } NZSize;
typedef struct { NZPoint origin; NZSize size; } NZRect;
typedef struct { NZFloat a, b, c, d, tx, ty; } NZAffineTransform;

#if defined(__x86_64__)
#define NZ_MSGSEND_RECT objc_msgSend_stret
#else
#define NZ_MSGSEND_RECT objc_msgSend
#endif

static inline NZAffineTransform
nz_transform_scale(NZFloat sx, NZFloat sy)
{
	NZAffineTransform t = { sx, 0.0, 0.0, sy, 0.0, 0.0 };
	return t;
}

static inline bool
nz_rect_equal(NZRect a, NZRect b)
{
	return a.origin.x == b.origin.x && a.origin.y == b.origin.y &&
	       a.size.width == b.size.width && a.size.height == b.size.height;
}

static inline NZFloat
nz_rect_mid_x(NZRect r)
{
	return r.origin.x + r.size.width * 0.5;
}

/* ---- logging (both os_log and best-effort /dev/console) ------------------------------------------------------------ */

static void
nz_say(const char *fmt, ...)
{
	char line[320];
	int n = snprintf(line, sizeof(line), "nezha-island: ");
	va_list ap;

	va_start(ap, fmt);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	if ((size_t)n > sizeof(line) - 2) {
		n = (int)sizeof(line) - 2;
	}
	line[n] = '\0';
	os_log(OS_LOG_DEFAULT, "%{public}s", line);
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		ssize_t ignored = write(fd, line, (size_t)n);
		(void)ignored;
		close(fd);
	}
}

/* ---- pure logic helpers (directly testable on macOS host with ASan/UBSan) ----------------------------------------- */

static bool
nz_bootargs_allow_island(const char *bootargs)
{
	if (bootargs == NULL || bootargs[0] == '\0') {
		return true;
	}
	const char *p = bootargs;
	while (*p != '\0') {
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *start = p;
		while (*p != '\0' && *p != ' ' && *p != '\t') {
			p++;
		}
		size_t len = (size_t)(p - start);
		if ((len == 14 && memcmp(start, "nezha-island=0", 14) == 0) ||
		    (len == 8 && memcmp(start, "island=0", 8) == 0)) {
			return false;
		}
	}
	return true;
}

static bool
nz_is_springboard_progname(const char *progname)
{
	return progname != NULL && strcmp(progname, "SpringBoard") == 0;
}

static NZFloat
nz_clamp_island_window_level(NZFloat orig_level)
{
	return orig_level >= 1055.0 ? orig_level : 1055.0;
}

static bool
nz_should_follow_idle_pill(NZSize container_size, NZRect screen_rect, NZFloat superview_width)
{
	if (container_size.height <= 20.0 || container_size.height > 40.0 || container_size.width > 140.0) {
		return false;
	}
	if (screen_rect.origin.y < 0.0 || screen_rect.origin.y > 30.0) {
		return false;
	}
	if (fabs(nz_rect_mid_x(screen_rect) - superview_width * 0.5) > 4.0) {
		return false;
	}
	return true;
}

static bool
nz_should_hide_pill_for_bounds(NZSize win_size, bool hide_in_landscape, bool pill_hidden_pref)
{
	if (pill_hidden_pref) {
		return true;
	}
	if (hide_in_landscape && win_size.width > win_size.height && win_size.height > 0.0) {
		return true;
	}
	return false;
}

static unsigned
nz_compute_capture_mask(unsigned current_mask, bool shown_in_captures)
{
	if (shown_in_captures) {
		return current_mask;
	}
	return current_mask | 0x12u;
}

/* ---- ObjC runtime helper ------------------------------------------------------------------------------------------- */

static BOOL
nz_replace_method(Class cls, SEL sel, IMP mine, IMP *orig)
{
	Method m = cls != Nil ? class_getInstanceMethod(cls, sel) : NULL;
	if (m == NULL) {
		return NO;
	}
	*orig = method_getImplementation(m);
	if (!class_addMethod(cls, sel, mine, method_getTypeEncoding(m))) {
		method_setImplementation(class_getInstanceMethod(cls, sel), mine);
	}
	return YES;
}

/* ---- configurable preferences -------------------------------------------------------------------------------------- */

static NZFloat g_island_x = 0.0;
static NZFloat g_island_y = 0.0;
static NZFloat g_island_scale = 1.0;
static NZFloat g_island_red = 0.0;
static NZFloat g_island_green = 0.0;
static NZFloat g_island_blue = 0.0;
static NZFloat g_island_alpha = 1.0;
static BOOL g_line_hidden = YES;
static BOOL g_curtain_hidden = NO;
static NZFloat g_pill_width = 125.5;
static NZFloat g_pill_height = 37.5;
static NZFloat g_pill_y = 10.5;
static BOOL g_pill_hidden = NO;
static BOOL g_pill_fixed = NO;
static BOOL g_in_captures = NO;
static BOOL g_hide_in_landscape = YES;

static __strong id g_pill_view = nil;
static __strong id g_pill_window = nil;

static void
nz_load_settings(void)
{
	NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
	NSDictionary *p = [ud persistentDomainForName:@"com.nezha.island"];
	const char *domain = "com.nezha.island";
	if (p == nil) {
		p = [ud persistentDomainForName:@"com.ioshyper.island"];
		domain = "com.ioshyper.island";
	}
	if (p == nil) {
		return;
	}
	if (p[@"xPos"] != nil) g_island_x = [p[@"xPos"] doubleValue];
	if (p[@"yPos"] != nil) g_island_y = [p[@"yPos"] doubleValue];
	if (p[@"scale"] != nil && [p[@"scale"] doubleValue] > 0.0) g_island_scale = [p[@"scale"] doubleValue];
	if (p[@"red"] != nil) g_island_red = [p[@"red"] doubleValue];
	if (p[@"green"] != nil) g_island_green = [p[@"green"] doubleValue];
	if (p[@"blue"] != nil) g_island_blue = [p[@"blue"] doubleValue];
	if (p[@"alpha"] != nil) g_island_alpha = [p[@"alpha"] doubleValue];
	if (p[@"lineDisabled"] != nil) g_line_hidden = [p[@"lineDisabled"] boolValue];
	if (p[@"curtainHidden"] != nil) g_curtain_hidden = [p[@"curtainHidden"] boolValue];
	if (p[@"pillWidth"] != nil && [p[@"pillWidth"] doubleValue] > 0.0) {
		g_pill_width = [p[@"pillWidth"] doubleValue];
		g_pill_fixed = YES;
	}
	if (p[@"pillHeight"] != nil && [p[@"pillHeight"] doubleValue] > 0.0) {
		g_pill_height = [p[@"pillHeight"] doubleValue];
		g_pill_fixed = YES;
	}
	if (p[@"pillY"] != nil) {
		g_pill_y = [p[@"pillY"] doubleValue];
		g_pill_fixed = YES;
	}
	if (p[@"pillHidden"] != nil) g_pill_hidden = [p[@"pillHidden"] boolValue];
	if (p[@"shownInCaptures"] != nil) g_in_captures = [p[@"shownInCaptures"] boolValue];
	if (p[@"hideInLandscape"] != nil) g_hide_in_landscape = [p[@"hideInLandscape"] boolValue];
	nz_say("loaded settings from %s.plist", domain);
}

static id
nz_island_color(void)
{
	Class uicolor = objc_getClass("UIColor");
	if (uicolor == Nil) {
		return nil;
	}
	SEL s = sel_registerName("colorWithRed:green:blue:alpha:");
	return ((id (*)(id, SEL, NZFloat, NZFloat, NZFloat, NZFloat))objc_msgSend)(
	    uicolor, s, g_island_red, g_island_green, g_island_blue, g_island_alpha);
}

static id
nz_clear_color(void)
{
	Class uicolor = objc_getClass("UIColor");
	if (uicolor == Nil) {
		return nil;
	}
	return ((id (*)(id, SEL))objc_msgSend)(uicolor, sel_registerName("clearColor"));
}

static BOOL
nz_in_island_window(id view)
{
	if (view == nil) {
		return NO;
	}
	id win = ((id (*)(id, SEL))objc_msgSend)(view, sel_registerName("window"));
	Class wcls = objc_getClass("SBSystemApertureWindow");
	return win != nil && wcls != Nil && [win isKindOfClass:wcls];
}

/* ---- exclude from screenshots & screen recordings (CALayer disableUpdateMask |= 0x12) ------------------------------ */

static void
nz_leave_out_of_captures(id window, const char *what)
{
	if (g_in_captures || window == nil) {
		return;
	}
	id layer = ((id (*)(id, SEL))objc_msgSend)(window, sel_registerName("layer"));
	SEL get_sel = sel_registerName("disableUpdateMask");
	SEL set_sel = sel_registerName("setDisableUpdateMask:");
	if (layer == nil || ![layer respondsToSelector:get_sel] || ![layer respondsToSelector:set_sel]) {
		return;
	}
	unsigned cur = ((unsigned (*)(id, SEL))objc_msgSend)(layer, get_sel);
	unsigned want = nz_compute_capture_mask(cur, g_in_captures);
	if (want == cur) {
		return;
	}
	((void (*)(id, SEL, unsigned))objc_msgSend)(layer, set_sel, want);
	unsigned now = ((unsigned (*)(id, SEL))objc_msgSend)(layer, get_sel);
	nz_say("%s: excluded from captures (mask 0x%x -> 0x%x)", what, cur, now);
}

/* ---- SBSystemApertureWindow hooks ---------------------------------------------------------------------------------- */

static IMP orig_window_level, orig_window_layout;

static NZFloat
nz_window_level(id self, SEL cmd)
{
	NZFloat level = ((NZFloat (*)(id, SEL))orig_window_level)(self, cmd);
	return nz_clamp_island_window_level(level);
}

static void
nz_window_layout(id self, SEL cmd)
{
	NZAffineTransform tr = nz_transform_scale(g_island_scale, g_island_scale);
	((void (*)(id, SEL, NZAffineTransform))objc_msgSend)(self, sel_registerName("setTransform:"), tr);
	((void (*)(id, SEL))orig_window_layout)(self, cmd);
	nz_leave_out_of_captures(self, "island-window");

	NZRect bounds = ((NZRect (*)(id, SEL))NZ_MSGSEND_RECT)(self, sel_registerName("bounds"));
	if (g_pill_window != nil) {
		NZFloat my_lvl = ((NZFloat (*)(id, SEL))objc_msgSend)(self, sel_registerName("windowLevel"));
		NZFloat p_lvl = ((NZFloat (*)(id, SEL))objc_msgSend)(g_pill_window, sel_registerName("windowLevel"));
		if (p_lvl != my_lvl - 1.0) {
			((void (*)(id, SEL, NZFloat))objc_msgSend)(
			    g_pill_window, sel_registerName("setWindowLevel:"), my_lvl - 1.0);
		}
		BOOL want_hidden = nz_should_hide_pill_for_bounds(bounds.size, g_hide_in_landscape, g_pill_hidden) ? YES : NO;
		BOOL cur_hidden = ((BOOL (*)(id, SEL))objc_msgSend)(g_pill_window, sel_registerName("isHidden"));
		if (cur_hidden != want_hidden) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(g_pill_window, sel_registerName("setHidden:"), want_hidden);
		}
	}

	NZRect frame = ((NZRect (*)(id, SEL))NZ_MSGSEND_RECT)(self, sel_registerName("frame"));
	frame.origin.y = g_island_y / g_island_scale;
	if (g_island_x > 0.0) {
		frame.origin.x = g_island_x / g_island_scale;
	}
	((void (*)(id, SEL, NZRect))objc_msgSend)(self, sel_registerName("setFrame:"), frame);
}

/* ---- curtain, HDR gain map, content view, hairline ----------------------------------------------------------------- */

static IMP orig_curtain_move, orig_gain_move, orig_gain_layout, orig_content_layout, orig_pass_layout;

static void
nz_curtain_move(id self, SEL cmd)
{
	((void (*)(id, SEL))orig_curtain_move)(self, cmd);
	if (g_curtain_hidden) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(self, sel_registerName("setHidden:"), YES);
	}
}

static void
nz_hide_gain_layer_if_island(id self)
{
	if (!nz_in_island_window(self)) {
		return;
	}
	id layer = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("layer"));
	if (layer == nil) {
		return;
	}
	float op = ((float (*)(id, SEL))objc_msgSend)(layer, sel_registerName("opacity"));
	if (op != 0.0f) {
		((void (*)(id, SEL, float))objc_msgSend)(layer, sel_registerName("setOpacity:"), 0.0f);
	}
}

static void
nz_gain_move(id self, SEL cmd)
{
	((void (*)(id, SEL))orig_gain_move)(self, cmd);
	nz_hide_gain_layer_if_island(self);
}

static void
nz_gain_layout(id self, SEL cmd)
{
	((void (*)(id, SEL))orig_gain_layout)(self, cmd);
	nz_hide_gain_layer_if_island(self);
}

static void
nz_content_layout(id self, SEL cmd)
{
	id bg = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("backgroundColor"));
	if (bg == nil) {
		((void (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("setBackgroundColor:"), nz_island_color());
	}
	((void (*)(id, SEL))orig_content_layout)(self, cmd);
}

static void
nz_pass_layout(id self, SEL cmd)
{
	((void (*)(id, SEL))orig_pass_layout)(self, cmd);
	if (!g_line_hidden) {
		return;
	}
	NSArray *subs = ((NSArray *(*)(id, SEL))objc_msgSend)(self, sel_registerName("subviews"));
	if (subs != nil && subs.count == 4) {
		id line = subs[1];
		NZFloat alpha = ((NZFloat (*)(id, SEL))objc_msgSend)(line, sel_registerName("alpha"));
		BOOL uie = ((BOOL (*)(id, SEL))objc_msgSend)(line, sel_registerName("isUserInteractionEnabled"));
		if (alpha == 1.0 && !uie) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(line, sel_registerName("setHidden:"), YES);
		}
	}
}

/* ---- SBSystemApertureContainerView: black continuous rounded rect + idle pill tracking ----------------------------- */

static IMP orig_container_layout;

static void
nz_container_layout(id self, SEL cmd)
{
	static int log_count = 0;
	static int follow_count = 0;

	((void (*)(id, SEL))orig_container_layout)(self, cmd);
	NZRect bounds = ((NZRect (*)(id, SEL))NZ_MSGSEND_RECT)(self, sel_registerName("bounds"));
	NZSize sz = bounds.size;

	id win = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("window"));
	if (win != nil && log_count < 16 && sz.width > 0.0 && sz.height > 0.0) {
		id scr = ((id (*)(id, SEL))objc_msgSend)(win, sel_registerName("screen"));
		if (scr != nil) {
			id cs = ((id (*)(id, SEL))objc_msgSend)(scr, sel_registerName("coordinateSpace"));
			NZRect r = ((NZRect (*)(id, SEL, NZRect, id))NZ_MSGSEND_RECT)(
			    self, sel_registerName("convertRect:toCoordinateSpace:"), bounds, cs);
			log_count++;
			nz_say("container #%d: %.1fx%.1f at %.1f,%.1f", log_count,
			    r.size.width, r.size.height, r.origin.x, r.origin.y);
		}
	}

	if (g_pill_view != nil && !g_pill_fixed && win != nil && sz.height > 20.0 && sz.height <= 40.0 && sz.width <= 140.0) {
		id scr = ((id (*)(id, SEL))objc_msgSend)(win, sel_registerName("screen"));
		id sup = ((id (*)(id, SEL))objc_msgSend)(g_pill_view, sel_registerName("superview"));
		if (scr != nil && sup != nil) {
			id cs = ((id (*)(id, SEL))objc_msgSend)(scr, sel_registerName("coordinateSpace"));
			NZRect s = ((NZRect (*)(id, SEL, NZRect, id))NZ_MSGSEND_RECT)(
			    self, sel_registerName("convertRect:toCoordinateSpace:"), bounds, cs);
			NZRect p = ((NZRect (*)(id, SEL, NZRect, id))NZ_MSGSEND_RECT)(
			    sup, sel_registerName("convertRect:fromCoordinateSpace:"), s, cs);
			NZRect sup_bounds = ((NZRect (*)(id, SEL))NZ_MSGSEND_RECT)(sup, sel_registerName("bounds"));
			if (nz_should_follow_idle_pill(sz, p, sup_bounds.size.width)) {
				NZRect cur_f = ((NZRect (*)(id, SEL))NZ_MSGSEND_RECT)(g_pill_view, sel_registerName("frame"));
				if (!nz_rect_equal(cur_f, p)) {
					((void (*)(id, SEL, NZRect))objc_msgSend)(g_pill_view, sel_registerName("setFrame:"), p);
					id pl = ((id (*)(id, SEL))objc_msgSend)(g_pill_view, sel_registerName("layer"));
					((void (*)(id, SEL, NZFloat))objc_msgSend)(pl, sel_registerName("setCornerRadius:"), p.size.height * 0.5);
					if (follow_count < 6) {
						follow_count++;
						nz_say("pill follows idle aperture: %.1f,%.1f %.1fx%.1f",
						    p.origin.x, p.origin.y, p.size.width, p.size.height);
					}
				}
			}
		}
	}

	if (sz.width <= 0.0 || sz.height <= 0.0) {
		return;
	}
	id bg = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("backgroundColor"));
	if (bg == nil) {
		((void (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("setBackgroundColor:"), nz_island_color());
	}
	id layer = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("layer"));
	if (layer != nil) {
		if ([layer respondsToSelector:sel_registerName("setCornerCurve:")]) {
			((void (*)(id, SEL, id))objc_msgSend)(layer, sel_registerName("setCornerCurve:"), @"continuous");
		}
		NZFloat r = (sz.width < sz.height ? sz.width : sz.height) * 0.5;
		((void (*)(id, SEL, NZFloat))objc_msgSend)(layer, sel_registerName("setCornerRadius:"), r);
		((void (*)(id, SEL, BOOL))objc_msgSend)(layer, sel_registerName("setMasksToBounds:"), NO);
	}
}

/* ---- padlock .ca fallback (@3x prioritized for iPhone14,4) + first-lock-screen state replay ------------------------ */

static IMP orig_lock_name, orig_lock_update, orig_lock_state, orig_lock_move;
static __strong NSString *g_lock_asked = nil;
static __strong NSString *g_lock_used = nil;
static char g_lock_state_key;
static char g_lock_again_key;

static NSString *
nz_select_padlock_name(NSString *asked, BOOL (^exists_fn)(NSString *name))
{
	static const char *const kFallbacks[] = {
		"lock@3x-d73",
		"lock@3x-812h",
		"lock@3x-896h",
		"lock@2x-d73",
		"lock@2x-896h",
		"lock@2x-812h",
	};
	if (asked == nil || exists_fn(asked)) {
		return asked;
	}
	for (size_t i = 0; i < sizeof(kFallbacks) / sizeof(kFallbacks[0]); i++) {
		NSString *cand = @(kFallbacks[i]);
		if (exists_fn(cand)) {
			return cand;
		}
	}
	return asked;
}

static id
nz_lock_name(id self, SEL cmd)
{
	NSString *asked = ((id (*)(id, SEL))orig_lock_name)(self, cmd);
	NSBundle *bundle = [NSBundle bundleForClass:[self class]];
	g_lock_asked = asked;
	g_lock_used = nz_select_padlock_name(asked, ^BOOL(NSString *name) {
		return [bundle URLForResource:name withExtension:@"ca"] != nil;
	});
	return g_lock_used;
}

static unsigned
nz_hide_lock_shadow_layers(id layer)
{
	if (layer == nil) {
		return 0;
	}
	unsigned n = 1;
	NSString *lname = ((NSString *(*)(id, SEL))objc_msgSend)(layer, sel_registerName("name"));
	if (lname != nil && [lname isEqualToString:@"shadow"]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(layer, sel_registerName("setHidden:"), YES);
	}
	NSArray *subs = ((NSArray *(*)(id, SEL))objc_msgSend)(layer, sel_registerName("sublayers"));
	for (id sub in subs) {
		n += nz_hide_lock_shadow_layers(sub);
	}
	return n;
}

static id
nz_lock_package_view(id self)
{
	Class cls = objc_getClass("SBUIProudLockIconContentView");
	Ivar ivar = cls != Nil ? class_getInstanceVariable(cls, "_lockView") : NULL;
	return ivar != NULL ? object_getIvar(self, ivar) : nil;
}

static void
nz_lock_update(id self, SEL cmd)
{
	static int told = 0;
	BOOL first = nz_lock_package_view(self) == nil;
	((void (*)(id, SEL))orig_lock_update)(self, cmd);
	id pkg = nz_lock_package_view(self);
	if (!first || pkg == nil) {
		return;
	}
	id layer = ((id (*)(id, SEL))objc_msgSend)(pkg, sel_registerName("layer"));
	unsigned layers = nz_hide_lock_shadow_layers(layer);
	if (told < 4) {
		told++;
		nz_say("padlock: asked=%s used=%s layers=%u",
		    g_lock_asked ? g_lock_asked.UTF8String : "nil",
		    g_lock_used ? g_lock_used.UTF8String : "nil", layers);
	}
}

static BOOL
nz_lock_state(id self, SEL cmd, long long state, BOOL animated, double speed, id completion)
{
	BOOL changed = ((BOOL (*)(id, SEL, long long, BOOL, double, id))orig_lock_state)(
	    self, cmd, state, animated, speed, completion);
	objc_setAssociatedObject(self, &g_lock_state_key, @(state), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	return changed;
}

static void
nz_lock_move(id self, SEL cmd)
{
	((void (*)(id, SEL))orig_lock_move)(self, cmd);
	id win = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("window"));
	if (win == nil || !nz_in_island_window(self) || objc_getAssociatedObject(self, &g_lock_again_key) != nil) {
		return;
	}
	NSNumber *sn = objc_getAssociatedObject(self, &g_lock_state_key);
	long long state = sn != nil ? sn.longLongValue : 0;
	if (state <= 0) {
		return;
	}
	objc_setAssociatedObject(self, &g_lock_again_key, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	__weak id weak_view = self;
	dispatch_async(dispatch_get_main_queue(), ^{
		id view = weak_view;
		if (view == nil) {
			return;
		}
		id w = ((id (*)(id, SEL))objc_msgSend)(view, sel_registerName("window"));
		if (w == nil) {
			return;
		}
		NSNumber *cur_n = objc_getAssociatedObject(view, &g_lock_state_key);
		long long now = cur_n != nil ? cur_n.longLongValue : 0;
		if (now <= 0) {
			return;
		}
		SEL set_sel = sel_registerName("setState:animated:transitionSpeed:completion:");
		((BOOL (*)(id, SEL, long long, BOOL, double, id))orig_lock_state)(view, set_sel, 0, NO, 1.0, nil);
		((BOOL (*)(id, SEL, long long, BOOL, double, id))objc_msgSend)(view, set_sel, now, NO, 1.0, nil);
		nz_say("padlock: replayed state %lld inside island", now);
	});
}

/* ---- idle black pill window (NezhaIslandPillWindow : SBSecureWindow) ----------------------------------------------- */

static BOOL
nz_pill_no(__unused id self, __unused SEL cmd)
{
	return NO;
}

static IMP orig_set_autorotates;

static void
nz_pill_set_autorotates(id self, SEL cmd, __unused BOOL autorotates)
{
	((void (*)(id, SEL, BOOL))orig_set_autorotates)(self, cmd, NO);
}

static id
nz_pill_hit_test(__unused id self, __unused SEL cmd, __unused NZPoint pt, __unused id ev)
{
	return nil;
}

static Class
nz_pill_window_class(void)
{
	static Class cls = Nil;
	Class base = objc_getClass("SBSecureWindow");
	if (cls != Nil || base == Nil) {
		return cls;
	}
	Class existing = objc_getClass("NezhaIslandPillWindow");
	if (existing != Nil) {
		return cls = existing;
	}
	cls = objc_allocateClassPair(base, "NezhaIslandPillWindow", 0);
	if (cls == Nil) {
		return Nil;
	}
	class_addMethod(cls, sel_registerName("shouldAutorotate"), (IMP)nz_pill_no, "B@:");
	Method m = class_getInstanceMethod(base, sel_registerName("setAutorotates:"));
	if (m != NULL) {
		orig_set_autorotates = method_getImplementation(m);
		class_addMethod(cls, sel_registerName("setAutorotates:"), (IMP)nz_pill_set_autorotates, method_getTypeEncoding(m));
	}
	m = class_getInstanceMethod(base, sel_registerName("hitTest:withEvent:"));
	if (m != NULL) {
		class_addMethod(cls, sel_registerName("hitTest:withEvent:"), (IMP)nz_pill_hit_test, method_getTypeEncoding(m));
	}
	objc_registerClassPair(cls);
	return cls;
}

static void
nz_make_pill(id app)
{
	if (g_pill_hidden || g_pill_window != nil) {
		return;
	}
	Class cls = nz_pill_window_class();
	Class scene_cls = objc_getClass("UIWindowScene");
	Class vc_cls = objc_getClass("UIViewController");
	Class view_cls = objc_getClass("UIView");
	if (cls == Nil || scene_cls == Nil || vc_cls == Nil || view_cls == Nil) {
		nz_say("pill: missing runtime class (cls=%d scene=%d vc=%d view=%d)",
		    cls != Nil, scene_cls != Nil, vc_cls != Nil, view_cls != Nil);
		return;
	}
	id scene = nil;
	NSSet *scenes = ((NSSet *(*)(id, SEL))objc_msgSend)(app, sel_registerName("connectedScenes"));
	for (id s in scenes) {
		if ([s isKindOfClass:scene_cls]) {
			scene = s;
		}
	}
	if (scene == nil) {
		nz_say("pill: no UIWindowScene connected");
		return;
	}
	id raw_win = ((id (*)(id, SEL))objc_msgSend)(cls, sel_registerName("alloc"));
	g_pill_window = ((id (*)(id, SEL, id, id, id))objc_msgSend)(
	    raw_win, sel_registerName("initWithWindowScene:role:debugName:"), scene, nil, @"NezhaIslandPillWindow");
	if (g_pill_window == nil) {
		nz_say("pill: window init returned nil");
		return;
	}
	id vc = ((id (*)(id, SEL))objc_msgSend)(vc_cls, sel_registerName("new"));
	id vc_view = ((id (*)(id, SEL))objc_msgSend)(vc, sel_registerName("view"));
	((void (*)(id, SEL, id))objc_msgSend)(vc_view, sel_registerName("setBackgroundColor:"), nz_clear_color());
	((void (*)(id, SEL, BOOL))objc_msgSend)(vc_view, sel_registerName("setUserInteractionEnabled:"), NO);

	((void (*)(id, SEL, id))objc_msgSend)(g_pill_window, sel_registerName("setRootViewController:"), vc);
	((void (*)(id, SEL, id))objc_msgSend)(g_pill_window, sel_registerName("setBackgroundColor:"), nil);
	((void (*)(id, SEL, BOOL))objc_msgSend)(g_pill_window, sel_registerName("setUserInteractionEnabled:"), NO);
	/* UIWindowLevelStatusBar (1000.0) + 9 = 1009.0; raised to islandLevel - 1 in nz_window_layout */
	((void (*)(id, SEL, NZFloat))objc_msgSend)(g_pill_window, sel_registerName("setWindowLevel:"), 1009.0);

	NZRect wb = ((NZRect (*)(id, SEL))NZ_MSGSEND_RECT)(g_pill_window, sel_registerName("bounds"));
	NZRect pf = { { (wb.size.width - g_pill_width) * 0.5, g_pill_y }, { g_pill_width, g_pill_height } };
	id raw_pill = ((id (*)(id, SEL))objc_msgSend)(view_cls, sel_registerName("alloc"));
	id pill = ((id (*)(id, SEL, NZRect))objc_msgSend)(raw_pill, sel_registerName("initWithFrame:"), pf);
	((void (*)(id, SEL, id))objc_msgSend)(pill, sel_registerName("setBackgroundColor:"), nz_island_color());
	id pl = ((id (*)(id, SEL))objc_msgSend)(pill, sel_registerName("layer"));
	if ([pl respondsToSelector:sel_registerName("setCornerCurve:")]) {
		((void (*)(id, SEL, id))objc_msgSend)(pl, sel_registerName("setCornerCurve:"), @"continuous");
	}
	((void (*)(id, SEL, NZFloat))objc_msgSend)(pl, sel_registerName("setCornerRadius:"), g_pill_height * 0.5);
	((void (*)(id, SEL, BOOL))objc_msgSend)(pill, sel_registerName("setUserInteractionEnabled:"), NO);
	((void (*)(id, SEL, id))objc_msgSend)(vc_view, sel_registerName("addSubview:"), pill);
	g_pill_view = pill;

	nz_leave_out_of_captures(g_pill_window, "pill-window");
	BOOL init_hidden = nz_should_hide_pill_for_bounds(wb.size, g_hide_in_landscape, g_pill_hidden) ? YES : NO;
	((void (*)(id, SEL, BOOL))objc_msgSend)(g_pill_window, sel_registerName("setHidden:"), init_hidden);
	nz_say("pill created: %.1fx%.1f at y=%.1f (screen %.0fx%.0f hidden=%d)",
	    g_pill_width, g_pill_height, g_pill_y, wb.size.width, wb.size.height, init_hidden ? 1 : 0);
}

static IMP orig_did_finish;

static void
nz_did_finish(id self, SEL cmd, id application)
{
	((void (*)(id, SEL, id))orig_did_finish)(self, cmd, application);
	nz_make_pill(self);
}

/* ---- constructor (excluded when compiled into host test binary) ---------------------------------------------------- */

#ifndef NEZHA_ISLAND_HOST_TEST
static bool
nz_island_enabled_this_boot(void)
{
	char args[1024] = "";
	size_t sz = sizeof(args) - 1;
	if (sysctlbyname("kern.bootargs", args, &sz, NULL, 0) != 0) {
		return true;
	}
	args[sz] = '\0';
	return nz_bootargs_allow_island(args);
}

__attribute__((constructor))
static void
nezha_island_init(void)
{
	if (!nz_is_springboard_progname(getprogname())) {
		return;
	}
	if (!nz_island_enabled_this_boot()) {
		nz_say("disabled by boot-arg");
		return;
	}
	nz_load_settings();

	struct {
		const char *cls;
		const char *sel;
		IMP mine;
		IMP *orig;
	} hooks[] = {
		{ "SBSystemApertureWindow", "windowLevel", (IMP)nz_window_level, &orig_window_level },
		{ "SBSystemApertureWindow", "layoutSubviews", (IMP)nz_window_layout, &orig_window_layout },
		{ "_SBSystemApertureMagiciansCurtainView", "didMoveToWindow", (IMP)nz_curtain_move, &orig_curtain_move },
		{ "_SBGainMapView", "didMoveToWindow", (IMP)nz_gain_move, &orig_gain_move },
		{ "_SBGainMapView", "layoutSubviews", (IMP)nz_gain_layout, &orig_gain_layout },
		{ "_SBSystemApertureContainerViewContentView", "layoutSubviews", (IMP)nz_content_layout, &orig_content_layout },
		{ "SBFTouchPassThroughView", "layoutSubviews", (IMP)nz_pass_layout, &orig_pass_layout },
		{ "SBSystemApertureContainerView", "layoutSubviews", (IMP)nz_container_layout, &orig_container_layout },
		{ "SBUIProudLockIconContentView", "_fileNameForCurrentDevice", (IMP)nz_lock_name, &orig_lock_name },
		{ "SBUIProudLockIconContentView", "_updateContentViews", (IMP)nz_lock_update, &orig_lock_update },
		{ "SBUIProudLockIconContentView", "setState:animated:transitionSpeed:completion:", (IMP)nz_lock_state, &orig_lock_state },
		{ "SBUIProudLockIconContentView", "didMoveToWindow", (IMP)nz_lock_move, &orig_lock_move },
		{ "SpringBoard", "applicationDidFinishLaunching:", (IMP)nz_did_finish, &orig_did_finish },
	};
	unsigned installed = 0;
	unsigned total = (unsigned)(sizeof(hooks) / sizeof(hooks[0]));
	char missing[320] = "";

	for (unsigned i = 0; i < total; i++) {
		if (nz_replace_method(objc_getClass(hooks[i].cls), sel_registerName(hooks[i].sel), hooks[i].mine, hooks[i].orig)) {
			installed++;
		} else {
			strlcat(missing, " ", sizeof(missing));
			strlcat(missing, hooks[i].cls, sizeof(missing));
			strlcat(missing, ".", sizeof(missing));
			strlcat(missing, hooks[i].sel, sizeof(missing));
		}
	}
	nz_say("ready: %u/%u hooks installed%s%s", installed, total,
	    installed < total ? " missing:" : "", missing);
}
#endif
