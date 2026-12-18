/* SPDX-License-Identifier: MIT */
#include "NezhaCameraRingState.h"
#include <string.h>

void nezha_camera_ring_reset(struct NezhaCameraRingState *ring)
{
    if (!ring) return;
    memset(ring, 0, sizeof(*ring));
}

void nezha_camera_ring_set_mapped(struct NezhaCameraRingState *ring, bool mapped)
{
    if (!ring) return;
    ring->mapped = mapped;
    if (!mapped) {
        ring->frame_ready = false;
        ring->slot_pinned = false;
        ring->waiter_active = false;
    }
}

void nezha_camera_ring_close(struct NezhaCameraRingState *ring)
{
    if (!ring) return;
    ring->closed = true;
    ring->frame_ready = false;
    ring->slot_pinned = false;
    ring->waiter_active = false;
}

bool nezha_camera_ring_offer(struct NezhaCameraRingState *ring, uint32_t slot,
    const struct hakios_camera_frame *header)
{
    if (!ring || !header || slot >= NEZHA_CAMERA_RING_SLOTS) return false;
    if (!ring->mapped || ring->closed) return false;
    if (!ring->waiter_active || ring->frame_ready || ring->slot_pinned) {
        ring->skipped++;
        return false;
    }
    ring->active_slot = slot;
    ring->header = *header;
    ring->frame_ready = true;
    ring->deliveries++;
    return true;
}

void nezha_camera_ring_expire(struct NezhaCameraRingState *ring, uint32_t slot)
{
    if (!ring) return;
    if ((ring->frame_ready || ring->slot_pinned) && ring->active_slot == slot) {
        ring->frame_ready = false;
        ring->slot_pinned = false;
        ring->timeouts++;
    }
}

bool nezha_camera_ring_begin_wait(struct NezhaCameraRingState *ring)
{
    if (!ring || !ring->mapped || ring->closed || ring->slot_pinned) return false;
    ring->waiter_active = true;
    return true;
}

void nezha_camera_ring_end_wait(struct NezhaCameraRingState *ring)
{
    if (!ring) return;
    ring->waiter_active = false;
}

bool nezha_camera_ring_claim(struct NezhaCameraRingState *ring, uint32_t *out_slot,
    struct hakios_camera_frame *out_header)
{
    if (!ring || !out_slot || !out_header) return false;
    if (!ring->mapped || ring->closed || !ring->frame_ready || ring->slot_pinned) return false;
    ring->frame_ready = false;
    ring->slot_pinned = true;
    ring->waiter_active = false;
    *out_slot = ring->active_slot;
    *out_header = ring->header;
    return true;
}

bool nezha_camera_ring_release(struct NezhaCameraRingState *ring, uint32_t slot)
{
    if (!ring || slot >= NEZHA_CAMERA_RING_SLOTS) return false;
    if (!ring->slot_pinned || ring->active_slot != slot) return false;
    ring->slot_pinned = false;
    return true;
}

bool nezha_camera_ring_slot_held(const struct NezhaCameraRingState *ring, uint32_t slot)
{
    if (!ring || !ring->mapped || ring->closed) return false;
    return (ring->frame_ready || ring->slot_pinned) && ring->active_slot == slot;
}
