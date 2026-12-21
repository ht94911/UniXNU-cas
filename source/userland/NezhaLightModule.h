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
/* A tap toggles the actual system owner. Never steal camera illumination,
 * and never retry an ambiguous ON if the write or verification failed. */
#include "NezhaLightProtocol.h"
#include <stdbool.h>
typedef bool (*NzLightIo)(unsigned,unsigned,unsigned,struct NzLightRequest *);
static inline bool nzLightButton(NzLightIo io,bool tap,unsigned *level)
{
    struct NzLightRequest q={0};
    if (!io || !level || !io(NzQueryLight,0,0,&q) ||
        (q.owner!=0 && q.owner!=NzSystemLight)) return false;
    bool on=q.owner==NzSystemLight && q.active_level>0;
    if (tap) {
        if (!io(NzSystemLight,on?0:100,0,&q)) return false;
        if (on ? (q.owner!=0 || q.active_level) : (q.owner!=NzSystemLight || !q.active_level))
            return false;
        on=!on;
    }
    *level=on?1u:0u;
    return true;
}
#endif
