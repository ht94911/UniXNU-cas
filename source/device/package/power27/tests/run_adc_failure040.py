#!/usr/bin/env python3
"""Run only the newly added actual-function ADC failure record cases."""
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
    out=args.out or work/'out/host-gates040'
    out.mkdir(parents=True,exist_ok=True)
    baseline=work/'device-connector037'
    tests=device/'package/power27/tests'
    ntc=work/'out/adc-gen4-core030/NezhaGen4Ntc.c.o'
    flags=['-Wall','-Wextra','-Werror','-O1','-g','-fsanitize=address,undefined','-fno-omit-frame-pointer','-no-pie']
    receipt={'new_cases_only':True,'phone_operations':False,'CI_or_push':False,'builds':[],'cases':[],'reused_ntc_object':{'path':str(ntc),'sha256':sha(ntc)}}
    def command(name,argv):
        result=subprocess.run(argv,capture_output=True,text=True)
        (out/(name+'.stdout.txt')).write_text(result.stdout)
        (out/(name+'.stderr.txt')).write_text(result.stderr)
        return {'name':name,'command':argv,'exit':result.returncode,'stdout':result.stdout,'stderr':result.stderr}
    def save():
        compact=dict(receipt)
        for group in ['builds','cases']:
            compact[group]=[]
            for row in receipt[group]:
                small={k:v for k,v in row.items() if k not in ['stdout','stderr']}
                for stream in ['stdout','stderr']:
                    small[stream+'_path']=str(out/(row['name']+'.'+stream+'.txt'))
                    small[stream+'_bytes']=len(row[stream].encode())
                    small[stream+'_sha256']=hashlib.sha256(row[stream].encode()).hexdigest()
                if group=='cases' and not row['exit']:
                    small['actual_case_result']={k:v for k,v in json.loads(row['stdout']).items() if k!='events'}
                compact[group].append(small)
        (out/'adc-failure040-qualification.json').write_text(json.dumps(compact,indent=2)+'\n')
    objects=[]
    for label,tree in [('037',baseline),('040',device)]:
        adc=tree/'package/power27/gen4-adc'
        for source in ['NezhaGen4Adc.c','NezhaAdcSpmiV8.c']:
            name='adc-failure'+label+'-'+Path(source).stem
            destination=out/(name+'.o')
            argv=['gcc','-std=c11',*flags,'-I'+str(tests/'host_stubs/runtime'),'-I'+str(adc),'-c',str(adc/source),'-o',str(destination)]
            objects.append((name,argv))
    with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:
        receipt['builds'].extend(pool.map(lambda item:command(*item),objects))
    if any(row['exit'] for row in receipt['builds']):
        save();return 1
    for label,tree in [('037',baseline),('040',device)]:
        adc=tree/'package/power27/gen4-adc'
        argv=['g++','-std=c++17',*flags,'-I'+str(tests/'host_stubs/adc-failure'),'-I'+str(tests/'host_stubs/adc-continuous'),
          '-I'+str(work/'out/adc-gen4-core030/native-host-stubs'),'-I'+str(tests/'host_stubs/runtime'),'-I'+str(tests/'host_stubs/log'),
          '-I'+str(adc),'-DNP_DIAG_CURRENT='+('1' if label=='040' else '0'),'-DNP_ADC_NATIVE_SOURCE="'+str(adc/'NezhaAdcNative.cpp')+'"',
          str(tests/'adc_failure040.cpp'),str(out/('adc-failure'+label+'-NezhaGen4Adc.o')),
          str(out/('adc-failure'+label+'-NezhaAdcSpmiV8.o')),str(ntc),'-o',str(out/('adc-failure'+label))]
        row=command('adc-failure'+label+'-native',argv);receipt['builds'].append(row)
        if row['exit']:
            save();return 1
    jobs=[('adc-failure037-success',[str(out/'adc-failure037'),'0'])]
    jobs.extend(('adc-failure040-case'+str(n),[str(out/'adc-failure040'),str(n)]) for n in range(9))
    with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:
        receipt['cases'].extend(pool.map(lambda item:command(*item),jobs))
    if any(row['exit'] for row in receipt['cases']):
        save();return 1
    original=json.loads(receipt['cases'][0]['stdout'])
    current=json.loads(receipt['cases'][1]['stdout'])
    receipt['success_actual_IO_trace_equal']=original==current
    receipt['success_no_added_diagnostic_logs']=current['log_count']==0
    receipt['core_source_unchanged']=sha(baseline/'package/power27/gen4-adc/NezhaGen4Adc.c')==sha(device/'package/power27/gen4-adc/NezhaGen4Adc.c')
    receipt['NativeReading_ABI_header_unchanged']=sha(baseline/'package/power27/gen4-adc/NezhaAdcNative.h')==sha(device/'package/power27/gen4-adc/NezhaAdcNative.h')
    receipt['sources']={str(p):sha(p) for p in [*sorted((device/'package/power27/gen4-adc').glob('*.[ch]')),device/'package/power27/gen4-adc/NezhaAdcNative.cpp',tests/'adc_failure040.cpp',Path(__file__).resolve()]}
    receipt['complete']=all(receipt[k] for k in ['success_actual_IO_trace_equal','success_no_added_diagnostic_logs','core_source_unchanged','NativeReading_ABI_header_unchanged'])
    save()
    print(json.dumps({'complete':receipt['complete'],'new_current_cases':9,'comparison_case':'new success fixture on frozen037','success_MMIO_events':len(current['events']),'success_IO_equal':receipt['success_actual_IO_trace_equal'],'success_logs':current['log_count']}))
    return 0 if receipt['complete'] else 1

if __name__=='__main__':
    raise SystemExit(main())
