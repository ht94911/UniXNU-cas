/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaCccv.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static NpSnapshot snapshot(int mv,int ma,int temp)
{
 NpSnapshot s={0};s.valid=NP_BIT(NP_PRESENT)|NP_BIT(NP_TEMPERATURE)|NP_BIT(NP_VOLTAGE)|NP_BIT(NP_CURRENT);
 s.gauge.present=1;s.gauge.voltage_mv=mv;s.gauge.current_ma=ma;
 s.gauge.raw[2]=(uint16_t)(2730+temp*10);s.gauge.end_ms=10000;return s;
}
int main(int argc,char **argv)
{
 NpGaugeIdentity id={.valid=3,.cell_code='F',.device_name="BM6N"};NpCccv c={0};
 if(argc==11||argc==12){
  NpSnapshot s=snapshot(atoi(argv[1]),atoi(argv[2]),36);
  assert(!np_cccv_update(&c,&s,&id,1,1,1));c.stage=atoi(argv[4]);
  NpCccvInput in={s.gauge.voltage_mv,s.gauge.current_ma,atoi(argv[3]),4480,4000,2000,11,
   strtoull(argv[5],0,10),strtoull(argv[6],0,10),strtoull(argv[7],0,10),(uint8_t)atoi(argv[8])};
  c.voltage_mv=atoi(argv[9]);c.current_max_ma=atoi(argv[10]);
  if(argc==12)in.real_type=(uint32_t)atoi(argv[11]);
  printf("%d\n",np_cccv_delta(&c,&in));return 0;
 }
 const int data[][3]={{4000,9000,0},{4310,9000,1},{4311,9000,1},{4350,6000,2},
  {4463,1000,2},{4464,1000,3},{4465,1000,3},{4500,500,3}};
 for(unsigned i=0;i<sizeof(data)/sizeof(data[0]);++i){
  c=(NpCccv){0};NpSnapshot s=snapshot(data[i][0],data[i][1],36);
  assert(!np_cccv_update(&c,&s,&id,1,1,1)&&c.stage==data[i][2]);
 }
 const int zones[][5]={{13,0,3936,4494,2},{15,1,7216,4494,3},{18,2,9840,4474,2},
  {23,3,15600,4474,2},{25,4,15600,4474,2},{35,5,15600,4464,2},{40,6,15600,4454,2},{47,6,15600,4454,2}};
 for(unsigned i=0;i<sizeof(zones)/sizeof(zones[0]);++i){
  c=(NpCccv){0};NpSnapshot sample=snapshot(3500,1000,zones[i][0]);
  assert(!np_cccv_update(&c,&sample,&id,1,1,1)&&c.zone==zones[i][1]&&c.stage==0&&
   c.current_max_ma==zones[i][2]&&c.rows==(unsigned)zones[i][4]);
  sample.gauge.voltage_mv=zones[i][3];
  assert(!np_cccv_update(&c,&sample,&id,1,1,1)&&c.stage==(int)(2*c.rows-1)&&c.voltage_mv==zones[i][3]);
 }
 NpSnapshot s=snapshot(4310,9000,36);c=(NpCccv){0};
 assert(!np_cccv_update(&c,&s,&id,1,1,1)&&c.stage==1);
 s.gauge.voltage_mv=4250;assert(!np_cccv_update(&c,&s,&id,1,1,1)&&c.stage==1);
 assert(!np_cccv_update(&c,&s,&id,1,1,2)&&c.stage==0);
 s.gauge.raw[2]=3080;assert(!np_cccv_update(&c,&s,&id,1,1,2)&&c.zone==5);
 s.gauge.raw[2]=3130;assert(!np_cccv_update(&c,&s,&id,1,1,2)&&c.zone==5);
 s.gauge.raw[2]=3140;assert(!np_cccv_update(&c,&s,&id,1,1,2)&&c.zone==6);
 s.gauge.raw[2]=3210;assert(np_cccv_update(&c,&s,&id,1,1,2)<0&&!c.valid);
 s=snapshot(4250,-10,30);assert(np_cccv_update(&c,&s,&id,1,1,2)<0&&!c.valid);
 s=snapshot(4250,1000,30);id.cell_code='L';assert(np_cccv_update(&c,&s,&id,1,1,2)<0&&!c.valid);
 id.cell_code='F';assert(np_cccv_update(&c,&s,&id,0,1,2)<0&&!c.valid);
 s.valid&=~NP_BIT(NP_CURRENT);assert(np_cccv_update(&c,&s,&id,1,1,2)<0&&!c.valid);
 puts("PASS stock8 stage coordinates,7 temperature zones, attachment reset, hysteresis and missing-input withdrawal");
 return 0;
}
