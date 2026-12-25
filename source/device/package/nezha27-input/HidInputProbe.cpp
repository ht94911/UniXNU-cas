// SPDX-License-Identifier: BSD-2-Clause-Patent
// nezha: copied from UniXNU-umi package/touch/HidInputProbe.cpp (3eb72578); only the legacy-transfer gate removed.
// Default-off original HID observation; a separate explicit gate starts an
// owned offline input source. No entitlement or original provider is replaced.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSKext.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
extern kmod_info_t g_kernel_kmod_info;
extern "C" void nezha_input_integration_install(IORegistryEntry *);
extern "C" void nezha_input_chain_attach(IORegistryEntry *, IOService *);
extern "C" void native_hid_static_init(void) __asm__("__GLOBAL__sub_I_NativeHidInput.cpp");
extern "C" IOService *native_hid_input_allocate(void);
extern "C" IOService *native_hid_touch_allocate(void);
extern "C" IOService *native_hid_buttons_allocate(void);
extern "C" void native_hid_set_buttons_delegated(IOService *,bool);
extern "C" {
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
volatile uint32_t native_hid_stage,native_hid_resource_found;
volatile int native_hid_load_status=-1;
volatile unsigned native_hid_event_driver_registered;
volatile uint32_t native_hid_class_sizes[5];
volatile int native_hid_input_meta_status=-1;
volatile uint64_t native_hid_input_object;
volatile uint32_t native_hid_input_events[8];
volatile int native_hid_input_results[8]={-1,-1,-1,-1,-1,-1,-1,-1};
volatile uint32_t native_hid_input_command;
char native_hid_input_registry[2048];
char native_hid_input_props[1024];
// nezha: no legacy-transfer gate (umi waited for two presented frames); the HID device starts after IOKitBSDInit.
// Optional unattended Home presses for hardware, which has no external harness writing the mailbox:
// offline-hid-auto-home=<seconds after the second presented frame>, offline-hid-auto-home-count (default 1)
// and offline-hid-auto-home-interval (default 20 s). Disabled unless the first argument is set.
static unsigned autoConfigured,autoFirst,autoCount,autoInterval,autoSent;
static uint64_t autoNext,autoFrequency,autoHomeTick;
static uint64_t counterNow(void){uint64_t v;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(v));return v;}
bool native_hid_input_requested(void) {

    if(!autoConfigured) {
        autoConfigured=1;autoFirst=0;autoCount=1;autoInterval=20;
        PE_parse_boot_argn("offline-hid-auto-home",&autoFirst,sizeof(autoFirst));
        PE_parse_boot_argn("offline-hid-auto-home-count",&autoCount,sizeof(autoCount));
        PE_parse_boot_argn("offline-hid-auto-home-interval",&autoInterval,sizeof(autoInterval));
        if(autoCount>8)autoCount=8;if(autoInterval<5)autoInterval=5;
        __asm__ volatile("mrs %0, cntfrq_el0":"=r"(autoFrequency));
        if(autoFirst && autoFrequency)autoNext=counterNow()+(uint64_t)autoFirst*autoFrequency;
    }
    if(autoFirst && autoFrequency && autoSent<autoCount && counterNow()>=autoNext) {
        ++autoSent;autoHomeTick=counterNow();autoNext+=(uint64_t)autoInterval*autoFrequency;printf("NEZHA INPUT AUTOHOME: attempt=%u ticks=%llu\n",autoSent,(unsigned long long)autoHomeTick);return true;
    }
    if(native_hid_input_command!=1)return false;
    native_hid_input_command=0;return true;
}
extern "C" bool nezha_touch_selftest_due(void) {
    static unsigned configured, enabled;
    if (!configured) {
        PE_parse_boot_argn("input-test",&enabled,sizeof(enabled));
        configured=1;
    }
    if(enabled!=1)return false;
    return autoHomeTick && autoFrequency &&
        counterNow()-autoHomeTick>=20*autoFrequency;
}

static void describeInput(IORegistryEntry *entry,unsigned depth,size_t &used) {
    if(depth>4 || used>=sizeof(native_hid_input_registry)-128)return;
    int count=snprintf(native_hid_input_registry+used,sizeof(native_hid_input_registry)-used,
        "%u %s [%s]\n",depth,entry->getName(),entry->getMetaClass()->getClassName());
    if(count<=0 || (size_t)count>=sizeof(native_hid_input_registry)-used)return;
    used+=count;OSIterator *it=entry->getChildIterator(gIOServicePlane);
    if(!it)return;
    while(OSObject *child=it->getNextObject()) {
        IORegistryEntry *next=OSDynamicCast(IORegistryEntry,child);
        if(next)describeInput(next,depth+1,used);
    }
    it->release();
}
// Compact one property of the first IOHIDEventDriver below entry: XML tags dropped, key end -> '=', value end -> ' '.
static IORegistryEntry *findEventDriver(IORegistryEntry *parent,unsigned depth) {
    if(!depth)return nullptr;
    OSIterator *it=parent->getChildIterator(gIOServicePlane);if(!it)return nullptr;
    IORegistryEntry *found=nullptr;
    while(OSObject *child=it->getNextObject()) {
        IORegistryEntry *entry=OSDynamicCast(IORegistryEntry,child);
        if(!entry)continue;
        if(entry->metaCast("IOHIDEventDriver")){found=entry;break;}
        if((found=findEventDriver(entry,depth-1)))break;
    }
    it->release();return found;
}
static void appendProperty(IORegistryEntry *driver,const char *key,const char *label,size_t &used) {
    if (used >= sizeof(native_hid_input_props) - 1) return;
    OSObject *value=driver->copyProperty(key);
    int n=snprintf(native_hid_input_props+used,sizeof(native_hid_input_props)-used,"%s:",label);
    if (n > 0) {
        size_t available = sizeof(native_hid_input_props) - used - 1;
        used += (size_t)n < available ? (size_t)n : available;
    }
    if(value) {
        OSSerialize *text=OSSerialize::withCapacity(4096);
        if(text && value->serialize(text)) {
            const char *in=text->text();bool tag=false;char name[16];unsigned nameLen=0;
            for(unsigned i=0;in && in[i] && used<sizeof(native_hid_input_props)-2;++i) {
                char c=in[i];
                if(c=='<'){tag=true;nameLen=0;continue;}
                if(tag) {
                    if(c=='>') {
                        tag=false;name[nameLen]=0;
                        if(!strcmp(name,"/key"))native_hid_input_props[used++]='=';
                        else if(name[0]=='/')native_hid_input_props[used++]=' ';
                        else if(!strcmp(name,"true/")||!strcmp(name,"false/")){
                            used+=snprintf(native_hid_input_props+used,sizeof(native_hid_input_props)-used,"%s ",name[0]=='t'?"T":"F");
                        }
                    } else if(nameLen<sizeof(name)-1)name[nameLen++]=c;
                    continue;
                }
                if(c=='\n'||c=='\t')continue;
                native_hid_input_props[used++]=c;
            }
        }
        OSSafeReleaseNULL(text);OSSafeReleaseNULL(value);
    } else if(used<sizeof(native_hid_input_props)-6) {memcpy(native_hid_input_props+used,"none ",5);used+=5;}
    native_hid_input_props[used]=0;
}
// Read numeric fields directly. The compact XML dump elides references.
static OSDictionary *findTouchUsage(OSArray *pairs) {
    if (!pairs) return nullptr;
    for (unsigned index = 0; index < pairs->getCount(); ++index) {
        auto *pair = OSDynamicCast(OSDictionary, pairs->getObject(index));
        if (!pair) continue;
        auto *page = OSDynamicCast(OSNumber, pair->getObject("DeviceUsagePage"));
        auto *usage = OSDynamicCast(OSNumber, pair->getObject("DeviceUsage"));
        if (page && usage && page->unsigned32BitValue() == 0x0d &&
            usage->unsigned32BitValue() == 4) return pair;
    }
    return nullptr;
}

static void observeTouchUsage(IORegistryEntry *driver, IOService *device) {
    OSObject *deviceProperty = device->copyProperty("DeviceUsagePairs");
    OSObject *serviceProperty = driver->copyProperty("DeviceUsagePairs");
    bool deviceDeclaresTouch = findTouchUsage(OSDynamicCast(OSArray, deviceProperty)) != nullptr;
    bool serviceDeclaresTouch = findTouchUsage(OSDynamicCast(OSArray, serviceProperty)) != nullptr;
    printf("NEZHA INPUT USAGE: descriptor=%u service=%u\n",
        (unsigned)deviceDeclaresTouch, (unsigned)serviceDeclaresTouch);
    OSSafeReleaseNULL(serviceProperty);
    OSSafeReleaseNULL(deviceProperty);
}

// These are the original IOHIDFamily registry serializers, sampled from
// the owned input workloop while the attached event service is live.
static void observeDriverKit(IORegistryEntry *driver) {
    size_t used = 0;
    native_hid_input_props[0] = 0;
    appendProperty(driver, "Built-In", "BI", used);
    appendProperty(driver, "DisplayIntegrated", "DI", used);
    appendProperty(driver, "PrimaryUsagePage", "PP", used);
    appendProperty(driver, "PrimaryUsage", "PU", used);
    IORegistryEntry *interface = driver->getParentEntry(gIOServicePlane);
    if (interface && interface->metaCast("IOHIDInterface"))
        appendProperty(interface, "DebugState", "interface", used);
    appendProperty(driver, "DebugState", "service", used);
    OSIterator *children = driver->getChildIterator(gIOServicePlane);
    unsigned observed = 0;
    if (children) {
        while (observed < 4) {
            OSObject *child = children->getNextObject();
            if (!child) break;
            auto *entry = OSDynamicCast(IORegistryEntry, child);
            if (!entry || !entry->metaCast("IOHIDEventServiceUserClient")) continue;
            appendProperty(entry, "IOUserClientCreator", "owner", used);
            appendProperty(entry, "DebugState", "client", used);
            ++observed;
        }
        children->release();
    }
    printf("NEZHA INPUT DRIVERKIT: clients=%u %s\n", observed, native_hid_input_props);
}

__attribute__((noinline)) void native_hid_live_checkpoint(IOService *device) {
    size_t used=0;native_hid_input_registry[0]=0;describeInput(device,0,used);
    if(IORegistryEntry *driver=findEventDriver(device,4)) {
        static uint64_t lastDriverKitSample;
        uint64_t now = counterNow();
        if (autoHomeTick && autoFrequency && now - autoHomeTick >= 5 * autoFrequency &&
            now - lastDriverKitSample >= 10 * autoFrequency) {
            lastDriverKitSample = now;
            observeDriverKit(driver);
        }
        static uint64_t driverFirstSeenTick;
        if (!autoFrequency) __asm__ volatile("mrs %0, cntfrq_el0":"=r"(autoFrequency));
        if (!driverFirstSeenTick) driverFirstSeenTick = now;
        if ((autoHomeTick && now - autoHomeTick >= 5 * autoFrequency) ||
            (autoFrequency && now - driverFirstSeenTick >= 5 * autoFrequency))
            nezha_input_integration_install(driver);
        nezha_input_chain_attach(driver, device);
        size_t props=0;native_hid_input_props[0]=0;
        // backboardd's digitizer service classification reads Built-In/DisplayIntegrated from the event service it
        // opened, not from the HID device below it; publish them on the service itself (idempotent, once per second).
        // Set once only: every setProperty on a service with attached user clients is a registry property-change
        // notification, and repeating it each second keeps backboardd/hidd busy re-evaluating the service.
        static IORegistryEntry *publishedFor;
        if(device->getProperty("Built-In") && publishedFor!=driver) {
            publishedFor=driver;
            driver->setProperty("Built-In",kOSBooleanTrue);driver->setProperty("DisplayIntegrated",kOSBooleanTrue);
            // backboardd (-[BKHIDDirectTouchEventProcessor processEvent:sender:dispatcher:], decoded from the target) drops a
            // digitizer event unless the sending service has PrimaryUsagePage 0x0D and PrimaryUsage 1, 4 or 0x20
            // ("ignoring digitizer event ... from unsupported service"). The combined device lists its keyboard collection
            // first, so the services would publish (1,6); publish Digitizer/Touch Screen on the services after they have
            // matched (setting it on the device would change driver matching, which is observed to depend on the layout).
            driver->setProperty("PrimaryUsagePage",(unsigned long long)0x0d,32);driver->setProperty("PrimaryUsage",(unsigned long long)4,32);
            // backboardd's digitizer filter is {DeviceUsagePage, DeviceUsage, Built-In}; make the flag visible on the
            // interface (the event service's provider) as well, not only on the device two levels down.
            if(IORegistryEntry *interface=driver->getParentEntry(gIOServicePlane)) {
                interface->setProperty("Built-In",kOSBooleanTrue);interface->setProperty("DisplayIntegrated",kOSBooleanTrue);
                interface->setProperty("PrimaryUsagePage",(unsigned long long)0x0d,32);interface->setProperty("PrimaryUsage",(unsigned long long)4,32);
            }
        }
        // Wait until the regular system driver has finished publishing its
        // properties. The automatic Home marker anchors a later measurement.
        static bool usageChecked;
        if (!usageChecked && device->getProperty("DisplayIntegrated") &&
            autoHomeTick && counterNow() - autoHomeTick >= 30 * autoFrequency) {
            usageChecked = true;
            observeTouchUsage(driver, device);
        }
        // The Digitizer/DebugState dumps (appendProperty) are not read on hardware runs without a photograph and walk
        // driver-internal state from a foreign thread; only the cheap Built-In readback stays.
        appendProperty(driver,"Built-In","BI",props);
        appendProperty(driver,"PrimaryUsagePage","PP",props);appendProperty(driver,"PrimaryUsage","PU",props);
        static bool printed; if(!printed){printed=true;
            appendProperty(driver,"DeviceUsagePairs","SERVICE_PAIRS",props);appendProperty(driver,"DeviceUsagePage","SERVICE_DP",props);appendProperty(driver,"DeviceUsage","SERVICE_DU",props);
            appendProperty(device,"DeviceUsagePairs","DEVICE_PAIRS",props);appendProperty(device,"PrimaryUsagePage","DEVICE_PP",props);appendProperty(device,"PrimaryUsage","DEVICE_PU",props);
            printf("NEZHA INPUT CLASS: %s\n",native_hid_input_props);
        }
    }
    __asm__ volatile("" ::: "memory");
}
void native_hid_input_observed(unsigned event,int result) {
    if(event<8){native_hid_input_events[event]=native_hid_input_events[event]+1;native_hid_input_results[event]=result;}
}
__attribute__((noinline)) void native_hid_checkpoint(void) { __asm__ volatile("" ::: "memory"); }
void native_hid_input_probe(void) {
    unsigned enabled=0;
    if(!PE_parse_boot_argn("offline-hid-input",&enabled,sizeof(enabled)) || enabled!=1)return;
    if(native_hid_stage)return;
    native_hid_stage=1;
    native_hid_load_status=OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    // Actual iPhone24A446 has the IOHIDEventDriver class in IOHIDFamily,
    // not a separately indexed IOHIDEventDriver fileset entry. Observe the
    // registered class below instead of asking for a nonexistent bundle.
    native_hid_stage=2;
    const char *names[]={"IOHIDUserDevice","IOHIDEventDriver","IOHIDEventService","IOHIDResourceDeviceUserClient","IOHIDDevice"};
    for(unsigned i=0;i<5;++i) {
        const OSSymbol *name=OSSymbol::withCString(names[i]);
        const OSMetaClass *meta=name?OSMetaClass::getMetaClassWithName(name):nullptr;
        if(meta)native_hid_class_sizes[i]=meta->getClassSize();
        OSSafeReleaseNULL(name);
    }
    native_hid_event_driver_registered=native_hid_class_sizes[1]!=0;
    if(native_hid_load_status==0) {
        OSDictionary *match=IOService::serviceMatching("IOHIDResource");
        IOService *resource=match?IOService::waitForMatchingService(match,5000000000ULL):nullptr;
        native_hid_resource_found=resource!=nullptr;
        unsigned sendHome=0;PE_parse_boot_argn("offline-hid-home",&sendHome,sizeof(sendHome));
        if(resource && sendHome==1 && native_hid_class_sizes[4]==208) {
            void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
            if(handle) {
                native_hid_static_init();native_hid_input_meta_status=OSMetaClass::postModLoad(handle);
                if(!native_hid_input_meta_status) {
                    IOService *device=native_hid_input_allocate();
                    native_hid_input_object=(uintptr_t)device;
                    bool valid=device && device->metaCast("IOHIDDevice") && device->init();
                    native_hid_input_observed(0,valid?0:kIOReturnError);
                    bool attached=valid && device->attach(resource);
                    native_hid_input_observed(1,attached?0:kIOReturnError);
                    bool started=attached && device->start(resource);
                    if(!started) {
                        native_hid_input_observed(7,kIOReturnError);
                        if(attached)device->detach(resource);
                        OSSafeReleaseNULL(device);native_hid_input_object=0;
                    }
                    if(started) {
                        // Dedicated Consumer Control (0x0c/0x01) Built-In hardware buttons service backed by in-kernel IOHIDEventDriver.
                        IOService *buttons=native_hid_buttons_allocate();
                        bool buttonsValid=buttons && buttons->metaCast("IOHIDDevice") && buttons->init();
                        bool buttonsAttached=buttonsValid && buttons->attach(resource);
                        bool buttonsStarted=buttonsAttached && buttons->start(resource);
                        if(buttonsStarted) {
                            native_hid_set_buttons_delegated(device,true);
                        } else {
                            printf("NEZHA KEYS HID: dedicated buttons device failed valid=%d attached=%d started=%d\n",
                                buttonsValid,buttonsAttached,buttonsStarted);
                            if(buttonsAttached)buttons->detach(resource);
                            OSSafeReleaseNULL(buttons);
                        }
                    }
                    unsigned touchHid=0;
                    unsigned split=0;
                    PE_parse_boot_argn("sheng-touch-split",&split,sizeof(split));
                    if(started && split==1 && PE_parse_boot_argn("sheng-touch-hid",&touchHid,sizeof(touchHid)) && touchHid==1) {
                        // Separate digitizer service (primary usage Digitizer/Touch Screen, Built-In).
                        IOService *touch=native_hid_touch_allocate();
                        bool touchStarted=touch && touch->metaCast("IOHIDDevice") && touch->init() && touch->attach(resource) && touch->start(resource);
                        if(!touchStarted && touch){touch->detach(resource);OSSafeReleaseNULL(touch);}
                    }
                    // The offline devices live for this bounded boot. Its
                    // service attachment and timer remain genuine live objects.
                }
            }
        }
        OSSafeReleaseNULL(resource);OSSafeReleaseNULL(match);
    }
    native_hid_stage=3;native_hid_checkpoint();
}
}
