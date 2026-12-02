// SPDX-License-Identifier: BSD-2-Clause-Patent
// Production Runtime refresh selector across running and retained paths.
#define main retained_runtime_main
#include "runtime_control.cpp"
#undef main
int main(int argc,char **argv){
 assert(argc==2);unsigned scenario=(unsigned)strtoul(argv[1],nullptr,10);assert(scenario<9);
 controlLock=IOLockAlloc();snapshotLock=IOLockAlloc();assert(controlLock&&snapshotLock);
 io.control_mode=9;io.stock_current_enabled=io.ffc_enabled=1;
 control.buck.state=NP_BUCK_PUMP_RUN;control.buck.owned=64;
 if(scenario==1)io.ffc_enabled=0;
 if(scenario==2)io.stock_current_enabled=0;
 if(scenario==3)control.buck.state=NP_BUCK_PUMP_OBSERVE_PPS;
 if(scenario==4)control.buck.state=NP_BUCK_PUMP_STOP;
 if(scenario==5)pumpTelemetryFenced=true;
 if(scenario==6)draining=true;
 if(scenario==7)control.buck.stop=1;
 if(scenario==8)control.buck.owned=0;
 const unsigned delay=scenario==0?700u:scenario==1?1000u:2000u;
 assert(refresh_delay_ms()==delay);
 if(scenario==0){
  const unsigned states[]={NP_BUCK_PUMP_OBSERVE_START,NP_BUCK_PUMP_REGULATE,NP_BUCK_PUMP_OBSERVE_REGULATION};
  for(unsigned state:states){
   control.buck.state=state;assert(refresh_delay_ms()==700);
  }
  // Supported profile chooses the interval, irrespective of current FFC state.
  control.ffc_active=0;assert(refresh_delay_ms()==700);
 }
 refreshRequested=true;cycle=true;commit(test_ms);
 assert(!cycle&&!refreshRequested&&refreshAt==test_ms+250);
 puts("PASS cadence085 refresh selection and notification wait on existing worker");
 return 0;
}
