/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8850 Apps SMMU Bank 11 native owner for Qualcomm Iris VPU 4.0.
 * Follows the validated NezhaCameraNativeSmmu.cpp / Sm8850Resources / ArmSmmu4K pattern. */
#include "NezhaIrisVpu4NativeSmmu.h"
#include "NezhaIrisVpu4Regs.h"
#include "NezhaJointResources.h"
#include "ArmSmmu4K.h"
#include "ArmSmmu4KMmio.h"
#include "ArmSmmu4KStreams.h"
#include "Sm8850ResourcesNative.h"

#include <IOKit/IOLib.h>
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

constexpr unsigned IrisOwner = NezhaIrisVpuOwner;
constexpr unsigned IrisResource = NezhaIrisVpuResource;
constexpr unsigned IrisBank = NezhaIrisVpuSmmuBank;
constexpr unsigned IrisAsid = NezhaIrisVpuSmmuAsid;
constexpr size_t   PageBytes = 4096;
constexpr size_t   ChunkBytes = 2 * 1024 * 1024;  /* 2 MiB contiguous allocations */
constexpr size_t   TablePages = 96;               /* 384 KiB page table pool (plenty for 71 MiB 4K leaves) */
constexpr uint32_t FaultMask = 0xc00001feu;
constexpr uint32_t FaultInterrupt = 1u << 6;

/* Total chunks: UC=3M (1x3M), BITSTREAM=4M (2x2M), INTERNAL=32M (16x2M), OUTPUT=32M (16x2M) = 35 ranges */
constexpr unsigned MaxRanges = 48;

struct DmaChunk {
    vm_offset_t va;
    uint64_t    pa;
    uint32_t    iova;
    uint32_t    bytes;
};

struct IrisSmmuState {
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
    DmaChunk                chunks[MaxRanges]{};
    unsigned                chunk_count{};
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

static bool alloc_region(uint32_t base_iova, uint32_t total_bytes, uint32_t chunk_bytes,
                         void **first_va_out)
{
    uint32_t off = 0;
    while (off < total_bytes) {
        if (g_smmu.chunk_count >= MaxRanges) {
            return false;
        }
        uint32_t sz = (total_bytes - off) < chunk_bytes ? (total_bytes - off) : chunk_bytes;
        vm_offset_t va = 0;
        uint64_t pa = 0;
        if (!alloc_contig_block(sz, &va, &pa)) {
            return false;
        }
        if (off == 0 && first_va_out) {
            *first_va_out = (void *)va;
        }
        DmaChunk &c = g_smmu.chunks[g_smmu.chunk_count++];
        c.va = va;
        c.pa = pa;
        c.iova = base_iova + off;
        c.bytes = sz;
        off += sz;
    }
    return true;
}

} /* namespace */

extern "C" int nezha_iris_smmu_setup(struct nezha_iris_smmu_pool *out)
{
    if (!out) {
        return -22;
    }
    if (g_smmu.ready) {
        return 0;
    }
    if (!sm8850_usb_domain_ready()) {
        return -11;
    }
    Sm8850Resources *common = sm8850_native_resources();
    if (!common) {
        return -19;
    }
    if (sm8850_resource_acquire(common, IrisResource, IrisOwner, &g_smmu.lease) != Sm8850Okay) {
        printf("NEZHA IRIS SMMU: resource %u acquire failed\n", IrisResource);
        return -16;
    }
    g_smmu.common = common;
    g_smmu.assignment = {
        IrisBank, IrisAsid,
        { NezhaIrisVpuFirstSlot + 0u, NezhaIrisVpuFirstSlot + 1u,
          NezhaIrisVpuFirstSlot + 2u, NezhaIrisVpuFirstSlot + 3u },
        { NEZHA_IRIS_SID_NS0, NEZHA_IRIS_SID_NS1,
          NEZHA_IRIS_SID_NS2, NEZHA_IRIS_SID_NS_PXL },
        4u
    };

    g_smmu.map = {
        reinterpret_cast<volatile unsigned char *>(ml_io_map(NEZHA_IRIS_SMMU_PA, NEZHA_IRIS_SMMU_SIZE)),
        NEZHA_IRIS_SMMU_SIZE
    };
    if (!g_smmu.map.mapping || ArmSmmu4KBindMmio(&g_smmu.map, &g_smmu.io) != ArmSmmu4KSuccess) {
        printf("NEZHA IRIS SMMU: MMIO bind failed\n");
        return -5;
    }

    /* Check assignment and discover bank geometry under the shared configuration lock */
    if (sm8850_resource_enter(common, IrisResource, IrisOwner, g_smmu.lease) != Sm8850Okay) {
        return -16;
    }
    uint32_t id1 = 0, id2 = 0;
    int assign_rc = sm8850_smmu_check_assignment(common, &g_smmu.assignment);
    bool geo_ok = (assign_rc == Sm8850Okay) &&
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

    /* Allocate page tables + DMA pools outside the SMMU lock */
    if (!alloc_contig_block(TablePages * PageBytes, &g_smmu.table_va, &g_smmu.table_pa)) {
        printf("NEZHA IRIS SMMU: page table alloc failed\n");
        return -12;
    }

    void *uc_va = nullptr, *bs_va = nullptr, *int_va = nullptr, *out_va = nullptr;
    /* UC_REGION must be a single contiguous VA mapping for HFI queue table + rings */
    if (!alloc_region((uint32_t)NEZHA_IRIS_IOVA_UC_REGION, NEZHA_IRIS_UC_REGION_SIZE,
                      NEZHA_IRIS_UC_REGION_SIZE, &uc_va)) {
        printf("NEZHA IRIS SMMU: UC_REGION 3MiB alloc failed\n");
        return -12;
    }
    if (!alloc_region((uint32_t)NEZHA_IRIS_IOVA_BITSTREAM, (uint32_t)NEZHA_IRIS_BITSTREAM_SIZE,
                      ChunkBytes, &bs_va)) {
        printf("NEZHA IRIS SMMU: BITSTREAM 4MiB alloc failed\n");
        return -12;
    }
    if (!alloc_region((uint32_t)NEZHA_IRIS_IOVA_INTERNAL, (uint32_t)NEZHA_IRIS_INTERNAL_SIZE,
                      ChunkBytes, &int_va)) {
        printf("NEZHA IRIS SMMU: INTERNAL 16MiB alloc failed\n");
        return -12;
    }
    if (!alloc_region((uint32_t)NEZHA_IRIS_IOVA_OUTPUT, (uint32_t)NEZHA_IRIS_OUTPUT_SIZE,
                      ChunkBytes, &out_va)) {
        printf("NEZHA IRIS SMMU: OUTPUT 32MiB alloc failed\n");
        return -12;
    }

    /* Build sorted 4K LPAE stage-1 page tables */
    ArmSmmu4KRange ranges[MaxRanges]{};
    for (unsigned i = 0; i < g_smmu.chunk_count; ++i) {
        ranges[i].iova = g_smmu.chunks[i].iova;
        ranges[i].physical = g_smmu.chunks[i].pa;
        ranges[i].bytes = g_smmu.chunks[i].bytes;
        ranges[i].permissions = ArmSmmu4KRead | ArmSmmu4KWrite;
        ranges[i].writeback = 1u;     /* dma-coherent WB/WA */
        ranges[i].shareability = 3u;  /* inner shareable */
    }
    g_smmu.cfg = {};
    g_smmu.cfg.input_bits = 32u;
    g_smmu.cfg.output_bits = g_smmu.physical_bits;
    g_smmu.cfg.table_physical = g_smmu.table_pa;
    g_smmu.cfg.leaf_budget = 32768u;  /* 71 MiB = 18176 4K pages; 32768 covers up to 128 MiB */

    ArmSmmu4KStatus st = ArmSmmu4KBuild(&g_smmu.cfg, ranges, g_smmu.chunk_count,
        reinterpret_cast<uint64_t *>(g_smmu.table_va), TablePages, &g_smmu.tables);
    if (st != ArmSmmu4KSuccess) {
        printf("NEZHA IRIS SMMU: ArmSmmu4KBuild failed st=%d chunks=%u\n", (int)st, g_smmu.chunk_count);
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

    /* Attach bank fault SPI (129 + bank) */
    if (armcpu_spi_attach(129u + IrisBank, false, iris_smmu_fault_irq, &g_smmu,
                          &g_smmu.irq_readback, &g_smmu.irq_route) != kIOReturnSuccess) {
        printf("NEZHA IRIS SMMU: fault SPI %u attach failed\n", 129u + IrisBank);
        return -5;
    }

    /* Program Bank 11 and attach all 4 Iris SIDs under the shared SMMU lock */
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
        printf("NEZHA IRIS SMMU: program/attach failed st=%d chk_ph=%u prog_ph=%u att_ph=%u\n",
            (int)st, chk_res.phase, prog_res.phase, att_res.phase);
        return -5;
    }

    g_smmu.ready = true;
    out->uc_va = uc_va;
    out->uc_iova = (uint32_t)NEZHA_IRIS_IOVA_UC_REGION;
    out->uc_bytes = NEZHA_IRIS_UC_REGION_SIZE;
    out->bitstream_va = bs_va;
    out->bitstream_iova = (uint32_t)NEZHA_IRIS_IOVA_BITSTREAM;
    out->bitstream_bytes = (uint32_t)NEZHA_IRIS_BITSTREAM_SIZE;
    out->internal_va = int_va;
    out->internal_iova = (uint32_t)NEZHA_IRIS_IOVA_INTERNAL;
    out->internal_bytes = (uint32_t)NEZHA_IRIS_INTERNAL_SIZE;
    out->output_va = out_va;
    out->output_iova = (uint32_t)NEZHA_IRIS_IOVA_OUTPUT;
    out->output_bytes = (uint32_t)NEZHA_IRIS_OUTPUT_SIZE;
    out->fault_status = 0u;
    out->fault_addr = 0u;

    printf("NEZHA IRIS SMMU: bank=%u asid=%#x sids=0x1940/0x1a20/0x1944/0x1943 tables=%zu pages leaves=%zu READY\n",
        IrisBank, IrisAsid, g_smmu.tables.table_pages, g_smmu.tables.leaf_pages);
    return 0;
}

extern "C" void *nezha_iris_smmu_va(uint32_t iova, uint32_t bytes)
{
    for (unsigned i = 0; i < g_smmu.chunk_count; ++i) {
        const DmaChunk &c = g_smmu.chunks[i];
        if (iova >= c.iova && (iova - c.iova) <= c.bytes && bytes <= (c.bytes - (iova - c.iova))) {
            return reinterpret_cast<void *>(c.va + (iova - c.iova));
        }
    }
    return nullptr;
}

extern "C" void nezha_iris_smmu_sync_for_device(uint32_t iova, uint32_t bytes)
{
    uint32_t cur = iova;
    uint32_t rem = bytes;
    while (rem > 0u) {
        bool found = false;
        for (unsigned i = 0; i < g_smmu.chunk_count; ++i) {
            const DmaChunk &c = g_smmu.chunks[i];
            if (cur >= c.iova && cur < c.iova + c.bytes) {
                uint32_t off = cur - c.iova;
                uint32_t step = (c.bytes - off) < rem ? (c.bytes - off) : rem;
                CleanPoC_DcacheRegion(c.va + off, step);
                cur += step;
                rem -= step;
                found = true;
                break;
            }
        }
        if (!found) {
            break;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

extern "C" void nezha_iris_smmu_sync_for_cpu(uint32_t iova, uint32_t bytes)
{
    uint32_t cur = iova;
    uint32_t rem = bytes;
    while (rem > 0u) {
        bool found = false;
        for (unsigned i = 0; i < g_smmu.chunk_count; ++i) {
            const DmaChunk &c = g_smmu.chunks[i];
            if (cur >= c.iova && cur < c.iova + c.bytes) {
                uint32_t off = cur - c.iova;
                uint32_t step = (c.bytes - off) < rem ? (c.bytes - off) : rem;
                FlushPoC_DcacheRegion(c.va + off, step);
                cur += step;
                rem -= step;
                found = true;
                break;
            }
        }
        if (!found) {
            break;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

extern "C" uint32_t nezha_iris_smmu_fault_status(uint64_t *out_far)
{
    uint32_t f = __atomic_load_n(&g_smmu.fault, __ATOMIC_ACQUIRE);
    if (out_far) {
        *out_far = g_smmu.fault_addr;
    }
    return f;
}


extern "C" int nezha_iris_smmu_copy_from_user(uint32_t iova, uint64_t user_addr, uint32_t bytes)
{
    uint32_t cur = iova;
    uint64_t ucur = user_addr;
    uint32_t rem = bytes;
    while (rem > 0u) {
        bool found = false;
        for (unsigned i = 0; i < g_smmu.chunk_count; ++i) {
            const DmaChunk &c = g_smmu.chunks[i];
            if (cur >= c.iova && cur < c.iova + c.bytes) {
                uint32_t off = cur - c.iova;
                uint32_t step = (c.bytes - off) < rem ? (c.bytes - off) : rem;
                int err = copyin((user_addr_t)ucur, reinterpret_cast<void *>(c.va + off), step);
                if (err) return err;
                cur += step;
                ucur += step;
                rem -= step;
                found = true;
                break;
            }
        }
        if (!found) return 14;
    }
    return 0;
}

extern "C" int nezha_iris_smmu_copy_to_user(uint32_t iova, uint64_t user_addr, uint32_t bytes)
{
    uint32_t cur = iova;
    uint64_t ucur = user_addr;
    uint32_t rem = bytes;
    while (rem > 0u) {
        bool found = false;
        for (unsigned i = 0; i < g_smmu.chunk_count; ++i) {
            const DmaChunk &c = g_smmu.chunks[i];
            if (cur >= c.iova && cur < c.iova + c.bytes) {
                uint32_t off = cur - c.iova;
                uint32_t step = (c.bytes - off) < rem ? (c.bytes - off) : rem;
                int err = copyout(reinterpret_cast<const void *>(c.va + off), (user_addr_t)ucur, step);
                if (err) return err;
                cur += step;
                ucur += step;
                rem -= step;
                found = true;
                break;
            }
        }
        if (!found) return 14;
    }
    return 0;
}

extern "C" void nezha_iris_smmu_quiesce(void)
{
    if (!g_smmu.io.read32 || !g_smmu.io.write32 || !g_smmu.bank_base) {
        return;
    }
    uint32_t sctlr = 0;
    if (!g_smmu.io.read32(g_smmu.io.cookie, g_smmu.bank_base, &sctlr)) {
        (void)g_smmu.io.write32(g_smmu.io.cookie, g_smmu.bank_base, sctlr & ~(1u | FaultInterrupt));
        (void)g_smmu.io.barrier(g_smmu.io.cookie);
    }
    uint32_t fsr = 0;
    if (!g_smmu.io.read32(g_smmu.io.cookie, g_smmu.bank_base + 0x58, &fsr) && (fsr & FaultMask)) {
        (void)g_smmu.io.write32(g_smmu.io.cookie, g_smmu.bank_base + 0x58, fsr);
        (void)g_smmu.io.barrier(g_smmu.io.cookie);
    }
    g_smmu.ready = false;
    printf("NEZHA IRIS SMMU: bank=%u quiesced after boot error (fsr=%#x)\n", IrisBank, fsr);
}

extern "C" int nezha_iris_smmu_zero(uint32_t iova, uint32_t bytes)
{
    uint32_t cur = iova;
    uint32_t rem = bytes;
    while (rem > 0u) {
        bool found = false;
        for (unsigned i = 0; i < g_smmu.chunk_count; ++i) {
            const DmaChunk &c = g_smmu.chunks[i];
            if (cur >= c.iova && cur < c.iova + c.bytes) {
                uint32_t off = cur - c.iova;
                uint32_t step = (c.bytes - off) < rem ? (c.bytes - off) : rem;
                bzero(reinterpret_cast<void *>(c.va + off), step);
                cur += step;
                rem -= step;
                found = true;
                break;
            }
        }
        if (!found) return 14;
    }
    return 0;
}
