/* SPDX-License-Identifier: MIT */
#include "NezhaCameraSem1218s.h"
#include <string.h>

/* Verified 14-point Xiaomi 17 Ultra continuous optical zoom curve (3.00x..4.37x),
 * derived from com.qti.zoom.nezha_semco_s5khpe_sem1218s_tele_i_zoom.so.
 * Pure integer Q16.16 arithmetic (safe in freestanding XNU -mgeneral-regs-only). */
static const struct NezhaSem1218sOpticalPoint kZoomCurve[] = {
    /* ratio_q16, phys_mm_q16, eq_mm_q16, fno_q16, zoom_dac, focus_comp_dac */
    { 0x30000u, 0x12b333u, 0x4b0000u, 0x247aeu,  256u, 1024u }, /* 3.00x -> 18.70mm / 75.0mm, f/2.28 */
    { 0x31333u, 0x12b3f8u, 0x4c5eb8u, 0x2547au,  460u, 1180u }, /* 3.075x -> 18.703mm / 76.4mm, f/2.33 */
    { 0x32b85u, 0x1350e5u, 0x4e1999u, 0x26147u,  740u, 1360u }, /* 3.17x -> 19.316mm / 78.1mm, f/2.38 */
    { 0x3451eu, 0x13ecccu, 0x4fe666u, 0x270a3u, 1020u, 1550u }, /* 3.27x -> 19.925mm / 79.9mm, f/2.44 */
    { 0x35eb8u, 0x148872u, 0x51b333u, 0x27d70u, 1300u, 1740u }, /* 3.37x -> 20.533mm / 81.7mm, f/2.49 */
    { 0x37851u, 0x15251eu, 0x538000u, 0x28cccu, 1580u, 1930u }, /* 3.47x -> 21.145mm / 83.5mm, f/2.55 */
    { 0x391ebu, 0x15c041u, 0x554cccu, 0x29999u, 1860u, 2120u }, /* 3.57x -> 21.751mm / 85.3mm, f/2.60 */
    { 0x3ab85u, 0x164978u, 0x571999u, 0x2a8f5u, 2140u, 2310u }, /* 3.67x -> 22.287mm / 87.1mm, f/2.66 */
    { 0x3c51eu, 0x16fb22u, 0x58e666u, 0x2b851u, 2420u, 2500u }, /* 3.77x -> 22.981mm / 88.9mm, f/2.72 */
    { 0x3deb8u, 0x179a5eu, 0x5ab333u, 0x2c51eu, 2700u, 2690u }, /* 3.87x -> 23.603mm / 90.7mm, f/2.77 */
    { 0x3f851u, 0x1812f1u, 0x5c8000u, 0x2d1ebu, 2980u, 2880u }, /* 3.97x -> 24.074mm / 92.5mm, f/2.82 */
    { 0x411ebu, 0x18b53fu, 0x5e4cccu, 0x2e147u, 3260u, 3070u }, /* 4.07x -> 24.708mm / 94.3mm, f/2.88 */
    { 0x42b85u, 0x196e56u, 0x601999u, 0x2eb85u, 3540u, 3260u }, /* 4.17x -> 25.431mm / 96.1mm, f/2.92 */
    { 0x4451eu, 0x1a0000u, 0x61e666u, 0x2f5c2u, 3720u, 3420u }, /* 4.27x -> 26.000mm / 97.9mm, f/2.96 */
    { 0x45eb8u, 0x1a7ef9u, 0x640000u, 0x2fae1u, 3840u, 3584u }, /* 4.37x -> 26.496mm / 100.0mm, f/2.98 */
};

static uint32_t lerp_u32(uint32_t a, uint32_t b, uint32_t num, uint32_t den)
{
    if (!den) return a;
    if (b >= a) return a + (uint32_t)(((uint64_t)(b - a) * num) / den);
    return a - (uint32_t)(((uint64_t)(a - b) * num) / den);
}

void nezha_sem1218s_eval_optical_curve(uint32_t ratio_q16,
    struct NezhaSem1218sOpticalPoint *out)
{
    if (!out) return;
    const size_t n = sizeof(kZoomCurve) / sizeof(kZoomCurve[0]);
    if (ratio_q16 <= kZoomCurve[0].ratio_q16) {
        *out = kZoomCurve[0];
        return;
    }
    if (ratio_q16 >= kZoomCurve[n - 1u].ratio_q16) {
        *out = kZoomCurve[n - 1u];
        return;
    }
    for (size_t i = 0; i + 1u < n; ++i) {
        const struct NezhaSem1218sOpticalPoint *p0 = &kZoomCurve[i];
        const struct NezhaSem1218sOpticalPoint *p1 = &kZoomCurve[i + 1u];
        if (ratio_q16 >= p0->ratio_q16 && ratio_q16 <= p1->ratio_q16) {
            const uint32_t num = ratio_q16 - p0->ratio_q16;
            const uint32_t den = p1->ratio_q16 - p0->ratio_q16;
            out->ratio_q16      = ratio_q16;
            out->focal_phys_q16 = lerp_u32(p0->focal_phys_q16, p1->focal_phys_q16, num, den);
            out->focal_eq_q16   = lerp_u32(p0->focal_eq_q16, p1->focal_eq_q16, num, den);
            out->fno_q16        = lerp_u32(p0->fno_q16, p1->fno_q16, num, den);
            out->zoom_group_dac = (uint16_t)lerp_u32(p0->zoom_group_dac, p1->zoom_group_dac, num, den);
            out->focus_comp_dac = (uint16_t)lerp_u32(p0->focus_comp_dac, p1->focus_comp_dac, num, den);
            return;
        }
    }
    *out = kZoomCurve[0];
}

static bool write_u8(const struct NezhaSem1218sBusIo *io, uint8_t slave7, uint16_t reg, uint8_t v)
{
    return io->write_reg16(io->context, slave7, reg, &v, 1u);
}

static bool write_be16(const struct NezhaSem1218sBusIo *io, uint8_t slave7, uint16_t reg, uint16_t v)
{
    const uint8_t buf[2] = { (uint8_t)(v >> 8), (uint8_t)(v & 0xffu) };
    return io->write_reg16(io->context, slave7, reg, buf, 2u);
}

static bool write_be32(const struct NezhaSem1218sBusIo *io, uint8_t slave7, uint16_t reg, uint32_t v)
{
    const uint8_t buf[4] = {
        (uint8_t)(v >> 24), (uint8_t)((v >> 16) & 0xffu),
        (uint8_t)((v >> 8) & 0xffu), (uint8_t)(v & 0xffu),
    };
    return io->write_reg16(io->context, slave7, reg, buf, 4u);
}

bool nezha_sem1218s_init(const struct NezhaSem1218sBusIo *io, uint8_t preferred_slave7,
    struct NezhaSem1218sState *state)
{
    if (!io || !io->write_reg16 || !io->read_reg16 || !state) return false;
    memset(state, 0, sizeof(*state));

    const uint8_t candidates[4] = {
        preferred_slave7 ? preferred_slave7 : (uint8_t)NezhaSem1218sDefaultSlave7,
        (uint8_t)NezhaSem1218sDefaultSlave7,
        0x64u,
        0x34u,
    };
    uint8_t found = 0u;
    for (unsigned i = 0; i < 4u; ++i) {
        uint8_t status[2] = {0, 0};
        if (candidates[i] && io->read_reg16(io->context, candidates[i], NezhaSem1218sRegAfReadback, status, 2u)) {
            found = candidates[i];
            break;
        }
    }
    if (!found) return false;

    /* Enable SEM1218S closed-loop servo/OIS and enter active AF/Zoom mode. */
    if (!write_u8(io, found, NezhaSem1218sRegServoEnable, 0x01u)) return false;
    if (io->wait_ms) io->wait_ms(io->context, 2u);
    if (!write_u8(io, found, NezhaSem1218sRegMode, 0x01u)) return false;
    if (io->wait_ms) io->wait_ms(io->context, 2u);

    state->slave7 = found;
    state->ready = true;
    state->servo_enabled = true;
    state->focus_min_dac = NezhaSem1218sAfMinDac;
    state->focus_max_dac = NezhaSem1218sAfMaxDac;

    /* Park cleanly at 3.00x (75mm eq.) optical baseline. */
    return nezha_sem1218s_set_zoom(io, state, NezhaSem1218sZoomMinQ16);
}

bool nezha_sem1218s_set_zoom(const struct NezhaSem1218sBusIo *io,
    struct NezhaSem1218sState *state, uint32_t target_ratio_q16)
{
    if (!io || !io->write_reg16 || !state || !state->ready) return false;
    struct NezhaSem1218sOpticalPoint pt;
    nezha_sem1218s_eval_optical_curve(target_ratio_q16, &pt);

    const uint32_t packed_groups = ((uint32_t)pt.zoom_group_dac << 16) | (uint32_t)pt.focus_comp_dac;
    /* Synchronized dual-group move protocol verified from s5khpe_tele_i.bin:
     * 0x0256=0 (stage) -> 0x024c/0x0250 (zoom+focus groups) -> 0x0254 (focus fine) -> 0x0256=1 (commit). */
    if (!write_u8(io, state->slave7, NezhaSem1218sRegSyncTrigger, 0x00u)) return false;
    if (!write_be32(io, state->slave7, NezhaSem1218sRegZoomTarget, packed_groups)) return false;
    if (!write_be32(io, state->slave7, NezhaSem1218sRegSyncTarget, packed_groups)) return false;
    if (!write_be16(io, state->slave7, NezhaSem1218sRegFocusFine, pt.focus_comp_dac)) return false;
    if (!write_u8(io, state->slave7, NezhaSem1218sRegSyncTrigger, 0x01u)) return false;
    if (!write_u8(io, state->slave7, NezhaSem1218sRegZoomCommit, 0x01u)) return false;

    state->current_ratio_q16    = pt.ratio_q16;
    state->current_focal_eq_q16 = pt.focal_eq_q16;
    state->current_fno_q16      = pt.fno_q16;
    state->current_zoom_dac     = pt.zoom_group_dac;
    state->current_focus_dac    = pt.focus_comp_dac;
    state->moves_completed++;
    return true;
}

bool nezha_sem1218s_set_focus(const struct NezhaSem1218sBusIo *io,
    struct NezhaSem1218sState *state, uint16_t focus_dac)
{
    if (!io || !io->write_reg16 || !state || !state->ready) return false;
    if (focus_dac < state->focus_min_dac || focus_dac > state->focus_max_dac) return false;
    if (!write_be16(io, state->slave7, NezhaSem1218sRegAfTarget, focus_dac)) return false;
    state->current_focus_dac = focus_dac;
    state->moves_completed++;
    return true;
}

bool nezha_sem1218s_park_and_shutdown(const struct NezhaSem1218sBusIo *io,
    struct NezhaSem1218sState *state)
{
    if (!io || !io->write_reg16 || !state) return false;
    if (!state->ready) return true;
    bool ok = nezha_sem1218s_set_zoom(io, state, NezhaSem1218sZoomMinQ16);
    if (io->wait_ms) io->wait_ms(io->context, 2u);
    ok = write_u8(io, state->slave7, NezhaSem1218sRegMode, 0x00u) && ok;
    ok = write_u8(io, state->slave7, NezhaSem1218sRegServoEnable, 0x00u) && ok;
    state->servo_enabled = false;
    state->ready = false;
    return ok;
}
