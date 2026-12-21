#include "NezhaCameraAon.h"
#include <assert.h>
#include <stdio.h>
static unsigned value,offset,writes;
static bool reject;
static uint32_t rd(void *ctx,unsigned reg){(void)ctx;assert(reg==offset);return value;}
static void wr(void *ctx,unsigned reg,uint32_t v)
{
    (void)ctx;assert(reg==offset && !((v^value)&~0x101u));
    ++writes;if (!reject) value=v;
}
int main(void)
{
    const struct NezhaCameraRegisterIo io={.read=rd,.write=wr};
    assert(nz_receiver_floor(0)==266666667 && nz_receiver_floor(3)==266666667);
    assert(nz_receiver_floor(2)>2500000000u/8 && nz_receiver_floor(4)>2496000000u/8);
    for (unsigned phy=2;phy<=4;phy+=2) {
        offset=phy==2?0x1e4:0x1e0;
        for (unsigned n=0;n<4;n++) {
            struct NzAonSelection s={0};
            unsigned initial=0xa00a0000|(n&1)|((n&2)<<7);
            value=initial;writes=0;
            assert(nz_main_path_select(&io,&s,phy) && value==0xa00a0000);
            assert(!nz_main_path_select(&io,&s,phy));
            value|=8;
            assert(nz_main_path_release(&io,&s) && value==(initial|8));
            assert(nz_main_path_release(&io,&s) && writes==(n?2u:0u));
        }
    }
    struct NzAonSelection s={0};
    value=UINT32_MAX;writes=0;
    assert(!nz_main_path_select(&io,&s,3) && !nz_main_path_select(&io,&s,4) && !writes);
    value=0x101;reject=true;
    assert(!nz_main_path_select(&io,&s,4) && nz_main_path_release(&io,&s));
    s=(struct NzAonSelection){0};reject=false;
    assert(nz_main_path_select(&io,&s,4));
    value=1;
    assert(!nz_main_path_release(&io,&s) && s.changed && value==1);
    puts("PASS two physical CPAS selectors, preserved other fields, failed selection and changed ownership");
}
