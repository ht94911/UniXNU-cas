// SPDX-License-Identifier: BSD-2-Clause-Patent
// Actual worker: unchanged authentication is a precondition, not requalified.
#define PE_parse_boot_argn fixture_default_parse_boot
#include "host_stubs/runtime/pexpert/pexpert.h"
#undef PE_parse_boot_argn
int PE_parse_boot_argn(const char *,void *,int);
#define NP_AUTH_RUNTIME_SLEEP_OVERRIDE
#define main prior_runtime_auth_cases_not_run
#include "runtime_auth.cpp"
#undef main

static unsigned pmStage,packReads,iclReads,fvReads,enableReads;
static bool workerActive,failFv;
#ifndef NP_FIRMWARE_MAIN
#define NP_FIRMWARE_MAIN main
#endif
int PE_parse_boot_argn(const char *name,void *out,int bytes)
{
 if(strcmp(name,"nezha-power-pack-tbat")&&strcmp(name,"nezha-power-log"))return 0;
 const int value=1;assert(bytes==(int)sizeof(value));memcpy(out,&value,sizeof(value));return 1;
}
#ifndef NP_FIRMWARE_SEND
#define NP_FIRMWARE_SEND firmware_send
#endif
#ifndef NP_FIRMWARE_POLL
#define NP_FIRMWARE_POLL firmware_poll
#endif
#ifndef NP_FIRMWARE_GAUGE
#define NP_FIRMWARE_GAUGE gauge_read
#endif
static int firmware_send(void *context,const uint8_t *packet,uint32_t bytes)
{
 const uint32_t property=np_le32(packet+12),operation=np_le32(packet+8);
 assert(property!=NP_BUCK_TERM_CURRENT);
 assert(!(property==NP_BUCK_FCC&&operation==NP_MCA_READ));
 if(operation==NP_MCA_READ){
  if(property==NP_PACK_TBAT_PROPERTY)++packReads;
  if(property==NP_BUCK_ICL)++iclReads;
  if(property==NP_BUCK_TERM_VOLT)++fvReads;
  if(property==NP_BUCK_ENABLE)++enableReads;
 }
 return send(context,packet,bytes);
}
static int firmware_poll(void *context)
{
 if(queued&&ms>=ready_at&&np_le32(wire+12)==NP_PACK_TBAT_PROPERTY){
  uint8_t answer[NP_MCA_RESPONSE]={};memcpy(answer,wire,16);
  np_put32(answer+20,np_le32(wire+16));np_put32(answer+24,26);
  queued=false;np_power27_receive(1,answer,sizeof(answer));return 0;
 }
 return poll(context);
}
static int firmware_resume(void *context)
{
 /* The actual board reopens its GLINK channel on resume. Let the existing
  * peer publish that link again instead of retaining a closed fake channel. */
 linked=false;return quiet(context);
}
void IOSleep(unsigned n)
{
 ms+=n;if(!workerActive)return;
 if(failFv){
  if(control.buck.state==NP_BUCK_UNCERTAIN){pmStage=3;nezha_power27_stop();}
 }else if(!pmStage&&control.buck.state==NP_BUCK_POLICY_MONITOR&&policy_fcc==1500){
  assert(np_power_lifecycle_request(0)==1);pmStage=1;
 }else if(pmStage==1&&nezha_power27_lifecycle()==3){
  NpSnapshot s={};NpPackThermal t={};
  assert(np_snapshot_read(&s)&&!s.valid&&np_power_thermal_copy(&t)&&!t.valid_raw);
  assert(!control.buck.owned&&!control.buck.unverified_effect&&!auth.owned);
  assert(!policy_en&&policy_fcc==100&&policy_iterm==731&&quiet_calls==1);
  assert(np_power_lifecycle_request(1)==1);pmStage=2;
 }else if(pmStage==2&&nezha_power27_lifecycle()==1&&
    control.buck.state==NP_BUCK_POLICY_MONITOR&&policy_fcc==1500){
  assert(auth.verified&&auth.attempts==2&&nonce_writes==2);
  pmStage=3;nezha_power27_stop();
 }
 if(ms>=240000)fprintf(stderr,"worker timeout: PMstage=%u lifecycle=%d state=%u blocked=%u owned=%u link=%u en=%u fcc=%u auth=%u/%u\n",
  pmStage,lifecycle,control.buck.state,control.buck.blocked,control.buck.owned,
  (unsigned)mca.up,policy_en,policy_fcc,auth.state,auth.error);
 assert(ms<240000);
}
int NP_FIRMWARE_MAIN(int argc,char **argv)
{
 assert(argc==3);failFv=atoi(argv[1])!=0;scenario=failFv?18:17;policy_iterm=731;
 memcpy(material.magic,"NP18AUTH",8);np_put32(material.version,1);np_put32(material.fg_selector,2);
 for(unsigned i=0;i<10;++i){
  for(unsigned j=0;j<16;++j)material.seeds[i][j]=(uint8_t)(i*19+j);
  for(unsigned j=0;j<32;++j)material.adapter_keys[i][j]=(uint8_t)(i*17+j);
 }
 for(unsigned j=0;j<32;++j)material.battery_key[j]=(uint8_t)(j+31);
 NpPowerOps ops={};ops.now_ms=now;ops.poll_link=NP_FIRMWARE_POLL;ops.send_mca=NP_FIRMWARE_SEND;
 ops.read_gauge=NP_FIRMWARE_GAUGE;ops.read_pump=pump_read;ops.quiesce=quiet;ops.resume=firmware_resume;
 ops.set_pump_usb_ovp=ovp;ops.schema_verified=1;ops.mca_reply_timeout_ms=1000;
 ops.property_online=0x20001;ops.property_status=0x2001;
 ops.property_input_uv=0x20002;ops.property_input_ua=0x20004;
 ops.status_valid_mask=0x1ff;ops.status_charging_mask=0x11f;ops.status_done=5;
 ops.control_mode=5;ops.country_cn=1;ops.read_identity=identity;
 ops.auth_enabled=1;ops.auth_material=&material;ops.auth={nullptr,random_bytes,hmac,digest};
 assert(!np_power27_bind(&ops));started=1;manualDisable=0;workerActive=true;
 worker(nullptr,0);
 assert(pmStage==3&&workerExited&&packReads&&iclReads&&fvReads&&enableReads);
 assert(policy_iterm==731&&!(control.buck.owned&8));
 if(failFv){
  assert(lifecycle==-1&&control.buck.state==NP_BUCK_UNCERTAIN&&control.buck.owned);
  assert(policy_fcc==500&&!quiet_calls);
 }else{
  assert(lifecycle==5&&!control.buck.owned&&!control.buck.unverified_effect&&!auth.owned);
  assert(!policy_en&&policy_fcc==100&&quiet_calls==3);
 }
 FILE *file=fopen(argv[2],"wb");assert(file);
 for(const auto &row:rows)assert(fwrite(row.data(),1,row.size(),file)==row.size());
 fclose(file);
 printf("PASS changed actual Runtime firmware policy: case=%s, PMstage=%u, lifecycle=%d, ITERM731 untouched, PACK/ICL/FV/enable reads=%u/%u/%u/%u; host only\n",
  failFv?"FV-failure":"active-PM",pmStage,lifecycle,packReads,iclReads,fvReads,enableReads);
 return 0;
}
