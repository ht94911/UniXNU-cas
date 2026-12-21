/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_ZOOM_H
#define NEZHA_CAMERA_ZOOM_H
#include <stdbool.h>
#include <stdint.h>
enum NzView { NzSelfie=1, NzMain=2, NzWideAngle=3, NzLong=4 };
struct NzZoom {
    enum NzView current, pending;
    uint32_t available;
    uint64_t token, last_time, next, requested_at;
    float requested;
    /* Populated only when the producer explicitly acknowledges warmup
     * on this logical epoch. Zero preserves the single-channel protocol. */
    uint64_t warm_until;
};
struct NzZoomFrame {
    enum NzView lens;
    uint64_t token, timestamp;
    uint32_t width, height, stride, bytes;
};
struct NzCrop {
    float optical, digital, display;
};
bool nz_zoom_start(struct NzZoom *,enum NzView,uint64_t,uint32_t);
bool nz_zoom_request(struct NzZoom *,float,uint64_t);
bool nz_zoom_frame(struct NzZoom *,const struct NzZoomFrame *,struct NzCrop *);
bool nz_zoom_accept(struct NzZoom *,const struct NzZoomFrame *,uint64_t,struct NzCrop *,bool *);
bool nz_zoom_warming(struct NzZoom *,uint64_t token,uint64_t deadline);
bool nz_zoom_timeout(struct NzZoom *,uint64_t);
#endif
