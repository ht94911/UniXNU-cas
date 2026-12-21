/* SPDX-License-Identifier: MIT
 * A single camera-owned still between device output and encoder entry.
 * The requested virtual device factor includes the optical ratio. The
 * optical frame already contains the lens-local digital crop. Keep the
 * encoder's own sample, timing and capture settings and restore only
 * its matching image planes. Never select by sequence number alone. */
#include "NezhaCameraStillMatch.h"
#include <CoreVideo/CoreVideo.h>
#include <CoreMedia/CoreMedia.h>
static pthread_mutex_t nz_still_lock=PTHREAD_MUTEX_INITIALIZER;
static struct NzStillKey nz_still_key;
static CVPixelBufferRef nz_still_image;
static struct NzStillKey nz_key_for_photo(CMSampleBufferRef sample,CVPixelBufferRef image)
{
    struct NzStillKey k={0};
    if (!sample || !image || CVPixelBufferGetPlaneCount(image)!=2) return k;
    CFTypeRef meta=CMGetAttachment(sample,CFSTR("MetadataDictionary"),NULL);
    double seq=photo_number(meta,CFSTR("FrameSequence"));
    double generation=photo_number(meta,CFSTR("NezhaCameraGraphGeneration"));
    CMTime pts=CMSampleBufferGetPresentationTimeStamp(sample);
    if (!(seq>=1 && seq<=UINT32_MAX && generation>=1 && generation<=UINT32_MAX) ||
        !CMTIME_IS_NUMERIC(pts)) return k;
    return (struct NzStillKey){(uint64_t)seq,(uint64_t)pts.epoch,(uint64_t)generation,
        pts.value,pts.timescale,(uint32_t)CVPixelBufferGetWidth(image),(uint32_t)CVPixelBufferGetHeight(image)};
}
static void nz_preserve_photo(CMSampleBufferRef sample)
{
    CVPixelBufferRef image=sample?CMSampleBufferGetImageBuffer(sample):NULL;
    CFTypeRef meta=sample?CMGetAttachment(sample,CFSTR("MetadataDictionary"),NULL):NULL;
    double lens=photo_number(meta,CFSTR("NezhaLens"));
    struct NzStillKey key=nz_key_for_photo(sample,image);
    bool valid=(lens==4 || lens==3) && nz_still_equal(key,key);
    pthread_mutex_lock(&nz_still_lock);
    CVPixelBufferRef old=nz_still_image;
    nz_still_image=valid?CVPixelBufferRetain(image):NULL;
    nz_still_key=key;
    pthread_mutex_unlock(&nz_still_lock);
    if (old) CVPixelBufferRelease(old);
    if (valid) fprintf(stderr,"nezha-camera: optical still source lens=%.0f seq=%llu crop=%.3f\n",
        lens,(unsigned long long)key.sequence,photo_number(meta,CFSTR("ZoomFactor")));
}
static void nz_restore_photo(CMSampleBufferRef sample)
{
    CVPixelBufferRef dst=sample?CMSampleBufferGetImageBuffer(sample):NULL;
    struct NzStillKey k=nz_key_for_photo(sample,dst);
    pthread_mutex_lock(&nz_still_lock);
    CVPixelBufferRef src=NULL;
    if (nz_still_image && nz_still_equal(k,nz_still_key)) {
        src=nz_still_image;nz_still_image=NULL;
    }
    pthread_mutex_unlock(&nz_still_lock);
    if (!src) return;
    OSType from=CVPixelBufferGetPixelFormatType(src),to=CVPixelBufferGetPixelFormatType(dst);
    bool ok=src==dst;
    if (!ok && from==to && (from==kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
            from==kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) &&
        !CVPixelBufferLockBaseAddress(src,kCVPixelBufferLock_ReadOnly)) {
        if (!CVPixelBufferLockBaseAddress(dst,0)) {
            ok=true;
            for (unsigned i=0;i<2;++i) {
                if (CVPixelBufferGetHeightOfPlane(src,i)!=(k.height>>i) ||
                    CVPixelBufferGetHeightOfPlane(dst,i)!=(k.height>>i) ||
                    CVPixelBufferGetBytesPerRowOfPlane(src,i)<k.width ||
                    CVPixelBufferGetBytesPerRowOfPlane(dst,i)<k.width ||
                    !CVPixelBufferGetBaseAddressOfPlane(src,i) || !CVPixelBufferGetBaseAddressOfPlane(dst,i))
                    ok=false;
            }
            for (unsigned i=0;ok && i<2;++i) {
                const uint8_t *s=CVPixelBufferGetBaseAddressOfPlane(src,i);
                uint8_t *d=CVPixelBufferGetBaseAddressOfPlane(dst,i);
                size_t a=CVPixelBufferGetBytesPerRowOfPlane(src,i),b=CVPixelBufferGetBytesPerRowOfPlane(dst,i);
                if (s!=d) for (unsigned row=0;row<(k.height>>i);++row)
                    memcpy(d+row*b,s+row*a,k.width);
            }
            CVPixelBufferUnlockBaseAddress(dst,0);
        }
        CVPixelBufferUnlockBaseAddress(src,kCVPixelBufferLock_ReadOnly);
    }
    fprintf(stderr,"nezha-camera: optical still encoder seq=%llu source=%x destination=%x framing=%u\n",
        (unsigned long long)k.sequence,(unsigned)from,(unsigned)to,(unsigned)ok);
    CVPixelBufferRelease(src);
}
