#!/usr/bin/env python3
"""Run the production ALS SSC client and codec with existing QRTR framing."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--qrtr-dir', required=True, type=Path,
                    help='Reviewed existing QcomQrtr.h/.c source directory')
args = parser.parse_args()
device = Path(__file__).resolve().parents[1]
output = device / 'build/als-ssc-client-host'
output.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix='nezha-als-ssc-') as directory:
    binary = Path(directory) / 'client'
    command = ['gcc', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                    '-pedantic', '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    '-fno-pie', '-no-pie', '-I', str(device / 'package/als'),
                    '-I', str(args.qrtr_dir), str(device / 'tests/als-ssc-client.c'),
                    str(device / 'package/als/NezhaAlsSscClient.c'),
                    str(device / 'package/als/Tcs3760Sns.c'),
                    str(args.qrtr_dir / 'QcomQrtr.c'), '-lm', '-o', str(binary)]
    compiled = subprocess.run(command, text=True, capture_output=True)
    (output / 'compile.log').write_text(compiled.stdout + compiled.stderr)
    compiled.check_returncode()
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    ran = subprocess.run([str(binary)], text=True, capture_output=True, env=env)
    (output / 'run.log').write_text(ran.stdout + ran.stderr)
    ran.check_returncode()
    paths = [device / name for name in (
        'tests/als-ssc-client.c', 'package/als/NezhaAlsSscClient.c',
        'package/als/NezhaAlsSscClient.h', 'package/als/NezhaAlsBackend.h',
        'package/als/Tcs3760Sns.c', 'package/als/Tcs3760Sns.h')]
    paths += [args.qrtr_dir / name for name in ('QcomQrtr.h', 'QcomQrtr.c')]
    result = dict(passed=True, ASan_UBSan=True, compiler_command=command,
                  compile_exit=compiled.returncode, run_exit=ran.returncode,
                  source_sha256={str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in paths},
                  real_client_and_codec=True, unsent_schema_fixtures_only=True,
                  actual_hardware=False, native_PAC_pending=True,
                  no_link_owner_created=True, result=ran.stdout.strip())
    (output / 'qualified.json').write_text(json.dumps(result, indent=2) + '\n')
    print(ran.stdout, end='')
