/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SpringBoard Control Center & Lock Screen flashlight bridge for Xiaomi 17 Ultra (nezha).
 * Combines direct /dev/nezha-torch control with ios-hyper's proven SM8850 iOS 27
 * SBUIFlashlightController (_main_configureWithFlashlight:) + CCUIFlashlightModuleViewController
 * + AVFlashlight hooks so Control Center & Lock Screen flashlight always appear and work. */
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define NEZHA_TORCH_DEV "/dev/nezha-torch"
#define MSG(ret, ...) ((ret (*)(__VA_ARGS__))objc_msgSend)

static uint32_t gTorchLevel = 0;   /* 0..4 discrete SpringBoard level */
static float gAvLevel = 0.0f;      /* 0.0..1.0 continuous AVFlashlight level */
static bool gLit = false;
static bool gTorchAvailable = false;
static bool gHookedAV = false;
static bool gHookedSB = false;
static bool gHookedCC = false;
static id gOwnFlashlight = nil;

static void sb_console(const char *fmt, ...)
{
    static int count = 0;
    if (count++ > 60) return;
    char buf[320];
    int n = snprintf(buf, sizeof(buf), "NEZHA TORCH SB: ");
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof(buf) - (size_t)n, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(buf) - 2) n = (int)sizeof(buf) - 2;
    buf[n++] = '\n';
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
    if (fd >= 0) {
        (void)write(fd, buf, (size_t)n);
        close(fd);
    }
}

static bool nezha_torch_write_permille(uint32_t permille)
{
    if (permille > 1000u) permille = 1000u;
    int fd = open(NEZHA_TORCH_DEV, O_WRONLY | O_NONBLOCK);
    if (fd < 0) return false;
    ssize_t w = write(fd, &permille, sizeof(permille));
    close(fd);
    return w == (ssize_t)sizeof(permille);
}

static bool nezha_torch_probe_device(void)
{
    int fd = open(NEZHA_TORCH_DEV, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return false;
    uint32_t cur = 0;
    ssize_t r = read(fd, &cur, sizeof(cur));
    close(fd);
    if (r == (ssize_t)sizeof(cur)) {
        if (cur > 1000u) cur = 1000u;
        gAvLevel = (float)cur / 1000.0f;
        gLit = (cur > 0u);
        gTorchLevel = cur == 0 ? 0u : (cur <= 250 ? 1u : cur <= 500 ? 2u : cur <= 750 ? 3u : 4u);
    }
    return true;
}

static bool replace_method(Class cls, const char *name, IMP mine, IMP *orig)
{
    SEL sel = sel_registerName(name);
    Method m = cls ? class_getInstanceMethod(cls, sel) : NULL;
    if (!m) return false;
    if (orig) *orig = method_getImplementation(m);
    if (!class_addMethod(cls, sel, mine, method_getTypeEncoding(m))) {
        method_setImplementation(class_getInstanceMethod(cls, sel), mine);
    }
    return true;
}

static bool replace_class_method(Class cls, const char *name, IMP mine, IMP *orig)
{
    return cls ? replace_method(object_getClass((id)cls), name, mine, orig) : false;
}

static id shared_sb_controller(void)
{
    Class cls = objc_getClass("SBUIFlashlightController");
    return cls ? MSG(id, Class, SEL)(cls, sel_registerName("sharedInstance")) : nil;
}

static id controller_flashlight(id controller)
{
    if (!controller) return nil;
    Ivar ivar = class_getInstanceVariable(object_getClass(controller), "_flashlight");
    return ivar ? object_getIvar(controller, ivar) : nil;
}

/* ---- AVFlashlight hooks ---- */
static IMP orig_av_hasFlashlight, orig_av_isAvailable, orig_av_isOverheated;
static IMP orig_av_level, orig_av_setLevel, orig_av_turnOn, orig_av_turnOff;

static BOOL hk_av_hasFlashlight(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return gTorchAvailable ? YES : NO;
}

static BOOL hk_av_isAvailable(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return gTorchAvailable ? YES : NO;
}

static BOOL hk_av_isOverheated(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return NO;
}

static float hk_av_level(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return gAvLevel;
}

static BOOL hk_av_setLevel(id self, SEL _cmd, float level, NSError **outError)
{
    (void)self; (void)_cmd;
    if (level < 0.0f) level = 0.0f;
    if (level > 1.0f) level = 1.0f;
    uint32_t permille = (uint32_t)(level * 1000.0f + 0.5f);
    if (level > 0.0f && permille == 0u) permille = 50u;
    bool ok = nezha_torch_write_permille(permille);
    if (ok) {
        gAvLevel = (float)permille / 1000.0f;
        gLit = (permille > 0u);
        gTorchLevel = permille == 0 ? 0u : (permille <= 250 ? 1u : permille <= 500 ? 2u : permille <= 750 ? 3u : 4u);
    }
    if (outError) *outError = nil;
    sb_console("AV setLevel=%.2f permille=%u ok=%u", level, permille, (unsigned)ok);
    return ok ? YES : NO;
}

static BOOL hk_av_turnOn(id self, SEL _cmd, NSError **outError)
{
    float target = gAvLevel > 0.05f ? gAvLevel : 1.0f;
    return hk_av_setLevel(self, _cmd, target, outError);
}

static void hk_av_turnOff(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    (void)nezha_torch_write_permille(0u);
    gAvLevel = 0.0f;
    gTorchLevel = 0u;
    gLit = false;
    sb_console("AV turnPowerOff");
}

/* ---- SBUIFlashlightController hooks ---- */
static IMP orig_isAvailable, orig_isOverheated, orig_level, orig_setLevel;
static IMP orig_turnOn, orig_turnOff, orig_turnPowerOff;

static BOOL hk_isAvailable(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return gTorchAvailable ? YES : NO;
}

static BOOL hk_isOverheated(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return NO;
}

static unsigned long long hk_level(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return gLit ? (gTorchLevel ? gTorchLevel : 1u) : 0u;
}

static void hk_setLevel(id self, SEL _cmd, unsigned long long level)
{
    if (level > 4) level = 4;
    uint32_t permille = (uint32_t)(level * 250u);
    gLit = (level != 0);
    if (nezha_torch_write_permille(permille)) {
        gTorchLevel = (uint32_t)level;
        gAvLevel = (float)permille / 1000.0f;
    }
    sb_console("SB setLevel=%llu permille=%u", level, permille);
    if (orig_setLevel) ((void (*)(id, SEL, unsigned long long))orig_setLevel)(self, _cmd, level);
}

static void hk_turnOn(id self, SEL _cmd, id reason)
{
    uint32_t target = gTorchLevel > 0 ? gTorchLevel : 4u;
    gLit = true;
    if (nezha_torch_write_permille(target * 250u)) {
        gTorchLevel = target;
        gAvLevel = (float)(target * 250u) / 1000.0f;
    }
    sb_console("SB turnOn target=%u", target);
    if (orig_turnOn) ((void (*)(id, SEL, id))orig_turnOn)(self, _cmd, reason);
}

static void hk_turnOff(id self, SEL _cmd, id reason)
{
    gLit = false;
    (void)nezha_torch_write_permille(0u);
    gTorchLevel = 0u;
    gAvLevel = 0.0f;
    sb_console("SB turnOff");
    if (orig_turnOff) ((void (*)(id, SEL, id))orig_turnOff)(self, _cmd, reason);
}

static void hk_turnPowerOff(id self, SEL _cmd)
{
    if (gLit) return; /* Swallow stray power-off while user-lit */
    if (orig_turnPowerOff) ((void (*)(id, SEL))orig_turnPowerOff)(self, _cmd);
}

/* ---- Control Center Flashlight Module hooks (CCUIFlashlightModuleViewController) ---- */
static IMP orig_cc_tapped, orig_cc_avail, orig_cc_willAppear;

static void hk_cc_tapped(id self, SEL _cmd, id button, id event)
{
    (void)self; (void)_cmd; (void)button; (void)event;
    gLit = !gLit;
    uint32_t permille = gLit ? 1000u : 0u;
    (void)nezha_torch_write_permille(permille);
    gTorchLevel = gLit ? 4u : 0u;
    gAvLevel = gLit ? 1.0f : 0.0f;
    sb_console("CC buttonTapped -> lit=%u", (unsigned)gLit);
    id ctrl = shared_sb_controller();
    if (ctrl && orig_setLevel) {
        ((void (*)(id, SEL, unsigned long long))orig_setLevel)(ctrl, sel_registerName("setLevel:"), gTorchLevel);
    }
}

static void hk_cc_avail(id self, SEL _cmd, BOOL available)
{
    (void)available;
    if (orig_cc_avail) ((void (*)(id, SEL, BOOL))orig_cc_avail)(self, _cmd, YES);
}

static void hk_cc_willAppear(id self, SEL _cmd, BOOL animated)
{
    if (orig_cc_willAppear) ((void (*)(id, SEL, BOOL))orig_cc_willAppear)(self, _cmd, animated);
    if (orig_cc_avail) ((void (*)(id, SEL, BOOL))orig_cc_avail)(self, sel_registerName("flashlightAvailabilityDidChange:"), YES);
}

static void hook_cc_module_when_loaded(int tries)
{
    if (gHookedCC) return;
    Class cc = objc_getClass("CCUIFlashlightModuleViewController");
    if (cc && replace_method(cc, "buttonTapped:forEvent:", (IMP)hk_cc_tapped, &orig_cc_tapped)) {
        (void)replace_method(cc, "flashlightAvailabilityDidChange:", (IMP)hk_cc_avail, &orig_cc_avail);
        (void)replace_method(cc, "viewWillAppear:", (IMP)hk_cc_willAppear, &orig_cc_willAppear);
        gHookedCC = true;
        sb_console("hooked CCUIFlashlightModuleViewController at try=%d", tries);
        return;
    }
    if (tries < 600) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{ hook_cc_module_when_loaded(tries + 1); });
    }
}

static void give_controller_a_flashlight(const char *phase)
{
    id ctrl = shared_sb_controller();
    if (!ctrl) {
        sb_console("no SBUIFlashlightController at %s", phase);
        return;
    }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_LAZY);
        Class av = objc_getClass("AVFlashlight");
        id light = av ? MSG(id, id, SEL)(MSG(id, Class, SEL)(av, sel_registerName("alloc")), sel_registerName("init")) : nil;
        if (!light) {
            sb_console("AVFlashlight alloc/init failed at %s", phase);
            return;
        }
        BOOL avail = MSG(BOOL, id, SEL)(light, sel_registerName("isAvailable"));
        sb_console("AVFlashlight created at %s avail=%d", phase, (int)avail);
        dispatch_async(dispatch_get_main_queue(), ^{
            gOwnFlashlight = light; /* kept for lifetime of SpringBoard */
            if (controller_flashlight(ctrl) == nil &&
                class_respondsToSelector(object_getClass(ctrl), sel_registerName("_main_configureWithFlashlight:"))) {
                MSG(void, id, SEL, id)(ctrl, sel_registerName("_main_configureWithFlashlight:"), light);
                sb_console("configured SBUIFlashlightController with AVFlashlight=%p", controller_flashlight(ctrl));
            }
        });
    });
}

static void install_hooks(const char *phase)
{
    if (!gHookedAV) {
        dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_LAZY);
        Class av = objc_getClass("AVFlashlight");
        if (av) {
            unsigned n = 0;
            n += replace_class_method(av, "hasFlashlight", (IMP)hk_av_hasFlashlight, &orig_av_hasFlashlight);
            n += replace_method(av, "isAvailable", (IMP)hk_av_isAvailable, &orig_av_isAvailable);
            n += replace_method(av, "isOverheated", (IMP)hk_av_isOverheated, &orig_av_isOverheated);
            n += replace_method(av, "flashlightLevel", (IMP)hk_av_level, &orig_av_level);
            n += replace_method(av, "setFlashlightLevel:withError:", (IMP)hk_av_setLevel, &orig_av_setLevel);
            n += replace_method(av, "turnPowerOnWithError:", (IMP)hk_av_turnOn, &orig_av_turnOn);
            n += replace_method(av, "turnPowerOff", (IMP)hk_av_turnOff, &orig_av_turnOff);
            gHookedAV = true;
            sb_console("hooked AVFlashlight (%u methods) at %s", n, phase);
        }
    }
    if (!gHookedSB) {
        Class sb = objc_getClass("SBUIFlashlightController");
        if (sb) {
            unsigned n = 0;
            n += replace_method(sb, "isAvailable", (IMP)hk_isAvailable, &orig_isAvailable);
            n += replace_method(sb, "isOverheated", (IMP)hk_isOverheated, &orig_isOverheated);
            n += replace_method(sb, "level", (IMP)hk_level, &orig_level);
            n += replace_method(sb, "setLevel:", (IMP)hk_setLevel, &orig_setLevel);
            n += replace_method(sb, "turnFlashlightOnForReason:", (IMP)hk_turnOn, &orig_turnOn);
            n += replace_method(sb, "turnFlashlightOffForReason:", (IMP)hk_turnOff, &orig_turnOff);
            n += replace_method(sb, "_turnPowerOff", (IMP)hk_turnPowerOff, &orig_turnPowerOff);
            gHookedSB = true;
            sb_console("hooked SBUIFlashlightController (%u methods) at %s", n, phase);
        }
    }
}

__attribute__((constructor))
static void nezha_torch_sb_init(void)
{
    gTorchAvailable = nezha_torch_probe_device();
    sb_console("init available=%u level=%u", (unsigned)gTorchAvailable, gTorchLevel);
    if (!gTorchAvailable) return;
    install_hooks("ctor");
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)),
        dispatch_get_main_queue(), ^{
            install_hooks("2s");
            hook_cc_module_when_loaded(0);
        });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(12 * NSEC_PER_SEC)),
        dispatch_get_main_queue(), ^{
            install_hooks("12s");
            give_controller_a_flashlight("12s");
        });
}
