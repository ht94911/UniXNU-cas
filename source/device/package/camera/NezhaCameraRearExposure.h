/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_REAR_EXPOSURE_H
#define NEZHA_CAMERA_REAR_EXPOSURE_H
#include "NezhaCameraDphyExposure.h"
#include "NezhaCameraControl.h"

/* An exposure sample belongs to exactly one powered sensor and one
 * physical frame sequence. A later logical selection can reuse a
 * stable sample. Any write in flight invalidates it immediately. */
struct NzRearExposure {
    struct NezhaCameraOvxControlReadback observed;
    struct NezhaCameraOvxControls expected;
    enum NzLens lens;
    uint64_t lease;
    uint32_t after,read_after;
    bool waiting;
};

static inline bool nz_rear_exposure_frame(const struct NzRearExposure *s,
    uint64_t lease,uint32_t seq,struct hakios_camera_frame *h)
{
    if (!s || !h || !lease || s->lease!=lease || s->waiting) return false;
    if (s->lens==NzWide) return nezha_camera_frame_exposure(h,&s->observed,s->after,seq);
    if (s->lens==NzUltra) return nz_dphy_frame(NzUltra,h,&s->observed,s->after,seq);
    return s->lens==NzTele && nz_hpe_frame(h,&s->observed,s->after,seq);
}
static inline bool nz_rear_observe(struct NzRearExposure *s,uint64_t lease,uint32_t seq,
    const struct NezhaCameraOvxControlReadback *v)
{
    if (!s || !lease || s->lease!=lease || !seq || seq<s->after) return false;
    if (!v) {
        s->observed.bytes_read=0;
        s->after=seq;
        return true;
    }
    if (v->transfer.needs_recovery || seq>UINT32_MAX-3u ||
        (s->waiting && (seq<s->read_after || v->exposure_lines!=s->expected.exposure_lines ||
         v->frame_lines!=s->expected.frame_lines || v->analog_gain_q8!=s->expected.gain_q8))) return false;
    struct NzRearExposure next=*s;
    next.waiting=false;
    next.observed=*v;
    next.after=seq;
    struct hakios_camera_frame proof={0};
    if (!nz_rear_exposure_frame(&next,lease,seq+3,&proof)) return false;
    *s=next;
    return true;
}
static inline bool nz_rear_expect(struct NzRearExposure *s,uint64_t lease,uint32_t seq,
    const struct NezhaCameraOvxControls *applied)
{
    if (!s || !applied || !lease || lease!=s->lease || !seq || seq<s->after ||
        seq>UINT32_MAX-5u || s->waiting) return false;
    if (s->lens==NzWide) {
        if (!applied->exposure_lines || applied->exposure_lines>NezhaCameraMode1MaxLines ||
            applied->frame_lines<NezhaCameraMode1FrameLines ||
            applied->frame_lines>NezhaCameraMode1MaxLines+NezhaCameraMode1Margin ||
            applied->exposure_lines+NezhaCameraMode1Margin>applied->frame_lines ||
            applied->gain_q8<256 || applied->gain_q8>255u*256u ||
            nezha_camera_control_gain_q8(applied->gain_q8)!=applied->gain_q8) return false;
    } else if (s->lens==NzTele) {
        if (!nz_hpe_valid(applied->exposure_lines,applied->gain_q8,applied->frame_lines)) return false;
    } else if (s->lens!=NzUltra ||
        !nz_dphy_valid_controls(NzUltra,applied->exposure_lines,applied->gain_q8,applied->frame_lines)) return false;
    s->expected=*applied;
    s->waiting=true;
    s->read_after=seq+2;
    s->after=seq;
    s->observed.bytes_read=0;
    return true;
}

/* Seed an inactive rear path from a dated, confirmed active sample.
 * Preserve shutter duration first, then compensate line-count clipping
 * with representable analog gain. Aperture/colour differences still
 * require statistics from the new lens. Never copy unconfirmed metadata. */
static inline bool nz_rear_seed(const struct NzRearExposure *s,uint64_t lease,
    uint32_t seq,enum NzLens target,struct NezhaCameraOvxControls *v)
{
    struct hakios_camera_frame h={0};
    if (!v || !nz_rear_exposure_frame(s,lease,seq,&h) || target==s->lens ||
        (target!=NzWide && target!=NzUltra && target!=NzTele)) return false;
    const unsigned ns=target==NzWide?(unsigned)NezhaCameraMode1LineNs:
        target==NzTele?(unsigned)NzHpeLineNs:5955u;
    const unsigned fll=target==NzWide?(unsigned)NezhaCameraMode1FrameLines:
        target==NzTele?(unsigned)NzHpeFll:(unsigned)NzUltraFll;
    const unsigned min=target==NzWide?1:4;
    const unsigned max=fll-(target==NzWide?10u:64u);
    const uint64_t shutter=(uint64_t)h.exposure_lines*h.line_ns;
    uint64_t lines=(shutter+ns/2)/ns;
    if (lines<min) lines=min;
    if (lines>max) lines=max;
    const uint64_t actual=lines*ns;
    /* Worst validated value: 12,111,182 * 14,841 * 65,280 < 2^54. */
    uint64_t gain=(shutter*h.gain+actual/2)/actual;
    const unsigned limit=target==NzWide?255u*256u:4096u;
    if (gain<256) gain=256;
    if (gain>limit) gain=limit;
    v->frame_lines=fll;
    v->exposure_lines=(uint32_t)lines;
    v->gain_q8=target==NzWide?nezha_camera_control_gain_q8((uint32_t)gain):(((uint32_t)gain+4u)&~7u);
    return true;
}
#endif
