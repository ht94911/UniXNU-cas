/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * SpringBoard Control Center & Lock Screen flashlight bridge for Xiaomi 17 Ultra (nezha).
 * - Direct AVFlashlight hooks (+hasFlashlight, -isAvailable, -isOverheated, -flashlightLevel,
 *   -setFlashlightLevel:withError:, -turnPowerOnWithError:, -turnPowerOff) driving /dev/nezha-torch.
 * - KVO + SBUIFlashlightController `_level` sync + debounced toggle-OFF guard so Lock Screen
 *   tap 1 = ON, tap 2 = OFF cleanly without getting stuck ON, and Control Center slider 1..4 works.
 * - CCUIFlashlightModuleViewController + CCSModuleSettingsProvider Control Center registration.
 * Compiled with -fno-objc-arc.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NEZHA_TORCH_DEV "/dev/nezha-torch"
#define MSG(ret, ...)   ((ret (*)(__VA_ARGS__))objc_msgSend)

static void
fl_say(const char *format, ...)
{
	static int said;
	char line[400];
	int n = snprintf(line, sizeof(line), "flashlight: ");
	va_list ap;

	if (said++ > 120) return;
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
	line[n++] = '\n';
	(void)write(STDERR_FILENO, line, (size_t)n);
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

static bool
fl_replace(Class cls, const char *name, IMP mine, IMP *orig)
{
	SEL sel = sel_registerName(name);
	Method m = cls != Nil ? class_getInstanceMethod(cls, sel) : NULL;
	if (m == NULL) return false;
	if (orig) *orig = method_getImplementation(m);
	if (!class_addMethod(cls, sel, mine, method_getTypeEncoding(m))) {
		method_setImplementation(class_getInstanceMethod(cls, sel), mine);
	}
	return true;
}

static bool
fl_replace_class(Class cls, const char *name, IMP mine, IMP *orig)
{
	return cls != Nil ? fl_replace(object_getClass((id)cls), name, mine, orig) : false;
}

static id own_flashlight;
static bool lit = false;
static unsigned long long lit_level = 4;
static float av_level = 0.0f;
static bool av_hooked = false;
static bool in_sb_hook = false;
static uint64_t last_toggle_ns = 0;

static uint64_t
now_uptime_ns(void)
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static bool
direct_torch_write(uint32_t permille)
{
	if (permille > 1000u) permille = 1000u;
	int fd = open(NEZHA_TORCH_DEV, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) return false;
	ssize_t w = write(fd, &permille, sizeof(permille));
	close(fd);
	return w == (ssize_t)sizeof(permille);
}

static id
controller_flashlight(id controller)
{
	Ivar ivar = controller ? class_getInstanceVariable(object_getClass(controller), "_flashlight") : NULL;
	return ivar != NULL ? object_getIvar(controller, ivar) : nil;
}

static id
shared_controller(void)
{
	Class cls = objc_getClass("SBUIFlashlightController");
	return cls != Nil ? MSG(id, Class, SEL)(cls, sel_registerName("sharedInstance")) : nil;
}

static void
sync_controller_ui_state(unsigned long long target_level)
{
	id ctrl = shared_controller();
	if (ctrl != nil) {
		Ivar lv = class_getInstanceVariable(object_getClass(ctrl), "_level");
		if (lv != NULL) {
			const char *enc = ivar_getTypeEncoding(lv);
			if (enc && (enc[0] == 'Q' || enc[0] == 'q' || enc[0] == 'L' || enc[0] == 'l')) {
				*(unsigned long long *)((char *)ctrl + ivar_getOffset(lv)) = target_level;
			}
		}
		Ivar av_iv = class_getInstanceVariable(object_getClass(ctrl), "_available");
		if (av_iv != NULL) {
			const char *enc = ivar_getTypeEncoding(av_iv);
			if (enc && (enc[0] == 'B' || enc[0] == 'c')) {
				*(BOOL *)((char *)ctrl + ivar_getOffset(av_iv)) = YES;
			}
		}
		if (class_respondsToSelector(object_getClass(ctrl), sel_registerName("_postLevelChangeNotification:"))) {
			MSG(void, id, SEL, unsigned long long)(ctrl, sel_registerName("_postLevelChangeNotification:"), target_level);
		}
	}
	id av = (ctrl != nil && controller_flashlight(ctrl) != nil) ? controller_flashlight(ctrl) : own_flashlight;
	if (av != nil) {
		id key = (id)CFSTR("flashlightLevel");
		MSG(void, id, SEL, id)(av, sel_registerName("willChangeValueForKey:"), key);
		MSG(void, id, SEL, id)(av, sel_registerName("didChangeValueForKey:"), key);
	}
}

static void
drive_hardware(bool on, unsigned long long lvl)
{
	last_toggle_ns = now_uptime_ns();
	if (on) {
		if (lvl < 1) lvl = 1;
		if (lvl > 4) lvl = 4;
		uint32_t pm = (uint32_t)(lvl * 250u);
		bool ok = direct_torch_write(pm);
		lit = true;
		lit_level = lvl;
		av_level = (float)pm / 1000.0f;
		fl_say("hw ON lvl=%llu pm=%u ok=%d", lvl, pm, (int)ok);
		sync_controller_ui_state(lvl);
	} else {
		bool ok = direct_torch_write(0u);
		lit = false;
		av_level = 0.0f;
		fl_say("hw OFF ok=%d", (int)ok);
		sync_controller_ui_state(0);
	}
}

/* ---- AVFlashlight direct hooks ---- */
static BOOL hk_yes(__unused id self, __unused SEL cmd) { return YES; }
static BOOL hk_no(__unused id self, __unused SEL cmd) { return NO; }
static float hk_av_level(__unused id self, __unused SEL cmd) { return lit ? av_level : 0.0f; }

static BOOL
hk_av_set_level(__unused id self, __unused SEL cmd, float level, id *outError)
{
	if (!in_sb_hook) {
		if (level < 0.0f) level = 0.0f;
		if (level > 1.0f) level = 1.0f;
		if (level <= 0.001f) {
			drive_hardware(false, 0);
		} else {
			unsigned long long lvl = (unsigned long long)(level * 4.0f + 0.5f);
			if (lvl < 1) lvl = 1;
			if (lvl > 4) lvl = 4;
			drive_hardware(true, lvl);
		}
	}
	if (outError) *outError = nil;
	return YES;
}

static BOOL
hk_av_turn_on(__unused id self, __unused SEL cmd, id *outError)
{
	if (!in_sb_hook) {
		drive_hardware(true, lit_level ? lit_level : 4);
	}
	if (outError) *outError = nil;
	return YES;
}

static void
hk_av_turn_off(__unused id self, __unused SEL cmd)
{
	if (!in_sb_hook) {
		drive_hardware(false, 0);
	}
}

static void
hook_av_flashlight_class(void)
{
	if (av_hooked) return;
	dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_LAZY);
	Class av = objc_getClass("AVFlashlight");
	if (av == Nil) return;
	fl_replace_class(av, "hasFlashlight", (IMP)hk_yes, NULL);
	fl_replace(av, "isAvailable", (IMP)hk_yes, NULL);
	fl_replace(av, "isOverheated", (IMP)hk_no, NULL);
	fl_replace(av, "flashlightLevel", (IMP)hk_av_level, NULL);
	fl_replace(av, "setFlashlightLevel:withError:", (IMP)hk_av_set_level, NULL);
	fl_replace(av, "turnPowerOnWithError:", (IMP)hk_av_turn_on, NULL);
	fl_replace(av, "turnPowerOff", (IMP)hk_av_turn_off, NULL);
	av_hooked = true;
	fl_say("hooked AVFlashlight methods directly to /dev/nezha-torch");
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
		hook_av_flashlight_class();
		Class av = objc_getClass("AVFlashlight");
		id light = av != Nil ? MSG(id, id, SEL)(MSG(id, Class, SEL)(av, sel_registerName("alloc")), sel_registerName("init")) : nil;
		if (light == nil) {
			fl_say("AVFlashlight alloc/init returned nil (direct /dev/nezha-torch still active)");
			return;
		}
		dispatch_async(dispatch_get_main_queue(), ^{
			own_flashlight = light;
			if (controller_flashlight(controller) == nil &&
			    class_respondsToSelector(object_getClass(controller), sel_registerName("_main_configureWithFlashlight:"))) {
				MSG(void, id, SEL, id)(controller, sel_registerName("_main_configureWithFlashlight:"), light);
				fl_say("controller configured with AVFlashlight %p", controller_flashlight(controller));
			}
		});
	});
}

/* ---- SBUIFlashlightController hooks (ONE truth `lit` + toggle-OFF guard) ---- */
static IMP orig_level, orig_set_level, orig_on_for, orig_off_for, orig_off_power;

static unsigned long long
my_level(id self, SEL cmd)
{
	unsigned long long v = orig_level ? ((unsigned long long (*)(id, SEL))orig_level)(self, cmd) : 0;
	return !lit ? 0 : (lit_level ? lit_level : (v ? v : 1));
}

static void
my_set_level(id self, SEL cmd, unsigned long long level)
{
	uint64_t dt = now_uptime_ns() - last_toggle_ns;
	fl_say("SB setLevel %llu (was %s lvl=%llu dt=%llums)", level, lit ? "on" : "off", lit_level, (unsigned long long)(dt / 1000000ULL));
	in_sb_hook = true;
	if (level == 0) {
		drive_hardware(false, 0);
		if (orig_set_level) ((void (*)(id, SEL, unsigned long long))orig_set_level)(self, cmd, 0);
	} else if (lit && level == lit_level && dt > 350000000ULL) {
		/* Lock Screen quick-action re-pressed while already ON at same level -> toggle OFF */
		drive_hardware(false, 0);
		if (orig_set_level) ((void (*)(id, SEL, unsigned long long))orig_set_level)(self, cmd, 0);
	} else {
		unsigned long long clamped = level <= 4 ? level : 4;
		drive_hardware(true, clamped);
		if (orig_set_level) ((void (*)(id, SEL, unsigned long long))orig_set_level)(self, cmd, clamped);
	}
	in_sb_hook = false;
}

static void
my_on_for(id self, SEL cmd, id reason)
{
	uint64_t dt = now_uptime_ns() - last_toggle_ns;
	fl_say("SB turnOnForReason (was %s dt=%llums)", lit ? "on" : "off", (unsigned long long)(dt / 1000000ULL));
	in_sb_hook = true;
	if (lit && dt > 350000000ULL) {
		/* Lock Screen button pressed again while light is already ON -> toggle OFF */
		drive_hardware(false, 0);
		if (orig_off_for) ((void (*)(id, SEL, id))orig_off_for)(self, sel_registerName("turnFlashlightOffForReason:"), reason);
	} else {
		drive_hardware(true, lit_level ? lit_level : 4);
		if (orig_on_for) ((void (*)(id, SEL, id))orig_on_for)(self, cmd, reason);
	}
	in_sb_hook = false;
}

static void
my_off_for(id self, SEL cmd, id reason)
{
	fl_say("SB turnOffForReason");
	in_sb_hook = true;
	drive_hardware(false, 0);
	if (orig_off_for) ((void (*)(id, SEL, id))orig_off_for)(self, cmd, reason);
	in_sb_hook = false;
}

static void
my_off_power(id self, SEL cmd)
{
	if (lit) return; /* Swallow stray power-off while user-lit */
	if (orig_off_power) ((void (*)(id, SEL))orig_off_power)(self, cmd);
}

/* ---- Control Center FlashlightModule hooks ---- */
static IMP orig_tapped, orig_availability, orig_will_appear;

static void
my_tapped(id self, SEL cmd, id button, id event)
{
	(void)self; (void)cmd; (void)button; (void)event;
	bool want_on = !lit;
	in_sb_hook = true;
	drive_hardware(want_on, want_on ? (lit_level ? lit_level : 4) : 0);
	id controller = shared_controller();
	if (controller && orig_set_level) {
		((void (*)(id, SEL, unsigned long long))orig_set_level)(controller, sel_registerName("setLevel:"), want_on ? lit_level : 0);
	}
	in_sb_hook = false;
}

static void
my_availability(id self, SEL cmd, BOOL available)
{
	(void)available;
	if (orig_availability) ((void (*)(id, SEL, BOOL))orig_availability)(self, cmd, YES);
}

static void
my_will_appear(id self, SEL cmd, BOOL animated)
{
	if (orig_will_appear) ((void (*)(id, SEL, BOOL))orig_will_appear)(self, cmd, animated);
	if (orig_availability) ((void (*)(id, SEL, BOOL))orig_availability)(self, sel_registerName("flashlightAvailabilityDidChange:"), YES);
}

static void
hook_module_when_loaded(int tries)
{
	Class c = objc_getClass("CCUIFlashlightModuleViewController");
	if (c != Nil && fl_replace(c, "buttonTapped:forEvent:", (IMP)my_tapped, &orig_tapped)) {
		fl_replace(c, "flashlightAvailabilityDidChange:", (IMP)my_availability, &orig_availability);
		fl_replace(c, "viewWillAppear:", (IMP)my_will_appear, &orig_will_appear);
		fl_say("hooked CCUIFlashlightModuleViewController");
		return;
	}
	if (tries < 600) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			hook_module_when_loaded(tries + 1);
		});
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
			fl_say("added FlashlightModule to Control Center");
		}
	}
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
		}
		return;
	}
	fl_replace(c, "level", (IMP)my_level, &orig_level);
	fl_replace(c, "setLevel:", (IMP)my_set_level, &orig_set_level);
	fl_replace(c, "turnFlashlightOnForReason:", (IMP)my_on_for, &orig_on_for);
	fl_replace(c, "turnFlashlightOffForReason:", (IMP)my_off_for, &orig_off_for);
	fl_replace(c, "_turnPowerOff", (IMP)my_off_power, &orig_off_power);
	fl_replace(c, "isAvailable", (IMP)hk_yes, NULL);
	fl_replace(c, "isOverheated", (IMP)hk_no, NULL);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		give_controller_a_flashlight();
		ensure_cc_flashlight_module();
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 24 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		if (own_flashlight == nil) give_controller_a_flashlight();
		ensure_cc_flashlight_module();
	});
	hook_module_when_loaded(0);
	fl_say("installed SBUIFlashlightController + direct /dev/nezha-torch bridge");
}

__attribute__((constructor))
static void
hakios_sb_flashlight_init(void)
{
	const char *prog = getprogname();
	if (!prog || strcmp(prog, "SpringBoard") != 0) {
		return;
	}
	hook_av_flashlight_class();
	take_controller(0);
}
