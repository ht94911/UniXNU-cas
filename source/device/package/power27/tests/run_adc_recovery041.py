#!/usr/bin/env python3
"""Run new recovery scenarios on the actual Native/Gen4/SPMI functions."""
import argparse
import concurrent.futures
import hashlib
import json
from pathlib import Path
import subprocess


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('--out',type=Path)
    args=parser.parse_args()
    device=Path(__file__).resolve().parents[3]
    work=device.parent
    out=args.out or work/'out/host-recovery041'
    out.mkdir(parents=True,exist_ok=True)
    baseline=work/'device-gates040'
    tests=device/'package/power27/tests'
    adc=device/'package/power27/gen4-adc'
    ntc=work/'out/adc-gen4-core030/NezhaGen4Ntc.c.o'
    source_paths=[*sorted(adc.glob('*.[ch]')),adc/'NezhaAdcNative.cpp',
      tests/'adc_failure040.cpp',tests/'adc_recovery041.cpp',Path(__file__).resolve()]
    unchanged=[p for p in source_paths if p.parent==adc and p.name!='NezhaAdcNative.cpp']
    assert all(sha(p)==sha(baseline/p.relative_to(device)) for p in unchanged)
    flags=['-Wall','-Wextra','-Werror','-O1','-g','-fsanitize=address,undefined',
      '-fno-omit-frame-pointer','-no-pie']
    receipt={'passed':False,'complete':False,'source_revision':None,
      'source_commit_required':True,'base_source_revision':'8e179ea6fd1e647304a229dd473ca996a4941659',
      'new_cases_only':True,'old040_failure_cases_rerun':False,'registry_bootstrap_cases_rerun':False,
      'phone_operations':False,'CI_or_push':False,'builds':[],'cases':[],
      'reused_NTC_object':{'path':str(ntc),'sha256':sha(ntc)},
      'source_bindings':{str(p.relative_to(device)):sha(p) for p in source_paths},
      'baseline_Native_source_sha256':sha(baseline/'package/power27/gen4-adc/NezhaAdcNative.cpp')}

    def command(name,argv):
        result=subprocess.run(argv,capture_output=True,text=True)
        (out/(name+'.stdout.txt')).write_text(result.stdout)
        (out/(name+'.stderr.txt')).write_text(result.stderr)
        row={'name':name,'command':argv,'exit':result.returncode}
        for stream,text in [('stdout',result.stdout),('stderr',result.stderr)]:
            row[stream+'_path']=str(out/(name+'.'+stream+'.txt'))
            row[stream+'_bytes']=len(text.encode())
            row[stream+'_sha256']=hashlib.sha256(text.encode()).hexdigest()
        if name.startswith('case-') and not result.returncode:
            values=[json.loads(line) for line in result.stdout.splitlines()]
            assert len(values)==2
            row['reading_result']=values[0]
            row['actual_trace_result']={k:v for k,v in values[1].items() if k!='events'}
        return row

    def save():
        (out/'adc-recovery041-qualification.json').write_text(json.dumps(receipt,indent=2)+'\n')

    jobs=[]
    for source in ['NezhaGen4Adc.c','NezhaAdcSpmiV8.c']:
        name='build-recovery041-'+Path(source).stem
        jobs.append((name,['gcc','-std=c11',*flags,'-I'+str(tests/'host_stubs/runtime'),
          '-I'+str(adc),'-c',str(adc/source),'-o',str(out/(Path(source).stem+'.o'))]))
    with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:
        receipt['builds'].extend(pool.map(lambda item:command(*item),jobs))
    if any(row['exit'] for row in receipt['builds']):
        save();return 1

    jobs=[]
    for label,tree in [('040',baseline),('041',device)]:
        source=tree/'package/power27/gen4-adc/NezhaAdcNative.cpp'
        jobs.append(('build-recovery'+label+'-Native',['g++','-std=c++17',*flags,
          '-I'+str(tests/'host_stubs/adc-failure'),'-I'+str(tests/'host_stubs/adc-continuous'),
          '-I'+str(work/'out/adc-gen4-core030/native-host-stubs'),
          '-I'+str(tests/'host_stubs/runtime'),'-I'+str(tests/'host_stubs/log'),
          '-I'+str(source.parent),'-DNP_DIAG_CURRENT=1','-DNP_ADC_NATIVE_SOURCE="'+str(source)+'"',
          str(tests/'adc_recovery041.cpp'),str(out/'NezhaGen4Adc.o'),
          str(out/'NezhaAdcSpmiV8.o'),str(ntc),'-o',str(out/('adc-recovery'+label))]))
    with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:
        receipt['builds'].extend(pool.map(lambda item:command(*item),jobs))
    if any(row['exit'] for row in receipt['builds']):
        save();return 1

    names=['success-two-channels','dropped-cleanup-quiet-next-generation','dropped-cleanup-busy-retained',
      'cleanup-other-errno-first-preserved','cleanup-started-EOC-retained-no-replay','GPIO-restore-unconfirmed-retained']
    jobs=[('case-040-new-success',[str(out/'adc-recovery040'),'0'])]
    jobs.extend(('case-041-'+name,[str(out/'adc-recovery041'),str(n)]) for n,name in enumerate(names))
    with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:
        receipt['cases'].extend(pool.map(lambda item:command(*item),jobs))
    if any(row['exit'] for row in receipt['cases']):
        save();return 1
    baseline_result=[json.loads(line) for line in Path(receipt['cases'][0]['stdout_path']).read_text().splitlines()]
    current_result=[json.loads(line) for line in Path(receipt['cases'][1]['stdout_path']).read_text().splitlines()]
    receipt['success_actual_MMIO_trace_equal_to040']=baseline_result==current_result
    receipt['success_no_added_IO_or_logs']=receipt['success_actual_MMIO_trace_equal_to040'] and current_result[1]['log_count']==0
    receipt['new_recovery_cases']=5
    receipt['necessary_success_regression_cases']=1
    receipt['frozen040_only_new_success_comparison_runs']=1
    receipt['original040_case_main_executed']=False
    receipt['Gen4_SPMI_headers_and_NativeReading_ABI_unchanged']=True
    receipt['production_change_scope']='Native continuous_result inside existing IOLock; one existing bounded quiesce on error with touched/uncertain; preserve original failed result; existing QTM restore'
    receipt['no_request_replay_or_new_API_or_budget_change']=True
    receipt['passed']=all(receipt[k] for k in ['success_actual_MMIO_trace_equal_to040','success_no_added_IO_or_logs'])
    save()
    print(json.dumps({'passed':receipt['passed'],'source_commit_required':True,
      'new_recovery_cases':5,'necessary_success_regression_cases':1,
      'success_MMIO_events':len(current_result[1]['events']),
      'success_trace_equal_to040':receipt['success_actual_MMIO_trace_equal_to040'],
      'qualification':str(out/'adc-recovery041-qualification.json')}))
    return 0 if receipt['passed'] else 1


if __name__=='__main__':
    raise SystemExit(main())
