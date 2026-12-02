#!/usr/bin/env python3
"""Exercise the exact startup selector without running either worker."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

PREFIX = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef void *thread_t;
typedef void *DTEntry;
#define kSuccess 0
#define KERN_SUCCESS 0
static int mode,invalid;
static const char *compatible;
static unsigned length,calls,references;
static void (*selected)(void *,int);
static int PE_parse_boot_argn(const char *name,void *out,size_t bytes) {
 assert(!strcmp(name,"nezha_wifi")&&bytes==sizeof(mode));memcpy(out,&mode,bytes);return 1;
}
static int SecureDTLookupEntry(void *r,const char *path,DTEntry *out)
{assert(!r&&!strcmp(path,"/"));*out=(void *)1;return invalid;}
static int SecureDTGetProperty(DTEntry r,const char *key,const void **out,unsigned *n)
{assert(r&&!strcmp(key,"compatible"));*out=compatible;*n=length;return 0;}
static void wifi_thread(void *c,int result){(void)c;(void)result;assert(0);}
static void wifi_offline_thread(void *c,int result){(void)c;(void)result;assert(0);}
static int kernel_thread_start(void (*worker)(void *,int),void *context,thread_t *out)
{assert(!context);calls++;selected=worker;*out=(void *)1;references++;return KERN_SUCCESS;}
static void thread_deallocate(thread_t t){assert(t&&references);references--;}
'''
TEST = r'''
int main(int argc,char **argv) {
 assert(argc==2);unsigned test=atoi(argv[1]);mode=1;compatible="D16AP\0xiaomi,nezha\0qcom,kaanapali";length=sizeof("D16AP\0xiaomi,nezha\0qcom,kaanapali");
 unsigned expected=0;
 if(test==0)expected=1;
 else if(test==1)mode=2;
 else if(test==2||test==3){mode=test==2?2:1;compatible="linux,dummy-virt";length=17;expected=test==2?2:0;}
 else if(test==4)mode=0;
 else if(test==5){compatible="xiaomi,nezha";length=12;}
 else if(test==6){mode=2;compatible="linux,dummy-virt\0xiaomi,nezha";length=sizeof("linux,dummy-virt\0xiaomi,nezha");}
 else if(test==7)invalid=1;
 else assert(0);
 nezha_wifi_init();nezha_wifi_init();
 assert(calls==!!expected&&!references);
 if(expected)assert(selected==(expected==1?wifi_thread:wifi_offline_thread));
 return 0;
}
'''


def main():
    p = argparse.ArgumentParser(description=__doc__); p.add_argument('--out', type=Path, required=True)
    args = p.parse_args(); root = Path(__file__).resolve().parents[1]
    source = root / 'package/NezhaWcn7860/pandora_wifi.c'
    body = 'void\nnezha_wifi_init(void)\n' + source.read_text().split('void\nnezha_wifi_init(void)\n', 1)[1].rsplit('#endif', 1)[0]
    out = args.out.resolve(); out.mkdir(parents=True, exist_ok=False)
    (out / 'start.c').write_text(PREFIX + body + TEST)
    command = ['gcc', '-std=c11', '-D_DEFAULT_SOURCE', '-O1', '-g', '-fsanitize=address,undefined',
               '-fno-omit-frame-pointer', str(out / 'start.c'), '-o', str(out / 'start')]
    subprocess.run(command, check=True)
    for case in range(8): subprocess.run([str(out / 'start'), str(case)], check=True)
    (out / 'report.json').write_text(json.dumps({'passed': True, 'command': command,
        'source_sha256': hashlib.sha256(source.read_bytes()).hexdigest(), 'cases': 8,
        'production_selector_verbatim': True, 'threads_mocked_never_executed': True,
        'QEMU_test_mode_refused_on_nezha': True, 'phone_operations': False}, indent=2) + '\n')
    print('PASS production selector: explicit opt-in, exact nezha/QEMU separation, malformed/missing DT refusal, single worker/refcount')


if __name__ == '__main__': main()
