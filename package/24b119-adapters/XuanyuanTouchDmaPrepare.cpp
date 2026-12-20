// SPDX-License-Identifier: BSD-2-Clause-Patent
// Owned allocation/table preparation and bounded isolated SMMU context tests.
// Modes 11-14 lease one exact stream for staged observation without transfer submission.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <ArmSmmu4K/ArmSmmu4K.h>
#include <ArmSmmu4K/ArmSmmu4KAudit.h>
#include <ArmSmmu4K/ArmSmmu4KTableMemory.h>
#include <ArmSmmu4K/ArmSmmu4KContext.h>
#include <ArmSmmu4K/ArmSmmu4KMmio.h>
#include <ArmSmmu4K/ArmSmmu4KStreams.h>
#include <Sm8750Platform/SmmuLeasePlan.h>
extern "C" int sm8750_smmu_configuration_take(uint32_t);
extern "C" int sm8750_smmu_configuration_give(uint32_t);
static constexpr uint32_t TouchSmmuOwner = 0x54434d20u;
extern "C" bool xuanyuan_touch_fault_irq_arm(void);
extern "C" bool xuanyuan_touch_fault_irq_healthy(void);
extern "C" void xuanyuan_touch_fault_irq_mask(void);
extern "C" void xuanyuan_touch_fault_irq_probe(unsigned, unsigned);
extern "C" void xuanyuan_touch_fault_irq_route_phase(unsigned);
extern "C" void xuanyuan_touch_fault_irq_route_report(void);
extern "C" bool xuanyuan_touch_event_observe_attached(void *, unsigned, unsigned, const void *, unsigned);
struct ContextIo {ArmSmmu4KIo native;uint32_t cb,bank;unsigned writes;int slot=-1,qupSlot=-1;uint32_t qupSmr=0,qupS2cr=0;};
static int contextRead32(void *cookie,size_t at,uint32_t *value){
    auto *c=static_cast<ContextIo *>(cookie);c->native.barrier(c->native.cookie);
    int rc=c->native.read32(c->native.cookie,at,value);c->native.barrier(c->native.cookie);return rc;
}
static int contextRead64(void *cookie,size_t at,uint64_t *value){
    auto *c=static_cast<ContextIo *>(cookie);c->native.barrier(c->native.cookie);
    int rc=c->native.read64(c->native.cookie,at,value);c->native.barrier(c->native.cookie);return rc;
}
static int contextWrite32(void *cookie,size_t at,uint32_t value){
    auto *c=static_cast<ContextIo *>(cookie);uint32_t off=static_cast<uint32_t>(at-c->cb);
    bool bankReg=at>=c->cb && (off==0 || off==0x10 || off==0x30 || off==0x38 || off==0x3c || off==0x58 || off==0x610 || off==0x618 || off==0x7f0);
    bool streamReg = c->slot >= 0 &&
        ((at == 0x800u + 4u * c->slot && value == 0x800000b6u) ||
         (at == 0xc00u + 4u * c->slot && (value == c->bank || value == 0x20000u)));
    streamReg |= c->qupSlot >= 0 &&
        ((at == 0x800u + 4u * c->qupSlot && value == 0x800000a3u) ||
         (at == 0xc00u + 4u * c->qupSlot && (value == c->bank || value == 0x20000u)));
    if(!bankReg && !streamReg && at!=0x1000+4*c->bank && at!=0x1800+4*c->bank)return 1;
    kprintf("XGCTX WRITE32 offset=%llx value=%x\n",static_cast<uint64_t>(at),value);c->writes++;
    int rc=c->native.write32(c->native.cookie,at,value);c->native.barrier(c->native.cookie);return rc;
}
static int contextWrite64(void *cookie,size_t at,uint64_t value){
    auto *c=static_cast<ContextIo *>(cookie);if(at!=c->cb+0x20 && at!=c->cb+0x28)return 1;
    kprintf("XGCTX WRITE64 offset=%llx value=%llx\n",static_cast<uint64_t>(at),value);c->writes++;
    int rc=c->native.write64(c->native.cookie,at,value);c->native.barrier(c->native.cookie);return rc;
}
static int contextBarrier(void *cookie){auto *c=static_cast<ContextIo *>(cookie);return c->native.barrier(c->native.cookie);}
static int planRead32(void *cookie,uint32_t at,uint32_t *value){
    int rc=contextRead32(cookie,at,value);
    if(!rc && ((at>=0x800 && at<0xe00) || at>=0x80000 || *value==0xffffffffu))kprintf("XGCTX PLANREAD offset=%x value=%x\n",at,*value);
    return rc;
}
static int planRead64(void *cookie,uint32_t at,uint64_t *value){
    int rc=contextRead64(cookie,at,value);if(!rc)kprintf("XGCTX PLANREAD64 offset=%x value=%llx\n",at,*value);return rc;
}
static bool routeSnapshot(ContextIo *ctx, const smmu_lease_plan &plan, const char *phase)
{
    uint32_t smr = ~0u, s2cr = ~0u, global = ~0u, fsr = ~0u, syn0 = 0, syn1 = 0, source = 0;
    uint64_t address = 0;
    bool read = !contextRead32(ctx, 0x800 + 4 * plan.slot, &smr) &&
        !contextRead32(ctx, 0xc00 + 4 * plan.slot, &s2cr) &&
        !contextRead32(ctx, 0x48, &global) && !contextRead32(ctx, plan.cb + 0x58, &fsr);
    bool fault = read && (fsr & 0xc00001feu);
    bool sourceValid = fault && !contextRead32(ctx, plan.cb + 0x68, &syn0) &&
        !contextRead32(ctx, plan.cb + 0x6c, &syn1) && !contextRead64(ctx, plan.cb + 0x60, &address) &&
        !contextRead32(ctx, 0x1400 + 4 * plan.bank, &source) && source != ~0u;
    kprintf("XGROUTE SNAP phase=%s read=%u smr=%x s2cr=%x global=%x fsr=%x syn0=%x syn1=%x far=%llx frsynra=%x sid-valid=%u sid=%x\n",
        phase, read, smr, s2cr, global, fsr, syn0, syn1, address, source,
        sourceValid, sourceValid ? (source & 0xffffu) : 0);
    bool qup = true;
    if (ctx->qupSlot >= 0) {
        uint32_t qsmr = ~0u, qs2cr = ~0u;
        qup = !contextRead32(ctx, 0x800 + 4 * ctx->qupSlot, &qsmr) &&
            !contextRead32(ctx, 0xc00 + 4 * ctx->qupSlot, &qs2cr) && qsmr != ~0u && qs2cr != ~0u;
        kprintf("XGQUP SNAP phase=%s read=%u slot=%u smr=%x s2cr=%x\n", phase, qup, ctx->qupSlot, qsmr, qs2cr);
    }
    return read && qup && !global && !fault && xuanyuan_touch_fault_irq_healthy();
}

static void routeObservation(ContextIo *ctx, ArmSmmu4KIo *io, const smmu_lease_plan &plan,
    const ArmSmmu4KContextConfig *context, void *eventMaps, unsigned mode, const void *creditPage,
    bool &configurationOwned, bool &desktopLeaseReleased)
{
    uint32_t smr = ~0u, s2cr = ~0u;
    if (!routeSnapshot(ctx, plan, "before-stage") ||
        contextRead32(ctx, 0x800 + 4 * plan.slot, &smr) || smr != plan.initial_smr ||
        contextRead32(ctx, 0xc00 + 4 * plan.slot, &s2cr) || s2cr != plan.initial_s2cr ||
        (smr & 0x80000000u) || (plan.id0 & 0x100u)) return;
    if (ctx->qupSlot >= 0) {
        uint32_t qsmr = ~0u, qs2cr = ~0u;
        if (contextRead32(ctx, 0x800 + 4 * ctx->qupSlot, &qsmr) || qsmr != ctx->qupSmr ||
            contextRead32(ctx, 0xc00 + 4 * ctx->qupSlot, &qs2cr) || qs2cr != ctx->qupS2cr ||
            (qsmr & 0x80000000u)) return;
        kprintf("XGQUP GROUP streams=2 slot=%u sid=a3 bank=5 native4K=1\n", ctx->qupSlot);
    }
    ctx->slot = static_cast<int>(plan.slot);
    unsigned routeOffset = 0xc00 + 4 * plan.slot;
    xuanyuan_touch_fault_irq_route_phase(1);
    if (s2cr != 0x20000u && contextWrite32(ctx, routeOffset, 0x20000u)) return;
    if (ctx->qupSlot >= 0 && ctx->qupS2cr != 0x20000u &&
        contextWrite32(ctx, 0xc00 + 4 * ctx->qupSlot, 0x20000u)) return;
    ArmSmmu4KStream streams[2] = {{plan.slot, 0xb6}, {static_cast<unsigned>(ctx->qupSlot), 0xa3}};
    unsigned streamCount = ctx->qupSlot >= 0 ? 2u : 1u;
    ArmSmmu4KStreamResult staged = {};
    auto status = ArmSmmu4KCheckFaultedStreams(io, streams, streamCount, plan.bank, &staged);
    kprintf("XGROUTE STAGE rc=%u verified=%u slot=%u sid=b6\n", status, staged.streams_verified, plan.slot);
    if (status || !routeSnapshot(ctx, plan, "staged")) return;

    xuanyuan_touch_fault_irq_route_phase(2);
    ArmSmmu4KStreamState state = {};
    ArmSmmu4KStreamResult attached = {};
    status = ArmSmmu4KAttachStreams(io, &state, streams, streamCount, plan.bank, context, &attached);
    kprintf("XGROUTE ATTACH rc=%u attached=%u verified=%u writes=%u\n",
        status, state.attached, attached.streams_verified, attached.writes);
    bool idle = routeSnapshot(ctx, plan, "attached");
    if (status || !state.attached) return;
    if (idle) {
        xuanyuan_touch_fault_irq_route_phase(3);
        for (unsigned i = 0; i < 5 && idle; ++i) {
            IOSleep(20);
            idle = routeSnapshot(ctx, plan, "dwell");
        }
    }
    if (idle && eventMaps && mode != 23) {
        // Mode 32 runs the desktop input worker for the entire diagnostic
        // boot. Its register traffic is GPI/SPI, with read-only SMMU snapshots.
        // Keep its exact routes, live bank, ASID and buffers owned throughout.
        const bool desktop = mode == 32;
        if (desktop) {
            if (sm8750_smmu_configuration_give(TouchSmmuOwner))
                panic("XGCTX configuration lease lost before desktop input");
            configurationOwned = false;
            desktopLeaseReleased = true;
            kprintf("XGPU XDMA touch configuration lock released bank=%u asid=%u\n", plan.bank, plan.asid);
        }
        bool event = xuanyuan_touch_event_observe_attached(eventMaps, plan.slot, mode, creditPage, static_cast<unsigned>(ctx->qupSlot));
        if (desktop) {
            for (unsigned retry = 0; retry < 250 && !configurationOwned; ++retry) {
                configurationOwned = !sm8750_smmu_configuration_take(TouchSmmuOwner);
                if (!configurationOwned) IOSleep(1);
            }
            if (!configurationOwned) {
                kprintf("XGPU XDMA touch route retained after configuration lock timeout\n");
                return;
            }
        }
        idle = routeSnapshot(ctx, plan, "after-event") && event;
        kprintf("XGROUTE EV complete=%u quiet=%u\n", event, idle);
    }
    xuanyuan_touch_fault_irq_route_phase(4);
    ArmSmmu4KStreamResult faulted = {};
    auto closed = ArmSmmu4KFaultStreams(io, &state, &faulted);
    bool after = routeSnapshot(ctx, plan, "closed");
    kprintf("XGROUTE RESULT quiet=%u fault-route=%u closed=%u verified=%u event-probe=%u transfer-probe=%u retain=1\n",
        idle, !closed && !state.attached, after, faulted.streams_faulted, !!eventMaps && mode!=23, (mode>=18 && mode<=22) || mode==24 || mode==25 || mode==26 || mode==27 || mode==28 || mode==29 || mode==30 || mode==31 || mode==32);
}

// Return true when ownership and resources must survive until reboot.
static bool contextExperiment(const ArmSmmu4KConfig *config, const ArmSmmu4KResult *built,
    const ArmSmmu4KAuditConfig *audit, unsigned mode, void *eventMaps, const void *creditPage){
    if(sm8750_smmu_configuration_take(TouchSmmuOwner)){kprintf("XGCTX LEASE busy no-write=1\n");return false;}
    bool configurationOwned = true;
    bool desktopLeaseReleased = false;
    auto *descriptor=IOMemoryDescriptor::withPhysicalAddress(0x15000000,0x100000,kIODirectionInOut);
    auto *map=descriptor?descriptor->map(kIOMapInhibitCache):nullptr;
    bool retain=false;
    do {
        if(!map){kprintf("XGCTX MAP failed\n");break;}
        ArmSmmu4KMmio mmio={reinterpret_cast<volatile unsigned char *>(map->getVirtualAddress()),0x100000};
        ContextIo ctx={};auto bound=ArmSmmu4KBindMmio(&mmio,&ctx.native);if(bound)break;
        smmu_lease_io leaseIo={&ctx,planRead32,planRead64};smmu_lease_plan plan={};
        int planned=smmu_plan_lease(&leaseIo,0x100000,0xb6,5,&plan);
        kprintf("XGCTX PLAN rc=%d bank=%u slot=%u asid=%u cb=%x actlr=%x smr=%x s2cr=%x scr0=%x\n",
            planned,plan.bank,plan.slot,plan.asid,plan.cb,plan.actlr,plan.initial_smr,plan.initial_s2cr,plan.scr0);
        if(planned)break;
        if (mode >= 23) {
            smmu_stream_slot_plan qup = {};
            int extra = smmu_plan_stream_slot(&leaseIo, 0x100000, 0xa3, plan.slot, &qup);
            kprintf("XGQUP PLAN rc=%d slot=%u smr=%x s2cr=%x excluded=%u\n",
                extra, qup.slot, qup.initial_smr, qup.initial_s2cr, plan.slot);
            if (extra) break;
            ctx.qupSlot = static_cast<int>(qup.slot);ctx.qupSmr=qup.initial_smr;ctx.qupS2cr=qup.initial_s2cr;
        }
        ctx.bank=plan.bank;ctx.cb=plan.cb;
        if(mode>=11){
            if(plan.bank!=5 || plan.cb!=0x85000 || (plan.id0&0x100u))break;
            xuanyuan_touch_fault_irq_probe(plan.bank, plan.cb-4096*plan.bank);
        }
        if(!xuanyuan_touch_fault_irq_arm()){kprintf("XGCTX IRQ not-ready no-write=1\n");break;}
        ArmSmmu4KIo io={&ctx,0x100000,contextRead32,contextRead64,contextWrite32,contextWrite64,contextBarrier};
        ArmSmmu4KContextConfig context={};context.lower=config;context.lower_tables=built;context.asid=plan.asid;
        context.id0=plan.id0;context.id2=plan.id2;
        // The live DT ACTLR table has no subset match for exact SID b6. The
        // pinned qsmmuv500_init_cb returns without writing in this case.
        ArmSmmu4KProgramResult programmed={};retain=true;
        auto status=ArmSmmu4KProgramDisabledContext(&io,plan.bank,&context,1000,&programmed);
        kprintf("XGCTX PROGRAM rc=%u phase=%u enabled=%u readback=%u writes=%u polls=%u fsr=%x ttbr=%llx sctlr=%x tcr=%x tcr2=%x\n",
            status,programmed.phase,programmed.enabled,programmed.readback_valid,programmed.writes,programmed.poll_reads,
            programmed.fault_status,programmed.readback.ttbr0,programmed.readback.sctlr,programmed.readback.tcr,programmed.readback.tcr2);
        if(status)break;
        ArmSmmu4KAuditResult observed={};auto audited=ArmSmmu4KObserveAuditedContext(&io,plan.bank,&context,audit,&observed);
        uint32_t actlr=0,global=0;contextRead32(&ctx,plan.cb+4,&actlr);contextRead32(&ctx,0x48,&global);
        bool healthy=xuanyuan_touch_fault_irq_healthy();
        kprintf("XGCTX AUDIT rc=%u complete=%u descriptors=%llu leaves=%llu actlr=%x unchanged=%u global=%x irq-healthy=%u\n",
            audited,observed.complete,static_cast<uint64_t>(observed.lower.descriptor_reads),static_cast<uint64_t>(observed.lower.leaf_pages),actlr,actlr==plan.actlr,global,healthy);
        if(mode>=11){
            if(!audited && observed.complete && healthy && actlr==plan.actlr && !global)
                routeObservation(&ctx, &io, plan, &context, eventMaps, mode, creditPage, configurationOwned, desktopLeaseReleased);
            xuanyuan_touch_fault_irq_route_report();
            break;
        }
        // ATOSNS is a negative capability bit: set means architectural ATS
        // requests are unsupported. Do not write ATS1PR or invent a result.
        kprintf("XGCTX ATOS skipped not-supported=%u stream-attached=0 dma-started=0\n",!!(plan.id0&(1u<<26)));
        ArmSmmu4KProgramResult disabled={};auto stopped=ArmSmmu4KDisableOwnedContext(&io,plan.bank,&context,1000,&disabled);
        kprintf("XGCTX DISABLE rc=%u disabled=%u synced=%u retain=%u total-writes=%u\n",
            stopped,disabled.disabled_verified,disabled.tlb_synchronized,disabled.must_retain_tables,ctx.writes);
        retain=stopped || disabled.must_retain_tables || !healthy || actlr!=plan.actlr || global;
        if(!audited && !observed.complete)retain=true;
    }while(false);
    xuanyuan_touch_fault_irq_mask();
    if (retain) {
        // For the desktop path keep the hardware allocation pinned even if
        // the configuration lock was released. Other planners exclude live
        // banks, observed ASIDs and valid stream entries when they acquire it.
        if (desktopLeaseReleased && configurationOwned) {
            if (sm8750_smmu_configuration_give(TouchSmmuOwner)) panic("XGCTX configuration lease lost");
            configurationOwned = false;
        }
        kprintf("XGCTX RETAIN tables-map-bank-asid=1 configuration-held=%u until-reboot=1\n", configurationOwned);
        return true;
    }
    if(map)map->release();if(descriptor)descriptor->release();
    if(sm8750_smmu_configuration_give(TouchSmmuOwner))panic("XGCTX configuration lease lost");
    kprintf("XGCTX RELEASE inactive=1 lease-released=1\n");return false;
}


static bool ownedContiguous(IOBufferMemoryDescriptor *md,uint64_t *physical){
    IOByteCount n=0;uint64_t pa=md->getPhysicalSegment(0,&n,kIOMemoryMapperNone);
    if(!pa || (pa&16383) || n<65536 || pa>=(1ULL<<36) || 65536>(1ULL<<36)-pa)return false;
    for(unsigned offset=0;offset<65536;offset+=4096){
        uint64_t p=md->getPhysicalSegment(offset,&n,kIOMemoryMapperNone);
        if(p!=pa+offset || n<4096)return false;
    }
    if(!md->getBytesNoCopy() || (reinterpret_cast<uintptr_t>(md->getBytesNoCopy())&16383))return false;
    *physical=pa;return true;
}
// XNU's coherent-I/O performOperation path can return success without cleaning
// caches. Explicitly clean only these owned CPU mappings to the point of coherency.
static unsigned cleanOwned(void *mapping,size_t bytes){
    uint64_t ctr=0;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
    unsigned line=4u<<((ctr>>16)&15);
    if(line<16 || line>4096)return 0;
    uintptr_t start=reinterpret_cast<uintptr_t>(mapping);
    for(size_t off=0;off<bytes;off+=line){uintptr_t p=start+off;__asm__ volatile("dc cvac, %0"::"r"(p):"memory");}
    __asm__ volatile("dsb sy":::"memory");return line;
}
static bool negativeRingUnmapped(const ArmSmmu4KConfig &config, const ArmSmmu4KResult &built,
    const ArmSmmu4KTableIo &io)
{
    const uint64_t guard = 0x10005000;
    if (config.input_bits != 32 || built.start_level != 1) return false;
    uint64_t table = built.root_physical;
    for (unsigned level = 1; level <= 3; ++level) {
        unsigned shift = 39 - 9 * level;
        uint64_t address = table + 8 * ((guard >> shift) & 511u);
        uint64_t descriptor = ~0ULL;
        if (io.read_descriptor(io.cookie, address, &descriptor)) return false;
        kprintf("XGNEG TABLE level=%u at=%llx descriptor=%llx\n", level, address, descriptor);
        if (level == 3) {
            bool unmapped = descriptor == 0;
            kprintf("XGNEG TABLE_GUARD unmapped=%u iova=%llx bytes=1000\n", unmapped, guard);
            return unmapped;
        }
        if ((descriptor & 3u) != 3u) return false;
        table = descriptor & 0x0000000ffffff000ULL;
    }
    return false;
}

extern "C" void xuanyuan_touch_dma_prepare(uint32_t id0,uint32_t id2,unsigned mode,void *eventMaps){
    auto arena=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
        kIODirectionInOut|kIOMemoryPhysicallyContiguous|kIOMemoryMapperNone,65536,16384);
    auto tables=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
        kIODirectionInOut|kIOMemoryPhysicallyContiguous|kIOMemoryMapperNone,65536,16384);
    if(!arena || !tables){
        kprintf("XGDMA ALLOC failed no-activation=1\n");
        if(arena)arena->release();if(tables)tables->release();return;
    }
    IOReturn ap=arena->prepare(kIODirectionInOut),tp=tables->prepare(kIODirectionInOut);
    bool arenaPrepared=ap==kIOReturnSuccess,tablePrepared=tp==kIOReturnSuccess;
    do {
        uint64_t pa=0,pt=0;
        if(!arenaPrepared || !tablePrepared || !ownedContiguous(arena,&pa) || !ownedContiguous(tables,&pt) ||
           (pa<pt+65536 && pt<pa+65536)){
            kprintf("XGDMA OWNERSHIP refused arena-prepare=%x table-prepare=%x\n",ap,tp);break;
        }
        bzero(arena->getBytesNoCopy(),65536);bzero(tables->getBytesNoCopy(),65536);
        ArmSmmu4KConfig config={32,36,pt,5};
        ArmSmmu4KRange ranges[5]={};
        for(unsigned i=0;i<5;i++)ranges[i]={0x10000000ULL+4096*i,pa+4096*i,4096,
            static_cast<unsigned>(ArmSmmu4KRead|((i==2 || i==4)?ArmSmmu4KWrite:0)),1,3};
        ArmSmmu4KResult built={};
        auto status=ArmSmmu4KBuild(&config,ranges,5,static_cast<uint64_t *>(tables->getBytesNoCopy()),16,&built);
        kprintf("XGDMA TABLES rc=%u arena=%llx pool=%llx root=%llx pages=%llu leaves=%llu level=%u\n",
            status,pa,pt,built.root_physical,static_cast<uint64_t>(built.table_pages),static_cast<uint64_t>(built.leaf_pages),built.start_level);
        if(status)break;
        unsigned line=cleanOwned(arena->getBytesNoCopy(),65536);
        unsigned tableLine=cleanOwned(tables->getBytesNoCopy(),65536);
        if(!line || tableLine!=line){kprintf("XGDMA CLEAN refused line=%u/%u\n",line,tableLine);break;}
        ArmSmmu4KTableMemory memory={};memory.count=1;
        memory.pools[0]={static_cast<volatile uint64_t *>(tables->getBytesNoCopy()),pt,16};
        ArmSmmu4KTableIo io={};status=ArmSmmu4KBindTableMemory(&memory,&io);
        unsigned char visited[16]={};
        ArmSmmu4KAuditRegion audit={ranges,5,16,8192,visited,sizeof(visited)};
        ArmSmmu4KTableAuditResult result={};
        if(!status)status=ArmSmmu4KAuditTables(&io,&config,&built,&audit,built.root_physical,&result);
        kprintf("XGDMA AUDIT rc=%u complete=%u descriptors=%llu pages=%llu leaves=%llu cache-line=%u\n",
            status,result.complete,static_cast<uint64_t>(result.descriptor_reads),static_cast<uint64_t>(result.table_pages),static_cast<uint64_t>(result.leaf_pages),line);
        if(status || !result.complete)break;
        if(mode==18 && !negativeRingUnmapped(config,built,io))break;
        if(mode>=6){
            ArmSmmu4KAuditConfig graph={io,&audit,nullptr};
            const auto *arenaBytes=static_cast<const uint8_t *>(arena->getBytesNoCopy());
            const void *creditPage=mode>=14 ? arenaBytes+0x2000 : nullptr;
            if(contextExperiment(&config,&built,&graph,mode,eventMaps,creditPage)){
                kprintf("XGDMA RETAIN prepared arena/table descriptors until-reboot=1\n");return;
            }
        }
        // ASID zero is only an encoder input; no ASID/bank/stream lease is claimed.
        ArmSmmu4KContextConfig context={};context.lower=&config;context.lower_tables=&built;
        context.id0=id0;context.id2=id2;
        ArmSmmu4KContextImage image={};status=ArmSmmu4KEncodeContext(&context,&image);
        kprintf("XGDMA ENCODE rc=%u tcr=%x tcr2=%x sctlr=%x ttbr0=%llx inactive=1 no-lease=1\n",
            status,image.tcr,image.tcr2,image.sctlr,image.ttbr0);
    }while(false);
    IOReturn ac=arenaPrepared?arena->complete(kIODirectionInOut):kIOReturnSuccess;
    IOReturn tc=tablePrepared?tables->complete(kIODirectionInOut):kIOReturnSuccess;
    arena->release();tables->release();
    kprintf("XGDMA RELEASE complete=%x/%x no-dma-started=1 inactive-only=%u\n",ac,tc,mode<6);
}
