/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_FRAME_EXPOSURE_H
#define NEZHA_CAMERA_FRAME_EXPOSURE_H

#include "NezhaCameraOvx10500u.h"
#include "userland/upstream/hakios/hakios.camera.h"

/* All four original mode1 modules and their HAL agree: 2246 lines at
 * 30fps, LineCountToExposure rounds 14841.199ns to 14841ns, and exposure,
 * gain and frame length take two completed frames to apply. The original
 * exposure parser gives margin10, minimum1 and maximum12111182 lines.
 * Only this fixed mode's sole worker writes controls between snapshots. */
enum {
    NezhaCameraMode1LineNs = 14841,
    NezhaCameraMode1FrameLines = 2246,
    NezhaCameraMode1MaxLines = 12111182,
    NezhaCameraMode1Margin = 10,
    NezhaCameraControlDelayFrames = 2,
};

static inline bool nezha_camera_frame_exposure(struct hakios_camera_frame *frame,
    const struct NezhaCameraOvxControlReadback *control, uint32_t sampled_after,
    uint32_t completed_sequence)
{
    if (!frame || !control || control->bytes_read != 11 || !sampled_after ||
        completed_sequence < sampled_after ||
        completed_sequence - sampled_after < NezhaCameraControlDelayFrames ||
        !control->exposure_lines || control->exposure_lines > NezhaCameraMode1MaxLines ||
        control->frame_lines < NezhaCameraMode1FrameLines ||
        control->frame_lines > NezhaCameraMode1MaxLines + NezhaCameraMode1Margin ||
        control->exposure_lines > control->frame_lines - NezhaCameraMode1Margin ||
        control->analog_gain_q8 < 256 || control->analog_gain_q8 > 255u * 256u ||
        control->digital_gain_q10 != 1024) return false;
    frame->exposure_lines = control->exposure_lines;
    frame->line_ns = NezhaCameraMode1LineNs;
    frame->gain = control->analog_gain_q8;
    frame->gain_unity = 256;
    frame->gain_max = 255u * 256u;
    frame->frame_lines = control->frame_lines;
    frame->frame_lines_min = NezhaCameraMode1FrameLines;
    frame->frame_lines_max = NezhaCameraMode1MaxLines + NezhaCameraMode1Margin;
    frame->margin = NezhaCameraMode1Margin;
    return true;
}

/* SEMCO HPE V2, mode 4. Physical timing: FLL=9760 at 30.05 fps.
 * The local HAL's normal exposure tuple is FLL/CIT/Q5 gain, two
 * unshifted timing words and unity Q8 digital gain. Do not copy
 * OVX group semantics to the Samsung sensor. */
enum { NzHpeFll=9760, NzHpeMargin=64, NzHpeLineNs=3410, NzHpeMaxGain=4096 };
static inline bool nz_hpe_valid(uint32_t lines,uint32_t gain,uint32_t frame)
{
    return frame==NzHpeFll && lines>=4 && lines<=NzHpeFll-NzHpeMargin &&
        gain>=256 && gain<=NzHpeMaxGain && !(gain&7);
}

static inline bool nz_hpe_frame(struct hakios_camera_frame *f,
    const struct NezhaCameraOvxControlReadback *c,uint32_t after,uint32_t sequence)
{
    if (!f || !c || !after || sequence<after || sequence-after<3 || c->bytes_read!=8 ||
        c->digital_gain_q10!=1024 || !nz_hpe_valid(c->exposure_lines,c->analog_gain_q8,c->frame_lines))
        return false;
    f->exposure_lines=c->exposure_lines;
    f->line_ns=NzHpeLineNs;
    f->gain=c->analog_gain_q8;
    f->gain_unity=256;
    f->gain_max=NzHpeMaxGain;
    f->frame_lines=f->frame_lines_min=f->frame_lines_max=NzHpeFll;
    f->margin=NzHpeMargin;
    return true;
}
#endif
