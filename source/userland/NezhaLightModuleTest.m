/* SPDX-License-Identifier: MIT */
#import "NezhaLightModule.h"
#include <assert.h>
#include <stdio.h>
static unsigned queries;
static BOOL ready(void){++queries;return YES;}
static BOOL absent(void){++queries;return NO;}
int main(void)
{
    @autoreleasepool {
        NSString *name=@"com.apple.control-center.FlashlightModule";
        NSSet *lamp=[NSSet setWithObject:@"camera-flash"];
        NSSet *mixed=[lamp setByAddingObject:@"other"];
        NSSet *other=[NSSet setWithObject:@"other"];
        assert(nzLightRemainingRequirements(nil,lamp,ready)==lamp);
        assert(nzLightRemainingRequirements(@"other",lamp,ready)==lamp);
        assert(nzLightRemainingRequirements(name,mixed,ready)==mixed);
        assert(nzLightRemainingRequirements(name,other,ready)==other);
        assert(nzLightRemainingRequirements(name,nil,ready)==nil);
        assert(nzLightRemainingRequirements(name,lamp,NULL)==lamp && !queries);
        assert(nzLightRemainingRequirements(name,lamp,absent)==lamp && queries==1);
        assert(nzLightRemainingRequirements(name,lamp,ready).count==0 && queries==2);
        assert(lamp.count==1 && [lamp containsObject:@"camera-flash"]);
        puts("PASS flashlight module identity, live service, absence and unrelated requirements");
    }
    return 0;
}
