/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_PROFILE_H
#define NEZHA_CAMERA_PROFILE_H

#include "NezhaCameraCsiphy24.h"
#include "NezhaCameraOvx10500u.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    NezhaCameraProfileCapacity = 512 * 1024,
    NezhaCameraProfileLegacyCapacity = 128 * 1024,
    NezhaCameraProfileHeader = 192,
    NezhaCameraMultiSensorMax = 4,
};

struct NezhaCameraProfile {
    const uint8_t *bytes;
    size_t used_bytes, initialization_count, mode_count;
    uint32_t width, height;
    uint64_t data_rate;
    size_t alternate_initialization_count;
    uint8_t vendor, other_vendor, as1_version;
    bool epd_mode;
    struct NezhaCameraCsiphy24Profile phy;
};

/* Compact 8-byte sensor register write record for N27SEN01 multi-sensor sub-profiles
 * (Front OV50M, Rear Ultra S5KJN5, Rear Tele S5KHPE). */
struct NezhaCameraSensorRegWrite {
    uint16_t reg;
    uint16_t value;
    uint16_t delay_ms;
    uint8_t  val_bytes; /* 1 or 2 */
    uint8_t  flags;
};

struct NezhaCameraSensorProfile {
    const uint8_t *bytes;
    size_t used_bytes;
    uint32_t sensor_id;
    uint16_t chip_id;
    uint8_t  slave7;
    uint8_t  val_bytes;
    uint32_t width, height, stride;
    uint32_t bayer;
    uint64_t data_rate;
    const struct NezhaCameraSensorRegWrite *init_writes;
    size_t init_count;
    const struct NezhaCameraSensorRegWrite *mode_writes;
    size_t mode_count;
    struct NezhaCameraCsiphy24Profile phy;
};

/* Returns bitmask of sensors available in a profile blob (N27CAM01..04 -> 0x1,
 * N27CAM05 multi-sensor pack -> bitmask of valid packed sub-profiles). */
uint32_t nezha_camera_profile_sensor_mask(const uint8_t *bytes, size_t capacity);

/* Open the Rear Wide (sensor 0) profile — works on both legacy N27CAM01..04
 * and N27CAM05 multi-sensor containers. */
bool nezha_camera_profile_open(const uint8_t *bytes, size_t capacity,
    struct NezhaCameraProfile *profile);

/* Open a Phase 3 auxiliary sensor sub-profile (sensor_id 1=Front, 2=Ultra, 3=Tele)
 * from an N27CAM05 multi-sensor pack. */
bool nezha_camera_profile_open_sensor(const uint8_t *bytes, size_t capacity,
    uint32_t sensor_id, struct NezhaCameraSensorProfile *out);

bool nezha_camera_profile_writes(const struct NezhaCameraProfile *profile,
    struct NezhaCameraOvxModeWrite *out, size_t capacity);

bool nezha_camera_profile_revision_writes(const struct NezhaCameraProfile *profile,
    uint8_t vendor, uint8_t revision, struct NezhaCameraOvxModeWrite *out,
    size_t capacity, size_t *count);

extern const uint8_t nezha_camera_profile_slot[];
extern const uint64_t nezha_camera_profile_slot_size;

#ifdef __cplusplus
}
#endif
#endif
