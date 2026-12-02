#!/usr/bin/env python3
"""Run the production raw reader against fragmented pages and partial pipe I/O."""
from pathlib import Path
import argparse
import hashlib
import json
import os
import re
import shlex
import subprocess

p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--source',type=Path)
p.add_argument('--out',type=Path,required=True)
a=p.parse_args()
root=Path(__file__).resolve().parents[1]
source=a.source or root/'tools/pinfile/pinfile.c'
text=source.read_text()
def function(name):
    m=re.search(r'^static[^;{}]*\b'+name+r'\([^;{}]*\)\s*\n\{',text,re.M)
    assert m,name
    end=text.index('\n}',m.start())+2
    return text[m.start():end]
parser=function('parse_blocks')
reader=function('cmd_rawreadat')
assert 'O_RDONLY | O_DIRECT | O_CLOEXEC' in reader
assert 'checked_layout(path, dev, rfd)' in reader and 'phys_of(off + len - BLK)' in reader
a.out.mkdir(parents=True,exist_ok=False)
prefix=r'''
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define BLK 4096u
#define CHUNK (1u << 20)
static unsigned layouts,reads,writes,opens,closes,mode;
static unsigned char output[4*BLK];
static size_t output_bytes;
static int fake_open(const char *name,int flags) {
    assert(!strcmp(name,"dev") && flags==(O_RDONLY|O_DIRECT|O_CLOEXEC));++opens;return 3;
}
static int fake_dup(int fd){assert(fd==1);return 5;}
static int fake_dup2(int a,int b){assert((a==2||a==5)&&b==1);return 1;}
static int fake_close(int fd){assert(fd==3||fd==5);++closes;return 0;}
static int fake_layout(const char *path,const char *dev,int fd){
    assert(!strcmp(path,"pin")&&!strcmp(dev,"dev")&&fd==3);++layouts;return mode==3;
}
static uint64_t fake_phys(uint64_t offset){
    if(offset>=3*BLK)return UINT64_MAX;
    return offset<BLK?65536+offset:131072+offset-BLK;
}
static ssize_t fake_pread(int fd,void *buffer,size_t bytes,off_t offset){
    assert(fd==3&&bytes==BLK);++reads;
    if(mode==2&&reads==1){errno=EINTR;return -1;}
    memset(buffer,offset/BLK,bytes);return mode==5?(ssize_t)bytes-1:(ssize_t)bytes;
}
static ssize_t fake_write(int fd,const void *buffer,size_t bytes){
    assert(fd==1&&bytes>0);++writes;
    if(mode==1&&writes==1){errno=EINTR;return -1;}
    if(mode==4){errno=EPIPE;return -1;}
    size_t take=bytes>700?700:bytes;
    assert(output_bytes+take<=sizeof(output));
    memcpy(output+output_bytes,buffer,take);output_bytes+=take;return (ssize_t)take;
}
static int fake_die(const char *why){assert(why&&*why);return 1;}
static int fake_fail(const char *why){assert(why&&*why);return 1;}
#define open fake_open
#define dup fake_dup
#define dup2 fake_dup2
#define close fake_close
#define checked_layout fake_layout
#define phys_of fake_phys
#define pread fake_pread
#define write fake_write
#define die fake_die
#define fail fake_fail
'''
main=r'''
static void reset(unsigned m){mode=m;layouts=reads=writes=opens=closes=0;output_bytes=0;}
int main(void){unsigned cases=0;
    char *single[]={"0x0","0x2000"};
    for(unsigned m=0;m<3;++m){
        reset(m);assert(cmd_rawreadat("pin","dev",2,single)==0);
        assert(layouts==1&&opens==1&&closes==2&&output_bytes==2*BLK);
        for(size_t i=0;i<output_bytes;++i)assert(output[i]==(i<BLK?16:32));
        ++cases;
    }
    char *fragmented[]={"8192","4096","0","4096","4096","4096"};
    reset(0);assert(cmd_rawreadat("pin","dev",6,fragmented)==0);
    assert(layouts==1&&opens==1&&reads==3&&output_bytes==3*BLK);
    for(size_t i=0;i<output_bytes;++i){assert(output[i]==(i<BLK?33:i<2*BLK?16:32));}
    ++cases;
    reset(3);assert(cmd_rawreadat("pin","dev",2,single)!=0);
    assert(layouts==1&&reads==0&&writes==0&&closes==2);++cases;
    reset(4);assert(cmd_rawreadat("pin","dev",2,single)!=0);
    assert(reads==1&&writes==1&&!output_bytes&&closes==2);++cases;
    reset(5);assert(cmd_rawreadat("pin","dev",2,single)!=0);
    assert(reads==1&&!writes&&!output_bytes&&closes==2);++cases;
    char *past[]={"0","4096","12288","4096"};
    reset(0);assert(cmd_rawreadat("pin","dev",4,past)!=0);
    assert(layouts==1&&!reads&&!writes&&closes==2);++cases;
    char *unaligned[]={"1","4096"};
    reset(0);assert(cmd_rawreadat("pin","dev",2,unaligned)!=0);assert(!opens);++cases;
    char *overflow[]={"18446744073709547520","8192"};
    reset(0);assert(cmd_rawreadat("pin","dev",2,overflow)!=0);assert(!opens);++cases;
    char *large[]={"0","4194304","0","4096"};
    reset(0);assert(cmd_rawreadat("pin","dev",4,large)!=0);assert(!opens);++cases;
    reset(0);assert(cmd_rawreadat("pin","dev",3,fragmented)!=0);assert(!opens);++cases;
    printf("PASS %u actual pinfile cases: one original layout validation, fragment order, hex offsets, partial writes, EINTR, bounds, read/pipe failures and cleanup\n",cases);
}
'''
test=a.out/'actual.c';test.write_text(prefix+parser+'\n'+reader+'\n'+main)
cmd=shlex.split(os.environ.get('CC','clang'))+[
    '-std=c11','-O1','-g','-Wall','-Wextra','-Werror',
    '-fsanitize=address,undefined','-fno-sanitize-recover=all',str(test),'-o',str(a.out/'actual')]
with (a.out/'build.log').open('x') as log:
    subprocess.run(cmd,check=True,stdout=log,stderr=subprocess.STDOUT,timeout=120)
result=subprocess.run([str(a.out/'actual')],capture_output=True,text=True,timeout=20)
(a.out/'run.log').write_text(result.stdout+result.stderr)
assert result.returncode==0,result.stderr
(a.out/'report.json').write_text(json.dumps(dict(
    passed=True,cases=12,actual_reader_function=True,one_original_checked_layout=True,
    fragmented_ranges_before_output=True,partial_writes_EINTR=True,
    source_sha256=hashlib.sha256(source.read_bytes()).hexdigest(),
    reader_function_sha256=hashlib.sha256(reader.encode()).hexdigest(),
    ASan_UBSan=True,phone_operations=False,command=cmd),indent=2)+'\n')
print(result.stdout,end='')
