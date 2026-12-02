/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Compare stopped-mode primary writes with the saved actual OS4 sequence. */
#define main retained_mode1_not_executed
#include "pump_mode059.c"
#undef main
int main(int argc,char **argv)
{
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],0,10);assert(scenario<9);
 NpGaugeBus b={0};b.acquire=acquire;b.release=release;b.gpii=1;
 b.clock=(PgpiI2cClock){2,12,11,22,0};b.pump_registers_owned=b.pump_initialized=b.pump_adc_owned=1;
 const uint8_t before[22]={0,0xff,0x0f,3,0x25,8,0x10,0x63,1,0x20,0,0x48,0x28,1,0x80,0xff,0,0,0,0,0x88,0};
 memcpy(bank+1,before,22);bank[0x6e]=0x85;bank[0x19]=3;bank[0x1a]=0x20;bank[0x6c]=bank[0x6d]=0xff;
 memcpy(initial,bank,256);
 if(scenario==1)bank[0x0b]=0x80;
 if(scenario==2){bank[0x19]=6;bank[0x1a]=0;}
 if(scenario==3)fail_write=12;
 if(scenario==4)fail_readback=15;
 if(scenario==6)bank[0x13]=0x10;
 NpPumpModeReading out;int result=np_pump_bus_forward_mode(&b,scenario==5?2:0,&out);
 if(scenario==1||scenario==2||scenario==5||scenario==6){assert(result&&!writes&&!b.pump_mode_attempted&&!b.pump_mode_owned);return 0;}
 if(scenario==3||scenario==4){
  assert(result==EIO&&b.pump_mode_attempted&&b.pump_mode_owned);
  assert(np_pump_bus_forward_mode(&b,0,&out)==EACCES);
 } else {
  assert(!result&&out.valid_before==0x7ff&&out.valid_after==0x7ff&&out.owned==0x1ff&&writes==16);
  const uint8_t registers[16]={1,6,7,7,7,8,9,1,5,3,6,4,5,8,9,0x0e};
  assert(!memcmp(write_regs,registers,16));
  assert(bank[1]==10&&bank[5]==0x1d&&bank[3]==10&&bank[6]==19&&bank[0x0e]==0);
  NpPumpProtection p={0};assert(!np_sc8585_protection_decode(&p,0x85,bank+1,0));
  assert(p.valid&&!p.faults&&p.bus_ovp_mv==20600&&p.usb_ovp_mv==21000&&p.bus_ocp_ma==4950);
 }
 if(scenario==7)bank[0x19]=bank[0x1a]=0;
 if(scenario==8){
  bank[0x19]=6;bank[0x1a]=0;const unsigned prior=writes;
  assert(np_pump_bus_mode_restore(&b)==EBUSY&&writes==prior&&b.pump_mode_owned);
  puts("PASS mode restore waits for actual low VBUS before writing");return 0;
 }
 assert(!np_pump_bus_mode_restore(&b)&&!b.pump_mode_owned&&bank[0x0e]==initial[0x0e]);
 assert(bank[0x6c]==0xff&&bank[0x6d]==0xff&&!bank[0x0b]&&opens==closes);
 printf("PASS stopped4:1 mode067 case%u writes%u; primary bank confirmed and original mode restored\n",scenario,writes);
 return 0;
}
