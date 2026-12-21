#!/usr/bin/env python3
"""Compile, host-test (ASan/UBSan), verify zero UIKit/QuartzCore link deps, and ad-hoc 4K-sign libNezhaIsland27.dylib (v2)."""
import argparse, hashlib, importlib.util, json, subprocess
from pathlib import Path

p = argparse.ArgumentParser()
p.add_argument('--out', type=Path, required=True)
p.add_argument('--sealed', type=Path, required=True)
a = p.parse_args()
root = Path(__file__).resolve().parents[1]
a.out.mkdir(parents=True, exist_ok=False)
logs = a.out / 'logs'
logs.mkdir()
calls = []
result = 'failure'
error = None
m = json.loads((root / 'inputs.json').read_text())

def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def run(name, cmd):
    cmd = list(map(str, cmd))
    calls.append(cmd)
    r = subprocess.run(cmd, capture_output=True, timeout=180)
    (logs / (name + '.stdout')).write_bytes(r.stdout)
    (logs / (name + '.stderr')).write_bytes(r.stderr)
    if r.returncode != 0:
        raise RuntimeError(f"{name} failed rc={r.returncode}: {r.stderr.decode(errors='replace')[-2000:]}")
    return r.stdout

try:
    for rel, digest in m['files'].items():
        assert sha(root / rel) == digest, f"sha mismatch for {rel}"
    (a.out / 'inputs.json').write_bytes((root / 'inputs.json').read_bytes())

    host_bin = a.out / 'island-host-tests'
    run('host-build', [
        'xcrun', 'clang', '-fobjc-arc', '-fblocks',
        '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g', '-O1',
        root / 'source/island-host-tests.m',
        '-framework', 'Foundation', '-o', host_bin
    ])
    host_out = run('host-run', [host_bin])
    assert b'PASS: all 34 libNezhaIsland27 v2 host ASan/UBSan cases passed' in host_out, host_out.decode(errors='replace')

    sdk = run('sdk', ['xcrun', '--sdk', 'iphoneos', '--show-sdk-path']).decode().strip()
    library = a.out / 'libNezhaIsland27.dylib'
    run('compile-library', [
        'xcrun', '--sdk', 'iphoneos', 'clang',
        '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk,
        '-fobjc-arc', '-fblocks', '-Wall', '-Wextra', '-Werror', '-O2',
        '-dynamiclib', '-install_name', '/usr/lib/libNezhaIsland27.dylib',
        root / 'source/NezhaIsland27.m',
        '-framework', 'Foundation', '-o', library
    ])

    # Strict gate: MUST NOT link UIKit, QuartzCore, or CoreGraphics!
    otool_out = run('otool-L', ['xcrun', 'otool', '-L', library]).decode()
    for forbidden in ('UIKit', 'QuartzCore', 'CoreGraphics'):
        assert forbidden not in otool_out, f'Forbidden framework dependency {forbidden} in:\n{otool_out}'

    run('sign-library', [
        'codesign', '--force', '--sign', '-',
        '--identifier', 'org.unixnu.nezha.island27',
        '--pagesize', '4096', library
    ])
    run('verify-library', ['codesign', '--verify', '--strict', library])
    sig = subprocess.run(['codesign', '-d', '--verbose=4', str(library)],
                         capture_output=True, text=True, check=True).stderr
    assert 'Page size=4096' in sig
    (a.out / 'island-signature.txt').write_text(sig)

    (a.out / 'qualified.json').write_text(json.dumps(dict(
        target='arm64e-apple-ios27.0',
        sdk=sdk,
        library_sha256=sha(library),
        library_bytes=library.stat().st_size,
        host_tests_passed=True,
        zero_uikit_link_deps=True,
        otool_deps=otool_out.splitlines(),
        page_size_4096=True,
    ), indent=2) + '\n')
    result = 'success'
except Exception as exc:
    error = str(exc)
finally:
    (a.out / 'build-result.json').write_text(json.dumps(dict(conclusion=result, error=error, commands=calls), indent=2) + '\n')
    spec = importlib.util.spec_from_file_location('artifacts', root / 'ci/artifacts.py')
    art = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(art)
    names = sorted(x.relative_to(a.out).as_posix() for x in a.out.rglob('*') if x.is_file())
    art.seal(a.out, names, root / 'ci/artifact-recipient.pem', a.sealed)

print('NezhaIsland27 build:', result)
if result != 'success':
    print('ERROR:', error)
    raise SystemExit(1)
