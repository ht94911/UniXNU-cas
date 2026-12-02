#!/usr/bin/env python3
"""Host sanitizer tests of production WCN7860 code. Never accesses a device."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', required=True, type=Path)
    parser.add_argument('--soc', required=True, type=Path)
    parser.add_argument('--case', action='append', choices=['apple-wire', 'rings', 'rx', 'messages', 'management', 'station', 'wmi-wait', 'rsn', 'rpmh'])
    parser.add_argument('--station-source', type=Path, help='Optional old production source for a regression control')
    parser.add_argument('--wmi-source', type=Path, help='Optional old production source for a regression control')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    q = root / 'package/NezhaWcn7860/qcom'
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    core = sorted(p for p in q.glob('*.c') if p.stem not in ('PeachNet', 'PeachApple80211', 'PeachRsn'))
    cases = {
        'apple-wire': [root / 'tests/wifi27/apple-wire.c', q / 'PeachAppleWire.c'],
        'rings': [root / 'tests/wifi27/rings.c', *core],
        'rx': [root / 'tests/wifi27/rx.c', *(p for p in core if p.stem != 'PeachRx')],
        'messages': [root / 'tests/wifi27/messages.c', *core],
        'management': [root / 'tests/wifi27/management.c', *core],
        'station': [root / 'tests/wifi27/station.c', args.station_source.resolve() if args.station_source else q / 'PeachStation.c'],
        'wmi-wait': [root / 'tests/wifi27/wmi-wait.c', args.wmi_source.resolve() if args.wmi_source else q / 'PeachWmi.c'],
        'rsn': [root / 'tests/wifi27/rsn.c', *core],
        'rpmh': [root / 'tests/wifi27/rpmh.c', args.soc.resolve() / 'Sm8850Rpmh.c'],
    }
    if args.case:
        cases = {name: sources for name, sources in cases.items() if name in args.case}
    report = {'hardware_simulated': True, 'phone_operations': False,
              'crypto_dependency': 'host OpenSSL for XNU SHA1/AES APIs; RSN state machine is production source',
              'compiler': subprocess.check_output(['gcc', '--version'], text=True).splitlines()[0], 'tests': []}
    for name, sources in cases.items():
        command = ['gcc', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                   '-Wno-deprecated-declarations', '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                   '-I' + str(q), '-I' + str(root / 'tests/wifi27/shim'), '-I' + str(args.soc.resolve() / 'include'),
                   *map(str, sources), '-lcrypto', '-o', str(out / name)]
        if name == 'wmi-wait':
            command[1:1] = ['-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections']
        build = subprocess.run(command, capture_output=True, text=True)
        (out / (name + '-build.log')).write_text(build.stdout + build.stderr)
        run = subprocess.run([str(out / name)], capture_output=True, text=True) if not build.returncode else None
        if run: (out / (name + '.log')).write_text(run.stdout + run.stderr)
        passed = build.returncode == 0 and run.returncode == 0
        record = {'name': name, 'passed': passed, 'command': command,
                  'build_exit': build.returncode, 'run_exit': run.returncode if run else None,
                  'sources': {str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in sources}}
        report['tests'].append(record)
        print(name, 'PASS' if passed else 'FAIL', flush=True)
        if not passed: print(build.stderr if build.returncode else run.stderr, flush=True)
    report['passed'] = all(r['passed'] for r in report['tests'])
    (out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    raise SystemExit(0 if report['passed'] else 1)


if __name__ == '__main__':
    main()
