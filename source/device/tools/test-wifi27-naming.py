#!/usr/bin/env python3
"""Exercise production naming validation with explicit host OSObject/registry mocks."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

PREFIX = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
#include <map>
#include <vector>
#include <cstdio>
typedef int IOReturn;
enum {kIOReturnSuccess, kIOReturnBadArgument, kIOReturnUnsupported, kIOReturnNotReady, kIOReturnNoSpace, kIOReturnNoDevice};
struct OSObject {virtual ~OSObject()=default;};
struct OSNumber: OSObject {uint64_t value; explicit OSNumber(uint64_t n):value(n){} uint64_t unsigned64BitValue(){return value;}};
struct OSString: OSObject {std::string value;explicit OSString(const char *s):value(s){}size_t getLength(){return value.size();}const char *getCStringNoCopy(){return value.c_str();}};
struct OSData: OSObject {std::vector<unsigned char> value;OSData(uint64_t n,size_t bytes):value(bytes){assert(bytes<=8);memcpy(value.data(),&n,bytes);}size_t getLength(){return value.size();}const void *getBytesNoCopy(){return value.data();}};
struct OSDictionary: OSObject {std::map<std::string,OSObject *> values;unsigned getCount(){return values.size();}OSObject *getObject(const char *s){auto it=values.find(s);return it==values.end()?nullptr:it->second;}};
struct IORegistryEntry: OSObject {static IORegistryEntry *fromPath(const char *);};
struct IO80211Interface: IORegistryEntry {uint64_t getRegistryEntryID(){return 42;}};
static IO80211Interface actual;
static IO80211Interface *published_interface=&actual;
static unsigned published=1;
static int missing;
static int peach_net_verify_attached(){return missing;}
IORegistryEntry *IORegistryEntry::fromPath(const char *p){return !strcmp(p,"/test-en0")?&actual:nullptr;}
#define OSDynamicCast(T,p) dynamic_cast<T *>(p)
#define OSSafeReleaseNULL(p) ((p)=nullptr)
'''
TEST = r'''
int main(){
 OSNumber zero(0),one(1),all(2),unknown(99),wide(1ull<<32);
 OSData id(42,8),wrong(43,8),shortid(42,7);OSString path("/test-en0"),badpath("/other");
 OSDictionary d;d.values={{"IONetworkStackUserCommand",&zero},{"IOInterfaceUnit",&zero},{"IORegistryEntryID",&id}};
 assert(register_owned_interface(&d)==kIOReturnSuccess);
 d.values["IONetworkStackUserCommand"]=&one;assert(register_owned_interface(&d)==kIOReturnSuccess);
 d.values.erase("IONetworkStackUserCommand");assert(register_owned_interface(&d)==kIOReturnSuccess);
 d.values["IOInterfaceUnit"]=&wide;assert(register_owned_interface(&d)==kIOReturnNoSpace);
 d.values["IOInterfaceUnit"]=&one;assert(register_owned_interface(&d)==kIOReturnNoSpace);
 d.values["IOInterfaceUnit"]=&zero;d.values["IORegistryEntryID"]=&wrong;assert(register_owned_interface(&d)==kIOReturnNoDevice);
 d.values["IORegistryEntryID"]=&shortid;assert(register_owned_interface(&d)==kIOReturnBadArgument);
 d.values["IORegistryEntryID"]=&id;d.values["IOPathMatch"]=&badpath;assert(register_owned_interface(&d)==kIOReturnNoDevice);
 d.values["IOPathMatch"]=&path;assert(register_owned_interface(&d)==kIOReturnSuccess);
 d.values.erase("IORegistryEntryID");assert(register_owned_interface(&d)==kIOReturnSuccess);
 d.values.erase("IOPathMatch");assert(register_owned_interface(&d)==kIOReturnBadArgument);
 d.values["IORegistryEntryID"]=&id;d.values["UnknownCommand"]=&zero;assert(register_owned_interface(&d)==kIOReturnUnsupported);
 d.values.erase("UnknownCommand");d.values["IONetworkStackUserCommand"]=&unknown;assert(register_owned_interface(&d)==kIOReturnUnsupported);
 d.values["IONetworkStackUserCommand"]=&path;assert(register_owned_interface(&d)==kIOReturnBadArgument);
 d.values={{"IONetworkStackUserCommand",&all}};assert(register_owned_interface(&d)==kIOReturnSuccess);
 missing=1;assert(register_owned_interface(&d)==kIOReturnNotReady);missing=0;
 published=0;assert(register_owned_interface(&d)==kIOReturnNotReady);published=1;
 assert(register_owned_interface(nullptr)==kIOReturnBadArgument);
 puts("PASS production naming validation: only actual owned en0 ID/path/unit acknowledged, 64-bit unit bounds, unknown/type/size/foreign/absent requests rejected");
}
'''


def main():
    p = argparse.ArgumentParser(description=__doc__); p.add_argument('--out', type=Path, required=True)
    args = p.parse_args(); root = Path(__file__).resolve().parents[1]
    source = root / 'package/NezhaWcn7860/PeachWLAN.cpp'
    body = source.read_text().split('static IOReturn register_owned_interface(OSObject *properties)', 1)[1].split('static int class_exists', 1)[0]
    out = args.out.resolve(); out.mkdir(parents=True, exist_ok=False)
    (out / 'naming.cpp').write_text(PREFIX + 'static IOReturn register_owned_interface(OSObject *properties)' + body + TEST)
    command = ['g++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
        '-fsanitize=address,undefined', '-fno-omit-frame-pointer', str(out / 'naming.cpp'), '-o', str(out / 'naming')]
    build = subprocess.run(command, capture_output=True, text=True)
    (out / 'build.log').write_text(build.stdout + build.stderr)
    run = subprocess.run([str(out / 'naming')], capture_output=True, text=True) if not build.returncode else None
    if run: (out / 'run.log').write_text(run.stdout + run.stderr)
    passed = build.returncode == 0 and run.returncode == 0
    (out / 'report.json').write_text(json.dumps({'passed': passed, 'command': command,
        'source_sha256': hashlib.sha256(source.read_bytes()).hexdigest(), 'validation_function_verbatim': True,
        'OSObject_registry_BSD_dependencies_mocked': True, 'real_IOKit_lifecycle_test': False,
        'phone_operations': False, 'build_exit': build.returncode, 'run_exit': run.returncode if run else None}, indent=2) + '\n')
    print(build.stderr if build.returncode else run.stdout + run.stderr)
    raise SystemExit(0 if passed else 1)


if __name__ == '__main__': main()
