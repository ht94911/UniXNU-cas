#!/usr/bin/env python3
"""Bind the owned GOP backend to the original IOMobileFramebufferLegacy of the iPadOS 27 (24A446) fileset.

The class ABI (vtable targets and diversities, instance size, field offsets, original bindings) comes from the reviewed fixture
legacy-display-24A446.json. The kernel is arm64e: every vtable entry of the owned subclass must carry the diversity the original
callers authenticate with, so every original slot is declared under a name whose discriminator is that slot's diversity. Original
code is bound at its fileset address plus the collection slide; no original instruction or vtable is changed.
"""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
from kernel_target import ARCH, IOS_VERSION, TRIPLE
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27':
    raise SystemExit('This Legacy display builder only supports arm64e iPadOS 27 (24A446).')
ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
# The ordered component recipe already built the normal archive. Bind both
# invocations to the same selected public snapshot before making a late object.
keystore_spec = importlib.util.spec_from_file_location('keystore_source_check',
    ROOT / 'scripts/check-keystore-source.py')
keystore_check = importlib.util.module_from_spec(keystore_spec)
keystore_spec.loader.exec_module(keystore_check)
keystore_source = ROOT / 'kits/nezha/KeyStoreProbe.cpp'
keystore_lock = ROOT / 'kits/nezha/keystore013-source-lock.json'
keystore_module = ROOT / 'drivers/AppleKeyStoreState'
keystore_inputs = keystore_check.check_inputs(keystore_module, keystore_source, keystore_lock)
initial_keyevents_command = keystore_check.check_command(ROOT)
initial_keyevents_object = keystore_check.sha(ROOT / 'build/apple-key-store-state/NativeKeyStoreEvents.o')
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
ABI_PATH = Path(__file__).resolve().with_name('legacy-display-iphone-24A446.json')
abi = json.loads(ABI_PATH.read_text())
slide = int(abi['collection_slide'], 16)
# Original targets are fixed collection addresses. XnuPrelink recomputes the
# BTI/B adapter displacement after placing native text; no prior build is needed.
slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
D, R = abi['display'], abi['request']


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def require(v, why):
    if not v:
        raise SystemExit(why)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def discriminator(name):
    """clang ptrauth_string_discriminator: SipHash-2-4 with the fixed key, modulo 0xffff, plus one."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)
    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = len(data) << 56 & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


# Prototypes of the original slots the owned backend overrides or calls; every other slot is an opaque dispatch target.
PROTOTYPES = {
    'isMainDisplay': 'bool isMainDisplay()', 'getDotPitch': 'IOReturn getDotPitch(uint32_t *)',
    'supportedFrameInfo': 'IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0',
    'getDisplayDimensions': 'void getDisplayDimensions(uint32_t *,uint32_t *)', 'startHardware': 'bool startHardware()',
    'kickSwapQueue': 'void kickSwapQueue()', 'completeCurrentSwap': 'void completeCurrentSwap()',
    'validateSwap': 'bool validateSwap(const OriginalLegacySwapRequest *)',
    'getRefreshAttributes': 'bool getRefreshAttributes(uint64_t *,bool)',
    'collectCompletionReports': 'IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0',
    'applyStateRequest': 'int applyStateRequest(OriginalLegacyStateRequest *,bool)',
    # Slot 366: swap_wait_gated calls it (this only, result logged) after a swap waited 5 s, then cancels its own queue (slot 367).
    'cancelSwapsAfterTimeout': 'bool cancelSwapsAfterTimeout()',
    # Slot 316 initializes optional family state and returns void; x0 is not an IOSurface result.
    'create_default_fb_surface': 'void create_default_fb_surface()',
    'setColorRemapMode': 'IOReturn setColorRemapMode(uint32_t)',
    'getColorRemapMode': 'IOReturn getColorRemapMode(uint32_t *)'}
by_slot = {slot: name for name, slot in abi['methods'].items()}
pure = {i for i, (t, _) in enumerate(slots) if t == slots[214][0]}
renames = []
for base, (name, suffix) in abi['names'].items():
    mangled = f'_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'
    slot = abi['methods'].get(base) or int(base[len('opaque'):])
    require(discriminator(mangled) == slots[slot][1], f'Reviewed name {name} has the diversity of slot {slot}')
    renames.append(f'#define {base} {name}\n')
leaves = ' '.join(f'LEAF({i})' for i in abi['leaves'])
header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the original iPadOS 27 (24A446) class, generated from {ABI_PATH.name}. Each original slot is declared
// under a name whose pointer-authentication discriminator is the original slot's diversity (the names below), so original
// callers authenticate the owned subclass's entries. Only qualified base prototypes may be called from source.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  // Transfer the factory reference to the family; its stop path releases this field.
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 // Tail queue: head {D['head']}, tail pointer {D['tail']}, each request's next {R['next']} and previous-link {R['prev']}; the head moves
 // to the current-swap slot {D['current']} for the original completion body.
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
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
for i in range(168, len(slots)):
    if i in by_slot:
        header += f' virtual {PROTOTYPES[by_slot[i]]};\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Actual original instance extent");\n'
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)

import shutil,re
upstream=(ROOT/'drivers/GopFramebuffer').resolve()
staged=ROOT/'build/display055-gop-source'
if staged.exists():
    record=json.loads((staged/'source055.json').read_text());upstream=Path(record['upstream'])
else:
    shutil.copytree(upstream,staged,ignore=shutil.ignore_patterns('.git','__pycache__'))
text=(upstream/'NativeLegacyDisplay.cpp').read_text()
require(any(token.rsplit(',',1)[-1].endswith('/build/adreno840/libAdreno840.a')
            for token in os.environ.get('XNU_EXTRA_LD_ARCHIVES','').split()),
        'GPU integration requires the declared A840 fence/trace archive')
# Keep the SM8550 DPU absent; only selected A840 owns fences/trace.
absent=['native_ufs_dpu_map','native_ufs_dpu_state']
for name in absent:
    pattern=re.compile(r'^extern "C"[^\n;]*\b'+name+r'\b[^\n;]*__attribute__\(\(weak_import\)\);$',re.M)
    require(len(pattern.findall(text))==1,'Exact optional display declaration: '+name)
    text=pattern.sub(lambda match:match.group()+'\n#define '+name+' (*(__typeof__(&'+name+'))0) /* No selected hardware provider */',text)
# u040: Default 120Hz FIXED vsync (sheng-vsync=120 + sheng-vsync-fixed=1 so ProMotion never drops to 24Hz),
# lock-free ring0 GPU fence wait (zero glass flicker), 6-slot cached kIOMapCopybackCache IOMemoryMap*,
# AND async kernel copy worker + sheng-early-retire=1 on CPU scanout path (offloads wait/flush/copy off IOMFB workloop!).
vsync_anchor = 'unsigned hz=0;PE_parse_boot_argn("sheng-vsync",&hz,sizeof(hz));return hz;'
require(vsync_anchor in text, 'NativeLegacyDisplay.cpp sheng-vsync anchor')
text = text.replace(
    vsync_anchor,
    'unsigned hz=120;PE_parse_boot_argn("sheng-vsync",&hz,sizeof(hz));return hz;',
    1,
)
fixed_anchor = 'unsigned locked=0;PE_parse_boot_argn("sheng-vsync-fixed",&locked,sizeof(locked));'
require(fixed_anchor in text, 'NativeLegacyDisplay.cpp sheng-vsync-fixed anchor')
text = text.replace(
    fixed_anchor,
    'unsigned locked=1;PE_parse_boot_argn("sheng-vsync-fixed",&locked,sizeof(locked));',
    1,
)
# T7-K1: Phase-lock NativeLegacyDisplay::armVsync() and vsyncTick() to SM8850 DPU INTF1 hardware scanline PLL.
arm_vsync_anchor = '        vsyncArmed=true;vsyncNext=mach_absolute_time()+vsyncInterval;'
require(arm_vsync_anchor in text, 'NativeLegacyDisplay.cpp armVsync anchor')
text = text.replace(
    arm_vsync_anchor,
    '        vsyncArmed=true;{const uint64_t now=mach_absolute_time();uint64_t hwNext=0,hwPer=0;'
    'if(nezha_dpu_direct_next_vsync(now,0,&hwNext,&hwPer)){vsyncNext=hwNext;if(hwPer)vsyncInterval=hwPer;}'
    'else vsyncNext=now+vsyncInterval;}',
    1,
)
tick_vsync_anchor = '        vsyncNext+=vsyncInterval;\n        if(vsyncNext<=now){vsyncNext=now+vsyncInterval;native_legacy_vsync_observed(3,vsyncHz);}'
require(tick_vsync_anchor in text, 'NativeLegacyDisplay.cpp vsyncTick anchor')
text = text.replace(
    tick_vsync_anchor,
    '        {uint64_t hwNext=0,hwPer=0;'
    'if(nezha_dpu_direct_next_vsync(now,vsyncNext,&hwNext,&hwPer)){vsyncNext=hwNext;if(hwPer)vsyncInterval=hwPer;}'
    'else{vsyncNext+=vsyncInterval;if(vsyncNext<=now){vsyncNext=now+vsyncInterval;native_legacy_vsync_observed(3,vsyncHz);}}}',
    1,
)
decl_anchor = 'extern "C" bool native_legacy_gpu_offer('
require(decl_anchor in text, 'NativeLegacyDisplay.cpp gpu_offer decl')
text = text.replace(
    decl_anchor,
    '#include <kern/thread.h>\n'
    'extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t continuation,void *parameter,integer_t priority,thread_t *new_thread);\n'
    'extern "C" bool native_adreno_ring0_fences(uint32_t *submitted,uint32_t *retired);\n'
    'extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired);\n'
    'extern "C" void native_adreno_set_fence_wake(void (*fn)(void *),void *cookie) __attribute__((weak_import));\n'
    'extern "C" bool nezha_dpu_direct_want(uint32_t w,uint32_t h,uint64_t stride);\n'
    'extern "C" bool nezha_dpu_direct_show(IOMemoryDescriptor *mem,uint32_t w,uint32_t h,uint64_t stride);\n'
    'extern "C" void nezha_dpu_direct_off(void);\n'
    'extern "C" uint32_t nezha_dpu_direct_remaps(void);\n'
    'extern "C" void nezha_dpu_direct_begin_flip(void);\n'
    'extern "C" void nezha_dpu_direct_end_flip(void);\n'
    'extern "C" bool nezha_dpu_direct_next_vsync(uint64_t now,uint64_t prev_vsync,uint64_t *next_out,uint64_t *period_out);\n'
    'extern "C" IOReturn native_legacy_surface_inc_use(OSObject *surface);\n'
    'extern "C" void native_legacy_surface_dec_use(OSObject *surface);\n' + decl_anchor,
    1,
)
member_anchor = '    void *shadow=nullptr;uint64_t shadowBytes=0;bool shadowValid=false;'
require(member_anchor in text, 'NativeLegacyDisplay.cpp shadow member anchor')
cache_members = """    struct CpuMapSlot { IOMemoryDescriptor *mem; IOMemoryMap *map; uint64_t used; };
    CpuMapSlot cpuMaps[6]={};uint64_t cpuMapTick=0;uint32_t cpuCopySeq=0;
    IOLock *cpuCopyLock=nullptr, *cpuFenceLock=nullptr;
    uint32_t cpuFenceWakeSeq=0;
    bool bootMappingWc=false;
    uint32_t colorRemapMode=0;
    bool cpuCopyWorkerStarted=false, cpuCopyWorkerAlive=false, cpuCopyStop=false, cpuCopyPending=false, asyncCpuDirectFlip=false;
    static void cpuFenceWakeCb(void *cookie) {
        auto *self=static_cast<NativeLegacyDisplay *>(cookie);
        if(!self || !self->cpuFenceLock) return;
        IOLockLock(self->cpuFenceLock);
        self->cpuFenceWakeSeq=self->cpuFenceWakeSeq+1u;
        IOLockWakeup(self->cpuFenceLock,&self->cpuFenceWakeSeq,true);
        IOLockUnlock(self->cpuFenceLock);
    }
    static bool copyPixelsFast(bool wc, IOMemoryMap *dstMap, uint64_t dstRow, uint64_t srcAddr, uint64_t srcBytes, uint64_t srcStride, uint32_t w, uint32_t h) {
        if(!dstMap || !dstMap->getVirtualAddress() || !srcAddr) return false;
        if(!native_legacy_copy_layout(reinterpret_cast<volatile void *>(dstMap->getVirtualAddress()),
            dstMap->getLength(),dstRow,reinterpret_cast<const void *>(srcAddr),srcBytes,srcStride,w,h)) return false;
        if(wc) {
            unsigned char *dst=reinterpret_cast<unsigned char *>(dstMap->getVirtualAddress());
            const unsigned char *src=reinterpret_cast<const unsigned char *>(srcAddr);
            const size_t rowBytes=(size_t)w*4u;
            if(dstRow==srcStride && dstRow==rowBytes) {
                memcpy(dst,src,rowBytes*(size_t)h);
            } else {
                for(uint32_t row=0;row<h;++row)
                    memcpy(dst+(uint64_t)row*dstRow,src+(uint64_t)row*srcStride,rowBytes);
            }
            return true;
        }
        return native_legacy_copy_pixels(reinterpret_cast<volatile void *>(dstMap->getVirtualAddress()),
            dstMap->getLength(),dstRow,reinterpret_cast<const void *>(srcAddr),srcBytes,srcStride,w,h)!=0;
    }
    IOMemoryDescriptor *asyncCpuMem=nullptr;
    OSObject *asyncCpuSurf=nullptr, *dpuShownSurf=nullptr;
    uint64_t asyncCpuStride=0, asyncCpuAlloc=0, asyncCpuLength=0, asyncCpuDstRow=0;
    uint32_t asyncCpuW=0, asyncCpuH=0, asyncCpuTargetSub=0;
    const OriginalLegacySwapRequest *asyncCpuReq=nullptr;
    bool asyncCpuRetired=false, dpuMapsDropped=false;
    uint32_t dpuFenceTimeouts=0, dpuPinOk=0, dpuPinFail=0;
    void dropCpuMaps() {
        for(auto &e: cpuMaps) { OSSafeReleaseNULL(e.map); OSSafeReleaseNULL(e.mem); e.used=0; }
    }
    void stopCpuCopyWorker() {
        if(&native_adreno_set_fence_wake) native_adreno_set_fence_wake(nullptr,nullptr);
        if(!cpuCopyLock) return;
        IOLockLock(cpuCopyLock);
        cpuCopyStop=true;
        IOLockWakeup(cpuCopyLock,&cpuCopyPending,false);
        IOLockUnlock(cpuCopyLock);
        if(cpuFenceLock) {
            IOLockLock(cpuFenceLock);
            cpuFenceWakeSeq=cpuFenceWakeSeq+1u;
            IOLockWakeup(cpuFenceLock,&cpuFenceWakeSeq,false);
            IOLockUnlock(cpuFenceLock);
        }
        for(unsigned i=0;i<500 && cpuCopyWorkerAlive;++i) IOSleep(1);
        OSObject *dropNext=nullptr, *dropShown=nullptr;
        IOLockLock(cpuCopyLock);
        OSSafeReleaseNULL(asyncCpuMem);
        dropNext=asyncCpuSurf; asyncCpuSurf=nullptr;
        dropShown=dpuShownSurf; dpuShownSurf=nullptr;
        cpuCopyPending=false;
        IOLockUnlock(cpuCopyLock);
        if(dropNext){native_legacy_surface_dec_use(dropNext);dropNext->release();}
        if(dropShown){native_legacy_surface_dec_use(dropShown);dropShown->release();}
        IOLockFree(cpuCopyLock);
        cpuCopyLock=nullptr;
        if(cpuFenceLock) { IOLockFree(cpuFenceLock); cpuFenceLock=nullptr; }
        cpuCopyWorkerStarted=false;
    }
    IOMemoryMap *acquireCopybackMap(IOMemoryDescriptor *mem, bool *hitOut) {
        if(!mem) return nullptr;
        for(auto &e: cpuMaps) {
            if(e.mem==mem && e.map) {
                e.used=++cpuMapTick;
                if(hitOut) *hitOut=true;
                e.map->retain();
                return e.map;
            }
        }
        if(hitOut) *hitOut=false;
        IOMemoryMap *m=mem->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);
        if(!m) return nullptr;
        unsigned best=0;
        for(unsigned i=1;i<6;++i) {
            if(!cpuMaps[i].map || (cpuMaps[best].map && cpuMaps[i].used<cpuMaps[best].used)) best=i;
        }
        OSSafeReleaseNULL(cpuMaps[best].map);
        OSSafeReleaseNULL(cpuMaps[best].mem);
        mem->retain(); m->retain();
        cpuMaps[best]={mem,m,++cpuMapTick};
        return m;
    }
    void finishAsyncCpuSwap(int status, bool directHit=false) {
        if(directHit && !dpuMapsDropped) { dpuMapsDropped=true; dropCpuMaps(); }
        const OriginalLegacySwapRequest *req=asyncCpuReq;
        if(!req) return;
        asyncCpuReq=nullptr;
        if(asyncCpuRetired) {
            asyncCpuRetired=false;
            if(status==0) native_legacy_transfer_observed(kIOReturnSuccess,req,asyncCpuLength);
            transferred=false;
            kickSwapQueue();
            return;
        }
        if(status==0) {
            native_legacy_transfer_observed(kIOReturnSuccess,req,asyncCpuLength);
            finishTransfer(req,true);
            return;
        }
        transferred=false;
        kickSwapQueue();
    }
    static void cpuCopyThreadEntry(void *param, wait_result_t) {
        static_cast<NativeLegacyDisplay *>(param)->cpuCopyThreadLoop();
    }
    void cpuCopyThreadLoop() {
        for(;;) {
            IOLockLock(cpuCopyLock);
            while(!cpuCopyPending && !cpuCopyStop) {
                IOLockSleep(cpuCopyLock,&cpuCopyPending,THREAD_UNINT);
            }
            if(cpuCopyStop) {
                cpuCopyWorkerAlive=false;
                IOLockUnlock(cpuCopyLock);
                return;
            }
            IOMemoryDescriptor *mem=asyncCpuMem; asyncCpuMem=nullptr;
            OSObject *nextSurf=asyncCpuSurf; asyncCpuSurf=nullptr;
            const uint64_t srcStride=asyncCpuStride, alloc=asyncCpuAlloc, len=asyncCpuLength, dstRow=asyncCpuDstRow;
            const uint32_t w=asyncCpuW, h=asyncCpuH, targetSub=asyncCpuTargetSub;
            const bool wasDirectFlip=asyncCpuDirectFlip; asyncCpuDirectFlip=false;
            cpuCopyPending=false;
            IOLockUnlock(cpuCopyLock);

            int status=-1;
            uint64_t tFence0=mach_absolute_time(), tFence1=tFence0;
            uint32_t logSub=targetSub, logRet=0u;
            {
                uint32_t curSub=0u, gpuRet=0u;
                bool ok=native_adreno_ring0_fences(&curSub,&gpuRet);
                if(!ok) ok=native_adreno_fences(&curSub,&gpuRet);
                logRet=gpuRet;
                if(ok && targetSub!=0u && (int32_t)(targetSub-gpuRet)>0) {
                    uint64_t waitLimit=0u, stepTick=0u;
                    nanoseconds_to_absolutetime(250000000ULL,&waitLimit);
                    nanoseconds_to_absolutetime(1000000ULL,&stepTick);
                    const uint64_t hardDeadline=tFence0+waitLimit;
                    // Short 150us fast poll for already-finishing frames, then 0%-CPU GPU-IRQ sleep!
                    for(unsigned fast=0; fast<6u && (int32_t)(targetSub-gpuRet)>0; ++fast) {
                        IODelay(25u);
                        bool rok=native_adreno_ring0_fences(&curSub,&gpuRet);
                        if(!rok) rok=native_adreno_fences(&curSub,&gpuRet);
                        if(!rok) break;
                    }
                    while((int32_t)(targetSub-gpuRet)>0 && !cpuCopyStop) {
                        const uint64_t nowT=mach_absolute_time();
                        if(nowT>=hardDeadline) break;
                        if(cpuFenceLock) {
                            const uint64_t stepEnd=(nowT+stepTick<hardDeadline)?(nowT+stepTick):hardDeadline;
                            IOLockLock(cpuFenceLock);
                            // Re-check fence under wake lock before sleeping so no IRQ edge is lost
                            bool rok=native_adreno_ring0_fences(&curSub,&gpuRet);
                            if(!rok) rok=native_adreno_fences(&curSub,&gpuRet);
                            if(rok && (int32_t)(targetSub-gpuRet)>0 && !cpuCopyStop) {
                                (void)IOLockSleepDeadline(cpuFenceLock,&cpuFenceWakeSeq,stepEnd,THREAD_UNINT);
                            }
                            IOLockUnlock(cpuFenceLock);
                        } else {
                            IOSleep(1);
                        }
                        bool rok=native_adreno_ring0_fences(&curSub,&gpuRet);
                        if(!rok) rok=native_adreno_fences(&curSub,&gpuRet);
                        if(!rok) break;
                    }
                    logRet=gpuRet;
                    if((int32_t)(targetSub-gpuRet)>0) {
                        const uint32_t to=++dpuFenceTimeouts;
                        if(to<=5u) IOLog("NEZHA DPU DIRECT: fence timeout #%u sub=%u ret=%u\\n", to, targetSub, gpuRet);
                    }
                    __asm__ volatile("dsb sy" ::: "memory");
                }
                tFence1=mach_absolute_time();
            }
            bool cpuMapHit=false, dpuDirectHit=false;
            uint64_t tMap0=tFence1, tMap1=tFence1, tFlush0=tFence1, tFlush1=tFence1, tCopy1=tFence1;
            if(mem && nezha_dpu_direct_want(w,h,srcStride) && nezha_dpu_direct_show(mem,w,h,srcStride)) {
                dpuDirectHit=true;
                status=0;
                tCopy1=mach_absolute_time();
            }
            if(wasDirectFlip) nezha_dpu_direct_end_flip();
            /* T6-K1: DPU hardware has now latched the new buffer (or fallen back). Release the PREVIOUS
             * on-screen IOSurface useCount so QuartzCore can recycle it without ever overwriting live scanout! */
            if(dpuDirectHit) {
                OSObject *prevSurf=dpuShownSurf;
                dpuShownSurf=nextSurf;
                nextSurf=nullptr;
                if(prevSurf){native_legacy_surface_dec_use(prevSurf);prevSurf->release();}
            } else {
                if(nextSurf){native_legacy_surface_dec_use(nextSurf);nextSurf->release();nextSurf=nullptr;}
                if(dpuShownSurf){native_legacy_surface_dec_use(dpuShownSurf);dpuShownSurf->release();dpuShownSurf=nullptr;}
            }
            IOMemoryMap *source=(!dpuDirectHit && mem) ? acquireCopybackMap(mem,&cpuMapHit) : nullptr;
            if(!dpuDirectHit) { tMap1=mach_absolute_time(); tFlush0=tMap1; tFlush1=tMap1; tCopy1=tMap1; }
            if(source && source->getVirtualAddress() && source->getLength()>=alloc && bootMapping && bootMapping->getVirtualAddress()) {
                const uint64_t srcBytes=source->getLength();
                const uint64_t srcAddr=source->getVirtualAddress();
                if(native_legacy_copy_layout(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                    bootMapping->getLength(),dstRow,reinterpret_cast<const void *>(srcAddr),
                    srcBytes,srcStride,w,h)) {
                    tFlush0=mach_absolute_time();
                    static int noFlushCfg=-1;
                    if(noFlushCfg<0){unsigned v=0;PE_parse_boot_argn("sheng-fb-no-flush",&v,sizeof v);noFlushCfg=(v==1)?1:0;}
                    if(!noFlushCfg || !cpuMapHit) {
                        flush_dcache64((addr64_t)srcAddr,(unsigned)srcBytes,false);
                    }
                    tFlush1=mach_absolute_time();
                    uint64_t copyStart;__asm__ volatile("isb; mrs %0, cntpct_el0":"=r"(copyStart));
                    if(copyPixelsFast(bootMappingWc,bootMapping,dstRow,srcAddr,srcBytes,srcStride,w,h)) {
                        __asm__ volatile("dsb sy" ::: "memory");
                        uint64_t copyEnd;__asm__ volatile("isb; mrs %0, cntpct_el0":"=r"(copyEnd));
                        native_legacy_copy_timing_observed(copyEnd-copyStart,len);
                        status=0;
                    }
                    tCopy1=mach_absolute_time();
                }
            }
            OSSafeReleaseNULL(source);
            OSSafeReleaseNULL(mem);
            const uint32_t cseq=++cpuCopySeq;
            if(!dpuDirectHit && (cseq<=36u || (cseq%200u)==0u)) {
                uint64_t wNs=0, mNs=0, fNs=0, cNs=0;
                absolutetime_to_nanoseconds(tFence1-tFence0,&wNs);
                absolutetime_to_nanoseconds(tMap1-tMap0,&mNs);
                absolutetime_to_nanoseconds(tFlush1-tFlush0,&fNs);
                absolutetime_to_nanoseconds(tCopy1-tFlush1,&cNs);
                IOLog("NEZHA DISPLAY COPY: #%u async=1 wc=%u hit=%u wait_us=%llu map_us=%llu flush_us=%llu copy_us=%llu sub=%u ret=%u irqw=%u\\n",
                      cseq, bootMappingWc?1u:0u, cpuMapHit?1u:0u, (unsigned long long)(wNs/1000ULL),
                      (unsigned long long)(mNs/1000ULL), (unsigned long long)(fNs/1000ULL),
                      (unsigned long long)(cNs/1000ULL), logSub, logRet, cpuFenceWakeSeq);
            }
            struct AsyncDoneArgs { NativeLegacyDisplay *d; int st; bool direct; } dargs={this,status,dpuDirectHit};
            IOWorkLoop *loop=getWorkLoop();
            auto doneAct=[](OSObject *,void *a0,void *,void *,void *)->IOReturn {
                auto *a=static_cast<AsyncDoneArgs *>(a0);
                a->d->finishAsyncCpuSwap(a->st, a->direct);
                return kIOReturnSuccess;
            };
            if(loop) loop->runAction(doneAct,this,&dargs);
            else finishAsyncCpuSwap(status, dpuDirectHit);
        }
    }
    bool ensureCpuCopyWorker() {
        if(cpuCopyWorkerStarted) return cpuCopyLock!=nullptr && cpuCopyWorkerAlive;
        cpuCopyWorkerStarted=true;
        cpuCopyLock=IOLockAlloc();
        cpuFenceLock=IOLockAlloc();
        if(!cpuCopyLock || !cpuFenceLock) {
            if(cpuCopyLock){IOLockFree(cpuCopyLock);cpuCopyLock=nullptr;}
            if(cpuFenceLock){IOLockFree(cpuFenceLock);cpuFenceLock=nullptr;}
            return false;
        }
        cpuCopyStop=false;
        cpuCopyPending=false;
        cpuCopyWorkerAlive=true;
        if(&native_adreno_set_fence_wake) native_adreno_set_fence_wake(&cpuFenceWakeCb,this);
        thread_t t=nullptr;
        if(kernel_thread_start_priority(cpuCopyThreadEntry,this,92,&t)!=KERN_SUCCESS) {
            if(&native_adreno_set_fence_wake) native_adreno_set_fence_wake(nullptr,nullptr);
            cpuCopyWorkerAlive=false;
            IOLockFree(cpuCopyLock); cpuCopyLock=nullptr;
            IOLockFree(cpuFenceLock); cpuFenceLock=nullptr;
            return false;
        }
        if(t) thread_deallocate(t);
        return true;
    }"""
text = text.replace(member_anchor, member_anchor + '\n' + cache_members, 1)

free_anchor = 'void free() override {stopVsync();'
require(free_anchor in text, 'NativeLegacyDisplay.cpp free anchor')
text = text.replace(free_anchor, 'void free() override {nezha_dpu_direct_off();stopCpuCopyWorker();dropCpuMaps();stopVsync();', 1)
text, n_stop = re.subn(r'(void stop\(IOService \*provider\) override \{\s*)stopVsync\(\);', r'\1nezha_dpu_direct_off();stopCpuCopyWorker();dropCpuMaps();stopVsync();', text, count=1)
require(n_stop == 1, 'NativeLegacyDisplay.cpp stop anchor')

dot_pitch_anchor = '    IOReturn getDotPitch(uint32_t *pitch) override {'
require(dot_pitch_anchor in text, 'NativeLegacyDisplay.cpp getDotPitch anchor')
color_remap_methods = '''    // kIOMFBColorRemapModeNormal (0): returning base sentinel 6 / unsupported disables
    // QuartzCore GPU clone copy (Screen Recording) on virtual displays.
    IOReturn setColorRemapMode(uint32_t mode) override {colorRemapMode=mode;return kIOReturnSuccess;}
    IOReturn getColorRemapMode(uint32_t *mode) override {if(!mode)return kIOReturnBadArgument;*mode=colorRemapMode;return kIOReturnSuccess;}
'''
text = text.replace(dot_pitch_anchor, color_remap_methods + dot_pitch_anchor, 1)

copy_anchor = '        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);'
require(copy_anchor in text, 'NativeLegacyDisplay.cpp CPU copy anchor')
fence_and_map = """        {
            static int asyncCpuCfg=-1;
            if(asyncCpuCfg<0){unsigned v=1;PE_parse_boot_argn("sheng-fb-async-cpu",&v,sizeof v);asyncCpuCfg=(v!=0)?1:0;}
            const bool wantDirect=nezha_dpu_direct_want(width,height,sourceStride);
            if(asyncCpuCfg && (wantDirect || scanBudget==0u) && ensureCpuCopyWorker()) {
                if(!native_legacy_prepare_scanout()) {
                    native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
                }
                uint32_t gpuSub=0u, gpuRet=0u;
                bool ok=native_adreno_ring0_fences(&gpuSub,&gpuRet);
                if(!ok) native_adreno_fences(&gpuSub,&gpuRet);
                native_legacy_swap_stage(1);
                shadowValid=false;
                transferred=true;
                asyncCpuReq=request;
                asyncCpuLength=length;
                asyncCpuRetired=false;
                static int dpuTripleCfg=-1, dpuPinUseCfg=-1;
                if(dpuTripleCfg<0){unsigned v=1u;PE_parse_boot_argn("nezha-dpu-triple",&v,sizeof v);dpuTripleCfg=(v!=0u)?1:0;}
                if(dpuPinUseCfg<0){unsigned v=0u;PE_parse_boot_argn("nezha-dpu-pin-use",&v,sizeof v);dpuPinUseCfg=(v!=0u)?1:0;}
                OSObject *pinnedSurf=nullptr;
                if(wantDirect && dpuPinUseCfg && surface) {
                    surface->retain();
                    if(native_legacy_surface_inc_use(surface)==kIOReturnSuccess) {
                        pinnedSurf=surface;
                        const uint32_t okc=++dpuPinOk;
                        if(okc==10u || (okc%2000u)==0u) {
                            IOLog("NEZHA DPU PIN: ok=%u fail=%u remaps=%u\\n", okc, dpuPinFail, nezha_dpu_direct_remaps());
                        }
                    } else {
                        surface->release();
                        const uint32_t fc=++dpuPinFail;
                        if(fc<=5u) IOLog("NEZHA DPU PIN: inc_use failed #%u\\n", fc);
                    }
                }
                if(wantDirect) nezha_dpu_direct_begin_flip();
                /* T6-K1: With IOSurface useCount pinned on both shown B0 and in-flight B1, allow early-retire
                 * from remaps>=1 so QuartzCore immediately allocates and renders into free 3rd buffer B2 (dpuw~=0). */
                const uint32_t minRemaps=(pinnedSurf!=nullptr)?1u:3u;
                const bool allowEarly=!wantDirect || (dpuTripleCfg && nezha_dpu_direct_remaps()>=minRemaps);
                unsigned early=1;PE_parse_boot_argn("sheng-early-retire",&early,sizeof(early));
                if(allowEarly && early==1 && retireSwap(request,true)) {
                    asyncCpuRetired=true;native_legacy_early_retires=native_legacy_early_retires+1;
                }
                memory->retain();
                OSObject *staleSurf=nullptr;
                IOLockLock(cpuCopyLock);
                OSSafeReleaseNULL(asyncCpuMem);
                staleSurf=asyncCpuSurf;
                asyncCpuSurf=pinnedSurf;
                asyncCpuMem=memory;
                asyncCpuStride=sourceStride;
                asyncCpuAlloc=allocation;
                asyncCpuW=width;
                asyncCpuH=height;
                asyncCpuDstRow=video.v_rowBytes;
                asyncCpuTargetSub=gpuSub;
                asyncCpuDirectFlip=wantDirect;
                cpuCopyPending=true;
                IOLockWakeup(cpuCopyLock,&cpuCopyPending,true);
                IOLockUnlock(cpuCopyLock);
                if(staleSurf){native_legacy_surface_dec_use(staleSurf);staleSurf->release();}
                return;
            }
        }
        uint64_t tFence0=mach_absolute_time(), tFence1=tFence0;
        uint32_t logSub=0u, logRet=0u;
        {
            uint32_t gpuSub = 0u, gpuRet = 0u;
            bool ok = native_adreno_ring0_fences(&gpuSub, &gpuRet);
            if (!ok) ok = native_adreno_fences(&gpuSub, &gpuRet);
            logSub = gpuSub; logRet = gpuRet;
            if (ok && gpuSub != 0u && (int32_t)(gpuSub - gpuRet) > 0) {
                uint64_t waitLimit = 0u, fastSpinLimit = 0u;
                nanoseconds_to_absolutetime(100000000ULL, &waitLimit);
                nanoseconds_to_absolutetime(2000000ULL, &fastSpinLimit);
                while ((int32_t)(gpuSub - gpuRet) > 0) {
                    uint64_t elapsed = mach_absolute_time() - tFence0;
                    if (elapsed >= waitLimit) break;
                    IODelay(elapsed < fastSpinLimit ? 50u : 150u);
                    uint32_t curSub = 0u;
                    bool rok = native_adreno_ring0_fences(&curSub, &gpuRet);
                    if (!rok) rok = native_adreno_fences(&curSub, &gpuRet);
                    if (!rok) break;
                }
                logRet = gpuRet;
                __asm__ volatile("dsb sy" ::: "memory");
            }
            tFence1 = mach_absolute_time();
        }
        bool cpuMapHit=false;
        uint64_t tMap0=tFence1;
        IOMemoryMap *source=acquireCopybackMap(memory,&cpuMapHit);
        uint64_t tMap1=mach_absolute_time();"""
text = text.replace(copy_anchor, fence_and_map, 1)

flush_anchor = '        flush_dcache64((addr64_t)sourceAddress,(unsigned)sourceBytes,false);'
require(flush_anchor in text, 'NativeLegacyDisplay.cpp flush_dcache64 anchor')
flush_replace = """        uint64_t tFlush0=mach_absolute_time();
        static int noFlushCfg=-1;
        if(noFlushCfg<0){unsigned v=0;PE_parse_boot_argn("sheng-fb-no-flush",&v,sizeof v);noFlushCfg=(v==1)?1:0;}
        if(!noFlushCfg || !cpuMapHit) {
            flush_dcache64((addr64_t)sourceAddress,(unsigned)sourceBytes,false);
        }
        uint64_t tFlush1=mach_absolute_time();
        const uint32_t cseq=++cpuCopySeq;
        if(cseq<=8u || (cseq%200u)==0u) {
            uint64_t wNs=0, mNs=0, fNs=0;
            absolutetime_to_nanoseconds(tFence1-tFence0,&wNs);
            absolutetime_to_nanoseconds(tMap1-tMap0,&mNs);
            absolutetime_to_nanoseconds(tFlush1-tFlush0,&fNs);
            IOLog("NEZHA DISPLAY COPY: #%u async=0 hit=%u wait_us=%llu map_us=%llu flush_us=%llu sub=%u ret=%u\\n",
                  cseq, cpuMapHit?1u:0u, (unsigned long long)(wNs/1000ULL),
                  (unsigned long long)(mNs/1000ULL), (unsigned long long)(fNs/1000ULL),
                  logSub, logRet);
        }"""
text = text.replace(flush_anchor, flush_replace, 1)

wc_map_anchor = '        IOMemoryMap *mapping=provider->mapDeviceMemoryWithIndex(0,kIOMapInhibitCache);'
require(text.count(wc_map_anchor) == 1, 'NativeLegacyDisplay.cpp bootMapping mapDeviceMemoryWithIndex anchor')
text = text.replace(
    wc_map_anchor,
    '        unsigned nezhaWc=1;PE_parse_boot_argn("nezha-fb-wc",&nezhaWc,sizeof(nezhaWc));\n'
    '        bootMappingWc=(nezhaWc!=0);\n'
    '        IOMemoryMap *mapping=provider->mapDeviceMemoryWithIndex(0,bootMappingWc?kIOMapWriteCombineCache:kIOMapInhibitCache);',
    1,
)

text, n_sync_copy = re.subn(
    r'if\(!native_legacy_copy_pixels\(reinterpret_cast<volatile void \*>\(bootMapping->getVirtualAddress\(\)\),[^;{}]*?,width,height\)\)\s*\{',
    'if(!copyPixelsFast(bootMappingWc,bootMapping,video.v_rowBytes,source->getVirtualAddress(),source->getLength(),sourceStride,width,height)) {',
    text,
    count=1,
)
offer_anchor = 'if(!gpuBypass && native_legacy_gpu_offer('
require(offer_anchor in text, 'NativeLegacyDisplay.cpp native_legacy_gpu_offer call anchor')
text = text.replace(
    offer_anchor,
    'if(!gpuBypass && !nezha_dpu_direct_want(width,height,sourceStride) && native_legacy_gpu_offer(',
    1,
)
print(f'NativeLegacyDisplay.cpp sync copyPixelsFast replacements: {n_sync_copy}')
(staged/'NativeLegacyDisplay.cpp').write_text(text)
# T11.4: Default sheng-fb-gpu=1 on A840 (opt-out sheng-fb-gpu=0 without overflowing 1021/1023B unixnu.toml args),
# export native_gop_handoff_abandon() for clean 0x4148 client teardown, and log throttled NEZHA GOP GPU stats.
ngp_text = (upstream/'NativeGOPPresenter.cpp').read_text()
ngp_gpu_anchor = '{unsigned v=0;PE_parse_boot_argn("sheng-fb-gpu",&v,sizeof v);gpuMode=(v==1);}'
require(ngp_gpu_anchor in ngp_text, 'NativeGOPPresenter.cpp sheng-fb-gpu anchor')
ngp_text = ngp_text.replace(
    ngp_gpu_anchor,
    '{unsigned v=1;PE_parse_boot_argn("sheng-fb-gpu",&v,sizeof v);gpuMode=(v==1);}',
    1,
)
ngp_ready_anchor = 'online=true;native_gop_ready=1;if(gpuMode)gHandoff=this;registerService();return true;'
require(ngp_ready_anchor in ngp_text, 'NativeGOPPresenter.cpp ready anchor')
ngp_text = ngp_text.replace(
    ngp_ready_anchor,
    'online=true;native_gop_ready=1;if(gpuMode){gHandoff=this;'
    'IOLog("NEZHA GOP GPU: ready %llux%llu stride=%llu bytes=%llu\\n",'
    '(unsigned long long)mode.width,(unsigned long long)mode.height,'
    '(unsigned long long)mode.stride,(unsigned long long)mode.bytes);}'
    'registerService();return true;',
    1,
)
ngp_comp_anchor = '    else native_gop_gpu_completions=native_gop_gpu_completions+1;'
require(ngp_comp_anchor in ngp_text, 'NativeGOPPresenter.cpp completion anchor')
ngp_text = ngp_text.replace(
    ngp_comp_anchor,
    '    else {const uint64_t ok=native_gop_gpu_completions+1;native_gop_gpu_completions=ok;'
    'if(ok==1||ok==10||ok==50||(ok%200u)==0u)'
    'IOLog("NEZHA GOP GPU: ok=%llu fail=%llu aband=%llu offers=%llu\\n",'
    '(unsigned long long)ok,(unsigned long long)native_gop_gpu_failures,'
    '(unsigned long long)native_gop_gpu_abandoned,(unsigned long long)native_gop_gpu_offers);}',
    1,
)
ngp_abandon_decl = '    void abandonSwap();'
require(ngp_abandon_decl in ngp_text, 'NativeGOPPresenter.cpp abandonSwap decl')
ngp_text = ngp_text.replace(ngp_abandon_decl, 'public:\n    void abandonSwap();\nprivate:', 1)
ngp_mem_anchor = 'extern "C" IOMemoryDescriptor *native_gop_handoff_memory(void) {return NativeGOPPresenter::handoffMemory();}'
require(ngp_mem_anchor in ngp_text, 'NativeGOPPresenter.cpp handoffMemory anchor')
ngp_text = ngp_text.replace(
    ngp_mem_anchor,
    ngp_mem_anchor + '\nextern "C" void native_gop_handoff_abandon(void) {if(NativeGOPPresenter *p=gHandoff)p->abandonSwap();}',
    1,
)
(staged/'NativeGOPPresenter.cpp').write_text(ngp_text)
(staged/'source055.json').write_text(json.dumps(dict(upstream=str(upstream),original_source_sha256=sha(upstream/'NativeLegacyDisplay.cpp'),absent_optional_providers=absent),indent=2))
link=ROOT/'drivers/GopFramebuffer';require(link.is_symlink(),'Format2 generated GOP module symlink');link.unlink();link.symlink_to(staged,target_is_directory=True)

print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'], text=True), end='')



def macho(data):
    """Load commands, segments and sections of an arm64e relocatable object."""
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'arm64 Mach-O object')
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({'name': data[at:at + 16].rstrip(b'\0').decode(), 'va': va, 'size': length,
                                 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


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
entries = {}
for segment in image['segments']:
    for sec in segment['sections']:
        if sec['va'] <= vtable < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', raw, sec['command_offset'] + 56)
            for i in range(rc):
                offset, bits = struct.unpack_from('<2I', raw, ro + i * 8)
                # extern, 8 bytes, ARM64_RELOC_AUTHENTICATED_POINTER
                if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                    word = struct.unpack_from('<Q', raw, sec['fileoff'] + offset)[0]
                    entries[sec['va'] + offset] = (symbols[bits & 0xffffff][0], word)
compiled = [entries.get(vtable + 16 + i * 8) for i in range(len(slots))]
require(all(compiled) and vtable + 16 + len(slots) * 8 not in entries, f'Exact owned {len(slots)}-entry vtable')
for i, (name, word) in enumerate(compiled):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
            f'Slot {i} ({name}) signed with IA, address diversity and the original diversity {slots[i][1]:#x}')
family = range(0xfffffff009a79ff0, 0xfffffff009a9d220)
bindings = {name: int(va, 16) + slide for name, va in abi['bindings'].items()}
owned, native = [], []
for i, (name, _) in enumerate(compiled):
    if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
        owned.append(i)
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure, f'No unresolved original abstract target at slot {i}')
        require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide, 'One original address per name')
        bindings[name] = slots[i][0] + slide
    else:
        require(i < 168 and slots[i][0] not in family, f'Slot {i} ({name}) is inherited unchanged by the original family')
        native.append(i)
require(pure <= set(owned), 'Every original abstract slot is implemented by the owned backend')
undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(undefined <= set(bindings), 'Every original-class import is bound: ' + ', '.join(sorted(undefined - set(bindings))))

asm = OUT / 'original-bindings.S'
# Absolute symbols get no fixup: a pointer to one is neither signed nor moved. Every original function is therefore reached through
# an owned stub in kernel text (the vtable signs and moves it like any native code), whose branch lands on the original. Data
# symbols are reached through GOT entries, which keep their absolute value.
DATA = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
text, addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(bindings.items()):
    target = f'{va:#x}'
    if name in DATA:
        # Reached through GOT entries: plain pointers that the emitter does not move.
        addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        # The absolute target lives in the other object, so the branch stays a relocation the linker resolves.
        addresses += f'.globl {name}.original\n.set {name}.original, {target}\n'
        text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
asm.write_text(text)
(OUT / 'original-addresses.S').write_text(addresses)
sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', asm, '-o', OUT / 'original-bindings.o'])
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / 'original-addresses.S', '-o', OUT / 'original-addresses.o'])
llvm = Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'
late = OUT / 'NativeLegacyDisplay.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp', obj, late])

# The board probe and the owned support code, compiled with the kernel's own C++ flags.
r = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
source = ROOT / 'kits/nezha/LegacyDisplayProbe.cpp'


def compile_cpp(src, dst, extra=()):
    cmd, args, i = [], r['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == r['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
            '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion', '-I', str(ROOT / '.cache/xnu-work/osfmk'), *extra]
    run(cmd, cwd=r['directory'])


def compile_c(src, dst, recipe='osfmk/DEVELOPMENT/startup.o.json'):
    """A C board core with the flags of one kernel C file (osfmk for the cores, bsd for the VFS readers)."""
    rc = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837' / recipe).read_text().strip().rstrip(','))
    cmd, args, i = [], rc['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == rc['file']:
            cmd.append(str(src))
        elif value in ('-o', '-MF', '-MT', '-MJ'):
            if value == '-o':
                cmd += ['-o', str(dst)]
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Wall', '-Wextra', '-Werror', '-mgeneral-regs-only', '-I', str(ROOT / '.cache/xnu-work/osfmk'), '-I', str(ROOT / 'kits/nezha')]
    run(cmd, cwd=rc['directory'])


compile_cpp(source, OUT / 'LegacyDisplayProbe.o', ['-I', str(ROOT / 'drivers/GopFramebuffer')])
support = OUT / 'LegacyDisplaySupport27.cpp'
support.write_text('''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by build-gop-legacy-display-27.py. The iPadOS 27 IOSurface has no allocation-size getter: bound the copy by the
// surface's memory descriptor instead. Board probes not yet built for iPadOS 27 start nothing.
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+4095)&~uint64_t(4095);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"};
    const uint64_t values[]={width,height,stride,4,0x42475241,bytes};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){printf("sheng-fb: default surface factory failed\\n");return nullptr;}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("sheng-fb: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\\n",
           surface,status,valid,width,height,stride,bytes);
    if(!valid){surface->release();return nullptr;}
    return surface;
}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);return memory?memory->getLength():0;
}
''')
compile_cpp(support, OUT / 'LegacyDisplaySupport27.o')
# Reuse the canonical component builder and the existing explicit initializer.
compile_cpp(keystore_source, OUT / 'KeyStoreProbe.o')
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'AppleKeyStoreState'], text=True), end='')
keyevents = ROOT / 'build/apple-key-store-state'
require(initial_keyevents_object == sha(keyevents / 'NativeKeyStoreEvents.o'),
        'Ordered normal KeyStore build and Legacy rebuild selected different object bytes')
require(initial_keyevents_command == keystore_check.check_command(ROOT),
        'Ordered normal KeyStore build and Legacy rebuild selected different commands')
keyevents_late = keyevents / 'NativeKeyStoreEvents.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp',
     keyevents / 'NativeKeyStoreEvents.o', keyevents_late])
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeGOPPresenter'], text=True), end='')
gop = ROOT / 'build/native-gop-presenter'
gop_late = gop / 'NativeGOPPresenter.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeGOPPresenter.cpp',
     gop / 'NativeGOPPresenter.o', gop_late])
acm_source = ROOT / 'kits/nezha/NezhaMiniAcm.cpp'
compile_cpp(acm_source, OUT / 'NezhaMiniAcm.o')
acm_late = OUT / 'NezhaMiniAcm.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NezhaMiniAcm.cpp',
     OUT / 'NezhaMiniAcm.o', acm_late])
archive = OUT / 'libNativeLegacyDisplay.late.a'
archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', archive, late, OUT / 'original-bindings.o', OUT / 'original-addresses.o', OUT / 'LegacyDisplayProbe.o', OUT / 'LegacyDisplaySupport27.o', gop_late,
     OUT / 'KeyStoreProbe.o', keyevents_late, acm_late])
require(keystore_inputs == keystore_check.check_inputs(keystore_module, keystore_source, keystore_lock),
        'Selected KeyStore source changed during the build')
keystore_report = keystore_check.check_objects(ROOT, llvm, keystore_inputs)
keystore_report.update(initial_normal_object_sha256=initial_keyevents_object,
                       initial_normal_command_sha256=initial_keyevents_command,
                       ordered_normal_and_legacy_rebuild_identical=True)
(keyevents / 'source-report.json').write_text(json.dumps(keystore_report, indent=2) + '\n')
sources = [ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp', ROOT / 'drivers/GopFramebuffer/NativeLegacyRequest.h',
           ROOT / 'drivers/GopFramebuffer/NativeGOPPresenter.cpp', ROOT / 'drivers/GopFramebuffer/NativeGOPWire.h',
           ROOT / 'drivers/GopFramebuffer/NativeHalfCodes.h', source,
           ROOT / 'scripts' / ABI_PATH.name, keystore_source, acm_source, ROOT / 'kits/nezha/NezhaMiniAcmCore.h', ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp',
           ROOT / 'scripts' / ABI_PATH.name]
(OUT / 'build-report.json').write_text(json.dumps(dict(
    source_sha256={str(p.relative_to(ROOT)): sha(p) for p in sources}, generated_abi_sha256=sha(OUT / 'OriginalLegacyFramebufferABI.h'),
    kernelcache_sha256=abi['kernelcache_sha256'], compiled_object_sha256=sha(obj), archive_sha256=sha(archive),
    sheng_recipe_revision='69c3c6037e761e63b8c527829deaa09c6c49f6a8', original_GOP_source_sha256=sha(upstream/'NativeLegacyDisplay.cpp'), absent_optional_providers=absent, actual_BootProgress_provider_required=True, HID_nezha_input_selected=True, A840_backend_selected=True, GPU_SM8550_probes_selected=False,
    bindings={n: hex(v) for n, v in bindings.items()}, virtual_entries=len(slots), owned_entries=owned,
    inherited_native_entries=native, original_bindings='fixed-collection-addresses', original_instructions_modified=False,
    keystore=keystore_report), indent=2) + '\n')
print(f'Built the owned Legacy backend on the iPadOS 27 class: {len(owned)} owned, {len(native)} native, {len(bindings)} original bindings')
