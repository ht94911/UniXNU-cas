#!/usr/bin/env python3
"""Run real shared GPU implementation tests on software peers, never a phone.

The explicit host-test define substitutes only the ARM snapshot barrier; target
builds retain dsb sy. The IOKit/physical-memory doubles are the upstream fixture.
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import subprocess
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--common', type=Path, required=True)
    parser.add_argument('--kits', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--resource-dir', type=Path)
    parser.add_argument('--suite', choices=['generation', 'core'], default='core')
    parser.add_argument('--jobs', type=int, default=32)
    parser.add_argument('--tests', help='Comma-separated subset; completed unchanged tests need not repeat')
    args = parser.parse_args()
    kit, kits, out = args.common.resolve(), args.kits.resolve(), args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    includes = out / 'include'
    for name in ['IOKit/IOTypes.h', 'IOKit/IOReturn.h', 'IOKit/IOLib.h',
                 'IOKit/IOBufferMemoryDescriptor.h', 'kern/task.h']:
        path = includes / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('#include "XnuMemoryFixture.h"\n')
    (includes / 'sys').mkdir(exist_ok=True)
    (includes / 'sys/resource_private.h').write_text(
        '#define PRIO_DARWIN_GPU_BACKGROUND 3\n#define PRIO_DARWIN_GPU_UTILITY 4\n')
    # Clang18 warns for zero-filled skipped fields in C++ designated aggregates;
    # their values are defined by the language, and this differs from Apple26.
    flags = ['-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-missing-field-initializers',
             '-fsanitize=address,undefined', '-DNATIVE_ADRENO_HOST_TEST=1']
    if args.resource_dir:
        flags += ['-resource-dir', str(args.resource_dir.resolve())]
        builtin = subprocess.check_output([os.environ.get('CC', 'clang'), '-print-resource-dir'], text=True).strip()
        flags += ['-isystem', str(Path(builtin) / 'include')]
    inc = [arg for path in [includes, kit / 'tests', kit, kits / 'ArmSmmu4K', kits / 'AdrenoPM4']
           for arg in ['-I', str(path)]]
    commands, c_objects = [], []
    for name in ['ArmSmmu4KContext', 'ArmSmmu4KProgram', 'ArmSmmu4KLive', 'ArmSmmu4KStreams', 'AdrenoPM4']:
        directory = 'AdrenoPM4' if name == 'AdrenoPM4' else 'ArmSmmu4K'
        obj = out / (name + '.o')
        cmd = [os.environ.get('CC', 'clang'), '-std=c11', *flags, '-c',
               str(kits / directory / (name + '.c')), '-o', str(obj)]
        commands.append(cmd)
        subprocess.run(cmd, check=True, timeout=90)
        c_objects.append(str(obj))
    ring = ['NativeAdrenoRing', 'NativeAdrenoPreempt']
    memory = ['NativeAdrenoMemory', 'tests/HostKernelHooks']
    vm = [*memory, 'NativeAdrenoSmmuMemory', 'NativeAdrenoVm']
    submit = [*vm, *ring, 'NativeAdrenoSubmit']
    user = [*submit, 'NativeAdrenoUserClient', 'NativeAdrenoTimer']
    tests = [
        ('ring', ring), ('cpinit', [*ring, 'NativeAdrenoCpInit']),
        ('irq', ['NativeAdrenoIrq']), ('timer', ['NativeAdrenoTimer']),
    ]
    if args.suite == 'core':
        tests += [
            ('preempt', ['NativeAdrenoPreempt']), ('memory', memory),
            ('system_memory', memory), ('smmu_memory', [*memory, 'NativeAdrenoSmmuMemory']),
            ('vm', vm), ('vm_alias', []), ('submit', submit), ('userclient', user),
            ('client', [*user, 'NativeAdrenoClient']),
            ('gpu', [*ring, 'NativeAdrenoCpInit', 'NativeAdrenoIrq', 'NativeAdrenoTimer', 'NativeAdrenoGpu']),
            ('gpucontext_plan', [*vm, 'NativeAdrenoSmmuContext', 'NativeAdrenoGpuContext']),
        ]
    if args.tests:
        wanted = set(args.tests.split(','))
        require_names = {name for name, _ in tests}
        if wanted - require_names:
            raise ValueError('unknown tests: ' + str(wanted - require_names))
        tests = [spec for spec in tests if spec[0] in wanted]
    def execute(spec):
        name, sources = spec
        binary = out / ('test-' + name)
        cmd = [os.environ.get('CXX', 'clang++'), '-std=c++23', *flags, *inc,
               *[str(kit / (source + '.cpp')) for source in sources],
               str(kit / 'tests' / ('test_' + name + '.cpp')), *c_objects, '-o', str(binary)]
        start = time.monotonic()
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
        (out / (name + '-compile.log')).write_text(result.stdout + result.stderr)
        record = {'name': name, 'command': cmd, 'compile_exit': result.returncode}
        if not result.returncode:
            env = dict(os.environ)
            # These upstream negative fixtures intentionally lose their local
            # handle to poisoned, still-DMA-owned objects. Their release
            # counters/assertions test retention. Keep ASan/UBSan checks, and
            # do not present these four cases as a LeakSanitizer qualification.
            # The original Linux leak reports remain in core-003.
            quarantined = name in {'vm', 'submit', 'userclient', 'client'}
            env['ASAN_OPTIONS'] = 'detect_leaks=0' if quarantined else 'detect_leaks=1'
            record['leak_sanitizer'] = 'excluded: intentional fault-retention fixture; no leak-free claim' if quarantined else 'enabled'
            result = subprocess.run([str(binary)], env=env, capture_output=True, text=True, timeout=90)
            (out / (name + '.log')).write_text(result.stdout + result.stderr)
            record.update(run_exit=result.returncode, output=result.stdout,
                          binary_sha256=hashlib.sha256(binary.read_bytes()).hexdigest())
        record['seconds'] = round(time.monotonic() - start, 3)
        if result.returncode:
            record['error'] = result.stderr[-5000:]
        print(name, 'PASS' if not result.returncode else 'FAIL', flush=True)
        return record
    files = set(kit.glob('Native*')) | set((kit / 'tests').glob('*'))
    files |= set((kits / 'ArmSmmu4K').glob('*')) | set((kits / 'AdrenoPM4').glob('*'))
    report = {'scope': 'host software peers; no real GMU, HFI, DMA or GPU rendering',
              'sources': {str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(files) if p.is_file()},
              'c_commands': commands, 'tests': [], 'pid': os.getpid(), 'state': 'running'}
    report_path = out / 'report.json'
    report_path.write_text(json.dumps(report, indent=2) + '\n')
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, min(args.jobs, len(tests)))) as pool:
        for future in concurrent.futures.as_completed([pool.submit(execute, spec) for spec in tests]):
            report['tests'].append(future.result())
            report_path.write_text(json.dumps(report, indent=2) + '\n')
    failed = [r['name'] for r in report['tests'] if r.get('run_exit', 1) != 0]
    report.update(state='completed', passed=not failed, failed=failed)
    report_path.write_text(json.dumps(report, indent=2) + '\n')
    raise SystemExit(1 if failed else 0)


if __name__ == '__main__':
    main()
