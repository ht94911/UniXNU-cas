/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_QUP_H
#define NEZHA_CAMERA_QUP_H
#include "NezhaCameraRegisterIo.h"
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
struct NzQupVote {
    void *context;
    bool (*set)(void *,unsigned mask,unsigned *newly_owned);
    bool (*clear)(void *,unsigned owned);
    uint32_t (*read)(void *,unsigned offset);
    void (*wait_ms)(void *,unsigned);
};
struct NzQupLease {
    unsigned owned,engine;
    bool ready;
};
bool nz_qup_start(const struct NzQupVote *,uint32_t base,struct NzQupLease *);
bool nz_qup_stop(const struct NzQupVote *,struct NzQupLease *,bool drained);
#ifdef __cplusplus
}
#endif
#endif
