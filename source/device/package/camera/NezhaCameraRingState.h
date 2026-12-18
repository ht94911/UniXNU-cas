/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_RING_STATE_H
#define NEZHA_CAMERA_RING_STATE_H

#include "NezhaCameraControl.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct NezhaCameraRingState {
    bool mapped;
    bool closed;
    bool waiter_active;
    bool frame_ready;
    bool slot_pinned;
    uint32_t active_slot;
    struct hakios_camera_frame header;
    uint32_t deliveries;
    uint32_t skipped;
    uint32_t timeouts;
};

void nezha_camera_ring_reset(struct NezhaCameraRingState *ring);
void nezha_camera_ring_set_mapped(struct NezhaCameraRingState *ring, bool mapped);
void nezha_camera_ring_close(struct NezhaCameraRingState *ring);

/* Called by capture worker when a DMA slot completes.
 * Returns true if the slot was published to userland and the worker MUST hold
 * it out of VFE DMA until nezha_camera_ring_worker_released() or timeout. */
bool nezha_camera_ring_offer(struct NezhaCameraRingState *ring, uint32_t slot,
    const struct hakios_camera_frame *header);

/* Called by capture worker when userland times out holding the offered slot. */
void nezha_camera_ring_expire(struct NezhaCameraRingState *ring, uint32_t slot);

/* Called by userland ACQUIRE ioctl: mark consumer waiting before sleep. */
bool nezha_camera_ring_begin_wait(struct NezhaCameraRingState *ring);
void nezha_camera_ring_end_wait(struct NezhaCameraRingState *ring);

/* Called by userland ACQUIRE ioctl when frame_ready is true.
 * Transitions frame_ready -> slot_pinned and outputs slot & header. */
bool nezha_camera_ring_claim(struct NezhaCameraRingState *ring, uint32_t *out_slot,
    struct hakios_camera_frame *out_header);

/* Called by userland RELEASE ioctl when Metal GPU ISP finishes with slot. */
bool nezha_camera_ring_release(struct NezhaCameraRingState *ring, uint32_t slot);

/* True while the capture worker must still hold `slot` for userland. */
bool nezha_camera_ring_slot_held(const struct NezhaCameraRingState *ring, uint32_t slot);

#ifdef __cplusplus
}
#endif
#endif
