/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_AUX_PROFILE_H
#define NEZHA_CAMERA_AUX_PROFILE_H
#include "NezhaCameraLens.h"
#include "NezhaCameraCsiphy24.h"
#ifdef __cplusplus
extern "C" {
#endif
enum { NzAuxSlotBytes=65536, NzAuxHeader=64 };
struct NzAuxProfile {
    enum NzLens lens;
    const uint8_t *program;
    unsigned bytes, variant, bayer;
    uint16_t infinity,macro;
    struct NzDphyProfile dphy;
    struct NezhaCameraCsiphy24Profile cphy;
};
extern const uint8_t nz_aux_slots[];
bool nz_aux_open(struct NzAuxProfile *,enum NzLens, const uint8_t *,size_t, unsigned);
const uint8_t *nz_aux_slot(enum NzLens);
#ifdef __cplusplus
}
#endif
#endif
