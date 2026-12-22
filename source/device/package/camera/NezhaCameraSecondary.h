/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_SECONDARY_H
#define NEZHA_CAMERA_SECONDARY_H
#include "NezhaCameraLensBus.h"
#include "NezhaCameraRpmh.h"
#include "NezhaCameraMainCapture.h"
#ifdef __cplusplus
extern "C" {
#endif
struct NzBoardPort {
    /* Owner has acquired the selected controller, TLMM pins, CAMCC,
     * clocks and power domains. mclk is relative to CAMBISTMCLKCC+0x4000. */
    struct NezhaCameraRegisterIo gpio, mclk, i2c;
    struct NezhaCameraRpmh *rpmh;
    const uint8_t *db;
    size_t db_size;
    uint32_t i2c_base, phy_base;
    void (*wait_us)(void *,unsigned);
    bool use_gpio;
};
struct NzSecondary {
    const struct NzBoardPort *port;
    const struct NzModule *module;
    struct NzLensBus bus;
    struct NzSensor sensor;
    struct NezhaCameraMainPins pins;
    struct NezhaCameraRegisterIo clock;
    struct NzVoteOps ops;
    struct NzPower *power;
    bool bound;
    unsigned failed_at,geni_error,cci_phase,done;
};
/* Optional staged JN5 prepare shares the same validated power-up
 * sequence as a cold open. No RX or DMA resource belongs to this stage. */
bool nz_secondary_warm_begin(struct NzSecondary *,const struct NzBoardPort *,struct NzPower *,
    const uint8_t *,size_t,struct NzWarmup *,uint64_t);
bool nz_secondary_tele_idle(struct NzSecondary *,unsigned variant);
bool nz_secondary_warm_check(struct NzSecondary *);
bool nz_secondary_prepare(struct NzSecondary *, const struct NzBoardPort *,struct NzPower *,
    enum NzLens,const uint8_t *,size_t,unsigned);
bool nz_secondary_mode(struct NzSecondary *,struct NezhaCameraMainMode *,struct NezhaCameraMainCaptureIo *);
bool nz_secondary_stop_failed_sensor(struct NzSecondary *,struct NezhaCameraMainCapture *);
bool nz_secondary_shutdown(struct NzSecondary *,bool dma_detached,bool bus_drained);
#ifdef __cplusplus
}
#endif
#endif
