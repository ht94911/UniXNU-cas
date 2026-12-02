// SPDX-License-Identifier: BSD-2-Clause-Patent
// Failed/stale ACK and original retained paths cannot start an early cohort.
#define main retained_runtime_main
#include "runtime_control.cpp"
#undef main
int main(int argc,char **argv){
 assert(argc==2);unsigned mode=(unsigned)strtoul(argv[1],nullptr,10);assert(mode<5);
 controlLock=IOLockAlloc();snapshotLock=IOLockAlloc();assert(controlLock&&snapshotLock);
 io.control_mode=9;io.stock_current_enabled=1;
 np_control_init(&control,9);np_control_link(&control,1,1);
 control.buck.stock_current_enabled=1;control.buck.state=NP_BUCK_PUMP_REGULATE;
 control.buck.stop=0;
 control.buck.owned=64;control.buck.pending=1;control.buck.request_id=7;
 control.buck.command.deadline_ms=test_ms+1500;
 auxiliaryCommand=NpAuxCommand{};auxiliaryCommand.id=7;auxiliaryCommand.attachment=control.attachment;
 auxiliaryCommand.property=NP_BUCK_PPS_PD;auxiliaryCommand.control=auxiliaryCommand.write=1;
 control.pending_command=auxiliaryCommand;control.pending=1;auxiliaryActive=true;
 const uint64_t ordinary=test_ms+700;refreshAt=ordinary;
 if(mode==2)auxiliaryCommand.id++;
 if(mode==3)draining=true;
 if(mode==4)io.control_mode=8;
 auxiliary_done(mode==1?-EIO:0,nullptr,0,test_ms);
 assert(refreshAt==(mode==0?0:ordinary)&&!auxiliaryActive&&!outgoing);
 if(mode==0)assert(control.buck.state==NP_BUCK_PUMP_OBSERVE_REGULATION&&!control.buck.voltage_samples);
 if(mode==1)assert(control.buck.stop&&control.buck.state==NP_BUCK_PUMP_STOP);
 if(mode==2)assert(control.pending&&control.buck.pending);
 puts("PASS088 actual ACK refresh and retained failed/stale/drain/mode paths");return 0;
}
