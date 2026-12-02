/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Actual Control completion time and Buck's two independent voltage cohorts. */
#define NP_STOCK_CURRENT_MAIN retained_stock_current_main
#include "stock_current083.c"
#undef NP_STOCK_CURRENT_MAIN
int main(int argc,char **argv){
 assert(argc==2);unsigned scenario=(unsigned)atoi(argv[1]);assert(scenario<6);
 NpPowerControl c;NpBuckFacts f;NpPdCaps pd;NpBuckCommand cmd;
 np_control_init(&c,9);np_control_link(&c,1,1);
 running(&c.buck,&f,&pd);c.caps=pd;f.pd=&c.caps;
 assert(np_buck_next(&c.buck,&f,&cmd)==1&&cmd.property==NP_BUCK_PPS_PD);
 const uint32_t previous=c.buck.pump_request_ma;
 const uint32_t mv=(cmd.value>>16)*20,ma=(cmd.value&65535)*50;
 const uint64_t deadline=c.buck.command.deadline_ms;
 const uint64_t ack=f.now_ms+100;
 NpAuxCommand a={.id=cmd.id,.attachment=c.attachment,.property=cmd.property,
   .value=cmd.value,.write=1,.control=1};
 c.pending=1;c.pending_command=a;
 if(scenario==1)c.buck.stock_current_enabled=0;
 if(scenario==2){c.pending_command.id++;assert(np_control_complete(&c,&a,0,0,0,ack)==-1);
  assert(c.buck.pending&&c.buck.state==NP_BUCK_PUMP_REGULATE);return 0;}
 if(scenario==3){assert(np_control_complete(&c,&a,-5,0,0,ack)==1);
  assert(c.buck.stop&&c.buck.state==NP_BUCK_PUMP_STOP&&c.buck.pump_request_ma==previous);return 0;}
 assert(np_control_complete(&c,&a,0,0,0,ack)==1);
 assert(c.buck.command.deadline_ms==deadline&&c.buck.pump_request_ma==previous);
 assert(c.buck.state==NP_BUCK_PUMP_OBSERVE_REGULATION&&c.buck.voltage_samples==0);
 assert(c.buck.voltage_after_ms==(scenario==1?deadline:ack));
 if(scenario==1){puts("PASS ACK085 previous mode keeps its original observation path");return 0;}
 f.vbus_mv=f.pump_bus_mv=mv;
 fresh(&c.buck,&f,&c.caps,ack);assert(!np_buck_next(&c.buck,&f,&cmd)&&c.buck.voltage_samples==0);
 fresh(&c.buck,&f,&c.caps,ack+100);
 if(scenario==4)f.pump_ms=ack;
 if(scenario==5)f.charger_ms=ack;
 assert(!np_buck_next(&c.buck,&f,&cmd));
 if(scenario>=4){assert(c.buck.voltage_samples==0&&c.buck.pump_request_ma==previous);return 0;}
 assert(c.buck.voltage_samples==1&&c.buck.pump_request_ma==previous);
 assert(!np_buck_next(&c.buck,&f,&cmd)&&c.buck.voltage_samples==1);
 fresh(&c.buck,&f,&c.caps,ack+200);assert(!np_buck_next(&c.buck,&f,&cmd));
 assert(c.buck.state==NP_BUCK_PUMP_RUN&&c.buck.pump_request_ma==ma&&c.buck.confirmed_vbus_mv==mv);
 assert(c.buck.cccv_updates==1&&!c.buck.unverified_effect);
 assert(ack+200<deadline);
 puts("PASS ACK085 two new measured cohorts complete before timeout; duplicate and pre-ACK samples excluded");
 return 0;
}
