/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoKopt.h"
#include <kern/cpu_data.h>
#include <vm/vm_map.h>
#include <mach/vm_param.h>
#include <kern/clock.h>
#include <vm/memory_types.h>
#include <kern/thread_call.h>
#include <machine/machine_routines.h>
extern "C" int get_preemption_level(void);
extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" uint64_t gPhysBase,gPhysSize;   /* the physical range phystokv covers (the kernel's own DRAM); anything else panics in phystokv */
extern "C" void pmap_set_cache_attributes(ppnum_t pn,unsigned int cacheattr);
extern "C" unsigned int pmap_cache_attributes(ppnum_t pn);
extern "C" boolean_t pmap_valid_address(uint64_t physical);
bool NativeAdrenoPagesUncached(const NativeAdrenoPhysicalSpan *spans,size_t count)
{
    if(!spans || !count)return false;
    for(size_t i=0;i<count;++i)
        for(uint64_t offset=0;offset<spans[i].bytes;offset+=4096) {
            const uint64_t page=spans[i].physical+offset;
            /* Outside the kernel's DRAM (for example, the firmware framebuffer), device memory is uncached. */
            if(!pmap_valid_address(page))continue;
            if(!(pmap_cache_attributes((ppnum_t)(page>>12))&VM_MEM_NOT_CACHEABLE))return false;
        }
    return true;
}
/* Time and bytes of every CPU cache maintenance pass (the board page shows them per submission), and the pages user BOs made
 * write-combined: [0] ticks, [1] bytes, [2] longest pass in ticks, [3] passes, [4] write-combined pages now. */
extern "C" {volatile uint64_t native_adreno_cache_stats[5];}
/* Time spent checking and re-asserting write-combined page attributes (NativeAdrenoReassertWriteCombined), for the board page. */
extern "C" {volatile uint64_t native_adreno_reassert_ticks;}
static void noteMaintenance(uint64_t began,size_t bytes)
{
    const uint64_t ticks=mach_absolute_time()-began;
    __atomic_fetch_add(&native_adreno_cache_stats[0],ticks,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_cache_stats[1],bytes,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_cache_stats[3],1,__ATOMIC_RELAXED);
    uint64_t longest=__atomic_load_n(&native_adreno_cache_stats[2],__ATOMIC_RELAXED);
    while(ticks>longest && !__atomic_compare_exchange_n(&native_adreno_cache_stats[2],&longest,ticks,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
}

IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{
    if(!out)return kIOReturnBadArgument;
    *out={};
    disable_preemption();
    __asm__ volatile("mrs %0, tcr_el1" : "=r"(out->tcr));
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(out->ttbr0));
    __asm__ volatile("mrs %0, ttbr1_el1" : "=r"(out->ttbr1));
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(out->sctlr));
    out->kernel_page_bytes=page_size;
    out->kernel_map_page_bytes=vm_map_page_size(kernel_map);
    enable_preemption();
    bool native=PAGE_SIZE==4096 && out->kernel_page_bytes==4096 && out->kernel_map_page_bytes==4096 &&
        ((out->tcr>>14)&3)==0 && ((out->tcr>>30)&3)==2 &&
        (out->sctlr&1) && (out->ttbr1&UINT64_C(0x0000fffffffff000));
    return native?kIOReturnSuccess:kIOReturnUnsupported;
}
namespace {
/* NativeAdrenoMaintainRuns on this CPU. */
struct CpuRuns {
    NativeAdrenoCacheOperation op;
    void pin() {disable_preemption();}
    void unpin() {enable_preemption();}
    size_t lineBytes() {uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));return (size_t)4<<((ctr>>16)&15);}
    void barrier() {__asm__ volatile("dsb sy":::"memory");}
    void maintain(uintptr_t address) {
        if(op==NativeAdrenoClean)__asm__ volatile("dc cvac, %0"::"r"(address):"memory");
        else if(op==NativeAdrenoCleanInvalidate)__asm__ volatile("dc civac, %0"::"r"(address):"memory");
        else __asm__ volatile("dc ivac, %0"::"r"(address):"memory");
    }
};
}
static IOReturn maintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    /* Whole owned pages avoid IVAC corruption of a neighbour's dirty line.
     * No Apple coherent-I/O shortcut is used for these noncoherent DMA paths.
     * Pin this CPU while reading its CTR and issuing the cache operations: a run of 64 pages at a time (a 1024 MiB pool was one run, and
     * so was every surface-sized BO outside the pool: no thread of that core ran until it ended), or with pagani-gpu-kopt bit 3 off
     * the whole range. */
    if(!mapping || !bytes || (((uintptr_t)mapping|bytes)&4095) ||
        bytes>UINTPTR_MAX-(uintptr_t)mapping || op>NativeAdrenoInvalidate || op<NativeAdrenoClean)
        return kIOReturnBadArgument;
    CpuRuns runs{op};
    return NativeAdrenoMaintainRuns((uintptr_t)mapping,bytes,NativeAdrenoKoptOn(NativeAdrenoKoptRuns)?size_t(NativeAdrenoMaintainRunBytes):bytes,runs);
}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    const uint64_t began=mach_absolute_time();
    const IOReturn status=maintainOwnedPages(mapping,bytes,op);
    if(!status)noteMaintenance(began,bytes);
    return status;
}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || physical>UINT64_MAX-bytes || op>NativeAdrenoInvalidate || op<NativeAdrenoClean)
        return kIOReturnBadArgument;
    const uint64_t began=mach_absolute_time();
    /* One barrier pair per run of up to 64 pages instead of per page (an imported 3048x2032 surface is 5952 pages): preemption stays off
     * for a bounded run, and the closing DSB on the issuing core completes every operation of that run. */
    for(size_t offset=0;offset<bytes;) {
        disable_preemption();
        uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
        const size_t line=(size_t)4<<((ctr>>16)&15);
        if(line>4096) {enable_preemption();return kIOReturnUnsupported;}
        __asm__ volatile("dsb sy":::"memory");
        for(unsigned run=0;run<64 && offset<bytes;++run,offset+=4096) {
            /* A page outside the kernel's DRAM is device memory (the firmware framebuffer the display hand-off imports): the CPU maps it
             * uncached (kIOMapInhibitCache), no cache line of it exists to maintain, and phystokv would panic on it (int-080: illegal PA
             * 0xb8000000). */
            const uint64_t page=physical+offset;
            if(page<gPhysBase || page-gPhysBase>=gPhysSize)continue;
            const vm_offset_t alias=phystokv(page);
            if(!alias) {__asm__ volatile("dsb sy":::"memory");enable_preemption();return kIOReturnUnsupported;}
            for(uintptr_t address=alias,end=alias+4096;address<end;address+=line) {
                if(op==NativeAdrenoClean)__asm__ volatile("dc cvac, %0"::"r"(address):"memory");
                else if(op==NativeAdrenoCleanInvalidate)__asm__ volatile("dc civac, %0"::"r"(address):"memory");
                else __asm__ volatile("dc ivac, %0"::"r"(address):"memory");
            }
        }
        __asm__ volatile("dsb sy":::"memory");
        enable_preemption();
    }
    noteMaintenance(began,bytes);
    return kIOReturnSuccess;
}
namespace {
struct NativeAdrenoCacheRange {
    uintptr_t address;
    size_t bytes;
};
template<NativeAdrenoCacheOperation Op>
static void maintainRangeLines(const NativeAdrenoCacheRange *ranges,unsigned count,size_t line)
{
    for(unsigned i=0;i<count;++i) {
        const uintptr_t end=ranges[i].address+ranges[i].bytes;
        for(uintptr_t address=ranges[i].address;address<end;address+=line) {
            if constexpr(Op==NativeAdrenoClean)__asm__ volatile("dc cvac, %0"::"r"(address):"memory");
            else if constexpr(Op==NativeAdrenoCleanInvalidate)__asm__ volatile("dc civac, %0"::"r"(address):"memory");
            else __asm__ volatile("dc ivac, %0"::"r"(address):"memory");
        }
    }
}
static IOReturn maintainPhysicalBatch(const NativeAdrenoCacheRange *ranges,unsigned count,NativeAdrenoCacheOperation op)
{
    if(!count)return kIOReturnSuccess;
    disable_preemption();
    uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
    const size_t line=(size_t)4<<((ctr>>16)&15);
    if(line>4096) {enable_preemption();return kIOReturnUnsupported;}
    __asm__ volatile("dsb sy":::"memory");
    if(op==NativeAdrenoClean)maintainRangeLines<NativeAdrenoClean>(ranges,count,line);
    else if(op==NativeAdrenoCleanInvalidate)maintainRangeLines<NativeAdrenoCleanInvalidate>(ranges,count,line);
    else maintainRangeLines<NativeAdrenoInvalidate>(ranges,count,line);
    __asm__ volatile("dsb sy":::"memory");
    enable_preemption();
    return kIOReturnSuccess;
}
IOReturn walkPhysicalSpans(const NativeAdrenoPhysicalSpan *spans,size_t count,size_t offset,size_t bytes,NativeAdrenoCacheOperation op)
{
    const size_t end=offset+bytes;
    size_t cur=offset;
    NativeAdrenoCacheRange ranges[64];
    unsigned used=0;
    size_t batch_bytes=0;
    bool did_batch=false;
    constexpr size_t kMaxBatchBytes=64u*4096u;
    for(size_t i=0;i<count && cur<end;++i) {
        const NativeAdrenoPhysicalSpan &span=spans[i];
        if(!span.physical || !span.bytes || ((span.offset|span.physical|span.bytes)&4095) ||
            span.physical>UINT64_MAX-span.bytes || span.offset>cur)return kIOReturnBadArgument;
        uint64_t within=cur-span.offset;
        if(within>=span.bytes)continue;
        while(within<span.bytes && cur<end) {
            const uint64_t page=span.physical+within;
            if(page>=gPhysBase && page-gPhysBase<gPhysSize) {
                const uintptr_t alias=phystokv(page);
                if(!alias || alias>UINTPTR_MAX-4096u)return kIOReturnUnsupported;
                if(used>0 && ranges[used-1].address+ranges[used-1].bytes==alias) {
                    ranges[used-1].bytes+=4096u;
                } else {
                    ranges[used++]={alias,4096u};
                }
                batch_bytes+=4096u;
                if(used==64u || batch_bytes>=kMaxBatchBytes) {
                    const IOReturn status=maintainPhysicalBatch(ranges,used,op);
                    if(status)return status;
                    did_batch=true;
                    used=0;batch_bytes=0;
                }
            }
            within+=4096u;
            cur+=4096u;
        }
    }
    if(cur!=end)return kIOReturnBadArgument;
    if(used)return maintainPhysicalBatch(ranges,used,op);
    if(!did_batch)__asm__ volatile("dsb sy":::"memory");
    return kIOReturnSuccess;
}
struct ReadCleanJob {
    const NativeAdrenoPhysicalSpan *spans;
    size_t count,offset,bytes;
    IOReturn status;
};
thread_call_t gReadCleanWorker=nullptr;
bool gReadCleanWorkerBusy=false;
void runReadCleanTail(thread_call_param_t,thread_call_param_t context)
{
    auto &job=*static_cast<ReadCleanJob *>(context);
    job.status=walkPhysicalSpans(job.spans,job.count,job.offset,job.bytes,NativeAdrenoClean);
}
thread_call_t ensureReadCleanWorker()
{
    thread_call_t worker=__atomic_load_n(&gReadCleanWorker,__ATOMIC_ACQUIRE);
    if(worker)return worker;
    worker=thread_call_allocate_with_priority(runReadCleanTail,nullptr,THREAD_CALL_PRIORITY_USER);
    if(!worker)return nullptr;
    thread_call_t empty=nullptr;
    if(!__atomic_compare_exchange_n(&gReadCleanWorker,&empty,worker,false,__ATOMIC_RELEASE,__ATOMIC_ACQUIRE)) {
        thread_call_free(worker);
        return empty;
    }
    return worker;
}
}
IOReturn NativeAdrenoMaintainPhysicalSpans(const NativeAdrenoPhysicalSpan *spans,size_t count,size_t offset,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!spans || !count || !bytes || ((offset|bytes)&4095) || offset>SIZE_MAX-bytes || op>NativeAdrenoInvalidate || op<NativeAdrenoClean)
        return kIOReturnBadArgument;
    const uint64_t began=mach_absolute_time();
    IOReturn status=kIOReturnSuccess;
    bool idle=false;
    if(op==NativeAdrenoClean && bytes>=512u*1024u && ml_get_interrupts_enabled() &&
        !ml_at_interrupt_context() && !get_preemption_level() &&
        __atomic_compare_exchange_n(&gReadCleanWorkerBusy,&idle,true,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
        thread_call_t worker=ensureReadCleanWorker();
        if(worker) {
            const size_t head=(bytes/2u)&~size_t(4095u);
            ReadCleanJob tail{spans,count,offset+head,bytes-head,kIOReturnNotReady};
            __asm__ volatile("dsb sy":::"memory");
            thread_call_enter1(worker,&tail);
            status=walkPhysicalSpans(spans,count,offset,head,op);
            if(thread_call_cancel_wait(worker)) {if(!status)runReadCleanTail(nullptr,&tail); else tail.status=status;}
            __atomic_store_n(&gReadCleanWorkerBusy,false,__ATOMIC_RELEASE);
            if(!status)status=tail.status;
        } else {
            __atomic_store_n(&gReadCleanWorkerBusy,false,__ATOMIC_RELEASE);
            status=walkPhysicalSpans(spans,count,offset,bytes,op);
        }
    } else {
        status=walkPhysicalSpans(spans,count,offset,bytes,op);
    }
    if(status)return status;
    noteMaintenance(began,bytes);
    return kIOReturnSuccess;
}
/* A user BO's pages become Normal non-cacheable (write-combined) for every CPU mapping the pmap tracks: the kernel's own mapping and each
 * client view. The views did not get the cache mode their mapping asked for (int-070: Turnip's write-combine view left IB words in a CPU
 * cache line), but they do take the page's own attribute. That is the Linux msm model for its WC BOs: CPU writes reach DRAM, the GPU's
 * non-cacheable reads see them and CPU reads see GPU writes without per-submission maintenance. The physical aperture keeps its cacheable
 * block mapping on this kernel (no __ARM_PTE_PHYSMAP__); nothing writes through it, and the caller cleans and invalidates the pages first.
 * Before the pages go back to the VM they get the default attribute again. */
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool write_combined)
{
    if(!spans || !count)return kIOReturnBadArgument;
    uint64_t pages=0;
    for(size_t i=0;i<count;++i) {
        const NativeAdrenoPhysicalSpan &span=spans[i];
        if(!span.bytes || ((span.physical|span.bytes)&4095) || span.physical>UINT64_MAX-span.bytes ||
            span.physical<gPhysBase || span.physical+span.bytes-gPhysBase>gPhysSize)return kIOReturnBadArgument;
        pages+=span.bytes/4096;
    }
    for(size_t i=0;i<count;++i)
        for(uint64_t offset=0;offset<spans[i].bytes;offset+=4096)
            pmap_set_cache_attributes((ppnum_t)((spans[i].physical+offset)>>12),write_combined?VM_WIMG_WCOMB:VM_WIMG_USE_DEFAULT);
    if(write_combined)__atomic_fetch_add(&native_adreno_cache_stats[4],pages,__ATOMIC_RELAXED);
    else __atomic_fetch_sub(&native_adreno_cache_stats[4],pages,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{
    if(!spans || !count || !reset)return kIOReturnBadArgument;
    const uint64_t began=mach_absolute_time();
    for(size_t i=0;i<count;++i) {
        const NativeAdrenoPhysicalSpan &span=spans[i];
        if(!span.bytes || ((span.physical|span.bytes)&4095) || span.physical>UINT64_MAX-span.bytes ||
            span.physical<gPhysBase || span.physical+span.bytes-gPhysBase>gPhysSize)return kIOReturnBadArgument;
        for(uint64_t offset=0;offset<span.bytes;offset+=4096) {
            const ppnum_t pn=(ppnum_t)((span.physical+offset)>>12);
            /* From the default attribute the pmap also cleans and invalidates the page (pmap_sync_wimg), so lines a cacheable view
             * dirtied reach DRAM before the GPU reads it. */
            if((pmap_cache_attributes(pn)&VM_WIMG_MASK)!=VM_WIMG_WCOMB) {pmap_set_cache_attributes(pn,VM_WIMG_WCOMB);++*reset;}
        }
    }
    __atomic_fetch_add(&native_adreno_reassert_ticks,mach_absolute_time()-began,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
}
