/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_FLASH_H
#define NEZHA_CAMERA_FLASH_H
#include <Sm8850SpmiV8/Sm8850SpmiV8.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
enum NzLightUser { NzLightIdle, NzControlCenter, NzCameraTorch, NzPhotoPulse };
enum NzEmitter { NzYellow=9, NzWhite=6, NzBoth=15 };
struct NzLight {
    Sm8850SpmiV8 *bus;
    Sm8850SpmiChannel channel;
    uint64_t deadline, cooldown;
    unsigned mask, level;
    enum NzLightUser owner;
    bool probed, fault, armed;
};
/* Serialized by one owner. Caller supplies fresh battery temperature in
 * deci-degrees C, a monotonic millisecond clock, and a periodic safety tick. */
bool nz_light_probe(struct NzLight *,Sm8850SpmiV8 *);
bool nz_light_set(struct NzLight *,enum NzLightUser,enum NzEmitter,
    unsigned level,unsigned duration_ms,uint64_t now,int battery);
bool nz_light_tick(struct NzLight *,uint64_t now,int battery);
bool nz_light_off(struct NzLight *);
#ifdef __cplusplus
}
#endif
#endif
