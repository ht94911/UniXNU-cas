/* SPDX-License-Identifier: MIT */
#include "NezhaCameraMainPins.h"
#include "NezhaCameraCanoePins.h"

#include <stddef.h>

/* Stock cam-sensor0 and CCI0 master 1 pinctrl. Power timing is shared by
 * the four stock nezha OVX10500U module variants. */
enum {
    MainReset, MainLdo, MainMclk, MainSda, MainScl, MainAf,
    GpioStride = NezhaCameraGpioStride,
    GpioOutput = 1 << 1,
    GpioOutputEnable = 1 << 9,
    GpioFunction1 = 1 << 2,
    GpioConfigMask = 0x3ff,
    GpioExtendedPresent = 1 << 11,
    GpioExtendedEnable = 1 << 12,
    MclkCommand = 0,
    MclkConfig = 4,
    MclkBranch = 0x18,
    MclkUpdate = 1,
    MclkEnable = 1,
    MclkRateMask = 0x371f,
    MclkXo = 1,
};
static const unsigned pins[NezhaCameraMainPinCount] = {106, 107, 89, 111, 112, 116};
/* Live board pinctrl and pinctrl-canoe.c. No secondary AF enable on the
 * main module's GPIO116. Use the dedicated RPMh votes instead. */
static const unsigned secondary_pins[5][NezhaCameraMainPinCount]={
    [1]={3,0,91,4,5,0}, [3]={7,0,93,0,1,0}, [4]={105,113,92,109,110,0}
};
static unsigned pin_number(const struct NezhaCameraMainPins *s,unsigned index)
{
    return s->module ? secondary_pins[s->module][index] : pins[index];
}
static const uint32_t clock_off = UINT32_C(1) << 31;

static bool registers_valid(const struct NezhaCameraRegisterIo *io)
{
    return io != NULL && io->read != NULL && io->write != NULL && io->wait_ms != NULL;
}

static bool observe(const struct NezhaCameraMainPins *state, enum NezhaCameraPinStep step,
    unsigned item, unsigned value)
{
    return state->observe.before == NULL || state->observe.before(state->observe.context, step, item, value);
}

static void update(const struct NezhaCameraRegisterIo *io, uint32_t offset,
                   uint32_t mask, uint32_t value)
{
    const uint32_t before = io->read(io->context, offset);
    const uint32_t after = (before & ~mask) | value;
    if (before != after) {
        io->write(io->context, offset, after);
    }
}

static bool wait_for(const struct NezhaCameraRegisterIo *io, uint32_t offset,
                     uint32_t mask, uint32_t value)
{
    for (unsigned ms = 0; ms < 100; ++ms) {
        if ((io->read(io->context, offset) & mask) == value) {
            return true;
        }
        io->wait_ms(io->context, 1);
    }
    return (io->read(io->context, offset) & mask) == value;
}

static bool set_pin(const struct NezhaCameraRegisterIo *io, unsigned index, uint32_t control,
                    bool high, struct NezhaCameraMainPins *state)
{
    const uint32_t offset = pin_number(state,index) * GpioStride;
    state->pins_changed |= 1u << index;
    if ((control & GpioOutputEnable) != 0) {
        update(io, offset + 4, GpioOutput, high ? GpioOutput : 0);
    }
    const bool extended = (io->read(io->context, offset) & GpioExtendedPresent) != 0;
    const uint32_t mask = GpioConfigMask | (extended ? GpioExtendedEnable : 0);
    const uint32_t expected = control | (extended ? GpioExtendedEnable : 0);
    update(io, offset, mask, expected);
    return (io->read(io->context, offset) & mask) == expected &&
        ((control & GpioOutputEnable) == 0 ||
         (io->read(io->context, offset + 4) & GpioOutput) == (high ? GpioOutput : 0));
}

static bool start_pin(const struct NezhaCameraRegisterIo *io, unsigned index, uint32_t control,
    bool high, struct NezhaCameraMainPins *state)
{
    return observe(state, NezhaCameraPinDrive, pin_number(state,index), control | (high ? 1u << 16 : 0)) &&
        set_pin(io, index, control, high, state);
}

static bool restore_pin(const struct NezhaCameraRegisterIo *tlmm, unsigned pin,
                        struct NezhaCameraMainPins *state)
{
    const unsigned flag = 1u << pin;
    if ((state->pins_changed & flag) == 0) {
        return true;
    }
    const uint32_t offset = pin_number(state,pin) * GpioStride;
    const uint32_t mask = GpioConfigMask | GpioExtendedEnable;
    if ((state->pin_control[pin] & GpioOutputEnable) != 0) {
        update(tlmm, offset + 4, GpioOutput, state->pin_output[pin]);
    }
    update(tlmm, offset, mask, state->pin_control[pin] & mask);
    update(tlmm, offset + 4, GpioOutput, state->pin_output[pin]);
    if ((tlmm->read(tlmm->context, offset) & mask) != (state->pin_control[pin] & mask) ||
        (tlmm->read(tlmm->context, offset + 4) & GpioOutput) != state->pin_output[pin]) {
        return false;
    }
    state->pins_changed &= ~flag;
    return true;
}

static bool acquire_rail(const struct NezhaCameraMainRailIo *rails, enum NezhaCameraMainRail rail,
                         unsigned millivolts, struct NezhaCameraMainPins *state)
{
    if (!observe(state, NezhaCameraPinRail, (unsigned)rail, millivolts)) {
        return false;
    }
    state->rails_requested |= 1u << rail;
    return rails->acquire(rails->context, rail, millivolts);
}

static bool release_rail(const struct NezhaCameraMainRailIo *rails, enum NezhaCameraMainRail rail,
                         struct NezhaCameraMainPins *state)
{
    const unsigned flag = 1u << rail;
    if ((state->rails_requested & flag) != 0) {
        if (!rails->release(rails->context, rail)) {
            return false;
        }
        state->rails_requested &= ~flag;
    }
    return true;
}

bool nezha_camera_main_hold_reset(const struct NezhaCameraRegisterIo *tlmm,
    struct NezhaCameraMainPins *state)
{
    if (!registers_valid(tlmm) || state == NULL || state->module || state->reset_held) {
        return false;
    }
    for (unsigned i = 0; i < NezhaCameraMainPinCount; ++i) {
        const uint32_t offset = pins[i] * GpioStride;
        if (!observe(state, NezhaCameraPinRead, pins[i], offset)) {
            return false;
        }
        state->pin_control[i] = tlmm->read(tlmm->context, offset);
        const uint32_t output = tlmm->read(tlmm->context, offset + 4);
        if (state->pin_control[i] == UINT32_MAX || output == UINT32_MAX) {
            return false;
        }
        state->pin_output[i] = output & GpioOutput;
    }
    if (!observe(state, NezhaCameraPinDrive, pins[MainReset], GpioOutputEnable)) {
        return false;
    }
    state->reset_held = true;
    return set_pin(tlmm, MainReset, GpioOutputEnable, false, state);
}

static bool start_mclk(const struct NezhaCameraRegisterIo *mclk, struct NezhaCameraMainPins *state)
{
    if ((mclk->read(mclk->context, MclkCommand) & MclkUpdate) != 0) {
        return false;
    }
    const uint32_t branch = mclk->read(mclk->context, MclkBranch);
    const uint32_t config = mclk->read(mclk->context, MclkConfig) & MclkRateMask;
    if (config != MclkXo) {
        if ((branch & (clock_off | MclkEnable)) != clock_off) {
            return false;
        }
        state->mclk_config = config;
        state->mclk_rate_owned = true;
    }
    /* Shared RCGs commit their update while the root is running. */
    if ((branch & MclkEnable) == 0) {
        state->mclk_gate_owned = true;
        update(mclk, MclkBranch, MclkEnable, MclkEnable);
    }
    if (!wait_for(mclk, MclkBranch, clock_off, 0)) {
        return false;
    }
    if (state->mclk_rate_owned) {
        update(mclk, MclkConfig, MclkRateMask, MclkXo);
        update(mclk, MclkCommand, MclkUpdate, MclkUpdate);
        if (!wait_for(mclk, MclkCommand, MclkUpdate, 0) ||
            (mclk->read(mclk->context, MclkConfig) & MclkRateMask) != MclkXo) {
            return false;
        }
    }
    return true;
}

bool nezha_camera_main_start_pins(const struct NezhaCameraRegisterIo *tlmm,
    const struct NezhaCameraRegisterIo *mclk, const struct NezhaCameraMainRailIo *rails,
    struct NezhaCameraMainPins *state)
{
    if (!registers_valid(tlmm) || !registers_valid(mclk) || rails == NULL ||
        rails->acquire == NULL || rails->release == NULL || state == NULL || state->module || !state->reset_held ||
        state->running || state->mclk_rate_owned || state->mclk_gate_owned || state->rails_requested != 0) {
        return false;
    }
    if (!acquire_rail(rails, NezhaCameraMainBob2, 3296, state)) {
        return false;
    }
    tlmm->wait_ms(tlmm->context, 1);
    if (!acquire_rail(rails, NezhaCameraMainBob1, 3400, state)) {
        return false;
    }
    tlmm->wait_ms(tlmm->context, 2);
    if (!start_pin(tlmm, MainAf, GpioOutputEnable, true, state)) {
        return false;
    }
    tlmm->wait_ms(tlmm->context, 10);
    if (!observe(state, NezhaCameraPinClock, 0, 19200000) || !start_mclk(mclk, state) ||
        !start_pin(tlmm, MainMclk, GpioFunction1, false, state)) {
        return false;
    }
    tlmm->wait_ms(tlmm->context, 2);
    /* VANA, VDIG and CUSTOM1 share this one physical enable. */
    if (!start_pin(tlmm, MainLdo, GpioOutputEnable, true, state)) {
        return false;
    }
    tlmm->wait_ms(tlmm->context, 1);
    if (!acquire_rail(rails, NezhaCameraMainVio, 1800, state)) {
        return false;
    }
    tlmm->wait_ms(tlmm->context, 3);
    if (!start_pin(tlmm, MainReset, GpioOutputEnable, true, state)) {
        return false;
    }
    tlmm->wait_ms(tlmm->context, 5);
    state->running = start_pin(tlmm, MainSda, GpioFunction1, false, state) &&
        start_pin(tlmm, MainScl, GpioFunction1, false, state);
    return state->running;
}

static bool stop_mclk(const struct NezhaCameraRegisterIo *mclk, struct NezhaCameraMainPins *state)
{
    if (state->mclk_rate_owned) {
        if (!wait_for(mclk, MclkCommand, MclkUpdate, 0)) {
            return false;
        }
        const uint32_t current = mclk->read(mclk->context, MclkConfig) & MclkRateMask;
        if (current != MclkXo && current != state->mclk_config) {
            return false;
        }
        update(mclk, MclkConfig, MclkRateMask, state->mclk_config);
        update(mclk, MclkCommand, MclkUpdate, MclkUpdate);
        if (!wait_for(mclk, MclkCommand, MclkUpdate, 0) ||
            (mclk->read(mclk->context, MclkConfig) & MclkRateMask) != state->mclk_config) {
            return false;
        }
        state->mclk_rate_owned = false;
    }
    if (state->mclk_gate_owned) {
        update(mclk, MclkBranch, MclkEnable, 0);
        if (!wait_for(mclk, MclkBranch, clock_off, clock_off)) {
            return false;
        }
        state->mclk_gate_owned = false;
    }
    return true;
}

bool nezha_camera_main_restore_pins(const struct NezhaCameraRegisterIo *tlmm,
    const struct NezhaCameraRegisterIo *mclk, const struct NezhaCameraMainRailIo *rails,
    struct NezhaCameraMainPins *state)
{
    if (!registers_valid(tlmm) || !registers_valid(mclk) || rails == NULL || rails->release == NULL ||
        state == NULL || state->module || !state->reset_held || !set_pin(tlmm, MainReset, GpioOutputEnable, false, state)) {
        return false;
    }
    state->running = false;
    tlmm->wait_ms(tlmm->context, 1);
    if (!restore_pin(tlmm, MainScl, state) || !restore_pin(tlmm, MainSda, state) ||
        !release_rail(rails, NezhaCameraMainVio, state) || !restore_pin(tlmm, MainLdo, state) ||
        !stop_mclk(mclk, state) || !restore_pin(tlmm, MainMclk, state) ||
        !restore_pin(tlmm, MainAf, state)) {
        return false;
    }
    tlmm->wait_ms(tlmm->context, 1);
    if (!release_rail(rails, NezhaCameraMainBob1, state) || !release_rail(rails, NezhaCameraMainBob2, state)) {
        return false;
    }
    tlmm->wait_ms(tlmm->context, 2);
    if (!restore_pin(tlmm, MainReset, state)) {
        return false;
    }
    *state = (struct NezhaCameraMainPins){0};
    return true;
}

static bool secondary(unsigned n) { return n==1 || n==3 || n==4; }
bool nz_secondary_hold(const struct NezhaCameraRegisterIo *io,unsigned module,
    struct NezhaCameraMainPins *s)
{
    if (!registers_valid(io) || !s || !secondary(module) || s->reset_held ||
        s->pins_changed || s->module || s->running) return false;
    for (unsigned i=0;i<=MainScl;++i) {
        if (i==MainLdo && module!=4) continue;
        uint32_t off=secondary_pins[module][i]*GpioStride;
        uint32_t c=io->read(io->context,off),o=io->read(io->context,off+4);
        if (c==UINT32_MAX || o==UINT32_MAX) return false;
        s->pin_control[i]=c;
        s->pin_output[i]=o&GpioOutput;
    }
    s->module=module;
    s->reset_held=true;
    return start_pin(io,MainReset,GpioOutputEnable,false,s);
}
bool nz_secondary_pin(const struct NezhaCameraRegisterIo *io,const struct NezhaCameraRegisterIo *mclk,
    struct NezhaCameraMainPins *s,bool clock,bool active)
{
    if (!registers_valid(io) || !s || !s->reset_held || !secondary(s->module)) return false;
    if (!clock) return start_pin(io,MainReset,GpioOutputEnable,active,s);
    if (!registers_valid(mclk)) return false;
    if (active) return start_mclk(mclk,s) && start_pin(io,MainMclk,GpioFunction1,false,s);
    return stop_mclk(mclk,s) && restore_pin(io,MainMclk,s);
}
bool nz_secondary_tele_ldo(const struct NezhaCameraRegisterIo *io,struct NezhaCameraMainPins *s,bool active)
{
    return registers_valid(io) && s && s->module==4 && s->reset_held &&
        start_pin(io,MainLdo,GpioOutputEnable,active,s);
}
bool nz_secondary_gpio_bus(const struct NezhaCameraRegisterIo *io,struct NezhaCameraMainPins *s,
    struct NzGpioI2c *b,void (*wait_us)(void *,unsigned))
{
    if (!b || !wait_us || !registers_valid(io) || !s || !s->reset_held ||
        (s->module!=1 && s->module!=3)) return false;
    *b=(struct NzGpioI2c){.gpio=io,.wait_us=wait_us};
    for (unsigned i=0;i<2;i++) {
        unsigned index=i?MainScl:MainSda;
        uint32_t off=pin_number(s,index)*GpioStride;
        b->offset[i]=off;
        if (io->read(io->context,off)!=s->pin_control[index] ||
            (s->pin_control[index]&GpioOutputEnable)) return false;
    }
    /* Clear the output latches while both drivers are inputs. Record
     * both in the existing pin owner before a possible partial failure. */
    for (unsigned i=0;i<2;i++) {
        unsigned index=i?MainScl:MainSda;
        uint32_t off=b->offset[i];
        if (!start_pin(io,index,3u,false,s)) return false;
        update(io,off+4,GpioOutput,0);
        b->released[i]=io->read(io->context,off);
        if ((b->released[i]&GpioConfigMask)!=3 || (io->read(io->context,off+4)&GpioOutput)) return false;
    }
    nz_wire_pause(b);
    return nz_wire_level(b,NzClockLine) && nz_wire_level(b,NzData);
}
bool nz_secondary_clock_live(const struct NezhaCameraRegisterIo *io,
    const struct NezhaCameraMainPins *s)
{
    /* running belongs to the OVX enable sequence only. A secondary
     * may inherit an enabled branch, so ownership bits alone do not
     * establish its current state. Read its actual mux and gate. */
    if (!s || !s->reset_held || !secondary(s->module) || !(s->pins_changed&(1u<<MainMclk)) ||
        !registers_valid(io)) return false;
    const uint32_t cmd=io->read(io->context,MclkCommand);
    const uint32_t cfg=io->read(io->context,MclkConfig);
    const uint32_t gate=io->read(io->context,MclkBranch);
    return !(cmd&MclkUpdate) && (cfg&MclkRateMask)==MclkXo &&
        (gate&(clock_off|MclkEnable))==MclkEnable;
}
bool nz_secondary_bus_mux(const struct NezhaCameraRegisterIo *io,struct NezhaCameraMainPins *s)
{
    return registers_valid(io) && s && s->reset_held && secondary(s->module) &&
        start_pin(io,MainSda,GpioFunction1,false,s) && start_pin(io,MainScl,GpioFunction1,false,s);
}
bool nz_secondary_restore(const struct NezhaCameraRegisterIo *io,struct NezhaCameraMainPins *s)
{
    if (!registers_valid(io) || !s || !s->reset_held || !secondary(s->module) ||
        s->mclk_rate_owned || s->mclk_gate_owned) return false;
    if (!restore_pin(io,MainScl,s) || !restore_pin(io,MainSda,s) ||
        !restore_pin(io,MainMclk,s) || !restore_pin(io,MainLdo,s) || !restore_pin(io,MainReset,s))
        return false;
    *s=(struct NezhaCameraMainPins){0};
    return true;
}
