/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_REAR_DELIVERY_H
#define NEZHA_CAMERA_REAR_DELIVERY_H
#include "NezhaCameraHandoff.h"
#include "NezhaCameraFrameProbe.h"
#ifdef __cplusplus
extern "C" {
#endif

/* One worker owns both RDI queues. Route changes are processed on this
 * worker, never from the SPI handlers. Stage must copy synchronously to
 * unpublished storage and may not retain the supplied RAW mapping. */
struct NzRearSource {
    const struct NezhaCameraMainCaptureIo *io;
    struct NezhaCameraMainCapture *capture;
    const struct NezhaCameraRegisterIo *csid;
    const struct NezhaCameraFrameMemoryIo *memory;
    uint64_t lease;
};
struct NzRearOutput {
    void *context;
    bool (*running)(void *);
    bool (*wanted)(void *);
    bool (*exposure)(void *,enum NzLens,uint64_t lease,uint32_t sequence);
    bool (*stage)(void *,enum NzLens,const struct NzReadyFrame *,
        const struct NezhaCameraRaw10Layout *,const uint8_t *);
    /* Called once for every successful stage, including stale or failed
     * returns. Commit and presentation are intentionally distinct. */
    void (*finish)(void *,bool commit);
    /* Optional device-owned commit under the same lock as the logical
     * zoom selector. Validate the request again after the RAW copy. */
    bool (*publish)(void *,struct NzHandoff *,struct NzRoutes *,unsigned,
        const struct NzReadyFrame *);
};
struct NzRearDelivery {
    struct NzRearSource source[2];
    struct NzRoutes *paths;
    struct NzHandoff *selection;
    const struct NzRearOutput *out;
    unsigned failed_mask;
    enum NezhaCameraFrameStatus status[2];
    bool busy;
    /* Installed only for the synchronous staging call. The held
     * mapping remains unavailable to either VFE while copying. */
    bool (*service_copy)(struct NzRearDelivery *,const uint8_t *);
    const uint8_t *copy_source;
    unsigned copy_slot;
    uint64_t recycled[2];
};
/* Service at most one buffer per path, never sleep. Return a published
 * path bit, or zero if neither can deliver a fresh frame. Check status
 * before attempting recovery. Failed resources remain caller-owned. */
unsigned nz_rear_service(struct NzRearDelivery *);
#ifdef __cplusplus
}
#endif
#endif
