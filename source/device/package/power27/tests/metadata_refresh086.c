/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaPowerControl.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
static void init(NpPowerControl *c){
 np_control_init(c,9);np_control_link(c,1,1);c->buck.stock_current_enabled=1;
 c->buck.stop=0;
 c->buck.state=NP_BUCK_PUMP_OBSERVE_REGULATION;c->buck.owned=64;
 c->sample.gauge.end_ms=c->sample.charger.end_ms=9900;
 for(unsigned i=0;i<NP_META_COUNT;++i)c->meta[i]=(NpMeta){.at_ms=9900,.valid=1};
 c->meta[NP_META_ICL].at_ms=7900;
 c->meta[NP_META_FCC].valid=c->meta[NP_META_SUSPEND].valid=0;
 c->meta[NP_META_TYPEC].at_ms=c->meta[NP_META_PPS].at_ms=0;
}
int main(int argc,char **argv){
 assert(argc==2);unsigned n=(unsigned)atoi(argv[1]);assert(n<10);
 NpPowerControl c;NpAuxCommand cmd;init(&c);
 if(n==1)c.buck.stock_current_enabled=0;
 if(n==2)c.stopping=1;
 if(n==3)c.buck.stop=1;
 if(n==4)c.buck.owned=0;
 if(n==5)c.sample.gauge.end_ms=8000;
 if(n>=1&&n<=5){assert(np_control_refresh_due(&c,10000)==NP_META_COUNT);return 0;}
 if(n==6){
  c.pending=1;assert(!np_control_refresh_next(&c,10000,&cmd));c.pending=0;
  assert(np_control_refresh_next(&c,10000,&cmd)==1&&cmd.control==0&&!cmd.write&&cmd.index==NP_META_ICL);
  assert(c.pending&&!np_control_refresh_next(&c,10000,&cmd));return 0;
 }
 if(n==7){
  c.meta[NP_META_ICL].retry_ms=10001;assert(np_control_refresh_due(&c,10000)==NP_META_COUNT);
  c.meta[NP_META_ICL].retry_ms=0;c.meta[NP_META_ICL].at_ms=8001;assert(np_control_refresh_due(&c,10000)==NP_META_COUNT);
  c.meta[NP_META_ICL].at_ms=8000;assert(np_control_refresh_due(&c,10000)==NP_META_ICL);return 0;
 }
 if(n==8){
  c.meta[NP_META_ICL].at_ms=9900;np_control_connector_policy_enable(&c,1);
  c.meta[NP_META_CID].at_ms=7500;c.meta[NP_META_OTG_PLUGIN].at_ms=7000;
  assert(np_control_refresh_due(&c,10000)==NP_META_OTG_PLUGIN);
  assert(np_control_refresh_next(&c,10000,&cmd)==1&&cmd.reply_bytes==1&&cmd.property==0x21023&&!cmd.write);return 0;
 }
 if(n==9){
  c.meta[NP_META_ICL].at_ms=9900;c.meta[NP_META_PD_STATE].at_ms=7500;
  assert(np_control_refresh_due(&c,10000)==NP_META_PD_STATE);c.meta[NP_META_PDOS].at_ms=7400;
  assert(np_control_refresh_due(&c,10000)==NP_META_PDOS);return 0;
 }
 assert(np_control_refresh_due(&c,10000)==NP_META_ICL);
 assert(np_control_refresh_next(&c,10000,&cmd)==1&&cmd.index==NP_META_ICL);
 assert(cmd.control==0&&!cmd.write&&cmd.property==0x2008&&cmd.reply_bytes==4);
 const uint8_t value[]={0x88,0x13,0,0};assert(np_control_complete(&c,&cmd,0,value,4,10100)==0);
 assert(c.meta[NP_META_ICL].at_ms==10100&&c.meta[NP_META_ICL].value==5000&&!c.pending);
 assert(np_control_refresh_due(&c,10100)==NP_META_COUNT);
 puts("PASS metadata086 oldest actual required read on sole broker; no TTL widening or early write");return 0;
}
