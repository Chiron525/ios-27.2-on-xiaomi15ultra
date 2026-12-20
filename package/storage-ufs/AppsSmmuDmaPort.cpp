// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include "AppsSmmuDma.h"
#include "AppsSmmuDmaPort.h"
#include "ArmSmmu4KMmio.h"
#include "ArmSmmu4KTableMemory.h"

extern "C" int sm8750_smmu_configuration_take(uint32_t);
extern "C" int sm8750_smmu_configuration_give(uint32_t);
extern "C" uint32_t sm8750_smmu_configuration_owner(void);
extern "C" IOReturn armcpu_spi_share(uint32_t, void (*)(void *), void *);
extern "C" IOReturn armcpu_spi_mask(uint32_t, bool);
#if defined(BH547_UFS_BLOCK_MAPPINGS)
extern "C" ArmSmmu4KStatus XuanyuanUfsObserveAuditedContext(const ArmSmmu4KIo *, unsigned,
    const ArmSmmu4KContextConfig *, const ArmSmmu4KAuditConfig *, ArmSmmu4KAuditResult *);
#endif

namespace {
using namespace XuanyuanAppsSmmu;
#if defined(BH547_UFS_BLOCK_MAPPINGS)
#include "UfsSmmuBlockMapping.h"
#endif

constexpr size_t SmmuBytes = 0x100000;
constexpr uint32_t GlobalIrq = 97;
constexpr uint32_t LockOwner = 0x58444d41; // XDMA
constexpr uint64_t PageBytes = 4096;
constexpr unsigned WifiPages = WifiDmaBytes / (2u << 20) + 2;
constexpr uint32_t TranslationFault = 2u;
constexpr uint32_t IndividualFaults = ContextFault & ~(1u << 31);

struct PortPolicy {
    const char *name;
    uint64_t iova;
    uint32_t bytes, bank, irq;
    uint16_t sids[MaxStreams];
    unsigned count;
    uint64_t tables;
    unsigned pages;
};

// Context SPIs 419 and 412 are indices 81 and 82 of the captured apps-smmu
// node, with 32 added to convert the SPI number to a GIC INTID.
const PortPolicy Ufs = {"ufs", UfsDmaIova, UfsDmaBytes, 81, 451, {0x60}, 1, UfsDmaTables, UfsTablePages};
const PortPolicy Wifi = {"wifi", WifiDmaIova, WifiDmaBytes, 82, 444, {0x1401, 0x1400}, 2, WifiDmaTables, WifiPages};

struct Port {
    DmaDomain domain;
    ArmSmmu4KMmio regs;
    ArmSmmu4KIo io;
    ArmSmmu4KConfig config;
    ArmSmmu4KResult tables;
    ArmSmmu4KRange dmaRanges[2];
    uint64_t dmaPhysical;
    uint32_t dmaRangeCount;
    ArmSmmu4KContextConfig context;
    IOMemoryDescriptor *tableDescriptor;
    IOMemoryMap *tableMapping;
    uint64_t *tableCpu;
    unsigned char visited[WifiPages];
    uint32_t irq;
    uint32_t fault;
    uint64_t far;
#if defined(BH547_UFS_BLOCK_MAPPINGS)
    unsigned ufsBlocks;
#endif
};

Port ufsPort, wifiPort;
ArmSmmu4KIo globalIo;
uint32_t globalFault;
bool globalRegistered;

Port &portFor(AppsDmaDevice device) { return device == AppsDmaDevice::Ufs ? ufsPort : wifiPort; }
const PortPolicy &policyFor(AppsDmaDevice device) { return device == AppsDmaDevice::Ufs ? Ufs : Wifi; }

class ConfigurationLease {
public:
    ConfigurationLease()
    {
        for (unsigned i = 0; i < 10000; ++i) {
            if (!sm8750_smmu_configuration_take(LockOwner)) { owned = true; return; }
            IODelay(1);
        }
    }
    ~ConfigurationLease()
    {
        if (owned && sm8750_smmu_configuration_give(LockOwner)) panic("XDMA configuration lock lost");
    }
    bool owned = false;
};

void onGlobalFault(void *)
{
    uint32_t fsr = 0;
    if (globalIo.read32(globalIo.cookie, 0x48, &fsr) || !fsr) return;
    __atomic_store_n(&globalFault, fsr, __ATOMIC_RELEASE);
    // No global W1C or context reset. The source may belong to firmware or
    // another driver. Mask an asserted summary to contain a level storm.
    (void)armcpu_spi_mask(GlobalIrq, true);
}

void onContextFault(void *opaque)
{
    auto &port = *static_cast<Port *>(opaque);
    const unsigned cb = port.domain.plan.context;
    uint32_t fsr = 0;
    if (port.io.read32(port.io.cookie, cb + 0x58, &fsr) || !(fsr & ContextFault)) return;
    uint64_t far = 0;
    (void)port.io.read64(port.io.cookie, cb + 0x60, &far);
    __atomic_store_n(&port.far, far, __ATOMIC_RELAXED);
    __atomic_store_n(&port.fault, fsr, __ATOMIC_RELEASE);
    (void)armcpu_spi_mask(port.irq, true);
}

bool registerFaultHandlers(Port &port)
{
    if (!globalRegistered) {
        globalIo = port.io;
        if (armcpu_spi_share(GlobalIrq, onGlobalFault, nullptr)) return false;
        globalRegistered = true;
    }
    return !armcpu_spi_share(port.irq, onContextFault, &port);
}

bool mapTablePool(const PortPolicy &policy, Port &port)
{
    // This interval is in firmware's reserved region and excluded from both
    // DMA payload apertures. Keep its CPU mappings for the life of the kernel.
    if (!port.tableDescriptor)
        port.tableDescriptor = IOMemoryDescriptor::withPhysicalAddress(policy.tables, policy.pages * PageBytes,
                                                                        kIODirectionInOut);
    if (port.tableDescriptor && !port.tableMapping) port.tableMapping = port.tableDescriptor->map(kIOMapCopybackCache);
    if (!port.tableMapping) return false;
    const uintptr_t va = port.tableMapping->getVirtualAddress();
    if (!va || (va & (PageBytes - 1))) return false;
    port.tableCpu = reinterpret_cast<uint64_t *>(va);
    return true;
}

void publishTables(uint64_t *tables, size_t bytes)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = 4u << ((ctr >> 16) & 15u);
    auto address = reinterpret_cast<uintptr_t>(tables);
    for (size_t offset = 0; offset < bytes; offset += line)
        __asm__ volatile("dc cvac, %0" :: "r"(address + offset) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

ArmSmmu4KStatus auditContext(const PortPolicy &policy, Port &port)
{
    ArmSmmu4KTableMemory memory = {1, {{port.tableCpu, port.config.table_physical, policy.pages}, {}}};
    const ArmSmmu4KAuditRegion region = {
        port.dmaRanges, port.dmaRangeCount, policy.pages, policy.pages * PageBytes / sizeof(uint64_t),
        port.visited, policy.pages,
    };
    ArmSmmu4KAuditConfig audit = {{}, &region, nullptr};
    auto status = ArmSmmu4KBindTableMemory(&memory, &audit.io);
    if (status) return status;
    ArmSmmu4KAuditResult result;
#if defined(BH547_UFS_BLOCK_MAPPINGS)
    if (port.ufsBlocks)
        status = XuanyuanUfsObserveAuditedContext(&port.io, port.domain.plan.bank, &port.context, &audit, &result);
    else
#endif
        status = ArmSmmu4KObserveAuditedContext(&port.io, port.domain.plan.bank, &port.context, &audit, &result);
    if (status != ArmSmmu4KSuccess) return status;
    return result.complete && result.lower.leaf_pages == policy.bytes / PageBytes ?
           ArmSmmu4KSuccess : ArmSmmu4KStateMismatch;
}

int reportFailure(const PortPolicy &policy, const char *stage, ArmSmmu4KStatus status)
{
    kprintf("XGPU XDMA %s stage=%s rc=%u owner=%x\n", policy.name, stage, status,
            sm8750_smmu_configuration_owner());
    return status;
}

void readEndpoint(const PortPolicy &policy, const Port &port, AppsDmaEndpoint &endpoint)
{
    endpoint = {};
    endpoint.iova = policy.iova;
    endpoint.bank = policy.bank;
    endpoint.context = port.domain.plan.context;
    for (unsigned i = 0; i < policy.count; ++i) endpoint.slots[i] = port.domain.plan.routes[i].stream.slot;
}

void logEndpoint(const PortPolicy &policy, const Port &port)
{
    kprintf("XGPU XDMA %s active=1 bank=%u asid=%u iova=%llx pa=%llx bytes=%x pages=%lu routes=%u atos-unsupported=%u\n",
            policy.name, policy.bank, port.context.asid, policy.iova, port.dmaPhysical, policy.bytes,
            port.tables.leaf_pages, policy.count, !!(port.domain.plan.id0 & (1u << 26)));
}
} // namespace

int xuanyuan_apps_dma_start(AppsDmaDevice device, uintptr_t smmu, uint64_t physical, uint32_t bytes,
                           AppsDmaEndpoint *endpoint)
{
    const auto &policy = policyFor(device);
    auto &port = portFor(device);
    if (!endpoint || !smmu || !physical || bytes != policy.bytes ||
        (device == AppsDmaDevice::Wifi && physical != AppsDmaReservedBase))
        return ArmSmmu4KArgument;
    if (device == AppsDmaDevice::Ufs) {
#if defined(BH547_UFS_QUEUED_IO)
        if ((physical & (PageBytes - 1)) || physical >= (1ULL << 36) || bytes > (1ULL << 36) - physical ||
            (physical < AppsDmaReservedEnd && physical + bytes > AppsDmaReservedBase))
            return reportFailure(policy, "physical ownership", ArmSmmu4KBadRange);
#elif defined(BH547_UFS_LARGE_IO)
        if (physical != UfsDmaIova) return reportFailure(policy, "physical ownership", ArmSmmu4KBadRange);
#else
        const auto *args = static_cast<const boot_args *>(PE_state.bootArgs);
        if (!args || !ufsDmaInLoadedWindow(physical, bytes, args->physBase, args->memSize, args->topOfKernelData))
            return reportFailure(policy, "physical ownership", ArmSmmu4KBadRange);
#endif
    }

    ConfigurationLease lease;
    if (!lease.owned) return reportFailure(policy, "configuration lock", ArmSmmu4KBusy);
    if (port.domain.phase == DmaPhase::Active) {
        if (reinterpret_cast<uintptr_t>(port.regs.mapping) != smmu || port.dmaPhysical != physical ||
            xuanyuan_apps_dma_faulted(device)) return ArmSmmu4KStateMismatch;
        ArmSmmu4KStreamResult observed;
        auto status = ArmSmmu4KObserveStreams(&port.io, &port.domain.streams, &port.context, &observed);
        if (status != ArmSmmu4KSuccess) return reportFailure(policy, "existing routes", status);
        readEndpoint(policy, port, *endpoint);
        logEndpoint(policy, port);
        return ArmSmmu4KSuccess;
    }
    if (port.domain.phase != DmaPhase::New) return ArmSmmu4KStateMismatch;
    port.regs = {reinterpret_cast<volatile unsigned char *>(smmu), SmmuBytes};
    auto status = ArmSmmu4KBindMmio(&port.regs, &port.io);
    if (status) return reportFailure(policy, "MMIO binding", status);
    status = planDma(port.io, policy.bank, policy.sids, policy.count, port.domain.plan);
    if (status) return reportFailure(policy, "stream plan", status);

    if (!mapTablePool(policy, port))
        return reportFailure(policy, "table pool", ArmSmmu4KBadRange);
    port.config = {device == AppsDmaDevice::Ufs ? UfsDmaInputBits : 32u, 36, policy.tables, bytes / PageBytes};
    constexpr unsigned access = ArmSmmu4KRead | ArmSmmu4KWrite;
    port.dmaPhysical = physical;
    port.dmaRangeCount = 1;
    port.dmaRanges[0] = {policy.iova, physical, bytes, access, 1, 3};
#if defined(BH547_UFS_QUEUED_IO)
    if (device == AppsDmaDevice::Ufs) {
        port.dmaRangeCount = 2;
        // The CPU uses a write-combined mapping for the request list.
        // Descriptors and data that never share a cache line stay cacheable.
        port.dmaRanges[0] = {policy.iova, UfsDmaListPage, PageBytes, access, 0, 3};
        port.dmaRanges[1] = {policy.iova + PageBytes, physical + PageBytes, bytes - PageBytes, access, 1, 3};
    }
#endif
    status = ArmSmmu4KBuild(&port.config, port.dmaRanges, port.dmaRangeCount, port.tableCpu, policy.pages, &port.tables);
    if (status) return reportFailure(policy, "page tables", status);
#if defined(BH547_UFS_BLOCK_MAPPINGS)
    if (device == AppsDmaDevice::Ufs) {
        port.ufsBlocks = coalesceUfsDmaBlocks(port.config, port.dmaRanges[1], port.tableCpu, port.tables);
        if (port.ufsBlocks != UfsDmaBytes / UfsDmaBlockBytes - 1)
            return reportFailure(policy, "UFS aligned block coverage", ArmSmmu4KStateMismatch);
    }
#endif
    publishTables(port.tableCpu, policy.pages * PageBytes);
    port.context = {};
    port.context.lower = &port.config;
    port.context.lower_tables = &port.tables;
    port.context.coherent_walk = 1;
    port.irq = policy.irq;
    // The IRQ cookie and MMIO mapping remain valid for the life of the kernel.
    port.domain.phase = DmaPhase::Quarantined;
    if (!registerFaultHandlers(port)) return reportFailure(policy, "fault IRQ", ArmSmmu4KIoError);
    status = stageFaultRoutes(port.io, port.domain.plan);
    if (status) return reportFailure(policy, "fault routes", status);
    port.domain.phase = DmaPhase::Parked;
    status = activateDma(port.io, port.domain, port.context);
    if (status) return reportFailure(policy, "stage 1 attach", status);
    status = auditContext(policy, port);
    if (status) {
        (void)parkDma(port.io, port.domain, port.context);
        port.domain.phase = DmaPhase::Quarantined;
        return reportFailure(policy, "active tables", status);
    }

#if defined(BH547_UFS_BLOCK_MAPPINGS)
    if (device == AppsDmaDevice::Ufs)
        kprintf("XGPU XDMA ufs audited_l2_blocks=%u block_bytes=%u\n", port.ufsBlocks, UfsDmaBlockBytes);
#endif
    readEndpoint(policy, port, *endpoint);
    logEndpoint(policy, port);
    return ArmSmmu4KSuccess;
}

int xuanyuan_apps_dma_park(AppsDmaDevice device)
{
    auto &port = portFor(device);
    ConfigurationLease lease;
    if (!lease.owned) return ArmSmmu4KBusy;
    auto status = parkDma(port.io, port.domain, port.context);
    kprintf("XGPU XDMA %s park rc=%u bank=%u\n", policyFor(device).name, status, port.domain.plan.bank);
    return status;
}

int xuanyuan_apps_dma_resume(AppsDmaDevice device)
{
    auto &port = portFor(device);
    const auto &policy = policyFor(device);
    ConfigurationLease lease;
    if (!lease.owned) return ArmSmmu4KBusy;
    if (xuanyuan_apps_dma_faulted(device)) return ArmSmmu4KFault;
    auto status = activateDma(port.io, port.domain, port.context);
    if (status) return reportFailure(policy, "reattach", status);
    status = auditContext(policy, port);
    if (status) {
        (void)parkDma(port.io, port.domain, port.context);
        port.domain.phase = DmaPhase::Quarantined;
    }
    kprintf("XGPU XDMA %s reattach rc=%u bank=%u asid=%u\n", policy.name, status, policy.bank, port.context.asid);
    return status;
}

int xuanyuan_apps_dma_quarantine(AppsDmaDevice device)
{
    auto &port = portFor(device);
    const auto &policy = policyFor(device);
    ConfigurationLease lease;
    if (!lease.owned) return reportFailure(policy, "quarantine lock", ArmSmmu4KBusy);
    ArmSmmu4KStatus status;
    if (port.domain.phase == DmaPhase::Parked) {
        port.domain.phase = DmaPhase::Quarantined;
        const auto &streams = port.domain.streams;
        ArmSmmu4KStreamResult observed;
        status = ArmSmmu4KCheckFaultedStreams(&port.io, streams.streams, streams.count, policy.bank, &observed);
    } else {
        status = quarantineActiveDma(port.io, port.domain);
    }
    kprintf("XGPU XDMA %s quarantine rc=%u bank=%u\n", policy.name, status, policy.bank);
    return status;
}

bool xuanyuan_apps_dma_faulted(AppsDmaDevice device)
{
    auto &port = portFor(device);
    return __atomic_load_n(&globalFault, __ATOMIC_ACQUIRE) || __atomic_load_n(&port.fault, __ATOMIC_ACQUIRE);
}

bool xuanyuan_apps_dma_guard_fault(AppsDmaDevice device)
{
    auto &port = portFor(device);
    if (port.domain.phase != DmaPhase::Active && port.domain.phase != DmaPhase::Parked) return false;
    const uint32_t latched = __atomic_load_n(&port.fault, __ATOMIC_ACQUIRE);
    if ((latched & IndividualFaults) != TranslationFault || __atomic_load_n(&globalFault, __ATOMIC_ACQUIRE)) return false;
    const uint64_t latchedFar = __atomic_load_n(&port.far, __ATOMIC_RELAXED);
    uint32_t status, global, source, syndrome;
    uint64_t far;
    const auto &io = port.io;
    const unsigned cb = port.domain.plan.context;
    const unsigned bank = port.domain.plan.bank;
    if (io.read32(io.cookie, 0x48, &global) || io.read32(io.cookie, cb + 0x58, &status) ||
        io.read64(io.cookie, cb + 0x60, &far) || io.read32(io.cookie, cb + 0x68, &syndrome) ||
        io.read32(io.cookie, 0x1400 + 4u * bank, &source)) return false;
    const auto &policy = policyFor(device);
    const unsigned sid = source & 0x7fffu;
    const bool owned = sid == policy.sids[0] || (policy.count == 2 && sid == policy.sids[1]);
    const bool deviceWrite = (syndrome & 0x10) != 0;
    const bool verified = !global && (status & IndividualFaults) == TranslationFault &&
                          deviceWrite == (device == AppsDmaDevice::Ufs) &&
                          owned && latchedFar == far && far >= AppsDmaGuard && far < AppsDmaReservedEnd;
    kprintf("XGPU XDMA %s guard-irq verified=%u bank=%u sid=%x fsr=%x far=%llx syndrome=%x global=%x\n",
            policy.name, verified, bank, sid, status, far, syndrome, global);
    return verified;
}

int xuanyuan_apps_dma_ack_guard_fault(AppsDmaDevice device)
{
    auto &port = portFor(device);
    ConfigurationLease lease;
    if (!lease.owned) return ArmSmmu4KBusy;
    // Called only after the driver's hardware reset. Both stream and bank
    // were disabled and the bank's TLB synchronized when it was parked.
    if (port.domain.phase != DmaPhase::Parked || !xuanyuan_apps_dma_guard_fault(device))
        return ArmSmmu4KStateMismatch;
    uint32_t status;
    const auto &io = port.io;
    const unsigned reg = port.domain.plan.context + 0x58;
    // Keep the software fault until the SMMU is clear and IRQ unmask succeeds.
    if (io.read32(io.cookie, reg, &status) || (status & IndividualFaults) != TranslationFault ||
        io.write32(io.cookie, reg, status & ContextFault) ||
        io.barrier(io.cookie) || io.read32(io.cookie, reg, &status) || (status & ContextFault) ||
        armcpu_spi_mask(port.irq, false) != kIOReturnSuccess) {
        port.domain.phase = DmaPhase::Quarantined;
        return ArmSmmu4KIoError;
    }
    __atomic_store_n(&port.fault, 0u, __ATOMIC_RELEASE);
    return ArmSmmu4KSuccess;
}
