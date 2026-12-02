#!/usr/bin/env python3
"""Retain078's production-class model and link the actual new C action backend.

This uses fake IOService/timers/physical queues, never a phone or Apple ABI.
"""
import ast
import hashlib
import json
from pathlib import Path
import re
import subprocess

D=Path(__file__).resolve().parents[1]
O=D/'build/brightness-ui-host';O.mkdir(parents=True,exist_ok=True)
reference=Path('/mnt/i/Code/UniXNU-nezha/evidence/ios27-review-20261102/test-hid-service078.py')
original=ast.parse(reference.read_text())
strings={n.targets[0].id:ast.literal_eval(n.value) for n in original.body
         if isinstance(n,ast.Assign) and isinstance(n.targets[0],ast.Name)
         and n.targets[0].id in ('stub','tests')}
stub=strings['stub']
stub=stub.replace('#include "NezhaInputTelemetry.h"',
                  '#include "NezhaInputTelemetry.h"\n#include "NezhaBrightnessUiTest.h"\n#pragma GCC diagnostic push\n#pragma GCC diagnostic ignored "-Wmissing-field-initializers"\n#include "NezhaTouchSelfTest.h"\n#pragma GCC diagnostic pop\nextern "C" {\n#include <QcomUsbDiagnostic.h>\n}')
stub=stub.replace('static uint64_t mach_absolute_time(){static uint64_t ticks;return ++ticks;}',
                  'static uint64_t testTicks;static uint64_t mach_absolute_time(){return testTicks;}')
stub=stub.replace('static bool PE_parse_boot_argn(const char*n,void*p,int){',
                  'static unsigned uiMode;static bool PE_parse_boot_argn(const char*n,void*p,int){if(!strcmp(n,"input-test")){*(unsigned*)p=uiMode;return true;}')
stub=re.sub(r'extern "C" bool nezha_touch_next\([^\n]+\n','',stub)
stub=re.sub(r'extern "C" bool nezha_keys_next\([^\n]+\n','',stub)
stub+='''
static unsigned nz_producer,nz_consumer,nz_key_producer,nz_key_consumer;
static nezha_touch_frame nz_frames[64];static uint32_t nz_key_ring[32];
volatile uint32_t nezha_keys_state;
static nezha_touch_test nz_settings_test;
static bool nezha_touch_selftest_due(){return false;}
static const qud_diag_provider*registeredProvider;static bool registerFails;
extern "C" int qcom_usb_diag_register(const qud_diag_provider*p){registeredProvider=p;return registerFails?0:1;}
#define NSEC_PER_MSEC 1
static void nanoseconds_to_absolutetime(uint64_t ns,uint64_t*out){*out=ns;}
'''
c=(D/'package/nezha27-input/NezhaInput.c').read_text()
block=c.split('// NEZHA_BRIGHTNESS_UI_BEGIN',1)[1].split('// NEZHA_BRIGHTNESS_UI_END',1)[0]
touch=re.search(r'^bool\nnezha_touch_next\([^\n]+\n\{.*?^\}',c,re.M|re.S)[0]
keys=re.search(r'^bool\nnezha_keys_next\([^\n]+\n\{.*?^\}',c,re.M|re.S)[0]
source=(D/'package/nezha27-input/NativeHidInput.cpp').read_text()
body=source[source.index('static const unsigned char descriptor[]'):source.index('OSDefineMetaClassAndStructors(NativeHidInput,IOHIDDevice)')]
legacy=strings['tests']
legacy=legacy.replace('frames.push_back(f);','assert(nz_producer-nz_consumer<64);nz_frames[nz_producer++%64]=f;')
legacy=legacy.replace('frames.size()==1','nz_producer-nz_consumer==1').replace('frames.empty()','nz_producer==nz_consumer')
legacy=legacy.replace('static void reset(){','static void reset(){resetUi();')
legacy=legacy.replace('int main(){','static void retained078(){')
legacy=legacy.replace(' return 0;\n}', ' return;\n}')
fixtures=r'''
static void resetUi() {
 memset(&nz_ui,0,sizeof(nz_ui));nz_ui_lock=nz_ui_enabled=nz_ui_type=nz_ui_cancel=nz_ui_key_mask=nz_ui_key_fault=0;
 nz_ui_expected=nz_ui_ack_sequence=nz_ui_ack_mask=0;nz_ui_ack_result=nz_ui_fault=0;
 nz_producer=nz_consumer=nz_key_producer=nz_key_consumer=0;nezha_keys_state=0;
 memset(&nz_settings_test,0,sizeof(nz_settings_test));uiMode=0;registerFails=false;registeredProvider=nullptr;testTicks=100;
}
static uint32_t xy(unsigned x,unsigned y){return x<<16|y;}
static int submit(unsigned kind,unsigned x,unsigned y,unsigned endx,unsigned endy,unsigned ms,uint64_t token) {
 qud_diag_request r={};r.op=QUD_SUBMIT;r.arg0=kind;r.arg1=xy(x,y);r.cursor=(uint64_t)ms<<32|xy(endx,endy);r.experiment=token;
 char out[1024];size_t bytes=0;unsigned trunc=0;return nz_ui_submit(nullptr,&r,out,sizeof(out),&bytes,&trunc);
}
static int submitKey(unsigned key,unsigned ms,uint64_t token) {
 qud_diag_request r={};r.op=QUD_SUBMIT;r.arg0=NZUI_KEY;r.arg1=key;r.cursor=(uint64_t)ms<<32;r.experiment=token;
 char out[1024];size_t bytes=0;unsigned trunc=0;return nz_ui_submit(nullptr,&r,out,sizeof(out),&bytes,&trunc);
}
static nzui_state view(){nzui_state result=nz_ui;nz_ui_receipt(&result);return result;}
static void enableUi(){uiMode=2;nz_ui_prepare();assert(nz_ui_enabled==1&&registeredProvider->id==8);}
static void physicalTouch(unsigned seq,unsigned mask,unsigned x,unsigned y) {
 assert(nz_producer-nz_consumer<64);nezha_touch_frame f={};f.sequence=seq;f.active=mask;f.x[0]=x;f.y[0]=y;
 nz_frames[nz_producer++%64]=f;nzi_put(&nezha_raw_input_diag,R_MASK,mask);
}
static void physicalKey(unsigned mask) {
 assert(nz_key_producer-nz_key_consumer<32);nz_key_ring[nz_key_producer++%32]=mask;nezha_keys_state=mask;
}
'''
newtests=r'''
int main() {
 retained078();IOService provider;
 reset();{uiMode=2;registerFails=true;nz_ui_prepare();assert(!nz_ui_enabled);assert(submit(NZUI_TAP,10,20,10,20,100,1)==QUD_UNSUPPORTED);}
 // A never-emitted action can be cancelled before any HID consumer attaches.
 reset();{enableUi();assert(submit(NZUI_TAP,10,20,10,20,100,1)==QUD_OK);
 qud_diag_request r={};r.op=QUD_CANCEL;r.experiment=1;char out[1024];size_t bytes;unsigned trunc;
 assert(nz_ui_submit(nullptr,&r,out,sizeof(out),&bytes,&trunc)==QUD_OK);
 assert(view().phase==NZUI_CANCELLED&&view().emitted==0&&view().release_confirmed);}
 // Actual class and actual C consumer/backend: same-position MOVE cannot stall,
 // one offered frame stops the pacer's read loop until real handleReport returns.
 reset();{enableUi();NativeHidInput obj;assert(obj.start(&provider));auto*t=IOTimerEventSource::all[1];
 assert(submit(NZUI_SWIPE,100,200,500,600,100,1)==QUD_OK);
 assert(submit(NZUI_TAP,100,200,100,200,100,2)==QUD_BUSY);
 t->fire();assert(reports==1&&view().acked==1&&view().emitted==1);
 t->fire();assert(reports==1&&view().pending==0); // unchanged point is not offered
 testTicks+=50;t->fire();assert(reports==2&&view().acked==2);
 testTicks+=50;t->fire();assert(reports==3&&view().emitted==3);
 t->fire();assert(reports==4&&sentReports.back()[1]==2&&view().phase==NZUI_DONE&&view().release_confirmed);
 assert(submit(NZUI_TAP,100,200,100,200,100,1)==QUD_INVALID);
 obj.stop(&provider);obj.free();}
 // Cancelled synthetic touch lifts before the original physical FIFO resumes.
 reset();{enableUi();NativeHidInput obj;assert(obj.start(&provider));auto*t=IOTimerEventSource::all[1];
 assert(submit(NZUI_TAP,100,200,100,200,100,1)==QUD_OK);t->fire();assert(reports==1);
 physicalTouch(1,1,300,400);t->fire();assert(reports==2&&sentReports.back()[1]==2&&nz_producer-nz_consumer==1);
 assert(view().phase==NZUI_CANCELLED&&view().release_confirmed);
 t->fire();assert(reports==3&&sentReports.back()[1]==3&&nz_producer==nz_consumer);
 obj.stop(&provider);obj.free();}
 // Cancellation is an owned-token action and does not immediately claim UP.
 reset();{enableUi();NativeHidInput obj;assert(obj.start(&provider));auto*t=IOTimerEventSource::all[1];
 assert(submit(NZUI_TAP,100,200,100,200,100,1)==QUD_OK);t->fire();
 qud_diag_request r={};r.op=QUD_CANCEL;r.experiment=2;char out[1024];size_t bytes;unsigned trunc;
 assert(nz_ui_submit(nullptr,&r,out,sizeof(out),&bytes,&trunc)==QUD_INVALID);
 r.experiment=1;assert(nz_ui_submit(nullptr,&r,out,sizeof(out),&bytes,&trunc)==QUD_OK);
 assert(view().cancelled&&!view().release_confirmed);t->fire();assert(view().phase==NZUI_CANCELLED&&view().release_confirmed);
 obj.stop(&provider);obj.free();}
 // Independent report receipt survives a provider lock; snapshot applies it.
 reset();{enableUi();NativeHidInput obj;assert(obj.start(&provider));auto*t=IOTimerEventSource::all[1];
 assert(submit(NZUI_TAP,100,200,100,200,100,1)==QUD_OK);t->fire();
 uint32_t seq=nz_ui.pending;nz_ui_lock=1;nezha_brightness_ui_report(seq,1,0);
 char out[1024];size_t bytes;unsigned trunc;assert(nz_ui_snapshot(nullptr,out,sizeof(out),&bytes,&trunc)==QUD_BUSY);
 nz_ui_lock=0;assert(nz_ui_snapshot(nullptr,out,sizeof(out),&bytes,&trunc)==QUD_OK&&strstr(out,"\"hid_acked\":1"));
 testTicks+=100;t->fire();assert(view().release_confirmed);obj.stop(&provider);obj.free();}
 // Real class refuses further synthetic reports after one touch error.
 reset();{enableUi();NativeHidInput obj;assert(obj.start(&provider));auto*t=IOTimerEventSource::all[1];
 assert(submit(NZUI_TAP,100,200,100,200,100,1)==QUD_OK);nextResult=-123;t->fire();
 assert(reports==1&&!t->armed&&view().phase==NZUI_FAULT&&!view().release_confirmed);
 nextResult=0;for(unsigned i=0;i<10;++i){t->armed=true;t->fire();}assert(reports==1);
 assert(submitKey(NEZHA_KEY_HOME,100,2)==QUD_FAILED);obj.stop(&provider);obj.free();}
 // HOME/POWER use consumer2 and return actual release acknowledgements.
 for(unsigned key:{NEZHA_KEY_HOME,NEZHA_KEY_POWER}) {
 reset();enableUi();NativeHidInput obj;assert(obj.start(&provider));auto*t=IOTimerEventSource::all[0];
 assert(submitKey(key,100,1)==QUD_OK);t->fire();assert(reports==1&&sentReports.back()==std::vector<unsigned char>({2,(unsigned char)key}));
 t->fire();assert(reports==1);testTicks+=100;t->fire();assert(reports==2&&sentReports.back()==std::vector<unsigned char>({2,0}));
 assert(view().phase==NZUI_DONE&&view().release_confirmed);obj.stop(&provider);obj.free();}
 // Physical key remains down when its owner supersedes the synthetic press.
 reset();{enableUi();NativeHidInput obj;assert(obj.start(&provider));auto*t=IOTimerEventSource::all[0];
 assert(submitKey(NEZHA_KEY_POWER,100,1)==QUD_OK);t->fire();physicalKey(NEZHA_KEY_POWER);t->fire();
 assert(reports==2&&sentReports.back()==std::vector<unsigned char>({2,2})&&view().phase==NZUI_CANCELLED&&!view().release_confirmed);
 physicalKey(0);t->fire();assert(sentReports.back()==std::vector<unsigned char>({2,0}));obj.stop(&provider);obj.free();}
 // A provider-held lock cannot hide the error of a mixed physical/UI report.
 reset();{enableUi();NativeHidInput obj;assert(obj.start(&provider));auto*t=IOTimerEventSource::all[0];
 assert(submitKey(NEZHA_KEY_HOME,100,1)==QUD_OK);t->fire();physicalKey(NEZHA_KEY_POWER);
 nz_ui_lock=1;nextResult=-123;t->fire();assert(reports==2&&sentReports.back()==std::vector<unsigned char>({2,3}));
 assert(nezha_brightness_ui_key_faulted()&&!t->armed);nz_ui_lock=0;assert(view().phase==NZUI_FAULT&&!view().release_confirmed);
 nextResult=0;for(unsigned i=0;i<10;++i){t->armed=true;t->fire();}assert(reports==2);
 obj.stop(&provider);obj.free();}
 // Synthetic press and release errors cannot re-arm/replay the key timer.
 for(bool releaseError:{false,true}) {
 reset();enableUi();NativeHidInput obj;assert(obj.start(&provider));auto*t=IOTimerEventSource::all[0];
 assert(submitKey(NEZHA_KEY_HOME,100,1)==QUD_OK);if(!releaseError)nextResult=-123;t->fire();
 if(releaseError){testTicks+=100;nextResult=-123;t->fire();}
 unsigned count=reports;assert(!t->armed&&nezha_brightness_ui_key_faulted()&&view().phase==NZUI_FAULT&&!view().release_confirmed);
 nextResult=0;for(unsigned i=0;i<10;++i){t->armed=true;t->fire();}assert(reports==count);
 obj.stop(&provider);obj.free();}
 puts("PASS retained078 and actual C/HID finite UI,priority,ack,cancel,key failure models");return 0;
}
'''
model=O/'actual-ui-consumer.cpp';model.write_text(stub+'\n'+block+'\n'+touch+'\n'+keys+'\n'+body+'\n'+fixtures+'\n'+legacy+'\n'+newtests)
command=['g++','-std=c++20','-Wall','-Wextra','-Werror','-Wno-misleading-indentation',
         '-fsanitize=address,undefined','-fno-omit-frame-pointer','-I',str(D/'package/nezha27-input'),
         '-I','/home/hua/nezha-work/ios27/gpu27-astra/usb-integration/include',str(model),'-o',str(O/'model')]
subprocess.run(command,check=True)
result=subprocess.run([str(O/'model')],capture_output=True,text=True)
(O/'run.log').write_text(result.stdout+result.stderr)
assert result.returncode==0,result.stdout+result.stderr
report=dict(passed=True,ASan_UBSan=True,actual_C_action_backend=True,actual_touch_and_key_FIFO_consumers=True,
            actual_NativeHidInput_class=True,retained078_scenarios=True,same_position_not_emitted=True,
            one_unacked_frame=True,physical_touch_and_key_priority=True,owned_token_cancel=True,
            report_ack_survives_provider_lock=True,press_and_release_errors_not_replayed=True,
            mixed_physical_UI_key_error_not_replayed=True,never_emitted_cancel_without_consumer=True,
            descriptor_and_report_bytes_retained=True,hardware=False,phone_operations=0,
            source_SHA256={name:hashlib.sha256((D/'package/nezha27-input'/name).read_bytes()).hexdigest()
                           for name in ['NezhaInput.c','NativeHidInput.cpp','NezhaBrightnessUiTest.h']})
(O/'qualified.json').write_text(json.dumps(report,indent=2)+'\n')
print(json.dumps(report,indent=2))
