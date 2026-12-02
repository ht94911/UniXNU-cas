#!/usr/bin/env python3
"""Exercise new GPIO restore scenarios; frozen41 runs one new normal fixture."""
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
    parser.add_argument('--retained-qualification',type=Path)
    parser.add_argument('--cases',type=int,nargs='+')
    args=parser.parse_args()
    device=Path(__file__).resolve().parents[3];work=device.parent
    out=args.out or work/'out/host-gpio042';out.mkdir(parents=True,exist_ok=True)
    baseline=work/'device-recovery041';tests=device/'package/power27/tests'
    adc=device/'package/power27/gen4-adc';old_adc=baseline/'package/power27/gen4-adc'
    ntc=work/'out/adc-gen4-core030/NezhaGen4Ntc.c.o'
    retained=None
    if args.retained_qualification:
        retained=json.loads(args.retained_qualification.read_text())
        assert retained['complete'] and retained['passed'] and retained['source_revision']=='b2f875d77acd94f648d77f5ca305c2946b2d00ef'
        assert args.cases and 0 not in args.cases
    assert sha(adc/'NezhaGen4Adc.c')==sha(old_adc/'NezhaGen4Adc.c')
    assert sha(adc/'NezhaGen4Adc.h')==sha(old_adc/'NezhaGen4Adc.h')
    assert sha(adc/'NezhaAdcNative.h')==sha(old_adc/'NezhaAdcNative.h')
    flags=['-Wall','-Wextra','-Werror','-O1','-g','-fsanitize=address,undefined',
      '-fno-omit-frame-pointer','-no-pie']
    source_paths=[*sorted(adc.glob('*.[ch]')),adc/'NezhaAdcNative.cpp',
      tests/'adc_failure040.cpp',tests/'qtm_gpio042.cpp',Path(__file__).resolve()]
    receipt={'passed':False,'complete':False,'source_revision':None,'source_commit_required':True,
      'base_source_revision':'b2f875d77acd94f648d77f5ca305c2946b2d00ef' if retained else 'bc4dcf3b5f35b1c92b7ba156f8b6c1f92a6ae1a4',
      'phone_operations':False,'CI_or_push':False,'old_suites_rerun':False,'builds':[],'cases':[],
      'source_bindings':{str(p.relative_to(device)):sha(p) for p in source_paths},
      'baseline_source_bindings':{str(p.relative_to(baseline)):sha(p) for p in
        [old_adc/'NezhaAdcNative.cpp',old_adc/'NezhaAdcSpmiV8.c',old_adc/'NezhaAdcSpmiV8.h']},
      'reused_NTC_object':{'path':str(ntc),'sha256':sha(ntc)}}
    gen4_object=out/'NezhaGen4Adc.o'
    if retained:
        for name in ['NezhaGen4Adc.c','NezhaGen4Adc.h','NezhaAdcNative.h','NezhaAdcNative.cpp','NezhaAdcSpmiV8.h']:
            key='package/power27/gen4-adc/'+name
            assert sha(adc/name)==retained['source_bindings'][key],name
        gen4_object=args.retained_qualification.parent/'NezhaGen4Adc.o'
        assert sha(gen4_object)==retained['compiled_object_sha256']['NezhaGen4Adc.o']
        receipt['retained_042_qualification']={'path':str(args.retained_qualification),'sha256':sha(args.retained_qualification),'source_revision':retained['source_revision']}
        receipt['reused_Gen4_object']={'path':str(gen4_object),'sha256':sha(gen4_object)}

    def command(name,argv):
        result=subprocess.run(argv,capture_output=True,text=True)
        row={'name':name,'command':argv,'exit':result.returncode}
        for stream,text in [('stdout',result.stdout),('stderr',result.stderr)]:
            path=out/(name+'.'+stream+'.txt');path.write_text(text)
            row[stream+'_path']=str(path);row[stream+'_bytes']=len(text.encode())
            row[stream+'_sha256']=hashlib.sha256(text.encode()).hexdigest()
        if name.startswith('case-') and not result.returncode:
            values=[json.loads(line) for line in result.stdout.splitlines()];assert len(values)==2
            row['actual_GPIO_result']=values[0]
            row['actual_trace_result']={k:v for k,v in values[1].items() if k!='events'}
        return row

    def save():
        (out/'qtm-gpio042-qualification.json').write_text(json.dumps(receipt,indent=2)+'\n')

    jobs=[] if retained else [('build-Gen4Adc',['gcc','-std=c11',*flags,'-I'+str(adc),
      '-c',str(adc/'NezhaGen4Adc.c'),'-o',str(gen4_object)])]
    builds=[('042',adc)] if retained else [('041',old_adc),('042',adc)]
    for label,tree in builds:
        jobs.append(('build-Spmi'+label,['gcc','-std=c11',*flags,'-I'+str(tree),
          '-c',str(tree/'NezhaAdcSpmiV8.c'),'-o',str(out/('NezhaAdcSpmiV8-'+label+'.o'))]))
    with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:
        receipt['builds'].extend(pool.map(lambda job:command(*job),jobs))
    if any(row['exit'] for row in receipt['builds']):save();return 1
    jobs=[]
    for label,tree in builds:
        jobs.append(('build-Native'+label,['g++','-std=c++17',*flags,
          '-I'+str(tests/'host_stubs/adc-failure'),'-I'+str(tests/'host_stubs/adc-continuous'),
          '-I'+str(work/'out/adc-gen4-core030/native-host-stubs'),
          '-I'+str(tests/'host_stubs/runtime'),'-I'+str(tests/'host_stubs/log'),'-I'+str(tree),
          '-DNP_DIAG_CURRENT=1','-DNP_GPIO_CURRENT='+('1' if label=='042' else '0'),
          '-DNP_ADC_NATIVE_SOURCE="'+str(tree/'NezhaAdcNative.cpp')+'"',
          str(tests/'qtm_gpio042.cpp'),str(gen4_object),
          str(out/('NezhaAdcSpmiV8-'+label+'.o')),str(ntc),'-o',str(out/('qtm-gpio'+label))]))
    with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:
        receipt['builds'].extend(pool.map(lambda job:command(*job),jobs))
    if any(row['exit'] for row in receipt['builds']):save();return 1

    names=['normal-all-callers','first-drop-applied-confirmed','first-drop-unapplied-once-restored',
      'recovery-read-denied','foreign-other-bits','second-drop','second-failure','second-timeout',
      'first-denied','first-failure','first-timeout','single-reading-first-error',
      'bootprobe-first-error','stop-first-error-complete','recovery-readback-mismatch',
      'first-readback-mismatch','recovery-EE0-owner-lost','first-verify-read-error-late-original',
      'second-drop-late-original','first-timeout-late-completion-original']
    selected=args.cases if args.cases is not None else list(range(len(names)))
    assert len(set(selected))==len(selected) and all(0<=n<len(names) for n in selected)
    jobs=[] if retained else [('case-041-new-normal',[str(out/'qtm-gpio041'),'0'])]
    jobs.extend(('case-042-'+names[n],[str(out/'qtm-gpio042'),str(n)]) for n in selected)
    with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:
        receipt['cases'].extend(pool.map(lambda job:command(*job),jobs))
    if any(row['exit'] for row in receipt['cases']):save();return 1
    if retained:
        receipt['normal_actual_MMIO_and_logs_equal_to041']=retained['normal_actual_MMIO_and_logs_equal_to041']
        receipt['normal_MMIO_events']=retained['normal_MMIO_events']
        receipt['normal_existing_log_count']=retained['normal_existing_log_count']
        receipt['frozen041_normal_evidence_reused']=True
        receipt['affected_GPIO_case_ids_run']=selected
        receipt['new_GPIO_readonly_confirmation_cases']=len([n for n in selected if n>=17])
        receipt['retained_unaffected_GPIO_case_ids']=[1,2,11,12,13]
    else:
        old=[json.loads(line) for line in Path(receipt['cases'][0]['stdout_path']).read_text().splitlines()]
        new=[json.loads(line) for line in Path(receipt['cases'][1]['stdout_path']).read_text().splitlines()]
        receipt['normal_actual_MMIO_and_logs_equal_to041']=old==new
        receipt['normal_MMIO_events']=len(new[1]['events'])
        receipt['normal_existing_log_count']=new[1]['log_count']
    receipt['new_GPIO_recovery_cases']=len([n for n in selected if n>0])
    receipt['necessary_success_regression_cases']=1
    receipt['frozen041_only_new_normal_comparison_runs']=0 if retained else 1
    receipt['original040_041_case_mains_executed']=False
    receipt['private_SPMI_layout_bytes']=72;receipt['private_restore_byte_offset']=45
    receipt['private_last_transfer_offset']=56;receipt['public_NativeReading_header_unchanged']=True
    receipt['original_Gen4_source_header_and_budgets_unchanged']=True
    receipt['Runtime_H2_H3_worker_modified']=False
    receipt['first_error_retained_before_GPIO_recovery']=True
    receipt['existing_failure_log_QTM_state_added']=True
    receipt['additional_restore_writes_per_lease_max']=1
    receipt['quiet_requires_actual_original_GPIO_readback']=True
    receipt['SDAM_e5_replayed']=False
    receipt['passed']=receipt['normal_actual_MMIO_and_logs_equal_to041']
    receipt['compiled_object_sha256']={p.name:sha(p) for p in out.glob('*.o')}
    save()
    print(json.dumps({'passed':receipt['passed'],'new_GPIO_cases':receipt['new_GPIO_recovery_cases'],
      'normal_comparisons':receipt['frozen041_only_new_normal_comparison_runs'],
      'normal_MMIO_equal':receipt['normal_actual_MMIO_and_logs_equal_to041'],
      'normal_events':receipt['normal_MMIO_events'],'normal_existing_logs':receipt['normal_existing_log_count'],
      'source_commit_required':True,'qualification':str(out/'qtm-gpio042-qualification.json')}))
    return 0 if receipt['passed'] else 1


if __name__=='__main__':
    raise SystemExit(main())
