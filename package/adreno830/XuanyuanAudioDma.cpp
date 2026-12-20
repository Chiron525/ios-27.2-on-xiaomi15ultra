// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <sys/systm.h>

#include "ArmSmmu4KMmio.h"
#include "ArmSmmu4KTableMemory.h"
#include "XuanyuanAudioDma.h"
#include "XuanyuanAudioSmmu.h"
#include "XuanyuanPlayback.h"

extern "C" {
int sm8750_smmu_configuration_take(uint32_t);
int sm8750_smmu_configuration_give(uint32_t);
IOReturn armcpu_spi_share(uint32_t, void (*)(void *), void *);
IOReturn armcpu_spi_mask(uint32_t, bool);
}

namespace {
using namespace XuanyuanAudioSmmu;

// The stock audio-ion masks are <0x1001 0x80> and <0x1041 0x20>.
constexpr uint16_t kStreams[] = {0x1001, 0x1081, 0x1041, 0x1061};
constexpr uint64_t kAppsSmmu = 0x15000000;
constexpr unsigned kSmmuBytes = 0x100000, kBank = 80, kIrq = 450;
constexpr unsigned kPage = 4096, kTablePages = 4, kTableBytes = kTablePages * kPage;
// This 48 KiB IOVA starts in the UEFI-reserved PCIe interval after the
// accepted Wi-Fi aperture and UFS tables. The allocated PCM pages live in XNU RAM.
constexpr uint64_t kIova = 0xeb680000, kAddress = (1ull << 32) | kIova;
constexpr unsigned kControlBytes = 16 * 1024;
constexpr uint32_t kIrqEnabled = 1, kIrqInHandler = 2;
constexpr uint32_t kOwner = 0x58415544; // XAUD
static_assert(sizeof(kStreams) / sizeof(kStreams[0]) == MaxStreams);
static_assert((kIova & (kPage - 1)) == 0 && kIova >= 0xeb600000 && kIova + XuanyuanAudioDmaTotalBytes <= 0xeb7c0000);
static_assert((kIova >> 21) == ((kIova + XuanyuanAudioDmaTotalBytes - 1) >> 21));

struct Port {
    DmaDomain domain;
    ArmSmmu4KMmio regs;
    ArmSmmu4KIo io;
    ArmSmmu4KConfig config;
    ArmSmmu4KResult tables;
    ArmSmmu4KRange ranges[3];
    ArmSmmu4KContextConfig context;
    IOMemoryMap *map;
    IOBufferMemoryDescriptor *pcm, *table;
    uint8_t *buffer;
    uint32_t fault;
    uint32_t lastRc;
    uint64_t far;
    uint32_t irqState;
    uint32_t activeUsers; // Owned by the ADSP thread along with the graph lifecycle.
    bool irqInstalled;
} port;

class Lease {
public:
    Lease()
    {
        for (unsigned i = 0; i < 10000; ++i) {
            if (!sm8750_smmu_configuration_take(kOwner)) {
                held = true;
                break;
            }
            IODelay(1);
        }
    }
    ~Lease()
    {
        if (held && sm8750_smmu_configuration_give(kOwner))
            kprintf("XGPU XADSP DMA lost configuration lease\n");
    }
    bool held = false;
};

int report(const char *phase, ArmSmmu4KStatus status)
{
    __atomic_store_n(&port.lastRc, status, __ATOMIC_RELAXED);
    kprintf("XGPU XADSP DMA phase=%s rc=%u\n", phase, status);
    return status;
}

void clean(const void *buffer, size_t length)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15u);
    const uintptr_t start = reinterpret_cast<uintptr_t>(buffer);
    for (uintptr_t p = start & ~(line - 1); p < start + length; p += line)
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

void onFault(void *)
{
    uint32_t enabled = kIrqEnabled;
    if (!__atomic_compare_exchange_n(&port.irqState, &enabled, kIrqEnabled | kIrqInHandler,
                                     false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    const unsigned cb = port.domain.plan.context;
    uint32_t fsr = 0;
    if (cb && !port.io.read32(port.io.cookie, cb + 0x58, &fsr) && (fsr & ContextFault)) {
        uint64_t addr = 0;
        (void)port.io.read64(port.io.cookie, cb + 0x60, &addr);
        __atomic_store_n(&port.far, addr, __ATOMIC_RELAXED);
        __atomic_store_n(&port.fault, fsr, __ATOMIC_RELEASE);
        (void)armcpu_spi_mask(kIrq, true);
    }
    __atomic_fetch_and(&port.irqState, ~kIrqInHandler, __ATOMIC_RELEASE);
}

void releaseBuffer(IOBufferMemoryDescriptor *&buffer)
{
    if (!buffer) return;
    buffer->complete();
    buffer->release();
    buffer = nullptr;
}

void releaseMemory()
{
    releaseBuffer(port.pcm);
    releaseBuffer(port.table);
    port.buffer = nullptr;
    if (port.map) {
        port.map->release();
        port.map = nullptr;
    }
}

IOBufferMemoryDescriptor *allocate(uint32_t bytes, uint64_t &physical)
{
    constexpr uint64_t limit = 1ull << 36;
    constexpr auto flags = IOOptionBits(kIODirectionInOut) | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone;
    auto *descriptor = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, flags, bytes, (limit - 1) & ~(kPage - 1ull));
    if (!descriptor) return nullptr;
    if (descriptor->prepare() != kIOReturnSuccess) {
        descriptor->release();
        return nullptr;
    }
    IOByteCount contiguous = 0;
    const uint64_t pa = descriptor->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    if (!pa || (pa & (kPage - 1)) || pa >= limit || bytes > limit - pa ||
        contiguous < bytes || !descriptor->getBytesNoCopy()) {
        releaseBuffer(descriptor);
        return nullptr;
    }
    physical = pa;
    return descriptor;
}

ArmSmmu4KStatus buildTables()
{
    uint64_t pcmPa = 0, tablePa = 0;
    port.pcm = allocate(XuanyuanAudioDmaTotalBytes, pcmPa);
    port.table = allocate(kTableBytes, tablePa);
    if (!port.pcm || !port.table) return ArmSmmu4KCapacity;
    port.buffer = static_cast<uint8_t *>(port.pcm->getBytesNoCopy());
    auto *table = static_cast<uint64_t *>(port.table->getBytesNoCopy());
    bzero(port.buffer, XuanyuanAudioDmaTotalBytes);
    clean(port.buffer, XuanyuanAudioDmaTotalBytes);
    port.ranges[0] = {kIova, pcmPa, kControlBytes, ArmSmmu4KRead | ArmSmmu4KWrite, 1, 3};
    port.ranges[1] = {kIova + kControlBytes, pcmPa + kControlBytes,
                     XuanyuanPlaybackBytes - kControlBytes, ArmSmmu4KRead, 1, 3};
    port.ranges[2] = {kIova + XuanyuanMicDmaOffset, pcmPa + XuanyuanMicDmaOffset,
                      XuanyuanMicDmaBytes, ArmSmmu4KRead | ArmSmmu4KWrite, 1, 3};
    port.config = {32, 36, tablePa, XuanyuanAudioDmaTotalBytes / kPage};
    auto status = ArmSmmu4KBuild(&port.config, port.ranges, 3, table, kTablePages, &port.tables);
    if (status) return status;
    clean(table, kTableBytes);
    port.context = {};
    port.context.lower = &port.config;
    port.context.lower_tables = &port.tables;
    port.context.coherent_walk = 1;
    return ArmSmmu4KSuccess;
}

ArmSmmu4KStatus verifyTables()
{
    const auto *table = static_cast<const uint64_t *>(port.table->getBytesNoCopy());
    ArmSmmu4KTableMemory memory = {1, {{table, port.config.table_physical, kTablePages}, {}}};
    unsigned char visited[kTablePages] = {};
    const ArmSmmu4KAuditRegion region = {port.ranges, 3, kTablePages, kTableBytes / sizeof(uint64_t), visited, kTablePages};
    ArmSmmu4KAuditConfig audit = {{}, &region, nullptr};
    auto status = ArmSmmu4KBindTableMemory(&memory, &audit.io);
    if (status) return status;
    ArmSmmu4KAuditResult result = {};
    status = ArmSmmu4KObserveAuditedContext(&port.io, kBank, &port.context, &audit, &result);
    if (status) return status;
    return result.complete && result.lower.leaf_pages == XuanyuanAudioDmaTotalBytes / kPage ?
           ArmSmmu4KSuccess : ArmSmmu4KStateMismatch;
}

void disableFaultIrq()
{
    __atomic_fetch_and(&port.irqState, ~kIrqEnabled, __ATOMIC_ACQ_REL);
    if (port.irqInstalled) (void)armcpu_spi_mask(kIrq, true);
    while (__atomic_load_n(&port.irqState, __ATOMIC_ACQUIRE) & kIrqInHandler) IODelay(1);
}

int enableFaultIrq()
{
    __atomic_store_n(&port.irqState, kIrqEnabled, __ATOMIC_RELEASE);
    if (!armcpu_spi_mask(kIrq, false)) return 0;
    disableFaultIrq();
    return report("irq", ArmSmmu4KIoError);
}
}

int xuanyuan_audio_dma_prepare(XuanyuanAudioDmaBuffer &out)
{
    out = {};
    if (port.map || port.domain.phase != DmaPhase::New) return report("reuse", ArmSmmu4KBusy);
    auto *regs = IODeviceMemory::withRange(kAppsSmmu, kSmmuBytes);
    port.map = regs ? regs->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (regs) regs->release();
    if (!port.map) return report("map-registers", ArmSmmu4KIoError);
    port.regs = {reinterpret_cast<volatile unsigned char *>(port.map->getVirtualAddress()), kSmmuBytes};
    auto status = ArmSmmu4KBindMmio(&port.regs, &port.io);
    if (!status) status = buildTables();
    if (status) {
        releaseMemory();
        return report("buffers", status);
    }
    out = {port.buffer, kAddress};
    return 0;
}

int xuanyuan_audio_dma_start()
{
    if (port.activeUsers) {
        if (port.activeUsers == UINT32_MAX || port.domain.phase != DmaPhase::Active ||
            xuanyuan_audio_dma_faulted() ||
            !(__atomic_load_n(&port.irqState, __ATOMIC_ACQUIRE) & kIrqEnabled))
            return report("share-state", ArmSmmu4KBusy);
        ++port.activeUsers;
        return 0;
    }
    if (!port.pcm || xuanyuan_audio_dma_faulted() ||
        (__atomic_load_n(&port.irqState, __ATOMIC_ACQUIRE) & kIrqEnabled))
        return report("attach-state", ArmSmmu4KBusy);

    if (port.domain.phase == DmaPhase::Active) {
        const int rc = enableFaultIrq();
        if (!rc) {
            port.activeUsers = 1;
            kprintf("XGPU XADSP DMA reuse bank=%u asid=%u\n", kBank, port.context.asid);
        }
        return rc;
    }
    if (port.domain.phase != DmaPhase::New) return report("attach-state", ArmSmmu4KBusy);

    Lease lease;
    if (!lease.held) return report("lease", ArmSmmu4KBusy);
    auto status = planDma(port.io, kBank, kStreams, MaxStreams, port.domain.plan);
    if (!status && !port.irqInstalled) {
        status = armcpu_spi_share(kIrq, onFault, nullptr) ? ArmSmmu4KIoError : ArmSmmu4KSuccess;
        port.irqInstalled = !status;
    }
    if (status) return report("preflight", status);
    __atomic_store_n(&port.fault, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&port.far, 0, __ATOMIC_RELAXED);

    port.domain.phase = DmaPhase::Quarantined;
    status = stageFaultRoutes(port.io, port.domain.plan);
    if (status) return report("stage-routes", status);
    port.domain.phase = DmaPhase::Parked;
    status = activateDma(port.io, port.domain, port.context);
    if (status) return report("attach-routes", status);
    status = verifyTables();
    if (status) {
        port.domain.phase = DmaPhase::Quarantined;
        return report("audit-tables", status);
    }
    if (const int rc = enableFaultIrq()) return rc;
    port.activeUsers = 1;
    kprintf("XGPU XADSP DMA active bank=%u asid=%u iova=%llx pages=%zu streams=%u\n",
        kBank, port.context.asid, kIova, port.tables.leaf_pages, port.domain.plan.count);
    return 0;
}

uint32_t xuanyuan_audio_dma_last_rc()
{
    return __atomic_load_n(&port.lastRc, __ATOMIC_RELAXED);
}

bool xuanyuan_audio_dma_faulted()
{
    return __atomic_load_n(&port.fault, __ATOMIC_ACQUIRE) != 0;
}

int xuanyuan_audio_dma_publish(uint32_t offset, uint32_t bytes)
{
    if (port.domain.phase != DmaPhase::Active || xuanyuan_audio_dma_faulted() ||
        !(__atomic_load_n(&port.irqState, __ATOMIC_ACQUIRE) & kIrqEnabled) ||
        offset >= XuanyuanPlaybackBytes || !bytes || bytes > XuanyuanPlaybackBytes - offset) return -1;
    clean(port.buffer + offset, bytes);
    return 0;
}

int xuanyuan_audio_dma_invalidate(uint32_t offset, uint32_t bytes)
{
    if (port.domain.phase != DmaPhase::Active || xuanyuan_audio_dma_faulted() ||
        !(__atomic_load_n(&port.irqState, __ATOMIC_ACQUIRE) & kIrqEnabled) ||
        offset >= XuanyuanAudioDmaTotalBytes || !bytes || bytes > XuanyuanAudioDmaTotalBytes - offset)
        return -1;
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15u);
    const uintptr_t start = reinterpret_cast<uintptr_t>(port.buffer + offset);
    for (uintptr_t p = start & ~(line - 1); p < start + bytes; p += line)
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}

int xuanyuan_audio_dma_stop(bool graphDrained, bool dspAvailable)
{
    if (port.activeUsers > 1 && graphDrained && dspAvailable && !xuanyuan_audio_dma_faulted()) {
        --port.activeUsers;
        return 0;
    }
    port.activeUsers = 0;
    disableFaultIrq();
    const uint32_t fault = __atomic_load_n(&port.fault, __ATOMIC_ACQUIRE);
    if (fault) kprintf("XGPU XADSP DMA fault fsr=%08x far=%llx\n", fault, __atomic_load_n(&port.far, __ATOMIC_RELAXED));
    if (port.domain.phase == DmaPhase::New) return 0;
    if (!dspAvailable || !graphDrained || fault || port.domain.phase != DmaPhase::Active) {
        // Keep resources pinned if the DSP may still hold references.
        port.domain.phase = DmaPhase::Quarantined;
        return report("retain-resources", ArmSmmu4KStateMismatch);
    }
    // DSP UNMAP ends this graph's use of the buffer. The APPS SMMU routes and
    // their backing pages belong to the driver until the temporary boot ends.
    return report("idle", ArmSmmu4KSuccess);
}

void xuanyuan_audio_dma_close()
{
    port.activeUsers = 0;
    disableFaultIrq();
    if (port.domain.phase == DmaPhase::New) {
        releaseMemory();
        return;
    }
    report("hold-until-reset", ArmSmmu4KSuccess);
}
