/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Reuse the existing peer, without executing its old verification suite. */
#define main prior_stock_policy_cases_not_run
#include "stock_policy_cases.c"
#undef main

int main(void)
{
 Peer p;prepare(&p);p.iterm=731;p.f.policy_iterm=0;
 until(&p,NP_BUCK_POLICY_MONITOR);
 assert(p.icl==1500&&p.fv==4480&&p.fcc==1500&&p.en==1);
 assert(p.iterm==731&&!p.writes[2]&&!(p.b.owned&8)&&p.b.stock.seen==11);
 /* A firmware-only termination change is not this owner's configuration. */
 unsigned writes=p.fcc_writes;p.iterm=624;p.f.policy_iterm=328;
 for(unsigned i=0;i<40;++i)step(&p);
 assert(p.b.state==NP_BUCK_POLICY_MONITOR&&p.fcc_writes==writes&&!p.writes[2]);
 p.f.policy_enabled=0;until(&p,NP_BUCK_POLICY_MONITOR);assert(!p.en);
 p.f.policy_enabled=1;until(&p,NP_BUCK_POLICY_MONITOR);assert(p.en&&p.iterm==624);
 np_buck_stop(&p.b);until(&p,NP_BUCK_FINISHED);
 assert(!p.en&&p.fcc==100&&p.icl==100&&p.fv==4400&&p.iterm==624);
 assert(!p.b.owned&&!p.b.unverified_effect&&!p.writes[2]);

 /* Supported FV readback remains mandatory, even though ITERM is omitted. */
 prepare(&p);p.iterm=0;p.ignore_fv_write=1;until(&p,NP_BUCK_UNCERTAIN);
 assert(p.fcc==500&&(p.b.owned&4)&&p.b.unverified_effect&&!p.writes[2]);
 writes=p.fcc_writes;unsigned fv_writes=p.writes[1];
 for(unsigned i=0;i<30;++i)step(&p);
 assert(p.fcc_writes==writes&&p.writes[1]==fv_writes);

 /* An accepted FCC whose ACK is lost still drains through actual disable. */
 prepare(&p);p.iterm=0;p.lost_fcc_ack=1;until(&p,NP_BUCK_FINISHED);
 assert(!p.en&&p.fcc==100&&p.fcc_writes==2&&!p.b.owned&&!p.writes[2]);
 puts("PASS3 changed stock firmware paths: unsupported ITERM never accessed, normal/stop/restart cleanup, supported FV mismatch retained and lost FCC ACK drained; old suite not run");
 return 0;
}
