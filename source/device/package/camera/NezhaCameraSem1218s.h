/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_SEM1218S_H
#define NEZHA_CAMERA_SEM1218S_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Xiaomi 17 Ultra (nezha) Rear Telephoto S5KHPE + SEM1218S continuous
 * 75-100mm (3.00x .. 4.37x) optical zoom + AF + OIS controller on CCI0 M0.
 * Optical curve points verified from com.qti.zoom.nezha_semco_s5khpe_sem1218s_tele_i_zoom.so
 * and register map verified from com.qti.sensormodule.nezha_semco_s5khpe_tele_i.bin. */
enum {
    NezhaSem1218sDefaultSlave7 = 0x62u, /* 8-bit 0xC4 */
    NezhaSem1218sZoomMinQ16    = 0x30000u, /* 3.00x (75mm eq., f/2.28) */
    NezhaSem1218sZoomMaxQ16    = 0x45eb8u, /* 4.37x (100mm eq., f/2.96) */
    NezhaSem1218sFocalMinMmQ16 = 75u << 16,
    NezhaSem1218sFocalMaxMmQ16 = 100u << 16,
    NezhaSem1218sAfMinDac      = 0u,
    NezhaSem1218sAfMaxDac      = 4095u,

    /* Verified SEM1218S 16-bit control registers (big-endian payload). */
    NezhaSem1218sRegServoEnable = 0x0200u, /* 1B: 0x01 enable servo/OIS, 0x00 standby */
    NezhaSem1218sRegMode        = 0x0202u, /* 1B: 0x01 active AF/zoom, 0x00 idle */
    NezhaSem1218sRegAfTarget    = 0x0204u, /* 2B: AF target DAC */
    NezhaSem1218sRegAfStatus    = 0x0206u, /* 2B: AF/Zoom target/status */
    NezhaSem1218sRegAfReadback  = 0x0208u, /* 2B: Hall position readback */
    NezhaSem1218sRegZoomTarget  = 0x024cu, /* 4B: dual-group optical zoom target [grp1:16, grp2:16] */
    NezhaSem1218sRegSyncTarget  = 0x0250u, /* 4B: synchronized zoom+focus target */
    NezhaSem1218sRegFocusFine   = 0x0254u, /* 2B: synchronized focus compensation DAC */
    NezhaSem1218sRegSyncTrigger = 0x0256u, /* 1B: 0x00 stage -> write 0x0250/0x0254 -> 0x01 commit */
    NezhaSem1218sRegZoomCommit  = 0x0259u, /* 1B: zoom commit/status */
};

struct NezhaSem1218sBusIo {
    void *context;
    bool (*write_reg16)(void *context, uint8_t slave7, uint16_t reg, const uint8_t *data, size_t len);
    bool (*read_reg16)(void *context, uint8_t slave7, uint16_t reg, uint8_t *data, size_t len);
    void (*wait_ms)(void *context, unsigned ms);
};

struct NezhaSem1218sOpticalPoint {
    uint32_t ratio_q16;       /* Optical zoom ratio (3.00x .. 4.37x) */
    uint32_t focal_phys_q16;  /* Physical focal length (18.70 .. 26.50 mm) */
    uint32_t focal_eq_q16;    /* 35mm-eq focal length (75.0 .. 100.0 mm) */
    uint32_t fno_q16;         /* Aperture f-number (2.28 .. 2.96) */
    uint16_t zoom_group_dac;  /* Normalized 12-bit optical zoom group target */
    uint16_t focus_comp_dac;  /* Focus tracking compensation group target */
};

struct NezhaSem1218sState {
    uint8_t slave7;
    bool ready;
    bool servo_enabled;
    uint32_t current_ratio_q16;
    uint32_t current_focal_eq_q16;
    uint32_t current_fno_q16;
    uint16_t current_zoom_dac;
    uint16_t current_focus_dac;
    uint16_t focus_min_dac;
    uint16_t focus_max_dac;
    uint32_t moves_completed;
};

/* Pure optical curve interpolation (no I/O, host-testable). */
void nezha_sem1218s_eval_optical_curve(uint32_t ratio_q16,
    struct NezhaSem1218sOpticalPoint *out);

/* Probe SEM1218S on CCI0 M0 (tries preferred_slave7 then standard fallbacks),
 * enable servo/OIS centering, and park at 3.00x (75mm) infinity. */
bool nezha_sem1218s_init(const struct NezhaSem1218sBusIo *io, uint8_t preferred_slave7,
    struct NezhaSem1218sState *state);

/* Move continuous optical zoom to target_ratio_q16 (clamped to 3.00x..4.37x),
 * applying synchronized zoom-group + focus-compensation move. */
bool nezha_sem1218s_set_zoom(const struct NezhaSem1218sBusIo *io,
    struct NezhaSem1218sState *state, uint32_t target_ratio_q16);

/* Independent closed-loop AF focus target move (0..4095 DAC). */
bool nezha_sem1218s_set_focus(const struct NezhaSem1218sBusIo *io,
    struct NezhaSem1218sState *state, uint16_t focus_dac);

/* Safe park to 75mm standby and disable servo before rail teardown. */
bool nezha_sem1218s_park_and_shutdown(const struct NezhaSem1218sBusIo *io,
    struct NezhaSem1218sState *state);

#ifdef __cplusplus
}
#endif
#endif
