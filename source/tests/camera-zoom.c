#include "NezhaCameraZoom.h"
#include "NezhaCameraZoomScale.h"
#include "NezhaCameraStillMatch.h"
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
    struct NzStillKey aKey={2295,0,5,225522626145,1000000000,4096,3072};
    struct NzStillKey bKey=aKey;
    assert(nz_still_equal(aKey,bKey));
    bKey.pts++;assert(!nz_still_equal(aKey,bKey));
    bKey=aKey;bKey.sequence++;assert(!nz_still_equal(aKey,bKey));
    bKey=aKey;bKey.generation++;assert(!nz_still_equal(aKey,bKey));
    bKey=aKey;bKey.width=1920;assert(!nz_still_equal(aKey,bKey));
    bKey=aKey;bKey.scale=0;assert(!nz_still_equal(aKey,bKey));
    puts("PASS optical still sample identity and stale frame rejection");
    struct NzZoom z;
    float display=0,last=0;
    assert(!nz_display_zoom(true,0.6,&display) && !nz_display_zoom(true,NAN,&display));
    assert(!nz_display_zoom(true,16.01,&display) && !nz_display_zoom(false,8.01,&display));
    assert(nz_display_zoom(false,1.0,&display) && display==1);
    assert(nz_display_zoom(false,3.2,&display) && display==3.2f);
    assert(nz_display_zoom(true,1.0,&display) && display==0.6f);
    for (unsigned i=1200;i<=16000;++i) {
        assert(nz_display_zoom(true,i/1000.0,&display) && display>last);
        assert(fabs(nz_device_zoom(true,display)-i/1000.0)<0.000002);
        last=display;
    }
    assert(nz_zoom_start(&z,NzMain,1,0x1c));
    const double native[]={2,1.2,2,4,6.4,16,2};
    const enum NzView want[]={NzMain,NzWideAngle,NzMain,NzMain,NzLong,NzLong,NzMain};
    const float crop[]={1,1,1,2,1,2.5f,1};
    for (unsigned i=0;i<7;++i) {
        assert(nz_display_zoom(true,native[i],&display));
        assert(nz_zoom_request(&z,display,i*100));
        assert((z.pending?z.pending:z.current)==want[i]);
        assert(deliver(&z,want[i],z.pending?z.next:z.token,i+1,crop[i]));
    }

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
    assert(nz_zoom_start(&z,NzMain,1,0x1c) && nz_zoom_request(&z,0.6f,20));
    assert(!nz_zoom_warming(&z,1,2000) && !nz_zoom_warming(&z,2,16000));
    assert(nz_zoom_warming(&z,2,8020) && !nz_zoom_warming(&z,2,8021));
    assert(!nz_zoom_timeout(&z,7000) && nz_zoom_timeout(&z,8020));
    assert(z.current==NzMain && z.available==0x1c && !z.warm_until);
    assert(nz_zoom_request(&z,0.6f,8030) && z.pending==NzWideAngle && z.next==3);
    assert(!nz_zoom_warming(&z,2,10000) && nz_zoom_warming(&z,3,12000));
    assert(nz_zoom_request(&z,1,8040) && !z.pending && !z.warm_until);
    puts("PASS warmup epoch, bounded deadline, cancellation and retry");
    puts("PASS optical handoff, crop, timed-out camera, stale frames and front isolation");
}
