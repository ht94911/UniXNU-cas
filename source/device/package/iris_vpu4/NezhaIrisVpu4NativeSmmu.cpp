/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8850 Apps SMMU Bank 11 native dynamic owner for Qualcomm Iris VPU 4.0.
 * Preserves verified Sm8850Resources lease, Bank 11, ASID 0xFE03, 4 Iris SIDs
 * (0x1940/0x1A20/0x1944/0x1943), and ArmSmmu4K root setup, while adding dynamic
 * pre-wired L1[1] (1 GiB multi-session internal/DPB/enc) + L1[2] (32x32 MiB zero-copy
 * guest IOSurface slots) with ArmSmmu4KSyncContextTlb invalidation. */
#include "NezhaIrisVpu4NativeSmmu.h"
#include "NezhaIrisVpu4Regs.h"
#include "NezhaJointResources.h"
#include "ArmSmmu4K.h"
#include "ArmSmmu4KMmio.h"
#include "ArmSmmu4KProgram.h"
#include "ArmSmmu4KStreams.h"
#include "Sm8850ResourcesNative.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <string.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <vm/pmap.h>
extern "C" {
#include <arm/caches_internal.h>
}

extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *),
    void *, uint32_t *, uint64_t *);
extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern "C" ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);

namespace {

constexpr unsigned IrisOwner    = NezhaIrisVpuOwner;
constexpr unsigned IrisResource = NezhaIrisVpuResource;
constexpr unsigned IrisBank     = NezhaIrisVpuSmmuBank;
constexpr unsigned IrisAsid     = NezhaIrisVpuSmmuAsid;
constexpr size_t   PageBytes    = 4096u;
constexpr size_t   RootPtPages  = 8u; /* 32 KiB contiguous root table pool (L1 + L2_0 + 2xL3_0 for 3 MiB UC) */
constexpr uint32_t FaultMask    = 0xc00001feu;
constexpr uint32_t FaultInterrupt = 1u << 6;

/* Exact ArmSmmu4K.c leaf PTE encoding:
 *   MAIR = 0xff44 (AttrIdx 0 = Normal NC, AttrIdx 1 = Normal WB/WA)
 *   PXN|UXN (3<<53) | nG (1<<11) | AF (1<<10) | ISH (3<<8) | AP[1]=1 unpriv RW (1<<6) | AttrIdx=1 WB (1<<2) | Page (3)
 * Matches SM8850 qcom,canoe-vidc-v2 hardware dma-coherent WB/WA ISH & CPU/A840 IOSurface attributes. */
constexpr uint64_t IrisLeafPteWb =
    (3ULL << 53) | (1ULL << 11) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | (1ULL << 2) | 3ULL;

struct IrisSmmuState {
    IOLock                 *lock{};
    Sm8850Resources        *common{};
    uint64_t                lease{};
    Sm8850SmmuAssignment    assignment{};
    ArmSmmu4KMmio           map{};
    ArmSmmu4KIo             io{};
    ArmSmmu4KConfig         cfg{};
    ArmSmmu4KResult         tables{};
    ArmSmmu4KContextConfig  context{};
    ArmSmmu4KStreamState    stream_state{};
    size_t                  bank_base{};
    unsigned                physical_bits{};
    uint32_t                irq_readback{};
    uint64_t                irq_route{};
    vm_offset_t             table_va{};
    uint64_t                table_pa{};
    vm_offset_t             uc_va{};
    uint64_t                uc_pa{};
    IOBufferMemoryDescriptor *dyn_pt_buf{};
    uint64_t               *dyn_l3_va{};
    uint32_t                num_out_slots{};
    uint32_t                fault{};
    uint32_t                syndrome{};
    uint64_t                fault_addr{};
    bool                    ready{};
};

static IrisSmmuState g_smmu;

static void iris_smmu_fault_irq(void *cookie)
{
    auto *st = static_cast<IrisSmmuState *>(cookie);
    uint32_t fsr = 0;
    if (st->io.read32(st->io.cookie, st->bank_base + 0x58, &fsr) || !(fsr & FaultMask)) {
        return;
    }
    if (!__atomic_load_n(&st->fault, __ATOMIC_ACQUIRE)) {
        (void)st->io.read32(st->io.cookie, st->bank_base + 0x68, &st->syndrome);
        (void)st->io.read64(st->io.cookie, st->bank_base + 0x60, &st->fault_addr);
        __atomic_store_n(&st->fault, fsr, __ATOMIC_RELEASE);
        printf("NEZHA IRIS SMMU FAULT: bank=%u fsr=%#x syn=%#x far=%#llx\n",
            IrisBank, fsr, st->syndrome, (unsigned long long)st->fault_addr);
    }
    uint32_t sctlr = 0;
    if (!st->io.read32(st->io.cookie, st->bank_base, &sctlr) && (sctlr & FaultInterrupt)) {
        (void)st->io.write32(st->io.cookie, st->bank_base, sctlr & ~FaultInterrupt);
        (void)st->io.barrier(st->io.cookie);
    }
}

static bool alloc_contig_block(uint32_t bytes, vm_offset_t *out_va, uint64_t *out_pa)
{
    vm_offset_t va = 0;
    kern_return_t kr = kmem_alloc_contig(kernel_map, &va, bytes, PAGE_MASK, 0, 0,
        static_cast<kma_flags_t>(KMA_DATA | KMA_ZERO | KMA_PERMANENT), (vm_tag_t)VM_KERN_MEMORY_IOKIT);
    if (kr != KERN_SUCCESS || !va) {
        return false;
    }
    uint64_t pa = ptoa_64(pmap_find_phys(kernel_pmap, (addr64_t)va));
    if (!pa) {
        return false;
    }
    FlushPoC_DcacheRegion(va, bytes);
    *out_va = va;
    *out_pa = pa;
    return true;
}

static uint64_t max_dyn_pages(void)
{
    return ((uint64_t)NEZHA_IRIS_INT_IOVA_SIZE +
            (uint64_t)g_smmu.num_out_slots * NEZHA_IRIS_OUT_SLOT_SIZE) >> 12;
}

static void sync_tlb_locked(void)
{
    ArmSmmu4KProgramResult pres{};
    (void)ArmSmmu4KSyncContextTlb(&g_smmu.io, g_smmu.bank_base, IrisAsid, 0u, 1000u, &pres);
}

static bool setup_dynamic_l2_l3(void)
{
    constexpr uint32_t kIntL3Pages   = static_cast<uint32_t>(NEZHA_IRIS_INT_IOVA_SIZE >> 21); /* 512 */
    constexpr uint32_t kOutL3PerSlot = static_cast<uint32_t>(NEZHA_IRIS_OUT_SLOT_SIZE >> 21); /* 16 */
    uint32_t out_slots = NEZHA_IRIS_OUT_SLOTS_MAX;
    uint32_t dyn_pages = 2u + kIntL3Pages + out_slots * kOutL3PerSlot; /* 2 L2 + 512 + 512 = 1026 pages (4.0 MiB) */

    g_smmu.dyn_pt_buf = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), dyn_pages * PageBytes, PageBytes);
    if (!g_smmu.dyn_pt_buf || g_smmu.dyn_pt_buf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        if (g_smmu.dyn_pt_buf) { g_smmu.dyn_pt_buf->release(); g_smmu.dyn_pt_buf = nullptr; }
        out_slots = NEZHA_IRIS_OUT_SLOTS_FALLBACK;
        dyn_pages = 2u + kIntL3Pages + out_slots * kOutL3PerSlot;
        g_smmu.dyn_pt_buf = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), dyn_pages * PageBytes, PageBytes);
        if (!g_smmu.dyn_pt_buf || g_smmu.dyn_pt_buf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            if (g_smmu.dyn_pt_buf) { g_smmu.dyn_pt_buf->release(); g_smmu.dyn_pt_buf = nullptr; }
            return false;
        }
    }

    auto *dyn_va = static_cast<uint64_t *>(g_smmu.dyn_pt_buf->getBytesNoCopy());
    if (!dyn_va) return false;
    memset(dyn_va, 0, dyn_pages * PageBytes);

    /* Helper to retrieve physical address of page idx inside dyn_pt_buf */
    auto page_pa = [&](uint32_t idx) -> uint64_t {
        IOByteCount seg_len = 0;
        addr64_t pa = g_smmu.dyn_pt_buf->getPhysicalSegment((uint64_t)idx << 12, &seg_len, kIOMemoryMapperNone);
        return (pa && seg_len >= PageBytes && !(pa & 4095ULL)) ? pa : 0ULL;
    };

    uint64_t l2_int_pa = page_pa(0u);
    uint64_t l2_out_pa = page_pa(1u);
    if (!l2_int_pa || !l2_out_pa) return false;

    uint64_t *l2_int = dyn_va + 0u * 512u;
    uint64_t *l2_out = dyn_va + 1u * 512u;
    for (uint32_t i = 0u; i < kIntL3Pages; ++i) {
        uint64_t pa = page_pa(2u + i);
        if (!pa) return false;
        l2_int[i] = pa | 3ULL;
    }
    const uint32_t out_l3_pages = out_slots * kOutL3PerSlot;
    for (uint32_t i = 0u; i < out_l3_pages; ++i) {
        uint64_t pa = page_pa(2u + kIntL3Pages + i);
        if (!pa) return false;
        l2_out[i] = pa | 3ULL;
    }
    CleanPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(dyn_va), dyn_pages * PageBytes);

    /* Wire L1[1] (0x40000000..0x7FFFFFFF) and L1[2] (0x80000000..0xBFFFFFFF) in root L1 table */
    auto *l1 = reinterpret_cast<uint64_t *>(g_smmu.table_va);
    l1[1] = l2_int_pa | 3ULL;
    l1[2] = l2_out_pa | 3ULL;
    CleanPoC_DcacheRegion(g_smmu.table_va, PageBytes);
    __asm__ volatile("dsb sy" ::: "memory");

    g_smmu.dyn_l3_va = dyn_va + 2u * 512u;
    g_smmu.num_out_slots = out_slots;
    sync_tlb_locked();
    return true;
}

} /* namespace */

extern "C" int nezha_iris_smmu_setup_dyn(struct nezha_iris_smmu_dyn_info *out)
{
    if (!out) return -22;
    memset(out, 0, sizeof(*out));
    if (!g_smmu.lock) {
        g_smmu.lock = IOLockAlloc();
        if (!g_smmu.lock) return -12;
    }
    if (g_smmu.ready) {
        out->uc_va = reinterpret_cast<void *>(g_smmu.uc_va);
        out->uc_iova = static_cast<uint32_t>(NEZHA_IRIS_IOVA_UC_REGION);
        out->uc_bytes = NEZHA_IRIS_UC_REGION_SIZE;
        out->num_out_slots = g_smmu.num_out_slots;
        return 0;
    }

    Sm8850Resources *common = Sm8850Resources::shared();
    if (!common) {
        printf("NEZHA IRIS SMMU: Sm8850Resources::shared() null\n");
        return -19;
    }
    g_smmu.common = common;

    uint64_t lease = 0;
    Sm8850ResourceStatus rrc = sm8850_resource_lease(common, IrisResource, IrisOwner, &lease);
    if (rrc != Sm8850Okay) {
        printf("NEZHA IRIS SMMU: lease failed rc=%d\n", (int)rrc);
        return -16;
    }
    g_smmu.lease = lease;

    vm_offset_t mmio_va = ml_io_map(NEZHA_IRIS_SMMU_PA, NEZHA_IRIS_SMMU_SIZE);
    if (!mmio_va) {
        printf("NEZHA IRIS SMMU: ml_io_map failed\n");
        return -12;
    }
    g_smmu.map.mapping = reinterpret_cast<volatile unsigned char *>(mmio_va);
    g_smmu.map.bytes = NEZHA_IRIS_SMMU_SIZE;
    if (ArmSmmu4KBindMmio(&g_smmu.map, &g_smmu.io) != ArmSmmu4KSuccess) {
        return -22;
    }

    if (sm8850_resource_enter(common, IrisResource, IrisOwner, lease) != Sm8850Okay) {
        return -16;
    }
    int assign_rc = sm8850_resource_smmu_assignment(common, IrisResource, IrisOwner, lease, &g_smmu.assignment);
    uint32_t id1 = 0, id2 = 0;
    bool geo_ok = (assign_rc == Sm8850Okay) &&
                  (g_smmu.assignment.bank == IrisBank) &&
                  !g_smmu.io.read32(g_smmu.io.cookie, 0x24, &id1) &&
                  !g_smmu.io.read32(g_smmu.io.cookie, 0x28, &id2);
    sm8850_resource_leave(common);
    if (!geo_ok) {
        printf("NEZHA IRIS SMMU: assignment check failed rc=%d bank=%u\n", assign_rc, IrisBank);
        return -16;
    }

    g_smmu.bank_base = (size_t(2u << ((id1 >> 28) & 7u)) + IrisBank) * PageBytes;
    const unsigned code = (id2 >> 4) & 15u;
    g_smmu.physical_bits = (code == 1u) ? 36u : (code == 2u ? 40u : 0u);
    if (!g_smmu.physical_bits) {
        printf("NEZHA IRIS SMMU: unsupported OAS code=%u\n", code);
        return -22;
    }

    if (!alloc_contig_block(RootPtPages * PageBytes, &g_smmu.table_va, &g_smmu.table_pa)) {
        printf("NEZHA IRIS SMMU: root PT alloc failed\n");
        return -12;
    }
    if (!alloc_contig_block(NEZHA_IRIS_UC_REGION_SIZE, &g_smmu.uc_va, &g_smmu.uc_pa)) {
        printf("NEZHA IRIS SMMU: UC_REGION 3MiB alloc failed\n");
        return -12;
    }

    ArmSmmu4KRange uc_range{};
    uc_range.iova = NEZHA_IRIS_IOVA_UC_REGION;
    uc_range.physical = g_smmu.uc_pa;
    uc_range.bytes = NEZHA_IRIS_UC_REGION_SIZE;
    uc_range.permissions = ArmSmmu4KRead | ArmSmmu4KWrite;
    uc_range.writeback = 1u;     /* SM8850 dma-coherent WB/WA */
    uc_range.shareability = 3u;  /* inner shareable */

    g_smmu.cfg = {};
    g_smmu.cfg.input_bits = 32u;
    g_smmu.cfg.output_bits = g_smmu.physical_bits;
    g_smmu.cfg.table_physical = g_smmu.table_pa;
    g_smmu.cfg.leaf_budget = 2048u; /* 3 MiB = 768 4K leaves */

    ArmSmmu4KStatus st = ArmSmmu4KBuild(&g_smmu.cfg, &uc_range, 1u,
        reinterpret_cast<uint64_t *>(g_smmu.table_va), RootPtPages, &g_smmu.tables);
    if (st != ArmSmmu4KSuccess) {
        printf("NEZHA IRIS SMMU: ArmSmmu4KBuild failed st=%d\n", (int)st);
        return -22;
    }
    CleanPoC_DcacheRegion(g_smmu.table_va, g_smmu.tables.table_pages * PageBytes);

    g_smmu.context = {};
    g_smmu.context.lower = &g_smmu.cfg;
    g_smmu.context.lower_tables = &g_smmu.tables;
    g_smmu.context.asid = IrisAsid;
    g_smmu.context.coherent_walk = 1u;
    g_smmu.context.stall_on_fault = 0u;
    g_smmu.context.continue_after_fault = 1u;

    if (armcpu_spi_attach(129u + IrisBank, false, iris_smmu_fault_irq, &g_smmu,
                          &g_smmu.irq_readback, &g_smmu.irq_route) != kIOReturnSuccess) {
        printf("NEZHA IRIS SMMU: fault SPI %u attach failed\n", 129u + IrisBank);
        return -5;
    }

    const ArmSmmu4KStream streams[4] = {
        { NezhaIrisVpuFirstSlot + 0u, (uint16_t)NEZHA_IRIS_SID_NS0 },
        { NezhaIrisVpuFirstSlot + 1u, (uint16_t)NEZHA_IRIS_SID_NS1 },
        { NezhaIrisVpuFirstSlot + 2u, (uint16_t)NEZHA_IRIS_SID_NS2 },
        { NezhaIrisVpuFirstSlot + 3u, (uint16_t)NEZHA_IRIS_SID_NS_PXL },
    };
    ArmSmmu4KStreamResult chk_res{}, att_res{};
    ArmSmmu4KProgramResult prog_res{};

    if (sm8850_resource_enter(common, IrisResource, IrisOwner, g_smmu.lease) != Sm8850Okay) {
        return -16;
    }
    st = ArmSmmu4KCheckFaultedStreams(&g_smmu.io, streams, 4u, IrisBank, &chk_res);
    if (st == ArmSmmu4KSuccess) {
        st = ArmSmmu4KProgramDisabledContext(&g_smmu.io, IrisBank, &g_smmu.context, 1000u, &prog_res);
    }
    if (st == ArmSmmu4KSuccess) {
        st = ArmSmmu4KAttachStreams(&g_smmu.io, &g_smmu.stream_state, streams, 4u, IrisBank, &g_smmu.context, &att_res);
    }
    sm8850_resource_leave(common);

    if (st != ArmSmmu4KSuccess) {
        printf("NEZHA IRIS SMMU: program/attach failed st=%d chk=%u prog=%u att=%u\n",
            (int)st, chk_res.phase, prog_res.phase, att_res.phase);
        return -5;
    }

    IOLockLock(g_smmu.lock);
    bool dyn_ok = setup_dynamic_l2_l3();
    IOLockUnlock(g_smmu.lock);
    if (!dyn_ok) {
        printf("NEZHA IRIS SMMU: dynamic L2/L3 setup failed\n");
        return -12;
    }

    g_smmu.ready = true;
    out->uc_va = reinterpret_cast<void *>(g_smmu.uc_va);
    out->uc_iova = static_cast<uint32_t>(NEZHA_IRIS_IOVA_UC_REGION);
    out->uc_bytes = NEZHA_IRIS_UC_REGION_SIZE;
    out->num_out_slots = g_smmu.num_out_slots;
    printf("NEZHA IRIS SMMU: bank=%u asid=%#x sids=%#x/%#x/%#x/%#x dyn_int=1GiB dyn_out=%ux32MiB WB-ISH\n",
        IrisBank, IrisAsid, NEZHA_IRIS_SID_NS0, NEZHA_IRIS_SID_NS1,
        NEZHA_IRIS_SID_NS2, NEZHA_IRIS_SID_NS_PXL, g_smmu.num_out_slots);
    return 0;
}

bool nezha_iris_smmu_prepare_ptes(IOMemoryDescriptor *desc, uint64_t bytes, uint64_t *ptes)
{
    if (!desc || !ptes || !bytes || bytes > desc->getLength() ||
        bytes > NEZHA_IRIS_OUT_SLOT_SIZE)
        return false;

    const uint32_t num_pages = static_cast<uint32_t>((bytes + 4095ULL) >> 12);
    uint32_t mapped = 0u;
    while (mapped < num_pages) {
        const uint64_t offset = static_cast<uint64_t>(mapped) << 12;
        IOByteCount length = 0u;
        const addr64_t pa = desc->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
        if (!pa || (pa & 4095ULL) || length < 4096u || (length < bytes - offset && (length & 4095ULL)))
            break;
        const uint64_t seg_pages = static_cast<uint64_t>(length) >> 12;
        for (uint64_t p = 0u; p < seg_pages && mapped < num_pages; ++p, ++mapped)
            ptes[mapped] = (pa + (p << 12)) | IrisLeafPteWb;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    return mapped == num_pages;
}

bool nezha_iris_smmu_fill_ptes(uint64_t iova, IOMemoryDescriptor *desc, uint32_t num_pages)
{
    if (!g_smmu.ready || !g_smmu.dyn_l3_va || !desc || !num_pages || iova < NEZHA_IRIS_DYN_IOVA_BASE)
        return false;
    const uint64_t rel = (iova - NEZHA_IRIS_DYN_IOVA_BASE) >> 12;
    if (rel + num_pages > max_dyn_pages()) return false;

    IOLockLock(g_smmu.lock);
    uint64_t *pte = &g_smmu.dyn_l3_va[rel];
    uint32_t mapped = 0u;
    uint64_t off = 0u;
    while (mapped < num_pages) {
        IOByteCount seg_len = 0;
        const addr64_t pa = desc->getPhysicalSegment(off, &seg_len, kIOMemoryMapperNone);
        if (!pa || !seg_len || (pa & 4095ULL) || (seg_len < 4096u)) {
            memset(pte, 0, (size_t)mapped * sizeof(uint64_t));
            CleanPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(pte), (size_t)mapped * sizeof(uint64_t));
            IOLockUnlock(g_smmu.lock);
            return false;
        }
        uint64_t seg_pages = (uint64_t)seg_len >> 12;
        for (uint64_t p = 0; p < seg_pages && mapped < num_pages; ++p, ++mapped)
            pte[mapped] = (pa + (p << 12)) | IrisLeafPteWb;
        off += seg_pages << 12;
    }
    IOLockUnlock(g_smmu.lock);
    return true;
}

bool nezha_iris_smmu_map_pages(uint64_t iova, IOMemoryDescriptor *desc,
                               uint32_t num_pages, const uint64_t *prepared_ptes)
{
    if (!g_smmu.ready || !g_smmu.dyn_l3_va || !desc || !num_pages || iova < NEZHA_IRIS_DYN_IOVA_BASE)
        return false;
    const uint64_t rel = (iova - NEZHA_IRIS_DYN_IOVA_BASE) >> 12;
    if (rel + num_pages > max_dyn_pages()) return false;

    IOLockLock(g_smmu.lock);
    uint64_t *pte = &g_smmu.dyn_l3_va[rel];
    if (prepared_ptes) {
        memcpy(pte, prepared_ptes, (size_t)num_pages * sizeof(uint64_t));
        CleanPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(pte), (size_t)num_pages * sizeof(uint64_t));
        sync_tlb_locked();
        IOLockUnlock(g_smmu.lock);
        return true;
    }
    uint32_t mapped = 0u;
    uint64_t off = 0u;
    while (mapped < num_pages) {
        IOByteCount seg_len = 0;
        const addr64_t pa = desc->getPhysicalSegment(off, &seg_len, kIOMemoryMapperNone);
        if (!pa || !seg_len || (pa & 4095ULL) || (seg_len < 4096u)) {
            memset(pte, 0, (size_t)mapped * sizeof(uint64_t));
            CleanPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(pte), (size_t)mapped * sizeof(uint64_t));
            IOLockUnlock(g_smmu.lock);
            return false;
        }
        uint64_t seg_pages = (uint64_t)seg_len >> 12;
        for (uint64_t p = 0; p < seg_pages && mapped < num_pages; ++p, ++mapped)
            pte[mapped] = (pa + (p << 12)) | IrisLeafPteWb;
        off += seg_pages << 12;
    }
    CleanPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(pte), (size_t)num_pages * sizeof(uint64_t));
    sync_tlb_locked();
    IOLockUnlock(g_smmu.lock);
    return true;
}

extern "C" void nezha_iris_smmu_clean_ptes(uint64_t iova, uint32_t num_pages)
{
    if (!g_smmu.ready || !g_smmu.dyn_l3_va || !num_pages || iova < NEZHA_IRIS_DYN_IOVA_BASE) return;
    const uint64_t rel = (iova - NEZHA_IRIS_DYN_IOVA_BASE) >> 12;
    if (rel + num_pages > max_dyn_pages()) return;
    IOLockLock(g_smmu.lock);
    CleanPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(&g_smmu.dyn_l3_va[rel]),
                          (size_t)num_pages * sizeof(uint64_t));
    IOLockUnlock(g_smmu.lock);
}

extern "C" void nezha_iris_smmu_sync_tlb(void)
{
    if (!g_smmu.ready) return;
    IOLockLock(g_smmu.lock);
    sync_tlb_locked();
    IOLockUnlock(g_smmu.lock);
}

extern "C" void nezha_iris_smmu_unmap_pages(uint64_t iova, uint32_t num_pages)
{
    if (!g_smmu.ready || !g_smmu.dyn_l3_va || !num_pages || iova < NEZHA_IRIS_DYN_IOVA_BASE) return;
    const uint64_t rel = (iova - NEZHA_IRIS_DYN_IOVA_BASE) >> 12;
    if (rel + num_pages > max_dyn_pages()) return;
    IOLockLock(g_smmu.lock);
    uint64_t *pte = &g_smmu.dyn_l3_va[rel];
    memset(pte, 0, (size_t)num_pages * sizeof(uint64_t));
    CleanPoC_DcacheRegion(reinterpret_cast<vm_offset_t>(pte), (size_t)num_pages * sizeof(uint64_t));
    sync_tlb_locked();
    IOLockUnlock(g_smmu.lock);
}

extern "C" uint32_t nezha_iris_smmu_fault_status(uint64_t *out_far)
{
    uint32_t fsr = __atomic_load_n(&g_smmu.fault, __ATOMIC_ACQUIRE);
    if (!fsr && g_smmu.ready) {
        (void)g_smmu.io.read32(g_smmu.io.cookie, g_smmu.bank_base + 0x58, &fsr);
        if (fsr & FaultMask) {
            uint64_t far = 0;
            (void)g_smmu.io.read64(g_smmu.io.cookie, g_smmu.bank_base + 0x60, &far);
            if (out_far) *out_far = far;
            return fsr;
        }
        fsr = 0;
    }
    if (out_far) *out_far = g_smmu.fault_addr;
    return fsr;
}

extern "C" void nezha_iris_smmu_quiesce(void)
{
    if (!g_smmu.ready || !g_smmu.common) return;
    const ArmSmmu4KStream streams[4] = {
        { NezhaIrisVpuFirstSlot + 0u, (uint16_t)NEZHA_IRIS_SID_NS0 },
        { NezhaIrisVpuFirstSlot + 1u, (uint16_t)NEZHA_IRIS_SID_NS1 },
        { NezhaIrisVpuFirstSlot + 2u, (uint16_t)NEZHA_IRIS_SID_NS2 },
        { NezhaIrisVpuFirstSlot + 3u, (uint16_t)NEZHA_IRIS_SID_NS_PXL },
    };
    ArmSmmu4KStreamResult qres{};
    if (sm8850_resource_enter(g_smmu.common, IrisResource, IrisOwner, g_smmu.lease) == Sm8850Okay) {
        (void)ArmSmmu4KQuiesceStreams(&g_smmu.io, &g_smmu.stream_state, streams, 4u, IrisBank, &g_smmu.context, &qres);
        sm8850_resource_leave(g_smmu.common);
    }
    g_smmu.ready = false;
}
