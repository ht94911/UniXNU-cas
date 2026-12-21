/* SPDX-License-Identifier: MIT
 * nezha PMH0101 at SPMI0 0x1:ee00. Masks from live DTS and register fields
 * verified against leds-qcom-flash.ko (6a6c43ab3ef7), Linux fc30e54174d2
 * leds-qcom-flash.c. Readback/fault latch follows ios-hyper torch.c.
 * No trim, boost, clamp, IRQ, calibration or thermal threshold writes. */
#include "NezhaCameraFlash.h"
#include "../cpu/NezhaCpu27Policy.h"
enum {
    FlashPpid=0x1ee, Type=4, Subtype=5, Status1=6, Status2=7, Status3=9,
    Timer=0x3e, Target=0x42, Enable=0x46, Resolution=0x49, Strobe=0x4a, Channels=0x4e
};
static bool read_byte(struct NzLight *l,uint8_t reg,uint8_t *out)
{
    return l->channel.bus==0 && l->channel.ppid==FlashPpid &&
        !sm8850_spmi_v8_read(l->bus,&l->channel,reg,out,1);
}
static bool matches(struct NzLight *l,uint8_t reg,uint8_t value,uint8_t mask)
{
    uint8_t v;
    return read_byte(l,reg,&v) && (v&mask)==value;
}
static bool store(struct NzLight *l,uint8_t reg,uint8_t v)
{
    if (!l->probed || l->channel.bus || l->channel.ppid!=FlashPpid) return false;
    if (reg!=Enable && reg!=Channels && reg!=Resolution &&
        !(reg>=Timer && reg<Target+4) && !(reg>=Strobe && reg<Strobe+4)) return false;
    if (l->fault && (v || (reg!=Channels && reg!=Enable))) return false;
    return !sm8850_spmi_v8_write(l->bus,&l->channel,reg,&v,1);
}
static bool change(struct NzLight *l,uint8_t reg,uint8_t mask,uint8_t v)
{
    uint8_t old;
    if ((v&~mask) || !read_byte(l,reg,&old)) return false;
    return store(l,reg,(old&~mask)|v) && matches(l,reg,v,mask);
}
bool nz_light_thermal_permits(uint32_t stage,int32_t cc,uint64_t last,uint64_t now)
{
    if (!last || last>now || now-last>10000 || cc<0 || stage>=NZ27_BAT_STAGES-1) return false;
    /* A fresh gauge sample may precede the governor tick. Never miss a
     * rise, or override the governor's hold while the device cools. */
    return nz27_bat_stage_next(stage,cc,true,0)<NZ27_BAT_STAGES-1;
}
static bool pmic_safe(struct NzLight *l)
{
    return matches(l,Status1,0,0x55) &&
        matches(l,Status2,0,0x7f) && matches(l,Status3,0,0x55);
}
bool nz_light_probe(struct NzLight *l,Sm8850SpmiV8 *bus)
{
    if (!l || !bus || l->probed || l->fault || l->armed) return false;
    l->bus=bus;
    if (sm8850_spmi_v8_find(bus,0,FlashPpid,&l->channel) ||
        sm8850_spmi_v8_owns(bus,&l->channel) ||
        !matches(l,Type,0x18,255) || !matches(l,Subtype,7,255) ||
        !matches(l,Enable,0,0x80) || !matches(l,Channels,0,15)) return false;
    l->probed=true;
    return true;
}
bool nz_light_off(struct NzLight *l)
{
    if (!l || !l->probed) return false;
    if (!l->armed) return true;
    /* Neither write is contingent on a successful read or on the other
     * write. The hardware timer remains armed on an uncertain bus. */
    bool a=store(l,Channels,0);
    bool b=store(l,Enable,0);
    bool dark=matches(l,Channels,0,15) && matches(l,Enable,0,0x80);
    if (!a || !b || !dark) l->fault=true;
    if (dark) {
        l->armed=false; l->level=0; l->owner=NzLightIdle; l->deadline=0;
    }
    return dark && a && b;
}
bool nz_light_tick(struct NzLight *l,uint64_t now,bool permitted)
{
    if (!l || !l->probed) return false;
    if (!l->armed) return !l->fault;
    /* The PMIC can already have ended a pulse at its programmed
     * deadline. Check all fault flags, then verify the off state. */
    if (!pmic_safe(l)) l->fault=true;
    if (now<l->deadline && (!matches(l,Channels,(uint8_t)l->mask,15) ||
        !matches(l,Enable,128,128))) l->fault=true;
    if (!permitted) {
        (void)nz_light_off(l);
        return false;
    }
    if (l->fault || now>=l->deadline) return nz_light_off(l) && !l->fault;
    return true;
}
bool nz_light_set(struct NzLight *l,enum NzLightUser user,enum NzEmitter mask,
    unsigned level,unsigned duration_ms,uint64_t now,bool permitted)
{
    if (!l || !l->probed || user<NzControlCenter || user>NzPhotoPulse ||
        (l->armed && user!=l->owner)) return false;
    if (!level) return nz_light_off(l);
    const bool pulse=user==NzPhotoPulse;
    if (level>1000 || (mask!=NzWhite && mask!=NzYellow && mask!=NzBoth) ||
        l->fault || now<l->cooldown || now>UINT64_MAX-32000 ||
        (pulse && (duration_ms<10 || duration_ms>120 || duration_ms%10)) ||
        (!pulse && duration_ms)) return false;
    /* A thermal rejection is transient. Never turn it into a PMIC
     * fault or restore the light automatically after cooling. */
    if (!permitted) {
        if (l->armed) (void)nz_light_tick(l,now,false);
        return false;
    }
    if (l->armed) {
        if (pulse || l->mask!=(unsigned)mask || !nz_light_tick(l,now,permitted) || !l->armed)
            return false;
        if (l->level==level) return true;
    }
    if (!pmic_safe(l)) { l->fault=true; (void)nz_light_off(l); return false; }
    unsigned count=mask==NzBoth?4:2;
    /* Initial limits across all lit channels: 100 mA torch, 250 mA pulse.
     * Torch 5 mA steps, flash 12.5 mA. Limits are below the stock DT caps. */
    unsigned steps=level*20/(1000*count);
    uint8_t code=(uint8_t)(steps?steps-1:0);
    if (!l->armed) {
        if (!matches(l,Channels,0,15) || !matches(l,Enable,0,128)) return false;
        l->armed=true; l->owner=user; l->mask=mask;
        l->deadline=now+(pulse?duration_ms:30000);
        if (pulse) l->cooldown=now+1000;
    }
    /* PMH0101 subtype 7. Match qcom_flash_strobe_set and
     * qcom_flash_led_brightness_set. Outputs are still disabled when
     * programming the current, resolution and safety timer. */
    for (unsigned i=0;i<4;++i) if (mask&(1u<<i))
        if (!change(l,(uint8_t)(Target+i),127,code)) goto fault;
    if (!change(l,Resolution,(uint8_t)mask,pulse?0:(uint8_t)mask)) goto fault;
    for (unsigned i=0;i<4;++i) if (mask&(1u<<i))
        if (!change(l,(uint8_t)(Timer+i),255,pulse?(uint8_t)(128+duration_ms/10):0)) goto fault;
    if (!change(l,Enable,128,128)) goto fault;
    for (unsigned i=0;i<4;++i) if (mask&(1u<<i))
        if (!change(l,(uint8_t)(Strobe+i),127,1)) goto fault;
    if (!change(l,Channels,15,(uint8_t)mask)) goto fault;
    l->level=level;
    return true;
fault:
    l->fault=true;
    (void)nz_light_off(l);
    return false;
}
