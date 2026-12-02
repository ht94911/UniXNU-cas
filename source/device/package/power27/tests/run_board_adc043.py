#!/usr/bin/env python3
"""Qualify added N0 board channels without replaying old test suites."""
import concurrent.futures
import hashlib
import json
from pathlib import Path
import subprocess
import sys


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def main():
    device=Path(__file__).resolve().parents[3];work=device.parent
    out=work/'out/host-board043-adc';out.mkdir(parents=True,exist_ok=True)
    adc=device/'package/power27/gen4-adc';tests=device/'package/power27/tests'
    old=work/'device-gpio042/package/power27/gen4-adc'
    retained_path=work/'out/host-gpio042/readonly-confirmation/qtm-gpio042-qualification.json'
    retained=json.loads(retained_path.read_text())
    assert retained['complete'] and retained['passed']
    for name in ['NezhaGen4Adc.c','NezhaGen4Adc.h','NezhaAdcNative.cpp','NezhaAdcSpmiV8.c']:
        assert sha(old/name)==retained['source_bindings']['package/power27/gen4-adc/'+name]
    old_gen4=Path(retained['reused_Gen4_object']['path'])
    old_spmi=retained_path.parent/'NezhaAdcSpmiV8-042.o'
    assert sha(old_gen4)==retained['reused_Gen4_object']['sha256']
    assert sha(old_spmi)==retained['compiled_object_sha256'][old_spmi.name]
    ntc=work/'out/adc-gen4-core030/NezhaGen4Ntc.c.o'
    assert sha(adc/'NezhaGen4Ntc.c')==sha(old/'NezhaGen4Ntc.c')
    assert sha(adc/'NezhaGen4Ntc.h')==sha(old/'NezhaGen4Ntc.h')
    flags=['-Wall','-Wextra','-Werror','-O1','-g','-fsanitize=address,undefined',
           '-fno-omit-frame-pointer','-no-pie']
    paths=[*sorted(adc.glob('*.[ch]')),adc/'NezhaAdcNative.cpp',
           tests/'board_adc043.cpp',Path(__file__).resolve()]
    receipt={'complete':False,'passed':False,'hardware_verified':False,'Native_target_qualified':False,
             'phone_operations':False,'CI_or_push':False,'old_suites_rerun':False,
             'source_bindings':{str(p.relative_to(device)):sha(p) for p in paths},
             'retained042_qualification':{'path':str(retained_path),'sha256':sha(retained_path)},
             'reused_objects':{str(p):sha(p) for p in [old_gen4,old_spmi,ntc]},
             'channel_specifiers':['0x2747','0x014b','0x274d','0x014d','0x0144','0x0146','0x0147','0x014c'],
             'GPIO_EN_CTL_reads':['0x0189','0x2793','0x0193','0x0190'],
             'new_GPIO_write_permitted':False,'builds':[],'cases':[]}

    def save():
        (out/'board-adc043-qualification.json').write_text(json.dumps(receipt,indent=2)+'\n')

    def command(name,argv):
        result=subprocess.run(argv,capture_output=True,text=True)
        row={'name':name,'command':argv,'exit':result.returncode}
        for stream,value in [('stdout',result.stdout),('stderr',result.stderr)]:
            path=out/(name+'.'+stream+'.txt');path.write_text(value)
            row[stream+'_path']=str(path);row[stream+'_sha256']=sha(path)
        if name.startswith('case-') and result.returncode==0:
            rows=[json.loads(line) for line in result.stdout.splitlines()];assert len(rows)==2
            row['actual_result']=rows[0]
            row['trace_summary']={k:v for k,v in rows[1].items() if k not in ['events','logs']}
        return row

    builds=[]
    for source in ['NezhaGen4Adc','NezhaAdcSpmiV8']:
        builds.append(('build-'+source,['gcc','-std=c11',*flags,'-I'+str(adc),
                                      '-c',str(adc/(source+'.c')),'-o',str(out/(source+'.o'))]))
    if sys.argv[1:]==['--reuse-core']:
        previous=json.loads((out/'before-fixture-scope-fix.json').read_text())
        for name,argv in builds:
            source=Path(argv[argv.index('-c')+1]);obj=Path(argv[argv.index('-o')+1])
            assert sha(source)==previous['source_bindings'][str(source.relative_to(device))]
            original=next(row for row in previous['builds'] if row['name']==name)
            assert original['exit']==0 and original['command']==argv
            receipt['reused_objects'][str(obj)]=sha(obj)
        receipt['core_builds_reused_from']=str(out/'before-fixture-scope-fix.json')
    else:
        assert not sys.argv[1:]
        with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:
            receipt['builds'].extend(pool.map(lambda job:command(*job),builds))
    if any(row['exit'] for row in receipt['builds']):save();return 1
    builds=[]
    for label,tree,gen4,spmi in [('042',old,old_gen4,old_spmi),
                              ('043',adc,out/'NezhaGen4Adc.o',out/'NezhaAdcSpmiV8.o')]:
        builds.append(('build-Native'+label,['g++','-std=c++17',*flags,
            '-I'+str(tests/'host_stubs/adc-failure'),'-I'+str(tests/'host_stubs/adc-continuous'),
            '-I'+str(work/'out/adc-gen4-core030/native-host-stubs'),
            '-I'+str(tests/'host_stubs/runtime'),'-I'+str(tests/'host_stubs/log'),'-I'+str(tree),
            '-DNP_DIAG_CURRENT=1','-DNP_ADC_BOARD043='+('1' if label=='043' else '0'),
            '-DNP_ADC_NATIVE_SOURCE="'+str(tree/'NezhaAdcNative.cpp')+'"',
            str(tests/'board_adc043.cpp'),str(gen4),str(spmi),str(ntc),
            '-o',str(out/('board-adc'+label))]))
    with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:
        receipt['builds'].extend(pool.map(lambda job:command(*job),builds))
    if any(row['exit'] for row in receipt['builds']):save();return 1
    names=['retained-connectors-normal','charger','cpu','quiet','wifi','pa1','wireless','all-six',
           'charger-driven','cpu-driven','wireless-driven','charger-read-denied','cpu-read-denied',
           'wireless-read-denied','SDAM-owner-lost','pending-not-restarted','DATA-first-error',
           'uncertain-cleanup-not-replayed','timeout-new-generation','unsupported-channel',
           'exact-read-write-scope','bus1-unimplemented','bus1-range-invalid','bus1-PPID-absent']
    jobs=[('case-042-new-normal',[str(out/'board-adc042'),'0'])]
    jobs.extend(('case-043-'+name,[str(out/'board-adc043'),str(n)]) for n,name in enumerate(names))
    with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:
        receipt['cases'].extend(pool.map(lambda job:command(*job),jobs))
    if any(row['exit'] for row in receipt['cases']):save();return 1
    old_rows=[json.loads(line) for line in Path(receipt['cases'][0]['stdout_path']).read_text().splitlines()]
    new_rows=[json.loads(line) for line in Path(receipt['cases'][1]['stdout_path']).read_text().splitlines()]
    receipt.update(normal_042_043_MMIO_and_logs_equal=old_rows==new_rows,
                   normal_existing_MMIO_events=len(new_rows[1]['events']),
                   affected_cases_passed=len(names)-1,necessary_normal_comparison_runs=1,
                   first_error_retained=True,unknown_conversion_not_restarted=True,
                   new_GPIOs_highZ_required=True,bus1_read_mapping_closed_on_stop=True,
                   NativeReading_layout_unchanged=True,
                   source_commit_required=True)
    receipt['passed']=receipt['complete']=old_rows==new_rows
    receipt['compiled_objects']={p.name:sha(p) for p in out.glob('*.o')}
    save()
    print(json.dumps({k:receipt[k] for k in ['passed','complete','affected_cases_passed',
        'normal_042_043_MMIO_and_logs_equal','normal_existing_MMIO_events','old_suites_rerun']}))
    return 0 if receipt['passed'] else 1


if __name__=='__main__':
    raise SystemExit(main())
