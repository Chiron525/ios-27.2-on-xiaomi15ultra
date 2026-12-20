// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#include "Adreno830Device.h"
#include "ArmSmmu4K.h"
#include "ArmSmmu4KContext.h"
#include "QcomBaseband.h"
#include "XuanyuanModemIpa.h"
#include "XuanyuanModemIpaProtocol.h"

extern "C" int sm8750_smmu_configuration_take(uint32_t);
extern "C" int sm8750_smmu_configuration_give(uint32_t);
extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_mask_owned(uint32_t);
extern "C" IOReturn armcpu_spi_unmask_owned(uint32_t);

namespace {
constexpr uint32_t kIpaPa = 0x03f40000, kIpaBytes = 0x10000;
constexpr uint32_t kSramPa = 0x03f50000, kSramBytes = 0x5000;
constexpr uint32_t kGsiPa = 0x03e04000, kGsiBytes = 0xfc000;
constexpr uint32_t kSmmuPa = 0x15000000, kSmmuBytes = 0x100000;
constexpr uint32_t kImem = 0x14683000, kImemBytes = 0x2000;
constexpr uint32_t kIpaIntid = 32 + 655, kGsiIntid = 32 + 432;
constexpr uint32_t kSmmuOwner = 0x49504120, kPage = 0x1000;
constexpr uint32_t kIova = 0x20000000, kIovaEnd = 0x40000000;
constexpr uint32_t kRxBytes = 8192, kTxBytes = 4096;
constexpr uint16_t kLanRxSlots = 16, kWanRxSlots = 128, kTxSlots = 64;
constexpr uint8_t kCmd = 0, kLan = 1, kTx = 2, kRx = 3;
constexpr uint8_t kWanTxEp = 2, kModemStatusEp = 22;
constexpr uint32_t kIpaIrqStatus = 0xc008, kIpaIrqEnable = 0xc00c, kIpaIrqClear = 0xc010;
constexpr uint32_t kUcInterrupt = 1u << 2, kUcEvent = 1u << 3;
constexpr uint32_t kGsiStatus = 0x25000, kGsiChannelCmd = 0x25008, kGsiEventCmd = 0x25010;
constexpr uint32_t kGsiIrqTypeMask = 0x25088, kGsiIeobStatus = 0x250a8;
constexpr uint32_t kGsiIeobMask = 0x250ac, kGsiIeobClear = 0x250b0;
constexpr uint32_t kGsiError = 0x25240, kGsiErrorClear = 0x25244;
constexpr uint32_t kCbFault = 0xc00001fe;
constexpr unsigned kSmmuPollInterval = 500;
constexpr size_t kIpaSummaryBytes = 768;
constexpr uint32_t kTresBytes = 16;
constexpr uint32_t kFilterMask = 0x94feu;
constexpr unsigned kFilterEntries = __builtin_popcount(kFilterMask);
constexpr uint32_t kFilterTxSlot = (__builtin_popcount(kFilterMask & ((1u << kWanTxEp) - 1)) + 1) * 8;
static_assert((kFilterMask & (1u << kWanTxEp)) && kFilterEntries == 10 && kFilterTxSlot == 16);

struct Mapping {
    IOMemoryMap *map;
    volatile uint8_t *base;

    bool open(uint32_t pa, uint32_t length)
    {
        auto *memory = IODeviceMemory::withRange(pa, length);
        if (!memory) return false;
        map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        base = map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;
        return base;
    }

    void close()
    {
        if (map) map->release();
        *this = {};
    }

    uint32_t read(uint32_t off) const
    {
        return *reinterpret_cast<volatile uint32_t *>(base + off);
    }

    void write(uint32_t off, uint32_t value) const
    {
        *reinterpret_cast<volatile uint32_t *>(base + off) = value;
        __asm__ volatile("dsb oshst" ::: "memory");
    }
};

void clean(const void *ptr, uint32_t length)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const unsigned step = 4u << ((ctr >> 16) & 15);
    const auto start = reinterpret_cast<uintptr_t>(ptr);
    __asm__ volatile("dsb ishst" ::: "memory");
    for (auto at = start & ~(uintptr_t(step) - 1); at < start + length; at += step)
        __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

void cleanInvalidate(const void *ptr, uint32_t length)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const unsigned step = 4u << ((ctr >> 16) & 15);
    const auto start = reinterpret_cast<uintptr_t>(ptr);
    __asm__ volatile("dsb ishst" ::: "memory");
    for (auto at = start & ~(uintptr_t(step) - 1); at < start + length; at += step)
        __asm__ volatile("dc civac, %0" :: "r"(at) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

struct Dma {
    IOBufferMemoryDescriptor *owner;
    uint8_t *data;
    uint64_t pa;
    uint32_t iova, bytes;
    bool prepared;

    bool open(uint32_t length, uint32_t addr)
    {
        owner = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
            IOOptionBits(kIODirectionInOut) | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone,
            length, kPage);
        if (!owner) return false;
        prepared = owner->prepare(kIODirectionInOut) == kIOReturnSuccess;
        if (!prepared) return false;
        IOByteCount segment = 0;
        pa = owner->getPhysicalSegment(0, &segment, kIOMemoryMapperNone);
        data = static_cast<uint8_t *>(owner->getBytesNoCopy());
        bytes = length;
        iova = addr;
        if (!data || segment < length || (pa & (kPage - 1)) || !pa || pa >= (1ull << 36) ||
            length > (1ull << 36) - pa) return false;
        bzero(data, length);
        cleanInvalidate(data, length);
        return true;
    }

    void close()
    {
        if (owner) {
            if (prepared) owner->complete(kIODirectionInOut);
            owner->release();
        }
        *this = {};
    }
};

struct Tre { uint64_t address; uint16_t length, reserved; uint32_t flags; };
struct Event { uint64_t tre; uint16_t length; uint8_t reserved, code; uint16_t reserved2; uint8_t type, channel; };
static_assert(sizeof(Tre) == kTresBytes && sizeof(Event) == kTresBytes);

struct ChannelSpec { uint8_t channel, ep; uint16_t count, poolSlots; uint32_t slotBytes; bool toIpa; };
constexpr ChannelSpec kChannels[] = {
    {12, 14, 256, 0, 0, true},  // AP_COMMAND_TX
    {14, 17, 256, kLanRxSlots, kRxBytes, false}, // AP_LAN_RX
    {11, kWanTxEp, 512, kTxSlots, kTxBytes, true},  // AP_MODEM_TX
    {1, 24, 256, kWanRxSlots, kRxBytes, false},  // AP_MODEM_RX
};
struct Channel {
    Dma tre, event, pool;
    uint16_t producer, consumer, eventConsumer, pending;
    uint16_t descriptors[512];
    uint64_t txBusy;
    bool eventOwned, channelOwned;
};

struct Bank {
    uint16_t streams[2];
    uint32_t context, index, asid, smmuId, slotsTouched;
    bool programmed;
};

struct Diagnostics {
    uint32_t pas, smmuCb, smmuOk, gsiOk, ucOk, smpIn, smpOut, qmiStage, ready, qmapVer, dpm, wda, pdp;
    uint32_t flavor, sram, hw2, hw4;
    uint32_t gsiErr, gsiErrCnt, fltrCnt, qmiRx;
    uint32_t evPtrErr, gsiNote, popErr, coalesced;
    uint32_t badEvLogged, badIx, badCh, badType, badCode, badLen, badIdx, badCons, badPend;
    uint64_t txOk, txErr, rxOk, rxDrop, rxBytes, txBytes, irqIpa, irqGsi;
    int32_t lastErr;
    const char *failStep;
};
struct QmiHandshake {
    uint32_t node, port, indNode, indPort;
    uint16_t transaction, noticeTransaction, polls;
    uint8_t attempts;
    bool sent, ack, pending, driverDone, subscribed, indicated;
};

struct Ipa {
    XuanyuanIpaOps ops;
    Mapping ipa, sram, gsi, smmu;
    Dma tables, scratch;
    Channel channels[4];
    Bank bank;
    QmiHandshake qmi;
    uint64_t statsPa;
    uint32_t sramBase, sramEnd, ip0, irqPending[2];
    uint32_t txVersion, rxVersion, smmuPolls;
    uint16_t txLengths[kTxSlots];
    uint8_t pausedMux, filterBank4, filterBank6;
    bool clock, pasClaimed, active, wan, workerRunning;
    bool irqAttached[2];
};
Ipa gIpa;
Diagnostics gStats;
// Shared by the modem worker and ifnet output. Output never waits, allocates or sleeps.
uint32_t gTxOwner;

template<typename T> T load(const T &value) { return __atomic_load_n(&value, __ATOMIC_ACQUIRE); }
template<typename T, typename V> void publish(T &value, V input)
{
    __atomic_store_n(&value, static_cast<T>(input), __ATOMIC_RELEASE);
}
template<typename T> void count(T &value, uint64_t amount = 1)
{
    __atomic_fetch_add(&value, static_cast<T>(amount), __ATOMIC_RELAXED);
}

enum : uint32_t { kBadEventEmpty, kBadEventWriting, kBadEventReady };

void recordBadEvent(unsigned ix, const Event &event, uint16_t index, uint16_t consumer, uint16_t pending)
{
    uint32_t expected = kBadEventEmpty;
    if (!__atomic_compare_exchange_n(&gStats.badEvLogged, &expected, kBadEventWriting, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    publish(gStats.badIx, ix);
    publish(gStats.badCh, event.channel);
    publish(gStats.badType, event.type);
    publish(gStats.badCode, event.code);
    publish(gStats.badLen, event.length);
    publish(gStats.badIdx, index);
    publish(gStats.badCons, consumer);
    publish(gStats.badPend, pending);
    publish(gStats.badEvLogged, kBadEventReady);
}

void recordFailure(const char *step, int rc)
{
    publish(gStats.failStep, step);
    publish(gStats.lastErr, rc);
}

bool tryTxLock() { return !__atomic_exchange_n(&gTxOwner, 1u, __ATOMIC_ACQUIRE); }
void unlockTx() { publish(gTxOwner, 0); }

int voteClocks(Ipa &d)
{
    const auto *db = adreno830_cmd_db();
    const auto *io = adreno830_drv2_io();
    if (!db || !io) return ENXIO;
    uint32_t unit = 0;
    uint16_t width = 0;
    uint8_t vcd = 0;
    Sm8750RpmhCmd commands[2] = {};
    Sm8750CmdDbEntry cn0 = {};
    if (Sm8750CmdDbFind(db, "CN0", Sm8750CmdDbSlaveBcm, &cn0)) return ENXIO;
    if (Sm8750CmdDbBcm(db, "IP0", &d.ip0, &unit, &width, &vcd)) return ENXIO;
    if (!unit) return EFTYPE;
    const uint32_t khz = 120000;
    const uint32_t vote = (khz + uint64_t(unit) - 1) / unit;
    if (!vote || vote > Sm8750RpmhBcmVoteMask) return ERANGE;
    commands[0] = {cn0.addr, Sm8750RpmhCn0On};
    commands[1] = {d.ip0, Sm8750BcmCommand(1, 1, 0, vote)};
    Sm8750RpmhResult result = {};
    return Sm8750RpmhWriteActive(io, commands, 2, 3, &result) ? EIO : 0;
}

bool takeSmmu()
{
    for (unsigned attempt = 0; attempt < 80; ++attempt) {
        if (!sm8750_smmu_configuration_take(kSmmuOwner)) return true;
        IOSleep(1);
    }
    return false;
}

bool giveSmmu()
{
    return sm8750_smmu_configuration_give(kSmmuOwner) == 0;
}

uint32_t smrOffset(unsigned slot) { return 0x800 + 4 * slot; }
uint32_t s2crOffset(unsigned slot) { return 0xc00 + 4 * slot; }
uint32_t cbOffset(uint32_t id1, uint32_t bank)
{
    const uint32_t page = id1 & (1u << 31) ? 0x10000 : kPage;
    return (bank + (2u << ((id1 >> 28) & 7))) * page;
}

void contextWrite64(const Mapping &m, unsigned off, uint64_t value)
{
    *reinterpret_cast<volatile uint64_t *>(m.base + off) = value;
    __asm__ volatile("dsb oshst" ::: "memory");
}

uint64_t contextRead64(const Mapping &m, unsigned off)
{
    return *reinterpret_cast<const volatile uint64_t *>(m.base + off);
}

bool syncSmmu(Ipa &d)
{
    const auto &m = d.smmu;
    m.write(d.bank.context + 0x610, d.bank.asid);
    m.write(d.bank.context + 0x7f0, 1);
    for (unsigned poll = 0; poll < 1000; ++poll) {
        if (!(m.read(d.bank.context + 0x7f4) & 1)) return true;
        IODelay(2);
    }
    return false;
}

constexpr uint16_t kSids[] = {0x4a0, 0x4a2};

bool restoreSmmuLocked(Ipa &d)
{
    auto &b = d.bank;
    const auto &m = d.smmu;
    if (!b.programmed) return true;

    constexpr uint32_t kS2crFault = 2u << 16;
    const bool extended = b.smmuId & (1u << 8);
    bool matches = true;
    for (unsigned i = 0; i < b.slotsTouched; ++i) {
        const auto slot = b.streams[i];
        if (extended) m.write(s2crOffset(slot), kS2crFault);
        else m.write(smrOffset(slot), 0);
        const uint32_t status = m.read(extended ? s2crOffset(slot) : smrOffset(slot));
        if (status & (extended ? 1u << 10 : 1u << 31)) matches = false;
    }
    if (!matches) return false;
    // Stale firmware S2CR values can be rejected by QHEE even with matching disabled.
    if (!extended) {
        for (unsigned i = 0; i < b.slotsTouched; ++i)
            m.write(s2crOffset(b.streams[i]), kS2crFault);
    }
    m.write(b.context, 0);
    if ((m.read(b.context) & 1) || !syncSmmu(d)) return false;

    // Leave the bank disabled and retain the programmed CBAR and CBA2R.
    contextWrite64(m, b.context + 0x20, 0); // TTBR0
    contextWrite64(m, b.context + 0x28, 0); // TTBR1
    m.write(b.context + 0x30, 0);         // TCR
    m.write(b.context + 0x10, 0);         // TCR2
    m.write(b.context + 0x38, 0);         // MAIR0
    m.write(b.context + 0x3c, 0);         // MAIR1
    b.slotsTouched = 0;
    b.programmed = false;
    return true;
}

int programSmmuLocked(Ipa &d, const ArmSmmu4KConfig &config, const ArmSmmu4KResult &built)
{
    auto &b = d.bank;
    const auto &m = d.smmu;
    const auto id0 = m.read(0x20), id1 = m.read(0x24), id2 = m.read(0x28);
    const auto scr0 = m.read(0);
    const unsigned streamCount = id0 & 0xffu, banks = id1 & 0xffu, s2 = (id1 >> 16) & 0xffu;
    unsigned found = 0, bank = banks, asid = 0;
    const auto fail = [&](const char *step, int rc) {
        kprintf("XGPU XBB IPA SMMU step=%s rc=%d id0=%x id1=%x scr0=%x found=%u bank=%u asid=%u\n",
                step, rc, id0, id1, scr0, found, bank, asid);
        return rc;
    };
    if (id0 == UINT32_MAX || id1 == UINT32_MAX || !(id0 & (1u << 27)) || (scr0 & 1))
        return fail("smmu-id", ENXIO);
    const bool extended = scr0 & (1u << 3);
    if (extended != bool(id0 & (1u << 8)) || banks < 4 || banks > 128 || streamCount < 2)
        return fail("smmu-layout", ENXIO);
    const unsigned sidMask = extended ? 0xffffu : (1u << ((id0 >> 9) & 15)) - 1;
    if ((kSids[0] | kSids[1]) & ~sidMask) return fail("sid-width", ENXIO);

    bool used[128] = {}, usedAsid[256] = {};
    for (unsigned i = 0; i < streamCount; ++i) {
        const auto smr = m.read(smrOffset(i)), s2cr = m.read(s2crOffset(i));
        const bool valid = extended ? (s2cr & (1u << 10)) : (smr & (1u << 31));
        if (!valid) {
            if (found < 2 && ((s2cr >> 16) & 3u) != 3u)
                b.streams[found++] = static_cast<uint16_t>(i);
            continue;
        }
        const auto mask = (smr >> 16) & (extended ? 0xffffu : 0x7fffu);
        for (auto sid : kSids) if (!((smr ^ sid) & sidMask & ~mask)) return fail("sid-in-use", EBUSY);
        const auto cb = s2cr & 0xff;
        if (cb < banks) used[cb] = true;
    }
    if (found != 2) return fail("smr-slots", ENOSPC);

    const uint32_t gr1 = id1 & (1u << 31) ? 0x10000 : kPage;
    for (unsigned index = 0; index < banks; ++index) {
        const auto base = cbOffset(id1, index);
        if (base > kSmmuBytes - gr1 || !(m.read(base) & 1u)) continue;
        const auto cba2r = m.read(gr1 + 0x800 + 4 * index);
        if (cba2r & 1u) {
            const auto asid0 = (contextRead64(m, base + 0x20) >> 48) & 0xffu;
            const auto asid1 = (contextRead64(m, base + 0x28) >> 48) & 0xffu;
            if (asid0) usedAsid[asid0] = true;
            if (asid1) usedAsid[asid1] = true;
        } else {
            const auto contextId = m.read(base + 0x34) & 0xffu;
            if (contextId) usedAsid[contextId] = true;
        }
    }
    asid = 255;
    while (asid && usedAsid[asid]) --asid;
    if (!asid) return fail("asid", ENOSPC);

    // Reserve the last bank for shared bypass, bank 5 for Touch, and bank 80 for Audio.
    for (unsigned next = banks - 1; next > s2;) {
        const unsigned index = --next;
        const auto base = cbOffset(id1, index);
        if (index == 5 || index == 80 || used[index] || base > kSmmuBytes - gr1) continue;
        const auto cbar = m.read(gr1 + 4 * index);
        if ((m.read(base) & 1u) || ((cbar >> 16) & 3u) == 3u ||
            (m.read(base + 0x58) & kCbFault)) continue;
        bank = index;
        b.context = base;
        break;
    }
    if (bank == banks) return fail("context-bank", ENOSPC);
    b.index = bank;
    b.asid = asid;
    b.smmuId = id0;

    ArmSmmu4KContextConfig context = {};
    context.lower = &config;
    context.lower_tables = &built;
    context.id0 = id0;
    context.id2 = id2;
    context.asid = b.asid;
    context.coherent_walk = 1;
    ArmSmmu4KContextImage image = {};
    if (ArmSmmu4KEncodeContext(&context, &image) != ArmSmmu4KSuccess) return fail("context-encode", ENOTSUP);

    b.programmed = true;
    m.write(gr1 + 0x800 + 4 * b.index, image.cba2r);
    m.write(gr1 + 4 * b.index, image.cbar);
    m.write(b.context + 0x10, image.tcr2);
    contextWrite64(m, b.context + 0x20, image.ttbr0);
    contextWrite64(m, b.context + 0x28, image.ttbr1);
    m.write(b.context + 0x30, image.tcr);
    // Attribute 0 is device memory for IMEM and the uncached SMEM interface.
    const auto mair0 = (image.mair0 & ~0xffu) | 4;
    m.write(b.context + 0x38, mair0);
    m.write(b.context + 0x3c, image.mair1);
    if (m.read(gr1 + 0x800 + 4 * b.index) != image.cba2r ||
        (m.read(gr1 + 4 * b.index) & 0x30000) != 0x10000 ||
        (m.read(b.context + 0x10) & ~0x60u) != image.tcr2 ||
        m.read(b.context + 0x30) != image.tcr ||
        m.read(b.context + 0x38) != mair0 ||
        m.read(b.context + 0x3c) != image.mair1 ||
        contextRead64(m, b.context + 0x20) != image.ttbr0 ||
        contextRead64(m, b.context + 0x28) != image.ttbr1) return fail("context-readback", EIO);
    if (!syncSmmu(d)) return fail("context-sync", ETIMEDOUT);
    // The modem worker handles this bank's fault status. Leave its fault IRQ masked.
    m.write(b.context, image.sctlr & ~(1u << 6));
    if (!(m.read(b.context) & 1u)) return fail("context-enable", EIO);
    for (unsigned i = 0; i < 2; ++i) {
        const auto slot = b.streams[i];
        const auto smr = kSids[i] | (extended ? 0 : 1u << 31);
        const auto s2cr = b.index | (extended ? 1u << 10 : 0);
        ++b.slotsTouched;
        m.write(s2crOffset(slot), b.index);
        m.write(smrOffset(slot), smr);
        if (extended) m.write(s2crOffset(slot), s2cr);
        if (m.read(smrOffset(slot)) != smr || m.read(s2crOffset(slot)) != s2cr)
            return fail("stream-readback", EIO);
    }
    publish(gStats.smmuCb, b.index);
    publish(gStats.smmuOk, 1);
    return 0;
}

int prepareDma(Ipa &d)
{
    ArmSmmu4KRange ranges[16] = {};
    unsigned used = 0;
    uint32_t iova = kIova;
    const auto add = [&](Dma &dma, uint32_t bytes, uint32_t alignment) {
        iova = (iova + alignment - 1) & ~(alignment - 1);
        if (iova > kIovaEnd - bytes || !dma.open(bytes, iova)) return false;
        ranges[used++] = {iova, dma.pa, bytes, ArmSmmu4KRead | ArmSmmu4KWrite, 1, 3};
        iova += bytes;
        return true;
    };
    ranges[used++] = {kImem, kImem, kImemBytes, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    // Scratch: zero rule, immediate command, filter/route initial tables, and two
    // writable filter banks for each address family. Every DMA address is stable.
    if (!add(d.scratch, 8 * kPage, kPage)) return ENOMEM;
    for (unsigned i = 0; i < sizeof(kChannels) / sizeof(kChannels[0]); ++i) {
        const auto &spec = kChannels[i];
        auto &c = d.channels[i];
        const uint32_t bytes = spec.count * kTresBytes;
        if (!add(c.event, bytes, bytes) || !add(c.tre, bytes, bytes) ||
            (spec.poolSlots && !add(c.pool, spec.poolSlots * spec.slotBytes, kPage))) return ENOMEM;
    }
    const auto smemStart = d.statsPa & ~(uint64_t(kPage) - 1);
    const auto smemEnd = (d.statsPa + kXuanyuanIpaSmemBytes + kPage - 1) & ~(uint64_t(kPage) - 1);
    if (smemStart < kIovaEnd || smemEnd > UINT32_MAX || smemEnd <= smemStart) return EINVAL;
    ranges[used++] = {smemStart, smemStart, smemEnd - smemStart, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    if (!d.tables.open(16 * kPage, 0)) return ENOMEM;
    const ArmSmmu4KConfig config = {36, 36, d.tables.pa, 1024};
    ArmSmmu4KResult built = {};
    if (ArmSmmu4KBuild(&config, ranges, used, reinterpret_cast<uint64_t *>(d.tables.data),
                       d.tables.bytes / kPage, &built) != ArmSmmu4KSuccess) return EINVAL;
    clean(d.tables.data, built.table_pages * kPage);
    if (!takeSmmu()) return EBUSY;
    const int result = programSmmuLocked(d, config, built);
    const bool restored = !result || restoreSmmuLocked(d);
    const bool released = giveSmmu();
    return restored && released ? result : EIO;
}

uint32_t channelReg(unsigned ix, unsigned offset)
{
    return 0x14000 + 0x80 * kChannels[ix].channel + offset;
}
uint32_t eventReg(unsigned ix, unsigned offset) { return 0x1c000 + 0x80 * ix + offset; }
uint32_t endpointReg(unsigned ix, unsigned offset) { return 0x1000 + 0x80 * kChannels[ix].ep + offset; }

unsigned channelState(Ipa &d, unsigned ix)
{
    return (d.gsi.read(channelReg(ix, 0)) >> 20) & 0xf;
}

int gsiCommand(Ipa &d, unsigned ix, bool event, unsigned opcode, unsigned state)
{
    const unsigned id = event ? ix : kChannels[ix].channel;
    const uint32_t bit = 1u << id;
    const unsigned status = event ? 0x2509c : 0x25090;
    const unsigned clear = event ? 0x250a4 : 0x25098;
    d.gsi.write(clear, bit);
    d.gsi.write(event ? kGsiEventCmd : kGsiChannelCmd, (opcode << 24) | id);
    for (unsigned i = 0; i < 100; ++i) {
        if (d.gsi.read(status) & bit) {
            d.gsi.write(clear, bit);
            if (event || channelState(d, ix) == state) return 0;
            return EIO;
        }
        IODelay(50);
    }
    return ETIMEDOUT;
}

void ringChannel(Ipa &d, unsigned ix)
{
    const auto &c = d.channels[ix];
    const auto offset = 0x24000 + 8 * kChannels[ix].channel;
    d.gsi.write(offset + 4, 0);
    d.gsi.write(offset, c.tre.iova + kTresBytes * c.producer);
}

void ringEvent(Ipa &d, unsigned ix)
{
    const auto &c = d.channels[ix];
    const uint32_t count = kChannels[ix].count;
    const uint32_t limit = (c.eventConsumer + count - 1) & (count - 1);
    const auto offset = 0x24800 + 8 * ix;
    d.gsi.write(offset + 4, 0);
    d.gsi.write(offset, c.event.iova + kTresBytes * limit);
}

int allocateChannel(Ipa &d, unsigned ix)
{
    const auto &spec = kChannels[ix];
    auto &c = d.channels[ix];
    if (channelState(d, ix) || ((d.gsi.read(eventReg(ix, 0)) >> 20) & 0xf)) return EBUSY;
    c.eventOwned = true;
    if (const int rc = gsiCommand(d, ix, true, 0, 1)) return rc;
    d.gsi.write(eventReg(ix, 0), 2u | (1u << 7) | (ix << 8) | (kTresBytes << 24));
    d.gsi.write(eventReg(ix, 4), c.event.bytes);
    d.gsi.write(eventReg(ix, 8), c.event.iova);
    d.gsi.write(eventReg(ix, 12), 0);
    d.gsi.write(eventReg(ix, 0x20), 1u << 16);
    constexpr unsigned eventRegisters[] = {0x24u, 0x28u, 0x2cu, 0x30u, 0x34u, 0x48u, 0x4cu};
    for (unsigned off : eventRegisters)
        d.gsi.write(eventReg(ix, off), 0);
    ringEvent(d, ix);

    c.channelOwned = true;
    if (const int rc = gsiCommand(d, ix, false, 0, 1)) return rc;
    d.gsi.write(channelReg(ix, 0),
                2u | (spec.toIpa ? 1u << 7 : 0) | (uint32_t(spec.channel) << 12) | (kTresBytes << 24));
    d.gsi.write(channelReg(ix, 4), c.tre.bytes | (ix << 24));
    d.gsi.write(channelReg(ix, 8), c.tre.iova);
    d.gsi.write(channelReg(ix, 12), 0);
    const unsigned prefetchMode = ix < kTx ? 1u : 2u;
    const unsigned emptyLevel = ix < kTx ? 0u : 3u;
    d.gsi.write(channelReg(ix, 0x48),
                (1u << 24) | (emptyLevel << 16) | (prefetchMode << 10) | (ix == kCmd ? 15u : 1u));
    constexpr unsigned channelScratch[] = {0x4cu, 0x50u, 0x54u};
    for (unsigned off : channelScratch) d.gsi.write(channelReg(ix, off), 0);
    const auto scratch = channelReg(ix, 0x58);
    d.gsi.write(scratch, d.gsi.read(scratch) & 0xffff);
    return 0;
}

void post(Ipa &d, unsigned ix, uint32_t address, uint16_t length, uint32_t type, uint16_t slot)
{
    auto &c = d.channels[ix];
    auto *ring = reinterpret_cast<Tre *>(c.tre.data);
    c.descriptors[c.producer] = slot;
    ring[c.producer] = {address, length, 0, (type << 16) | (1u << 9)};
    clean(&ring[c.producer], sizeof(Tre));
    c.producer = xy_ipa_ring_next(c.producer, kChannels[ix].count);
    ++c.pending;
}

bool eventSucceeded(const Event &event)
{
    return event.code == 1 || event.code == 2 || event.code == 4;
}

void completeTxSlot(Ipa &d, uint16_t slot, const Event &event)
{
    if (d.txLengths[slot]) {
        if (eventSucceeded(event)) {
            count(gStats.txOk);
            count(gStats.txBytes, d.txLengths[slot]);
        } else {
            count(gStats.txErr);
        }
    }
    d.txLengths[slot] = 0;
    d.channels[kTx].txBusy &= ~(1ull << slot);
}

int pop(Ipa &d, unsigned ix, Event &event, uint16_t &slot, unsigned &unackedEvents)
{
    auto &c = d.channels[ix];
    const auto &spec = kChannels[ix];
    const auto cursor = eventReg(ix, 16);
    for (unsigned i = 0; i < spec.count; ++i) {
        const uint32_t low = d.gsi.read(cursor);
        const uint64_t address = low | (uint64_t(d.gsi.read(cursor + 4)) << 32);
        uint16_t producer = 0;
        if (!xy_ipa_ring_index(c.event.iova, address, spec.count, &producer)) {
            if (!address) return 0;
            if (__atomic_fetch_add(&gStats.evPtrErr, 1u, __ATOMIC_RELAXED) < 8)
                kprintf("XGPU XBB IPA ev-ptr-err ix=%u addr=0x%llx base=0x%x cnt=%u\n",
                        ix, (unsigned long long)address, c.event.iova, spec.count);
            return -EIO;
        }
        if (producer == c.eventConsumer) return 0;

        __asm__ volatile("dmb oshld" ::: "memory");
        cleanInvalidate(&reinterpret_cast<const Event *>(c.event.data)[c.eventConsumer], sizeof(Event));
        event = reinterpret_cast<const Event *>(c.event.data)[c.eventConsumer];
        c.eventConsumer = xy_ipa_ring_next(c.eventConsumer, spec.count);
        if (++unackedEvents == 16 || ix == kCmd) {
            ringEvent(d, ix);
            unackedEvents = 0;
        }
        // GSI channel notifications carry no transfer completion.
        if (event.code >= 0x10u || event.tre == 0u) {
            if (__atomic_fetch_add(&gStats.gsiNote, 1u, __ATOMIC_RELAXED) < 8)
                kprintf("XGPU XBB IPA gsi-note ix=%u ch=%u type=%u code=0x%x len=%u tre=0x%llx cons=%u pend=%u\n",
                        ix, event.channel, event.type, event.code, event.length,
                        (unsigned long long)event.tre, c.consumer, c.pending);
            continue;
        }

        uint16_t index = 0;
        const bool treValid = xy_ipa_ring_index(c.tre.iova, event.tre, spec.count, &index);
        const uint16_t skip = treValid ? uint16_t((index - c.consumer) & (spec.count - 1u)) : 0u;
        const uint16_t advance = uint16_t(skip + 1u);
        if (!c.pending || event.channel != spec.channel || !treValid || advance > c.pending) {
            recordBadEvent(ix, event, index, c.consumer, c.pending);
            if (__atomic_fetch_add(&gStats.popErr, 1u, __ATOMIC_RELAXED) < 8)
                kprintf("XGPU XBB IPA pop-err ix=%u evAddr=0x%llx evBase=0x%x evCons=%u evProd=%u "
                        "ch=%u/%u type=%u code=0x%x len=%u tre=0x%llx treBase=0x%x idx=%u cons=%u pend=%u\n",
                        ix, (unsigned long long)address, c.event.iova, c.eventConsumer, producer,
                        event.channel, spec.channel, event.type, event.code, event.length,
                        (unsigned long long)event.tre, c.tre.iova, index, c.consumer, c.pending);
            if (ix == kCmd) return -EIO;
            if (ix == kTx) count(gStats.txErr);
            else count(gStats.rxDrop);
            continue;
        }

        if (skip) {
            count(gStats.coalesced);
            if (ix == kCmd) {
                c.consumer = index;
                c.pending -= skip;
            } else {
                const bool rx = ix == kLan || ix == kRx;
                for (uint16_t i = 0; i < skip; ++i) {
                    const uint16_t skippedSlot = c.descriptors[c.consumer];
                    c.consumer = xy_ipa_ring_next(c.consumer, spec.count);
                    --c.pending;
                    if (rx && skippedSlot < spec.poolSlots) {
                        cleanInvalidate(c.pool.data + skippedSlot * kRxBytes, kRxBytes);
                        post(d, ix, c.pool.iova + skippedSlot * kRxBytes, kRxBytes, 2, skippedSlot);
                    } else if (!rx && skippedSlot < kTxSlots) {
                        completeTxSlot(d, skippedSlot, event);
                    } else if (rx) {
                        count(gStats.rxDrop);
                    } else {
                        count(gStats.txErr);
                    }
                }
                if (rx) ringChannel(d, ix);
            }
        }

        slot = c.descriptors[index];
        c.consumer = xy_ipa_ring_next(index, spec.count);
        --c.pending;
        return 1;
    }
    return 0;
}

int immediate(Ipa &d, uint16_t opcode, const void *payload, unsigned bytes)
{
    auto *command = d.scratch.data + kPage;
    memcpy(command, payload, bytes);
    clean(command, bytes);
    post(d, kCmd, d.scratch.iova + kPage, opcode, 3, 0);
    ringChannel(d, kCmd);
    unsigned unackedEvents = 0;
    for (unsigned i = 0; i < 100; ++i) {
        uint16_t slot;
        Event event;
        const int received = pop(d, kCmd, event, slot, unackedEvents);
        if (received < 0) return -received;
        if (received > 0) return eventSucceeded(event) ? 0 : EIO;
        IODelay(50);
    }
    return ETIMEDOUT;
}

int writeRegister(Ipa &d, uint32_t offset, uint32_t value, uint32_t mask = UINT32_MAX)
{
    const uint64_t payload[2] = {
        ((offset >> 5) & 0x7800u) | (uint64_t(offset & 0xffff) << 16) | (uint64_t(value) << 32),
        mask,
    };
    return immediate(d, 0x0c | (2u << 9), payload, sizeof(payload));
}

void initResources(Ipa &d)
{
    // Packed pairs of [min,max] limits for the eight group IDs, per resource type.
    constexpr uint32_t source[5][4] = {
        {0x0a040903, 0, 0x3f003f01, 0}, {0x0c0c0909, 0, 0x00000a0a, 0},
        {0x18180909, 0, 0x00001414, 0}, {0x3f003f00, 0, 0x3f003f01, 0},
        {0x10101616, 0, 0x00001010, 0},
    };
    constexpr uint32_t destination[3][4] = {
        {0x05050606, 0, 0, 0x2727}, {0x03000300, 0, 0, 0}, {0x3f003f00, 0, 0, 0},
    };
    for (unsigned group = 0; group < 4; ++group) {
        for (unsigned t = 0; t < 5; ++t)
            d.ipa.write(0x500 + 0x20 * t + 4 * group, source[t][group]);
        for (unsigned t = 0; t < 3; ++t)
            d.ipa.write(0x600 + 0x20 * t + 4 * group, destination[t][group]);
    }
}

struct Capabilities {
    uint32_t flavor, sram, hw2, hw4;

    unsigned pipes() const { return (flavor & 0xffu) ? (flavor & 0xffu) : 256u; }
    unsigned consumers() const { return (flavor >> 8) & 0xffu; }
    unsigned producers() const { return (flavor >> 16) & 0xffu; }
    unsigned producerBase() const { return flavor >> 24; }
    unsigned channels() const { return hw2 & 0xffu; }
    unsigned events() const { return hw4 & 0xffu; }

    void logFailure(const char *step) const
    {
        kprintf("XGPU XBB IPA %s flavor=%x pipes=%u cons=%u prod=%u prodBase=%u "
                "sram=%x ch=%u ev=%u hw2=%x hw4=%x\n",
                step, flavor, pipes(), consumers(), producers(), producerBase(), sram,
                channels(), events(), hw2, hw4);
    }
};

int initRegisters(Ipa &d, const Capabilities &caps, const char *&step)
{
    const auto consumers = caps.consumers(), producers = caps.producers();
    step = "ipa-flavor";
    if (!producers || !consumers || consumers + producers > caps.pipes()) return ENXIO;
    const auto producerBase = caps.producerBase(), producerEnd = producerBase + producers;
    if (producerEnd > 256 || producerBase < consumers) return ENXIO;
    step = "ipa-status-ep";
    if (kModemStatusEp < producerBase || kModemStatusEp >= producerEnd) return ENXIO;
    step = "ipa-ap-ep";
    for (const auto &spec : kChannels) {
        const bool valid = spec.toIpa ? spec.ep < consumers :
            (spec.ep >= producerBase && spec.ep < producerEnd);
        if (!valid) {
            kprintf("XGPU XBB IPA invalid endpoint ep=%u ch=%u to_ipa=%u\n",
                    unsigned(spec.ep), unsigned(spec.channel), unsigned(spec.toIpa));
            return ENXIO;
        }
    }
    step = "ipa-sram";
    uint32_t hwSize = (caps.sram & 0xffffu) * 8u;
    uint32_t hwBase = ((caps.sram >> 16) & 0xffffu) * 8u;
    if (!hwSize || hwSize > kSramBytes) hwSize = kSramBytes;
    if (hwBase >= kSramBytes) hwBase = 0;
    d.sramBase = hwBase;
    const uint32_t hwEnd = hwBase + hwSize;
    d.sramEnd = hwEnd < kSramBytes ? hwEnd : kSramBytes;
    if (d.sramEnd - d.sramBase < 0x4500u) return ENXIO;

    d.ipa.write(kIpaIrqEnable, 0);
    // Keep a possibly latched UC init completion; it is drained after reading SRAM.
    d.gsi.write(kGsiIrqTypeMask, 0);
    d.gsi.write(kGsiIeobMask, 0);
    d.gsi.write(0x25098, UINT32_MAX);
    d.gsi.write(0x250a4, UINT32_MAX);
    d.gsi.write(kGsiIeobClear, UINT32_MAX);
    d.gsi.write(0x25208, UINT32_MAX);
    d.gsi.write(0x25214, UINT32_MAX);
    d.gsi.write(kGsiError, 0);
    d.gsi.write(kGsiErrorClear, UINT32_MAX);
    d.gsi.write(0x25220, 1);
    d.gsi.write(0x25204, 3);
    d.gsi.write(0x25210, 0xe);
    uint32_t channelBits = 0;
    for (const auto &spec : kChannels) channelBits |= 1u << spec.channel;
    d.gsi.write(0x25094, channelBits);
    d.gsi.write(0x250a0, 0xf);

    d.ipa.write(0x48, d.ipa.read(0x48) | 0x180);
    d.ipa.write(0x70, (d.ipa.read(0x70) & ~0xffu) | 0x8c);
    d.ipa.write(0x74, d.ipa.read(0x74) & ~0xffu);
    d.ipa.write(0x54, kChannels[kLan].ep * 0x101u | (1u << 27));
    d.ipa.write(0x4ac, (14u << 8) | (24u << 16));
    d.ipa.write(0x4b4, (3u << 0) | (4u << 3) | (5u << 6) | (5u << 9));
    d.ipa.write(0x4b0, 191u);
    d.ipa.write(0x4b0, 191u | (1u << 31));
    d.ipa.write(0x4a8, 256);
    d.ipa.write(0x478, d.sramBase + 0x1b40);
    initResources(d);
    return 0;
}

void endpointWrite(Ipa &d, unsigned ix, unsigned offset, uint32_t value)
{
    d.ipa.write(endpointReg(ix, offset), value);
}

void configureCommandEndpoints(Ipa &d)
{
    constexpr unsigned commandRegisters[] = {8u, 0xcu, 0x10u, 0x14u, 0x24u, 0x34u, 0x38u, 0x3cu, 0x40u};
    for (unsigned off : commandRegisters)
        endpointWrite(d, kCmd, off, 0);
    endpointWrite(d, kCmd, 0x20, 3u | (uint32_t(kChannels[kLan].ep) << 4));
    endpointWrite(d, kLan, 8, 1u << 9);
    endpointWrite(d, kLan, 0x10, 0);
    endpointWrite(d, kLan, 0x14, 2u << 10);
    endpointWrite(d, kLan, 0x24, 1u | (4u << 2) | (6u << 5) | (5u << 12));
    endpointWrite(d, kLan, 0x2c, 0);
    endpointWrite(d, kLan, 0x30, 0x011f);
    endpointWrite(d, kLan, 0x2c, 1);
    endpointWrite(d, kLan, 0x38, 0);
    endpointWrite(d, kLan, 0x6c, 0);
    endpointWrite(d, kLan, 0x40, 1);
}

void setWanFormat(Ipa &d, uint32_t tx, uint32_t rx)
{
    const bool txExt = tx == 5 || tx == 4;
    const bool rxExt = rx == 5 || rx == 4;
    endpointWrite(d, kTx, 8, (1u << 9) | (txExt ? ((1u << 1) | (1u << 3)) : 0));
    endpointWrite(d, kTx, 0x10, (txExt ? 8u : 4u) | (1u << 6));
    endpointWrite(d, kRx, 8, (1u << 9) | (rxExt ? 1u << 1 : 0));
    endpointWrite(d, kRx, 0x10, (rx == 5 ? 8u : 4u) | (1u << 6) | (1u << 7) | (1u << 19) | (2u << 20));
    d.txVersion = tx;
    d.rxVersion = rx;
}

void configureWan(Ipa &d)
{
    constexpr unsigned uplinkRegisters[] = {0xcu, 0x20u, 0x24u, 0x34u, 0x38u, 0x50u, 0x78u};
    for (unsigned off : uplinkRegisters)
        endpointWrite(d, kTx, off, 0);
    endpointWrite(d, kTx, 0x14, 1);
    endpointWrite(d, kTx, 0x3c, 4);
    endpointWrite(d, kTx, 0x40, 1u | (uint32_t(kModemStatusEp) << 1) | (1u << 9));
    endpointWrite(d, kRx, 0x14, (1u << 0) | (1u << 1) | (1u << 3));
    endpointWrite(d, kRx, 0x18, 0xff000000u);
    endpointWrite(d, kRx, 0x24, 1u | (4u << 2) | (6u << 5) | (5u << 12) | (1u << 23));
    endpointWrite(d, kRx, 0x2c, 0);
    endpointWrite(d, kRx, 0x30, 0x011f);
    endpointWrite(d, kRx, 0x2c, 1);
    endpointWrite(d, kRx, 0x38, 1);
    endpointWrite(d, kRx, 0x6c, 1);
    endpointWrite(d, kRx, 0x40, 0);
    setWanFormat(d, 5, 5);
}

void fillRx(Ipa &d, unsigned ix)
{
    for (unsigned slot = 0; slot < kChannels[ix].poolSlots; ++slot) {
        cleanInvalidate(d.channels[ix].pool.data + slot * kRxBytes, kRxBytes);
        post(d, ix, d.channels[ix].pool.iova + slot * kRxBytes, kRxBytes, 2, slot);
    }
    ringChannel(d, ix);
}

int setupTables(Ipa &d)
{
    for (uint32_t at = d.sramBase + 0x1280u; at + 4u <= d.sramEnd; at += 4u)
        d.sram.write(at, 0);
    constexpr struct { uint16_t offset, size; } canaryRegions[] = {
        {0x1288, 0x78}, {0x1308, 0x78}, {0x1388, 0x78}, {0x1408, 0x78},
        {0x1488, 0x98}, {0x1528, 0x98}, {0x15c8, 0x98}, {0x1668, 0x98},
        {0x1708, 0x240}, {0x1b40, 0xb20}, {0x2868, 0x60}, {0x3938, 0xd48}, {0x4f88, 0x50},
    };
    for (const auto &region : canaryRegions) {
        const uint32_t at = d.sramBase + region.offset;
        if (at + region.size > d.sramEnd) continue;
        d.sram.write(at - 8u, 0xdeadbeef);
        d.sram.write(at - 4u, 0xdeadbeef);
    }

    uint64_t *filter = reinterpret_cast<uint64_t *>(d.scratch.data + 2 * kPage);
    uint64_t *route = reinterpret_cast<uint64_t *>(d.scratch.data + 3 * kPage);
    filter[0] = kFilterMask;
    for (unsigned i = 1; i <= kFilterEntries; ++i) filter[i] = d.scratch.iova;
    for (unsigned i = 0; i < 19; ++i) route[i] = d.scratch.iova;
    clean(filter, (kFilterEntries + 1) * sizeof(uint64_t));
    clean(route, 19 * sizeof(uint64_t));

    const uint64_t hdr[2] = {d.scratch.iova, 0x420u | (uint64_t(d.sramBase + 0x1708) << 12)};
    int rc = immediate(d, 9, hdr, sizeof(hdr));
    if (rc) return rc;
    constexpr struct { uint16_t op, hash, plain, length, page; } commands[] = {
        {3, 0x1288, 0x1308, (kFilterEntries + 1) * 8, 2},
        {4, 0x1388, 0x1408, (kFilterEntries + 1) * 8, 2},
        {7, 0x1488, 0x1528, 152, 3}, {8, 0x15c8, 0x1668, 152, 3},
    };
    for (const auto &command : commands) {
        const uint64_t iova = d.scratch.iova + command.page * kPage;
        const uint64_t size = command.length;
        const uint64_t args[] = {
            iova,
            size | (uint64_t(d.sramBase + command.hash) << 12) |
                (size << 28) | (uint64_t(d.sramBase + command.plain) << 40),
            iova,
        };
        if ((rc = immediate(d, command.op, args, sizeof(args)))) return rc;
    }
    d.ipa.write(0x404, 0x11);
    d.ipa.write(0x404, 0);

    constexpr struct { uint16_t reg, region; } stats[] = {
        {0x700, 0x2cd0}, {0x704, 0x2cd0}, {0x708, 0x2cd0}, {0x70c, 0x2cd0},
        {0x6d0, 0x28c8}, {0x6e0, 0x2910}, {0x6f0, 0x3910},
        {0x710, 0}, {0x714, 0}, {0x750, 0}, {0x754, 0}, {0x790, 0}, {0x794, 0},
    };
    for (const auto &stat : stats)
        if ((rc = writeRegister(d, stat.reg, stat.region ? d.sramBase + stat.region : 0))) return rc;
    return 0;
}

void irq(void *arg)
{
    const unsigned index = reinterpret_cast<uintptr_t>(arg);
    armcpu_spi_mask_owned(index ? kGsiIntid : kIpaIntid);
    count(index ? gStats.irqGsi : gStats.irqIpa);
    publish(gIpa.irqPending[index], 1);
}

bool serviceUcInterrupt(Ipa &d)
{
    const auto pending = d.ipa.read(kIpaIrqStatus) & (kUcInterrupt | kUcEvent);
    if (!load(gStats.ucOk) && (d.sram.read(d.sramBase + 0x100c) & 0xff) == 1)
        publish(gStats.ucOk, 1);
    const bool fault = (pending & kUcEvent) && (d.sram.read(d.sramBase + 0x1014) & 0xff) == 1;
    if (pending) d.ipa.write(kIpaIrqClear, pending);
    return fault;
}

void clearGsiIeob(Ipa &d)
{
    const auto pending = d.gsi.read(kGsiIeobStatus) & 0xf;
    if (pending) d.gsi.write(kGsiIeobClear, pending);
}

void armInterrupts(Ipa &d)
{
    constexpr uint32_t ids[] = {kIpaIntid, kGsiIntid};
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t readback = 0;
        uint64_t router = 0;
        if (!armcpu_spi_attach(ids[i], false, irq, reinterpret_cast<void *>(i), &readback, &router)) {
            d.irqAttached[i] = readback == 0xa003;
            if (!d.irqAttached[i]) armcpu_spi_mask_owned(ids[i]);
        }
    }
    if (d.irqAttached[0]) d.ipa.write(kIpaIrqEnable, kUcInterrupt | kUcEvent);
    if (d.irqAttached[1]) {
        d.gsi.write(kGsiIeobMask, 1u << kLan);
        d.gsi.write(kGsiIrqTypeMask, 1u << 3);
    }
}

int startWan(Ipa &d)
{
    if (d.wan) return 0;
    int rc = allocateChannel(d, kRx);
    if (rc) return rc;
    if ((rc = allocateChannel(d, kTx))) return rc;
    configureWan(d);
    if ((rc = gsiCommand(d, kRx, false, 1, 2))) return rc;
    fillRx(d, kRx);
    if ((rc = gsiCommand(d, kTx, false, 1, 2))) return rc;
    if (d.irqAttached[1]) d.gsi.write(kGsiIeobMask, (1u << kLan) | (1u << kTx) | (1u << kRx));
    d.wan = true;
    return 0;
}

void stopChannels(Ipa &d)
{
    if (!d.workerRunning) return;
    d.ipa.write(kIpaIrqEnable, 0);
    d.gsi.write(kGsiIrqTypeMask, 0);
    d.gsi.write(kGsiIeobMask, 0);
    if (d.irqAttached[0]) armcpu_spi_mask_owned(kIpaIntid);
    if (d.irqAttached[1]) armcpu_spi_mask_owned(kGsiIntid);
    for (unsigned n = 4; n > 0; --n) {
        const auto ix = n - 1;
        const auto &spec = kChannels[ix];
        auto &c = d.channels[ix];
        if (c.channelOwned) {
            if (!spec.toIpa && (d.ipa.read(0x120 + 4 * (spec.ep / 32)) & (1u << (spec.ep % 32))))
                d.ipa.write(0x6b0 + 4 * (spec.ep / 32), 1u << (spec.ep % 32));
            unsigned state = channelState(d, ix);
            for (unsigned i = 0; (state == 2 || state == 4) && i < 3; ++i) {
                (void)gsiCommand(d, ix, false, 2, 3);
                state = channelState(d, ix);
            }
            if (state == 3 || state == 0xf) (void)gsiCommand(d, ix, false, 9, 1);
            if (channelState(d, ix) == 1) (void)gsiCommand(d, ix, false, 10, 0);
        }
        if (c.eventOwned && (!c.channelOwned || channelState(d, ix) == 0))
            (void)gsiCommand(d, ix, true, 10, 0);
    }
    d.workerRunning = false;
}

void stopInactiveChannels(Ipa &d)
{
    if (!d.workerRunning || !tryTxLock()) return;
    stopChannels(d);
    unlockTx();
}

void disableData(Ipa &d, const char *step, int rc)
{
    publish(gStats.ready, 0);
    publish(gStats.qmiStage, 0);
    recordFailure(step, rc);
    d.active = false;
}

bool qmiSend(Ipa &d, uint32_t node, uint32_t port, uint8_t ctl, uint16_t txn, uint16_t id,
             const uint8_t *body, size_t size)
{
    uint8_t packet[512];
    if (!port || !xy_ipa_qmi_header(packet, sizeof(packet), ctl, txn, id, size)) return false;
    memcpy(packet + 7, body, size);
    return d.ops.sendQmi(d.ops.context, node, port, packet, 7 + size);
}

bool qmiResult(Ipa &d, uint32_t node, uint32_t port, const xy_ipa_qmi_msg &msg, uint16_t error = 0)
{
    uint8_t body[7];
    const auto length = xy_ipa_qmi_result(body, sizeof(body), !!error, error);
    return qmiSend(d, node, port, XY_IPA_QMI_RSP, msg.transaction, msg.id, body, length);
}

uint32_t qmapVersion(uint32_t dap)
{
    switch (dap) {
    case 9: return 5;
    case 8: return 4;
    case 5: return 1;
    default: return 0;
    }
}

void advanceQmi(Ipa &d)
{
    auto &q = d.qmi;
    // On SM8750 the AP loads IPA firmware via PAS 15 and MPSS leaves SMP2P bit 1 low.
    if (!q.port) return;
    if (!q.sent) {
        uint8_t body[256];
        const auto length = xy_ipa_qmi_init_body(body, sizeof(body), d.sramBase, kChannels[kRx].ep, d.statsPa);
        if (length && qmiSend(d, q.node, q.port, XY_IPA_QMI_REQ, q.transaction, XY_IPA_QMI_INIT_MODEM, body, length)) {
            q.sent = true;
            q.polls = 0;
            ++q.attempts;
            publish(gStats.qmiStage, 1);
            if (q.attempts == 1) kprintf("XGPU XBB IPA qmi tx 0x21\n");
        }
        return;
    }
    if (!q.ack || (q.pending && !q.driverDone)) {
        if (++q.polls < 2000) return;
        if (q.attempts >= 3 || q.ack) {
            disableData(d, q.ack ? "qmi-driver-done" : "qmi-init-timeout", ETIMEDOUT);
            return;
        }
        ++q.transaction;
        q.sent = false;
        return;
    }
    if (load(gStats.qmiStage) < 4) publish(gStats.qmiStage, q.driverDone ? 3u : 2u);
    if (const int rc = startWan(d)) {
        disableData(d, "wan-start", rc);
        return;
    }
    if (q.subscribed && !q.indicated) {
        uint8_t body[7];
        const auto length = xy_ipa_qmi_result(body, sizeof(body), 0, 0);
        if (!qmiSend(d, q.indNode, q.indPort, XY_IPA_QMI_IND, q.transaction + 1, XY_IPA_QMI_INIT_IND, body, length))
            return;
        q.indicated = true;
    }
    if (load(gStats.qmiStage) != 4) {
        publish(gStats.qmiStage, 4);
        kprintf("XGPU XBB IPA qmi stage=4 wan-up\n");
    }
}

int commitFilter(Ipa &d, bool v6, uint32_t ruleIova)
{
    auto *ptr = reinterpret_cast<uint64_t *>(d.scratch.data + 2 * kPage + 128);
    *ptr = ruleIova;
    clean(ptr, sizeof(*ptr));
    const uint32_t hash = d.sramBase + (v6 ? 0x1388 : 0x1288) + kFilterTxSlot;
    for (unsigned n = 0; n < 2; ++n) {
        const uint64_t args[] = { (8ull << 16) | (uint64_t(hash + n * 0x80u) << 32),
                                  d.scratch.iova + 2 * kPage + 128u };
        if (const int error = immediate(d, 0x13 | (2u << 9), args, sizeof(args))) return error;
    }
    d.ipa.write(0x404, 0x11);
    d.ipa.write(0x404, 0);
    return 0;
}

void installFilter(Ipa &d, uint32_t node, uint32_t port, const xy_ipa_qmi_msg &msg)
{
    const unsigned v4 = 4 + (d.filterBank4 ^ 1);
    const unsigned v6 = 6 + (d.filterBank6 ^ 1);
    xy_ipa_filter_batch batch = {};
    if (!xy_ipa_filter_compile(&msg, d.scratch.data + v4 * kPage, kPage,
                               d.scratch.data + v6 * kPage, kPage, &batch)) {
        (void)qmiResult(d, node, port, msg, 0x2f);
        return;
    }
    int rc = 0;
    if (batch.len4) {
        clean(d.scratch.data + v4 * kPage, uint32_t(batch.len4));
        rc = commitFilter(d, false, d.scratch.iova + v4 * kPage);
    }
    if (!rc && batch.len6) {
        clean(d.scratch.data + v6 * kPage, uint32_t(batch.len6));
        rc = commitFilter(d, true, d.scratch.iova + v6 * kPage);
    }
    if (rc) {
        // A timeout makes command execution uncertain. Keep every DMA bank pinned.
        disableData(d, "filter-commit", rc);
        (void)qmiResult(d, node, port, msg, 3);
        return;
    }
    if (batch.len4) d.filterBank4 ^= 1;
    if (batch.len6) d.filterBank6 ^= 1;
    count(gStats.fltrCnt);
    uint8_t body[384];
    auto length = xy_ipa_filter_result(body, sizeof(body), &batch, msg.id != XY_IPA_QMI_INSTALL_FILTER);
    if (length && qmiSend(d, node, port, XY_IPA_QMI_RSP, msg.transaction, msg.id, body, length)) {
        length = xy_ipa_filter_notice(body, sizeof(body), &batch, kChannels[kTx].ep);
        if (length) (void)qmiSend(d, d.qmi.node, d.qmi.port, XY_IPA_QMI_REQ,
                                  ++d.qmi.noticeTransaction, XY_IPA_QMI_FILTER_INSTALLED, body, length);
    }
}

unsigned reclaimTx(Ipa &d, unsigned budget)
{
    unsigned work = 0;
    unsigned unackedEvents = 0;
    for (; work < budget; ++work) {
        Event event;
        uint16_t slot;
        const int result = pop(d, kTx, event, slot, unackedEvents);
        if (result < 0) {
            count(gStats.txErr);
            disableData(d, "tx-event", -result);
            break;
        }
        if (!result) break;
        if (slot >= kTxSlots) {
            count(gStats.txErr);
            disableData(d, "tx-slot", EIO);
            break;
        }
        completeTxSlot(d, slot, event);
    }
    if (unackedEvents) ringEvent(d, kTx);
    return work;
}

int availableTxSlot(Ipa &d)
{
    auto &c = d.channels[kTx];
    if (c.txBusy == UINT64_MAX || c.pending >= kChannels[kTx].count - 1) return -1;
    return __builtin_ctzll(~c.txBusy);
}

void submitTx(Ipa &d, unsigned slot, uint16_t frameBytes, uint16_t ipBytes)
{
    auto &c = d.channels[kTx];
    d.txLengths[slot] = ipBytes;
    c.txBusy |= 1ull << slot;
    clean(c.pool.data + slot * kTxBytes, frameBytes);
    post(d, kTx, c.pool.iova + slot * kTxBytes, frameBytes, 2, slot);
    ringChannel(d, kTx);
}

void replyQmap(Ipa &d, const xy_ipa_qmap_frame &frame)
{
    if (frame.length < 8 || frame.length > 128 || (frame.payload[1] & 3) || !tryTxLock()) return;
    const auto slot = availableTxSlot(d);
    if (slot >= 0) {
        const auto *payload = frame.payload;
        auto *out = d.channels[kTx].pool.data + slot * kTxBytes;
        const bool supported = payload[0] == 1 || payload[0] == 2;
        if (supported && frame.mux >= 1 && frame.mux <= 4) {
            const auto bit = 1u << (frame.mux - 1);
            if (payload[0] == 1) d.pausedMux |= bit;
            else d.pausedMux &= ~bit;
        }
        const unsigned header = d.txVersion == 1 ? 4 : 8;
        const unsigned pad = (4 - (frame.length & 3)) & 3;
        out[0] = 0x80 | (d.txVersion == 5 ? 0x40 : 0) | pad;
        out[1] = frame.mux;
        out[2] = (frame.length + pad) >> 8;
        out[3] = frame.length + pad;
        if (header == 8) {
            bzero(out + 4, 4);
            if (d.txVersion == 5) out[4] = 4;
        }
        memcpy(out + header, payload, frame.length);
        out[header + 1] = (payload[1] & ~3u) | (supported ? 1 : 2);
        bzero(out + header + frame.length, pad);
        submitTx(d, slot, header + frame.length + pad, 0);
    }
    unlockTx();
}

void decodeRx(Ipa &d, const uint8_t *data, unsigned length, XuanyuanIpaReceive receive)
{
    size_t cursor = 0;
    while (cursor < length) {
        xy_ipa_qmap_frame frame = {};
        const int rc = xy_ipa_qmap_next(d.rxVersion, d.rxVersion != 1, data, length, &cursor, &frame);
        if (rc == 2) {
            replyQmap(d, frame);
        } else if (rc == 1 && receive && load(gStats.ready) &&
                   (load(gStats.pdp) & (1u << (frame.mux - 1)))) {
            receive(frame.mux, frame.payload, frame.length, frame.ip_version);
            count(gStats.rxOk);
            count(gStats.rxBytes, frame.length);
        } else {
            count(gStats.rxDrop);
            if (!rc) break;
        }
    }
}

unsigned drainRx(Ipa &d, unsigned ix, XuanyuanIpaReceive receive)
{
    auto &c = d.channels[ix];
    const uint16_t maxSlots = kChannels[ix].poolSlots;
    unsigned work = 0;
    unsigned reposted = 0;
    unsigned unackedEvents = 0;
    for (; work < maxSlots; ++work) {
        Event event;
        uint16_t slot;
        const int result = pop(d, ix, event, slot, unackedEvents);
        if (!result) break;
        if (result < 0 || slot >= maxSlots) {
            count(gStats.rxDrop);
            disableData(d, ix == kLan ? "lan-rx-event" : "wan-rx-event", result < 0 ? -result : EIO);
            break;
        }
        if (ix == kRx) {
            if (eventSucceeded(event) && event.length && event.length <= kRxBytes) {
                cleanInvalidate(c.pool.data + slot * kRxBytes, event.length);
                decodeRx(d, c.pool.data + slot * kRxBytes, event.length, receive);
            } else {
                count(gStats.rxDrop);
            }
        }
        post(d, ix, c.pool.iova + slot * kRxBytes, kRxBytes, 2, slot);
        if (++reposted >= 16) {
            ringChannel(d, ix);
            reposted = 0;
        }
    }
    if (unackedEvents) ringEvent(d, ix);
    if (reposted) ringChannel(d, ix);
    return work;
}

void publishDataState(Ipa &d)
{
    coachz_baseband_data_state state = {};
    coachz_baseband_get_data_state(&state);
    publish(gStats.dpm, state.dpm_done);
    publish(gStats.wda, state.wda_done);
    publish(gStats.pdp, state.pdp_active_mask & 0xfu);
    const auto tx = qmapVersion(state.ul_dap), rx = qmapVersion(state.dl_dap);
    if (load(gStats.qmiStage) != 4 || !state.dpm_done || !state.wda_done || !tx || !rx) {
        publish(gStats.ready, 0);
        publish(gStats.qmapVer, 0);
        return;
    }
    if ((d.txVersion != tx || d.rxVersion != rx) && !tryTxLock()) return;
    if (d.txVersion != tx || d.rxVersion != rx) {
        publish(gStats.ready, 0);
        if (d.channels[kTx].pending) {
            unlockTx();
            return;
        }
        setWanFormat(d, tx, rx);
        unlockTx();
    }
    publish(gStats.qmapVer, rx);
    publish(gStats.ready, 1);
}
} // namespace

int xuanyuan_ipa_start(const XuanyuanIpaOps &ops, uint64_t statsPa, volatile uint8_t *stats)
{
    auto &d = gIpa;
    d.ops = ops;
    d.statsPa = statsPa;
    d.qmi.transaction = 1;
    d.qmi.noticeTransaction = 0x4000;
    publish(gStats.failStep, "none");
    publish(gStats.lastErr, 0);
    publish(gStats.gsiErr, 0);
    publish(gStats.gsiErrCnt, 0);
    publish(gStats.fltrCnt, 0);
    publish(gStats.qmiRx, 0);
    publish(gStats.evPtrErr, 0);
    publish(gStats.gsiNote, 0);
    publish(gStats.popErr, 0);
    publish(gStats.coalesced, 0);
    publish(gStats.badEvLogged, kBadEventEmpty);
    publish(gStats.badIx, 0);
    publish(gStats.badCh, 0);
    publish(gStats.badType, 0);
    publish(gStats.badCode, 0);
    publish(gStats.badLen, 0);
    publish(gStats.badIdx, 0);
    publish(gStats.badCons, 0);
    publish(gStats.badPend, 0);
    int rc = 0;
    const char *step = "stats";
    do {
        if (!stats || !statsPa || (statsPa & 3)) { rc = EINVAL; break; }
        step = "clocks";
        if ((rc = voteClocks(d))) break;
        d.clock = true;
        step = "mmio";
        if (!d.smmu.open(kSmmuPa, kSmmuBytes) || !d.ipa.open(kIpaPa, kIpaBytes) ||
            !d.sram.open(kSramPa, kSramBytes) || !d.gsi.open(kGsiPa, kGsiBytes)) {
            rc = ENOMEM;
            break;
        }
        auto *words = reinterpret_cast<volatile uint32_t *>(stats);
        for (unsigned i = 0; i < 0x800 / sizeof(*words); ++i) words[i] = 0;
        words[1] = 20;
        for (unsigned i = 0, word = 2; i < 20; ++i) {
            const auto size = i == 6 ? 8u : 4u;
            words[word] = i | (size << 16);
            word += 1 + size / 4;
        }
        __asm__ volatile("dsb sy" ::: "memory");

        step = "dma-smmu";
        if ((rc = prepareDma(d))) break;
        step = "pas";
        if ((rc = ops.loadFirmware(ops.context, d.pasClaimed))) break;
        publish(gStats.pas, 1);
        step = "gsi-ready";
        for (unsigned i = 0; !(d.gsi.read(kGsiStatus) & 1); ++i) {
            if (i == 100) { rc = ETIMEDOUT; break; }
            IODelay(500);
        }
        if (rc) break;
        step = "gsi-capabilities";
        const Capabilities caps = {d.ipa.read(0), d.ipa.read(0x5c),
                                   d.gsi.read(0x25040), d.gsi.read(0x25050)};
        publish(gStats.flavor, caps.flavor);
        publish(gStats.sram, caps.sram);
        publish(gStats.hw2, caps.hw2);
        publish(gStats.hw4, caps.hw4);
        if (caps.channels() == 0xff || caps.events() == 0xff ||
            caps.events() < sizeof(kChannels) / sizeof(kChannels[0])) rc = ENXIO;
        for (const auto &spec : kChannels) {
            if (spec.channel >= caps.channels()) rc = ENXIO;
        }
        if (rc || (rc = initRegisters(d, caps, step))) {
            caps.logFailure(step);
            break;
        }
        d.workerRunning = true;
        step = "gsi-allocate";
        if ((rc = allocateChannel(d, kCmd)) || (rc = allocateChannel(d, kLan))) break;
        configureCommandEndpoints(d);
        step = "gsi-lan-start";
        if ((rc = gsiCommand(d, kLan, false, 1, 2))) break;
        fillRx(d, kLan);
        step = "gsi-cmd-start";
        if ((rc = gsiCommand(d, kCmd, false, 1, 2))) break;
        step = "ipa-tables";
        if ((rc = setupTables(d))) break;
        armInterrupts(d);
        d.active = true;
        publish(gStats.gsiOk, 1);
        kprintf("XGPU XBB IPA setup ok cb=%u smr=%u,%u asid=%u pas=1 gsi=1\n",
                d.bank.index, unsigned(d.bank.streams[0]), unsigned(d.bank.streams[1]), d.bank.asid);
        return 0;
    } while (false);
    kprintf("XGPU XBB IPA setup step=%s rc=%d\n", step, rc);
    recordFailure(step, rc);
    xuanyuan_ipa_stop();
    return rc;
}

void xuanyuan_ipa_quiesce()
{
    publish(gStats.ready, 0);
    publish(gStats.qmiStage, 0);
    gIpa.active = false;
    stopInactiveChannels(gIpa);
}

void xuanyuan_ipa_stop()
{
    auto &d = gIpa;
    xuanyuan_ipa_quiesce();
    for (unsigned i = 0; !tryTxLock(); ++i) {
        if (i == 100) {
            recordFailure("stop-tx-lock", EBUSY);
            return;
        }
        IOSleep(1);
    }
    stopChannels(d);
    if (d.pasClaimed) {
        for (unsigned retry = 0; d.pasClaimed && retry < 3; ++retry) {
            if (retry) IOSleep(5);
            d.pasClaimed = !d.ops.shutdownFirmware(d.ops.context);
        }
        if (d.pasClaimed) {
            recordFailure("stop-pas", EIO);
            unlockTx();
            return;
        }
    }
    publish(gStats.pas, 0);
    publish(gStats.ucOk, 0);
    publish(gStats.gsiOk, 0);
    if (d.bank.programmed) {
        if (!takeSmmu()) {
            recordFailure("stop-smmu-lock", EBUSY);
            unlockTx();
            return;
        }
        const bool restored = restoreSmmuLocked(d);
        const bool released = giveSmmu();
        if (!restored || !released) {
            recordFailure(restored ? "stop-smmu-give" : "smmu-rollback", EIO);
            unlockTx();
            return;
        }
    }
    publish(gStats.smmuOk, 0);
    for (auto &channel : d.channels) {
        channel.event.close();
        channel.tre.close();
        channel.pool.close();
    }
    d.scratch.close();
    d.tables.close();
    d.gsi.close();
    d.sram.close();
    d.ipa.close();
    d.smmu.close();
    if (d.clock) {
        const Sm8750RpmhCmd command = {d.ip0, Sm8750BcmCommand(1, 1, 0, 0)};
        Sm8750RpmhResult result = {};
        (void)Sm8750RpmhWriteActive(adreno830_drv2_io(), &command, 1, 1, &result);
        d.clock = false;
    }
    d.ops = {};
    unlockTx();
}

bool xuanyuan_ipa_available() { return gIpa.active; }

bool xuanyuan_ipa_busy()
{
    return gIpa.active && (load(gStats.qmiStage) < 4 || load(gStats.pdp) != 0);
}

uint32_t xuanyuan_ipa_smp2p(uint32_t incoming, bool)
{
    auto &d = gIpa;
    publish(gStats.smpIn, incoming & 3);
    const uint32_t outgoing = d.active && d.clock ? 3 : 0;
    publish(gStats.smpOut, outgoing);
    return outgoing;
}

void xuanyuan_ipa_server(uint32_t node, uint32_t port, bool online)
{
    auto &q = gIpa.qmi;
    if (!port) return;
    if (online) {
        if (!q.port || q.port == port) {
            q.node = node;
            q.port = port;
        }
    } else if (q.node == node && q.port == port) {
        xuanyuan_ipa_link_down();
    }
}

void xuanyuan_ipa_link_down()
{
    auto &q = gIpa.qmi;
    const uint16_t next = q.transaction + 2u;
    q = {};
    q.transaction = next;
    q.noticeTransaction = 0x4000;
    publish(gStats.ready, 0);
    publish(gStats.qmiStage, 0);
}

void xuanyuan_ipa_qmi(uint32_t node, uint32_t port, const uint8_t *data, unsigned length)
{
    auto &d = gIpa;
    auto &q = d.qmi;
    xy_ipa_qmi_msg msg = {};
    xy_ipa_qmi_tlv tlv = {};
    if (!d.active || node != 0 || !port || !xy_ipa_qmi_decode(data, length, &msg)) return;
    count(gStats.qmiRx);
    if (msg.control == XY_IPA_QMI_RSP && msg.id == XY_IPA_QMI_FILTER_INSTALLED) return;
    if (msg.control == XY_IPA_QMI_RSP && msg.id == XY_IPA_QMI_INIT_MODEM) {
        if (!q.sent || msg.transaction != q.transaction || node != q.node || port != q.port) return;
        if (!xy_ipa_qmi_find(&msg, 2, &tlv)) {
            disableData(d, "qmi-init-reply", EIO);
            return;
        }
        const unsigned result = xy_ipa_le16(tlv.value);
        const unsigned error = xy_ipa_le16(tlv.value + 2);
        if (result || error) {
            kprintf("XGPU XBB IPA qmi-init-reply res=%u err=%u\n", result, error);
            disableData(d, "qmi-init-reply", EIO);
            return;
        }
        if (!q.ack) kprintf("XGPU XBB IPA qmi rx 0x21 ack\n");
        q.ack = true;
        q.pending = xy_ipa_qmi_find(&msg, 0x12, &tlv) && tlv.value[0];
        q.polls = 0;
    } else if (msg.id == XY_IPA_QMI_DRIVER_DONE &&
               (msg.control == XY_IPA_QMI_IND || msg.control == XY_IPA_QMI_REQ)) {
        if ((msg.control == XY_IPA_QMI_IND || qmiResult(d, node, port, msg)) &&
            !q.driverDone && xy_ipa_qmi_find(&msg, 1, &tlv) && tlv.length && tlv.value[0]) {
            q.driverDone = true;
            kprintf("XGPU XBB IPA qmi rx 0x35 done\n");
        }
    } else if (msg.control == XY_IPA_QMI_REQ) {
        if (msg.id == XY_IPA_QMI_IND_REGISTER) {
            if (qmiResult(d, node, port, msg) && xy_ipa_qmi_find(&msg, 0x10, &tlv) && tlv.value[0]) {
                q.subscribed = true;
                q.indNode = node;
                q.indPort = port;
            }
        } else if (msg.id == XY_IPA_QMI_FILTER_INSTALLED || msg.id == 0x25 ||
                   msg.id == 0x26 || msg.id == 0x29 || msg.id == 0x2d) {
            (void)qmiResult(d, node, port, msg, 0);
        } else if (msg.id == 0x23 || msg.id == 0x2c || msg.id == 0x37) {
            installFilter(d, node, port, msg);
        } else {
            (void)qmiResult(d, node, port, msg, 0x2f);
        }
    }
}

bool xuanyuan_ipa_poll(XuanyuanIpaReceive receive)
{
    auto &d = gIpa;
    if (!d.active) { stopInactiveChannels(d); return false; }
    const bool ucFault = serviceUcInterrupt(d);
    clearGsiIeob(d);

    uint32_t fault = 0;
    if (++d.smmuPolls == kSmmuPollInterval) {
        d.smmuPolls = 0;
        if (!sm8750_smmu_configuration_take(kSmmuOwner)) {
            fault = d.smmu.read(d.bank.context + 0x58) & kCbFault;
            if (fault) d.smmu.write(d.bank.context + 0x58, fault);
            if (!giveSmmu()) fault |= 1;
        }
    }
    const uint32_t glob = d.gsi.read(0x25200);
    const uint32_t gen = d.gsi.read(0x2520c);
    if ((glob & 1u) != 0u) {
        const uint32_t errLog = d.gsi.read(kGsiError);
        publish(gStats.gsiErr, errLog);
        const uint32_t cnt = __atomic_add_fetch(&gStats.gsiErrCnt, 1u, __ATOMIC_RELAXED);
        d.gsi.write(kGsiError, 0);
        d.gsi.write(kGsiErrorClear, UINT32_MAX);
        if (cnt <= 4u) kprintf("XGPU XBB IPA gsi_err=0x%x glob=0x%x gen=0x%x\n", errLog, glob, gen);
    }
    if (glob != 0u) d.gsi.write(0x25208, glob);
    if (gen != 0u) d.gsi.write(0x25214, gen);
    if (fault || ucFault) {
        if (ucFault) publish(gStats.ucOk, 0);
        disableData(d, fault ? "smmu-fault" : "uc-error", EIO);
        stopInactiveChannels(d);
        return false;
    }
    advanceQmi(d);
    if (!d.active) { stopInactiveChannels(d); return false; }
    unsigned work = drainRx(d, kLan, nullptr);
    bool txReclaimed = !d.wan;
    if (d.active && d.wan) {
        if (tryTxLock()) {
            work += reclaimTx(d, kTxSlots);
            unlockTx();
            txReclaimed = true;
        }
        if (d.active) {
            publishDataState(d);
            work += drainRx(d, kRx, receive);
        }
    }
    if (d.active && serviceUcInterrupt(d)) {
        publish(gStats.ucOk, 0);
        disableData(d, "uc-error", EIO);
    }
    if (!d.active) {
        stopInactiveChannels(d);
        return work != 0;
    }

    // Leave pending IRQs masked if the TX owner prevented reclaim in this poll.
    if (!txReclaimed) return work != 0;
    // GSI can latch completions while the rings are drained.
    clearGsiIeob(d);
    if (d.irqAttached[0] && __atomic_exchange_n(&d.irqPending[0], 0, __ATOMIC_ACQ_REL))
        armcpu_spi_unmask_owned(kIpaIntid);
    if (d.irqAttached[1] && __atomic_exchange_n(&d.irqPending[1], 0, __ATOMIC_ACQ_REL))
        armcpu_spi_unmask_owned(kGsiIntid);
    return work != 0;
}

int xuanyuan_ipa_send(uint32_t mux, const uint8_t *ip, uint32_t length)
{
    auto &d = gIpa;
    if (!mux || mux > 4 || !ip || !length || length > kTxBytes - 12) return EINVAL;
    if (!load(gStats.ready) || !(load(gStats.pdp) & (1u << (mux - 1)))) return ENETDOWN;
    if (!tryTxLock()) return EAGAIN;
    int rc = 0;
    do {
        if (!load(gStats.ready)) { rc = ENETDOWN; break; }
        if (d.pausedMux & (1u << (mux - 1))) { rc = EAGAIN; break; }
        const auto slot = availableTxSlot(d);
        if (slot < 0) { rc = ENOBUFS; break; }
        auto *out = d.channels[kTx].pool.data + slot * kTxBytes;
        const auto frame = xy_ipa_qmap_encode(d.txVersion, d.txVersion == 4, mux, ip, length, out, kTxBytes);
        if (!frame) { rc = EINVAL; break; }
        submitTx(d, slot, frame, length);
    } while (false);
    if (rc) count(gStats.txErr);
    unlockTx();
    return rc;
}

extern "C" bool coachz_modem_ipa_link_ready(void)
{
    return load(gStats.qmiStage) == 4;
}

static void formatIpaSummary(char (&text)[kIpaSummaryBytes])
{
    const auto failStep = load(gStats.failStep);
    char badEvent[88] = "none";
    if (load(gStats.badEvLogged) == kBadEventReady) {
        snprintf(badEvent, sizeof(badEvent), "%u:%u:%u:%x:%u:%u:%u:%u",
                 load(gStats.badIx), load(gStats.badCh), load(gStats.badType), load(gStats.badCode),
                 load(gStats.badLen), load(gStats.badIdx), load(gStats.badCons), load(gStats.badPend));
    }
    snprintf(text, sizeof(text),
        "pas=%u smmu_cb=%u smmu_ok=%u gsi_ok=%u uc_ok=%u smp2p_in=%u smp2p_out=%u "
        "qmi_stage=%u ready=%u qmap_ver=%u dpm=%u wda=%u pdp_mask=%u tx_ok=%llu tx_err=%llu "
        "rx_ok=%llu rx_drop=%llu rx_bytes=%llu tx_bytes=%llu last_err=%d fail_step=%s "
        "flavor=%x sram=%x hw2=%x hw4=%x irq_ipa=%llu irq_gsi=%llu"
        " gsi_err=%x gsi_err_cnt=%u fltr=%u qmi_rx=%u"
        " gsi_note=%u pop_err=%u ev_ptr_err=%u coal=%u bad_ev=%s",
        load(gStats.pas), load(gStats.smmuCb), load(gStats.smmuOk), load(gStats.gsiOk), load(gStats.ucOk),
        load(gStats.smpIn), load(gStats.smpOut), load(gStats.qmiStage), load(gStats.ready), load(gStats.qmapVer),
        load(gStats.dpm), load(gStats.wda), load(gStats.pdp), load(gStats.txOk), load(gStats.txErr),
        load(gStats.rxOk), load(gStats.rxDrop), load(gStats.rxBytes), load(gStats.txBytes), load(gStats.lastErr),
        failStep ? failStep : "none", load(gStats.flavor), load(gStats.sram), load(gStats.hw2),
        load(gStats.hw4), load(gStats.irqIpa), load(gStats.irqGsi),
        load(gStats.gsiErr), load(gStats.gsiErrCnt), load(gStats.fltrCnt), load(gStats.qmiRx),
        load(gStats.gsiNote), load(gStats.popErr), load(gStats.evPtrErr), load(gStats.coalesced), badEvent);
}

void xuanyuan_ipa_log_summary()
{
    char text[kIpaSummaryBytes];
    formatIpaSummary(text);
    kprintf("XGPU XBB IPA STAT %s\n", text);
}

SYSCTL_DECL(_kern);
static int sysctlIpa SYSCTL_HANDLER_ARGS
{
    char text[kIpaSummaryBytes];
    formatIpaSummary(text);
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}

SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_bb_ipa, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                  nullptr, 0, sysctlIpa, "A", "IPA data path state");

void xuanyuan_ipa_register_sysctl()
{
    sysctl_register_oid(&sysctl__kern_xuanyuan_bb_ipa);
}
