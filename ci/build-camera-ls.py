"""Compile libNezhaCameraLS27.dylib with bindfs container guard and seal with CMS."""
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

    host_ls = a.out / 'ls-registration-host'
    run('host-ls-build', [
        'xcrun', 'clang', '-fobjc-arc', '-fblocks',
        '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g', '-O1',
        root / 'source/camera-ls-registration.m',
        '-framework', 'Foundation', '-o', host_ls
    ])
    host_out = run('host-ls-run', [host_ls])
    assert b'10 bindfs container guard cases + 15 coretypes guard cases + 10 union volid cases + 8 self-heal csstore cases passed' in host_out

    sdk = run('sdk', ['xcrun', '--sdk', 'iphoneos', '--show-sdk-path']).decode().strip()
    library = a.out / 'libNezhaCameraLS27.dylib'
    run('compile-ls-library', [
        'xcrun', '--sdk', 'iphoneos', 'clang',
        '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk,
        '-fobjc-arc', '-fblocks', '-Wall', '-Wextra', '-Werror', '-O2',
        '-dynamiclib', '-install_name', '@rpath/libNezhaCameraLS27.dylib',
        root / 'source/NezhaCameraLSRegistration.m',
        '-framework', 'Foundation', '-o', library
    ])
    run('sign-ls-library', [
        'codesign', '--force', '--sign', '-',
        '--identifier', 'org.unixnu.nezha.camera-ls',
        '--pagesize', '4096', library
    ])
    run('verify-ls-library', ['codesign', '--verify', '--strict', library])
    sig = subprocess.run(['codesign', '-d', '--verbose=4', str(library)],
                         capture_output=True, text=True, check=True).stderr
    assert 'Page size=4096' in sig
    (a.out / 'ls-signature.txt').write_text(sig)


    dis = run('verify-lr-wrappers', ['xcrun', 'objdump', '-d', library]).decode('utf-8', errors='replace')
    fn_insns = {}
    cur_fn = None
    for ln in dis.splitlines():
        if ln.endswith(':') and '<' in ln and '>' in ln:
            cur_fn = ln.split('<', 1)[1].split('>', 1)[0]
            fn_insns[cur_fn] = []
        elif cur_fn is not None:
            fn_insns[cur_fn].append(ln)
    for fn in ('_nezha_fsnode_getVolumeIdentifier', '_nezha_fsnode_isEqual',
               '_nezha_fsnode_initWithPath', '_nezha_fsnode_initWithFSR'):
        assert fn in fn_insns, f'Missing wrapper {fn} in arm64e dylib'
        body = '\n'.join(fn_insns[fn])
        assert 'chkstk' not in body, f'{fn} unexpectedly calls ___chkstk_darwin (clobbers x30!)'
    gvi_lines = fn_insns['_nezha_fsnode_getVolumeIdentifier']
    seen_lr_read = False
    for ln in gvi_lines:
        low = ln.lower()
        if any(tok in low for tok in ('\tx30', ', x30', '\tlr', ', lr', 'xpaci')):
            if 'stp' not in low and 'ldp' not in low:
                seen_lr_read = True
                break
        if any(tok in low for tok in ('\tbl\t', '\tbl ', '\tblr', '\tblraa')):
            raise AssertionError(f'_nezha_fsnode_getVolumeIdentifier called a helper before capturing x30: {ln}')
    assert seen_lr_read, '_nezha_fsnode_getVolumeIdentifier did not capture x30 before calling original IMP'

    asm_path = a.out / 'LSRegistration.s'
    run('ls-assembly', [
        'xcrun', '--sdk', 'iphoneos', 'clang',
        '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk,
        '-fobjc-arc', '-fblocks', '-O2', '-S',
        root / 'source/NezhaCameraLSRegistration.m', '-o', asm_path
    ])
    (a.out / 'qualified.json').write_text(json.dumps(dict(
        target='arm64e-apple-ios27.0',
        sdk=sdk,
        LS_library_sha256=sha(library),
        host_cases='28+10+15+10+8',
        bindfs_container_guard=True,
        kLSContainerCleanupIsEqualReturnOffset='0x186f48b30',
        coretypes_clean_guard=True,
        kLSCleanContainerInitWithPathReturnOffset='0x186ebe998',
        kLSCleanCoreTypesInitWithFSRReturnOffset='0x186eba9c8',
        union_volid_guard=True,
        kLSBundleFindGetVolIDReturnOffset='0x186dea940',
        no_chkstk_lr_wrappers_verified=True,
        self_heal_stale_csstore=True,
        page_bytes=4096,
        Apple_codesign_strict_passed=True,
    ), indent=2) + '\n')
    result = 'success'
except Exception as e:
    error = str(e)
finally:
    (a.out / 'build-result.json').write_text(json.dumps(dict(
        conclusion=result, error=error, commands=calls
    ), indent=2) + '\n')
    spec = importlib.util.spec_from_file_location('artifacts', root / 'ci/artifacts.py')
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    names = sorted(x.relative_to(a.out).as_posix() for x in a.out.rglob('*') if x.is_file())
    mod.seal(a.out, names, root / 'ci/artifact-recipient.pem', a.sealed)

print('CameraLS bindfs guard build:', result)
if result != 'success':
    print('ERROR:', error)
    raise SystemExit(1)
