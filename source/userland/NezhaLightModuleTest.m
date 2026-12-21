/* SPDX-License-Identifier: MIT */
#import "NezhaLightModule.h"
#include <assert.h>
#include <stdio.h>
static unsigned queries;
static BOOL ready(void){++queries;return YES;}
static BOOL absent(void){++queries;return NO;}
static struct NzLightRequest fakeLamp;
static unsigned writes;
static bool refuse;
static bool io(unsigned op,unsigned level,unsigned duration,struct NzLightRequest *q)
{
    assert(!duration && q);
    if (op) {
        ++writes;
        if (refuse) return false;
        assert(op==NzSystemLight && (level==0 || level==100));
        fakeLamp.owner=level?NzSystemLight:0;
        fakeLamp.active_level=level;
    }
    *q=fakeLamp;
    return true;
}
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
        unsigned level=99;
        assert(nzLightButton(io,false,&level) && !level && !writes);
        assert(nzLightButton(io,true,&level) && level==1 && writes==1);
        assert(nzLightButton(io,true,&level) && !level && writes==2);
        fakeLamp.owner=NzViewfinderLight;
        assert(!nzLightButton(io,true,&level) && writes==2);
        fakeLamp.owner=0;refuse=true;
        assert(!nzLightButton(io,true,&level) && writes==3);
        assert(nzLightButton(io,false,&level) && !level && writes==3);
        puts("PASS direct module toggle, readback, camera ownership, no replay");
        puts("PASS flashlight module identity, live service, absence and unrelated requirements");
    }
    return 0;
}
