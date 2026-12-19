/* SPDX-License-Identifier: MIT */
#include "NezhaCameraCamcc.h"

#include <stddef.h>

/* The C1 GDSC/AHB sequence follows the same-device probe at
 * u0er ed8978ac0087. C2 uses the stock Canoe clock topology. */
enum {
    CamccTopGdsc = 0x21334,
    CamccTopStatus = 0x21338,
    CamccCoreAhb = 0x21348,
    CamccCpasAhb = 0x2137c,
    CamccCci0Command = 0x21250,
    CamccCci0Config = 0x21254,
    CamccCci0 = 0x21268,
    CamccPll0Mode = 0x0000,
    CamccPll0Opmode = 0x0004,
    CamccPll0L = 0x0010,
    CamccPll0Alpha = 0x0014,
    CamccPll0User = 0x0018,
    CamccCollapse = 1,
    CamccRetain = 1 << 11,
    CamccPowerDown = 1 << 15,
    CamccPowerUp = 1 << 16,
    CamccEnable = 1,
    CamccUpdate = 1,
    CamccRateMask = 0x371f, /* source, HID and fractional mode */
    CamccTimeoutMs = 100,
    BranchFsmOn = 2,
    OwnTop = 1,
    OwnRetain = 2,
    OwnCoreAhb = 4,
    OwnCpasAhb = 8,
    OwnCci0 = 16,
};
static const uint32_t clock_off = UINT32_C(1) << 31;
static const uint32_t pll_locked = UINT32_C(1) << 31;
enum { PllResetN = 4, PllOut = 1, PllRun = 1, PllVoteRun = 1 << 25 };
enum { PllOutputs = 7, PllRateUserMask = 0x3fc00 };
static const uint32_t pll0_registers[] = {0x10, 0x14, 0x20, 0x24, 0x28, 0x18, 0x1c};
/* Same-device w29 and the actual020 readback use the Taycan calibration
 * field at [23:16]. [31:24] is not retained by this CAMCC PLL instance. */
static const uint32_t pll0_config[] = {
    0x0044003e, 0x8000, 0x25c400e7, 0x0a8062e0, 0xf51dea20, 0x840f, 2
};
static const uint32_t pll0_masks[] = {
    0x00ffffff, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX
};

static bool io_valid(const struct NezhaCameraRegisterIo *io)
{
    return io != NULL && io->read != NULL && io->write != NULL && io->wait_ms != NULL;
}

static void change_bits(const struct NezhaCameraRegisterIo *io,
                        uint32_t offset, uint32_t mask, uint32_t value)
{
    const uint32_t current = io->read(io->context, offset);
    const uint32_t next = (current & ~mask) | value;
    if (current != next) {
        io->write(io->context, offset, next);
    }
}

static bool wait_bits(const struct NezhaCameraRegisterIo *io,
                      uint32_t offset, uint32_t mask, uint32_t value)
{
    for (unsigned ms = 0; ms <= CamccTimeoutMs; ++ms) {
        const uint32_t observed = io->read(io->context, offset);
        if (observed != UINT32_MAX && (observed & mask) == value) {
            return true;
        }
        if (ms < CamccTimeoutMs) {
            io->wait_ms(io->context, 1);
        }
    }
    return false;
}

/* Stock GCC permanent CAM AHB/XO and MCLK AHB, then CPAS HF/SF AXI.
 * AXI has BRANCH_HALT_SKIP; a gate request is not a DMA-ready check. */
static const uint32_t gcc_interfaces[] = {0x26004, 0x2603c, 0xa0004, 0x26014, 0x26028};
/* Stock CAMCC probe retains CAMNOC DCD XO, DRV AHB/XO, GDSC and sleep. */
static const uint32_t camcc_interfaces[] = {0x21308, 0x21398, 0x21390, 0x21364, 0x21368};

static bool interfaces_valid(const struct NezhaCameraGccIo *gcc,
    const struct NezhaCameraRegisterIo *camcc, const struct NezhaCameraInterfaces *interfaces)
{
    return gcc && gcc->read && gcc->update && io_valid(camcc) && interfaces;
}

enum NezhaCameraCamccStatus nezha_camera_interfaces_start(
    const struct NezhaCameraGccIo *gcc, const struct NezhaCameraRegisterIo *camcc,
    struct NezhaCameraInterfaces *interfaces)
{
    if (!interfaces_valid(gcc, camcc, interfaces)) {
        return NezhaCameraCamccInvalid;
    }
    if (interfaces->ready || interfaces->gcc_owned || interfaces->camcc_owned) {
        return NezhaCameraCamccBusy;
    }
    for (unsigned i = 0; i < sizeof(gcc_interfaces) / sizeof(gcc_interfaces[0]); ++i) {
        const uint32_t offset = gcc_interfaces[i];
        interfaces->failed_offset = offset;
        const uint32_t previous = gcc->read(gcc->context, offset);
        if (previous == UINT32_MAX) {
            return NezhaCameraCamccSource;
        }
        if (!(previous & CamccEnable)) {
            interfaces->gcc_owned |= 1u << i;
            if (!gcc->update(gcc->context, offset, true)) {
                return NezhaCameraCamccSource;
            }
        }
    }
    for (unsigned i = 0; i < sizeof(camcc_interfaces) / sizeof(camcc_interfaces[0]); ++i) {
        const uint32_t offset = camcc_interfaces[i];
        interfaces->failed_offset = offset;
        const uint32_t previous = camcc->read(camcc->context, offset);
        if (previous == UINT32_MAX) {
            return NezhaCameraCamccSource;
        }
        if (!(previous & CamccEnable)) {
            interfaces->camcc_owned |= 1u << i;
            camcc->write(camcc->context, offset, previous | CamccEnable);
            if (!wait_bits(camcc, offset, CamccEnable, CamccEnable)) {
                return NezhaCameraCamccTimeout;
            }
        }
    }
    interfaces->ready = true;
    interfaces->failed_offset = 0;
    return NezhaCameraCamccOk;
}

enum NezhaCameraCamccStatus nezha_camera_interfaces_stop(
    const struct NezhaCameraGccIo *gcc, const struct NezhaCameraRegisterIo *camcc,
    struct NezhaCameraInterfaces *interfaces, bool consumers_quiescent)
{
    if (!interfaces_valid(gcc, camcc, interfaces)) {
        return NezhaCameraCamccInvalid;
    }
    if (!consumers_quiescent) {
        return NezhaCameraCamccBusy;
    }
    interfaces->ready = false;
    for (unsigned i = sizeof(camcc_interfaces) / sizeof(camcc_interfaces[0]); i != 0; --i) {
        const unsigned bit = 1u << (i - 1);
        if (interfaces->camcc_owned & bit) {
            const uint32_t offset = camcc_interfaces[i - 1];
            const uint32_t current = camcc->read(camcc->context, offset);
            if (current == UINT32_MAX) {
                return NezhaCameraCamccSource;
            }
            camcc->write(camcc->context, offset, current & ~(uint32_t)CamccEnable);
            if (!wait_bits(camcc, offset, CamccEnable, 0)) {
                return NezhaCameraCamccTimeout;
            }
            interfaces->camcc_owned &= ~bit;
        }
    }
    for (unsigned i = sizeof(gcc_interfaces) / sizeof(gcc_interfaces[0]); i != 0; --i) {
        const unsigned bit = 1u << (i - 1);
        if (interfaces->gcc_owned & bit) {
            if (!gcc->update(gcc->context, gcc_interfaces[i - 1], false)) {
                return NezhaCameraCamccSource;
            }
            interfaces->gcc_owned &= ~bit;
        }
    }
    return NezhaCameraCamccOk;
}

static enum NezhaCameraCamccStatus pll0_error(struct NezhaCameraPll0Lease *lease,
    enum NezhaCameraCamccStatus status, uint32_t offset, uint32_t value)
{
    lease->failed_offset = offset;
    lease->failed_value = value;
    return status;
}

enum NezhaCameraCamccStatus nezha_camera_camcc_acquire_pll0(
    const struct NezhaCameraRegisterIo *io, struct NezhaCameraPll0Lease *lease)
{
    if (!io_valid(io) || lease == NULL) {
        return NezhaCameraCamccInvalid;
    }
    if (lease->owned || lease->ready || lease->outputs_owned) {
        return NezhaCameraCamccBusy;
    }
    struct NezhaCameraPll0Lease next = {
        .mode_before = io->read(io->context, CamccPll0Mode),
        .opmode_before = io->read(io->context, CamccPll0Opmode),
    };
    if (next.mode_before == UINT32_MAX)
        return pll0_error(lease, NezhaCameraCamccSource, CamccPll0Mode, next.mode_before);
    if (next.opmode_before > PllRun)
        return pll0_error(lease, NezhaCameraCamccSource, CamccPll0Opmode, next.opmode_before);
    for (unsigned i = 0; i < 7; ++i) {
        next.saved[i] = io->read(io->context, pll0_registers[i]);
        if (next.saved[i] == UINT32_MAX) {
            return pll0_error(lease, NezhaCameraCamccSource, pll0_registers[i], next.saved[i]);
        }
    }
    const bool rate_matches = (next.saved[0] & 0xffffu) == 0x3e &&
        next.saved[1] == 0x8000 && (next.saved[5] & PllRateUserMask) == 0x8400u;
    if (next.opmode_before == PllRun || (next.mode_before & PllOut) != 0) {
        if (!rate_matches)
            return pll0_error(lease, NezhaCameraCamccBusy,
                (next.saved[0] & 0xffffu) != 0x3e ? CamccPll0L :
                next.saved[1] != 0x8000 ? CamccPll0Alpha : CamccPll0User,
                (next.saved[0] & 0xffffu) != 0x3e ? next.saved[0] :
                next.saved[1] != 0x8000 ? next.saved[1] : next.saved[5]);
        /* Stock trion_pll_is_enabled (Taycan ops alias) reads RUN and
         * global OUTCTRL. A borrowed, running PLL is never reconfigured
         * or forced through a new lock/calibration sequence. */
        if (next.opmode_before != PllRun || (next.mode_before & (PllResetN | PllOut)) != (PllResetN | PllOut))
            return pll0_error(lease, NezhaCameraCamccBusy, CamccPll0Mode, next.mode_before);
        *lease = next;
        lease->outputs_owned = PllOutputs & ~next.saved[5];
        if (lease->outputs_owned) {
            change_bits(io, CamccPll0User, lease->outputs_owned, lease->outputs_owned);
            const uint32_t observed = io->read(io->context, CamccPll0User);
            if (observed == UINT32_MAX || (observed & PllOutputs) != PllOutputs)
                return pll0_error(lease, NezhaCameraCamccSource, CamccPll0User, observed);
        }
        lease->ready = true;
        return NezhaCameraCamccOk;
    }
    if ((next.saved[5] & PllVoteRun) != 0)
        return pll0_error(lease, NezhaCameraCamccSource, CamccPll0User, next.saved[5]);
    if ((next.mode_before & ((1u << 20) | pll_locked)) != 0)
        return pll0_error(lease, NezhaCameraCamccSource, CamccPll0Mode, next.mode_before);
    if ((next.saved[0] & 0xffffu) != 0 && !rate_matches)
        return pll0_error(lease, NezhaCameraCamccSource,
            (next.saved[0] & 0xffffu) != 0x3e ? CamccPll0L :
            next.saved[1] != 0x8000 ? CamccPll0Alpha : CamccPll0User,
            (next.saved[0] & 0xffffu) != 0x3e ? next.saved[0] :
            next.saved[1] != 0x8000 ? next.saved[1] : next.saved[5]);

    next.owned = true;
    *lease = next;
    if ((next.saved[0] & 0xffffu) == 0) {
        change_bits(io, CamccPll0Mode, PllResetN, 0);
        lease->configured = true;
        for (unsigned i = 0; i < 7; ++i) {
            io->write(io->context, pll0_registers[i], pll0_config[i]);
        }
        for (unsigned i = 0; i < 7; ++i) {
            const uint32_t observed = io->read(io->context, pll0_registers[i]);
            if (observed == UINT32_MAX || (observed & pll0_masks[i]) != (pll0_config[i] & pll0_masks[i])) {
                return pll0_error(lease, NezhaCameraCamccSource, pll0_registers[i],
                    observed);
            }
        }
    }
    /* The stock configure path enables USER_CTL[2:0] even when an
     * existing L value causes it to skip the rate/config writes. */
    lease->outputs_owned = PllOutputs & ~next.saved[5];
    change_bits(io, CamccPll0User, PllOutputs, PllOutputs);
    const uint32_t outputs = io->read(io->context, CamccPll0User);
    if (outputs == UINT32_MAX || (outputs & PllOutputs) != PllOutputs)
        return pll0_error(lease, NezhaCameraCamccSource, CamccPll0User, outputs);
    change_bits(io, CamccPll0Mode, PllResetN, PllResetN);
    io->write(io->context, CamccPll0Opmode, PllRun);
    if (!wait_bits(io, CamccPll0Mode, pll_locked, pll_locked)) {
        return pll0_error(lease, NezhaCameraCamccTimeout, CamccPll0Mode,
            io->read(io->context, CamccPll0Mode));
    }
    change_bits(io, CamccPll0Mode, PllOut, PllOut);
    const uint32_t running = io->read(io->context, CamccPll0Mode);
    if (running == UINT32_MAX || (running & (pll_locked | PllResetN | PllOut)) !=
        (pll_locked | PllResetN | PllOut) || io->read(io->context, CamccPll0Opmode) != PllRun) {
        return pll0_error(lease, NezhaCameraCamccSource, CamccPll0Mode, running);
    }
    lease->ready = true;
    return NezhaCameraCamccOk;
}

enum NezhaCameraCamccStatus nezha_camera_camcc_release_pll0(
    const struct NezhaCameraRegisterIo *io, struct NezhaCameraPll0Lease *lease,
    bool consumers_quiescent)
{
    if (!io_valid(io) || lease == NULL) {
        return NezhaCameraCamccInvalid;
    }
    if (!consumers_quiescent) {
        return NezhaCameraCamccBusy;
    }
    if (lease->owned) {
        change_bits(io, CamccPll0Mode, PllOut, 0);
        io->write(io->context, CamccPll0Opmode, 0);
        change_bits(io, CamccPll0Mode, PllResetN, 0);
        if (!wait_bits(io, CamccPll0Mode, pll_locked | PllOut | PllResetN, 0) ||
            io->read(io->context, CamccPll0Opmode) != 0) {
            return NezhaCameraCamccTimeout;
        }
        if (lease->configured) {
            for (unsigned i = 0; i < 7; ++i) {
                io->write(io->context, pll0_registers[i], lease->saved[i]);
            }
            for (unsigned i = 0; i < 7; ++i) {
                const uint32_t observed = io->read(io->context, pll0_registers[i]);
                if (observed == UINT32_MAX || (observed & pll0_masks[i]) != (lease->saved[i] & pll0_masks[i])) {
                    return NezhaCameraCamccSource;
                }
            }
        }
        change_bits(io, CamccPll0Mode, PllResetN, lease->mode_before & PllResetN);
        if (!wait_bits(io, CamccPll0Mode, PllResetN, lease->mode_before & PllResetN)) {
            return NezhaCameraCamccTimeout;
        }
    }
    if (lease->outputs_owned && !lease->configured) {
        const uint32_t observed = io->read(io->context, CamccPll0User);
        if (observed == UINT32_MAX) return NezhaCameraCamccSource;
        change_bits(io, CamccPll0User, lease->outputs_owned, lease->saved[5] & lease->outputs_owned);
        if (!wait_bits(io, CamccPll0User, lease->outputs_owned, lease->saved[5] & lease->outputs_owned))
            return NezhaCameraCamccTimeout;
    }
    /* Preserve the first failure for the existing resource-detail report
     * after successful cleanup, without retaining a released resource. */
    *lease = (struct NezhaCameraPll0Lease){.failed_offset = lease->failed_offset,
        .failed_value = lease->failed_value};
    return NezhaCameraCamccOk;
}

static bool enable_branch(const struct NezhaCameraRegisterIo *io,
                          struct NezhaCameraCamccLease *lease,
                          uint32_t offset, unsigned owned_bit, bool has_halt)
{
    if ((io->read(io->context, offset) & CamccEnable) == 0) {
        lease->enabled_by_us |= owned_bit;
        change_bits(io, offset, CamccEnable, CamccEnable);
    }
    /* clk_branch_wait uses a delay for BRANCH_HALT_DELAY. The normal
     * branch2 path polls CLK_OFF/NOC_FSM, independently of enable readback. */
    if (!has_halt) {
        io->wait_ms(io->context, 1);
        return true;
    }
    for (unsigned ms = 0; ms <= CamccTimeoutMs; ++ms) {
        const uint32_t value = io->read(io->context, offset);
        if (value != UINT32_MAX && ((value & clock_off) == 0 || ((value >> 28) & 7u) == BranchFsmOn)) {
            return true;
        }
        if (ms < CamccTimeoutMs) {
            io->wait_ms(io->context, 1);
        }
    }
    return false;
}

enum NezhaCameraCamccStatus nezha_camera_camcc_acquire_top(
    const struct NezhaCameraRegisterIo *io, struct NezhaCameraCamccLease *lease)
{
    if (!io_valid(io) || lease == NULL) {
        return NezhaCameraCamccInvalid;
    }
    if (lease->top_ready || lease->enabled_by_us != 0 || lease->cci_rate_owned) {
        return NezhaCameraCamccBusy;
    }

    const uint32_t power = io->read(io->context, CamccTopStatus);
    if (power == UINT32_MAX) {
        return NezhaCameraCamccBusy;
    }
    /* CFG_GDSCR completion flags are polled independently, as in gdsc.c.
     * A completed up transition may coexist with the down-complete flag. */
    if ((power & CamccPowerUp) == 0) {
        if ((power & CamccPowerDown) == 0) {
            return NezhaCameraCamccBusy;
        }
        if ((io->read(io->context, CamccTopGdsc) & CamccCollapse) == 0) {
            return NezhaCameraCamccBusy;
        }
        lease->enabled_by_us |= OwnTop;
        change_bits(io, CamccTopGdsc, CamccCollapse, 0);
        if (!wait_bits(io, CamccTopStatus, CamccPowerUp, CamccPowerUp)) {
            return NezhaCameraCamccTimeout;
        }
        io->wait_ms(io->context, 1);
        if ((io->read(io->context, CamccTopGdsc) & CamccRetain) == 0) {
            lease->enabled_by_us |= OwnRetain;
            change_bits(io, CamccTopGdsc, CamccRetain, CamccRetain);
        }
    }

    if (!enable_branch(io, lease, CamccCoreAhb, OwnCoreAhb, false) ||
        !enable_branch(io, lease, CamccCpasAhb, OwnCpasAhb, true)) {
        return NezhaCameraCamccTimeout;
    }
    lease->top_ready = true;
    return NezhaCameraCamccOk;
}

enum NezhaCameraCamccStatus nezha_camera_camcc_select_cci0_rate(
    const struct NezhaCameraRegisterIo *io, struct NezhaCameraCamccLease *lease,
    uint32_t rate_hz)
{
    if (!io_valid(io) || lease == NULL || !lease->top_ready) {
        return NezhaCameraCamccInvalid;
    }
    if (lease->cci_rate_owned || (io->read(io->context, CamccCci0Command) & CamccUpdate) != 0) {
        return NezhaCameraCamccBusy;
    }

    uint32_t fields;
    if (rate_hz == 19200000) {
        fields = 0x001;
    } else if (rate_hz == 37500000) {
        /* Same-device w29 operating values. A matching PLL0 supplies
         * 600 MHz on OUT_EVEN and CCI0 divides that by 16. */
        if ((io->read(io->context, CamccPll0Mode) & 5u) != 5u ||
            (io->read(io->context, CamccPll0Opmode) & 1u) == 0 ||
            (io->read(io->context, CamccPll0L) & 0xffffu) != 0x3eu ||
            io->read(io->context, CamccPll0Alpha) != 0x8000u ||
            io->read(io->context, CamccPll0User) != 0x840fu) {
            return NezhaCameraCamccSource;
        }
        fields = 0x21f;
    } else {
        return NezhaCameraCamccInvalid;
    }

    const uint32_t before = io->read(io->context, CamccCci0Config) & CamccRateMask;
    if (before == fields) {
        return NezhaCameraCamccOk;
    }
    if ((io->read(io->context, CamccCci0) & (CamccEnable | clock_off)) != clock_off) {
        return NezhaCameraCamccBusy;
    }

    /* clk_rcg2_shared commits the new configuration with a running root.
     * This branch was off and belongs to this lease until restoration. */
    if (!enable_branch(io, lease, CamccCci0, OwnCci0, true)) {
        return NezhaCameraCamccTimeout;
    }

    lease->cci_rate_owned = true;
    lease->cci_config_before = before;
    lease->cci_config_installed = fields;
    change_bits(io, CamccCci0Config, CamccRateMask, fields);
    change_bits(io, CamccCci0Command, CamccUpdate, CamccUpdate);
    if (!wait_bits(io, CamccCci0Command, CamccUpdate, 0) ||
        (io->read(io->context, CamccCci0Config) & CamccRateMask) != fields) {
        return NezhaCameraCamccTimeout;
    }
    return NezhaCameraCamccOk;
}

enum NezhaCameraCamccStatus nezha_camera_camcc_enable_cci0(
    const struct NezhaCameraRegisterIo *io, struct NezhaCameraCamccLease *lease)
{
    if (!io_valid(io) || lease == NULL || !lease->top_ready) {
        return NezhaCameraCamccInvalid;
    }
    return enable_branch(io, lease, CamccCci0, OwnCci0, true) ?
        NezhaCameraCamccOk : NezhaCameraCamccTimeout;
}

static bool disable_owned_branch(const struct NezhaCameraRegisterIo *io,
                                 struct NezhaCameraCamccLease *lease,
                                 uint32_t offset, unsigned owned_bit, bool has_halt)
{
    if ((lease->enabled_by_us & owned_bit) == 0) {
        return true;
    }
    change_bits(io, offset, CamccEnable, 0);
    if (!has_halt) {
        io->wait_ms(io->context, 1);
    } else if (!wait_bits(io, offset, clock_off, clock_off)) {
        return false;
    }
    lease->enabled_by_us &= ~owned_bit;
    return true;
}

enum NezhaCameraCamccStatus nezha_camera_camcc_release_cci0(
    const struct NezhaCameraRegisterIo *io, struct NezhaCameraCamccLease *lease)
{
    if (!io_valid(io) || lease == NULL) {
        return NezhaCameraCamccInvalid;
    }
    if (lease->cci_rate_owned) {
        if ((lease->enabled_by_us & OwnCci0) == 0) {
            return NezhaCameraCamccBusy;
        }
        if (!wait_bits(io, CamccCci0Command, CamccUpdate, 0)) {
            return NezhaCameraCamccTimeout;
        }
        const uint32_t current = io->read(io->context, CamccCci0Config) & CamccRateMask;
        if (current != lease->cci_config_installed && current != lease->cci_config_before) {
            return NezhaCameraCamccBusy;
        }
        if (current != lease->cci_config_before) {
            change_bits(io, CamccCci0Config, CamccRateMask, lease->cci_config_before);
            change_bits(io, CamccCci0Command, CamccUpdate, CamccUpdate);
            if (!wait_bits(io, CamccCci0Command, CamccUpdate, 0) ||
                (io->read(io->context, CamccCci0Config) & CamccRateMask) != lease->cci_config_before) {
                return NezhaCameraCamccTimeout;
            }
        }
        lease->cci_rate_owned = false;
    }
    if (!disable_owned_branch(io, lease, CamccCci0, OwnCci0, true)) {
        return NezhaCameraCamccTimeout;
    }
    return NezhaCameraCamccOk;
}

enum NezhaCameraCamccStatus nezha_camera_camcc_release(
    const struct NezhaCameraRegisterIo *io, struct NezhaCameraCamccLease *lease)
{
    const enum NezhaCameraCamccStatus cci = nezha_camera_camcc_release_cci0(io, lease);
    if (cci != NezhaCameraCamccOk) {
        return cci;
    }
    lease->top_ready = false;
    if (!disable_owned_branch(io, lease, CamccCpasAhb, OwnCpasAhb, true) ||
        !disable_owned_branch(io, lease, CamccCoreAhb, OwnCoreAhb, false)) {
        return NezhaCameraCamccTimeout;
    }
    if ((lease->enabled_by_us & OwnRetain) != 0) {
        change_bits(io, CamccTopGdsc, CamccRetain, 0);
        if (!wait_bits(io, CamccTopGdsc, CamccRetain, 0)) {
            return NezhaCameraCamccTimeout;
        }
        lease->enabled_by_us &= ~(unsigned)OwnRetain;
    }
    if ((lease->enabled_by_us & OwnTop) != 0) {
        change_bits(io, CamccTopGdsc, CamccCollapse, CamccCollapse);
        if (!wait_bits(io, CamccTopStatus, CamccPowerDown, CamccPowerDown)) {
            return NezhaCameraCamccTimeout;
        }
        lease->enabled_by_us &= ~(unsigned)OwnTop;
    }
    return NezhaCameraCamccOk;
}

enum {
    CamccTfeGdsc = 0x21004, CamccTfeStatus = 0x21008,
    RootForce = 1 << 1, RootFields = CamccRateMask | (1 << 20),
};
static const struct { uint32_t command, fields; } capture_roots[] = {
    {0x20000, 0x100301}, // CSI0 PHY timer: PLL0 odd / 1 = 400 MHz.
    {0x200dc, 0x100203}, // Fast AHB: PLL0 even / 2 = 300 MHz.
    {0x20100, 0x10020e}, // Slow AHB: PLL0 even / 7.5 = 80 MHz.
};
static const uint32_t capture_branches[] = {
    /* Stock CPAS clocks include QDSS debug XO (0x21330), independently
     * of CAMNOC DCD XO retained by the clock-controller probe. */
    0x2136c, 0x212f8, 0x212e4, 0x21330, 0x20018, 0x2001c, 0x20020,
    0x212bc, 0x2105c, 0x21030, 0x21040, 0x21060, 0x21044,
};

static bool change_root(const struct NezhaCameraRegisterIo *io,
    struct NezhaCameraCaptureClocks *capture, unsigned index, uint32_t fields)
{
    const unsigned bit = 1u << index;
    const uint32_t command = capture_roots[index].command;
    if (!wait_bits(io, command, CamccUpdate, 0)) {
        return false;
    }
    const uint32_t before = io->read(io->context, command);
    if (before == UINT32_MAX) {
        return false;
    }
    if ((before & RootForce) == 0) {
        capture->forced_roots |= bit;
        change_bits(io, command, RootForce, RootForce);
    }
    if (!wait_bits(io, command, clock_off, 0)) {
        return false;
    }
    change_bits(io, command + 4, RootFields, fields);
    change_bits(io, command, CamccUpdate, CamccUpdate);
    if (!wait_bits(io, command, CamccUpdate, 0) ||
        (io->read(io->context, command + 4) & RootFields) != fields) {
        return false;
    }
    if (capture->forced_roots & bit) {
        change_bits(io, command, RootForce, 0);
        if (!wait_bits(io, command, RootForce, 0)) {
            return false;
        }
        capture->forced_roots &= ~bit;
    }
    return true;
}

enum NezhaCameraCamccStatus nezha_camera_camcc_acquire_capture(
    const struct NezhaCameraRegisterIo *io, const struct NezhaCameraCamccLease *top,
    const struct NezhaCameraPll0Lease *pll, struct NezhaCameraCaptureClocks *capture)
{
    if (!io_valid(io) || top == NULL || pll == NULL || capture == NULL || !top->top_ready || !pll->ready) {
        return NezhaCameraCamccInvalid;
    }
    if (capture->ready || capture->gates.enabled_by_us || capture->roots ||
        capture->forced_roots || capture->tfe_owned || capture->retain_owned) {
        return NezhaCameraCamccBusy;
    }
    capture->failed_step = 1;
    const uint32_t power = io->read(io->context, CamccTfeStatus);
    const uint32_t control = io->read(io->context, CamccTfeGdsc);
    if (power == UINT32_MAX || control == UINT32_MAX) {
        return NezhaCameraCamccBusy;
    }
    if ((power & CamccPowerUp) == 0) {
        if ((power & CamccPowerDown) == 0 || (control & CamccCollapse) == 0) {
            return NezhaCameraCamccBusy;
        }
        capture->tfe_owned = true;
        change_bits(io, CamccTfeGdsc, CamccCollapse, 0);
        if (!wait_bits(io, CamccTfeStatus, CamccPowerUp, CamccPowerUp)) {
            return NezhaCameraCamccTimeout;
        }
        io->wait_ms(io->context, 1);
        if ((control & CamccRetain) == 0) {
            capture->retain_owned = true;
            change_bits(io, CamccTfeGdsc, CamccRetain, CamccRetain);
        }
    }
    for (unsigned i = 0; i < 3; ++i) {
        capture->failed_step = i + 2;
        const uint32_t before = io->read(io->context, capture_roots[i].command + 4);
        if (before == UINT32_MAX) {
            return NezhaCameraCamccSource;
        }
        capture->root_before[i] = before & RootFields;
        if (capture->root_before[i] != capture_roots[i].fields) {
            capture->roots |= 1u << i;
            if (!change_root(io, capture, i, capture_roots[i].fields)) {
                return NezhaCameraCamccTimeout;
            }
        }
    }
    for (unsigned i = 0; i < sizeof(capture_branches) / sizeof(capture_branches[0]); ++i) {
        capture->failed_step = i + 5;
        if (!enable_branch(io, &capture->gates, capture_branches[i], 1u << i, true)) {
            return NezhaCameraCamccTimeout;
        }
    }
    capture->failed_step = 0;
    capture->ready = true;
    return NezhaCameraCamccOk;
}

enum NezhaCameraCamccStatus nezha_camera_camcc_release_capture(
    const struct NezhaCameraRegisterIo *io, struct NezhaCameraCaptureClocks *capture,
    bool consumers_quiescent)
{
    if (!io_valid(io) || capture == NULL) {
        return NezhaCameraCamccInvalid;
    }
    if (!consumers_quiescent) {
        return NezhaCameraCamccBusy;
    }
    capture->ready = false;
    for (unsigned i = sizeof(capture_branches) / sizeof(capture_branches[0]); i != 0; --i) {
        if (!disable_owned_branch(io, &capture->gates, capture_branches[i - 1], 1u << (i - 1), true)) {
            return NezhaCameraCamccTimeout;
        }
    }
    for (unsigned i = 3; i != 0; --i) {
        const unsigned index = i - 1, bit = 1u << index;
        if ((capture->roots | capture->forced_roots) & bit) {
            if (!change_root(io, capture, index, capture->root_before[index])) {
                return NezhaCameraCamccTimeout;
            }
            capture->roots &= ~bit;
        }
    }
    if (capture->retain_owned) {
        change_bits(io, CamccTfeGdsc, CamccRetain, 0);
        if (!wait_bits(io, CamccTfeGdsc, CamccRetain, 0)) {
            return NezhaCameraCamccTimeout;
        }
        capture->retain_owned = false;
    }
    if (capture->tfe_owned) {
        change_bits(io, CamccTfeGdsc, CamccCollapse, CamccCollapse);
        if (!wait_bits(io, CamccTfeStatus, CamccPowerDown, CamccPowerDown)) {
            return NezhaCameraCamccTimeout;
        }
        capture->tfe_owned = false;
    }
    return NezhaCameraCamccOk;
}

enum NezhaCameraCamccStatus nezha_camera_camcc_acquire_aux_csiphy(
    const struct NezhaCameraRegisterIo *io, uint32_t csiphy_index,
    struct NezhaCameraAuxCsiphyClocks *aux)
{
    if (!io_valid(io) || !aux) return NezhaCameraCamccInvalid;
    *aux = (struct NezhaCameraAuxCsiphyClocks){ .csiphy_index = csiphy_index };
    if (csiphy_index == 0u) { aux->ready = true; return NezhaCameraCamccOk; }
    /* Exact SM8850 (Canoe) stock-camcc-canoe.c offsets for CSIPHY1..4. */
    static const struct { uint32_t rcgr, timer_cbcr, phy_cbcr; } tbl[5] = {
        { 0x20000u, 0x20018u, 0x2001cu },
        { 0x20024u, 0x2003cu, 0x20040u },
        { 0x20044u, 0x2005cu, 0x20060u },
        { 0x20064u, 0x2007cu, 0x20080u },
        { 0x20084u, 0x2009cu, 0x200a0u },
    };
    if (csiphy_index >= 5u) return NezhaCameraCamccInvalid;
    aux->phytimer_rcgr = tbl[csiphy_index].rcgr;
    aux->phytimer_cbcr = tbl[csiphy_index].timer_cbcr;
    aux->csiphy_cbcr = tbl[csiphy_index].phy_cbcr;

    const uint32_t before = io->read(io->context, aux->phytimer_rcgr + 4u);
    if (before == UINT32_MAX) return NezhaCameraCamccSource;
    aux->root_before = before & RootFields;
    if (aux->root_before != 0x100301u) {
        if (!wait_bits(io, aux->phytimer_rcgr, CamccUpdate, 0)) return NezhaCameraCamccTimeout;
        const uint32_t cmd0 = io->read(io->context, aux->phytimer_rcgr);
        const bool forced = (cmd0 & RootForce) == 0;
        if (forced) {
            change_bits(io, aux->phytimer_rcgr, RootForce, RootForce);
            if (!wait_bits(io, aux->phytimer_rcgr, clock_off, 0)) return NezhaCameraCamccTimeout;
        }
        change_bits(io, aux->phytimer_rcgr + 4u, RootFields, 0x100301u);
        change_bits(io, aux->phytimer_rcgr, CamccUpdate, CamccUpdate);
        if (!wait_bits(io, aux->phytimer_rcgr, CamccUpdate, 0)) return NezhaCameraCamccTimeout;
        if (forced) change_bits(io, aux->phytimer_rcgr, RootForce, 0);
        aux->root_owned = true;
    }
    const uint32_t t0 = io->read(io->context, aux->phytimer_cbcr);
    if (t0 == UINT32_MAX) return NezhaCameraCamccSource;
    if ((t0 & CamccEnable) == 0) {
        io->write(io->context, aux->phytimer_cbcr, t0 | CamccEnable);
        if (!wait_bits(io, aux->phytimer_cbcr, clock_off, 0)) return NezhaCameraCamccTimeout;
        aux->phytimer_owned = true;
    }
    const uint32_t p0 = io->read(io->context, aux->csiphy_cbcr);
    if (p0 == UINT32_MAX) return NezhaCameraCamccSource;
    if ((p0 & CamccEnable) == 0) {
        io->write(io->context, aux->csiphy_cbcr, p0 | CamccEnable);
        if (!wait_bits(io, aux->csiphy_cbcr, clock_off, 0)) return NezhaCameraCamccTimeout;
        aux->csiphy_owned = true;
    }
    aux->ready = true;
    return NezhaCameraCamccOk;
}

enum NezhaCameraCamccStatus nezha_camera_camcc_release_aux_csiphy(
    const struct NezhaCameraRegisterIo *io, struct NezhaCameraAuxCsiphyClocks *aux)
{
    if (!io_valid(io) || !aux) return NezhaCameraCamccInvalid;
    aux->ready = false;
    if (aux->csiphy_owned) {
        change_bits(io, aux->csiphy_cbcr, CamccEnable, 0);
        (void)wait_bits(io, aux->csiphy_cbcr, clock_off, clock_off);
        aux->csiphy_owned = false;
    }
    if (aux->phytimer_owned) {
        change_bits(io, aux->phytimer_cbcr, CamccEnable, 0);
        (void)wait_bits(io, aux->phytimer_cbcr, clock_off, clock_off);
        aux->phytimer_owned = false;
    }
    if (aux->root_owned) {
        if (wait_bits(io, aux->phytimer_rcgr, CamccUpdate, 0)) {
            change_bits(io, aux->phytimer_rcgr + 4u, RootFields, aux->root_before);
            change_bits(io, aux->phytimer_rcgr, CamccUpdate, CamccUpdate);
            (void)wait_bits(io, aux->phytimer_rcgr, CamccUpdate, 0);
        }
        aux->root_owned = false;
    }
    return NezhaCameraCamccOk;
}
