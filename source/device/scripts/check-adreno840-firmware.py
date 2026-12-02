#!/usr/bin/env python3
"""Host checks of the actual firmware parser and local native finalizer."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def native_fixture(slot_bytes=262144, delta=0, subtype=2):
    """Explicit synthetic Mach-O; used only to test section ownership/bounds."""
    base, data_at, sym_at = 0xfffffff007004000, 4096, 0x42000
    strings = b'\0_nezha_gpu_fwpack\0_nezha_gpu_fwpack_size\0'
    segment = struct.pack('<II16sQQQQIIII', 0x19, 232, b'__DATA_CONST', base, sym_at,
                          0, sym_at, 3, 1, 2, 0)
    for name, address, size, offset, align in (
            (b'__nezgfw', base + data_at + delta, slot_bytes, data_at + delta, 12),
            (b'__const', base + 0x41000, 8, 0x41000, 3)):
        segment += struct.pack('<16s16sQQ8I', name, b'__DATA_CONST', address, size,
                               offset, align, 0, 0, 0, 0, 0, 0)
    symbols = struct.pack('<6I', 2, 24, sym_at, 2, sym_at + 32, len(strings))
    header = struct.pack('<8I', 0xfeedfacf, 0x100000c, subtype, 2, 2,
                         len(segment) + len(symbols), 0, 0)
    data = bytearray(sym_at + 32 + len(strings))
    data[:len(header + segment + symbols)] = header + segment + symbols
    struct.pack_into('<Q', data, 0x41000, 262144)
    struct.pack_into('<IBBHQ', data, sym_at, 1, 0x0f, 1, 0, base + data_at + delta)
    struct.pack_into('<IBBHQ', data, sym_at + 16, 1 + len(b'_nezha_gpu_fwpack\0'),
                     0x0f, 2, 0, base + 0x41000)
    data[sym_at + 32:] = strings
    return bytes(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--firmware-dir', type=Path, required=True)
    parser.add_argument('--common', type=Path, required=True)
    parser.add_argument('--prelink-tools', type=Path, required=True)
    parser.add_argument('--resource-dir', type=Path)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    spec = importlib.util.spec_from_file_location('finalizer', ROOT / 'scripts/finalize-adreno840-firmware.py')
    finalizer = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(finalizer)
    sys.path.insert(0, str(args.prelink_tools.resolve()))
    from kc_image import Image
    pack, resource = finalizer.make_pack(args.firmware_dir)
    resource_path = out / 'private-firmware.pack'
    with resource_path.open('xb') as stream:
        stream.write(pack)
    resource_path.chmod(0o600)
    raw = native_fixture()
    result, section = finalizer.finalize_native(raw, finalizer.sha(raw), pack, Image)
    assert result[4096:4096 + len(pack)] == pack
    assert len(result) == len(raw) and result[:4096] == raw[:4096] and result[4096 + len(pack):] == raw[4096 + len(pack):]
    cases = [
        (raw, '0' * 64, pack),
        (raw, finalizer.sha(raw), pack[:-1]),
        (result, finalizer.sha(result), pack),
    ]
    for bad in (b'not a kernel', native_fixture(slot_bytes=258048),
                native_fixture(delta=4), native_fixture(subtype=0)):
        cases.append((bad, finalizer.sha(bad), pack))
    for case in cases:
        try:
            finalizer.finalize_native(*case, Image)
        except ValueError:
            pass
        else:
            raise AssertionError('unsafe native input was accepted')
    with tempfile.TemporaryDirectory(dir=out, prefix='bad-firmware-') as temp:
        p = Path(temp) / finalizer.FILES[0][0]
        p.write_bytes(b'wrong firmware')
        try:
            finalizer.make_pack(temp)
        except ValueError:
            pass
        else:
            raise AssertionError('unqualified firmware bytes accepted')
    compiler = os.environ.get('CXX', 'clang++')
    flags = ['-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined']
    if args.resource_dir:
        builtin = subprocess.check_output([compiler, '-print-resource-dir'], text=True).strip()
        flags += ['-resource-dir', str(args.resource_dir.resolve()), '-isystem', str(Path(builtin) / 'include')]
    board, common = ROOT / 'package/gpu', args.common.resolve()
    command = [compiler, *flags, '-I', str(board), '-I', str(common),
               str(board / 'tests/test_firmware.cpp'), str(board / 'NezhaGpuFirmware.cpp'),
               str(common / 'NativeAdrenoSha256.cpp'), '-o', str(out / 'test-firmware')]
    compiled = subprocess.run(command, capture_output=True, text=True, timeout=90)
    (out / 'compile.log').write_text(compiled.stdout + compiled.stderr)
    report = dict(scope='host only, actual parser plus synthetic native section tests; no hardware',
                  resource=resource, synthetic_section=section, compile_command=command,
                  compile_exit=compiled.returncode, finalizer_negative_cases=len(cases) + 1,
                  sanitizer='ASan/UBSan and leak checking enabled')
    if compiled.returncode == 0:
        run = subprocess.run([out / 'test-firmware', resource_path], capture_output=True, text=True,
                             env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1'), timeout=90)
        (out / 'run.log').write_text(run.stdout + run.stderr)
        report.update(run_exit=run.returncode, output=run.stdout)
    else:
        report['error'] = compiled.stderr[-4000:]
    report['passed'] = report.get('run_exit', 1) == 0
    (out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps({k: v for k, v in report.items() if k not in ('resource', 'compile_command')}, indent=2))
    raise SystemExit(0 if report['passed'] else 1)


if __name__ == '__main__':
    main()
