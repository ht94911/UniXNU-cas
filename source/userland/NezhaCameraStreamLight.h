/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_STREAM_LIGHT_H
#define NEZHA_CAMERA_STREAM_LIGHT_H
#include "NezhaLightProtocol.h"
#include <stdbool.h>
#include <stdint.h>
bool nz_capture_light_command(unsigned,unsigned,unsigned,struct NzLightRequest *);
void nz_photo_flash_setting(int);
bool nz_photo_flash_requested(void);
#endif
