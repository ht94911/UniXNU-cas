#!/usr/bin/env python3
from pathlib import Path
import argparse,json,subprocess,tempfile
p=argparse.ArgumentParser(description='Test the actual patched XNU app selection, migration gate and completion marker helpers offline.')
p.add_argument('--source',type=Path,required=True)
p.add_argument('--inventory',type=Path,required=True)
p.add_argument('--out',type=Path,required=True)
a=p.parse_args()
source=a.source.read_text()
start=source.index('static char nezha_staged_apps_list[128];')
end=source.index('volatile int native_staged_apps_skipped = 0;',start)
helper=source[start:end]
inventory=json.loads(a.inventory.read_text())
names=[a['name'] for a in inventory['apps']]
want=[a['name'] for a in inventory['apps'] if a['install_type']=='Placeholder']
assert len(want)==23
text='''#include <stdio.h>
#include <string.h>
#include <stdlib.h>
static const char *argument;
static int PE_parse_boot_argn(const char *key, void *out, int capacity) {
 (void)key;
 if (!argument) return 0;
 size_t n=strlen(argument); if (n >= (size_t)capacity) return 0;
 memcpy(out,argument,n+1);return 1;
}
'''+helper+'''
int main(int argc,char **argv) {
 argument=argc>1?argv[1]:NULL;
'''
for name in names:text+=f' if(nezha_staged_apps_wanted({json.dumps(name)})) puts({json.dumps(name)});\n'
text+=' return 0;\n}\n'
scratch=Path(tempfile.mkdtemp(prefix='nezha-app-policy-'))
(scratch/'selection.c').write_text(text)
subprocess.run(['gcc','-fsanitize=address,undefined','-g',str(scratch/'selection.c'),'-o',str(scratch/'selection')],check=True)
cases=[(['remaining'],want),(['Weather,Maps,MobileNotes,MobileCal,News'],[n for n in names if n[:-4] in ['Weather','Maps','MobileNotes','MobileCal','News']]),([],names),([''],names),(['WeatherX'],[]),(['Health'],['Health.app'])]
for arguments,expected in cases:
 actual=subprocess.check_output([str(scratch/'selection'),*arguments],text=True).splitlines()
 assert actual==expected,(arguments,actual,expected)
# Gate the real migration function with mock I/O: every premature path must
# return before any migration preference or installation state is touched.
fn=source[source.index('static void\nnezha_migrate_prepare('):source.index('\nstatic int\nnative_owner_data_prepare(',source.index('static void\nnezha_migrate_prepare('))]
# The guard block itself runs with all completion-stage/failure combinations.
guard=fn[fn.index('\tif (nezha_staged_apps_remaining()'):fn.index('\tchar marker[64];')]
gate='''#include <errno.h>
#include <assert.h>
int remaining,native_staged_apps_failed,native_staged_apps_stage,native_nezha_migrate_stage;
int nezha_staged_apps_remaining(void){return remaining;}
int reached;
void gate(unsigned generation){
'''+guard+'''
reached=1;
}
int main(void){
 for(remaining=0;remaining<=1;remaining++)
 for(unsigned gen=0;gen<5;gen++)
 for(native_staged_apps_failed=0;native_staged_apps_failed<2;native_staged_apps_failed++)
 for(native_staged_apps_stage=-2;native_staged_apps_stage<5;native_staged_apps_stage++) {
  reached=0;native_nezha_migrate_stage=0;gate(gen);
  if(remaining && (gen!=2 || native_staged_apps_failed || (native_staged_apps_stage!=2 && native_staged_apps_stage!=3)))
   assert(!reached && native_nezha_migrate_stage==-EIO);
  else assert(reached);
 }
}
'''
(scratch/'gate.c').write_text(gate)
subprocess.run(['gcc','-fsanitize=address,undefined','-g',str(scratch/'gate.c'),'-o',str(scratch/'gate')],check=True)
subprocess.run([str(scratch/'gate')],check=True)
markers=source[source.index('static const char nezha_remaining_marker_data[]'):source.index('/* Reads to the end of the source',source.index('static const char nezha_remaining_marker_data[]'))]
marker_test='''#include <assert.h>
#include <errno.h>
#include <string.h>
#include <stdint.h>
typedef void *vnode_t;
typedef void *vfs_context_t;
typedef char *caddr_t;
#define UIO_READ 0
#define UIO_WRITE 1
#define UIO_SYSSPACE 0
#define IO_NOAUTH 0
#define IO_UNIT 0
#define MNT_WAIT 0
#define vfs_context_ucred(x) 0
#define vfs_context_proc(x) 0
static char disk[256];
static int bytes,io_error,fsync_error,short_write,fsync_calls;
int VNOP_FSYNC(void *vp,int flags,void *ctx){fsync_calls++;return fsync_error;}
int vn_rdwr(int rw,void *vp,char *buffer,int size,int offset,int space,int flags,int cred,int *resid,int proc){
 if(io_error)return io_error;
 if(rw==UIO_WRITE){bytes=size-short_write;memcpy(disk,buffer,bytes);*resid=short_write;}
 else {int n=bytes<size?bytes:size;memcpy(buffer,disk,n);*resid=size-n;}
 return 0;
}
'''+markers+'''
int main(void){
 assert(!nezha_apps_marker_valid(0,0));
 memcpy(disk,nezha_remaining_marker_data,sizeof(nezha_remaining_marker_data));
 for(bytes=0;bytes<(int)sizeof(nezha_remaining_marker_data);bytes++)assert(!nezha_apps_marker_valid(0,0));
 assert(nezha_apps_marker_valid(0,0));
 disk[0]='X';assert(!nezha_apps_marker_valid(0,0));
 assert(!nezha_apps_marker_finish(0,0));assert(fsync_calls==1);assert(nezha_apps_marker_valid(0,0));
 io_error=EIO;assert(!nezha_apps_marker_valid(0,0));assert(nezha_apps_marker_finish(0,0)==EIO);assert(fsync_calls==1);
 io_error=0;short_write=1;assert(nezha_apps_marker_finish(0,0)==EIO);assert(!nezha_apps_marker_valid(0,0));assert(fsync_calls==1);
 short_write=0;fsync_error=ENOSPC;assert(nezha_apps_marker_finish(0,0)==ENOSPC);assert(fsync_calls==2);
}
'''
(scratch/'marker.c').write_text(marker_test)
subprocess.run(['gcc','-fsanitize=address,undefined','-g',str(scratch/'marker.c'),'-o',str(scratch/'marker')],check=True)
subprocess.run([str(scratch/'marker')],check=True)
result={'selection_cases':len(cases),'exact_remaining_set':want,'preserves_five_system_apps':True,'excludes_photo_booth':True,'migration_gate_combinations':140,'marker_cases':'empty, every short length, correct, corrupt, read/write error, short write, fsync failure','asan_ubsan':'passed'}
a.out.write_text(json.dumps(result,indent=2)+'\n')
print(json.dumps(result,indent=2))
