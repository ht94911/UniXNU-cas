/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Exercise production arithmetic; the runner compares it with the separately
 * captured decoded stock configuration, including W-register overflow. */
#include "NezhaBoardThermal.h"
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int32_t integer(const char *p)
{
    char *end=0;long value=strtol(p,&end,10);
    assert(end&&!*end&&value>=INT32_MIN&&value<=INT32_MAX);
    return (int32_t)value;
}
int main(int argc,char **argv)
{
    assert(argc==13);
    NpBoardThermal out={0};
    out.generation=9;out.begin_ms=1000;out.end_ms=1200;out.epoch=5;out.attachment=8;
    out.enabled=1;out.attempted_mask=NP_BOARD_INPUT_MASK;
    out.derived_valid=1;out.formula_milli_c=123;out.charger_milli_c=456;
    for(unsigned i=0;i<NP_BOARD_INPUT_COUNT;++i){
        out.input_milli_c[i]=integer(argv[i+1]);out.raw[i]=(uint16_t)(200+i);
        out.sampled_ms[i]=1000+i;out.direction_milli_c[i%NP_BOARD_DIRECTION_COUNT]=789;
    }
    const int32_t comp=integer(argv[9]);out.valid_mask=(uint32_t)integer(argv[10]);
    const int error_index=integer(argv[11]),error_code=integer(argv[12]);
    if(error_index>=0){assert(error_index<(int)NP_BOARD_INPUT_COUNT);out.errors[error_index]=error_code;}
    const NpBoardThermal before=out;
    const int result=np_board_thermal_calculate(&out,comp);
    assert(out.generation==before.generation&&out.epoch==before.epoch&&out.attachment==before.attachment);
    assert(out.begin_ms==before.begin_ms&&out.end_ms==before.end_ms&&out.enabled==before.enabled);
    assert(out.attempted_mask==before.attempted_mask&&out.valid_mask==before.valid_mask&&out.retained==before.retained);
    assert(!memcmp(out.raw,before.raw,sizeof(out.raw))&&!memcmp(out.sampled_ms,before.sampled_ms,sizeof(out.sampled_ms)));
    assert(!memcmp(out.input_milli_c,before.input_milli_c,sizeof(out.input_milli_c))&&!memcmp(out.errors,before.errors,sizeof(out.errors)));
    assert(out.global_comp_milli_c==comp);
    if(result){assert(!out.derived_valid&&!out.formula_milli_c&&!out.charger_milli_c);
        for(unsigned i=0;i<NP_BOARD_DIRECTION_COUNT;++i)assert(!out.direction_milli_c[i]);}
    printf("{\"result\":%d,\"derived_valid\":%u,\"direction\":[%d,%d,%d,%d,%d],\"formula\":%d,\"charger\":%d,\"comp\":%d,\"metadata_preserved\":true}\n",
        result,out.derived_valid,out.direction_milli_c[0],out.direction_milli_c[1],out.direction_milli_c[2],
        out.direction_milli_c[3],out.direction_milli_c[4],out.formula_milli_c,out.charger_milli_c,comp);
    return 0;
}
