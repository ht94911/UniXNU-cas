/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SpringBoard Control Center & Lock Screen flashlight bridge for Xiaomi 17 Ultra (nezha).
 * Drives /dev/nezha-torch (0..1000 permille) directly AND keeps SBUIFlashlightController /
 * CCUIFlashlightModuleViewController state in sync (supporting iOS 27 continuous slider).
 * Design adapted from melvincarroz/ios-hyper components/flashlight/sb_flashlight.c. */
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
#define MSG(ret, ...) ((ret (*)(__VA_ARGS__))objc_msgSend)

static uint32_t gTorchLevel = 0; /* 0..4 (SpringBoard discrete) or mapped 0..1000 */
static float gTorchFloat = 0.0f;
static bool gTorchAvailable = false;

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
        gTorchFloat = (float)cur / 1000.0f;
        gTorchLevel = cur == 0 ? 0u : (cur <= 250 ? 1u : cur <= 500 ? 2u : cur <= 750 ? 3u : 4u);
    }
    return true;
}

static bool replace_method(Class cls, const char *name, IMP mine, IMP *orig)
{
    SEL sel = sel_registerName(name);
    Method m = cls ? class_getInstanceMethod(cls, sel) : NULL;
    if (!m) return false;
    *orig = method_getImplementation(m);
    if (!class_addMethod(cls, sel, mine, method_getTypeEncoding(m))) {
        method_setImplementation(class_getInstanceMethod(cls, sel), mine);
    }
    return true;
}

static IMP orig_isAvailable, orig_level, orig_setLevel, orig_turnOn, orig_turnOff, orig_turnPowerOff;

static BOOL hk_isAvailable(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return gTorchAvailable ? YES : NO;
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
        gTorchFloat = (float)permille / 1000.0f;
    }
    if (orig_setLevel) ((void (*)(id, SEL, unsigned long long))orig_setLevel)(self, _cmd, level);
}

static void hk_turnOn(id self, SEL _cmd, id reason)
{
    uint32_t target = gTorchLevel > 0 ? gTorchLevel : 4u;
    if (nezha_torch_write_permille(target * 250u)) {
        gTorchLevel = target;
        gTorchFloat = (float)(target * 250u) / 1000.0f;
    }
    if (orig_turnOn) ((void (*)(id, SEL, id))orig_turnOn)(self, _cmd, reason);
}

static void hk_turnOff(id self, SEL _cmd, id reason)
{
    (void)nezha_torch_write_permille(0u);
    gTorchLevel = 0u;
    gTorchFloat = 0.0f;
    if (orig_turnOff) ((void (*)(id, SEL, id))orig_turnOff)(self, _cmd, reason);
}

static void hk_turnPowerOff(id self, SEL _cmd)
{
    if (gTorchLevel > 0) return; /* Swallow stray power-off while user-lit */
    if (orig_turnPowerOff) ((void (*)(id, SEL))orig_turnPowerOff)(self, _cmd);
}

__attribute__((constructor))
static void nezha_torch_sb_init(void)
{
    gTorchAvailable = nezha_torch_probe_device();
    if (!gTorchAvailable) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3 * NSEC_PER_SEC)),
        dispatch_get_main_queue(), ^{
            Class cls = objc_getClass("SBUIFlashlightController");
            if (!cls) return;
            replace_method(cls, "isAvailable", (IMP)hk_isAvailable, &orig_isAvailable);
            replace_method(cls, "level", (IMP)hk_level, &orig_level);
            replace_method(cls, "setLevel:", (IMP)hk_setLevel, &orig_setLevel);
            replace_method(cls, "turnFlashlightOnForReason:", (IMP)hk_turnOn, &orig_turnOn);
            replace_method(cls, "turnFlashlightOffForReason:", (IMP)hk_turnOff, &orig_turnOff);
            replace_method(cls, "_turnPowerOff", (IMP)hk_turnPowerOff, &orig_turnPowerOff);
        });
}
