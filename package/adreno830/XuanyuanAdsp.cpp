// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 ADSP bring-up on xuanyuan. Qualcomm protocol engines come from UniXNU-sheng.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>

#include "Adreno830Device.h"
#include "QcomGlink.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "ShengGpr.h"
#include "Sm8750AossQmp.h"
#include "XuanyuanAdspFirmware.h"
#include "XuanyuanAdspMemory.h"
#include "XuanyuanSensors.h"

#if __has_include("PianoAudioReach.h")
#include "PianoAudioReach.h"
#define XUANYUAN_SPEAKER_ENDPOINT 1
#endif

#if __has_include("XuanyuanStockPlayback.h")
#include "XuanyuanAudioDma.h"
#include "XuanyuanPlayback.h"
#include "XuanyuanSpeakerAmp.h"
#define XUANYUAN_PROTECTED_PLAYBACK 1
#endif

#if __has_include("XuanyuanAudioOutput.h")
#include "XuanyuanAudioOutput.h"
#define XUANYUAN_NATIVE_PLAYBACK 1
#if __has_include("XuanyuanMic.h")
#include "XuanyuanMic.h"
#define XUANYUAN_NATIVE_MIC 1
#endif
#endif

#if __has_include("XuanyuanAudioRelease.h")
#include "XuanyuanAudioRelease.h"
#endif
#if __has_include("PianoMca.h")
#include "PianoMca.h"
#define XUANYUAN_CHARGER 1
#else
#define XUANYUAN_CHARGER 0
#endif

extern "C" {
struct XuanyuanChargerState {
    uint32_t seq;
    uint32_t valid;
    uint32_t link_up;
    uint32_t attached;
    uint32_t vbus_mv;
    uint32_t ibus_ma;
    uint32_t icl_ma;
    uint32_t charger_type;
    uint32_t charge_enable;
    uint32_t input_suspend;
    uint32_t charge_status;
    uint32_t hv_state;
    uint32_t board_done;
    uint32_t cycles;
    uint32_t writes_ok;
    uint32_t writes_failed;
    uint32_t fcc_ma;
    uint32_t aicl_enable;
    uint32_t aicl_status;
    uint32_t term_volt_mv;
    uint32_t sdp_backoff;
};
static_assert(sizeof(XuanyuanChargerState) == 21u * sizeof(uint32_t), "charger telemetry ABI");

static volatile XuanyuanChargerState g_chgState = {};
#if XUANYUAN_CHARGER
static uint32_t g_ucsiSeq;
static uint32_t g_ucsiState[6];

int xuanyuan_ucsi_get_state(uint32_t out[6])
{
    if (!out) return 0;
    for (unsigned tries = 0; tries < 4; ++tries) {
        const uint32_t seq = __atomic_load_n(&g_ucsiSeq, __ATOMIC_ACQUIRE);
        if (seq & 1u) continue;
        uint32_t snap[6];
        for (unsigned i = 0; i < 6; ++i)
            snap[i] = __atomic_load_n(&g_ucsiState[i], __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&g_ucsiSeq, __ATOMIC_RELAXED) == seq) {
            for (unsigned i = 0; i < 6; ++i) out[i] = snap[i];
            return 1;
        }
    }
    return 0;
}
#endif
static volatile int32_t g_chgBattTempC = 25;
static volatile uint32_t g_chgBattTempValid = 0;

int xuanyuan_charger_get_state(XuanyuanChargerState *out)
{
    if (!out) return 0;
    for (int tries = 0; tries < 4; ++tries) {
        const uint32_t s1 = __atomic_load_n(&g_chgState.seq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) continue;
        XuanyuanChargerState snap;
        const volatile uint32_t *src = reinterpret_cast<const volatile uint32_t *>(&g_chgState);
        uint32_t *dst = reinterpret_cast<uint32_t *>(&snap);
        for (size_t i = 0; i < sizeof(snap) / sizeof(uint32_t); ++i)
            dst[i] = src[i];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint32_t s2 = __atomic_load_n(&g_chgState.seq, __ATOMIC_RELAXED);
        if (s1 == s2) {
            *out = snap;
            return snap.valid != 0;
        }
    }
    return 0;
}

void xuanyuan_charger_note_batt_temp(int valid, int32_t celsius)
{
    if (valid) {
        __atomic_store_n(&g_chgBattTempC, celsius, __ATOMIC_RELAXED);
        __atomic_store_n(&g_chgBattTempValid, 1u, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&g_chgBattTempValid, 0u, __ATOMIC_RELEASE);
    }
}
}

extern "C" {
int xuanyuan_adsp_firmware_open(uint64_t *blocks);
int xuanyuan_adsp_firmware_read(uint64_t lba, uint32_t blocks, void *destination);
extern volatile uint32_t sm8750_aoss_qmp_owner;
#if XUANYUAN_SPEAKER_ENDPOINT && __has_include("XuanyuanTas25xxStock.h")
int xuanyuan_speaker_amp_trial(bool configure);
int sm8750_smmu_configuration_take(uint32_t owner);
int sm8750_smmu_configuration_give(uint32_t owner);
#define XUANYUAN_SPEAKER_AMP 1
#endif
}

extern "C" void qcom_dwc3_vbus(int) __attribute__((weak));

namespace {
// Stock merged DT and the signed firmware from OS3.0.8.0.WOACNXM.
constexpr uint64_t kSmem = 0x81d00000, kSmemBytes = 0x200000;
constexpr uint64_t kSmemMutex = 0x1f43000, kIpcc = 0x406000, kAoss = 0xc300000;
constexpr uint16_t kRemote = 2, kSmpIn = 443, kSmpOut = 429, kCrash = 423;
constexpr uint16_t kGlinkDesc = 478, kGlinkTx = 479, kGlinkRx = 480;
constexpr uint32_t kFatal = 1u << 0, kReady = 1u << 1, kHandover = 1u << 2, kStopAck = 1u << 3;
constexpr uint32_t kSmpBell = (QCOM_IPCC_CLIENT_LPASS << 16) | QCOM_IPCC_SIGNAL_SMP2P;
constexpr uint32_t kGlinkBell = (QCOM_IPCC_CLIENT_LPASS << 16) | QCOM_IPCC_SIGNAL_GLINK_QMP;
constexpr uint32_t kProxyLevel = 0x180;
constexpr uint32_t kGprPort = 0x2001;
constexpr size_t kSector = 4096, kTransferBytes = 256 * 1024;
constexpr uint64_t kFirmwareWindowBytes = 1024 * 1024;

struct FirmwareRegion {
    const char *name;
    uint64_t base, bytes, span;
    uint32_t pas;
};
constexpr FirmwareRegion kDtb = {"adsp_dtb", 0x9ed80000, 0x80000, 0x27000, 36};
constexpr FirmwareRegion kDsp = {"adsp", 0x9ee00000, 0x4580000, 0x4580000, 1};

struct Window {
    IOMemoryMap *mapping;
    volatile uint8_t *base;

    bool open(uint64_t address, uint64_t size, IOOptionBits cache = kIOMapInhibitCache)
    {
        auto *memory = IODeviceMemory::withRange(address, size);
        mapping = memory ? memory->map(kIOMapAnywhere | cache) : nullptr;
        if (memory) memory->release();
        base = mapping ? reinterpret_cast<volatile uint8_t *>(mapping->getVirtualAddress()) : nullptr;
        return base != nullptr;
    }

    void close()
    {
        if (mapping) mapping->release();
        *this = {};
    }

    uint32_t read(uint32_t offset) const
    {
        return *reinterpret_cast<volatile uint32_t *>(base + offset);
    }

    void write(uint32_t offset, uint32_t value) const
    {
        *reinterpret_cast<volatile uint32_t *>(base + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

struct Adsp {
    Window smemWindow, mutex, ipcc, aoss;
    QcomSmem smem;
    QcomSmemPartition partition;
    QcomSmp2p state;
    QcomGlink glink;
    QcomGlinkChannel *gpr, *ipcrtr, *fastrpc;
    uint8_t *ipcrtrIntents, *fastrpcIntents;
    GprSpfProbe spf;
    uint8_t intents[20 * 512];
    FatVolume volume;
    XuanyuanAdspImage dtb, dsp;
    uint8_t firmwareSector[kSector], headers[XuanyuanAdspHeaderBytes];
    uint8_t *transfer;
    uint64_t firmwareBlocks, cachedSector;
    IOBufferMemoryDescriptor *dtbMetadata, *dspMetadata;
    Sm8750Scm *scm;
    const Sm8750RpmhIo *rsc;
    Sm8750RpmhCmd rails[2];
#if XUANYUAN_NATIVE_MIC
    uint32_t vrmLdob15, vrmLdoi2, vrmBobb1;
    XuanyuanMic *mic;
#endif
    bool loadState, votes, handoverSeen, claimedDtb, claimedDsp, ready;
    int stopEntry;
    uint32_t slave;
#if XUANYUAN_PROTECTED_PLAYBACK
    XuanyuanPlayback *playback;
    bool audioDma;
#endif
#if XUANYUAN_SPEAKER_ENDPOINT
    struct {
        uint32_t token, port, command, status;
        bool received;
    } reply;
#endif
#if XUANYUAN_CHARGER
    QcomGlinkChannel *pmic;
    uint8_t pmicIntents[8 * 512];
    PianoMca mca;
    bool mcaInit, pmicLogInit;
    uint64_t pmicReqMs, pmicPanMs, pmicUcsiMs, pmicRefreshMs, pmicLogMs;
    uint32_t pmicLastAttached, pmicLastStatus, pmicLastVbus, pmicLastIcl, pmicLastWok, pmicLastWfail;
    uint8_t pmicLastEn, pmicLastSusp, pmicLastBd, pmicLastHv;
#endif
};

extern "C" volatile int32_t xuanyuan_adsp_diag[4] = {0, 0, 0, 0};
extern "C" const char *volatile xuanyuan_adsp_fail_step = "none";
int fail(const char *step, int error)
{
    xuanyuan_adsp_fail_step = step;
    xuanyuan_adsp_diag[1] = error;
    kprintf("XGPU XADSP FAILED step=%s error=%d\n", step, error);
    return error;
}

volatile uint8_t *findItem(Adsp &d, uint16_t id, uint32_t minimum, uint32_t *length = nullptr)
{
    uint32_t offset = 0, size = 0;
    if (qcom_smem_find(&d.smem, &d.partition, id, &offset, &size) || size < minimum || (offset & 3))
        return nullptr;
    if (length) *length = size;
    return d.smem.base + offset;
}

volatile uint8_t *reserveItem(Adsp &d, uint16_t id, uint32_t size)
{
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        d.mutex.write(0, 1);
        if (d.mutex.read(0) == 1) {
            const int rc = qcom_smem_alloc(&d.smem, &d.partition, id, size);
            d.mutex.write(0, 0);
            return !rc || rc == QcomSmemExists ? findItem(d, id, size) : nullptr;
        }
        IODelay(10);
    }
    return nullptr;
}

void ringGlink(void *context)
{
    static_cast<Adsp *>(context)->ipcc.write(QCOM_IPCC_SEND, kGlinkBell);
}

void clearOwnDoorbells(Adsp &d)
{
    // xads=2 polls SMEM. Leave other IPCC users and the GIC configuration alone.
    for (unsigned count = 0; count < 8; ++count) {
        const uint32_t id = d.ipcc.read(QCOM_IPCC_RECV_ID);
        if (id != kSmpBell && id != kGlinkBell) break;
        d.ipcc.write(QCOM_IPCC_RECV_CLEAR, id);
    }
}

int readFirmware(void *context, uint64_t offset, void *destination, size_t size)
{
    auto &d = *static_cast<Adsp *>(context);
    const uint64_t bytes = d.firmwareBlocks * kSector;
    if (offset > bytes || size > bytes - offset) return EINVAL;
    auto *out = static_cast<uint8_t *>(destination);
    while (size) {
        const uint64_t sector = offset / kSector;
        const size_t within = offset % kSector;
        size_t take;
        if (!within && size >= kSector) {
            const uint32_t count = (size < kTransferBytes ? size : kTransferBytes) / kSector;
            if (!xuanyuan_adsp_firmware_read(sector, count, out)) return EIO;
            take = count * kSector;
        } else {
            if (d.cachedSector != sector) {
                d.cachedSector = UINT64_MAX;
                if (!xuanyuan_adsp_firmware_read(sector, 1, d.firmwareSector)) return EIO;
                d.cachedSector = sector;
            }
            take = size < kSector - within ? size : kSector - within;
            memcpy(out, d.firmwareSector + within, take);
        }
        size -= take;
        offset += take;
        out += take;
    }
    return 0;
}

int openImage(Adsp &d, XuanyuanAdspImage &image, const FirmwareRegion &region)
{
    int rc = xuanyuan_adsp_image_open(&image, &d.volume, region.name, d.headers);
    if (rc) return fail(region.name, rc);
    const uint64_t span = qcom_mdt_span(&image.layout);
    if (!image.layout.relocatable || span != region.span || span > region.bytes)
        return fail(region.name, EFTYPE);
    for (unsigned i = 0; i < image.layout.count; ++i) {
        uint64_t offset;
        if (image.layout.segment[i].load && qcom_mdt_place(&image.layout, i, region.base, region.bytes, &offset))
            return fail(region.name, EINVAL);
    }
    kprintf("XGPU XADSP FIRMWARE name=%s span=%llu bytes=%llu segments=%u\n", region.name, span,
        image.split.size, image.layout.count);
    return 0;
}

int setLoadState(Adsp &d, bool on)
{
    constexpr uint32_t owner = 0x41445350; // ADSP
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&sm8750_aoss_qmp_owner, &expected, owner, false,
                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            auto read = [](void *w, uint32_t offset) {return static_cast<Window *>(w)->read(offset);};
            auto write = [](void *w, uint32_t offset, uint32_t v) {static_cast<Window *>(w)->write(offset, v);};
            auto delay = [](void *, unsigned us) {if (us >= 1000) IOSleep(us / 1000); else IODelay(us);};
            const Sm8750AossQmpIo ram = {&d.aoss, read, write, delay}, ipcc = {&d.ipcc, read, write, delay};
            Sm8750AossQmp qmp = {};
            Sm8750AossQmpInit(&qmp, &ram, Sm8750AossQmpMsgramBytes, &ipcc);
            const int rc = Sm8750AossQmpSend(&qmp, on ? "{class: image, res: load_state, name: adsp, val: on}" :
                                                       "{class: image, res: load_state, name: adsp, val: off}");
            __atomic_store_n(&sm8750_aoss_qmp_owner, 0u, __ATOMIC_RELEASE);
            kprintf("XGPU XADSP QMP state=%u rc=%d\n", on, rc);
            return rc;
        }
        IOSleep(1);
    }
    return EBUSY;
}

int getRail(const Sm8750CmdDb *db, const char *name, Sm8750RpmhCmd &cmd)
{
    Sm8750RpmhArc rail = {};
    unsigned count = 0;
    const int rc = Sm8750CmdDbArc(db, name, &rail.addr, rail.vlvl, &count);
    if (rc) return rc;
    rail.count = count;
    rail.present = 1;
    cmd.addr = rail.addr;
    return Sm8750RpmhArcLevel(&rail, kProxyLevel, &cmd.data);
}

#if XUANYUAN_NATIVE_MIC
int voteVrmRail(Adsp &d, uint32_t addr, uint32_t mv, uint32_t mode, bool enable)
{
    if (!addr) return ENXIO;
    Sm8750RpmhCmd cmds[3];
    unsigned count = 0;
    if (enable && mv) cmds[count++] = {addr, mv};
    if (enable && mode) cmds[count++] = {addr + 8u, mode};
    cmds[count++] = {addr + 4u, enable ? 1u : 0u};
    Sm8750RpmhResult result = {};
    return Sm8750RpmhWriteActive(d.rsc, cmds, count, (1u << count) - 1u, &result);
}
#endif

int setVotes(Adsp &d, bool on)
{
    Sm8750RpmhCmd cmds[] = {d.rails[0], d.rails[1]};
    if (!on) cmds[0].data = cmds[1].data = 0;
    Sm8750RpmhResult result = {};
    const int rc = Sm8750RpmhWriteActive(d.rsc, cmds, 2, 3, &result);
    kprintf("XGPU XADSP RPMH state=%u lcx=%u lmx=%u tcs=%u rc=%d\n", on, cmds[0].data, cmds[1].data, result.tcs, rc);
    return rc;
}

void cleanMetadata(const void *buffer, size_t bytes)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15);
    const uintptr_t start = reinterpret_cast<uintptr_t>(buffer);
    for (uintptr_t p = start & ~(line - 1); p < start + bytes; p += line)
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

int copyImage(Adsp &d, XuanyuanAdspImage &image, const FirmwareRegion &region)
{
    Window memory = {};
    uint64_t mappedOffset = region.bytes;
    int rc = 0;
    for (unsigned i = 0; !rc && i < image.layout.count; ++i) {
        const auto &segment = image.layout.segment[i];
        if (!segment.load) continue;
        uint64_t offset = 0;
        rc = qcom_mdt_place(&image.layout, i, region.base, region.bytes, &offset);
        if (rc) break;
        for (uint64_t done = 0; done < segment.memory_size;) {
            const uint64_t position = offset + done;
            const uint64_t windowOffset = position & ~(kFirmwareWindowBytes - 1);
            if (windowOffset != mappedOffset) {
                __asm__ volatile("dsb sy" ::: "memory");
                memory.close();
                const uint64_t remaining = region.bytes - windowOffset;
                const uint64_t mappedBytes = remaining < kFirmwareWindowBytes ? remaining : kFirmwareWindowBytes;
                if (!memory.open(region.base + windowOffset, mappedBytes, kIOMapWriteCombineCache)) {
                    kprintf("XGPU XADSP PAS map failed name=%s offset=%llx bytes=%llu\n",
                        region.name, windowOffset, mappedBytes);
                    rc = ENOMEM;
                    break;
                }
                mappedOffset = windowOffset;
            }
            const uint64_t withinWindow = position - mappedOffset;
            const bool hasFileBytes = done < segment.file_size;
            const uint64_t remaining = (hasFileBytes ? segment.file_size : segment.memory_size) - done;
            uint64_t count = kFirmwareWindowBytes - withinWindow;
            if (count > kTransferBytes) count = kTransferBytes;
            if (count > remaining) count = remaining;
            auto *target = memory.base + withinWindow;
            if (hasFileBytes) {
                rc = xuanyuan_adsp_image_read(&image, segment.file_offset + done, d.transfer, count);
                if (rc) break;
                xuanyuan_adsp_write_memory<false>(target, d.transfer, count);
            } else {
                xuanyuan_adsp_write_memory<true>(target, nullptr, count);
            }
            done += count;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    memory.close();
    kprintf("XGPU XADSP PAS copied name=%s rc=%d\n", region.name, rc);
    return rc;
}

void releaseMetadata(IOBufferMemoryDescriptor *&metadata)
{
    if (!metadata) return;
    metadata->complete();
    metadata->release();
    metadata = nullptr;
}

int startImage(Adsp &d, XuanyuanAdspImage &image, const FirmwareRegion &region,
               IOBufferMemoryDescriptor *&metadata, bool &claimed)
{
    const uint64_t size = qcom_mdt_metadata_size(&image.layout);
    if (!size || size > 64 * 1024) return fail("pas-metadata-size", EFTYPE);
    constexpr IOOptionBits options = IOOptionBits(kIODirectionInOut) | kIOMemoryPhysicallyContiguous;
    metadata = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, size, 0xfffffffffffff000ull);
    if (!metadata || metadata->prepare() != kIOReturnSuccess) {
        if (metadata) metadata->release();
        metadata = nullptr;
        return fail("pas-metadata-buffer", ENOMEM);
    }

    Sm8750SmcResult report = {};
    auto *bytes = static_cast<uint8_t *>(metadata->getBytesNoCopy());
    int rc = bytes ? qcom_mdt_metadata(&image.layout, xuanyuan_adsp_image_read, &image, bytes, size) : ENOMEM;
    if (!rc) {
        cleanMetadata(bytes, size);
        IOByteCount segmentBytes = 0;
        const uint64_t phys = metadata->getPhysicalSegment(0, &segmentBytes, kIOMemoryMapperNone);
        if (segmentBytes < size) rc = ENOMEM;
        else {
            kprintf("XGPU XADSP PAS begin name=%s id=%u step=init_image\n", region.name, region.pas);
            rc = Sm8750ScmPasInitImage(d.scm, region.pas, phys, &report);
            claimed = !rc;
        }
    }
    if (!rc) {
        kprintf("XGPU XADSP PAS begin name=%s id=%u step=mem_setup\n", region.name, region.pas);
        rc = Sm8750ScmPasMemSetup(d.scm, region.pas, region.base, region.span, &report);
    }
    if (!rc) rc = copyImage(d, image, region);
    if (!rc) {
        kprintf("XGPU XADSP PAS begin name=%s id=%u step=auth_and_reset\n", region.name, region.pas);
        rc = Sm8750ScmPasAuthAndReset(d.scm, region.pas, &report);
    }
    kprintf("XGPU XADSP PAS result name=%s id=%u rc=%d x0=%lld x1=%llu\n", region.name, region.pas, rc, report.x0, report.x1);
    return rc;
}

void pollSmp(Adsp &d)
{
    clearOwnDoorbells(d);
    if (!d.state.in)
        d.state.in = reinterpret_cast<volatile uint32_t *>(findItem(d, kSmpIn, QCOM_SMP2P_ITEM_BYTES));
    if (!d.state.in) return;
    uint32_t changed = 0;
    if (qcom_smp2p_service(&d.state, "slave-kernel", &d.slave, &changed))
        d.ipcc.write(QCOM_IPCC_SEND, kSmpBell);
    if (changed) kprintf("XGPU XADSP SMP2P bits=0x%x changed=0x%x\n", d.slave, changed);
    if ((d.slave & kHandover) && !d.handoverSeen) {
        d.handoverSeen = true;
        if (d.votes && !setVotes(d, false)) d.votes = false;
    }
}

bool shutdownPas(Adsp &d, uint32_t pas)
{
    const uint64_t args[4] = {pas, 0, 0, 0};
    Sm8750SmcResult report = {};
    const auto status = Sm8750ScmCall(d.scm, SM8750_SCM_FID(0, Sm8750ScmSvcPil, QCOM_SCM_PAS_SHUTDOWN),
        SM8750_SCM_ARGS(1, 0, 0, 0, 0), args, &report);
    kprintf("XGPU XADSP PAS shutdown id=%u rc=%d x0=%lld x1=%llu\n", pas, status, report.x0, report.x1);
    return !status && !report.x0 && !report.x1;
}

int startDsp(Adsp &d)
{
    for (unsigned attempt = 0; attempt < 80 && !adreno830_running(); ++attempt) IOSleep(250);
    if (!adreno830_running()) return fail("platform-ready", ETIMEDOUT);
    d.scm = adreno830_scm();
    d.rsc = adreno830_drv2_io();
    const auto *db = adreno830_cmd_db();
    if (!d.scm || !d.scm->ops->lock || !d.rsc || !db) return fail("platform-interfaces", ENXIO);
    int rc = getRail(db, "lcx.lvl", d.rails[0]);
    if (!rc) rc = getRail(db, "lmx.lvl", d.rails[1]);
    if (rc || d.rails[0].addr == d.rails[1].addr) return fail("cmd-db", rc ? rc : EINVAL);

#if XUANYUAN_NATIVE_MIC
    (void)Sm8750CmdDbVrm(db, "ldob15", &d.vrmLdob15);
    (void)Sm8750CmdDbVrm(db, "ldoi2", &d.vrmLdoi2);
    (void)Sm8750CmdDbVrm(db, "bobb1", &d.vrmBobb1);
    kprintf("XGPU XADSP MIC VRM ldob15=0x%x ldoi2=0x%x bobb1=0x%x\n",
            d.vrmLdob15, d.vrmLdoi2, d.vrmBobb1);
#endif
    d.cachedSector = UINT64_MAX;
    for (unsigned attempt = 0; attempt < 10; ++attempt) {
        if (xuanyuan_adsp_firmware_open(&d.firmwareBlocks)) break;
        IOSleep(500);
    }
    if (!d.firmwareBlocks) return fail("modem-a-gpt", ENXIO);
    rc = fat_mount(&d.volume, d.firmwareBlocks * kSector, readFirmware, &d);
    if (rc) return fail("modem-a-fat", rc);
    if ((rc = openImage(d, d.dtb, kDtb)) || (rc = openImage(d, d.dsp, kDsp))) return rc;

    if (!d.smemWindow.open(kSmem, kSmemBytes) || !d.mutex.open(kSmemMutex, 0x1000) ||
        !d.ipcc.open(kIpcc, 0x1000) || !d.aoss.open(kAoss, Sm8750AossQmpMsgramBytes)) return fail("windows", ENOMEM);
    d.smem = {d.smemWindow.base, kSmemBytes};
    rc = qcom_smem_partition(&d.smem, QCOM_SMEM_HOST_APPS, kRemote, &d.partition);
    if (rc) return fail("smem-partition", rc);
    d.state.in = reinterpret_cast<volatile uint32_t *>(findItem(d, kSmpIn, QCOM_SMP2P_ITEM_BYTES));
    if (d.state.in && !qcom_smp2p_check_in(d.state.in, QCOM_SMEM_HOST_APPS, kRemote)) {
        const int index = qcom_smp2p_find_in(&d.state, "slave-kernel");
        if (index >= 0 && (qcom_smp2p_in_value(&d.state, index) & (kReady | kHandover)))
            return fail("active-adsp", EBUSY);
    }
    auto *out = reinterpret_cast<volatile uint32_t *>(reserveItem(d, kSmpOut, QCOM_SMP2P_ITEM_BYTES));
    if (!out) return fail("smp2p-allocate", ENOMEM);
    auto *in = d.state.in;
    qcom_smp2p_init_out(&d.state, out, QCOM_SMEM_HOST_APPS, kRemote);
    d.state.in = in;
    d.stopEntry = qcom_smp2p_add_entry(&d.state, "master-kernel");
    if (d.stopEntry < 0) return fail("smp2p-entry", ENOSPC);
    d.ipcc.write(QCOM_IPCC_SEND, kSmpBell);
    if ((rc = setLoadState(d, true))) return fail("load-state", rc);
    d.loadState = true;
    if ((rc = setVotes(d, true))) return fail("proxy-vote", rc);
    d.votes = true;
    d.transfer = static_cast<uint8_t *>(IOMallocData(kTransferBytes));
    if (!d.transfer) return fail("firmware-transfer-buffer", ENOMEM);
    if ((rc = startImage(d, d.dtb, kDtb, d.dtbMetadata, d.claimedDtb)) ||
        (rc = startImage(d, d.dsp, kDsp, d.dspMetadata, d.claimedDsp)))
        return fail("pas", rc);

    for (unsigned elapsed = 0; elapsed < 5000; elapsed += 5) {
        pollSmp(d);
        if (d.slave & kFatal) return fail("dsp-fatal", EIO);
        if (d.slave & kReady) {
            kprintf("XGPU XADSP DSP ready elapsed_ms=%u bits=0x%x\n", elapsed, d.slave);
            d.ready = true;
            releaseMetadata(d.dtbMetadata);
            releaseMetadata(d.dspMetadata);
            return 0;
        }
        IOSleep(5);
    }
    return fail("dsp-ready", ETIMEDOUT);
}

void receiveGpr(void *context, QcomGlinkChannel *, const uint8_t *data, uint32_t bytes)
{
    auto &d = *static_cast<Adsp *>(context);
#if XUANYUAN_NATIVE_MIC
    if (d.mic && xuanyuan_mic_receive(*d.mic, data, bytes)) return;
#endif
#if XUANYUAN_PROTECTED_PLAYBACK
    if (d.playback) {
        if (xuanyuan_playback_receive(*d.playback, data, bytes) == ArSeqIgnored) {
            static unsigned loggedIgnored = 0;
            if (loggedIgnored < 8) {
                ++loggedIgnored;
                ArAnswer a = {};
                ar_parse(data, bytes, &a);
                kprintf("XGPU XADSP PLAY ignored src=0x%x dst=0x%x op=0x%x tok=0x%x st=%u\n",
                    a.src_port, a.dst_port, a.opcode, a.token, a.status);
            }
        }
        return;
    }
#endif
#if XUANYUAN_SPEAKER_ENDPOINT
    if (d.reply.token && !d.reply.received) {
        ArAnswer answer = {};
        const int kind = ar_parse(data, bytes, &answer);
        if (answer.token == d.reply.token && answer.src_port == d.reply.port && answer.dst_port == kGprPort &&
            answer.src_domain == GPR_DOMAIN_ADSP && answer.dst_domain == GPR_DOMAIN_APPS) {
            const bool prm = d.reply.port == AR_PRM_IID;
            const uint32_t completion = d.reply.command == AR_OP_PRM_REQUEST ? AR_OP_PRM_REQUEST_DONE : AR_OP_PRM_RELEASE_DONE;
            const bool basic = kind == ArBasicResult && answer.result_opcode == d.reply.command &&
                (!prm || answer.status);
            if (basic || (prm && kind == ArPrmDone && answer.opcode == completion)) {
                d.reply.status = answer.status;
                d.reply.received = true;
            }
            return;
        }
    }
#endif
    const int status = gpr_spf_receive(&d.spf, data, bytes);
    if (status != SpfIgnored)
        kprintf("XGPU XADSP GPR reply state=%d opcode=0x%x status=%u\n", status, d.spf.last_opcode, d.spf.last_status);
}

void gprState(void *, QcomGlinkChannel *, int up)
{
    kprintf("XGPU XADSP GLINK channel=adsp_apps up=%d\n", up);
}

#if XUANYUAN_CHARGER
uint64_t adspNowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

void publishChargerState(const Adsp &d)
{
    XuanyuanChargerState snap = {};
    const bool linkUp = d.pmic && d.pmic->up;
    const int32_t vbusUv = d.mca.value[McaBusVoltage];
    const int32_t ibusUa = d.mca.value[McaBusCurrent];
    const int32_t iclMa = d.mca.value[McaIcl];
    const int32_t chgType = d.mca.value[McaType];
    const int32_t chgEn = d.mca.value[McaChargeEnable];
    const int32_t susp = d.mca.value[McaInputSuspend];
    const int32_t status = d.mca.value[McaStatus];

    snap.valid = (linkUp && d.mca.cycles > 0) ? 1u : 0u;
    snap.link_up = linkUp ? 1u : 0u;
    snap.attached = d.mca.attached ? 1u : 0u;
    snap.vbus_mv = piano_mca_has(&d.mca, McaBusVoltage) && vbusUv > 0 ? static_cast<uint32_t>(vbusUv) / 1000u : 0u;
    snap.ibus_ma = piano_mca_has(&d.mca, McaBusCurrent) && ibusUa > 0 ? static_cast<uint32_t>(ibusUa) / 1000u : 0u;
    snap.icl_ma = piano_mca_has(&d.mca, McaIcl) && iclMa > 0 ? static_cast<uint32_t>(iclMa) : 0u;
    snap.charger_type = piano_mca_has(&d.mca, McaType) && chgType > 0 ? static_cast<uint32_t>(chgType) : 0u;
    snap.charge_enable = chgEn > 0 ? 1u : 0u;
    snap.input_suspend = susp > 0 ? 1u : 0u;
    snap.charge_status = status > 0 ? static_cast<uint32_t>(status) : 0u;
    snap.hv_state = d.mca.hv;
    snap.board_done = d.mca.board_done;
    snap.cycles = d.mca.cycles;
    snap.writes_ok = d.mca.writes_ok;
    snap.writes_failed = d.mca.writes_failed;
    snap.fcc_ma = d.mca.fcc_set;
    snap.aicl_enable = piano_mca_has(&d.mca, McaAiclEnable) && d.mca.value[McaAiclEnable] != 0;
    snap.aicl_status = piano_mca_has(&d.mca, McaAiclStatus) ? static_cast<uint32_t>(d.mca.value[McaAiclStatus]) : 0u;
    const int32_t term = d.mca.value[McaTermVolt];
    if (piano_mca_has(&d.mca, McaTermVolt) && term >= 0)
        snap.term_volt_mv = (static_cast<uint32_t>(term) + 3600u) / 2u;
    snap.sdp_backoff = d.mca.sdp_backoff;

    const uint32_t seq = __atomic_load_n(&g_chgState.seq, __ATOMIC_RELAXED);
    __atomic_store_n(&g_chgState.seq, seq + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    volatile uint32_t *dst = reinterpret_cast<volatile uint32_t *>(&g_chgState);
    const uint32_t *src = reinterpret_cast<const uint32_t *>(&snap);
    for (size_t i = 1; i < sizeof(snap) / sizeof(uint32_t); ++i)
        dst[i] = src[i];
    __atomic_store_n(&g_chgState.seq, seq + 2u, __ATOMIC_RELEASE);
    if (qcom_dwc3_vbus) {
        const bool known = snap.valid && piano_mca_has(&d.mca, McaBusVoltage);
        qcom_dwc3_vbus(known ? int(snap.vbus_mv >= 4000) : -1);
    }
}

void maybeLogChargerState(Adsp &d, uint64_t nowMs)
{
    if (!d.pmic || !d.pmic->up || d.mca.cycles == 0) return;
    const uint32_t vbusMv = d.mca.value[McaBusVoltage] > 0 ? static_cast<uint32_t>(d.mca.value[McaBusVoltage]) / 1000u : 0u;
    const uint32_t ibusMa = d.mca.value[McaBusCurrent] > 0 ? static_cast<uint32_t>(d.mca.value[McaBusCurrent]) / 1000u : 0u;
    const uint32_t iclMa = d.mca.value[McaIcl] > 0 ? static_cast<uint32_t>(d.mca.value[McaIcl]) : 0u;
    const uint32_t status = d.mca.value[McaStatus] > 0 ? static_cast<uint32_t>(d.mca.value[McaStatus]) : 0u;
    const uint32_t type = d.mca.value[McaType] > 0 ? static_cast<uint32_t>(d.mca.value[McaType]) : 0u;
    const uint8_t en = d.mca.value[McaChargeEnable] > 0 ? 1u : 0u;
    const uint8_t susp = d.mca.value[McaInputSuspend] > 0 ? 1u : 0u;
    const bool changed = !d.pmicLogInit ||
        d.pmicLastAttached != d.mca.attached ||
        d.pmicLastStatus != status ||
        d.pmicLastIcl != iclMa ||
        d.pmicLastEn != en ||
        d.pmicLastSusp != susp ||
        d.pmicLastBd != d.mca.board_done ||
        d.pmicLastHv != d.mca.hv ||
        d.pmicLastWok != d.mca.writes_ok ||
        d.pmicLastWfail != d.mca.writes_failed ||
        (vbusMv > d.pmicLastVbus ? (vbusMv - d.pmicLastVbus) : (d.pmicLastVbus - vbusMv)) >= 500u;
    if (!changed && (nowMs - d.pmicLogMs) < 15000u) return;

    d.pmicLogInit = true;
    d.pmicLogMs = nowMs;
    d.pmicLastAttached = d.mca.attached;
    d.pmicLastStatus = status;
    d.pmicLastVbus = vbusMv;
    d.pmicLastIcl = iclMa;
    d.pmicLastEn = en;
    d.pmicLastSusp = susp;
    d.pmicLastBd = d.mca.board_done;
    d.pmicLastHv = d.mca.hv;
    d.pmicLastWok = d.mca.writes_ok;
    d.pmicLastWfail = d.mca.writes_failed;

    kprintf("XGPU XCHG up=%u att=%u vbus=%u ibus=%u type=%u icl=%u en=%u susp=%u st=%u hv=%u bd=%u cyc=%u wok=%u wfail=%u pan=%u/%u\n",
        1u, d.mca.attached, vbusMv, ibusMa, type, iclMa, en, susp, status,
        d.mca.hv, d.mca.board_done, d.mca.cycles, d.mca.writes_ok, d.mca.writes_failed,
        d.mca.pan_notifies, d.mca.pan_acks);
}

void publishUcsiState(const PianoMca &mca)
{
    const uint32_t snap[] = {
        mca.ucsi, mca.ucsi_version, mca.ucsi_cci, mca.ucsi_ret, mca.ucsi_reads, mca.ucsi_errors,
    };
    const uint32_t seq = __atomic_load_n(&g_ucsiSeq, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ucsiSeq, seq + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    for (unsigned i = 0; i < 6; ++i)
        __atomic_store_n(&g_ucsiState[i], snap[i], __ATOMIC_RELAXED);
    __atomic_store_n(&g_ucsiSeq, seq + 2u, __ATOMIC_RELEASE);
}

void pmicState(void *context, QcomGlinkChannel *, int up)
{
    auto &d = *static_cast<Adsp *>(context);
    kprintf("XGPU XADSP GLINK channel=PMIC_RTR_ADSP_APPS up=%d\n", up);
    if (!d.mcaInit) {
        piano_mca_init(&d.mca, 1, 1);
        piano_mca_allow_board(&d.mca, 1);
        piano_mca_allow_ucsi(&d.mca, 1);
        piano_mca_allow_unsuspend(&d.mca, 1);
        piano_mca_clamp_pdos(&d.mca, 1);
        d.mcaInit = true;
    }
    piano_mca_link(&d.mca, up ? 1 : 0);
    d.pmicUcsiMs = 0;
    publishUcsiState(d.mca);
    d.pmicReqMs = 0;
    d.pmicPanMs = 0;
    d.pmicRefreshMs = 0;
    d.pmicLogInit = false;
    if (up) piano_mca_refresh(&d.mca);
    publishChargerState(d);
}

void receivePmic(void *context, QcomGlinkChannel *, const uint8_t *data, uint32_t bytes)
{
    auto &d = *static_cast<Adsp *>(context);
    const int rc = piano_mca_receive(&d.mca, data, bytes);
    if (rc == McaUcsiDone) {
        d.pmicUcsiMs = 0;
        publishUcsiState(d.mca);
    }
    if (!d.mca.in_flight) d.pmicReqMs = 0;
    if (!d.mca.pan_in_flight) d.pmicPanMs = 0;
    const uint32_t ev = piano_mca_take_events(&d.mca);
    if (ev & (McaEvAttach | McaEvDetach | McaEvHvOn | McaEvHvBlocked | McaEvRefused |
              McaEvBoardDone | McaEvBoardGaveUp | McaEvPanEnabled | McaEvPanSilent)) {
        kprintf("XGPU XCHG ev=0x%x rc=%d cyc=%u att=%u hv=%u bd=%u wok=%u wfail=%u\n",
            ev, rc, d.mca.cycles, d.mca.attached, d.mca.hv, d.mca.board_done,
            d.mca.writes_ok, d.mca.writes_failed);
    }
    // Passive, completed MCA scans only. No GLINK requests, no role control.
    if (rc == McaCycleDone && (d.mca.cycles<=4 || (d.mca.cycles%16)==0)) {
        const PianoMca &m=d.mca;
        auto observed=[&m](unsigned field) -> int {
            return piano_mca_has(&m,field) ? static_cast<int>(m.value[field]) : -32768;
        };
        kprintf("XGPU XROLE351 link=%u cycle=%u att=%u typec=%d snk=%d data=%d pd=%d plugin=%d boost=%d gate=%d lpd=%d ucsi=%u n=%u err=%u\n",
            m.links,m.cycles,unsigned(m.attached),observed(McaTypecMode),observed(McaSnkSrc),
            observed(McaDataRole),observed(McaPdState),observed(McaOtgPlugin),observed(McaOtgBoost),
            observed(McaOtgGate),observed(McaLpd),unsigned(m.ucsi),m.ucsi_reads,m.ucsi_errors);
    }
    if (rc == McaCycleDone || rc == McaWritten || rc == McaLateWritten) {
        publishChargerState(d);
        maybeLogChargerState(d, adspNowMs());
    }
}

void serviceCharger(Adsp &d)
{
    if (!d.pmic || !d.pmic->up || !d.mcaInit) return;
    const uint64_t nowMs = adspNowMs();
    if (__atomic_load_n(&g_chgBattTempValid, __ATOMIC_ACQUIRE))
        piano_mca_battery_temperature(&d.mca, 1, __atomic_load_n(&g_chgBattTempC, __ATOMIC_RELAXED));
    if (d.mca.in_flight && d.pmicReqMs != 0) {
        const uint64_t limitMs = d.mca.sent_write ? 3000ULL : 1200ULL;
        if (nowMs >= d.pmicReqMs && (nowMs - d.pmicReqMs) >= limitMs) {
            const bool writing = d.mca.sent_write != 0;
            const uint32_t cycles = d.mca.cycles;
            piano_mca_timeout(&d.mca);
            d.pmicReqMs = 0;
            if (writing || cycles != d.mca.cycles)
                publishChargerState(d);
        }
    }
    if (d.mca.pan_in_flight && d.pmicPanMs != 0 &&
        nowMs >= d.pmicPanMs && (nowMs - d.pmicPanMs) >= 3000ULL) {
        piano_mca_pan_timeout(&d.mca);
        d.pmicPanMs = 0;
    }
    if (!d.mca.in_flight && (d.pmicRefreshMs == 0 || (nowMs >= d.pmicRefreshMs && (nowMs - d.pmicRefreshMs) >= 2000ULL))) {
        d.pmicRefreshMs = nowMs;
        piano_mca_refresh(&d.mca);
    }
    if (d.mca.ucsi == 2 && nowMs - d.pmicUcsiMs >= 1200ULL) {
        piano_mca_ucsi_timeout(&d.mca);
        d.pmicUcsiMs = 0;
        publishUcsiState(d.mca);
    }
    uint8_t ucsiReq[PIANO_MCA_UCSI_REQUEST_BYTES];
    const uint32_t ucsiLen = piano_mca_ucsi_next(&d.mca, ucsiReq);
    if (ucsiLen) {
        if (!d.pmicUcsiMs) d.pmicUcsiMs = nowMs;
        const int rc = qcom_glink_send(&d.glink, d.pmic, ucsiReq, ucsiLen);
        if (rc == QcomGlinkOk) {
            d.pmicUcsiMs = nowMs;
            publishUcsiState(d.mca);
        } else if (rc == QcomGlinkAgain && nowMs - d.pmicUcsiMs < 1200ULL) {
            d.mca.ucsi = 1; // GLINK may still be negotiating a receive intent.
        } else {
            piano_mca_ucsi_timeout(&d.mca);
            d.pmicUcsiMs = 0;
            publishUcsiState(d.mca);
        }
    }
    if (!d.mca.pan_in_flight) {
        uint8_t panReq[PIANO_MCA_PAN_REQUEST_BYTES];
        const uint32_t panLen = piano_mca_pan_next(&d.mca, panReq);
        if (panLen > 0) {
            if (qcom_glink_send(&d.glink, d.pmic, panReq, panLen) == 0) d.pmicPanMs = nowMs;
            else piano_mca_pan_timeout(&d.mca);
        }
    }
    if (!d.mca.in_flight) {
        uint8_t req[PIANO_MCA_REQUEST_BYTES];
        const uint32_t reqLen = piano_mca_next(&d.mca, req);
        if (reqLen > 0) {
            if (qcom_glink_send(&d.glink, d.pmic, req, reqLen) == 0) d.pmicReqMs = nowMs;
            else piano_mca_timeout(&d.mca);
        }
    }
    maybeLogChargerState(d, nowMs);
}
#endif

constexpr uint32_t kQrtrIntentBytes = 4096, kQrtrIntents = 8;
constexpr uint32_t kFastRpcIntentBytes = 256, kFastRpcIntents = 16;

void ipcrtrState(void *, QcomGlinkChannel *, int up)
{
    xuanyuan_sensors_link(XuanyuanSensorLink::Ipcrtr, up != 0);
}

void fastrpcState(void *, QcomGlinkChannel *, int up)
{
    xuanyuan_sensors_link(XuanyuanSensorLink::FastRpc, up != 0);
}

void receiveIpcrtr(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t bytes)
{
    xuanyuan_sensors_receive(XuanyuanSensorLink::Ipcrtr, data, bytes);
}

void receiveFastrpc(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t bytes)
{
    xuanyuan_sensors_receive(XuanyuanSensorLink::FastRpc, data, bytes);
}

void registerSensorChannels(Adsp &d)
{
    if (!xuanyuan_sensors_start()) return;
    d.ipcrtrIntents = static_cast<uint8_t *>(IOMallocZero(kQrtrIntentBytes * kQrtrIntents));
    d.fastrpcIntents = static_cast<uint8_t *>(IOMallocZero(kFastRpcIntentBytes * kFastRpcIntents));
    const QcomGlinkClient ipcrtrClient = {ipcrtrState, receiveIpcrtr};
    const QcomGlinkClient fastrpcClient = {fastrpcState, receiveFastrpc};
    if (d.ipcrtrIntents)
        d.ipcrtr = qcom_glink_channel(&d.glink, "IPCRTR", kQrtrIntentBytes, kQrtrIntents,
                                      d.ipcrtrIntents, &ipcrtrClient, &d, 0);
    if (d.fastrpcIntents)
        d.fastrpc = qcom_glink_channel(&d.glink, "fastrpcglink-apps-dsp", kFastRpcIntentBytes, kFastRpcIntents,
                                       d.fastrpcIntents, &fastrpcClient, &d, 0);
    if (!d.ipcrtr || !d.fastrpc)
        kprintf("XGPU XSNS channel init ipcrtr=%u frpc=%u\n", unsigned(d.ipcrtr != nullptr),
                unsigned(d.fastrpc != nullptr));
}

void pollSensorTx(Adsp &d, QcomGlinkChannel *channel, XuanyuanSensorLink link,
                  bool (*take)(XuanyuanSensorTx &))
{
    if (!channel || !channel->up) return;
    XuanyuanSensorTx tx;
    // Bound sensor work per tick to leave time for the audio and PMIC clients.
    for (unsigned i = 0; i < 4 && take(tx); ++i) {
        const int rc = qcom_glink_send(&d.glink, channel, tx.data, tx.bytes);
        const bool retry = rc == QcomGlinkAgain;
        xuanyuan_sensors_finish_tx(link, rc == QcomGlinkOk, retry);
        if (retry) break;
    }
}

int serviceGlink(Adsp &d)
{
    pollSmp(d);
    if (d.slave & kFatal) return EIO;
    if (!d.glink.rx.data) {
        uint32_t size = 0;
        if (auto *rx = findItem(d, kGlinkRx, 16, &size)) qcom_glink_set_rx(&d.glink, rx, size);
    }
    if (qcom_glink_poll(&d.glink) == QcomGlinkCorrupt) return EIO;
#if XUANYUAN_CHARGER
    serviceCharger(d);
#endif
    pollSensorTx(d, d.fastrpc, XuanyuanSensorLink::FastRpc, xuanyuan_sensors_take_fastrpc_tx);
    pollSensorTx(d, d.ipcrtr, XuanyuanSensorLink::Ipcrtr, xuanyuan_sensors_take_ipcrtr_tx);
    return 0;
}

#if XUANYUAN_NATIVE_MIC
int sendMicGpr(void *context, const uint8_t *packet, uint32_t bytes)
{
    auto &d = *static_cast<Adsp *>(context);
    const int rc = qcom_glink_send(&d.glink, d.gpr, packet, bytes);
    return rc == QcomGlinkOk ? 0 : rc == QcomGlinkAgain ? 1 : -1;
}

int serviceMicLink(void *context)
{
    return serviceGlink(*static_cast<Adsp *>(context));
}

bool micLinkUp(void *context)
{
    const auto &d = *static_cast<Adsp *>(context);
    return d.gpr && d.gpr->up && !(d.slave & kFatal);
}

int voteMicRail(void *context, uint32_t addr, uint32_t mv, uint32_t mode, bool enable)
{
    return voteVrmRail(*static_cast<Adsp *>(context), addr, mv, mode, enable);
}

void pollMic(Adsp &d)
{
    if (d.mic) xuanyuan_mic_poll(*d.mic);
}
#endif

int runGpr(Adsp &d)
{
    auto *descriptor = reinterpret_cast<volatile uint32_t *>(reserveItem(d, kGlinkDesc, 32));
    auto *tx = reserveItem(d, kGlinkTx, 0x4000);
    if (!descriptor || !tx) return fail("glink-allocate", ENOMEM);
    const QcomGlinkFifo send = {&descriptor[1], &descriptor[0], tx, 0x4000};
    const QcomGlinkFifo receive = {&descriptor[3], &descriptor[2], nullptr, 0};
    qcom_glink_init(&d.glink, send, receive, ringGlink, &d);
    const QcomGlinkClient client = {gprState, receiveGpr};
    d.gpr = qcom_glink_channel(&d.glink, "adsp_apps", 512, 20, d.intents, &client, &d, 0);
    if (!d.gpr) return fail("gpr-channel", ENOMEM);
#if XUANYUAN_CHARGER
    const QcomGlinkClient pmicClient = {pmicState, receivePmic};
    d.pmic = qcom_glink_channel(&d.glink, "PMIC_RTR_ADSP_APPS", 512, 8, d.pmicIntents, &pmicClient, &d, 0);
    if (!d.pmic) kprintf("XGPU XCHG FAILED step=pmic-channel\n");
#endif
    registerSensorChannels(d);
    gpr_spf_init(&d.spf, kGprPort, 6);

    uint8_t query[GPR_HEADER_BYTES];
    uint32_t bytes = 0;
    unsigned nextQuery = 0;
    for (unsigned elapsed = 0; elapsed < 15000; elapsed += 5) {
        if (serviceGlink(d)) return fail("glink-fifo", EIO);
        if (d.spf.state == SpfReady) {
            kprintf("XGPU XADSP SPF ready queries=%u rx=%u tx=%u\n", d.spf.queries, d.glink.rx_messages, d.glink.tx_messages);
            kprintf("XGPU XADSP GLINK_SURVEY unknown=%u names=%s\n", d.glink.unknown_opens, d.glink.unknown_names);
            return 0;
        }
        if (d.spf.state == SpfGaveUp) break;
        if (d.gpr->up && elapsed >= nextQuery) {
            if (!bytes) {
                if (d.spf.state == SpfWaiting) gpr_spf_timeout(&d.spf);
                bytes = gpr_spf_next(&d.spf, query);
            }
            if (bytes && !qcom_glink_send(&d.glink, d.gpr, query, bytes)) {
                bytes = 0;
                nextQuery = elapsed + 1000;
            }
        }
        IOSleep(5);
    }
    kprintf("XGPU XADSP GLINK timeout version=%u channel=%u rx=%u tx=%u unknown=%u names=%s\n", d.glink.version_agreed,
        d.gpr->up, d.glink.rx_messages, d.glink.tx_messages, d.glink.unknown_opens, d.glink.unknown_names);
    return fail("spf-ready", ETIMEDOUT);
}

#if XUANYUAN_SPEAKER_ENDPOINT
// Mi_acdb_cal.acdb uses TDM-LPAIF-RX-SECONDARY with slots 0 and 1 in a 4-slot frame.
constexpr ArTdm kSpeakerFrame = {0, 1, 1, 1, 3, 4, 32, 1, 0, 1};
constexpr ArFormat kSpeakerFormat = {48000, 32, 2};
constexpr uint32_t kSpeakerBitClock = kSpeakerFormat.rate * kSpeakerFrame.slots * kSpeakerFrame.slot_width;
constexpr uint32_t kClockAttribute = 4; // qcom,tdm-clk-attribute in xuanyuan's sound node.

int speakerCommand(Adsp &d, const char *name, const uint8_t *packet, uint32_t size)
{
    GprPacket command = {};
    if (!size || gpr_decode(packet, size, &command) != GprOk || command.size != size)
        return fail(name, EINVAL);
    d.reply = {command.token, command.dst_port, command.opcode, 0, false};
    bool sent = false;
    for (unsigned elapsed = 0; elapsed < 1600; elapsed += 5) {
        if (serviceGlink(d)) break;
        if (d.reply.received) break;
        if (!sent && d.gpr->up) {
            const int rc = qcom_glink_send(&d.glink, d.gpr, packet, size);
            if (!rc) sent = true;
            else if (rc != QcomGlinkAgain) break;
        }
        IOSleep(5);
    }
    const bool received = d.reply.received;
    const uint32_t status = d.reply.status;
    d.reply = {};
    kprintf("XGPU XADSP SPEAKER command=%s opcode=0x%x sent=%u received=%u dsp_status=0x%x\n",
        name, command.opcode, sent, received, status);
    return !received ? ETIMEDOUT : (status ? EIO : 0);
}

int configureSpeakerEndpoint(Adsp &d, bool probeAmp)
{
    uint8_t packet[GPR_MAX_PACKET] = {};
    uint32_t token = 0x100;
    auto configure = [&](const char *name, uint32_t size) {return speakerCommand(d, name, packet, size);};
    auto vote = [&](bool enable) {
        return configure(enable ? "lpass-audio-on" : "lpass-audio-off",
            ar_prm_vote(packet, sizeof(packet), kGprPort, ++token, AR_HW_DCODEC, enable));
    };
    auto clock = [&](uint32_t rate) {
        return configure(rate ? "tdm-clock-on" : "tdm-clock-off",
            ar_prm_clock_attr(packet, sizeof(packet), kGprPort, ++token, AR_CLK_SEC_TDM_IBIT, rate, kClockAttribute));
    };
    int rc = vote(true);
    if (rc) return rc;
    rc = clock(kSpeakerBitClock);
    if (!rc) {
        rc = configure("graph-open", ar_open_speaker_device(packet, sizeof(packet), kGprPort, ++token));
        if (!rc) {
            rc = configure("tdm-config",
                ar_config_speaker_tdm(packet, sizeof(packet), kGprPort, ++token, &kSpeakerFrame, &kSpeakerFormat));
#if XUANYUAN_SPEAKER_AMP
            if (!rc && probeAmp) rc = xuanyuan_speaker_amp_trial(true);
#endif
            const int close = configure("graph-close",
                ar_graph_command(packet, sizeof(packet), kGprPort, ++token, AR_OP_GRAPH_CLOSE, AR_SG_SPEAKER));
            if (!rc) rc = close;
        }
        const int off = clock(0);
        if (!rc) rc = off;
    }
    const int off = vote(false);
    if (!rc) rc = off;
    if (!rc) kprintf("XGPU XADSP SPEAKER endpoint accepted bclk=%u slots=%u mask=0x%x\n",
        kSpeakerBitClock, kSpeakerFrame.slots, kSpeakerFrame.slot_mask);
    return rc;
}
#endif

#if XUANYUAN_SPEAKER_AMP
void surveyAudioSmmu()
{
    // The stock msm-audio-ion node matches these four streams with
    // <0x1001 0x80> and <0x1041 0x20> on the APPS SMMU.
    constexpr uint16_t streams[] = {0x1001, 0x1081, 0x1041, 0x1061};
    constexpr uint32_t owner = 0x58414453; // XADS
    constexpr unsigned bytes = 0x100000, pageSize = 4096;
    Window window = {};
    if (!window.open(0x15000000, bytes)) {
        kprintf("XGPU XADSP DMA survey mapping failed\n");
        window.close();
        return;
    }
    if (sm8750_smmu_configuration_take(owner)) {
        kprintf("XGPU XADSP DMA survey configuration busy\n");
        window.close();
        return;
    }
    const uint32_t id0 = window.read(0x20), id1 = window.read(0x24), id2 = window.read(0x28);
    const unsigned groups = id0 & 0xff, banks = id1 & 0xff;
    const unsigned pages = 1u << (((id1 >> 28) & 7u) + 1u);
    const bool supported = (id0 & 0x48000100u) == 0x48000000u && groups >= 1 && groups <= 128 &&
        (id2 & (1u << 12)) && !(id1 & (1u << 31)) && banks && banks <= pages &&
        2u * pages * pageSize <= bytes;
    struct Route {
        unsigned matches, group;
        uint32_t smr, s2cr, control, format;
    } routes[sizeof(streams) / sizeof(streams[0])] = {};
    if (supported) {
        for (unsigned s = 0; s < sizeof(streams) / sizeof(streams[0]); ++s) {
            auto &route = routes[s];
            for (unsigned i = 0; i < groups; ++i) {
                const uint32_t smr = window.read(0x800 + 4 * i), mask = (smr >> 16) & 0x7fff;
                if (!(smr & (1u << 31)) || ((smr ^ streams[s]) & ~mask & 0x7fffu)) continue;
                if (++route.matches != 1) continue;
                route.group = i;
                route.smr = smr;
                route.s2cr = window.read(0xc00 + 4 * i);
                const unsigned bank = route.s2cr & 0xff;
                if (!(route.s2cr & (3u << 16)) && bank < banks) {
                    route.control = window.read((pages + bank) * pageSize);
                    route.format = window.read(0x1800 + 4 * bank);
                }
            }
        }
    }
    const int released = sm8750_smmu_configuration_give(owner);
    window.close();
    kprintf("XGPU XADSP DMA survey id0=%08x id1=%08x id2=%08x groups=%u banks=%u supported=%u lease_rc=%d\n",
        id0, id1, id2, groups, banks, supported, released);
    if (!supported) return;
    for (unsigned s = 0; s < sizeof(streams) / sizeof(streams[0]); ++s) {
        const auto &route = routes[s];
        kprintf("XGPU XADSP DMA stream=%04x matches=%u group=%u smr=%08x s2cr=%08x sctlr=%08x cba2r=%08x\n",
            streams[s], route.matches, route.group, route.smr, route.s2cr, route.control, route.format);
    }
}
#endif

#if XUANYUAN_PROTECTED_PLAYBACK
int powerRequestedRoute(XuanyuanSpeakerAmp *amp)
{
    const uint32_t target = xuanyuan_audio_output_target_route();
    int rc = xuanyuan_speaker_set_route(amp, target);
    if (!rc) rc = xuanyuan_speaker_power(amp, true);
    xuanyuan_audio_output_note_route_switch(target, rc);
    return rc;
}

int doSpeakerAction(void *context, XuanyuanSpeakerAction action)
{
    auto &amp = *static_cast<XuanyuanSpeakerAmp **>(context);
    switch (action) {
        case XuanyuanPrepareSpeaker:
            return xuanyuan_speaker_acquire(amp, xuanyuan_audio_output_target_route());
        case XuanyuanPowerSpeakerUp:
            return powerRequestedRoute(amp);
        case XuanyuanPowerSpeakerDown:
            return xuanyuan_speaker_power(amp, false);
        case XuanyuanReleaseSpeaker:
            xuanyuan_speaker_release(amp);
            return 0;
        default:
            return ENOTSUP;
    }
}

int publishPlayback(void *, uint32_t offset, uint32_t bytes)
{
    return xuanyuan_audio_dma_publish(offset, bytes);
}

uint32_t elapsedMs(uint64_t start)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
    return uint32_t(ns / 1000000);
}

void runPlaybackCommands(Adsp &d, XuanyuanPlayback &playback)
{
    auto &seq = playback.sequence;
    uint8_t packet[GPR_MAX_PACKET];
    while (const uint32_t size = xuanyuan_playback_next(playback, packet, sizeof(packet))) {
        const unsigned step = seq.pending_undo ? seq.undo_next : seq.done;
        const uint32_t limit = seq.pending_opcode == AR_OP_GRAPH_OPEN ? 6000 : 2400;
        const uint64_t start = mach_absolute_time();
        const uint32_t replies = seq.answers;
        bool sent = false;
        uint32_t nextKick = 400;
        while (elapsedMs(start) < limit) {
            if (serviceGlink(d) || !d.gpr->up) {
                ar_seq_abort(&seq, ArSeqErrDspDown, 1);
                break;
            }
#if XUANYUAN_NATIVE_MIC
            pollMic(d);
#endif
            if (seq.state != ArSeqWaiting) break;
            if (!sent) {
                const int rc = qcom_glink_send(&d.glink, d.gpr, packet, size);
                if (!rc) sent = true;
                else if (rc != QcomGlinkAgain) {
                    ar_seq_abort(&seq, ArSeqErrDspDown, 1);
                    break;
                }
            } else if (elapsedMs(start) >= nextKick &&
                       d.glink.tx.head && d.glink.tx.tail && *d.glink.tx.head != *d.glink.tx.tail) {
                ringGlink(&d);
                nextKick += 400;
            }
            IOSleep(3);
        }
        const bool received = seq.answers != replies;
        if (seq.state == ArSeqWaiting) ar_seq_timeout(&seq);
        kprintf("XGPU XADSP PLAY command=%s undo=%u sent=%u ack=%u status=%u error=%d\n",
            ar_seq_step_name(&seq, step), seq.pending_undo, sent, received, received ? seq.last_status : 0, seq.error);
        if (!received) {
            kprintf("XGPU XADSP PLAY glink rx=%u tx=%u drop=%u ign=%u txh=%u txt=%u rxh=%u rxt=%u smp=0x%x\n",
                d.glink.rx_messages, d.glink.tx_messages, d.glink.dropped, seq.ignored,
                d.glink.tx.head ? *d.glink.tx.head : 0u, d.glink.tx.tail ? *d.glink.tx.tail : 0u,
                d.glink.rx.head ? *d.glink.rx.head : 0u, d.glink.rx.tail ? *d.glink.rx.tail : 0u, d.slave);
            if (auto *reason = findItem(d, kCrash, 4)) {
                char crash[65] = {};
                for (unsigned i = 0; i < 64 && reason[i]; ++i)
                    crash[i] = (reason[i] >= ' ' && reason[i] <= '~') ? char(reason[i]) : ' ';
                if (crash[0]) kprintf("XGPU XADSP PLAY crash=%s\n", crash);
            }
        }
    }
}

int runTestPcm(Adsp &d, XuanyuanPlayback &playback)
{
    if (xuanyuan_playback_start_pcm(playback)) return EIO;
    constexpr unsigned periods = XuanyuanPlaybackRate / XuanyuanPeriodFrames;
    int16_t samples[XuanyuanPeriodSamples] = {};
    uint8_t packet[GPR_MAX_PACKET];
    uint32_t pending = 0;
    int rc = 0;
    const uint64_t start = mach_absolute_time();
    for (uint32_t ms = 0; playback.pump.returned < periods && ms < 3500; ms = elapsedMs(start)) {
        if (serviceGlink(d) || !d.gpr->up) {
            ar_seq_abort(&playback.sequence, ArSeqErrDspDown, 1);
            rc = EIO;
            break;
        }
        if (playback.sequence.state != ArSeqUp || xuanyuan_audio_dma_faulted()) {
            rc = EIO;
            break;
        }
        if (ar_pump_check(&playback.pump, ms)) {
            rc = ETIMEDOUT;
            break;
        }
        if (!pending && playback.pump.sent < periods && ar_pump_free_slot(&playback.pump) >= 0) {
            if (playback.audible) xuanyuan_playback_tone(playback.pump.sent, samples);
            pending = xuanyuan_playback_write(playback, samples, packet, sizeof(packet), ms);
        }
        if (pending) {
            const int result = qcom_glink_send(&d.glink, d.gpr, packet, pending);
            if (!result) pending = 0;
            else if (result != QcomGlinkAgain) {
                rc = EIO;
                break;
            }
        }
        IOSleep(2);
    }
    if (!rc && playback.pump.returned != periods) rc = ETIMEDOUT;
    kprintf("XGPU XADSP PCM %s rate=%u frames=%u sent=%u completed=%u errors=%u rc=%d\n",
        playback.audible ? "tone" : "muted", XuanyuanPlaybackRate, XuanyuanPeriodFrames,
        playback.pump.sent, playback.pump.returned, playback.pump.errors, rc);
    return rc;
}

#if XUANYUAN_NATIVE_PLAYBACK
int runNativePcm(Adsp &d, XuanyuanPlayback &playback, XuanyuanSpeakerAmp *amp, uint32_t generation, uint32_t token)
{
    if (xuanyuan_playback_start_pcm(playback)) return EIO;
    playback.pump.token_base = token;
    int16_t samples[XuanyuanPeriodSamples];
    uint8_t packet[GPR_MAX_PACKET];
    uint32_t pending = 0;
    uint64_t first = xuanyuan_audio_output_first_period();
    uint64_t next = first;
    uint32_t lastReturned = 0;
    int32_t peak0 = 0, peak1 = 0;
    uint32_t nzPeriods = 0, firstNz = 0, lastNz = 0;
    enum RouteRampState { RouteIdle, RouteFadeOut, RouteDrain, RouteFadeIn };
    RouteRampState ramp = RouteIdle;
    constexpr uint32_t kRampPeriods = 2;
    constexpr int32_t kRampFrames = kRampPeriods * XuanyuanPeriodFrames;
    uint32_t rampPeriodsLeft = 0;
    uint32_t curRoute = xuanyuan_speaker_route(amp);
    bool curVoiceSpk = (curRoute == XuanyuanAudioRouteSpeaker) && xuanyuan_audio_input_running();
    (void)xuanyuan_speaker_set_dvc_voice(amp, curVoiceSpk);
    xuanyuan_audio_output_note_voice_mode(curVoiceSpk);
    bool running = true, loggedSound = false;
    int rc = 0;
    const uint64_t start = mach_absolute_time();
    while (running || pending || playback.pump.in_flight) {
        const uint32_t ms = elapsedMs(start);
        if (serviceGlink(d) || !d.gpr->up) {
            ar_seq_abort(&playback.sequence, ArSeqErrDspDown, 1);
            rc = EIO;
            break;
        }
        if (playback.sequence.state != ArSeqUp || xuanyuan_audio_dma_faulted()) {
            rc = EIO;
            break;
        }
        if (ar_pump_check(&playback.pump, ms)) {
            rc = ETIMEDOUT;
            break;
        }
        if (playback.pump.returned != lastReturned) {
            lastReturned = playback.pump.returned;
            uint64_t adjusted = next;
            xuanyuan_audio_output_sync(next, first + lastReturned, first, &adjusted);
            next = adjusted;
        }
        const uint32_t desiredRoute = xuanyuan_audio_output_target_route();
        const bool wantVoiceSpk = (curRoute == XuanyuanAudioRouteSpeaker) && xuanyuan_audio_input_running();
        if (running && ramp == RouteIdle && wantVoiceSpk != curVoiceSpk) {
            if (xuanyuan_speaker_set_dvc_voice(amp, wantVoiceSpk) == 0) {
                curVoiceSpk = wantVoiceSpk;
                xuanyuan_audio_output_note_voice_mode(curVoiceSpk);
            }
        }
        if (running && ramp == RouteIdle && desiredRoute != curRoute) {
            ramp = RouteFadeOut;
            rampPeriodsLeft = kRampPeriods;
        }
        if (running && ramp == RouteDrain && !pending && !playback.pump.in_flight) {
            running = xuanyuan_audio_output_active(generation);
            if (running && desiredRoute != curRoute) {
                // A route failure can leave either amp powered down. Tear down this DMA session.
                const int swRc = xuanyuan_speaker_set_route(amp, desiredRoute);
                xuanyuan_audio_ref_reset();
                xuanyuan_audio_output_note_route_switch(desiredRoute, swRc);
                if (swRc) {
                    rc = swRc;
                    break;
                }
                curRoute = desiredRoute;
                curVoiceSpk = (curRoute == XuanyuanAudioRouteSpeaker) && xuanyuan_audio_input_running();
                (void)xuanyuan_speaker_set_dvc_voice(amp, curVoiceSpk);
                xuanyuan_audio_output_note_voice_mode(curVoiceSpk);
            }
            ramp = RouteFadeIn;
            rampPeriodsLeft = kRampPeriods;
        }
        if (running && ramp != RouteDrain && !pending && playback.pump.in_flight < 4 &&
            ar_pump_free_slot(&playback.pump) >= 0) {
            running = xuanyuan_audio_output_read_period(generation, next, samples, nullptr);
            if (running) {
                bool periodHasSignal = false;
                const bool fading = ramp == RouteFadeOut || ramp == RouteFadeIn;
                const uint32_t rampOffset = fading ? (kRampPeriods - rampPeriodsLeft) * XuanyuanPeriodFrames : 0;
                for (unsigned i = 0; i < XuanyuanPeriodSamples; i += 2) {
                    if (curRoute == XuanyuanAudioRouteReceiver) {
                        const int16_t mono = int16_t((int32_t(samples[i]) + int32_t(samples[i + 1])) >> 1);
                        samples[i] = samples[i + 1] = mono;
                    }
                    if (fading) {
                        const int32_t pos = int32_t(rampOffset + i / 2);
                        const int32_t gain = ramp == RouteFadeOut ? kRampFrames - 1 - pos : pos + 1;
                        samples[i] = int16_t(int32_t(samples[i]) * gain / kRampFrames);
                        samples[i + 1] = int16_t(int32_t(samples[i + 1]) * gain / kRampFrames);
                    }
                    periodHasSignal |= samples[i] != 0 || samples[i + 1] != 0;
                    const int32_t v0 = samples[i] < 0 ? -int32_t(samples[i]) : int32_t(samples[i]);
                    const int32_t v1 = samples[i + 1] < 0 ? -int32_t(samples[i + 1]) : int32_t(samples[i + 1]);
                    if (v0 > peak0) peak0 = v0;
                    if (v1 > peak1) peak1 = v1;
                }
                const uint32_t sentIdx = playback.pump.sent;
                if (periodHasSignal) {
                    if (!nzPeriods) firstNz = sentIdx;
                    lastNz = sentIdx;
                    ++nzPeriods;
                }
                xuanyuan_audio_ref_push(samples, XuanyuanPeriodFrames, periodHasSignal, generation);
                pending = xuanyuan_playback_write(playback, samples, packet, sizeof(packet), ms);
                if (!pending) {
                    rc = EIO;
                    break;
                }
                if (fading && --rampPeriodsLeft == 0)
                    ramp = ramp == RouteFadeOut ? RouteDrain : RouteIdle;
                ++next;
                if (periodHasSignal && !loggedSound) {
                    kprintf("XGPU XADSP PCM native signal frames=%u completed=%u peak=%d/%d\n",
                        XuanyuanPeriodFrames, playback.pump.returned, peak0, peak1);
                    loggedSound = true;
                }
            }
        }
        if (pending) {
            const int sendRc = qcom_glink_send(&d.glink, d.gpr, packet, pending);
            if (!sendRc) pending = 0;
            else if (sendRc != QcomGlinkAgain) {
                rc = EIO;
                break;
            }
        }
#if XUANYUAN_NATIVE_MIC
        pollMic(d);
#endif
        IOSleep(1);
    }
    xuanyuan_playback_stop_pcm(playback);
    if (rc != 0) {
        kprintf("XGPU XADSP PCM native aborted rc=%d sent=%u completed=%u errors=%u signal=%u peak=%d/%d nz=%u(%u..%u)\n",
            rc, playback.pump.sent, playback.pump.returned, playback.pump.errors, loggedSound,
            peak0, peak1, nzPeriods, firstNz, lastNz);
        return rc;
    }
    kprintf("XGPU XADSP PCM native stopped sent=%u completed=%u errors=%u signal=%u peak=%d/%d nz=%u(%u..%u)\n",
        playback.pump.sent, playback.pump.returned, playback.pump.errors, loggedSound,
        peak0, peak1, nzPeriods, firstNz, lastNz);
    xuanyuan_audio_output_stop_session(generation, playback.pump.sent, playback.pump.returned, playback.pump.errors);
    return 0;
}
#endif

int runProtectedPlayback(Adsp &d, const XuanyuanAudioDmaBuffer &buffer, bool audible)
{
    XuanyuanSpeakerAmp *amp = nullptr;
    XuanyuanPlayback playback = {};
    if (xuanyuan_playback_init(playback, buffer.cpu, buffer.dsp, kGprPort, 0x1000, audible, &amp,
                               publishPlayback, doSpeakerAction, xuanyuan_audio_dma_start,
                               xuanyuan_audio_dma_stop)) return EINVAL;
    d.playback = &playback;
    runPlaybackCommands(d, playback);
    auto &seq = playback.sequence;
    int rc = EIO;
    if (seq.state == ArSeqUp) rc = runTestPcm(d, playback);
    if (seq.state == ArSeqUp) {
        if (rc) ar_seq_abort(&seq, rc == ETIMEDOUT ? ArSeqErrTimeout : ArSeqErrAbort, 0);
        else ar_seq_stop(&seq);
    }
    runPlaybackCommands(d, playback);
    xuanyuan_speaker_release(amp);
    d.playback = nullptr;
    if (!rc && (seq.state != ArSeqDown || seq.undo_errors)) rc = EIO;
    kprintf("XGPU XADSP PLAY complete muted=%u state=%d error=%d undo_errors=%u rc=%d\n",
        !audible, seq.state, seq.error, seq.undo_errors, rc);
    return rc;
}

#if XUANYUAN_NATIVE_PLAYBACK
int runNativeResident(Adsp &d, const XuanyuanAudioDmaBuffer &buffer, uint32_t &generation, uint32_t &token)
{
    if (token > UINT32_MAX - 2 * AR_SEQ_TOKEN_SPAN) return EINVAL;
    XuanyuanSpeakerAmp *amp = nullptr;
    XuanyuanPlayback playback = {};
    const uint32_t seqToken = token;
    uint32_t pcmToken = token + AR_SEQ_TOKEN_SPAN;
    if (xuanyuan_playback_init(playback, buffer.cpu, buffer.dsp, kGprPort, seqToken, true, &amp,
                               publishPlayback, doSpeakerAction, xuanyuan_audio_dma_start,
                               xuanyuan_audio_dma_stop, false)) return EINVAL;
    d.playback = &playback;
    runPlaybackCommands(d, playback);
    auto &seq = playback.sequence;
    int rc = EIO;
    if (seq.state == ArSeqUp) {
        constexpr uint32_t kResidentIdleMs = 25000;
        while (seq.state == ArSeqUp) {
            rc = runNativePcm(d, playback, amp, generation, pcmToken);
            pcmToken += AR_SEQ_TOKEN_SPAN;
            if (rc != 0 || pcmToken > UINT32_MAX - 2 * AR_SEQ_TOKEN_SPAN) break;
            const int downRc = xuanyuan_speaker_power(amp, false);
            kprintf("XGPU XADSP PLAY resident idle gen=%u mute_rc=%d\n", generation, downRc);
            if (downRc != 0) {
                rc = downRc;
                break;
            }
            bool resumed = false;
            const uint64_t idleStart = mach_absolute_time();
            while (elapsedMs(idleStart) < kResidentIdleMs) {
                if (serviceGlink(d) || !d.gpr->up || xuanyuan_audio_dma_faulted()) {
                    ar_seq_abort(&seq, ArSeqErrDspDown, 1);
                    rc = EIO;
                    break;
                }
#if XUANYUAN_NATIVE_MIC
                pollMic(d);
#endif
                const uint32_t nextGen = xuanyuan_audio_output_generation();
                if (nextGen != 0 && nextGen != generation) {
                    bool stable = true;
                    for (unsigned w = 0; w < 4; ++w) {
                        if (serviceGlink(d)) {
                            ar_seq_abort(&seq, ArSeqErrDspDown, 1);
                            rc = EIO;
                            stable = false;
                            break;
                        }
#if XUANYUAN_NATIVE_MIC
                        pollMic(d);
#endif
                        IOSleep(10);
                    }
                    if (!stable) break;
                    if (!d.gpr->up || xuanyuan_audio_dma_faulted()) {
                        ar_seq_abort(&seq, ArSeqErrDspDown, 1);
                        rc = EIO;
                        break;
                    }
                    if (xuanyuan_audio_output_generation() == nextGen) {
                        const int upRc = powerRequestedRoute(amp);
                        kprintf("XGPU XADSP PLAY resident resume gen=%u unmute_rc=%d\n", nextGen, upRc);
                        if (upRc != 0) {
                            rc = upRc;
                            break;
                        }
                        generation = nextGen;
                        resumed = true;
                        break;
                    }
                }
                IOSleep(10);
            }
            if (!resumed) break;
        }
    }
    if (seq.state == ArSeqUp) {
        if (rc) ar_seq_abort(&seq, rc == ETIMEDOUT ? ArSeqErrTimeout : ArSeqErrAbort, 0);
        else ar_seq_stop(&seq);
    }
    runPlaybackCommands(d, playback);
    xuanyuan_speaker_release(amp);
    d.playback = nullptr;
    token = pcmToken + AR_SEQ_TOKEN_SPAN;
    if (!rc && (seq.state != ArSeqDown || seq.undo_errors)) rc = EIO;
    kprintf("XGPU XADSP PLAY complete muted=0 state=%d error=%d undo_errors=%u rc=%d\n",
        seq.state, seq.error, seq.undo_errors, rc);
    return rc;
}

void surveyPmihHapticsSpmi()
{
    Window core = {}, cnfg = {};
    const IOOptionBits options = kIOMapInhibitCache | kIOMapReadOnly;
    if (core.open(0x0c400000, 0x3000, options) && core.read(0) == 0x70020000u &&
        cnfg.open(0x0c42d000, 0x4000, options)) {
        const uint32_t count = core.read(4) & 0x7ffu;
        if (count <= 1024) {
            unsigned matches = 0;
            for (uint32_t apid = 0; apid < count; ++apid) {
                const uint32_t ppid = (core.read(0x2000 + 4 * apid) >> 8) & 0xfffu;
                if ((ppid >> 8) != 7 || (ppid & 0xffu) < 0xf0u || matches >= 16) continue;
                kprintf("XGPU XHAP SPMI_SURVEY apid=%u ppid=0x%03x owner=%u\n",
                        apid, ppid, cnfg.read(4 * apid) & 7u);
                ++matches;
            }
        }
    }
    cnfg.close();
    core.close();
}

void runNativePlayback(Adsp &d, const XuanyuanAudioDmaBuffer &buffer)
{
    surveyPmihHapticsSpmi();
    xuanyuan_adsp_diag[0] = 2;
    const int rc = xuanyuan_audio_output_publish();
    xuanyuan_adsp_diag[2] = rc;
    if (!rc) xuanyuan_adsp_diag[0] = 3;
    kprintf("XGPU XADSP NATIVE output published rc=%d\n", rc);
    if (rc) return;
    uint8_t votePkt[GPR_MAX_PACKET] = {};
    (void)speakerCommand(d, "lpass-audio-on", votePkt,
        ar_prm_vote(votePkt, sizeof(votePkt), kGprPort, 0x8000, AR_HW_DCODEC, 1));
    (void)speakerCommand(d, "tdm-clock-on", votePkt,
        ar_prm_clock_attr(votePkt, sizeof(votePkt), kGprPort, 0x8001, AR_CLK_SEC_TDM_IBIT,
                          kSpeakerBitClock, kClockAttribute));
#if XUANYUAN_NATIVE_MIC
    const XuanyuanMicHost micHost = {&d, sendMicGpr, serviceMicLink, micLinkUp, voteMicRail,
                                    d.vrmLdob15, d.vrmLdoi2, d.vrmBobb1};
    d.mic = xuanyuan_mic_create(micHost, buffer);
    if (!d.mic) kprintf("XGPU XADSP MIC allocation failed\n");
#endif
    uint32_t token = 0x10000;
    uint32_t idleTicks = 0;
    uint32_t failedGeneration = 0;
    while (!serviceGlink(d) && d.gpr->up && !xuanyuan_audio_dma_faulted()) {
#if XUANYUAN_NATIVE_MIC
        pollMic(d);
#endif
        const uint32_t generation = xuanyuan_audio_output_generation();
        if (generation && generation != failedGeneration) {
            idleTicks = 0;
            bool linkFailed = false;
            for (unsigned w = 0; w < 8; ++w) {
                if (serviceGlink(d)) {
                    linkFailed = true;
                    break;
                }
#if XUANYUAN_NATIVE_MIC
                pollMic(d);
#endif
                IOSleep(10);
            }
            if (linkFailed || !d.gpr->up || xuanyuan_audio_dma_faulted()) break;
            if (xuanyuan_audio_output_generation() != generation) continue;
            if (token > UINT32_MAX - 2 * AR_SEQ_TOKEN_SPAN) break;
            uint32_t curGen = generation;
            const int playRc = runNativeResident(d, buffer, curGen, token);
            if (playRc != 0) {
                failedGeneration = curGen;
                xuanyuan_audio_output_diag_dump();
            } else {
                failedGeneration = 0;
            }
        } else {
            if (!generation) failedGeneration = 0;
            if (++idleTicks % 1500 == 0) xuanyuan_audio_output_diag_dump();
            IOSleep(5);
        }
    }
#if XUANYUAN_NATIVE_MIC
    if (d.mic) {
        xuanyuan_mic_shutdown(*d.mic);
        d.mic = nullptr;
    }
#endif
}
#endif
#endif

void adspThread(void *parameter, wait_result_t)
{
    thread_set_thread_name(current_thread(), "xuanyuan-adsp");
    const unsigned mode = unsigned(reinterpret_cast<uintptr_t>(parameter));
    xuanyuan_adsp_diag[0] = 1;
    kprintf("XGPU XADSP worker mode=%u\n", mode);
#if XUANYUAN_SPEAKER_AMP
    if (mode == 4) {
        const int rc = xuanyuan_speaker_amp_trial(false);
        kprintf("XGPU XADSP AMP standalone rc=%d\n", rc);
        return;
    }
    if (mode == 5) surveyAudioSmmu();
#endif
    auto *d = static_cast<Adsp *>(IOMallocZero(sizeof(Adsp)));
    if (!d) {fail("state", ENOMEM); return;}
    if (!startDsp(*d) && !runGpr(*d)) {
        int endpoint = 0;
#if XUANYUAN_SPEAKER_ENDPOINT
        if (mode == 3 || mode == 5) endpoint = configureSpeakerEndpoint(*d, mode == 5);
#endif
        // Keep servicing GLINK until the diagnostic boot ends or the DSP reports a crash.
        bool keep = !endpoint;
#if XUANYUAN_PROTECTED_PLAYBACK
        if (mode >= 6) {
            keep = false;
            XuanyuanAudioDmaBuffer buffer = {};
            if (!xuanyuan_audio_dma_prepare(buffer)) {
                d->audioDma = true;
#if XUANYUAN_NATIVE_PLAYBACK
                if (mode == 8) runNativePlayback(*d, buffer);
                else
#endif
                    (void)runProtectedPlayback(*d, buffer, mode == 7);
            }
        }
#endif
        if (keep) {
            while (!serviceGlink(*d)) IOSleep(20);
        }
    }
    if (d->slave & kFatal) {
        if (auto *reason = findItem(*d, kCrash, 4))
            kprintf("XGPU XADSP DSP crashed reason_word=0x%x\n", *reinterpret_cast<volatile uint32_t *>(reason));
    }
#if XUANYUAN_PROTECTED_PLAYBACK
    if (d->audioDma) xuanyuan_audio_dma_close();
#endif
    if (d->ipcrtr) xuanyuan_sensors_link(XuanyuanSensorLink::Ipcrtr, false);
    if (d->fastrpc) xuanyuan_sensors_link(XuanyuanSensorLink::FastRpc, false);
    if (d->claimedDsp) {
        if (d->ready && !(d->slave & kFatal) && qcom_smp2p_update(&d->state, d->stopEntry, 1, 1)) {
            d->ipcc.write(QCOM_IPCC_SEND, kSmpBell);
            for (unsigned i = 0; i < 100 && !(d->slave & kStopAck); ++i) { IOSleep(5); pollSmp(*d); }
        }
        if (shutdownPas(*d, kDsp.pas)) xuanyuan_sensors_dsp_stopped();
    }
    if (d->claimedDtb) shutdownPas(*d, kDtb.pas);
    releaseMetadata(d->dspMetadata);
    releaseMetadata(d->dtbMetadata);
    if (d->votes) setVotes(*d, false);
    if (d->loadState) setLoadState(*d, false);
    if (d->transfer) IOFreeData(d->transfer, kTransferBytes);
    d->aoss.close();
    d->ipcc.close();
    d->mutex.close();
    d->smemWindow.close();
    if (d->ipcrtrIntents) IOFree(d->ipcrtrIntents, kQrtrIntentBytes * kQrtrIntents);
    if (d->fastrpcIntents) IOFree(d->fastrpcIntents, kFastRpcIntentBytes * kFastRpcIntents);
    IOFree(d, sizeof(*d));
}
} // namespace

extern "C" void xuanyuan_adsp_start(void)
{
#if XUANYUAN_AUDIO_RELEASE
    constexpr unsigned mode = 8;
    kprintf("XGPU XADSP release speaker initialization\n");
#else
    unsigned mode = 0;
    if (!PE_parse_boot_argn("xads", &mode, sizeof(mode))) return;
#if XUANYUAN_NATIVE_PLAYBACK
    if (mode < 2 || mode > 8) return;
#elif XUANYUAN_PROTECTED_PLAYBACK
    if (mode < 2 || mode > 7) return;
#elif XUANYUAN_SPEAKER_AMP
    if (mode < 2 || mode > 5) return;
#elif XUANYUAN_SPEAKER_ENDPOINT
    if (mode != 2 && mode != 3) return;
#else
    if (mode != 2) return;
#endif
#endif
    thread_t thread = THREAD_NULL;
    kprintf("XGPU XADSP launch mode=%u\n", mode);
    auto *parameter = reinterpret_cast<void *>(uintptr_t(mode));
    if (kernel_thread_start(adspThread, parameter, &thread) != KERN_SUCCESS) {fail("thread", ENXIO); return;}
    thread_deallocate(thread);
}
