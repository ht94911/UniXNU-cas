#!/usr/bin/env python3
"""Exercise the actual USB registration and GPU bringUp continuation together."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--usb', type=Path, required=True)
parser.add_argument('--out', type=Path, required=True)
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
out = args.out.resolve()
out.mkdir(parents=True, exist_ok=False)
source = root / 'package/gpu/NezhaAdreno840.cpp'
current = source.read_text()
previous = subprocess.check_output(['git', '-C', str(root), 'show',
    '3b63d374abb096109fd9450d10a90b59bbf570b6:package/gpu/NezhaAdreno840.cpp'], text=True)

def suffix(text):
    start = text.index('    const int perf_registered=qcom_usb_diag_register(')
    end = '    return checkpoint(15,kIOReturnSuccess,"ready; Metal/rendering still require independent tests");'
    return text[start:text.index(end, start) + len(end)]

provider_source = root / 'package/gpu/NezhaGpuPerfUsb.h'
provider = next(line for line in provider_source.read_text().splitlines()
                if line.startswith('static const qud_diag_provider nezhaPerfProvider='))
support = r'''
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include "NezhaGpuPublicationMode.h"
extern "C" {
#include "QcomUsbDiagnostic.h"
}
using IOReturn = unsigned;
constexpr IOReturn kIOReturnSuccess=0, kIOReturnIOError=0xe00002ca, kIOReturnBadArgument=0xe00002c2;
static unsigned published=0, last_stage=0;
static NezhaGpuPublicationMode publicationMode;
void IOLog(const char *,...) {}
bool PE_parse_boot_argn(const char *,void *value,unsigned) {*static_cast<int *>(value)=1;return true;}
IOReturn checkpoint(unsigned stage,IOReturn value,const char *) {last_stage=stage;return value;}
IOReturn publishMetal() {++published;return 0;}
int nezhaPerfSnapshot(void *,char *,size_t,size_t *,unsigned *) {return QUD_OK;}
int nezhaPerfRequest(void *,const qud_diag_request *,char *,size_t,size_t *,unsigned *) {return QUD_OK;}
'''
main = r'''
int main(int argc,char **argv) {
    const bool duplicate=argc>1 && !std::strcmp(argv[1],"duplicate");
    if(duplicate && qcom_usb_diag_register(&nezhaPerfProvider)!=1)return 10;
    const IOReturn result=continuation();
    if(duplicate) {
        if(result!=kIOReturnIOError || published || last_stage!=13)return 22;
    } else if(result || published!=1 || last_stage!=15)return 21;
    std::printf("PASS %s: return=%x published=%u stage=%u\n",duplicate?"duplicate refusal":"real registration success",result,published,last_stage);
}
'''
commands=[]
def run(command, expected=0):
    result=subprocess.run(command, text=True, capture_output=True)
    commands.append(dict(command=command, returncode=result.returncode,
                         stdout=result.stdout, stderr=result.stderr))
    if result.returncode!=expected:
        raise RuntimeError(json.dumps(commands[-1], indent=2))
    return result.stdout

# Keep the production registry function, atomics, descriptor validation and
# duplicate handling. Unreferenced transport callbacks are dead stripped.
usb_source=args.usb/'kernel/QcomUsbDiagnostic.c'
obj=out/'actual-usb-registry.o'
run(['clang','-std=c11','-O1','-ffunction-sections','-fdata-sections',
     '-I'+str(args.usb/'include'),'-c',str(usb_source),'-o',str(obj)])
for name,text in [('previous',previous),('current',current)]:
    harness=out/(name+'.cpp')
    harness.write_text(support+'\n'+provider+'\nIOReturn continuation() {\nIOReturn status=0;\n'+suffix(text)+'\n}\n'+main)
    binary=out/name
    run(['clang++','-std=c++17','-O1','-ffunction-sections','-fdata-sections',
         '-I'+str(root/'package/gpu'),'-I'+str(args.usb/'include'),
         str(harness),str(obj),'-Wl,--gc-sections','-o',str(binary)])
    run([str(binary)],21 if name=='previous' else 0)
    if name=='current':run([str(binary),'duplicate'])
report=dict(passed=True,previous_success_path_reproduced_failure=True,
    actual_production_registry=True,actual_bringUp_suffix=True,
    new_success_reaches_Metal_and_stage15=True,duplicate_stops_at_stage13=True,
    hardware_verified=False,commands=commands,
    sources={str(p):hashlib.sha256(p.read_bytes()).hexdigest()
             for p in [source,provider_source,usb_source,root/'package/gpu/NezhaGpuPublicationMode.h']})
(out/'report.json').write_text(json.dumps(report,indent=2)+'\n')
print(json.dumps({k:v for k,v in report.items() if k not in ('commands','sources')},indent=2))
