/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Distinct HLOS/client votes; GET returns Min, never the HLOS value. */
#define main prior_stock_policy_cases_not_run
#include "stock_policy_cases.c"
#undef main
#include "NezhaPowerControl.h"
typedef struct {
 Peer p;uint32_t other;
 unsigned lost_config_ack,lost_handoff_ack,ignore_disable;
} Votes;
static void init(Votes *v,uint32_t other)
{memset(v,0,sizeof(*v));prepare(&v->p);v->other=other;}
static void tick(Votes *v)
{
 Peer *p=&v->p;NpBuckFacts *f=&p->f;
 f->now_ms+=100;f->sampled_ms=f->now_ms;
 f->gauge_ms=f->charger_ms=f->now_ms/2000*2000;
 f->icl_ma=p->icl<v->other?p->icl:v->other;
 f->term_mv=p->fv;f->charge_enabled=p->en;f->pmic_charging=p->en;
 f->battery_ma=p->en?(int32_t)(p->fcc>500?500:p->fcc):-50;
 NpBuckCommand c;int got=np_buck_next(&p->b,f,&c);if(got<=0)return;
 assert(c.property!=NP_BUCK_TERM_CURRENT&&c.property!=NP_BUCK_FIXED_PD);
 unsigned i=slot(c.property);int error=0;uint32_t value=0;
 if(c.write){
  assert(np_buck_stock_write_allowed(&p->b,f,c.property,c.value));p->b.wire_accepted=1;
  if(i==4){++p->fcc_writes;p->fcc=c.value;}
  else{
   ++p->writes[i];
   if(i==0){
    if(c.value==100&&v->lost_handoff_ack){
     v->lost_handoff_ack=0;error=-1; /* Other100 can mask a lost HLOS write. */
    }else{
     p->icl=c.value;
     if(v->lost_config_ack){v->lost_config_ack=0;error=-1;}
    }
   }
   if(i==1)p->fv=c.value;
   if(i==3&&!(v->ignore_disable&&!c.value))p->en=c.value;
  }
 }else{
  assert(i<4);
  value=i==0?(p->icl<v->other?p->icl:v->other):i==1?p->fv:
    v->ignore_disable?0:p->en;
 }
 (void)np_buck_complete(&p->b,c.id,error,value);
}
static void reach(Votes *v,unsigned state)
{
 for(unsigned i=0;i<800;++i){tick(v);if(v->p.b.state==state)return;}
 fprintf(stderr,"vote state=%u wanted=%u owned=%u blocked=%u HLOS=%u aggregate=%u\n",
  v->p.b.state,state,v->p.b.owned,v->p.b.blocked,v->p.icl,
  v->p.icl<v->other?v->p.icl:v->other);assert(!"vote fixture timeout");
}
int main(int argc,char **argv)
{
 assert(argc==1||(argc==2&&!strcmp(argv[1],"--metadata-only")));
 if(argc==2)goto metadata;
 Votes v;init(&v,500);reach(&v,NP_BUCK_POLICY_MONITOR);
 assert(v.p.icl==1500&&v.p.b.stock.actual[0]==500&&v.p.b.stock.target[0]==1500);
 assert(v.p.writes[0]==1&&(v.p.b.owned&1)&&v.p.fcc==1500);
 for(unsigned i=0;i<100;++i)tick(&v);
 assert(v.p.writes[0]==1);np_buck_stop(&v.p.b);reach(&v,NP_BUCK_FINISHED);
 assert(v.p.icl==100&&v.p.b.stock.target[0]==100&&!v.p.b.owned&&!v.p.en);
 assert(v.p.writes[0]==2&&v.p.fcc==100); /* HLOS100 is retained, not withdrawn. */

 init(&v,500);v.lost_config_ack=1;reach(&v,NP_BUCK_FINISHED);
 assert(v.p.icl==100&&v.p.writes[0]==2&&!v.p.en&&!v.p.b.owned&&v.p.b.failures);

 init(&v,500);reach(&v,NP_BUCK_POLICY_MONITOR);
 v.other=100;v.lost_handoff_ack=1;np_buck_stop(&v.p.b);reach(&v,NP_BUCK_UNCERTAIN);
 assert(v.p.icl==1500&&(v.p.b.owned&1)&&v.p.b.unverified_effect);
 unsigned writes=v.p.writes[0];for(unsigned i=0;i<30;++i)tick(&v);
 assert(v.p.writes[0]==writes); /* Aggregate100 did not prove the lost vote. */

 init(&v,0);for(unsigned i=0;i<40;++i)tick(&v);
 assert(!v.p.fcc_writes&&!v.p.b.owned&&v.p.b.blocked==NP_BUCK_BASELINE);
 v.other=500;reach(&v,NP_BUCK_POLICY_MONITOR);v.other=0;
 reach(&v,NP_BUCK_FINISHED);assert(!v.p.en&&v.p.icl==100&&!v.p.b.owned);
 assert(v.p.b.stock.actual[0]==0); /* Valid zero remains a stopped budget. */

 init(&v,500);reach(&v,NP_BUCK_POLICY_MONITOR);v.ignore_disable=1;
 np_buck_stop(&v.p.b);reach(&v,NP_BUCK_UNCERTAIN);
 assert(v.p.en&&(v.p.b.owned&16)&&v.p.icl==1500);
 /* Independent noncharging/BQ observations still prevent device handoff. */

metadata:;
 NpPowerControl c;NpAuxCommand cmd;uint8_t raw[4]={0};
 np_control_init(&c,5);np_control_link(&c,1,1);
 assert(np_control_next(&c,1000,&cmd)==1&&cmd.property==NP_BUCK_ICL);
 assert(!np_control_complete(&c,&cmd,0,raw,4,1100)&&c.meta[NP_META_ICL].valid);
 assert(!c.meta[NP_META_ICL].error&&c.meta[NP_META_ICL].retry_ms==1100);np_put32(raw,UINT32_MAX);
 c.cursor=NP_META_ICL;assert(np_control_next(&c,2200,&cmd)==1&&cmd.property==NP_BUCK_ICL);
 assert(np_control_complete(&c,&cmd,0,raw,4,2300)==-1&&!c.meta[NP_META_ICL].valid);
 puts(argc==2?"PASS changed Min metadata zero/invalid; five preceding passed vote cases retained":"PASS6 new Min-vote paths: clamped ACK without replay, retained100 handoff, lost configuration compensation, lost handoff uncertainty, zero/invalid distinction and independent hardware stop; old suites not run");
 return 0;
}
