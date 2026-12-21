/* SPDX-License-Identifier: MIT
 *
 * libNezhaIsland27.dylib (v2 / 002) — iPhone 18 Pro Max Dynamic Island presentation for UniXNU nezha (iOS 27 / 24A446).
 *
 * Dual-role single dylib (zero UIKit/QuartzCore/CoreGraphics link dependency — pure Foundation + ObjC runtime):
 *   1. In nezha-stored (root, unsandboxed, RunAtLoad): runs a detached background thread that idempotently ensures
 *      MobileGestalt's CacheExtra contains DeviceSupportsDynamicIsland ("YlEtTtHlNesRBMal1CqRaA" = true) and
 *      ArtworkTraits["ArtworkDeviceSubType"] = 2868 when hw.machine == "iPhone19,3" and boot-args do not disable
 *      the island. Only when the cache actually changed, sends a single SIGTERM to SpringBoard, chronod, and
 *      mediaremoted so all Live Activity / System Aperture daemons reload the updated MobileGestalt cache.
 *      When nezha-island=0 / island=0 or hw.machine != "iPhone19,3", removes the key cleanly (100% reversible).
 *   2. In SpringBoard: installs the 13 ios-hyper sb_island.m hooks (window level >= 1055, HDR gain-map hiding,
 *      hairline hiding, continuous rounded container, @3x-d73 padlock fallback & state replay, screenshot/recording
 *      exclusion via CALayer disableUpdateMask |= 0x12), PLUS:
 *      - Idle black pill starts HIDDEN and only reveals after a real SBSystemApertureWindow/Container is observed;
 *      - Triple-checked landscape & fullscreen-suppression auto-hide (activeInterfaceOrientation, statusBarOrientation,
 *        window/screen bounds, SBSystemApertureWindow & SBSystemApertureContainerView hidden/alpha state) via both
 *        event hooks and a lightweight 0.25s visibility reconciliation timer.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <os/log.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

#define NZ_MG_CACHE_PATH "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist"
#define NZ_MG_ISLAND_BOOL_KEY @"YlEtTtHlNesRBMal1CqRaA" /* base64(MD5("MGCopyAnswerDeviceSupportsDynamicIsland"))[:22] */
#define NZ_MG_ARTWORK_KEY @"oPeik/9e8lQWMszEjbPzng"     /* base64(MD5("MGCopyAnswerArtworkTraits"))[:22] */
#define NZ_MG_ARTWORK_SUBTYPE @"ArtworkDeviceSubType"
#define NZ_TARGET_SUBTYPE 2868LL
#define NZ_SB_LOG_PATH "/var/mobile/Library/Logs/nezha-island.log"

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

/* ---- logging (os_log + /dev/console for root + /var/mobile/Library/Logs/nezha-island.log for SpringBoard) --------- */

static void
nz_write_fd_line(const char *path, int flags, mode_t mode, const char *line, size_t len)
{
	int fd = open(path, flags, mode);
	if (fd >= 0) {
		ssize_t ignored = write(fd, line, len);
		(void)ignored;
		close(fd);
	}
}

static void
nz_say_tag(const char *tag, const char *fmt, ...)
{
	char line[384];
	int n = snprintf(line, sizeof(line), "%s: ", tag);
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
	nz_write_fd_line("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK, 0, line, (size_t)n);
#ifndef NEZHA_ISLAND_HOST_TEST
	nz_write_fd_line(NZ_SB_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND | O_NONBLOCK, 0644, line, (size_t)n);
#endif
}

#define nz_say(...) nz_say_tag("nezha-island", __VA_ARGS__)
#define nz_mg_say(...) nz_say_tag("nezha-island-mg", __VA_ARGS__)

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

static bool
nz_is_stored_progname(const char *progname)
{
	return progname != NULL && strcmp(progname, "nezha-stored") == 0;
}

static bool
nz_machine_wants_island(const char *machine)
{
	return machine != NULL && strcmp(machine, "iPhone19,3") == 0;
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
nz_orientation_is_landscape(long long orient)
{
	/* UIInterfaceOrientationLandscapeRight = 3, UIInterfaceOrientationLandscapeLeft = 4 */
	return orient == 3 || orient == 4;
}

static bool
nz_compute_pill_hidden(bool aperture_seen,
                       bool pill_hidden_pref,
                       bool hide_in_landscape,
                       bool win_hidden,
                       NZFloat win_alpha,
                       NZSize win_size,
                       NZSize screen_size,
                       long long active_orient,
                       long long status_orient,
                       bool has_container,
                       bool container_hidden,
                       NZFloat container_alpha,
                       NZSize container_size)
{
	if (pill_hidden_pref || !aperture_seen) {
		return true;
	}
	if (win_hidden || win_alpha < 0.05) {
		return true;
	}
	if (hide_in_landscape) {
		if (nz_orientation_is_landscape(active_orient) || nz_orientation_is_landscape(status_orient)) {
			return true;
		}
		if (win_size.height > 0.0 && win_size.width > win_size.height) {
			return true;
		}
		if (screen_size.height > 0.0 && screen_size.width > screen_size.height) {
			return true;
		}
	}
	if (has_container) {
		if (container_hidden || container_alpha < 0.05) {
			return true;
		}
		if (container_size.width <= 1.0 || container_size.height <= 1.0) {
			return true;
		}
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

/* ---- MobileGestalt CacheExtra atomic updater (pure Foundation, host-testable) -------------------------------------- */

typedef enum {
	NZ_MG_UNCHANGED = 0,
	NZ_MG_UPDATED = 1,
	NZ_MG_NOT_READY = 2,
	NZ_MG_ERROR = 3,
} NZMgStatus;

static NZMgStatus
nz_patch_mg_cache_file(const char *cache_path, bool enable_island, long long target_subtype, long long *out_old_subtype)
{
	if (out_old_subtype != NULL) {
		*out_old_subtype = -1;
	}
	if (cache_path == NULL || cache_path[0] == '\0') {
		return NZ_MG_ERROR;
	}
	struct stat st;
	if (stat(cache_path, &st) != 0 || st.st_size <= 0) {
		return NZ_MG_NOT_READY;
	}
	NSString *nsPath = @(cache_path);
	NSData *raw = [NSData dataWithContentsOfFile:nsPath];
	if (raw == nil || raw.length == 0) {
		return NZ_MG_NOT_READY;
	}
	NSError *err = nil;
	id obj = [NSPropertyListSerialization propertyListWithData:raw
	                                                   options:NSPropertyListMutableContainersAndLeaves
	                                                    format:NULL
	                                                     error:&err];
	if (![obj isKindOfClass:[NSMutableDictionary class]]) {
		return NZ_MG_NOT_READY;
	}
	NSMutableDictionary *cache = (NSMutableDictionary *)obj;
	if (cache[@"CacheData"] == nil) {
		return NZ_MG_NOT_READY;
	}
	id extra_obj = cache[@"CacheExtra"];
	NSMutableDictionary *extra = nil;
	if ([extra_obj isKindOfClass:[NSMutableDictionary class]]) {
		extra = (NSMutableDictionary *)extra_obj;
	} else if ([extra_obj isKindOfClass:[NSDictionary class]]) {
		extra = [(NSDictionary *)extra_obj mutableCopy];
		cache[@"CacheExtra"] = extra;
	} else {
		extra = [NSMutableDictionary dictionary];
		cache[@"CacheExtra"] = extra;
	}

	bool changed = false;
	id art_obj = extra[NZ_MG_ARTWORK_KEY];
	NSMutableDictionary *art = nil;
	if ([art_obj isKindOfClass:[NSMutableDictionary class]]) {
		art = (NSMutableDictionary *)art_obj;
	} else if ([art_obj isKindOfClass:[NSDictionary class]]) {
		art = [(NSDictionary *)art_obj mutableCopy];
		extra[NZ_MG_ARTWORK_KEY] = art;
	}
	if (art != nil) {
		id sub_val = art[NZ_MG_ARTWORK_SUBTYPE];
		if ([sub_val respondsToSelector:@selector(longLongValue)] && out_old_subtype != NULL) {
			*out_old_subtype = [sub_val longLongValue];
		}
		if (enable_island && target_subtype > 0) {
			long long cur_sub = [sub_val respondsToSelector:@selector(longLongValue)] ? [sub_val longLongValue] : -1;
			if (cur_sub != target_subtype) {
				art[NZ_MG_ARTWORK_SUBTYPE] = @(target_subtype);
				changed = true;
			}
		}
	}

	id cur_bool = extra[NZ_MG_ISLAND_BOOL_KEY];
	if (enable_island) {
		if (!(cur_bool != nil && [cur_bool isKindOfClass:[NSNumber class]] && [cur_bool boolValue] &&
		      CFGetTypeID((__bridge CFTypeRef)cur_bool) == CFBooleanGetTypeID())) {
			extra[NZ_MG_ISLAND_BOOL_KEY] = @YES;
			changed = true;
		}
	} else {
		if (cur_bool != nil) {
			[extra removeObjectForKey:NZ_MG_ISLAND_BOOL_KEY];
			changed = true;
		}
	}

	if (!changed) {
		return NZ_MG_UNCHANGED;
	}

	NSData *out_data = [NSPropertyListSerialization dataWithPropertyList:cache
	                                                              format:NSPropertyListBinaryFormat_v1_0
	                                                             options:0
	                                                               error:&err];
	if (out_data == nil || out_data.length == 0) {
		return NZ_MG_ERROR;
	}

	char tmp_path[512];
	int pn = snprintf(tmp_path, sizeof(tmp_path), "%s.nz_island.%d", cache_path, (int)getpid());
	if (pn <= 0 || (size_t)pn >= sizeof(tmp_path)) {
		return NZ_MG_ERROR;
	}
	int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 07777);
	if (fd < 0) {
		return NZ_MG_ERROR;
	}
	const uint8_t *bytes = (const uint8_t *)out_data.bytes;
	size_t left = out_data.length;
	while (left > 0) {
		ssize_t w = write(fd, bytes, left);
		if (w <= 0) {
			close(fd);
			unlink(tmp_path);
			return NZ_MG_ERROR;
		}
		bytes += w;
		left -= (size_t)w;
	}
	(void)fsync(fd);
	if (close(fd) != 0) {
		unlink(tmp_path);
		return NZ_MG_ERROR;
	}
	(void)chown(tmp_path, st.st_uid, st.st_gid);
	(void)chmod(tmp_path, st.st_mode & 07777);
	if (rename(tmp_path, cache_path) != 0) {
		unlink(tmp_path);
		return NZ_MG_ERROR;
	}
	return NZ_MG_UPDATED;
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
static __weak id g_aperture_window = nil;
static __weak id g_aperture_container = nil;
static BOOL g_aperture_seen = NO;
static int g_vis_log_count = 0;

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

/* ---- unified pill visibility reconciliation (landscape + fullscreen suppression + real aperture gating) ----------- */

static void
nz_sync_pill_visibility(id island_win_hint)
{
	if (g_pill_window == nil) {
		return;
	}
	id win = island_win_hint != nil ? island_win_hint : g_aperture_window;
	BOOL win_hidden = NO;
	NZFloat win_alpha = 1.0;
	NZSize win_size = { 0.0, 0.0 };
	if (win != nil) {
		win_hidden = ((BOOL (*)(id, SEL))objc_msgSend)(win, sel_registerName("isHidden"));
		win_alpha = ((NZFloat (*)(id, SEL))objc_msgSend)(win, sel_registerName("alpha"));
		NZRect wb = ((NZRect (*)(id, SEL))NZ_MSGSEND_RECT)(win, sel_registerName("bounds"));
		win_size = wb.size;
		NZFloat my_lvl = ((NZFloat (*)(id, SEL))objc_msgSend)(win, sel_registerName("windowLevel"));
		NZFloat p_lvl = ((NZFloat (*)(id, SEL))objc_msgSend)(g_pill_window, sel_registerName("windowLevel"));
		if (p_lvl != my_lvl - 1.0) {
			((void (*)(id, SEL, NZFloat))objc_msgSend)(
			    g_pill_window, sel_registerName("setWindowLevel:"), my_lvl - 1.0);
		}
	}

	NZSize screen_size = { 0.0, 0.0 };
	Class scr_cls = objc_getClass("UIScreen");
	if (scr_cls != Nil) {
		id mscr = ((id (*)(id, SEL))objc_msgSend)(scr_cls, sel_registerName("mainScreen"));
		if (mscr != nil) {
			NZRect sb = ((NZRect (*)(id, SEL))NZ_MSGSEND_RECT)(mscr, sel_registerName("bounds"));
			screen_size = sb.size;
		}
	}

	long long active_orient = 0;
	long long status_orient = 0;
	Class app_cls = objc_getClass("UIApplication");
	if (app_cls != Nil) {
		id app = ((id (*)(id, SEL))objc_msgSend)(app_cls, sel_registerName("sharedApplication"));
		if (app != nil) {
			SEL act_sel = sel_registerName("activeInterfaceOrientation");
			if ([app respondsToSelector:act_sel]) {
				active_orient = ((long long (*)(id, SEL))objc_msgSend)(app, act_sel);
			}
			SEL sb_sel = sel_registerName("statusBarOrientation");
			if ([app respondsToSelector:sb_sel]) {
				status_orient = ((long long (*)(id, SEL))objc_msgSend)(app, sb_sel);
			}
		}
	}

	id cont = g_aperture_container;
	bool has_cont = cont != nil;
	BOOL cont_hidden = NO;
	NZFloat cont_alpha = 1.0;
	NZSize cont_size = { 0.0, 0.0 };
	if (cont != nil) {
		cont_hidden = ((BOOL (*)(id, SEL))objc_msgSend)(cont, sel_registerName("isHidden"));
		cont_alpha = ((NZFloat (*)(id, SEL))objc_msgSend)(cont, sel_registerName("alpha"));
		NZRect cb = ((NZRect (*)(id, SEL))NZ_MSGSEND_RECT)(cont, sel_registerName("bounds"));
		cont_size = cb.size;
	}

	BOOL want_hidden = nz_compute_pill_hidden(
	    g_aperture_seen ? true : false,
	    g_pill_hidden ? true : false,
	    g_hide_in_landscape ? true : false,
	    win_hidden ? true : false,
	    win_alpha,
	    win_size,
	    screen_size,
	    active_orient,
	    status_orient,
	    has_cont,
	    cont_hidden ? true : false,
	    cont_alpha,
	    cont_size) ? YES : NO;

	BOOL cur_hidden = ((BOOL (*)(id, SEL))objc_msgSend)(g_pill_window, sel_registerName("isHidden"));
	if (cur_hidden != want_hidden) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(g_pill_window, sel_registerName("setHidden:"), want_hidden);
		if (g_vis_log_count < 32) {
			g_vis_log_count++;
			nz_say("pill visibility -> hidden=%d (seen=%d act=%lld sb=%lld win=%.0fx%.0f h=%d a=%.2f cont=%.0fx%.0f h=%d a=%.2f)",
			    want_hidden ? 1 : 0, g_aperture_seen ? 1 : 0, active_orient, status_orient,
			    win_size.width, win_size.height, win_hidden ? 1 : 0, win_alpha,
			    cont_size.width, cont_size.height, cont_hidden ? 1 : 0, cont_alpha);
		}
	}
}

/* ---- SBSystemApertureWindow hooks ---------------------------------------------------------------------------------- */

static IMP orig_window_level, orig_window_layout, orig_window_set_hidden, orig_window_set_alpha;

static NZFloat
nz_window_level(id self, SEL cmd)
{
	NZFloat level = ((NZFloat (*)(id, SEL))orig_window_level)(self, cmd);
	return nz_clamp_island_window_level(level);
}

static void
nz_window_layout(id self, SEL cmd)
{
	g_aperture_window = self;
	g_aperture_seen = YES;
	NZAffineTransform tr = nz_transform_scale(g_island_scale, g_island_scale);
	((void (*)(id, SEL, NZAffineTransform))objc_msgSend)(self, sel_registerName("setTransform:"), tr);
	((void (*)(id, SEL))orig_window_layout)(self, cmd);
	nz_leave_out_of_captures(self, "island-window");
	nz_sync_pill_visibility(self);

	NZRect frame = ((NZRect (*)(id, SEL))NZ_MSGSEND_RECT)(self, sel_registerName("frame"));
	frame.origin.y = g_island_y / g_island_scale;
	if (g_island_x > 0.0) {
		frame.origin.x = g_island_x / g_island_scale;
	}
	((void (*)(id, SEL, NZRect))objc_msgSend)(self, sel_registerName("setFrame:"), frame);
}

static void
nz_window_set_hidden(id self, SEL cmd, BOOL hidden)
{
	g_aperture_window = self;
	g_aperture_seen = YES;
	((void (*)(id, SEL, BOOL))orig_window_set_hidden)(self, cmd, hidden);
	nz_sync_pill_visibility(self);
}

static void
nz_window_set_alpha(id self, SEL cmd, NZFloat alpha)
{
	g_aperture_window = self;
	g_aperture_seen = YES;
	((void (*)(id, SEL, NZFloat))orig_window_set_alpha)(self, cmd, alpha);
	nz_sync_pill_visibility(self);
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
	g_aperture_container = self;
	NZRect bounds = ((NZRect (*)(id, SEL))NZ_MSGSEND_RECT)(self, sel_registerName("bounds"));
	NZSize sz = bounds.size;

	id win = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("window"));
	if (win != nil) {
		g_aperture_window = win;
		g_aperture_seen = YES;
	}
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

	nz_sync_pill_visibility(win);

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

static dispatch_source_t g_vis_timer = nil;

static void
nz_start_visibility_timer(void)
{
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
		if (timer == nil) {
			return;
		}
		dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC),
		                          250 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC);
		dispatch_source_set_event_handler(timer, ^{
			nz_sync_pill_visibility(nil);
		});
		dispatch_resume(timer);
		g_vis_timer = timer;
	});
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
	/* Start HIDDEN until a real SBSystemApertureWindow/Container is observed! */
	((void (*)(id, SEL, BOOL))objc_msgSend)(g_pill_window, sel_registerName("setHidden:"), YES);
	nz_say("pill created (initially hidden until real aperture seen): %.1fx%.1f at y=%.1f (screen %.0fx%.0f)",
	    g_pill_width, g_pill_height, g_pill_y, wb.size.width, wb.size.height);
	nz_start_visibility_timer();
	nz_sync_pill_visibility(nil);
}

static IMP orig_did_finish, orig_front_display;

static void
nz_did_finish(id self, SEL cmd, id application)
{
	((void (*)(id, SEL, id))orig_did_finish)(self, cmd, application);
	nz_make_pill(self);
}

static void
nz_front_display(id self, SEL cmd, id display)
{
	((void (*)(id, SEL, id))orig_front_display)(self, cmd, display);
	nz_sync_pill_visibility(nil);
}

/* ---- root daemon MobileGestalt enabler (runs in detached thread inside nezha-stored) ------------------------------- */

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

static bool
nz_current_machine_is_18pm(char *out_buf, size_t out_sz)
{
	size_t sz = out_sz - 1;
	out_buf[0] = '\0';
	if (sysctlbyname("hw.machine", out_buf, &sz, NULL, 0) != 0) {
		return false;
	}
	out_buf[sz < out_sz ? sz : out_sz - 1] = '\0';
	return nz_machine_wants_island(out_buf);
}

extern int proc_listallpids(void *buffer, int buffersize);
extern int proc_name(int pid, void *buffer, uint32_t buffersize);

static void
nz_signal_island_daemons(void)
{
	int cap = proc_listallpids(NULL, 0);
	if (cap <= 0) {
		cap = 1024;
	}
	cap += 128;
	pid_t *pids = (pid_t *)calloc((size_t)cap, sizeof(pid_t));
	if (pids == NULL) {
		return;
	}
	int count = proc_listallpids(pids, (int)((size_t)cap * sizeof(pid_t)));
	if (count > cap) {
		count = cap;
	}
	for (int i = 0; i < count; i++) {
		pid_t pid = pids[i];
		if (pid <= 1) {
			continue;
		}
		char comm[64] = "";
		if (proc_name((int)pid, comm, sizeof(comm)) <= 0) {
			continue;
		}
		if (strcmp(comm, "SpringBoard") == 0 ||
		    strcmp(comm, "chronod") == 0 ||
		    strcmp(comm, "mediaremoted") == 0) {
			nz_mg_say("reloading %s[%d] via SIGTERM to pick up DeviceSupportsDynamicIsland", comm, (int)pid);
			(void)kill(pid, SIGTERM);
		}
	}
	free(pids);
}

static void
nz_log_live_mg_answers(void)
{
	void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY);
	if (mg == NULL) {
		nz_mg_say("dlopen libMobileGestalt failed");
		return;
	}
	typedef Boolean (*mg_bool_fn)(CFStringRef);
	typedef CFTypeRef (*mg_copy_fn)(CFStringRef, CFDictionaryRef);
	mg_bool_fn fn_bool = (mg_bool_fn)dlsym(mg, "MGGetBoolAnswer");
	mg_copy_fn fn_copy = (mg_copy_fn)dlsym(mg, "MGCopyAnswer");
	int di = fn_bool ? (fn_bool(CFSTR("DeviceSupportsDynamicIsland")) ? 1 : 0) : -1;
	long long sub = -1;
	char pt[32] = "?";
	if (fn_copy != NULL) {
		CFTypeRef sv = fn_copy(CFSTR("ArtworkDeviceSubType"), NULL);
		if (sv != NULL) {
			if (CFGetTypeID(sv) == CFNumberGetTypeID()) {
				CFNumberGetValue((CFNumberRef)sv, kCFNumberLongLongType, &sub);
			}
			CFRelease(sv);
		}
		CFTypeRef pv = fn_copy(CFSTR("ProductType"), NULL);
		if (pv != NULL) {
			if (CFGetTypeID(pv) == CFStringGetTypeID()) {
				CFStringGetCString((CFStringRef)pv, pt, sizeof(pt), kCFStringEncodingUTF8);
			}
			CFRelease(pv);
		}
	}
	nz_mg_say("live MobileGestalt: DeviceSupportsDynamicIsland=%d ArtworkDeviceSubType=%lld ProductType=%s", di, sub, pt);
}

static void *
nz_stored_mg_worker(void *arg)
{
	(void)arg;
	@autoreleasepool {
		char machine[64] = "";
		bool boot_ok = nz_island_enabled_this_boot();
		bool mach_ok = nz_current_machine_is_18pm(machine, sizeof(machine));
		bool want_enable = boot_ok && mach_ok;
		nz_mg_say("worker start: machine=%s boot_allow=%d want_enable=%d uid=%d",
		    machine, boot_ok ? 1 : 0, want_enable ? 1 : 0, (int)getuid());

		/* Phase 1: wait up to 90s for MobileGestalt cache to exist (and up to 25s for subtype 2868 if enabling) */
		bool applied_once = false;
		int reload_count = 0;
		for (int sec = 0; sec < 90; sec++) {
			long long old_sub = -1;
			NZMgStatus st = nz_patch_mg_cache_file(NZ_MG_CACHE_PATH, want_enable, NZ_TARGET_SUBTYPE, &old_sub);
			if (st == NZ_MG_UPDATED) {
				applied_once = true;
				nz_mg_say("cache UPDATED at t+%ds (enable=%d old_subtype=%lld -> %lld)",
				    sec, want_enable ? 1 : 0, old_sub, NZ_TARGET_SUBTYPE);
				if (want_enable && reload_count < 2) {
					sleep(2);
					nz_signal_island_daemons();
					reload_count++;
				}
				break;
			} else if (st == NZ_MG_UNCHANGED) {
				applied_once = true;
				nz_mg_say("cache ALREADY synced at t+%ds (enable=%d subtype=%lld)",
				    sec, want_enable ? 1 : 0, old_sub);
				break;
			}
			sleep(1);
		}

		/* Phase 2: guard for 36s in case MobileGestaltHelper rebuilds the cache shortly after boot */
		if (applied_once) {
			for (int k = 0; k < 12; k++) {
				sleep(3);
				long long old_sub = -1;
				NZMgStatus st = nz_patch_mg_cache_file(NZ_MG_CACHE_PATH, want_enable, NZ_TARGET_SUBTYPE, &old_sub);
				if (st == NZ_MG_UPDATED) {
					nz_mg_say("cache re-applied after rebuild (pass=%d old_subtype=%lld)", k + 1, old_sub);
					if (want_enable && reload_count < 2) {
						sleep(2);
						nz_signal_island_daemons();
						reload_count++;
					}
				}
			}
		} else {
			nz_mg_say("cache not ready after 90s; giving up cleanly");
		}
		nz_log_live_mg_answers();
	}
	return NULL;
}

__attribute__((constructor))
static void
nz_island_init(void)
{
	const char *prog = getprogname();
	if (nz_is_stored_progname(prog)) {
		pthread_t th;
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
		if (pthread_create(&th, &attr, nz_stored_mg_worker, NULL) != 0) {
			nz_mg_say("failed to spawn worker thread");
		}
		pthread_attr_destroy(&attr);
		return;
	}
	if (!nz_is_springboard_progname(prog)) {
		return;
	}
	@autoreleasepool {
		if (!nz_island_enabled_this_boot()) {
			nz_say("disabled via boot-arg (nezha-island=0 / island=0)");
			return;
		}
		nz_load_settings();
		int installed = 0;

		Class win_cls = objc_getClass("SBSystemApertureWindow");
		installed += nz_replace_method(win_cls, sel_registerName("windowLevel"), (IMP)nz_window_level, &orig_window_level);
		installed += nz_replace_method(win_cls, sel_registerName("layoutSubviews"), (IMP)nz_window_layout, &orig_window_layout);
		installed += nz_replace_method(win_cls, sel_registerName("setHidden:"), (IMP)nz_window_set_hidden, &orig_window_set_hidden);
		installed += nz_replace_method(win_cls, sel_registerName("setAlpha:"), (IMP)nz_window_set_alpha, &orig_window_set_alpha);

		installed += nz_replace_method(objc_getClass("SBSystemApertureCurtainView"),
		    sel_registerName("didMoveToWindow"), (IMP)nz_curtain_move, &orig_curtain_move);

		Class gain_cls = objc_getClass("SBSystemApertureGainMapBackedRenderingView");
		installed += nz_replace_method(gain_cls, sel_registerName("didMoveToWindow"), (IMP)nz_gain_move, &orig_gain_move);
		installed += nz_replace_method(gain_cls, sel_registerName("layoutSubviews"), (IMP)nz_gain_layout, &orig_gain_layout);

		installed += nz_replace_method(objc_getClass("SBSystemApertureContentView"),
		    sel_registerName("layoutSubviews"), (IMP)nz_content_layout, &orig_content_layout);
		installed += nz_replace_method(objc_getClass("SBSystemApertureContainerView"),
		    sel_registerName("layoutSubviews"), (IMP)nz_container_layout, &orig_container_layout);
		installed += nz_replace_method(objc_getClass("SBFTouchPassThroughView"),
		    sel_registerName("layoutSubviews"), (IMP)nz_pass_layout, &orig_pass_layout);

		Class lock_cls = objc_getClass("SBUIProudLockIconContentView");
		installed += nz_replace_method(lock_cls, sel_registerName("_fileNameForCurrentDevice"), (IMP)nz_lock_name, &orig_lock_name);
		installed += nz_replace_method(lock_cls, sel_registerName("_updateLockView"), (IMP)nz_lock_update, &orig_lock_update);
		installed += nz_replace_method(lock_cls, sel_registerName("setState:animated:transitionSpeed:completion:"),
		    (IMP)nz_lock_state, &orig_lock_state);
		installed += nz_replace_method(lock_cls, sel_registerName("didMoveToWindow"), (IMP)nz_lock_move, &orig_lock_move);

		Class sb_cls = objc_getClass("SpringBoard");
		installed += nz_replace_method(sb_cls, sel_registerName("applicationDidFinishLaunching:"),
		    (IMP)nz_did_finish, &orig_did_finish);
		installed += nz_replace_method(sb_cls, sel_registerName("frontDisplayDidChange:"),
		    (IMP)nz_front_display, &orig_front_display);

		nz_say("v2 loaded in SpringBoard: installed=%d hooks (hide_in_landscape=%d captures=%d)",
		    installed, g_hide_in_landscape ? 1 : 0, g_in_captures ? 1 : 0);
	}
}
#endif
