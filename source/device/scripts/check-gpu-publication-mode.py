#!/usr/bin/env python3
"""Compile the real mode selector with sanitizers; no GPU/phone simulation."""
import hashlib
import json
from pathlib import Path
import subprocess

D = Path(__file__).resolve().parents[1]
R = D.parent
O = R / 'private/gpu-publication-mode-007'
O.mkdir(exist_ok=False)
resource = R / 'private/host-runtime/extracted/usr/lib/llvm-18/lib/clang/18'
builtin = subprocess.check_output(['clang', '-print-resource-dir'], text=True).strip()
source = D / 'tests/gpu-publication-mode.cpp'
header = D / 'package/gpu/NezhaGpuPublicationMode.h'
command = ['clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
           '-fsanitize=address,undefined', '-resource-dir', str(resource),
           '-isystem', builtin + '/include', '-I', str(header.parent),
           str(source), '-o', str(O / 'mode')]
subprocess.run(command, check=True, timeout=60)
result = subprocess.run([str(O / 'mode')], check=True, capture_output=True, text=True, timeout=10)
(O / 'test.log').write_text(result.stdout + result.stderr)
report = dict(passed=True, ASan_UBSan=True, actual_mode_header=True,
              source_sha256=hashlib.sha256(source.read_bytes()).hexdigest(),
              header_sha256=hashlib.sha256(header.read_bytes()).hexdigest(),
              off=0, rendering=1, diagnostic_no_display_fences=2,
              invalid_inputs_refused=True, target_code_still_requires_Apple_build=True,
              phone_operations=False, GPU_hardware_test=False)
(O / 'qualified.json').write_text(json.dumps(report, indent=2) + '\n')
print(result.stdout, end='')
print(json.dumps(report, indent=2))
