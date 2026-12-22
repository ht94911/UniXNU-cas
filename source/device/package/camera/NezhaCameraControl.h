/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_CONTROL_H
#define NEZHA_CAMERA_CONTROL_H

#include "userland/upstream/hakios/hakios.camera.h"

/* Darwin _IOW('N', 0x31, struct hakios_camera_command), fixed 24-byte
 * input. Keep the original read-only frame descriptor; this one command
 * carries typed camera controls for its owner, never arbitrary writes. */
#define NEZHA_CAMERA_CONTROL_IOCTL 0x80184e31UL
#define NEZHA_CAMERA_EXPOSURE_IOCTL NEZHA_CAMERA_CONTROL_IOCTL
/* A write-only command cannot return a mutable descriptor. Sensor query
 * validates one ID, and select carries a new request generation. The
 * active ID and generation are confirmed on tagged completed frames. */
#define NZ_SENSOR_CONTROL_V1 0x4e5a4301u
enum { NzSensorCheck=1, NzSensorSelect=2, NzSensorStandby=3 };
static inline struct hakios_camera_command nz_sensor_command(
    uint32_t lens,uint32_t sequence)
{
    struct hakios_camera_command cmd={HAKIOS_CAMERA_SENSOR,0,lens,
        sequence?NzSensorSelect:NzSensorCheck,sequence,NZ_SENSOR_CONTROL_V1};
    return cmd;
}

/* Original mode1 Q8 analog quantization, shared by the command producer
 * and CCI plan so a rounded request can match its later real readback. */
static inline uint16_t nezha_camera_control_gain_q8(uint32_t gain)
{
    uint32_t step=2,threshold=2u*256u;
    while(gain>threshold && step<256) {step<<=1;threshold<<=1;}
    return (uint16_t)(gain&~(step-1u));
}

#endif
