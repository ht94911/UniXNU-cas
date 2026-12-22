/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_LIGHT_CONTROL_H
#define NEZHA_CAMERA_LIGHT_CONTROL_H
#include <stdbool.h>
#include "NezhaLightProtocol.h"
#include "NezhaCameraControl.h"
/* Standard camera-owner controls. No system torch commands, arbitrary
 * currents, durations or register access from a camera client. */
#define NZ_CAMERA_LIGHT 5u
static inline bool nz_stream_light_valid(const struct hakios_camera_command *c)
{
    if (!c || c->command!=NZ_CAMERA_LIGHT || c->bytes || c->d) return false;
    switch(c->a) {
        case NzQueryLight: return !c->b && !c->c;
        case NzViewfinderLight:
            /* led-0 has two 5 mA channels. Only allow its ten existing
             * combined steps, plus off. No PMIC register or mask input. */
            return c->b<=1000 && !(c->b%100) && !c->c;
        case NzShutterLight: return c->b==400 && c->c==100;
        default:return false;
    }
}
#endif
