/* SPDX-License-Identifier: MIT
 * Post-ISP repair only for the port's own uncompressed front preview.
 * The mirrored 24A446 preview requested unsupported format 540 once
 * per frame. Transfer completed landscape NV12 to the portrait graph
 * before that request. No pixel-level decision about a destination
 * which may still contain data from the previous pool use.
 */
#ifndef NEZHA_FRONT_TRANSFER_H
#define NEZHA_FRONT_TRANSFER_H
struct NzFrontPlane {
    uint8_t *data;
    size_t pitch,w,h;
};
static bool nzPlane(CVPixelBufferRef image,unsigned plane,struct NzFrontPlane *p)
{
    const size_t width=CVPixelBufferGetWidth(image),height=CVPixelBufferGetHeight(image);
    if (!width || !height || ((width|height)&1) || width>8192 || height>8192 ||
        !CVPixelBufferIsPlanar(image) || CVPixelBufferGetPlaneCount(image)!=2 ||
        CVPixelBufferGetWidthOfPlane(image,plane)!=(width>>plane) ||
        CVPixelBufferGetHeightOfPlane(image,plane)!=(height>>plane)) return false;
    p->data=CVPixelBufferGetBaseAddressOfPlane(image,plane);
    p->pitch=CVPixelBufferGetBytesPerRowOfPlane(image,plane);
    p->w=width>>plane;p->h=height>>plane;
    return p->data && p->pitch>=width && p->pitch<=SIZE_MAX/p->h;
}
static bool nzActiveRect(RendererRect r,size_t width,size_t height)
{
    double x=r.origin.x,y=r.origin.y,w=r.size.width,h=r.size.height;
    return x>=0 && y>=0 && w>=2 && h>=2 && x+w<=width && y+h<=height &&
        !fmod(x,2) && !fmod(y,2) && !fmod(w,2) && !fmod(h,2);
}
static bool nzChromaPresent(const struct NzFrontPlane *uv,RendererRect r)
{
    const unsigned x0=(unsigned)r.origin.x,y0=(unsigned)r.origin.y/2;
    const unsigned w=(unsigned)r.size.width/2,h=(unsigned)r.size.height/2;
    for(unsigned j=1;j<=5;j++) for(unsigned i=1;i<=5;i++) {
        const uint8_t *p=uv->data+(y0+h*j/6)*uv->pitch+x0+2*(w*i/6);
        if (p[0] || p[1]) return true;
    }
    return false;
}
/* A clockwise turn followed by the front preview mirror is a transpose.
 * Work on interleaved pairs for chroma. Fractional rects and other
 * orientations stay with the native converter. */
static void nzTranspose(const struct NzFrontPlane *src,RendererRect in,
                        struct NzFrontPlane *dst,RendererRect out,unsigned plane)
{
    unsigned sx=(unsigned)in.origin.x,sy=(unsigned)in.origin.y>>plane;
    unsigned dx=(unsigned)out.origin.x,dy=(unsigned)out.origin.y>>plane;
    unsigned sw=(unsigned)in.size.width>>plane,sh=(unsigned)in.size.height>>plane;
    unsigned dw=(unsigned)out.size.width>>plane,dh=(unsigned)out.size.height>>plane;
    for (unsigned y0=0;y0<dh;y0+=16) {
        for (unsigned x=0;x<dw;x++) {
            const unsigned row=sy+((2*x+1)*sh)/(2*dw);
            const uint8_t *s=src->data+row*src->pitch+sx;
            for (unsigned y=y0;y<dh && y<y0+16;y++) {
                const unsigned col=((2*y+1)*sw)/(2*dh);
                uint8_t *d=dst->data+(dy+y)*dst->pitch+dx+(x<<plane);
                d[0]=s[col<<plane];
                if (plane) d[1]=s[(col<<1)+1];
            }
        }
    }
}
static bool nzTransferFront(CVPixelBufferRef source,RendererRect src,
                          CVPixelBufferRef destination,RendererRect dst)
{
    if (!source || !destination || source==destination ||
        src.size.width<=src.size.height || dst.size.width>=dst.size.height ||
        !nzActiveRect(src,CVPixelBufferGetWidth(source),CVPixelBufferGetHeight(source)) ||
        !nzActiveRect(dst,CVPixelBufferGetWidth(destination),CVPixelBufferGetHeight(destination))) return false;
    uint32_t fmt=CVPixelBufferGetPixelFormatType(source);
    if (fmt!=CVPixelBufferGetPixelFormatType(destination) ||
        (fmt!=kCVPixelFormatType_420YpCbCr8BiPlanarFullRange &&
         fmt!=kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)) return false;
    CFTypeRef flag=CVBufferCopyAttachment(source,CFSTR("NezhaFrontPreview"),NULL);
    if (!flag) return false;
    bool front=flag==kCFBooleanTrue;
    CFRelease(flag);
    if (!front || !own_full_source(source)) return false;
    IOSurfaceRef a=CVPixelBufferGetIOSurface(source),b=CVPixelBufferGetIOSurface(destination);
    if (a && b && IOSurfaceGetID(a)==IOSurfaceGetID(b)) return false;
    if (CVPixelBufferLockBaseAddress(source,kCVPixelBufferLock_ReadOnly)) return false;
    bool repaired=false;
    if (!CVPixelBufferLockBaseAddress(destination,0)) {
        struct NzFrontPlane s[2],d[2];
        if (nzPlane(source,0,&s[0]) && nzPlane(source,1,&s[1]) &&
            nzPlane(destination,0,&d[0]) && nzPlane(destination,1,&d[1]) &&
            nzChromaPresent(&s[1],src) && s[0].data!=d[0].data && s[1].data!=d[1].data) {
            nzTranspose(&s[0],src,&d[0],dst,0);
            nzTranspose(&s[1],src,&d[1],dst,1);
            repaired=true;
        }
        CVPixelBufferUnlockBaseAddress(destination,0);
    }
    CVPixelBufferUnlockBaseAddress(source,kCVPixelBufferLock_ReadOnly);
    return repaired;
}
#endif
