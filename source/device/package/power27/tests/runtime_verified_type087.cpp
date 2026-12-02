// SPDX-License-Identifier: BSD-2-Clause-Patent
// Production Runtime: completed report classifies raw11, original drain clears it.
#define NP_RUNTIME_VERIFIED_TYPE_TEST 1
#define main original_auth_fixture_main
#include "runtime_auth.cpp"
#undef main
int main(int argc,char **argv){
 assert(argc==2);unsigned mode=(unsigned)strtoul(argv[1],nullptr,10);assert(mode<3);
 char name[]="runtime-auth";char mode0[]="0";char mode2[]="2";char mode16[]="16";
 char *args[]={name,mode==2?mode2:mode==1?mode16:mode0};
 assert(!original_auth_fixture_main(2,args));assert(!control.adapter_verified);
 const auto oldAttachment=control.attachment;np_control_source_event(&control);
 assert(control.attachment==oldAttachment+1&&!control.adapter_verified);
 puts("PASS087 production HMAC/report/source/TTL and raw type preservation");return 0;
}
