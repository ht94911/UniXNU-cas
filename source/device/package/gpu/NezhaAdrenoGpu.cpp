/*
 * nezha N5 (n5-metal): data-a-live (ShueiTsuki) wsl/PandoraAdrenoGpu.cpp at 91f1f246, the NativeAdreno
 * ABI v2 user client over NezhaGpu.c's pandora_gpu_* functions. nezha changes: no SWEET guard and no
 * SweetGIC (fence waits poll, as pandora_gpu_irq=0), no IOKit personality (nezha_adreno_publish creates
 * and registers the service on IOResources once level 14 is up), and no AGXAccelerator here: iPadOS 17's
 * prelinked IOGPUFamily already defines IOAcceleratorES, so the Metal discovery class comes later from
 * UniXNU's staged AGXAccelerator (build-adreno740-accelerator.py), with the plugin.
 *
 * Original description follows.
 *
 * The Adreno 840's user interface: UniXNU ae68700 NativeAdreno user-client ABI version 2
 * (NativeAdrenoABI.h, MIT, same 128-IB layout as pandora's NativeAdrenoABIv1.h), so Turnip's Darwin backend (tu_knl_darwin.cc) can drive the GPU that
 * bsd/dev/pandora_gpu.c brings up. Only the wire format is NativeAdreno's; the buffer pool,
 * mappings, ring and fences are the pandora_gpu_* functions.
 *
 * Service class PandoraAdrenoGpu (name "NativeAdrenoGpu"; not NativeAdreno's class name
 * NativeAdrenoGpuPublished, which the fuxi lane's FuxiAdrenoUserClient.cpp already defines in this
 * kernel; Turnip takes TU_DARWIN_SERVICE=PandoraAdrenoGpu TU_DARWIN_OPEN_TYPE=0x4147), matched on IOResources; open type
 * 0x4147 makes an AGXDeviceUserClient (the class name Apple's sandbox profiles allow). Every
 * method is struct-in/struct-out with exact sizes; any selector also accepts the tunnel
 * {u32 'NTNL', u32 method, payload}, and method 0xffffffff is the probe Turnip sends.
 * Not yet: queues (11, 12). Status (8) answers zero counts (patch 0186); host import (16) pins the
 * caller's pages (patch 0187).
 */
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <stddef.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <kern/thread.h>
#include "NativeAdrenoABIv1.h"
#include <sys/proc.h>

extern "C" {
int pandora_gpu_open(void);
void pandora_gpu_close(int client);
void pandora_gpu_window(int client, uint64_t *start, uint64_t *size);
void pandora_gpu_address_bits(uint32_t *input, uint32_t *output);
int pandora_gpu_bo_alloc(int client, uint64_t bytes, uint32_t align_log2, uint64_t *handle);
int pandora_gpu_bo_map(int client, uint64_t handle, uint64_t iova, uint32_t perm);
int pandora_gpu_bo_free(int client, uint64_t handle);
int pandora_gpu_bo_lease(int client, uint64_t handle, int delta, uint32_t *token, uint64_t *bytes,
    uint32_t *leases);
int pandora_gpu_token_phys(int client, uint32_t token, uint64_t *pa, uint64_t *bytes);
int pandora_gpu_bo_meta(int client, uint64_t handle, bool set, char *text, uint32_t *len);
int pandora_gpu_submit(int client, const uint64_t *iova, const uint64_t *bytes, unsigned n, uint64_t *fence);
int pandora_gpu_wait(uint64_t fence, uint64_t timeout_ns);
uint64_t pandora_gpu_timestamp(void);
uint32_t pandora_gpu_chip_id(void);
int pandora_gpu_bo_import(int client, const uint64_t *pages, uint32_t n, void *ref, bool readonly,
    uint64_t *handle);
void pandora_gpu_release_ref(void *ref);
int pandora_gpu_irq(void);
void pandora_gpu_irq_attach(void (*enable)(void));
}

#define PANDORA_GPU_OPEN_TYPE   0x4147u
#define PANDORA_GPU_TUNNEL      0x4e544e4cu     /* 'NTNL' */
#define PANDORA_GPU_PROBE       0xffffffffu
/* The upstream submission (16 buffers); ours has NativeAdrenoAbiMaxBuffers = 128 (tools/turnip/abi_128.py). */
#define PANDORA_GPU_SUBMIT16_BYTES (offsetof(NativeAdrenoAbiSubmit, buffers) + 16 * sizeof(NativeAdrenoAbiSubmitBuffer))
#define PANDORA_GPU_TOKENS      4096u
// UniXNU NativeAdrenoPublish.cpp / myron Metal scanout bridge.
#define NEZHA_GPU_HANDOFF_OPEN 0x4148u
#define NEZHA_GPU_HANDOFF_BASE 0x7000u
#define NEZHA_GPU_SCANOUT_MEMORY 0x5343u
extern "C" IOReturn native_gop_handoff_call(uint32_t,task_t,const void *,size_t,void *,size_t);
extern "C" IOMemoryDescriptor *native_gop_handoff_memory(void);
extern "C" { volatile uint32_t nezha_handoff_opens,nezha_handoff_calls[4],nezha_handoff_status[4],nezha_handoff_maps; }


static IOReturn
pandora_gpu_ret(int err)
{
	switch (err) {
	case 0: return kIOReturnSuccess;
	case EINVAL: return kIOReturnBadArgument;
	case ENOMEM: return kIOReturnNoMemory;
	case EBUSY: return kIOReturnBusy;
	case ETIMEDOUT: return kIOReturnTimeout;
	case ENXIO: return kIOReturnNotReady;
	default: return kIOReturnError;
	}
}

class AGXDeviceUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AGXDeviceUserClient);

public:
	int client_ = -1;
	bool handoff_ = false;
	task_t task_ = TASK_NULL;                   /* the opening task: BoImport pins its pages */
	IOMemoryDescriptor **views_ = nullptr;      /* per CPU-view token, kept until its last lease */

	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
	    IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
	IOReturn method(uint32_t m, const uint8_t *in, uint32_t in_len, uint8_t *out, uint32_t out_len);
};

OSDefineMetaClassAndStructors(AGXDeviceUserClient, IOUserClient);

/* n5-metal-014: [0] imports held by a persistent memory entry, [1] imports that fell back to a plain range. */
extern "C" { volatile uint32_t nezha_gpu_import_persistent[2]; }
static IOMemoryDescriptor *
nezha_import_range(uint64_t address, uint64_t bytes, IODirection direction, task_t task)
{
	const IOOptionBits options = (IOOptionBits)direction;
	IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)address,
	    (mach_vm_size_t)bytes, options | kIOMemoryPersistent, task);
	if (md != nullptr) {
		nezha_gpu_import_persistent[0] = nezha_gpu_import_persistent[0] + 1;
		return md;
	}
	md = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)address, (mach_vm_size_t)bytes, options, task);
	if (md != nullptr) {
		nezha_gpu_import_persistent[1] = nezha_gpu_import_persistent[1] + 1;
		/* n5-metal-015: which ranges no memory entry could be made of (the first 16 and every 32nd). */
		const uint32_t n = nezha_gpu_import_persistent[1];
		if (n <= 16 || (n % 32) == 0) {
			char who[20] = {};
			proc_selfname(who, sizeof(who));
			IOLog("NEZHA GPU IMPORT PLAIN: %u %s addr %llx bytes %llx dir %u (persistent %u)\n", n, who,
			    (unsigned long long)address, (unsigned long long)bytes, (unsigned)direction, nezha_gpu_import_persistent[0]);
		}
	}
	return md;
}

void
AGXDeviceUserClient::free(void)
{
	if (views_ != nullptr) {
		for (unsigned i = 0; i < PANDORA_GPU_TOKENS; i++) {
			if (views_[i] != nullptr) {
				views_[i]->release();
			}
		}
		IOFree(views_, PANDORA_GPU_TOKENS * sizeof(views_[0]));
	}
	IOUserClient::free();
}

IOReturn
AGXDeviceUserClient::clientClose(void)
{
	if (client_ >= 0) {
		pandora_gpu_close(client_);
		client_ = -1;
	}
	terminate();
	return kIOReturnSuccess;
}

/* TYPE is a token from BoCpuMap: the buffer's physical range (pool pages, wired for good). */
IOReturn
AGXDeviceUserClient::clientMemoryForType(UInt32 type, __unused IOOptionBits *options,
    IOMemoryDescriptor **memory)
{
	if(type==NEZHA_GPU_SCANOUT_MEMORY && handoff_) {
		if(!options || !memory)return kIOReturnBadArgument;
		*memory=native_gop_handoff_memory();
		if(!*memory)return kIOReturnNotReady;
		*options=kIOMapAnywhere|kIOMapInhibitCache;
		__atomic_fetch_add(&nezha_handoff_maps,1,__ATOMIC_RELAXED);
		return kIOReturnSuccess;
	}
	uint64_t pa = 0, bytes = 0;
	if (client_ < 0 || type < 1 || type > PANDORA_GPU_TOKENS ||
	    pandora_gpu_token_phys(client_, type, &pa, &bytes)) {
		return kIOReturnBadArgument;
	}
	IOMemoryDescriptor *md = views_[type - 1];
	if (md == nullptr) {
		md = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)pa, (IOByteCount)bytes,
		    kIODirectionInOut);
		if (md == nullptr) {
			return kIOReturnNoMemory;
		}
		views_[type - 1] = md;
	}
	md->retain();
	*memory = md;
	return kIOReturnSuccess;
}

/* Exact input and output sizes per method (NativeAdrenoABI.h); 0xffff = not supported. */
static const uint16_t pandora_gpu_sizes[17][2] = {
	{ 0xffff, 0xffff },
	{ 0, sizeof(NativeAdrenoAbiParams) },
	{ sizeof(NativeAdrenoAbiBoAlloc), sizeof(NativeAdrenoAbiBoAllocReply) },
	{ sizeof(NativeAdrenoAbiBoMap), sizeof(NativeAdrenoAbiBoMapReply) },
	{ sizeof(NativeAdrenoAbiBoFree), 0 },
	{ sizeof(NativeAdrenoAbiSubmit), sizeof(NativeAdrenoAbiSubmitReply) },
	{ sizeof(NativeAdrenoAbiWaitFence), 0 },
	{ 0, sizeof(NativeAdrenoAbiTimestamp) },
	{ 0, sizeof(NativeAdrenoAbiStatus) },
	{ sizeof(NativeAdrenoAbiMetadata), 0 },
	{ sizeof(NativeAdrenoAbiMetadata), sizeof(NativeAdrenoAbiMetadata) },
	{ 0xffff, 0xffff },
	{ 0xffff, 0xffff },
	{ sizeof(NativeAdrenoAbiBoCpuMap), sizeof(NativeAdrenoAbiBoCpuMapReply) },
	{ sizeof(NativeAdrenoAbiBoCpuUnmap), 0 },
	{ 0, sizeof(NativeAdrenoAbiDeviceInfo) },
	{ sizeof(NativeAdrenoAbiBoImport), sizeof(NativeAdrenoAbiBoAllocReply) },
};

IOReturn
AGXDeviceUserClient::method(uint32_t m, const uint8_t *in, uint32_t in_len, uint8_t *out, uint32_t out_len)
{
	if (m > 16 || pandora_gpu_sizes[m][0] == 0xffff) {
		return kIOReturnUnsupported;
	}
	/* Submit also takes the upstream 16-buffer layout (416 bytes: tools/pgputest, older Turnip). */
	const bool legacySubmit = m == NativeAdrenoMethodSubmit && in_len == PANDORA_GPU_SUBMIT16_BYTES;
	if ((in_len != pandora_gpu_sizes[m][0] && !legacySubmit) || out_len != pandora_gpu_sizes[m][1]) {
		return kIOReturnBadArgument;
	}
	switch (m) {
	case NativeAdrenoMethodQuery: {
		NativeAdrenoAbiParams p = { NativeAdrenoAbiVersion, 0, 0, NativeAdrenoParamsHostImport,
			1ull << NativeAdrenoAbiMaxBoBytesShift };
		pandora_gpu_address_bits(&p.input_bits, &p.output_bits);
		memcpy(out, &p, sizeof(p));
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodBoAlloc: {
		NativeAdrenoAbiBoAlloc a;
		NativeAdrenoAbiBoAllocReply r;
		memcpy(&a, in, sizeof(a));
		if (a.contiguous > 1) {
			return kIOReturnBadArgument;
		}
		int err = pandora_gpu_bo_alloc(client_, a.bytes, a.align_log2, &r.handle);
		memcpy(out, &r, sizeof(r));
		return pandora_gpu_ret(err);
	}
	case NativeAdrenoMethodBoMap: {
		NativeAdrenoAbiBoMap a;
		memcpy(&a, in, sizeof(a));
		/* Mapped normal non-cacheable, outer shareable, as Turnip asks (writeback 0, share 2). */
		if (a.reserved || a.writeback || a.shareability != 2) {
			return kIOReturnUnsupported;
		}
		NativeAdrenoAbiBoMapReply r = { a.iova };
		memcpy(out, &r, sizeof(r));
		return pandora_gpu_ret(pandora_gpu_bo_map(client_, a.handle, a.iova, a.permissions));
	}
	case NativeAdrenoMethodBoFree: {
		NativeAdrenoAbiBoFree a;
		memcpy(&a, in, sizeof(a));
		return pandora_gpu_ret(pandora_gpu_bo_free(client_, a.handle));
	}
	case NativeAdrenoMethodSubmit: {
		/* The header, then each buffer straight from the input: the 128-buffer submission (3 KB)
		 * stays off the kernel stack. */
		NativeAdrenoAbiSubmit a;
		const size_t head = offsetof(NativeAdrenoAbiSubmit, buffers);
		memcpy(&a, in, head);
		const uint32_t max = (in_len - head) / sizeof(NativeAdrenoAbiSubmitBuffer);
		if (!a.buffer_count || a.buffer_count > max || a.reserved || a.queue) {
			return kIOReturnBadArgument;
		}
		if (a.wait_fence && pandora_gpu_wait(a.wait_fence, a.wait_timeout_ns)) {
			return kIOReturnTimeout;
		}
		const vm_size_t list = a.buffer_count * sizeof(uint64_t);
		uint64_t *iova = (uint64_t *)IOMallocData(list), *bytes = (uint64_t *)IOMallocData(list);
		int err = ENOMEM;
		NativeAdrenoAbiSubmitReply r = { 0 };
		if (iova != nullptr && bytes != nullptr) {
			for (unsigned i = 0; i < a.buffer_count; i++) {
				NativeAdrenoAbiSubmitBuffer b;
				memcpy(&b, in + head + i * sizeof(b), sizeof(b));
				iova[i] = b.iova;
				bytes[i] = b.bytes;
			}
			err = pandora_gpu_submit(client_, iova, bytes, a.buffer_count, &r.fence);
		}
		if (iova != nullptr) {
			IOFreeData(iova, list);
		}
		if (bytes != nullptr) {
			IOFreeData(bytes, list);
		}
		memcpy(out, &r, sizeof(r));
		return pandora_gpu_ret(err);
	}
	case NativeAdrenoMethodWaitFence: {
		NativeAdrenoAbiWaitFence a;
		memcpy(&a, in, sizeof(a));
		return pandora_gpu_ret(pandora_gpu_wait(a.fence, a.timeout_ns));
	}
	case NativeAdrenoMethodGetStatus: {
		/* No GPU fault or suspend is counted yet: both stay 0, which Turnip reads as "context intact". */
		NativeAdrenoAbiStatus r = { 0, 0 };
		memcpy(out, &r, sizeof(r));
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodGetTimestamp: {
		NativeAdrenoAbiTimestamp r = { pandora_gpu_timestamp() };
		memcpy(out, &r, sizeof(r));
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodSetMetadata:
	case NativeAdrenoMethodGetMetadata: {
		NativeAdrenoAbiMetadata a;
		memcpy(&a, in, sizeof(a));
		bool set = m == NativeAdrenoMethodSetMetadata;
		if (a.reserved || (set && a.bytes > NativeAdrenoAbiMetadataBytes)) {
			return kIOReturnBadArgument;
		}
		uint32_t len = set ? a.bytes : 0;
		int err = pandora_gpu_bo_meta(client_, a.handle, set, a.text, &len);
		if (!set && !err) {
			if (len > a.bytes) {
				return kIOReturnNoSpace;
			}
			a.bytes = len;
			memcpy(out, &a, sizeof(a));
		}
		return pandora_gpu_ret(err);
	}
	case NativeAdrenoMethodBoCpuMap: {
		NativeAdrenoAbiBoCpuMap a;
		NativeAdrenoAbiBoCpuMapReply r = { 0, 0, 0 };
		uint32_t leases;
		memcpy(&a, in, sizeof(a));
		int err = pandora_gpu_bo_lease(client_, a.handle, 1, &r.token, &r.bytes, &leases);
		memcpy(out, &r, sizeof(r));
		return pandora_gpu_ret(err);
	}
	case NativeAdrenoMethodBoCpuUnmap: {
		NativeAdrenoAbiBoCpuUnmap a;
		uint32_t token, leases;
		uint64_t bytes;
		memcpy(&a, in, sizeof(a));
		if (a.reserved || pandora_gpu_bo_lease(client_, a.handle, 0, &token, &bytes, &leases) ||
		    token != a.token || !leases) {
			return kIOReturnBadArgument;
		}
		int err = pandora_gpu_bo_lease(client_, a.handle, -1, &token, &bytes, &leases);
		if (!err && !leases && views_[token - 1] != nullptr) {
			views_[token - 1]->release();
			views_[token - 1] = nullptr;
		}
		return pandora_gpu_ret(err);
	}
	case NativeAdrenoMethodBoImport: {
		/* The caller's own pages [address, address + bytes), wired by a descriptor that stays
		 * prepared until the buffer is freed (pandora_gpu_release_ref). */
		NativeAdrenoAbiBoImport a;
		NativeAdrenoAbiBoAllocReply r = { 0 };
		memcpy(&a, in, sizeof(a));
		if (!a.bytes || ((a.address | a.bytes) & 0xfff) || a.bytes > (1ull << NativeAdrenoAbiMaxBoBytesShift)) {
			return kIOReturnBadArgument;
		}
		/* n5-metal-014, from myron NativeAdreno cedcaa2 (importRange): hold the pages through a
		 * memory entry of the import's own (kIOMemoryPersistent). Core Animation unmaps an image's
		 * Shmem once its no-copy buffer is released, before the runtime frees the import; without
		 * the entry the VM object is torn down under the wired UPL and backboardd's render thread
		 * parks in vm_deallocate (myron int-233..235: the desktop froze). */
		IOMemoryDescriptor *md = nezha_import_range(a.address, a.bytes, kIODirectionInOut, task_);
		if (md == nullptr) {
			return kIOReturnNoMemory;
		}
		IOReturn ret = md->prepare();
		bool readonly = false;
		if (ret == KERN_PROTECTION_FAILURE) {
			/* A read-only mapping (bb9: a surface backboardd only reads): pinned for the
			 * device to read, and mapped read-only for the GPU. */
			md->release();
			md = nezha_import_range(a.address, a.bytes, kIODirectionOut, task_);
			if (md == nullptr) {
				return kIOReturnNoMemory;
			}
			ret = md->prepare();
			readonly = true;
		}
		if (ret != kIOReturnSuccess) {
			md->release();
			return ret;
		}
		const uint32_t n = (uint32_t)(a.bytes >> 12);
		uint64_t *pages = (uint64_t *)IOMallocData(n * sizeof(uint64_t));
		bool whole = pages != nullptr;
		for (uint32_t i = 0; whole && i < n; i++) {
			IOByteCount len = 0;
			pages[i] = md->getPhysicalSegment((IOByteCount)i << 12, &len, kIOMemoryMapperNone);
			whole = pages[i] && !(pages[i] & 0xfff) && len >= 0x1000;
		}
		int err = whole ? pandora_gpu_bo_import(client_, pages, n, md, readonly, &r.handle) : EINVAL;
		if (pages != nullptr) {
			IOFreeData(pages, n * sizeof(uint64_t));
		}
		if (err) {
			md->complete();
			md->release();
		}
		memcpy(out, &r, sizeof(r));
		return pandora_gpu_ret(err);
	}
	case NativeAdrenoMethodGetDeviceInfo: {
		/* Linux a6xx_catalog (A840: chip 0x44050a01, 18 MiB GMEM; the slice count in bits 4..7 as
		 * a8xx_gpu_get_slice_info adds it, 0x44050a31 in Mesa's table), a8xx_hw_init (GMEM range at
		 * 64 MiB), a6xx uche_trap_base, ubwc_config kaanapali (UBWC 6.0, highest bank bit 16;
		 * swizzle levels 2 and 3; 8-channel macrotiling from UBWC 3.1). */
		NativeAdrenoAbiDeviceInfo d = {};
		d.chip_id = pandora_gpu_chip_id();
		d.gmem_bytes = 18u << 20;
		d.gmem_base = 64ull << 20;
		d.uche_trap_base = 0x1fffffffff000ull;
		pandora_gpu_window(client_, &d.va_start, &d.va_size);
		d.highest_bank_bit = 16;
		d.ubwc_swizzle = 6;
		d.macrotile_mode = 1;
		d.ubwc_version = 6;
		d.flags = NativeAdrenoDeviceClientIova;
		memcpy(out, &d, sizeof(d));
		return kIOReturnSuccess;
	}
	}
	return kIOReturnUnsupported;
}

IOReturn
AGXDeviceUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target, __unused void *reference)
{
	if ((client_ < 0 && !handoff_) || args->scalarInputCount || args->scalarOutputCount ||
	    args->structureInputDescriptor != nullptr || args->structureOutputDescriptor != nullptr) {
		return kIOReturnBadArgument;
	}
	const uint8_t *in = (const uint8_t *)args->structureInput;
	uint32_t in_len = args->structureInputSize, m = selector, magic = 0;
	if (in_len >= 8) {
		memcpy(&magic, in, 4);
	}
	if (magic == PANDORA_GPU_TUNNEL) {
		memcpy(&m, in + 4, 4);
		in += 8;
		in_len -= 8;
		if (m == PANDORA_GPU_PROBE) {
			args->structureOutputSize = 0;
			return kIOReturnSuccess;
		}
	}
	uint8_t out[sizeof(NativeAdrenoAbiMetadata)];
	uint32_t out_len = args->structureOutputSize;
	if (out_len > sizeof(out)) {
		return kIOReturnBadArgument;
	}
	IOReturn ret;
	if(m>=NEZHA_GPU_HANDOFF_BASE && m<=NEZHA_GPU_HANDOFF_BASE+3) {
		unsigned op=m-NEZHA_GPU_HANDOFF_BASE;
		__atomic_fetch_add(&nezha_handoff_calls[op],1,__ATOMIC_RELAXED);
		ret=native_gop_handoff_call(op,current_task(),in,in_len,out,out_len);
		nezha_handoff_status[op]=(uint32_t)ret;
	} else ret=handoff_?kIOReturnUnsupported:method(m,in,in_len,out,out_len);
	{
		static uint32_t calls;
		if (++calls <= 24) {
			IOLog("NEZHA GPU UC: client %d call %u method %u in %u out %u -> 0x%x\n", client_, calls, m, in_len, out_len, ret);
		}
	}
	if (ret == kIOReturnSuccess && out_len) {
		memcpy(args->structureOutput, out, out_len);
	}
	if (ret == kIOReturnTimeout && m == NativeAdrenoMethodWaitFence) {
		/* Turnip polls fences with short timeouts: counted, a line per 1000 (0193; bb19 filled the
		 * log ring with them while the GPU was stuck). 0199: a wait given more than 2 ms that still
		 * timed out is another matter (work that did not finish), counted apart and logged more. */
		NativeAdrenoAbiWaitFence w = { 0, 0 };
		if (in_len >= sizeof(w)) {
			memcpy(&w, in, sizeof(w));
		}
		static uint32_t polls, waits;
		if (w.timeout_ns <= 2000000ull) {
			if ((++polls % 1000) == 1) {
				IOLog("PANDORA GPU UC: client %d short fence polls timed out %u times\n", client_, polls);
			}
		} else if (++waits <= 20 || (waits % 100) == 0) {
			IOLog("PANDORA GPU UC: client %d fence %llu not reached within %llu ms (%u long waits so far)\n",
			    client_, w.fence, w.timeout_ns / 1000000ull, waits);
		}
	} else if (ret != kIOReturnSuccess) {
		IOLog("PANDORA GPU UC: client %d method %u in %u out %u -> 0x%x\n", client_, m, in_len, out_len, ret);
	}
	return ret;
}

class PandoraAdrenoGpu : public IOService {
	OSDeclareDefaultStructors(PandoraAdrenoGpu);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
	    IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(PandoraAdrenoGpu, IOService);

bool
PandoraAdrenoGpu::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setName("NativeAdrenoGpu");
	registerService();
	IOLog("NEZHA GPU UC: NativeAdrenoGpu registered (fence waits poll)\n");
	return true;
}

/* The open both services share: type 0x4147 makes an AGXDeviceUserClient attached to OWNER. */
static IOReturn
pandora_gpu_new_client(IOService *owner, task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
	if(type==NEZHA_GPU_HANDOFF_OPEN) {
		AGXDeviceUserClient *uc=OSTypeAlloc(AGXDeviceUserClient);
		if(!uc || !uc->initWithTask(owningTask,securityID,type)){OSSafeReleaseNULL(uc);return kIOReturnNoMemory;}
		uc->handoff_=true;uc->task_=owningTask;
		bool attached=uc->attach(owner);
		if(!attached || !uc->start(owner)){if(attached)uc->detach(owner);uc->release();return kIOReturnError;}
		*handler=uc;__atomic_fetch_add(&nezha_handoff_opens,1,__ATOMIC_RELAXED);
		IOLog("NEZHA HANDOFF: open 4148 accepted without GPU slot\n");
		return kIOReturnSuccess;
	}
	if (type != PANDORA_GPU_OPEN_TYPE) {
		return kIOReturnUnsupported;
	}
	int c = pandora_gpu_open();
	if (c < 0) {
		char who[32] = {};
		proc_selfname(who, sizeof(who));
		IOLog("PANDORA GPU UC: open refused for %s (GPU not up or no free window)\n", who);
		return kIOReturnNotReady;
	}
	AGXDeviceUserClient *uc = OSTypeAlloc(AGXDeviceUserClient);
	void *views = IOMallocZero(PANDORA_GPU_TOKENS * sizeof(IOMemoryDescriptor *));
	if (uc == nullptr || views == nullptr || !uc->initWithTask(owningTask, securityID, type)) {
		if (views != nullptr) {
			IOFree(views, PANDORA_GPU_TOKENS * sizeof(IOMemoryDescriptor *));
		}
		if (uc != nullptr) {
			uc->release();
		}
		pandora_gpu_close(c);
		return kIOReturnNoMemory;
	}
	uc->client_ = c;
	uc->task_ = owningTask;
	uc->views_ = (IOMemoryDescriptor **)views;
	if (!uc->attach(owner) || !uc->start(owner)) {
		uc->detach(owner);
		uc->clientClose();
		uc->release();
		return kIOReturnError;
	}
	char name[32];
	proc_selfname(name, sizeof(name));
	IOLog("PANDORA GPU UC: client %d opened by %s through %s\n", c, name, owner->getMetaClass()->getClassName());
	*handler = uc;
	return kIOReturnSuccess;
}

IOReturn
PandoraAdrenoGpu::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    __unused OSDictionary *properties, IOUserClient **handler)
{
	return pandora_gpu_new_client(this, owningTask, securityID, type, handler);
}

/* For bsd/dev/pandora_gpu.c: unpin an imported buffer (its BoImport descriptor). */
extern "C" void
pandora_gpu_release_ref(void *ref)
{
	IOMemoryDescriptor *md = (IOMemoryDescriptor *)ref;
	if (md != nullptr) {
		md->complete();
		md->release();
	}
}

/* nezha: called by NezhaGpu.c when level 14 passed: the user client's service, on IOResources. */
extern "C" int nezha_adreno_publish(void);
extern "C" int
nezha_adreno_publish(void)
{
	PandoraAdrenoGpu *service = OSTypeAlloc(PandoraAdrenoGpu);
	IOService *provider = IOService::getResourceService();
	if (service == nullptr || !service->init() || provider == nullptr || !service->attach(provider)) {
		OSSafeReleaseNULL(service);
		return ENOMEM;
	}
	if (!service->start(provider)) {
		service->detach(provider);
		service->release();
		return ENXIO;
	}
	return 0;
}

/*
 * n5-metal-002: the Metal discovery. UniXNU's staged AGXAccelerator (NativeAdrenoAccelerator.cpp, built by
 * scripts/nezha_adreno_accelerator.py against the original IOAcceleratorES of the prelinked IOGPUFamily) calls the two
 * functions below; the open is data-a-live's AGXDeviceUserClient (same type 0x4147, same NTNL tunnel as upstream's).
 * nezha_metal_publish is UniXNU-sheng GpuPowerProbe.cpp publishMetal: load IOGPUFamily, register the class between
 * preModLoad/postModLoad, then publish with MetalPluginName and the sandbox grant list
 * (patches/xnu/zzw-native-adreno-sandbox-grant.patch reads NativeSandboxGrantProcess). Boot-arg nezha_gpu_metal=1.
 */
#include <libkern/OSKextLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSMetaClass.h>
extern "C" void native_adreno_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp");
extern "C" IOService *native_adreno_accelerator_allocate(void);
extern "C" unsigned native_adreno_accelerator_instance_size(void);
extern kmod_info_t g_kernel_kmod_info;
extern "C" volatile uint32_t nezha_metal_stage, nezha_metal_opens, nezha_metal_refused, nezha_metal_name_reads;
extern "C" volatile int nezha_metal_status;
volatile uint32_t nezha_metal_stage, nezha_metal_opens, nezha_metal_refused, nezha_metal_name_reads;
volatile int nezha_metal_status;
extern "C" char nezha_metal_last[20];
extern "C" char nezha_metal_text[2][120];
char nezha_metal_text[2][120];
extern "C" volatile uint32_t nezha_metal_marks[16], nezha_metal_mark_count, nezha_metal_foreign;
volatile uint32_t nezha_metal_marks[16], nezha_metal_mark_count, nezha_metal_foreign;
char nezha_metal_last[20];

extern "C" IOReturn
native_adreno_new_user_client(IOService *provider, task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *, IOUserClient **handler, unsigned)
{
	if (handler != nullptr) {
		*handler = nullptr;
	}
	if ((type >> 16) == PANDORA_GPU_OPEN_TYPE && (type & 0xffff)) {
		/* n5-metal-004: the plugin's progress markers and text stream (upstream NativeAdrenoPublish.cpp layout):
		 * 0xC0rr starts text row rr, 0x8000..0xBFFF carry two 7-bit characters, 0x7fff/0x7ffe start a line and
		 * 0x70cc appends character cc, any other value is a step marker. Kept for the boot-progress/log row 81-83. */
		const uint32_t v = type & 0xffff;
		static unsigned len7, len8;
		if (v >= 0xC000) {
			len8 = 0;
			bzero(nezha_metal_text[1], sizeof(nezha_metal_text[1]));
		} else if (v >= 0x8000) {
			const char pair[2] = { (char)((v >> 7) & 0x7f), (char)(v & 0x7f) };
			for (int i = 0; i < 2; i++) {
				if (pair[i] && len8 < sizeof(nezha_metal_text[1]) - 1) {
					nezha_metal_text[1][len8++] = pair[i];
				}
			}
		} else if (v == 0x7fff || v == 0x7ffe) {
			if (len7) {
				IOLog("NEZHA METAL TEXT: %s\n", nezha_metal_text[0]);
			}
			len7 = 0;
			bzero(nezha_metal_text[0], sizeof(nezha_metal_text[0]));
		} else if (v >= 0x7000 && v < 0x7100) {
			if (len7 < sizeof(nezha_metal_text[0]) - 1) {
				nezha_metal_text[0][len7++] = (char)(v & 0xff);
			}
		} else {
			nezha_metal_marks[nezha_metal_mark_count & 15] = v;
			nezha_metal_mark_count = nezha_metal_mark_count + 1;
			char who[20] = {};
			proc_selfname(who, sizeof(who));
			/* n5-metal-016: the per-frame scanout marks (6730 offered, 6731 copied) only for the first frames;
			 * two kernel log lines per frame competed with the render server. D81 keeps the latest marks. */
			static uint32_t frame_marks;
			if ((v != 0x6730 && v != 0x6731) || ++frame_marks <= 16) {
				IOLog("NEZHA METAL MARK: %s %x\n", who, v);
			}
		}
		return kIOReturnUnsupported;
	}
	if(type==NEZHA_GPU_HANDOFF_OPEN)return pandora_gpu_new_client(provider,owningTask,securityID,type,handler);
	if (type != PANDORA_GPU_OPEN_TYPE) {
		nezha_metal_foreign = type;
		return kIOReturnUnsupported;   /* IOGPU's own type 1 */
	}
	proc_selfname(nezha_metal_last, sizeof(nezha_metal_last));
	IOReturn r = pandora_gpu_new_client(provider, owningTask, securityID, type, handler);
	if (r == kIOReturnSuccess) {
		nezha_metal_opens = nezha_metal_opens + 1;
	} else {
		nezha_metal_refused = nezha_metal_refused + 1;
	}
	return r;
}

extern "C" void
native_adreno_note_property_read(const char *key)
{
	if (key != nullptr && !strcmp(key, "MetalPluginName")) {
		nezha_metal_name_reads = nezha_metal_name_reads + 1;
	}
}

extern "C" void nezha_metal_publish(void);
extern "C" void
nezha_metal_publish(void)
{
	nezha_metal_stage = 1;
	int kext = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
	if (kext) {
		nezha_metal_status = kext;
		return;
	}
	const OSSymbol *name = OSSymbol::withCString("IOAcceleratorES");
	const OSMetaClass *parent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
	OSSafeReleaseNULL(name);
	if (parent == nullptr || parent->getClassSize() != 136) {
		nezha_metal_status = kIOReturnNotFound;
		return;
	}
	nezha_metal_stage = 2;
	void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	if (handle == nullptr) {
		nezha_metal_status = kIOReturnNoResources;
		return;
	}
	native_adreno_accelerator_static_init();
	nezha_metal_status = OSMetaClass::postModLoad(handle);
	if (nezha_metal_status) {
		return;
	}
	if (native_adreno_accelerator_instance_size() != 136) {
		nezha_metal_status = kIOReturnInvalid;
		return;
	}
	nezha_metal_stage = 3;
	IOService *accelerator = native_adreno_accelerator_allocate();
	if (accelerator == nullptr || !accelerator->init()) {
		OSSafeReleaseNULL(accelerator);
		nezha_metal_status = kIOReturnNoMemory;
		return;
	}
	accelerator->setProperty("MetalPluginName", "NativeAdrenoMetal");
	/* myron kClientWindows = 4 / sheng publishMetal: the render server and the three poster/widget/icon renderers. */
	/* n5-metal-016: CollectionsPoster (WallpaperKit; it renders the default wallpaper and opened IOMFB three times in 015b-2 without
	 * ever opening the GPU), as in myron zzz-myron-poster-grant.patch (UniXNU-myron 4ae097a). */
	accelerator->setProperty("NativeSandboxGrantProcess", "backboardd,iconservicesagent,WidgetRenderer_Default,PosterBoard,CollectionsPoster");
	accelerator->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
	accelerator->setProperty("IOGLESBundleName", "AppleMetalGLRenderer");
	nezha_metal_stage = 4;
	if (!accelerator->attach(IOService::getPlatform())) {
		accelerator->release();
		nezha_metal_status = kIOReturnNotAttached;
		return;
	}
	accelerator->registerService();
	nezha_metal_stage = 5;
	IOLog("NEZHA GPU: AGXAccelerator published (plugin NativeAdrenoMetal)\n");
}
