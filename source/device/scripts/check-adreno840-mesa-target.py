#!/usr/bin/env python3
"""Execute the real pinned Mesa GPU selector using its generated table."""
import argparse
import hashlib
import json
from pathlib import Path
import platform
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, required=True, help='prepared GPU userland source tree')
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    tree, out = args.tree.resolve(), args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    mesa = tree / '.cache/mesa-work'
    pins = json.loads((tree / 'scripts/data/adreno-compiler-inputs.json').read_text())
    revision = subprocess.check_output(['git', '-C', mesa, 'rev-parse', 'HEAD'], text=True).strip()
    if revision != pins['mesa']['commit']:
        raise ValueError('Mesa source pin differs')
    sys.path.insert(0, str(tree / 'scripts'))
    from mesa_patch_identity import validate_recorded_patches
    validate_recorded_patches(tree, mesa, pins)
    python = tree / '.cache/mesa-venv/bin/python'
    commands = []
    for command, output in [
        ([python, mesa / 'src/freedreno/registers/gen_header.py', '--rnn', mesa / 'src/freedreno/registers',
          '--xml', mesa / 'src/freedreno/registers/adreno/a6xx.xml', 'py-defines'], out / 'a6xx.py'),
        ([python, mesa / 'src/freedreno/common/freedreno_devices.py', '-p', out], out / 'freedreno_devices.h'),
    ]:
        commands.append(list(map(str, command)))
        with output.open('w') as stream:
            subprocess.run(command, stdout=stream, check=True, timeout=90)
    source = Path(__file__).resolve().parents[1] / 'package/gpu/tests/test_mesa_target.c'
    command = ['clang', '-std=gnu17', '-O1', '-g', '-Wno-initializer-overrides',
               '-ffunction-sections', '-fdata-sections', '-I', out, '-I', mesa / 'src',
               '-I', mesa / 'include', '-I', mesa / 'src/freedreno/common', source,
               mesa / 'src/freedreno/common/freedreno_dev_info.c', '-o', out / 'target']
    if platform.system() == 'Linux':
        command += ['-DHAVE_ENDIAN_H=1', '-Wl,--gc-sections']
    elif platform.system() == 'Darwin':
        command += ['-Wl,-dead_strip']
    else:
        raise ValueError('use a Linux or macOS host')
    commands.append(list(map(str, command)))
    with (out / 'compile.log').open('w') as stream:
        subprocess.run(command, stdout=stream, stderr=subprocess.STDOUT, check=True, timeout=90)
    run = subprocess.run([out / 'target'], capture_output=True, text=True, timeout=30)
    (out / 'run.log').write_text(run.stdout + run.stderr)
    record = dict(mesa_revision=revision, commands=commands, run_exit=run.returncode,
                  output=run.stdout, native_target='iPhone14,4/24A446 A840',
                  scope='host execution of actual Mesa selector; no shader or GPU execution',
                  generated_table_sha256=hashlib.sha256((out / 'freedreno_devices.h').read_bytes()).hexdigest())
    (out / 'report.json').write_text(json.dumps(record, indent=2) + '\n')
    print(run.stdout, end='')
    raise SystemExit(run.returncode)


if __name__ == '__main__':
    main()
