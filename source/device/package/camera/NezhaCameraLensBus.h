/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_LENS_BUS_H
#define NEZHA_CAMERA_LENS_BUS_H
#include "NezhaCameraLens.h"
#include "NezhaCameraOvx10500u.h"
#include "NezhaCameraCci.h"
#include "GeniI2c.h"
#include "NezhaCameraGpioI2c.h"
#ifdef __cplusplus
extern "C" {
#endif
struct NzLensBus {
    const struct NzModule *module;
    struct NezhaCameraRegisterIo regs;
    void (*wait)(void *,unsigned);
    GeniI2c geni;
    struct NzGpioI2c wire;
    struct NezhaCameraCciObservation cci;
    struct NzSensorBus ops;
    bool failed;
};
/* Register window and clock vote must already be exclusively owned. */
bool nz_lens_read_ae(struct NzLensBus *,struct NezhaCameraOvxControlReadback *);
bool nz_lens_gpio_bind(struct NzLensBus *,enum NzLens,const struct NzGpioI2c *);
bool nz_lens_bus_bind(struct NzLensBus *,enum NzLens,uint32_t,
    const struct NezhaCameraRegisterIo *,void (*)(void *,unsigned));
#ifdef __cplusplus
}
#endif
#endif
