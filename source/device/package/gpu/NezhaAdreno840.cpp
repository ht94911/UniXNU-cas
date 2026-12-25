/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A840 board backend over the maintained NativeAdreno software core. Hardware
 * setup comes from f5b0fdd; lifecycle/publication follows current sheng.
 * One attempt, one ring, CPU table switching, no implicit reset or scanout. */
extern "C" void nezha_cpu_start(void);

#include "NezhaGpuPlatform.h"
#include "NezhaGpuFirmware.h"
// NEZHA_GPU_DIAGNOSTIC_PUBLICATION_BEGIN
#include "NezhaGpuPublicationMode.h"
// NEZHA_GPU_DIAGNOSTIC_PUBLICATION_END
#include "NativeAdrenoClient.h"
#include "NativeAdrenoCpInit.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoTimer.h"
#include "NativeAdrenoUserClient.h"
#include "AdrenoPM4.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <kern/cpu_data.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "NezhaGpuPerfUsb.h"
#include "NezhaGpuBoPhases.h"

extern "C" int proc_selfpid(void);
static void nezhaGpuBoPhases(const NativeAdrenoBoTrace *trace)
{
    nezhaGpuRecordBoPhases(trace, uint32_t(proc_selfpid()),
                          thread_tid(current_thread()));
}

extern "C" IOReturn armcpu_spi_attach(uint32_t,bool,void (*)(void *),void *,uint32_t *,uint64_t *);
extern "C" IOReturn armcpu_spi_mask(uint32_t,bool);
extern "C" void native_adreno_gpu_interrupt(uint32_t status);
extern "C" IOReturn native_adreno_publish(NativeAdrenoVm *,NativeAdrenoSubmit *,NativeAdrenoRing *,
    const NativeAdrenoRingClock *,const NativeAdrenoTimer *,const NativeAdrenoAbiDeviceInfo *,uint32_t,uint32_t);
extern "C" IOReturn native_adreno_enable_preemption(NativeAdrenoRing *,const NativeAdrenoSubmit::PreemptSetup *);
extern "C" IOReturn native_adreno_check_preempt_roundtrip(uint32_t timeout_us);
extern "C" void native_adreno_set_restart(NativeAdrenoRestart restart,void *cookie);
extern "C" IOService *native_adreno_accelerator_allocate(void);
extern "C" unsigned native_adreno_accelerator_instance_size(void);
extern "C" void native_adreno_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp");
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" kern_return_t thread_terminate(thread_t);
extern "C" volatile uint32_t native_adreno_diag;
extern "C" volatile uint32_t nezha_gpu_state,nezha_gpu_level;
extern "C" char nezha_gpu_step[96];
extern "C" {
volatile uint32_t native_adreno840_stage,native_adreno840_status,native_adreno840_pixels;
volatile uint32_t native_adreno840_fence,native_adreno840_completed,native_adreno840_metal;
volatile uint32_t native_adreno840_board_error,native_adreno840_wptr_retries;
volatile uint32_t nezha_gpu_ifpc_irq_timeouts;
volatile uint32_t native_gpu_coherence[8];
volatile uint32_t native_adreno840_coherence_attempts,native_adreno840_coherence_retained;
char native_gpu_coherence_row[120];
}
extern "C" volatile uint32_t native_adreno_io_coherent;
extern "C" volatile uint32_t native_adreno_owned_coherent;
// A display may use its CPU path before any Metal renderer is discoverable.
// Once publication starts this is monotonic: a GPU failure never converts an
// unknown fence into a CPU-complete frame.
extern "C" bool native_adreno_gpu_rendering_active(void)
{
    return __atomic_load_n(&native_adreno840_metal,__ATOMIC_ACQUIRE)!=0;
}

// Reuse sheng's fresh uncached DRAM mapping, restricted to an already-owned
// IB range and one page per call. The caller holds the existing GPU gate;
// no mapping survives the read and no CPU cache line is cleaned or discarded.
extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t,vm_size_t,unsigned int);
extern "C" void ml_io_unmap(vm_offset_t,vm_size_t);
extern "C" uint64_t gPhysBase,gPhysSize;
static int readStallWords(uint64_t physical,uint32_t *out,size_t count)
{
    if(!out || !count || count>64 || (physical&3) ||
        count>(4096-size_t(physical&4095))/4 || physical<gPhysBase ||
        physical-gPhysBase>=gPhysSize || count>(gPhysSize-(physical-gPhysBase))/4)return 1;
    const vm_offset_t mapped=ml_io_map_unmappable(vm_offset_t(physical&~uint64_t(4095)),4096,0x7 /* VM_WIMG_IO */);
    if(!mapped)return 1;
    const volatile uint32_t *words=reinterpret_cast<const volatile uint32_t *>(mapped+(physical&4095));
    __asm__ volatile("dsb sy":::"memory");
    for(size_t i=0;i<count;++i)out[i]=words[i];
    __asm__ volatile("dmb oshld":::"memory");
    ml_io_unmap(mapped,4096);
    return 0;
}

namespace {
// NEZHA_GPU_DIAGNOSTIC_PUBLICATION_BEGIN
NezhaGpuPublicationMode publicationMode = NezhaGpuPublicationMode::Off;
// NEZHA_GPU_DIAGNOSTIC_PUBLICATION_END
NezhaGpuPlatform platform;
NativeAdrenoRing ring;
NativeAdrenoRing ring1;
NativeAdrenoCpInit cp;
NativeAdrenoSubmit submit;
NativeAdrenoTimer timer;
NativeAdrenoUserClient probe_core;
NativeAdrenoClient probe_wire;
NativeAdrenoAbiDeviceInfo info{};
NativeAdrenoGpuContext *context;

uint64_t nowUs(void *)
{
    uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;
}
int idle(void *) {IOSleep(1);return 0;}
const NativeAdrenoRingClock clock{nullptr,nowUs,idle};
static bool gpuKeepAlive(bool on);
int read32(void *,uint32_t reg,uint32_t *value)
{
    if(!value || !platform.gpu || reg>=platform.gpu_bytes/4)return -1;
    const bool need_oob=(nezha_gpu_platform_ifpc_armed()!=0u);
    const bool irq_safe=need_oob && !ml_get_interrupts_enabled();
    if(irq_safe) { if(!gpuKeepAlive(true))return -1; }
    else if(need_oob && nezha_gpu_platform_oob_acquire()!=0)return -1;
    *value=reinterpret_cast<volatile uint32_t *>(platform.gpu)[reg];
    __asm__ volatile("dmb oshld":::"memory");
    if(irq_safe)(void)gpuKeepAlive(false);
    else if(need_oob)nezha_gpu_platform_oob_release();
    return 0;
}
int timeRead32(void *,uint32_t reg,uint32_t *value)
{
    if(!value)return -1;
    if(platform.gmu && (reg==0x08e7u || reg==0x08e8u)) {
        /* SM8850 msm_kgsl.ko gen8_read_alwayson: GMUCX_AO_COUNTER_LO/HI (0x1f840/0x1f841) in CX;
         * reading 19.2 MHz clock from GMU CX never touches or wakes GX during IFPC. */
        const uint32_t gmu_dw=(reg==0x08e7u)?0x1f840u:0x1f841u;
        const size_t off=(size_t)gmu_dw*4u-0x37000u;
        if(off+4u<=platform.gmu_bytes) {
            *value=*reinterpret_cast<const volatile uint32_t *>(platform.gmu+off);
            __asm__ volatile("dmb oshld":::"memory");
            return 0;
        }
    }
    return read32(nullptr,reg,value);
}
int write32(void *,uint32_t reg,uint32_t value)
{
    if(!platform.gpu || reg>=platform.gpu_bytes/4)return -1;
    const bool fenced=(reg==0x807u) || (reg>=0x8c0u && reg<=0x8c8u);
    const size_t fence_offset=0x23b13u*4u-0x37000u;
    if(fenced && (!platform.gmu || fence_offset+4>platform.gmu_bytes))return -1;
    if(!fenced && nezha_gpu_platform_ifpc_armed()!=0u) {
        const bool irq_safe=!ml_get_interrupts_enabled();
        if(irq_safe) { if(!gpuKeepAlive(true))return -1; }
        else if(nezha_gpu_platform_oob_acquire()!=0)return -1;
        __asm__ volatile("dmb oshst":::"memory");
        reinterpret_cast<volatile uint32_t *>(platform.gpu)[reg]=value;
        __asm__ volatile("dsb sy":::"memory");
        if(irq_safe)(void)gpuKeepAlive(false);
        else nezha_gpu_platform_oob_release();
        return 0;
    }
    for(unsigned attempt=0;attempt<=500;++attempt) {
        __asm__ volatile("dmb oshst":::"memory");
        reinterpret_cast<volatile uint32_t *>(platform.gpu)[reg]=value;
        __asm__ volatile("dsb sy":::"memory");
        if(!fenced || !(*reinterpret_cast<volatile uint32_t *>(platform.gmu+fence_offset)&3u))return 0;
        // f5b0fdd/mainline fenced write: GMU wakes GX from IFPC and replays WPTR/preempt write (msm_kgsl.ko gen8_fenced_write).
        __atomic_fetch_add(&native_adreno840_wptr_retries,1u,__ATOMIC_RELAXED);
        IODelay(10);
    }
    return -1; // Ring poisons and retains all outstanding resources.
}
int gmuWrite32(void *,uint32_t dword_offset,uint32_t value)
{
    if(!platform.gmu)return -1;
    const uint64_t phys=0x03d00000ull+(uint64_t)dword_offset*4ull;
    if(phys<0x03d37000ull || phys+4ull>0x03d37000ull+platform.gmu_bytes)return -1;
    const size_t off=size_t(phys-0x03d37000ull);
    __asm__ volatile("dmb oshst":::"memory");
    *reinterpret_cast<volatile uint32_t *>(platform.gmu+off)=value;
    __asm__ volatile("dsb sy":::"memory");
    return 0;
}
int barrier(void *) {__asm__ volatile("dsb sy":::"memory");return 0;}
/* IRQ-safe IFPC keepalive (SM8850 msm_kgsl.ko gen8_gpu_keepalive + unixnu-elden A830Irq::keepAlive):
 * holds GMUCX_PWR_COL_KEEPALIVE (0x1f7e4)=1 and polls GMUAO_AHB_FENCE_CTRL (0x23b10)==0 (ALLOW). */
static volatile uint32_t gKeepAliveLock=0u;
static uint32_t gKeepAliveRefs=0u;
static bool gpuKeepAlive(bool on)
{
    const size_t ka_off=0x1f7e4u*4u-0x37000u;
    const size_t fc_off=0x23b10u*4u-0x37000u;
    if(!platform.gmu || fc_off+4u>platform.gmu_bytes)return true;
    volatile uint32_t *ka=reinterpret_cast<volatile uint32_t *>(platform.gmu+ka_off);
    const volatile uint32_t *fc=reinterpret_cast<const volatile uint32_t *>(platform.gmu+fc_off);
    if(!on) {
        const boolean_t ist=ml_set_interrupts_enabled(FALSE);
        while(__atomic_exchange_n(&gKeepAliveLock,1u,__ATOMIC_ACQUIRE)!=0u){__asm__ volatile("yield");}
        if(gKeepAliveRefs && --gKeepAliveRefs==0u) {
            *ka=0u; __asm__ volatile("dsb sy":::"memory");
        }
        __atomic_store_n(&gKeepAliveLock,0u,__ATOMIC_RELEASE);
        (void)ml_set_interrupts_enabled(ist);
        return true;
    }
    {
        const boolean_t ist=ml_set_interrupts_enabled(FALSE);
        while(__atomic_exchange_n(&gKeepAliveLock,1u,__ATOMIC_ACQUIRE)!=0u){__asm__ volatile("yield");}
        if(gKeepAliveRefs++==0u) {
            *ka=1u; __asm__ volatile("dsb sy":::"memory");
        }
        __atomic_store_n(&gKeepAliveLock,0u,__ATOMIC_RELEASE);
        (void)ml_set_interrupts_enabled(ist);
    }
    for(unsigned poll=0u;poll<=200u;++poll) {
        if(*fc==0u)return true;
        if(poll==200u) {
            (void)gpuKeepAlive(false);
            return false;
        }
        IODelay(1);
    }
    return false;
}
uint32_t gpuIrqEmptyRun=0;
void gpuIrqHandler(void *)
{
    if(!platform.gpu || platform.gpu_bytes<(0x6au+1u)*4u)return;
    const bool ifpc=(nezha_gpu_platform_ifpc_armed()!=0u);
    if(ifpc && !gpuKeepAlive(true)) {
        __atomic_fetch_add(&nezha_gpu_ifpc_irq_timeouts,1u,__ATOMIC_RELAXED);
        return;
    }
    volatile uint32_t *regs=reinterpret_cast<volatile uint32_t *>(platform.gpu);
    const uint32_t st=regs[0x6au]; /* A8XX RBBM_INT_0_STATUS */
    __asm__ volatile("dmb oshld":::"memory");
    if(st==0u) {
        if(ifpc)(void)gpuKeepAlive(false);
        if(++gpuIrqEmptyRun>=64u)(void)armcpu_spi_mask(332u,true);
        return;
    }
    gpuIrqEmptyRun=0u;
    regs[0x61u]=st; /* A8XX RBBM_INT_CLEAR_CMD */
    __asm__ volatile("dsb sy":::"memory");
    if(ifpc)(void)gpuKeepAlive(false);
    native_adreno_gpu_interrupt(st);
}
int publish(void *,const volatile uint32_t *words,size_t bytes)
{
    if(!context)return -1;
    static const unsigned kIndices[4]={1,2,9,10};
    for(unsigned idx:kIndices) {
        if(idx>=context->bufferCount())continue;
        auto &memory=const_cast<NativeAdrenoMemory &>(context->buffer(idx));
        if(words==memory.mapping() && bytes==memory.bytes())
            return memory.publishForDevice(0,bytes,idx==2 || idx==10,true);
    }
    return -1;
}
int acquire(void *,volatile uint32_t *words,size_t bytes)
{
    if(!context)return -1;
    static const unsigned kIndices[2]={2,10};
    for(unsigned idx:kIndices) {
        if(idx>=context->bufferCount())continue;
        auto &memory=const_cast<NativeAdrenoMemory &>(context->buffer(idx));
        if(words==memory.mapping() && bytes==memory.bytes())
            return memory.acquireDeviceWrites(0,bytes);
    }
    return -1;
}
static uint32_t gNezhaRecoverCount=0;
static uint64_t gNezhaRecoverWinUs=0;
static bool gNezhaPreemptActive=false;
static IOReturn nezhaAdreno840Restart(void *,NativeAdrenoRing *r,uint32_t completed)
{
    if(!r || !context)return kIOReturnNotReady;
    const uint64_t now=nowUs(nullptr);
    if(gNezhaRecoverWinUs && now>gNezhaRecoverWinUs && now-gNezhaRecoverWinUs>=60000000ull) {
        gNezhaRecoverCount=0;gNezhaRecoverWinUs=now;
    } else if(!gNezhaRecoverWinUs) {
        gNezhaRecoverWinUs=now;
    }
    if(gNezhaRecoverCount>=5u) {
        IOLog("NEZHA A840: recovery limit (5/60s) reached; giving up\n");
        return kIOReturnIOError;
    }
    ++gNezhaRecoverCount;
    const bool hold_oob=(nezha_gpu_platform_ifpc_armed()!=0u);
    if(hold_oob && nezha_gpu_platform_oob_acquire()!=0)return kIOReturnIOError;
    if(nezha_gpu_platform_recover(GpuSqeIova,GpuMemptrsIova)){if(hold_oob)nezha_gpu_platform_oob_release();return kIOReturnIOError;}
    IOReturn st=r->restart(completed);
    if(st){if(hold_oob)nezha_gpu_platform_oob_release();return st;}
    /* Re-run CP_THREAD_CONTROL + CP_ME_INIT + CP_SET_SECURE_MODE(0) unfenced, then idle. */
    uint32_t initWords[12]={};
    if(AdrenoPM4Type7(0x17u,1u,&initWords[0])!=AdrenoPM4Success ||
       AdrenoPM4Type7(0x48u,7u,&initWords[2])!=AdrenoPM4Success ||
       AdrenoPM4Type7(0x66u,1u,&initWords[10])!=AdrenoPM4Success)return kIOReturnBadArgument;
    initWords[1]=1u<<27;
    initWords[3]=NativeAdrenoCpInit::meInitMask();
    initWords[4]=0x00000003u;
    initWords[5]=0x20000000u;
    initWords[6]=0x00000002u;
    initWords[7]=(uint32_t)GpuPwrupIova;
    initWords[8]=(uint32_t)(GpuPwrupIova>>32);
    initWords[9]=1u<<31;
    initWords[11]=0u;
    st=r->submitUnfenced(initWords,12u);
    if(st){if(hold_oob)nezha_gpu_platform_oob_release();return st;}
    st=r->idle(&clock,1000000u);
    if(st){if(hold_oob)nezha_gpu_platform_oob_release();return st;}
    if(nezha_gpu_platform_render_state()){if(hold_oob)nezha_gpu_platform_oob_release();return kIOReturnIOError;}
    if(context->bufferCount()>3u) {
        auto &pw=const_cast<NativeAdrenoMemory &>(context->buffer(3));
        if(pw.mapping()) {
            (void)nezha_gpu_platform_fill_pwrup_list(pw.mapping(),pw.bytes());
            (void)pw.publishForDevice(0,pw.bytes(),true,true);
        }
    }
    if(hold_oob)nezha_gpu_platform_oob_release();
    return kIOReturnSuccess;
}
int publishPreemptSlice(void *,const void *ptr,size_t bytes)
{
    if(!context || !ptr || !bytes)return -1;
    const size_t aligned=(bytes+4095u)&~size_t(4095u);
    if(!aligned)return -1;
    static const unsigned kIndices[4]={5,6,7,8};
    for(unsigned idx:kIndices) {
        if(idx>=context->bufferCount())continue;
        auto &memory=const_cast<NativeAdrenoMemory &>(context->buffer(idx));
        if(ptr==memory.mapping() && aligned<=memory.bytes())
            return memory.publishForDevice(0,aligned,true,true);
    }
    return -1;
}
IOReturn checkpoint(unsigned stage,IOReturn status,const char *what)
{
    native_adreno840_stage=stage;native_adreno840_status=uint32_t(status);
    strlcpy(nezha_gpu_step,what,sizeof nezha_gpu_step);
    IOLog("NEZHA A840: stage %u status %#x %s\n",stage,unsigned(status),what);
    return status;
}
IOReturn ioResult(int result)
{
    if(result) {
        native_adreno840_board_error=uint32_t(result);
        IOLog("NEZHA A840: board operation returned %d\n",result);
    }
    return result?kIOReturnIOError:kIOReturnSuccess;
}
IOReturn dispatch(void *,uint32_t method,const void *in,size_t in_size,void *out,size_t out_size)
{
    return probe_core.dispatch(method,in,in_size,out,out_size,&clock);
}

/* Command-processor writes, not a shader/Metal claim. Both BOs are allocated
 * through the actual wire dispatcher and retained until the real fence. */
IOReturn knownPixels(NativeAdrenoVm *vm,unsigned input_bits,unsigned output_bits)
{
    IOReturn status=probe_core.open(NativeAdrenoAbiVersion,vm,&submit,&ring,input_bits,output_bits);
    if(status)return status;
    status=probe_core.setScope(0,GpuClientVaStart,1u<<20);
    if(status)return status;
    NativeAdrenoTransport transport{nullptr,dispatch};
    if((status=probe_wire.open(&transport)))return status;
    uint64_t ib=0,target=0,mapped=0;
    if((status=probe_wire.allocBo(4096,12,true,&ib)) ||
       (status=probe_wire.allocBo(4096,12,true,&target)))return status;
    const uint64_t ib_va=GpuClientVaStart,target_va=GpuClientVaStart+0x10000;
    if((status=probe_wire.mapBo(ib,ib_va,1,0,2,&mapped)) ||
       (status=probe_wire.mapBo(target,target_va,3,0,2,&mapped)))return status;
    NativeAdrenoMemory *commands=probe_core.memoryOf(ib),*pixels=probe_core.memoryOf(target);
    if(!commands || !pixels || !commands->mapping() || !pixels->mapping())return kIOReturnNotReady;
    auto *words=static_cast<uint32_t *>(commands->mapping());
    auto *image=static_cast<uint32_t *>(pixels->mapping());
    image[0]=0x51a84001;image[80]=0x51a84002;
    if(AdrenoPM4Type7(0x3d,66,&words[0])!=AdrenoPM4Success)return kIOReturnBadArgument;
    words[1]=uint32_t(target_va+64);words[2]=uint32_t((target_va+64)>>32);
    for(unsigned i=0;i<64;++i)words[3+i]=(i&1)?0xff20c060:0xffc04020;
    if((status=commands->publishForDevice(0,4096,false,true)) ||
       (status=pixels->publishForDevice(0,4096,true,true)))return status;
    NativeAdrenoAbiSubmitBuffer buffer{ib,ib_va,67*4};
    uint64_t fence=0;
    if((status=probe_wire.submit(&buffer,1,0,0,&fence)))return status;
    native_adreno840_fence=uint32_t(fence);
    if((status=probe_wire.waitFence(fence,1000000000ull)))return status;
    native_adreno840_completed=ring.completedFence();
    if((status=pixels->acquireDeviceWrites(0,4096)))return status;
    if(image[0]!=0x51a84001 || image[80]!=0x51a84002)return kIOReturnIOError;
    for(unsigned i=0;i<64;++i)if(image[16+i]!=words[3+i])return kIOReturnIOError;
    native_adreno840_pixels=64;
    IOLog("NEZHA A840: CP_PIXEL_PASS 64 words; fence %llu completed %u; guards intact\n",fence,ring.completedFence());
    if((status=probe_wire.freeBo(ib)) || (status=probe_wire.freeBo(target)))return status;
    if((status=probe_wire.close()) || (status=probe_core.close()))return status;
    return kIOReturnSuccess;
}

#include "NezhaGpuCoherence.h"

IOReturn publishMetal()
{
    IOReturn status=OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    if(status)return status;
    const OSSymbol *name=OSSymbol::withCString("IOAcceleratorES");
    const OSMetaClass *parent=name?OSMetaClass::getMetaClassWithName(name):nullptr;
    OSSafeReleaseNULL(name);
    if(!parent || parent->getClassSize()!=136)return kIOReturnNotFound;
    void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if(!handle)return kIOReturnNoResources;
    native_adreno_accelerator_static_init();
    if((status=OSMetaClass::postModLoad(handle)))return status;
    if(native_adreno_accelerator_instance_size()!=136)return kIOReturnInvalid;
    IOService *service=native_adreno_accelerator_allocate();
    if(!service)return kIOReturnNoMemory;
    if(!service->init()) {service->release();return kIOReturnError;}
    service->setProperty("MetalPluginName","NativeAdrenoMetal");
    service->setProperty("MetalPluginClassName","NativeAdrenoMetalDevice");
    service->setProperty("IOGLESBundleName","AppleMetalGLRenderer");
    service->setProperty("NativeSandboxGrantProcess","*");
    if(!service->attach(IOService::getPlatform())) {service->release();return kIOReturnNotAttached;}
    // NEZHA_GPU_DIAGNOSTIC_PUBLICATION_BEGIN
    // The maintained plugin's default diagnostic path starts its real GPU
    // tests and returns nil to Metal discovery. Only published UI rendering
    // selects GPU display fences; diagnostic work keeps CPU presentation.
    if (nezhaGpuUsesDisplayFences(publicationMode)) {
    // NEZHA_GPU_DIAGNOSTIC_PUBLICATION_END
    __atomic_store_n(&native_adreno840_metal,1u,__ATOMIC_RELEASE);
    // NEZHA_GPU_DIAGNOSTIC_PUBLICATION_BEGIN
    }
    // NEZHA_GPU_DIAGNOSTIC_PUBLICATION_END
    service->registerService();
    return kIOReturnSuccess;
}

IOReturn bringUp()
{
    NezhaGpuFirmwareView firmware{};
    int fw=nezha_gpu_firmware_validate(nezha_gpu_fwpack,size_t(nezha_gpu_fwpack_size),&firmware);
    if(fw)return checkpoint(1,kIOReturnNotFound,"firmware missing/invalid; no MMIO");
    IOReturn status=checkpoint(2,ioResult(nezha_gpu_platform_prepare(&platform)),"board GMU/HFI/GX");
    if(status)return status;
    if((status=checkpoint(3,ioResult(nezha_gpu_platform_prepare_context()),"owned GPU bank and stream")))return status;
    /* T3: Default Gen8 host preemption OFF on production SM8850 TZ.XF.5.33 (T2c sync USB
     * trace proved write32(0x08c0, 0x1) triggers tz_others). Keep explicit ngp=1 override. */
    unsigned preempt_arg=0;
    PE_parse_boot_argn("nezha-gpu-preempt",&preempt_arg,sizeof preempt_arg);
    PE_parse_boot_argn("ngp",&preempt_arg,sizeof preempt_arg);
    NativeAdrenoGpuContextPlan plan;
    plan.sqe_bytes=0x20000;
    plan.stream_count=1;
    plan.coherent_walk=false;
    if(preempt_arg!=0) {
        /* 11 buffers (exact SM8850 RB0=1276 KiB / RB1=19708 KiB non-secure preemption_desc;
         * never allocate or touch TZ-secure secure_preemption_desc / 0x08c5..0x08c6). */
        plan.buffer_count=GpuBufferCountA740;
        plan.preempt0_bytes=GpuGen8PreemptRecord0Bytes;
        plan.preempt1_bytes=GpuGen8PreemptRecord1Bytes;
        plan.contiguous_preempt=false;
        plan.gen8_preempt_layout=true;
    } else {
        plan.buffer_count=5;
    }
    NativeAdrenoGmuContextReport report{};
    status=NativeAdrenoGpuContextBringupWithPlan(platform.smmu,platform.smmu_bytes,platform.gpu_bank,platform.gpu_asid,
        platform.gpu_slot,platform.gpu_sid,0,0,nullptr,&report,&plan);
    IOLog("NEZHA A840: GPU context step %u status %#x routes %u bufs %u IAS %u OAS %u\n",report.step,unsigned(status),
        report.routes_verified,plan.buffer_count,NativeAdrenoGpuContextInputBits(),report.output_bits);
    if(checkpoint(4,status,"native4K context"))return status;
    context=NativeAdrenoGpuContextObject();
    if(!context || context->bufferCount()!=plan.buffer_count || firmware.bytes[1]<=4 || firmware.bytes[1]-4>plan.sqe_bytes)
        return checkpoint(5,kIOReturnBadArgument,"SQE bounds");
    if(context->bufferCount()>=GpuBufferCountA740) {
        /* Zero and publish Gen8 preemption records and SMMU info pages before SQE starts (matches reset_rb_preempt_record). */
        for(unsigned idx=5;idx<=8;++idx) {
            auto &buf=const_cast<NativeAdrenoMemory &>(context->buffer(idx));
            if(buf.mapping()) {
                memset(buf.mapping(),0,buf.bytes());
                (void)buf.publishForDevice(0,buf.bytes(),true,true);
            }
        }
    }
    /* Open CP SMMU aperture via SM8850 SCM 0x42000c1b before native_adreno_publish() runs tableMode()/checkCpSwitch(). */
    (void)nezha_gpu_platform_set_smmu_aperture();
    auto &sqe=const_cast<NativeAdrenoMemory &>(context->buffer(0));
    memcpy(sqe.mapping(),firmware.data[1]+4,firmware.bytes[1]-4);
    if((status=sqe.publishForDevice(0,sqe.bytes(),false,true)))return checkpoint(5,status,"SQE publication");
    if((status=ioResult(nezha_gpu_platform_program_cp(GpuSqeIova,GpuMemptrsIova))))return checkpoint(6,status,"CP registers");
    NativeAdrenoRingIo io{nullptr,write32,read32,barrier,nullptr,nullptr};
    NativeAdrenoRingCache cache{nullptr,publish,acquire};
    if((status=checkpoint(6,ring.useChip(&NativeAdrenoChipA8xx),"select validated A8xx ring profile")))return status;
    status=ring.attach(&io,&cache,context->buffer(1).mapping(),context->buffer(1).bytes(),GpuRingIova,
        context->buffer(2).mapping(),context->buffer(2).bytes(),GpuMemptrsIova);
    if(checkpoint(7,status,"single A840 ring"))return status;
    if((status=ioResult(nezha_gpu_platform_start_sqe())))return checkpoint(8,status,"SQE start write");
    if((status=cp.useChip(&NativeAdrenoChipA8xx)))return status;
    NativeAdrenoCpInitConfig cfg{GpuSqeIova,GpuPwrupIova,1};
    uint32_t fence=0,observed=0;
    if((status=cp.run(&io,&ring,&cfg,&fence)))return checkpoint(8,status,"CP_ME_INIT submit");
    if(ring.wait(fence,&clock,1000000,&observed)!=NativeAdrenoRingFenceComplete)
        return checkpoint(8,kIOReturnTimeout,"CP_ME_INIT real fence pending");
    if((status=ioResult(nezha_gpu_platform_authenticate_zap())))return checkpoint(9,status,"ZAP PAS13");
    uint32_t secure[2]{};
    if(AdrenoPM4Type7(0x66,1,&secure[0])!=AdrenoPM4Success)return kIOReturnBadArgument;
    if((status=ring.submit(secure,2,&fence)))return checkpoint(9,status,"secure-mode exit submit");
    if(ring.wait(fence,&clock,1000000,&observed)!=NativeAdrenoRingFenceComplete)
        return checkpoint(9,kIOReturnTimeout,"secure-mode exit real fence pending");
    if((status=checkpoint(10,ioResult(nezha_gpu_platform_render_state()),"A840 rendering registers")))return status;
    if(context->bufferCount()>3u) {
        auto &pw=const_cast<NativeAdrenoMemory &>(context->buffer(3));
        if(pw.mapping()) {
            (void)nezha_gpu_platform_fill_pwrup_list(pw.mapping(),pw.bytes());
            (void)pw.publishForDevice(0,pw.bytes(),true,true);
        }
    }
    NativeAdrenoVm *vm=context->vm();
    if((status=submit.attach(vm,&ring)))return checkpoint(11,status,"dispatcher attach");
    if((status=checkpoint(12,knownPixels(vm,context->inputBits(),report.output_bits),"CP pixel/readback/retirement")))return status;
    if((status=checkpoint(12,coherenceProbe(vm,report.output_bits),"A840 cache-coherence proof; retain maintenance unless proved")))return status;
    {
        unsigned owned_coh=1;
        PE_parse_boot_argn("gpu-owned-coherent",&owned_coh,sizeof owned_coh);
        native_adreno_owned_coherent=(native_adreno_io_coherent && owned_coh)?1u:0u;
        IOLog("NEZHA A840: owned-coherent=%u (io_coherent=%u arg=%u)\n",
              native_adreno_owned_coherent,native_adreno_io_coherent,owned_coh);
    }
    NativeAdrenoTimeIo time{nullptr,timeRead32};
    if((status=timer.useChip(&NativeAdrenoChipA8xx)) || (status=timer.attach(&time,NativeAdrenoTimeCp)))return status;
    info.chip_id=platform.chip_id;info.gmem_bytes=18u<<20;info.gmem_base=64u<<20;
    info.uche_trap_base=0x1fffffffff000ull;info.va_start=GpuClientVaStart;
    info.va_size=(1ull<<context->inputBits())-GpuClientVaStart;
    info.highest_bank_bit=16;info.ubwc_swizzle=6;info.macrotile_mode=1;info.ubwc_version=6;
    info.flags=NativeAdrenoDeviceClientIova;
    native_adreno_stall_read_words=readStallWords;
    status=native_adreno_publish(vm,&submit,&ring,&clock,&timer,&info,context->inputBits(),report.output_bits);
    if(checkpoint(13,status,"NativeAdreno user client"))return status;
    {
        int gpu_irq_en=1;
        PE_parse_boot_argn("nezha-gpu-irq",&gpu_irq_en,sizeof gpu_irq_en);
        if(gpu_irq_en && platform.gpu && platform.gpu_bytes>=(0x6au+1u)*4u) {
            volatile uint32_t *regs=reinterpret_cast<volatile uint32_t *>(platform.gpu);
            const uint32_t stale=regs[0x6au];
            if(stale) {regs[0x61u]=stale;__asm__ volatile("dsb sy":::"memory");}
            uint32_t rb=0;uint64_t rt=0;
            const IOReturn irc=armcpu_spi_attach(332u,false,gpuIrqHandler,nullptr,&rb,&rt);
            IOLog("NEZHA A840: GPU IRQ INTID 332 attach rc=%#x rb=%#x route=%#llx stale=%#x\n",
                  unsigned(irc),rb,(unsigned long long)rt,stale);
        }
    }
    ring.setTimeline(true); // existing A8xx CP_ALWAYS_ON timestamps around each real job
    if(preempt_arg!=0 && context->bufferCount()>=GpuBufferCountA740 && submit.tableMode()==2) {
        /* T4-K5 (ios-hyper gpu8_preempt=1): default mode=1 (0x08c1/2=0, table_mode=2 switches TTBR0 in-ring),
         * level=1 (0x08c0=0x341: LEVEL(1)|USES_GMEM|SKIP_SAVE_RESTORE|STOP), populated pwrup_reglist, privileged PTEs. */
        unsigned preempt_mode=1;
        PE_parse_boot_argn("nezha-gpu-preempt-mode",&preempt_mode,sizeof preempt_mode);
        if(preempt_mode<1 || preempt_mode>2)preempt_mode=1;
        {
            auto &pw=const_cast<NativeAdrenoMemory &>(context->buffer(3));
            if(pw.mapping()) {
                (void)nezha_gpu_platform_fill_pwrup_list(pw.mapping(),pw.bytes());
                (void)pw.publishForDevice(0,pw.bytes(),true,true);
            }
        }
        IOReturn pstat=ring1.useChip(&NativeAdrenoChipA8xx);
        if(!pstat)pstat=ring1.attachSecondary(&io,&cache,context->buffer(9).mapping(),context->buffer(9).bytes(),GpuRing1Iova,
            context->buffer(10).mapping(),context->buffer(10).bytes(),GpuMemptrs1Iova);
        if(!pstat) {
            ring1.setTimeline(true);
            pstat=ring.setPreempt(context->bufferIova(5),context->bufferIova(7),GpuMemptrsIova+8,0);
        }
        if(!pstat)pstat=ring1.setPreempt(context->bufferIova(6),context->bufferIova(8),GpuMemptrs1Iova+8,0);
        if(!pstat) {
            NativeAdrenoSubmit::PreemptSetup setup{};
            setup.io.cookie=nullptr;
            setup.io.write32=write32;
            setup.io.read32=read32;
            setup.io.barrier=barrier;
            setup.io.gmu_cookie=nullptr;
            setup.io.gmu_write32=gmuWrite32;
            setup.io.generation=8;
            setup.io.level=(preempt_arg==3)?0u:1u;
            setup.io.skip_smmu_info=(preempt_mode==1u);
            setup.io.cache_cookie=nullptr;
            setup.io.cache_publish=publishPreemptSlice;
            setup.pages.record[0]=context->bufferIova(5);
            setup.pages.record[1]=context->bufferIova(6);
            setup.pages.smmu_info[0]=context->bufferIova(7);
            setup.pages.smmu_info[1]=context->bufferIova(8);
            setup.pages.record_cpu[0]=static_cast<uint8_t *>(const_cast<void *>(context->buffer(5).mapping()));
            setup.pages.record_cpu[1]=static_cast<uint8_t *>(const_cast<void *>(context->buffer(6).mapping()));
            setup.pages.smmu_cpu[0]=static_cast<uint8_t *>(const_cast<void *>(context->buffer(7).mapping()));
            setup.pages.smmu_cpu[1]=static_cast<uint8_t *>(const_cast<void *>(context->buffer(8).mapping()));
            setup.pages.nonpriv_record[0]=0;
            setup.pages.nonpriv_record[1]=0;
            setup.pages.scratch_val[0]=0;
            setup.pages.scratch_val[1]=0;
            setup.now=nowUs;
            setup.clock=nullptr;
            setup.mode=preempt_mode;
            IOLog("NEZHA A840: PREEMPT attaching Gen8 L%u non-secure (rec0=%#llx rec1=%#llx smmu=%#llx/%#llx)\n",
                  setup.io.level,(unsigned long long)setup.pages.record[0],(unsigned long long)setup.pages.record[1],
                  (unsigned long long)setup.pages.smmu_info[0],(unsigned long long)setup.pages.smmu_info[1]);
            pstat=native_adreno_enable_preemption(&ring1,&setup);
        }
        if(!pstat) {
            IOLog("NEZHA A840: PREEMPT attached; running RB0->RB1->RB0 roundtrip\n");
            if(native_adreno_check_preempt_roundtrip(50000)==kIOReturnSuccess)gNezhaPreemptActive=true;
        } else {
            IOLog("NEZHA A840: PREEMPT setup skipped/failed rc=%#x; staying in table_mode=2 single-ring\n",unsigned(pstat));
        }
    }
    {
        unsigned recover_arg=1u;
        PE_parse_boot_argn("nezha-gpu-recover",&recover_arg,sizeof recover_arg);
        if(recover_arg!=0u) {
            native_adreno_set_restart(nezhaAdreno840Restart,nullptr);
            IOLog("NEZHA A840: Gen8 hang hot-recovery + blame installed (nezha-gpu-recover=1)\n");
        }
    }
    if(native_gpu_trace_enabled() && !native_adreno_bo_hook) {
        native_adreno_bo_hook=nezhaGpuBoPhases;
        IOLog("NEZHA GPU BO: existing phase hook installed; >=256KiB and >=10ms on event65\n");
    }
    if(nezha_gpu_platform_perf_start())return checkpoint(13,kIOReturnIOError,"GPU performance owner");
    nezha_cpu_start(); // SCMI/thermal owner using the27 processor API
    const int perf_registered=qcom_usb_diag_register(&nezhaPerfProvider);
    IOLog("NEZHA GPU PERF: USB provider7 registration=%d; real job timestamps enabled; CPU load sampled every2s\n",perf_registered);
    // Registration returns a boolean success, unlike QUD callback result codes.
    if(!perf_registered)return checkpoint(13,kIOReturnIOError,"GPU performance provider");
    int metal=0;PE_parse_boot_argn("nezha-gpu-metal",&metal,sizeof metal);
    // NEZHA_GPU_DIAGNOSTIC_PUBLICATION_BEGIN
    publicationMode = nezhaGpuPublicationMode(metal);
    if (publicationMode == NezhaGpuPublicationMode::Invalid)
        return checkpoint(14,kIOReturnBadArgument,"unsupported accelerator publication mode");
    if (publicationMode == NezhaGpuPublicationMode::Diagnostic)
        IOLog("NEZHA A840: diagnostic accelerator discovery; CPU presentation retained; no Metal device publication claim\n");
    // NEZHA_GPU_DIAGNOSTIC_PUBLICATION_END
    if(metal && (status=checkpoint(14,publishMetal(),"27 accelerator publication")))return status;
    return checkpoint(15,kIOReturnSuccess,"ready; Metal/rendering still require independent tests");
}
void worker(void *,wait_result_t)
{
    IOReturn status=bringUp();
    native_adreno840_status=uint32_t(status);nezha_gpu_state=status?4:3;
    if(status)IOLog("NEZHA A840: stopped at stage %u, status %#x; resources retained; no reset\n",
        native_adreno840_stage,unsigned(status));
    thread_terminate(current_thread());thread_block(THREAD_CONTINUE_NULL);
}
}
/* Board late-init fan-out: keep the USB consumer's locked bsd_init unchanged.
 * Audio checks its own explicit argument and waits for touch initialization. */
extern "C" void nezha_audio27_start(void);
extern "C" void nezha_adreno840_start(void)
{
    nezha_audio27_start();
    static bool attempted=false;
    if(attempted)return;
    attempted=true;
    int enabled=0;PE_parse_boot_argn("nezha-gpu",&enabled,sizeof enabled);
    if(!enabled)return;
    native_adreno_diag=1; /* Preserve bounded GPU failure/timeline diagnostics. */
    thread_t thread=nullptr;
    if(kernel_thread_start(worker,nullptr,&thread)==KERN_SUCCESS)thread_deallocate(thread);
    else checkpoint(1,kIOReturnNoResources,"worker could not start");
}
