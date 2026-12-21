/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_LIGHT_MODULE_H
#define NEZHA_LIGHT_MODULE_H
#import <Foundation/Foundation.h>

/* 24A446. CCSModuleRepository checks the module's NSSet before it asks
 * SBUIFlashlightController. Resolve the one hardware requirement backed by
 * this port locally. Keep every other module, declared condition and user
 * preference intact. A missing device must leave the original result. */
static NSSet *nzLightRemainingRequirements(id identifier, NSSet *required,
                                          BOOL (*devicePresent)(void))
{
    if (![identifier isKindOfClass:[NSString class]] ||
        ![identifier isEqualToString:@"com.apple.control-center.FlashlightModule"] ||
        ![required isKindOfClass:[NSSet class]] || required.count!=1 ||
        ![required containsObject:@"camera-flash"] || !devicePresent || !devicePresent())
        return required;
    return [NSSet set];
}
#endif
