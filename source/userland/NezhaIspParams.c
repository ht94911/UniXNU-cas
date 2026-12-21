/* SPDX-License-Identifier: MIT */
#include "NezhaIspShared.h"
#include <math.h>
#include <string.h>

static bool plane_ok(const struct NezhaCameraPreviewOutput *o, unsigned i,
    size_t row, size_t rows, unsigned align)
{
    return o->plane[i] && !((uintptr_t)o->plane[i] % align) && !(o->stride[i] % align)
        && o->stride[i]>=row && o->stride[i]<=UINT32_MAX/rows
        && o->capacity[i]>=o->stride[i]*rows;
}

bool nz_isp_params(struct NzParams *p, const struct NezhaCameraPreview *state,
    const struct NezhaCameraPreviewFrame *f, size_t n, const struct NezhaCameraPreviewOutput *o,
    bool still, const float *window)
{
    if (!p || !state || !f || f->width<4 || f->height<4 || f->width>16384 || f->height>16384
        || f->width%4 || f->height%2 || f->stride%4 || f->stride<f->width/4*5
        || f->stride>UINT32_MAX/f->height || n<f->stride*f->height
        || f->bayer>3 || f->black!=64 || f->white!=1023) return false;
    const struct isp *s=&state->processing;
    memset(p,0,sizeof(*p));
    p->sw=f->width; p->sh=f->height; p->pitch=f->stride;
    p->red=f->bayer; p->black=f->black; p->rotate=s->turned;
    p->shading=s->lsc.on;
    _Static_assert(sizeof(p->grid)==sizeof(s->lsc.gain),"shading dimensions");
    if (p->shading) memcpy(p->grid,s->lsc.gain,sizeof(p->grid));
    memcpy(p->balance,s->wb,sizeof(p->balance));
    NzU w=f->width/2,h=f->height/2;
    if (!o) {
        if (window && window[0]>=0 && window[1]>=0 && window[2]<=1 && window[3]<=1
            && window[2]>window[0] && window[3]>window[1]) {
            p->ax=(NzU)(window[0]*w); p->ay=(NzU)(window[1]*h);
            p->aw=((NzU)(window[2]*w)-p->ax)/4;
            if (p->aw>512) p->aw=512;
            p->ah=((NzU)(window[3]*h)-p->ay)/4;
        }
        return true;
    }
    if (!o->width || !o->height || o->width%2 || o->height%2 ||
        o->width>8192 || o->height>8192 || (unsigned)o->format>NezhaCameraPreviewNv12Video)
        return false;
    p->width=o->width; p->height=o->height;
    p->video=o->format==NezhaCameraPreviewNv12Video;
    p->bgra=o->format==NezhaCameraPreviewBgra;
    if (!plane_ok(o,0,p->width*(p->bgra?4:1),p->height,p->bgra?4:2)
        || (!p->bgra && !plane_ok(o,1,p->width,p->height/2,2))) return false;
    p->yStride=(NzU)o->stride[0]; p->uvStride=p->bgra?0:(NzU)o->stride[1];
    /* BWStillImageScalerNode applies digital zoom once downstream (Camera162). */
    float zoom=still && !state->optical_still?1.0f:s->zoom;
    if (!(zoom>=1.0f && zoom<=8.0f)) return false;
    if (p->width*h>p->height*w) h=w*p->height/p->width;
    else w=h*p->width/p->height;
    p->cw=(NzU)(w/zoom); p->ch=(NzU)(h/zoom);
    if (p->cw<2) p->cw=2;
    if (p->ch<2) p->ch=2;
    p->left=(p->sw/2-p->cw)/2; p->top=(p->sh/2-p->ch)/2;
    for (unsigned i=0;i<9;++i)
        p->matrix[i]=s->ccm[i/3][i%3]*s->wb[i%3]*s->digital*4.0f;
    memcpy(p->lut,s->preview?s->preview_gamma:s->gamma,sizeof(p->lut));
    return true;
}

bool nz_isp_reduce(const struct NzParams *p, const struct NzMeter *partial, struct isp_stats *s,
    float *sharpness, float *level)
{
    if (!p || !partial || !s || !sharpness || !level) return false;
    memset(s,0,sizeof(*s));
    double steps=0, brightness=0;
    for (unsigned k=0;k<NzWorkers;++k) {
        const struct NzMeter *m=partial+k;
        for (unsigned j=0;j<64;++j) s->hist[j]+=m->bins[j];
        s->mean[0]+=m->r; s->mean[1]+=m->g; s->mean[2]+=m->b;
        s->grey_cells+=m->greys; s->neutral_cells+=m->neutrals;
        s->grey[0]+=m->gr; s->grey[1]+=m->gb;
        s->neutral[0]+=m->nr; s->neutral[1]+=m->nb;
        brightness+=m->level; steps+=m->steps;
    }
    for (unsigned j=0;j<64;++j) s->cells+=s->hist[j];
    if (!s->cells || s->cells!=((p->sw+7)/8)*((p->sh+7)/8) ||
        s->grey_cells>s->cells || s->neutral_cells>s->grey_cells ||
        !isfinite(brightness+steps+s->grey[0]+s->grey[1]+s->neutral[0]+s->neutral[1]))
        return false;
    for (unsigned j=0;j<3;++j) s->mean[j]/=s->cells;
    for (unsigned j=0;j<2;++j) {
        if (s->grey_cells) s->grey[j]/=s->grey_cells;
        if (s->neutral_cells) s->neutral[j]/=s->neutral_cells;
    }
    for (int j=63,above=0;j>=0;--j) {
        above+=s->hist[j];
        if ((unsigned)above*100>=s->cells) { s->bright=j*16+8; break; }
    }
    double count=(double)p->aw*p->ah;
    double mean=count?brightness/count:0;
    *level=(float)mean;
    *sharpness=mean>0?(float)(steps/count/(mean*mean)):0;
    return true;
}
