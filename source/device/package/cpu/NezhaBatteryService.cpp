// SPDX-License-Identifier: BSD-2-Clause-Patent
// nezha battery as iOS reads it (nezha-battery=2): an IOPMPowerSource whose values come from NezhaBattery.c (the
// bq27z561 gauge). Shape of UniXNU-sheng package/ShengBattery.cpp (IOPMPowerSource on the platform, published after
// the first reading, updateStatus on every change; powerd reads CurrentCapacity/MaxCapacity, IsCharging,
// ExternalConnected) with sheng's BatteryProbe.cpp registration (the static initializer is staged late by
// scripts/nezha-cpu.py and run between OSMetaClass::preModLoad and postModLoad). A 10 s timer on its own work loop
// polls the reading sequence; the gauge thread never calls into IOKit.
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include "NezhaBattery.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void nezha_battery_static_init(void) __asm__("__GLOBAL__sub_I_NezhaBatteryService.cpp");
// [0] stage (1 registered, 2 attached, 3 published; negative: failed step), [1] updates, [2] last percent
extern "C" {volatile int32_t nezha_battery_service_stats[4];}

class NezhaBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(NezhaBattery)
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *timer = nullptr;
    uint32_t seen = 0;
    bool published = false;

    void number(const char *key, int value) {
        const OSSymbol *symbol = OSSymbol::withCString(key);
        OSNumber *n = OSNumber::withNumber((unsigned long long)(long long)value, 32);
        if (symbol && n) setPSProperty(symbol, n);
        OSSafeReleaseNULL(n);
        OSSafeReleaseNULL(symbol);
    }
    void flag(const char *key, bool value) {
        const OSSymbol *symbol = OSSymbol::withCString(key);
        if (symbol) setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(symbol);
    }
    void apply(const nezha_battery &b) {
        setBatteryInstalled(true);
        setExternalConnected(b.external);
        setExternalChargeCapable(b.external);
        setIsCharging(b.charging);
        flag("FullyCharged", b.full);
        setAtCriticalLevel(!b.external && b.percent <= 2);
        setCurrentCapacity((unsigned)b.percent);
        setMaxCapacity(100);
        setVoltage((unsigned)b.voltage_mv);
        setAmperage(b.current_ma);
        if (b.cycles > 0) setCycleCount((unsigned)b.cycles);
        setTimeRemaining(0xffff);
        number("Temperature", b.temperature_c10 * 10);   // hundredths of a degree, as AppleSmartBattery
        number("AppleRawCurrentCapacity", b.remaining_mah);
        number("AppleRawMaxCapacity", b.full_mah);
        number("NominalChargeCapacity", b.full_mah);
        number("DesignCapacity", b.design_mah);
        number("InstantAmperage", b.current_ma);
        flag("AppleRawExternalConnected", b.external);
        number("NezhaBatteryPercent", b.percent);
        nezha_battery_service_stats[1] = nezha_battery_service_stats[1] + 1;
        nezha_battery_service_stats[2] = b.percent;
        if (!published) {
            published = true;
            registerService();
            nezha_battery_service_stats[0] = 3;
        }
        updateStatus();
    }
    static void tick(OSObject *owner, IOTimerEventSource *sender) {
        NezhaBattery *self = OSDynamicCast(NezhaBattery, owner);
        if (!self) return;
        nezha_battery b;
        uint32_t seq = 0;
        if (nezha_battery_get(&b, &seq) && seq != self->seen) {
            self->seen = seq;
            self->apply(b);
        }
        sender->setTimeoutMS(10000);
    }

public:
    bool startBattery() {
        loop = IOWorkLoop::workLoop();
        timer = IOTimerEventSource::timerEventSource(this, &NezhaBattery::tick);
        if (!loop || !timer || loop->addEventSource(timer) != kIOReturnSuccess) return false;
        timer->setTimeoutMS(10);
        return true;
    }
};
OSDefineMetaClassAndStructors(NezhaBattery, IOPMPowerSource)

// Called once by NezhaBattery.c after the first good reading.
extern "C" void nezha_battery_service_start(void) {
    if (nezha_battery_service_stats[0]) return;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {nezha_battery_service_stats[0] = -10; return;}
    nezha_battery_static_init();
    if (OSMetaClass::postModLoad(handle)) {nezha_battery_service_stats[0] = -11; return;}
    nezha_battery_service_stats[0] = 1;
    NezhaBattery *battery = OSTypeAlloc(NezhaBattery);
    if (!battery || !battery->init() || !battery->attach(IOService::getPlatform())) {
        if (battery) battery->release();
        nezha_battery_service_stats[0] = -1;
        return;
    }
    nezha_battery_service_stats[0] = 2;
    if (!battery->startBattery()) {
        nezha_battery_service_stats[0] = -2;
        battery->detach(IOService::getPlatform());
    }
    battery->release();
}
