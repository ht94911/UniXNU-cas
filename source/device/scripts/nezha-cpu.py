#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the nezha CPU frequency / thermal / battery / key-map extras: build/nezha-cpu/libNezhaCpu.a (N5).

[kernel] archives step after nezha-gpu.py; linked with CONFIG_XNU_EXTRA_LD_ARCHIVES (-force_load) and started
from nezha_input_start (package/input/NezhaInput.c) through nezha_cpu_start / nezha_battery_start.

Sources (kits/nezha/cpu = package/cpu), compiled with the bsd_init.c record (kernel C flags), like NezhaGpu.c:
  NezhaCpu.c      data-a-live wsl/pandora_cpu.c (SCMI perf to CPUCP, governor, tsens thermal; patches 0200-0213)
  NezhaBattery.c  data-a-live 0240 / wsl/pandora_gpi.c (GPI DMA I2C, bq27z561 fuel gauge), read only
  NezhaBatteryService.cpp  IOPMPowerSource (UniXNU-sheng ShengBattery.cpp shape), IOPlatformExpert C++ record,
                  static initializer staged late (nezha_macho_late.py) like NativeHidInput
Needs patches/xnu/nezha-cpu-idle.patch (nezha_cpu_idle_mach, nezha_cpu_recommend, nezha_idle_*).
"""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import importlib.util

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'kits/nezha/cpu'
OUT = ROOT / 'build/nezha-cpu'
OBJ = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
C_RECORD = OBJ / 'bsd/DEVELOPMENT/bsd_init.o.json'


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def require(value, why):
    if not value:
        raise SystemExit(why)


def compile_command(source, obj, extra):
    record = json.loads(C_RECORD.read_text().strip().rstrip(','))
    command, arguments, i = [], record['arguments'], 0
    while i < len(arguments):
        value = arguments[i]
        if value == record['file']:
            command.append(str(source))
        elif value == '-o':
            command += ['-o', str(obj)]
            i += 1
        elif value in ('-MF', '-MJ'):
            i += 1
        elif value == '-Xclang' and arguments[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W') and value not in ('-MD', '-MP'):
            command.append(value)
        i += 1
    command += ['-Wall', '-Wno-unused-parameter', '-Wno-unused-function', '-mgeneral-regs-only', *extra]
    return record['directory'], command


def cxx_object(src, obj):
    """C++ from the IOPlatformExpert record (scripts/nezha-input.py compile_command), then its late stage."""
    spec = importlib.util.spec_from_file_location('nezha_input', ROOT / 'scripts/nezha-input.py')
    nin = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(nin)
    sys.path.insert(0, str(ROOT / 'scripts'))
    import nezha_macho_late
    command = json.loads(nin.compile_command(src, obj, ['-I', str(SOURCE), '-I', str(ROOT / '.cache/xnu-work/osfmk'),
                                                         '-Wno-unused-function']).read_text())
    result = subprocess.run(command['arguments'], cwd=command['directory'], text=True, capture_output=True)
    obj.with_suffix('.log').write_text(result.stdout + result.stderr)
    if result.returncode:
        return f'== {src.name}\n{result.stdout}{result.stderr}', None
    late = obj.with_name(obj.stem + '.late.o')
    nezha_macho_late.stage(obj, late, f'__GLOBAL__sub_I_{src.name}')
    return None, late


def main():
    require(C_RECORD.is_file(), f'{C_RECORD} missing: the kernel bootstrap pass writes the compile records')
    OUT.mkdir(parents=True, exist_ok=True)
    report_path = OUT / 'build-report.json'
    previous = json.loads(report_path.read_text()).get('archive_content') if report_path.is_file() else None
    for stale in OUT.iterdir():
        if stale.is_file() and stale.name != report_path.name:
            stale.unlink()
    sources = sorted(SOURCE.glob('*.c')) + sorted(SOURCE.glob('*.cpp'))
    require(sources, f'no sources in {SOURCE}')
    objects, errors = [], []
    for src in sources:
        obj = OUT / (src.stem + '.o')
        if src.suffix == '.cpp':
            error, late = cxx_object(src, obj)
            if error:
                errors.append(error)
            else:
                objects.append(late)
            continue
        directory, command = compile_command(src, obj, ['-I', str(SOURCE), '-I', str(ROOT / 'kits/nezha/input')])
        result = subprocess.run(command, cwd=directory, text=True, capture_output=True)
        obj.with_suffix('.log').write_text(result.stdout + result.stderr)
        if result.returncode:
            errors.append(f'== {src.name}\n{result.stdout}{result.stderr}')
        elif 'warning' in result.stderr:
            print(f'== {src.name}\n{result.stderr}', file=sys.stderr)
        objects.append(obj)
    require(not errors, '\n'.join(errors))
    archive = OUT / 'libNezhaCpu.a'
    subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True, env=dict(os.environ, ZERO_AR_DATE='1'))
    require(b'__.SYMDEF' in archive.read_bytes()[:256], 'Archive needs a Mach-O table of contents (cctools ar)')
    content = hashlib.sha256(''.join(f'{p.name}:{sha(p)}\n' for p in objects).encode()).hexdigest()
    if content != previous:
        (OBJ / 'mach.development.bcm2837.unstripped.noctf').unlink(missing_ok=True)
    report = dict(port_of='data-a-live 91f1f246 wsl/pandora_cpu.c (0200-0213), 0240 wsl/pandora_gpi.c',
                  sources={p.name: sha(p) for p in sources},
                  archive=str(archive), archive_sha256=sha(archive), archive_content=content)
    report_path.write_text(json.dumps(report, indent=2) + '\n')
    print(f'PASS: nezha CPU/thermal/battery compiled; {archive}')


if __name__ == '__main__':
    main()
