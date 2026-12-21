/* SPDX-License-Identifier: MIT
 * Camera163. Like ios-hyper's gpu_isp.c, qualify real compute before use.
 * NativeAdrenoMetalV2 imports the RAW and individual graph-owned planes,
 * including sub-page views. Never stage or memcpy an output image. */
#import <Metal/Metal.h>
#import <Foundation/Foundation.h>
#include <math.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "NezhaIspShared.h"
#include "NezhaIspLibrary.h"

enum { Measure, Preview, Still, Bgra, Count };
static id<MTLDevice> gpu;
static id<MTLCommandQueue> commands;
static id<MTLComputePipelineState> pipelines[Count];
static id<MTLBuffer> params, meters;
static atomic_bool ready;
/* Set only by a completed command reporting the adapter's failed batch
 * commit. Never replay an outstanding command or a numeric mismatch. */
static bool submit_rejected;
static unsigned long counts[Count];
/* One hardware owner and one serial Fig producer. Keep scratch protected
 * during session handovers too. The reader's busy bit covers all outputs. */
static id<MTLBuffer> view(void *p, size_t bytes)
{
    if (!p || !bytes || bytes>UINT32_MAX) return nil;
    id<MTLBuffer> b=[gpu newBufferWithBytesNoCopy:p length:bytes
        options:MTLResourceStorageModeShared deallocator:nil];
    return b.contents==p && b.length>=bytes?b:nil;
}
static bool compute(unsigned kind, const uint8_t *raw, const struct NezhaCameraPreviewOutput *o)
{
    struct NzParams *p=params.contents;
    id<MTLBuffer> src=view((void *)raw,(size_t)p->pitch*p->sh);
    id<MTLBuffer> y=kind==Measure?meters:view(o->plane[0],(size_t)p->yStride*p->height);
    id<MTLBuffer> uv=(kind==Measure || kind==Bgra)?nil:
        view(o->plane[1],(size_t)p->uvStride*(p->height/2));
    if (!src || !y || ((kind==Preview || kind==Still) && !uv)) {
        fprintf(stderr,"nezha-camera: ISP import stage=%u raw=%d y=%d uv=%d\n",kind,!!src,!!y,!!uv);
        return false;
    }
    id<MTLCommandBuffer> cb=[commands commandBuffer];
    id<MTLComputeCommandEncoder> enc=[cb computeCommandEncoder];
    if (!cb || !enc) return false;
    [enc setComputePipelineState:pipelines[kind]];
    [enc setBuffer:params offset:0 atIndex:0];
    [enc setBuffer:src offset:0 atIndex:1];
    [enc setBuffer:y offset:0 atIndex:2];
    if (uv) [enc setBuffer:uv offset:0 atIndex:3];
    NSUInteger n=kind==Measure?NzWorkers:p->width*p->height/(kind==Bgra?1:4);
    [enc dispatchThreadgroups:MTLSizeMake((n+NzGroup-1)/NzGroup,1,1)
        threadsPerThreadgroup:MTLSizeMake(NzGroup,1,1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status!=MTLCommandBufferStatusCompleted || cb.error) {
        NSError *e=cb.error;
        submit_rejected=cb.status==MTLCommandBufferStatusError && e.code==-2 &&
            [e.domain isEqualToString:@"org.blu-sharky.NativeAdrenoMetalV2"] &&
            [e.localizedDescription isEqualToString:@"nm_v2_batch_commit failed"];
        NSLog(@"nezha-camera: ISP command %u status=%lu %@",kind,(unsigned long)cb.status,cb.error);
        return false;
    }
    return true;
}

/* Startup-only synthetic data. Include nontrivial Bayer colours, digital
 * zoom, the still crop, different Y/UV pitches and a metering comparison. */
static bool qualify(uint8_t *mem)
{
    struct NezhaCameraPreview state;
    nezha_camera_preview_init(&state);
    state.processing.zoom=2;
    struct NezhaCameraPreviewFrame f={64,48,80,3,64,1023};
    uint8_t *raw=mem+128, *actual=mem+16384, *expect=mem+32768;
    for (unsigned i=0;i<3840;++i) raw[i]=(uint8_t)(i*37+(i/80)*23);
    struct NzParams *p=params.contents;
    float win[4]={0,0,1,1}, af=0,lum=0, ref_lum=0;
    struct isp_stats meter,old;
    struct hakios_camera_frame h={.width=64,.height=48,.stride=80,.bayer=3,.black=64};
    if (!nz_isp_params(p,&state,&f,3840,NULL,false,win) || !compute(Measure,raw,NULL) ||
        !nz_isp_reduce(p,meters.contents,&meter,&af,&lum)) {
        fprintf(stderr,"nezha-camera: ISP metering dispatch or reduction rejected\n");
        return false;
    }
    isp_measure(&state.processing,&h,raw,&old);
    float ref_af=isp_sharpness(&h,raw,0,0,1,1,&ref_lum);
    if (memcmp(meter.hist,old.hist,sizeof(old.hist)) || memcmp(meter.mean,old.mean,sizeof(old.mean))
        || fabsf(af-ref_af)>0.001f || fabsf(lum-ref_lum)>0.001f) {
        fprintf(stderr,"nezha-camera: ISP meter mismatch RGB=%.2f/%.2f/%.2f af=%.4f/%.4f luma=%.3f/%.3f\n",
            meter.mean[0],meter.mean[1],meter.mean[2],(double)af,(double)ref_af,(double)lum,(double)ref_lum);
        return false;
    }
    for (unsigned i=Preview;i<Count;++i) {
        struct NezhaCameraPreviewOutput o={
            .format=i==Bgra?NezhaCameraPreviewBgra:i==Still?NezhaCameraPreviewNv12Video:NezhaCameraPreviewNv12Full,
            .width=32,.height=24,.plane={actual,actual+4096},
            .stride={i==Bgra?144u:48u,64},.capacity={4096,4096}};
        memset(actual,0x79,8192); memset(expect,0x79,8192);
        if (!nz_isp_params(p,&state,&f,3840,&o,i==Still,NULL) || !compute(i,raw,&o)) return false;
        o.plane[0]=expect; o.plane[1]=expect+4096;
        if (!(i==Still?nezha_camera_still_render:nezha_camera_preview_render)(&state,&f,raw,3840,&o)) return false;
        for (unsigned j=0;j<8192;++j) if (abs((int)actual[j]-(int)expect[j])>1) {
            fprintf(stderr,"nezha-camera: ISP pixel mismatch stage=%u byte=%u actual=%u expected=%u\n",
                i,j,actual[j],expect[j]);
            return false;
        }
    }
    return true;
}
static bool initialize(void)
{
    gpu=MTLCreateSystemDefaultDevice();
    if (!gpu) return false;
    dispatch_data_t data=dispatch_data_create(nz_metallib,sizeof(nz_metallib),
        dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT,0),DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *error=nil;
    id<MTLLibrary> lib=data?[gpu newLibraryWithData:data error:&error]:nil;
    if (!lib) { NSLog(@"nezha-camera: ISP library %@",error); return false; }
    NSString *names[Count]={@"nz_measure",@"nz_preview",@"nz_still",@"nz_bgra"};
    for (unsigned i=0;i<Count;++i) {
        id<MTLFunction> f=[lib newFunctionWithName:names[i]];
        if (!f) { NSLog(@"nezha-camera: missing ISP function %@",names[i]); return false; }
        pipelines[i]=[gpu newComputePipelineStateWithFunction:f error:&error];
        if (!pipelines[i] || pipelines[i].maxTotalThreadsPerThreadgroup<NzGroup) {
            NSLog(@"nezha-camera: ISP pipeline %@ %@",names[i],error);
            return false;
        }
    }
    commands=[gpu newCommandQueue];
    params=[gpu newBufferWithLength:sizeof(struct NzParams) options:MTLResourceStorageModeShared];
    meters=[gpu newBufferWithLength:NzWorkers*sizeof(struct NzMeter) options:MTLResourceStorageModeShared];
    void *mem=NULL;
    if (!commands || !params.contents || !meters.contents || posix_memalign(&mem,16384,65536)) return false;
    bool ok=false;
    @try {
        /* On 176 the first synthetic dispatch returned IOKit NotReady
         * with no fence. Keep the synthetic buffers isolated and redo
         * all four numeric checks with a fresh queue on that error. */
        for (unsigned attempt=0;attempt<3;attempt++) {
            submit_rejected=false;
            @autoreleasepool { ok=qualify(mem); }
            if (ok || !submit_rejected || attempt==2) break;
            fprintf(stderr,"nezha-camera: retry Metal ISP qualification after rejected submission %u\n",attempt+1);
            [NSThread sleepForTimeInterval:attempt?0.040:0.010];
            commands=[gpu newCommandQueue];
            if (!commands) break;
        }
    }
    @finally { free(mem); }
    return ok;
}
static bool available(void)
{
    static dispatch_once_t once;
    dispatch_once(&once,^{
        @try { ready=initialize(); }
        @catch (NSException *exception) { NSLog(@"nezha-camera: ISP initialization %@",exception); }
        fprintf(stderr,"nezha-camera: Metal ISP self-test=%s\n",ready?"pass":"failed, Camera162 fallback");
    });
    return ready;
}
static bool record(unsigned kind, bool ok)
{
    if (!ok) {
        ready=false;
        fprintf(stderr,"nezha-camera: Metal ISP failed stage=%u, Camera162 fallback\n",kind);
    } else if (++counts[kind]==1 || counts[kind]%300==0) {
        fprintf(stderr,"nezha-camera: Metal ISP complete stage=%u count=%lu\n",kind,counts[kind]);
    }
    return ok;
}
bool nz_metal_render(const struct NezhaCameraPreview *s, const struct NezhaCameraPreviewFrame *f,
    const uint8_t *raw,size_t n,const struct NezhaCameraPreviewOutput *o,bool still)
{
    @autoreleasepool {
        if (!available() || !raw || !o || ((uintptr_t)raw&3)) return false;
        @synchronized(commands) {
            if (!ready || !nz_isp_params(params.contents,s,f,n,o,still,NULL)) return false;
            unsigned kind=o->format==NezhaCameraPreviewBgra?Bgra:still?Still:Preview;
            @try { return record(kind,compute(kind,raw,o)); }
            @catch (NSException *exception) { NSLog(@"nezha-camera: render %@",exception); return record(kind,false); }
        }
    }
}
bool nz_metal_measure(struct NezhaCameraPreview *s,const struct NezhaCameraPreviewFrame *f,
    const uint8_t *raw,size_t n,const float *window,struct isp_stats *stats,float *af,float *level)
{
    @autoreleasepool {
        if (!available() || !raw || ((uintptr_t)raw&3)) return false;
        @synchronized(commands) {
            if (!ready || !nz_isp_params(params.contents,s,f,n,NULL,false,window)) return false;
            @try {
                if (!record(Measure,compute(Measure,raw,NULL) &&
                    nz_isp_reduce(params.contents,meters.contents,stats,af,level))) return false;
                isp_awb(&s->processing,stats);
                return true;
            } @catch (NSException *exception) { NSLog(@"nezha-camera: measure %@",exception); return record(Measure,false); }
        }
    }
}
