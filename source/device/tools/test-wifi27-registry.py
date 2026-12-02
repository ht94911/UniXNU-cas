#!/usr/bin/env python3
"""Exercise the actual read-only registry snapshot with explicit IOService mocks."""
from pathlib import Path
import argparse
import hashlib
import json
import subprocess

PREFIX = r'''
#include <cassert>
#include <cstring>
#include <thread>
#include <cstdio>
#include "NezhaWifiRegistry.h"
struct IORegistryEntry { virtual ~IORegistryEntry()=default; static IORegistryEntry *getRegistryRoot(); };
struct IOService:IORegistryEntry { static IOService *getServiceRoot(); unsigned busy=0,reads=0; unsigned getBusyState(){reads++;return busy;} };
static IORegistryEntry *root_entry;
static IOService *service_root;
IORegistryEntry *IORegistryEntry::getRegistryRoot(){return root_entry;}
IOService *IOService::getServiceRoot(){return service_root;}
#define OSDynamicCast(T,p) dynamic_cast<T *>(p)
static unsigned published;
static IOService *published_stack,*published_controller,*published_interface;
'''
TEST = r'''
int main(){
 IOService root,stack,controller,interface;root.busy=5;stack.busy=3;controller.busy=2;interface.busy=1;
 IORegistryEntry registry_root;root_entry=&registry_root;service_root=&root;
 NezhaWifiRegistryState state;memset(&state,0xaa,sizeof state);
 peach_wlan_registry_state(&state);
 assert(state.version==1&&state.valid==1&&state.root_busy==5&&state.stack_busy==0&&state.controller_busy==0&&state.interface_busy==0);
 assert(root.reads==1&&stack.reads==0&&controller.reads==0&&interface.reads==0);
 peach_wlan_registry_state(nullptr);assert(root.reads==1);
 std::thread reader([&]{while(!__atomic_load_n(&published,__ATOMIC_ACQUIRE))std::this_thread::yield();peach_wlan_registry_state(&state);});
 published_stack=&stack;published_controller=&controller;published_interface=&interface;
 __atomic_store_n(&published,1,__ATOMIC_RELEASE);reader.join();
 assert(state.valid==15&&state.root_busy==5&&state.stack_busy==3&&state.controller_busy==2&&state.interface_busy==1);
 assert(root.reads==2&&stack.reads==1&&controller.reads==1&&interface.reads==1);
 service_root=nullptr;peach_wlan_registry_state(&state);
 assert(state.valid==14&&state.root_busy==0&&state.stack_busy==3);
 root_entry=nullptr;__atomic_store_n(&published,0,__ATOMIC_RELEASE);
 published_stack=published_controller=published_interface=nullptr;
 peach_wlan_registry_state(&state);assert(state.valid==0&&state.version==1);
 assert(stack.reads==2&&controller.reads==2&&interface.reads==2);
 puts("PASS production registry sampler: distinct global/service roots match XNU, absent service root, no unpublished pointer access, release/acquire publication, four read-only busy counts, no traversal or wait");
}
'''

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--source', type=Path, help='Optional old production source for the regression control')
    a = p.parse_args()
    root = Path(__file__).resolve().parents[1]
    source = root/'package/NezhaWcn7860/PeachWLAN.cpp'
    header = source.parent/'NezhaWifiRegistry.h'
    actual_source = a.source or source
    body = actual_source.read_text()
    start = body.index('extern "C" void peach_wlan_registry_state(')
    opening = body.index('{', start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (body[end] == '{') - (body[end] == '}')
        end += 1
    function = body[start:end]
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    (out/'registry.cpp').write_text(PREFIX+function+TEST)
    command = ['g++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
               '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-pthread',
               '-I', str(source.parent), str(out/'registry.cpp'), '-o', str(out/'registry')]
    build = subprocess.run(command, capture_output=True, text=True)
    (out/'build.log').write_text(build.stdout+build.stderr)
    run = subprocess.run([str(out/'registry')], capture_output=True, text=True) if not build.returncode else None
    if run:
        (out/'test.log').write_text(run.stdout+run.stderr)
    passed = build.returncode == 0 and run.returncode == 0
    report = dict(passed=passed, command=command,
                  sources={str(f):hashlib.sha256(f.read_bytes()).hexdigest() for f in (actual_source, header)},
                  production_source=str(actual_source),
                  production_function_sha256=hashlib.sha256(function.encode()).hexdigest(),
                  actual_function_executed=True, IOService_dependencies_mocked=True,
                  hardware_verified=False, phone_operations=False,
                  build_exit=build.returncode, run_exit=run.returncode if run else None)
    (out/'report.json').write_text(json.dumps(report, indent=2)+'\n')
    print(build.stderr if build.returncode else run.stdout+run.stderr)
    raise SystemExit(0 if passed else 1)

if __name__ == '__main__':
    main()
