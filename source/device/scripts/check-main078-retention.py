#!/usr/bin/env python3
"""Verify the selective GPU delta against the exact accepted078 source/args.

This is a local source check, not hardware or desktop acceptance. Main and GPU
inputs are read-only; only an explicitly chosen JSON report is written.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tomllib

BASE = 'c2ea8ea2de281fd806d520621b5ac5c4881d08b5'
GPU = 'f6234cc67d78f7880d1a5d16f9588063b809db72'
ALLOWED = {'board.toml', 'configs/nezha_ios27_defconfig', 'feeds.toml',
           'package/BootWatchdogPolicy.c', 'patches/xnu-12377/series',
           'porting.toml', 'scripts/build-gop-legacy-display-27.py',
           'package/gpu/NezhaGpu.c', 'package/gpu/NezhaScm.c',
           'package/SourceStorage.cpp','package/LegacyDisplayProbe.cpp',
           'package/boot-progress/BootProgress.c', 'package/BootUiTraceProbe.c'}


def git(repo, *args):
    return subprocess.check_output(['git', '-C', str(repo), *args])


def words(line):
    result = {}
    for word in line.split():
        key, _, value = word.partition('=')
        if key in result:
            raise ValueError('duplicate boot key: ' + key)
        result[key] = value or '1'
    return result


def builtin(source):
    matches = re.findall(r'char PE_builtin_boot_args\[\]\s*=\s*("[^"\n]*");', source)
    assert len(matches) == 1
    return words(json.loads(matches[0]))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--main-device', type=Path, required=True)
    ap.add_argument('--gpu-device', type=Path, required=True)
    ap.add_argument('--main-candidate', type=Path, required=True)
    ap.add_argument('--out', type=Path, required=True)
    args = ap.parse_args()
    target = Path(__file__).resolve().parents[1]
    assert git(args.main_device, 'rev-parse', 'HEAD').decode().strip() == BASE
    assert git(args.gpu_device, 'rev-parse', 'HEAD').decode().strip() == GPU
    assert not git(args.main_device, 'status', '--porcelain')
    # Only the reviewed upstream waiting-stack guard may differ in this078 file.
    sampler_name = 'package/BootUiTraceProbe.c'
    old_sampler = git(args.main_device, 'show', BASE+':'+sampler_name).decode()
    new_sampler = (target/sampler_name).read_text()
    sampler_pattern = r'^static void bt_kernel_stack\([^\n]+\) \{\n.*?^\}'
    old_function = re.search(sampler_pattern, old_sampler, re.M | re.S)[0]
    new_function = re.search(sampler_pattern, new_sampler, re.M | re.S)[0]
    assert hashlib.sha256(new_function.encode()).hexdigest() == '9fc94e0b562b089b09fa1ab3ff6312385894965e4a4fc24f7c9f7c7ee89de1ab'
    normalized = new_sampler.replace(new_function, old_function)
    normalized = normalized.replace('// All callers hold sched_lock. Switch-out can detach the stack before it takes\n// that lock and clears TH_RUN, even after the thread has set TH_WAIT.',
        '// Where a blocked thread sits in the kernel: the link register and frame chain its context switch saved (the thread is not running while\n// it is blocked; for a running one the chain is merely stale, and every step stays inside its kernel stack).')
    assert normalized == old_sampler, 'non-sampler078 change'
    diagnostic_only = ('package/SourceStorage.cpp','package/LegacyDisplayProbe.cpp',
                       'package/boot-progress/BootProgress.c')
    for name in diagnostic_only:
        source = (target / name).read_text()
        stripped, count = re.subn(r'(?m)^[ \t]*// NEZHA_GPU_STARTUP_DIAG_BEGIN\n[\s\S]*?^[ \t]*// NEZHA_GPU_STARTUP_DIAG_END\n', '', source)
        assert count and stripped == git(args.main_device, 'show', BASE + ':' + name).decode(), ('non-diagnostic078 change', name)
    base_files = git(args.main_device, 'ls-tree', '-r', '-z', BASE).split(b'\0')
    preserved = []
    for row in filter(None, base_files):
        meta, raw_name = row.split(b'\t', 1)
        mode, kind, digest = meta.split()
        name = raw_name.decode()
        if name in ALLOWED:
            continue
        assert kind == b'blob', ('unexpected source gitlink', name)
        actual = git(target, 'hash-object', '--', str(target / name)).strip()
        assert actual == digest, ('unexpected main078 source change', name)
        preserved.append(name)
    base = tomllib.loads(git(args.main_device, 'show', BASE + ':board.toml').decode())
    board = tomllib.loads((target / 'board.toml').read_text())
    assert board['components']['include'] == base['components']['include'] + ['Adreno840']
    assert board['kernel']['archives'] == base['kernel']['archives'] + ['component:Adreno840']
    assert board['kernel']['prelink']['roots'] == base['kernel']['prelink']['roots'] + ['com.apple.iokit.IOGPUFamily']
    source_config = git(args.main_device, 'show', BASE + ':configs/nezha_ios27_defconfig').decode()
    target_config = (target / 'configs/nezha_ios27_defconfig').read_text()
    assert target_config.replace(' -Wl,-force_load,{tree}/build/adreno840/libAdreno840.a', '') == source_config
    candidate = json.loads(args.main_candidate.read_text())
    assert candidate['payload_sha256'] == '08c40caf44a641b9ba327e404003c0886afd967c5d1ecd2778e5e098bbbd40e1'
    old_builtin = builtin(git(args.main_device, 'show', BASE + ':package/BootWatchdogPolicy.c').decode())
    new_builtin = builtin((target / 'package/BootWatchdogPolicy.c').read_text())
    before = old_builtin | words(candidate['kernel_args'])
    explicit = ' '.join(board['payload']['kernel_args'])
    effective = new_builtin | words(explicit)
    gpu_args = {'nezha-gpu': '1', 'nezha-gpu-metal': '2', 'sheng-gpu-trace': '1', 'sheng-gpu-addon': '1'}
    assert effective == before | gpu_args, 'main078 effective boot policy changed'
    assert len(explicit.encode('ascii')) <= 1000
    old_feeds = {x['name']: x for x in tomllib.loads(git(args.main_device, 'show', BASE + ':feeds.toml').decode())['source']}
    feeds = {x['name']: x for x in tomllib.loads((target / 'feeds.toml').read_text())['source']}
    for name, value in old_feeds.items():
        if name == 'GopFramebuffer':
            value = dict(value, commit='589e02907fb0431c7ce246a3fd8a0ada1afdfeb4')
        if name == 'QcomXnuUsbDebug':
            usb = target.parent / 'usb-integration'
            actual_changes = git(usb, 'diff', '--name-only', value['commit'], 'a173dedceb3e6cbaa98ea259afaea7d142869dac').decode().splitlines()
            assert actual_changes == ['patches/darwin25-xnu12377-unixnu/consumer.json']
            old_consumer = json.loads(git(usb, 'show', value['commit'] + ':patches/darwin25-xnu12377-unixnu/consumer.json'))
            new_consumer = json.loads(git(usb, 'show', 'a173dedceb3e6cbaa98ea259afaea7d142869dac:patches/darwin25-xnu12377-unixnu/consumer.json'))
            for section in ('source_sha256', 'patched_sha256'):
                differences = {key for key in old_consumer[section] if old_consumer[section][key] != new_consumer[section][key]}
                assert differences == {'bsd/kern/bsd_init.c'}
            assert hashlib.sha256((target / 'patches/xnu-12377/zzzzzz-nezha-adreno840-start.patch').read_bytes()).hexdigest() == 'd32bb0d5e678e5773786dcce90467e0258d844550b418b438e1548fb32392f79'
            value = dict(value, commit='a173dedceb3e6cbaa98ea259afaea7d142869dac')
        assert feeds[name] == value, ('main component pin changed', name)
    for name in ('package/gpu/NezhaGpu.c', 'package/gpu/NezhaScm.c', 'package/gpu/NezhaAdreno840.cpp'):
        current = (target / name).read_bytes()
        if name.endswith('NezhaAdreno840.cpp'):
            current, blocks = re.subn(rb'(?m)^[ \t]*// NEZHA_GPU_DIAGNOSTIC_PUBLICATION_BEGIN\n[\s\S]*?^[ \t]*// NEZHA_GPU_DIAGNOSTIC_PUBLICATION_END\n', b'', current)
            assert blocks == 5, 'only the five reviewed diagnostic-publication additions may differ'
            current = current.replace(b'if((status=checkpoint(6,ring.useChip(&NativeAdrenoChipA8xx),"select validated A8xx ring profile")))return status;',
                                      b'if((status=ring.useChip(&NativeAdrenoChipA8xx)))return status;')
        assert current == git(args.gpu_device, 'show', GPU + ':' + name)
    report = dict(passed=True, main_source=BASE, gpu_source=GPU,
                  main_existing_files_preserved=len(preserved),
                  preserved_files=preserved, allowed_existing_changes=sorted(ALLOWED),
                  effective_arguments_preserved=True, command_line_bytes=len(explicit),
                  explicit_GPU_argument_changes=gpu_args, GPU_mode='diagnostic plugin;CPU presentation kept',
                  Data_UUID_preserved=True, main_inputs_read_only=True,
                  stable_stack_guard_upstream='c498750f98cea8893546f84ef0dfee6e3ed38a0e',
                  stable_stack_guard_source_SHA256=hashlib.sha256(new_sampler.encode()).hexdigest(),
                  USB_runtime_and_OS_patch_bytes_preserved=True,
                  phone_operations=False, hardware_verified=False)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps({k: v for k, v in report.items() if k != 'preserved_files'}, indent=2))


if __name__ == '__main__':
    main()
