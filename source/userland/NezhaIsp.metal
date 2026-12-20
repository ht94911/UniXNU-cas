/* SPDX-License-Identifier: MIT
 * RAW10 → graph-owned 420f/420v and BGRA, with a separate metering pass.
 * GPU dispatch model from ios-hyper 7c86b4b. Math follows the existing
 * Nezha Camera162 HakiOS ISP. This same file is exercised as C on hosts. */
#include "NezhaIspShared.h"
#ifdef __METAL_VERSION__
#define NZ_DEVICE device
#define NZ_FN kernel
#define NZ_SLOT(i) [[buffer(i)]]
#define NZ_ID [[thread_position_in_grid]]
#else
#define NZ_DEVICE
#define NZ_FN
#define NZ_SLOT(i)
#define NZ_ID
#endif
#define PARG const NZ_DEVICE struct NzParams *p
#define RAW const NZ_DEVICE NzU *raw
struct NzColor { float r,g,b; };

static inline __attribute__((always_inline)) NzU nzByte(RAW, NzU i)
{
    return (raw[i>>2]>>((i&3)*8))&255u;
}
static inline __attribute__((always_inline)) NzU nzSample(PARG, RAW, NzU x, NzU y)
{
    NzU i=y*p->pitch+(x>>2)*5;
    NzU v=(nzByte(raw,i+(x&3))<<2)|((nzByte(raw,i+4)>>((x&3)*2))&3);
    /* AIR's unsigned saturation intrinsic is unsupported on the A840
       frontend. RAW10 and black are both <=1023, so signed subtract
       followed by signed max has the same range and never overflows. */
    int linear=(int)v-(int)p->black;
    return linear>0?(NzU)linear:0u;
}
static inline __attribute__((always_inline)) NzU nzCell(PARG, RAW, NzU x, NzU y, NzU k)
{
    return nzSample(p,raw,x*2+(k&1),y*2+(k>>1));
}
static inline __attribute__((always_inline)) float nzLsc(PARG, NzU c, float u, float v)
{
    if (!p->shading) return 1;
    float gx=u*16, gy=v*12;
    NzU x=gx>=16?15:(NzU)gx, y=gy>=12?11:(NzU)gy;
    float a=gx-x,b=gy-y;
    NzU i=c*221+y*17+x;
    return (p->grid[i]*(1-a)+p->grid[i+1]*a)*(1-b)
          +(p->grid[i+17]*(1-a)+p->grid[i+18]*a)*b;
}
static inline __attribute__((always_inline)) float nzTone(PARG, NzU i, float r, float g, float b)
{
    float z=p->matrix[i]*r+p->matrix[i+1]*g+p->matrix[i+2]*b+0.5f;
    NzU j=z<=0?0:z>=4095?4095:(NzU)z;
    return (float)((p->lut[j>>2]>>((j&3)*8))&255u);
}
static inline __attribute__((always_inline)) struct NzColor nzColor(PARG, float r, float g, float b, float u, float v)
{
    r*=nzLsc(p,0,u,v); g*=nzLsc(p,1,u,v); b*=nzLsc(p,2,u,v);
    struct NzColor c={nzTone(p,0,r,g,b),nzTone(p,3,r,g,b),nzTone(p,6,r,g,b)};
    return c;
}
static inline __attribute__((always_inline)) float nzBlend(PARG, RAW, NzU x0, NzU x1, NzU y, float t, NzU k)
{
    return (1-t)*nzCell(p,raw,x0,y,k)+t*nzCell(p,raw,x1,y,k);
}
static inline __attribute__((always_inline)) struct NzColor nzPreview(PARG, RAW, NzU x, NzU y)
{
    NzU w=p->sw/2,h=p->sh/2;
    float fx=p->left+(x+0.5f)*p->cw/p->width-0.5f;
    float fy=p->top+(y+0.5f)*p->ch/p->height-0.5f;
    NzU i=fx<=0?0:fx>=w-1?w-1:(NzU)fx, j=i<w-1?i+1:i;
    NzU k=fy<=0?0:fy+0.5f>=h-1?h-1:(NzU)(fy+0.5f);
    float t=fx<i?0:fx-i;
    float r=nzBlend(p,raw,i,j,k,t,p->red), b=nzBlend(p,raw,i,j,k,t,p->red^3);
    float g=(nzBlend(p,raw,i,j,k,t,p->red^1)+nzBlend(p,raw,i,j,k,t,p->red^2))*0.5f;
    return nzColor(p,r,g,b,(float)i/(w-1),(float)k/(h-1));
}
static inline __attribute__((always_inline)) struct NzColor nzSite(PARG, RAW, NzU x, NzU y)
{
    /* Full-resolution stills retain the native site and interpolate other
       colours from a clamped 3x3 neighbourhood, including edge duplicates. */
    NzU r=0,g=0,b=0,nr=0,ng=0,nb=0;
    for (int dy=-1;dy<=1;++dy) {
        int sy=(int)y+dy;
        NzU j=sy<0?0:sy>=(int)p->sh?p->sh-1:(NzU)sy;
        for (int dx=-1;dx<=1;++dx) {
            int sx=(int)x+dx;
            NzU i=sx<0?0:sx>=(int)p->sw?p->sw-1:(NzU)sx;
            NzU v=nzSample(p,raw,i,j), k=((i&1)|((j&1)<<1))^p->red;
            if (!k) { r+=v; ++nr; }
            else if (k==3) { b+=v; ++nb; }
            else { g+=v; ++ng; }
        }
    }
    NzU own=((x&1)|((y&1)<<1))^p->red, v=nzSample(p,raw,x,y);
    return nzColor(p,own==0?(float)v:(float)r/nr,own==1||own==2?(float)v:(float)g/ng,
        own==3?(float)v:(float)b/nb,(float)x/(p->sw-1),(float)y/(p->sh-1));
}
static inline __attribute__((always_inline)) float nzBilerp(float a,float b,float c,float d,float tx,float ty)
{
    float t=a+tx*(b-a);
    return (float)(NzU)(t+ty*((c+tx*(d-c))-t)+0.5f);
}
static inline __attribute__((always_inline)) struct NzColor nzPhoto(PARG, RAW, NzU x, NzU y)
{
    float fx=2*p->left+(x+0.5f)*(2.0f*p->cw/p->width)-0.5f;
    float fy=2*p->top+(y+0.5f)*(2.0f*p->ch/p->height)-0.5f;
    NzU i=fx<=0?0:fx>=p->sw-1?p->sw-1:(NzU)fx, j=i<p->sw-1?i+1:i;
    NzU k=fy<=0?0:fy>=p->sh-1?p->sh-1:(NzU)fy, l=k<p->sh-1?k+1:k;
    float tx=fx<i?0:fx-i,ty=fy<k?0:fy-k;
    struct NzColor a=nzSite(p,raw,i,k);
    if (tx==0 && ty==0) return a;
    struct NzColor b=nzSite(p,raw,j,k),c=nzSite(p,raw,i,l),d=nzSite(p,raw,j,l);
    struct NzColor rgb={nzBilerp(a.r,b.r,c.r,d.r,tx,ty),nzBilerp(a.g,b.g,c.g,d.g,tx,ty),
        nzBilerp(a.b,b.b,c.b,d.b,tx,ty)};
    return rgb;
}
static inline __attribute__((always_inline)) NzU nzY(PARG,struct NzColor c)
{
    int r=(int)c.r, g=(int)c.g, b=(int)c.b;
    return ((p->video?16829*r+33039*g+6416*b+(16<<16):19595*r+38470*g+7471*b)+32768)>>16;
}
static inline __attribute__((always_inline)) NzU nzChroma(int v)
{
    int a=(v+(128<<18)+(1<<17)-1)>>18;
    return a<0?0:a>255?255:(NzU)a;
}
static inline __attribute__((always_inline)) void nzBlock(PARG, RAW, NZ_DEVICE NzPair *plane, NZ_DEVICE NzPair *uv,
    NzU gid, bool photo)
{
    if (gid>=p->width*p->height/4) return;
    NzU x=(gid%(p->width/2))*2, y=(gid/(p->width/2))*2;
    NzU l=p->rotate?p->width-1-x:x, r=p->rotate?l-1:l+1;
    NzU t=p->rotate?p->height-1-y:y, b=p->rotate?t-1:t+1;
    struct NzColor a0=photo?nzPhoto(p,raw,l,t):nzPreview(p,raw,l,t);
    struct NzColor a1=photo?nzPhoto(p,raw,r,t):nzPreview(p,raw,r,t);
    struct NzColor b0=photo?nzPhoto(p,raw,l,b):nzPreview(p,raw,l,b);
    struct NzColor b1=photo?nzPhoto(p,raw,r,b):nzPreview(p,raw,r,b);
    int R=(int)(a0.r+a1.r+b0.r+b1.r),G=(int)(a0.g+a1.g+b0.g+b1.g),B=(int)(a0.b+a1.b+b0.b+b1.b);
    NzU cb=nzChroma(p->video?-9714*R-19070*G+28784*B:-11058*R-21710*G+32768*B);
    NzU cr=nzChroma(p->video?28784*R-24103*G-4681*B:32768*R-27439*G-5329*B);
    plane[(y*p->yStride+x)/2]=(NzPair)(nzY(p,a0)|(nzY(p,a1)<<8));
    plane[((y+1)*p->yStride+x)/2]=(NzPair)(nzY(p,b0)|(nzY(p,b1)<<8));
    uv[((y/2)*p->uvStride+x)/2]=(NzPair)(cb|(cr<<8));
}
NZ_FN void nz_preview(PARG NZ_SLOT(0), RAW NZ_SLOT(1), NZ_DEVICE NzPair *out NZ_SLOT(2),
    NZ_DEVICE NzPair *uv NZ_SLOT(3), NzU gid NZ_ID)
{
    nzBlock(p,raw,out,uv,gid,false);
}
NZ_FN void nz_still(PARG NZ_SLOT(0), RAW NZ_SLOT(1), NZ_DEVICE NzPair *out NZ_SLOT(2),
    NZ_DEVICE NzPair *uv NZ_SLOT(3), NzU gid NZ_ID)
{
    nzBlock(p,raw,out,uv,gid,true);
}
NZ_FN void nz_bgra(PARG NZ_SLOT(0), RAW NZ_SLOT(1), NZ_DEVICE NzU *out NZ_SLOT(2), NzU gid NZ_ID)
{
    if (gid>=p->width*p->height) return;
    NzU x=gid%p->width,y=gid/p->width;
    struct NzColor c=nzPreview(p,raw,p->rotate?p->width-1-x:x,p->rotate?p->height-1-y:y);
    out[y*(p->yStride/4)+x]=(NzU)c.b|((NzU)c.g<<8)|((NzU)c.r<<16)|0xff000000u;
}

static inline __attribute__((always_inline)) float nzGreenBlock(PARG, RAW, NzU x, NzU y)
{
    NzU sum=0;
    for (NzU j=y;j<y+4;++j)
        for (NzU i=x;i<x+4;++i)
            sum+=nzCell(p,raw,i,j,p->red^1)+nzCell(p,raw,i,j,p->red^2);
    return (float)sum/32;
}
/* Each worker owns its histogram and accumulators, no global atomics.
 * Only partial sums are handed to the existing exposure / focus logic. */
NZ_FN void nz_measure(PARG NZ_SLOT(0), RAW NZ_SLOT(1),
    NZ_DEVICE struct NzMeter *partials NZ_SLOT(2), NzU gid NZ_ID)
{
    if (gid>=NzWorkers) return;
    NZ_DEVICE struct NzMeter *m=partials+gid;
    for (NzU j=0;j<64;++j) m->bins[j]=0;
    NzU w=(p->sw+7)/8, n=w*((p->sh+7)/8);
    NzU sr=0,sg=0,sb=0,greys=0,neutrals=0;
    float gr=0,gb=0,nr=0,nb=0;
    for (NzU i=gid;i<n;i+=NzWorkers) {
        NzU x=(i%w)*4, y=(i/w)*4;
        NzU r=nzCell(p,raw,x,y,p->red), b=nzCell(p,raw,x,y,p->red^3);
        NzU a=nzCell(p,raw,x,y,p->red^1), d=nzCell(p,raw,x,y,p->red^2),g=(a+d)/2;
        sr+=r; sg+=g; sb+=b;
        ++m->bins[g>>4];
        if (r>=863 || b>=863 || a>=863 || d>=863 || g<24) continue;
        float u=(float)x/(p->sw/2-1),v=(float)y/(p->sh/2-1);
        float cr=r*nzLsc(p,0,u,v),cg=g*nzLsc(p,1,u,v),cb=b*nzLsc(p,2,u,v);
        float wr=cr*p->balance[0]/cg, wb=cb*p->balance[2]/cg;
        gr+=cr/cg; gb+=cb/cg; ++greys;
        if (wr>0.75f && wr<1.33f && wb>0.75f && wb<1.33f) {
            nr+=cr/cg; nb+=cb/cg; ++neutrals;
        }
    }
    m->r=sr; m->g=sg; m->b=sb; m->greys=greys; m->neutrals=neutrals;
    m->gr=gr; m->gb=gb; m->nr=nr; m->nb=nb;
    float steps=0,level=0;
    for (NzU i=gid;i<p->aw*p->ah;i+=NzWorkers) {
        NzU x=p->ax+(i%p->aw)*4,y=p->ay+(i/p->aw)*4;
        float t=nzGreenBlock(p,raw,x,y);
        level+=t;
        if (x>p->ax) { float diff=t-nzGreenBlock(p,raw,x-4,y); steps+=diff*diff; }
        if (y>p->ay) { float diff=t-nzGreenBlock(p,raw,x,y-4); steps+=diff*diff; }
    }
    m->steps=steps; m->level=level;
}
