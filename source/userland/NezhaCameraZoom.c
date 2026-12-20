/* SPDX-License-Identifier: MIT
 * One logical back camera. Unlike the 0.5/1/5 factors on popsicle
 * (ios-hyper camera_device.c alt_for_zoom), these are user-facing factors
 * relative to nezha's main lens. Never pass them straight to raw crop(). */
#include "NezhaCameraZoom.h"
#include <math.h>
static float base(enum NzView v)
{
    return v==NzWideAngle?0.6f:v==NzLong?3.2f:1.0f;
}
bool nz_zoom_start(struct NzZoom *z,enum NzView lens,uint64_t token,uint32_t available)
{
    if (!z || !token || (lens!=NzMain && lens!=NzSelfie) || !(available&(1u<<lens))) return false;
    *z=(struct NzZoom){.current=lens,.available=available,.requested=1,.token=token,.next=token};
    return true;
}
bool nz_zoom_request(struct NzZoom *z,float x,uint64_t ms)
{
    if (!z || !z->token || !isfinite(x) || x<0.6f || x>8.0f) return false;
    enum NzView target=z->current;
    if (target==NzSelfie) {
        if (x<1) return false;
    } else {
        /* Switch back before a wider FOV would need negative cropping.
         * Hysteresis is in display units and retains the exact button stops. */
        if (x>=3.2f && (z->available&(1u<<NzLong))) target=NzLong;
        else if (x<(z->current==NzWideAngle?1.0f:0.97f)) target=NzWideAngle;
        else target=NzMain;
        if (!(z->available&(1u<<target))) return false;
    }
    if (target==z->current) z->pending=0;
    else if (target!=z->pending) {
        if (z->next>=UINT32_MAX) return false;
        ++z->next;
        z->pending=target;
        z->requested_at=ms;
    }
    z->requested=x;
    return true;
}
bool nz_zoom_timeout(struct NzZoom *z,uint64_t ms)
{
    if (!z || !z->pending || ms<z->requested_at || ms-z->requested_at<1200) return false;
    z->available&=~(1u<<z->pending);
    z->pending=0;
    if (z->requested<base(z->current)) z->requested=base(z->current);
    return true;
}
bool nz_zoom_frame(struct NzZoom *z,const struct NzZoomFrame *f,struct NzCrop *o)
{
    if (!z || !f || !o || !f->token || f->timestamp<=z->last_time ||
        f->height!=3072 || f->width!=(f->lens==NzLong?4080u:4096u) ||
        f->stride!=(f->lens==NzLong?5104u:5120u) || f->bytes!=f->stride*f->height) return false;
    if (z->pending && f->lens==z->pending && f->token==z->next) {
        z->current=z->pending;
        z->pending=0;
        z->token=f->token;
    }
    if (f->lens!=z->current || f->token!=z->token) return false;
    z->last_time=f->timestamp;
    o->optical=base(f->lens);
    float crop=z->requested/o->optical;
    o->digital=crop<1?1:crop>8?8:crop;
    o->display=o->optical*o->digital;
    return true;
}

/* Hardware may need more than the old-stream timeout to drain a sensor.
 * A valid first frame from the requested token wins, even if it arrived
 * late. Cancel only if the old stream actually resumed. */
bool nz_zoom_accept(struct NzZoom *z,const struct NzZoomFrame *frame,uint64_t now,
    struct NzCrop *crop,bool *cancel)
{
    if (!cancel) return false;
    *cancel=false;
    if (!nz_zoom_frame(z,frame,crop)) return false;
    if (nz_zoom_timeout(z,now)) *cancel=true;
    return true;
}
