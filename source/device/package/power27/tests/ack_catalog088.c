/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The first running confirmation uses a post-ACK catalog on the sole broker. */
#define main retained_metadata_main
#include "metadata_refresh086.c"
#undef main
int main(int argc,char **argv){
 assert(argc==2);unsigned mode=(unsigned)atoi(argv[1]);assert(mode<5);
 NpPowerControl c;NpAuxCommand cmd;init(&c);
 c.buck.voltage_after_ms=c.caps.at_ms=9900;
 if(mode==1)c.meta[NP_META_PDOS].retry_ms=10001;
 if(mode==2)c.caps.at_ms=9901;
 if(mode==3)c.buck.state=NP_BUCK_PUMP_RUN;
 if(mode==4)c.sample.gauge.end_ms=8000;
 const unsigned expected=mode==0?NP_META_PDOS:mode==4?NP_META_COUNT:NP_META_ICL;
 assert(np_control_refresh_due(&c,10000)==expected);
 if(mode==0){
  assert(np_control_refresh_next(&c,10000,&cmd)==1);
  assert(cmd.index==NP_META_PDOS&&cmd.property==0x21014&&!cmd.control&&!cmd.write&&cmd.reply_bytes==NP_PD_BYTES);
  assert(c.pending&&!np_control_refresh_next(&c,10000,&cmd));
 }else if(mode==4)assert(!np_control_refresh_next(&c,10000,&cmd));
 puts("PASS088 post-ACK catalog priority, retry, sample age and single pending request");return 0;
}
