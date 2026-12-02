#!/usr/bin/env python3
"""Check new BQ original-temperature and decoded board arithmetic only."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import subprocess


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def signed32(value):
    value &= 0xffffffff
    return value if value < 0x80000000 else value - 0x100000000


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--out', type=Path)
    parser.add_argument('--resume-builds', action='store_true')
    args = parser.parse_args()
    device = Path(__file__).resolve().parents[3]
    work = device.parent
    out = args.out or work/'out/host-board043-gauge-math'
    out.mkdir(parents=True, exist_ok=True)
    package = device/'package/power27'
    tests = package/'tests'
    reference = work/'out/board-producer-next/current038/coefficient-evidence.json'
    config = json.loads(reference.read_text())
    implementation = work/'out/board-producer-next/implementation041/implementation-contract.json'
    contract = json.loads(implementation.read_text())
    assert config['common_eight_input_order'] == ['battery', 'charger_therm', 'conn_therm',
        'cpu_therm', 'quiet_therm', 'wifi_therm', 'pa_therm1', 'wireless_therm']
    assert contract['aggregate_math']['math0'] == 'signed max of configured five direction results'
    entries = config['parsed_virtual_configs']
    assert len(entries) == 6 and all(e['weight_sum_field'] == 1000 for e in entries)
    source_files = [package/'include/NezhaBoardThermal.h', package/'core/NezhaBoardThermal.c',
        package/'include/NezhaGaugeBus.h', package/'platform/NezhaGaugeBus.c',
        package/'include/NezhaPowerBoard.h', package/'platform/NezhaPowerBoard.c',
        tests/'board_thermal043.c', tests/'gauge_original043.c', Path(__file__).resolve()]
    receipt = {'passed': False, 'host_only': True, 'new_cases_only': True,
        'phone_operations': False, 'CI_or_push': False, 'old_suites_rerun': False,
        'source_revision_before_commit': subprocess.check_output(['git', '-C', str(device),
            'rev-parse', 'HEAD'], text=True).strip(),
        'source_bindings': {str(p.relative_to(device)): sha(p) for p in source_files},
        'original_config_reference': {'path': str(reference), 'sha256': sha(reference)},
        'original_ELF_contract_reference': {'path': str(implementation), 'sha256': sha(implementation)},
        'BQ_source': 'N0 MASTER0x55 word0x1e; actual fg_read_original_temperature accepts raw1450..4010; (raw-2730)*100 mC',
        'stock_ADC_numeric_coordinate': 'Seven input numbers are original c1024 sysfs coordinates, not rescaled to1000/degree',
        'builds': [], 'cases': []}
    flags = ['-Wall', '-Wextra', '-Werror', '-O1', '-g', '-fsanitize=address,undefined',
        '-fno-omit-frame-pointer', '-no-pie', '-ffunction-sections', '-fdata-sections']
    includes = ['-I'+str(package/'include'), '-I'+str(tests/'host_stubs/bus'),
        '-I'+str(tests/'host_stubs/runtime'), '-I'+str(package/'vendor/qcom')]

    def run(name, command):
        result = subprocess.run(command, capture_output=True, text=True)
        row = {'name': name, 'command': command, 'exit': result.returncode}
        for stream, value in [('stdout', result.stdout), ('stderr', result.stderr)]:
            path = out/(name+'.'+stream+'.txt')
            path.write_text(value)
            row[stream+'_path'] = str(path)
            row[stream+'_sha256'] = hashlib.sha256(value.encode()).hexdigest()
            row[stream+'_bytes'] = len(value.encode())
        return row

    def save():
        (out/'board-gauge-math043-qualification.json').write_text(json.dumps(receipt, indent=2)+'\n')

    sources = [('NezhaBoardThermal', package/'core/NezhaBoardThermal.c'),
        ('NezhaGaugeBus', package/'platform/NezhaGaugeBus.c'),
        ('NezhaPowerBoard', package/'platform/NezhaPowerBoard.c'),
        ('NezhaPowerMeasurements', package/'core/NezhaPowerMeasurements.c'),
        ('NezhaSc8585', package/'core/NezhaSc8585.c')]
    commands = [('build-'+name, ['gcc', '-std=c11', '-DKERNEL', *flags, *includes,
        '-c', str(source), '-o', str(out/(name+'.o'))]) for name, source in sources]
    if args.resume_builds:
        previous_path = out/'board-gauge-math043-first-build.json'
        previous = json.loads(previous_path.read_text())
        assert not previous['cases']
        assert all(previous['source_bindings'][str(p.relative_to(device))] == sha(p)
            for p in source_files if p != Path(__file__).resolve())
        retained = [r for r in previous['builds'] if not r['exit']]
        receipt['builds'].extend(retained)
        retained_names = {r['name'] for r in retained}
        commands = [(name+'-resumed', argv) for name, argv in commands if name not in retained_names]
        receipt['resumed_from'] = str(previous_path)
        receipt['retained_successful_compiles'] = sorted(retained_names)
    with ThreadPoolExecutor(max_workers=32) as pool:
        receipt['builds'].extend(pool.map(lambda pair: run(*pair), commands))
    if any(row['exit'] for row in receipt['builds']):
        save()
        return 1
    binaries = {'math': out/'board-thermal043', 'gauge': out/'gauge-original043'}
    commands = [
        ('link-math', ['gcc', '-std=c11', *flags, *includes, str(tests/'board_thermal043.c'),
            str(out/'NezhaBoardThermal.o'), '-Wl,--gc-sections', '-o', str(binaries['math'])]),
        ('link-gauge', ['gcc', '-std=c11', '-DKERNEL', *flags, *includes,
            str(tests/'gauge_original043.c'), *[str(out/(name+'.o')) for name, _ in sources],
            '-Wl,--gc-sections', '-o', str(binaries['gauge'])])]
    with ThreadPoolExecutor(max_workers=32) as pool:
        receipt['builds'].extend(pool.map(lambda pair: run(*pair), commands))
    if any(row['exit'] for row in receipt['builds']):
        save()
        return 1
    vectors = [
        ('uniform-original-coordinate', [30000]*8, 0),
        ('distinct-eight-original-coordinates', [34800, 42283, 33611, 53375, 35736, 35779, 38046, 46816], 0),
        ('negative-weight-and-truncation', [1, 2, 3, 4, 5, 12345, 7, 8], 0),
        ('all-negative-temperature', [-10000]*8, 0),
        ('explicit-global-compensation', [30000]*8, -1777),
        ('MADD-32bit-wrap', [2147483647, -2147483648, 1073741827, -1073741837, 65535, -70000, 456789, -987654], 0),
        ('ADD-32bit-wrap', [30000]*8, 2147483647)]
    expected = {}
    commands = []
    for name, inputs, comp in vectors:
        values = []
        for entry in entries:
            accumulated = signed32(sum(weight*value for weight, value in zip(entry['weights'], inputs)))
            divided = (abs(accumulated)//1000)*(-1 if accumulated < 0 else 1)
            values.append(signed32(divided+entry['compensation_field']+comp))
        expected['math-'+name] = {'result': 0, 'derived_valid': 1, 'direction': values[:5],
            'formula': max(values[:5]), 'charger': values[5], 'comp': comp, 'metadata_preserved': True}
        commands.append(('math-'+name, [str(binaries['math']), *map(str, inputs), str(comp), '255', '-1', '0']))
    for name, mask, index, error, result in [
        ('missing-battery', 254, -1, 0, 61), ('missing-wireless', 127, -1, 0, 61),
        ('positive-input-error', 255, 4, 5, 5), ('negative-input-error', 255, 2, -13, 13)]:
        expected['math-'+name] = {'result': result, 'derived_valid': 0, 'direction': [0]*5,
            'formula': 0, 'charger': 0, 'comp': 55, 'metadata_preserved': True}
        commands.append(('math-'+name, [str(binaries['math']), *map(str, [30000]*8),
            '55', str(mask), str(index), str(error)]))
    gauge_names = ['word1e-endian-timestamps-and-lease', 'clock-vote-refused', 'partial-open-closed',
        'partial-read-invalid', 'close-unconfirmed-quarantined', 'clock-reversed-invalid',
        'lease-lost-before-read', 'clock-status-read-failed', 'suspended-before-read',
        'vote-release-failed-invalid', 'stock-lower-bound', 'stock-upper-bound',
        'below-stock-range-invalid', 'above-stock-range-invalid']
    commands.extend(('gauge-'+name, [str(binaries['gauge']), str(i)]) for i, name in enumerate(gauge_names))
    with ThreadPoolExecutor(max_workers=32) as pool:
        receipt['cases'].extend(pool.map(lambda pair: run(*pair), commands))
    for row in receipt['cases']:
        if row['exit']:
            continue
        value = json.loads(Path(row['stdout_path']).read_text())
        row['actual'] = value
        if row['name'] in expected:
            row['expected_from_original_config'] = expected[row['name']]
            row['matches_original_config'] = value == expected[row['name']]
            if not row['matches_original_config']:
                row['exit'] = 1
    receipt['new_arithmetic_cases'] = len(vectors)+4
    receipt['new_original_temperature_cases'] = len(gauge_names)
    receipt['passed'] = all(row['exit'] == 0 for row in receipt['builds']+receipt['cases'])
    save()
    print(json.dumps({'passed': receipt['passed'], 'builds': len(receipt['builds']),
        'arithmetic_cases': receipt['new_arithmetic_cases'], 'BQ_cases': receipt['new_original_temperature_cases'],
        'qualification': str(out/'board-gauge-math043-qualification.json')}))
    return 0 if receipt['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
