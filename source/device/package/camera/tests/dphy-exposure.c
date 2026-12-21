/* SPDX-License-Identifier: MIT */
#include "NezhaCameraDphyExposure.h"
#include <assert.h>
#include <stdio.h>
static unsigned attempts,fail;
static bool trace;
static bool msg(void *ctx,const struct NzModule *m,const uint8_t *bytes,size_t n)
{
    (void)ctx;
    assert(n==(m->lens==NzFront?3u:4u));
    if(trace){
        for(size_t i=0;i<n;i++) printf("%02x",bytes[i]);
        puts("");
    }
    return ++attempts!=fail;
}
int main(int argc,char **argv)
{
    (void)argv;
    const struct NzSensorBus bus={.write=msg};
    for(unsigned n=0;n<2;n++) {
        enum NzLens lens=n?NzUltra:NzFront;
        const struct NzModule *m=nz_module(lens);
        unsigned fll=nz_dphy_fll(lens);
        const unsigned lines[]={4,1408,fll/2,fll-NzAuxMargin};
        const unsigned gains[]={256,512,1024,4096};
        struct NezhaCameraOvxControls v={1408,fll,512};
        for(unsigned initial=0;initial<2;initial++) {
            unsigned count=initial?(n?7:11):(n?5:8);
            for(fail=1;fail<=count;fail++) {
                attempts=0;
                assert(!nz_dphy_expose(&bus,m,&v,initial) && attempts==fail);
            }
            fail=0;
            trace=argc>1;
            for(unsigned a=0;a<4;a++)for(unsigned g=0;g<4;g++) {
                v.exposure_lines=lines[a];v.gain_q8=gains[g];attempts=0;
                if(trace)printf("@%u %u %u %u\n",lens,initial,lines[a],gains[g]);
                assert(nz_dphy_expose(&bus,m,&v,initial) && attempts==count);
            }
            trace=false;
        }
        attempts=0;
        v.gain_q8=511;
        assert(!nz_dphy_expose(&bus,m,&v,false));
        v.gain_q8=512;v.exposure_lines++;
        assert(!nz_dphy_expose(&bus,m,&v,false));
        v.exposure_lines=1408;
        assert(!nz_dphy_expose(&bus,nz_module(n?NzFront:NzUltra),&v,true));
        assert(!nz_dphy_expose(&bus,nz_module(NzTele),&v,true) && !attempts);
        struct NezhaCameraOvxControlReadback r={.frame_lines=fll,.exposure_lines=1408,
            .analog_gain_q8=512,.digital_gain_q10=1024,.bytes_read=n?8:11};
        struct hakios_camera_frame f={0};
        assert(!nz_dphy_frame(lens,&f,&r,5,7) && !f.gain);
        assert(!nz_dphy_frame(n?NzFront:NzUltra,&f,&r,5,8));
        assert(nz_dphy_frame(lens,&f,&r,5,8) && f.gain==512 && f.frame_lines==fll);
        assert(f.line_ns==(n?5955u:6648u));
        r.bytes_read--;
        assert(!nz_dphy_frame(lens,&f,&r,5,9));
    }
    if(argc==1)puts("PASS 64 auxiliary exposure groups, failed writes, wrong lens and stale metadata");
    return 0;
}
