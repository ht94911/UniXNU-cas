/* SPDX-License-Identifier: MIT */
#include "NezhaCameraNativeMemory.h"
#include "NezhaCameraMainCapture.h"
#include "NezhaCameraFrameMarker.h"
#include "NativeAdrenoMemory.h"

#include <IOKit/IOLib.h>

namespace {
constexpr size_t Page = 4096;
constexpr size_t TablePages = 32;
constexpr size_t MaxFrame = 15 * 1024 * 1024; // 4096x3072 packed RAW10.
constexpr uint64_t FirstIova = 0x01000000;
constexpr uint64_t SecondIova = 0x02000000;
constexpr uint64_t ThirdIova = 0x03000000;
constexpr unsigned Frames = NezhaCameraRdi1080MaxFrames;
constexpr unsigned AllHeld = (1u << (Frames + 1u)) - 1u;
constexpr uint8_t Sentinel = 0xa5;

void device_barrier()
{
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}
}

struct NezhaCameraNativeMemory {
    NativeAdrenoMemory frame[Frames], tables;
    NezhaCameraDmaPlan plan{};
    ArmSmmu4KConfig config{};
    size_t frame_bytes{};
    NezhaCameraRaw10Layout layout{};
    unsigned held{}, cpu{};
    unsigned physical_bits{};
    bool ready{}, pool_ready{}, shared{};
};

// One capture worker. Keep the successfully prepared, bounded camera pool
// wired across close/open; only a fully detached session may reuse it.
static NezhaCameraNativeMemory memory_storage;
static bool memory_in_use;
struct NzRearMemory {
    NezhaCameraNativeMemory *main{};
    NezhaCameraNativeMemory extra[NzDmaMaxReceivers-1];
    NativeAdrenoMemory tables;
    NzRearDmaPlan plan{};
    NzRearDomain domain{};
    NezhaCameraDmaPlan buffers[NzDmaMaxReceivers]{};
    ArmSmmu4KConfig config{};
    unsigned count{};
    bool table_held{},ready{},active{},closing{};
};
static NzRearMemory rear_storage;
static NezhaCameraNativeMemory *path_at(NzRearMemory *m,unsigned i)
{
    return i?&m->extra[i-1]:m->main;
}
static NezhaCameraNativeMemoryFailure memory_failure;

static bool failed(unsigned step, unsigned object, uint32_t status,
    size_t bytes = 0, size_t spans = 0)
{
    if (!memory_failure.step) {
        memory_failure.step = step;
        memory_failure.object = object;
        memory_failure.status = status;
        memory_failure.requested_bytes = bytes;
        memory_failure.spans = spans;
        memory_failure.held = memory_storage.held;
    }
    return false;
}

void nezha_camera_native_memory_failure(NezhaCameraNativeMemoryFailure *out)
{
    if (out) *out = memory_failure;
}

static bool prepare_raw(NezhaCameraNativeMemory *memory,bool reused,unsigned path)
{
    const size_t bytes=memory->frame_bytes;
    const unsigned physical_bits=memory->physical_bits;
    IOReturn operation;
    for (unsigned i = 0; i < Frames; ++i) {
        auto &frame = memory->frame[i];
        if (!reused) {
            operation = frame.allocate(bytes, physical_bits, false, MaxFrame);
            if (operation != kIOReturnSuccess) {
                return failed(NezhaMemoryFrameAllocate, path*Frames+i + 1, operation, bytes, frame.spanCount());
            }
        }
        if (!frame.mapping() || frame.bytes() != bytes || !frame.spanCount() ||
            frame.quarantined() || frame.deviceReferences()) {
            return failed(NezhaMemoryPool, path*Frames+i + 1, kIOReturnNotReady, bytes, frame.spanCount());
        }
        // RAW has one kernel mapping and no user/physical-aperture reader.
        // The existing owner cleans its old lines and changes all tracked
        // CPU mappings while no device reference exists. Its per-frame
        // acquire/publication checks then need no 15 MiB cache-line walk.
        if (!reused) {
            operation = frame.makeWriteCombined();
            if (operation != kIOReturnSuccess) {
                return failed(NezhaMemoryFrameCacheMode, path*Frames+i + 1, operation, bytes, frame.spanCount());
            }
        }
        if (!frame.writeCombined()) {
            return failed(NezhaMemoryFrameCacheMode, path*Frames+i + 1, kIOReturnNotReady, bytes, frame.spanCount());
        }
        memset(frame.mapping(), Sentinel, bytes);
        operation = frame.publishForDevice(0, bytes, true);
        if (operation != kIOReturnSuccess) {
            return failed(NezhaMemoryFramePublish, path*Frames+i + 1, operation, bytes, frame.spanCount());
        }
    }
    return true;
}

bool nezha_camera_native_memory_prepare(NezhaCameraNativeMemory **out,
    unsigned physical_bits, uint32_t width, uint32_t height)
{
    memory_failure = {};
    if (!out || *out || memory_in_use || (physical_bits != 36 && physical_bits != 40)) {
        return failed(NezhaMemoryArguments, 0, kIOReturnBadArgument);
    }
    const NezhaCameraFrameMapping allowed[] = {
        {FirstIova, MaxFrame}, {SecondIova, MaxFrame}, {ThirdIova, MaxFrame}};
    NezhaCameraRdi1080 layout{};
    if (!nezha_camera_rdi1080_pool_layout(width, height, allowed, Frames, &layout) ||
        layout.layout.frame_bytes > MaxFrame) {
        return failed(NezhaMemoryLayout, 0, kIOReturnBadArgument);
    }
    auto *memory = &memory_storage;
    // Keep the same 15 MiB camera-owned allocation and SMMU plan for
    // the four 3072-line modes. RDI and frame markers still use the
    // actual 5104-byte HPE or 5120-byte wide pitch. No mapping grows at
    // handoff. The old pool is unavailable until all device refs retire.
    const bool photo_mode=height==3072 && (width==4080 || width==4096);
    const size_t bytes = photo_mode?MaxFrame:
        (size_t(layout.layout.frame_bytes) + Page - 1) & ~(Page - 1);
    const bool reused = memory->pool_ready;
    memory_failure.reused = reused;
    if (memory->held || memory->cpu || (reused &&
        (memory->physical_bits != physical_bits || memory->frame_bytes != bytes ||
         (!photo_mode && memory->layout.width!=width) || memory->layout.height!=height ||
         (photo_mode && memory->layout.width!=4080 && memory->layout.width!=4096)))) {
        return failed(NezhaMemoryPool, 0, kIOReturnBusy, bytes);
    }
    memory_in_use = true;
    *out = memory;
    memory->ready = false;
    memory->frame_bytes = bytes;
    memory->layout = layout.layout;
    memory->physical_bits = physical_bits;
    IOReturn operation;
    if (!reused) {
        operation = memory->tables.allocate(TablePages * Page, physical_bits, true, TablePages * Page);
        if (operation != kIOReturnSuccess) {
            return failed(NezhaMemoryTableAllocate, 0, operation, TablePages * Page,
                memory->tables.spanCount());
        }
    }
    if (memory->tables.spanCount() != 1 || !memory->tables.mapping() ||
        memory->tables.bytes() != TablePages * Page || memory->tables.quarantined() ||
        memory->tables.deviceReferences()) {
        return failed(NezhaMemoryTableSpans, 0, kIOReturnUnsupported, TablePages * Page,
            memory->tables.spanCount());
    }
    if (!prepare_raw(memory,reused,0)) return false;
    if (!reused) {
        size_t count = 0;
        for (const auto &frame : memory->frame) count += frame.spanCount();
        if (!count || count > (Frames * MaxFrame / Page)) {
            return failed(NezhaMemoryRanges, 0, kIOReturnNoResources, count * sizeof(ArmSmmu4KRange), count);
        }
        auto *ranges = IONewData(ArmSmmu4KRange, count);
        if (!ranges) {
            return failed(NezhaMemoryRanges, 0, kIOReturnNoMemory, count * sizeof(ArmSmmu4KRange), count);
        }
        const NezhaCameraFrameMapping frames[] = {
            {FirstIova, bytes}, {SecondIova, bytes}, {ThirdIova, bytes}};
        size_t cursor = 0;
        for (unsigned i = 0; i < Frames; ++i) {
            const auto &frame = memory->frame[i];
            for (size_t j = 0; j < frame.spanCount(); ++j) {
                const auto &span = frame.spans()[j];
                ranges[cursor++] = {frames[i].iova + span.offset, span.physical, span.bytes,
                    ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
            }
        }
        memory->config = {32, physical_bits, memory->tables.spans()[0].physical, Frames * bytes / Page};
        const auto status = nezha_camera_build_frame_pool_span_tables(&memory->config, frames, Frames, photo_mode ? 4096u : width, height,
            ranges, count, static_cast<uint64_t *>(memory->tables.mapping()), TablePages, &memory->plan);
        IODeleteData(ranges, ArmSmmu4KRange, count);
        if (status != ArmSmmu4KSuccess) {
            return failed(NezhaMemoryBuildTables, 0, status, TablePages * Page, count);
        }
    }
    // The pool and its exact physical spans have not changed. Keep the
    // immutable mapping plan as well, avoiding fresh range allocations.
    operation = memory->tables.publishForDevice(0, memory->plan.tables.table_pages * Page, false,
        false, NativeAdrenoPhaseTable);
    if (operation != kIOReturnSuccess) {
        return failed(NezhaMemoryTablePublish, 0, operation, memory->plan.tables.table_pages * Page,
            memory->tables.spanCount());
    }
    device_barrier();
    memory->ready = true;
    memory->pool_ready = true;
    memory_failure.raw_write_combined = true;
    return true;
}

const NezhaCameraDmaPlan *nezha_camera_native_memory_plan(const NezhaCameraNativeMemory *memory)
{
    return memory && memory->ready && !memory->shared ? &memory->plan : nullptr;
}

const ArmSmmu4KConfig *nezha_camera_native_memory_config(const NezhaCameraNativeMemory *memory)
{
    return memory && memory->ready && !memory->shared ? &memory->config : nullptr;
}

bool nezha_camera_native_memory_hold(NezhaCameraNativeMemory *memory)
{
    if (!memory || memory->shared || !memory->ready || memory->held != 0) {
        return failed(NezhaMemoryHold, 0, kIOReturnNotReady);
    }
    NativeAdrenoMemory *owned[] = {&memory->tables, &memory->frame[0], &memory->frame[1], &memory->frame[2]};
    for (unsigned i = 0; i < Frames + 1u; ++i) {
        const IOReturn operation = owned[i]->holdForDevice();
        if (operation != kIOReturnSuccess) {
            return failed(NezhaMemoryHold, i, operation, owned[i]->bytes(), owned[i]->spanCount());
        }
        memory->held |= 1u << i;
    }
    return true;
}

const void *nezha_camera_native_memory_acquire(NezhaCameraNativeMemory *memory, unsigned index)
{
    if (!memory || !memory->ready || memory->held != (memory->shared ? AllHeld-1u : AllHeld) || index >= Frames || (memory->cpu & (1u << index))) {
        return nullptr;
    }
    auto &frame = memory->frame[index];
    if (!frame.writeCombined()) return nullptr;
    if (frame.acquireDeviceWrites(0, memory->frame_bytes, NativeAdrenoPhaseComplete) != kIOReturnSuccess) {
        return nullptr;
    }
    device_barrier();
    memory->cpu |= 1u << index;
    return frame.mapping();
}

bool nezha_camera_native_memory_publish(NezhaCameraNativeMemory *memory, unsigned index)
{
    if (!memory || !memory->ready || index >= Frames || (memory->cpu & (1u << index)) == 0) {
        return false;
    }
    if (!memory->frame[index].writeCombined()) return false;
    /* Keep the same four marker ranges and owner checks. The exclusive
     * RAW mapping is uncached; the barrier below completes marker stores
     * before the caller publishes an address to the VFE write master. */
    for (unsigned row = 0; row < NezhaCameraFrameMarkerRows; ++row) {
        const size_t marker = nezha_camera_frame_marker_offset(&memory->layout, row);
        const size_t begin = marker & ~(Page - 1);
        const size_t end = (marker + NezhaCameraFrameMarkerBytes + Page - 1) & ~(Page - 1);
        if (end > memory->frame_bytes || end <= begin ||
            memory->frame[index].publishForDevice(begin, end - begin, true) != kIOReturnSuccess) {
            return false;
        }
    }
    device_barrier();
    memory->cpu &= ~(1u << index);
    return true;
}

bool nezha_camera_native_memory_drop(NezhaCameraNativeMemory *memory, unsigned index)
{
    if (!memory || !memory->ready || index >= Frames || (memory->cpu & (1u << index)) == 0) {
        return false;
    }
    memory->cpu &= ~(1u << index);
    return true;
}

bool nezha_camera_native_memory_release(NezhaCameraNativeMemory **out, bool dma_detached)
{
    if (!out || *out != &memory_storage || !memory_in_use || memory_storage.shared) {
        return failed(NezhaMemoryRelease, 0, kIOReturnBadArgument);
    }
    auto *memory = *out;
    if ((memory->held && !dma_detached) || memory->cpu) {
        return failed(NezhaMemoryRelease, 0, kIOReturnBusy);
    }
    memory->ready = false;
    NativeAdrenoMemory *owned[] = {&memory->tables, &memory->frame[0], &memory->frame[1], &memory->frame[2]};
    for (unsigned i = Frames + 1u; i != 0; --i) {
        const unsigned index = i - 1, bit = 1u << index;
        if (memory->held & bit) {
            const IOReturn operation = owned[index]->retireAfterQuiescence();
            if (operation != kIOReturnSuccess) {
                return failed(NezhaMemoryRetire, index, operation, owned[index]->bytes(), owned[index]->spanCount());
            }
            memory->held &= ~bit;
        }
        if (owned[index]->quarantined() || owned[index]->deviceReferences()) {
            return failed(NezhaMemoryRelease, index, kIOReturnBusy, owned[index]->bytes(), owned[index]->spanCount());
        }
        if (!memory->pool_ready && owned[index]->backed()) {
            const IOReturn operation = owned[index]->release();
            if (operation != kIOReturnSuccess) {
                return failed(NezhaMemoryRelease, index, operation, owned[index]->bytes(), owned[index]->spanCount());
            }
        }
    }
    memory->cpu = 0;
    if (!memory->pool_ready) {
        memory->plan = {};
        memory->config = {};
        memory->frame_bytes = 0;
        memory->layout = {};
        memory->physical_bits = 0;
    }
    memory_in_use = false;
    *out = nullptr;
    return true;
}

/* The existing warm single-camera pool remains the primary allocation.
 * Its old 32-page table is kept idle. Only the combined immutable root
 * is published to the IFE domain during a multi-receiver session. */
bool nz_rear_memory_prepare(NzRearMemory **out,unsigned bits,unsigned paths)
{
    auto &m=rear_storage;
    if (!out || *out || m.count || memory_in_use || paths<2 || paths>NzDmaMaxReceivers ||
        (bits!=36 && bits!=40)) return false;
    const bool ok=nezha_camera_native_memory_prepare(&m.main,bits,4096,3072);
    if (!m.main) return false;
    m.count=paths;
    *out=&m;
    m.main->shared=true;
    if (!ok) return false;
    const size_t pages=2+paths*Frames*8;
    IOReturn rc=m.tables.allocate(pages*Page,bits,true,pages*Page);
    if (rc!=kIOReturnSuccess) return failed(NezhaMemoryTableAllocate,0,rc,pages*Page);
    if (m.tables.spanCount()!=1 || !m.tables.mapping() || m.tables.quarantined() ||
        m.tables.deviceReferences() || m.tables.bytes()!=pages*Page ||
        m.tables.spans()[0].bytes!=pages*Page)
        return failed(NezhaMemoryTableSpans,0,kIOReturnUnsupported,pages*Page);
    size_t count=0;
    for (unsigned i=0;i<paths;i++) {
        auto *path=path_at(&m,i);
        if (i) {
            path->frame_bytes=MaxFrame;
            path->physical_bits=bits;
            path->shared=true;
            if (!prepare_raw(path,false,i)) return false;
        }
        for (auto &f:path->frame) {
            if (!f.spanCount() || f.spanCount()>MaxFrame/Page) return failed(NezhaMemoryRanges,i,kIOReturnBadArgument);
            count+=f.spanCount();
        }
    }
    auto *ranges=IONewData(ArmSmmu4KRange,count);
    if (!ranges) return failed(NezhaMemoryRanges,0,kIOReturnNoMemory,count*sizeof(ArmSmmu4KRange),count);
    size_t n=0;
    for (unsigned i=0;i<paths;i++) {
        const auto *path=path_at(&m,i);
        for (unsigned j=0;j<Frames;j++) {
            const auto &f=path->frame[j];
            uint64_t base=(i*Frames+j+1u)*NzDmaSpacing;
            for (size_t k=0;k<f.spanCount();k++) {
                const auto &part=f.spans()[k];
                if (part.offset>=MaxFrame || part.bytes>MaxFrame-part.offset) {
                    IODeleteData(ranges,ArmSmmu4KRange,count);
                    return failed(NezhaMemoryRanges,i,kIOReturnBadArgument);
                }
                ranges[n++]={base+part.offset,part.physical,part.bytes,ArmSmmu4KRead|ArmSmmu4KWrite,0,2};
            }
        }
    }
    m.config={32,bits,m.tables.spans()[0].physical,paths*Frames*MaxFrame/Page};
    auto status=nz_rear_dma_plan(&m.config,paths,ranges,count,
        static_cast<uint64_t *>(m.tables.mapping()),pages,&m.plan);
    IODeleteData(ranges,ArmSmmu4KRange,count);
    if (status!=ArmSmmu4KSuccess) return failed(NezhaMemoryBuildTables,0,status,pages*Page,count);
    for (unsigned i=0;i<paths;i++) {
        auto &buf=m.buffers[i];
        buf.frame_count=Frames;
        for (unsigned j=0;j<Frames;j++) buf.frames[j]=m.plan.frames[i*Frames+j];
        NezhaCameraRdi1080 layout{};
        if (!nezha_camera_rdi1080_pool_layout(i==2?4080:4096,3072,buf.frames,Frames,&layout)) return false;
        path_at(&m,i)->layout=layout.layout;
    }
    rc=m.tables.publishForDevice(0,m.plan.tables.table_pages*Page,false,false,NativeAdrenoPhaseTable);
    if (rc!=kIOReturnSuccess) return failed(NezhaMemoryTablePublish,0,rc,pages*Page);
    device_barrier();
    m.domain.plan=&m.plan;
    m.ready=true;
    return true;
}

bool nz_rear_memory_hold(NzRearMemory *m)
{
    if (m!=&rear_storage || !m->ready || m->table_held || m->closing || m->active) return false;
    auto rc=m->tables.holdForDevice();
    if (rc!=kIOReturnSuccess) return failed(NezhaMemoryHold,0,rc);
    m->table_held=true;
    for (unsigned i=0;i<m->count;i++) {
        auto *path=path_at(m,i);
        for (unsigned j=0;j<Frames;j++) {
            rc=path->frame[j].holdForDevice();
            if (rc!=kIOReturnSuccess) return failed(NezhaMemoryHold,i*Frames+j+1,rc);
            path->held|=1u<<(j+1);
        }
    }
    for (unsigned i=0;i<m->count;i++) path_at(m,i)->ready=true;
    m->active=true;
    return true;
}
static bool live_pool(const NzRearMemory *m)
{
    return m==&rear_storage && m->active && !m->closing && !m->domain.failed;
}
const ArmSmmu4KConfig *nz_rear_memory_config(const NzRearMemory *m)
{ return live_pool(m)?&m->config:nullptr; }
const NzRearDmaPlan *nz_rear_memory_plan(const NzRearMemory *m)
{ return live_pool(m)?&m->plan:nullptr; }
NzRearDomain *nz_rear_memory_domain(NzRearMemory *m)
{ return live_pool(m)?&m->domain:nullptr; }
const NezhaCameraDmaPlan *nz_rear_memory_buffers(const NzRearMemory *m,unsigned i)
{ return live_pool(m) && i<m->count?&m->buffers[i]:nullptr; }
NezhaCameraNativeMemory *nz_rear_memory_path(NzRearMemory *m,unsigned i)
{ return live_pool(m) && i<m->count?path_at(m,i):nullptr; }
bool nz_rear_memory_relayout(NzRearMemory *m,unsigned i,unsigned width,bool drained)
{
    if (!live_pool(m) || m->count!=2 || i!=1 || !drained || m->domain.owner[i] ||
        (width!=4080 && width!=4096)) return false;
    auto *path=path_at(m,i);
    if (path->cpu || path->held!=AllHeld-1) return false;
    NezhaCameraRdi1080 layout{};
    if (!nezha_camera_rdi1080_pool_layout(width,3072,m->buffers[i].frames,Frames,&layout)) return false;
    /* Always reset sentinels before a pool goes to another optical path.
     * Acquire all outstanding device writes first. Never touch path zero. */
    for (auto &f:path->frame) {
        if (f.acquireDeviceWrites(0,MaxFrame,NativeAdrenoPhaseComplete)!=kIOReturnSuccess) {
            m->closing=true;return false;
        }
        device_barrier();
        memset(f.mapping(),Sentinel,MaxFrame);
        if (f.publishForDevice(0,MaxFrame,true)!=kIOReturnSuccess) {
            m->closing=true;return false;
        }
    }
    device_barrier();
    path->layout=layout.layout;
    return true;
}

bool nz_rear_memory_release(NzRearMemory **out,bool detached)
{
    if (!out || *out!=&rear_storage) return false;
    auto &m=rear_storage;
    if (!m.count || !m.main || (m.table_held && !detached) || m.domain.failed ||
        m.domain.context || m.domain.lock_owner || m.domain.retiring ||
        m.domain.attachment.context_active || m.domain.attachment.needs_hardware_recovery ||
        m.domain.attachment.stream.attempted) return false;
    for (unsigned i=0;i<m.count;i++) if (m.domain.owner[i] || path_at(&m,i)->cpu) return false;
    m.closing=true;
    for (unsigned i=0;i<m.count;i++) path_at(&m,i)->ready=false;
    for (unsigned i=m.count;i>0;i--) {
        auto *path=path_at(&m,i-1);
        for (unsigned j=0;j<Frames;j++) {
            auto &f=path->frame[j];
            unsigned bit=1u<<(j+1);
            if (path->held&bit) {
                auto rc=f.retireAfterQuiescence();
                if (rc!=kIOReturnSuccess) return failed(NezhaMemoryRetire,(i-1)*Frames+j+1,rc);
                path->held&=~bit;
            }
            if (f.quarantined() || f.deviceReferences()) return false;
            if (i>1 && f.backed() && f.release()!=kIOReturnSuccess) return false;
        }
        if (i>1) {path->shared=false;path->layout={};path->frame_bytes=0;path->physical_bits=0;}
    }
    if (m.table_held) {
        if (m.tables.retireAfterQuiescence()!=kIOReturnSuccess) return false;
        m.table_held=false;
    }
    if (m.tables.quarantined() || m.tables.deviceReferences()) return false;
    if (m.tables.backed() && m.tables.release()!=kIOReturnSuccess) return false;
    m.main->shared=false;
    if (!nezha_camera_native_memory_release(&m.main,true)) {m.main->shared=true;return false;}
    m.domain={};m.config={};m.plan={};
    for (auto &buf:m.buffers) buf={};
    m.count=0;m.active=m.ready=m.closing=false;
    *out=nullptr;
    return true;
}
