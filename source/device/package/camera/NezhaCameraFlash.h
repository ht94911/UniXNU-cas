/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_FLASH_H
#define NEZHA_CAMERA_FLASH_H
#include <Sm8850SpmiV8/Sm8850SpmiV8.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
enum NzLightUser { NzLightIdle, NzControlCenter, NzCameraTorch, NzPhotoPulse };
enum NzEmitter { NzYellow=9, NzCameraEmitter=NzYellow, NzWhite=6, NzBoth=15 };
struct NzLight {
    Sm8850SpmiV8 *bus;
    Sm8850SpmiChannel channel;
    uint64_t deadline, cooldown;
    unsigned mask, level;
    enum NzLightUser owner;
    bool probed, fault, armed;
};
/* The system thermal policy owns thresholds and hysteresis. A missing
 * sample or the highest stage blocks the lamp, independent of PMIC faults. */
bool nz_light_thermal_permits(uint32_t stage,int32_t centi_c,uint64_t last_ms,uint64_t now_ms);
bool nz_light_probe(struct NzLight *,Sm8850SpmiV8 *);
bool nz_light_set(struct NzLight *,enum NzLightUser,enum NzEmitter,
    unsigned level,unsigned duration_ms,uint64_t now,bool permitted);
bool nz_light_tick(struct NzLight *,uint64_t now,bool permitted);
bool nz_light_off(struct NzLight *);
#ifdef __cplusplus
}
#endif
#endif
