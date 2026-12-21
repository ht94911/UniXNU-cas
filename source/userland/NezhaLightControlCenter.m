/* SPDX-License-Identifier: MIT
 * SpringBoard controller contract from ios-hyper 7c86b4b
 * components/flashlight/sb_flashlight.c. SpringBoard only,
 * never install it in Camera or in a system without an actual light node.
 * The PMIC owner is authoritative even after a thermal shutdown. */
#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>
#import <objc/runtime.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include "NezhaLightClient.h"
#include "NezhaLightModule.h"
/* Keep the main package's island source intact. Compile both components
 * into the one library already used by this board. Reuse its bounded
 * SpringBoard log for module state and the device status only. */
#include "../board/NezhaIsland27.m"


static IMP originalLevel,originalSet,originalOn,originalOff;
static BOOL supportsLight(id self, SEL cmd)
{
    (void)self; (void)cmd;
    return nz_light_command(NzQueryLight,0,0,NULL) ? YES : NO;
}
static BOOL lampAvailable(id self,SEL cmd)
{
    (void)self; (void)cmd;
    struct NzLightRequest q={0};
    return nz_light_command(NzQueryLight,0,0,&q) &&
        (q.owner==0 || q.owner==NzSystemLight) ? YES : NO;
}
static void advertise(Class cls, const char *name)
{
    if (!cls) return;
    Method method=class_getClassMethod(cls,sel_registerName(name));
    const char *encoding=method?method_getTypeEncoding(method):NULL;
    if (encoding && !strcmp(encoding,"B16@0:8"))
        method_setImplementation(method,(IMP)supportsLight);
}
typedef unsigned long long Level;
static Level readLevel(id self,SEL cmd)
{
    struct NzLightRequest q;
    if (!nz_light_command(NzQueryLight,0,0,&q)) return 0;
    if (q.owner!=NzSystemLight || !q.active_level) return 0;
    Level n=((Level (*)(id,SEL))originalLevel)(self,cmd);
    return n?n:1;
}
static void setLevel(id self,SEL cmd,Level n)
{
    if (!nz_light_command(NzSystemLight,n?100:0,0,NULL)) n=0;
    ((void (*)(id,SEL,Level))originalSet)(self,cmd,n);
}
static void onReason(id self,SEL cmd,id reason)
{
    if (nz_light_command(NzSystemLight,100,0,NULL))
        ((void (*)(id,SEL,id))originalOn)(self,cmd,reason);
}
static void offReason(id self,SEL cmd,id reason)
{
    (void)nz_light_command(NzSystemLight,0,0,NULL);
    ((void (*)(id,SEL,id))originalOff)(self,cmd,reason);
}
static IMP originalOffWithCooldown,originalRequirements,moduleIdentifier;
static void offWithCooldown(id self,SEL cmd,id reason,BOOL cooldown)
{
    (void)nz_light_command(NzSystemLight,0,0,NULL);
    ((void (*)(id,SEL,id,BOOL))originalOffWithCooldown)(self,cmd,reason,cooldown);
}
static BOOL devicePresent(void)
{
    return nz_light_command(NzQueryLight,0,0,NULL) ? YES : NO;
}
static id requirements(id self,SEL cmd)
{
    NSSet *declared=((id (*)(id,SEL))originalRequirements)(self,cmd);
    id identifier=((id (*)(id,SEL))moduleIdentifier)(self,sel_registerName("moduleIdentifier"));
    return nzLightRemainingRequirements(identifier,declared,devicePresent);
}
static Method method(Class c, SEL sel, const char *encoding)
{
    Method m=class_getInstanceMethod(c,sel);
    return m && method_getTypeEncoding(m) && !strcmp(method_getTypeEncoding(m),encoding)?m:NULL;
}
static void installMetadata(unsigned attempts)
{
    Class c=objc_lookUpClass("CCSModuleMetadata");
    if (!c) {
        if (attempts) dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),
            dispatch_get_main_queue(),^{ installMetadata(attempts-1); });
        return;
    }
    Method getter=method(c,sel_registerName("requiredDeviceCapabilities"),"@16@0:8");
    Method name=method(c,sel_registerName("moduleIdentifier"),"@16@0:8");
    if (!getter || !name || originalRequirements) return;
    moduleIdentifier=method_getImplementation(name);
    originalRequirements=method_getImplementation(getter);
    method_setImplementation(getter,(IMP)requirements);
}
/* The 24A446 module is lazy-loaded. Its button tests the availability
 * of a private controller before it sends any on/off action. Keep both
 * its visible state and its next tap tied to the same PMIC owner. */
static IMP originalAppear,originalAvailability,originalTap,moduleLevel;
static bool queryModule(unsigned op,unsigned level,unsigned duration,struct NzLightRequest *q)
{
    bool ok=nz_light_command(op,level,duration,q);
    if (op || !ok) nz_say("light op=%u level=%u acknowledged=%d error=%d",op,level,ok,ok?0:errno);
    return ok;
}
static void refreshModule(id self,bool tap)
{
    unsigned level=0;
    bool available=nzLightButton(queryModule,tap,&level);
    if (!available && tap) available=nzLightButton(queryModule,false,&level);
    ((void (*)(id,SEL,BOOL))originalAvailability)(self,sel_registerName("flashlightAvailabilityDidChange:"),available);
    ((void (*)(id,SEL,Level))moduleLevel)(self,sel_registerName("flashlightLevelDidChange:"),level);
}
static void moduleTapped(id self,SEL cmd,id button,id event)
{
    (void)cmd;(void)button;(void)event;
    refreshModule(self,true);
    __weak id target=self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,30LL*NSEC_PER_SEC),dispatch_get_main_queue(),^{
        id view=target;
        if (view) refreshModule(view,false);
    });
}
static void moduleAppeared(id self,SEL cmd,BOOL animated)
{
    ((void (*)(id,SEL,BOOL))originalAppear)(self,cmd,animated);
    refreshModule(self,false);
}
static void moduleAvailability(id self,SEL cmd,BOOL available)
{
    (void)cmd;(void)available;
    refreshModule(self,false);
}
static void installButton(unsigned attempts)
{
    if (originalTap) return;
    Class c=objc_lookUpClass("CCUIFlashlightModuleViewController");
    if (!c || !devicePresent()) {
        if (attempts) dispatch_after(dispatch_time(DISPATCH_TIME_NOW,2LL*NSEC_PER_SEC),
            dispatch_get_main_queue(),^{ installButton(attempts-1); });
        return;
    }
    Method tap=method(c,sel_registerName("buttonTapped:forEvent:"),"v32@0:8@16@24");
    Method appear=method(c,sel_registerName("viewWillAppear:"),"v20@0:8B16");
    Method availability=method(c,sel_registerName("flashlightAvailabilityDidChange:"),"v20@0:8B16");
    Method changed=method(c,sel_registerName("flashlightLevelDidChange:"),"v24@0:8Q16");
    if (!tap || !appear || !availability || !changed) {
        nz_say("light module methods %d/%d/%d/%d",!!tap,!!appear,!!availability,!!changed);
        return;
    }
    originalTap=method_getImplementation(tap);
    originalAppear=method_getImplementation(appear);
    originalAvailability=method_getImplementation(availability);
    moduleLevel=method_getImplementation(changed);
    method_setImplementation(availability,(IMP)moduleAvailability);
    method_setImplementation(appear,(IMP)moduleAppeared);
    method_setImplementation(tap,(IMP)moduleTapped);
    nz_say("light native module ready");
}
static void install(unsigned attempts)
{
    Class c=objc_lookUpClass("SBUIFlashlightController");
    if (!c || !nz_light_command(NzQueryLight,0,0,NULL)) {
        if (attempts==30 || !attempts)
            nz_say("light controller=%d query unavailable errno=%d",c!=Nil,errno);
        if (attempts) dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),
            dispatch_get_main_queue(),^{ install(attempts-1); });
        return;
    }
    Method get=method(c,sel_registerName("level"),"Q16@0:8");
    if (!get) get=method(c,sel_registerName("level"),"q16@0:8");
    Method set=method(c,sel_registerName("setLevel:"),"v24@0:8Q16");
    if (!set) set=method(c,sel_registerName("setLevel:"),"v24@0:8q16");
    Method on=method(c,sel_registerName("turnFlashlightOnForReason:"),"v24@0:8@16");
    Method off=method(c,sel_registerName("turnFlashlightOffForReason:"),"v24@0:8@16");
    if (!get || !set || !on || !off) {
        nz_say("light controller methods %d/%d/%d/%d",!!get,!!set,!!on,!!off);
        return;
    }
    originalLevel=method_getImplementation(get); originalSet=method_getImplementation(set);
    originalOn=method_getImplementation(on); originalOff=method_getImplementation(off);
    method_setImplementation(get,(IMP)readLevel);
    method_setImplementation(set,(IMP)setLevel);
    method_setImplementation(on,(IMP)onReason);
    method_setImplementation(off,(IMP)offReason);
    Method cool=method(c,sel_registerName("turnFlashlightOffForReason:withCoolDown:"),"v28@0:8@16B24");
    if (cool) {
        originalOffWithCooldown=method_getImplementation(cool);
        method_setImplementation(cool,(IMP)offWithCooldown);
    }

    /* Capability follows the actual PMIC service, even on a persistent
     * Data volume which predates /product/camera/flash. No layout edits. */
    Method status=method(c,sel_registerName("isAvailable"),"B16@0:8");
    if (status) method_setImplementation(status,(IMP)lampAvailable);
    advertise(c,"deviceSupportsFlashlight");
    advertise(objc_lookUpClass("AVFlashlight"),"hasFlashlight");
    nz_say("light controller and lamp ready");
}
__attribute__((constructor)) static void start(void)
{
    const char *name=getprogname();
    if (!name || strcmp(name,"SpringBoard")) return;
    /* The island profile builds the list of modules early. Resolve
     * availability synchronously on the UI thread when possible. */
    void (^startModules)(void)=^{
        nz_say("light controller starting");
        /* Availability of the lazily instantiated button is independent
         * of the optional lock-screen controller. Bind each separately. */
        installMetadata(30);
        installButton(600);
        install(30);
    };
    if ([NSThread isMainThread]) startModules();
    else dispatch_async(dispatch_get_main_queue(),startModules);
}
