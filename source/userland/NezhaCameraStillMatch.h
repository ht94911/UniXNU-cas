/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_STILL_MATCH_H
#define NEZHA_CAMERA_STILL_MATCH_H
#include <stdint.h>
#include <stdbool.h>
struct NzStillKey {
    uint64_t sequence,epoch,generation;
    int64_t pts;
    int32_t scale;
    uint32_t width,height;
};
static inline bool nz_still_equal(struct NzStillKey a,struct NzStillKey b)
{
    return a.sequence && a.sequence==b.sequence && a.generation && a.generation==b.generation &&
        a.pts>0 && a.pts==b.pts && a.scale>0 && a.scale==b.scale && a.epoch==b.epoch &&
        a.width==4096 && a.height==3072 && a.width==b.width && a.height==b.height;
}
#endif
