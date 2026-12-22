/* SPDX-License-Identifier: MIT */
#include "NezhaCameraRearExposure.h"
#include <assert.h>
#include <stdio.h>
static unsigned attempts;
static void trial(enum NzLens src,enum NzLens dst,unsigned lines,unsigned gain)
{
    struct NzRearExposure active={.lens=src,.lease=15},pending={.lens=dst,.lease=16};
    struct NezhaCameraOvxControlReadback sample={.frame_lines=src==NzWide?2246u:src==NzUltra?5588u:9760u,
        .exposure_lines=lines,.analog_gain_q8=(uint16_t)gain,.digital_gain_q10=1024,.bytes_read=src==NzWide?11u:8u};
    struct NezhaCameraOvxControls out={0};
    assert(!nz_rear_observe(&active,16,1,&sample));
    assert(nz_rear_observe(&active,15,1,&sample));
    assert(!nz_rear_seed(&active,15,2,dst,&out));
    assert(!nz_rear_seed(&active,16,5,dst,&out));
    assert(!nz_rear_seed(&active,15,5,NzFront,&out));
    assert(nz_rear_seed(&active,15,5,dst,&out));
    assert(nz_rear_expect(&pending,16,12,&out));
    assert(!nz_rear_expect(&pending,16,13,&out));
    struct NezhaCameraOvxControlReadback value={.frame_lines=out.frame_lines,
        .exposure_lines=out.exposure_lines,.analog_gain_q8=(uint16_t)out.gain_q8,
        .digital_gain_q10=1024,.bytes_read=dst==NzWide?11u:8u};
    struct hakios_camera_frame h={0};
    assert(!nz_rear_observe(&pending,16,13,&value));
    value.analog_gain_q8^=8;
    assert(!nz_rear_observe(&pending,16,14,&value));
    assert(!nz_rear_exposure_frame(&pending,16,99,&h));
    value.analog_gain_q8^=8;
    value.transfer.needs_recovery=true;
    assert(!nz_rear_observe(&pending,16,14,&value));
    value.transfer.needs_recovery=false;
    assert(nz_rear_observe(&pending,16,14,&value));
    assert(!nz_rear_exposure_frame(&pending,16,15,&h));
    assert(nz_rear_exposure_frame(&pending,16,17,&h));
    assert(h.gain==out.gain_q8 && h.frame_lines==out.frame_lines && h.exposure_lines==out.exposure_lines);
    const uint64_t src_duration=(uint64_t)(src==NzWide?14841u:src==NzUltra?5955u:3410u)*lines;
    const uint64_t dst_duration=(uint64_t)h.line_ns*h.exposure_lines;
    const uint64_t delta=src_duration>dst_duration?src_duration-dst_duration:dst_duration-src_duration;
    if (h.exposure_lines>4 && h.exposure_lines<h.frame_lines-h.margin) assert(delta<=h.line_ns/2);
    assert(nz_rear_observe(&pending,16,20,NULL));
    assert(!nz_rear_exposure_frame(&pending,16,24,&h));
    ++attempts;
}
int main(void)
{
    for (enum NzLens a=NzWide;a<=NzTele;a++) for (enum NzLens b=NzWide;b<=NzTele;b++) {
        if (a==b) continue;
        unsigned last=a==NzWide?2236:a==NzUltra?5524:9696;
        for (unsigned i=4;i<=last;i+=37)
            for (unsigned gain=256;gain<=4096;gain+=128) trial(a,b,i,gain);
        trial(a,b,last,4096);
    }
    printf("PASS %u rear exposure conversions, per-lens gains, delayed readback and stale sample rejection\n",attempts);
}
