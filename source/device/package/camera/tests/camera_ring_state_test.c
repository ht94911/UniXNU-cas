/* SPDX-License-Identifier: MIT */
#include "NezhaCameraRingState.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    struct NezhaCameraRingState ring;
    nezha_camera_ring_reset(&ring);

    struct hakios_camera_frame hdr = {0};
    memcpy(hdr.magic, HAKIOS_CAMERA_MAGIC, 8);
    hdr.header_bytes = sizeof(hdr);
    hdr.width = 4096;
    hdr.height = 3072;
    hdr.stride = 5120;
    hdr.sequence = 1;
    hdr.time = 1000;

    // 1. Unmapped ring refuses offer & wait
    assert(!nezha_camera_ring_offer(&ring, 0, &hdr));
    assert(!nezha_camera_ring_begin_wait(&ring));

    // 2. Map ring: offer without waiter skips cleanly
    nezha_camera_ring_set_mapped(&ring, true);
    assert(!nezha_camera_ring_offer(&ring, 0, &hdr));
    assert(ring.skipped == 1);

    // 3. Waiter arrives -> offer succeeds -> slot held -> claim -> release
    assert(nezha_camera_ring_begin_wait(&ring));
    assert(nezha_camera_ring_offer(&ring, 2, &hdr));
    assert(nezha_camera_ring_slot_held(&ring, 2));
    assert(!nezha_camera_ring_slot_held(&ring, 0));
    // Second offer while slot 2 is held skips without clobbering slot 2
    hdr.sequence = 2;
    assert(!nezha_camera_ring_offer(&ring, 1, &hdr));
    assert(ring.skipped == 2);

    uint32_t got_slot = 99;
    struct hakios_camera_frame got_hdr = {0};
    assert(nezha_camera_ring_claim(&ring, &got_slot, &got_hdr));
    assert(got_slot == 2 && got_hdr.sequence == 1);
    assert(nezha_camera_ring_slot_held(&ring, 2));
    // Double begin_wait while pinned must fail
    assert(!nezha_camera_ring_begin_wait(&ring));
    // Wrong slot release fails
    assert(!nezha_camera_ring_release(&ring, 1));
    assert(nezha_camera_ring_slot_held(&ring, 2));
    // Correct release succeeds
    assert(nezha_camera_ring_release(&ring, 2));
    assert(!nezha_camera_ring_slot_held(&ring, 2));

    // 4. Timeout expiration frees stuck slot cleanly
    hdr.sequence = 3;
    assert(nezha_camera_ring_begin_wait(&ring));
    assert(nezha_camera_ring_offer(&ring, 1, &hdr));
    assert(nezha_camera_ring_claim(&ring, &got_slot, &got_hdr));
    assert(got_slot == 1);
    nezha_camera_ring_expire(&ring, 1);
    assert(!nezha_camera_ring_slot_held(&ring, 1));
    assert(ring.timeouts == 1);
    assert(!nezha_camera_ring_release(&ring, 1));

    // 5. Close releases waiter/pinned cleanly
    hdr.sequence = 4;
    assert(nezha_camera_ring_begin_wait(&ring));
    assert(nezha_camera_ring_offer(&ring, 0, &hdr));
    nezha_camera_ring_close(&ring);
    assert(!nezha_camera_ring_slot_held(&ring, 0));
    assert(!nezha_camera_ring_claim(&ring, &got_slot, &got_hdr));

    printf("PASS camera_ring_state_test (5/5 zero-copy handoff, pin, timeout & close cases)\n");
    return 0;
}
