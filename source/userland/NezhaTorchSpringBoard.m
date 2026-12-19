/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SpringBoard Control Center & Lock Screen flashlight bridge for Xiaomi 17 Ultra (nezha).
 * Hooks BOTH AVFlashlight (underlying hardware facade) AND SBUIFlashlightController
 * to drive /dev/nezha-torch (binary uint32_t 0..1000 permille). */
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#define NEZHA_TORCH_DEV "/dev/nezha-torch"
static uint32_t gTorchLevel = 0;   /* 0..4 discrete SpringBoard level */
static float gAvLevel = 0.0f;      /* 0.0..1.0 continuous AVFlashlight level */
static bool gTorchAvailable = false;
static bool gHookedAV = false;
static bool gHookedSB = false;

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
        gTorchLevel = permille == 0 ? 0u : (permille <= 250 ? 1u : permille <= 500 ? 2u : permille <= 750 ? 3u : 4u);
    }
    if (outError) *outError = nil;
    fprintf(stderr, "nezha-torch-sb: AVFlashlight setLevel=%.2f permille=%u ok=%u\n",
        level, permille, (unsigned)ok);
    return ok ? YES : NO;
}

static BOOL hk_av_turnOn(id self, SEL _cmd, NSError **outError)
{
    float target = gAvLevel > 0.05f ? gAvLevel : 0.75f;
    return hk_av_setLevel(self, _cmd, target, outError);
}

static void hk_av_turnOff(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    (void)nezha_torch_write_permille(0u);
    gAvLevel = 0.0f;
    gTorchLevel = 0u;
    fprintf(stderr, "nezha-torch-sb: AVFlashlight turnPowerOff\n");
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
    return gTorchLevel;
}

static void hk_setLevel(id self, SEL _cmd, unsigned long long level)
{
    if (level > 4) level = 4;
    uint32_t permille = (uint32_t)(level * 250u);
    if (nezha_torch_write_permille(permille)) {
        gTorchLevel = (uint32_t)level;
        gAvLevel = (float)permille / 1000.0f;
    }
    fprintf(stderr, "nezha-torch-sb: SB setLevel=%llu permille=%u\n", level, permille);
    if (orig_setLevel) ((void (*)(id, SEL, unsigned long long))orig_setLevel)(self, _cmd, level);
}

static void hk_turnOn(id self, SEL _cmd, id reason)
{
    uint32_t target = gTorchLevel > 0 ? gTorchLevel : 4u;
    if (nezha_torch_write_permille(target * 250u)) {
        gTorchLevel = target;
        gAvLevel = (float)(target * 250u) / 1000.0f;
    }
    fprintf(stderr, "nezha-torch-sb: SB turnOn target=%u\n", target);
    if (orig_turnOn) ((void (*)(id, SEL, id))orig_turnOn)(self, _cmd, reason);
}

static void hk_turnOff(id self, SEL _cmd, id reason)
{
    (void)nezha_torch_write_permille(0u);
    gTorchLevel = 0u;
    gAvLevel = 0.0f;
    fprintf(stderr, "nezha-torch-sb: SB turnOff\n");
    if (orig_turnOff) ((void (*)(id, SEL, id))orig_turnOff)(self, _cmd, reason);
}

static void hk_turnPowerOff(id self, SEL _cmd)
{
    if (gTorchLevel > 0) return; /* Swallow stray power-off while user-lit */
    if (orig_turnPowerOff) ((void (*)(id, SEL))orig_turnPowerOff)(self, _cmd);
}

static void install_hooks(const char *phase)
{
    if (!gHookedAV) {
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
            fprintf(stderr, "nezha-torch-sb: hooked AVFlashlight (%u methods) at %s\n", n, phase);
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
            fprintf(stderr, "nezha-torch-sb: hooked SBUIFlashlightController (%u methods) at %s\n", n, phase);
        }
    }
}

__attribute__((constructor))
static void nezha_torch_sb_init(void)
{
    gTorchAvailable = nezha_torch_probe_device();
    fprintf(stderr, "nezha-torch-sb: init available=%u level=%u\n",
        (unsigned)gTorchAvailable, gTorchLevel);
    if (!gTorchAvailable) return;
    install_hooks("ctor");
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)),
        dispatch_get_main_queue(), ^{ install_hooks("2s"); });
}
