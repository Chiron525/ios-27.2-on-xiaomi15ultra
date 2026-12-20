/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoMeter.h"
/* Where a call that never returns is stuck: the free/unmap/release path stores a stage number here, the board page shows it. */
extern "C" {volatile uint32_t native_adreno_trace_stage;}
/* pagani-gpu-kopt and the call meter's figures (NativeAdrenoKopt.h, NativeAdrenoMeter.h): here because every file that reads or writes
 * them links this one. */
extern "C" {
volatile uint32_t native_adreno_kopt=NativeAdrenoKoptAll;
volatile uint32_t native_adreno_meter_calls[Adreno830CallKinds],native_adreno_meter_waits[Adreno830WaitKinds];
volatile uint32_t native_adreno_meter_zero[2],native_adreno_meter_contig[3],native_adreno_meter_fence;
}
void NativeAdrenoMemory::setKopt(uint32_t bits) {native_adreno_kopt=bits;}
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <string.h>
extern "C" void kprintf(const char *fmt, ...);
extern "C" uint32_t xuanyuan_verify_and_disconnect_phys(uint64_t phys_addr,size_t bytes,bool user_only);
extern "C" uint64_t gPhysBase,gPhysSize;

static bool outputWidth(unsigned bits)
{return bits==32 || bits==36 || bits==40 || bits==42 || bits==44 || bits==48;}
/* Where the last import stopped (10..19, 19 = done), and for a refused page the physical address and offset: the board log shows them. */
enum : IOReturn {kNativeAdrenoProtectionFailure=2};   /* KERN_PROTECTION_FAILURE, as prepare() reports a range that cannot be wired for writing */
extern "C" {volatile uint32_t native_adreno_pool_mib=0,native_adreno_pool_status=0;volatile uint32_t native_adreno_pool_slabs=0;volatile uint32_t native_adreno_import_stage;volatile uint64_t native_adreno_import_fail_pa,native_adreno_import_fail_offset;}
/* The pool uses one free extent table over its contiguous slabs. */
extern "C" {volatile uint32_t native_adreno_pool_stats[8];}
/* The pool's write-combine (writeCombinePool): bit 31 once tried, the low bits its status. */
extern "C" {volatile uint32_t native_adreno_pool_wc;}   /* [0] pool MiB, [1] BOs from the pool, [2] fell back, [3] MiB in use, [4] peak MiB, [5] scattered BOs, [6] their spans, [7] import spans */
/* The pool's shape: [0] free extents now, [1] their peak, [2] pooled BOs alive, [3] allocations sent past the pool because
 * pooled BOs were at the live limit, [4] releases whose extent found no room, [5] the MiB they lost. */
extern "C" {volatile uint32_t native_adreno_pool_shape[6];}
namespace {
/* Each slab with L live BOs leaves at most L + 1 free extents. Reserve enough table slots for every release. */
enum : unsigned {PoolMaxSlabs=16,PoolExtentCapacity=32768};
struct PoolExtent {uint32_t page,pages,slab;};
struct PoolSlab {
    IOBufferMemoryDescriptor *descriptor;
    unsigned char *virt;
    uint64_t physical;
    size_t bytes;
    bool write_combined;
};
struct Pool {
    PoolSlab slabs[PoolMaxSlabs];
    PoolExtent free[PoolExtentCapacity];
    unsigned slab_count=0,count=0,live=0;
    size_t bytes=0,used=0,peak=0;
    bool write_combined=false;
} pool;
void poolShape()
{
    native_adreno_pool_shape[0]=pool.count;
    if(pool.count>native_adreno_pool_shape[1])native_adreno_pool_shape[1]=pool.count;
    native_adreno_pool_shape[2]=pool.live;
}
void poolRemove(unsigned at)
{
    memmove(&pool.free[at],&pool.free[at+1],(pool.count-at-1)*sizeof(PoolExtent));
    --pool.count;
}
bool poolTake(size_t bytes,uint64_t limit,uint8_t *slab,size_t *offset)
{
    if(pool.live>=PoolExtentCapacity-pool.slab_count) {
        native_adreno_pool_shape[3]=native_adreno_pool_shape[3]+1;
        return false;
    }
    const uint32_t pages=uint32_t(bytes>>12);
    int best=-1;
    for(unsigned i=0;i<pool.count;++i) {
        const PoolExtent &extent=pool.free[i];
        if(extent.pages<pages || (best>=0 && extent.pages>=pool.free[best].pages))continue;
        const uint64_t physical=pool.slabs[extent.slab].physical+(uint64_t(extent.page)<<12);
        if(physical>=limit || bytes>limit-physical)continue;
        best=int(i);
        if(extent.pages==pages)break;
    }
    if(best<0)return false;
    PoolExtent &extent=pool.free[best];
    *slab=uint8_t(extent.slab);
    *offset=size_t(extent.page)<<12;
    extent.page+=pages;extent.pages-=pages;
    if(!extent.pages)poolRemove(unsigned(best));
    ++pool.live;
    pool.used+=bytes;
    if(pool.used>pool.peak)pool.peak=pool.used;
    native_adreno_pool_stats[3]=uint32_t(pool.used>>20);
    native_adreno_pool_stats[4]=uint32_t(pool.peak>>20);
    poolShape();
    return true;
}
void poolGive(uint8_t slab,size_t offset,size_t bytes)
{
    const uint32_t page=uint32_t(offset>>12),pages=uint32_t(bytes>>12);
    unsigned low=0,high=pool.count;
    while(low<high) {
        const unsigned mid=low+(high-low)/2;
        const PoolExtent &extent=pool.free[mid];
        if(extent.slab<slab || (extent.slab==slab && extent.page<page))low=mid+1;
        else high=mid;
    }
    const unsigned at=low;
    const bool left=at && pool.free[at-1].slab==slab && pool.free[at-1].page+pool.free[at-1].pages==page;
    const bool right=at<pool.count && pool.free[at].slab==slab && page+pages==pool.free[at].page;
    if(left && right) {pool.free[at-1].pages+=pages+pool.free[at].pages;poolRemove(at);}
    else if(left)pool.free[at-1].pages+=pages;
    else if(right) {pool.free[at].page=page;pool.free[at].pages+=pages;}
    else if(pool.count<PoolExtentCapacity) {
        memmove(&pool.free[at+1],&pool.free[at],(pool.count-at)*sizeof(PoolExtent));
        pool.free[at]={page,pages,slab};++pool.count;
    } else {
        native_adreno_pool_shape[4]=native_adreno_pool_shape[4]+1;
        native_adreno_pool_shape[5]=native_adreno_pool_shape[5]+uint32_t((bytes+(1u<<20)-1)>>20);
    }
    if(pool.live)--pool.live;
    pool.used-=bytes;
    native_adreno_pool_stats[3]=uint32_t(pool.used>>20);
    poolShape();
}
}
size_t NativeAdrenoMemory::poolBytes() {return pool.bytes;}
size_t NativeAdrenoMemory::poolFreeBytes() {return pool.slab_count && pool.bytes>pool.used?pool.bytes-pool.used:0;}
uint64_t NativeAdrenoMemory::poolPhysical() {return pool.slab_count?pool.slabs[0].physical:0;}
bool NativeAdrenoMemory::overlapsPool(uint64_t physical,size_t bytes)
{
    if(!bytes)return false;
    for(unsigned i=0;i<pool.slab_count;++i) {
        const PoolSlab &slab=pool.slabs[i];
        /* Compare distances so the query's end can extend past UINT64_MAX. */
        if(physical<slab.physical?slab.physical-physical<bytes:physical-slab.physical<slab.bytes)return true;
    }
    return false;
}
/* Imports alive (importTask and importDevice objects not yet released), for the MEM row. */
static uint32_t liveImports;
void NativeAdrenoMemory::usage(uint32_t *pool_mib,uint32_t *used_mib,uint32_t *imports)
{
    if(pool_mib)*pool_mib=uint32_t(pool.bytes>>20);
    if(used_mib)*used_mib=uint32_t(pool.used>>20);
    if(imports)*imports=__atomic_load_n(&liveImports,__ATOMIC_RELAXED);
}
/* int-152: a user BO's pages changed attribute one pmap_set_cache_attributes call at a time (each walks the page's mappings, flushes the
 * TLB and cleans the page), on allocation and again on release, under the connection lock: 3 ms a BO on average and 90-130 ms for a
 * surface-sized one, while every other GPU call of every client waited. Each slab's pages belong to pooled BOs,
 * so they take the attribute once here and keep it while the pool lives. */
IOReturn NativeAdrenoMemory::writeCombinePool()
{
    if(!pool.slab_count)return kIOReturnNotReady;
    if(pool.write_combined)return kIOReturnSuccess;
    IOReturn first_error=kIOReturnSuccess;
    for(unsigned i=0;i<pool.slab_count;++i) {
        PoolSlab &slab=pool.slabs[i];
        if(slab.write_combined)continue;
        IOReturn status=NativeAdrenoMaintainOwnedPages(slab.virt,slab.bytes,NativeAdrenoCleanInvalidate);
        if(status==kIOReturnSuccess) {
            const NativeAdrenoPhysicalSpan span={0,slab.physical,slab.bytes};
            status=NativeAdrenoSetPagesCacheMode(&span,1,true);
        }
        if(status==kIOReturnSuccess)slab.write_combined=true;
        else if(first_error==kIOReturnSuccess)first_error=status;
    }
    if(first_error==kIOReturnSuccess)pool.write_combined=true;
    native_adreno_pool_wc=uint32_t(first_error)|1u<<31;
    return first_error;
}
static IOReturn reserveSlab(unsigned bits,size_t bytes)
{
    if(pool.slab_count==PoolMaxSlabs)return kIOReturnNoResources;
    if(!bytes || (bytes&4095) || (bytes>>12)>UINT32_MAX || !outputWidth(bits))return kIOReturnBadArgument;
    NativeAdrenoCpuState cpu{};
    IOReturn status=NativeAdrenoQueryCpu4K(&cpu);
    if(status!=kIOReturnSuccess)return status;
    const uint64_t limit=UINT64_C(1)<<bits;
    IOBufferMemoryDescriptor *descriptor=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryMapperNone)|kIOMemoryPhysicallyContiguous,
        bytes,(limit-1)&~UINT64_C(4095));
    if(!descriptor)return kIOReturnNoMemory;
    status=descriptor->prepare();
    if(status!=kIOReturnSuccess) {descriptor->release();return status;}
    IOByteCount length=0,tail=0;
    const addr64_t first=descriptor->getPhysicalSegment(0,&length,kIOMemoryMapperNone);
    const addr64_t last=descriptor->getPhysicalSegment(bytes-4096,&tail,kIOMemoryMapperNone);
    unsigned char *virt=static_cast<unsigned char *>(descriptor->getBytesNoCopy());
    if(!first || (first&4095) || first>=limit || bytes>limit-first || length<4096 || tail<4096 ||
        last!=first+(bytes-4096) || !virt || ((uintptr_t)virt&4095) || bytes>UINTPTR_MAX-(uintptr_t)virt ||
        descriptor->getLength()!=bytes) {
        (void)descriptor->complete();descriptor->release();return kIOReturnUnsupported;
    }
    const unsigned slab=pool.slab_count++;
    pool.slabs[slab]={descriptor,virt,first,bytes,false};
    pool.free[pool.count++]={0,uint32_t(bytes>>12),slab};
    pool.bytes+=bytes;
    poolShape();
    native_adreno_pool_stats[0]=uint32_t(pool.bytes>>20);
    native_adreno_pool_slabs=pool.slab_count;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::reservePool(unsigned bits,size_t bytes)
{
    if(pool.slab_count)return kIOReturnBusy;
    return reserveSlab(bits,bytes);
}
IOReturn NativeAdrenoMemory::reservePoolBestEffort(unsigned bits,uint32_t mib,uint32_t min_mib,bool write_combined,
    uint32_t *reserved_mib)
{
    if(!reserved_mib)return kIOReturnBadArgument;
    *reserved_mib=0;
    if(!outputWidth(bits))return kIOReturnBadArgument;
    if(!pool.slab_count) {
        if(!min_mib)min_mib=16;
        const auto trySlab=[bits](uint32_t size) {
            const IOReturn status=reserveSlab(bits,size_t(size)<<20);
            native_adreno_pool_status=uint32_t(status);
            return status==kIOReturnSuccess;
        };
        if(!trySlab(mib)) {
            static constexpr uint32_t steps[]={1024,512,384,256,192,128,64};
            uint32_t remaining=mib;
            while(remaining>=min_mib && pool.slab_count<PoolMaxSlabs) {
                /* The remainder is the largest candidate. The first round already tried it. */
                if(remaining!=mib && trySlab(remaining))break;
                uint32_t reserved=0;
                for(uint32_t size:steps) {
                    if(size>=remaining || size<min_mib)continue;
                    if(trySlab(size)) {reserved=size;break;}
                }
                if(!reserved)break;
                remaining-=reserved;
            }
        }
    }
    if(!pool.slab_count)return kIOReturnSuccess;
    *reserved_mib=uint32_t(pool.bytes>>20);
    native_adreno_pool_stats[0]=*reserved_mib;
    if(write_combined && !pool.write_combined)(void)writeCombinePool();
    return kIOReturnSuccess;
}
/* The caller holds the Memory lock for pool extents and figures. */
IOReturn NativeAdrenoMemory::takePooled(size_t bytes,uint64_t limit)
{
    if(!pool.slab_count || bytes>pool.bytes)return kIOReturnNoResources;
    uint8_t slab=0;
    size_t offset=0;
    if(!poolTake(bytes,limit,&slab,&offset)) {
        native_adreno_pool_stats[2]=native_adreno_pool_stats[2]+1;
        return kIOReturnNoResources;
    }
    spans_=IONewData(NativeAdrenoPhysicalSpan,1);
    if(!spans_) {poolGive(slab,offset,bytes);return kIOReturnNoMemory;}
    span_capacity_=1;span_count_=1;spans_[0]={0,pool.slabs[slab].physical+offset,bytes};
    mapping_=pool.slabs[slab].virt+offset;bytes_=bytes;pooled_=true;
    pool_offset_=offset;pool_slab_=slab;prepared_=true;unzeroed_=true;
    native_adreno_pool_stats[1]=native_adreno_pool_stats[1]+1;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::finishPooled(bool coherent)
{
    if(!unzeroed_)return kIOReturnSuccess;
    bzero(mapping_,bytes_);
    /* Through a write-combined pool's own mapping the zeros go to DRAM; the barrier completes them. */
    if(pool.slabs[pool_slab_].write_combined)__asm__ volatile("dsb sy":::"memory");
    else if(coherent)__asm__ volatile("dsb ishst":::"memory");
    else {
        const IOReturn status=NativeAdrenoMaintainOwnedPages(mapping_,bytes_,NativeAdrenoClean);
        if(status)return status;
    }
    unzeroed_=false;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::allocatePooled(size_t bytes,unsigned bits)
{
    if(descriptor_ || spans_ || quarantined_)return kIOReturnBusy;
    if(!bytes || (bytes&4095) || !outputWidth(bits) || bytes>256u*1024u*1024u)return kIOReturnBadArgument;
    NativeAdrenoCpuState cpu{};
    const IOReturn status=NativeAdrenoQueryCpu4K(&cpu);if(status!=kIOReturnSuccess)return status;
    return takePooled(bytes,UINT64_C(1)<<bits);
}
IOReturn NativeAdrenoMemory::allocate(size_t bytes,unsigned bits,bool contiguous,size_t budget,bool pooled)
{
    if(descriptor_ || spans_ || quarantined_)return kIOReturnBusy;
    if(!bytes || (bytes&4095) || !outputWidth(bits) || !budget || budget>256u*1024u*1024u)
        return kIOReturnBadArgument;
    if(bytes>budget)return kIOReturnNoResources;
    NativeAdrenoCpuState cpu{};
    IOReturn status=NativeAdrenoQueryCpu4K(&cpu);if(status!=kIOReturnSuccess)return status;
    uint64_t limit=UINT64_C(1)<<bits;
    if(pooled) {
        status=takePooled(bytes,limit);
        if(status==kIOReturnSuccess) {
            status=finishPooled();
            if(status)(void)release();   /* its pages go back to the pool; the failure is the answer, as for every failed allocation */
            return status;
        }
        if(status!=kIOReturnNoResources)return status;
    }
    /* From here on nothing the pool or another BO shares: the caller needs no Memory lock (allocatePooled); the figures are atomic. */
    IOOptionBits options=static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryMapperNone);
    if(contiguous)options|=kIOMemoryPhysicallyContiguous;
    descriptor_=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,options,bytes,(limit-1)&~UINT64_C(4095));
    if(!descriptor_)return kIOReturnNoMemory;
    status=descriptor_->prepare();
    if(status!=kIOReturnSuccess) {descriptor_->release();descriptor_=nullptr;return status;}
    prepared_=true;bytes_=bytes;mapping_=descriptor_->getBytesNoCopy();
    status=kIOReturnUnsupported;
    if(!mapping_ || ((uintptr_t)mapping_&4095) || bytes>UINTPTR_MAX-(uintptr_t)mapping_ ||
        descriptor_->getLength()!=bytes)goto failed;
    span_capacity_=bytes/4096;
    spans_=IONewData(NativeAdrenoPhysicalSpan,span_capacity_);
    if(!spans_) {status=kIOReturnNoMemory;goto failed;}
    for(size_t offset=0;offset<bytes;offset+=4096) {
        IOByteCount length=0;
        addr64_t physical=descriptor_->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
        if(!physical || (physical&4095) || length<4096 || physical>=limit || 4096>limit-physical)
            {status=kIOReturnUnsupported;goto failed;}
        if(contiguous && offset && physical!=spans_[0].physical+offset)
            {status=kIOReturnUnsupported;goto failed;}
        if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)
            spans_[span_count_-1].bytes+=4096;
        else spans_[span_count_++]={offset,physical,4096};
    }
    bzero(mapping_,bytes);
    status=NativeAdrenoMaintainOwnedPages(mapping_,bytes,NativeAdrenoClean);
    if(status!=kIOReturnSuccess)goto failed;
    __atomic_fetch_add(&native_adreno_pool_stats[5],1u,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_pool_stats[6],(uint32_t)span_count_,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
failed:
    /* release() deliberately retains descriptor/metadata if complete fails.
     * Preserve the allocation's original failure instead of reporting cleanup
     * as success. No object has been exposed to a GPU or userspace yet. */
    (void)release();return status;
}
IOReturn NativeAdrenoMemory::allocateUnmapped(size_t bytes,unsigned bits,size_t budget)
{
    if(descriptor_ || spans_ || quarantined_)return kIOReturnBusy;
    if(!bytes || (bytes&4095) || !outputWidth(bits) || !budget || budget>256u*1024u*1024u)
        return kIOReturnBadArgument;
    if(bytes>budget)return kIOReturnNoResources;
    NativeAdrenoCpuState cpu{};
    IOReturn status=NativeAdrenoQueryCpu4K(&cpu);if(status!=kIOReturnSuccess)return status;
    const uint64_t limit=UINT64_C(1)<<bits;
    const IOOptionBits options=static_cast<IOOptionBits>(kIODirectionInOut)|
        static_cast<IOOptionBits>(kIOMemoryMapperNone)|static_cast<IOOptionBits>(kIOMemoryPageable);
    descriptor_=IOBufferMemoryDescriptor::inTaskWithOptions(nullptr,options,bytes,4096);
    if(!descriptor_) {
        static uint32_t _xyUmapDescFail;
        if(_xyUmapDescFail++<16u)
            kprintf("XGPU MEMFAIL step=umap_desc bytes=%zu bits=%u gpb=0x%llx gps=0x%llx\n",
                bytes,bits,(unsigned long long)gPhysBase,(unsigned long long)gPhysSize);
        return kIOReturnNoMemory;
    }
    status=descriptor_->prepare();
    if(status!=kIOReturnSuccess) {
        static uint32_t _xyUmapPrepFail;
        if(_xyUmapPrepFail++<16u)
            kprintf("XGPU MEMFAIL step=umap_prep st=0x%x bytes=%zu\n",unsigned(status),bytes);
        descriptor_->release();descriptor_=nullptr;return status;
    }
    prepared_=true;bytes_=bytes;mapping_=nullptr;
    status=kIOReturnUnsupported;
    if(descriptor_->getLength()!=bytes)goto failed;
    span_capacity_=bytes/4096;
    spans_=IONewData(NativeAdrenoPhysicalSpan,span_capacity_);
    if(!spans_) {
        static uint32_t _xyUmapSpanFail;
        if(_xyUmapSpanFail++<16u)
            kprintf("XGPU MEMFAIL step=umap_spans bytes=%zu cap=%zu\n",bytes,span_capacity_);
        status=kIOReturnNoMemory;goto failed;
    }
    for(size_t offset=0;offset<bytes;offset+=4096) {
        IOByteCount length=0;
        addr64_t physical=descriptor_->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
        if(!physical || (physical&4095) || length<4096 || physical>=limit || 4096>limit-physical)
            {status=kIOReturnUnsupported;goto failed;}
        if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)
            spans_[span_count_-1].bytes+=4096;
        else spans_[span_count_++]={offset,physical,4096};
    }
    status=maintainImported(0,bytes,NativeAdrenoClean);
    if(status!=kIOReturnSuccess)goto failed;
    __atomic_fetch_add(&native_adreno_pool_stats[5],1u,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_pool_stats[6],(uint32_t)span_count_,__ATOMIC_RELAXED);
    {
        static uint32_t _xyUmapOk;
        if(_xyUmapOk++<12u)
            kprintf("XGPU UMAP OK bytes=%zu spans=%zu\n",bytes,span_count_);
    }
    return kIOReturnSuccess;
failed:
    (void)release();return status;
}
/* An import holds the pages through a memory entry of its own (kIOMemoryPersistent), which references the VM object: the owner may unmap
 * its range while the GPU still uses it (Core Animation frees an image's Shmem once its no-copy buffer is released, before the runtime frees
 * the import), and the object then lives on until the import completes instead of being torn down under a wired UPL (int-233..235: the render
 * thread stuck in vm_deallocate). A range no memory entry can be made of is imported as before; [0] counts the persistent imports, [1] those. */
extern "C" {volatile uint32_t native_adreno_import_persistent[2];}
static IOMemoryDescriptor *importRange(uint64_t address,size_t bytes,IODirection direction,void *task)
{
    const IOOptionBits options=static_cast<IOOptionBits>(direction)|static_cast<IOOptionBits>(kIOMemoryMapperNone);
    IOMemoryDescriptor *range=IOMemoryDescriptor::withAddressRange(address,bytes,options|kIOMemoryPersistent,static_cast<task_t>(task));
    if(range) {native_adreno_import_persistent[0]=native_adreno_import_persistent[0]+1;return range;}
    range=IOMemoryDescriptor::withAddressRange(address,bytes,options,static_cast<task_t>(task));
    if(range)native_adreno_import_persistent[1]=native_adreno_import_persistent[1]+1;
    return range;
}
IOReturn NativeAdrenoMemory::importTask(void *task,uint64_t address,size_t bytes,unsigned bits,size_t budget)
{
    native_adreno_import_stage=10;
    if(descriptor_ || imported_ || spans_ || quarantined_)return kIOReturnBusy;
    native_adreno_import_stage=11;
    if(!task || !address || (address&4095) || !bytes || (bytes&4095) || address>UINT64_MAX-bytes || !outputWidth(bits) ||
        !budget || budget>256u*1024u*1024u)return kIOReturnBadArgument;
    native_adreno_import_stage=12;
    if(bytes>budget)return kIOReturnNoResources;
    NativeAdrenoCpuState cpu{};
    native_adreno_import_stage=13;
    IOReturn status=NativeAdrenoQueryCpu4K(&cpu);if(status!=kIOReturnSuccess)return status;
    const uint64_t limit=UINT64_C(1)<<bits;
    imported_=importRange(address,bytes,kIODirectionInOut,task);
    native_adreno_import_stage=14;
    if(!imported_)return kIOReturnNoMemory;
    native_adreno_import_stage=15;
    status=imported_->prepare();
    if(status==kNativeAdrenoProtectionFailure) {
        /* Read-only memory of the owner (a mapped file, constant data): cannot be pinned for writing. Pin it for reading only; the GPU then maps it
         * read-only. Metal's no-copy buffers over such memory are only ever read by shaders. */
        imported_->release();imported_=nullptr;
        imported_=importRange(address,bytes,kIODirectionOut,task);
        if(!imported_)return kIOReturnNoMemory;
        status=imported_->prepare();
        if(status==kIOReturnSuccess)read_only_=true;
    }
    if(status!=kIOReturnSuccess) {imported_->release();imported_=nullptr;return status;}
    prepared_=true;bytes_=bytes;
    status=kIOReturnUnsupported;
    native_adreno_import_stage=16;
    if(imported_->getLength()!=bytes)goto failed;
    native_adreno_import_stage=17;
    span_capacity_=bytes/4096;
    spans_=IONewData(NativeAdrenoPhysicalSpan,span_capacity_);
    if(!spans_) {status=kIOReturnNoMemory;goto failed;}
    for(size_t offset=0;offset<bytes;offset+=4096) {
        IOByteCount length=0;
        addr64_t physical=imported_->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
        if(!physical || (physical&4095) || length<4096 || physical>=limit || 4096>limit-physical)
            {native_adreno_import_stage=18;native_adreno_import_fail_pa=physical;native_adreno_import_fail_offset=offset;
             status=kIOReturnUnsupported;goto failed;}
        if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)
            spans_[span_count_-1].bytes+=4096;
        else spans_[span_count_++]={offset,physical,4096};
    }
    native_adreno_import_stage=19;
    owner_uncached_=NativeAdrenoPagesUncached(spans_,span_count_);
    native_adreno_pool_stats[7]=native_adreno_pool_stats[7]+(uint32_t)span_count_;
    __atomic_fetch_add(&liveImports,1u,__ATOMIC_RELAXED);live_import_=true;
    return kIOReturnSuccess;
failed:
    (void)release();return status;
}
IOReturn NativeAdrenoMemory::importDevice(IOMemoryDescriptor *scanout,uint64_t offset,size_t bytes)
{
    if(descriptor_ || imported_ || spans_ || device_ || pooled_ || quarantined_)return kIOReturnBusy;
    if(!scanout || (offset&4095) || !bytes || (bytes&4095) || offset>UINT64_MAX-bytes || bytes>256u*1024u*1024u ||
        offset+bytes>(uint64_t)scanout->getLength())return kIOReturnBadArgument;
    span_capacity_=bytes/4096;
    spans_=IONewData(NativeAdrenoPhysicalSpan,span_capacity_);
    if(!spans_) {span_capacity_=0;return kIOReturnNoMemory;}
    for(size_t at=0;at<bytes;at+=4096) {
        IOByteCount length=0;
        const addr64_t physical=scanout->getPhysicalSegment(offset+at,&length,kIOMemoryMapperNone);
        if(!physical || (physical&4095) || length<4096 || physical>UINT64_MAX-4096) {
            IODeleteData(spans_,NativeAdrenoPhysicalSpan,span_capacity_);
            spans_=nullptr;span_count_=span_capacity_=0;
            return kIOReturnUnsupported;
        }
        if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)spans_[span_count_-1].bytes+=4096;
        else spans_[span_count_++]={at,physical,4096};
    }
    /* Device memory: no wiring, no kernel mapping, no cache maintenance; the GPU writes it non-cacheable. */
    device_=true;prepared_=true;bytes_=bytes;mapping_=nullptr;read_only_=false;
    __atomic_fetch_add(&liveImports,1u,__ATOMIC_RELAXED);live_import_=true;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::makeWriteCombined()
{
    if(!(descriptor_ || pooled_) || imported_ || !prepared_ || quarantined_ || device_references_ || write_combined_ || !span_count_)
        return kIOReturnNotReady;
    if(pooled_ && pool.slabs[pool_slab_].write_combined) {write_combined_=true;return kIOReturnSuccess;}
    IOReturn status=mapping_?NativeAdrenoMaintainOwnedPages(mapping_,bytes_,NativeAdrenoCleanInvalidate):maintainImported(0,bytes_,NativeAdrenoCleanInvalidate);
    if(status)return status;
    status=NativeAdrenoSetPagesCacheMode(spans_,span_count_,true);
    if(status)return status;
    write_combined_=true;return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::release()
{
    native_adreno_trace_stage=30;
    if(device_references_ || quarantined_)return kIOReturnBusy;
    if(write_combined_ && pooled_ && pool.slabs[pool_slab_].write_combined)write_combined_=false;   /* the pool's pages keep the attribute */
    if(write_combined_) {
        /* The pages go back to the VM cacheable, as they came. */
        const IOReturn status=NativeAdrenoSetPagesCacheMode(spans_,span_count_,false);
        if(status) {quarantined_=true;return status;}
        write_combined_=false;
    }
    if(imported_) {
        if(prepared_) {
            IOReturn status=imported_->complete();
            if(status!=kIOReturnSuccess) {quarantined_=true;return status;}
            prepared_=false;
        }
        imported_->release();imported_=nullptr;
    }
    /* The presenter's descriptor of a device import was never retained or wired: only the spans go. */
    if(device_) {device_=false;prepared_=false;}
    if(live_import_) {live_import_=false;__atomic_fetch_sub(&liveImports,1u,__ATOMIC_RELAXED);}
    if(descriptor_ && !pooled_ && !imported_ && !device_ && spans_ && span_count_) {
        const bool user_only=(mapping_!=nullptr);
        uint32_t dangling=0;
        for(size_t i=0;i<span_count_;++i)dangling+=xuanyuan_verify_and_disconnect_phys(spans_[i].physical,spans_[i].bytes,user_only);
        if(dangling) {
            static uint32_t _xyDanglingLog;
            if(_xyDanglingLog++<32u)kprintf("XGPU DANGLING_PTE pages=%u user_only=%u bytes=%zu spans=%zu\n",unsigned(dangling),unsigned(user_only),bytes_,span_count_);
        }
    }
    if(descriptor_) {
        if(prepared_) {
            native_adreno_trace_stage=31;
            IOReturn status=descriptor_->complete();
            native_adreno_trace_stage=32;
            if(status!=kIOReturnSuccess) {quarantined_=true;return status;}
            prepared_=false;
        }
        native_adreno_trace_stage=33;
        descriptor_->release();descriptor_=nullptr;
        native_adreno_trace_stage=34;
    }
    if(pooled_) {
        poolGive(pool_slab_,pool_offset_,bytes_);
        pooled_=false;prepared_=false;pool_offset_=0;pool_slab_=0;unzeroed_=false;
    }
    if(spans_)IODeleteData(spans_,NativeAdrenoPhysicalSpan,span_capacity_);
    mapping_=nullptr;spans_=nullptr;bytes_=span_count_=span_capacity_=0;read_only_=false;owner_uncached_=false;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::holdForDevice()
{
    if(!backed() || !prepared_ || !span_count_ || quarantined_ || unzeroed_)return kIOReturnNotReady;
    if(device_references_==UINT32_MAX)return kIOReturnNoResources;
    ++device_references_;return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::retireAfterQuiescence()
{
    if(!device_references_)return kIOReturnBadArgument;
    if(quarantined_)return kIOReturnNotReady;
    --device_references_;return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::publishForDevice(size_t offset,size_t bytes,bool writes,bool include_write_combined)
{
    if(!backed() || !prepared_ || quarantined_)return kIOReturnNotReady;
    if(!bytes || ((offset|bytes)&4095) || offset>bytes_ || bytes>bytes_-offset)return kIOReturnBadArgument;
    if(device_)return kIOReturnSuccess;   /* device memory (the scanout): no CPU cache holds it */
    if(imported_ && owner_uncached_)return kIOReturnSuccess;
    if(imported_ || !mapping_)return maintainImported(offset,bytes,writes?NativeAdrenoCleanInvalidate:NativeAdrenoClean);
    if(write_combined_)   /* no CPU mapping should cache these pages; if one does, reach its lines through the physical pages */
        return include_write_combined?maintainImported(offset,bytes,writes?NativeAdrenoCleanInvalidate:NativeAdrenoClean):kIOReturnSuccess;
    return NativeAdrenoMaintainOwnedPages(static_cast<unsigned char *>(mapping_)+offset,bytes,
        writes?NativeAdrenoCleanInvalidate:NativeAdrenoClean);
}
IOReturn NativeAdrenoMemory::acquireDeviceWrites(size_t offset,size_t bytes)
{
    if(!backed() || !prepared_ || quarantined_)return kIOReturnNotReady;
    if(!bytes || ((offset|bytes)&4095) || offset>bytes_ || bytes>bytes_-offset)return kIOReturnBadArgument;
    if(device_)return kIOReturnSuccess;
    if(imported_ && owner_uncached_)return kIOReturnSuccess;
    /* Imported pages may hold the owner's unrelated dirty lines next to the GPU's writes: clean as well as invalidate. */
    if(imported_ || !mapping_)return maintainImported(offset,bytes,NativeAdrenoCleanInvalidate);
    if(write_combined_)return kIOReturnSuccess;
    return NativeAdrenoMaintainOwnedPages(static_cast<unsigned char *>(mapping_)+offset,bytes,NativeAdrenoInvalidate);
}
/* Imported pages have no kernel mapping here (and write-combined ones only a non-cacheable one); maintain each span's part of
 * [offset, offset+bytes) by physical address. */
IOReturn NativeAdrenoMemory::maintainImported(size_t offset,size_t bytes,NativeAdrenoCacheOperation op)
{
    return NativeAdrenoMaintainPhysicalSpans(spans_,span_count_,offset,bytes,op);
}
