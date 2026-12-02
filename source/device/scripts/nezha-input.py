#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the nezha touch/keys driver and its HID device: build/nezha-input/libNezhaInput.a (N4).

Same recipe as cas scripts/build-cas-touch.py (port of UniXNU-umi build_umi_touch.py), as a [kernel] archives step
after nezha-reference-kernels.py:
  * NativeHidInput.cpp (umi, nezha producer) is qualified by UniXNU scripts/build-sheng-hid-input.py rewritten for this
    tree (IOHIDFamily instruction hash, 207-slot vtable, constructor/handleReport ABI) against the prelinked reference
    build/xnu-prelink/native-owner-ufs-rootauth3-candidate.macho, compiled from the IOPlatformExpert compile record, and
    its metaclass registration staged late (nezha_macho_late.py);
  * HidInputProbe.cpp (umi) from the same record;
  * NezhaInput.c (data-a-live pandora_touch.c + fuxi_keys.c port) from the bsd_init.c compile record.
Linked with CONFIG_XNU_EXTRA_LD_ARCHIVES="-Wl,-force_load,{tree}/build/nezha-input/libNezhaInput.a"; started by
patches/xnu/nezha-input-probe.patch.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'kits/nezha/input'
OUT = ROOT / 'build/nezha-input'
OBJ = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
RECORD = OBJ / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
C_RECORD = OBJ / 'bsd/DEVELOPMENT/bsd_init.o.json'
REFERENCE = ROOT / 'build/xnu-prelink/native-owner-ufs-rootauth3-candidate.macho'
UPSTREAM = ROOT / 'scripts/build-sheng-hid-input.py'
HID = 'com.apple.iokit.IOHIDFamily'
ORIGINAL_SHA = 'f18b4df865405f2a287b84977d7aca745e056d656d9fc9df1662970ce2969de7'
HID_TEXT_SHA = '7e4c5104814f2e773d5be13d092dec53ee44ba5a61a81264b229780406e86b72'
INITIALIZER = '__GLOBAL__sub_I_NativeHidInput.cpp'
# NezhaLog.o (N5): log file, panic/reboot reset (package/input/NezhaLog.c, started from nezha_input_start).
OBJECTS = ('NativeHidInput.late.o', 'hid-original-bindings.o', 'NezhaInput.o', 'HidInputProbe.o', 'NezhaLog.o')


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def require(value, why):
    if not value:
        raise SystemExit(why)


def compile_command(source, obj, extra, record_path=None):
    """umi's compile_from: the IOPlatformExpert compile record with this source and umi's warnings.

    The UniXNU Linux clang also reports XNU's final OSSymbol (-Wunnecessary-virtual-specifier, as
    upstream build-arm-driver.py) and umi's one-line style (-Wmisleading-indentation); Apple clang did not.
    """
    record = json.loads((record_path or RECORD).read_text().strip().rstrip(','))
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
    if record_path:   # C driver: the kernel C flags, warnings reported but not fatal
        command += ['-Wall', '-Wno-unused-parameter', '-mgeneral-regs-only', *extra]
    else:
        command += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-c99-designator',
                    '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier',
                    '-Wno-misleading-indentation', '-mgeneral-regs-only', *extra]
    path = obj.with_suffix('.command.json')
    path.write_text(json.dumps(dict(directory=record['directory'], arguments=command), indent=2) + '\n')
    return path


def compile_object(source, obj, extra, record_path=None):
    spec = json.loads(compile_command(source, obj, extra, record_path).read_text())
    result = subprocess.run(spec['arguments'], cwd=spec['directory'], text=True, capture_output=True)
    obj.with_suffix('.log').write_text(result.stdout + result.stderr)
    require(not result.returncode, result.stdout + result.stderr)


def reference(explicit):
    path = Path(explicit or os.environ.get('NEZHA_HID_REFERENCE') or REFERENCE)
    require(path.is_file() and path.with_suffix('.json').is_file(),
            f'{path}: prelinked reference kernel and its .json plan missing; nezha-reference-kernels.py provides it '
            'from an earlier "unixnu build kernel" output, or pass --reference / NEZHA_HID_REFERENCE')
    return path


def audit(candidate):
    """The upstream sheng HID audit, rewritten as umi did: this reference, this source, this toolchain."""
    plan = json.loads(candidate.with_suffix('.json').read_text())
    require(plan['original_sha256'] == ORIGINAL_SHA, f'{candidate} prelinks another kernelcache')
    require(plan['original_executable_sha256'].get(HID) == HID_TEXT_SHA, f'{candidate} carries another IOHIDFamily')
    # Exact IOHIDFamily image bounds for the edge-dispatch guard in NativeHidInput.cpp.
    bounds = {}
    for segment, label in (('__TEXT_EXEC', 'TEXT'), ('__DATA_CONST', 'CONST')):
        extent = next(e for e in plan['extents'] if e['module'] == HID and e['segment'] == segment)
        bounds[label] = (extent['va'], extent['va'] + extent['size'])
    (OUT / 'UmiHidEdgeABI.h').write_text('// Exact IOHIDFamily image bounds; no guessed runtime pointer.\n' + ''.join(
        f'#define UMI_HID_{label}_{side} 0x{address:x}ULL\n'
        for label, pair in bounds.items() for side, address in zip(('BEGIN', 'END'), pair)))
    command = compile_command(SOURCE / 'NativeHidInput.cpp', OUT / 'NativeHidInput.o',
                              ['-I', str(OUT), '-I', str(SOURCE), '-I', str(ROOT / '.cache/xnu-work/osfmk')])
    text = UPSTREAM.read_text()

    def replace(old, new):
        nonlocal text
        require(text.count(old) == 1, f'{UPSTREAM.name} changed near {old[:70]!r}; re-port the audit rewrite')
        text = text.replace(old, new)
    replace("ROOT=Path(__file__).resolve().parents[1];OUT=ROOT/'build/sheng-hid-input';OUT.mkdir(exist_ok=True)",
            f"ROOT=Path({str(ROOT)!r});OUT=Path({str(OUT)!r});sys.path.insert(0,str(ROOT/'scripts'));import nezha_macho_late")
    begin = text.index("p=ROOT/'build/xnu-prelink/native-owner-ufs-cpu-desktop-v9-hid-init-candidate.macho'")
    end = text.index('b=p.read_bytes();', begin)
    text = text[:begin] + f'p=Path({str(candidate)!r})\n' + text[end:]
    replace("print(run(['python3',ROOT/'scripts/build-arm-driver.py','NativeHidInput'],text=True),end='')",
            f"c=json.loads(Path({str(command)!r}).read_text());subprocess.run(c['arguments'],cwd=c['directory'],check=True)")
    replace("llvm=Path(run(['brew','--prefix','llvm'],text=True).strip())/'bin';late=OUT/'NativeHidInput.late.o'",
            "late=OUT/'NativeHidInput.late.o'")
    replace(f"run([llvm/'llvm-objcopy','--remove-section=__DATA,__mod_init_func','--globalize-symbol={INITIALIZER}',obj,late])",
            f"nezha_macho_late.stage(obj,late,{INITIALIZER!r})")
    replace("ROOT/'drivers/ShengHidInput/NativeHidInput.cpp'", f"Path({str(SOURCE / 'NativeHidInput.cpp')!r})")
    script = OUT / 'build-hid-from-upstream.py'
    script.write_text(text)
    subprocess.run([sys.executable, script], check=True)
    return json.loads((OUT / 'abi-audit.json').read_text())


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--reference', type=Path, help='prelinked kernel (.macho with its .json plan) for the HID audit')
    args = parser.parse_args()
    require(RECORD.is_file(), f'{RECORD} missing: the kernel bootstrap pass writes the compile records')
    OUT.mkdir(parents=True, exist_ok=True)
    report_path = OUT / 'build-report.json'
    previous = json.loads(report_path.read_text()).get('archive_content') if report_path.is_file() else None
    for stale in OUT.iterdir():
        if stale.is_file() and stale.name != report_path.name:
            stale.unlink()
    candidate = reference(args.reference)
    result = audit(candidate)
    compile_object(SOURCE / 'HidInputProbe.cpp', OUT / 'HidInputProbe.o',
                   ['-I', str(SOURCE), '-I', str(ROOT / '.cache/xnu-work/osfmk'), '-Wno-unused-function'])
    compile_object(SOURCE / 'NezhaInput.c', OUT / 'NezhaInput.o', ['-I', str(SOURCE)], C_RECORD)
    compile_object(SOURCE / 'NezhaLog.c', OUT / 'NezhaLog.o', ['-I', str(SOURCE)], C_RECORD)
    objects = [OUT / name for name in OBJECTS]
    archive = OUT / 'libNezhaInput.a'
    subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True, env=dict(os.environ, ZERO_AR_DATE='1'))
    require(b'__.SYMDEF' in archive.read_bytes()[:256], 'Archive needs a Mach-O table of contents (cctools ar)')
    content = hashlib.sha256(''.join(f'{p.name}:{sha(p)}\n' for p in objects).encode()).hexdigest()
    if content != previous:
        # XNU_EXTRA_LD_ARCHIVES is no make prerequisite of the kernel image: force its relink.
        (OBJ / 'mach.development.bcm2837.unstripped.noctf').unlink(missing_ok=True)
    report = dict(port_of='UniXNU-umi 3eb72578 (HID), data-a-live 0130-0135 (touch/keys)',
                  reference=str(candidate), reference_sha256=sha(candidate), hid_audit=result,
                  sources={p.name: sha(p) for p in sorted(SOURCE.iterdir()) if p.is_file()},
                  objects={p.name: sha(p) for p in objects}, archive=str(archive), archive_sha256=sha(archive),
                  archive_content=content, runtime_qualified=False)
    report_path.write_text(json.dumps(report, indent=2) + '\n')
    print(f'PASS: nezha touch/keys and original HID ABI compiled; {archive}')


if __name__ == '__main__':
    main()
