#!/usr/bin/env python3
"""Run actual DMA/stop helpers and the board stop entry with explicit I/O mocks."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess


def function(source, name):
    match = re.search(r'static\s+int\s+' + re.escape(name) + r'\(', source)
    if not match:
        raise ValueError('missing production function: ' + name)
    start = match.start()
    body = source.index('{', start)
    # This particular production function contains balanced ordinary C blocks;
    # its strings/comments do not contain braces. Preserve its original text.
    level = 1
    end = body + 1
    while level:
        level += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


BOARD_PREFIX = r'''
static Fake fake;
static struct {unsigned ready;} wifi_wmi;
static struct {unsigned ipcr_up,poisoned;} wifi_host;
static int wifi_fault;
static unsigned wifi_radio_off,wifi_l2_requested,wifi_rddm_session,wifi_pm_cap;
static NezhaWifiStopProof wifi_stop_proof;
#define WIFI_TRY(x) do {int error_=(x);if(error_)return error_;}while(0)
static int wifi_stop_read(void *c,unsigned r,uint32_t *v){(void)c;if(r==NezhaWifiStopPciPmControl&&!wifi_pm_cap)return ENOTSUP;int e=rd(&fake,r,v);if(e)wifi_fault=1;return e;}
static int wifi_stop_write(void *c,unsigned r,uint32_t v){(void)c;int e=wr(&fake,r,v);if(e)wifi_fault=1;return e;}
static int wifi_mask_interrupts(void){return mask(&fake);}
static int wifi_stop_mask(void *c){(void)c;return wifi_mask_interrupts();}
static int wifi_assert_radio_reset(void *c){(void)c;fake.gpio++;wifi_radio_off=1;return 0;}
static uint64_t wifi_now(void *c){(void)c;return now(&fake);}
static void wifi_sleep(void *c,unsigned u){(void)c;sleep_us(&fake,u);}
static void setup(void){fake=good();wifi_wmi.ready=1;wifi_host.ipcr_up=1;wifi_host.poisoned=0;
 wifi_fault=0;wifi_radio_off=0;wifi_l2_requested=0;wifi_rddm_session=123;wifi_pm_cap=0x40;}
'''
BOARD_TEST = r'''
int main(void){
 setup();assert(wifi_rddm_session);assert(!wifi_disable_radio());
 assert(wifi_stop_proof.completed&&wifi_radio_off&&wifi_l2_requested&&fake.writes==3);
 setup();fake.hold_reset=1;assert(!wifi_disable_radio());
 assert(!wifi_stop_proof.completed&&wifi_radio_off&&fake.masks==1&&fake.gpio==1);
 setup();fake.hold_l2=1;assert(!wifi_disable_radio());
 assert(!wifi_stop_proof.completed&&wifi_radio_off&&fake.masks==1&&fake.gpio==1);
 setup();fake.hold_d3=1;assert(!wifi_disable_radio());
 assert(!wifi_stop_proof.completed&&wifi_radio_off&&!fake.l2&&fake.masks==1);
 setup();wifi_pm_cap=0;assert(!wifi_disable_radio());
 assert(!wifi_stop_proof.completed&&wifi_radio_off&&!fake.l2&&!fake.d3);
 setup();fake.r[NezhaWifiStopExecEnv]=3;assert(wifi_disable_radio());
 assert(!wifi_radio_off&&!fake.writes&&!fake.gpio);
 setup();wifi_host.poisoned=1;assert(wifi_disable_radio());assert(!fake.operations&&!fake.gpio);
 setup();fake.fail_at=1;assert(wifi_disable_radio());assert(wifi_fault&&!fake.gpio);
 puts("PASS production board entry: preallocated RDDM is not a captured dump; success/fallback/RDDM/fault paths");
 return 0;
}
'''

LEGACY_TEST = r'''
extern int NezhaWifiStopDma007(const NezhaWifiStopOps *,NezhaWifiStopProof *,unsigned);
int main(void){
 Fake f=good();NezhaWifiStopProof proof;
 NezhaWifiStopOps ops={&f,rd,wr,mask,gpio,now,sleep_us};
 assert(NezhaWifiStopDma007(&ops,&proof,10000)==ETIMEDOUT);
 assert(proof.phase==5&&!proof.completed&&!f.d3&&!f.gpio&&proof.pm_status==0x800);
 f=good();assert(!NezhaWifiStopDma(&ops,&proof,10000));
 assert(proof.completed&&proof.phase==8&&f.d3&&f.gpio);
 puts("PASS original007 against D3-aware mock: observed L0/L2 timeout reproduced; new production helper completes");
 return 0;
}
'''

PCI_PREFIX = r'''
enum {W_CFG};
static uint32_t cfg[64];
static unsigned wifi_msi_cap,wifi_pm_cap,pm_writes,slept,hold_d0,pm_at,fail_pm_read;
#define WIFI_TRY(x) do{int e_=(x);if(e_)return e_;}while(0)
static int wifi_rd(unsigned w,unsigned o,uint32_t *v){
 assert(w==W_CFG&&o<256&&!(o&3));
 if(fail_pm_read&&o==pm_at+4)return EIO;
 *v=cfg[o/4];return 0;
}
static int wifi_wr(unsigned w,unsigned o,uint32_t v){
 assert(w==W_CFG&&o<256&&!(o&3));
 if(o==4){cfg[1]=(cfg[1]&0xffff0000u)|(v&0xffff);return 0;}
 if(o==pm_at+4){
  assert(!(v&(1u<<15)));pm_writes++;
  v|=cfg[o/4]&(1u<<15);
  if(hold_d0)v=(v&~3u)|3u;
 }
 cfg[o/4]=v;return 0;
}
static void wifi_sleep(void *c,unsigned us){(void)c;slept+=us;}
static int wifi_poll(unsigned w,unsigned o,uint32_t mask,uint32_t value,unsigned timeout){
 uint32_t v;(void)timeout;int e=wifi_rd(w,o,&v);return e?e:(v&mask)==value?0:ETIMEDOUT;
}
static void pci_setup(unsigned at){
 memset(cfg,0,sizeof(cfg));wifi_msi_cap=wifi_pm_cap=pm_writes=slept=hold_d0=fail_pm_read=0;pm_at=at;
 cfg[1]=0x100006;cfg[0x34/4]=at;cfg[at/4]=(3u<<16)|(0x50u<<8)|1u;
 cfg[(at+4)/4]=0x55aa8103;cfg[0x50/4]=(1u<<16)|(0x70u<<8)|5u;cfg[0x70/4]=0x10;
}
'''

PCI_TEST = r'''
int main(void){
 for(unsigned at=0x40;at<=0x90;at+=0x50){
  pci_setup(at);assert(!wifi_mask_interrupts());assert(wifi_pm_cap==at&&wifi_msi_cap==0x50);
  assert(!(cfg[1]&4)&&!(cfg[0x50/4]&(1u<<16)));
  assert(!wifi_pci_pm_restore());assert(cfg[(at+4)/4]==0x55aa8100&&pm_writes==1&&slept==10000);
  assert(!wifi_pci_pm_restore());assert(pm_writes==1);
 }
 pci_setup(0x40);cfg[0x34/4]=0x50;assert(!wifi_mask_interrupts()&&!wifi_pm_cap);
 assert(!wifi_pci_pm_restore()&&!pm_writes);
 pci_setup(0x40);cfg[0x40/4]=(3u<<16)|(0x48u<<8)|1u;cfg[0x48/4]=(3u<<16)|1u;
 assert(wifi_mask_interrupts()==EINVAL);
 pci_setup(0x40);cfg[0x34/4]=0xfc;cfg[0xfc/4]=(3u<<16)|1u;assert(wifi_mask_interrupts()==EINVAL);
 pci_setup(0x40);cfg[0x40/4]=(4u<<16)|1u;assert(wifi_mask_interrupts()==EINVAL);
 pci_setup(0x40);cfg[0x50/4]=(cfg[0x50/4]&~0xff00u)|(0x50u<<8);assert(wifi_mask_interrupts()==EINVAL);
 pci_setup(0x40);assert(!wifi_mask_interrupts());cfg[0x0c/4]=1u<<16;
 assert(wifi_pci_pm_restore()==EINVAL&&!pm_writes);
 pci_setup(0x40);assert(!wifi_mask_interrupts());cfg[0x44/4]=UINT32_MAX;
 assert(wifi_pci_pm_restore()==EIO&&!pm_writes);
 pci_setup(0x40);assert(!wifi_mask_interrupts());fail_pm_read=1;
 assert(wifi_pci_pm_restore()==EIO&&!pm_writes);
 pci_setup(0x40);assert(!wifi_mask_interrupts());hold_d0=1;
 assert(wifi_pci_pm_restore()==ETIMEDOUT&&pm_writes==1);
 puts("PASS production PCI capability walk and D0 restore: relocated capability, missing/malformed lists, W1C, failed reads, refused transitions");
 return 0;
}
'''


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out', type=Path, required=True)
    a = p.parse_args()
    root = Path(__file__).resolve().parents[1]
    src = root/'package/NezhaWcn7860'
    out = a.out.resolve(); out.mkdir(parents=True, exist_ok=False)
    test = root/'tests/wifi27/dma-lifecycle.c'
    board = src/'pandora_wifi.c'
    body = function(board.read_text(), 'wifi_disable_radio')
    fixture = out/'board-production.c'
    fixture.write_text(test.read_text().split('static void stop_tests(void)',1)[0] + BOARD_PREFIX + body + BOARD_TEST)
    legacy_revision = '832c3e8c527c20d3331121173189cfab077d4e73'
    legacy_path = root/'tests/wifi27/dma007-stop.c'
    legacy_bytes = legacy_path.read_bytes()
    assert hashlib.sha256(legacy_bytes).hexdigest() == '4cc9d993f94c6406cb3ecdcd7d598cfb62e24cbe027915e06aff9c15c4a40aa0'
    legacy = legacy_bytes.decode()
    legacy = legacy.split('static int pool_valid',1)[0].replace('NezhaWifiStopDma(', 'NezhaWifiStopDma007(')
    legacy_source = out/'original007-stop.c';legacy_source.write_text(legacy)
    legacy_test = out/'legacy-d3-contract.c'
    legacy_test.write_text(test.read_text().split('static void stop_tests(void)',1)[0]+LEGACY_TEST)
    pci_test = out/'board-pci-pm.c'
    pci_test.write_text(test.read_text().split('typedef struct {',1)[0]+PCI_PREFIX+
        function(board.read_text(),'wifi_mask_interrupts')+function(board.read_text(),'wifi_pci_pm_restore')+PCI_TEST)
    records = []
    for name, path, extra in [('lifecycle',test,[]),('board-entry',fixture,[]),
                              ('legacy-d3-contract',legacy_test,[str(legacy_source)]),('board-pci-pm',pci_test,[])]:
        command=['gcc','-std=c11','-Wall','-Wextra','-Werror','-Wno-unused-function','-O1','-g',
                 '-fsanitize=address,undefined','-fno-omit-frame-pointer','-I',str(src),
                 str(path),str(src/'NezhaWifiDma.c'),*extra,'-o',str(out/name)]
        built=subprocess.run(command,capture_output=True,text=True)
        (out/(name+'-build.log')).write_text(built.stdout+built.stderr)
        run=subprocess.run([str(out/name)],capture_output=True,text=True) if not built.returncode else None
        if run:(out/(name+'-run.log')).write_text(run.stdout+run.stderr)
        good=built.returncode==0 and run.returncode==0
        records.append(dict(name=name,passed=good,command=command,build_exit=built.returncode,run_exit=run.returncode if run else None))
        print(name,'PASS' if good else 'FAIL',flush=True)
        if not good:print(built.stdout+built.stderr if built.returncode else run.stdout+run.stderr,flush=True)
    files=[src/'NezhaWifiDma.c',src/'NezhaWifiDma.h',board,test,Path(__file__)]
    report=dict(passed=all(r['passed'] for r in records),tests=records,
                sources={str(f.relative_to(root)):hashlib.sha256(f.read_bytes()).hexdigest() for f in files},
                actual_board_function_sha256=hashlib.sha256(body.encode()).hexdigest(),
                legacy_source_revision=legacy_revision,legacy_helper_sha256=hashlib.sha256(legacy.encode()).hexdigest(),
                mock_dependencies=['MHI/PCIe MMIO','monotonic clock','GPIO containment','host heap'],
                actual_helper_cycles=256,phone_operations=False,hardware_verified=False)
    (out/'report.json').write_text(json.dumps(report,indent=2)+'\n')
    raise SystemExit(0 if report['passed'] else 1)


if __name__=='__main__':main()
