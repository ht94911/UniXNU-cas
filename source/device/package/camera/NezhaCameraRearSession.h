/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_REAR_SESSION_H
#define NEZHA_CAMERA_REAR_SESSION_H
#include "NezhaCameraNativeIrq.h"
#include "NezhaCameraNativeSmmu.h"
#include "NezhaCameraRearPreview.h"
#ifdef __cplusplus
extern "C" {
#endif

/* The resource owner starts two physical rear paths in one domain.
 * They share a worker and never share an image buffer or IRQ queue.
 * Borrow these objects until the session has been unbound. */
struct NzRearInput {
    const struct NezhaCameraMainCaptureIo *io;
    struct NezhaCameraMainCapture *capture;
    const struct NezhaCameraRegisterIo *csid;
    struct NezhaCameraNativeIrq *irq;
};
struct NzRearChannel {
    struct NezhaCameraNativeMemory *pool;
    struct NezhaCameraNativeSmmu *domain;
    struct NezhaCameraNativeIrq *irq;
    struct NezhaCameraFrameMemoryIo frames;
};
struct NzRearSession {
    struct NzRoutes paths;
    struct NzHandoff handoff;
    struct NzRearDelivery delivery;
    struct NzRearChannel channel[2];
    const struct NzRearPreview *client;
    struct NzRearMemory *pool;
    unsigned last_shown;
    bool bound;
};
/* Use the sequence and mach timestamp from the last delivered primary
 * frame. No synthetic first frame may be used to establish the epoch. */
bool nz_rear_bind(struct NzRearSession *,struct NzRearMemory *,struct NezhaCameraNativeSmmu *,
    const struct NzRearPreview *,const struct NzRearInput inputs[2],
    uint32_t main_sequence,uint64_t main_ticks);
bool nz_rear_poll(struct NzRearSession *,unsigned *published);
bool nz_rear_unbind(struct NzRearSession *);
#ifdef __cplusplus
}
#endif
#endif
