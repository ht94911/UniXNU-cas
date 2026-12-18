/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_DEVICE_BACKEND_H
#define NEZHA_CAMERA_DEVICE_BACKEND_H

#include <stdint.h>

/* Bind the native /dev/nezha-camera reader (Phase 2 zero-copy DMA ring +
 * legacy read() fallback + Phase 3 multi-sensor & SEM1218S optical zoom +
 * /dev/nezha-torch bridge) into the tested factory. */
int nezha_camera_device_backend_bind(void);

/* Select physical camera sensor (0=Wide, 1=Front, 2=Ultra, 3=Tele). */
int nezha_camera_device_backend_select_sensor(uint32_t sensor_id);

/* Set SEM1218S continuous optical zoom ratio (3.0f .. 4.37f) on Telephoto. */
int nezha_camera_device_backend_set_optical_zoom(float zoom_ratio);

/* Set PMH0101 torch brightness (0.0f = off, 0.01f..1.0f = on) via /dev/nezha-torch. */
int nezha_camera_device_backend_set_torch(float level);

#endif
