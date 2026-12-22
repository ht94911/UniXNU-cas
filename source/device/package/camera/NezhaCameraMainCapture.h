/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_MAIN_CAPTURE_H
#define NEZHA_CAMERA_MAIN_CAPTURE_H

#include "NezhaCameraCamss1080.h"
#include "NezhaCameraDma.h"
#include "NezhaCameraLens.h"
#include "NezhaCameraOvx10500u.h"

#ifdef __cplusplus
extern "C" {
#endif

struct NezhaCameraStandbyControls {
    struct NezhaCameraOvxControlReadback sample;
    enum NezhaCameraCciStatus status;
    bool attempted;
};

/* Same IFE SID, one immutable page-table root and a single programming
 * owner. The capture coordinator serializes receiver start and stop.
 * Hardware buffers, the context and the per-receiver capture objects
 * must all outlive their last claimed receiver. */
struct NzRearDomain {
    const struct NzRearDmaPlan *plan;
    const ArmSmmu4KContextConfig *context;
    const ArmSmmu4KIo *io;
    struct NezhaCameraDmaAttachment attachment;
    struct NezhaCameraMainCapture *owner[NzDmaMaxReceivers];
    unsigned slot,bank;
    /* The shared lock and both callbacks must belong to this domain. */
    void *lock_owner;
    bool (*lock)(void *);
    void (*unlock)(void *);
    /* The final owner joins the fault IRQ before detach. On success
     * retain the configuration lock through SMR/bank retirement. */
    bool (*last_enter)(void *);
    bool retiring;
    bool failed;
};
struct NezhaCameraMainCaptureIo {
    const struct NezhaCameraRegisterIo *cci;
    const struct NezhaCamera1080Io *camss;
    const ArmSmmu4KIo *smmu;
    unsigned cci_queue_words;
    /* Optional paired hooks. The native shared SMMU owner supplies both
     * when configured; CCI and receiver work run outside this section. */
    void *dma_owner;
    bool (*dma_enter)(void *owner);
    void (*dma_leave)(void *owner);
    const struct NezhaCameraRegisterIo *tpg;
    /* Optional initial register snapshot after the complete sensor mode
     * is applied, before the receiver or sensor streams. Later queued
     * controls keep their actual in-stream readback and frame delay. */
    struct NezhaCameraStandbyControls *standby_controls;
    /* An independently identified secondary sensor has already completed
     * its bus-specific standby program. It must use its own stream control
     * only after the shared owner arms DMA and CSID. */
    struct NzSensor *secondary;
    const struct NzSensorBus *secondary_bus;
    bool fast_table;
    /* The same powered OVX, verified idle with its original geometry. */
    bool resume_table;
    struct NzRearDomain *rear;
    unsigned receiver;
};

struct NezhaCameraMainMode {
    uint16_t expected_identity;
    uint32_t width;
    uint32_t height;
    const struct NezhaCameraOvxModeWrite *standby;
    size_t standby_count;
    struct NezhaCamera1080Input input;
};

enum NezhaCameraCaptureStage {
    NezhaCaptureIdle,
    NezhaCaptureIdentity,
    NezhaCaptureStandby,
    NezhaCaptureDma,
    NezhaCaptureReceiver,
    NezhaCaptureStreamRequest,
};

struct NezhaCameraMainCapture {
    enum NezhaCameraCaptureStage stage;
    enum NezhaCameraCciStatus sensor_status;
    ArmSmmu4KStatus dma_status;
    struct NezhaCameraOvxIdentity identity;
    struct NezhaCameraCciObservation sensor_transfer;
    struct NezhaCameraDmaReadback dma_readback;
    struct NezhaCameraDmaAttachment dma;
    struct NzRearDomain *rear;
    unsigned receiver;
    const struct NezhaCamera1080Io *receiver_io;
    struct NezhaCameraRdi1080 layout;
    uint32_t completed_frames;
    uint8_t queued[2];
    unsigned queued_count;
    unsigned cpu_frames;
    /* Published idle mappings, disjoint from both CPU and queued frames. */
    unsigned ready_frames;
    size_t applied_writes;
    bool rdi_started;
    bool stream_may_be_on;
    bool uses_tpg;
    struct NzSensor *secondary;
    const struct NzSensorBus *secondary_bus;
};

static inline bool nz_capture_mapped(const struct NezhaCameraMainCapture *capture)
{
    if (!capture) return false;
    const struct NzRearDomain *d=capture->rear;
    if (!d) return capture->dma.context_active;
    return capture->receiver<NzDmaMaxReceivers && d->owner[capture->receiver]==capture &&
        d->plan && capture->receiver<d->plan->paths && d->attachment.bank==d->bank &&
        d->attachment.stream.count==1 && d->attachment.stream.bank==d->bank &&
        d->attachment.stream.streams[0].slot==d->slot &&
        d->attachment.stream.streams[0].sid==NezhaCameraIfeSid &&
        d->attachment.context_active && !d->attachment.needs_hardware_recovery &&
        d->attachment.stream.attached && !d->attachment.stream.poisoned && !d->failed;
}

/* Start with zeroed state. The platform owns live sensor power/CCI timing,
 * CSIPHY, camera clocks and DMA tables. The paired hooks cover only the
 * selected stream/slot/bank configuration; otherwise the caller owns it.
 * This only submits the stream. Count RUP and real BUF_DONE separately. */
bool nezha_camera_main_capture_start(const struct NezhaCameraMainCaptureIo *io,
    const struct NezhaCameraMainMode *mode, const struct NezhaCameraDmaPlan *buffers,
    const ArmSmmu4KContextConfig *context, unsigned slot, unsigned bank,
    unsigned poll_budget, struct NezhaCameraMainCapture *capture);

/* Consume exactly one BUF_DONE whose VFE consumed address agrees with
 * the queued head. A mismatch retains ownership and calls for a drain.
 * Keep all calls on the capture owner and synchronize before CPU access. */
bool nezha_camera_main_capture_complete_frame(struct NezhaCameraMainCapture *capture,
    const struct NezhaCamera1080Events *events, unsigned *buffer);

/* Replace the consumed address with an already published idle mapping.
 * Do this before reading/delivering a completed three-buffer pool frame.
 * The completed frame keeps its CPU claim and cannot be the replacement. */
bool nezha_camera_main_capture_queue_spare(const struct NezhaCameraMainCaptureIo *io,
    struct NezhaCameraMainCapture *capture);

/* Drop the CPU's claim after copying/processing and publication. A returned
 * third-pool frame becomes the next spare when two addresses are queued.
 * Two-buffer callers keep their original immediate requeue sequence. */
bool nezha_camera_main_capture_release_frame(const struct NezhaCameraMainCaptureIo *io,
    struct NezhaCameraMainCapture *capture, unsigned buffer, bool requeue);

/* The sole worker may recycle an additional completed frame between chunks
 * of a slow copy. Keep the older, CPU-owned frame out of both hardware slots.
 * Call only after the new completion's CPU/cache claim has been republished. */
bool nezha_camera_main_capture_recycle_while_copying(const struct NezhaCameraMainCaptureIo *io,
    struct NezhaCameraMainCapture *capture, unsigned buffer, unsigned held_buffer);

/* On a CCI failure retain the current mapping. Once the platform has
 * recovered that master, clear its recovery flag and retry stopping. */
bool nezha_camera_main_capture_request_stop(const struct NezhaCameraMainCaptureIo *io,
    struct NezhaCameraMainCapture *capture);

/* Pass dma_drained only after CPAS has acknowledged stop (or before any
 * capture start reached the receiver). A failed drain keeps the tables. */
bool nezha_camera_main_capture_finish_stop(const struct NezhaCameraMainCaptureIo *io,
    const ArmSmmu4KContextConfig *context, unsigned poll_budget,
    struct NezhaCameraMainCapture *capture, bool dma_drained);

#ifdef __cplusplus
}
#endif
#endif
