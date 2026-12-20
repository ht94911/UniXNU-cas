/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_LENS_POWER_H
#define NEZHA_CAMERA_LENS_POWER_H
#include "NezhaCameraLens.h"
#ifdef __cplusplus
extern "C" {
#endif
enum NzSupply {
    NzBob1,NzBob2,NzVio,NzFrontAf,NzFrontA,NzFrontD,NzUltraAf,NzUltraA,
    NzUltraD,NzUltraCustom,NzTeleLdo,NzTeleMotion,NzTeleAf,NzSupplies,
    NzClock=NzSupplies,NzReset
};
struct NzVoteOps {
    void *context;
    /* Zero voltage releases this camera owner's request only. */
    bool (*supply)(void *,enum NzSupply,const char *,unsigned mv);
    bool (*pin)(void *,const struct NzModule *,bool mclk,bool active);
    void (*wait_ms)(void *,unsigned);
};
struct NzPower {
    unsigned owners[NzSupplies],mv[NzSupplies],held[5],active;
    unsigned failed_step,failed_mv; /* one-based resource, retained across rollback */
    bool fault;
};
/* Only call after bus, GPIO, RPMh and IRQ teardown completed. */
bool nz_lens_power_retire(struct NzPower *p);
bool nz_lens_power_up(struct NzPower *,const struct NzVoteOps *,enum NzLens);
bool nz_lens_power_down(struct NzPower *,const struct NzVoteOps *,enum NzLens,bool drained);
#ifdef __cplusplus
}
#endif
#endif
