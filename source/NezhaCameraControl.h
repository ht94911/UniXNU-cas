/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_CONTROL_H
#define NEZHA_CAMERA_CONTROL_H

#include "userland/upstream/hakios/hakios.camera.h"
#include <stddef.h>
#include <stdint.h>

/* Darwin _IOW('N', 0x31, struct hakios_camera_command), fixed 24-byte
 * input. Keep the original read-only frame descriptor; this one command
 * queues exposure/focus for its owner and never grants general vnode writes. */
#define NEZHA_CAMERA_EXPOSURE_IOCTL      0x80184e31UL

/* Phase 2 zero-copy DMA ring ioctls (read-only user mappings of wired WC DMA
 * frame descriptors; zero CPU frame copies between VFE RDI0 and Metal ISP). */
#define NEZHA_CAMERA_RING_SLOTS          3u
#define NEZHA_CAMERA_RING_VERSION        1u
#define NEZHA_CAMERA_RING_MAP_IOCTL      0x40284e32UL /* _IOR('N',  0x32, struct nezha_camera_ring_map) */
#define NEZHA_CAMERA_RING_ACQUIRE_IOCTL  0xc0804e33UL /* _IOWR('N', 0x33, struct nezha_camera_ring_frame) */
#define NEZHA_CAMERA_RING_RELEASE_IOCTL  0x80044e34UL /* _IOW('N',  0x34, uint32_t) */

/* Phase 3 multi-sensor & SEM1218S continuous optical zoom ioctls. */
#define NEZHA_CAMERA_SELECT_SENSOR_IOCTL 0x80104e35UL /* _IOW('N',  0x35, struct nezha_camera_sensor_select) */
#define NEZHA_CAMERA_ZOOM_IOCTL          0xc0104e36UL /* _IOWR('N', 0x36, struct nezha_camera_zoom_cmd) */
#define NEZHA_CAMERA_QUERY_CAPS_IOCTL    0x40204e37UL /* _IOR('N',  0x37, struct nezha_camera_caps) */

enum nezha_camera_sensor_id {
    NEZHA_CAM_SENSOR_WIDE  = 0u, /* cam-sensor0: OVX10500U 50MP + AK7316 AF */
    NEZHA_CAM_SENSOR_FRONT = 1u, /* cam-sensor1: OV50M 50MP (QUP2 SE1 + CSIPHY2) */
    NEZHA_CAM_SENSOR_ULTRA = 2u, /* cam-sensor2: S5KJN5 50MP + AK7316 AF (QUP2 SE0 + CSIPHY4) */
    NEZHA_CAM_SENSOR_TELE  = 3u, /* cam-sensor3: S5KHPE 200MP + SEM1218S 75-100mm Zoom/AF (CCI0 M0 + CSIPHY3) */
    NEZHA_CAM_SENSOR_COUNT = 4u,
};

struct nezha_camera_ring_map {
    uint32_t version;
    uint32_t slot_count;
    uint32_t slot_bytes;
    uint32_t flags;
    uint64_t slot_addr[NEZHA_CAMERA_RING_SLOTS];
};

struct nezha_camera_ring_frame {
    uint32_t slot_index;
    uint32_t timeout_ms;
    struct hakios_camera_frame header;
};

struct nezha_camera_sensor_select {
    uint32_t sensor_id;
    uint32_t mode_index;
    uint32_t reserved[2];
};

enum {
    NEZHA_CAMERA_ZOOM_FLAG_QUERY   = 1u << 0,
    NEZHA_CAMERA_ZOOM_FLAG_SETTLED = 1u << 1,
};

struct nezha_camera_zoom_cmd {
    uint32_t target_ratio_q16; /* 3.0x..4.37x in Q16.16 (0x30000..0x45eb8) */
    uint32_t actual_ratio_q16;
    uint32_t focal_mm_q16;     /* 75.0..100.0 mm in Q16.16 */
    uint32_t flags;
};

enum {
    NEZHA_CAMERA_CAP_ZERO_COPY_RING = 1u << 0,
    NEZHA_CAMERA_CAP_OPTICAL_ZOOM   = 1u << 1,
    NEZHA_CAMERA_CAP_MULTI_SENSOR   = 1u << 2,
};

struct nezha_camera_caps {
    uint32_t version;
    uint32_t sensor_mask;      /* bit i set if sensor i is packed in profile */
    uint32_t active_sensor;
    uint32_t feature_flags;
    uint32_t zoom_min_q16;     /* 3.0x = 0x30000 */
    uint32_t zoom_max_q16;     /* 4.37x = 0x45eb8 */
    uint32_t focal_min_mm_q16; /* 75mm */
    uint32_t focal_max_mm_q16; /* 100mm */
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct nezha_camera_ring_map) == 0x28, "ring_map size");
_Static_assert(sizeof(struct nezha_camera_ring_frame) == 0x80, "ring_frame size");
_Static_assert(sizeof(struct nezha_camera_sensor_select) == 0x10, "sensor_select size");
_Static_assert(sizeof(struct nezha_camera_zoom_cmd) == 0x10, "zoom_cmd size");
_Static_assert(sizeof(struct nezha_camera_caps) == 0x20, "caps size");
#endif

/* Original mode1 Q8 analog quantization, shared by the command producer
 * and CCI plan so a rounded request can match its later real readback. */
static inline uint16_t nezha_camera_control_gain_q8(uint32_t gain)
{
    uint32_t step=2,threshold=2u*256u;
    while(gain>threshold && step<256) {step<<=1;threshold<<=1;}
    return (uint16_t)(gain&~(step-1u));
}

#endif
