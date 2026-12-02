// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/backlight/NezhaBrightnessProfile.h"
#include <assert.h>
#include <string.h>
static void put(uint8_t *p,uint32_t v){for(unsigned i=0;i<4;++i)p[i]=(uint8_t)(v>>(i*8));}
static void fixture(uint8_t *p,unsigned count) {
    memset(p,0,1072);memcpy(p,"NBLNC001",8);put(p+8,7);put(p+12,5460);put(p+16,count);
    uint32_t c[3]={count*65536,((count/2)+1)*65536,65536};
    for(unsigned i=0;i<6;++i)put(p+20+4*i,c[i%3]);
    for(unsigned i=0;i<count;++i)put(p+44+4*i,(i+1)*65536);
}
int main(void) {
    uint8_t blob[1072];struct nezha_brightness_profile p,before;
    for(unsigned count=3;count<=257;count+=2) {
        fixture(blob,count);memset(&p,0xa5,sizeof(p));assert(nezha_brightness_profile_decode(blob,44+4*count,&p));
        assert(p.count==count&&p.minimum==7&&p.maximum==5460&&p.marketing[count-1]==count*65536);
    }
    for(unsigned fault=0;fault<14;++fault) {
        fixture(blob,65);size_t size=304;memset(&p,0x5a,sizeof(p));before=p;
        switch(fault) {
        case 0:blob[0]^=1;break;
        case 1:put(blob+8,0);break;
        case 2:put(blob+12,16383);break;
        case 3:put(blob+16,0);break;
        case 4:put(blob+16,64);break;
        case 5:put(blob+16,UINT32_MAX);break;
        case 6:put(blob+44,0);break;
        case 7:put(blob+48,65536);break;
        case 8:put(blob+48,UINT32_MAX);break;
        case 9:put(blob+20,1);break;
        case 10:put(blob+40,2);break;
        case 11:size=43;break;
        case 12:size=303;break;
        case 13:size=305;break;
        }
        assert(!nezha_brightness_profile_decode(blob,size,&p)&&!memcmp(&p,&before,sizeof(p)));
    }
    fixture(blob,65);
    for(size_t size=0;size<304;++size)assert(!nezha_brightness_profile_decode(blob,size,&p));
    assert(!nezha_brightness_profile_decode(0,304,&p));
    assert(!nezha_brightness_profile_decode(blob,304,0));
    // Input need not be aligned:a real ADT OSData property is byte addressed.
    uint8_t unaligned[305];memcpy(unaligned+1,blob,304);
    assert(nezha_brightness_profile_decode(unaligned+1,304,&p));
    // Nonlinear luminance prevents a proportional nits/MAX_DBV shortcut
    // from passing. The DBV axis is uniform; the nits axis is not.
    fixture(blob,3);
    const uint32_t nonlinear[3]={65536,25*65536,100*65536};
    for(unsigned i=0;i<3;++i)put(blob+44+4*i,nonlinear[i]);
    for(unsigned i=0;i<6;++i)put(blob+20+4*i,nonlinear[i%3==0?2:i%3==1?1:0]);
    assert(nezha_brightness_profile_decode(blob,56,&p));
    assert(nezha_brightness_level_for_nits(&p,-65536)==0);
    assert(nezha_brightness_level_for_nits(&p,0)==0);
    assert(nezha_brightness_level_for_nits(&p,1)==7);
    assert(nezha_brightness_level_for_nits(&p,65536)==7);
    assert(nezha_brightness_level_for_nits(&p,13*65536)==1370);
    assert(nezha_brightness_level_for_nits(&p,25*65536)==2734);
    assert(nezha_brightness_level_for_nits(&p,125*32768)==4097);
    assert(nezha_brightness_level_for_nits(&p,100*65536)==5460);
    assert(nezha_brightness_level_for_nits(&p,INT32_MAX)==5460);
    assert(nezha_brightness_nits_for_level(&p,0)==0);
    assert(nezha_brightness_nits_for_level(&p,1)==65536);
    assert(nezha_brightness_nits_for_level(&p,5460)==100*65536);
    uint32_t previous=0;
    for(uint32_t level=7;level<=5460;++level) {
        uint32_t nits=nezha_brightness_nits_for_level(&p,level);
        uint32_t back=nezha_brightness_level_for_nits(&p,(int32_t)nits);
        assert(nits>=previous);previous=nits;
        assert(back>=level-1&&back<=level+1);
    }
    assert(nezha_brightness_millinits(0)==0);
    assert(nezha_brightness_millinits(65536)==1000);
    assert(nezha_brightness_millinits(65536+32768)==1500);
    assert(nezha_brightness_millinits(4096*65536)==4096000);
    return 0;
}
