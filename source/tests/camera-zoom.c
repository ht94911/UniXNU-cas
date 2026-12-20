#include "NezhaCameraZoom.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
static bool deliver(struct NzZoom *z, enum NzView lens,uint64_t token,uint64_t t,float expected)
{
    unsigned pitch=lens==NzLong?5104:5120;
    struct NzZoomFrame f={lens,token,t,lens==NzLong?4080:4096,3072,pitch,pitch*3072};
    struct NzCrop c;
    if (!nz_zoom_frame(z,&f,&c)) return false;
    assert(fabsf(c.digital-expected)<0.0001f);
    return true;
}
int main(void)
{
    struct NzZoom z;
    assert(nz_zoom_start(&z,NzMain,1,0x1c));
    assert(!nz_zoom_request(&z,NAN,0) && !nz_zoom_request(&z,0.5f,0));
    assert(nz_zoom_request(&z,0.6f,10) && z.pending==NzWideAngle);
    assert(deliver(&z,NzMain,1,1,1));
    assert(!deliver(&z,NzWideAngle,2,1,1));
    assert(deliver(&z,NzWideAngle,2,2,1));
    assert(!deliver(&z,NzMain,1,3,1));
    assert(nz_zoom_request(&z,0.99f,11) && !z.pending);
    assert(deliver(&z,NzWideAngle,2,3,1.65f));
    assert(nz_zoom_request(&z,1,12) && z.pending==NzMain);
    assert(deliver(&z,NzMain,3,4,1));
    assert(nz_zoom_request(&z,3.2f,13) && z.pending==NzLong);
    assert(deliver(&z,NzMain,3,5,3.2f) && deliver(&z,NzLong,4,6,1));
    assert(nz_zoom_request(&z,6.4f,15) && deliver(&z,NzLong,4,7,2));
    assert(nz_zoom_request(&z,1,16) && nz_zoom_request(&z,0.6f,17));
    assert(!deliver(&z,NzMain,5,8,1));
    assert(!nz_zoom_timeout(&z,1200) && nz_zoom_timeout(&z,1217));
    assert(deliver(&z,NzLong,4,9,1) && !deliver(&z,NzWideAngle,6,10,1));
    assert(nz_zoom_start(&z,NzSelfie,7,2) && !nz_zoom_request(&z,0.6f,20));
    assert(nz_zoom_request(&z,1.1f,21) && deliver(&z,NzSelfie,7,12,1.1f));
    assert(nz_zoom_start(&z,NzMain,1,0x1c) && nz_zoom_request(&z,0.6f,0));
    struct NzZoomFrame a={NzWideAngle,2,101,4096,3072,5120,15728640};
    struct NzCrop c;bool cancel=true;
    assert(nz_zoom_accept(&z,&a,3200,&c,&cancel) && !cancel && z.current==NzWideAngle);
    assert(nz_zoom_request(&z,1.0f,3400));
    a.timestamp=102;
    assert(nz_zoom_accept(&z,&a,4999,&c,&cancel) && cancel && !z.pending);
    assert(nz_zoom_start(&z,NzMain,UINT32_MAX,0x1c) && !nz_zoom_request(&z,0.6f,0));
    puts("PASS optical handoff, crop, timed-out camera, stale frames and front isolation");
}
