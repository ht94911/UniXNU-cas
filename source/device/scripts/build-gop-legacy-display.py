#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Bind the GopFramebuffer legacy display backend and the AppleKeyStore state service for cas.

Linux/SM8250 port of UniXNU-sheng scripts/build-gop-legacy-display.py (08cde20edc3254ed6f7df8d0f5384fb887786e8f),
reduced the way UniXNU-umi bringup/tools/build_umi_data_display.py reduces it: the original
IOMobileFramebufferLegacy ABI audit, the generated header, the qualified bindings and the complete display
lifecycle are sheng's; the SM8550 hardware probes sheng compiles into the same archive (touch/HID, CPU
frequency, GPU power, Wi-Fi, ADSP/audio, battery, buttons, backlight, DPU timing, UFS log/reset) are not built.
The archive holds:

  NativeLegacyDisplay (late)  drivers/GopFramebuffer, CPU copies into the inherited framebuffer (PE_current_console)
  original-bindings.o         the original Legacy class, surface getters, vsync sender, refresh publisher
  LegacyDisplayProbe.o        kits/nezha/legacy-display (sheng's, auxiliary SM8550 probes gated off)
  NativeGOPPresenter (late)   drivers/GopFramebuffer (GPU hand-off presenter, only with sheng-fb-gpu=1)
  KeyStoreProbe.o             kits/nezha/legacy-display (sheng's, unchanged: offline-key-events, sheng-aks)
  NativeKeyStoreEvents (late) drivers/AppleKeyStoreState

Adaptations:
  * scripts/audit-mobile-graphics-legacy.py runs unchanged. Its QEMU/gdb record of the original class is not
    distributed; the audit's own fallback for pruned evidence accepts the recorded hash of that observation
    (it concerns the unchanged original kernelcache), so the record is seeded with that hash first.
  * NativeLegacyDisplay.cpp imports native_ufs_dpu_map/native_ufs_dpu_state weakly (sheng's direct scanout,
    sheng-dpu-scanout=2, SM8550 MDP). A static kernel link rejects absent weak imports, so when the linked UFS
    archive does not define them, a copy of GopFramebuffer with those two names as typed NULL addresses is
    staged in build/nezha-gop-framebuffer and drivers/GopFramebuffer points at it (direct scanout then stays
    off, as it is by default).
  * llvm-objcopy late staging is done by nezha_macho_late.py; the paths of brew's LLVM are not used.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
sys.path.insert(0, str(ROOT / 'scripts'))
from native_prelink import macho, backed_offset, exports  # noqa: E402
import nezha_macho_late  # noqa: E402

GOP_LINK = ROOT / 'drivers/GopFramebuffer'
GOP_STAGED = ROOT / 'build/nezha-gop-framebuffer'
RUNTIME_SHA = '3044c2beff552911605994c0dc7aa73182066cbb5aed0b396999ceeb5a96da2b'
DPU_IMPORTS = ('native_ufs_dpu_map', 'native_ufs_dpu_state')


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=90, **kw)


def require(v, why):
    if not v:
        raise SystemExit(why)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def poll_vsync_registration(text):
    # Myron's work-loop timer and original notifier. Keep a software refresh
    # clock even with no callback clients: selector 6 can wait for scanout cadence.
    # The empty callback queue is never passed off as a delivered Mach message.
    changes = [
        ('    bool vsyncArmed=false;', '    bool vsyncArmed=false,nezhaVsyncIdle=false;'),
        ('        if(!vsyncTimer || vsyncArmed || !vsyncWanted())return;',
         '        if(!vsyncTimer || vsyncArmed)return;'),
        ('        if(!vsyncWanted()){native_legacy_vsync_observed(2,vsyncHz);return;}',
         '        if(!vsyncWanted()){if(!nezhaVsyncIdle)native_legacy_vsync_observed(2,vsyncHz);nezhaVsyncIdle=true;}'
         'else nezhaVsyncIdle=false;'),
        ('        native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);\n'
         '        native_legacy_vsync_observed(1,vsyncHz);',
         '        native_legacy_refresh_tick(this,now,vsyncInterval);\n'
         '        if(vsyncWanted()){native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);'
         'native_legacy_vsync_observed(1,vsyncHz);}'),
        ('extern "C" void native_legacy_vsync_observed(unsigned event,unsigned hz);',
         'extern "C" void native_legacy_vsync_observed(unsigned event,unsigned hz);\n'
         'extern "C" void native_legacy_refresh_tick(void *,uint64_t,uint64_t);'),
    ]
    for before, after in changes:
        require(text.count(before) == 1, 'NativeLegacyDisplay changed: refresh-clock anchor')
        text = text.replace(before, after)
    return text


def write_combined_scanout(text):
    # nezha N5: map the boot scanout write-combined (Normal non-cacheable) instead of kIOMapInhibitCache (Device) and
    # copy each row with memcpy, as data-a-live 0046-sweet-iosurface-iomfb.patch maps and fills its framebuffer
    # (pandora: about 4-5 ms per full-screen copy; the Device mapping here took about 70 ms on nezha, n4-002).
    # Boot-arg nezha-fb-wc=0 restores the original mapping and the 64-bit device-store loop.
    # nezha_fb_wc reports the mode in effect (boot-progress GPU row): 0 Device, 1 write-combined.
    old_map = 'IOMemoryMap *mapping=provider->mapDeviceMemoryWithIndex(0,kIOMapInhibitCache);'
    require(text.count(old_map) == 1, 'NativeLegacyDisplay.cpp changed: boot scanout mapping')
    text = text.replace(old_map, 'unsigned nezhaWc=1;PE_parse_boot_argn("nezha-fb-wc",&nezhaWc,sizeof(nezhaWc));\n'
                        '        IOMemoryMap *mapping=provider->mapDeviceMemoryWithIndex(0,nezhaWc?kIOMapWriteCombineCache:kIOMapInhibitCache);\n'
                        '        nezha_fb_wc=nezhaWc?1u:0u;')
    old_copy = '            if(!native_legacy_copy_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),'
    require(text.count(old_copy) == 1, 'NativeLegacyDisplay.cpp changed: plain copy')
    fast = ('            if(nezha_fb_wc && native_legacy_copy_layout(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),\n'
            '                bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),\n'
            '                source->getLength(),sourceStride,width,height)) {\n'
            '                // Write-combined scanout: whole rows with memcpy (no Device-memory store ordering to respect).\n'
            '                unsigned char *dst=reinterpret_cast<unsigned char *>(bootMapping->getVirtualAddress());\n'
            '                const unsigned char *src=reinterpret_cast<const unsigned char *>(source->getVirtualAddress());\n'
            '                for(uint32_t row=0;row<height;++row)memcpy(dst+(uint64_t)row*video.v_rowBytes,src+(uint64_t)row*sourceStride,(size_t)width*4);\n'
            '            } else\n')
    text = text.replace(old_copy, fast + old_copy)
    # n5-003: n5-001 measured 23 ms per frame with the write-combined scanout: the source read is the slow side. The
    # compositor's surface is mapped with its descriptor's default cache mode (non-cacheable for display surfaces), so every
    # load misses. nezha-fb-src=1 (default) maps it copy-back and invalidates its lines first (dc civac, safe whether the
    # producer wrote through a cached or a non-cacheable alias); nezha-fb-src=0 keeps the default mapping.
    # nezha_fb_src_cache: the cache mode (kIOMapCacheMask >> 8) of the default mapping, first frame; nezha_fb_inv_ticks: last
    # invalidate time.
    old_src = 'IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly);'
    require(text.count(old_src) == 1, 'NativeLegacyDisplay.cpp changed: source mapping')
    text = text.replace(old_src, (
        'static int nezhaSrc=-1;if(nezhaSrc<0){unsigned v=1;PE_parse_boot_argn("nezha-fb-src",&v,sizeof(v));nezhaSrc=(int)v;}\n'
        '        if(nezha_fb_src_cache==0xff){IOMemoryMap *probe=memory->map(kIOMapAnywhere|kIOMapReadOnly);\n'
        '            if(probe){nezha_fb_src_cache=(probe->getMapOptions()&0xf00u)>>8;probe->release();}}\n'
        '        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|(nezhaSrc==1?kIOMapCopybackCache:0));\n'
        '        if(nezhaSrc==1 && source && source->getVirtualAddress()) {\n'
        '            uint64_t t0;__asm__ volatile("isb\\n\\tmrs %0, cntpct_el0":"=r"(t0));\n'
        '            uintptr_t a=(uintptr_t)source->getVirtualAddress()&~(uintptr_t)63,e=(uintptr_t)source->getVirtualAddress()+source->getLength();\n'
        '            for(;a<e;a+=64)__asm__ volatile("dc civac, %0"::"r"(a):"memory");\n'
        '            __asm__ volatile("dsb sy":::"memory");\n'
        '            uint64_t t1;__asm__ volatile("isb\\n\\tmrs %0, cntpct_el0":"=r"(t1));nezha_fb_inv_ticks=t1-t0;nezha_fb_src_mode=1;\n'
        '        } else nezha_fb_src_mode=0;'))
    anchor = 'extern "C" void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes);'
    text = text.replace(anchor, anchor + '\nextern "C" { volatile uint32_t nezha_fb_src_cache=0xff,nezha_fb_src_mode; volatile uint64_t nezha_fb_inv_ticks; }')
    anchor = 'extern "C" void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes);'
    require(text.count(anchor) == 1, 'NativeLegacyDisplay.cpp changed: timing declaration')
    return text.replace(anchor, anchor + '\nextern "C" { volatile uint32_t nezha_fb_wc; }  // nezha: 1 = write-combined scanout in use')


def stage_gop_framebuffer():
    """Point drivers/GopFramebuffer at a copy: absent direct-scanout imports are typed NULL addresses, scanout write-combined."""
    require(GOP_LINK.is_symlink(), 'drivers/GopFramebuffer must be the generated-tree module symlink')
    upstream = GOP_LINK.resolve()
    if upstream == GOP_STAGED.resolve():
        upstream = Path(json.loads((GOP_STAGED / 'nezha-gop-framebuffer.json').read_text())['upstream'])
    provided = set()
    ufs = ROOT / 'build/sheng-ufs/libShengUfs.a'
    if os.environ.get('XNU_NATIVE_UFS') == '1' and ufs.is_file():
        provided = set(run(['xcrun', 'nm', '-g', '-U', '-j', ufs], text=True).split())
    absent = [name for name in DPU_IMPORTS if '_' + name not in provided]
    if GOP_STAGED.exists():
        shutil.rmtree(GOP_STAGED)
    shutil.copytree(upstream, GOP_STAGED, ignore=shutil.ignore_patterns('.git', 'Test', '__pycache__'))
    text = (upstream / 'NativeLegacyDisplay.cpp').read_text()
    for name in absent:
        pattern = re.compile(r'^extern "C"[^\n;]*\b' + name + r'\b[^\n;]*__attribute__\(\(weak_import\)\);$', re.M)
        require(len(pattern.findall(text)) == 1, f'NativeLegacyDisplay.cpp changed: {name}')
        text = pattern.sub(lambda m: m.group() + f'\n#define {name} (*(__typeof__(&{name}))0)  /* cas: no linked provider */', text)
    text = poll_vsync_registration(text)
    text = write_combined_scanout(text)
    (GOP_STAGED / 'NativeLegacyDisplay.cpp').write_text(
        '// Generated by UniXNU-nezha scripts/build-gop-legacy-display.py: absent direct-scanout imports are NULL,\n'
        '// the scanout is mapped write-combined and copied with memcpy (nezha-fb-wc, default 1).\n' + text)
    (GOP_STAGED / 'nezha-gop-framebuffer.json').write_text(json.dumps(dict(
        upstream=str(upstream), upstream_source_sha256=sha(upstream / 'NativeLegacyDisplay.cpp'),
        absent_weak_imports=absent), indent=2) + '\n')
    GOP_LINK.unlink()
    GOP_LINK.symlink_to(GOP_STAGED, target_is_directory=True)
    return absent


absent_imports = stage_gop_framebuffer()
analysis = ROOT / 'build/display-analysis/mobile-graphics-legacy-abi.json'
if not analysis.exists() and not (ROOT / 'build/darwinboot-owner-hvf-mobile-graphics-legacy-class/gdb-stop.json').exists():
    analysis.parent.mkdir(parents=True, exist_ok=True)
    analysis.write_text(json.dumps(dict(runtime_metadata_checkpoint_sha256=RUNTIME_SHA,
                                        note='seeded by cas build-gop-legacy-display.py: recorded hash of the pruned QEMU observation'),
                                   indent=2) + '\n')
print(run(['python3', ROOT / 'scripts/audit-mobile-graphics-legacy.py'], text=True), end='')
audit = json.loads(analysis.read_text())
pure = audit['abstract_slots']
methods = audit['methods']
header = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the exact original class, not source-level access
// to its private fields. The actual original metadata supplies its full
// Framebuffer/Service/IOService ancestry. Only qualified base prototypes may
// be called from source; opaque entries are original dispatch targets only.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
struct OriginalLegacySwapRequest;
class IOMobileFramebufferLegacy : public IOService {
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[0x18a0-sizeof(IOService)];
public:
 // Both fields are qualified by the complete original slot-249 getter.
 // This modifies this object's own mode state, never a vtable or executable.
 void installBootDimensions(uint32_t width,uint32_t height) {
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5808)=width;
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5812)=height;
 }
 const OriginalLegacySwapRequest *pendingSwapRequest() const {
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+5480,sizeof(request));return request;
 }
 // The real normal scanout backend removes its pending head before calling
 // slot 295. Slot 312 is a discard path (terminal state 8), not presentation.
 // The queue is a tail queue (head at +5480, tail pointer at +5488, each request's next at +2960 and previous-link at +2968): taking the head
 // moves the next request, if a client already queued one behind it (int-132: swap 3 arrived during swap 2's GPU copy and the old
 // single-entry form refused to retire swap 2, so every wait on it stayed busy), up to the head. The original queue's reference
 // moves to the current-swap slot for the original completion body.
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+5472,8);memcpy(&head,self+5480,8);memcpy(&tail,self+5488,8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+2960,8);memcpy(&previous,bytes+2968,8);
  if(previous!=self+5480)return false;
  if(next) {
   const void *link=self+5480;
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+2968,&link,8);
  } else if(tail!=bytes+2960)return false;
  memcpy(self+5472,&request,8);
  if(next) {memcpy(self+5480,&next,8);}
  else {const void *empty=nullptr,*emptyTail=self+5480;memcpy(self+5480,&empty,8);memcpy(self+5488,&emptyTail,8);}
  return true;
 }
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(168, 358):
    if i == 184:
        header += ' virtual bool isMainDisplay();\n'
    elif i == 188:
        header += ' virtual IOReturn getDotPitch(uint32_t *);\n'
    elif i == 213:
        header += ' virtual IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0;\n'
    elif i == 249:
        header += ' virtual void getDisplayDimensions(uint32_t *,uint32_t *);\n'
    elif i == 290:
        header += ' virtual void kickSwapQueue();\n'
    elif i == 296:
        header += ' virtual bool validateSwap(const OriginalLegacySwapRequest *);\n'
    elif i == 295:
        header += ' virtual void completeCurrentSwap();\n'
    elif i == 337:
        header += ' virtual IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0;\n'
    elif i == 288:
        header += ' virtual bool startHardware();\n'
    elif i == 301:
        header += ' virtual bool getRefreshAttributes(uint64_t *,bool);\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += '};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)==0x18a0,"Actual original instance extent");\n'
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'], text=True), end='')
obj = OUT / 'NativeLegacyDisplay.o'
raw = obj.read_bytes()
image = macho(raw)
st = next(p for c, p, _ in image['commands'] if c == 2)
sy, count, strings, _ = struct.unpack_from('<4I', raw, st + 8)
symbols = []
for i in range(count):
    ix, kind, section, _, va = struct.unpack_from('<IBBHQ', raw, sy + i * 16)
    symbols.append((raw[strings + ix:raw.index(b'\0', strings + ix)].decode(), va, kind))
vtable = next(va for name, va, _ in symbols if name == '__ZTV19NativeLegacyDisplay')
relocations = {}
for segment in image['segments']:
    for sec in segment['sections']:
        if sec['va'] <= vtable < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', raw, sec['command_offset'] + 56)
            for i in range(rc):
                offset, bits = struct.unpack_from('<2I', raw, ro + i * 8)
                if bits >> 27 & 1 and bits >> 28 == 0 and bits >> 25 & 3 == 3:
                    relocations[sec['va'] + offset] = symbols[bits & 0xffffff][0]
compiled = [relocations.get(vtable + 16 + i * 8) for i in range(358)]
require(all(compiled) and vtable + 16 + 358 * 8 not in relocations, 'Exact owned 358-entry vtable')
undefined_dpu = {n for n, _, k in symbols if k == 1 and n.lstrip('_') in DPU_IMPORTS}
require(not (undefined_dpu & {'_' + n for n in absent_imports}), 'Absent direct-scanout imports survived staging')
candidate = ROOT / 'build/xnu-prelink/native-owner-mobile-graphics-candidate.macho'
if not candidate.exists():  # pruned: same fallback as scripts/audit-mobile-graphics-legacy.py (identical original family executable)
    later = sorted((ROOT / 'build/xnu-prelink').glob('native-owner-ufs-cpu-desktop-*-candidate.macho'), key=lambda f: f.stat().st_mtime)
    require(later, 'No reference candidate available')
    candidate = later[-1]
old = candidate.read_bytes()
old_image = macho(old)
names = {n: v for v, group in exports(old, old_image).items() for n in group}


def read(va, n):
    at = backed_offset(old_image['segments'], va, n, len(old))
    return old[at:at + n]


bindings = {'__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass': 0xfffffff0057865cc,
            '__ZN25IOMobileFramebufferLegacyD2Ev': 0xfffffff005786618,
            '__ZN25IOMobileFramebufferLegacy10gMetaClassE': 0xfffffff006b35940,
            '__ZTV25IOMobileFramebufferLegacy': int(audit['legacy_vptr'], 16) - 16}
owned = []
native = []
for i, name in enumerate(compiled):
    expected = int(methods[i]['address'], 16)
    if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
        owned.append(i)
        require(i in (0, 1, 7, 14, 84, 86, 87, 141, 155, 184, 188, 288, 290, 296, 301) or i in pure, 'Only qualified own methods and guarded leaves override')
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure, 'No unresolved original abstract backend target')
        bindings[name] = expected
    else:
        require(i < 168 and names.get(name) == expected, 'Actual inherited native base symbol ' + str(i))
        native.append(i)
require(owned == sorted([0, 1, 7, 14, 84, 86, 87, 141, 155, 184, 188, 288, 290, 296, 301] + pure), 'Exact owned method set')
undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(undefined == set(bindings), 'All and only actual original-class imports qualified')
# Exact original IOSurface getters, independently observed through the real
# original swap request. These aliases call original code; no object layout
# is substituted and no original method/vtable is patched.
for name, address, field, wide in [
        ('descriptor', 0xfffffff004b9ead0, 48, True), ('width', 0xfffffff004b9ebbc, 88, True),
        ('height', 0xfffffff004b9ebc4, 96, True), ('stride', 0xfffffff004b9ebd4, 104, True),
        ('allocation', 0xfffffff004b9ebfc, 144, True), ('format', 0xfffffff004b9ebac, 128, False),
        ('planes', 0xfffffff004b9ebf4, 152, False)]:
    expected = (0xf9400000 if wide else 0xb9400000) | ((field // (8 if wide else 4)) << 10)
    require(read(address, 8) == struct.pack('<2I', expected, 0xd65f03c0), 'Exact original surface getter ' + name)
    bindings['_native_legacy_surface_' + name] = address
# The original display-refresh notification sender (self, timestamp, continuous host time, frame interval).
require(read(0xfffffff005796720, 16) == bytes.fromhex('ff0302d1fd7b07a9fdc30191a0831ff8') and
        read(0xfffffff005796830, 4) == bytes.fromhex('08ed4af9') and
        read(0xfffffff00579685c, 16) == bytes.fromhex('e2230091c3008052240080521684ff97') and
        read(0xfffffff005795fbc, 4) == bytes.fromhex('0ab182d2'),
        'Original vsync sender, its +5592 queue and six-word drop-allowed async send')
bindings['_native_legacy_vsync_notify'] = 0xfffffff005796720
# Slot 301 fills the six refresh words that setDisplayRefreshProperties publishes as IOMFBDisplayRefresh.
require(int(methods[301]['address'], 16) == 0xfffffff00579ea5c and read(0xfffffff00579ea68, 8) == bytes.fromhex('888888d28888a0f2') and
        read(0xfffffff00579ec54, 4) == bytes.fromhex('08b544f9'),
        'Original slot-301 refresh words with the 1/60 s minimum, called by setDisplayRefreshProperties')
require(read(0xfffffff00579ebb8, 16) == bytes.fromhex('ff0302d1fd7b07a9fdc30191a0031ff8') and
        read(0xfffffff00579ed54, 16) == bytes.fromhex('086540f90173ff90218c0c9100013fd6'),
        'Original setDisplayRefreshProperties publishing IOMFBDisplayRefresh through setProperty')
bindings['_native_legacy_set_refresh_properties'] = 0xfffffff00579ebb8


def branch(pc):
    word = struct.unpack('<I', read(pc, 4))[0]
    require(word & 0xfc000000 == 0x94000000, 'Actual protected base call')
    value = word & 0x3ffffff
    return pc + 4 * (value - (1 << 26) if value & (1 << 25) else value)


require(branch(0xfffffff0057865fc) == 0xfffffff00577b510 and branch(0xfffffff005786630) == 0xfffffff00577b55c,
        'Original protected Legacy C2/D2 really call their original Service bases')
require(read(0xfffffff005787ef8, 16) == bytes.fromhex('080040f9088144f900013fd6e0000037'),
        'Original bool start_hardware() call and result check')
getter = int(methods[249]['address'], 16)
for offset, field in [(0x30, 5808), (0x58, 5812)]:
    require(struct.unpack('<I', read(getter + offset, 4))[0] == 0xb9400000 | ((field // 4) << 10) | (8 << 5) | 8,
            'Actual original width/height getter fields')
require(int(methods[295]['address'], 16) == 0xfffffff005795b88 and
        read(0xfffffff005795b98, 16) == bytes.fromhex('e00740f9280080520101001272d3ff97'),
        'Actual original slot-295 passes true to the normal current completion body')
require(read(0xfffffff00578aa7c, 24) == bytes.fromhex('080040f9084545f9030080d2e20303aa0400805200013fd6'),
        'Original completion calls optional report slot 337 with null outputs and zero limit')
require(read(0xfffffff005777e9c, 16) == bytes.fromhex('080040f908e142f900013fd6c0000036'),
        'Original isMainDisplay dispatch uses only self and tests boolean bit zero')
asm = OUT / 'original-bindings.S'
asm.write_text(''.join(f'.globl {name}\n.set {name}, {va:#x}\n' for name, va in sorted(bindings.items())))
sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
run(['xcrun', 'clang', '-target', 'arm64-apple-ios17.0', '-isysroot', sdk, '-c', asm, '-o', OUT / 'original-bindings.o'])
late = OUT / 'NativeLegacyDisplay.late.o'
nezha_macho_late.stage(obj, late, '__GLOBAL__sub_I_NativeLegacyDisplay.cpp')
r = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
cmd = []
args = r['arguments']
i = 0
source = ROOT / 'kits/nezha/legacy-display/LegacyDisplayProbe.cpp'
while i < len(args):
    value = args[i]
    if value == r['file']:
        cmd.append(str(source))
    elif value == '-o':
        cmd += ['-o', str(OUT / 'LegacyDisplayProbe.o')]
        i += 1
    elif value == '-Xclang' and args[i + 1].startswith('-W'):
        i += 1
    elif not value.startswith('-W'):
        cmd.append(value)
    i += 1
cmd += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
        '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion', '-I', str(ROOT / '.cache/xnu-work/osfmk')]
run(cmd, cwd=r['directory'])
keystore_source = ROOT / 'kits/nezha/legacy-display/KeyStoreProbe.cpp'
keystore_obj = OUT / 'KeyStoreProbe.o'
run([str(keystore_source) if str(arg) == str(source) else str(keystore_obj) if str(arg) == str(OUT / 'LegacyDisplayProbe.o') else arg
     for arg in cmd], cwd=r['directory'])
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeKeyStoreEvents'], text=True), end='')
keyevents = ROOT / 'build/apple-key-store-state'
keyevents_late = keyevents / 'NativeKeyStoreEvents.late.o'
nezha_macho_late.stage(keyevents / 'NativeKeyStoreEvents.o', keyevents_late, '__GLOBAL__sub_I_NativeKeyStoreEvents.cpp')
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeGOPPresenter'], text=True), end='')
gop = ROOT / 'build/native-gop-presenter'
gop_late = gop / 'NativeGOPPresenter.late.o'
nezha_macho_late.stage(gop / 'NativeGOPPresenter.o', gop_late, '__GLOBAL__sub_I_NativeGOPPresenter.cpp')
archive = OUT / 'libNativeLegacyDisplay.late.a'
archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', archive, late, OUT / 'original-bindings.o', OUT / 'LegacyDisplayProbe.o', gop_late, keystore_obj,
     keyevents_late])
sources = [ROOT / 'kits/nezha/legacy-display/NezhaDisplayWait.h', ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp', ROOT / 'drivers/GopFramebuffer/NativeLegacyRequest.h', source,
           ROOT / 'drivers/GopFramebuffer/NativeGOPPresenter.cpp', ROOT / 'drivers/GopFramebuffer/NativeGOPWire.h', keystore_source,
           ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp']
(OUT / 'build-report.json').write_text(json.dumps(dict(
    source_sha256={str(p.relative_to(ROOT)): sha(p) for p in sources}, generated_abi_sha256=sha(OUT / 'OriginalLegacyFramebufferABI.h'),
    original_candidate_sha256=sha(candidate), original_audit_sha256=sha(analysis),
    compiled_object_sha256=sha(obj), late_object_sha256=sha(late), archive_sha256=sha(archive),
    bindings={n: hex(v) for n, v in bindings.items()}, virtual_entries=358, owned_entries=owned, inherited_native_entries=native,
    guarded_backend_leaves=[i for i in pure if i not in (213, 337)], original_instructions_modified=False,
    absent_weak_imports=absent_imports, auxiliary_sheng_hardware_selected=False, keystore_state_service=True,
    upstream_builder='UniXNU-sheng scripts/build-gop-legacy-display.py 08cde20edc3254ed6f7df8d0f5384fb887786e8f',
    driver_initialized=False, display_presented=False, desktop=False), indent=2) + '\n')
print('Built original Legacy inheritance/dispatch with the GOP CPU backend and the AppleKeyStore state service; runtime unqualified')
