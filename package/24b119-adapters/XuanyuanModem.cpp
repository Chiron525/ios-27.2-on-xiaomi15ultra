// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#include "Adreno830Device.h"
#include "FatVolume.h"
#include "QcomBaseband.h"
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "Sm8750AossQmp.h"
#include "XuanyuanAdspMemory.h"
#include "XuanyuanModemIpa.h"
#include "XuanyuanGps.h"

extern "C" {
int xuanyuan_modem_firmware_open(uint64_t *blocks);
int xuanyuan_modem_firmware_read(uint64_t relative, uint32_t blocks, void *destination);
int xuanyuan_adsp_firmware_open(uint64_t *blocks);
int xuanyuan_adsp_firmware_read(uint64_t relative, uint32_t blocks, void *destination);
int xuanyuan_efs_open(uint32_t partition, uint64_t *blocks);
int xuanyuan_efs_read(uint32_t partition, uint64_t relative, uint32_t blocks, void *destination);
uint64_t xuanyuan_efs_lun5_write_count(void);
extern volatile int32_t xuanyuan_adsp_diag[4];
extern volatile uint32_t sm8750_aoss_qmp_owner;
extern kmod_info_t g_kernel_kmod_info;
void xuanyuan_baseband_init_classes(void) __asm__("__GLOBAL__sub_I_coachz_baseband.cpp");
}

namespace {
constexpr uint32_t kSector = 4096, kTransfer = 256 * 1024, kWindow = 4 * 1024 * 1024;
constexpr uint32_t kZeroWindow = 8 * 1024 * 1024;
constexpr uint16_t kRemote = 1, kCrashItem = 421, kSmpIn = 435, kSmpOut = 428;
constexpr uint16_t kGlinkDesc = 478, kGlinkTx = 479, kGlinkRx = 480;
constexpr uint32_t kSmpBell = (2u << 16) | QCOM_IPCC_SIGNAL_SMP2P;
constexpr uint32_t kGlinkBell = (2u << 16) | QCOM_IPCC_SIGNAL_GLINK_QMP;
constexpr uint32_t kFatal = 1u << 0, kReady = 1u << 1, kHandover = 1u << 2;
constexpr uint32_t kSmpMask = kFatal | kReady | kHandover;

struct Range { uint64_t base, size; };
constexpr Range kCommandDb = {0x81c60000, 0x20000};
constexpr Range kSmem = {0x81d00000, 0x200000};
constexpr Range kDsm[] = {{0x84a00000, 0x04900000}, {0x89300000, 0x00a80000}};
constexpr Range kScmStage = {0x8af00000, 0x1000};
constexpr Range kPasStage = {0x8af04000, 0x10000};
constexpr uint32_t kPasSlotBytes = 0x4000;
constexpr uint64_t kIpaPasStage = 0x8af0c000;
static_assert(kIpaPasStage == kPasStage.base + 2 * kPasSlotBytes);
constexpr Range kRmtfs = {0x8b000000, 0x400000};
constexpr Range kDhms = {0x8b400000, 0x500000};
constexpr Range kMpss = {0x8ba00000, 0x0f600000};
constexpr Range kDtb = {0x9b000000, 0x80000};
constexpr Range kIpa[2] = {{0x9b080000, 0x10000}, {0x9b090000, 0xa000}};
constexpr Range kReserved[] = {kCommandDb, kSmem, kDsm[0], kDsm[1], kScmStage, kPasStage,
                               kRmtfs, kDhms, kMpss, kDtb, kIpa[0], kIpa[1]};
constexpr unsigned kEfsCount = 4, kRmtfsFiles = kEfsCount + 3;
constexpr unsigned kQrtrPacket = 4096, kQrtrIntents = 16, kTxSlots = 64;

bool overlaps(Range a, Range b)
{
    return a.base < b.base + b.size && b.base < a.base + a.size;
}

bool carveoutsSafe()
{
    const auto *args = static_cast<const boot_args *>(PE_state.bootArgs);
    if (!args || !args->memSize || args->physBase > UINT64_MAX - args->memSize) return false;
    const auto &v = args->Video;
    if (v.v_height && v.v_rowBytes > UINT64_MAX / v.v_height) return false;
    const Range fb = {v.v_baseAddr, v.v_rowBytes * v.v_height};
    if (fb.size && fb.base > UINT64_MAX - fb.size) return false;
    const Range ram = {args->physBase, args->memSize};
    for (unsigned i = 0; i < sizeof(kReserved) / sizeof(kReserved[0]); ++i) {
        if (overlaps(kReserved[i], ram) || (fb.size && overlaps(kReserved[i], fb))) return false;
        for (unsigned j = 0; j < i; ++j)
            if (overlaps(kReserved[i], kReserved[j])) return false;
    }
    return true;
}

struct Mapping {
    IOMemoryMap *map;
    volatile uint8_t *base;

    bool open(Range range, IOOptionBits cache = kIOMapInhibitCache, const char **failedStage = nullptr)
    {
        close();
        const char *stage = "withRange";
        if (auto *memory = IODeviceMemory::withRange(range.base, range.size)) {
            stage = "map";
            map = memory->map(kIOMapAnywhere | cache);
            memory->release();
            if (map) {
                stage = "getVirtualAddress";
                base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
                if (base) return true;
                close();
            }
        }
        if (failedStage) *failedStage = stage;
        return false;
    }

    void close()
    {
        if (map) map->release();
        *this = {};
    }

    uint32_t read(unsigned offset) const { return *reinterpret_cast<volatile uint32_t *>(base + offset); }
    void write(unsigned offset, uint32_t value) const
    {
        *reinterpret_cast<volatile uint32_t *>(base + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

struct Image {
    FatVolume *volume;
    FatFile mdt, pieces[QCOM_MDT_MAX_SEGMENTS];
    bool inlinePiece[QCOM_MDT_MAX_SEGMENTS];
    QcomMdtSplit split;
    QcomMdtImage layout;
};

struct EfsFile {
    uint8_t *snapshot, *overlay;
    uint32_t size, node;
    bool open;
};
struct TxPacket { unsigned length; uint8_t bytes[kQrtrPacket]; };
struct Server { uint32_t service, instance, node, port; };
constexpr unsigned kTftpSessions = 8, kTftpRamFiles = 16, kTftpPathBytes = 120;
constexpr unsigned kTftpBlock = 512, kTftpMaxBlock = 3584;
constexpr unsigned kTftpMaxFileBytes = 256 * 1024, kTftpRamBudget = 1024 * 1024;
struct TftpEndpoint { uint32_t peerNode, port, localPort; };
struct TftpRamFile {
    uint8_t *data;
    uint32_t size, capacity, node;
    bool present;
    char path[kTftpPathBytes];
};
struct TftpTransfer {
    FatFile file;
    TftpEndpoint peer;
    TftpRamFile *ram;
    uint8_t *staging;
    uint32_t capacity, offset, limit, fileSize, idleMs, idleLimitMs;
    uint16_t block, blockSize, lastLength;
    bool writing, info, awaitingOackAck, finished;
};

struct FirmwareSector {
    uint64_t block;
    uint8_t bytes[kSector];
};

enum ImssState : uint8_t { ImssIdle, ImssRunning, ImssReady, ImssPartial, ImssSkipped, ImssFailed };
enum ImssPhase : uint8_t { ImssBind, ImssRead };
struct ImssSubscription {
    ImssState state;
    int8_t imsBefore, imsAfter, volte, sms;
};
struct ImssProbe {
    uint32_t node, port, indications;
    uint64_t dueMs;
    uint16_t pending;
    uint8_t sub, readRetries;
    ImssPhase phase;
    ImssSubscription result[2];
};
static uint32_t gImssSnapshot; // Atomically published by the modem poll worker.

struct Modem {
    Mapping smemMap, hwlock, ipcc, aoss, shared;
    Sm8750Scm *scm;
    QcomSmem smem;
    QcomSmemPartition smemPartition;
    QcomSmp2p smp;
    QcomGlink glink;
    QcomGlinkChannel *channel;
    FatVolume fat, ipaFat;
    Image image;
    uint64_t firmwareBlocks, ipaFirmwareBlocks;
    FirmwareSector firmwareSector, ipaSector;
    uint8_t *transfer;
    uint8_t *rxIntents;
    TxPacket tx[kTxSlots];
    unsigned txHead, txCount;
    Server servers[128];
    unsigned serverCount;
    ImssProbe imss;
    uint16_t imssTxn; // Survives endpoint resets so stale responses cannot complete a new request.
    EfsFile efs[kRmtfsFiles];
    uint32_t rmtfsDmaBytes;
    bool dhmsAssigned;
    uint32_t dhmsNode, dhmsProc;
    TftpTransfer tftp[kTftpSessions];
    TftpRamFile tftpRam[kTftpRamFiles];
    uint32_t tftpRamBytes;
    uint8_t tftpPacket[4 + kTftpMaxBlock];
    uint32_t slave, idleMs, ipaSmpIn;
    int ipaSmpOut;
    bool ipaSmpSeen, ipaAnnounced;
    bool glinkReady, hello, qrtrDiscovered, assigned, dtbClaimed, modemClaimed;
    bool pdReplyLogged, rmtfsOpenLogged, rmtfsTransferLogged;
};
// The bridge invokes transport callbacks only from coachz_baseband_poll().
Modem *gModem;
uint32_t gStarted, gMpssBoot, gSmpState, gGlinkUp, gServerCount, gBootStage;
uint32_t gGlinkInit, gGlinkVer, gGlinkRxMsgs, gGlinkTxMsgs, gGlinkRxData;
uint32_t gQrtrRx, gQrtrDrop, gQrtrHello, gQrtrSrvPeak, gQrtrLookups;
uint32_t gPdReqs, gRmtfsOpens, gTftpReqs;
uint64_t gRmtfsReads, gRmtfsWrites;
uint32_t gRmtfsErrs, gRmtfsAllocs, gRmtfsOpenMask, gEfsNonZeroMask;
uint32_t gDhmsQueries, gDhmsAllocs, gDhmsErrs;
uint32_t gLicReqs, gLicLastMsg, gLicLastSec, gLicLastLen;
uint32_t gTftpOk, gTftpErr, gTftpOack, gTftpRo, gTftpRw;
constexpr size_t kTftpErrorSummaryBytes = 512;
struct TftpErrorEntry {
    uint16_t op, error;
    char path[65];
};
static TftpErrorEntry gTftpErrors[8];
static unsigned gTftpErrorCount;
static char gQrtrTrace[512];
static unsigned gQrtrTraceLen;
static char gCrashReason[192];
static bool gCrashCaptured;
static uint32_t gCrashUptimeSec = 0;
using ReceiveIp = void (*)(uint32_t, const uint8_t *, uint32_t, uint32_t);
ReceiveIp gReceiveIp;

template<bool Ipa>
int readFirmware(void *context, uint64_t offset, void *destination, size_t size)
{
    auto &m = *static_cast<Modem *>(context);
    auto &cache = Ipa ? m.ipaSector : m.firmwareSector;
    const auto readBlocks = Ipa ? xuanyuan_adsp_firmware_read : xuanyuan_modem_firmware_read;
    const uint64_t bytes = (Ipa ? m.ipaFirmwareBlocks : m.firmwareBlocks) * kSector;
    if (offset > bytes || size > bytes - offset) return EINVAL;
    auto *out = static_cast<uint8_t *>(destination);
    while (size) {
        const uint64_t block = offset / kSector;
        const auto within = offset % kSector;
        size_t take;
        if (!within && size >= kSector) {
            const uint32_t count = (size < kTransfer ? size : kTransfer) / kSector;
            if (!readBlocks(block, count, out)) return EIO;
            take = count * kSector;
        } else {
            if (cache.block != block) {
                cache.block = UINT64_MAX;
                if (!readBlocks(block, 1, cache.bytes)) return EIO;
                cache.block = block;
            }
            take = size < kSector - within ? size : kSector - within;
            memcpy(out, cache.bytes + within, take);
        }
        offset += take;
        out += take;
        size -= take;
    }
    return 0;
}

int readPiece(void *context, unsigned index, uint64_t offset, void *destination, size_t bytes)
{
    auto &image = *static_cast<Image *>(context);
    if (image.inlinePiece[index])
        return fat_read(image.volume, &image.mdt, image.split.piece[index].offset + offset, destination, bytes);
    return fat_read(image.volume, &image.pieces[index], offset, destination, bytes);
}

int readImage(void *context, uint64_t offset, void *destination, size_t bytes)
{
    auto &image = *static_cast<Image *>(context);
    return qcom_mdt_split_read(&image.split, readPiece, &image, offset, destination, bytes);
}

int openImage(Modem &m, const char *name, bool ipa)
{
    auto &image = m.image;
    image = {};
    image.volume = ipa ? &m.ipaFat : &m.fat;
    char path[48];
    snprintf(path, sizeof(path), "image/%s.mdt", name);
    int rc = fat_open(image.volume, path, &image.mdt);
    if (rc) return rc;
    const uint32_t mdtBytes = image.mdt.size;
    if (!mdtBytes || mdtBytes > kPasSlotBytes) return EFTYPE;
    if ((rc = fat_read(image.volume, &image.mdt, 0, m.transfer, mdtBytes)) ||
        (rc = qcom_mdt_split(&image.split, m.transfer, mdtBytes))) return rc;
    const uint64_t blocks = ipa ? m.ipaFirmwareBlocks : m.firmwareBlocks;
    if (image.split.size > blocks * kSector || (ipa && image.split.count != 5)) return EFTYPE;
    for (unsigned i = 0; i < image.split.count; ++i) {
        const auto &piece = image.split.piece[i];
        if (!piece.size) continue;
        snprintf(path, sizeof(path), "image/%s.b%02u", name, i);
        const int find = i || ipa ? fat_open(image.volume, path, &image.pieces[i]) : FatNotFound;
        if (!ipa && find == FatNotFound && piece.offset <= image.mdt.size && piece.size <= image.mdt.size - piece.offset)
            image.inlinePiece[i] = true;
        else if (find || image.pieces[i].size < piece.size)
            return EFTYPE;
    }
    return qcom_mdt_parse(&image.layout, image.split.size, readImage, &image);
}

void zeroWcomb(volatile uint8_t *destination, size_t bytes)
{
    while (bytes && (reinterpret_cast<uintptr_t>(destination) & (alignof(uint64_t) - 1))) {
        *destination++ = 0;
        --bytes;
    }
    auto *words = reinterpret_cast<volatile uint64_t *>(destination);
    while (bytes >= sizeof(*words)) {
        *words++ = 0;
        bytes -= sizeof(*words);
    }
    destination = reinterpret_cast<volatile uint8_t *>(words);
    while (bytes) {
        *destination++ = 0;
        --bytes;
    }
}

int copyImage(Modem &m, Range region, bool relative)
{
    auto &image = m.image;
    Mapping map = {};
    uint64_t mapOffset = UINT64_MAX;
    int rc = 0;
    for (unsigned i = 0; !rc && i < image.layout.count; ++i) {
        const auto &part = image.layout.segment[i];
        if (!part.load) continue;
        uint64_t offset = 0;
        if (relative) {
            offset = part.address - image.layout.min_address;
            if (offset > region.size || part.memory_size > region.size - offset) { rc = EFTYPE; break; }
        } else if ((rc = qcom_mdt_place(&image.layout, i, region.base, region.size, &offset))) {
            break;
        }
        for (uint64_t copied = 0; copied < part.memory_size;) {
            const uint64_t position = offset + copied;
            const uint64_t windowOffset = position & ~(uint64_t(kWindow) - 1);
            const auto remainingWindow = region.size - windowOffset;
            const auto windowBytes = remainingWindow < kWindow ? remainingWindow : kWindow;
            if (windowOffset != mapOffset) {
                __asm__ volatile("dsb sy" ::: "memory");
                map.close();
                if (!map.open({region.base + windowOffset, windowBytes}, kIOMapWriteCombineCache)) {
                    rc = ENOMEM;
                    break;
                }
                mapOffset = windowOffset;
            }
            const auto within = position - mapOffset;
            const bool file = copied < part.file_size;
            const auto remaining = (file ? part.file_size : part.memory_size) - copied;
            auto count = windowBytes - within;
            if (count > remaining) count = remaining;
            if (count > kTransfer) count = kTransfer;
            if (file) {
                if ((rc = readImage(&image, part.file_offset + copied, m.transfer, count))) break;
                xuanyuan_adsp_write_memory<false>(map.base + within, m.transfer, count);
            } else {
                xuanyuan_adsp_write_memory<true>(map.base + within, nullptr, count);
            }
            copied += count;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    map.close();
    return rc;
}

void logScmFailure(const char *operation, Sm8750ScmStatus status, const Sm8750SmcResult &result)
{
    kprintf("XGPU XBB %s failed status=%d x0=%lld x1=%llu\n", operation, status, result.x0, result.x1);
}

int startImage(Modem &m, const char *name, Range region, uint32_t pas, uint64_t stageBase, bool &claimed)
{
    int rc = openImage(m, name, pas == 15);
    if (rc) return rc;
    const auto &image = m.image;
    const uint32_t mdtBytes = image.mdt.size;
    const uint64_t span = qcom_mdt_span(&image.layout);
    if (mdtBytes != qcom_mdt_metadata_size(&image.layout) || !span || span > region.size ||
        (pas == 15 && ((image.layout.min_address & 0xfff) || image.layout.max_address > UINT64_MAX - 0xfff)))
        return EFTYPE;

    kprintf("XGPU XBB PAS begin name=%s pas=0x%x mdt=%u stage=0x%llx span=0x%llx\n",
            name, pas, mdtBytes, stageBase, span);
    Mapping map = {};
    // Clear the PAS image span, or the whole small DTB carveout, while HLOS owns it.
    constexpr uint64_t kMdtPage = 0x1000;
    const uint64_t alignedSpan = (span + kMdtPage - 1) & ~(kMdtPage - 1);
    const uint64_t zeroBytes = pas != 15 && region.size <= 0x100000 ? region.size : alignedSpan;
    for (uint64_t offset = 0; offset < zeroBytes;) {
        const uint64_t remaining = zeroBytes - offset;
        const uint64_t bytes = remaining < kZeroWindow ? remaining : kZeroWindow;
        if (!map.open({region.base + offset, bytes}, kIOMapWriteCombineCache)) {
            map.close();
            return ENOMEM;
        }
        zeroWcomb(map.base, bytes);
        __asm__ volatile("dsb sy" ::: "memory");
        map.close();
        offset += bytes;
    }

    if (!map.open({stageBase, kPasSlotBytes}, kIOMapWriteCombineCache)) {
        map.close();
        return ENOMEM;
    }
    xuanyuan_adsp_write_memory<true>(map.base, nullptr, kPasSlotBytes);
    rc = fat_read(image.volume, &image.mdt, 0, m.transfer, mdtBytes);
    if (!rc) xuanyuan_adsp_write_memory<false>(map.base, m.transfer, mdtBytes);
    __asm__ volatile("dsb sy" ::: "memory");
    map.close();
    if (rc) return rc;

    Sm8750SmcResult result = {};
    auto status = Sm8750ScmPasInitImage(m.scm, pas, stageBase, &result);
    if (status != Sm8750ScmOk) {
        logScmFailure("PAS init_image", status, result);
        return EIO;
    }
    claimed = true;
    kprintf("XGPU XBB PAS init ok name=%s\n", name);
    status = Sm8750ScmPasMemSetup(m.scm, pas, region.base, span, &result);
    if (status != Sm8750ScmOk) {
        logScmFailure("PAS mem_setup", status, result);
        return EIO;
    }
    kprintf("XGPU XBB PAS mem_setup ok name=%s\n", name);
    // A write-combining map uses uncached stores. The DSB in copyImage
    // drains them to the carveout before the TrustZone calls.
    if ((rc = copyImage(m, region, pas == 15))) return rc;
    kprintf("XGPU XBB PAS copy ok name=%s\n", name);
    status = Sm8750ScmPasAuthAndReset(m.scm, pas, &result);
    if (status != Sm8750ScmOk) {
        logScmFailure("PAS auth_and_reset", status, result);
        return EIO;
    }
    kprintf("XGPU XBB PAS auth ok name=%s\n", name);
    return 0;
}

bool assignMemory(Modem &m, Range range, uint32_t source, uint32_t target, uint32_t second = 0)
{
    constexpr uint32_t kAssign = 0x16, kArgInfo = 0x1117;
    struct VmPermission { uint32_t vmid, permissions; uint64_t context; uint32_t contextSize, pad; };
    static_assert(sizeof(VmPermission) == 24);
    struct alignas(64) Table {
        uint32_t sources[16];
        alignas(64) Range memory;
        alignas(64) VmPermission destinations[2];
        // x5 points to the seven 64-bit slots for logical SCM arguments 3 through 9.
        alignas(64) uint64_t extended[7];
    };
    static_assert(sizeof(Table) <= kScmStage.size);
    Mapping staging = {};
    if (!staging.open(kScmStage, kIOMapWriteCombineCache)) {
        staging.close();
        kprintf("XGPU XBB assignMemory staging failed\n");
        return false;
    }
    Table table = {};
    table.sources[0] = source;
    if (second && source != 3 && target == 3) {
        // Relinquish both owners when rolling the shared region back.
        table.sources[1] = second;
    }
    table.memory = range;
    table.destinations[0] = {target, 6, 0, 0, 0};
    const bool share = second && source == 3;
    if (share) table.destinations[1] = {second, 6, 0, 0, 0};
    table.extended[0] = sizeof(uint32_t) * (table.sources[1] ? 2 : 1);
    table.extended[1] = kScmStage.base + offsetof(Table, destinations);
    table.extended[2] = sizeof(VmPermission) * (share ? 2 : 1);
    xuanyuan_adsp_write_memory<false>(staging.base, reinterpret_cast<const uint8_t *>(&table), sizeof(table));
    __asm__ volatile("dsb sy" ::: "memory");
    const uint64_t args[4] = {kScmStage.base + offsetof(Table, memory), sizeof(Range),
                              kScmStage.base + offsetof(Table, sources), kScmStage.base + offsetof(Table, extended)};
    Sm8750SmcResult result = {};
    const auto status = Sm8750ScmCall(m.scm, SM8750_SCM_FID(0, Sm8750ScmSvcMp, kAssign), kArgInfo, args, &result);
    staging.close();
    if (status != Sm8750ScmOk || result.x1) {
        logScmFailure("assignMemory", status, result);
        return false;
    }
    return true;
}

volatile uint8_t *findItem(Modem &m, uint16_t id, uint32_t min, uint32_t *length = nullptr,
                           const QcomSmemPartition *partition = nullptr)
{
    uint32_t offset = 0, size = 0;
    if (qcom_smem_find(&m.smem, partition ? partition : &m.smemPartition, id, &offset, &size) ||
        size < min || (offset & 3) || offset > m.smem.size || size > m.smem.size - offset)
        return nullptr;
    if (length) *length = size;
    return m.smem.base + offset;
}

void sanitizeCrashReason(const volatile uint8_t *item, uint32_t length, char (&text)[97])
{
    uint32_t used = 0;
    if (item) {
        for (; used < length && used < sizeof(text) - 1u; ++used) {
            const uint8_t byte = item[used];
            if (!byte) break;
            if (byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n' ||
                byte == '=' || byte == '"' || byte == '\'') {
                text[used] = '_';
            } else {
                text[used] = byte < 0x20u || byte > 0x7eu ? '.' : static_cast<char>(byte);
            }
        }
    }
    if (!used) {
        constexpr char empty[] = "empty";
        for (; used < sizeof(empty) - 1u; ++used) text[used] = empty[used];
    }
    text[used] = '\0';
}

void captureCrashReason(Modem &m)
{
    // The modem worker is the only writer. Publish the completed string to sysctl readers.
    if (__atomic_load_n(&gCrashCaptured, __ATOMIC_RELAXED)) return;
    uint64_t now = 0, ns = 0;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now, &ns);
    const uint32_t uptimeSec = static_cast<uint32_t>(ns / 1000000000ull);
    uint32_t length = 0;
    auto *item = findItem(m, kCrashItem, 1, &length);
    if (!item) {
        QcomSmemPartition global = {};
        if (!qcom_smem_partition(&m.smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global))
            item = findItem(m, kCrashItem, 1, &length, &global);
    }

    if (item && length) {
        // SMEM item 421 contains MPSS firmware assertion text.
        char text[97];
        sanitizeCrashReason(item, length, text);
        snprintf(gCrashReason, sizeof(gCrashReason), "present=1 bytes=%u reason=%s", length, text);
    } else {
        snprintf(gCrashReason, sizeof(gCrashReason), "present=%u bytes=%u", item ? 1u : 0u, item ? length : 0u);
    }
    __atomic_store_n(&gCrashUptimeSec, uptimeSec ? uptimeSec : 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gCrashCaptured, true, __ATOMIC_RELEASE);
    kprintf("XGPU XBB MPSS crash %s\n", gCrashReason);
}

volatile uint8_t *reserveItem(Modem &m, uint16_t id, uint32_t bytes)
{
    for (unsigned i = 0; i < 1000; ++i) {
        m.hwlock.write(0, 1);
        if (m.hwlock.read(0) == 1) {
            const int rc = qcom_smem_alloc(&m.smem, &m.smemPartition, id, bytes);
            m.hwlock.write(0, 0);
            return !rc || rc == QcomSmemExists ? findItem(m, id, bytes) : nullptr;
        }
        IODelay(10);
    }
    return nullptr;
}

void ringGlink(void *context)
{
    static_cast<Modem *>(context)->ipcc.write(QCOM_IPCC_SEND, kGlinkBell);
}

int voteModem(Modem &m)
{
    const auto *db = adreno830_cmd_db();
    const auto *io = adreno830_drv2_io();
    if (!db || db->bytes != kCommandDb.size || !io) return ENXIO;
    Sm8750RpmhArc rail = {};
    unsigned count = 0;
    int rc = Sm8750CmdDbArc(db, "mss.lvl", &rail.addr, rail.vlvl, &count);
    if (rc) return rc;
    rail.count = count;
    rail.present = 1;
    Sm8750RpmhCmd command = {};
    command.addr = rail.addr;
    rc = Sm8750RpmhArcLevel(&rail, 0x140, &command.data);
    if (rc) {
        rc = Sm8750RpmhArcTop(&rail, &command.data);
        if (rc) {
            kprintf("XGPU XBB mss.lvl fallback failed rc=%d\n", rc);
            return rc;
        }
    }
    Sm8750RpmhResult vote = {};
    if ((rc = Sm8750RpmhWriteActive(io, &command, 1, 1, &vote))) return rc;

    uint32_t auxMask = 0;
    Sm8750RpmhCmd auxiliary = {};
    constexpr struct { const char *name; unsigned bit; } auxArcs[] = {
        {"mx.lvl", 5}, {"cx.lvl", 0},
    };
    for (const auto &request : auxArcs) {
        Sm8750RpmhArc arc = {};
        if (Sm8750CmdDbArc(db, request.name, &arc.addr, arc.vlvl, &count)) continue;
        arc.count = count;
        arc.present = 1;
        auxiliary.addr = arc.addr;
        if ((!Sm8750RpmhArcLevel(&arc, 0x180, &auxiliary.data) ||
             !Sm8750RpmhArcTop(&arc, &auxiliary.data)) &&
            !Sm8750RpmhWriteActive(io, &auxiliary, 1, 1, &vote)) {
            auxMask |= 1u << request.bit;
        }
    }

    constexpr uint32_t kProxyBootKbps = 100000;
    const char *const bcmNames[] = {"CE0", "MC0", "SH0"};
    for (unsigned i = 0; i < sizeof(bcmNames) / sizeof(bcmNames[0]); ++i) {
        uint32_t unit = 0;
        uint16_t width;
        uint8_t vcd;
        if (Sm8750CmdDbBcm(db, bcmNames[i], &auxiliary.addr, &unit, &width, &vcd)) {
            Sm8750CmdDbEntry entry = {};
            if (Sm8750CmdDbFind(db, bcmNames[i], Sm8750CmdDbSlaveBcm, &entry)) continue;
            auxiliary.addr = entry.addr;
        }
        // The modem proxy uses unscaled kB/s and keeps at least one BCM unit.
        uint32_t units = unit ? kProxyBootKbps * 1000u / unit : 0;
        if (!units) units = 1;
        if (units > Sm8750RpmhBcmVoteMask) units = Sm8750RpmhBcmVoteMask;
        auxiliary.data = Sm8750BcmCommand(1, 1, units, units);
        if (!Sm8750RpmhWriteActive(io, &auxiliary, 1, 1, &vote)) auxMask |= 1u << (i + 1);
    }

    Sm8750CmdDbEntry acv = {};
    if (!Sm8750CmdDbFind(db, "ACV", Sm8750CmdDbSlaveBcm, &acv)) {
        auxiliary = {acv.addr, (1u << 30) | (1u << 29) | (1u << 14) | 1u};
        if (!Sm8750RpmhWriteActive(io, &auxiliary, 1, 1, &vote)) auxMask |= 1u << 4;
    }

    // The RF and clock rails are shared and stay enabled after modem shutdown.
    constexpr struct { const char *name; uint32_t mv, mode; } vrmVotes[] = {
        {"ldof3", 1800, 7}, {"ldof2", 1200, 7}, {"smpd4", 876, 0},
        {"smpf5", 876, 0}, {"smpg3", 1860, 0}, {"smpi7", 1312, 0},
        {"clka1", 0, 0}, {"clka3", 0, 0},
    };
    unsigned vrmOk = 0;
    for (const auto &request : vrmVotes) {
        uint32_t address = 0;
        if (Sm8750CmdDbVrm(db, request.name, &address)) continue;
        Sm8750RpmhCmd commands[3];
        unsigned n = 0;
        if (request.mv) commands[n++] = {address, request.mv};
        if (request.mode) commands[n++] = {address + 8, request.mode};
        commands[n++] = {address + 4, 1};
        if (!Sm8750RpmhWriteActive(io, commands, n, (1u << n) - 1, &vote)) ++vrmOk;
    }

    for (unsigned i = 0; i < 1000; ++i) {
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&sm8750_aoss_qmp_owner, &expected, 0x4d505353u, false,
                                          __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            IOSleep(1);
            continue;
        }
        auto read = [](void *map, uint32_t offset) { return static_cast<Mapping *>(map)->read(offset); };
        auto write = [](void *map, uint32_t offset, uint32_t value) { static_cast<Mapping *>(map)->write(offset, value); };
        auto delay = [](void *, unsigned us) { if (us >= 1000) IOSleep(us / 1000); else IODelay(us); };
        const Sm8750AossQmpIo ram = {&m.aoss, read, write, delay}, ipcc = {&m.ipcc, read, write, delay};
        Sm8750AossQmp qmp = {};
        Sm8750AossQmpInit(&qmp, &ram, Sm8750AossQmpMsgramBytes, &ipcc);
        rc = Sm8750AossQmpSend(&qmp, "{class: image, res: load_state, name: modem, val: on}");
        __atomic_store_n(&sm8750_aoss_qmp_owner, 0u, __ATOMIC_RELEASE);
        if (!rc) kprintf("XGPU XBB vote ok mss_hlvl=%u aux=0x%x vrm=%u\n", command.data, auxMask, vrmOk);
        return rc;
    }
    return EBUSY;
}

#include "XuanyuanModemServices.inc"

void closeModemMappings(Modem &m)
{
    m.smp = {};
    m.smemPartition = {};
    m.smem = {};
    m.shared.close();
    m.aoss.close();
    m.ipcc.close();
    m.hwlock.close();
    m.smemMap.close();
}

int openModemMappings(Modem &m)
{
    constexpr struct {
        Mapping Modem::*target;
        const char *name;
        Range range;
        IOOptionBits cache;
    } mappings[] = {
        {&Modem::smemMap, "smem", kSmem, kIOMapInhibitCache},
        {&Modem::hwlock, "hwlock", {0x01f43000, 0x1000}, kIOMapInhibitCache},
        {&Modem::ipcc, "ipcc", {0x00406000, 0x1000}, kIOMapInhibitCache},
        {&Modem::aoss, "aoss", {0x0c300000, Sm8750AossQmpMsgramBytes}, kIOMapInhibitCache},
        {&Modem::shared, "rmtfs", kRmtfs, kIOMapWriteCombineCache},
    };
    constexpr unsigned kAttempts = 3, kRetryDelayMs = 20;
    for (unsigned i = 0; i < sizeof(mappings) / sizeof(mappings[0]); ++i) {
        const auto &entry = mappings[i];
        for (unsigned attempt = 1; attempt <= kAttempts; ++attempt) {
            const char *stage = nullptr;
            if ((m.*entry.target).open(entry.range, entry.cache, &stage)) break;
            const bool exhausted = attempt == kAttempts;
            // IOKit reports a null result here, so keep the existing startup errno.
            kprintf("XGPU XBB prepare %s step=iomap idx=%u rc=%d resource=%s stage=%s attempt=%u/%u\n",
                    exhausted ? "fail" : "retry", i, ENOMEM, entry.name, stage, attempt, kAttempts);
            if (exhausted) {
                closeModemMappings(m);
                return ENOMEM;
            }
            IOSleep(kRetryDelayMs);
        }
    }
    return 0;
}

static void releasePrepareBuffers(Modem &m)
{
    for (auto &f : m.efs) {
        if (f.overlay) {
            bzero(f.overlay, f.size);
            IOFreeData(f.overlay, f.size);
            f.overlay = nullptr;
        }
        if (f.snapshot) {
            bzero(f.snapshot, f.size);
            IOFreeData(f.snapshot, f.size);
            f.snapshot = nullptr;
        }
        f.size = 0;
        f.open = false;
    }
    if (m.rxIntents) {
        IOFreeData(m.rxIntents, kQrtrPacket * kQrtrIntents);
        m.rxIntents = nullptr;
    }
    if (m.transfer) {
        IOFreeData(m.transfer, kTransfer);
        m.transfer = nullptr;
    }
}

int prepare(Modem &m)
{
    const auto fail = [&m](const char *step, int rc, unsigned idx = 0) {
        kprintf("XGPU XBB prepare fail step=%s idx=%u rc=%d\n", step, idx, rc);
        closeModemMappings(m);
        releasePrepareBuffers(m);
        return rc;
    };

    if (!carveoutsSafe()) return fail("carveouts", EINVAL);
    m.scm = adreno830_scm();
    if (!m.scm || !m.scm->ops || !m.scm->ops->lock) return fail("scm", ENXIO);
    if (!xuanyuan_modem_firmware_open(&m.firmwareBlocks)) return fail("modem_fw_open", ENXIO);
    m.firmwareSector.block = UINT64_MAX;
    m.transfer = static_cast<uint8_t *>(IOMallocData(kTransfer));
    if (!m.transfer) return fail("transfer_alloc", ENOMEM);
    m.rxIntents = static_cast<uint8_t *>(IOMallocData(kQrtrPacket * kQrtrIntents));
    if (!m.rxIntents) return fail("rx_intents_alloc", ENOMEM);
    if (fat_mount(&m.fat, m.firmwareBlocks * kSector, readFirmware<false>, &m)) return fail("fat_mount", EFTYPE);
    uint32_t efsNonZeroMask = 0;
    for (unsigned i = 0; i < kEfsCount; ++i) {
        uint64_t blocks = 0;
        if (!xuanyuan_efs_open(i, &blocks) || blocks > UINT32_MAX / kSector) return fail("efs_open", EIO, i);
        auto &f = m.efs[i];
        f.snapshot = static_cast<uint8_t *>(IOMallocData(blocks * kSector));
        if (!f.snapshot) return fail("efs_alloc", ENOMEM, i);
        f.size = blocks * kSector;
        for (uint64_t offset = 0; offset < blocks;) {
            const uint32_t count = blocks - offset > kTransfer / kSector ? kTransfer / kSector : blocks - offset;
            if (!xuanyuan_efs_read(i, offset, count, f.snapshot + offset * kSector))
                return fail("efs_read", EIO, i);
            offset += count;
        }
        for (uint32_t offset = 0; offset < f.size; ++offset) {
            if (!f.snapshot[offset]) continue;
            efsNonZeroMask |= 1u << i;
            break;
        }
    }
    __atomic_store_n(&gEfsNonZeroMask, efsNonZeroMask, __ATOMIC_RELAXED);
    for (unsigned i = kEfsCount; i < kRmtfsFiles; ++i) m.efs[i].size = kRmtfs.size;

    if (const int rc = openModemMappings(m)) {
        releasePrepareBuffers(m);
        return rc;
    }
    m.smem = {m.smemMap.base, kSmem.size};
    const int smemRc = qcom_smem_partition(&m.smem, QCOM_SMEM_HOST_APPS, kRemote, &m.smemPartition);
    if (smemRc) {
        kprintf("XGPU XBB prepare smem_rc=%d\n", smemRc);
        return fail("smem_part", EIO);
    }
    m.smp.in = reinterpret_cast<volatile uint32_t *>(findItem(m, kSmpIn, QCOM_SMP2P_ITEM_BYTES));
    if (m.smp.in && !qcom_smp2p_check_in(m.smp.in, QCOM_SMEM_HOST_APPS, kRemote)) {
        const int index = qcom_smp2p_find_in(&m.smp, "slave-kernel");
        if (index >= 0 && qcom_smp2p_in_value(&m.smp, index) & (kReady | kHandover))
            return fail("smp2p_busy", EBUSY, unsigned(index));
    }
    xuanyuan_adsp_write_memory<true>(m.shared.base, nullptr, kRmtfs.size);
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}

bool shutdownImage(Modem &m, unsigned pas);

int loadIpa(void *context, bool &claimed)
{
    auto &m = *static_cast<Modem *>(context);
    // IPA shares the read-only modem_a partition with ADSP.
    if (!xuanyuan_adsp_firmware_open(&m.ipaFirmwareBlocks)) return ENXIO;
    m.ipaSector.block = UINT64_MAX;
    if (const int rc = fat_mount(&m.ipaFat, m.ipaFirmwareBlocks * kSector, readFirmware<true>, &m)) return rc;
    return startImage(m, "ipa_fws", kIpa[1], 15, kIpaPasStage, claimed);
}

bool shutdownIpa(void *context)
{
    return shutdownImage(*static_cast<Modem *>(context), 15);
}

int startModem(Modem &m)
{
    int rc = prepare(m);
    if (rc) {
        kprintf("XGPU XBB prepare failed rc=%d\n", rc);
        return rc;
    }
    kprintf("XGPU XBB prepare ok efs=%u\n", kEfsCount);
    if ((rc = voteModem(m))) {
        kprintf("XGPU XBB vote failed rc=%d\n", rc);
        return rc;
    }
    if (!assignMemory(m, kDsm[0], 3, 15)) {
        kprintf("XGPU XBB dsm0 failed rc=%d\n", EIO);
        return EIO;
    }
    kprintf("XGPU XBB assign ok dsm0\n");
    if (!assignMemory(m, kDsm[1], 3, 15)) {
        kprintf("XGPU XBB dsm1 failed rc=%d\n", EIO);
        (void)assignMemory(m, kDsm[0], 15, 3);
        return EIO;
    }
    kprintf("XGPU XBB assign ok dsm1\n");
    const bool shared = assignMemory(m, kRmtfs, 3, 3, 15);
    if (shared) kprintf("XGPU XBB assign ok rmtfs\n");
    if (!shared || (rc = setupSmp(m))) {
        kprintf("XGPU XBB %s failed rc=%d\n", shared ? "smp2p" : "rmtfs", shared ? rc : EIO);
        if (shared) (void)assignMemory(m, kRmtfs, 15, 3, 3);
        (void)assignMemory(m, kDsm[1], 15, 3);
        (void)assignMemory(m, kDsm[0], 15, 3);
        return shared ? rc : EIO;
    }
    m.assigned = true;
    if ((rc = startImage(m, "modem_dtb", kDtb, 0x26, kPasStage.base, m.dtbClaimed))) {
        kprintf("XGPU XBB dtb failed rc=%d\n", rc);
        return rc;
    }
    auto *ipaStats = m.ipaSmpOut >= 0 ? reserveItem(m, kXuanyuanIpaSmemItem, kXuanyuanIpaSmemBytes) : nullptr;
    const auto ipaStatsPa = ipaStats ? kSmem.base + (ipaStats - m.smemMap.base) : 0;
    const XuanyuanIpaOps ipaOps = {&m, loadIpa, shutdownIpa, sendIpaQmi};
    const int ipaRc = xuanyuan_ipa_start(ipaOps, ipaStatsPa, ipaStats);
    if (ipaRc) kprintf("XGPU XBB IPA setup rc=%d\n", ipaRc);
    updateIpaSmp(m, false);
    if ((rc = startImage(m, "modem", kMpss, 4, kPasStage.base + kPasSlotBytes, m.modemClaimed))) {
        kprintf("XGPU XBB modem failed rc=%d\n", rc);
        return rc;
    }
    kprintf("XGPU XBB MPSS PAS started\n");
    return 0;
}

bool shutdownImage(Modem &m, unsigned pas)
{
    const uint64_t args[4] = {pas, 0, 0, 0};
    Sm8750SmcResult result = {};
    return Sm8750ScmCall(m.scm, SM8750_SCM_FID(0, Sm8750ScmSvcPil, QCOM_SCM_PAS_SHUTDOWN),
                         SM8750_SCM_ARGS(1, 0, 0, 0, 0), args, &result) == Sm8750ScmOk && !result.x1;
}

void modemThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "xuanyuan-modem");
    gModem = nullptr;
    void *load = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    int rc = ENXIO;
    if (load) {
        xuanyuan_baseband_init_classes();
        rc = OSMetaClass::postModLoad(load);
    }
    if (!rc) {
        coachz_baseband_set_bootstage(0);
        coachz_baseband_configure(sendQmi, deleteClient);
    }
    kprintf("XGPU XBB IOKit published early rc=%d\n", rc);
    if (rc) return;

    // The GPU deferred hook has already dispatched the ADSP worker. Let it
    // finish UFS, PAS and GLINK startup before this worker uses shared services.
    unsigned adspMode = 0;
    const bool waitForAdsp = PE_parse_boot_argn("xads", &adspMode, sizeof(adspMode)) && adspMode >= 2;
    for (unsigned attempt = 0; waitForAdsp && xuanyuan_adsp_diag[0] < 2 && !xuanyuan_adsp_diag[1]; ++attempt) {
        if (attempt == 180) {
            kprintf("XGPU XBB ADSP startup timeout\n");
            return;
        }
        IOSleep(250);
    }
    auto *m = static_cast<Modem *>(IOMallocZero(sizeof(Modem)));
    if (!m) return;
    if (!(rc = startModem(*m))) {
        gModem = m;
        xuanyuan_gps_bind(sendLocQmi, m);
        __atomic_store_n(&gMpssBoot, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gBootStage, 1u, __ATOMIC_RELEASE);
        coachz_baseband_set_bootstage(1);
        while ((rc = pollLink(*m)) >= 0) IOSleep(rc);
        if (xuanyuan_gps_quiesce() && m->channel && m->channel->up)
            (void)flushQrtr(*m);
        captureCrashReason(*m);
        gModem = nullptr;
        if (m->glinkReady || m->channel) forgetServers(*m);
        coachz_baseband_set_bootstage(0);
        // Drain the bridge's bounded pending TX while its callbacks are inert.
        for (unsigned i = 0; i < 8; ++i) coachz_baseband_poll();
        __atomic_store_n(&gBootStage, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gGlinkUp, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gMpssBoot, 0u, __ATOMIC_RELEASE);
    }
    kprintf("XGPU XBB modem worker stopped rc=%d\n", rc);
    if (__atomic_load_n(&gQrtrTraceLen, __ATOMIC_RELAXED))
        kprintf("XGPU XBB QRTR trace: %.180s\n", gQrtrTrace);
    if (m->glinkReady)
        kprintf("XGPU XBB GLINK stats init=%u ver=%u rx=%u tx=%u unk=%s\n",
                1u, unsigned(m->glink.version_agreed), m->glink.rx_messages, m->glink.tx_messages,
                m->glink.unknown_names);
    xuanyuan_ipa_quiesce();
    if (m->assigned) updateIpaSmp(*m, true);
    // Assignment is recorded only after setupSmp enables both modem doorbells.
    if (m->assigned) {
        m->ipcc.write(QCOM_IPCC_RECV_DISABLE, kSmpBell);
        m->ipcc.write(QCOM_IPCC_RECV_DISABLE, kGlinkBell);
    }
    bool modemStopped = !m->modemClaimed;
    for (unsigned i = 0; !modemStopped && i < 3; ++i) {
        if (i) IOSleep(5);
        modemStopped = shutdownImage(*m, 4);
    }
    // IPA MMIO/DMA may still be in use if MPSS refused shutdown.
    if (modemStopped) {
        xuanyuan_ipa_stop();
        for (unsigned i = 0; m->dhmsAssigned && i < 3; ++i) {
            if (i) IOSleep(5);
            (void)dhmsRelease(*m);
        }
    } else if (m->dhmsAssigned) {
        __atomic_fetch_add(&gDhmsErrs, 1u, __ATOMIC_RELAXED);
    }
    const bool dtbStopped = modemStopped && (!m->dtbClaimed || shutdownImage(*m, 0x26));
    if (m->assigned && dtbStopped) {
        (void)assignMemory(*m, kRmtfs, 15, 3, 3);
        (void)assignMemory(*m, kDsm[1], 15, 3);
        (void)assignMemory(*m, kDsm[0], 15, 3);
    }
    tftpStop(*m);
    releasePrepareBuffers(*m);
    closeModemMappings(*m);
    IOFree(m, sizeof(*m));
}
} // namespace

extern "C" int coachz_modem_data_send(uint32_t mux, const uint8_t *data, uint32_t length)
{
    return xuanyuan_ipa_send(mux, data, length);
}

extern "C" void coachz_modem_data_receiver(void (*receiver)(uint32_t, const uint8_t *, uint32_t, uint32_t))
{
    __atomic_store_n(&gReceiveIp, receiver, __ATOMIC_RELEASE);
}

SYSCTL_DECL(_kern);

static int modemState SYSCTL_HANDLER_ARGS
{
    coachz_baseband_stats stats = {};
    coachz_baseband_get_stats(&stats);
    char state[768];
    const uint32_t imss = __atomic_load_n(&gImssSnapshot, __ATOMIC_ACQUIRE);
    snprintf(state, sizeof(state),
             "mpss_boot=%u smp2p=%u glink=%u qrtr_svcs=%u rmtfs_rd=%llu rmtfs_wr_ram=%llu lun5_phys_wr=%llu dms=%u nas=%u uim=%u wds=%u bootstage=%u"
             " gl_init=%u gl_ver=%u gl_rx=%u gl_tx=%u"
             " gl_rxd=%u q_rx=%u q_drop=%u q_hi=%u q_srv=%u q_lkp=%u pd=%u rfs_o=%u tftp=%u"
             " tftp_ok=%u tftp_err=%u tftp_oack=%u tftp_ro=%u tftp_rw=%u"
             " dhms_q=%u dhms_a=%u dhms_err=%u rfs_err=%u rfs_a=%u rfs_open=0x%x efs_nonzero=0x%x crash_s=%u"
             " lic=%u/%x/%u/%u imss=%s/%d->%d/%d/%s",
             __atomic_load_n(&gMpssBoot, __ATOMIC_ACQUIRE), __atomic_load_n(&gSmpState, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gGlinkUp, __ATOMIC_ACQUIRE), __atomic_load_n(&gServerCount, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gRmtfsReads, __ATOMIC_RELAXED), __atomic_load_n(&gRmtfsWrites, __ATOMIC_RELAXED),
             xuanyuan_efs_lun5_write_count(), !!(stats.server_mask & COACHZ_BB_SERVICE_DMS),
             !!(stats.server_mask & COACHZ_BB_SERVICE_NAS), !!(stats.server_mask & COACHZ_BB_SERVICE_UIM),
             !!(stats.server_mask & COACHZ_BB_SERVICE_WDS), __atomic_load_n(&gBootStage, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gGlinkInit, __ATOMIC_ACQUIRE), __atomic_load_n(&gGlinkVer, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gGlinkRxMsgs, __ATOMIC_ACQUIRE), __atomic_load_n(&gGlinkTxMsgs, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gGlinkRxData, __ATOMIC_ACQUIRE), __atomic_load_n(&gQrtrRx, __ATOMIC_RELAXED),
             __atomic_load_n(&gQrtrDrop, __ATOMIC_RELAXED), __atomic_load_n(&gQrtrHello, __ATOMIC_RELAXED),
             __atomic_load_n(&gQrtrSrvPeak, __ATOMIC_RELAXED), __atomic_load_n(&gQrtrLookups, __ATOMIC_RELAXED),
             __atomic_load_n(&gPdReqs, __ATOMIC_RELAXED), __atomic_load_n(&gRmtfsOpens, __ATOMIC_RELAXED),
             __atomic_load_n(&gTftpReqs, __ATOMIC_RELAXED), __atomic_load_n(&gTftpOk, __ATOMIC_RELAXED),
             __atomic_load_n(&gTftpErr, __ATOMIC_RELAXED), __atomic_load_n(&gTftpOack, __ATOMIC_RELAXED),
             __atomic_load_n(&gTftpRo, __ATOMIC_RELAXED), __atomic_load_n(&gTftpRw, __ATOMIC_RELAXED),
             __atomic_load_n(&gDhmsQueries, __ATOMIC_RELAXED), __atomic_load_n(&gDhmsAllocs, __ATOMIC_RELAXED),
             __atomic_load_n(&gDhmsErrs, __ATOMIC_RELAXED), __atomic_load_n(&gRmtfsErrs, __ATOMIC_RELAXED),
             __atomic_load_n(&gRmtfsAllocs, __ATOMIC_RELAXED), __atomic_load_n(&gRmtfsOpenMask, __ATOMIC_RELAXED),
             __atomic_load_n(&gEfsNonZeroMask, __ATOMIC_RELAXED),
             __atomic_load_n(&gCrashUptimeSec, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gLicReqs, __ATOMIC_RELAXED), __atomic_load_n(&gLicLastMsg, __ATOMIC_RELAXED),
             __atomic_load_n(&gLicLastSec, __ATOMIC_RELAXED), __atomic_load_n(&gLicLastLen, __ATOMIC_RELAXED),
             imssStateName(imss & 7u), int((imss >> 6) & 3u) - 1, int((imss >> 8) & 3u) - 1,
             int((imss >> 10) & 3u) - 1, imssStateName((imss >> 3) & 7u));
    return SYSCTL_OUT(req, state, strlen(state) + 1);
}

static int modemTrace SYSCTL_HANDLER_ARGS
{
    const unsigned length = __atomic_load_n(&gQrtrTraceLen, __ATOMIC_ACQUIRE);
    char trace[sizeof(gQrtrTrace)];
    memcpy(trace, gQrtrTrace, length);
    trace[length] = '\0';
    return SYSCTL_OUT(req, trace, length + 1);
}

static int modemCrash SYSCTL_HANDLER_ARGS
{
    const char *reason = __atomic_load_n(&gCrashCaptured, __ATOMIC_ACQUIRE) ? gCrashReason : "";
    return SYSCTL_OUT(req, reason, strlen(reason) + 1);
}

static int modemTftpErrors SYSCTL_HANDLER_ARGS
{
    char summary[kTftpErrorSummaryBytes];
    const size_t length = tftpFormatErrors(summary);
    return SYSCTL_OUT(req, summary, length + 1);
}

static int modemQmi SYSCTL_HANDLER_ARGS
{
    coachz_baseband_stats stats = {};
    coachz_baseband_get_stats(&stats);
    char state[256];
    snprintf(state, sizeof(state), "tx=%u rx=%u ind=%u priv=%u sim_ready=%u pdp_ifaces=%u"
             " sim_pres=%u pri=%x sec=%x prov=%u,%u/%x",
             stats.tx, stats.rx, stats.indications, stats.private_requests, stats.sim_ready_mask, stats.pdp_ifaces,
             stats.sim_present_mask, stats.sim_primary, stats.sim_secondary,
             stats.prov_slot0, stats.prov_slot1, stats.prov_sent_mask);
    return SYSCTL_OUT(req, state, strlen(state) + 1);
}

static int modemQmiLog SYSCTL_HANDLER_ARGS
{
    const size_t cap = COACHZ_BB_QMI_LOG_CAPACITY;
    auto *trace = static_cast<char *>(IOMallocData(cap));
    if (!trace) return ENOMEM;
    const size_t length = coachz_baseband_get_qmi_log(trace, cap);
    const int error = SYSCTL_OUT(req, trace, length + 1);
    IOFreeData(trace, cap);
    return error;
}

static int modemControl SYSCTL_HANDLER_ARGS
{
    coachz_baseband_control_stats ctl = {};
    coachz_baseband_get_control_stats(&ctl);
    char buf[256];
    snprintf(buf, sizeof(buf),
             "calls=%u resets=%u unsup=%u last_unsup=%u powered=%u in_reset=%u "
             "nas_resets=%u nas_rebinds=%u data_resets=%u bootstage=%u",
             ctl.calls, ctl.resets, ctl.unsupported, ctl.last_unsupported,
             ctl.powered, ctl.in_reset, ctl.nas_resets, ctl.nas_rebinds,
             ctl.data_resets, ctl.bootstage);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static int modemLun5Writes SYSCTL_HANDLER_ARGS
{
    const auto count = xuanyuan_efs_lun5_write_count();
    return SYSCTL_OUT(req, &count, sizeof(count));
}

SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_bb_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                 nullptr, 0, modemState, "A", "Xuanyuan modem transport state");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_modem_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                 nullptr, 0, modemState, "A", "Xuanyuan modem transport state");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_bb_trace, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                 nullptr, 0, modemTrace, "A", "Xuanyuan QRTR header and control trace");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_bb_crash, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                 nullptr, 0, modemCrash, "A", "Xuanyuan modem crash reason");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_bb_tftp_err, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                 nullptr, 0, modemTftpErrors, "A", "Xuanyuan TFTP errors and sanitized request paths");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_bb_qmi, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                 nullptr, 0, modemQmi, "A", "Xuanyuan QMI counters and SIM slot mapping");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_bb_qmi_log, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                 nullptr, 0, modemQmiLog, "A", "Xuanyuan modem QMI header trace");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_bb_control, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                 nullptr, 0, modemControl, "A", "Xuanyuan baseband control and recovery counters");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_bb_lun5_writes, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
                 nullptr, 0, modemLun5Writes, "QU", "Xuanyuan LUN5 write attempts");

extern "C" void xuanyuan_modem_start(void)
{
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL)) return;
    __atomic_store_n(&gCrashUptimeSec, 0u, __ATOMIC_RELEASE);
    sysctl_register_oid(&sysctl__kern_xuanyuan_bb_state);
    sysctl_register_oid(&sysctl__kern_xuanyuan_modem_state);
    sysctl_register_oid(&sysctl__kern_xuanyuan_bb_trace);
    sysctl_register_oid(&sysctl__kern_xuanyuan_bb_crash);
    sysctl_register_oid(&sysctl__kern_xuanyuan_bb_tftp_err);
    sysctl_register_oid(&sysctl__kern_xuanyuan_bb_qmi);
    sysctl_register_oid(&sysctl__kern_xuanyuan_bb_qmi_log);
    sysctl_register_oid(&sysctl__kern_xuanyuan_bb_control);
    sysctl_register_oid(&sysctl__kern_xuanyuan_bb_lun5_writes);
    xuanyuan_ipa_register_sysctl();
    xuanyuan_gps_register_sysctl();
    scheduleIpaSummary();
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(modemThread, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
    else
        kprintf("XGPU XBB modem thread unavailable\n");
}
