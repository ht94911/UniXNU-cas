/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_ZOOM_SCALE_H
#define NEZHA_CAMERA_ZOOM_SCALE_H
#include <stdbool.h>
#include <math.h>

/* AVFoundation's device factor is never smaller than one. The stock
 * client starts at 2.0 on this graph. Use the same reference for the
 * dial, the control port and the return value. The nearest real lens
 * covers 0.6x, so the bottom fifth of a unit is clamped, not cropped.
 * Neither this factor nor the display value is an ISP crop. */
#define NZ_REAR_MAIN_FACTOR 2.0
#define NZ_REAR_MIN_DISPLAY 0.6
#define NZ_REAR_MAX_DISPLAY 8.0
static inline double nz_device_zoom(bool rear, double display)
{
    return rear ? display*NZ_REAR_MAIN_FACTOR : display;
}
static inline bool nz_display_zoom(bool rear, double factor, float *display)
{
    if (!display || !isfinite(factor) || factor<1.0 ||
        factor>nz_device_zoom(rear,NZ_REAR_MAX_DISPLAY)) return false;
    if (rear) {
        factor/=NZ_REAR_MAIN_FACTOR;
        if (factor<NZ_REAR_MIN_DISPLAY) factor=NZ_REAR_MIN_DISPLAY;
        /* CM zoom ramps may end one float ULP below a detent. */
        if (fabs(factor-3.2)<0.000001) factor=3.2;
        if (fabs(factor-1.0)<0.000001) factor=1.0;
    }
    *display=(float)factor;
    return true;
}
#endif
