/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "NezhaIsp.metal"

static unsigned seed=41, cases;
static unsigned char byte(void) {
    seed=seed*1664525u+1013904223u;
    return (unsigned char)(seed>>24);
}

static void compare(unsigned cfa, unsigned shape, bool turned, bool shade, bool still,
                    enum NezhaCameraPreviewFormat format)
{
    static const unsigned sizes[][2]={{32,24},{18,22},{66,50},{64,48},{2,2},{80,10}};
    struct NezhaCameraPreview preview;
    nezha_camera_preview_init(&preview);
    struct isp *s=&preview.processing;
    s->turned=turned; s->zoom=shape==1?3.2f:shape==4?8:shape==5?1.42f:1;
    s->digital=1.25f; s->wb[0]=1.31f; s->wb[2]=1.22f;
    s->ccm[0][1]=-0.32f; s->ccm[2][0]=0.1f; s->lsc.on=shade;
    for (unsigned c=0;c<3;++c) for (unsigned j=0;j<13;++j) for (unsigned i=0;i<17;++i)
        s->lsc.gain[c][j][i]=0.95f+byte()/500.0f;
    struct NezhaCameraPreviewFrame f={64,48,84,cfa,64,1023};
    NzU raw[84*48/4];
    for (size_t i=0;i<sizeof(raw);++i) ((unsigned char *)raw)[i]=byte();
    NzU width=sizes[shape][0],height=sizes[shape][1];
    NzU size=height*(width*4+16),uv=height/2*(width+10);
    unsigned char *a=malloc(size+uv+8), *b=malloc(size+uv+8);
    memset(a,0xaf,size+uv+8); memset(b,0xaf,size+uv+8);
    struct NezhaCameraPreviewOutput out={format,width,height,{a,a+size},
        {width*4+16,width+10},{size,uv}};
    struct NzParams p;
    assert(!nz_isp_params(&p,&preview,&f,sizeof(raw)-1,&out,still,NULL));
    assert(nz_isp_params(&p,&preview,&f,sizeof(raw),&out,still,NULL));
    if (format==NezhaCameraPreviewBgra) {
        for (NzU i=0;i<width*height+63;++i) nz_bgra(&p,raw,(NzU *)a,i);
    } else {
        for (NzU i=0;i<width*height/4+63;++i)
            (still?nz_still:nz_preview)(&p,raw,(NzPair *)a,(NzPair *)(a+size),i);
    }
    out.plane[0]=b; out.plane[1]=b+size;
    assert((still?nezha_camera_still_render:nezha_camera_preview_render)(&preview,&f,
        (const unsigned char *)raw,sizeof(raw),&out));
    for (NzU i=0;i<size+uv+8;++i) {
        if (a[i]!=b[i]) {
            fprintf(stderr,"mismatch cfa=%u shape=%u rotate=%d lsc=%d still=%d format=%d at %u %u vs %u\n",
                cfa,shape,turned,shade,still,format,i,a[i],b[i]);
            abort();
        }
    }
    out.capacity[0]=size-1;
    assert(!nz_isp_params(&p,&preview,&f,sizeof(raw),&out,still,NULL));
    free(a);free(b);++cases;
}

static void stats(unsigned cfa)
{
    static struct NzMeter m[NzWorkers];
    struct NezhaCameraPreview state;
    nezha_camera_preview_init(&state);
    struct NezhaCameraPreviewFrame f={4096,3072,5120,cfa,64,1023};
    struct hakios_camera_frame h={.width=f.width,.height=f.height,.stride=f.stride,.bayer=cfa,.black=64};
    const size_t bytes=f.stride*f.height;
    unsigned char *raw=malloc(bytes);
    for (size_t i=0;i<bytes;++i) raw[i]=byte();
    struct NzParams p;
    const float win[4]={0.3f,0.3f,0.7f,0.7f};
    assert(nz_isp_params(&p,&state,&f,bytes,NULL,false,win));
    memset(m,0xcc,sizeof(m));
    for (unsigned i=0;i<NzWorkers+64;++i) nz_measure(&p,(NzU *)raw,m,i);
    struct isp_stats actual,expected;
    float af,lum,old;
    assert(nz_isp_reduce(&p,m,&actual,&af,&lum));
    isp_measure(&state.processing,&h,raw,&expected);
    assert(!memcmp(actual.hist,expected.hist,sizeof(actual.hist)));
    assert(!memcmp(actual.mean,expected.mean,sizeof(actual.mean)));
    assert(actual.bright==expected.bright && actual.neutral_cells==expected.neutral_cells &&
        actual.grey_cells==expected.grey_cells && actual.cells==expected.cells);
    for (unsigned i=0;i<2;++i) {
        assert(fabs(actual.neutral[i]-expected.neutral[i])<1e-5);
        assert(fabs(actual.grey[i]-expected.grey[i])<1e-5);
    }
    assert(fabs(af-isp_sharpness(&h,raw,win[0],win[1],win[2],win[3],&old))<1e-5);
    assert(fabs(lum-old)<0.001);
    ++m[0].bins[1];
    assert(!nz_isp_reduce(&p,m,&actual,&af,&lum));
    free(raw);
}
int main(void)
{
    for (unsigned c=0;c<4;++c) {
        stats(c);
        for (unsigned q=0;q<6;++q) for (unsigned t=0;t<2;++t)
            for (unsigned l=0;l<2;++l) for (unsigned f=0;f<3;++f) {
                compare(c,q,t,l,false,f);
                if (f) compare(c,q,t,l,true,f);
            }
    }
    printf("PASS %u byte-exact ISP cases, 4 full-sized RAW10 AE/AWB/AF cases\n",cases);
}
