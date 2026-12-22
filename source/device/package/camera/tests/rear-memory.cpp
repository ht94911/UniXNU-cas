/* SPDX-License-Identifier: MIT
 * Exercise the production memory adapter with synthetic owned spans.
 * Device memory holds are real adapter calls, not hardware DMA. */
#include "NezhaCameraNativeMemory.cpp"
#include <cassert>
#include <cstdlib>
#include <cstdio>

static unsigned calls,fail,retire_fail,releases,holds;
static uint64_t next_phys;
static bool refused() {return fail==++calls;}
IOReturn NativeAdrenoMemory::makeWriteCombined()
{
    assert(!device_references_ && !write_combined_ && prepared_ && bytes_==MaxFrame);
    if (refused()) return kIOReturnUnsupported;
    write_combined_=true;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::allocate(size_t bytes,unsigned bits,bool contiguous,size_t budget,size_t)
{
    assert(!mapping_ && !backed() && bits==40 && bytes<=budget);
    if (refused()) return kIOReturnNoMemory;
    mapping_=std::aligned_alloc(Page,bytes);
    assert(mapping_);
    if (contiguous) {
        assert(bytes==Page*32 || bytes==Page*50 || bytes==Page*74);
        spans_=new NativeAdrenoPhysicalSpan[1]{{0,next_phys,bytes}};
        span_count_=1;
    } else {
        assert(bytes==MaxFrame);
        spans_=new NativeAdrenoPhysicalSpan[2]{{0,next_phys,bytes/2},{bytes/2,next_phys+NzDmaSpacing,bytes/2}};
        span_count_=2;
    }
    next_phys+=2*NzDmaSpacing;
    bytes_=bytes;prepared_=borrowed_=true;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::publishForDevice(size_t start,size_t bytes,bool writes,bool,unsigned)
{
    assert(prepared_ && start+bytes<=bytes_ && start%Page==0 && bytes%Page==0);
    assert(writes==write_combined_);
    if (refused()) return kIOReturnNotReady;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::acquireDeviceWrites(size_t start,size_t bytes,unsigned)
{
    assert(prepared_ && !start && bytes==MaxFrame && device_references_==1 && write_combined_);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::holdForDevice()
{
    assert(prepared_ && !device_references_);
    if (refused()) return kIOReturnNotReady;
    ++device_references_;++holds;return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::retireAfterQuiescence()
{
    assert(device_references_==1 && holds);
    if (retire_fail && !--retire_fail) return kIOReturnNotReady;
    --device_references_;--holds;return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::release()
{
    assert(prepared_ && !device_references_);
    std::free(mapping_);delete[] spans_;
    mapping_=nullptr;spans_=nullptr;bytes_=span_count_=0;
    prepared_=borrowed_=write_combined_=false;
    ++releases;return kIOReturnSuccess;
}
static void discard_idle()
{
    assert(!memory_in_use && !holds);
    if (memory_storage.pool_ready) {
        for(auto &frame:memory_storage.frame) assert(!frame.release());
        assert(!memory_storage.tables.release());
        memory_storage.pool_ready=false;
    }
}
static unsigned exercise(unsigned paths,unsigned fail_at,unsigned retire_at)
{
    calls=0;fail=fail_at;next_phys=0x80000000;
    NzRearMemory *m=nullptr;
    bool ok=nz_rear_memory_prepare(&m,40,paths) && nz_rear_memory_hold(m);
    unsigned limit=calls;
    assert(m);
    if (!ok) {
        assert(fail && calls==fail && !nz_rear_memory_plan(m));
        assert(nz_rear_memory_release(&m,true) && !m && !holds);
        discard_idle();
        return limit;
    }
    assert(!fail && holds==1+paths*Frames);
    auto *d=nz_rear_memory_domain(m);
    assert(d && d->plan==nz_rear_memory_plan(m));
    assert(d->plan->tables.table_pages==2+24*paths);
    assert(!nz_rear_memory_path(m,paths) && !nz_rear_memory_buffers(m,paths));
    NezhaCameraNativeMemory *primary=nz_rear_memory_path(m,0);
    assert(primary && !nezha_camera_native_memory_plan(primary) && !nezha_camera_native_memory_config(primary));
    assert(!nezha_camera_native_memory_release(&primary,true));
    assert(!nz_rear_memory_release(&m,false));
    auto *a=nz_rear_memory_path(m,1);
    const void *raw=nezha_camera_native_memory_acquire(primary,1);
    assert(raw && !nezha_camera_native_memory_acquire(primary,1));
    auto *b=nezha_camera_native_memory_acquire(a,1);
    assert(b && b!=raw && !nz_rear_memory_relayout(m,1,4080,true));
    assert(!nz_rear_memory_release(&m,true));
    assert(nezha_camera_native_memory_publish(a,1));
    NezhaCameraMainCapture receiver{};
    d->owner[1]=&receiver;
    assert(!nz_rear_memory_relayout(m,1,4080,true));
    d->owner[1]=nullptr;
    assert(!nz_rear_memory_relayout(m,1,4080,false));
    assert(nz_rear_memory_relayout(m,1,4080,true)==(paths==2));
    assert(a->layout.stride==(paths==2?5104:5120));
    if (paths==3) assert(nz_rear_memory_path(m,2)->layout.stride==5104);
    assert(nezha_camera_native_memory_publish(primary,1));
    d->owner[0]=&receiver;
    assert(!nz_rear_memory_release(&m,true));
    d->owner[0]=nullptr;d->attachment.context_active=true;
    assert(!nz_rear_memory_release(&m,true));d->attachment.context_active=false;
    retire_fail=retire_at;
    if (retire_at) {
        assert(!nz_rear_memory_release(&m,true) && m && !nz_rear_memory_path(m,0));
        assert(!nezha_camera_native_memory_acquire(primary,1));
    }
    assert(nz_rear_memory_release(&m,true) && !m && !holds && !memory_in_use);
    assert(memory_storage.pool_ready && !memory_storage.shared);
    unsigned saved=calls;
    NezhaCameraNativeMemory *m_single=nullptr;
    assert(nezha_camera_native_memory_prepare(&m_single,40,4096,3072));
    assert(calls==saved+4 && memory_failure.reused && nezha_camera_native_memory_hold(m_single));
    assert(nezha_camera_native_memory_release(&m_single,true));
    discard_idle();
    return limit;
}
int main()
{
    for(unsigned n=2;n<=3;n++) {
        unsigned limit=exercise(n,0,0);
        for(unsigned i=1;i<=limit;i++) exercise(n,i,0);
        for(unsigned i=1;i<=1+Frames*n;i++) exercise(n,0,i);
        printf("PASS %u rear pools, %u allocation/publication/hold faults, %u retire faults, independent CPU claims and return to single pool\n",
            n,limit,1+Frames*n);
    }
}
