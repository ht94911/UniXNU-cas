/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_LENS_H
#define NEZHA_CAMERA_LENS_H
#include "NezhaCameraCamss1080.h"
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Stock physical IDs are not the DT sensor suffixes. */
enum NzLens { NzFront=1, NzWide=2, NzUltra=3, NzTele=4 };
enum NzBus { NzQup, NzCci };
struct NzModule {
    enum NzLens lens;
    enum NzBus bus;
    uint32_t base;
    uint8_t master, address;
    uint16_t chip_reg, chip;
    uint8_t mclk_pin, reset_pin, mode, value_bytes;
    uint32_t width, height, settle_ns;
    uint64_t bit_rate;
    struct NezhaCamera1080Input input;
};
struct NzPath {
    uint64_t token;
    uint32_t resource_mask;
    enum NzLens lens;
    uint64_t last_seq, last_time;
    struct NezhaCameraRdi1080 rdi;
    uint64_t mapped[NezhaCameraRdi1080MaxFrames];
    bool ready;
};
/* Caller holds the capture control lock. Each slot is one independently
 * owned CSID/VFE RDI0, not two writers targeting one image-address FIFO. */
struct NzRoutes {
    struct NzPath paths[2];
    uint64_t generation, live;
};
const struct NzModule *nz_module(enum NzLens);
uint64_t nz_reserve(struct NzRoutes *, unsigned slot, enum NzLens, uint32_t exclusive,
    const struct NezhaCameraFrameMapping *, unsigned);
bool nz_first_frame(struct NzRoutes *, uint64_t, uint64_t, uint64_t, uint32_t);
bool nz_publish(struct NzRoutes *, uint64_t, uint64_t *);
bool nz_release(struct NzRoutes *, uint64_t, bool, bool);

/* Device-specific transaction adapters own resources / power and actual
 * GENI or CCI transfers. Each write sends a complete big-endian message. */
struct NzSensorBus {
    void *ctx;
    bool (*read_id)(void *,const struct NzModule *,uint16_t,uint16_t *);
    bool (*write)(void *,const struct NzModule *,const uint8_t *,size_t);
    void (*delay_us)(void *,uint32_t);
    bool (*frame_counter)(void *,const struct NzModule *,uint8_t *);
};
struct NzSensor {
    const struct NzModule *module;
    bool standby, streaming, needs_reset;
};
/* One exclusive lease, immutable profile until committed or cancelled.
 * The capture owner checks its IRQ queue between slices. */
struct NzWarmup {
    struct NzSensor *sensor;
    const struct NzSensorBus *bus;
    const uint8_t *profile;
    size_t size,offset;
    uint64_t lease;
    unsigned remaining,bank;
};
enum NzWarmStatus { NzWarmRejected, NzWarmPending, NzWarmReady, NzWarmFault };
bool nz_warm_begin(struct NzWarmup *,uint64_t,struct NzSensor *,const struct NzSensorBus *,
    enum NzLens,const uint8_t *,size_t,unsigned);
enum NzWarmStatus nz_warm_step(struct NzWarmup *,uint64_t,unsigned);
bool nz_warm_finish(struct NzWarmup *,uint64_t);
bool nz_warm_cancel(struct NzWarmup *,uint64_t);

bool nz_sensor_profile_valid(enum NzLens,const uint8_t *,size_t,unsigned);
bool nz_sensor_prepare(struct NzSensor *, const struct NzSensorBus *, enum NzLens,
    const uint8_t *, size_t, unsigned verified_variant);
bool nz_sensor_stream(struct NzSensor *,const struct NzSensorBus *,bool);
#ifdef __cplusplus
}
#endif
#endif
