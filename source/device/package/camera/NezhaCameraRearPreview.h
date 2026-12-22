/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_REAR_PREVIEW_H
#define NEZHA_CAMERA_REAR_PREVIEW_H
#include "NezhaCameraRearDelivery.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Calls from the sole worker, not an IRQ. Bind only after a real main
 * delivery. A client request outside the two active paths ends the pair
 * and goes through normal, validated drain and selection. */
struct NzRearPreview {
    bool (*snapshot)(uint32_t *seq,uint64_t *ticks);
    bool (*begin)(struct NzRearDelivery *);
    bool (*sync)(struct NzRearDelivery *);
    bool (*readback)(unsigned slot,uint64_t lease,uint32_t sequence,
        const struct NezhaCameraOvxControlReadback *);
    bool (*focus)(unsigned slot,uint64_t lease,uint32_t sequence,
        uint16_t min_dac,uint16_t max_dac,uint16_t current);
    bool (*end)(struct NzRearDelivery *);
    bool (*applied)(unsigned slot,uint64_t lease,uint32_t sequence,
        const struct NezhaCameraOvxControls *);
    bool (*seed)(unsigned slot,uint64_t lease,uint32_t sequence,enum NzLens target,
        struct NezhaCameraOvxControls *);
};
#ifdef __cplusplus
}
#endif
#endif
