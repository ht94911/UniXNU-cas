/*
 * The flashlight's Control Center button and lock-screen button on popsicle, built into SpringBoard (libhakios-sb.dylib;
 * 2026-11-24: was the tweak Enable Flashlight 1.3, com.ioshyper.flashlight, checked by the user on the phone -- "the flashlight
 * button works now" -- and moved into the system at the user's wish). The kernel's light (torch=3, drivers/board/torch.c)
 * is reached through AVFlashlight, as /hakios/bin/torch_test reaches it; SpringBoard's own way to it did not work here:
 *
 *  - SBUIFlashlightController (SpringBoardUI) makes its AVFlashlight asynchronously and only works once
 *    _main_configureWithFlashlight: has handed it one; SpringBoard never got that far (cameracaptured not ready when it
 *    asked). Some seconds after SpringBoard starts, an AVFlashlight is made here (on a background queue) and given to the
 *    controller if it has none; it is kept as ours either way.
 *  - On iOS 27 Control Center's flashlight is a slider module and the lock screen's a quick action; both decide on/off from
 *    -[SBUIFlashlightController level], which here never read 0, so every tap meant "off". ONE truth here, `lit`: level
 *    reads 0 while off; setLevel: / turnFlashlightOn/OffForReason: switch the light through our AVFlashlight (power on +
 *    level 1, or level 0 + power off) and then let Apple's code update the module and the island; a _turnPowerOff while
 *    lit is a stray one and is swallowed; the controller is always available.
 *  - The older button module (CCUIFlashlightModuleViewController, FlashlightModule.bundle, loaded when Control Center first
 *    needs it: looked for every 2 s): its tap drives the AVFlashlight the same way, and it is always told "available" (the
 *    button came grey on some boots).
 *
 * Only where the kernel has a light: boot-arg torch=3. Methods replaced through the Objective-C runtime (no ElleKit). Lines
 * on /dev/console: "flashlight: ...".
 */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static void
fl_say(const char *format, ...)
{
	static int said;
	char line[400];
	int n = snprintf(line, sizeof(line), "flashlight: ");
	va_list ap;

	if (said++ > 80) {
		return;
	}
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	(void)write(STDERR_FILENO, line, (size_t)n);
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

#define MSG(ret, ...)   ((ret (*)(__VA_ARGS__))objc_msgSend)

/* A method of `cls` itself replaced (added first if it was only inherited); the one that was there in *orig. */
static bool
fl_replace(Class cls, const char *name, IMP mine, IMP *orig)
{
	SEL sel = sel_registerName(name);
	Method m = cls != Nil ? class_getInstanceMethod(cls, sel) : NULL;

	if (m == NULL) {
		return false;
	}
	*orig = method_getImplementation(m);
	if (!class_addMethod(cls, sel, mine, method_getTypeEncoding(m))) {
		method_setImplementation(class_getInstanceMethod(cls, sel), mine);
	}
	return true;
}

static BOOL my_available(id self, SEL cmd);
static id own_flashlight;               /* the AVFlashlight made here (kept: retained by hand) */
static bool lit;

static id
controller_flashlight(id controller)
{
	Ivar ivar = class_getInstanceVariable(object_getClass(controller), "_flashlight");

	return ivar != NULL ? object_getIvar(controller, ivar) : nil;
}

static id
shared_controller(void)
{
	Class cls = objc_getClass("SBUIFlashlightController");

	return cls != Nil ? MSG(id, Class, SEL)(cls, sel_registerName("sharedInstance")) : nil;
}

static unsigned long long lit_level = 4;

static bool
direct_torch_write(uint32_t permille)
{
	if (permille > 1000u) permille = 1000u;
	int fd = open("/dev/nezha-torch", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) return false;
	ssize_t w = write(fd, &permille, sizeof(permille));
	close(fd);
	return w == (ssize_t)sizeof(permille);
}

/* the light on (power + level) or off (level 0 + power off) through AVFlashlight, with direct /dev/nezha-torch fallback */
static void
av_power_lvl(id av, bool on, unsigned long long lvl)
{
	id error = nil;

	if (on) {
		float f = (lvl >= 1 && lvl <= 4) ? ((float)lvl / 4.0f) : 1.0f;
		uint32_t pm = (uint32_t)(f * 1000.0f + 0.5f);
		if (pm < 150u) pm = 150u;
		BOOL p = NO, l = NO;
		if (av != nil) {
			p = MSG(BOOL, id, SEL, id *)(av, sel_registerName("turnPowerOnWithError:"), &error);
			l = MSG(BOOL, id, SEL, float, id *)(av, sel_registerName("setFlashlightLevel:withError:"), f, &error);
		}
		bool fb = false;
		if (!p || !l) {
			fb = direct_torch_write(pm);
		}
		fl_say("on lvl=%llu pm=%u (av=%p power=%d level=%d direct=%d)", lvl, pm, av, p, l, (int)fb);
	} else {
		BOOL l = NO;
		if (av != nil) {
			l = MSG(BOOL, id, SEL, float, id *)(av, sel_registerName("setFlashlightLevel:withError:"), 0.0f, &error);
			MSG(void, id, SEL)(av, sel_registerName("turnPowerOff"));
		}
		bool fb = false;
		if (!av || !l) {
			fb = direct_torch_write(0u);
		}
		fl_say("off (av=%p level=%d direct=%d)", av, l, (int)fb);
	}
}

static void
av_power(id av, bool on)
{
	av_power_lvl(av, on, lit_level);
}

static void
give_controller_a_flashlight(void)
{
	id controller = shared_controller();

	if (controller == nil) {
		fl_say("no SBUIFlashlightController");
		return;
	}
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		Class av;
		id light;

		dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_LAZY);
		av = objc_getClass("AVFlashlight");
		if (av != Nil) {
			Class meta = object_getClass((id)av);
			SEL has_sel = sel_registerName("hasFlashlight");
			Method hm = class_getClassMethod(av, has_sel);
			if (hm != NULL) {
				method_setImplementation(hm, (IMP)my_available);
			} else if (meta != Nil) {
				class_addMethod(meta, has_sel, (IMP)my_available, "B@:");
			}
		}
		light = av != Nil ? MSG(id, id, SEL)(MSG(id, Class, SEL)(av, sel_registerName("alloc")), sel_registerName("init")) : nil;
		if (light == nil) {
			fl_say("no AVFlashlight could be made");
			return;
		}
		fl_say("AVFlashlight made: available %d", MSG(BOOL, id, SEL)(light, sel_registerName("isAvailable")));
		dispatch_async(dispatch_get_main_queue(), ^{
			own_flashlight = light;     /* (alloc/init: ours to keep, never released) */
			if (controller_flashlight(controller) == nil &&
			    class_respondsToSelector(object_getClass(controller), sel_registerName("_main_configureWithFlashlight:"))) {
				MSG(void, id, SEL, id)(controller, sel_registerName("_main_configureWithFlashlight:"), light);
				fl_say("the controller given our AVFlashlight: its flashlight now %p", controller_flashlight(controller));
			}
		});
	});
}

/* ---- SBUIFlashlightController ------------------------------------------------------------------------------------- */

static IMP orig_level, orig_set_level, orig_on_for, orig_off_for, orig_off_power;

static unsigned long long
my_level(id self, SEL cmd)
{
	unsigned long long v = ((unsigned long long (*)(id, SEL))orig_level)(self, cmd);

	return !lit ? 0 : v != 0 ? v : 1;
}

static void
my_set_level(id self, SEL cmd, unsigned long long level)
{
	fl_say("setLevel %llu (was %s)", level, lit ? "on" : "off");
	lit = level != 0;
	if (lit) lit_level = (level <= 4) ? level : 4;
	av_power_lvl(own_flashlight, lit, lit_level);
	((void (*)(id, SEL, unsigned long long))orig_set_level)(self, cmd, level);
}

static void
my_on_for(id self, SEL cmd, id reason)
{
	lit = true;
	av_power(own_flashlight, true);
	((void (*)(id, SEL, id))orig_on_for)(self, cmd, reason);
}

static void
my_off_for(id self, SEL cmd, id reason)
{
	lit = false;
	av_power(own_flashlight, false);
	((void (*)(id, SEL, id))orig_off_for)(self, cmd, reason);
}

static BOOL
my_available(__unused id self, __unused SEL cmd)
{
	return YES;
}

static void
my_off_power(id self, SEL cmd)
{
	if (lit) {
		return;         /* a stray one while the light is on: swallowed */
	}
	((void (*)(id, SEL))orig_off_power)(self, cmd);
}

/* ---- Control Center's button module (when it is loaded) -------------------------------------------------------- */

static IMP orig_tapped, orig_availability, orig_will_appear;

static void
my_tapped(id self, SEL cmd, id button, id event)
{
	id controller = shared_controller();
	id av = controller != nil && controller_flashlight(controller) != nil ? controller_flashlight(controller) : own_flashlight;

	if (av == nil) {
		((void (*)(id, SEL, id, id))orig_tapped)(self, cmd, button, event);
		return;
	}
	lit = !lit;
	av_power(av, lit);
}

static void
my_availability(id self, SEL cmd, __unused BOOL available)
{
	((void (*)(id, SEL, BOOL))orig_availability)(self, cmd, YES);
}

static void
my_will_appear(id self, SEL cmd, BOOL animated)
{
	((void (*)(id, SEL, BOOL))orig_will_appear)(self, cmd, animated);
	if (orig_availability != NULL) {
		((void (*)(id, SEL, BOOL))orig_availability)(self, sel_registerName("flashlightAvailabilityDidChange:"), YES);
	}
}

static void
hook_module_when_loaded(int tries)
{
	Class c = objc_getClass("CCUIFlashlightModuleViewController");

	if (c != Nil && fl_replace(c, "buttonTapped:forEvent:", (IMP)my_tapped, &orig_tapped)) {
		fl_replace(c, "flashlightAvailabilityDidChange:", (IMP)my_availability, &orig_availability);
		fl_replace(c, "viewWillAppear:", (IMP)my_will_appear, &orig_will_appear);
		fl_say("Control Center's flashlight button module taken in hand");
		return;
	}
	if (tries < 600) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			hook_module_when_loaded(tries + 1);
		});
	}
}

static bool
torch_on_this_boot(void)
{
	return access("/dev/nezha-torch", F_OK) == 0;
}

static void
take_controller(int tries)
{
	Class c = objc_getClass("SBUIFlashlightController");

	if (c == Nil) {
		if (tries < 30) {
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
				take_controller(tries + 1);
			});
		} else {
			fl_say("no SBUIFlashlightController class: Control Center's flashlight left as it is");
		}
		return;
	}
	fl_replace(c, "level", (IMP)my_level, &orig_level);
	fl_replace(c, "setLevel:", (IMP)my_set_level, &orig_set_level);
	fl_replace(c, "turnFlashlightOnForReason:", (IMP)my_on_for, &orig_on_for);
	fl_replace(c, "turnFlashlightOffForReason:", (IMP)my_off_for, &orig_off_for);
	fl_replace(c, "_turnPowerOff", (IMP)my_off_power, &orig_off_power);
	{
		IMP unused;

		fl_replace(c, "isAvailable", (IMP)my_available, &unused);
	}
	/* (the tweak waited 8 s after applicationDidFinishLaunching:; SpringBoard's main queue runs from about then) */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 12 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		give_controller_a_flashlight();
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 25 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		if (own_flashlight == nil) give_controller_a_flashlight();
	});
	hook_module_when_loaded(0);
	fl_say("built in (libhakios-sb): Control Center's and the lock screen's flashlight through AVFlashlight");
}


#include <CoreFoundation/CoreFoundation.h>
#include <sys/stat.h>

#define NEZHA_MG_CACHE "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist"
#define NEZHA_MG_MARKER "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/.nezha-flash-v3"

/*
 * MobileGestaltHelper runs inside apply-protobox where chown(16) and chmod(15) are DENIED.
 * Creating a temp file + rename broke com.apple.MobileGestalt.plist to 0600 (EACCES for
 * Camera and SpringBoard!). Instead, like ios-hyper init.c mg_cache_fresh(), unlink a
 * broken/stale cache ONCE synchronously BEFORE MobileGestaltHelper's main() runs so Apple's
 * own MobileGestaltHelper rebuilds a clean 0644 plist directly from our patched ADT
 * (/device-tree/product/camera/flash = <uint32 1>, setting camera-flash = YES system-wide).
 */
static void
refresh_mg_cache_if_needed(void)
{
	struct stat st;
	bool need_unlink = false;
	if (stat(NEZHA_MG_CACHE, &st) == 0) {
		if ((st.st_mode & 0044) != 0044) {
			need_unlink = true;
		} else if (access(NEZHA_MG_MARKER, F_OK) != 0) {
			need_unlink = true;
		}
	}
	if (need_unlink) {
		if (unlink(NEZHA_MG_CACHE) == 0) {
			fl_say("mg_refresh: unlinked stale/unreadable MobileGestalt cache so Apple rebuilds from ADT flash=1");
		}
	}
	if (access(NEZHA_MG_MARKER, F_OK) != 0) {
		int mfd = open(NEZHA_MG_MARKER, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
		if (mfd >= 0) {
			(void)write(mfd, "1\n", 2);
			close(mfd);
		}
	}
}

static void
ensure_cc_flashlight_module(void)
{
	Class cls = objc_getClass("CCSModuleSettingsProvider");
	if (!cls || !class_getClassMethod(cls, sel_registerName("sharedProvider"))) return;
	id provider = MSG(id, Class, SEL)(cls, sel_registerName("sharedProvider"));
	if (!provider) return;
	if (!class_respondsToSelector(object_getClass(provider), sel_registerName("orderedUserEnabledModuleIdentifiers")) ||
	    !class_respondsToSelector(object_getClass(provider), sel_registerName("setAndSaveOrderedUserEnabledModuleIdentifiers:"))) {
		return;
	}
	id list = MSG(id, id, SEL)(provider, sel_registerName("orderedUserEnabledModuleIdentifiers"));
	id fl_id = (id)CFSTR("com.apple.control-center.FlashlightModule");
	if (list && !MSG(BOOL, id, SEL, id)(list, sel_registerName("containsObject:"), fl_id)) {
		id changed = MSG(id, id, SEL)(list, sel_registerName("mutableCopy"));
		if (changed) {
			MSG(void, id, SEL, id, unsigned long)(changed, sel_registerName("insertObject:atIndex:"), fl_id, 0);
			MSG(void, id, SEL, id)(provider, sel_registerName("setAndSaveOrderedUserEnabledModuleIdentifiers:"), changed);
			MSG(void, id, SEL)(changed, sel_registerName("release"));
			fl_say("added FlashlightModule to Control Center orderedUserEnabledModuleIdentifiers");
		}
	}
}

__attribute__((constructor))
static void
hakios_sb_flashlight_init(void)
{
	if (!torch_on_this_boot()) {
		return;
	}
	const char *prog = getprogname();
	if (prog && strcmp(prog, "MobileGestaltHelper") == 0) {
		refresh_mg_cache_if_needed();
		return;
	}
	if (!prog || strcmp(prog, "SpringBoard") != 0) {
		return;
	}
	/* Hook +[AVFlashlight hasFlashlight] early if AVFoundation is already mapped */
	Class av = objc_getClass("AVFlashlight");
	if (av != Nil) {
		Method hm = class_getClassMethod(av, sel_registerName("hasFlashlight"));
		if (hm != NULL) method_setImplementation(hm, (IMP)my_available);
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 12 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		ensure_cc_flashlight_module();
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 25 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		ensure_cc_flashlight_module();
	});
	take_controller(0);
}
