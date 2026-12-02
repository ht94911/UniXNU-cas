// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse the completed034 worker fixture with an independently clamped ICL.
#include <stdint.h>
static int vote_send(void *,const uint8_t *,uint32_t);
static int vote_poll(void *);
static int vote_gauge(void *,uint8_t [10][2],uint32_t *);
#define NP_FIRMWARE_SEND vote_send
#define NP_FIRMWARE_POLL vote_poll
#define NP_FIRMWARE_GAUGE vote_gauge
#define NP_FIRMWARE_MAIN prior034_worker_not_run_separately
#include "runtime_firmware_policy.cpp"
static unsigned configVotes,handoffVotes;
static int vote_send(void *context,const uint8_t *packet,uint32_t bytes)
{
 if(np_le32(packet+12)==NP_BUCK_ICL&&np_le32(packet+8)==NP_MCA_WRITE){
  if(np_le32(packet+20)==1500)++configVotes;
  else{assert(np_le32(packet+20)==100);++handoffVotes;}
 }
 return firmware_send(context,packet,bytes);
}
static int vote_poll(void *context)
{
 if(queued&&ms>=ready_at&&np_le32(wire+12)==NP_BUCK_ICL&&np_le32(wire+8)==NP_MCA_READ){
  uint8_t answer[NP_MCA_RESPONSE]={};memcpy(answer,wire,16);
  np_put32(answer+20,np_le32(wire+16));np_put32(answer+24,policy_icl<500?policy_icl:500);
  queued=false;np_power27_receive(1,answer,sizeof(answer));return 0;
 }
 return firmware_poll(context);
}
static int vote_gauge(void *context,uint8_t out[NP_GAUGE_WORDS][2],uint32_t *valid)
{
 int result=gauge_read(context,out,valid);
 if(policy_en){uint16_t actual=policy_fcc<500?policy_fcc:500;out[1][0]=(uint8_t)actual;out[1][1]=(uint8_t)(actual>>8);}
 return result;
}
int main(int argc,char **argv)
{
 assert(argc==2);char mode[]="0";char *args[]={argv[0],mode,argv[1]};
 assert(!prior034_worker_not_run_separately(3,args));
 assert(configVotes==2&&handoffVotes==2&&control.buck.stock.target[0]==100);
 assert(!control.buck.owned&&control.buck.stock.actual[0]==100);
 printf("PASS new actual worker Min aggregation: other-client500, two independent configs, two retained100 handoffs, active PM/fresh auth/normal stop; host only\n");
 return 0;
}
