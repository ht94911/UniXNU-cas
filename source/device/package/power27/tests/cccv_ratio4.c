/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaCccv.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
int main(int argc,char **argv)
{
 assert(argc==5||argc==6);
 if(argc==6&&atoi(argv[5])<0){
  NpCccv c={0};c.valid=1;c.rows=2;c.current_max_ma=15600;c.voltage_mv=4310;
  NpCccvInput i={4200,6000,1500,4480,15600,5000,11,10000,0,0,0};
  assert(np_cccv_delta_ratio(&c,&i,4)==0);
  printf("%d\n",np_cccv_delta_ratio(&c,&i,4));return 0;
 }
 int stage=atoi(argv[1]),battery=atoi(argv[2]),current=atoi(argv[3]),bus=atoi(argv[4]);
 NpCccv c={0};c.valid=1;c.stage=stage;c.rows=2;c.voltage_mv=stage<2?4310:4464;c.current_max_ma=15600;c.cycles_valid=1;c.cycles=argc==6?atoi(argv[5]):0;c.last_voltage_mv=4464;
 NpCccvInput i={battery,current,bus,4480,15600,5000,11,10000,0,0,0};
 printf("%d\n",np_cccv_delta_ratio(&c,&i,4));return 0;
}
