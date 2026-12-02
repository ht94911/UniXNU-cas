// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/backlight/NezhaBrightnessRequest.h"
#include <assert.h>
#include <string.h>

int main(void) {
    assert(nezha_brightness_normal_goal(-1)==0);
    assert(nezha_brightness_normal_goal(0)==0);
    for(int32_t i=1;i<7;++i)assert(nezha_brightness_normal_goal(i)==7);
    assert(nezha_brightness_normal_goal(5461)==5460);
    assert(nezha_brightness_normal_goal(INT32_MAX)==5460);
    for(uint32_t from=0;from<=5460;from+=273)for(uint32_t to=0;to<=5460;to+=273) {
        for(uint64_t t=0;t<=5000;t+=10) {
            uint32_t value=nezha_brightness_ramp(from,to,t,5000);
            assert(value<=5460&&(value==0||value>=7));
            if(t==5000)assert(value==to);
        }
    }
    assert(nezha_brightness_ramp(1000,0,0,0)==0);
    assert(nezha_brightness_ramp(1000,5460,UINT64_MAX,5000000)==5460);
    uint8_t guarded[16],before[16];
    // Exhaustive14-bit levels/all four virtual channels. Independent receive
    // decoding checks word count, type, noBTA, last/long flags, payload & bounds.
    for(unsigned channel=0;channel<4;++channel)for(unsigned level=0;level<=16383;++level) {
        memset(guarded,0xa5,sizeof(guarded));
        assert(nezha_brightness_packet(level,channel,guarded+4,8));
        for(unsigned i=0;i<4;++i)assert(guarded[i]==0xa5&&guarded[12+i]==0xa5);
        const uint8_t *p=guarded+4;
        assert((p[0]|((unsigned)p[1]<<8))==3);
        assert((p[2]&63)==0x39 && (p[2]>>6)==channel && p[3]==0xc0);
        assert(p[4]==0x51 && (((unsigned)p[5]<<8)|p[6])==level && p[7]==0xff);
    }
    const uint8_t stock1113[8]={0x03,0,0x39,0xc0,0x51,0x04,0x59,0xff};
    assert(nezha_brightness_packet(1113,0,guarded,8));assert(!memcmp(guarded,stock1113,8));
    memset(guarded,0xa5,sizeof(guarded));memcpy(before,guarded,sizeof(before));
    assert(!nezha_brightness_packet(16384,0,guarded,8));
    assert(!nezha_brightness_packet(UINT32_MAX,0,guarded,8));
    assert(!nezha_brightness_packet(1,4,guarded,8));
    for(size_t n=0;n<8;++n)assert(!nezha_brightness_packet(1,0,guarded,n));
    assert(!nezha_brightness_packet(1,0,0,8));assert(!memcmp(before,guarded,sizeof(before)));

    struct nezha_brightness_queue q={0};uint32_t level=777;
    assert(!nezha_brightness_take(&q,&level)&&level==777);
    assert(nezha_brightness_offer(&q,500));uint64_t a=nezha_brightness_take(&q,&level);
    assert(a==1&&level==500&&!q.acknowledged_valid);
    for(unsigned i=0;i<1000;++i)assert(nezha_brightness_offer(&q,i));
    assert(!nezha_brightness_take(&q,&level));
    assert(!nezha_brightness_finish(&q,a+1,true)&&q.inflight==a);
    assert(nezha_brightness_finish(&q,a,true)&&q.acknowledged==500&&q.pending);
    uint64_t b=nezha_brightness_take(&q,&level);assert(b==2&&level==999);
    assert(!nezha_brightness_finish(&q,a,true)&&q.inflight==b);
    assert(nezha_brightness_finish(&q,b,true)&&q.acknowledged==999&&!q.pending);
    assert(nezha_brightness_offer(&q,999)&&!q.pending);
    assert(nezha_brightness_offer(&q,0));b=nezha_brightness_take(&q,&level);assert(level==0);
    assert(nezha_brightness_offer(&q,1234));
    assert(nezha_brightness_finish(&q,b,false)&&q.blocked&&!q.pending&&q.acknowledged==999);
    assert(!nezha_brightness_offer(&q,888)&&!nezha_brightness_take(&q,&level));
    assert(!nezha_brightness_finish(&q,b,true)&&q.acknowledged==999);
    struct nezha_brightness_queue overflow={.generation=UINT64_MAX,.target=20,.pending=true};
    assert(!nezha_brightness_take(&overflow,&level)&&overflow.blocked);
    struct nezha_brightness_queue invalid={0};assert(!nezha_brightness_offer(&invalid,16384)&&!invalid.pending);
    assert(!nezha_brightness_take(&invalid,0)&&!nezha_brightness_finish(0,1,true));
    return 0;
}
