// A830 (Adreno 830) xuanyuan board glue for the 24A446 adapter package.
// Copied from the v38 GPU line (XuanyuanGpuS0.cpp); calls adreno830_start() from
// runNativeAdreno() when xuanyuan-gpu-s0=1 is set.
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xuanyuan Adreno 830 S0 qualification. No register writes or driver publication.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#if defined(XY_ENABLE_BASEBAND)
#include <IOKit/IODeviceTreeSupport.h>
#endif
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <sys/proc.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <sys/proc_internal.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <mach/arm/thread_status.h>
#include <string.h>

#include "A830Votes.h"
#include "NativeAdrenoSha256.h"
#include "Sm8750GpuPower.h"
#include "Sm8750Scm.h"
#include "A830Smmu.h"
#include "A830GmuFirmware.h"
#include "NativeAdrenoGmuContext.h"
#include "NativeAdrenoGpuContext.h"
#include "A830Cp.h"
#include "A830Fence.h"
#include "A830PowerState.h"
#include "A830Irq.h"
#include "A830SelfTest.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoTimer.h"
#include "NativeAdrenoPublish.h"
#include "XuanyuanGpuInputs.h"
#include "Sm8750Rpmh.h"
#include "Sm8750AossQmp.h"



extern "C" void xuanyuan_ufs_get_ahit_diag(uint32_t out[8]) __attribute__((weak));
int xuanyuan_usb_stage1_summary(char *summary, size_t size);

static int xuanyuanUfsAhit SYSCTL_HANDLER_ARGS
{
    if (!xuanyuan_ufs_get_ahit_diag) return ENXIO;
    uint32_t diag[8] = {};
    xuanyuan_ufs_get_ahit_diag(diag);
    char summary[256];
    const int n = snprintf(summary, sizeof(summary),
        "cap=0x%08x cap_ah8=%u hw_ver=0x%08x ah8_cfg=0x%08x ahit_before=0x%x "
        "ahit=0x%x io_errors=%u quiesce_calls=%u lun5_phys_wr=%u",
        diag[0], (diag[0] >> 23) & 1u, diag[1], diag[2], diag[3], diag[4], diag[5], diag[6], diag[7]);
    if (n < 0 || unsigned(n) >= sizeof(summary)) return EOVERFLOW;
    return SYSCTL_OUT(req, summary, unsigned(n) + 1u);
}

static int xuanyuanUsbStage1 SYSCTL_HANDLER_ARGS
{
    char summary[512];
    const int n = xuanyuan_usb_stage1_summary(summary, sizeof(summary));
    if (n < 0) return -n;
    if (unsigned(n) >= sizeof(summary)) return EOVERFLOW;
    return SYSCTL_OUT(req, summary, unsigned(n) + 1u);
}

SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_ufs_ahit, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                 nullptr, 0, xuanyuanUfsAhit, "A", "Xuanyuan UFS Auto-Hibern8 diagnostics");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_usb_stage1, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                 nullptr, 0, xuanyuanUsbStage1, "A", "Xuanyuan read-only USB Stage 1 probe");

static void registerWave74bSysctls()
{
    static bool registered;
    if (__atomic_exchange_n(&registered, true, __ATOMIC_ACQ_REL)) return;
    sysctl_register_oid(&sysctl__kern_xuanyuan_ufs_ahit);
    sysctl_register_oid(&sysctl__kern_xuanyuan_usb_stage1);
}

static void xuanyuan_gpu_deferred_entry(void *parameter, wait_result_t);

extern "C" {
kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter,
    uint8_t priority, thread_t *new_thread);
void thread_deallocate(thread_t thread);
}


// ---- Defer-delay read helper (bh-322) ------------------------------------------------------
static unsigned readDeferSeconds()
{
    unsigned value = 0;
    if (PE_parse_boot_argn("xuanyuan-gpu-defer", &value, sizeof(value)) && value > 0)
        return value;
    value = 0;
    if (PE_parse_boot_argn("xgd", &value, sizeof(value)) && value > 0)
        return value;
    return 0;
}


// ---- Native driver start after S0..S2 (bh-324) ---------------------------------------------
extern "C" unsigned xuanyuan_gpu_native_stop = 0;
extern "C" IOReturn xuanyuan_gpu_stop_rc = 0;
extern "C" unsigned xuanyuan_gpu_stop_ran = 0;
static void xuanyuan_gpu_alive_entry(void *parameter, wait_result_t);
extern "C" IOReturn adreno830_stop_gpu(void);
extern "C" IOReturn adreno830_stop_gpu_full(void);
extern "C" unsigned xuanyuan_gpu_output_bits = 0;

// ---- S0/S1 progress markers (bh-282) -------------------------------------------------------
// The board glue and the driver overlay call xuanyuan_gpu_s0_marker(step) at visible points of
// the bring-up. With xuanyuan-gpu-earlylog=1 each call writes a 4 KiB record into the persistent
// boot-log window (relative block 768, past every writer-owned block) through the UFS log
// helpers, so even a reset seconds later leaves the progress on flash.
extern "C" int native_ufs_log_open(uint64_t *, uint64_t *, const char **) __attribute__((weak_import));
extern "C" int native_ufs_log_write(uint64_t, uint32_t, const void *) __attribute__((weak_import));
extern "C" int native_ufs_log_sync(void) __attribute__((weak_import));

extern "C" void xuanyuan_gpu_s0_marker(unsigned step)
{
    static bool earlyLog;
    static bool opened;
    static bool usable;
    if (!earlyLog) {
        unsigned enabled = 0;
        earlyLog = PE_parse_boot_argn("xuanyuan-gpu-earlylog", &enabled, sizeof(enabled)) && enabled == 1;
        if (!earlyLog)
            return;
        if (!native_ufs_log_open || !native_ufs_log_write || !native_ufs_log_sync) {
            earlyLog = false;
            return;
        }
        uint64_t first = 0, blocks = 0;
        const char *why = nullptr;
        opened = native_ufs_log_open(&first, &blocks, &why) && blocks > 800;
        usable = opened;
    }
    if (!usable)
        return;
    struct EarlyMarker {
        uint64_t magic;
        uint64_t step;
        uint64_t tick;
        uint64_t caller;
        char text[16];
        uint8_t pad[4064];
    } record = {};
    record.magic = 0x5847504D41524B31ull; // "XGPMARK1"
    record.step = step;
    record.tick = mach_absolute_time();
    __asm__ volatile("mov %0, x30" : "=r"(record.caller));
    const char text0[] = "XGPU-EARLY";
    for (unsigned i = 0; i < sizeof(text0); ++i)
        record.text[i] = text0[i];
    if (!native_ufs_log_write(768, 1, &record)) {
        usable = false;
        return;
    }
    native_ufs_log_sync();
}

extern "C" void xuanyuan_gpu_s9_registry(void);
extern "C" void xuanyuan_log_start(void);
extern "C" void xy_probe_service_test(void);
extern "C" void xy_publish_probe_test(void);
extern "C" void xy_driver_probe_test(void);
extern "C" void xy_driver_static_init(void);
extern "C" uint32_t native_adreno_publish_stats(uint32_t *closed);
extern "C" unsigned xy_fb_checksum(uint32_t *width, uint32_t *height, uint64_t *bytes);
extern "C" volatile int native_gpu_addon_stage;
extern "C" volatile int native_gpu_addon_status;
extern "C" volatile int native_gpu_addon_files;
extern "C" volatile int native_gpu_addon_written;
extern "C" volatile int native_gpu_addon_same;
extern "C" volatile int native_gpu_addon_failed;
extern "C" volatile int native_gpu_addon_error;
extern "C" void xuanyuan_trace_summary(char *buf, unsigned cap);
extern "C" unsigned xuanyuan_pid1_code(void);
extern "C" unsigned xuanyuan_pid1_count(void);
extern "C" int xuanyuan_pid1_error(void);
extern "C" unsigned xuanyuan_p1_fcntl_fd(void);
extern "C" unsigned xuanyuan_p1_fcntl_cmd(void);
extern "C" unsigned xuanyuan_p1_fcntl_n(void);
extern "C" unsigned xuanyuan_p1_sig_n(void);
extern "C" unsigned long long xuanyuan_p1_last_block(void);
extern "C" int xuanyuan_p1_refwait_pid(void);
extern "C" unsigned long long xuanyuan_p1_refwait_ev(void);
extern "C" unsigned xuanyuan_p1_refwait_n(void);
extern "C" unsigned long long xuanyuan_p1_abort_ns(void);
extern "C" unsigned long long xuanyuan_p1_abort_code(void);
extern "C" unsigned xuanyuan_p1_abort_n(void);
extern "C" unsigned xuanyuan_p1_exit_ns(void);
extern "C" unsigned long long xuanyuan_p1_exit_code(void);
extern "C" unsigned xuanyuan_p1_exit_n(void);
extern "C" const char *xuanyuan_p1_exit_desc(void);
extern "C" unsigned xuanyuan_p1_block_n(void);
extern "C" unsigned xuanyuan_p1_sig_avg_us(void);
extern "C" unsigned xuanyuan_p1_sig_max_us(void);
extern "C" int xuanyuan_p1_sig_err(void);
extern "C" uint32_t native_adreno_ngp_stats[3];
extern "C" void xy_publish_static_init(void);
extern "C" char *PE_boot_args(void);
extern "C" unsigned xuanyuan_gpu_slow;
extern "C" unsigned xuanyuan_gpu_rpmh_polls;
extern "C" void xuanyuan_gpu_delay_us(unsigned microseconds);
extern "C" void xuanyuan_gpu_trace_step(unsigned step);

// Layouts from the pinned Adreno830 publish driver's diagnostic tables.
struct NativeAdrenoClientText { char name[20]; char text[64]; };
struct NativeAdrenoAskerRecord { char name[20]; uint32_t reads; };
extern NativeAdrenoClientText native_adreno_client_text[32];
extern NativeAdrenoAskerRecord native_adreno_metal_askers[64];
extern "C" char native_adreno_metal_rows[48][96];
extern NativeAdrenoClientRecord native_adreno_client_log[64];
extern "C" volatile uint32_t native_adreno_pool_stats[8];
extern "C" volatile uint32_t native_adreno_pool_status;
extern "C" volatile uint32_t native_adreno_pool_wc;
extern "C" volatile uint32_t native_adreno_pool_slabs;
extern "C" volatile uint64_t native_adreno_import_diag[10];
extern "C" volatile uint64_t native_adreno_import_live[35];
extern "C" volatile uint32_t native_adreno_method_stats[20][3];
extern "C" volatile uint32_t native_adreno_map_fail[6][2];
extern "C" volatile uint32_t native_adreno_vm_reserve_refused[2];

extern "C" const uint8_t xuanyuanGMUBytes[], xuanyuanSQEBytes[], xuanyuanAQEBytes[], xuanyuanZAPBytes[];
/* bh-445: a830gx=1 makes the GX-off IRQ path read and clear RBBM_INT_0_STATUS. */
extern "C" unsigned xuanyuan_irq_gxfix = 0;
extern "C" volatile uint64_t a830_irq_probe[8];
extern "C" volatile uint64_t xuanyuan_button_probe[8];

namespace {
constexpr Adreno830Window cmdDbWindow = XUANYUAN_GPU_WINDOW_CMD_DB;
constexpr Adreno830Window smemWindow = XUANYUAN_GPU_WINDOW_SMEM;
constexpr Adreno830Window fuseWindow = XUANYUAN_GPU_WINDOW_QFPROM;
static_assert(cmdDbWindow.bytes == Sm8750CmdDbBytes);
static_assert(smemWindow.bytes == Sm8750SmemBytes);
static_assert(fuseWindow.bytes == Sm8750QfpromBytes);
static_assert(XUANYUAN_GPU_QFPROM_SPEEDBIN_OFFSET == Sm8750SpeedBinOffset);
static_assert(XUANYUAN_GPU_SPEEDBIN_BITS == Sm8750SpeedBinBits);
static_assert(XUANYUAN_GPU_BIN_COUNT == Adreno830BinCount);

Sm8750CmdDb cmdDb;
Sm8750RpmhResources resources;
A830VoteTables votes;

class ReadWindow {
    IOMemoryDescriptor *descriptor = nullptr;
    IOMemoryMap *mapping = nullptr;
    uint64_t size = 0;
    bool writable = false;

public:
    ReadWindow() = default;
    explicit ReadWindow(Adreno830Window window, bool allowWrites = false) {
        open(window, allowWrites);
    }
    ReadWindow(const ReadWindow &) = delete;
    ReadWindow &operator=(const ReadWindow &) = delete;

    void open(Adreno830Window window, bool allowWrites) {
        if (descriptor)
            return;
        descriptor = IOMemoryDescriptor::withPhysicalAddress(
            window.phys, window.bytes, allowWrites ? kIODirectionInOut : kIODirectionIn);
        mapping = descriptor ? descriptor->map(kIOMapInhibitCache | (allowWrites ? 0 : kIOMapReadOnly)) : nullptr;
        size = window.bytes;
        writable = allowWrites;
    }

    ~ReadWindow() {
        if (mapping)
            mapping->release();
        if (descriptor)
            descriptor->release();
    }

    bool mapped() const { return mapping != nullptr; }
    volatile uint8_t *address() const {
        return mapped() ? reinterpret_cast<volatile uint8_t *>(mapping->getVirtualAddress()) : nullptr;
    }

    static int read(void *context, uint32_t offset, uint32_t *value) {
        const auto &window = *static_cast<ReadWindow *>(context);
        if (!window.mapped() || (offset & 3) || uint64_t(offset) + 4 > window.size)
            return -1;
        *value = *reinterpret_cast<const volatile uint32_t *>(window.mapping->getVirtualAddress() + offset);
        return 0;
    }


    int write(uint32_t offset, uint32_t value) {
        if (!writable || !mapped() || (offset & 3) || uint64_t(offset) + 4 > size)
            return -1;
        *reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress() + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
        return 0;
    }

    static void rpmhWrite(void *context, uint32_t offset, uint32_t value) {
        static_cast<ReadWindow *>(context)->write(offset, value);
    }

    static void rpmhDelay(void *, unsigned microseconds) { IODelay(microseconds); }

    static uint32_t cmdDbRead(void *context, uint32_t offset) {
        uint32_t value = 0;
        read(context, offset, &value);
        return value;
    }
};

// CP0 counts GX cycles. The CPU generic counter supplies the independent reference.
constexpr uint32_t gxClockStatus = A830_GMU_REG_BYTE(A8XX_GMUCX_GFX_PWR_CLK_STATUS);
constexpr uint32_t cp0Low = A830_GPU_REG_BYTE(A8XX_RBBM_PERFCTR_CP(0));
constexpr uint32_t cp0Selector = A830_GPU_REG_BYTE(A8XX_CP_PERFCTR_CP_SEL(0));
constexpr uint32_t cpCounterControl = A830_GPU_REG_BYTE(A8XX_RBBM_PERFCTR_CNTL);
constexpr uint32_t gxBusyStatus = A830_GPU_REG_BYTE(A8XX_RBBM_STATUS);
ReadWindow gxClockProbe, gxPowerProbe;
static unsigned gxClockEnabled;
static bool passClockTrace;
extern "C" bool xuanyuan_gop_handoff_observing(void);

uint64_t gxReferenceTicks()
{
    uint64_t ticks;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r" (ticks));
    return ticks;
}

bool gxRead(uint32_t reg, uint32_t &value)
{
    return ReadWindow::read(&gxClockProbe, reg, &value) == 0 && value != UINT32_MAX;
}

bool gxIsOn()
{
    uint32_t status;
    return ReadWindow::read(&gxPowerProbe, gxClockStatus, &status) == 0 &&
        !(status & A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF);
}

bool gxCyclePoint(uint64_t &reference, uint64_t &cycles, uint32_t &busy)
{
    uint32_t high, low, last, status;
    if (!gxIsOn() || !gxRead(gxBusyStatus, status)) return false;
    const uint64_t before = gxReferenceTicks();
    if (!gxRead(cp0Low + 4, high) || !gxRead(cp0Low, low) || !gxRead(cp0Low + 4, last) || high != last)
        return false;
    const uint64_t after = gxReferenceTicks();
    if (after - before > 192) return false;
    reference = before + (after - before) / 2;
    cycles = (uint64_t(high) << 32) | low;
    busy = (status & A8XX_RBBM_STATUS_GPU_BUSY_IGN_AHB) != 0;
    return true;
}

void enableGxClockProbe(Adreno830Window gpu, Adreno830Window gmu)
{
    unsigned requested = 0;
    if (!PE_parse_boot_argn("xgf", &requested, sizeof(requested)) || (requested < 1 || requested > 6)) return;
    unsigned trace = 0;
    passClockTrace = PE_parse_boot_argn("xpt", &trace, sizeof(trace)) && (trace == 1 || trace == 2 || trace == 3);
    gxClockProbe.open(gpu, true);
    gxPowerProbe.open(gmu, false);
    auto *power = adreno830_power_state();
    if (power && !power->accessBegin(true)) return;
    uint32_t control = 0, selector = 0;
    bool ready = gxIsOn() && gxRead(cpCounterControl, control) && gxRead(cp0Selector, selector);
    if (ready && !(control & 1))
        ready = gxClockProbe.write(cpCounterControl, control | 1u) == 0;
    if (ready && selector != A830_CP_PERFCTR_CP_SEL0_VALUE)
        ready = gxClockProbe.write(cp0Selector, A830_CP_PERFCTR_CP_SEL0_VALUE) == 0;
    ready = ready && gxRead(cpCounterControl, control) && (control & 1) &&
        gxRead(cp0Selector, selector) && selector == A830_CP_PERFCTR_CP_SEL0_VALUE;
    if (power) power->accessEnd(true);
    __atomic_store_n(&gxClockEnabled, ready, __ATOMIC_RELEASE);
    kprintf("XGPU CLOCK COUNTER ready=%u cp0=%u ctrl=%x\n", ready, selector, control);
}

bool checkFirmware() {
    const struct {
        const char *name;
        const uint8_t *data;
        uint64_t length;
        const uint8_t *sha;
    } firmware[] = {
        {"gmu", xuanyuanGMUBytes, xuanyuanGMULength, xuanyuanGMUSha},
        {"sqe", xuanyuanSQEBytes, xuanyuanSQELength, xuanyuanSQESha},
        {"aqe", xuanyuanAQEBytes, xuanyuanAQELength, xuanyuanAQESha},
        {"zap", xuanyuanZAPBytes, xuanyuanZAPLength, xuanyuanZAPSha},
    };
    for (const auto &image : firmware) {
        uint8_t digest[32];
        NativeAdrenoSha256::hash(image.data, image.length, digest);
        const bool match = memcmp(digest, image.sha, sizeof(digest)) == 0;
        kprintf("XGPU S0 fw=%s bytes=%llu match=%u\n", image.name, image.length, unsigned(match));
        if (!match)
            return false;
    }
    return true;
}

Adreno830Board voteInputs() {
    static constexpr Adreno830Level bin0[] = XUANYUAN_GPU_BIN0_LEVELS;
    static constexpr Adreno830Level bin1[] = XUANYUAN_GPU_BIN1_LEVELS;
    static constexpr Adreno830Level bin2[] = XUANYUAN_GPU_BIN2_LEVELS;
    static constexpr Adreno830Level bin3[] = XUANYUAN_GPU_BIN3_LEVELS;
    static constexpr Adreno830Level bin4[] = XUANYUAN_GPU_BIN4_LEVELS;
    static constexpr Adreno830Level bin5[] = XUANYUAN_GPU_BIN5_LEVELS;
    static constexpr const Adreno830Level *levels[] = {bin0, bin1, bin2, bin3, bin4, bin5};
    static constexpr uint8_t counts[] = {
        XUANYUAN_GPU_BIN0_COUNT, XUANYUAN_GPU_BIN1_COUNT, XUANYUAN_GPU_BIN2_COUNT,
        XUANYUAN_GPU_BIN3_COUNT, XUANYUAN_GPU_BIN4_COUNT, XUANYUAN_GPU_BIN5_COUNT,
    };
    constexpr uint32_t speed[] = XUANYUAN_GPU_BIN_SPEED;
    constexpr uint32_t initial[] = XUANYUAN_GPU_BIN_INITIAL;
    constexpr uint32_t skuCount[] = XUANYUAN_GPU_BIN_SKU_COUNT;
    constexpr uint32_t sku[][Adreno830BinSkus] = XUANYUAN_GPU_BIN_SKU;
    static constexpr uint32_t ddr[] = XUANYUAN_GPU_DDR_KBPS;
    constexpr uint32_t cnoc[] = XUANYUAN_GPU_CNOC_LEVELS;
    constexpr uint32_t gmuKhz[] = XUANYUAN_GPU_GMU_KHZ;
    constexpr uint32_t gmuVlvl[] = XUANYUAN_GPU_GMU_VLVL;
    static_assert(sizeof(ddr) / sizeof(ddr[0]) <= A830VotesMaxDdr);
    static_assert(XUANYUAN_GPU_CNOC_LEVELS_COUNT == 2 &&
                  XUANYUAN_GPU_GMU_KHZ_COUNT == 2 && XUANYUAN_GPU_GMU_VLVL_COUNT == 2);

    Adreno830Board board{};
    board.common_level_count = XUANYUAN_GPU_COMMON_LEVEL_COUNT;
    board.ddr_kbps = ddr;
    board.ddr_levels = XUANYUAN_GPU_DDR_KBPS_COUNT;
    for (unsigned i = 0; i < Adreno830BinCount; ++i) {
        board.levels[i] = levels[i];
        board.level_count[i] = counts[i];
        board.initial_level[i] = uint8_t(initial[i]);
        board.bin_speed[i] = speed[i];
        board.bin_sku_count[i] = skuCount[i];
        for (unsigned j = 0; j < Adreno830BinSkus; ++j)
            board.bin_sku[i][j] = sku[i][j];
    }
    for (unsigned i = 0; i < 2; ++i) {
        board.cnoc_levels[i] = cnoc[i];
        board.gmu_khz[i] = gmuKhz[i];
        board.gmu_vlvl[i] = gmuVlvl[i];
    }
    return board;
}

bool readCmdDb() {
    kprintf("XGPU S0 cmd-db begin\n");
    ReadWindow window(cmdDbWindow);
    if (!window.mapped()) {
        kprintf("XGPU S0 cmd-db map failed\n");
        return false;
    }
    const Sm8750RpmhIo io = {&window, ReadWindow::cmdDbRead, nullptr, nullptr};
    int status = Sm8750CmdDbCopy(&io, &cmdDb);
    if (status == Sm8750RpmhOk)
        status = Sm8750RpmhResourcesParse(&cmdDb, &resources);
    kprintf("XGPU S0 cmd-db status=%d bytes=%u failed=0x%x gfx=%u cx=%u mx=%u\n",
        status, cmdDb.bytes, resources.failed, resources.gfx.count, resources.cx.count, resources.mx.count);
    return status == Sm8750RpmhOk;
}

bool readSoc(Sm8750SocInfo &soc) {
    kprintf("XGPU S0 smem begin\n");
    ReadWindow window(smemWindow);
    if (!window.mapped()) {
        kprintf("XGPU S0 smem map failed\n");
        return false;
    }
    const Sm8750SocInfoIo io = {&window, ReadWindow::read};
    const auto status = Sm8750SocInfoRead(&io, &soc);
    kprintf("XGPU S0 smem status=%u id=%u format=0x%x feature=%u sku=0x%x reads=%u last=0x%x\n",
        unsigned(status), soc.id, soc.fmt, soc.feature_code, soc.soc_code, soc.reads, soc.last_offset);
    return status == Sm8750SocInfoOk && soc.id == XUANYUAN_GPU_SOC_ID;
}

uint32_t readSpeedBin() {
    kprintf("XGPU S0 qfprom begin\n");
    ReadWindow window(fuseWindow);
    uint32_t bin = A830VotesNoFuse;
    const Sm8750SocInfoIo io = {&window, ReadWindow::read};
    const auto status = Sm8750SpeedBinRead(&io, XUANYUAN_GPU_QFPROM_SPEEDBIN_OFFSET, 0,
                                         XUANYUAN_GPU_SPEEDBIN_BITS, &bin);
    kprintf("XGPU S0 qfprom status=%u speed-bin=%u\n", unsigned(status), bin);
    return status == Sm8750SocInfoOk ? bin : A830VotesNoFuse;
}

bool buildVotes(uint32_t bin, const Sm8750SocInfo &soc) {
    const auto board = voteInputs();
    Sm8750GpuBin bins[Adreno830BinCount]{};
    const auto count = A830Votes::boardBins(board, bins);
    Sm8750GpuLevelTable levels{};
    const auto status = Sm8750GpuLevelsSelect(bins, count, bin, soc.soc_code, 0, &levels);
    if (status != Sm8750SocInfoOk || levels.count != board.common_level_count) {
        kprintf("XGPU S0 levels status=%u count=%u expected=%u\n",
            unsigned(status), levels.count, board.common_level_count);
        return false;
    }
    const auto result = A830Votes::build(resources, board, levels, A830VotesFullTable, &votes);
    kprintf("XGPU S0 votes status=0x%x step=%u resource=%u value=%u bin=%d levels=%u min-khz=%u max-khz=%u\n",
        result, votes.error_step, votes.error_resource, votes.error_value, int(levels.bin),
        levels.count, levels.levels[0].khz, levels.levels[levels.count - 1].khz);
    return result == kIOReturnSuccess;
}
struct ClockIo {
    ReadWindow gcc{XUANYUAN_GPU_WINDOW_GCC, true};
    ReadWindow gpucc{XUANYUAN_GPU_WINDOW_GPUCC, true};

    ReadWindow &window(unsigned block) { return block == Sm8750GpuGcc ? gcc : gpucc; }

    static int read(void *context, unsigned block, uint32_t offset, uint32_t *value) {
        if (block >= Sm8750GpuBlocks)
            return -1;
        if (xuanyuan_gpu_slow) {
            kprintf("XGPU C r b=%u o=0x%x\n", block, offset);
            xuanyuan_gpu_delay_us(2500000u);
        }
        return ReadWindow::read(&static_cast<ClockIo *>(context)->window(block), offset, value);
    }

    static int write(void *context, unsigned block, uint32_t offset, uint32_t value) {
        if (block >= Sm8750GpuBlocks)
            return -1;
        if (xuanyuan_gpu_slow) {
            kprintf("XGPU C w b=%u o=0x%x v=0x%x\n", block, offset, value);
            xuanyuan_gpu_delay_us(2500000u);
        }
        return static_cast<ClockIo *>(context)->window(block).write(offset, value);
    }

    static int delay(void *, unsigned microseconds) {
        IODelay(microseconds);
        return 0;
    }
};


uint64_t scmTimeUs(void *) {
    uint64_t nanos = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &nanos);
    return nanos / 1000;
}

void scmSleepUs(void *, uint32_t microseconds) {
    IOSleep((microseconds + 999) / 1000);
}



ReadWindow retainedSmmuWindow;
NativeAdrenoGmuMemory gmuMemory;
NativeAdrenoGmuContext gmuContext;


NativeAdrenoGpuContext gpuContext;

bool stageGpuFirmware(const A830GmuBlocks &blocks) {
    kprintf("XGPU S4 BEGIN mode=memory\n");
    A830GmuIo noMmio{};
    A830GmuLoadCheck check{};
    const auto gmu = A830GmuFirmware::load(blocks, noMmio, gmuMemory, A830GmuLoadDdr, &check);
    kprintf("XGPU S4 gmu status=0x%x verified=%u mismatch=%u addr=0x%x\n",
        gmu, check.ddr_bytes, unsigned(check.mismatch), check.addr);
    if (gmu != kIOReturnSuccess || !check.ddr_bytes)
        return false;
    gmuMemory.clear((1u << NativeAdrenoGmuRegionLog) | (1u << NativeAdrenoGmuRegionHfi));

    NativeAdrenoGpuBuffer buffers[GpuBufferCount]{};
    if (gpuContext.buffers(buffers) != kIOReturnSuccess)
        return false;
    const struct {
        const char *name;
        const uint8_t *image;
        size_t length;
        unsigned buffer;
    } firmware[] = {
        {"sqe", xuanyuanSQEBytes, xuanyuanSQELength, GpuBufferSqe},
        {"aqe", xuanyuanAQEBytes, xuanyuanAQELength, GpuBufferAqe},
    };
    for (const auto &entry : firmware) {
        const auto &buffer = buffers[entry.buffer];
        void *target = const_cast<void *>(buffer.cpu);
        size_t staged = 0;
        const auto status = A830Cp::stageMicrocode(entry.image, entry.length, target, buffer.bytes, &staged);
        __asm__ volatile("dsb sy" ::: "memory");
        const bool verified = status == kIOReturnSuccess && staged + 4 == entry.length &&
                              !memcmp(target, entry.image + 4, staged);
        kprintf("XGPU S4 ucode=%s status=0x%x iova=0x%llx bytes=%lu verified=%u\n",
            entry.name, status, buffer.iova, staged, unsigned(verified));
        if (!verified)
            return false;
    }
    return true;
}

bool buildGpuContext(A830Smmu &smmu, const A830SmmuConfig &config, const A830SmmuSurvey &survey) {
    const unsigned cb = config.cb_gpu;
    kprintf("XGPU S3 gpu reset cb=%u sid=%u slot=%u lpac=%u/%u\n",
        cb, config.sid_gpu, survey.slot_gpu, config.sid_lpac, survey.slot_lpac);
    auto status = smmu.resetBank(cb);
    NativeAdrenoGmuContextReport report{};
    if (status == kIOReturnSuccess) {
        // The bounded test needs six kernel buffers and a two-GiB address aperture.
        const NativeAdrenoGpuContextConfig ctx{smmu.programmer(), cb, cb + 1,
            survey.slot_gpu, survey.slot_lpac, config.sid_gpu, config.sid_lpac,
            survey.output_bits, 2, 0, false};
        status = gpuContext.bringUp(ctx, [](uint32_t step) { kprintf("XGPU S3 gpu step=%u\n", step); }, &report);
    }
    if (status == kIOReturnSuccess)
        status = smmu.verifyRoutes(cb);
    uint32_t fsr[2]{};
    uint64_t far[2]{};
    if (status == kIOReturnSuccess)
        smmu.snapshot(fsr, far);
    kprintf("XGPU S3 gpu context status=0x%x step=%u pages=%u spans=%u streams=%u actlr=0x%x/0x%x fsr=0x%x far=0x%llx\n",
        status, report.step, report.table_pages, report.spans, report.streams,
        report.program.actlr, report.program.actlr_read, fsr[0], far[0]);
    if (status != kIOReturnSuccess) {
        const auto failure = smmu.failure();
        const auto quarantine = smmu.releaseAll();
        kprintf("XGPU S3 END passed=0 mode=full status=0x%x step=%u reason=%u reg=0x%llx value=0x%llx expect=0x%llx quarantine=0x%x\n",
            status, failure.step, failure.reason, failure.reg, failure.value, failure.expect, quarantine);
        return false;
    }
    return true;
}

void buildGmuContext(A830Smmu &smmu, const A830SmmuConfig &config,
                     const A830SmmuSurvey &survey, bool full) {
    A830GmuBlocks blocks{};
    NativeAdrenoGmuPlan plan{};
    auto status = A830GmuFirmware::parse(xuanyuanGMUBytes, xuanyuanGMULength, &blocks);
    if (status == kIOReturnSuccess)
        status = A830GmuFirmware::plan(blocks, 0, &plan);
    kprintf("XGPU S3 gmu plan status=0x%x blocks=%u requests=%u regions=%u cache=0x%x\n",
        status, blocks.count, blocks.requests, plan.count, plan.cache_bytes);
    if (status != kIOReturnSuccess) {
        kprintf("XGPU S3 END passed=0 mode=gmu reason=firmware-plan\n");
        return;
    }

    status = gmuMemory.allocate(plan, survey.output_bits);
    kprintf("XGPU S3 gmu allocate status=0x%x scattered=%u\n", status, gmuMemory.scatteredRegions());
    if (status != kIOReturnSuccess) {
        kprintf("XGPU S3 END passed=0 mode=gmu reason=memory\n");
        return;
    }

    const unsigned cb = config.cb_gmu;
    kprintf("XGPU S3 gmu reset cb=%u sid=%u slot=%u\n", cb, config.sid_gmu, survey.slot_gmu);
    status = smmu.resetBank(cb);
    if (status != kIOReturnSuccess) {
        const auto failure = smmu.failure();
        kprintf("XGPU S3 END passed=0 mode=gmu reason=reset status=0x%x step=%u reg=0x%llx value=0x%llx\n",
            status, failure.step, failure.reg, failure.value);
        return;
    }

    NativeAdrenoGmuContextReport report{};
    const NativeAdrenoGmuContextConfig ctx{
        smmu.programmer(), cb, cb + 1, survey.slot_gmu, config.sid_gmu, survey.output_bits,
        [](void *cookie, NativeAdrenoVm *vm) { return static_cast<NativeAdrenoGmuMemory *>(cookie)->mapInto(vm); },
        &gmuMemory,
    };
    status = gmuContext.bringUp(ctx, [](uint32_t step) { kprintf("XGPU S3 gmu step=%u\n", step); }, &report);
    kprintf("XGPU S3 gmu context status=0x%x step=%u pages=%u spans=%u streams=%u\n",
        status, report.step, report.table_pages, report.spans, report.streams);
    if (status == kIOReturnSuccess)
        status = smmu.verifyRoutes(cb);
    uint32_t fsr[2]{};
    uint64_t far[2]{};
    if (status == kIOReturnSuccess)
        smmu.snapshot(fsr, far);
    if (status != kIOReturnSuccess) {
        const auto failure = smmu.failure();
        const auto quarantine = smmu.releaseAll();
        kprintf("XGPU S3 END passed=0 mode=gmu status=0x%x reason=%u step=%u reg=0x%llx value=0x%llx expect=0x%llx quarantine=0x%x\n",
            status, failure.reason, failure.step, failure.reg, failure.value, failure.expect, quarantine);
        return;
    }
    const auto &layout = gmuMemory.layout();
    kprintf("XGPU S3 gmu mapped cb=%u sid=%u slot=%u cache=0x%x hfi=0x%llx fsr=0x%x far=0x%llx\n",
        cb, config.sid_gmu, survey.slot_gmu, layout.cache_bytes, layout.hfi_iova, fsr[1], far[1]);
    if (!full) {
        kprintf("XGPU S3 END passed=1 mode=gmu\n");
        return;
    }
    if (!buildGpuContext(smmu, config, survey))
        return;
    kprintf("XGPU S3 END passed=1 mode=full\n");
    const bool firmware = stageGpuFirmware(blocks);
    kprintf("XGPU S4 END passed=%u mode=memory\n", unsigned(firmware));
}

void runSmmuSurvey() {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("xuanyuan-gpu-s3", &mode, sizeof(mode)) || (mode < 1 || mode > 3))
        return;

    constexpr Adreno830Window aperture = XUANYUAN_GPU_WINDOW_SMMU;
    kprintf("XGPU S3 BEGIN mode=%s base=0x%llx bytes=0x%llx\n",
        mode == 1 ? "survey" : mode == 2 ? "gmu" : "full", aperture.phys, aperture.bytes);
    ReadWindow temporary;
    ReadWindow &window = mode != 1 ? retainedSmmuWindow : temporary;
    window.open(aperture, mode != 1);
    static A830SmmuMmio mmio{};
    mmio = {window.address(), size_t(aperture.bytes)};
    static ArmSmmu4KIo io{};
    if (A830SmmuBindMmio(&mmio, &io) != kIOReturnSuccess) {
        kprintf("XGPU S3 END passed=0 reason=map\n");
        return;
    }

    // A read-only mapping and rejecting callbacks enforce the survey's access policy.
    if (mode == 1) {
        io.write32 = [](void *, size_t, uint32_t) { return 1; };
        io.write64 = [](void *, size_t, uint64_t) { return 1; };
    }
    A830SmmuConfig config{};
    config.io = &io;
    config.phys = aperture.phys;
    config.platform.now_us = scmTimeUs;
    config.platform.delay_us = [](void *, uint32_t us) { IODelay(us); };
    config.actlr = XUANYUAN_GPU_SMMU_ACTLR_DT;
    config.cb_gpu = 0;
    config.cb_gmu = 2;
    config.slot_gpu = 0;
    config.slot_lpac = 3;
    config.slot_gmu = 1;
    config.sid_gpu = XUANYUAN_GPU_SID_GPU;
    config.sid_lpac = XUANYUAN_GPU_SID_LPAC;
    config.sid_gmu = XUANYUAN_GPU_SID_GMU;
    static A830Smmu smmu;
    A830SmmuSurvey survey{};
    auto status = smmu.init(config);
    if (status == kIOReturnSuccess)
        status = smmu.survey(&survey);
    if (status != kIOReturnSuccess) {
        const auto failure = smmu.failure();
        kprintf("XGPU S3 END passed=0 status=0x%x step=%u reason=%u reg=0x%llx value=0x%llx expect=0x%llx\n",
            status, failure.step, failure.reason, failure.reg, failure.value, failure.expect);
        return;
    }

    kprintf("XGPU S3 ids idr=0x%x/0x%x/0x%x groups=%u banks=%u pages=%u oas=%u\n",
        survey.idr0, survey.idr1, survey.idr2, survey.smrs, survey.banks, survey.global_pages, survey.output_bits);
    kprintf("XGPU S3 global scr0=0x%x sacr=0x%x sgfsr=0x%x warnings=0x%x slots=%u/%u/%u dt-actlr=0x%x\n",
        survey.scr0, survey.sacr, survey.sgfsr, survey.warnings,
        survey.slot_gpu, survey.slot_lpac, survey.slot_gmu, config.actlr);
    for (unsigned slot = 0; slot < survey.smrs && slot < A830SmmuMaxSmrs; ++slot)
        kprintf("XGPU S3 route slot=%u smr=0x%x s2cr=0x%x\n", slot, survey.smr[slot], survey.s2cr[slot]);
    for (unsigned cb = 0; cb < A830SmmuSurveyBanks && cb < survey.banks; ++cb)
        kprintf("XGPU S3 bank cb=%u sctlr=0x%x actlr=0x%x tcr=0x%x fsr=0x%x ttbr0=0x%llx\n",
            cb, survey.cb_sctlr[cb], survey.cb_actlr[cb], survey.cb_tcr[cb], survey.cb_fsr[cb], survey.cb_ttbr0[cb]);

    ReadWindow gmu(XUANYUAN_GPU_WINDOW_GMU);
    uint32_t reset = 0;
    const int rc = ReadWindow::read(&gmu, A830_GMU_REG_BYTE(A8XX_GMUCX_CM3_SYSRESET), &reset);
    kprintf("XGPU S3 cm3 read=%d reset=0x%x\n", rc, reset);
    if (mode == 1) {
        kprintf("XGPU S3 END passed=1 mode=survey\n");
        return;
    }
    if (rc || reset != A830_GMU_CM3_SYSRESET_ASSERT) {
        kprintf("XGPU S3 END passed=0 mode=gmu reason=cm3-not-reset\n");
        return;
    }
    buildGmuContext(smmu, config, survey, mode == 3);
}

void runSecureCx(Sm8750RpmhHost &host) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("xuanyuan-gpu-s2", &mode, sizeof(mode)) || mode != 1)
        return;

    // Match the upstream polling fallback. Only this one worker issues the GPU SCM calls.
    const Sm8750ScmOps ops = {nullptr, Sm8750ScmSmcInstruction, scmTimeUs, scmSleepUs,
                              nullptr, nullptr, nullptr, nullptr};
    static Sm8750Scm scm;
    Sm8750ScmInit(&scm, &ops);
    xuanyuan_gpu_trace_step(40);
    kprintf("XGPU S2 BEGIN waitq=poll\n");
    uint32_t queues = 0, intid = 0, mask = 0;
    Sm8750SmcResult info{};
    xuanyuan_gpu_trace_step(41);
    const auto waitq = Sm8750ScmWaitqInfo(&scm, &queues, &intid, &info);
    xuanyuan_gpu_trace_step(42);
    const auto probe = Sm8750ScmProbeGpu(&scm, &mask);
    xuanyuan_gpu_trace_step(43);
    kprintf("XGPU S2 waitq status=%u x0=%lld queues=%u intid=%u expected=%u probe=%u mask=0x%x\n",
        unsigned(waitq), info.x0, queues, intid, XUANYUAN_GPU_IRQ_SCM_WAITQ, unsigned(probe), mask);

    Sm8750SmcResult init{};
    kprintf("XGPU S2 init-regs begin\n");
    xuanyuan_gpu_trace_step(44);
    const auto status = Sm8750ScmGpuInitRegs(&scm, A830_SCM_GPU_INIT_REQ, &init);
    xuanyuan_gpu_trace_step(45);
    kprintf("XGPU S2 init-regs status=%u x0=%lld x1=0x%llx calls=%u polls=%u us=%u\n",
        unsigned(status), init.x0, init.x1, init.calls, scm.polls, init.elapsed_us);
    if (status != Sm8750ScmOk) {
        kprintf("XGPU S2 END passed=0 reason=scm\n");
        return;
    }

    xuanyuan_gpu_trace_step(47);
    const int cnoc = Sm8750RpmhHostCn0(&host);
    xuanyuan_gpu_trace_step(48);
    kprintf("XGPU S2 cnoc status=%d tcs=%u step=%u ack=0x%x\n",
        cnoc, host.last.tcs, host.last.step, host.last.command[0]);
    if (cnoc != Sm8750RpmhOk) {
        kprintf("XGPU S2 END passed=0 reason=cnoc\n");
        return;
    }

    static constexpr uint32_t ddr[] = XUANYUAN_GPU_DDR_KBPS;
    static_assert(Sm8750RpmhDdrDefaultLevel < sizeof(ddr) / sizeof(ddr[0]));
    const auto kbps = ddr[Sm8750RpmhDdrDefaultLevel];
    xuanyuan_gpu_trace_step(49);
    const int memory = Sm8750RpmhHostDdr(&host, kbps);
    xuanyuan_gpu_trace_step(50);
    kprintf("XGPU S2 ddr status=%d kbps=%u tcs=%u step=%u ack=0x%x/0x%x/0x%x\n",
        memory, kbps, host.last.tcs, host.last.step,
        host.last.command[0], host.last.command[1], host.last.command[2]);
    xuanyuan_gpu_trace_step(46);
    if (memory != Sm8750RpmhOk) {
        kprintf("XGPU S2 END passed=0 reason=ddr\n");
        return;
    }
    kprintf("XGPU S2 END passed=1\n");
    runSmmuSurvey();
}

bool runPower() {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("xuanyuan-gpu-s1", &mode, sizeof(mode)) || mode != 1)
        return false;
    unsigned s1probe = 0;
    PE_parse_boot_argn("xuanyuan-gpu-s1probe", &s1probe, sizeof(s1probe));
    if (s1probe == 1)
        return false;

    // The current touch prepare path uses the same ACTIVE TCSes without a shared lock.
    unsigned touch = 0;
    if (PE_parse_boot_argn("xuanyuan-touch-inspect", &touch, sizeof(touch)) && touch) {
        kprintf("XGPU S1 END passed=0 reason=touch-rpmh-owner\n");
        return false;
    }

    xuanyuan_gpu_s0_marker(9); // XGPU MARK 9 runPower entry
    kprintf("XGPU S1 BEGIN\n");
    ReadWindow drv2(XUANYUAN_GPU_WINDOW_RSC_DRV2, true);
    ClockIo clocks;
    if (!drv2.mapped() || !clocks.gcc.mapped() || !clocks.gpucc.mapped()) {
        kprintf("XGPU S1 END passed=0 reason=map\n");
        return false;
    }
    if (s1probe == 2)
        return false;
    if (s1probe == 9 || s1probe == 10 || s1probe == 11) {
        uint32_t probeValue = 0;
        const uint32_t probeOffset = s1probe == 11 ? 0xd00u : 0x0cu;
        const int probeRead = ReadWindow::read(&drv2, probeOffset, &probeValue);
        if (s1probe == 10)
            drv2.write(0x0cu, probeValue);
        kprintf("XGPU S1 mmio-probe offset=0x%x read=%d value=0x%x\n", probeOffset, probeRead, probeValue);
        return false;
    }

    kprintf("XGPU S1 arcs mx present=%u addr=0x%x count=%u cx present=%u addr=0x%x count=%u\n",
        unsigned(resources.mx.present), resources.mx.addr, unsigned(resources.mx.count),
        unsigned(resources.cx.present), resources.cx.addr, unsigned(resources.cx.count));
    const Sm8750RpmhIo rpmh = {&drv2, ReadWindow::cmdDbRead, ReadWindow::rpmhWrite, ReadWindow::rpmhDelay};
    Sm8750RpmhHost host{};
    Sm8750RpmhHostInit(&host, &rpmh, &resources);
    {
        unsigned waitSeconds = 0;
        if (PE_parse_boot_argn("xuanyuan-gpu-wait", &waitSeconds, sizeof(waitSeconds)) && waitSeconds > 0)
            for (unsigned i = 0; i < waitSeconds; ++i)
                xuanyuan_gpu_delay_us(1000000u);
    }
    if (s1probe == 30)
        return false;
    kprintf("XGPU S1 rails begin policy=low-svs\n");
    if (s1probe == 31)
        return false;
    xuanyuan_gpu_s0_marker(10); // XGPU MARK 10 rails begin
    const int rails = Sm8750RpmhHostRails(&host, 0);
    xuanyuan_gpu_s0_marker(11); // XGPU MARK 11 rails done
    if (s1probe == 32)
        return false;
    const auto &last = host.last;
    kprintf("XGPU S1 railcmd tcs=%u step=%u cmd=0x%x/0x%x/0x%x irq=%u lockwaits=%u\n",
        last.tcs, last.step, last.command[0], last.command[1], last.command[2], last.irq_enable,
        last.lock_waits);
    kprintf("XGPU S1 rails status=%d step=%u tcs=%u hw=0x%x config=0x%x busy=0x%x ack=0x%x/0x%x\n",
        rails, last.step, last.tcs, last.hardware, last.config, last.busy, last.command[0], last.command[1]);
    if (s1probe == 33)
        return false;
    if (rails != Sm8750RpmhOk) {
        kprintf("XGPU S1 END passed=0 reason=rails\n");
        return false;
    }
    if (s1probe == 3)
        return false;

    const Sm8750GpuPowerIo io = {&clocks, ClockIo::read, ClockIo::write, ClockIo::delay};
    Sm8750GpuPowerTrace trace{};
    xuanyuan_gpu_trace_step(20);
    kprintf("XGPU S1 gpucc begin\n");
    xuanyuan_gpu_s0_marker(12); // XGPU MARK 12 gpucc power begin
    xuanyuan_gpu_trace_step(21);
    const auto status = Sm8750GpuPowerOn(&io, &trace);
    xuanyuan_gpu_trace_step(22);
    xuanyuan_gpu_s0_marker(13); // XGPU MARK 13 gpucc power done
    kprintf("XGPU S1 gpucc status=%u step=%u block=%u offset=0x%x value=0x%x reads=%u writes=%u\n",
        unsigned(status), trace.step, trace.block, trace.offset, trace.value, trace.reads, trace.writes);
    if (status != Sm8750GpuPowerOk) {
        kprintf("XGPU S1 END passed=0 reason=gpucc\n");
        return false;
    }
    if (s1probe == 4)
        return false;

    uint32_t pll = 0, cx = 0;
    xuanyuan_gpu_trace_step(23);
    const bool sampled = !ReadWindow::read(&clocks.gpucc, SM8750_GPUCC_PLL0_MODE, &pll) &&
                         !ReadWindow::read(&clocks.gpucc, SM8750_GPUCC_CX_CFG_GDSCR, &cx);
    xuanyuan_gpu_trace_step(24);
    kprintf("XGPU S1 snapshot valid=%u pll0=0x%x cx=0x%x\n", unsigned(sampled), pll, cx);
    xuanyuan_gpu_trace_step(26);
    xuanyuan_gpu_trace_step(27);
    xuanyuan_gpu_trace_step(25);
    runSecureCx(host);
    xuanyuan_gpu_trace_step(28);
    if (s1probe == 5)
        return false;
    kprintf("XGPU S1 END passed=1\n");
    runSecureCx(host);
    return true;
}



Adreno830Board fullBoard;

Adreno830Firmware firmwareImage(const uint8_t *bytes, uint64_t length, const uint8_t (&sha)[32]) {
    Adreno830Firmware image{bytes, length, {}};
    memcpy(image.sha256, sha, sizeof(image.sha256));
    return image;
}

void runNativeAdreno(A830Stage stop) {
    {
        unsigned ob = 0;
        if (!PE_parse_boot_argn("xuanyuan-gpu-output-bits", &ob, sizeof(ob)))
            PE_parse_boot_argn("xgo", &ob, sizeof(ob));
        xuanyuan_gpu_output_bits = ob;
    }
    unsigned touch = 0;
    if (PE_parse_boot_argn("xuanyuan-touch-inspect", &touch, sizeof(touch)) && touch) {
        kprintf("XGPU S5 END passed=0 reason=touch-rpmh-owner\n");
        return;
    }
    unsigned runDcvs = 0;
    if (!PE_parse_boot_argn("a830dv", &runDcvs, sizeof(runDcvs)))
        PE_parse_boot_argn("a830dcv", &runDcvs, sizeof(runDcvs));
    const bool dcvs = stop == A830SMetal && (runDcvs == 1 || runDcvs == 2);
    const bool highClock = dcvs && runDcvs == 2;
    auto &b = fullBoard;
    b = voteInputs();
    b.magic = Adreno830BoardMagic;
    b.version = Adreno830BoardVersion;
    b.gpu = XUANYUAN_GPU_WINDOW_GPU;
    b.rscc = XUANYUAN_GPU_WINDOW_RSCC;
    b.cx_dbgc = XUANYUAN_GPU_WINDOW_CX_DBGC;
    b.cx_misc = XUANYUAN_GPU_WINDOW_CX_MISC;
    b.gmu = XUANYUAN_GPU_WINDOW_GMU;
    b.gmu_ao = XUANYUAN_GPU_WINDOW_GMU_AO;
    b.gpucc = XUANYUAN_GPU_WINDOW_GPUCC;
    b.gcc = XUANYUAN_GPU_WINDOW_GCC;
    b.smmu = XUANYUAN_GPU_WINDOW_SMMU;
    b.cmd_db = XUANYUAN_GPU_WINDOW_CMD_DB;
    b.smem = XUANYUAN_GPU_WINDOW_SMEM;
    b.zap = XUANYUAN_GPU_WINDOW_ZAP;
    b.qfprom = XUANYUAN_GPU_WINDOW_QFPROM;
    b.rsc_drv2 = XUANYUAN_GPU_WINDOW_RSC_DRV2;
    b.chip_id = XUANYUAN_GPU_CHIP_ID;
    b.soc_id = XUANYUAN_GPU_SOC_ID;
    b.irq_gpu = XUANYUAN_GPU_IRQ_GPU;
    b.irq_cx_host = XUANYUAN_GPU_IRQ_CX_HOST;
    b.irq_hfi = XUANYUAN_GPU_IRQ_HFI;
    b.irq_gmu = XUANYUAN_GPU_IRQ_GMU;
    b.irq_smmu_global = XUANYUAN_GPU_IRQ_SMMU_GLOBAL;
    constexpr uint32_t banks[] = XUANYUAN_GPU_IRQ_SMMU_CB;
    static_assert(sizeof(banks) == sizeof(b.irq_smmu_cb));
    memcpy(b.irq_smmu_cb, banks, sizeof(banks));
    b.irq_scm_waitq = XUANYUAN_GPU_IRQ_SCM_WAITQ;
    b.sid_gpu = XUANYUAN_GPU_SID_GPU;
    b.sid_lpac = XUANYUAN_GPU_SID_LPAC;
    b.sid_gmu = XUANYUAN_GPU_SID_GMU;
    b.slot_gpu = 0;
    b.slot_lpac = 3;
    b.slot_gmu = 1;
    b.cb_gpu = 0;
    b.cb_gmu = 2;
    b.smmu_actlr = XUANYUAN_GPU_SMMU_ACTLR_DT;
    b.pool_mib = 64;
    unsigned poolMiB = 0;
    // A range, not a whitelist: the display's surface churn needs more headroom than 768 MiB once fast app switching has
    // every app's layers resident, and a rejected value silently falls back to 64 MiB.
    if (stop == A830SMetal &&
        (PE_parse_boot_argn("xuanyuan-gpu-pool", &poolMiB, sizeof(poolMiB)) ||
         PE_parse_boot_argn("xpool", &poolMiB, sizeof(poolMiB))) &&
        poolMiB >= 64 && poolMiB <= 2048)
        b.pool_mib = poolMiB;
    b.qfprom_speedbin_offset = XUANYUAN_GPU_QFPROM_SPEEDBIN_OFFSET;
    b.speedbin_bits = XUANYUAN_GPU_SPEEDBIN_BITS;
    b.ubwc_mode = XUANYUAN_GPU_UBWC_MODE;
    b.min_access_length = XUANYUAN_GPU_MIN_ACCESS_LENGTH;
    b.highest_bank_bit = 16;
    b.gmu_fw = firmwareImage(xuanyuanGMUBytes, xuanyuanGMULength, xuanyuanGMUSha);
    b.sqe_fw = firmwareImage(xuanyuanSQEBytes, xuanyuanSQELength, xuanyuanSQESha);
    b.aqe_fw = firmwareImage(xuanyuanAQEBytes, xuanyuanAQELength, xuanyuanAQESha);
    b.zap_fw = firmwareImage(xuanyuanZAPBytes, xuanyuanZAPLength, xuanyuanZAPSha);
    Adreno830KnobDefaults(&b.knobs);
    b.knobs.actlr = b.smmu_actlr;
    b.knobs.stop = dcvs ? Adreno830StopNever : uint32_t(stop);
    b.knobs.rails = 0;
    // Use the upstream wide client table for S9. Its SMMU setup can
    // fall back to the 4 GiB table if 34-bit VA or table memory is unavailable.
    b.knobs.va = stop == A830SMetal ? 16 : 2;
    {
        unsigned va = 0;
        if (!PE_parse_boot_argn("xuanyuan-gpu-va", &va, sizeof(va)))
            PE_parse_boot_argn("xgv", &va, sizeof(va));
        if (va == 2 || va == 4 || va == 8 || va == 16)
            b.knobs.va = va;
    }
    b.knobs.trace = 0;
    b.knobs.dcvs = dcvs && !highClock;
    if (dcvs) b.tsens_tm = XUANYUAN_GPU_WINDOW_TSENS_TM;
    if (dcvs) {
        // Unlock stock Xiaomi 15 Ultra Adreno 830 Bin 2 OPP table (160..1100 MHz) with AOSS QMP ACD + HFI ACD.
        b.aoss_msgram = {0x0c300000ull, 0x400u};
        b.ipcc = {0x00406000ull, 0x1000u};
        b.knobs.speedbin = 1;
        b.knobs.qmp = 1;
        b.knobs.acd = 1;
        if (highClock) b.knobs.perf = 14;
        b.knobs.maxlevel = 14;
        b.knobs.dcvs_min_mhz = 160;
        b.knobs.dcvs_max_mhz = 1100;
        // [24B119-THERMAL-V1]
        b.knobs.ttarget = 82;
        b.knobs.ddr_boot = 11u;
        b.knobs.ddr_floor = 2u;
        b.knobs.slumber = 2u;
        unsigned slumberMode = 2u;
        if (PE_parse_boot_argn("xy-gpu-slumber", &slumberMode, sizeof(slumberMode)) && slumberMode <= 2u)
            b.knobs.slumber = slumberMode;
        b.llcc[0] = {0x24800000ull, 0x200000u};
        b.llcc[1] = {0x25800000ull, 0x200000u};
        b.llcc[2] = {0x24c00000ull, 0x200000u};
        b.llcc[3] = {0x25c00000ull, 0x200000u};
        b.llcc[4] = {0x26800000ull, 0x200000u};
        b.llcc[5] = {0x26c00000ull, 0x200000u};
        unsigned llccEn = 1;
        PE_parse_boot_argn("xy-gpu-llcc", &llccEn, sizeof(llccEn));
        b.knobs.llcc = llccEn ? 1u : 0u;
        unsigned ifpcEn = 1;
        PE_parse_boot_argn("xy-gpu-ifpc", &ifpcEn, sizeof(ifpcEn));
        b.knobs.ifpc = ifpcEn ? 1u : 0u;
        b.flags |= (1u << Adreno830KnobDcvsMin) | (1u << Adreno830KnobDcvsMax);
    }
    b.knobs.status = 0;
    unsigned fenceIrq = 0;
    if (dcvs || (stop == A830SMetal && PE_parse_boot_argn("a830irq", &fenceIrq, sizeof(fenceIrq)) && fenceIrq == 1))
        b.knobs.irq = 1; // The upstream S8 self-test falls back to polling if delivery fails.

    if (dcvs)
        kprintf("XGPU DCVS REQUEST gpu-tsens=%llx bytes=%llx governor=%u perf-level=%u max-mhz=%u llcc=%u ifpc=%u ttarget=%u slumber=%u ddr_floor=%u\n",
            b.tsens_tm.phys, b.tsens_tm.bytes, b.knobs.dcvs, b.knobs.perf, b.knobs.dcvs_max_mhz,
            unsigned(b.knobs.llcc), unsigned(b.knobs.ifpc), unsigned(b.knobs.ttarget),
            unsigned(b.knobs.slumber), unsigned(b.knobs.ddr_floor));
    kprintf("XGPU S5 BEGIN native stop=%u aperture-gib=%u pool-mib=%u\n", b.knobs.stop, b.knobs.va, b.pool_mib);
    const auto result = adreno830_start(&b);
    const auto &s = adreno830_status;
    kprintf("XGPU S5 RET 0x%x\n", result);
    kprintf("XGPU S5 stage=%u state=%u step=0x%x\n", s.stage, s.state, s.step);
    kprintf("XGPU S5 reason=%u attempts=%u\n", s.reason, s.attempts);
    kprintf("XGPU S5 reg=0x%llx\n", s.reg);
    kprintf("XGPU S5 value=0x%llx\n", s.value);
    kprintf("XGPU S5 expect=0x%llx\n", s.expect);
    kprintf("XGPU S5 aux0=%llx aux1=%llx aux2=%llx\n", s.aux[0], s.aux[1], s.aux[2]);
    kprintf("XGPU S5 aux3=%llx aux4=%llx aux5=%llx\n", s.aux[3], s.aux[4], s.aux[5]);
    kprintf("XGPU S5 faults smmu=%u gmu=%u hfi=%u\n", s.smmu_faults, s.gmu_faults, s.hfi_errors);
    for (unsigned stage = 0; stage <= s.stage && stage < A830StageCount; ++stage)
        kprintf("XGPU S5 timing stage=%u us=%u\n", stage, s.stage_us[stage]);
    const bool passed = result == kIOReturnSuccess && (dcvs ?
        s.stage == A830SRunning && s.state == A830Done : s.stage == stop && s.state == A830Stopped);
    kprintf("XGPU NATIVE fence submits=%llu retired=%llu waits=%llu timeouts=%llu\n",
        s.submits, s.retired, s.waits, s.wait_timeouts);
    if (passed && stop == A830SMetal) {
        unsigned gstop = 0;
        PE_parse_boot_argn("xgstop", &gstop, sizeof(gstop));
        if (gstop) {
            xuanyuan_gpu_stop_rc = (gstop >= 2) ? adreno830_stop_gpu_full() : adreno830_stop_gpu();
            xuanyuan_gpu_stop_ran = gstop;
            kprintf("XGPU STOP gpu mode=%u rc=0x%x\n", gstop, xuanyuan_gpu_stop_rc);
        }
        enableGxClockProbe(b.gpu, b.gmu);
        const auto &test = a830_selftest_last;
        kprintf("XGPU S8X attach=%x readback=%x router=%llx count=%llu firm=%llu scratch=%x fence=%u\n",
            test.attach_result, test.readback, (unsigned long long)test.router, (unsigned long long)test.irq_count,
            (unsigned long long)test.fence_irqs, test.scratch, test.fence);
        kprintf("XGPU S8 FENCE requested=%u spi=%u attach=%x entries=%llu signals=%llu wake-us=%u irq-off=%x\n",
            b.knobs.irq, b.irq_gpu, test.attach_result, test.irq_count, test.fence_irqs, test.wake_us, s.irq_off);
    }
    kprintf("XGPU NATIVE END stop=%u passed=%u\n", unsigned(stop), unsigned(passed));
    if (passed && stop == A830SMetal) {
        unsigned skip9 = 0;
        PE_parse_boot_argn("xs9r", &skip9, sizeof(skip9));
        if (!skip9)
            xuanyuan_gpu_s9_registry();
        else
            kprintf("XGPU S9 registry SKIPPED\n");
    }
}

}

extern "C" bool xuanyuan_icon_timing_active(void);
extern "C" bool xuanyuan_replay_fences_active(void);

extern "C" unsigned xuanyuan_gpu_clock_sample(uint64_t *ticks, uint64_t *cycles, uint32_t *busy)
{
    if (!__atomic_load_n(&gxClockEnabled, __ATOMIC_ACQUIRE)) return 0;
    auto *power = adreno830_power_state();
    if (power && !power->accessBegin(true)) return 1;
    uint32_t selector = 0, control = 0, firstBusy = 0, lastBusy = 0;
    uint64_t t0 = 0, t1 = 0, c0 = 0, c1 = 0;
    bool valid = gxIsOn() && gxRead(cpCounterControl, control) && (control & 1) &&
        gxRead(cp0Selector, selector) && selector == A830_CP_PERFCTR_CP_SEL0_VALUE &&
        gxCyclePoint(t0, c0, firstBusy);
    if (valid) {
        // Observe natural rendering without waking GX or changing its vote.
        while (gxReferenceTicks() - t0 < 2304) {}
        valid = gxCyclePoint(t1, c1, lastBusy) && t1 > t0 && t1 - t0 <= 4608 && c1 >= c0;
    }
    uint64_t before = 0, after = 0, gpuTicks = 0;
    const bool replayFences = xuanyuan_replay_fences_active();
    if (valid && passClockTrace && (xuanyuan_gop_handoff_observing() || xuanyuan_icon_timing_active() || replayFences)) {
        const uint32_t lowReg = A830_GPU_REG_BYTE(NativeAdrenoTimer::cpLowRegister());
        const uint32_t highReg = A830_GPU_REG_BYTE(NativeAdrenoTimer::cpHighRegister());
        uint32_t high, low, check;
        before = gxReferenceTicks();
        if (gxRead(highReg, high) && gxRead(lowReg, low) && gxRead(highReg, check) && high == check) {
            after = gxReferenceTicks();
            gpuTicks = (uint64_t(high) << 32) | low;
        }
    }
    if (power) power->accessEnd(true);
    if (gpuTicks && after - before <= 192)
        kprintf("XGPU PASS CLOCK cpu=%llu/%llu gpu=%llu\n", before, after, gpuTicks);
    if (!valid) return 2;
    *ticks = t1 - t0;
    *cycles = c1 - c0;
    *busy = firstBusy | lastBusy << 1;
    return *cycles ? 3 : 4;
}

// S9 stops before the upstream S10 worker starts sampling this meter.
extern "C" void xuanyuan_gpu_queue_observe(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("xuanyuan-touch-hid", &mode, sizeof(mode)) || mode != 13 ||
        adreno830_status.stage != A830SMetal || adreno830_status.state != A830Stopped)
        return;
    A830Fence *fence = A830Fence::instance();
    if (!fence) return;

    Adreno830StatusQueue queue = {};
    fence->takeQueue(&queue);
    if (!queue.submitted && !queue.completed && !queue.missed)
        return;
    uint64_t now = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &now);
    kprintf("XGPU QUEUE us=%llu submitted=%u completed=%u missed=%u average-us=%u max-us=%u slow=%u "
        "depth=%u polled=%u render=%u/%u/%u external=%u/%u/%u over4=%u switches=%u\n",
        now / 1000, queue.submitted, queue.completed, queue.missed, queue.avg_us, queue.max_us, queue.slow,
        queue.depth, queue.polled, queue.rs_jobs, queue.rs_avg_us, queue.rs_max_us,
        queue.fw_jobs, queue.fw_avg_us, queue.fw_max_us, queue.fw_over4, queue.contexts);
}

extern "C" void xuanyuan_gpu_s0_observe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("xuanyuan-gpu-s0", &enabled, sizeof(enabled)) || enabled != 1)
        return;
    static bool attempted;
    if (__atomic_exchange_n(&attempted, true, __ATOMIC_ACQ_REL))
        return;
    /* Make the persistent boot log run from the first GPU probe on: the writer thread is
     * otherwise started lazily by the first userspace syscall, which an early GPU reset never
     * reaches. */
    xuanyuan_log_start();
    kprintf("XGPU XYOBSERVE v2\n");
    {
        unsigned testAttach = 0;
        const bool haveTest = PE_parse_boot_argn("xgtst", &testAttach, sizeof(testAttach));
        kprintf("XGPU XYTEST arg=%u have=%u\n", testAttach, unsigned(haveTest));
        if (haveTest && testAttach == 1) {
            extern void xy_probe_service_test(void);
            xy_probe_service_test();
            kprintf("XGPU XYTEST done\n");
        }
    }
    {
        unsigned alive = 0;
        if (PE_parse_boot_argn("xgalive", &alive, sizeof(alive)) && alive) {
            thread_t aliveThread = nullptr;
            if (kernel_thread_start_priority((thread_continue_t)xuanyuan_gpu_alive_entry,
                    nullptr, 46, &aliveThread) == KERN_SUCCESS)
                thread_deallocate(aliveThread);
            kprintf("XGPU ALIVE2 start=0x%x\n", 1u);
        }
    }
    unsigned probe = 0;
    PE_parse_boot_argn("xuanyuan-gpu-probe", &probe, sizeof(probe));
    unsigned slow = 0;
    xuanyuan_gpu_slow = PE_parse_boot_argn("xuanyuan-gpu-slow", &slow, sizeof(slow)) && slow != 0;
    unsigned polls = 0;
    if (!PE_parse_boot_argn("xuanyuan-gpu-rpmhpolls", &polls, sizeof(polls)))
        PE_parse_boot_argn("xgp", &polls, sizeof(polls));
    xuanyuan_gpu_rpmh_polls = polls;
    if (probe == 7)
        return;
    unsigned stage = 0;
    if (PE_parse_boot_argn("xuanyuan-gpu-s3", &stage, sizeof(stage)) && stage >= 4 && stage <= 6) {
        constexpr A830Stage stops[] = {A830SGmu, A830SFence, A830SMetal};
        xuanyuan_gpu_native_stop = unsigned(stops[stage - 4]);
        kprintf("XGPU NARM s3=%u stop=%u defer=%u\n", stage, xuanyuan_gpu_native_stop,
            readDeferSeconds());
        if (readDeferSeconds() == 0) {
            kprintf("XGPU NARM skip (no-defer)\n");
            return;
        }
    }
    if (probe == 8)
        return;
    kprintf("XGPU S0 BEGIN chip=0x%x expected-soc=%u\n", XUANYUAN_GPU_CHIP_ID, XUANYUAN_GPU_SOC_ID);
    if (probe == 1)
        return;
    Sm8750SocInfo soc{};
    xuanyuan_gpu_s0_marker(1); // XGPU MARK 1 observe entry
    const bool firmwareOk = checkFirmware();
    if (probe == 2)
        return;
    xuanyuan_gpu_s0_marker(2); // XGPU MARK 2 firmware checked
    const bool cmdDbOk = readCmdDb();
    if (probe == 3)
        return;
    xuanyuan_gpu_s0_marker(3); // XGPU MARK 3 cmd-db read
    const bool socOk = readSoc(soc);
    if (probe == 4)
        return;
    xuanyuan_gpu_s0_marker(4); // XGPU MARK 4 soc read
    const uint32_t bin = readSpeedBin();
    xuanyuan_gpu_s0_marker(5); // XGPU MARK 5 speed-bin read
    const bool votesOk = buildVotes(bin, soc);
    if (probe == 5)
        return;
    xuanyuan_gpu_s0_marker(6); // XGPU MARK 6 votes built
    const bool passed = firmwareOk && cmdDbOk && socOk && votesOk;
    kprintf("XGPU S0 END passed=%u\n", unsigned(passed));
    xuanyuan_gpu_s0_marker(7); // XGPU MARK 7 before runPower
    if (probe == 6)
        return;
    if (passed) {
        unsigned onSyscall = 0;
        if (PE_parse_boot_argn("xuanyuan-gpu-onsyscall", &onSyscall, sizeof(onSyscall)) &&
            onSyscall == 1) {
            kprintf("XGPU S0 wait-for-syscall\n");
            return;
        }
        const unsigned deferSeconds = readDeferSeconds();
        if (deferSeconds > 0) {
            thread_t thread = nullptr;
            if (kernel_thread_start_priority((thread_continue_t)xuanyuan_gpu_deferred_entry,
                    reinterpret_cast<void *>(uintptr_t(deferSeconds)), 46, &thread) == KERN_SUCCESS)
                thread_deallocate(thread);
        } else {
            runPower();
        }
    }
    xuanyuan_gpu_s0_marker(8); // XGPU MARK 8 after runPower
}

static void reportGpuClient(const char *name, char (&lastClient)[192]) {
    // proc_selfname reserves a terminator in the fixed-size driver table.
    char recordedName[sizeof(NativeAdrenoClientRecord::name)] = {};
    strlcpy(recordedName, name, sizeof(recordedName));
    unsigned reads = 0, opens = 0, refused = 0, closes = 0, slot = 255, status = 0, peak = 0;
    for (const auto &row : native_adreno_metal_askers)
        if (!strncmp(row.name, recordedName, sizeof(row.name)))
            reads = row.reads;
    for (const auto &row : native_adreno_client_log) {
        if (!NativeAdrenoClientRecordIs(row, recordedName))
            continue;
        opens = row.opens;
        refused = row.refused;
        closes = row.closes;
        slot = row.slot;
        status = row.last_refusal;
        peak = row.peak_mib;
        break;
    }
    char client[64]{};
    for (const auto &row : native_adreno_client_text) {
        if (!strncmp(row.name, recordedName, sizeof(row.name))) {
            memcpy(client, row.text, sizeof(client) - 1);
            break;
        }
    }
    char report[192];
    snprintf(report, sizeof(report), "reads=%u opens=%u refused=%u closes=%u slot=%u status=%x peak-mib=%u %s",
        reads, opens, refused, closes, slot, status, peak, client);
    if (strcmp(report, lastClient)) {
        strlcpy(lastClient, report, 192);
        kprintf("XGPU CLIENT name=%s %s\n", name, report);
    }
}

static void reportGpuMemoryFailures()
{
    static uint64_t lastImportFailures;
    static uint32_t lastAllocFailures, lastMapFailures, lastFreeFailures;
    const auto methodCount = [](unsigned method, unsigned field) {
        return __atomic_load_n(&native_adreno_method_stats[method][field], __ATOMIC_RELAXED);
    };
    const auto import = [](unsigned field) {
        return __atomic_load_n(&native_adreno_import_diag[field], __ATOMIC_RELAXED);
    };
    const uint64_t importFailures = import(1);
    const uint32_t allocFailures = methodCount(NativeAdrenoMethodBoAlloc, 1);
    const uint32_t mapFailures = methodCount(NativeAdrenoMethodBoMap, 1);
    const uint32_t freeFailures = methodCount(NativeAdrenoMethodBoFree, 1);
    if (importFailures != lastImportFailures || allocFailures != lastAllocFailures ||
        mapFailures != lastMapFailures || freeFailures != lastFreeFailures) {
        kprintf("XGPU MEMORY import=%llu refused=%llu first=%08llx/%llu/%llu last=%08llx/%llu/%llu live=%llu alloc-refused=%u map-refused=%u free-refused=%u reserve-objects=%u reserve-spans=%u\n",
            import(0), importFailures, import(6), import(7), import(8), import(2), import(3), import(4),
            __atomic_load_n(&native_adreno_import_live[0], __ATOMIC_RELAXED), allocFailures, mapFailures, freeFailures,
            __atomic_load_n(&native_adreno_vm_reserve_refused[0], __ATOMIC_RELAXED),
            __atomic_load_n(&native_adreno_vm_reserve_refused[1], __ATOMIC_RELAXED));
        lastImportFailures = importFailures;
        lastAllocFailures = allocFailures;
        lastMapFailures = mapFailures;
        lastFreeFailures = freeFailures;
    }
    for (unsigned i = 0; i < 5; ++i) {
        static uint32_t lastMapStatusCounts[5];
        const uint32_t count = __atomic_load_n(&native_adreno_map_fail[i][1], __ATOMIC_RELAXED);
        if (count != lastMapStatusCounts[i]) {
            lastMapStatusCounts[i] = count;
            kprintf("XGPU MEMORY MAP status=%08x count=%u\n",
                __atomic_load_n(&native_adreno_map_fail[i][0], __ATOMIC_RELAXED), count);
        }
    }
}

extern "C" void xuanyuan_gpu_smmu_fault(const A830SmmuFault &fault)
{
    static unsigned count;
    if (__atomic_fetch_add(&count, 1u, __ATOMIC_RELAXED) >= 16)
        return;
    kprintf("XGPU SMMU cb=%u far=%llx fsr=%x syn0=%x syn1=%x sid=%x polled=%u sampled=%u completed=%u issued=%u\n",
        unsigned(fault.cb), fault.far, fault.fsr, fault.fsynr0, fault.fsynr1,
        unsigned(fault.sid), unsigned(fault.polled), unsigned(fault.sampled), fault.completed, fault.issued);
}

extern "C" void xuanyuan_gpu_smmu_owner(uint64_t far, unsigned slot, const char *name, uint32_t ranges, bool known)
{
    static unsigned count;
    if (__atomic_fetch_add(&count, 1u, __ATOMIC_RELAXED) >= 16)
        return;
    kprintf("XGPU SMMU OWNER far=%llx slot=%u name=%s ranges=%x known=%u\n",
        far, slot, *name ? name : "none", ranges, unsigned(known));
}

extern "C" volatile uint64_t native_ram_block_resident_bytes;
extern "C" volatile uint32_t native_adreno_meter_contig[3];
extern "C" volatile uint32_t native_adreno_meter_calls[Adreno830CallKinds];

extern "C" void xuanyuan_gpu_manual_pressure_sample(uint64_t *out)
{
    const auto &s = adreno830_status;
    out[0] = __atomic_load_n(&native_ram_block_resident_bytes, __ATOMIC_RELAXED) >> 10;
    out[1] = __atomic_load_n(&s.submits, __ATOMIC_RELAXED);
    out[2] = __atomic_load_n(&s.fence_irqs, __ATOMIC_RELAXED);
    out[3] = __atomic_load_n(&s.smmu_faults, __ATOMIC_RELAXED);
    out[4] = __atomic_load_n(&s.gmu_faults, __ATOMIC_RELAXED);
    out[5] = __atomic_load_n(&s.hangs, __ATOMIC_RELAXED);
    out[6] = __atomic_load_n(&native_adreno_pool_stats[3], __ATOMIC_RELAXED);
    out[7] = __atomic_load_n(&native_adreno_pool_stats[2], __ATOMIC_RELAXED);
    out[8] = __atomic_load_n(&native_adreno_pool_stats[5], __ATOMIC_RELAXED);
    out[9] = __atomic_load_n(&native_adreno_meter_contig[0], __ATOMIC_RELAXED);
    out[10] = __atomic_load_n(&native_adreno_meter_contig[1], __ATOMIC_RELAXED);
    out[11] = __atomic_load_n(&native_adreno_meter_calls[Adreno830CallAlloc], __ATOMIC_RELAXED);
    out[12] = __atomic_load_n(&native_adreno_meter_calls[Adreno830CallMap], __ATOMIC_RELAXED);
    out[13] = __atomic_load_n(&native_adreno_meter_calls[Adreno830CallImport], __ATOMIC_RELAXED);
}

extern "C" void xuanyuan_gpu_transition_sample(uint64_t *out)
{
    const auto &s = adreno830_status;
    out[0] = __atomic_load_n(&s.mhz, __ATOMIC_RELAXED);
    out[1] = __atomic_load_n(&s.busy_permille, __ATOMIC_RELAXED);
    out[2] = __atomic_load_n(&s.submits, __ATOMIC_RELAXED);
    out[3] = __atomic_load_n(&s.fence_irqs, __ATOMIC_RELAXED);
    out[4] = __atomic_load_n(&s.hangs, __ATOMIC_RELAXED);
    out[5] = __atomic_load_n(&s.smmu_faults, __ATOMIC_RELAXED);
    out[6] = __atomic_load_n(&native_adreno_pool_stats[4], __ATOMIC_RELAXED);
    out[7] = __atomic_load_n(&native_adreno_pool_stats[2], __ATOMIC_RELAXED);
    out[8] = __atomic_load_n(&s.aux[0], __ATOMIC_RELAXED) >> A830StatusTempShift;
    out[9] = __atomic_load_n(&s.gmu_level, __ATOMIC_RELAXED);
}

extern "C" void xuanyuan_a830_fence_outcomes(uint64_t *);

extern "C" bool xuanyuan_gpu_fence_snapshot(unsigned *completed, unsigned *submitted)
{
    auto *fence = A830Fence::instance();
    if (!fence || adreno830_status.stage != A830SRunning || adreno830_status.state != A830Done)
        return false;
    *submitted = fence->lastSubmitted();
    *completed = fence->completed();
    return true;
}

extern "C" void xuanyuan_gpu_s9_registry(void) {
    const auto &s = adreno830_status;
    const bool running = s.stage == A830SRunning && s.state == A830Done;
    if (!running && (s.stage != A830SMetal || s.state != A830Stopped))
        return;

    if (running) {
        static uint32_t previous[] = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
        const uint64_t status = __atomic_load_n(&s.aux[0], __ATOMIC_RELAXED);
        const uint32_t frequency[] = {
            __atomic_load_n(&s.mhz, __ATOMIC_RELAXED),
            __atomic_load_n(&s.votes, __ATOMIC_RELAXED),
            __atomic_load_n(&s.vote_failures, __ATOMIC_RELAXED),
            uint32_t((status >> 16) & 0xffff),
            uint32_t(status >> A830StatusTempShift),
        };
        if (memcmp(previous, frequency, sizeof(frequency))) {
            memcpy(previous, frequency, sizeof(frequency));
            kprintf("XGPU DCVS LIVE mhz=%u votes=%u failures=%u busy-permille=%u level=%u bus=%u ceiling-mhz=%u temp-c=%u\n",
                frequency[0], frequency[1], frequency[2],
                __atomic_load_n(&s.busy_permille, __ATOMIC_RELAXED),
                __atomic_load_n(&s.gmu_level, __ATOMIC_RELAXED), __atomic_load_n(&s.bus_level, __ATOMIC_RELAXED),
                frequency[3], frequency[4]);
        }
    }

    unsigned addon = 0;
    if (PE_parse_boot_argn("sheng-gpu-addon", &addon, sizeof(addon)) && addon == 1) {
        reportGpuMemoryFailures();
        static uint32_t lastPoolCopies[6];
        uint32_t pool[6];
        for (unsigned i = 0; i < 6; ++i)
            pool[i] = __atomic_load_n(&native_adreno_pool_stats[i], __ATOMIC_RELAXED);
        if (memcmp(lastPoolCopies, pool, sizeof(pool))) {
            memcpy(lastPoolCopies, pool, sizeof(pool));
            kprintf("XGPU POOL reserved-mib=%u pooled=%u fallback=%u used-mib=%u peak-mib=%u outside=%u slabs=%u wc=0x%x\n",
                pool[0], pool[1], pool[2], pool[3], pool[4], pool[5],
                (unsigned)__atomic_load_n(&native_adreno_pool_slabs, __ATOMIC_RELAXED),
                (unsigned)__atomic_load_n(&native_adreno_pool_wc, __ATOMIC_RELAXED));
        }
        struct RuntimeCounters {
            uint64_t submitted, retired, irq, waits, late, timeouts;
            uint32_t smmu, gmu, hangs, irqOff;
        };
        const RuntimeCounters now = {
            __atomic_load_n(&s.submits, __ATOMIC_RELAXED), __atomic_load_n(&s.retired, __ATOMIC_RELAXED),
            __atomic_load_n(&s.fence_irqs, __ATOMIC_RELAXED), __atomic_load_n(&s.waits, __ATOMIC_RELAXED),
            __atomic_load_n(&s.late_wakeups, __ATOMIC_RELAXED), __atomic_load_n(&s.wait_timeouts, __ATOMIC_RELAXED),
            __atomic_load_n(&s.smmu_faults, __ATOMIC_RELAXED), __atomic_load_n(&s.gmu_faults, __ATOMIC_RELAXED),
            __atomic_load_n(&s.hangs, __ATOMIC_RELAXED), __atomic_load_n(&s.irq_off, __ATOMIC_RELAXED),
        };
        static RuntimeCounters last{};
        if (memcmp(&now, &last, sizeof(now))) {
            if (now.hangs != last.hangs) {
                const auto fault = a830_fault_last;
                kprintf("XGPU RUNTIME FAULT kind=%u reason=%u int=%x gx=%u rptr=%x wptr=%x fence=%u queued=%u detail=%llu\n",
                    fault.kind, fault.reason, fault.int_status, fault.gx_read, fault.rptr, fault.wptr,
                    fault.fence, fault.submitted, fault.detail);
            }
            last = now;
            if (A830Fence *fenceWatch = A830Fence::instance()) {
                const A830WatchdogStats watch = fenceWatch->watchdogStats();
                kprintf("XGPU WATCHDOG ticks=%llu armed=%llu hangs=%llu stalled-ms=%u fence=%u rptr=%u ib1-rem=%u submitted=%u\n",
                    watch.ticks, watch.armed, watch.hangs, watch.stalled_ms, watch.last_fence, watch.last_rptr,
                    watch.last_ib1_rem, fenceWatch->lastSubmitted());
            }
            kprintf("XGPU RUNTIME submit=%llu retire=%llu fence-irq=%llu waits=%llu late=%llu timeouts=%llu smmu=%u gmu=%u hangs=%u irq-off=%x\n",
                now.submitted, now.retired, now.irq, now.waits, now.late, now.timeouts, now.smmu, now.gmu, now.hangs, now.irqOff);
        }
        if (running) {
            if (auto *fence = A830Fence::instance()) {
                const unsigned submitted = fence->lastSubmitted();
                const unsigned completed = fence->completed();
                static unsigned lastCompleted = UINT32_MAX, lastSubmitted = UINT32_MAX;
                if (completed != lastCompleted || submitted != lastSubmitted ||
                    static_cast<int32_t>(submitted - completed) > 0) {
                    lastCompleted = completed;
                    lastSubmitted = submitted;
                    uint64_t outcomes[5] = {};
                    xuanyuan_a830_fence_outcomes(outcomes);
                    kprintf("XGPU FENCE now=%u queued=%u gpu-irq-off=%u poll-miss=%llu slice=%llu deadline=%llu early-return=%llu submit-busy=%llu\n",
                        completed, submitted, !!(now.irqOff & A830IrqOffGpu),
                        outcomes[0], outcomes[1], outcomes[2], outcomes[3], outcomes[4]);
                }
            }
        }
        static char lastSpringBoard[192]{}, lastIconServices[192]{}, lastWidgetRenderer[192]{};
        reportGpuClient("SpringBoard", lastSpringBoard);
        reportGpuClient("iconservicesagent", lastIconServices);
        reportGpuClient("WidgetRenderer_Default", lastWidgetRenderer);
        static char surfaceRows[48][96];
        for (unsigned i = 0; i < 48; ++i) {
            char row[96] = {};
            memcpy(row, native_adreno_metal_rows[i], sizeof(row) - 1);
            if (!strncmp(row, "WS ", 3) && strcmp(row, surfaceRows[i])) {
                strlcpy(surfaceRows[i], row, sizeof(row));
                kprintf("XGPU WIDGET-SURFACE row=%u %s\n", i, row);
            }
            const size_t length = strlen(row);
            if ((i == 46 || i == 47) && length && row[length - 1] == '.' &&
                (!strncmp(row, "CI ", 3) || !strncmp(row, "CS ", 3)) && strcmp(row, surfaceRows[i])) {
                strlcpy(surfaceRows[i], row, sizeof(row));
                kprintf("XGPU CACHE %s\n", row);
            }
        }
        static char previous[3][Adreno830StatusRowBytes];
        char rows[3][Adreno830StatusRowBytes] = {};
        if (native_adreno_report_rows(rows) == 3 && memcmp(previous, rows, sizeof(rows))) {
            for (unsigned row = 0; row < 3; ++row)
                kprintf("XGPU USER row=%u %s\n", row, rows[row]);
            memcpy(previous, rows, sizeof(rows));
        }
    }
    static bool reported;
    static unsigned attempts;
    if (reported || attempts >= 5)
        return;
    ++attempts;

    auto *acceleratorMatch = IOService::serviceMatching("AGXAccelerator");
    auto *gpuMatch = IOService::serviceMatching("NativeAdrenoGpuPublished");
    auto *accelerator = acceleratorMatch ? IOService::copyMatchingService(acceleratorMatch) : nullptr;
    auto *gpu = gpuMatch ? IOService::copyMatchingService(gpuMatch) : nullptr;
    OSSafeReleaseNULL(acceleratorMatch);
    OSSafeReleaseNULL(gpuMatch);
    if (accelerator && gpu) {
        const auto *plugin = OSDynamicCast(OSString, accelerator->getProperty("MetalPluginName"));
        const auto *type = OSDynamicCast(OSString, accelerator->getProperty("MetalPluginClassName"));
        kprintf("XGPU S9 registry accelerator=%s gpu=%s plugin=%s class=%s\n",
            accelerator->getName(), gpu->getName(),
            plugin ? plugin->getCStringNoCopy() : "(none)",
            type ? type->getCStringNoCopy() : "(none)");
        reported = true;
    } else {
        kprintf("XGPU S9 match pending=%u accelerator=%u gpu=%u\n",
            attempts, unsigned(accelerator != nullptr), unsigned(gpu != nullptr));
    }
    OSSafeReleaseNULL(accelerator);
    OSSafeReleaseNULL(gpu);
}


// ---- RPMH TCS transaction progress markers (bh-289) ----------------------------------------
extern "C" void xuanyuan_gpu_rpmh_marker(unsigned step)
{
    unsigned target = 0;
    if (!PE_parse_boot_argn("xuanyuan-gpu-rpmhprobe", &target, sizeof(target)) || target == 0 ||
        step != target)
        return;
    uint64_t frequency = 0, start = 0, now = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (frequency == 0)
        frequency = 19200000;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(start));
    const uint64_t ticks = frequency * 5ull * step;
    do {
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
    } while (now - start < ticks);
    __asm__ volatile("smc #0" ::: "memory");
    for (;;)
        __asm__ volatile("wfe");
}

// ---- RPMH TCS transaction gates (bh-290) ---------------------------------------------------
// The driver calls this before each hardware step of transact(). With
// xuanyuan-gpu-rpmhgate=<step> the selected step returns early (no reset), so the first step
// that still resets the platform is the faulting register access.
extern "C" int xuanyuan_gpu_rpmh_gate(unsigned step)
{
    unsigned target = 0;
    if (!PE_parse_boot_argn("xuanyuan-gpu-rpmhgate", &target, sizeof(target)))
        return 0;
    return target == step;
}

// ---- Slow-stepped rails tracing (bh-298) ---------------------------------------------------
extern "C" unsigned xuanyuan_gpu_slow = 0;

extern "C" void xuanyuan_gpu_delay_us(unsigned microseconds)
{
    uint64_t frequency = 0, start = 0, now = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (frequency == 0)
        frequency = 19200000;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(start));
    const uint64_t ticks = (frequency / 1000000ull) * microseconds;
    do {
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
    } while (now - start < ticks);
}

extern "C" void xuanyuan_gpu_trace_step(unsigned step)
{
    if (!xuanyuan_gpu_slow)
        return;
    kprintf("XGPU R step=%u\n", step);
    if (step < 25u)
        xuanyuan_gpu_delay_us(3000000u);
}

// ---- First-syscall rails trigger (bh-306) --------------------------------------------------
// The persistent boot log writer only becomes usable once userspace boots; run the slow rails
// test from the first syscall so the writer captures every step.
extern "C" void xuanyuan_gpu_syscall_tick(int)
{
    static bool fired;
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("xuanyuan-gpu-onsyscall", &enabled, sizeof(enabled)) || enabled != 1)
        return;
    if (__atomic_exchange_n(&fired, true, __ATOMIC_ACQ_REL))
        return;
    kprintf("XGPU ONCALL begin\n");
    IOSleep(3000);
    kprintf("XGPU ONCALL rails\n");
    runPower();
    kprintf("XGPU ONCALL done\n");
}

// ---- RPMH poll bound (bh-310) --------------------------------------------------------------
extern "C" unsigned xuanyuan_gpu_rpmh_polls = 0;

// ---- Deferred rails execution (bh-301) -----------------------------------------------------
extern "C" {
kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter,
    uint8_t priority, thread_t *new_thread);
void thread_deallocate(thread_t thread);
}



struct vnode;
extern "C" int vnode_lookup(const char *path, int flags, struct vnode **vpp, void *ctx);
extern "C" int vn_getpath(struct vnode *vp, char *pathbuf, int *len);
extern "C" int vnode_put(struct vnode *vp);
extern "C" void *vfs_context_current(void);
extern "C" struct vnode *rootvnode;

extern "C" volatile int native_owner_cache_stage;
extern "C" volatile int native_owner_cache_status;
extern "C" volatile int native_owner_cache_mount_status;
extern "C" volatile int native_owner_cache_authorized;
extern "C" volatile int native_owner_cache_readonly;
extern "C" volatile int native_owner_cache_native_union;
extern "C" char native_owner_cache_device_path[64];

static void xy_probe_one_path(const char *path)
{
	struct vnode *vp = NULL;
	char buf[200];
	int len = sizeof(buf);
	int err = vnode_lookup(path, 0, &vp, vfs_context_current());
	if (err == 0 && vp != NULL) {
		if (vn_getpath(vp, buf, &len) != 0) {
			buf[0] = 0;
		}
		kprintf("XGPU PATH ok %s -> %s", path, buf);
		vnode_put(vp);
	} else {
		kprintf("XGPU PATH fail %s err=%d", path, err);
	}
}

static void xy_probe_paths(void)
{
	char buf[200];
	int len = sizeof(buf);
	if (rootvnode != NULL && vn_getpath(rootvnode, buf, &len) == 0) {
		kprintf("XGPU ROOT %s", buf);
	}
	kprintf("XGPU OWNC stage=%d status=%d mount=%d auth=%d ro=%d union=%d dev=%s",
	    (int)native_owner_cache_stage, (int)native_owner_cache_status,
	    (int)native_owner_cache_mount_status, (int)native_owner_cache_authorized,
	    (int)native_owner_cache_readonly, (int)native_owner_cache_native_union,
	    native_owner_cache_device_path);
	xy_probe_one_path("/private/preboot/System/Library/Caches/com.apple.dyld");
	xy_probe_one_path("/private/preboot/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e");
	xy_probe_one_path("/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e");
	xy_probe_one_path("/usr/lib/libSystem.B.dylib");
}

// ---- bh-432 display/GPU diagnostics -------------------------------------------------------
// Read-only observations for the bh-430 finding (backboardd enters A830Fence::wait while no
// swap is ever presented). Every symbol below is a counter the display or GPU driver keeps;
// nothing here changes a verdict or writes driver state.
struct XyMetalDiag432 {
    uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type,
        name_reads, calls, last_selector, last_status, ext_entries, ext_selector, ext_status,
        ext_in, ext_out, tunnel_calls, probes, sel_bits[8], mb_maps, mb_calls, marks_total,
        marks[16], chk_macf, chk_res, chk_type, type_pass_lo, type_pass_hi, attach_status,
        inflight, inflight_since_calls, forced_unmaps;
    char opener[3][17];
    char reader[3][17];
    char name_reader[17];
    char starter[3][17];
    char report[64];
    char report2[64];
    uint32_t grants;
};
extern "C" XyMetalDiag432 native_adreno_metal_diag;
extern "C" volatile uint32_t native_gop_ready, native_gop_failures;
extern "C" volatile uint64_t native_gop_transfers, native_gop_virtual, native_gop_bytes;
extern "C" volatile uint64_t native_gop_gpu_offers, native_gop_gpu_completions,
    native_gop_gpu_failures, native_gop_gpu_abandoned, native_gop_wait_stats[7];
extern "C" volatile uint64_t native_gop_wait_ring[64][3];
extern "C" volatile uint32_t native_gop_wait_ring_count, native_gop_wait_reasons[4];
extern "C" volatile uint64_t native_legacy_gop_virtual, native_legacy_gop_bytes;
extern "C" uintptr_t native_legacy_visible_gop(void);
extern "C" bool native_legacy_sample_presented(uint32_t *, unsigned);
extern "C" void native_legacy_print_presentation_state();

static uintptr_t xy_visible_gop()
{
    const uintptr_t visible = native_legacy_visible_gop();
    return visible ? visible : native_legacy_gop_virtual;
}
extern "C" volatile uint32_t native_legacy_gop_width, native_legacy_gop_height;
extern "C" volatile uint32_t native_legacy_stage, native_legacy_swap_validation_calls;
extern "C" volatile uint32_t native_legacy_swap_accepted_count, native_legacy_swap_rejected_count;
extern "C" volatile uint32_t native_legacy_rej_reason;
extern "C" volatile uint64_t native_legacy_rej_surface[7];
extern "C" volatile uint32_t native_legacy_transfer_calls, native_legacy_retirement_calls;
extern "C" volatile uint32_t native_legacy_retired_frames, native_legacy_frame_count;
extern "C" volatile uint32_t native_legacy_swapstat[16];
extern "C" volatile uint32_t native_legacy_formats[10];
extern "C" volatile uint32_t native_legacy_vsync_count;
extern "C" volatile uint32_t native_legacy_gpu_fallbacks, native_legacy_gpu_last_status;
extern "C" volatile int native_legacy_transfer_status;
extern "C" volatile uint64_t native_legacy_transfer_bytes;
extern "C" volatile uint32_t native_legacy_frame_kind[32], native_legacy_frame_time[32];
extern "C" volatile uint64_t native_legacy_frame_stats[32][5];
extern "C" unsigned native_legacy_prepare_report(char *out, unsigned cap);
extern "C" unsigned native_legacy_clients_dump(char *out, unsigned cap);
extern "C" unsigned native_legacy_swap_timeline(char *out, unsigned cap);
extern "C" unsigned native_legacy_state_words(char *out, unsigned cap);
extern "C" unsigned native_legacy_entry_trace(char *out, unsigned cap);
extern "C" void native_legacy_queue_report(void);
extern "C" void native_legacy_diag_stall(void);
extern "C" void native_legacy_probe_kick(void);
extern "C" volatile uint32_t native_legacy_client_calls, native_legacy_client_type;
extern "C" volatile int native_legacy_client_pid, native_legacy_client_status;
extern "C" char native_legacy_client_class[64];
extern "C" volatile uint32_t native_legacy_pm_stage, native_legacy_pm_calls;
extern "C" volatile uint32_t native_legacy_pm_callbacks, native_legacy_pm_ordinal;
extern "C" volatile int native_legacy_pm_status;

// Sample 16 words across the real GOP scanout buffer (device memory: 32-bit aligned volatile
// reads only) and report how many changed since the previous sample.
static unsigned xy_gop_sample(unsigned *changed)
{
    const uint64_t va = xy_visible_gop();
    const uint64_t bytes = native_legacy_gop_bytes;
    static uint32_t prev[16];
    static bool seen;
    *changed = 0;
    if (!va || bytes < 64)
        return 0;
    const volatile uint32_t *words = (const volatile uint32_t *)(uintptr_t)va;
    const uint64_t count = bytes / 4u;
    unsigned diff = 0;
    for (unsigned i = 0; i < 16; ++i) {
        uint64_t idx = (count * i) / 16u;
        if (idx >= count)
            idx = count - 1u;
        const uint32_t value = words[idx];
        if (seen && prev[i] != value)
            ++diff;
        prev[i] = value;
    }
    seen = true;
    *changed = diff;
    return 1;
}


// bh-479: 16 single-word scanout samples (still exactly 16 volatile reads, no wide walk).
// Boot arg xy-scr selects the pattern; mode 9 cycles 0..4 (four samples each) so one boot shows
// every pattern.
static void xy_scanout_line(void)
{
    static uint32_t scrCalls;
    static unsigned scrArg;
    if (!scrArg) {
        unsigned m = 0;
        PE_parse_boot_argn("xy-scr", &m, sizeof(m));
        scrArg = m + 1u;
    }
    unsigned mode = scrArg - 1u;
    if (mode == 9u)
        mode = (scrCalls / 4u) % 5u;
    ++scrCalls;
    const uint64_t va = xy_visible_gop();
    const uint64_t bytes = native_legacy_gop_bytes;
    if (!va || bytes < 4096) {
        kprintf("XGPU SCR m=%u none\n", mode);
        return;
    }
    const volatile uint32_t *words = (const volatile uint32_t *)(uintptr_t)va;
    const uint64_t count = bytes / 4u;
    const uint32_t w = native_legacy_gop_width ? native_legacy_gop_width : 1440u;
    const uint32_t h = native_legacy_gop_height ? native_legacy_gop_height : 1600u;
    const uint32_t gridX[4] = { w / 8u, (w * 3u) / 8u, w / 2u, (w * 7u) / 8u };
    const uint32_t gridY[4] = { h / 8u, (h * 3u) / 8u, h / 2u, (h * 7u) / 8u };
    uint32_t v[16];
    unsigned blank = 0;
    for (unsigned i = 0; i < 16; ++i) {
        uint32_t x, y;
        switch (mode) {
        case 1:
            x = (uint32_t)(((uint64_t)w * i) / 16u); y = h / 2u; break;
        case 2:
            x = w / 2u; y = (uint32_t)(((uint64_t)h * i) / 16u); break;
        case 3:
            x = w / 2u + (i % 4u) * (w / 16u) - (w * 3u) / 32u;
            y = h / 2u + (i / 4u) * (h / 16u) - (h * 3u) / 32u; break;
        case 4:
            x = (uint32_t)(((uint64_t)w * i) / 16u); y = h / 8u; break;
        default:
            x = gridX[i % 4u]; y = gridY[i / 4u]; break;
        }
        if (x >= w) x = w - 1u;
        if (y >= h) y = h - 1u;
        uint64_t idx = (uint64_t)y * w + x;
        if (idx >= count)
            idx = count - 1u;
        v[i] = words[idx];
        if (v[i] == 0u || v[i] == 0xff000000u)
            ++blank;
    }
    kprintf("XGPU SCR m=%u blank=%u/16 w0=%x,%x,%x,%x w1=%x,%x,%x,%x w2=%x,%x,%x,%x w3=%x,%x,%x,%x\n",
        mode, blank, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7],
        v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15]);
}

static void xy_gop_wait_line(void)
{
    const uint32_t seq = native_gop_wait_ring_count;
    if (!seq) {
        kprintf("XGPU GOW n=0 d=%u i=%u o=%u w=%u\n", native_gop_wait_reasons[0],
            native_gop_wait_reasons[1], native_gop_wait_reasons[2], native_gop_wait_reasons[3]);
        return;
    }
    const uint32_t slot = (seq - 1u) & 63u;
    const uint64_t waited = native_gop_wait_ring[slot][1];
    const uint64_t who = native_gop_wait_ring[slot][2];
    kprintf("XGPU GOW n=%u d=%u i=%u o=%u w=%u pid=%u off=%u del=%u on=%u to=%u ns=%llu wake=%u\n",
        seq, native_gop_wait_reasons[0], native_gop_wait_reasons[1], native_gop_wait_reasons[2],
        native_gop_wait_reasons[3], (unsigned)(who & 0xFFFFFFFFu), (unsigned)((who >> 32) & 1u),
        (unsigned)((who >> 33) & 1u), (unsigned)((who >> 34) & 1u),
        (unsigned)((who >> 40) & 0xFFFFFFu), (unsigned long long)(waited & 0x00FFFFFFFFFFFFFFull),
        (unsigned)(waited >> 56));
}


// bh-443: the GPU interrupt/fence state. The fence interrupt (RBBM_INT_0 bit20) never fires on this
// port: every fence completes by polling, and the 332 handler is entered tens of millions of times.
static void xy_irq_line(void)
{
    A830Irq *irq = A830Irq::instance();
    A830Fence *fence = A830Fence::instance();
    static bool parsed;
    if (!parsed) {
        parsed = true;
        unsigned gxfix = 0;
        if (PE_parse_boot_argn("a830gx", &gxfix, sizeof(gxfix)))
            xuanyuan_irq_gxfix = gxfix;
    }
    if (!irq)
        return;
    A830IrqStats st = irq->stats();
    kprintf("XGPU IRQ inst=%p stats=%u n=%llu firq=%llu last=%llu sp=%llu err=%llu eb=%x ls=%x at=%u off=%u rb=%x rtr=%llx pend=%x gx=%u gxoe=%llu gxt=%u/%u fix=%u\n",
        irq, (unsigned)sizeof(A830IrqStats),
        (unsigned long long)irq->count(), (unsigned long long)irq->fenceIrqs(),
        (unsigned long long)irq->lastFenceIrq(), (unsigned long long)st.spurious,
        (unsigned long long)st.errors, st.error_bits, st.last_status, irq->attached() ? 1u : 0u,
        irq->off() ? 1u : 0u, irq->readback(), (unsigned long long)irq->router(), irq->pending(),
        irq->gxOn() ? 1u : 0u, (unsigned long long)st.gxoff, irq->gxOnCount(), irq->gxOffCount(),
        xuanyuan_irq_gxfix);
    kprintf("XGPU BTN bound=%llu reports=%llu rejected=%llu driver=%llx ev=%llu iface=%llu cat=%llu\n",
        (unsigned long long)xuanyuan_button_probe[0], (unsigned long long)xuanyuan_button_probe[1],
        (unsigned long long)xuanyuan_button_probe[2], (unsigned long long)xuanyuan_button_probe[3],
        (unsigned long long)xuanyuan_button_probe[4], (unsigned long long)xuanyuan_button_probe[5],
        (unsigned long long)xuanyuan_button_probe[6]);
    kprintf("XGPU PROBE p0=%llx p1=%llu p2=%llu p3=%llu p4=%llu p5=%llu p6=%llu p7=%llu self=%llx\n",
        (unsigned long long)a830_irq_probe[0], (unsigned long long)a830_irq_probe[1],
        (unsigned long long)a830_irq_probe[2], (unsigned long long)a830_irq_probe[3],
        (unsigned long long)a830_irq_probe[4], (unsigned long long)a830_irq_probe[5],
        (unsigned long long)a830_irq_probe[6], (unsigned long long)a830_irq_probe[7],
        (unsigned long long)(uintptr_t)irq);
    if (fence) {
        A830WatchdogStats wd = fence->watchdogStats();
        kprintf("XGPU RING comp=%u last=%u wd=%llu/%llu stall=%u\n", fence->completed(),
            fence->lastSubmitted(), (unsigned long long)wd.ticks, (unsigned long long)wd.hangs, wd.stalled_ms);
    }
}


// bh-444: where does the 332 storm come from? The GIC readback is correct (0xA003) yet every entry
// reads RBBM_INT_0_STATUS 0 and bit20 never arrives, so read the mask/status the top half sees plus
// the CP's ring pointers. Safe GPU-window offsets only (the driver's own read32).
static void xy_mmio_line(void)
{
    A830Irq *irq = A830Irq::instance();
    if (!irq)
        return;
    const A830Mmio &gpu = irq->gpuMmio();
    if (!gpu.valid()) {
        kprintf("XGPU MMIO invalid\n");
        return;
    }
    const uint32_t mask = gpu.read32(gpu.cookie, A830_GPU_REG_BYTE(A8XX_RBBM_INT_0_MASK));
    const uint32_t stat = gpu.read32(gpu.cookie, A830_GPU_REG_BYTE(A8XX_RBBM_INT_0_STATUS));
    const uint32_t rbbm = gpu.read32(gpu.cookie, A830_GPU_REG_BYTE(A8XX_RBBM_STATUS));
    const uint32_t rptr = gpu.read32(gpu.cookie, A830_GPU_REG_BYTE(A8XX_CP_RB_RPTR));
    const uint32_t wptr = gpu.read32(gpu.cookie, A830_GPU_REG_BYTE(A8XX_CP_RB_WPTR));
    const uint32_t cpis = gpu.read32(gpu.cookie, A830_GPU_REG_BYTE(A8XX_CP_INTERRUPT_STATUS_GLOBAL));
    static int clrMode = -1;
    static uint32_t clrCount;
    if (clrMode < 0) {
        unsigned v = 0;
        clrMode = (PE_parse_boot_argn("a830clr", &v, sizeof(v)) && v) ? 1 : 0;
    }
    if (clrMode && (stat & A8XX_RBBM_INT_0_CP_CACHE_FLUSH_TS)) {
        const uint32_t before = stat;
        gpu.write32(gpu.cookie, A830_GPU_REG_BYTE(A8XX_RBBM_INT_CLEAR_CMD),
                    stat & A8XX_RBBM_INT_0_CP_CACHE_FLUSH_TS);
        const uint32_t after = gpu.read32(gpu.cookie, A830_GPU_REG_BYTE(A8XX_RBBM_INT_0_STATUS));
        if (++clrCount <= 30)
            kprintf("XGPU CLR n=%u before=%x after=%x irq=%llx\n", clrCount, before, after,
                (unsigned long long)(A830Irq::instance() ? A830Irq::instance()->count() : 0));
    }
    kprintf("XGPU MMIO mask=%x stat=%x rbbm=%x rptr=%u wptr=%u cpis=%x\n", mask, stat, rbbm, rptr, wptr, cpis);
}

// bh-451: periodic GPU runtime/fence/user-row report (the body used to run only once at S9).
static void xy_gpu_runtime_report(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        unsigned v = 0;
        enabled = (PE_parse_boot_argn("sheng-gpu-addon", &v, sizeof(v)) && v == 1) ? 1 : 0;
    }
    if (!enabled)
        return;
    const auto &s = adreno830_status;
    const bool running = s.stage == A830SRunning && s.state == A830Done;
            reportGpuMemoryFailures();
            static uint32_t lastPoolCopies[6];
            uint32_t pool[6];
            for (unsigned i = 0; i < 6; ++i)
                pool[i] = __atomic_load_n(&native_adreno_pool_stats[i], __ATOMIC_RELAXED);
            if (memcmp(lastPoolCopies, pool, sizeof(pool))) {
                memcpy(lastPoolCopies, pool, sizeof(pool));
                kprintf("XGPU POOL reserved-mib=%u pooled=%u fallback=%u used-mib=%u peak-mib=%u outside=%u st=0x%x slabs=%u wc=0x%x\n",
                    pool[0], pool[1], pool[2], pool[3], pool[4], pool[5],
                    (unsigned)__atomic_load_n(&native_adreno_pool_status, __ATOMIC_RELAXED),
                    (unsigned)__atomic_load_n(&native_adreno_pool_slabs, __ATOMIC_RELAXED),
                    (unsigned)__atomic_load_n(&native_adreno_pool_wc, __ATOMIC_RELAXED));
            }
            struct RuntimeCounters {
                uint64_t submitted, retired, irq, waits, late, timeouts;
                uint32_t smmu, gmu, hangs, irqOff;
            };
            const RuntimeCounters now = {
                __atomic_load_n(&s.submits, __ATOMIC_RELAXED), __atomic_load_n(&s.retired, __ATOMIC_RELAXED),
                __atomic_load_n(&s.fence_irqs, __ATOMIC_RELAXED), __atomic_load_n(&s.waits, __ATOMIC_RELAXED),
                __atomic_load_n(&s.late_wakeups, __ATOMIC_RELAXED), __atomic_load_n(&s.wait_timeouts, __ATOMIC_RELAXED),
                __atomic_load_n(&s.smmu_faults, __ATOMIC_RELAXED), __atomic_load_n(&s.gmu_faults, __ATOMIC_RELAXED),
                __atomic_load_n(&s.hangs, __ATOMIC_RELAXED), __atomic_load_n(&s.irq_off, __ATOMIC_RELAXED),
            };
            static RuntimeCounters last{};
            if (memcmp(&now, &last, sizeof(now))) {
                if (now.hangs != last.hangs) {
                    const auto fault = a830_fault_last;
                    kprintf("XGPU RUNTIME FAULT kind=%u reason=%u int=%x gx=%u rptr=%x wptr=%x fence=%u queued=%u detail=%llu\n",
                        fault.kind, fault.reason, fault.int_status, fault.gx_read, fault.rptr, fault.wptr,
                        fault.fence, fault.submitted, fault.detail);
                }
                last = now;
                if (A830Fence *fenceWatch = A830Fence::instance()) {
                    const A830WatchdogStats watch = fenceWatch->watchdogStats();
                    kprintf("XGPU WATCHDOG ticks=%llu armed=%llu hangs=%llu stalled-ms=%u fence=%u rptr=%u ib1-rem=%u submitted=%u\n",
                        watch.ticks, watch.armed, watch.hangs, watch.stalled_ms, watch.last_fence, watch.last_rptr,
                        watch.last_ib1_rem, fenceWatch->lastSubmitted());
                }
                kprintf("XGPU RUNTIME submit=%llu retire=%llu fence-irq=%llu waits=%llu late=%llu timeouts=%llu smmu=%u gmu=%u hangs=%u irq-off=%x\n",
                    now.submitted, now.retired, now.irq, now.waits, now.late, now.timeouts, now.smmu, now.gmu, now.hangs, now.irqOff);
            }
            if (running) {
                if (auto *fence = A830Fence::instance()) {
                    const unsigned submitted = fence->lastSubmitted();
                    const unsigned completed = fence->completed();
                    static unsigned lastCompleted = UINT32_MAX, lastSubmitted = UINT32_MAX;
                    if (completed != lastCompleted || submitted != lastSubmitted ||
                        static_cast<int32_t>(submitted - completed) > 0) {
                        lastCompleted = completed;
                        lastSubmitted = submitted;
                        uint64_t outcomes[5] = {};
                        xuanyuan_a830_fence_outcomes(outcomes);
                        kprintf("XGPU FENCE now=%u queued=%u gpu-irq-off=%u poll-miss=%llu slice=%llu deadline=%llu early-return=%llu submit-busy=%llu\n",
                            completed, submitted, !!(now.irqOff & A830IrqOffGpu),
                            outcomes[0], outcomes[1], outcomes[2], outcomes[3], outcomes[4]);
                    }
                }
            }
            static char lastSpringBoard[192]{}, lastIconServices[192]{}, lastWidgetRenderer[192]{};
            reportGpuClient("SpringBoard", lastSpringBoard);
            reportGpuClient("iconservicesagent", lastIconServices);
            reportGpuClient("WidgetRenderer_Default", lastWidgetRenderer);
            static char surfaceRows[48][96];
            for (unsigned i = 0; i < 48; ++i) {
                char row[96] = {};
                memcpy(row, native_adreno_metal_rows[i], sizeof(row) - 1);
                if (!strncmp(row, "WS ", 3) && strcmp(row, surfaceRows[i])) {
                    strlcpy(surfaceRows[i], row, sizeof(row));
                    kprintf("XGPU WIDGET-SURFACE row=%u %s\n", i, row);
                }
                const size_t length = strlen(row);
                if ((i == 46 || i == 47) && length && row[length - 1] == '.' &&
                    (!strncmp(row, "CI ", 3) || !strncmp(row, "CS ", 3)) && strcmp(row, surfaceRows[i])) {
                    strlcpy(surfaceRows[i], row, sizeof(row));
                    kprintf("XGPU CACHE %s\n", row);
                }
            }
            static char previous[3][Adreno830StatusRowBytes];
            char rows[3][Adreno830StatusRowBytes] = {};
            if (native_adreno_report_rows(rows) == 3 && memcmp(previous, rows, sizeof(rows))) {
                for (unsigned row = 0; row < 3; ++row)
                    kprintf("XGPU USER row=%u %s\n", row, rows[row]);
                memcpy(previous, rows, sizeof(rows));
            }
}

// bh-480/481: take the live scanout back to the host. The 32 MiB boot-log window's ring ends at
// rel block 2045; three captures fit in the tail. Header blocks carry magic "XSHOT001", tick and
// dimensions; the host already pulls this whole window.
//   slot 0  full     1440x3200  header 2048  pixels 2049 (4500 blocks)
//   slot 1  half      720x1600  header 6548  pixels 6549 (1125 blocks)
//   slot 2  quarter   360x800   header 7679  pixels 7680 ( 282 blocks, used after a key press)
struct XyShotHeader {
    char magic[8];
    uint64_t tick;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint64_t bytes;
    uint32_t scale;
    uint32_t reserved;
    uint8_t pad[4096 - 48];
};

// bh-491: collect two named processes from the deferred diagnostics thread.
// The stackshot slots replace the full-resolution screenshot when enabled.
// The rolling log and the half/quarter-resolution screenshot slots are disjoint.
namespace {
constexpr unsigned StackshotBlock = 4096;
constexpr unsigned StackshotCapacity = 4 * 1024 * 1024;
constexpr unsigned StackshotBase = 2049;
constexpr unsigned StackshotStride = 1 + StackshotCapacity / StackshotBlock;
constexpr unsigned StackshotTicks[] = {6, 34, 46};
// The 360-second UI probe samples before, during and after the lock-screen transition.
constexpr unsigned UiStackshotTicks[] = {6, 10, 15};
constexpr unsigned StartupStackshotTicks[] = {1, 3, 5};
constexpr unsigned StackshotSlots = 3;
constexpr unsigned StackshotControlBlock = StackshotBase + StackshotSlots * StackshotStride;
static_assert(StackshotControlBlock < 6548,
    "stackshots overlap the half-resolution screenshot");

struct StackshotHeader {
    char magic[8];
    uint64_t run;
    uint64_t tick;
    uint32_t pid;
    uint32_t phase;
    uint32_t bytes;
    uint32_t hash;
    char name[16];
    uint8_t padding[StackshotBlock - 56];
};
static_assert(sizeof(StackshotHeader) == StackshotBlock, "stackshot block layout");

struct StackshotAttempt {
    uint64_t tick;
    int32_t pid;
    int32_t status;
    int32_t persist;
    uint32_t bytes;
};
struct StackshotControl {
    char magic[8];
    uint64_t run;
    uint32_t phases;
    uint32_t reserved;
    StackshotAttempt attempts[StackshotSlots];
    uint8_t padding[StackshotBlock - 24 - sizeof(StackshotAttempt) * StackshotSlots];
};
static_assert(sizeof(StackshotControl) == StackshotBlock, "stackshot control layout");

unsigned xy_stackshot_mode()
{
    unsigned value = 0;
    if (!PE_parse_boot_argn("xy-stackshot", &value, sizeof(value)) || (value != 1 && value != 2))
        return 0;
    return value;
}

int xy_stackshot_persist(StackshotHeader &header, const uint8_t *buffer, unsigned slot)
{
    uint32_t hash = 2166136261u;
    for (unsigned i = 0; i < header.bytes; ++i)
        hash = (hash ^ buffer[i]) * 16777619u;
    header.hash = hash;
    const unsigned base = StackshotBase + slot * StackshotStride;
    const unsigned blocks = (header.bytes + StackshotBlock - 1) / StackshotBlock;
    if (!native_ufs_log_write(base + 1, blocks, buffer))
        return -1;
    const bool payloadSynced = native_ufs_log_sync();
    if (!native_ufs_log_write(base, 1, &header))
        return -3;
    const bool headerSynced = native_ufs_log_sync();
    return payloadSynced && headerSynced ? 0 : -4;
}

bool xy_stackshot_record(const StackshotControl &control)
{
    if (!native_ufs_log_write(StackshotControlBlock, 1, &control))
        return false;
    (void)native_ufs_log_sync();
    return true;
}

void xy_stackshot_tick(unsigned tick)
{
    const unsigned mode = xy_stackshot_mode();
    if (!mode)
        return;
    unsigned startup = 0;
    const bool early = PE_parse_boot_argn("xy-startup-log", &startup, sizeof(startup)) && startup == 1;
    const auto &ticks = mode == 2 ? UiStackshotTicks : (early ? StartupStackshotTicks : StackshotTicks);
    unsigned phase = 0;
    while (phase < 3 && ticks[phase] != tick)
        ++phase;
    if (phase == 3)
        return;

    static bool storageReady;
    alignas(StackshotBlock) static StackshotHeader header;
    alignas(StackshotBlock) static StackshotControl control;
    if (phase == 0) {
        bzero(&control, sizeof(control));
        memcpy(control.magic, "XSTCTRL4", sizeof(control.magic));
        control.run = mach_absolute_time();
        uint64_t first = 0, blocks = 0;
        const char *reason = nullptr;
        // The rolling logger usually opened the window during early boot.
        // native_ufs_log_open returns zero in that case; writes validate bounds.
        if (native_ufs_log_open)
            (void)native_ufs_log_open(&first, &blocks, &reason);
        storageReady = native_ufs_log_write && native_ufs_log_sync &&
            xy_stackshot_record(control);
        bzero(&header, sizeof(header));
        for (unsigned slot = 0; storageReady && slot < StackshotSlots; ++slot)
            storageReady = native_ufs_log_write(StackshotBase + slot * StackshotStride, 1, &header);
        kprintf("XGPU XSTACK491 START run=%llu ready=%u blocks=%llu reason=%s\n",
            control.run, storageReady, blocks, reason ? reason : "");
    }
    if (!storageReady)
        return;
    control.phases |= 1u << phase;
    (void)xy_stackshot_record(control);

    const unsigned captureCapacity = mode == 2 ? 2 * StackshotCapacity : StackshotCapacity;
    auto *buffer = static_cast<uint8_t *>(IOMallocData(captureCapacity));
    if (!buffer) {
        kprintf("XGPU XSTACK491 ALLOC phase=%u failed\n", phase);
        return;
    }
    const uint64_t flags = STACKSHOT_KCDATA_FORMAT | STACKSHOT_THREAD_WAITINFO |
        STACKSHOT_SAVE_LOADINFO | STACKSHOT_GET_DQ | STACKSHOT_TRYLOCK | STACKSHOT_NO_IO_STATS;
    constexpr int pid = -1;
    auto &attempt = control.attempts[phase];
    attempt.tick = mach_absolute_time();
    attempt.pid = pid;
    attempt.status = -1;
    attempt.persist = -6;
    (void)xy_stackshot_record(control);
    bzero(&header, sizeof(header));
    memcpy(header.magic, "XSTACK01", sizeof(header.magic));
    header.run = control.run;
    header.tick = attempt.tick;
    header.pid = static_cast<uint32_t>(pid);
    header.phase = phase;
    strlcpy(header.name, "system", sizeof(header.name));
    unsigned bytes = 0;
    const kern_return_t status = stack_snapshot_from_kernel(pid, buffer, captureCapacity,
        flags, 0, 0, &bytes);
    int persist = -5;
    if (status == KERN_SUCCESS && bytes >= 16 && bytes <= StackshotCapacity) {
        header.bytes = bytes;
        persist = xy_stackshot_persist(header, buffer, phase);
    }
    attempt.status = status;
    attempt.bytes = bytes;
    attempt.persist = persist;
    (void)xy_stackshot_record(control);
    kprintf("XGPU XSTACK491 RESULT phase=%u name=%s pid=%d status=%d bytes=%u persist=%d\n",
        phase, header.name, pid, status, bytes, persist);
    IOFreeData(buffer, captureCapacity);
}
}

static int xy_shot_write(unsigned slot)
{
    if (slot == 0 && xy_stackshot_mode()) return -7;
    if (!native_ufs_log_write || !native_ufs_log_sync) return -1;
    if (slot > 2u) return -6;
    const uint64_t va = xy_visible_gop();
    const uint64_t bytes = native_legacy_gop_bytes;
    if (!va || bytes != 18432000ull) return -2;
    const uint32_t width = native_legacy_gop_width ? native_legacy_gop_width : 1440u;
    const uint32_t height = native_legacy_gop_height ? native_legacy_gop_height : 3200u;
    if (width != 1440u || height != 3200u) return -3;
    static const unsigned scaleOf[3] = {1u, 2u, 4u};
    static const uint64_t headerBaseOf[3] = {2048ull, 6548ull, 7679ull};
    static const uint64_t pixelBaseOf[3] = {2049ull, 6549ull, 7680ull};
    const unsigned scale = scaleOf[slot];
    const uint64_t headerBase = headerBaseOf[slot];
    const uint64_t pixelBase = pixelBaseOf[slot];
    uint64_t first = 0, blocks = 0;
    const char *why = nullptr;
    if (native_ufs_log_open) (void)native_ufs_log_open(&first, &blocks, &why);

    XyShotHeader hdr = {};
    const char magic[8] = {'X', 'S', 'H', 'O', 'T', '0', '0', '1'};
    for (unsigned i = 0; i < 8; ++i) hdr.magic[i] = magic[i];
    hdr.tick = mach_absolute_time();
    hdr.width = width / scale;
    hdr.height = height / scale;
    hdr.stride = hdr.width * 4u;
    hdr.format = 0x42475241u;
    hdr.bytes = (uint64_t)hdr.stride * hdr.height;
    hdr.scale = scale;
    const uint64_t pixelBlocks = hdr.bytes / 4096ull;
    if (!native_ufs_log_write(headerBase, 1, &hdr)) return -4;

    struct FrameCopy {
        uint32_t *pixels;
        size_t bytes;
        ~FrameCopy() { if (pixels) IOFreeData(pixels, bytes); }
    } frame = {static_cast<uint32_t *>(IOMallocData(hdr.bytes)), static_cast<size_t>(hdr.bytes)};
    if (!frame.pixels || !native_legacy_sample_presented(frame.pixels, scale))
        return -8;

    static uint32_t bounce[8u * 1024u];
    for (uint64_t done = 0; done < pixelBlocks; done += 8ull) {
        const uint64_t n = (pixelBlocks - done) < 8ull ? (pixelBlocks - done) : 8ull;
        for (uint64_t b = 0; b < n; ++b) {
            for (unsigned k = 0; k < 1024u; ++k) {
                const uint64_t index = (done + b) * 1024ull + k;
                bounce[b * 1024u + k] = index < (hdr.bytes / 4ull) ? frame.pixels[index] : 0u;
            }
        }
        if (!native_ufs_log_write(pixelBase + done, (uint32_t)n, bounce)) return -5;
    }
    native_ufs_log_sync();
    return 0;
}

extern "C" int xuanyuan_shot_quarter(void)
{
    return xy_shot_write(2);
}

static uint32_t xy_scanout_hash(unsigned *nonblack, unsigned *minx, unsigned *miny, unsigned *maxx, unsigned *maxy)
{
    uint32_t hash = 2166136261u;
    unsigned nz = 0, x0 = 0xFFFFFFFFu, y0 = 0xFFFFFFFFu, x1 = 0, y1 = 0;
    const uint64_t va = xy_visible_gop();
    const uint32_t width = native_legacy_gop_width ? native_legacy_gop_width : 1440u;
    const uint32_t height = native_legacy_gop_height ? native_legacy_gop_height : 3200u;
    if (va && width && height) {
        const volatile uint32_t *src = (const volatile uint32_t *)(uintptr_t)va;
        for (unsigned gy = 0; gy < 64u; ++gy) {
            const uint32_t y = (uint32_t)(((uint64_t)height * (gy * 2u + 1u)) / 128u);
            for (unsigned gx = 0; gx < 64u; ++gx) {
                const uint32_t x = (uint32_t)(((uint64_t)width * (gx * 2u + 1u)) / 128u);
                const uint32_t v = src[(uint64_t)y * width + x];
                hash = (hash ^ (v & 0x00FFFFFFu)) * 16777619u;
                if ((v & 0x00FFFFFFu) != 0u) {
                    ++nz;
                    if (x < x0) x0 = x;
                    if (y < y0) y0 = y;
                    if (x > x1) x1 = x;
                    if (y > y1) y1 = y;
                }
            }
        }
    }
    *nonblack = nz;
    *minx = x0; *miny = y0; *maxx = x1; *maxy = y1;
    return hash;
}

extern "C" bool xuanyuan_desktop_fixture_swipe(void);

extern "C" int sm8750_smmu_configuration_take(uint32_t);
extern "C" int sm8750_smmu_configuration_give(uint32_t);
extern "C" volatile int native_gpu_addon_stage;
extern "C" volatile uint32_t native_ufs_extra_stream;
extern "C" uint8_t *native_ufs_extra_va;
extern "C" volatile uint32_t native_ufs_extra_uncached;
extern "C" volatile uint32_t native_ufs_extra_iova;
extern "C" volatile uint32_t native_ufs_extra_bytes;
extern "C" volatile uint64_t native_ufs_extra_phys;
extern "C" volatile uint32_t native_ufs_extra_atos[8];
extern "C" int native_ufs_extra_fault(uint32_t *);
extern "C" int xuanyuan_wifi_vfs_read(const char *path, uint8_t **data_out, uint32_t *size_out);
extern "C" int native_ufs_wifi_dma_prepare(uint32_t command);
extern "C" void native_ufs_wifi_dma_observe(void);
extern "C" int native_ufs_wifi_dma_failed(void);

#include <IOKit/IOLocks.h>
#include <sys/kern_control.h>
#include <sys/kern_control_private.h>
#include <sys/kpi_mbuf.h>
#include <sys/errno.h>
#if __has_include("nw_control_endpoint.h")
#include "nw_control_endpoint.h"
#else
#include "nw_control_endpoint_stub.h"
#endif
struct nw_lx_platform {
    uint64_t (*now_ms)(void);
    void (*sleep_ms)(unsigned int ms);
    void (*poll)(void);
    void (*log)(int level, const char *line);
    void (*halt)(void);
    void *(*alloc)(size_t n);
    void (*free)(void *p);
    void *(*dma_alloc)(size_t n, uint64_t *bus);
    void (*dma_free)(size_t n, void *p, uint64_t bus);
    uint64_t (*dma_map)(void *p, size_t n, int dir);
    void (*dma_sync)(uint64_t bus, size_t n, int dir);
    int (*fw_get)(const char *name, const uint8_t **data, size_t *size);
    uint64_t (*now_ns)(void);
    uint64_t (*boottime_ns)(void);
    void (*busy_delay_us)(unsigned int us);
    void (*preempt_disable)(void);
    void (*preempt_enable)(void);
};
struct nw_board {
    void *bar;
    size_t bar_len;
    uint16_t device_id, msi_cap;
    int irq_base;
    int (*cfg_read)(int off, int size, uint32_t *v);
    int (*cfg_write)(int off, int size, uint32_t v);
    int (*msi_target)(uint32_t *lo, uint32_t *hi, uint32_t *data);
    void *(*map_phys)(uint64_t pa, size_t n);
    unsigned diagnostics;
};
struct nw_wifi_stats { uint32_t stage, scans, frames, beacons, bss_seen; int last_err; };
struct nw_bss_info {
    uint8_t bssid[6]; uint8_t ssid_len; uint8_t ssid[32];
    uint32_t freq_mhz; int8_t signal_dbm; uint16_t caps, beacon_int; uint32_t age_ms;
    uint16_t ie_len; uint8_t ie[384];
};
typedef int (*nw_packet_reader)(void *context, size_t offset, void *destination, size_t length);
extern "C" {
void nw_wifi_set_platform(const struct nw_lx_platform *p);
int nw_wifi_control_transport_set(const struct nw_control_transport *transport);
int nw_wifi_control_attach(uint64_t *session);
int nw_wifi_control_receive(uint64_t session, size_t length, int (*reader)(void *, void *, size_t), void *context);
int nwk_nw_control_put(struct nw_control_builder *, unsigned, const void *, size_t);
int nw_wifi_start(const struct nw_lx_platform *p, const struct nw_board *b);
int nw_wifi_step(void);
size_t nw_wifi_diag_read(unsigned packet, size_t offset, uint8_t *out, size_t capacity);
void nw_wifi_irq_mode(int delivered);
int nw_wifi_scan(const uint8_t *ssid, size_t len);
int nw_wifi_bss_count(void);
int nw_wifi_bss_get(int i, struct nw_bss_info *out);
int xuanyuan_wifi_publish_net(void);
extern struct nw_wifi_stats nw_wifi_stats;
extern volatile uint64_t nw_wifi_where[4];
}

namespace {

#if defined(XY_ENABLE_BLUETOOTH)
static void btStartUartProbe();
#endif

class WifiMmio {
public:
    WifiMmio(uint64_t phys, uint64_t size) : size_(size) {
        desc_ = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
        if (desc_)
            map_ = desc_->map(kIOMapInhibitCache);
    }
    ~WifiMmio() {
        if (map_) map_->release();
        if (desc_) desc_->release();
    }
    bool ok() const { return map_ != nullptr; }
    void *va() const { return map_ ? reinterpret_cast<void *>(map_->getVirtualAddress()) : nullptr; }
    uint32_t rd(uint32_t off) const {
        if (!map_ || (off & 3u) || uint64_t(off) + 4u > size_) return 0xffffffffu;
        return *reinterpret_cast<const volatile uint32_t *>(map_->getVirtualAddress() + off);
    }
    void wr(uint32_t off, uint32_t val) const {
        if (!map_ || (off & 3u) || uint64_t(off) + 4u > size_) return;
        *reinterpret_cast<volatile uint32_t *>(map_->getVirtualAddress() + off) = val;
        __builtin_arm_dsb(0xf);
    }
    static uint32_t ioRead(void *ctx, uint32_t off) {
        return static_cast<WifiMmio *>(ctx)->rd(off);
    }
    static void ioWrite(void *ctx, uint32_t off, uint32_t val) {
        static_cast<WifiMmio *>(ctx)->wr(off, val);
    }
    static void ioDelay(void *, unsigned us) { IODelay(us); }

private:
    uint64_t size_ = 0;
    IOMemoryDescriptor *desc_ = nullptr;
    IOMemoryMap *map_ = nullptr;
};

static bool wifiWaitClear(const WifiMmio &m, uint32_t reg, uint32_t mask, unsigned tries, unsigned usStep) {
    for (unsigned i = 0; i < tries; ++i) {
        if ((m.rd(reg) & mask) == 0u) return true;
        IODelay(usStep);
    }
    return (m.rd(reg) & mask) == 0u;
}

static void wifiTlmmPin(const WifiMmio &tlmm, unsigned pin, uint32_t cfgVal, int outVal) {
    const uint32_t cfgOff = 0x1000u * pin;
    const uint32_t ioOff = cfgOff + 4u;
    const uint32_t cur = tlmm.rd(cfgOff);
    if (cur & (1u << 11)) {
        tlmm.wr(cfgOff, cur & ~(1u << 12));
    }
    if (outVal >= 0) tlmm.wr(ioOff, outVal ? 2u : 0u);
    tlmm.wr(cfgOff, cfgVal);
    if (outVal >= 0) tlmm.wr(ioOff, outVal ? 2u : 0u);
}

static int wifiSpmiWait(const WifiMmio &ch, uint32_t offBase) {
    for (unsigned n = 0; n < 100000u; ++n) {
        const uint32_t st = ch.rd(offBase + 8u);
        if (st & 1u) return (st & 0xeu) ? int(st & 0xeu) : 0;
    }
    return -1;
}

static int wifiSpmiRead8(const WifiMmio &obs, int apid, uint8_t reg, uint8_t *val) {
    const uint32_t base = 0x20u * uint32_t(apid);
    obs.wr(base, (1u << 27) | (uint32_t(reg) << 4));
    const int rc = wifiSpmiWait(obs, base);
    if (rc == 0) *val = uint8_t(obs.rd(base + 0x18u) & 0xffu);
    return rc;
}

static int wifiSpmiWrite8(const WifiMmio &chPage, uint8_t reg, uint8_t val) {
    chPage.wr(0x10u, val);
    chPage.wr(0x00u, uint32_t(reg) << 4);
    return wifiSpmiWait(chPage, 0u);
}

// Write-combining DMA safe helpers (strictly 32-bit aligned accesses, never DC ZVA or merged 64-bit stores)
static inline void wifiWcW32(uint8_t *base, uint32_t off, uint32_t val) {
    __asm__ volatile("str %w0, [%1]" : : "r"(val), "r"(base + off) : "memory");
}

static inline uint32_t wifiWcR32(const uint8_t *base, uint32_t off) {
    uint32_t val = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(val) : "r"(base + off) : "memory");
    return val;
}

static inline void wifiWcW64(uint8_t *base, uint32_t off, uint64_t val) {
    wifiWcW32(base, off, uint32_t(val));
    wifiWcW32(base, off + 4u, uint32_t(val >> 32));
}

static inline uint64_t wifiWcR64(const uint8_t *base, uint32_t off) {
    const uint64_t lo = wifiWcR32(base, off);
    const uint64_t hi = wifiWcR32(base, off + 4u);
    return lo | (hi << 32);
}

static void wifiDmaZero32(uint8_t *dst, uint32_t bytes) {
    uint32_t i = 0;
    for (; i + 4u <= bytes; i += 4u) wifiWcW32(dst, i, 0u);
    for (; i < bytes; ++i) dst[i] = 0u;
}

static void wifiDmaCopy32(uint8_t *dst, const uint8_t *src, uint32_t bytes) {
    uint32_t i = 0;
    for (; i + 4u <= bytes; i += 4u) {
        uint32_t w = 0;
        memcpy(&w, src + i, 4u);
        wifiWcW32(dst, i, w);
    }
    for (; i < bytes; ++i) dst[i] = src[i];
}

// Inline MhiBoot state machine (matching UniXNU-sheng MhiBoot)
enum {
    kMhiReglen = 0x00u, kMhiBhioff = 0x28u, kMhiBhieoff = 0x2cu, kMhiCtrl = 0x38u, kMhiStatus = 0x48u,
    kMhiCtrlReset = 1u << 1, kMhiStatusReady = 1u << 0, kMhiStatusSysErr = 1u << 2, kMhiStateShift = 8u,
    kBhiImgAddrLo = 0x08u, kBhiImgAddrHi = 0x0cu, kBhiImgSize = 0x10u, kBhiImgTxDb = 0x18u,
    kBhiIntVec = 0x20u, kBhiExecEnv = 0x28u, kBhiStatus = 0x2cu, kBhiErrCode = 0x30u,
    kBhieTxVecAddrLo = 0x2cu, kBhieTxVecAddrHi = 0x30u, kBhieTxVecSize = 0x34u, kBhieTxVecDb = 0x3cu, kBhieTxVecStatus = 0x44u,
    kMhiSeqMask = 0x3fffffffu, kMhiXferSuccess = 2u, kMhiXferError = 3u,
};
enum { kMhiStateReset = 0, kMhiStateReady = 1, kMhiStateM0 = 2, kMhiStateSysErr = 0xff };
enum { kMhiEePbl = 0, kMhiEeSbl = 1, kMhiEeAmss = 2, kMhiEeRddm = 3, kMhiEeWfw = 4, kMhiEeEdl = 6 };
enum {
    kMhiIdle, kMhiResetting, kMhiSblLoading, kMhiWaitReady, kMhiNeedContexts,
    kMhiWaitSbl, kMhiImageLoading, kMhiWaitMission, kMhiDone, kMhiFailed
};
enum {
    kMhiErrNone, kMhiErrLayout, kMhiErrNotPbl, kMhiErrBhi, kMhiErrBhie,
    kMhiErrSysErr, kMhiErrTimeout, kMhiErrState, kMhiErrRddm
};

struct MhiBootState {
    const WifiMmio *mhi;
    uint32_t space;
    uint32_t bhi, bhie, reglen;
    uint32_t phase, error, failed_phase, ee, state;
    uint32_t seq, errcode, last_status;
    uint64_t sbl_addr, table_addr;
    uint32_t sbl_size, table_size, msi_vector;
};

static uint32_t mhiFail(MhiBootState &m, uint32_t err) {
    m.failed_phase = m.phase;
    m.error = err;
    m.phase = kMhiFailed;
    return m.phase;
}

static uint32_t mhiEe(MhiBootState &m) { return m.ee = m.mhi->rd(m.bhi + kBhiExecEnv); }

static uint32_t mhiStartSbl(MhiBootState &m) {
    m.mhi->wr(m.bhi + kBhiIntVec, m.msi_vector);
    m.mhi->wr(m.bhi + kBhiImgAddrHi, uint32_t(m.sbl_addr >> 32));
    m.mhi->wr(m.bhi + kBhiImgAddrLo, uint32_t(m.sbl_addr));
    m.mhi->wr(m.bhi + kBhiImgSize, m.sbl_size);
    m.mhi->wr(m.bhi + kBhiImgTxDb, m.seq);
    m.phase = kMhiSblLoading;
    return m.phase;
}

static uint32_t mhiStartImage(MhiBootState &m) {
    m.seq = (m.seq + 1u) & kMhiSeqMask;
    if (!m.seq) m.seq = 1u;
    m.mhi->wr(m.bhie + kBhieTxVecAddrHi, uint32_t(m.table_addr >> 32));
    m.mhi->wr(m.bhie + kBhieTxVecAddrLo, uint32_t(m.table_addr));
    m.mhi->wr(m.bhie + kBhieTxVecSize, m.table_size);
    m.mhi->wr(m.bhie + kBhieTxVecDb, m.seq);
    m.phase = kMhiImageLoading;
    return m.phase;
}

static int mhiBootOpen(MhiBootState &m, const WifiMmio &mhi, uint32_t space) {
    memset(&m, 0, sizeof(m));
    m.mhi = &mhi;
    m.space = space;
    m.reglen = space ? space : mhi.rd(kMhiReglen);
    m.bhi = mhi.rd(kMhiBhioff);
    m.bhie = mhi.rd(kMhiBhieoff);
    const bool good = m.reglen >= 0x100u && m.reglen <= 0x100000u &&
        m.bhi >= 0x100u && m.bhi + kBhiErrCode + 4u <= m.reglen &&
        m.bhie >= 0x100u && m.bhie + kBhieTxVecStatus + 4u <= m.reglen &&
        !(m.bhi & 3u) && !(m.bhie & 3u);
    if (!good) { m.phase = kMhiFailed; m.error = kMhiErrLayout; return -1; }
    m.phase = kMhiIdle;
    return 0;
}

static uint32_t mhiBootBegin(MhiBootState &m, uint32_t msiVec, uint64_t sblAddr, uint32_t sblSize,
    uint64_t tblAddr, uint32_t tblSize, uint32_t seq) {
    if (m.phase != kMhiIdle) return mhiFail(m, kMhiErrState);
    m.msi_vector = msiVec;
    m.sbl_addr = sblAddr; m.sbl_size = sblSize;
    m.table_addr = tblAddr; m.table_size = tblSize;
    m.seq = seq & kMhiSeqMask;
    if (!m.seq) m.seq = 1u;
    const uint32_t ee = mhiEe(m);
    if (ee != kMhiEePbl && ee != kMhiEeEdl) return mhiFail(m, kMhiErrNotPbl);
    const uint32_t st = m.mhi->rd(kMhiStatus);
    m.state = (st >> kMhiStateShift) & 0xffu;
    m.mhi->wr(m.bhi + kBhiIntVec, msiVec);
    if ((st & kMhiStatusSysErr) || m.state == kMhiStateSysErr) {
        m.mhi->wr(kMhiCtrl, kMhiCtrlReset);
        m.phase = kMhiResetting;
        return m.phase;
    }
    return mhiStartSbl(m);
}

static uint32_t mhiBootStep(MhiBootState &m) {
    if (m.phase == kMhiIdle || m.phase == kMhiDone || m.phase == kMhiFailed || m.phase == kMhiNeedContexts)
        return m.phase;
    const uint32_t st = m.mhi->rd(kMhiStatus);
    if (st == 0xffffffffu) return m.phase;
    m.state = (st >> kMhiStateShift) & 0xffu;
    if (m.phase == kMhiResetting) {
        if (m.mhi->rd(kMhiCtrl) & kMhiCtrlReset) return m.phase;
        return mhiStartSbl(m);
    }
    const uint32_t ee = mhiEe(m);
    if (ee == kMhiEeRddm) return mhiFail(m, kMhiErrRddm);
    if ((st & kMhiStatusSysErr) || m.state == kMhiStateSysErr) return mhiFail(m, kMhiErrSysErr);
    switch (m.phase) {
    case kMhiSblLoading: {
        const uint32_t bhi = m.mhi->rd(m.bhi + kBhiStatus);
        m.last_status = bhi;
        if (bhi == 0xffffffffu) return m.phase;
        if ((bhi >> 30) == kMhiXferError) { m.errcode = m.mhi->rd(m.bhi + kBhiErrCode); return mhiFail(m, kMhiErrBhi); }
        if ((bhi >> 30) != kMhiXferSuccess) return m.phase;
        m.phase = kMhiWaitReady;
        return mhiBootStep(m);
    }
    case kMhiWaitReady:
        if ((m.mhi->rd(kMhiCtrl) & kMhiCtrlReset) || !(st & kMhiStatusReady)) return m.phase;
        m.phase = kMhiNeedContexts;
        return m.phase;
    case kMhiWaitSbl:
        if (ee == kMhiEeAmss || ee == kMhiEeWfw) { m.phase = kMhiDone; return m.phase; }
        if (ee != kMhiEeSbl) return m.phase;
        return mhiStartImage(m);
    case kMhiImageLoading: {
        const uint32_t tx = m.mhi->rd(m.bhie + kBhieTxVecStatus);
        m.last_status = tx;
        if ((tx & kMhiSeqMask) != m.seq) return m.phase;
        if ((tx >> 30) == kMhiXferError) return mhiFail(m, kMhiErrBhie);
        if ((tx >> 30) != kMhiXferSuccess) return m.phase;
        m.phase = kMhiWaitMission;
        return mhiBootStep(m);
    }
    case kMhiWaitMission:
        if (ee == kMhiEeAmss || ee == kMhiEeWfw) m.phase = kMhiDone;
        return m.phase;
    default:
        return m.phase;
    }
}

static uint32_t mhiBootContextsDone(MhiBootState &m) {
    if (m.phase != kMhiNeedContexts) return mhiFail(m, kMhiErrState);
    m.mhi->wr(kMhiCtrl, (m.mhi->rd(kMhiCtrl) & ~(0xffu << kMhiStateShift) & ~kMhiCtrlReset) |
        (uint32_t(kMhiStateM0) << kMhiStateShift));
    m.phase = kMhiWaitSbl;
    return mhiBootStep(m);
}

static void wifiProgramContexts(const WifiMmio &mhi, uint32_t mapSz, uint8_t *ctxVa, uint64_t ctxPa) {
    constexpr uint32_t kCtx = 44u, kChannels = 128u, kEventRings = 2u, kElement = 16u;
    static const uint32_t evLen[kEventRings] = { 32u * kElement, 256u * kElement };
    const uint32_t evOff = kChannels * kCtx;
    const uint32_t cmdOff = evOff + kEventRings * kCtx;
    uint32_t cur = (cmdOff + kCtx + 4095u) & ~4095u;
    uint64_t evBase[kEventRings] = {};
    for (uint32_t i = 0; i < kEventRings; ++i) {
        const uint32_t at = evOff + i * kCtx;
        evBase[i] = ctxPa + cur;
        wifiWcW32(ctxVa, at, i == 0 ? 0u : (1u << 16));
        wifiWcW32(ctxVa, at + 4u, 1u);
        wifiWcW32(ctxVa, at + 8u, i + 1u);
        wifiWcW64(ctxVa, at + 12u, evBase[i]);
        wifiWcW64(ctxVa, at + 20u, evLen[i]);
        wifiWcW64(ctxVa, at + 28u, evBase[i]);
        wifiWcW64(ctxVa, at + 36u, evBase[i] + evLen[i] - kElement);
        cur += evLen[i];
    }
    const uint64_t cmdBase = ctxPa + cur;
    wifiWcW64(ctxVa, cmdOff + 12u, cmdBase);
    wifiWcW64(ctxVa, cmdOff + 20u, 8u * kElement);
    wifiWcW64(ctxVa, cmdOff + 28u, cmdBase);
    wifiWcW64(ctxVa, cmdOff + 36u, cmdBase);
    __builtin_arm_dsb(0xf);

    mhi.wr(0x58u, uint32_t(ctxPa));
    mhi.wr(0x5cu, uint32_t(ctxPa >> 32));
    mhi.wr(0x60u, uint32_t(ctxPa + evOff));
    mhi.wr(0x64u, uint32_t((ctxPa + evOff) >> 32));
    mhi.wr(0x68u, uint32_t(ctxPa + cmdOff));
    mhi.wr(0x6cu, uint32_t((ctxPa + cmdOff) >> 32));
    mhi.wr(0x80u, 0u); mhi.wr(0x84u, 0u); mhi.wr(0x88u, 0xffffffffu); mhi.wr(0x8cu, 0u);
    mhi.wr(0x98u, 0u); mhi.wr(0x9cu, 0u); mhi.wr(0xa0u, 0xffffffffu); mhi.wr(0xa4u, 0u);
    mhi.wr(0x10u, (mhi.rd(0x10u) & ~0xffff0000u) | (kEventRings << 16));
    const uint32_t erdb = mhi.rd(0x20u);
    for (uint32_t i = 0; i < kEventRings && erdb + 8u * kEventRings <= mapSz; ++i) {
        const uint64_t tail = evBase[i] + evLen[i] - kElement;
        mhi.wr(erdb + 8u * i, uint32_t(tail));
        mhi.wr(erdb + 8u * i + 4u, uint32_t(tail >> 32));
    }
}

static unsigned wifiEventsAck(const WifiMmio &mhi, const uint8_t *ctxVa) {
    constexpr uint32_t kCtx = 44u, kChannels = 128u, kEventRings = 2u, kElement = 16u;
    static uint64_t acked[kEventRings] = {};
    const uint32_t erdb = mhi.rd(0x20u);
    unsigned moved = 0u;
    for (unsigned r = 0; r < kEventRings; ++r) {
        const uint8_t *c = ctxVa + (kChannels + r) * kCtx;
        const uint64_t base = wifiWcR64(c, 12u);
        const uint64_t len = wifiWcR64(c, 20u);
        const uint64_t rp = wifiWcR64(c, 28u);
        if (rp == acked[r] || rp < base || rp >= base + len) continue;
        acked[r] = rp;
        const uint64_t wp = (rp == base) ? (base + len - kElement) : (rp - kElement);
        wifiWcW64(const_cast<uint8_t *>(c), 36u, wp);
        __builtin_arm_dsb(0xf);
        mhi.wr(erdb + 8u * r, uint32_t(wp));
        mhi.wr(erdb + 8u * r + 4u, uint32_t(wp >> 32));
        ++moved;
    }
    return moved;
}


static constexpr unsigned kWifiArenaBlocks = 16384u;
struct WifiArena {
    struct Block { uint32_t off, size; bool used; };
    uint8_t *va = nullptr;
    uint64_t iova = 0;
    size_t bytes = 0;
    Block *blocks = nullptr;
    unsigned count = 0;
    size_t used = 0, peak = 0;
    unsigned failures = 0;
};
static WifiArena gWifiArena;
static WifiMmio *gWifiDrv2 = nullptr;
static WifiMmio *gWifiTlmm = nullptr;
static WifiMmio *gWifiDbi = nullptr;
static WifiMmio *gWifiParf = nullptr;
static WifiMmio *gWifiMhi = nullptr;
struct WifiOlRail { const char *name; uint32_t addr, minMv, maxMv, votedMv; };
static WifiOlRail gWifiOlRails[4] = {
    {"smpf5", 0u,  952u, 1000u,  952u},
    {"smpd4", 0u,  952u, 1036u,  952u},
    {"smpg3", 0u, 1900u, 2000u, 1900u},
    {"smpi7", 0u, 1340u, 1340u, 1340u},
};
static WifiMmio *gWifiConf = nullptr;
static uint32_t gWifiPcieCap = 0, gWifiMsiCap = 0;
static uint32_t gWifiMsiSinkIova = 0;
struct WifiRasDes {
    uint32_t at = 0;
    uint32_t on = 0;
    uint32_t start[11] = {};
};
static const uint16_t kWifiRasCodes[11] = {
    0x0701u, 0x0700u, 0x0707u, 0x0706u,
    0x070cu, 0x070bu, 0x0712u, 0x0711u,
    0x0303u, 0x0304u, 0x0305u,
};
static WifiRasDes *gWifiRasRc = nullptr, *gWifiRasEp = nullptr;

static uint32_t wifiRasFind(WifiMmio *mmio) {
    if (!mmio || !mmio->ok()) return 0u;
    if ((mmio->rd(0u) & 0xffffu) != 0x17cbu) return 0u;
    uint32_t at = 0x100u;
    for (unsigned guard = 0u; at >= 0x100u && at + 0x10u <= 0x1000u && !(at & 3u) && guard < 48u; ++guard) {
        const uint32_t h = mmio->rd(at);
        if (h == 0u || h == 0xffffffffu) return 0u;
        if ((h & 0xffffu) == 0x000bu) {
            const uint32_t v = mmio->rd(at + 4u);
            if ((v & 0xffffu) == 2u && ((v >> 16) & 0xfu) == 4u) return at;
        }
        at = (h >> 20) & 0xffcu;
    }
    return 0u;
}

static void wifiRasArm(WifiMmio *mmio, WifiRasDes &r) {
    r = {};
    r.at = wifiRasFind(mmio);
    if (!r.at) return;
    for (unsigned i = 0u; i < 11u; ++i) {
        const uint32_t sel = uint32_t(kWifiRasCodes[i]) << 16;
        mmio->wr(r.at + 0x08u, sel | (3u << 2));
        if (mmio->rd(r.at + 0x08u) & (1u << 7)) r.on |= (1u << i);
        r.start[i] = mmio->rd(r.at + 0x0cu);
    }
}

static void wifiRasLog(const char *tag, WifiMmio *mmio, const WifiRasDes *r) {
    if (!mmio || !mmio->ok() || !r || !r->at) return;
    uint32_t d[11] = {};
    for (unsigned i = 0u; i < 11u; ++i) {
        if (!((r->on >> i) & 1u)) continue;
        const uint32_t sel = uint32_t(kWifiRasCodes[i]) << 16;
        mmio->wr(r->at + 0x08u, sel);
        d[i] = mmio->rd(r->at + 0x0cu) - r->start[i];
    }
    kprintf("XGPU XWIFI %s on=%x tx=%u/%u/%u/%u rx=%u/%u/%u/%u err=%u/%u/%u\n",
        tag, r->on, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9], d[10]);
}
static constexpr unsigned kMaxWifiProbeChannels = 512u;
static uint32_t gWifiProbeChannels[kMaxWifiProbeChannels];
static volatile int gWifiProbeChannelCount = -1;
static volatile int gWifiScanResult = -1;
static volatile uint32_t gWifiAthLogs = 0;
static uint64_t gWifiStartMs = 0;
static volatile uint64_t gWifiCtrlGen = 0;

static void wifiLogDiagChunk(unsigned &packet, size_t &offset) {
    uint8_t bytes[48];
    size_t count = nw_wifi_diag_read(packet, offset, bytes, sizeof(bytes));
    if (!count && offset) {
        ++packet;
        offset = 0;
        count = nw_wifi_diag_read(packet, offset, bytes, sizeof(bytes));
    }
    if (!count) return;
    static constexpr char hex[] = "0123456789abcdef";
    char line[2u * sizeof(bytes) + 1u];
    for (size_t i = 0; i < count; ++i) {
        line[2u * i] = hex[bytes[i] >> 4];
        line[2u * i + 1u] = hex[bytes[i] & 0x0fu];
    }
    line[2u * count] = '\0';
    kprintf("XGPU XWIFI FW_DIAG packet=%u offset=%zu bytes=%s\n", packet, offset, line);
    offset += count;
}

static int wifiReadProbeChannels(const struct nw_control_view &view) {
    size_t length = 0;
    const auto *bytes = static_cast<const uint8_t *>(
        nw_control_get(&view, NW_CONTROL_ATTR_CHANNELS, &length));
    constexpr size_t kChannelRecordBytes = 4u * sizeof(uint32_t);
    // The wire format carries cfg80211 flags, including DISABLED and NO_20MHZ.
    constexpr uint32_t kExcludedFlags = (1u << 0) | (1u << 11);
    if (!bytes || length % kChannelRecordBytes != 0u ||
        length / kChannelRecordBytes > kMaxWifiProbeChannels) return 0;

    unsigned count = 0;
    // Scan 5 GHz first, then 2.4 GHz, retaining the driver's order within each group.
    for (unsigned group = 0; group < 2u; ++group) {
        for (size_t offset = 0; offset < length; offset += kChannelRecordBytes) {
            uint32_t frequency, flags;
            memcpy(&frequency, bytes + offset, sizeof(frequency));
            memcpy(&flags, bytes + offset + sizeof(frequency), sizeof(flags));
            if (frequency == 0u || (flags & kExcludedFlags)) continue;
            if ((frequency >= 5000u) != (group == 0u)) continue;
            gWifiProbeChannels[count++] = frequency;
        }
    }
    return int(count);
}

static int wifiCtrlReader(void *ctx, void *dst, size_t len) {
    memcpy(dst, ctx, len);
    return 0;
}

static uint32_t wifiNextCtrlSequence() {
    static uint32_t sequence;
    uint32_t next = __atomic_add_fetch(&sequence, 1u, __ATOMIC_RELAXED);
    if (!next)
        next = __atomic_add_fetch(&sequence, 1u, __ATOMIC_RELAXED);
    return next;
}

static void wifiForwardScanRequest(const struct nw_control_view &event) {
    size_t ssidLength = 0;
    const void *ssid = nw_control_get(&event, NW_CONTROL_ATTR_SSID, &ssidLength);
    size_t frequencyBytes = 0;
    const void *frequencies = nw_control_get(&event, NW_CONTROL_ATTR_SCAN_FREQUENCIES,
                                             &frequencyBytes);
    // Peach enables the scan RX rings and listens for beacons when no
    // SSID attribute is present. Keep directed requests as active scans.
    uint8_t scanSsid[33] = {};
    if (ssidLength >= sizeof(scanSsid) || frequencyBytes % sizeof(uint32_t)) {
        kprintf("XGPU XWIFI IF_SCAN_SUBMIT rc=%d ssid-bytes=%zu channel-bytes=%zu\n",
            int(NW_CONTROL_INVALID), ssidLength, frequencyBytes);
        return;
    }
    scanSsid[0] = static_cast<uint8_t>(ssidLength);
    if (ssidLength)
        memcpy(scanSsid + 1, ssid, ssidLength);

    uint8_t message[512];
    struct nw_control_builder builder = {};
    const auto &header = event.header;
    int rc = nw_control_begin(&builder, message, sizeof(message), NW_CONTROL_REQUEST,
        NW_CONTROL_SCAN, wifiNextCtrlSequence(), header.session, header.generation, NW_CONTROL_OK);
    if (!rc && ssidLength)
        rc = nwk_nw_control_put(&builder, NW_CONTROL_ATTR_SCAN_SSIDS, scanSsid, sizeof(scanSsid));
    if (!rc && frequencyBytes)
        rc = nwk_nw_control_put(&builder, NW_CONTROL_ATTR_SCAN_FREQUENCIES, frequencies, frequencyBytes);
    if (!rc)
        rc = nw_wifi_control_receive(header.session, builder.length, wifiCtrlReader, message);
    kprintf("XGPU XWIFI IF_SCAN_SUBMIT rc=%d channels=%zu directed=%u\n",
        rc, frequencyBytes / sizeof(uint32_t), unsigned(ssidLength != 0));
}

static int wifiCtrlSend(void *, uint64_t, const void *bytes, size_t length) {
    struct nw_control_view view = {};
    if (nw_control_decode(bytes, length, &view) != 0) return 0;
    const struct nw_control_header &hdr = view.header;
    if (hdr.kind == NW_CONTROL_REPLY && hdr.operation == NW_CONTROL_INFO) {
        kprintf("XGPU XWIFI CTRL_INFO status=%d gen=%llu\n", hdr.status, (unsigned long long)hdr.generation);
        if (hdr.status == NW_CONTROL_OK && hdr.generation != 0ull)
            __atomic_store_n(&gWifiCtrlGen, hdr.generation, __ATOMIC_RELEASE);
    } else if (hdr.kind == NW_CONTROL_REPLY && hdr.operation == NW_CONTROL_GET_CHANNELS) {
        const int count = hdr.status == NW_CONTROL_OK ? wifiReadProbeChannels(view) : 0;
        kprintf("XGPU XWIFI CTRL_CHANNELS status=%d allowed=%d\n", hdr.status, count);
        __atomic_store_n(&gWifiProbeChannelCount, count, __ATOMIC_RELEASE);
    } else if (hdr.kind == NW_CONTROL_REPLY && hdr.operation == NW_CONTROL_SCAN) {
        kprintf("XGPU XWIFI CTRL_SCAN_REP status=%d gen=%llu\n", hdr.status, (unsigned long long)hdr.generation);
        if (hdr.status != NW_CONTROL_OK)
            __atomic_store_n(&gWifiScanResult, hdr.status, __ATOMIC_RELEASE);
    } else if (hdr.kind == NW_CONTROL_EVENT && hdr.operation == NW_CONTROL_SCAN_REQUEST) {
        // Queue the command back to cfg80211 while the event's attributes are valid.
        wifiForwardScanRequest(view);
    } else if (hdr.kind == NW_CONTROL_EVENT && hdr.operation == NW_CONTROL_SCAN_DONE) {
        __atomic_store_n(&gWifiScanResult, hdr.status, __ATOMIC_RELEASE);
        kprintf("XGPU XWIFI CTRL_SCAN_DONE status=%d\n", hdr.status);
    }
    return 0;
}

static void wifiCtrlWake(void *) {}

struct ControlClient {uint64_t session; uint32_t unit;};
kern_ctl_ref gControlRef;
IOLock *gControlLock;
ControlClient *gControlClient;
errno_t controlError(int status) {
    switch (status) {
        case NW_CONTROL_OK: return 0;
        case NW_CONTROL_INVALID: return EINVAL;
        case NW_CONTROL_BUSY: return EWOULDBLOCK;
        case NW_CONTROL_NOT_READY: return ENXIO;
        case NW_CONTROL_AUTH_FAILED: return EACCES;
        case NW_CONTROL_TIMED_OUT: return ETIMEDOUT;
        case NW_CONTROL_UNSUPPORTED: return EOPNOTSUPP;
        case NW_CONTROL_NO_MEMORY: return ENOBUFS;
        case NW_CONTROL_NOT_FOUND: return ENOENT;
        case NW_CONTROL_STALE: return ESTALE;
        default: return EIO;
    }
}
errno_t controlConnect(kern_ctl_ref, sockaddr_ctl *address, void **information) {
    auto *owner = static_cast<ControlClient *>(IOMalloc(sizeof(ControlClient)));
    if (!owner) return ENOMEM;
    const int status = nw_wifi_control_attach(&owner->session);
    if (status) {IOFree(owner, sizeof(*owner)); return controlError(status);}
    owner->unit = address->sc_unit;
    IOLockLock(gControlLock); gControlClient = owner; IOLockUnlock(gControlLock);
    *information = owner;
    kprintf("XGPU XWIFI SUPPLICANT attached session=%llu\n",
        static_cast<unsigned long long>(owner->session));
    return 0;
}
errno_t controlDisconnect(kern_ctl_ref, uint32_t, void *information) {
    // XNU invokes disconnect after a failed connect, with no client context.
    if (!information) return 0;
    auto *owner = static_cast<ControlClient *>(information);
    nw_wifi_control_detach(owner->session);
    IOLockLock(gControlLock); if (gControlClient == owner) gControlClient = nullptr; IOLockUnlock(gControlLock);
    IOFree(owner, sizeof(*owner));
    kprintf("XGPU XWIFI SUPPLICANT detached\n");
    return 0;
}
int controlReadMbuf(void *source, void *destination, size_t length) {
    return mbuf_copydata(static_cast<mbuf_t>(source), 0, length, destination);
}
errno_t controlReceive(kern_ctl_ref, uint32_t, void *information, mbuf_t packet, int) {
    auto *owner = static_cast<ControlClient *>(information);
    const int status = nw_wifi_control_receive(owner->session, mbuf_pkthdr_len(packet), controlReadMbuf, packet);
    mbuf_freem(packet); return controlError(status);
}
void controlReceived(kern_ctl_ref, uint32_t, void *information, int) {
    nw_wifi_control_writable(static_cast<ControlClient *>(information)->session);
}
errno_t controlGetOption(kern_ctl_ref, uint32_t, void *information, int option, void *bytes, size_t *length) {
    if (option != NW_CONTROL_GET_SESSION) return ENOPROTOOPT;
    if (!length) return EINVAL;
    if (!bytes || *length < sizeof(uint64_t)) {*length = sizeof(uint64_t); return EMSGSIZE;}
    const uint64_t session = static_cast<ControlClient *>(information)->session;
    memcpy(bytes, &session, sizeof(session)); *length = sizeof(session); return 0;
}
int controlSend(void *, uint64_t session, const void *bytes, size_t length) {
    if (!gControlRef) return wifiCtrlSend(nullptr, session, bytes, length);
    IOLockLock(gControlLock);
    const bool active = gControlClient && gControlClient->session == session;
    const uint32_t unit = active ? gControlClient->unit : 0;
    IOLockUnlock(gControlLock);
    if (!active) return NW_CONTROL_SEND_CLOSED;
    // No adapter lock is held while the socket layer takes its own locks.
    const errno_t result = ctl_enqueuedata(gControlRef, unit, const_cast<void *>(bytes), length, CTL_DATA_EOR);
    if (!result) {
        struct nw_control_view view = {};
        if (!nw_control_decode(bytes, length, &view)) {
            const auto &h = view.header;
            if ((h.kind == NW_CONTROL_REPLY && (h.operation == NW_CONTROL_AUTHENTICATE ||
                h.operation == NW_CONTROL_ASSOCIATE || h.operation == NW_CONTROL_SET_PORT ||
                h.operation == NW_CONTROL_SET_KEY)) || (h.kind == NW_CONTROL_EVENT &&
                (h.operation == NW_CONTROL_SCAN_DONE || h.operation == NW_CONTROL_DISCONNECTED))) {
                kprintf("XGPU XWIFI AUTH kind=%u op=%u status=%u\n", h.kind, h.operation, h.status);
            }
        }
        return NW_CONTROL_SEND_OK;
    }
    if (result == ENOBUFS || result == EWOULDBLOCK) return NW_CONTROL_SEND_AGAIN;
    return NW_CONTROL_SEND_CLOSED;
}
// The board worker polls while this endpoint is active.
void controlWake(void *) {}
const nw_control_transport gWifiSystemControlTransport{nullptr, controlSend, controlWake};
int controlStart(bool transportBound = false) {
    if (gControlRef) return 0;
    if (!gControlLock) gControlLock = IOLockAlloc();
    if (!gControlLock) return ENOMEM;
    kern_ctl_reg registration{};
    snprintf(registration.ctl_name, sizeof(registration.ctl_name), "%s", NW_CONTROL_NAME);
    registration.ctl_flags = CTL_FLAG_PRIVILEGED | CTL_FLAG_REG_EXTENDED;
    registration.ctl_sendsize = 256 * 1024; registration.ctl_recvsize = 512 * 1024;
    registration.ctl_connect = controlConnect; registration.ctl_disconnect = controlDisconnect;
    registration.ctl_send = controlReceive; registration.ctl_getopt = controlGetOption; registration.ctl_rcvd = controlReceived;
    const errno_t result = ctl_register(&registration, &gControlRef);
    if (result) return result;
    const int status = transportBound ? NW_CONTROL_OK : nw_wifi_control_transport_set(&gWifiSystemControlTransport);
    if (status) {ctl_deregister(gControlRef); gControlRef = nullptr; return controlError(status);}
    return 0;
}


static int wifiSendCtrlReq(uint16_t op, uint64_t session, uint64_t gen,
                           uint32_t frequency = 0u) {
    uint8_t msg[NW_CONTROL_HEADER_SIZE + 8u];
    struct nw_control_builder builder = {};
    int rc = nw_control_begin(&builder, msg, sizeof(msg), NW_CONTROL_REQUEST,
                              op, wifiNextCtrlSequence(), session, gen, NW_CONTROL_OK);
    // One channel per passive request keeps the firmware from choosing a dual-radio scan.
    if (rc == 0 && op == NW_CONTROL_SCAN)
        rc = nw_control_put_u32(&builder, NW_CONTROL_ATTR_SCAN_FREQUENCIES, frequency);
    if (rc != 0) return rc;
    return nw_wifi_control_receive(session, builder.length, wifiCtrlReader, msg);
}

static unsigned wifiScanBand(uint32_t freqMHz) {
    if (freqMHz >= 2400u && freqMHz < 2500u) return 0u;
    if (freqMHz >= 4900u && freqMHz < 5925u) return 1u;
    if (freqMHz >= 5925u && freqMHz <= 7125u) return 2u;
    return 3u;
}

static uint32_t gWifiQmiReady;
static uint64_t gWifiHtcResources;

static void wifiClearStartupEvidence()
{
    __atomic_store_n(&gWifiQmiReady, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifiHtcResources, 0u, __ATOMIC_RELEASE);
}

static void wifiRecordStartupEvidence(const char *line)
{
    constexpr char QmiReady[] = "qmi: FW_READY";
    if (!strncmp(line, QmiReady, sizeof(QmiReady) - 1) &&
        (line[sizeof(QmiReady) - 1] == '\0' || line[sizeof(QmiReady) - 1] == '\n'))
        __atomic_store_n(&gWifiQmiReady, 1u, __ATOMIC_RELEASE);

    constexpr char HtcReady[] = "htc: target credits=";
    unsigned credits, bytes;
    if (!strncmp(line, HtcReady, sizeof(HtcReady) - 1) &&
        sscanf(line + sizeof(HtcReady) - 1, "%u size=%u", &credits, &bytes) == 2 && credits && bytes)
        __atomic_store_n(&gWifiHtcResources, (uint64_t(credits) << 32) | bytes, __ATOMIC_RELEASE);
}

static int wifiLogScanBss() {
    const uint64_t htc = __atomic_load_n(&gWifiHtcResources, __ATOMIC_ACQUIRE);
    if (htc && __atomic_load_n(&gWifiQmiReady, __ATOMIC_ACQUIRE) && nw_wifi_stats.stage >= 4u)
        kprintf("XGPU XWIFI DMA_STARTUP qmi_ready=1 htc_credits=%u htc_size=%u\n",
                uint32_t(htc >> 32), uint32_t(htc));
    const int count = nw_wifi_bss_count();
    kprintf("XGPU XWIFI SCAN_DONE scans=%u count=%d bss_seen=%u err=%d\n",
        nw_wifi_stats.scans, count, nw_wifi_stats.bss_seen, nw_wifi_stats.last_err);
    constexpr unsigned kBssLogsPerBand = 8u;
    constexpr const char *kBandLabels[] = {"2.4GHz", "5GHz", "6GHz", "other"};
    struct ScanBand {
        unsigned count;
        uint32_t peakFreq;
        int peakSignal;
    } bands[sizeof(kBandLabels) / sizeof(kBandLabels[0])] = {};
    for (int i = 0; i < count; ++i) {
        struct nw_bss_info bss = {};
        if (nw_wifi_bss_get(i, &bss) != 0) continue;
        ScanBand &band = bands[wifiScanBand(bss.freq_mhz)];
        ++band.count;
        if (band.count == 1u || bss.signal_dbm > band.peakSignal) {
            band.peakFreq = bss.freq_mhz;
            band.peakSignal = bss.signal_dbm;
        }
        if (band.count > kBssLogsPerBand) continue;
        char ssid[33];
        const unsigned length = bss.ssid_len < sizeof(bss.ssid) ? bss.ssid_len : sizeof(bss.ssid);
        memcpy(ssid, bss.ssid, length);
        ssid[length] = '\0';
        kprintf("XGPU XWIFI BSS #%d bssid=%02x:%02x:%02x:%02x:%02x:%02x freq=%u rssi=%d caps=%04x ssid=%s\n",
            i, bss.bssid[0], bss.bssid[1], bss.bssid[2], bss.bssid[3], bss.bssid[4], bss.bssid[5],
            bss.freq_mhz, int(bss.signal_dbm), bss.caps, ssid);
    }
    kprintf("XGPU XWIFI BSS_BANDS 2G=%u 5G=%u 6G=%u other=%u\n",
        bands[0].count, bands[1].count, bands[2].count, bands[3].count);
    for (unsigned i = 0; i < sizeof(kBandLabels) / sizeof(kBandLabels[0]); ++i) {
        const ScanBand &band = bands[i];
        if (band.count == 0u) continue;
        kprintf("XGPU XWIFI BSS_BAND_PEAK band=%s freq=%u rssi=%d\n",
            kBandLabels[i], band.peakFreq, band.peakSignal);
    }
    return count;
}

static uint64_t wifiNowNs(void) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}
static uint64_t wifiNowMs(void) { return wifiNowNs() / 1000000ull; }
static void wifiSleepMs(unsigned int ms) { IOSleep(ms); }
static void wifiBusyDelayUs(unsigned int us) { IODelay(us); }
static void wifiPlatPoll(void) {}
static void wifiPlatHalt(void) {
    kprintf("XGPU XWIFI HALT called (staying alive)\n");
    IOSleep(1000);
}

static bool wifiHasSubstr(const char *s, const char *sub) {
    if (!s || !sub || !*sub) return false;
    for (; *s; ++s) {
        const char *a = s, *b = sub;
        while (*a && *b && *a == *b) { ++a; ++b; }
        if (!*b) return true;
    }
    return false;
}

static void wifiOlCpr(const char *line) {
    if (!line) return;
    const char *at = nullptr;
    for (const char *p = line; *p; ++p) {
        if (!strncmp(p, "ol cpr: ", 8)) { at = p + 8; break; }
    }
    if (!at) return;
    char pin[32];
    size_t n = 0;
    while (at[n] && at[n] != ' ' && n < sizeof(pin) - 1u) { pin[n] = at[n]; ++n; }
    pin[n] = '\0';
    const char *w = nullptr;
    for (const char *p = at + n; *p; ++p) {
        if (!strncmp(p, " wake ", 6)) { w = p + 6; break; }
    }
    if (!w) return;
    uint32_t mv = 0u;
    while (*w >= '0' && *w <= '9') { mv = mv * 10u + uint32_t(*w - '0'); ++w; }
    if (mv > 5000u) mv /= 1000u;
    if (mv == 0u) return;

    const char *railName = nullptr;
    if (!strcmp(pin, "VDDD_AON_0P9") || !strcmp(pin, "VDDA_RFA_0P9") ||
        !strcmp(pin, "VDDD_WLCX_0P9") || !strcmp(pin, "VDDD_BTCX_0P9") ||
        !strcmp(pin, "VDDD_BTCMX_0P9")) {
        railName = "smpf5";
    } else if (!strcmp(pin, "VDDD_WLMX_0P9")) {
        railName = "smpd4";
    } else if (!strcmp(pin, "VDDA_RFA_1P9")) {
        railName = "smpg3";
    } else if (!strcmp(pin, "VDDA_RFA_1P3") || !strcmp(pin, "VDDA_PCIE_1P2") ||
               !strcmp(pin, "VDDA_PCIE_0P9")) {
        railName = "smpi7";
    }
    if (!railName) return;

    for (auto &ol : gWifiOlRails) {
        if (strcmp(ol.name, railName) != 0) continue;
        const uint32_t cprMv = (((mv + 3u) & ~3u) + 14u + 3u) & ~3u;
        const uint32_t want = cprMv > ol.maxMv ? ol.maxMv : cprMv;
        if (want > ol.minMv && want > ol.votedMv && gWifiDrv2 && ol.addr) {
            const Sm8750RpmhIo io = {gWifiDrv2, WifiMmio::ioRead, WifiMmio::ioWrite, WifiMmio::ioDelay};
            const Sm8750RpmhCmd cmds[3] = {{ol.addr + 0u, want}, {ol.addr + 8u, 7u}, {ol.addr + 4u, 1u}};
            Sm8750RpmhResult res = {};
            const int wrc = Sm8750RpmhWriteActive(&io, cmds, 3u, 7u, &res);
            if (wrc == Sm8750RpmhOk) ol.votedMv = want;
            kprintf("XGPU XWIFI OLCPR pin=%s rail=%s want=%u rc=%d\n", pin, ol.name, want, wrc);
        }
        break;
    }
}

static void wifiLogLink(const char *tag) {
    const uint32_t lnk = gWifiDbi ? gWifiDbi->rd(0x80u) : 0xffffffffu;
    const uint32_t ltssm = gWifiDbi ? (gWifiDbi->rd(0x728u) & 0x3fu) : 0xffffffffu;
    const uint32_t dbg1 = gWifiDbi ? gWifiDbi->rd(0x72cu) : 0xffffffffu;
    const uint32_t epLnk = (gWifiConf && gWifiPcieCap) ? gWifiConf->rd(gWifiPcieCap + 0x10u) : 0xffffffffu;
    kprintf("XGPU XWIFI LINK_CHK tag=%s lnk=%x ltssm=%x dbg1=%x ep_lnk=%x\n",
        tag ? tag : "?", lnk, ltssm, dbg1, epLnk);
}

static void wifiLogMhiBar(const char *tag) {
    if (!gWifiMhi || !gWifiMhi->ok()) return;
    kprintf("XGPU XWIFI MHI_BAR tag=%s status=%08x ctrl=%08x ee=%08x bhi_sta=%08x bhi_err=%08x\n",
        tag ? tag : "?",
        gWifiMhi->rd(0x48u), gWifiMhi->rd(0x38u),
        gWifiMhi->rd(0x128u), gWifiMhi->rd(0x12cu), gWifiMhi->rd(0x130u));
}

static void wifiSolDump(void) {
    static bool solDone = false;
    if (solDone) return;
    solDone = true;
    wifiLogLink("stuck");
    wifiLogMhiBar("stuck");
    if (gWifiParf && gWifiDbi) {
        kprintf("XGPU XWIFI RC_STAT_STUCK pm=%08x/%08x ltssm=%x/%x rp_dev=%08x rp_lnk=%08x aer=%08x/%08x\n",
            gWifiParf->rd(0x20u), gWifiParf->rd(0x24u),
            gWifiDbi->rd(0x728u) & 0x3fu, gWifiDbi->rd(0x72cu),
            gWifiDbi->rd(0x78u), gWifiDbi->rd(0x80u),
            gWifiDbi->rd(0x104u), gWifiDbi->rd(0x110u));
    }
    if (gWifiMhi && gWifiMhi->ok()) {
        const uint32_t wk = gWifiMhi->rd(0x3004u);
        const uint32_t win0 = gWifiMhi->rd(0x3278u);
        const uint32_t ec = gWifiMhi->rd(0x130u);
        const uint32_t d1 = gWifiMhi->rd(0x134u);
        const uint32_t d2 = gWifiMhi->rd(0x138u);
        const uint32_t d3 = gWifiMhi->rd(0x13cu);
        gWifiMhi->wr(0x3278u, 0x4000003fu);
        const uint32_t win1 = gWifiMhi->rd(0x3278u);
        const uint32_t pwr = gWifiMhi->rd(0x80000u + 0x2cu);
        const uint32_t warm = gWifiMhi->rd(0x80000u + 0x504u);
        const uint32_t rstSh = gWifiMhi->rd(0x80000u + 0x608u);
        const uint32_t rst = gWifiMhi->rd(0x80000u + 0x60cu);
        gWifiMhi->wr(0x3278u, win0);
        kprintf("XGPU XWIFI WLAON_STUCK wk=%08x win=%08x/%08x ec=%08x dbg=%08x/%08x/%08x pwr=%08x warm=%08x rst=%08x/%08x\n",
            wk, win0, win1, ec, d1, d2, d3, pwr, warm, rstSh, rst);
    }
    if (gWifiTlmm) {
        static const uint32_t pins[] = {16u, 18u, 19u, 202u, 203u, 148u, 149u, 150u, 151u};
        for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); ++i) {
            const uint32_t p = pins[i];
            kprintf("XGPU XWIFI PIN p=%u cfg=%x io=%x\n",
                p, gWifiTlmm->rd(0x1000u * p), gWifiTlmm->rd(0x1000u * p + 4u));
        }
        wifiTlmmPin(*gWifiTlmm, 202u, 1u | (1u << 6) | (1u << 9), 1);
        uint32_t devSol = 0u, waitMs = 0u;
        for (unsigned i = 0u; i < 30u; ++i) {
            IOSleep(100);
            waitMs = (i + 1u) * 100u;
            devSol = gWifiTlmm->rd(0x1000u * 203u + 4u) & 1u;
            if (devSol) break;
        }
        kprintf("XGPU XWIFI SOL host_cfg=%x host_io=%x dev_sol=%u ms=%u\n",
            gWifiTlmm->rd(0x1000u * 202u), gWifiTlmm->rd(0x1000u * 202u + 4u), devSol, waitMs);
    }
    IOSleep(5000);
    unsigned shown = 0u;
    const size_t limit = (gWifiArena.va && gWifiArena.peak <= gWifiArena.bytes) ? gWifiArena.peak : 0u;
    if (gWifiArena.va && limit > 0u) {
        static const char *const keys[] = {"ssert", ".c:", "FATAL", "atal ", "PANIC", "panic", "xception"};
        size_t start = 0u, run = 0u;
        for (size_t at = 0u; at < limit && shown < 40u; ++at) {
            const uint8_t ch = gWifiArena.va[at];
            if (ch >= 0x20u && ch < 0x7fu) {
                if (run++ == 0u) start = at;
                continue;
            }
            if (run >= 12u) {
                char txt[160];
                const size_t len = run < (sizeof(txt) - 1u) ? run : (sizeof(txt) - 1u);
                memcpy(txt, gWifiArena.va + start, len);
                txt[len] = '\0';
                for (size_t k = 0u; k < sizeof(keys) / sizeof(keys[0]); ++k) {
                    if (wifiHasSubstr(txt, keys[k])) {
                        kprintf("XGPU XWIFI RDDM +%zx: %.150s\n", start, txt);
                        ++shown;
                        break;
                    }
                }
            }
            run = 0u;
        }
    }
    kprintf("XGPU XWIFI RDDM_DONE shown=%u peak=%zu\n", shown, gWifiArena.peak);
    gWifiDrv2 = nullptr;
    gWifiDbi = nullptr;
    gWifiParf = nullptr;
    gWifiConf = nullptr;
    gWifiMhi = nullptr;
    gWifiTlmm = nullptr;
    gWifiRasRc = nullptr;
    gWifiRasEp = nullptr;
    for (;;) {
        IOSleep(60000);
    }
}

// [24B119-WIFI-DIAG-RING]
static char gWifiDiagRing[65536] __attribute__((section("__KLDDATA,__wifidiag")));
static uint64_t gWifiDiagHead;
static uint32_t gWifiDiagLock;

extern "C" void xuanyuan_wifi_diag_append(const char *tag, const char *line) {
    if (!line || !*line) return;
    char tmp[256];
    const int written = snprintf(tmp, sizeof(tmp), "+%ums %s %.220s\n",
                                 uint32_t(wifiNowMs() - gWifiStartMs), tag, line);
    if (written <= 0) return;
    const uint32_t length = written < int(sizeof(tmp)) ? uint32_t(written) : sizeof(tmp) - 1u;

    while (__atomic_exchange_n(&gWifiDiagLock, 1u, __ATOMIC_ACQUIRE)) {}
    for (uint32_t i = 0; i < length; ++i) {
        gWifiDiagRing[gWifiDiagHead % 65536u] = tmp[i];
        ++gWifiDiagHead;
    }
    __atomic_store_n(&gWifiDiagLock, 0u, __ATOMIC_RELEASE);
}

extern "C" uint32_t xuanyuan_wifi_diag_snapshot(char *dst, uint32_t cap) {
    if (!dst || cap == 0) return 0;
    while (__atomic_exchange_n(&gWifiDiagLock, 1u, __ATOMIC_ACQUIRE)) {}
    const uint64_t total = gWifiDiagHead;
    const uint64_t avail = total < 65536u ? total : 65536u;
    const uint32_t take = avail < (cap - 1u) ? uint32_t(avail) : (cap - 1u);
    const uint64_t start = total - take;
    for (uint32_t i = 0; i < take; ++i) {
        dst[i] = gWifiDiagRing[(start + i) % 65536u];
    }
    dst[take] = '\0';
    __atomic_store_n(&gWifiDiagLock, 0u, __ATOMIC_RELEASE);
    return take;
}

static void wifiPlatLog(int level, const char *line) {
    if (!line) return;
    wifiRecordStartupEvidence(line);
    static uint32_t systemErrorLogs = 0;
    if (wifiHasSubstr(line, "System error detected") &&
        __atomic_fetch_add(&systemErrorLogs, 1u, __ATOMIC_RELAXED) >= 4u) {
        return;
    }
    wifiOlCpr(line);
    if (wifiHasSubstr(line, "Disabling freq") ||
        wifiHasSubstr(line, "target_reg ") ||
        wifiHasSubstr(line, "bdf download req") ||
        wifiHasSubstr(line, "qrtr: data from") ||
        wifiHasSubstr(line, "ext irq:") ||
        wifiHasSubstr(line, "rx ce pipe ") ||
        wifiHasSubstr(line, "WMI chan scan list chan[") ||
        wifiHasSubstr(line, "mac channel [")) {
        return;
    }
    xuanyuan_wifi_diag_append("ATH", line);
    const bool imp = (level <= 4) ||
        wifiHasSubstr(line, "ol cpr:") || wifiHasSubstr(line, "htc:") ||
        wifiHasSubstr(line, "core:") || wifiHasSubstr(line, "mac:") ||
        wifiHasSubstr(line, "qmi") || wifiHasSubstr(line, "QMI") ||
        wifiHasSubstr(line, "qdss") || wifiHasSubstr(line, "ready") ||
        wifiHasSubstr(line, "READY") || wifiHasSubstr(line, "mhi") ||
        wifiHasSubstr(line, "MHI") || wifiHasSubstr(line, "htc") ||
        wifiHasSubstr(line, "wmi") || wifiHasSubstr(line, "WMI") ||
        wifiHasSubstr(line, "scan") || wifiHasSubstr(line, "stage") ||
        wifiHasSubstr(line, "bss") || wifiHasSubstr(line, "stuck") ||
        wifiHasSubstr(line, "rddm") || wifiHasSubstr(line, "RDDM") ||
        wifiHasSubstr(line, "board") || wifiHasSubstr(line, "error") ||
        wifiHasSubstr(line, "fail") || wifiHasSubstr(line, "warn") ||
        wifiHasSubstr(line, "assert") || wifiHasSubstr(line, "mac") ||
        wifiHasSubstr(line, "vdev") || wifiHasSubstr(line, "channel") ||
        wifiHasSubstr(line, "wifi:") || wifiHasSubstr(line, "pci") ||
        wifiHasSubstr(line, "calib");
    const uint32_t n = __atomic_fetch_add(const_cast<uint32_t *>(&gWifiAthLogs), 1u, __ATOMIC_RELAXED);
    const bool stationTx = wifiHasSubstr(line, "dp: Peach IPv4 ");
    static uint32_t gWifiDiagLogs = 0u;
    const bool peachDiag =
        wifiHasSubstr(line, "wifi: Peach ") ||
        wifiHasSubstr(line, "wifi: fw stats") ||
        wifiHasSubstr(line, "wifi: firmware statistics");
    const bool diagAllow = peachDiag &&
        (__atomic_fetch_add(&gWifiDiagLogs, 1u, __ATOMIC_RELAXED) < 360u);
    if (stationTx || diagAllow || (imp && n < 600u) || n < 250u) {
        const uint32_t dt = uint32_t(wifiNowMs() - gWifiStartMs);
        kprintf("XGPU XWIFI ATH[%d +%ums] %.180s\n", level, dt, line);
        if ((wifiHasSubstr(line, "wifi: Peach hw sample=1") ||
             wifiHasSubstr(line, "wifi: Peach hw sample=2") ||
             wifiHasSubstr(line, "wifi: Peach hw sample=4")) &&
            gWifiParf && gWifiDbi) {
            kprintf("XGPU XWIFI RC_STAT pm=%08x/%08x ltssm=%x/%x rp_dev=%08x rp_lnk=%08x sys=%08x mhi=%08x ns=%08x rp_aer=%08x/%08x\n",
                gWifiParf->rd(0x20u), gWifiParf->rd(0x24u),
                gWifiDbi->rd(0x728u) & 0x3fu, gWifiDbi->rd(0x72cu),
                gWifiDbi->rd(0x78u), gWifiDbi->rd(0x80u),
                gWifiParf->rd(0x00u), gWifiParf->rd(0x174u), gWifiParf->rd(0x3d4u),
                gWifiDbi->rd(0x104u), gWifiDbi->rd(0x110u));
            kprintf("XGPU XWIFI RC_STAT2 cmd=%08x mem=%08x pmem=%08x d0=%08x d1=%08x fc=%08x/%08x/%08x qsr=%08x rerr=%08x\n",
                gWifiDbi->rd(0x04u), gWifiDbi->rd(0x20u), gWifiDbi->rd(0x24u),
                gWifiDbi->rd(0x728u), gWifiDbi->rd(0x72cu),
                gWifiDbi->rd(0x730u), gWifiDbi->rd(0x734u), gWifiDbi->rd(0x738u),
                gWifiDbi->rd(0x73cu), gWifiDbi->rd(0x130u));
            kprintf("XGPU XWIFI RC_PARF2 pm1=%08x halt=%08x ints=%08x/%08x sid=%08x/%08x\n",
                gWifiParf->rd(0x28u), gWifiParf->rd(0x1a8u),
                gWifiParf->rd(0x220u), gWifiParf->rd(0x224u),
                gWifiParf->rd(0x2c00u), gWifiParf->rd(0x2054u));
            if (wifiHasSubstr(line, "wifi: Peach hw sample=1") ||
                wifiHasSubstr(line, "wifi: Peach hw sample=4")) {
                WifiMmio gcc(0x00100000ULL, 0x80000ULL);
                if (gcc.ok()) {
                    kprintf("XGPU XWIFI RC_GCC gdsc=%08x/%08x slv=%08x mstr=%08x cfg=%08x pipe=%08x anoc=%08x cnoc=%08x qtb=%08x q2a=%08x\n",
                        gcc.rd(0x6b004u), gcc.rd(0x6c000u),
                        gcc.rd(0x6b020u), gcc.rd(0x6b030u), gcc.rd(0x6b040u), gcc.rd(0x6b054u),
                        gcc.rd(0x10068u), gcc.rd(0x10058u), gcc.rd(0x1007cu), gcc.rd(0x6b01cu));
                }
            }
            wifiRasLog("RC_RAS", gWifiDbi, gWifiRasRc);
            wifiRasLog("EP_RAS", gWifiConf, gWifiRasEp);
            if (wifiHasSubstr(line, "wifi: Peach hw sample=4")) {
                uint32_t flt[8] = {};
                const int ok = (native_ufs_extra_fault != nullptr) ? native_ufs_extra_fault(flt) : 0;
                kprintf("XGPU XWIFI SMMU_FLT_S4 ok=%d gfsr=%x fsr=%x far=%08x%08x fsynr=%x bank=%u\n",
                    ok, flt[0], flt[1], flt[3], flt[2], flt[4], flt[6]);
            }
        }
    }
    if (wifiHasSubstr(line, "qmi: Peach CBC started")) {
        wifiLogLink("cbc_go");
    }
    if (wifiHasSubstr(line, "qmi: Peach CBC restarting MHI transport")) {
        wifiLogLink("cbc_off");
    }
    if (wifiHasSubstr(line, "qmi: Peach CBC power up rc=")) {
        wifiLogLink("cbc_up");
    }
    if (wifiHasSubstr(line, "Peach: keeping PCI ASPM disabled")) {
        wifiLogLink("alive");
    }
    if (wifiHasSubstr(line, "SYS_ERR written to MHICTRL")) {
        wifiSolDump();
    }
}

static void *wifiPlatAlloc(size_t n) {
    const size_t total = (n ? n : 1u) + 16u;
    uint8_t *raw = static_cast<uint8_t *>(IOMallocData(total));
    if (!raw) return nullptr;
    *reinterpret_cast<size_t *>(raw) = total;
    bzero(raw + 16u, n);
    return raw + 16u;
}
static void wifiPlatFree(void *p) {
    if (!p) return;
    uint8_t *raw = static_cast<uint8_t *>(p) - 16u;
    const size_t total = *reinterpret_cast<size_t *>(raw);
    IOFreeData(raw, total);
}

static inline void wifiDcacheClean(const void *va, size_t n) {
    if (!va || !n) return;
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~uintptr_t(63u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(va) + n;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void wifiDcacheCleanInval(const void *va, size_t n) {
    if (!va || !n) return;
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~uintptr_t(63u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(va) + n;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static volatile uint32_t gWifiArenaLock = 0u;
static inline void wifiArenaLock(void) {
    while (__atomic_exchange_n(&gWifiArenaLock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        __asm__ volatile("yield" ::: "memory");
    }
}
static inline void wifiArenaUnlock(void) {
    __atomic_store_n(&gWifiArenaLock, 0u, __ATOMIC_RELEASE);
}

static bool wifiArenaInit(uint8_t *va, uint64_t iova, size_t bytes) {
    if (!va || !iova || bytes < (32u << 20)) return false;
    if (!gWifiArena.blocks) {
        gWifiArena.blocks = static_cast<WifiArena::Block *>(
            IOMallocData(kWifiArenaBlocks * sizeof(WifiArena::Block)));
    }
    if (!gWifiArena.blocks) return false;
    gWifiArena.va = va;
    gWifiArena.iova = iova;
    gWifiArena.bytes = bytes;
    gWifiArena.blocks[0] = {4096u, static_cast<uint32_t>(bytes - 4096u), false};
    gWifiArena.count = 1u;
    gWifiArena.used = gWifiArena.peak = 4096u;
    gWifiArena.failures = 0u;
    bzero(va, bytes);
    wifiDcacheClean(va, bytes);
    return true;
}

static void *wifiArenaAlloc(size_t n, uint64_t *bus) {
    if (!gWifiArena.va || !gWifiArena.blocks) return nullptr;
    n = (n + 63u) & ~size_t(63u);
    if (n >= 4096u) n = (n + 4095u) & ~size_t(4095u);
    uint32_t align = 64u;
    if (n >= 4096u) {
        align = 4096u;
        while (align < n && align < (32u << 20)) align <<= 1u;
    }
    wifiArenaLock();
    for (unsigned i = 0; i < gWifiArena.count; ++i) {
        WifiArena::Block &b = gWifiArena.blocks[i];
        if (b.used) continue;
        const uint32_t start = (b.off + align - 1u) & ~(align - 1u);
        const uint32_t pad = start - b.off;
        if (b.size < pad + n) continue;
        const bool tail = b.size > pad + n;
        const unsigned extra = (pad ? 1u : 0u) + (tail ? 1u : 0u);
        if (gWifiArena.count + extra > kWifiArenaBlocks) continue;
        const WifiArena::Block whole = b;
        if (extra) {
            memmove(&gWifiArena.blocks[i + extra], &gWifiArena.blocks[i],
                (gWifiArena.count - i) * sizeof(WifiArena::Block));
            gWifiArena.count += extra;
        }
        unsigned at = i;
        if (pad) { gWifiArena.blocks[at] = {whole.off, pad, false}; ++at; }
        gWifiArena.blocks[at] = {start, static_cast<uint32_t>(n), true};
        if (tail) gWifiArena.blocks[at + 1u] = {start + static_cast<uint32_t>(n), whole.size - pad - static_cast<uint32_t>(n), false};
        uint8_t *p = gWifiArena.va + start;
        gWifiArena.used += n;
        if (gWifiArena.used > gWifiArena.peak) gWifiArena.peak = gWifiArena.used;
        wifiArenaUnlock();
        bzero(p, n);
        wifiDcacheClean(p, n);
        if (bus) *bus = gWifiArena.iova + start;
        return p;
    }
    ++gWifiArena.failures;
    const size_t used = gWifiArena.used, peak = gWifiArena.peak;
    const unsigned count = gWifiArena.count, failures = gWifiArena.failures;
    wifiArenaUnlock();
    if (failures <= 8u) {
        kprintf("XGPU XWIFI DMA_FULL want=%zu used=%zu peak=%zu count=%u\n",
            n, used, peak, count);
    }
    return nullptr;
}

static void wifiArenaFree(size_t, void *p, uint64_t) {
    if (!p || !gWifiArena.va || static_cast<uint8_t *>(p) < gWifiArena.va ||
        static_cast<uint8_t *>(p) >= gWifiArena.va + gWifiArena.bytes) return;
    const uint32_t off = static_cast<uint32_t>(static_cast<uint8_t *>(p) - gWifiArena.va);
    wifiArenaLock();
    for (unsigned i = 0; i < gWifiArena.count; ++i) {
        if (gWifiArena.blocks[i].off != off || !gWifiArena.blocks[i].used) continue;
        gWifiArena.used -= gWifiArena.blocks[i].size;
        gWifiArena.blocks[i].used = false;
        if (i + 1u < gWifiArena.count && !gWifiArena.blocks[i + 1u].used) {
            gWifiArena.blocks[i].size += gWifiArena.blocks[i + 1u].size;
            memmove(&gWifiArena.blocks[i + 1u], &gWifiArena.blocks[i + 2u],
                (gWifiArena.count - i - 2u) * sizeof(WifiArena::Block));
            --gWifiArena.count;
        }
        if (i > 0u && !gWifiArena.blocks[i - 1u].used) {
            gWifiArena.blocks[i - 1u].size += gWifiArena.blocks[i].size;
            memmove(&gWifiArena.blocks[i], &gWifiArena.blocks[i + 1u],
                (gWifiArena.count - i - 1u) * sizeof(WifiArena::Block));
            --gWifiArena.count;
        }
        wifiArenaUnlock();
        return;
    }
    wifiArenaUnlock();
}

static uint64_t wifiDmaMap(void *p, size_t n, int dir) {
    if (!p || !gWifiArena.va) return 0ull;
    const uintptr_t pv = reinterpret_cast<uintptr_t>(p);
    const uintptr_t bv = reinterpret_cast<uintptr_t>(gWifiArena.va);
    if (pv < bv || pv + n > bv + gWifiArena.bytes) return 0ull;
    if (n > 0u) {
        if (dir == 2) wifiDcacheCleanInval(p, n);
        else wifiDcacheClean(p, n);
    }
    return gWifiArena.iova + uint64_t(pv - bv);
}

static void wifiDmaSync(uint64_t bus, size_t n, int dir) {
    if (gWifiArena.va && n > 0u && bus >= gWifiArena.iova &&
        (bus - gWifiArena.iova) + n <= gWifiArena.bytes) {
        const void *va = gWifiArena.va + (bus - gWifiArena.iova);
        if (dir == 1) wifiDcacheClean(va, n);
        else wifiDcacheCleanInval(va, n);
        return;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

struct WifiFwCacheSlot {
    char req[48];
    uint8_t *data;
    uint32_t size;
    bool tried;
    int err;
};
static WifiFwCacheSlot gWifiFwCache[16] = {};

static int wifiFwGet(const char *path, const uint8_t **data, size_t *size) {
    if (!path || !data || !size) return -1;
    const char *base = path;
    for (const char *c = path; *c; ++c) if (*c == '/') base = c + 1;
    const char *vfsPath = nullptr;
    if (!strcmp(base, "amss.bin") || !strcmp(base, "amss20.bin")) {
        vfsPath = "/private/var/ngpu/firmware/peach/amss20.bin";
    } else if (!strcmp(base, "m3.bin") || !strcmp(base, "phy_ucode20.elf")) {
        vfsPath = "/private/var/ngpu/firmware/peach/phy_ucode20.elf";
    } else if (!strcmp(base, "aux_ucode.bin") || !strcmp(base, "aux_ucode20.elf")) {
        vfsPath = "/private/var/ngpu/firmware/peach/aux_ucode20.elf";
    } else if (!strcmp(base, "bd_o1.elf") || !strcmp(base, "bdwlan.elf") ||
               !strcmp(base, "board-2.bin") || !strcmp(base, "board.bin") ||
               !strncmp(base, "bdwlan.", 7)) {
        vfsPath = "/private/var/ngpu/firmware/peach/bd_o1.elf";
    } else if (!strcmp(base, "qdss_trace_config.cfg") || !strcmp(base, "qdss_trace_config_v2.cfg")) {
        vfsPath = "/private/var/ngpu/firmware/peach/qdss_trace_config_v2.cfg";
    } else if (!strcmp(base, "regdb.bin")) {
        vfsPath = "/private/var/ngpu/firmware/peach/regdb.bin";
    } else if (!strcmp(base, "wlan_mac.bin")) {
        vfsPath = "/private/var/ngpu/firmware/peach/wlan_mac.bin";
    } else {
        kprintf("XGPU XWIFI FW_GET unknown=%s\n", base);
        return -1;
    }

    WifiFwCacheSlot *slot = nullptr;
    for (auto &s : gWifiFwCache) {
        if (s.tried && !strncmp(s.req, vfsPath, sizeof(s.req))) { slot = &s; break; }
    }
    if (!slot) {
        for (auto &s : gWifiFwCache) {
            if (!s.tried) {
                slot = &s;
                strlcpy(s.req, vfsPath, sizeof(s.req));
                s.tried = true;
                s.err = (xuanyuan_wifi_vfs_read != nullptr)
                    ? xuanyuan_wifi_vfs_read(vfsPath, &s.data, &s.size)
                    : -1;
                kprintf("XGPU XWIFI FW_GET req=%s -> %s err=%d size=%u\n",
                    base, vfsPath, s.err, s.size);
                break;
            }
        }
    }
    if (!slot || slot->err != 0 || !slot->data) return -1;
    *data = slot->data;
    *size = slot->size;
    return 0;
}

static int wifiCfgRead(int off, int size, uint32_t *v) {
    if (!gWifiConf || !v) return -1;
    uint32_t o = static_cast<uint32_t>(off);
    if (o & 0x80000000u) o = gWifiPcieCap + (o & 0x7fffffffu);
    if ((o & ~3u) + 4u > 0x1000u) return -1;
    const uint32_t w = gWifiConf->rd(o & ~3u);
    *v = (size == 4) ? w
        : (size == 2) ? ((w >> ((o & 2u) * 8u)) & 0xffffu)
        : ((w >> ((o & 3u) * 8u)) & 0xffu);
    return 0;
}
static int wifiCfgWrite(int off, int size, uint32_t v) {
    if (!gWifiConf) return -1;
    uint32_t o = static_cast<uint32_t>(off);
    if (o & 0x80000000u) o = gWifiPcieCap + (o & 0x7fffffffu);
    if ((o & ~3u) + 4u > 0x1000u) return -1;
    if (size == 4) {
        gWifiConf->wr(o & ~3u, v);
        return 0;
    }
    const unsigned shift = ((size == 2) ? (o & 2u) : (o & 3u)) * 8u;
    const uint32_t mask = (size == 2 ? 0xffffu : 0xffu) << shift;
    const uint32_t cur = gWifiConf->rd(o & ~3u);
    gWifiConf->wr(o & ~3u, (cur & ~mask) | ((v << shift) & mask));
    return 0;
}
static int wifiMsiTarget(uint32_t *lo, uint32_t *hi, uint32_t *data) {
    if (!gWifiMsiSinkIova) return -1;
    if (lo) *lo = gWifiMsiSinkIova;
    if (hi) *hi = 0u;
    if (data) *data = 0u;
    return 0;
}

static void wifiSetupRfPowerRequests(const WifiMmio &tlmm) {
    // xuanyuan stock device tree: cnss-peach qcom,pdc_init_table and qcom,qmp.
    static constexpr const char *messages[] = {
        "{class: wlan_pdc, ss: rf, res: s5f.m, enable: 1}",
        "{class: wlan_pdc, ss: rf, res: s5f.v, enable: 1}",
        "{class: wlan_pdc, ss: rf, res: s5f.v, upval: 952}",
        "{class: wlan_pdc, ss: rf, res: s5f.v, dwnval: 952}",
    };
    WifiMmio msgram(0x0c300000ULL, Sm8750AossQmpMsgramBytes);
    WifiMmio ipcc(0x00406000ULL, 0x1000ULL);
    if (!msgram.ok() || !ipcc.ok()) {
        kprintf("XGPU XWIFI WLAN_PDC map msg=%d ipcc=%d\n", msgram.ok(), ipcc.ok());
        return;
    }

    const Sm8750AossQmpIo qmpMsgram = {&msgram, WifiMmio::ioRead, WifiMmio::ioWrite, WifiMmio::ioDelay};
    const Sm8750AossQmpIo qmpIpcc = {&ipcc, WifiMmio::ioRead, WifiMmio::ioWrite, WifiMmio::ioDelay};
    Sm8750AossQmp qmp = {};
    Sm8750AossQmpInit(&qmp, &qmpMsgram, Sm8750AossQmpMsgramBytes, &qmpIpcc);
    int rc = Sm8750AossQmpOpen(&qmp);
    unsigned sent = 0;
    if (rc == Sm8750AossQmpOk) {
        for (const char *message : messages) {
            rc = Sm8750AossQmpSend(&qmp, message);
            if (rc != Sm8750AossQmpOk) break;
            ++sent;
        }
    }
    kprintf("XGPU XWIFI WLAN_PDC rc=%d sent=%u step=%u reg=%x value=%x\n",
        rc, sent, qmp.step, qmp.reg, qmp.value);
    if (rc != Sm8750AossQmpOk) return;

    static constexpr unsigned pins[] = {18u, 19u};
    for (unsigned pin : pins) {
        const uint32_t reg = 0x1000u * pin;
        const uint32_t cfg = tlmm.rd(reg);
        const uint32_t intr = tlmm.rd(reg + 8u);
        if (!(intr & (1u << 6))) {
            kprintf("XGPU XWIFI RF_REQ pin=%u no_pdc_line intr=%x\n", pin, intr);
            continue;
        }
        const uint32_t selectFunction = (cfg & ~((0xfu << 2) | (1u << 9) | (1u << 12))) | (1u << 2);
        wifiTlmmPin(tlmm, pin, selectFunction, -1);
        tlmm.wr(reg + 8u, intr | (1u << 7));
        kprintf("XGPU XWIFI RF_REQ pin=%u cfg=%x intr=%x\n", pin, tlmm.rd(reg), tlmm.rd(reg + 8u));
    }
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
extern "C" void nw_wifi_stop(void);
extern "C" int nwk_nw_wifi_control_pending(void);
extern "C" int native_ufs_wifi_dma_park(void);
extern "C" int native_ufs_wifi_dma_resume(void);
extern "C" int native_ufs_wifi_dma_quarantine(void);
extern "C" uint32_t native_ufs_wifi_dma_guard(void);
extern "C" int native_ufs_wifi_dma_guard_fault(void);
extern "C" int native_ufs_wifi_dma_ack_fault(void);

static bool wifiBlockBusMaster(const WifiMmio &conf)
{
    const uint32_t command = conf.rd(0x04u);
    if (command == 0xffffffffu) return false;
    conf.wr(0x04u, (command & 0xffffu) & ~4u);
    return !(conf.rd(0x04u) & 4u);
}

static bool wifiResetScan(const char *phase)
{
    const uint64_t readyDeadline = wifiNowMs() + 30000u;
    while (nw_wifi_stats.stage < 4u && wifiNowMs() < readyDeadline && !native_ufs_wifi_dma_failed()) {
        nw_wifi_step();
        IOSleep(5);
    }
    if (nw_wifi_stats.stage < 4u || native_ufs_wifi_dma_failed()) {
        kprintf("XGPU XDMA wifi %s firmware stage=%u err=%d\n", phase, nw_wifi_stats.stage, nw_wifi_stats.last_err);
        return false;
    }
    uint64_t session = 0;
    const int attach = nw_wifi_control_attach(&session);
    if (attach) {
        kprintf("XGPU XDMA wifi %s control attach rc=%d\n", phase, attach);
        return false;
    }
    constexpr int PendingResult = INT32_MIN;
    __atomic_store_n(&gWifiCtrlGen, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifiScanResult, PendingResult, __ATOMIC_RELEASE);
    const int info = wifiSendCtrlReq(NW_CONTROL_INFO, session, 0ull);
    const uint64_t infoDeadline = wifiNowMs() + 3000u;
    uint64_t generation = 0;
    while (!info && !(generation = __atomic_load_n(&gWifiCtrlGen, __ATOMIC_ACQUIRE)) &&
           wifiNowMs() < infoDeadline && !native_ufs_wifi_dma_failed()) {
        nw_wifi_step();
        IOSleep(5);
    }
    if (generation)
        kprintf("XGPU XDMA wifi scan-session phase=%s session=%llu generation=%llu\n", phase,
                (unsigned long long)session, (unsigned long long)generation);
    const unsigned previous = nw_wifi_stats.scans;
    const int request = generation ? nw_wifi_scan(nullptr, 0) : -ENOTCONN;
    const uint64_t end = wifiNowMs() + 20000u;
    int result = PendingResult;
    while (!request && (result = __atomic_load_n(&gWifiScanResult, __ATOMIC_ACQUIRE)) == PendingResult &&
           wifiNowMs() < end && !native_ufs_wifi_dma_failed()) {
        nw_wifi_step();
        IOSleep(5);
    }
    const unsigned bss = nw_wifi_bss_count();
    const bool complete = result == NW_CONTROL_OK && nw_wifi_stats.scans > previous && bss > 0u &&
                          !native_ufs_wifi_dma_failed();
    kprintf("XGPU XDMA wifi %s scan=%u bss=%u info=%d request=%d completion=%d session=%llu generation=%llu\n",
            phase, complete, bss, info, request, result,
            (unsigned long long)session, (unsigned long long)generation);
    if (complete) {
        if (native_ufs_wifi_dma_observe) native_ufs_wifi_dma_observe();
        wifiLogScanBss();
    }
    nw_wifi_control_detach(session);
    const uint64_t closeDeadline = wifiNowMs() + 3000u;
    while (nwk_nw_wifi_control_pending() && wifiNowMs() < closeDeadline) {
        nw_wifi_step();
        IOSleep(5);
    }
    const bool drained = !nwk_nw_wifi_control_pending();
    if (!drained) kprintf("XGPU XDMA wifi warm-reset failed step=control-close phase=%s\n", phase);
    __atomic_store_n(&gWifiCtrlGen, 0ull, __ATOMIC_RELEASE);
    return complete && drained;
}

// The Linux MHI host selects BHI in the PBL execution environment (0). A
// single descriptor read from the reserved guard page must fault in APPS SMMU.
static bool wifiGuardFetch(const WifiMmio &conf, const WifiMmio &mhi, uint64_t mapBytes)
{
    constexpr uint32_t BhiAddressLow = 0x08u;
    constexpr uint32_t BhiAddressHigh = 0x0cu;
    constexpr uint32_t BhiImageSize = 0x10u;
    constexpr uint32_t BhiDoorbell = 0x18u;
    constexpr uint32_t BhiEnvironment = 0x28u;
    constexpr uint32_t BhiStatus = 0x2cu;
    constexpr uint32_t BhiError = 0x30u;
    constexpr uint32_t BhiDebug3 = 0x3cu;
    constexpr uint32_t BhiSequenceMask = (1u << 30) - 1;
    const uint32_t base = mhi.rd(0x28u);
    if (base < 0x100u || (base & 3u) || uint64_t(base) + BhiDebug3 + 4u > mapBytes) {
        kprintf("XGPU XDMA wifi guard-dma skipped=1 reason=bhi-register-range offset=%x\n", base);
        return false;
    }
    const uint32_t environment = mhi.rd(base + BhiEnvironment);
    if (environment != 0) {
        kprintf("XGPU XDMA wifi guard-dma skipped=1 reason=bhi-primary-bootloader-unavailable ee=%x\n", environment);
        return false;
    }
    const uint32_t command = conf.rd(0x04u);
    const uint32_t previousSequence = mhi.rd(base + BhiDoorbell);
    if (command == 0xffffffffu || (command & 6u) != 2u ||
        previousSequence == 0xffffffffu || native_ufs_wifi_dma_failed()) return false;
    uint32_t sequence = (previousSequence + 1) & BhiSequenceMask;
    if (!sequence) sequence = 1;

    const uint32_t guard = native_ufs_wifi_dma_guard();
    mhi.wr(base + BhiStatus, 0u);
    mhi.wr(base + BhiAddressHigh, 0u);
    mhi.wr(base + BhiAddressLow, guard);
    mhi.wr(base + BhiImageSize, 4096u);
    const bool programmed = (mhi.rd(base + BhiStatus) >> 30) == 0 &&
                            mhi.rd(base + BhiAddressLow) == guard &&
                            mhi.rd(base + BhiAddressHigh) == 0 && mhi.rd(base + BhiImageSize) == 4096u;
    bool issued = false;
    if (programmed) {
        conf.wr(0x04u, (command & 0xffffu) | 4u);
        const uint32_t enabled = conf.rd(0x04u);
        if (enabled != 0xffffffffu && (enabled & 6u) == 6u) {
            mhi.wr(base + BhiDoorbell, sequence);
            issued = true;
            for (unsigned attempt = 0; attempt < 250 && !native_ufs_wifi_dma_failed(); ++attempt)
                IOSleep(1);
        }
    }
    const bool blocked = wifiBlockBusMaster(conf);
    const bool verifiedFault = issued && blocked && native_ufs_wifi_dma_guard_fault();
    const uint32_t completion = mhi.rd(base + BhiStatus);
    const bool statusReadable = completion != UINT32_MAX;
    const uint32_t status = completion >> 30;
    // The SMMU owns proof of the denied transaction. BHI can stop responding
    // after the fault, but a readable report of success contradicts denial.
    const bool denied = verifiedFault && (!statusReadable || status != 2u);
    if (!denied || !statusReadable) {
        uint32_t fault[8] = {};
        const int observed = native_ufs_extra_fault ? native_ufs_extra_fault(fault) : 0;
        kprintf("XGPU XDMA wifi guard-status bhi=%x debug=%x/%x/%x raw=%x smmu=%d/%x/%x far=%08x%08x fsynr=%x bank=%u\n",
                mhi.rd(base + BhiError), mhi.rd(base + BhiError + 4u), mhi.rd(base + BhiError + 8u),
                mhi.rd(base + BhiDebug3), completion, observed, fault[0], fault[1], fault[3], fault[2], fault[4], fault[6]);
    }
    kprintf("XGPU XDMA wifi guard-dma denied=%u programmed=%u bus-master-off=%u status=%u issued=%u seq=%x status-read=%u\n",
            denied, programmed, blocked, status, issued, sequence, statusReadable);
    return denied;
}

static bool wifiRootLinkUp(const WifiMmio &dbi)
{
    constexpr uint32_t LinkUp = 1u << 4;
    constexpr uint32_t Training = 1u << 29;
    return (dbi.rd(0x72cu) & (LinkUp | Training)) == LinkUp &&
           (dbi.rd(0x728u) & 0x3fu) == 0x11u;
}

constexpr uint32_t WifiParfLtssm = 0x1b0u;
constexpr uint32_t WifiParfStatus = 0x230u;
constexpr uint32_t WifiLtssmEnable = 1u << 8;
constexpr uint32_t WifiClearFlushMode = 1u << 10;
constexpr uint32_t WifiFlushMode = 1u << 11;

// The cold setup gives Peach (01:00.0) this single entry in the PARF table.
constexpr uint32_t WifiParfBdfCfg = 0x2c00u;
constexpr uint32_t WifiParfPeachEntry = 0x2054u;
constexpr uint32_t WifiPeachRequester = 0x01000100u;
constexpr uint32_t WifiParfBdfBypass = 1u;
constexpr uint32_t WifiPciDmaCommand = 6u;

struct WifiRootDmaState {
    uint32_t command;
    uint32_t config;
    uint32_t entry;

    bool readable() const {
        return command != UINT32_MAX && config != UINT32_MAX && entry != UINT32_MAX;
    }
    bool valid() const {
        return readable() && (command & WifiPciDmaCommand) == WifiPciDmaCommand &&
               !(config & WifiParfBdfBypass) && entry == WifiPeachRequester;
    }
};

static WifiRootDmaState wifiReadRootDmaState(const WifiMmio &parf, const WifiMmio &dbi)
{
    return {dbi.rd(0x04u), parf.rd(WifiParfBdfCfg), parf.rd(WifiParfPeachEntry)};
}

// The endpoint and its SMMU routes stay parked during this restoration.
static bool wifiRestoreRootDmaState(const WifiMmio &parf, const WifiMmio &dbi, const WifiRootDmaState &saved)
{
    const WifiRootDmaState after = wifiReadRootDmaState(parf, dbi);
    if (!after.readable()) {
        kprintf("XGPU XDMA wifi warm-reset failed step=root-dma-read command=%x cfg=%x entry=%x\n",
                after.command, after.config, after.entry);
        return false;
    }
    if (after.entry != saved.entry) parf.wr(WifiParfPeachEntry, saved.entry);
    if (after.config & WifiParfBdfBypass) parf.wr(WifiParfBdfCfg, after.config & ~WifiParfBdfBypass);
    if ((after.command & WifiPciDmaCommand) != WifiPciDmaCommand)
        dbi.wr(0x04u, (after.command & 0xffffu) | WifiPciDmaCommand);

    const WifiRootDmaState restored = wifiReadRootDmaState(parf, dbi);
    const bool verified = restored.valid();
    kprintf("XGPU XDMA wifi sbr root-dma verified=%u command=%x/%x/%x cfg=%x/%x/%x entry=%x/%x/%x\n",
            verified, saved.command, after.command, restored.command, saved.config, after.config,
            restored.config, saved.entry, after.entry, restored.entry);
    return verified;
}

// The Sun PCIe controller can enter flush mode after SBR releases. Follow
// the controller's recovery handshake while the endpoint DMA stays parked.
static bool wifiClearSbrFlush(const WifiMmio &parf, uint32_t &ltssm)
{
    constexpr uint32_t FlushCompleted = 1u << 8;
    uint32_t status = 0;
    for (unsigned retry = 0; retry < 100; ++retry) {
        status = parf.rd(WifiParfStatus);
        if (status == 0xffffffffu || (status & FlushCompleted)) break;
        IODelay(10);
    }
    if (status == 0xffffffffu || !(status & FlushCompleted)) {
        kprintf("XGPU XDMA wifi sbr flush cleared=0 step=drain status=%x\n", status);
        return false;
    }

    const uint32_t before = parf.rd(WifiParfLtssm);
    if (before == 0xffffffffu) return false;
    if (before & WifiFlushMode) parf.wr(WifiParfLtssm, before | WifiClearFlushMode);
    const bool cleared = wifiWaitClear(parf, WifiParfLtssm, WifiFlushMode, 100, 10);
    ltssm = parf.rd(WifiParfLtssm);
    const bool verified = cleared && ltssm != 0xffffffffu && !(ltssm & WifiFlushMode);
    kprintf("XGPU XDMA wifi sbr flush cleared=%u status=%x before=%x after=%x\n",
            verified, status, before, ltssm);
    return verified;
}

// Sun's link-down resets leave the regular PCIe core and PHY resets alone.
static bool wifiPulseSbrRecovery(const WifiMmio &gcc)
{
    constexpr uint32_t LinkDownBcr = 0x6c014u;
    constexpr uint32_t PhyNocsrComBcr = 0x6c028u;
    const uint32_t core = gcc.rd(LinkDownBcr);
    const uint32_t phy = gcc.rd(PhyNocsrComBcr);
    if (core == UINT32_MAX || phy == UINT32_MAX || ((core | phy) & 1u)) {
        kprintf("XGPU XDMA wifi sbr gcc-recovery unavailable core=%x phy=%x\n", core, phy);
        return false;
    }

    gcc.wr(LinkDownBcr, core | 1u);
    gcc.wr(PhyNocsrComBcr, phy | 1u);
    const uint32_t coreHeld = gcc.rd(LinkDownBcr);
    const uint32_t phyHeld = gcc.rd(PhyNocsrComBcr);
    IOSleep(1);
    gcc.wr(PhyNocsrComBcr, phy);
    gcc.wr(LinkDownBcr, core);
    const uint32_t phyReleased = gcc.rd(PhyNocsrComBcr);
    const uint32_t coreReleased = gcc.rd(LinkDownBcr);
    const bool complete = coreHeld != UINT32_MAX && phyHeld != UINT32_MAX && (coreHeld & phyHeld & 1u) &&
                          coreReleased != UINT32_MAX && phyReleased != UINT32_MAX &&
                          !((coreReleased | phyReleased) & 1u);
    kprintf("XGPU XDMA wifi sbr gcc-recovery complete=%u held=%x/%x released=%x/%x\n",
            complete, coreHeld, phyHeld, coreReleased, phyReleased);
    return complete;
}

// The board configures one downstream bus with Peach as its only endpoint.
static bool wifiResetSecondaryBus(const WifiMmio &parf, const WifiMmio &phy, const WifiMmio &dbi,
                                  const WifiMmio &gcc)
{
    constexpr uint32_t BridgeCtrl = 0x3cu;
    constexpr uint32_t SecondaryReset = 1u << (16 + 6);
    constexpr uint32_t DiscardTimerStatus = 1u << (16 + 10);
    const uint32_t header = dbi.rd(0x0cu);
    const uint32_t buses = dbi.rd(0x18u);
    const uint32_t ctrl = dbi.rd(BridgeCtrl);
    const uint32_t ltssmBefore = parf.rd(WifiParfLtssm);
    if (((header >> 16) & 0x7fu) != 1u || (buses & 0xffffffu) != 0x010100u ||
        ctrl == 0xffffffffu || (ctrl & SecondaryReset) || !wifiRootLinkUp(dbi) ||
        ltssmBefore == 0xffffffffu || (ltssmBefore & (WifiLtssmEnable | WifiFlushMode)) != WifiLtssmEnable) {
        kprintf("XGPU XDMA wifi sbr preflight header=%x buses=%x ctrl=%x parf-ltssm=%x\n",
                header, buses, ctrl, ltssmBefore);
        return false;
    }

    const uint32_t savedCtrl = ctrl & ~DiscardTimerStatus;
    dbi.wr(BridgeCtrl, savedCtrl | SecondaryReset);
    const uint32_t assertedCtrl = dbi.rd(BridgeCtrl);
    IOSleep(2); // Hold longer than the secondary bus reset minimum.
    const uint32_t heldState = dbi.rd(0x728u);
    dbi.wr(BridgeCtrl, savedCtrl);
    const uint32_t releasedCtrl = dbi.rd(BridgeCtrl);
    if (assertedCtrl == 0xffffffffu || !(assertedCtrl & SecondaryReset) ||
        releasedCtrl == 0xffffffffu || (releasedCtrl & SecondaryReset)) {
        kprintf("XGPU XDMA wifi sbr ctrl-assert=%x ctrl-release=%x\n", assertedCtrl, releasedCtrl);
        return false;
    }

    const uint32_t ltssmReleased = parf.rd(WifiParfLtssm);
    const uint64_t deadline = wifiNowMs() + 1000u;
    bool flushCleared = false;
    bool rearmed = false;
    do {
        uint32_t state = parf.rd(WifiParfLtssm);
        if (state == 0xffffffffu) break;
        const bool flush = (state & WifiFlushMode) != 0;
        if (flush) {
            if (flushCleared || !wifiClearSbrFlush(parf, state)) break;
            flushCleared = true;
        }
        if (flush || !(state & WifiLtssmEnable)) {
            if (rearmed && !flush) break;
            // Keep training off while resetting the flushed link.
            parf.wr(WifiParfLtssm, state & ~(WifiClearFlushMode | WifiLtssmEnable));
            IOSleep(1);
            const uint32_t stopped = parf.rd(WifiParfLtssm);
            if (stopped == 0xffffffffu || (stopped & (WifiLtssmEnable | WifiFlushMode))) {
                kprintf("XGPU XDMA wifi sbr ltssm-stop failed=1 before=%x readback=%x\n", state, stopped);
                break;
            }
            if (flush && !wifiPulseSbrRecovery(gcc)) break;
            const uint32_t ready = parf.rd(WifiParfLtssm);
            if (ready == UINT32_MAX || (ready & WifiFlushMode)) break;
            parf.wr(WifiParfLtssm, (ready & ~WifiClearFlushMode) | WifiLtssmEnable);
            const uint32_t restarted = parf.rd(WifiParfLtssm);
            kprintf("XGPU XDMA wifi sbr ltssm-rearm before=%x released=%x stopped=%x after=%x\n",
                    state, ltssmReleased, stopped, restarted);
            if (restarted == 0xffffffffu || (restarted & (WifiLtssmEnable | WifiFlushMode)) != WifiLtssmEnable)
                break;
            rearmed = true;
        }
        if (wifiRootLinkUp(dbi)) {
            IOSleep(100); // Allow downstream configuration cycles after recovery.
            const uint32_t settled = parf.rd(WifiParfLtssm);
            if (settled != 0xffffffffu && (settled & (WifiLtssmEnable | WifiFlushMode)) == WifiLtssmEnable &&
                wifiRootLinkUp(dbi)) {
                kprintf("XGPU XDMA wifi sbr link=1 held-ltssm=%x\n", heldState & 0x3fu);
                return true;
            }
        }
        IOSleep(1);
    } while (wifiNowMs() < deadline);
    kprintf("XGPU XDMA wifi sbr link=0 held-ltssm=%x dbg0=%x dbg1=%x parf-ltssm=%x/%x/%x parf-status=%x phy-status=%x\n",
            heldState & 0x3fu, dbi.rd(0x728u), dbi.rd(0x72cu), ltssmBefore, ltssmReleased,
            parf.rd(WifiParfLtssm), parf.rd(WifiParfStatus), phy.rd(0x414u));
    return false;
}

static bool wifiConfirmEndpointReset(const WifiMmio &conf, uint32_t identity, uint32_t beforeCommand,
                                     uint32_t barLow, uint32_t barHigh)
{
    const uint32_t afterIdentity = conf.rd(0x00u);
    const uint32_t afterCommand = conf.rd(0x04u);
    const uint32_t afterBarLow = conf.rd(0x10u);
    const uint32_t afterBarHigh = conf.rd(0x14u);
    const bool cleared = (afterBarLow == 0u || afterBarLow == (barLow & 0xfu)) && !afterBarHigh;
    const bool retained = afterBarLow == barLow && afterBarHigh == barHigh;
    if (afterIdentity != identity || beforeCommand == UINT32_MAX || (beforeCommand & 6u) != 2u ||
        afterCommand == UINT32_MAX || (afterCommand & 6u) || (!cleared && !retained)) {
        kprintf("XGPU XDMA wifi sbr endpoint id=%x command=%x/%x bar=%x/%x\n",
                afterIdentity, beforeCommand, afterCommand, afterBarLow, afterBarHigh);
        return false;
    }
    kprintf("XGPU XDMA wifi sbr endpoint-reset=1 command=%x/%x bar=%s\n",
            beforeCommand, afterCommand, cleared ? "cleared" : "retained");
    return true;
}

// Run before publishing the network interface, so no user clients can submit
// during shutdown. The first scan proves a fully running radio before reset.
static bool wifiWarmReset(const WifiMmio &parf, const WifiMmio &phy,
                          const WifiMmio &dbi, const WifiMmio &conf,
                          const WifiMmio &mhi, const WifiMmio &gcc, uint64_t mapBytes,
                          const nw_lx_platform &plat, const nw_board &board,
                          const nw_control_transport &control, bool guardProbe)
{
    constexpr uint32_t MsiEnable = 1u << 16;
    if (!wifiResetScan("before-reset")) return false;
    if (!gWifiPcieCap || !gWifiMsiCap) {
        kprintf("XGPU XDMA wifi warm-reset failed step=capabilities pcie=%x msi=%x\n",
                gWifiPcieCap, gWifiMsiCap);
        return false;
    }
    const uint32_t identity = conf.rd(0x00u);
    const uint32_t barLow = conf.rd(0x10u), barHigh = conf.rd(0x14u);
    if (identity != 0x110e17cbu || !(barLow & 0xfffffff0u) || barLow == UINT32_MAX || barHigh == UINT32_MAX) {
        kprintf("XGPU XDMA wifi sbr endpoint preflight id=%x bar=%x\n", identity, barLow);
        return false;
    }
    const uint32_t devControl = conf.rd(gWifiPcieCap + 8u);
    const uint32_t msiHeader = conf.rd(gWifiMsiCap);
    const bool msi64 = (msiHeader & (1u << 23)) != 0u;
    const uint32_t msiDataOffset = gWifiMsiCap + (msi64 ? 12u : 8u);
    const uint32_t msiData = conf.rd(msiDataOffset);
    if (devControl == UINT32_MAX || msiHeader == UINT32_MAX || msiData == UINT32_MAX) {
        kprintf("XGPU XDMA wifi warm-reset failed step=save-config\n");
        return false;
    }
    const WifiRootDmaState savedRootDma = wifiReadRootDmaState(parf, dbi);
    if (!savedRootDma.valid()) {
        kprintf("XGPU XDMA wifi warm-reset failed step=root-dma-preflight command=%x cfg=%x entry=%x\n",
                savedRootDma.command, savedRootDma.config, savedRootDma.entry);
        return false;
    }

    nw_wifi_stop();
    if (!wifiBlockBusMaster(conf) ||
        !wifiWaitClear(conf, gWifiPcieCap + 8u, 1u << 21, 1000, 100)) {
        kprintf("XGPU XDMA wifi warm-reset failed step=drain\n");
        return false;
    }
    const bool denied = guardProbe && wifiGuardFetch(conf, mhi, mapBytes);
    if (guardProbe && (!wifiBlockBusMaster(conf) ||
        !wifiWaitClear(conf, gWifiPcieCap + 8u, 1u << 21, 1000, 100))) return false;
    if (native_ufs_wifi_dma_park()) {
        kprintf("XGPU XDMA wifi warm-reset failed step=park\n");
        return false;
    }
    if (guardProbe && !denied) {
        kprintf("XGPU XDMA wifi warm-reset failed step=guard-fault\n");
        return false;
    }
    const uint32_t beforeCommand = conf.rd(0x04u);
    if (beforeCommand == UINT32_MAX || (beforeCommand & 6u) != 2u) {
        kprintf("XGPU XDMA wifi sbr endpoint preflight command=%x\n", beforeCommand);
        return false;
    }
    if (!wifiResetSecondaryBus(parf, phy, dbi, gcc) ||
        !wifiConfirmEndpointReset(conf, identity, beforeCommand, barLow, barHigh) ||
        !wifiRestoreRootDmaState(parf, dbi, savedRootDma)) return false;
    if (denied && native_ufs_wifi_dma_ack_fault()) return false;
    const uint32_t afterMsi = conf.rd(gWifiMsiCap);
    if (afterMsi == UINT32_MAX || (afterMsi & 0xffffu) != (msiHeader & 0xffffu)) {
        kprintf("XGPU XDMA wifi warm-reset failed step=msi-capability\n");
        return false;
    }
    const uint32_t msiAddress = static_cast<uint32_t>(gWifiMsiSinkIova);
    conf.wr(gWifiMsiCap, msiHeader & ~MsiEnable);
    if (conf.rd(gWifiMsiCap) & MsiEnable) return false;
    conf.wr(0x10u, barLow);
    conf.wr(0x14u, barHigh);
    conf.wr(gWifiPcieCap + 8u, devControl & 0xffffu);
    conf.wr(gWifiMsiCap + 4u, msiAddress);
    if (msi64) conf.wr(gWifiMsiCap + 8u, 0u);
    conf.wr(msiDataOffset, msiData & 0xffffu);
    if (conf.rd(0x10u) != barLow || conf.rd(0x14u) != barHigh ||
        conf.rd(gWifiMsiCap + 4u) != msiAddress || (msi64 && conf.rd(gWifiMsiCap + 8u)) ||
        (conf.rd(msiDataOffset) & 0xffffu) != (msiData & 0xffffu)) {
        kprintf("XGPU XDMA wifi warm-reset failed step=restore-config\n");
        return false;
    }
    if (!wifiArenaInit(gWifiArena.va, gWifiArena.iova, gWifiArena.bytes) || native_ufs_wifi_dma_resume()) {
        kprintf("XGPU XDMA wifi warm-reset failed step=reattach\n");
        return false;
    }
    conf.wr(gWifiMsiCap, msiHeader);
    const uint32_t restoredMsi = conf.rd(gWifiMsiCap);
    if (restoredMsi == UINT32_MAX || ((restoredMsi ^ msiHeader) & MsiEnable)) {
        kprintf("XGPU XDMA wifi warm-reset failed step=restore-msi-enable\n");
        return false;
    }
    const int controlRc = nw_wifi_control_transport_set(&control);
    if (controlRc != NW_CONTROL_OK) {
        kprintf("XGPU XDMA wifi warm-reset failed step=transport rc=%d\n", controlRc);
        return false;
    }
    const uint32_t command = conf.rd(0x04u);
    if (command == 0xffffffffu) return false;
    conf.wr(0x04u, (command & 0xffffu) | 6u);
    const uint32_t enabled = conf.rd(0x04u);
    if (enabled == 0xffffffffu || (enabled & 6u) != 6u) return false;
    nw_wifi_set_platform(&plat);
    wifiClearStartupEvidence();
    const int restart = nw_wifi_start(&plat, &board);
    nw_wifi_irq_mode(0);
    const bool complete = !restart && wifiResetScan("after-reset");
    if (!complete) {
        uint32_t fault[8] = {};
        const int observed = native_ufs_extra_fault ? native_ufs_extra_fault(fault) : 0;
        kprintf("XGPU XDMA wifi restart-fault observed=%d gfsr=%x fsr=%x far=%08x%08x fsynr=%x bank=%u\n",
                observed, fault[0], fault[1], fault[3], fault[2], fault[4], fault[6]);
        wifiLogLink("after-reset-failed");
        if (wifiRootLinkUp(dbi)) wifiLogMhiBar("after-reset-failed");
    }
    kprintf("XGPU XDMA wifi warm-reset passed=%u start=%d\n", complete, restart);
    return complete;
}

static void xuanyuan_wifi_s1_worker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "xuanyuan-wifi-s1");
    uint32_t xwf = 0;
    if (!PE_parse_boot_argn("xwf", &xwf, sizeof(xwf)) || xwf == 0u) {
        (void)thread_terminate(current_thread());
        return;
    }
    if (xwf == 5u) {
        const uint64_t deadline = wifiNowMs() + 60000u;
        while (native_gpu_addon_stage != 5 || native_gpu_addon_status != 0) {
            if (wifiNowMs() >= deadline) {
                kprintf("XGPU XWIFI BOOT firmware timeout stage=%d status=%d\n",
                    (int)native_gpu_addon_stage, (int)native_gpu_addon_status);
                (void)thread_terminate(current_thread());
                return;
            }
            IOSleep(25);
        }
        kprintf("XGPU XWIFI BOOT firmware ready ms=%llu\n", (unsigned long long)wifiNowMs());
    } else {
        IOSleep(2000);
    }
    kprintf("XGPU XWIFI S1 START mode=%u\n", xwf);

    // 1. RPMh cmd-db lookup & DRV-2 voting
    WifiMmio cmdDbWin(0x81c60000ULL, 0x20000ULL);
    WifiMmio drv2Win(0x16520000ULL, 0x10000ULL);
    if (!cmdDbWin.ok() || !drv2Win.ok()) {
        kprintf("XGPU XWIFI FAIL step=rpmh-map cmd=%d drv2=%d\n", cmdDbWin.ok(), drv2Win.ok());
        (void)thread_terminate(current_thread());
        return;
    }

    auto *db = static_cast<Sm8750CmdDb *>(IOMalloc(sizeof(Sm8750CmdDb)));
    if (!db) {
        kprintf("XGPU XWIFI FAIL step=cmddb-alloc\n");
        (void)thread_terminate(current_thread());
        return;
    }
    const Sm8750RpmhIo dbIo = {&cmdDbWin, WifiMmio::ioRead, nullptr, nullptr};
    const Sm8750RpmhIo drv2Io = {&drv2Win, WifiMmio::ioRead, WifiMmio::ioWrite, WifiMmio::ioDelay};
    const int cpRc = Sm8750CmdDbCopy(&dbIo, db);
    if (cpRc != Sm8750RpmhOk) {
        kprintf("XGPU XWIFI FAIL step=cmddb-copy rc=%d\n", cpRc);
        IOFree(db, sizeof(Sm8750CmdDb));
        (void)thread_terminate(current_thread());
        return;
    }

    struct RailSpec { const char *name; uint32_t mv, mode; bool isClk; uint32_t addr; int rc; };
    RailSpec vrms[] = {
        {"ldof3", 1800, 7, false, 0, -99},
        {"ldof2", 1200, 7, false, 0, -99},
        {"smpd4",  876, 0, false, 0, -99},
        {"smpf5",  876, 0, false, 0, -99},
        {"smpg3", 1860, 0, false, 0, -99},
        {"smpi7", 1312, 0, false, 0, -99},
        {"clka1",    0, 0, true,  0, -99},
        {"clka3",    0, 0, true,  0, -99},
    };
    for (auto &r : vrms) {
        r.rc = Sm8750CmdDbVrm(db, r.name, &r.addr);
    }
    gWifiDrv2 = &drv2Win;
    for (auto &ol : gWifiOlRails) {
        ol.addr = 0u;
        ol.votedMv = ol.minMv;
        for (const auto &r : vrms) {
            if (!strcmp(r.name, ol.name) && r.rc == Sm8750RpmhOk) ol.addr = r.addr;
        }
    }
    struct BcmSpec { const char *name; uint32_t data; uint32_t addr; int rc; };
    BcmSpec bcms[] = {
        {"SN4", Sm8750BcmCommand(1, 1, 0x1000, 0x1000), 0, -99},
        {"SH1", Sm8750BcmCommand(1, 1, 1, 1), 0, -99},
        {"ACV", Sm8750BcmCommand(1, 1, 1, 1), 0, -99},
        {"SH0", Sm8750BcmCommand(1, 1, 0x1000, 0x1000), 0, -99},
        {"MC0", Sm8750BcmCommand(1, 1, 0x1000, 0x1000), 0, -99},
    };
    for (auto &b : bcms) {
        Sm8750CmdDbEntry ent = {};
        b.rc = Sm8750CmdDbFind(db, b.name, Sm8750CmdDbSlaveBcm, &ent);
        if (b.rc == Sm8750RpmhOk) b.addr = ent.addr;
    }
    uint32_t antennaVrm = 0u;
    const int antennaLookup = xwf >= 4u ? Sm8750CmdDbVrm(db, "ldok6", &antennaVrm) : 0;
    IOFree(db, sizeof(Sm8750CmdDb));
    db = nullptr;

    kprintf("XGPU XWIFI CMDDB vrm=%x/%x/%x/%x/%x/%x clks=%x/%x bcm=%x/%x/%x/%x/%x\n",
        vrms[0].addr, vrms[1].addr, vrms[2].addr, vrms[3].addr,
        vrms[4].addr, vrms[5].addr, vrms[6].addr, vrms[7].addr,
        bcms[0].addr, bcms[1].addr, bcms[2].addr, bcms[3].addr, bcms[4].addr);

    if (xwf >= 2u) {
        int vrmFail = 0;
        for (const auto &r : vrms) {
            if (r.rc != Sm8750RpmhOk || !r.addr) { ++vrmFail; continue; }
            Sm8750RpmhCmd cmds[3] = {};
            unsigned n = 0;
            if (!r.isClk) {
                cmds[n++] = {r.addr + 0u, r.mv};
                if (r.mode != 0u) cmds[n++] = {r.addr + 8u, r.mode};
            }
            cmds[n++] = {r.addr + 4u, 1u};
            Sm8750RpmhResult res = {};
            const int wrc = Sm8750RpmhWriteActive(&drv2Io, cmds, n, (1u << n) - 1u, &res);
            if (wrc != Sm8750RpmhOk) {
                ++vrmFail;
                kprintf("XGPU XWIFI VRM FAIL name=%s rc=%d step=%u tcs=%u\n", r.name, wrc, res.step, res.tcs);
            }
        }
        int bcmFail = 0;
        for (const auto &b : bcms) {
            if (b.rc != Sm8750RpmhOk || !b.addr) { ++bcmFail; continue; }
            const Sm8750RpmhCmd cmd = {b.addr, b.data};
            Sm8750RpmhResult res = {};
            const int wrc = Sm8750RpmhWriteActive(&drv2Io, &cmd, 1u, 1u, &res);
            if (wrc != Sm8750RpmhOk) {
                ++bcmFail;
                kprintf("XGPU XWIFI BCM FAIL name=%s rc=%d step=%u tcs=%u\n", b.name, wrc, res.step, res.tcs);
            }
        }
        kprintf("XGPU XWIFI RPMH vrm_fail=%d bcm_fail=%d\n", vrmFail, bcmFail);
        if (xwf >= 4u) {
            int rc = antennaLookup;
            if (rc == Sm8750RpmhOk && antennaVrm) {
                const Sm8750RpmhCmd cmds[] = {
                    {antennaVrm, 1800u}, {antennaVrm + 8u, 7u}, {antennaVrm + 4u, 1u},
                };
                Sm8750RpmhResult res = {};
                rc = Sm8750RpmhWriteActive(&drv2Io, cmds, 3u, 7u, &res);
            }
            kprintf("XGPU XWIFI ANT_SHARE addr=%x mv=1800 rc=%d\n", antennaVrm, rc);
            for (const auto &r : vrms) {
                if (r.isClk || r.mode != 0u || r.rc != Sm8750RpmhOk || !r.addr) continue;
                uint32_t mv = r.mv;
                for (auto &ol : gWifiOlRails) {
                    if (!strcmp(ol.name, r.name)) { mv = ol.minMv; break; }
                }
                const Sm8750RpmhCmd buckCmds[3] = {{r.addr + 0u, mv}, {r.addr + 8u, 7u}, {r.addr + 4u, 1u}};
                Sm8750RpmhResult mres = {};
                const int mrc = Sm8750RpmhWriteActive(&drv2Io, buckCmds, 3u, 7u, &mres);
                if (mrc != Sm8750RpmhOk) {
                    for (auto &ol : gWifiOlRails) {
                        if (!strcmp(ol.name, r.name)) { ol.votedMv = 0u; break; }
                    }
                }
                kprintf("XGPU XWIFI BUCK_NPM name=%s mv=%u rc=%d\n", r.name, mv, mrc);
            }
        }
        if (vrmFail != 0 || bcmFail != 0) {
            (void)thread_terminate(current_thread());
            return;
        }
    }

    // 2. SPMI PMK8550 GPIO3 (PPID 0x0ba) 32 kHz sleep clock
    WifiMmio spmiCore(0x0c400000ULL, 0x3000ULL);
    WifiMmio spmiCnfg(0x0c42d000ULL, 0x4000ULL);
    WifiMmio spmiObs(0x0c440000ULL, 0x8000ULL);
    if (!spmiCore.ok() || !spmiCnfg.ok() || !spmiObs.ok()) {
        kprintf("XGPU XWIFI FAIL step=spmi-map\n");
        (void)thread_terminate(current_thread());
        return;
    }
    const uint32_t apids = spmiCore.rd(4u) & 0x7ffu;
    int slpApid = -1;
    uint32_t slpOwner = 0xffu;
    if (apids > 0u && apids <= 1024u) {
        for (uint32_t i = 0; i < apids; ++i) {
            const uint32_t map = spmiCore.rd(0x2000u + 4u * i);
            if (map != 0u && ((map >> 8) & 0xfffu) == 0x0bau) {
                const uint32_t own = spmiCnfg.rd(4u * i) & 7u;
                if (slpApid < 0 || own == 0u) {
                    slpApid = int(i);
                    slpOwner = own;
                }
            }
        }
    }
    if (slpApid >= 0) {
        uint8_t b40 = 0xee, b41 = 0xee, b42 = 0xee, b44 = 0xee, b46 = 0xee;
        (void)wifiSpmiRead8(spmiObs, slpApid, 0x40, &b40);
        (void)wifiSpmiRead8(spmiObs, slpApid, 0x41, &b41);
        (void)wifiSpmiRead8(spmiObs, slpApid, 0x42, &b42);
        (void)wifiSpmiRead8(spmiObs, slpApid, 0x44, &b44);
        (void)wifiSpmiRead8(spmiObs, slpApid, 0x46, &b46);
        int wrc = 0;
        if (xwf >= 2u) {
            WifiMmio spmiCh(0x0c500000ULL + 0x1000ULL * uint64_t(slpApid), 0x1000ULL);
            if (!spmiCh.ok()) {
                wrc = -99;
            } else {
                wrc = wifiSpmiWrite8(spmiCh, 0x42, 5);
                if (wrc == 0) wrc = wifiSpmiWrite8(spmiCh, 0x41, 0);
                if (wrc == 0) wrc = wifiSpmiWrite8(spmiCh, 0x44, 2);
                if (wrc == 0) wrc = wifiSpmiWrite8(spmiCh, 0x40, 1);
                if (wrc == 0) wrc = wifiSpmiWrite8(spmiCh, 0x46, 0x80);
            }
        }
        uint8_t a40 = 0xee, a41 = 0xee, a42 = 0xee, a44 = 0xee, a46 = 0xee;
        (void)wifiSpmiRead8(spmiObs, slpApid, 0x40, &a40);
        (void)wifiSpmiRead8(spmiObs, slpApid, 0x41, &a41);
        (void)wifiSpmiRead8(spmiObs, slpApid, 0x42, &a42);
        (void)wifiSpmiRead8(spmiObs, slpApid, 0x44, &a44);
        (void)wifiSpmiRead8(spmiObs, slpApid, 0x46, &a46);
        kprintf("XGPU XWIFI SLPCLK apid=%d own=%u rc=%d bef=%02x/%02x/%02x/%02x/%02x aft=%02x/%02x/%02x/%02x/%02x\n",
            slpApid, slpOwner, wrc, b40, b41, b42, b44, b46, a40, a41, a42, a44, a46);
    }

    // 3. TLMM & GCC snapshot (+ bring-up if xwf >= 2)
    WifiMmio tlmm(0x0f100000ULL, 0x100000ULL);
    WifiMmio gcc(0x00100000ULL, 0x200000ULL);
    if (!tlmm.ok() || !gcc.ok()) {
        kprintf("XGPU XWIFI FAIL step=tlmm-gcc-map\n");
        (void)thread_terminate(current_thread());
        return;
    }
    if (xwf < 2u) goto done;
    gWifiTlmm = &tlmm;
    if (xwf >= 4u) wifiSetupRfPowerRequests(tlmm);

    wifiTlmmPin(tlmm, 149u, 1u << 9, 1);
    wifiTlmmPin(tlmm, 151u, 1u << 9, 1);
    wifiTlmmPin(tlmm, 148u, 3u, -1);
    wifiTlmmPin(tlmm, 150u, 3u, -1);
    wifiTlmmPin(tlmm, 102u, 1u | (1u << 9), 0);
    wifiTlmmPin(tlmm, 103u, 3u | (1u << 2), -1);
    wifiTlmmPin(tlmm, 16u, 1u | (7u << 6) | (1u << 9), 0);
    IOSleep(150);
    wifiTlmmPin(tlmm, 16u, 1u | (7u << 6) | (1u << 9), 1);
    IOSleep(100);

    // 4. GCC GDSCs, clocks, TCSR refclk & BCR resets
    gcc.wr(0x5214cu, gcc.rd(0x5214cu) & ~((1u << 0) | (1u << 2)));
    for (unsigned t = 0; t < 5000u; ++t) {
        if ((gcc.rd(0x6b004u) & (1u << 31)) && (gcc.rd(0x6c000u) & (1u << 31))) break;
        IODelay(10);
    }
    if (!(gcc.rd(0x6b004u) & (1u << 31)) || !(gcc.rd(0x6c000u) & (1u << 31))) {
        kprintf("XGPU XWIFI FAIL step=gdsc g0=%x g1=%x\n", gcc.rd(0x6b004u), gcc.rd(0x6c000u));
        goto done;
    }

    gcc.wr(0x6b088u, 0u);
    gcc.wr(0x6b084u, gcc.rd(0x6b084u) | 1u);
    gcc.wr(0x6b06cu, (6u << 8) | 5u);
    gcc.wr(0x6b068u, gcc.rd(0x6b068u) | 1u);
    (void)wifiWaitClear(gcc, 0x6b084u, 1u, 100u, 100u);
    (void)wifiWaitClear(gcc, 0x6b068u, 1u, 100u, 100u);
    gcc.wr(0x6b080u, (gcc.rd(0x6b080u) & ~3u) | 2u);
    gcc.wr(0x52008u, gcc.rd(0x52008u) | 0x7fu);
    gcc.wr(0x52000u, gcc.rd(0x52000u) | (1u << 11) | (1u << 12) | (1u << 19) | (1u << 20) | (1u << 22));
    gcc.wr(0x10050u, gcc.rd(0x10050u) & ~2u);
    gcc.wr(0x10068u, gcc.rd(0x10068u) & ~2u);
    gcc.wr(0x6b018u, gcc.rd(0x6b018u) & ~2u);
    gcc.wr(0x6b020u, gcc.rd(0x6b020u) & ~2u);
    gcc.wr(0x6b030u, gcc.rd(0x6b030u) & ~2u);
    gcc.wr(0x6b040u, gcc.rd(0x6b040u) & ~2u);
    IODelay(50);
    kprintf("XGPU XWIFI NOC_CG axicg=%x ahbcg=%x slv=%x mstr=%x cfg=%x anoc_ahb=%x\n",
        gcc.rd(0x10068u), gcc.rd(0x6b018u), gcc.rd(0x6b020u),
        gcc.rd(0x6b030u), gcc.rd(0x6b040u), gcc.rd(0x10050u));

    {
        WifiMmio tcsr(0x0f204000ULL, 0x1000ULL);
        if (!tcsr.ok()) {
            kprintf("XGPU XWIFI FAIL step=tcsr-map\n");
            goto done;
        }
        tcsr.wr(8u, tcsr.rd(8u) | 1u);
        IODelay(200);
    }

    {
        static const uint32_t req[4] = {0x6b020u, 0x6b030u, 0x6b040u, 0x6b044u};
        uint32_t offMask = 0u;
        for (unsigned poll = 0; poll < 100u; ++poll) {
            offMask = 0u;
            for (unsigned i = 0; i < 4u; ++i) {
                if (gcc.rd(req[i]) & (1u << 31)) offMask |= (1u << i);
            }
            if (offMask == 0u) break;
            IODelay(100);
        }
        if (offMask != 0u) {
            kprintf("XGPU XWIFI FAIL step=clk-off mask=%x\n", offMask);
            goto done;
        }
    }

    gcc.wr(0x6b000u, gcc.rd(0x6b000u) | 1u);
    IODelay(1000);
    gcc.wr(0x6b000u, gcc.rd(0x6b000u) & ~1u);
    IODelay(1000);
    gcc.wr(0x6c01cu, gcc.rd(0x6c01cu) | 1u);
    IODelay(1000);
    gcc.wr(0x6c01cu, gcc.rd(0x6c01cu) & ~1u);
    IODelay(1000);

    // 5. PARF + QMP PHY + DBI + PERST# + LTSSM
    {
        WifiMmio parf(0x01c00000ULL, 0x3000ULL);
        WifiMmio phy(0x01c06000ULL, 0x2000ULL);
        WifiMmio dbi(0x40000000ULL, 0x1000ULL);
        if (!parf.ok() || !phy.ok() || !dbi.ok()) {
            kprintf("XGPU XWIFI FAIL step=parf-phy-dbi-map\n");
            goto done;
        }
        gWifiDbi = &dbi;
        gWifiParf = &parf;
        parf.wr(0x1000u, 4u);
        parf.wr(0x40u, parf.rd(0x40u) & ~1u);
        parf.wr(0x350u, 0x40000000u);
        parf.wr(0x354u, 0u);
        parf.wr(0x634u, 0x40001000u);
        parf.wr(0x638u, 0u);
        parf.wr(0x358u, 0u);
        parf.wr(0x35cu, 0x80000000u);
        const uint32_t parfSys0 = parf.rd(0x00u);
        const uint32_t parfMhi0 = parf.rd(0x174u);
        const uint32_t parfHalt0 = parf.rd(0x1a8u);
        const uint32_t parfQ2a0 = parf.rd(0x1acu);
        const uint32_t parfNs0 = parf.rd(0x3d4u);
        parf.wr(0x00u, parfSys0 & ~(1u << 29));
        parf.wr(0x174u, parfMhi0 | (1u << 4));
        parf.wr(0x20u, parf.rd(0x20u) & ~(1u << 5));
        parf.wr(0x1a8u, parfHalt0 | (1u << 31));

        static const uint32_t phySeq[][3] = {
    {0x440, 0x3, 0},
    {0xc0, 0x1, 0},
    {0xcc, 0x62, 0},
    {0xd0, 0x2, 0},
    {0x60, 0xf8, 0},
    {0x64, 0x1, 0},
    {0x0, 0x93, 0},
    {0x4, 0x1, 0},
    {0xe0, 0x90, 0},
    {0xe4, 0x82, 0},
    {0xf4, 0x7, 0},
    {0x70, 0x2, 0},
    {0x10, 0x2, 0},
    {0x74, 0x16, 0},
    {0x14, 0x16, 0},
    {0x78, 0x36, 0},
    {0x18, 0x36, 0},
    {0x110, 0x8, 0},
    {0xbc, 0xa, 0},
    {0x120, 0x42, 0},
    {0x80, 0x4, 0},
    {0x84, 0xd, 0},
    {0x20, 0xa, 0},
    {0x24, 0x1a, 0},
    {0x88, 0x41, 0},
    {0x28, 0x34, 0},
    {0x90, 0xab, 0},
    {0x94, 0xaa, 0},
    {0x98, 0x1, 0},
    {0x30, 0x55, 0},
    {0x34, 0x55, 0},
    {0x38, 0x1, 0},
    {0x140, 0x14, 0},
    {0x164, 0x34, 0},
    {0x3c, 0x1, 0},
    {0x1c, 0x4, 0},
    {0x174, 0x16, 0},
    {0x1bc, 0xf, 0},
    {0x170, 0xa0, 0},
    {0x13a4, 0x38, 0},
    {0x12dc, 0x11, 0},
    {0x1360, 0xbf, 0},
    {0x1364, 0xbf, 0},
    {0x1368, 0xb7, 0},
    {0x136c, 0xea, 0},
    {0x135c, 0x3f, 0},
    {0x1374, 0x9, 0},
    {0x1378, 0x49, 0},
    {0x137c, 0x1b, 0},
    {0x1380, 0x8f, 0},
    {0x1370, 0xd1, 0},
    {0x1388, 0x9, 0},
    {0x138c, 0x49, 0},
    {0x1390, 0x1b, 0},
    {0x1394, 0x8f, 0},
    {0x1384, 0xd1, 0},
    {0x12c4, 0x3e, 0},
    {0x12c8, 0x1e, 0},
    {0x12cc, 0xd2, 0},
    {0x1208, 0x9, 0},
    {0x1214, 0x5, 0},
    {0x124c, 0x8, 0},
    {0x1250, 0x8, 0},
    {0x12d8, 0x9, 0},
    {0x1318, 0x1c, 0},
    {0x131c, 0x60, 0},
    {0x12f8, 0x7, 0},
    {0x13f8, 0x8, 0},
    {0x1800, 0x0, 0},
    {0x1084, 0x35, 0},
    {0x108c, 0x10, 0},
    {0x1090, 0x31, 0},
    {0x1094, 0x7f, 0},
    {0x10e4, 0x2, 0},
    {0x1040, 0x8, 0},
    {0x103c, 0x14, 0},
    {0x1ba4, 0x38, 0},
    {0x1adc, 0x11, 0},
    {0x1b60, 0xbf, 0},
    {0x1b64, 0xbf, 0},
    {0x1b68, 0xb7, 0},
    {0x1b6c, 0xea, 0},
    {0x1b5c, 0x3f, 0},
    {0x1b74, 0x9, 0},
    {0x1b78, 0x49, 0},
    {0x1b7c, 0x1b, 0},
    {0x1b80, 0x8f, 0},
    {0x1b70, 0xd1, 0},
    {0x1b88, 0x9, 0},
    {0x1b8c, 0x49, 0},
    {0x1b90, 0x1b, 0},
    {0x1b94, 0x8f, 0},
    {0x1b84, 0xd1, 0},
    {0x1ac4, 0x3e, 0},
    {0x1ac8, 0x1e, 0},
    {0x1acc, 0xd2, 0},
    {0x1a08, 0x9, 0},
    {0x1a14, 0x5, 0},
    {0x1a4c, 0x8, 0},
    {0x1a50, 0x8, 0},
    {0x1ad8, 0x9, 0},
    {0x1b18, 0x1c, 0},
    {0x1b1c, 0x60, 0},
    {0x1af8, 0x7, 0},
    {0x1bf8, 0x8, 0},
    {0x1884, 0x35, 0},
    {0x188c, 0x10, 0},
    {0x1890, 0x31, 0},
    {0x1894, 0x7f, 0},
    {0x18e4, 0x2, 0},
    {0x1840, 0x8, 0},
    {0x183c, 0x14, 0},
    {0x4dc, 0x5, 0},
    {0x588, 0x77, 0},
    {0x598, 0xb, 0},
    {0x8a4, 0x1e, 0},
    {0x8f4, 0x27, 0},
    {0x5e4, 0xf, 0},
    {0x80c, 0x1d, 0},
    {0x814, 0x7, 0},
    {0x820, 0xc1, 0},
    {0x894, 0x0, 0},
    {0x8f8, 0x1f, 0},
    {0x5d0, 0x8c, 0},
    {0x568, 0x17, 0},
    {0x570, 0x2e, 0},
    {0x400, 0x0, 0},
    {0x444, 0x3, 0},
        };
        for (unsigned i = 0; i < sizeof(phySeq) / sizeof(phySeq[0]); ++i) {
            if (phySeq[i][0] == 0x400u || phySeq[i][0] == 0x444u) continue;
            phy.wr(phySeq[i][0], phySeq[i][1]);
            if (phySeq[i][2]) IODelay(phySeq[i][2]);
        }
        gcc.wr(0x6b080u, gcc.rd(0x6b080u) & ~3u);
        phy.wr(0x400u, 0u);
        phy.wr(0x444u, 3u);
        IODelay(1000);
        const bool phyReady = wifiWaitClear(phy, 0x414u, 1u << 6, 500u, 100u);
        kprintf("XGPU XWIFI PHY ready=%d status=%x pipe=%x\n",
            phyReady ? 1 : 0, phy.rd(0x414u), gcc.rd(0x6b054u));
        if (!phyReady) {
            kprintf("XGPU XWIFI FAIL step=phy\n");
            goto done;
        }

        const uint32_t rpId = dbi.rd(0x00u);
        dbi.wr(0x10u, 0u);
        dbi.wr(0x14u, 0u);
        dbi.wr(0x18u, 0x00010100u);
        dbi.wr(0x30u, 0x0000ffffu);
        dbi.wr(0x1cu, 0x000000f0u);
        dbi.wr(0x30u, 0u);
        dbi.wr(0x2cu, 0u);
        dbi.wr(0x24u, 0x0000fff0u);
        dbi.wr(0x28u, 0u);
        dbi.wr(0x04u, dbi.rd(0x04u) | 6u);
        uint32_t rpCtl2 = 0xffffffffu;
        {
            uint32_t rpCapPre = dbi.rd(0x34u) & 0xfcu;
            for (unsigned guard = 0; rpCapPre >= 0x40u && rpCapPre < 0x100u && guard < 16u; ++guard) {
                const uint32_t w = dbi.rd(rpCapPre);
                if ((w & 0xffu) == 0x10u) {
                    dbi.wr(rpCapPre + 0x30u, (dbi.rd(rpCapPre + 0x30u) & ~0xfu) | 2u);
                    rpCtl2 = dbi.rd(rpCapPre + 0x30u);
                    break;
                }
                rpCapPre = (w >> 8) & 0xfcu;
            }
        }

        IOSleep(100);
        wifiTlmmPin(tlmm, 102u, 1u | (1u << 9), 1);
        IODelay(1000);
        parf.wr(0x1b0u, parf.rd(0x1b0u) | (1u << 8));

        uint32_t d0 = 0u, d1 = 0u;
        unsigned ms = 0u;
        for (; ms < 1000u; ++ms) {
            d0 = dbi.rd(0x728u);
            d1 = dbi.rd(0x72cu);
            if ((d1 & (1u << 4)) && (d0 & 0x3fu) == 0x11u) break;
            IOSleep(1);
        }
        const uint32_t lnkCtlSt = dbi.rd(0x80u);
        kprintf("XGPU XWIFI LINK up=%d ms=%u rp=%x ltssm=%x dbg1=%x lnk=%x\n",
            ms < 1000u ? 1 : 0, ms, rpId, d0 & 0x3fu, d1, lnkCtlSt);
        if (ms >= 1000u) {
            kprintf("XGPU XWIFI FAIL step=ltssm\n");
            goto done;
        }

        // 6. BDF-to-SID + iATU + Endpoint Config + BAR0 + MHI/BHI
        for (uint32_t i = 0; i < 256u; ++i) parf.wr(0x2000u + 4u * i, 0u);
        parf.wr(0x2c00u, parf.rd(0x2c00u) & ~1u);
        parf.wr(0x2000u + 4u * 0x15u, (0x100u << 16) | (1u << 8));

        WifiMmio atu(0x40001000ULL, 0x1000ULL);
        WifiMmio conf(0x40100000ULL, 0x1000ULL);
        if (!atu.ok() || !conf.ok()) {
            kprintf("XGPU XWIFI FAIL step=atu-conf-map\n");
            goto done;
        }
        atu.wr(0x08u, 0x40100000u);
        atu.wr(0x0cu, 0u);
        atu.wr(0x10u, 0x401fffffu);
        atu.wr(0x20u, 0u);
        atu.wr(0x14u, 1u << 24);
        atu.wr(0x18u, 0u);
        atu.wr(0x00u, 4u);
        atu.wr(0x04u, 1u << 31);
        IODelay(100);

        const uint32_t epId = conf.rd(0x00u);
        const uint32_t epClass = conf.rd(0x08u);
        kprintf("XGPU XWIFI EP id=%x class=%x\n", epId, epClass);
        if ((epId & 0xffffu) != 0x17cbu) {
            kprintf("XGPU XWIFI FAIL step=ep-id\n");
            goto done;
        }

        const bool translatedDma = xwf >= 3u && native_ufs_wifi_dma_prepare != nullptr;
        if (translatedDma) {
            const uint32_t command = conf.rd(0x04u);
            if (command == 0xffffffffu) goto done;
            conf.wr(0x04u, (command & 0xffffu) & ~4u);
            if (conf.rd(0x04u) & 4u) {
                kprintf("XGPU XWIFI FAIL step=dma-bus-master-off\n");
                goto done;
            }
        }
        conf.wr(0x10u, 0xffffffffu);
        conf.wr(0x14u, 0xffffffffu);
        const uint64_t mask = (uint64_t(conf.rd(0x14u)) << 32) | uint64_t(conf.rd(0x10u) & ~0xfu);
        const uint64_t size = ~mask + 1ull;
        const uint64_t bar = (0x40300000ull + size - 1ull) & ~(size - 1ull);
        kprintf("XGPU XWIFI BAR0 size=%llx bar=%llx\n",
            (unsigned long long)size, (unsigned long long)bar);
        if (size == 0ull || size > 0x2000000ull || bar + size > 0x44000000ull) {
            kprintf("XGPU XWIFI FAIL step=bar0-range\n");
            goto done;
        }

        conf.wr(0x10u, uint32_t(bar) | 4u);
        conf.wr(0x14u, uint32_t(bar >> 32));
        dbi.wr(0x20u, uint32_t((bar >> 16) & 0xfff0u) | uint32_t((bar + size - 1ull) & 0xfff00000u));
        atu.wr(0x208u, uint32_t(bar));
        atu.wr(0x20cu, 0u);
        atu.wr(0x210u, uint32_t(bar + size - 1ull));
        atu.wr(0x220u, 0u);
        atu.wr(0x214u, uint32_t(bar));
        atu.wr(0x218u, 0u);
        atu.wr(0x200u, 0u);
        atu.wr(0x204u, 1u << 31);
        IODelay(100);
        if (translatedDma) {
            const int rc = native_ufs_wifi_dma_prepare(conf.rd(0x04u));
            if (rc) {
                kprintf("XGPU XWIFI FAIL step=isolated-dma rc=%d\n", rc);
                goto done;
            }
            conf.wr(0x04u, (conf.rd(0x04u) & 0xffffu) | 6u);
            if ((conf.rd(0x04u) & 6u) != 6u) {
                kprintf("XGPU XWIFI FAIL step=dma-bus-master-on\n");
                goto done;
            }
        } else {
        conf.wr(0x04u, conf.rd(0x04u) | 6u);
        }
        IODelay(100);

        const uint64_t mapSz = size > 0x100000ull ? 0x100000ull : size;
        WifiMmio mhi(bar, mapSz);
        if (!mhi.ok()) {
            kprintf("XGPU XWIFI FAIL step=mhi-map\n");
            goto done;
        }
        const uint32_t reglen = mhi.rd(0x00u);
        const uint32_t ver = mhi.rd(0x08u);
        const uint32_t bhi = mhi.rd(0x28u);
        const uint32_t bhie = mhi.rd(0x2cu);
        const uint32_t st = mhi.rd(0x48u);
        kprintf("XGPU XWIFI MHI reglen=%x ver=%x bhi=%x bhie=%x st=%x\n", reglen, ver, bhi, bhie, st);

        if (xwf < 3u) goto done;

        // ---- Stage 2A: SMMU 0x1401 DMA + VFS amss20.bin + Peach MhiBoot to Mission Mode ----
        const uint32_t dmaSt = (&native_ufs_extra_stream != nullptr) ? native_ufs_extra_stream : 0u;
        uint8_t *const dmaVa = (&native_ufs_extra_va != nullptr) ? native_ufs_extra_va : nullptr;
        const uint32_t dmaIova = (&native_ufs_extra_iova != nullptr) ? native_ufs_extra_iova : 0u;
        const uint32_t dmaBytes = (&native_ufs_extra_bytes != nullptr) ? native_ufs_extra_bytes : 0u;
        const uint64_t dmaPa = (&native_ufs_extra_phys != nullptr) ? native_ufs_extra_phys : 0ull;
        const uint32_t dmaWc = (&native_ufs_extra_uncached != nullptr) ? native_ufs_extra_uncached : 0u;
        const uint32_t aTested = (&native_ufs_extra_atos[0] != nullptr) ? native_ufs_extra_atos[0] : 0u;
        const uint32_t aFaults = (&native_ufs_extra_atos[1] != nullptr) ? native_ufs_extra_atos[1] : 99u;
        const uint32_t aWrong = (&native_ufs_extra_atos[2] != nullptr) ? native_ufs_extra_atos[2] : 99u;
        const uint32_t aFirst = (&native_ufs_extra_atos[3] != nullptr) ? native_ufs_extra_atos[3] : 0u;
        const uint32_t aParLo = (&native_ufs_extra_atos[4] != nullptr) ? native_ufs_extra_atos[4] : 0u;
        const uint32_t aParHi = (&native_ufs_extra_atos[5] != nullptr) ? native_ufs_extra_atos[5] : 0u;
        const uint32_t aBpaLo = (&native_ufs_extra_atos[6] != nullptr) ? native_ufs_extra_atos[6] : 0u;
        const uint32_t aBpaHi = (&native_ufs_extra_atos[7] != nullptr) ? native_ufs_extra_atos[7] : 0u;
        kprintf("XGPU XWIFI DMA st=%x iova=%x bytes=%x pa=%llx wc=%u atos=%u/%u/%u/%x par=%08x%08x bpa=%08x%08x\n",
            dmaSt, dmaIova, dmaBytes, (unsigned long long)dmaPa, dmaWc,
            aTested, aFaults, aWrong, aFirst, aParHi, aParLo, aBpaHi, aBpaLo);
        const bool dmaReady = translatedDma ? (dmaSt & 0x80000000u) && dmaIova != dmaPa :
                              aTested != 0u && aFaults == 0u && aWrong == 0u;
        if (!dmaVa || dmaBytes < (16u << 20) || !dmaReady) {
            kprintf("XGPU XWIFI FAIL step=dma\n");
            goto done;
        }

        if (xwf >= 4u) {
            int addonSt4 = 0;
            for (unsigned w = 0; w < 30u; ++w) {
                addonSt4 = (&native_gpu_addon_stage != nullptr) ? native_gpu_addon_stage : 0;
                if (addonSt4 >= 1) break;
                IOSleep(500);
            }
            if (addonSt4 < 1) {
                kprintf("XGPU XWIFI FAIL step=addon-stage st=%d\n", addonSt4);
                goto done;
            }
            if (!wifiArenaInit(dmaVa, dmaIova, dmaBytes)) {
                kprintf("XGPU XWIFI FAIL step=arena-init\n");
                goto done;
            }
            {
                uint64_t par = 0ull;
                __asm__ volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(dmaVa) : "memory");
                kprintf("XGPU XWIFI DMA_PAR par=%016llx\n", (unsigned long long)par);
            }
            {
                const uint32_t wifiSlot = dmaSt & 0xffffu;
                const uint32_t wifiBank = (dmaSt >> 16) & 0xffu;
                if ((dmaSt & 0x80000000u) && wifiBank >= 2u && wifiBank < 128u && wifiSlot < 128u) {
                    WifiMmio smmu(0x15000000ULL, 0x100000ULL);
                    if (smmu.ok()) {
                        const uint32_t cbar = smmu.rd(0x1000u + 4u * wifiBank);
                        const uint32_t s2cr = smmu.rd(0xc00u + 4u * wifiSlot);
                        const uint32_t ufsCbar = smmu.rd(0x1000u + 4u * 1u);
                        kprintf("XGPU XWIFI SMMU_COH bank=%u slot=%u cbar=%x s2cr=%x ufs_cbar=%x\n",
                            wifiBank, wifiSlot, cbar, s2cr, ufsCbar);
                    }
                }
            }
            gWifiConf = &conf;
            gWifiMsiSinkIova = dmaIova;
            gWifiPcieCap = 0u;
            gWifiMsiCap = 0u;
            {
                uint32_t rpDev = 0xffffffffu, rpLnk = 0xffffffffu, rpL1ss = 0xffffffffu;
                uint32_t epDev = 0xffffffffu, epLnk = 0xffffffffu, epL1ss = 0xffffffffu;
                uint32_t cap = conf.rd(0x34u) & 0xffu;
                for (unsigned guard = 0; cap >= 0x40u && cap + 16u <= 0x1000u && guard < 48u; ++guard) {
                    const uint32_t w = conf.rd(cap);
                    const uint8_t id = uint8_t(w & 0xffu);
                    const uint8_t next = uint8_t((w >> 8) & 0xffu);
                    if (id == 0x10u) {
                        gWifiPcieCap = cap;
                        const uint32_t dev0 = conf.rd(cap + 0x08u);
                        conf.wr(cap + 0x08u, (dev0 & 0xffffu) & ~((1u << 4) | (1u << 11)));
                        epDev = conf.rd(cap + 0x08u);
                        const uint32_t lnk0 = conf.rd(cap + 0x10u);
                        conf.wr(cap + 0x10u, (lnk0 & 0xffffu) & ~(3u | (1u << 8)));
                        epLnk = conf.rd(cap + 0x10u);
                    } else if (id == 0x05u) {
                        gWifiMsiCap = cap;
                        const bool is64 = ((w >> 16) & 0x80u) != 0u;
                        conf.wr(cap + 4u, dmaIova);
                        if (is64) { conf.wr(cap + 8u, 0u); conf.wr(cap + 12u, 0u); }
                        else { conf.wr(cap + 8u, 0u); }
                        conf.wr(cap, (w & 0xffffu) | ((((w >> 16) & ~0x70u) | 0x20u | 1u) << 16));
                    }
                    cap = next;
                }
                for (uint32_t ecap = 0x100u, guard = 0u;
                     ecap >= 0x100u && ecap + 12u <= 0x1000u && guard < 32u; ++guard) {
                    const uint32_t hdr = conf.rd(ecap);
                    if (hdr == 0u || hdr == 0xffffffffu) break;
                    if ((hdr & 0xffffu) == 0x1eu) {
                        conf.wr(ecap + 8u, conf.rd(ecap + 8u) & ~0xfu);
                        epL1ss = conf.rd(ecap + 8u);
                        break;
                    }
                    ecap = (hdr >> 20) & 0xffcu;
                }
                uint32_t rpCap = dbi.rd(0x34u) & 0xffu;
                for (unsigned guard = 0; rpCap >= 0x40u && rpCap + 20u <= 0x1000u && guard < 48u; ++guard) {
                    const uint32_t w = dbi.rd(rpCap);
                    if ((w & 0xffu) == 0x10u) {
                        const uint32_t dev0 = dbi.rd(rpCap + 0x08u);
                        dbi.wr(rpCap + 0x08u, (dev0 & 0xffffu) & ~((1u << 4) | (1u << 11)));
                        rpDev = dbi.rd(rpCap + 0x08u);
                        const uint32_t lnk0 = dbi.rd(rpCap + 0x10u);
                        dbi.wr(rpCap + 0x10u, (lnk0 & 0xffffu) & ~(3u | (1u << 8)));
                        rpLnk = dbi.rd(rpCap + 0x10u);
                        break;
                    }
                    rpCap = (w >> 8) & 0xffu;
                }
                for (uint32_t ecap = 0x100u, guard = 0u;
                     ecap >= 0x100u && ecap + 12u <= 0x1000u && guard < 32u; ++guard) {
                    const uint32_t hdr = dbi.rd(ecap);
                    if (hdr == 0u || hdr == 0xffffffffu) break;
                    if ((hdr & 0xffffu) == 0x1eu) {
                        dbi.wr(ecap + 8u, dbi.rd(ecap + 8u) & ~0xfu);
                        rpL1ss = dbi.rd(ecap + 8u);
                        break;
                    }
                    ecap = (hdr >> 20) & 0xffcu;
                }
                kprintf("XGPU XWIFI PCIE_TUNING parf_pm=%08x rp_dev=%08x rp_lnk=%08x rp_l1ss=%08x ep_dev=%08x ep_lnk=%08x ep_l1ss=%08x ol=%u/%u/%u/%u\n",
                    parf.rd(0x20u), rpDev, rpLnk, rpL1ss, epDev, epLnk, epL1ss,
                    gWifiOlRails[0].votedMv, gWifiOlRails[1].votedMv, gWifiOlRails[2].votedMv, gWifiOlRails[3].votedMv);
                kprintf("XGPU XWIFI PARF_INIT sys=%08x->%08x mhi=%08x->%08x halt=%08x->%08x q2a=%08x->%08x ns=%08x->%08x rp_bar=%08x/%08x\n",
                    parfSys0, parf.rd(0x00u), parfMhi0, parf.rd(0x174u),
                    parfHalt0, parf.rd(0x1a8u), parfQ2a0, parf.rd(0x1acu),
                    parfNs0, parf.rd(0x3d4u), dbi.rd(0x10u), dbi.rd(0x14u));
                kprintf("XGPU XWIFI DBI_INIT plk=%08x lws=%08x msi=%08x misc1=%08x coh3=%08x ctl2=%08x\n",
                    dbi.rd(0x710u), dbi.rd(0x80cu), dbi.rd(0x820u), dbi.rd(0x8bcu), dbi.rd(0x8e8u), rpCtl2);
                static_assert(sizeof(WifiRasDes) == 52u, "ras des size");
            }
            WifiRasDes rasRc = {}, rasEp = {};
            wifiRasArm(&dbi, rasRc);
            wifiRasArm(&conf, rasEp);
            gWifiRasRc = &rasRc;
            gWifiRasEp = &rasEp;
            kprintf("XGPU XWIFI RAS_ARM rc=%x/%x ep=%x/%x\n",
                rasRc.at, rasRc.on, rasEp.at, rasEp.on);
            kprintf("XGPU XWIFI S2B_CAPS pcie=%x msi=%x bar=%p mapSz=%llx dma=%uMiB\n",
                gWifiPcieCap, gWifiMsiCap, mhi.va(), (unsigned long long)mapSz, dmaBytes >> 20);
            if (!gWifiPcieCap || !gWifiMsiCap || !mhi.va()) {
                kprintf("XGPU XWIFI FAIL step=caps\n");
                goto done;
            }
            wifiLogLink("caps");

            gWifiStartMs = wifiNowMs();
            static const struct nw_lx_platform plat = {
                wifiNowMs, wifiSleepMs, wifiPlatPoll, wifiPlatLog, wifiPlatHalt,
                wifiPlatAlloc, wifiPlatFree, wifiArenaAlloc, wifiArenaFree, wifiDmaMap, wifiDmaSync,
                wifiFwGet, wifiNowNs, wifiNowNs, wifiBusyDelayUs, nullptr, nullptr,
            };
            static struct nw_board board;
            board.bar = mhi.va();
            board.bar_len = size_t(mapSz);
            board.device_id = uint16_t((epId >> 16) & 0xffffu);
            board.msi_cap = uint16_t(gWifiMsiCap);
            board.irq_base = 1000;
            board.cfg_read = wifiCfgRead;
            board.cfg_write = wifiCfgWrite;
            board.msi_target = wifiMsiTarget;
            board.map_phys = nullptr;
            board.diagnostics = 0u;

            const bool systemInterface = xwf == 5u;
            if (systemInterface && !xuanyuan_wifi_publish_net) {
                kprintf("XGPU XWIFI IF unavailable\n");
                goto done;
            }
            static const struct nw_control_transport ctrlTransport = {
                nullptr, wifiCtrlSend, wifiCtrlWake,
            };
            // cfg80211 binds the transport during startup even without a private client.
            uint32_t warmDmaReset = 0;
            const bool wifiResetRequested = translatedDma &&
                PE_parse_boot_argn("xdr", &warmDmaReset, sizeof(warmDmaReset)) && (warmDmaReset & 2u);
            const auto &startupTransport = systemInterface ? gWifiSystemControlTransport : ctrlTransport;
            // Warm-reset scans own the transport until the public endpoint is registered.
            const int ctrlSetRc = systemInterface && !wifiResetRequested ? controlStart() :
                nw_wifi_control_transport_set(&startupTransport);
            kprintf("XGPU XWIFI CTRL_SET rc=%d\n", ctrlSetRc);
            if (ctrlSetRc != NW_CONTROL_OK) goto done;
            gWifiMhi = &mhi;
            nw_wifi_set_platform(&plat);
            wifiClearStartupEvidence();
            const int startRc = nw_wifi_start(&plat, &board);
            nw_wifi_irq_mode(0);
            kprintf("XGPU XWIFI START rc=%d stage=%u err=%d scans=%u bss=%u\n",
                startRc, nw_wifi_stats.stage, nw_wifi_stats.last_err,
                nw_wifi_stats.scans, nw_wifi_stats.bss_seen);
            wifiLogLink("start");
            wifiLogMhiBar("start");
            if (startRc != 0) {
                uint32_t flt[8] = {};
                const int ok = (native_ufs_extra_fault != nullptr) ? native_ufs_extra_fault(flt) : 0;
                kprintf("XGPU XWIFI START_FAIL rc=%d smmu ok=%d gfsr=%x fsr=%x far=%08x%08x fsynr=%x bank=%u\n",
                    startRc, ok, flt[0], flt[1], flt[3], flt[2], flt[4], flt[6]);
                goto done;
            }

            bool ctrlAttached = false;
            bool infoSent = false;
            bool channelsRequested = false;
            bool scanSweepFinished = false;
            bool scanInFlight = false;
            bool smmuLogged = false;
            bool publishAttempted = false;
            unsigned lastSystemScans = 0u;
            uint64_t ctrlSession = 0ull;
            int nextChannel = 0;
            int scansCompleted = 0;
            uint32_t scanFrequency = 0u;
            uint64_t scanDeadline = 0ull;
            uint64_t nextScanAt = 0ull;
            uint64_t nextStatMs = wifiNowMs() + 3000ull;
            uint64_t busySinceUs = 0ull;
            unsigned nextDiagPacket = 0u;
            size_t nextDiagOffset = 0u;
            uint64_t nextDiagAt = 0ull;
            if (wifiResetRequested) {
                const bool recovered = wifiWarmReset(parf, phy, dbi, conf, mhi, gcc, mapSz, plat, board,
                                                     startupTransport, (warmDmaReset & 8u) != 0u);
                const int publishControl = recovered && systemInterface ? controlStart(true) : 0;
                if (!recovered || publishControl) {
                    if (publishControl)
                        kprintf("XGPU XDMA wifi warm-reset failed step=publish-control rc=%d\n", publishControl);
                    if (wifiRootLinkUp(dbi)) wifiBlockBusMaster(conf);
                    (void)native_ufs_wifi_dma_quarantine();
                    for (;;) IOSleep(1000);
                }
            }
            bool dmaScanPending = translatedDma && !wifiResetRequested;
    for (unsigned iter = 0u;; ++iter) {
                if (translatedDma && native_ufs_wifi_dma_failed != nullptr && native_ufs_wifi_dma_failed()) {
                    const uint32_t command = conf.rd(0x04u);
                    conf.wr(0x04u, (command & 0xffffu) & ~4u);
                    uint32_t flt[8] = {};
                    const int ok = native_ufs_extra_fault(flt);
                    kprintf("XGPU XWIFI DMA_QUARANTINE bme=%u status=%d global=%x fsr=%x far=%08x%08x bank=%u\n",
                            !!(conf.rd(0x04u) & 4u), ok, flt[0], flt[1], flt[3], flt[2], flt[6]);
                    // Keep the MMIO and every DMA buffer owned after a fault.
                    for (;;) IOSleep(1000);
                }
                if (dmaScanPending && nw_wifi_stats.stage >= 4u) {
                    dmaScanPending = false;
                    kprintf("XGPU XWIFI DMA_SCAN rc=%d\n", nw_wifi_scan(nullptr, 0));
                }
                const uint64_t t0 = wifiNowNs();
                const int busy = nw_wifi_step();
                const uint64_t t1 = wifiNowNs();
                if (!busy) {
                    busySinceUs = 0ull;
                    IOSleep(scanSweepFinished ? 20u : 2u);
                } else {
                    busySinceUs += (t1 - t0) / 1000ull;
                    if (busySinceUs >= 2000ull) {
                        busySinceUs = 0ull;
                        IOSleep(1);
                    }
                }
                const uint64_t nowMs = wifiNowMs();
                // [24B119-WIFI-NO-FWDIAG] Suppress 5 Hz FW_DIAG hex spam so xylog KMSG retains runtime wifi-net/ath12k logs.
                if (false && nowMs >= nextDiagAt) {
                    nextDiagAt = nowMs + 200u;
                    wifiLogDiagChunk(nextDiagPacket, nextDiagOffset);
                }
                if (!systemInterface && nw_wifi_stats.stage >= 4u && !ctrlAttached) {
                    wifiLogLink("stage4");
                    wifiLogMhiBar("stage4");
                    const int arc = nw_wifi_control_attach(&ctrlSession);
                    ctrlAttached = (arc == 0);
                    kprintf("XGPU XWIFI CTRL_ATTACH rc=%d sess=%llu\n", arc, (unsigned long long)ctrlSession);
                    if (ctrlAttached && !infoSent) {
                        infoSent = true;
                        const int irc = wifiSendCtrlReq(NW_CONTROL_INFO, ctrlSession, 0ull);
                        kprintf("XGPU XWIFI CTRL_INFO_REQ rc=%d\n", irc);
                    }
                }
                const uint64_t curGen = __atomic_load_n(&gWifiCtrlGen, __ATOMIC_ACQUIRE);
                if (systemInterface && nw_wifi_stats.stage >= 4u && !publishAttempted) {
                    publishAttempted = true;
                    const int publishRc = xuanyuan_wifi_publish_net();
                    kprintf("XGPU XWIFI IF_PUBLISH rc=%d ms=%llu\n", publishRc, (unsigned long long)wifiNowMs());
#if defined(XY_ENABLE_BLUETOOTH)
                    if (publishRc == 0)
                        btStartUartProbe();
#endif
                }
                // The Settings interface submits scans through wifid. The
                // private diagnostic sweep is for the standalone probe modes.
                if (!systemInterface && curGen != 0ull && !channelsRequested && nowMs >= nextScanAt) {
                    const int rc = wifiSendCtrlReq(NW_CONTROL_GET_CHANNELS, ctrlSession, curGen);
                    kprintf("XGPU XWIFI CTRL_CHANNELS_REQ rc=%d\n", rc);
                    channelsRequested = (rc == 0);
                    nextScanAt = nowMs + 250u;
                }
                const int channelCount = __atomic_load_n(&gWifiProbeChannelCount, __ATOMIC_ACQUIRE);
                if (!systemInterface && !scanSweepFinished && channelCount >= 0) {
                    const int result = __atomic_exchange_n(&gWifiScanResult, -1, __ATOMIC_ACQ_REL);
                    if (scanInFlight && (result >= 0 || nowMs >= scanDeadline)) {
                        const int status = result >= 0 ? result : NW_CONTROL_TIMED_OUT;
                        kprintf("XGPU XWIFI SCAN_CHANNEL_DONE freq=%u status=%d\n", scanFrequency, status);
                        if (status == NW_CONTROL_OK) ++scansCompleted;
                        scanInFlight = false;
                        nextScanAt = nowMs + 250u;
                    }
                    if (!scanInFlight && nextChannel == channelCount) {
                        kprintf("XGPU XWIFI SCAN_SWEEP_DONE channels=%d completed=%d\n",
                            channelCount, scansCompleted);
                        wifiLogScanBss();
                        scanSweepFinished = true;
                    } else if (!scanInFlight && nowMs >= nextScanAt) {
                        scanFrequency = gWifiProbeChannels[nextChannel++];
                        const int rc = wifiSendCtrlReq(NW_CONTROL_SCAN, ctrlSession, curGen, scanFrequency);
                        kprintf("XGPU XWIFI SCAN_CHANNEL_REQ freq=%u rc=%d\n", scanFrequency, rc);
                        scanInFlight = (rc == 0);
                        scanDeadline = nowMs + 25000u;
                        nextScanAt = nowMs + 250u;
                    }
                }
                if (nowMs >= nextStatMs) {
                    nextStatMs = nowMs + 5000ull;
                    if (systemInterface && nw_wifi_stats.scans != lastSystemScans) {
                        lastSystemScans = nw_wifi_stats.scans;
                        wifiLogScanBss();
                    }
                    kprintf("XGPU XWIFI STAT t=%ums stage=%u scans=%u bss=%u err=%d dma=%zuK/%zuK fail=%u where=%llu/%llx/%llu\n",
                        uint32_t(nowMs - gWifiStartMs), nw_wifi_stats.stage, nw_wifi_stats.scans,
                        nw_wifi_stats.bss_seen, nw_wifi_stats.last_err,
                        gWifiArena.used >> 10, gWifiArena.peak >> 10, gWifiArena.failures,
                        (unsigned long long)nw_wifi_where[0], (unsigned long long)nw_wifi_where[1],
                        (unsigned long long)nw_wifi_where[2]);
                    if (!smmuLogged && (nw_wifi_stats.last_err != 0 || (nowMs - gWifiStartMs) >= 25000ull)) {
                        smmuLogged = true;
                        if (native_ufs_wifi_dma_observe && (native_ufs_extra_stream & 0x80000000u))
                            native_ufs_wifi_dma_observe();
                        uint32_t flt[8] = {};
                        const int ok = (native_ufs_extra_fault != nullptr) ? native_ufs_extra_fault(flt) : 0;
                        kprintf("XGPU XWIFI SMMU_FLT ok=%d gfsr=%x fsr=%x far=%08x%08x fsynr=%x sctlr=%x bank=%u\n",
                            ok, flt[0], flt[1], flt[3], flt[2], flt[4], flt[5], flt[6]);
                    }
                }
            }
            goto done;
        }

        int addonSt = 0;
        for (unsigned w = 0; w < 30u; ++w) {
            addonSt = (&native_gpu_addon_stage != nullptr) ? native_gpu_addon_stage : 0;
            if (addonSt >= 1) break;
            IOSleep(500);
        }
        uint8_t *fwBuf = nullptr;
        uint32_t fwSize = 0u;
        const int fwErr = (xuanyuan_wifi_vfs_read != nullptr && addonSt >= 1)
            ? xuanyuan_wifi_vfs_read("/private/var/ngpu/firmware/peach/amss20.bin", &fwBuf, &fwSize)
            : -1;
        kprintf("XGPU XWIFI FW err=%d size=%u stage=%d\n", fwErr, fwSize, addonSt);
        if (fwErr != 0 || !fwBuf || fwSize < (512u << 10) || fwSize > (16u << 20)) {
            if (fwBuf && fwSize) IOFreeData(fwBuf, fwSize);
            kprintf("XGPU XWIFI FAIL step=fw-read\n");
            goto done;
        }

        constexpr uint32_t kSegSz = 512u << 10, kSblSz = 512u << 10, kMaxSegs = 32u;
        const uint32_t segments = (fwSize + kSegSz - 1u) / kSegSz;
        if (segments > kMaxSegs) {
            IOFreeData(fwBuf, fwSize);
            kprintf("XGPU XWIFI FAIL step=fw-segs\n");
            goto done;
        }

        uint32_t dmaUsed = 0u;
        auto dmaAlloc = [&](uint32_t reqBytes, uint64_t *iovaOut) -> uint8_t * {
            const uint32_t aligned = (reqBytes + 4095u) & ~4095u;
            if (dmaUsed + aligned > dmaBytes) return nullptr;
            uint8_t *va = dmaVa + dmaUsed;
            *iovaOut = uint64_t(dmaIova) + dmaUsed;
            dmaUsed += aligned;
            wifiDmaZero32(va, reqBytes);
            return va;
        };

        uint64_t segIova[kMaxSegs] = {};
        for (uint32_t i = 0; i < segments; ++i) {
            uint8_t *segVa = dmaAlloc(kSegSz, &segIova[i]);
            if (!segVa) {
                IOFreeData(fwBuf, fwSize);
                kprintf("XGPU XWIFI FAIL step=dma-seg\n");
                goto done;
            }
            const uint32_t left = fwSize - i * kSegSz;
            const uint32_t n = left < kSegSz ? left : kSegSz;
            wifiDmaCopy32(segVa, fwBuf + i * kSegSz, n);
        }
        IOFreeData(fwBuf, fwSize);
        fwBuf = nullptr;

        uint64_t tableIova = 0, ctxIova = 0, sinkIova = 0;
        uint8_t *tableVa = dmaAlloc(4096u, &tableIova);
        uint8_t *ctxVa = dmaAlloc(32u << 10, &ctxIova);
        uint8_t *sinkVa = dmaAlloc(4096u, &sinkIova);
        if (!tableVa || !ctxVa || !sinkVa) {
            kprintf("XGPU XWIFI FAIL step=dma-ctrl\n");
            goto done;
        }
        for (uint32_t i = 0; i < segments; ++i) {
            const uint32_t left = fwSize - i * kSegSz;
            const uint32_t n = left < kSegSz ? left : kSegSz;
            wifiWcW64(tableVa, 16u * i, segIova[i]);
            wifiWcW64(tableVa, 16u * i + 8u, uint64_t(n));
        }
        if (!dmaWc) {
            for (uint32_t off = 0; off < dmaUsed; off += 64u) {
                __asm__ volatile("dc civac, %0" : : "r"(dmaVa + off) : "memory");
            }
        }
        __builtin_arm_dsb(0xf);
        kprintf("XGPU XWIFI STAGE segs=%u used=%x tbl=%llx ctx=%llx sink=%llx\n",
            segments, dmaUsed, (unsigned long long)tableIova,
            (unsigned long long)ctxIova, (unsigned long long)sinkIova);

        // Peach chip_power_up()
        uint32_t curWin = 0xffffffffu;
        auto chipRd = [&](uint32_t off) -> uint32_t {
            if (off < 0x80000u) return mhi.rd(off);
            const uint32_t w = (off >> 19) & 0x3fu;
            if (w != curWin) {
                curWin = w;
                mhi.wr(0x310cu, 0x40000000u | curWin);
                (void)mhi.rd(0x310cu);
            }
            return mhi.rd(0x80000u + (off & 0x7ffffu));
        };
        auto chipWr = [&](uint32_t off, uint32_t val) {
            if (off < 0x80000u) { mhi.wr(off, val); return; }
            const uint32_t w = (off >> 19) & 0x3fu;
            if (w != curWin) {
                curWin = w;
                mhi.wr(0x310cu, 0x40000000u | curWin);
                (void)mhi.rd(0x310cu);
            }
            mhi.wr(0x80000u + (off & 0x7ffffu), val);
        };

        uint32_t lt = chipRd(0x1e081b0u);
        for (unsigned i = 0; lt != 0x111u && i < 5u; ++i) {
            if (lt == 0xffffffffu) IOSleep(5);
            chipWr(0x1e081b0u, 0x111u);
            lt = chipRd(0x1e081b0u);
        }
        chipWr(0x1e40304u, chipRd(0x1e40304u) | 0x10u);
        IOSleep(5);
        chipWr(0x1e08228u, 0xffffffffu);
        chipWr(0x1f8031cu, chipRd(0x1f8031cu) & ~4u);
        chipWr(0x360u, 0u); chipWr(0x368u, 0u); chipWr(0x394u, 0u); chipWr(0x39cu, 0u);
        IOSleep(10);
        chipWr(0x1f80504u, 0u);
        IOSleep(10);
        (void)chipRd(0x1f8060cu);
        const uint32_t grv = chipRd(0x3008u);
        chipWr(0x3008u, grv | 1u);
        (void)chipRd(0x3008u);
        IOSleep(10);
        chipWr(0x3008u, grv & ~1u);
        (void)chipRd(0x3008u);
        IOSleep(10);
        mhi.wr(0x310cu, 0x40000000u | (curWin == 0xffffffffu ? 0u : curWin));
        (void)mhi.rd(0x310cu);
        mhi.wr(0x38u, 2u);
        IOSleep(10);
        const uint32_t mhiBhi = mhi.rd(0x28u);
        const uint32_t chipUpEe = (mhiBhi >= 0x100u && mhiBhi + 0x34u <= mapSz) ? mhi.rd(mhiBhi + 0x28u) : 0xffffffffu;
        kprintf("XGPU XWIFI CHIPUP ver=%x st=%x bhi=%x bhie=%x ee=%u\n",
            mhi.rd(0x08u), mhi.rd(0x48u), mhiBhi, mhi.rd(0x2cu), chipUpEe);

        // Endpoint ASPM off + MSI sink setup
        {
            uint32_t cap = conf.rd(0x34u) & 0xffu;
            uint32_t msiCap = 0u, msiCtrl = 0u;
            for (unsigned guard = 0; cap >= 0x40u && cap + 16u <= 0x1000u && guard < 48u; ++guard) {
                const uint32_t w = conf.rd(cap);
                const uint8_t id = uint8_t(w & 0xffu);
                const uint8_t next = uint8_t((w >> 8) & 0xffu);
                if (id == 0x10u) {
                    conf.wr(cap + 0x10u, conf.rd(cap + 0x10u) & ~3u);
                } else if (id == 0x05u) {
                    const bool is64 = ((w >> 16) & 0x80u) != 0u;
                    conf.wr(cap + 4u, uint32_t(sinkIova));
                    if (is64) {
                        conf.wr(cap + 8u, uint32_t(sinkIova >> 32));
                        conf.wr(cap + 12u, 0u);
                    } else {
                        conf.wr(cap + 8u, 0u);
                    }
                    conf.wr(cap, (w & 0xffffu) | ((((w >> 16) & ~0x70u) | 0x20u | 1u) << 16));
                    msiCap = cap;
                    msiCtrl = conf.rd(cap) >> 16;
                }
                cap = next;
            }
            kprintf("XGPU XWIFI MSI_SET cap=%x sink=%llx ctrl=%x\n",
                msiCap, (unsigned long long)sinkIova, msiCtrl);
        }

        // MhiBoot execution
        MhiBootState boot = {};
        if (mhiBootOpen(boot, mhi, uint32_t(mapSz)) != 0) {
            kprintf("XGPU XWIFI FAIL step=mhi-open bhi=%x bhie=%x\n", mhi.rd(0x28u), mhi.rd(0x2cu));
        } else {
            wifiProgramContexts(mhi, uint32_t(mapSz), ctxVa, ctxIova);
            uint32_t phase = mhiBootBegin(boot, 0u, segIova[0], fwSize < kSblSz ? fwSize : kSblSz,
                tableIova, segments * 16u, 0x5eedu);
            uint32_t last = phase;
            unsigned since = 0u, acks = 0u;
            kprintf("XGPU XWIFI MHI_PHASE p=%u ee=%u st=%u last=%x acks=%u t=0ms\n",
                phase, boot.ee, boot.state, boot.last_status, acks);
            for (unsigned iter = 0u; iter < 4000u && phase != kMhiDone && phase != kMhiFailed; ++iter) {
                if (phase == kMhiNeedContexts) {
                    wifiProgramContexts(mhi, uint32_t(mapSz), ctxVa, ctxIova);
                    phase = mhiBootContextsDone(boot);
                } else {
                    phase = mhiBootStep(boot);
                }
                if (phase != kMhiNeedContexts && phase != kMhiDone && phase != kMhiFailed) {
                    acks += wifiEventsAck(mhi, ctxVa);
                }
                if (phase != last) {
                    kprintf("XGPU XWIFI MHI_PHASE p=%u ee=%u st=%u last=%x acks=%u t=%ums\n",
                        phase, boot.ee, boot.state, boot.last_status, acks, iter * 10u);
                    last = phase;
                    since = 0u;
                } else if (++since > 2000u) {
                    boot.failed_phase = boot.phase;
                    boot.error = kMhiErrTimeout;
                    if (boot.phase == kMhiSblLoading) boot.errcode = mhi.rd(boot.bhi + kBhiErrCode);
                    phase = boot.phase = kMhiFailed;
                }
                IOSleep(10);
            }
            kprintf("XGPU XWIFI MHI_END p=%u err=%u fp=%u ee=%u st=%u bhist=%x bhierr=%x bhiest=%x acks=%u\n",
                phase, boot.error, boot.failed_phase, mhiEe(boot),
                (mhi.rd(kMhiStatus) >> kMhiStateShift) & 0xffu,
                mhi.rd(boot.bhi + kBhiStatus), mhi.rd(boot.bhi + kBhiErrCode),
                mhi.rd(boot.bhie + kBhieTxVecStatus), acks);
        }

        {
            uint32_t flt[8] = {};
            const int ok = (native_ufs_extra_fault != nullptr) ? native_ufs_extra_fault(flt) : 0;
            kprintf("XGPU XWIFI SMMU_FLT ok=%d gfsr=%x fsr=%x far=%08x%08x fsynr=%x sctlr=%x bank=%u\n",
                ok, flt[0], flt[1], flt[3], flt[2], flt[4], flt[5], flt[6]);
        }
    }

done:
    gWifiDrv2 = nullptr;
    gWifiDbi = nullptr;
    gWifiParf = nullptr;
    gWifiConf = nullptr;
    gWifiMhi = nullptr;
    gWifiTlmm = nullptr;
    gWifiRasRc = nullptr;
    gWifiRasEp = nullptr;
    kprintf("XGPU XWIFI S1 DONE\n");
    (void)thread_terminate(current_thread());
}

}  // namespace

#if defined(XY_ENABLE_BLUETOOTH)
#include "XuanyuanBluetooth.inc"
#endif

static void xy_desktop_fixture_tick(unsigned tick, unsigned nz, unsigned x0, unsigned y0,
    unsigned x1, unsigned y1)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("xy-swipe", &enabled, sizeof(enabled)) || enabled != 1 || tick < 6)
        return;

    static unsigned observed;
    static unsigned attempts;
    static bool delivered;
    if (delivered || attempts >= 3)
        return;
    const bool uiVisible = nz > 40u && x1 >= x0 && y1 >= y0 &&
        (x1 - x0 > 320u || y1 - y0 > 440u) && native_legacy_retirement_calls > 8;
    if (!uiVisible) {
        observed = 0;
        return;
    }
    if (++observed < 2)
        return;

    // Preserve the screen before input and take another capture after the transition.
    const int before = xy_shot_write(1);
    ++attempts;
    delivered = xuanyuan_desktop_fixture_swipe();
    if (delivered)
        IOSleep(2500);
    const int after = delivered ? xy_shot_write(2) : -1;
    kprintf("XDESK CAPTURE tick=%u attempt=%u before=%d delivered=%u after=%d\n",
        tick, attempts, before, delivered, after);
}

extern "C" void xuanyuan_touch_s3910_start(void);
extern "C" void xuanyuan_backlight27_start(void);
extern "C" void xuanyuan_battery_start(void);
extern "C" volatile uint32_t armcpu_smp_running, armcpu_core_timer[8], armcpu_core_sgi[8];
extern "C" volatile uint32_t xuanyuan_touch_diag[12];
extern "C" volatile uint32_t xuanyuan_bl_diag[8];
extern "C" volatile uint32_t xuanyuan_batt_diag[8];
extern "C" uint32_t cs_text_fixup_parsed, cs_text_fixup_applied, cs_text_fixup_off_hits, cs_text_fixup_name_hits;

static void xy_diag_show(unsigned tick)
{
    xy_stackshot_tick(tick);
    if (tick == 2u) {
        xuanyuan_touch_s3910_start();
        xuanyuan_battery_start();
    }
    if (tick >= 2u && tick <= 30u && xuanyuan_bl_diag[0] != 4u) {
        xuanyuan_backlight27_start();
    }
    if ((tick % 4u) == 0u) {
        if (xuanyuan_batt_diag[0]) {
            kprintf("XGPU XBATT st=%u polls=%u err=%u soc=%u mv=%u ma=%d chg=%u t=%u\n",
                xuanyuan_batt_diag[0], xuanyuan_batt_diag[1], xuanyuan_batt_diag[2],
                xuanyuan_batt_diag[3], xuanyuan_batt_diag[4], (int)xuanyuan_batt_diag[5],
                xuanyuan_batt_diag[6], xuanyuan_batt_diag[7]);
            {
                extern volatile int32_t xuanyuan_adsp_diag[4];
                extern const char *volatile xuanyuan_adsp_fail_step;
                extern volatile int32_t xuanyuan_audio_service[8];
                extern volatile uint64_t xuanyuan_audio_clock[4];
                kprintf("XGPU XADSP STAT ph=%d fail=%s err=%d pub=%d svc=%d/%d clk=%llu/%llu\n",
                    xuanyuan_adsp_diag[0], xuanyuan_adsp_fail_step ? xuanyuan_adsp_fail_step : "none",
                    xuanyuan_adsp_diag[1], xuanyuan_adsp_diag[2],
                    xuanyuan_audio_service[0], xuanyuan_audio_service[1],
                    (unsigned long long)xuanyuan_audio_clock[0], (unsigned long long)xuanyuan_audio_clock[3]);
            }
        }
    }
    if ((tick % 2u) == 0u) {
        if (xuanyuan_bl_diag[0] || cs_text_fixup_parsed) {
            kprintf("XGPU XBL st=%u init=%u cur=%u req=%u ok=%u err=%u nits=%u imp=%u fix=%u/%u/%u/%u\n",
                xuanyuan_bl_diag[0], xuanyuan_bl_diag[1], xuanyuan_bl_diag[2],
                xuanyuan_bl_diag[3], xuanyuan_bl_diag[4], xuanyuan_bl_diag[5],
                xuanyuan_bl_diag[6], xuanyuan_bl_diag[7],
                cs_text_fixup_parsed, cs_text_fixup_applied,
                cs_text_fixup_off_hits, cs_text_fixup_name_hits);
        }
        kprintf("XGPU SMP run=%u t=%u/%u/%u/%u/%u/%u/%u/%u sgi=%u/%u/%u/%u/%u/%u/%u/%u\n",
            armcpu_smp_running,
            armcpu_core_timer[0], armcpu_core_timer[1], armcpu_core_timer[2], armcpu_core_timer[3],
            armcpu_core_timer[4], armcpu_core_timer[5], armcpu_core_timer[6], armcpu_core_timer[7],
            armcpu_core_sgi[0], armcpu_core_sgi[1], armcpu_core_sgi[2], armcpu_core_sgi[3],
            armcpu_core_sgi[4], armcpu_core_sgi[5], armcpu_core_sgi[6], armcpu_core_sgi[7]);
        kprintf("XGPU TOUCH st=%u v=%d i=%d p=%u g=%u h=%u m=%u f=%u d=%u u=%u r=%u e=%u\n",
            xuanyuan_touch_diag[0], (int)xuanyuan_touch_diag[1], (int)xuanyuan_touch_diag[2],
            xuanyuan_touch_diag[3], xuanyuan_touch_diag[4], xuanyuan_touch_diag[5],
            xuanyuan_touch_diag[6], xuanyuan_touch_diag[7], xuanyuan_touch_diag[8],
            xuanyuan_touch_diag[9], xuanyuan_touch_diag[10], xuanyuan_touch_diag[11]);
    }
    {
        extern volatile int native_cryptex_os_stage, native_cryptex_os_status;
        extern volatile int native_gestalt_cache_status, native_ls_store_status;
        extern volatile int native_staged_apps_stage, native_staged_apps_error;
        extern volatile int native_staged_apps_failed, native_staged_apps_dirs;
        extern volatile int native_staged_apps_files, native_staged_apps_mib;
        if (tick <= 1u || (tick % 8u) == 1u) {
            kprintf("XGPU DATA vid=%d vst=%d gst=%d ls=%d stag=%d serr=%d sfail=%d sdirs=%d sfiles=%d smib=%d\n",
                native_cryptex_os_stage, native_cryptex_os_status, native_gestalt_cache_status,
                native_ls_store_status, native_staged_apps_stage, native_staged_apps_error,
                native_staged_apps_failed, native_staged_apps_dirs, native_staged_apps_files,
                native_staged_apps_mib);
        }
    }
    {
        const auto &s = adreno830_status;
        kprintf("XGPU GD stage=%u state=%u step=0x%x rsn=%u subm=%llu ret=%llu wait=%llu to=%llu sf=%u gf=%u hfi=%u\n",
            s.stage, s.state, s.step, s.reason,
            (unsigned long long)s.submits, (unsigned long long)s.retired,
            (unsigned long long)s.waits, (unsigned long long)s.wait_timeouts,
            s.smmu_faults, s.gmu_faults, s.hfi_errors);
        {
            const uint64_t a0 = __atomic_load_n(&s.aux[0], __ATOMIC_RELAXED);
            kprintf("XGPU DCVS TICK mhz=%u busy=%u lvl=%u bus=%u votes=%u fail=%u ceil=%u temp=%u qmp=%u\n",
                __atomic_load_n(&s.mhz, __ATOMIC_RELAXED),
                __atomic_load_n(&s.busy_permille, __ATOMIC_RELAXED),
                __atomic_load_n(&s.gmu_level, __ATOMIC_RELAXED),
                __atomic_load_n(&s.bus_level, __ATOMIC_RELAXED),
                __atomic_load_n(&s.votes, __ATOMIC_RELAXED),
                __atomic_load_n(&s.vote_failures, __ATOMIC_RELAXED),
                uint32_t((a0 >> 16) & 0xffff),
                uint32_t(a0 >> A830StatusTempShift),
                uint32_t(__atomic_load_n(&s.qmp, __ATOMIC_RELAXED)));
        }
        if (tick % 4u == 0u)
            kprintf("XGPU GD2 irq=%llu firq=%llu late=%llu hang=%u rec=%u off=%x faults=%u\n",
                (unsigned long long)s.irqs, (unsigned long long)s.fence_irqs,
                (unsigned long long)s.late_wakeups, s.hangs, s.recoveries, s.irq_off, s.faults);
    }
    if (tick % 8u == 0u) { xy_irq_line(); xy_mmio_line(); }
    if (tick % 4u == 0u) xy_gpu_runtime_report();
    xy_scanout_line();
    kprintf("XGPU LEG stage=%u swv=%u acc=%u rej=%u rejr=%u tf=%u tst=%d tb=%llu ret=%u rfr=%u fc=%u vs=%u ff=%u fst=%u\n",
        native_legacy_stage, native_legacy_swap_validation_calls,
        native_legacy_swap_accepted_count, native_legacy_swap_rejected_count,
        native_legacy_rej_reason, native_legacy_transfer_calls, native_legacy_transfer_status,
        (unsigned long long)native_legacy_transfer_bytes, native_legacy_retirement_calls,
        native_legacy_retired_frames, native_legacy_frame_count, native_legacy_vsync_count,
        native_legacy_gpu_fallbacks, native_legacy_gpu_last_status);
    kprintf("XGPU SS kick=%u inflight=%u nodisp=%u nohead=%u copy=%u retire=%u depth=%u hf=%u gpu=%u cpu=%u\n",
        native_legacy_swapstat[1], native_legacy_swapstat[2], native_legacy_swapstat[3],
        native_legacy_swapstat[4], native_legacy_swapstat[7], native_legacy_swapstat[11],
        native_legacy_swapstat[15], native_legacy_formats[2], native_legacy_formats[6],
        native_legacy_formats[8]);
    kprintf("XGPU GOP rdy=%u fail=%u tr=%llu off=%llu cmp=%llu gfail=%llu abn=%llu ws=%llu/%llu/%llu/%llu/%llu/%llu/%llu\n",
        native_gop_ready, native_gop_failures, (unsigned long long)native_gop_transfers,
        (unsigned long long)native_gop_gpu_offers, (unsigned long long)native_gop_gpu_completions,
        (unsigned long long)native_gop_gpu_failures, (unsigned long long)native_gop_gpu_abandoned,
        (unsigned long long)native_gop_wait_stats[0], (unsigned long long)native_gop_wait_stats[1],
        (unsigned long long)native_gop_wait_stats[2], (unsigned long long)native_gop_wait_stats[3],
        (unsigned long long)native_gop_wait_stats[4], (unsigned long long)native_gop_wait_stats[5],
        (unsigned long long)native_gop_wait_stats[6]);
    if (tick % 2u == 0u) {
        unsigned changed = 0;
        const unsigned valid = xy_gop_sample(&changed);
        kprintf("XGPU FBV ok=%u chg=%u va=%llx sz=%llu\n", valid, changed,
            (unsigned long long)native_legacy_gop_virtual,
            (unsigned long long)native_legacy_gop_bytes);
        xy_gop_wait_line();
    } else {
        const auto &md = native_adreno_metal_diag;
        kprintf("XGPU MD calls=%u infl=%u sel=%u st=0x%x marks=%u rep=%.40s r2=%.40s\n",
            md.calls, md.inflight, md.last_selector, md.last_status, md.marks_total,
            md.report, md.report2);
    }
    if ((tick % 8u) == 1u) {
        char line[240] = {0};
        native_legacy_prepare_report(line, sizeof(line) - 1);
        kprintf("XGPU PREP %s\n", line);
        char trc[400] = {0};
        native_legacy_entry_trace(trc, sizeof(trc) - 1);
        kprintf("XGPU TRC1 %.190s\n", trc);
        kprintf("XGPU TRC2 %.190s\n", trc + 190);
        {
            char stw[240] = {0};
            native_legacy_state_words(stw, sizeof(stw) - 1);
            kprintf("XGPU STW %s\n", stw);
        }
        native_legacy_queue_report();
        kprintf("XGPU CL stage=%u ccalls=%u ctype=%x cpid=%d cst=%d pm=%u/%u/%u/%u/%u cls=%.28s\n",
            native_legacy_stage, native_legacy_client_calls, native_legacy_client_type,
            native_legacy_client_pid, native_legacy_client_status,
            native_legacy_pm_stage, native_legacy_pm_calls, native_legacy_pm_callbacks,
            native_legacy_pm_ordinal, native_legacy_pm_status,
            native_legacy_client_class);
    }
    if ((tick % 8u) == 4u) {
        native_legacy_diag_stall();
        unsigned printedCli = 0;
        for (unsigned i = 0; i < 64 && printedCli < 16; ++i) {
            const NativeAdrenoClientRecord &r = native_adreno_client_log[i];
            if (r.name[0]) {
                kprintf("XGPU MCLI %u %.19s op=%u ref=%u cl=%u pk=%u lr=0x%x h=%u\n",
                    i, r.name, r.opens, r.refused, r.closes, r.peak_mib, r.last_refusal, r.hangs);
                ++printedCli;
            }
        }
        unsigned printedTxt = 0;
        for (unsigned i = 0; i < 32 && printedTxt < 16; ++i) {
            const NativeAdrenoClientText &ct = native_adreno_client_text[i];
            if (ct.name[0] && ct.text[0]) {
                kprintf("XGPU MTXT %u %.19s %.63s\n", i, ct.name, ct.text);
                ++printedTxt;
            }
        }
    }
    if (tick >= 1u && tick <= 8u) {
        const NativeAdrenoClientText &ct = native_adreno_client_text[tick - 1u];
        if (ct.name[0])
            kprintf("XGPU CT%u %.19s %.60s\n", tick - 1u, ct.name, ct.text);
    }
    {
        static bool shotParsed;
        static unsigned shotTick = 0xFFFFFFFFu, shot2Tick = 0xFFFFFFFFu;
        if (!shotParsed) {
            shotParsed = true;
            unsigned v = 0;
            if (PE_parse_boot_argn("xy-shot", &v, sizeof(v))) shotTick = v;
            v = 0;
            if (PE_parse_boot_argn("xy-shot2", &v, sizeof(v))) shot2Tick = v;
        }
        if (tick == shotTick) {
            const int rc = xy_shot_write(0);
            kprintf("XGPU SHOT slot=0 scale=1 tick=%u rc=%d base=2049 bytes=18432000\n", tick, rc);
        }
        if (tick == shot2Tick) {
            const int rc = xy_shot_write(1);
            kprintf("XGPU SHOT slot=1 scale=2 tick=%u rc=%d base=6549 bytes=4608000\n", tick, rc);
        }
        unsigned nz = 0, x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        const uint32_t hash = xy_scanout_hash(&nz, &x0, &y0, &x1, &y1);
        kprintf("XGPU FCH h=%08x nz=%u/4096 bbox=%u,%u,%u,%u\n", hash, nz, x0, y0, x1, y1);
        xy_desktop_fixture_tick(tick, nz, x0, y0, x1, y1);
    }
}

// AppleKeyStore for an ephemeral offline fixture: notification matching plus, when aks=1 is set,
// an IOUserClient answering libaks/MobileKeyBag state queries and software key wrapping
// (ported from UniXNU/drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp).
namespace xy_aks {
constexpr uint32_t kSelLockState = 7, kSelGetSystem = 14, kSelDeviceState = 17, kSelExtendedDeviceState = 35;
constexpr uint32_t kSelWrapKey = 10, kSelUnwrapKey = 11, kSelBagUuid = 23, kSelGeneration = 40, kSelCacheFlow = 160;
constexpr size_t kTagBytes = 8, kMaxKeyBytes = 256;
constexpr uint64_t kUnlockedSinceBoot = 4;
constexpr uint32_t kStateFlags = 4;
constexpr uint64_t kSystemHandle = 0;
constexpr IOReturn kAksError = (IOReturn)0xe00002bc;
constexpr IOReturn kAksUnsupported = (IOReturn)0xe00002c7;

bool aksStateEnabled() {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        cached = (PE_parse_boot_argn("aks", &value, sizeof(value)) && value == 1) ? 1 : 0;
    }
    return cached == 1;
}

uint32_t aksLockState() {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        if (!PE_parse_boot_argn("aks-sls", &value, sizeof(value)) || value > 7) value = 0;
        cached = (int)value;
    }
    return (uint32_t)cached;
}

size_t aksDeviceId(uint8_t *out, size_t capacity) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("IODeviceTree:/chosen");
    const OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    size_t n = 0;
    if (id && id->getLength() >= 8 && id->getLength() <= capacity) {
        const uint8_t *bytes = static_cast<const uint8_t *>(id->getBytesNoCopy());
        bool nonzero = false;
        for (unsigned i = 0; i < id->getLength(); ++i) { out[i] = bytes[i]; nonzero |= (bytes[i] != 0); }
        if (nonzero) n = id->getLength();
    }
    if (chosen) chosen->release();
    return n;
}

class Sha256 {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t buffer[64];
    uint64_t total = 0;
    size_t fill = 0;
    static uint32_t rotate(uint32_t v, unsigned n) { return (v >> n) | (v << (32 - n)); }
    void block(const uint8_t *p) {
        static const uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        uint32_t w[64];
        for (unsigned i = 0; i < 16; ++i)
            w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
        for (unsigned i = 16; i < 64; ++i) {
            uint32_t s0 = rotate(w[i - 15], 7) ^ rotate(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotate(w[i - 2], 17) ^ rotate(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], j = h[7];
        for (unsigned i = 0; i < 64; ++i) {
            uint32_t S1 = rotate(e, 6) ^ rotate(e, 11) ^ rotate(e, 25);
            uint32_t t1 = j + S1 + ((e & f) ^ (~e & g)) + k[i] + w[i];
            uint32_t S0 = rotate(a, 2) ^ rotate(a, 13) ^ rotate(a, 22);
            uint32_t t2 = S0 + ((a & b) ^ (a & c) ^ (b & c));
            j = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += j;
    }
public:
    void update(const void *data, size_t n) {
        const uint8_t *p = static_cast<const uint8_t *>(data);
        total += n;
        while (n) {
            if (!fill && n >= sizeof(buffer)) { block(p); p += sizeof(buffer); n -= sizeof(buffer); continue; }
            size_t take = sizeof(buffer) - fill;
            if (take > n) take = n;
            for (size_t i = 0; i < take; ++i) buffer[fill + i] = p[i];
            fill += take; p += take; n -= take;
            if (fill == sizeof(buffer)) { block(buffer); fill = 0; }
        }
    }
    void final(uint8_t out[32]) {
        uint8_t pad[72] = {0x80};
        size_t zeros = (fill < 56) ? (56 - fill) : (120 - fill);
        uint64_t bits = total * 8;
        for (unsigned i = 0; i < 8; ++i) pad[zeros + i] = (uint8_t)(bits >> (56 - 8 * i));
        update(pad, zeros + 8);
        for (unsigned i = 0; i < 8; ++i)
            for (unsigned j = 0; j < 4; ++j) out[i * 4 + j] = (uint8_t)(h[i] >> (24 - 8 * j));
    }
};

bool deviceKey(uint8_t key[32]) {
    uint8_t id[32];
    size_t n = aksDeviceId(id, sizeof(id));
    if (!n) return false;
    static const char domain[] = "UniXNU AppleKeyStore v1";
    Sha256 hash;
    hash.update(domain, sizeof(domain) - 1);
    hash.update(id, n);
    hash.final(key);
    return true;
}

void wrapTag(const uint8_t key[32], const uint8_t *plain, size_t n, uint8_t tag[kTagBytes]) {
    uint8_t digest[32];
    const uint8_t label = 'T';
    Sha256 hash;
    hash.update(key, 32); hash.update(&label, 1); hash.update(plain, n); hash.final(digest);
    for (size_t i = 0; i < kTagBytes; ++i) tag[i] = digest[i];
}

void wrapStream(const uint8_t key[32], const uint8_t tag[kTagBytes], const uint8_t *in, uint8_t *out, size_t n) {
    const uint8_t label = 'S';
    for (size_t at = 0; at < n; at += 32) {
        uint8_t counter[4] = {(uint8_t)(at >> 5), (uint8_t)(at >> 13), (uint8_t)(at >> 21), (uint8_t)(at >> 29)};
        uint8_t digest[32];
        Sha256 hash;
        hash.update(key, 32); hash.update(&label, 1); hash.update(tag, kTagBytes); hash.update(counter, 4);
        hash.final(digest);
        for (size_t i = 0; i < 32 && at + i < n; ++i) out[at + i] = in[at + i] ^ digest[i];
    }
}

IOReturn writeOutput(IOExternalMethodArguments *args, const uint8_t *data, size_t n) {
    if (args->structureOutputDescriptor) {
        if (n > args->structureOutputDescriptor->getLength()) return kIOReturnNoSpace;
        args->structureOutputDescriptor->writeBytes(0, data, n);
        args->structureOutputDescriptorSize = (uint32_t)n;
        return kIOReturnSuccess;
    }
    if (!args->structureOutput || n > args->structureOutputSize) return kIOReturnNoSpace;
    for (size_t i = 0; i < n; ++i) static_cast<uint8_t *>(args->structureOutput)[i] = data[i];
    args->structureOutputSize = (uint32_t)n;
    return kIOReturnSuccess;
}

IOReturn wrapKey(IOExternalMethodArguments *args) {
    size_t n = args->structureInputSize;
    if (args->scalarInputCount != 2 || !args->scalarOutput || args->scalarOutputCount != 1 || !args->structureInput ||
        !n || n > kMaxKeyBytes) return kIOReturnBadArgument;
    uint8_t key[32], blob[kTagBytes + kMaxKeyBytes];
    if (!deviceKey(key)) return kAksError;
    wrapTag(key, static_cast<const uint8_t *>(args->structureInput), n, blob);
    wrapStream(key, blob, static_cast<const uint8_t *>(args->structureInput), blob + kTagBytes, n);
    IOReturn rc = writeOutput(args, blob, kTagBytes + n);
    if (rc == kIOReturnSuccess) args->scalarOutput[0] = args->scalarInput[1];
    return rc;
}

IOReturn unwrapKey(IOExternalMethodArguments *args) {
    size_t n = args->structureInputSize;
    if (args->scalarInputCount != 2 || args->scalarOutputCount != 0 || !args->structureInput ||
        n <= kTagBytes || n > kTagBytes + kMaxKeyBytes) return kIOReturnBadArgument;
    uint8_t key[32], plain[kMaxKeyBytes], tag[kTagBytes];
    if (!deviceKey(key)) return kAksError;
    const uint8_t *blob = static_cast<const uint8_t *>(args->structureInput);
    n -= kTagBytes;
    wrapStream(key, blob, blob + kTagBytes, plain, n);
    wrapTag(key, plain, n, tag);
    uint8_t difference = 0;
    for (size_t i = 0; i < kTagBytes; ++i) difference |= (uint8_t)(tag[i] ^ blob[i]);
    return difference ? kAksError : writeOutput(args, plain, n);
}

IOReturn bagUuid(IOExternalMethodArguments *args) {
    uint8_t key[32], digest[32];
    if (!deviceKey(key)) return kAksError;
    const uint8_t label = 'U';
    Sha256 hash;
    hash.update(key, 32); hash.update(&label, 1); hash.final(digest);
    args->scalarOutputCount = 0;
    return writeOutput(args, digest, 16);
}

struct DerWriter {
    uint8_t *p; size_t cap, n = 0; bool ok = true;
    void put(uint8_t b) { if (n < cap) p[n++] = b; else ok = false; }
    void len(size_t l) { if (l < 0x80) put((uint8_t)l); else { put(0x81); put((uint8_t)l); } }
};

size_t derIntegerContent(uint64_t v, uint8_t out[9]) {
    uint8_t raw[8];
    for (int i = 0; i < 8; ++i) raw[i] = (uint8_t)(v >> (56 - 8 * i));
    size_t start = 0;
    while (start < 7 && raw[start] == 0) ++start;
    size_t n = 0;
    if (raw[start] & 0x80) out[n++] = 0;
    while (start < 8) out[n++] = raw[start++];
    return n;
}

size_t entrySize(const char *key, uint64_t value) {
    uint8_t c[9]; size_t kl = 0; while (key[kl]) ++kl;
    size_t body = (2 + kl) + (2 + derIntegerContent(value, c));
    return 2 + body;
}

size_t encodeState(uint8_t *out, size_t capacity, uint32_t lockState) {
    struct Entry { const char *key; uint64_t value; };
    const Entry entries[] = {{"ss", kStateFlags}, {"sls", lockState}, {"sb", 0}, {"sfa", 0}, {"sgs", 0},
                             {"sas", 0}, {"sgpe", 0}, {"srcd", 0}, {"sms", 0}, {"bh", 0}};
    size_t total = 0;
    for (const Entry &e : entries) total += entrySize(e.key, e.value);
    DerWriter w{out, capacity};
    w.put(0x31); w.len(total);
    for (const Entry &e : entries) {
        uint8_t c[9]; size_t kl = 0; while (e.key[kl]) ++kl;
        size_t il = derIntegerContent(e.value, c);
        w.put(0x30); w.len((2 + kl) + (2 + il));
        w.put(0x0c); w.put((uint8_t)kl); for (size_t i = 0; i < kl; ++i) w.put((uint8_t)e.key[i]);
        w.put(0x02); w.put((uint8_t)il); for (size_t i = 0; i < il; ++i) w.put(c[i]);
    }
    return w.ok ? w.n : 0;
}
}  // namespace xy_aks

class AppleKeyStoreUserClient final : public IOUserClient {
    OSDeclareDefaultStructors(AppleKeyStoreUserClient)
public:
    IOReturn clientClose() override { terminate(); return kIOReturnSuccess; }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                            OSObject *, void *) override {
        static uint32_t calls = 0;
        IOReturn rc = xy_aks::kAksUnsupported;
        if (!args) rc = xy_aks::kAksError;
        else switch (selector) {
        case 0: case 4: case 5: case 9: case 12: case 13: case 26: case 27: case 55: case 101: case 102:
        case xy_aks::kSelCacheFlow:
            args->scalarOutputCount = 0;
            rc = kIOReturnSuccess;
            break;
        case xy_aks::kSelGetSystem:
            if (args->scalarOutputCount < 1 || !args->scalarOutput) { rc = kIOReturnBadArgument; break; }
            args->scalarOutput[0] = xy_aks::kSystemHandle;
            args->scalarOutputCount = 1;
            rc = kIOReturnSuccess;
            break;
        case xy_aks::kSelLockState:
            rc = (args->scalarInputCount == 1 && args->scalarOutputCount == 1 && args->scalarOutput)
                     ? kIOReturnSuccess : kIOReturnBadArgument;
            if (rc == kIOReturnSuccess) args->scalarOutput[0] = xy_aks::kUnlockedSinceBoot;
            break;
        case xy_aks::kSelDeviceState:
        case xy_aks::kSelExtendedDeviceState: {
            if (args->scalarInputCount > 1 || args->scalarOutputCount != 0) { rc = kIOReturnBadArgument; break; }
            uint8_t der[160];
            size_t n = xy_aks::encodeState(der, sizeof(der), xy_aks::aksLockState());
            if (!n) { rc = kIOReturnNoSpace; break; }
            rc = xy_aks::writeOutput(args, der, n);
            break;
        }
        case xy_aks::kSelWrapKey: rc = xy_aks::wrapKey(args); break;
        case xy_aks::kSelUnwrapKey: rc = xy_aks::unwrapKey(args); break;
        case xy_aks::kSelBagUuid: rc = xy_aks::bagUuid(args); break;
        case xy_aks::kSelGeneration:
            if (args->scalarInputCount != 2 || !args->scalarOutput || args->scalarOutputCount != 1) {
                rc = kIOReturnBadArgument; break;
            }
            args->scalarOutput[0] = 0;
            rc = kIOReturnSuccess;
            break;
        default: break;
        }
        ++calls;
        if (calls <= 16u)
            kprintf("XGPU AKS call=%u sel=%u rc=0x%x\n", calls, selector, (unsigned)rc);
        return rc;
    }
};

OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient)

class AppleKeyStore final : public IOService {
    OSDeclareDefaultStructors(AppleKeyStore)
    IOReturn open(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out) {
        static uint32_t opens = 0;
        if (out) *out = nullptr;
        if (!xy_aks::aksStateEnabled() || !out) return kIOReturnNotReady;
        auto *client = new AppleKeyStoreUserClient;
        if (!client) return kIOReturnNoMemory;
        if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
            client->release(); return kIOReturnError;
        }
        if (!client->start(this)) { client->detach(this); client->release(); return kIOReturnError; }
        ++opens;
        if (opens <= 8u) kprintf("XGPU AKS open=%u pid=%d\n", opens, proc_selfpid());
        *out = client;
        return kIOReturnSuccess;
    }

public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        setName("Native keystore state service");
        if (!setProperty("NativeKeyStoreEvents", true) ||
            !setProperty("KeyOperationsAvailable", true)) {
            IOService::stop(provider);
            return false;
        }
        return true;
    }

    IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override {
        return open(t, s, type, p, out);
    }

    IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override {
        return open(t, s, type, nullptr, out);
    }
};

OSDefineMetaClassAndStructors(AppleKeyStore, IOService)

static void xuanyuan_publish_key_event_notifications()
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("xy-key-notify", &enabled, sizeof(enabled)) || enabled != 1)
        return;

    IORegistryEntry *chosen = IORegistryEntry::fromPath("IODeviceTree:/chosen");
    if (!chosen)
        return;
    const auto *property = OSDynamicCast(OSData, chosen->getProperty("ephemeral-storage"));
    uint32_t ephemeral = 0;
    if (property && property->getLength() == sizeof(ephemeral))
        memcpy(&ephemeral, property->getBytesNoCopy(), sizeof(ephemeral));
    chosen->release();
    if (ephemeral != 1)
        return;

    IOService *provider = IOService::getResourceService();
    AppleKeyStore *service = provider ? new AppleKeyStore : nullptr;
    if (!service)
        return;
    const bool attached = service->init() && service->attach(provider);
    if (!attached || !service->start(provider)) {
        if (attached)
            service->detach(provider);
        service->release();
        kprintf("XGPU KEYEV registration failed\n");
        return;
    }
    // This registered service remains available for this volatile boot.
    service->registerService();
    kprintf("XGPU KEYEV provider registered aks=%u sls=%u\n",
        xy_aks::aksStateEnabled() ? 1u : 0u, xy_aks::aksLockState());
}

namespace {
constexpr unsigned SwapCheckpointBlock = 5130;
static_assert(StackshotControlBlock < SwapCheckpointBlock && SwapCheckpointBlock + 1 < 6548,
    "presentation checkpoints overlap another diagnostic");

struct SwapCheckpoint {
    char magic[8];
    uint64_t transition;
    uint64_t tick;
    uint32_t stage;
    uint32_t delay;
    uint64_t retired;
    uint8_t padding[4096 - 40];
};
static_assert(sizeof(SwapCheckpoint) == 4096, "presentation checkpoint block size");

void xy_record_swap_checkpoint(uint64_t transition, unsigned stage, unsigned delay)
{
    alignas(4096) static SwapCheckpoint checkpoint;
    memcpy(checkpoint.magic, "XSWCHK01", sizeof(checkpoint.magic));
    checkpoint.transition = transition;
    checkpoint.tick = mach_absolute_time();
    checkpoint.stage = stage;
    checkpoint.delay = delay;
    checkpoint.retired = native_legacy_retirement_calls;
    if (native_ufs_log_write(SwapCheckpointBlock + stage, 1, &checkpoint))
        (void)native_ufs_log_sync();
}

void xy_probe_kick_with_checkpoint()
{
    unsigned enabled = 0, delay = 0;
    static bool recorded;
    if (!recorded && native_ufs_log_write && native_ufs_log_sync &&
        PE_parse_boot_argn("xy-swap-trace", &enabled, sizeof(enabled)) && enabled == 1 &&
        PE_parse_boot_argn("xy-swap-seconds", &delay, sizeof(delay)) && delay) {
        const uint64_t now = mach_absolute_time();
        uint64_t nanoseconds = 0;
        absolutetime_to_nanoseconds(now, &nanoseconds);
        if (nanoseconds / 1000000000ull >= delay) {
            recorded = true;
            // Persist both checkpoints from the deferred thread, outside the display work loop.
            xy_record_swap_checkpoint(now, 0, delay);
            native_legacy_probe_kick();
            xy_record_swap_checkpoint(now, 1, delay);
            return;
        }
    }
    native_legacy_probe_kick();
}
}

extern "C" void xuanyuan_cpufreq_start(void);
extern "C" void xuanyuan_adsp_start(void);
extern "C" void xuanyuan_usb_dwc3_start(void) __attribute__((weak));
#if defined(XY_ENABLE_BASEBAND)
#include "XuanyuanBaseband.inc"
#endif
void xuanyuan_gpu_deferred_body(unsigned seconds)
{
    uint32_t wifiMode = 0;
    static bool wifiDispatched = false;
    if (PE_parse_boot_argn("xwf", &wifiMode, sizeof(wifiMode)) && wifiMode == 5u
        && !__atomic_exchange_n(&wifiDispatched, true, __ATOMIC_ACQ_REL)) {
        thread_t thread = nullptr;
        const kern_return_t result = kernel_thread_start_priority(
            (thread_continue_t)xuanyuan_wifi_s1_worker, nullptr, 46, &thread);
        if (result == KERN_SUCCESS)
            thread_deallocate(thread);
        kprintf("XGPU XWIFI BOOT dispatch rc=%d ms=%llu\n", result, (unsigned long long)wifiNowMs());
    }
    xuanyuan_publish_key_event_notifications();
    IOLog("XGPU D defer begin seconds=%u\n", seconds);
    {
        extern volatile int native_cryptex_os_stage, native_cryptex_os_status;
        extern volatile int native_gestalt_cache_status, native_ls_store_status;
        extern volatile int native_staged_apps_stage, native_staged_apps_error;
        extern volatile int native_staged_apps_failed, native_staged_apps_dirs;
        extern volatile int native_staged_apps_files, native_staged_apps_mib;
        kprintf("XGPU DATA vid=%d vst=%d gst=%d ls=%d stag=%d serr=%d sfail=%d sdirs=%d sfiles=%d smib=%d\n",
            native_cryptex_os_stage, native_cryptex_os_status, native_gestalt_cache_status,
            native_ls_store_status, native_staged_apps_stage, native_staged_apps_error,
            native_staged_apps_failed, native_staged_apps_dirs, native_staged_apps_files,
            native_staged_apps_mib);
    }
    if (seconds > 0)
        IOSleep(seconds * 1000u);
    registerWave74bSysctls();
    IOLog("XGPU D defer run\n");
    runPower();
    if (!xuanyuan_gpu_native_stop) {
        if (xuanyuan_usb_dwc3_start) xuanyuan_usb_dwc3_start();
    }
    if (xuanyuan_gpu_native_stop) {
        kprintf("XGPU S5 DEFER begin stop=%u\n", xuanyuan_gpu_native_stop);
        xuanyuan_gpu_trace_step(63);
        runNativeAdreno(A830Stage(xuanyuan_gpu_native_stop));
        xuanyuan_gpu_trace_step(64);
        xuanyuan_adsp_start();
        if (xuanyuan_usb_dwc3_start) xuanyuan_usb_dwc3_start();
#if defined(XY_ENABLE_BASEBAND)
        xuanyuanBasebandStart();
#endif
        xuanyuan_cpufreq_start();
        for (unsigned tick = 0; tick < 4; ++tick) {
            IOSleep(5000);
            kprintf("XGPU TICK %u\n", tick);
        }
        {
            char *xyBootArgs = PE_boot_args();
            kprintf("XGPU BOOTARGS %s\n", xyBootArgs ? xyBootArgs : "(none)");
            // bh-484: prove the kernel really receives the trailing boot arguments (the loader may
            // cut the command line around 900 characters). Split because one kmsg line is short.
            if (xyBootArgs) {
                unsigned len = 0;
                while (xyBootArgs[len] != 0 && len < 4096u) ++len;
                const unsigned keep = 96u;
                kprintf("XGPU BA1 len=%u first=%.64s\n", len, xyBootArgs);
                if (len > keep) {
                    kprintf("XGPU BA2 tail=%.96s\n", xyBootArgs + (len - keep));
                } else {
                    kprintf("XGPU BA2 all=%.96s\n", xyBootArgs);
                }
            }
        }
        kprintf("XGPU XYDEFER enter\n");
        {
            unsigned aliveFlag = 0;
            if (PE_parse_boot_argn("xgalive", &aliveFlag, sizeof(aliveFlag)) &&
                (aliveFlag >= 1 && aliveFlag <= 6)) {
                kprintf("XGPU XYTEST mode %u\n", aliveFlag);
                IOSleep(2000);
                if (aliveFlag == 1 || aliveFlag == 2) {
                    kprintf("XGPU XYTEST glue call\n");
                    IOSleep(1000);
                    xy_probe_service_test();
                    IOSleep(2000);
                }
                if (aliveFlag == 1 || aliveFlag == 3) {
                    kprintf("XGPU XYTEST pub call\n");
                    IOSleep(1000);
                    xy_publish_probe_test();
                    IOSleep(2000);
                }
                if (aliveFlag == 4) {
                    kprintf("XGPU XYTEST drv call\n");
                    IOSleep(1000);
                    xy_driver_probe_test();
                    IOSleep(2000);
                }
                if (aliveFlag == 5) {
                    kprintf("XGPU XYTEST drv init call\n");
                    IOSleep(1000);
                    xy_driver_static_init();
                    IOSleep(1500);
                    xy_driver_probe_test();
                    IOSleep(2000);
                }
                if (aliveFlag == 6) {
                    kprintf("XGPU XYTEST pub init call\n");
                    IOSleep(1000);
                    xy_publish_static_init();
                    IOSleep(1500);
                    xy_publish_probe_test();
                    IOSleep(2000);
                }
                kprintf("XGPU XYTEST late done\n");
            }
        }
        // [24B119-WAVE88B-EARLY-TOUCH] Start touch, battery, and backlight right after early 20s ticks (~42s)
        // instead of waiting 52s longer until usersTick == 2 (~94s), so fast boots unlock immediately!
        xuanyuan_touch_s3910_start();
        xuanyuan_battery_start();
        if (xuanyuan_bl_diag[0] != 4u) {
            xuanyuan_backlight27_start();
        }
        for (unsigned usersTick = 0; usersTick < 60; ++usersTick) {
            IOSleep(15000);
            if (usersTick == 0) {
                kprintf("XGPU ADDON stage=%d status=%d files=%d written=%d same=%d failed=%d err=%d\n",
                    (int)native_gpu_addon_stage, (int)native_gpu_addon_status,
                    (int)native_gpu_addon_files, (int)native_gpu_addon_written,
                    (int)native_gpu_addon_same, (int)native_gpu_addon_failed,
                    (int)native_gpu_addon_error);
            }
                kprintf("XGPU B433 long=1 gop=%llu/%llu\n",
                    (unsigned long long)native_legacy_gop_virtual,
                    (unsigned long long)native_legacy_gop_bytes);
            uint32_t closed = 0;
            const uint32_t opened = native_adreno_publish_stats(&closed);
            uint32_t fbWidth = 0, fbHeight = 0;
            uint64_t fbBytes = 0;
            const unsigned fbSum = ((usersTick % 4 == 0) || opened > 0)
                ? xy_fb_checksum(&fbWidth, &fbHeight, &fbBytes)
                : 0u;
            if ((usersTick % 5u) == 0u)
                kprintf("XGPU P1 t=%u code=%u n=%u err=%d\n", usersTick * 15u,
                    xuanyuan_pid1_code(), xuanyuan_pid1_count(), xuanyuan_pid1_error());
            xy_probe_kick_with_checkpoint();
            xy_diag_show(usersTick);
            IOSleep(1500);
            kprintf("XGPU USERS t=%u opened=%u closed=%u ngp=%u/%u/%u fb=%x %ux%u %llu\n",
                usersTick * 15, opened, closed,
                native_adreno_ngp_stats[0], native_adreno_ngp_stats[1], native_adreno_ngp_stats[2],
                fbSum, fbWidth, fbHeight, fbBytes);
            IOSleep(1500);
        }
        const auto &late = adreno830_status;
        kprintf("XGPU S5 LATE stage=%u state=%u step=0x%x reason=%u\n",
            late.stage, late.state, late.step, late.reason);
        kprintf("XGPU TAIL stop_ran=%u stop_rc=0x%x\n",
            xuanyuan_gpu_stop_ran, xuanyuan_gpu_stop_rc);
    }
    IOLog("XGPU D defer done\n");
}

static void xuanyuan_gpu_deferred_entry(void *parameter, wait_result_t)
{
    xuanyuan_gpu_deferred_body(unsigned(reinterpret_cast<uintptr_t>(parameter)));
}

// ---- Boot-arg reader for driver overlays (bh-342) ------------------------------------------
extern "C" unsigned xuanyuan_gpu_boot_u32(const char *name)
{
    unsigned value = 0;
    if (name)
        PE_parse_boot_argn(name, &value, sizeof(value));
    return value;
}

// ---- Periodic ALIVE marker (bh-349) --------------------------------------------------------
static void xuanyuan_gpu_alive_entry(void *parameter, wait_result_t)
{
    (void)parameter;
    for (unsigned tick = 0; tick < 200; ++tick) {
        IOSleep(10000);
        kprintf("XGPU ALIVE %u\n", tick);
    }
}

// ---- Minimal IOService subclass attach test (bh-358) ---------------------------------------
class XyProbeService : public IOService {
    OSDeclareDefaultStructors(XyProbeService)
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(XyProbeService, IOService)

bool XyProbeService::start(IOService *provider)
{
    return IOService::start(provider);
}

extern "C" void xy_probe_service_test(void)
{
    XyProbeService *service = new XyProbeService;
    if (!service) {
        kprintf("XGPU XYTEST new=0\n");
        return;
    }
    const bool initialized = service->init();
    const bool attached = initialized && service->attach((IOService *)IOService::getPlatform());
    kprintf("XGPU XYTEST init=%u attach=%u\n", unsigned(initialized), unsigned(attached));
}
