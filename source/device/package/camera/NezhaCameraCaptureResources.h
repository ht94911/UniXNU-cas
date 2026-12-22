/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_CAPTURE_RESOURCES_H
#define NEZHA_CAMERA_CAPTURE_RESOURCES_H

#include "NezhaCameraCamcc.h"
#include "NezhaCameraCpas.h"
#include "NezhaCameraAon.h"
#include "NezhaCameraCrm.h"
#include "NezhaCameraCsiphy24.h"
#include "NezhaCameraIfeRsc.h"
#include "NezhaCameraRpmh.h"

#ifdef __cplusplus
extern "C" {
#endif

struct NezhaCameraCaptureResourceIo {
    const struct NezhaCameraGccIo *gcc;
    const struct NezhaCameraRegisterIo *camcc, *crm, *crmc, *crm_common, *ife_rsc, *cpas;
    const struct NezhaCameraCsiphy24Io *phy;
    struct NezhaCameraRpmh *rpmh;
};

enum NezhaCameraResourceStep {
    NezhaResourcesIdle, NezhaResourcesArc, NezhaResourcesPhyRails, NezhaResourcesInterface,
    NezhaResourcesTop, NezhaResourcesPll0, NezhaResourcesCrmIdentity, NezhaResourcesCrmClock,
    NezhaResourcesCciClock, NezhaResourcesCaptureClock, NezhaResourcesIfeRsc,
    NezhaResourcesCpas, NezhaResourcesPhy, NezhaResourcesReady,
};

/* Extra path under the primary's CPAS and clock topology. This path
 * does not own the global CAMNOC handshake or any camera SID. */
struct NzSiblingResources {
    const struct NezhaCameraCaptureResourceIo *base;
    const struct NezhaCameraRegisterIo *rsc;
    const struct NezhaCameraCsiphy24Io *phy_io;
    const struct NezhaCameraCsiphy24Profile *cphy;
    const struct NzDphyProfile *dphy;
    struct NezhaCameraCrmLease tfe;
    struct NezhaCameraCaptureClocks capture;
    struct NezhaCameraIfeRsc ife;
    struct NzAonSelection selection;
    struct NezhaCameraCsiphy24State phy;
    unsigned index,receiver;
    bool voted,ready;
};

struct NezhaCameraCaptureResources {
    enum NezhaCameraResourceStep step, cleanup_step;
    unsigned status, detail, cleanup_status;
    struct NezhaCameraInterfaces interfaces;
    struct NezhaCameraCamccLease top;
    struct NezhaCameraPll0Lease pll0;
    struct NezhaCameraCrmLease clocks[4];
    struct NezhaCameraCaptureClocks capture;
    struct NezhaCameraIfeRsc ife;
    struct NezhaCameraCpas cpas;
    struct NzAonSelection selection;
    uint32_t rx_rate,csid_rate;
    /* Request the maximum RX floor at startup, before streaming. */
    bool paired;
    struct NzSiblingResources *sibling;
    struct NezhaCameraCsiphy24State phy;
    /* Optional immutable board D-PHY table, retained through stop. */
    const struct NzDphyProfile *dphy;
};

/* Normal worker, with exclusive camera and RPMh ownership. No capture or
 * sensor MMIO runs before this sequence succeeds. A null profile selects
 * the internal test generator and leaves the sensor/PHY rails off. */
bool nezha_camera_capture_resources_start(const struct NezhaCameraCaptureResourceIo *io,
    const struct NezhaCameraIfeBandwidth *bandwidth, const struct NezhaCameraCsiphy24Profile *profile,
    struct NezhaCameraCaptureResources *state);

/* The coordinator provides a distinct DRV aperture and a validated
 * PHY table. Call before arming either RDI. A failed partial start
 * remains owned until the common drain and the sibling stop succeed. */
bool nz_sibling_start(const struct NezhaCameraCaptureResourceIo *,
    struct NezhaCameraCaptureResources *,struct NzSiblingResources *,
    const struct NezhaCameraRegisterIo *ife_rsc,const struct NezhaCameraCsiphy24Io *phy,
    const struct NezhaCameraIfeBandwidth *bandwidth,
    const struct NezhaCameraCsiphy24Profile *cphy,const struct NzDphyProfile *dphy);
bool nz_sibling_stop(const struct NezhaCameraCaptureResourceIo *,
    struct NezhaCameraCaptureResources *,struct NzSiblingResources *,
    const struct NezhaCameraIfeBandwidth *clear,bool sensor_quiet,bool detached);

/* Stop producers, then establish a positive DMA drain. The caller keeps
 * translation and buffers alive until this succeeds. */
bool nezha_camera_capture_resources_drain(const struct NezhaCameraCaptureResourceIo *io,
    struct NezhaCameraCaptureResources *state, bool producers_stopped);

/* After CCI/sensor cleanup and SMMU detach, release the dependencies from
 * child to parent. The first missing acknowledgement retains its parents. */
bool nezha_camera_capture_resources_stop(const struct NezhaCameraCaptureResourceIo *io,
    const struct NezhaCameraIfeBandwidth *clear, const struct NezhaCameraCsiphy24Profile *profile,
    struct NezhaCameraCaptureResources *state, bool sensor_quiet, bool dma_detached);

#ifdef __cplusplus
}
#endif
#endif
