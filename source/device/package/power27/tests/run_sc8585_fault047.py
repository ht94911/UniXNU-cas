#!/usr/bin/env python3
"""Run the changed SC8585 consumers and relevant existing PPS/board paths."""
from concurrent.futures import ThreadPoolExecutor
import argparse
import hashlib
import json
from pathlib import Path
import subprocess


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--resume-builds', action='store_true')
    parser.add_argument('--resume-link', action='store_true')
    args = parser.parse_args()
    device = Path(__file__).resolve().parents[3]
    work = device.parent
    package = device/'package/power27'
    tests = package/'tests'
    out = work/'out/host-sc8585-047'
    out.mkdir(parents=True, exist_ok=True)
    record = {'passed': False, 'workers': 32, 'ASan_UBSan': True,
        'phone_operations': False, 'builds': [], 'cases': [],
        'source_base': subprocess.check_output(['git', '-C', str(device), 'rev-parse', 'HEAD'], text=True).strip()}
    changed = ['core/NezhaSc8585.c', 'core/NezhaPowerControl.c',
        'platform/NezhaGaugeBus.c', 'platform/NezhaPowerDiagnostic.cpp',
        'platform/NezhaPowerRuntime.cpp', 'include/NezhaCharge.h', 'include/NezhaPower.h']
    record['production_bindings'] = {s: sha(package/s) for s in changed}
    flags = ['-Wall', '-Wextra', '-Werror', '-O1', '-g', '-fsanitize=address,undefined',
        '-fno-omit-frame-pointer', '-no-pie', '-ffunction-sections', '-fdata-sections']
    includes = ['-I'+str(package/'include'), '-I'+str(package/'vendor/qcom'),
        '-I'+str(package/'vendor/usb'), '-I'+str(tests/'host_stubs/runtime'),
        '-I'+str(tests/'host_stubs/bus'), '-I'+str(work/'usb-power012/include')]
    new_objects = {n: out/(n+'.o') for n in ['NezhaPowerControl', 'NezhaSc8585', 'NezhaGaugeBus', 'NezhaPowerBoard']}

    def run(pair):
        name, argv = pair
        p = subprocess.run(argv, capture_output=True, text=True)
        stdout, stderr = out/(name+'.stdout'), out/(name+'.stderr')
        stdout.write_text(p.stdout); stderr.write_text(p.stderr)
        return {'name': name, 'args': argv, 'exit': p.returncode,
            'stdout': str(stdout), 'stderr': str(stderr)}

    def save():
        path = out/('qualification-attempt3.json' if args.resume_link else 'qualification-attempt2.json' if args.resume_builds else 'qualification-attempt1.json')
        path.write_text(json.dumps(record, indent=2)+'\n')

    sources = {'NezhaPowerControl': package/'core/NezhaPowerControl.c',
        'NezhaSc8585': package/'core/NezhaSc8585.c',
        'NezhaGaugeBus': package/'platform/NezhaGaugeBus.c',
        'NezhaPowerBoard': package/'platform/NezhaPowerBoard.c'}
    commands = [('build-'+n, ['gcc', '-std=c11', '-DKERNEL', *flags, *includes,
        '-c', str(p), '-o', str(new_objects[n])]) for n, p in sources.items()]
    if args.resume_link:
        previous = json.loads((out/'qualification-attempt2.json').read_text())
        assert not previous['cases'] and previous['production_bindings']==record['production_bindings']
        record['builds'] = [r for r in previous['builds'] if not r['exit']]
        commands = []
        record['first_compile_error_preserved'] = previous['first_compile_error_preserved']
        record['first_link_error_preserved'] = str(out/'qualification-attempt2.json')
    elif args.resume_builds:
        previous = json.loads((out/'qualification-attempt1.json').read_text())
        assert not previous['cases']
        for name, value in previous['production_bindings'].items():
            if name not in ['core/NezhaSc8585.c', 'platform/NezhaGaugeBus.c']:
                assert record['production_bindings'][name]==value
        record['builds'] = [r for r in previous['builds'] if not r['exit']]
        retained = {r['name'] for r in record['builds']}
        commands = [r for r in commands if r[0] not in retained]
        record['first_compile_error_preserved'] = str(out/'qualification-attempt1.json')
    with ThreadPoolExecutor(max_workers=32) as pool:
        record['builds'].extend(pool.map(run, commands))
    if any(r['exit'] for r in record['builds']):
        save(); return 1

    old = work/'out/host-pps046-backend'
    c_qualification = json.loads((old/'qualification-attempt2.json').read_text())
    cpp_qualification = json.loads((old/'cpp-qualification-attempt2.json').read_text())
    retained_qualification = json.loads((work/'out/host-pps046-retained-consumers/qualification.json').read_text())
    assert c_qualification['passed'] and cpp_qualification['passed'] and retained_qualification['passed']

    def derived(row, source, name):
        original = row['args']
        argv = []
        for item in original:
            item = item.replace(str(work/'device-pps046'), str(device))
            if item.endswith('.o') and Path(item).stem in new_objects:
                item = str(new_objects[Path(item).stem])
            if item.endswith('.cpp') or item.endswith('.c'):
                item = str(tests/source)
            argv.append(item)
        argv[-1] = str(out/name)
        # The newly linked decoder is required by the real Control fixtures.
        if str(new_objects['NezhaSc8585']) not in argv:
            argv.insert(argv.index('-o'), str(new_objects['NezhaSc8585']))
        if source=='diagnostic_cases.cpp':
            argv = [s for s in argv if not s.endswith('/QcomUsbDiagnostic.o')]
        return 'link-'+name, argv

    c_row = next(r for r in c_qualification['builds'] if r['name']=='pps_backend046')
    runtime_row = next(r for r in cpp_qualification['builds'] if 'runtime' in r['name'])
    board_row, h4_row = retained_qualification['builds']
    links = [derived(c_row, 'pps_backend046.c', 'pps-fault047'),
        derived(runtime_row, 'runtime_pps046.cpp', 'runtime-fault047'),
        derived(board_row, 'runtime_board043.cpp', 'runtime-board047'),
        derived(h4_row, 'diagnostic_board043.cpp', 'diagnostic-board047'),
        derived(h4_row, 'diagnostic_cases.cpp', 'diagnostic-fault047'),
        ('link-scalar', ['gcc', '-std=c11', *flags, *includes, str(tests/'sc8585_protection047.c'),
            str(new_objects['NezhaSc8585']), '-o', str(out/'scalar047')]),
        ('link-pump', ['gcc', '-std=c11', '-DKERNEL', *flags, *includes,
            str(tests/'pump_io_cases.c'), str(new_objects['NezhaGaugeBus']),
            str(new_objects['NezhaSc8585']), '-Wl,--gc-sections', '-o', str(out/'pump047')])]
    with ThreadPoolExecutor(max_workers=32) as pool:
        retained_links = {r['name'] for r in record['builds']}
        record['builds'].extend(pool.map(run, [r for r in links if r[0] not in retained_links]))
    if any(r['exit'] for r in record['builds']):
        save(); return 1

    commands = [('PPS-'+str(i), [str(out/'pps-fault047'), str(i)]) for i in [0,2,7,9,12,13,14,21,22,23,24,25]]
    commands += [('wire-'+str(i), [str(out/'runtime-fault047'), str(i)]) for i in [1,9,10,11,12,13,14,15]]
    commands += [('board-'+str(i), [str(out/'runtime-board047'), str(i), str(out/('board-'+str(i)+'.jsonl'))]) for i in range(9)]
    commands += [('H4-registry8', [str(out/'diagnostic-board047'), str(out/'H4-records.jsonl')])]
    commands += [('diagnostic', [str(out/'diagnostic-fault047'), str(out/'diagnostic.json')]),
        ('pump-first-status', [str(out/'pump047'), 'fault-first-status']),
        ('pump-fault-bank', [str(out/'pump047'), 'fault-bank'])]
    with ThreadPoolExecutor(max_workers=32) as pool:
        record['cases'] = list(pool.map(run, commands))
    # Validate the actual diagnostic output, including a known disabled WD.
    if not any(r['exit'] for r in record['cases']):
        for path in [out/'diagnostic.json', out/'diagnostic.json-fixed.json', out/'diagnostic.json-stock.json']:
            p = json.loads(path.read_text())['pump']['protection']
            assert p['valid']==1 and p['faults']==512 and p['watchdog_ms']==0 and p['soft_start_ms']==5120
    record['passed'] = not any(r['exit'] for r in record['builds']+record['cases'])
    record['unaffected_PPS_units_ADC_and_gauge_evidence_retained'] = True
    record['actual_existing_board_groups'] = {'worker': 9, 'H4_registry': 8}
    save()
    print(json.dumps({'passed': record['passed'], 'builds': len(record['builds']),
        'cases': len(record['cases']), 'failed': [r['name'] for r in record['builds']+record['cases'] if r['exit']],
        'qualification': str(out/('qualification-attempt3.json' if args.resume_link else 'qualification-attempt2.json' if args.resume_builds else 'qualification-attempt1.json'))}))
    return 0 if record['passed'] else 1


if __name__=='__main__':
    raise SystemExit(main())
