// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
using thread_t=void *;
static uint32_t bound=1,started=0,workerExited=0;
static int lifecycle,mode=6;static unsigned calls,rejected,deallocated,scenario;
static void worker(void *,int){}
static int PE_parse_boot_argn(const char *name,void *out,int bytes){assert(!strcmp(name,"nezha-power")&&bytes==4);memcpy(out,&mode,4);return 1;}
static void IOLog(const char *,...){++rejected;}
static constexpr int KERN_SUCCESS=0;
static int kernel_thread_start(void (*fn)(void *,int),void *arg,thread_t *out){assert(fn==worker&&!arg);++calls;*out=(void *)1;return scenario==4?1:0;}
static void thread_deallocate(thread_t t){assert(t==(void *)1);++deallocated;}
#include "runtime-start-pps046-production.inc"
int main(int argc,char **argv){
 assert(argc==2);scenario=(unsigned)strtoul(argv[1],nullptr,10);assert(scenario<5);
 if(scenario==1)mode=8;
 if(scenario==2)bound=0;
 if(scenario==3)started=1;
 nezha_power27_start();
 if(scenario==0)assert(calls==1&&deallocated==1&&started==1&&!workerExited&&!rejected);
 if(scenario==1||scenario==2)assert(!calls&&!deallocated&&rejected==1);
 if(scenario==3)assert(!calls&&!deallocated&&!rejected);
 if(scenario==4)assert(calls==1&&!deallocated&&lifecycle==-1&&workerExited==1);
 printf("PASS actual mode6 start%u calls%u failed-exited%u\n",scenario,calls,workerExited);
}
