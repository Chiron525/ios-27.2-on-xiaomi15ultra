#define NATIVE_GPU_TRACE_OPTIONAL
#include "NativeGpuTrace.h"
#include "NativeLegacyRequest.h"
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse the unchanged original generic framebuffer implementation. Unknown
// backend leaves stop; this class is not yet a published system display.
#include "OriginalLegacyFramebufferABI.h"
#include "NativeGOPWire.h"
#include "NativeHalfCodes.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/OSKextLib.h>
#endif
extern "C" __attribute__((noreturn)) void native_legacy_backend_guard(unsigned,void *,void *);
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" bool native_legacy_gop_mapping_observed(IOService *,IOMemoryMap *,uint32_t,uint32_t);
extern "C" void native_legacy_registration_observed(IOService *);
extern "C" void native_legacy_swap_stage(unsigned);
extern "C" void native_legacy_client_enter(task_t,uint32_t);
extern "C" void native_legacy_client_observed(IOReturn,IOUserClient *);
extern "C" void native_legacy_pm_observed(unsigned,IOReturn,unsigned long);
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *),native_legacy_surface_allocation(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" void native_legacy_frame_observed(unsigned kind,uint64_t count,uint64_t minx,uint64_t miny,uint64_t maxx,uint64_t maxy);
extern "C" void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other);
extern "C" void native_legacy_swap_validation_observed(bool,unsigned,const void *,const void *);
// ---- bh-433 long window: display entry trace ----------------------------------------------
// Every IOMobileFramebuffer virtual this backend overrides passes here once: the boot log then
// shows how far the render server gets in its display calls before it stops submitting swaps.
enum { XyTraceSlots = 20 };
static const char *xyTraceName[XyTraceSlots];
static volatile uint32_t xyTraceHits[XyTraceSlots];
static unsigned xyTraceUsed;
static volatile uint32_t xyLastState[6];
static volatile uint32_t xyStateCalls;
extern "C" void xuanyuan_backlight27_display_blank(bool blank);
static volatile uint32_t xyVscDeliveries, xyVscWantMask;
static bool xyDisplayBlanked = false;
static uint32_t xyNonBlankAfterBlank = 0;
static uint64_t xyBlankedAtAbs = 0;

static void xyNoteDisplayBlank(bool blank)
{
    if (blank) {
        xyNonBlankAfterBlank = 0;
        if (!xyDisplayBlanked) {
            xyDisplayBlanked = true;
            xyBlankedAtAbs = mach_absolute_time();
            if (xuanyuan_backlight27_display_blank)
                xuanyuan_backlight27_display_blank(true);
        }
        return;
    }
    // Unblank on the 2nd swap immediately, OR on the 1st swap once >=100 ms has elapsed
    // since blanking (19.2 MHz counter -> 1,920,000 ticks), so waking a static call screen
    // after proximity far never waits forever for a second frame.
    const uint64_t elapsed = mach_absolute_time() - xyBlankedAtAbs;
    if (xyDisplayBlanked && (++xyNonBlankAfterBlank >= 2u || elapsed >= 1920000ull)) {
        xyDisplayBlanked = false;
        if (xuanyuan_backlight27_display_blank)
            xuanyuan_backlight27_display_blank(false);
    }
}
static volatile uintptr_t xyDisplayObject;
static uintptr_t xyVisibleGop;
extern "C" bool xuanyuan_dpu_with_clock(bool (*)(void *), void *);
extern "C" void xuanyuan_flip_submit_delay(uint32_t us, bool trigger);
extern "C" int xuanyuan_a830_present_fences(uint32_t *);
extern "C" void xuanyuan_panel_request_refresh_hz(unsigned hz);
extern "C" void xuanyuan_panel_get_status(uint32_t *outPanelHz, uint32_t *outOk, uint32_t *outFail, uint32_t *outHwFrame);
extern "C" volatile uint32_t pagani_input_touch_events;
extern "C" volatile uint32_t xyDrrCurrentHz = 120u;
extern "C" volatile uint64_t xyAnimActiveUntilMs = 0ull;
extern "C" volatile uint64_t xy_psci_ret_inhibit_until;
static volatile uint32_t xySlowFncPrePrepUs = 0u;
static volatile uint32_t xyDrrWakes = 0u;
// [24B119-W48-LIVE-DIAG]
extern "C" volatile uint32_t xuanyuan_gpu_live_diag[16] = {};
extern "C" volatile uint32_t xuanyuan_ufs_live_diag[4];
extern "C" volatile uint32_t xuanyuan_batt_diag[8];
extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, uint8_t priority, thread_t *new_thread);
extern "C" void xuanyuan_a830_register_fence_wake(void (*)(void *), void *) __attribute__((weak));
extern "C" void xuanyuan_a830_arm_fence_watch(uint32_t, uint32_t) __attribute__((weak));
extern "C" void xuanyuan_a830_disarm_fence_watch(void) __attribute__((weak));
extern "C" void xuanyuan_cpufreq_wake(void) __attribute__((weak));
extern "C" void adreno830_dcvs_submit(void) __attribute__((weak));
extern "C" void (*volatile xy_sched_wake_cb)(uint32_t hint_id, uint32_t dur_ms);
extern "C" volatile uint32_t xy_sched_profile;
extern "C" volatile uint32_t xy_sched_drr_idle_ms;
extern "C" uint64_t xy_sched_now_ms(void);
extern "C" void native_legacy_drr_wake(void);
static void xySchedWakeHandler(uint32_t hint_id, uint32_t dur_ms);
extern "C" uint32_t native_adreno_app_submits(void) __attribute__((weak));
// [24B119-W48-LATE-DECL]
extern "C" void adreno830_dcvs_late_frame(uint32_t late_us) __attribute__((weak));

static inline void xyInhibitPsciRetention(uint64_t ticks)
{
    const uint64_t until = mach_absolute_time() + ticks;
    uint64_t current = __atomic_load_n(&xy_psci_ret_inhibit_until, __ATOMIC_RELAXED);
    // A swap can extend an existing touch deadline once its own hold reaches farther.
    while (current < until &&
           !__atomic_compare_exchange_n(&xy_psci_ret_inhibit_until, &current, until,
                                        true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

static inline void xyExtendAnimUntil(uint64_t untilMs)
{
    uint64_t current = __atomic_load_n(&xyAnimActiveUntilMs, __ATOMIC_RELAXED);
    while (current < untilMs &&
           !__atomic_compare_exchange_n(&xyAnimActiveUntilMs, &current, untilMs,
                                        true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

struct XyAnimFrame {
    uint32_t seq;
    uint32_t slot;
    uint32_t vsync_n;
    uint32_t rej_n;
    uint32_t last_rej;
    uint32_t drr_hz;
    uint32_t gpu_mhz;
    uint32_t gpu_busy;
    uint32_t cpu_d0_mhz;
    uint32_t cpu_d1_mhz;
    uint32_t fence_polls;
    uint32_t flip_polls;
    uint32_t flush_us;
    uint32_t flags;
    uint64_t t_valid_us;
    uint64_t t_kick_us;
    uint64_t t_fence_us;
    uint64_t t_prep_us;
    uint64_t t_copy_us;
    uint64_t t_flip_us;
    uint64_t t_done_us;
    uint64_t t_retire_us;
};
static_assert(sizeof(XyAnimFrame) == 120, "XyAnimFrame ABI");
static constexpr uint32_t kXyAnimCap = 256u;
static XyAnimFrame *xyAnimRing = nullptr;
static volatile uint32_t xyAnimWriteSeq = 0;
static XyAnimFrame xyAnimCur;
static uint64_t xyAnimNowUs() { uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000ull; }
struct XyPhysSeg { uintptr_t kv; uintptr_t dst; uint32_t len; };
static void xyFlushAndCopyBatch(const XyPhysSeg *batch, unsigned nb, bool useStnp, uint64_t &flushTicks) {
    if (!nb) return;
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uint32_t dline = 4u << ((ctr >> 16) & 0xfu);
    if (dline < 16u || dline > 256u) dline = 64u;
    uint64_t fl0 = 0, fl1 = 0;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(fl0));
    const uintptr_t mask = static_cast<uintptr_t>(dline - 1u);
    for (unsigned b = 0; b < nb; ++b) {
        uintptr_t p = batch[b].kv & ~mask;
        const uintptr_t end = batch[b].kv + batch[b].len;
        for (; p < end; p += dline)
            __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(fl1));
    flushTicks += (fl1 - fl0);
    for (unsigned b = 0; b < nb; ++b) {
        const uint8_t *src = reinterpret_cast<const uint8_t *>(batch[b].kv);
        uint8_t *dst = reinterpret_cast<uint8_t *>(batch[b].dst);
        uint32_t n = batch[b].len;
        if (useStnp && !(reinterpret_cast<uintptr_t>(dst) & 15u)) {
            while (n >= 64u) {
                uint64_t x0, x1, x2, x3, x4, x5, x6, x7;
                __asm__ volatile(
                    "prfm pldl1strm, [%8, #256]\n\t"
                    "ldp %0, %1, [%8, #0]\n\t"
                    "ldp %2, %3, [%8, #16]\n\t"
                    "ldp %4, %5, [%8, #32]\n\t"
                    "ldp %6, %7, [%8, #48]\n\t"
                    "stnp %0, %1, [%9, #0]\n\t"
                    "stnp %2, %3, [%9, #16]\n\t"
                    "stnp %4, %5, [%9, #32]\n\t"
                    "stnp %6, %7, [%9, #48]\n\t"
                    : "=&r"(x0), "=&r"(x1), "=&r"(x2), "=&r"(x3),
                      "=&r"(x4), "=&r"(x5), "=&r"(x6), "=&r"(x7)
                    : "r"(src), "r"(dst)
                    : "memory");
                src += 64u; dst += 64u; n -= 64u;
            }
            while (n >= 16u) {
                uint64_t x0, x1;
                __asm__ volatile(
                    "ldp %0, %1, [%2]\n\t"
                    "stnp %0, %1, [%3]\n\t"
                    : "=&r"(x0), "=&r"(x1)
                    : "r"(src), "r"(dst)
                    : "memory");
                src += 16u; dst += 16u; n -= 16u;
            }
        } else if (!(reinterpret_cast<uintptr_t>(dst) & 7u)) {
            while (n >= 32u) {
                uint64_t a, bb, c, d;
                __builtin_memcpy(&a, src, 8);
                __builtin_memcpy(&bb, src + 8, 8);
                __builtin_memcpy(&c, src + 16, 8);
                __builtin_memcpy(&d, src + 24, 8);
                volatile uint64_t *o = reinterpret_cast<volatile uint64_t *>(dst);
                o[0] = a; o[1] = bb; o[2] = c; o[3] = d;
                src += 32u; dst += 32u; n -= 32u;
            }
        }
        while (n && (reinterpret_cast<uintptr_t>(dst) & 3u)) {
            *reinterpret_cast<volatile uint8_t *>(dst) = *src;
            ++src; ++dst; --n;
        }
        while (n >= 4u) {
            uint32_t v;
            __builtin_memcpy(&v, src, 4u);
            *reinterpret_cast<volatile uint32_t *>(dst) = v;
            src += 4u; dst += 4u; n -= 4u;
        }
        while (n > 0u) {
            *reinterpret_cast<volatile uint8_t *>(dst) = *src;
            ++src; ++dst; --n;
        }
    }
}


static constexpr uint32_t kXyPhysSegCap = 8192u;
static constexpr uint32_t kXyPhysBatchCap = 64u;
static constexpr uint64_t kXyPhysChunkMax = 16u * 1024u;
static constexpr unsigned kXyCopyWorkers = 5u;

// [24B119-W48-WORKSTEAL]
// [24B119-W57-COPY]
static constexpr uint32_t kXyCopyTileSegs = 12u;
static constexpr uint64_t kXyCopyClosing = 1ull << 31;
static constexpr uint64_t kXyCopyInFlight = kXyCopyClosing - 1ull;

struct XyCopyJob {
    IOLock *wakeLock;
    IOLock *doneLock;
    const XyPhysSeg *segs;
    uint32_t count;
    bool useStnp;
    volatile uint32_t cursor;
    // Upper 32 bits: epoch. Bit 31: closed to entry. Lower 31 bits: workers.
    volatile uint64_t state;
    volatile uint32_t mainWaiting;
    volatile uint64_t maxWorkerFlush;
};

static XyCopyJob gCopyJob;
static XyPhysSeg *xyPhysSegs = nullptr;
static bool xyPhysSegsInUse = false;

static XyPhysSeg *xyAcquirePhysSegs()
{
    if (__atomic_exchange_n(&xyPhysSegsInUse, true, __ATOMIC_ACQUIRE))
        return nullptr;
    if (!xyPhysSegs)
        xyPhysSegs = static_cast<XyPhysSeg *>(IOMallocZeroData(sizeof(XyPhysSeg) * kXyPhysSegCap));
    auto *segs = xyPhysSegs;
    if (!segs)
        __atomic_store_n(&xyPhysSegsInUse, false, __ATOMIC_RELEASE);
    return segs;
}

static void xyCopyPhysRange(const XyPhysSeg *segs, uint32_t begin, uint32_t end,
    bool useStnp, uint64_t &flushTicks)
{
    while (begin < end) {
        const uint32_t count = end - begin < kXyPhysBatchCap ? end - begin : kXyPhysBatchCap;
        xyFlushAndCopyBatch(segs + begin, count, useStnp, flushTicks);
        begin += count;
    }
}

static void xyStealCopyTiles(const XyPhysSeg *segs, uint32_t count,
    bool useStnp, uint64_t &flushTicks)
{
    for (;;) {
        const uint32_t begin = __atomic_fetch_add(&gCopyJob.cursor, kXyCopyTileSegs, __ATOMIC_RELAXED);
        if (begin >= count)
            return;
        const uint32_t end = count - begin < kXyCopyTileSegs ? count : begin + kXyCopyTileSegs;
        xyCopyPhysRange(segs, begin, end, useStnp, flushTicks);
    }
}

static void xyCopyWorkerEntry(void *, wait_result_t)
{
    uint32_t seenEpoch = 0;
    for (;;) {
        IOLockLock(gCopyJob.wakeLock);
        uint64_t st = __atomic_load_n(&gCopyJob.state, __ATOMIC_ACQUIRE);
        while (static_cast<uint32_t>(st >> 32) == seenEpoch) {
            IOLockSleep(gCopyJob.wakeLock, const_cast<uint64_t *>(&gCopyJob.state), THREAD_UNINT);
            st = __atomic_load_n(&gCopyJob.state, __ATOMIC_ACQUIRE);
        }
        IOLockUnlock(gCopyJob.wakeLock);

        const uint32_t epoch = static_cast<uint32_t>(st >> 32);
        seenEpoch = epoch;
        bool entered = false;
        while (static_cast<uint32_t>(st >> 32) == epoch && !(st & kXyCopyClosing)) {
            // A delayed worker can race a later job's publication before its
            // CAS rejects the old epoch. Both pre-entry reads must be atomic.
            if (__atomic_load_n(&gCopyJob.cursor, __ATOMIC_RELAXED) >=
                __atomic_load_n(&gCopyJob.count, __ATOMIC_RELAXED))
                break;
            if (__atomic_compare_exchange_n(&gCopyJob.state, &st, st + 1ull, false,
                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                entered = true;
                break;
            }
        }
        if (!entered)
            continue;

        const XyPhysSeg *segs = gCopyJob.segs;
        const uint32_t count = __atomic_load_n(&gCopyJob.count, __ATOMIC_RELAXED);
        const bool useStnp = gCopyJob.useStnp;
        uint64_t localFlush = 0;
        xyStealCopyTiles(segs, count, useStnp, localFlush);
        // Drain WC stores before the caller completes the descriptor or flips.
        __asm__ volatile("dsb sy" ::: "memory");
        uint64_t maxFlush = __atomic_load_n(&gCopyJob.maxWorkerFlush, __ATOMIC_RELAXED);
        while (localFlush > maxFlush &&
            !__atomic_compare_exchange_n(&gCopyJob.maxWorkerFlush, &maxFlush, localFlush,
                false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }

        const uint64_t prev = __atomic_fetch_sub(&gCopyJob.state, 1ull, __ATOMIC_SEQ_CST);
        if ((prev & kXyCopyInFlight) == 1ull &&
            __atomic_load_n(&gCopyJob.mainWaiting, __ATOMIC_SEQ_CST)) {
            IOLockLock(gCopyJob.doneLock);
            // XNU keys waiters by event address, independently of the IOLock.
            IOLockWakeup(gCopyJob.doneLock, const_cast<uint32_t *>(&gCopyJob.mainWaiting), true);
            IOLockUnlock(gCopyJob.doneLock);
        }
    }
}

static unsigned xyStartCopyWorkers()
{
    // Only the physical-segment heap owner can start workers or publish jobs.
    static bool initTried = false;
    static unsigned active = 0;
    if (initTried)
        return active;
    initTried = true;
    gCopyJob.wakeLock = IOLockAlloc();
    gCopyJob.doneLock = IOLockAlloc();
    if (!gCopyJob.wakeLock || !gCopyJob.doneLock) {
        if (gCopyJob.wakeLock)
            IOLockFree(gCopyJob.wakeLock);
        if (gCopyJob.doneLock)
            IOLockFree(gCopyJob.doneLock);
        return 0;
    }
    for (unsigned i = 0; i < kXyCopyWorkers; ++i) {
        thread_t thread = THREAD_NULL;
        if (kernel_thread_start_priority(&xyCopyWorkerEntry, nullptr, 95u, &thread) == KERN_SUCCESS) {
            ++active;
            thread_deallocate(thread);
        }
    }
    return active;
}

static void xyRunParallelCopy(const XyPhysSeg *segs, uint32_t count,
    bool useStnp, uint64_t &flushTicks)
{
    if (count < 16u || !xyStartCopyWorkers()) {
        xyCopyPhysRange(segs, 0u, count, useStnp, flushTicks);
        return;
    }

    gCopyJob.segs = segs;
    __atomic_store_n(&gCopyJob.count, count, __ATOMIC_RELAXED);
    gCopyJob.useStnp = useStnp;
    __atomic_store_n(&gCopyJob.cursor, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gCopyJob.maxWorkerFlush, 0ull, __ATOMIC_RELAXED);
    IOLockLock(gCopyJob.wakeLock);
    const uint32_t nextEp = static_cast<uint32_t>(
        __atomic_load_n(&gCopyJob.state, __ATOMIC_RELAXED) >> 32) + 1u;
    __atomic_store_n(&gCopyJob.state, static_cast<uint64_t>(nextEp) << 32, __ATOMIC_RELEASE);
    IOLockWakeup(gCopyJob.wakeLock, const_cast<uint64_t *>(&gCopyJob.state), false);
    IOLockUnlock(gCopyJob.wakeLock);

    uint64_t mainFlush = 0;
    xyStealCopyTiles(segs, count, useStnp, mainFlush);
    uint64_t st = __atomic_fetch_or(&gCopyJob.state, kXyCopyClosing, __ATOMIC_ACQ_REL) | kXyCopyClosing;
    if (st & kXyCopyInFlight) {
        uint64_t start, frequency;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(start));
        const uint64_t spinLimit = frequency / 5000u;
        while ((st = __atomic_load_n(&gCopyJob.state, __ATOMIC_ACQUIRE)) & kXyCopyInFlight) {
            uint64_t now;
            __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
            if (now - start >= spinLimit)
                break;
            __asm__ volatile("yield");
        }
        if (st & kXyCopyInFlight) {
            IOLockLock(gCopyJob.doneLock);
            // Pair SC operations with the last worker so either we observe
            // completion here or that worker observes the waiter and wakes it.
            __atomic_store_n(&gCopyJob.mainWaiting, 1u, __ATOMIC_SEQ_CST);
            while (__atomic_load_n(&gCopyJob.state, __ATOMIC_SEQ_CST) & kXyCopyInFlight)
                IOLockSleep(gCopyJob.doneLock, const_cast<uint32_t *>(&gCopyJob.mainWaiting), THREAD_UNINT);
            __atomic_store_n(&gCopyJob.mainWaiting, 0u, __ATOMIC_RELAXED);
            IOLockUnlock(gCopyJob.doneLock);
        }
    }
    const uint64_t workerFlush = __atomic_load_n(&gCopyJob.maxWorkerFlush, __ATOMIC_ACQUIRE);
    if (workerFlush > mainFlush)
        mainFlush = workerFlush;
    flushTicks += mainFlush;
}
static volatile uintptr_t xyUserClients[8];
static volatile uint32_t xyUserClientCount;
/* bh-439: the family word whose nonzero value selects the validating swap_submit path. */
static volatile uint32_t xySwapFlag[3];
static volatile uint32_t xyKickPending;
static uint32_t xyKickCalls;
static uint32_t xyKickTrace;
static uint32_t xySlotTrace;
static uint32_t xySlotEnter;
static bool xyKickArmed;

// bh-439: swap-gate probe. The family's swap_submit reads the object word at +0x1c0c (written by
// applyStateRequest); with it zero it releases the swap silently. Boot args: xysw=1 force it after
// startDisplay, xysw=3 re-force at probe time, xyswv=<value>, xykick=1 kick a validated swap.
static void xyProbeSwapFlag(bool force)
{
    if (!xyDisplayObject)
        return;
    volatile uint32_t *flag = (volatile uint32_t *)((unsigned char *)(uintptr_t)xyDisplayObject + 0x1c0c);
    unsigned mode = 0, value = 1;
    PE_parse_boot_argn("xysw", &mode, sizeof(mode));
    PE_parse_boot_argn("xyswv", &value, sizeof(value));
    xySwapFlag[0] = *flag;
    if (force && (mode == 1u || mode == 2u || (mode == 3u && xyKickArmed)))
        *flag = value;
    xySwapFlag[1] = *flag;
    kprintf("XGPU SWFLAG mode=%u before=0x%x value=0x%x after=0x%x\n",
        mode, xySwapFlag[0], value, xySwapFlag[1]);
}
// bh-472: the family's completion-report virtual (collectCompletionReports) is pure in the
// family; the platform display answers it. GOP has no hardware completion telemetry, so record
// what the family asks for and answer unsupported (the caller ignores the status).
static uint32_t xyCcrCalls;
static uint64_t xyCcrArgs[4];
static uint32_t xyCcrStatus;
static uint32_t xyCcrPrint;
static void xyTrace(const char *name)
{
    unsigned i;
    for (i = 0; i < xyTraceUsed; ++i)
        if (xyTraceName[i] == name) { __atomic_add_fetch(&xyTraceHits[i], 1u, __ATOMIC_RELAXED); return; }
    if (xyTraceUsed >= XyTraceSlots) return;
    const unsigned slot = xyTraceUsed++;
    xyTraceName[slot] = name;
    __atomic_store_n(&xyTraceHits[slot], 1u, __ATOMIC_RELAXED);
    kprintf("XGPU IOMFB first %s\n", name);
}
extern "C" unsigned native_legacy_entry_trace(char *out, unsigned cap)
{
    unsigned at = 0;
    if (!out || !cap) return 0;
    out[0] = 0;
    at += (unsigned)snprintf(out + at, cap - at, "ccr:%u/%llx,%llx,%llx,%llx/%x ",
        xyCcrCalls, (unsigned long long)xyCcrArgs[0], (unsigned long long)xyCcrArgs[1],
        (unsigned long long)xyCcrArgs[2], (unsigned long long)xyCcrArgs[3], xyCcrStatus);
    for (unsigned i = 0; i < xyTraceUsed && at + 24 < cap; ++i)
        at += (unsigned)snprintf(out + at, cap - at, "%s:%u ", xyTraceName[i], xyTraceHits[i]);
    if (at + 60 < cap)
        at += (unsigned)snprintf(out + at, cap - at, "st=%u,%u,%u,%u,%u,%u,n%u",
            xyLastState[0], xyLastState[1], xyLastState[2], xyLastState[3], xyLastState[4],
            xyLastState[5], xyStateCalls);
    if (at + 120 < cap) {
        at += (unsigned)snprintf(out + at, cap - at, " obj=%p uc=%u", (void *)xyDisplayObject,
            xyUserClientCount);
        for (unsigned i = 0; i < xyUserClientCount && i < 8 && at + 24 < cap; ++i)
            at += (unsigned)snprintf(out + at, cap - at, ",%p", (void *)xyUserClients[i]);
    }
    if (at + 40 < cap && xyDisplayObject) {
        const uint32_t live=*(volatile uint32_t *)((unsigned char *)(uintptr_t)xyDisplayObject+0x1c0c);
        at += (unsigned)snprintf(out + at, cap - at, " fl=%x/%x/%x", xySwapFlag[0], xySwapFlag[1], live);
    }
    return at;
}

// The surface of a rejected swap, as the validator read it: width, height, format, planes, stride, allocation, descriptor length.
extern "C" void native_legacy_surface_rejected(uint64_t,uint64_t,uint32_t,uint32_t,uint64_t,uint64_t,uint64_t);
extern "C" bool native_legacy_prepare_scanout(void);
extern "C" void native_legacy_transfer_observed(IOReturn,const void *,uint64_t);
extern "C" void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes);
extern "C" void native_legacy_retirement_observed(IOService *);
// GPU hand-off (boot-arg fb-gpu=1): the frame is offered to the privileged GPU client instead of being copied; the swap retires when the
// client reports the GPU copy done (native_legacy_gpu_complete). A refused offer or a failed copy uses the CPU copy below and is counted.
// format: NGP_BGRX8888, or for a half-float surface NGP_RGBA16F_LINEAR / NGP_RGBA16F_ENCODED (the client converts it on the GPU).
extern "C" bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height,uint32_t format);
// The compositor's swapped surfaces, for a display that fetches them itself: [0] distinct surfaces seen, [1] swaps checked; for the first four, at
// [2 + 3 * k]: allocation bytes, physical segments, largest segment (KiB). The pages are wired for the count and released.
extern "C" {volatile uint32_t native_legacy_surfaces[14];}
// Direct scanout (dpu-scanout=2): the display's two pipes fetch the compositor's surface through the display bank's window
// (NativeUfs native_ufs_dpu_map). [0] flips, [1] surfaces mapped, [2] map failures, [3] latches that took over 50 ms, [4] longest latch (us),
// [5] latch total (us, for the mean), [6] surfaces let go, [7] swaps that fell back to the copy, [8] flips back to the boot memory,
// [9] swaps held back until the GPU had written the frame (the compositor submits the swap when the command buffer is scheduled), [10] total
// and [11] longest wait (us), [12] waits that reached 250 ms, [13] waits of 8 ms or more (longer than a refresh at 120 Hz: the frame missed a flip).
extern "C" {
    volatile uint32_t native_legacy_direct[14];
    volatile uint64_t native_legacy_last_display_wait;
}
extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired);
extern "C" bool native_adreno_fences_detail(uint32_t *,uint32_t *,uint32_t *);
// The swap lifecycle: native_legacy_ring holds the newest native_legacy_ring_cap events (allocated at start: a static array of this size no longer fits the kernel's data segment), {[0] microseconds since boot (64 bit), [1] event << 56 | slot + 1 << 48 |
// swaps validated and not retired << 40 | GPU fences outstanding << 24 | the request's tag (24 bits)}. Events: 1 swap validated, 2 fence wait
// begun, 3 fence passed, 4 flipped to a slot, 5 latched, 6 retired, 7 offered to the GPU copy, 8 blank frame. native_legacy_snap is the 64
// events before the first swap whose validation to flip took over 100 ms (native_legacy_snap_count 1 once taken). native_legacy_swapstat:
// [0] swaps validated, [1] kicks, [2] kicks refused for a swap in flight (transferred), [3] refused while the display is not ready, [4] with no
// validated head, [5] direct flips refused for a latch in flight, [6] fence waits begun, [7] swaps that took the copy path, [8] blank frames,
// [9] flips, [10] latches, [11] retires, [12] validation to flip over 100 ms, [13] the longest (us), [14] their total (us), [15] most swaps
// validated and not yet retired.
extern "C" {volatile uint64_t native_legacy_center_half[2];}
extern "C" {volatile uint64_t (*native_legacy_ring)[2]=nullptr;volatile uint32_t native_legacy_ring_cap=0;volatile uint32_t native_legacy_ring_count;volatile uint64_t native_legacy_snap[64][2];volatile uint32_t native_legacy_snap_count;volatile uint32_t native_legacy_swapstat[16];}
// What the compositor presents and where each frame goes: swaps accepted with [0] plain 'BGRA', [1] one-plane compressed '&BGA', [2] half-float
// 'RGhA'; [3] swaps refused for the surface's format and [4] that format (the last one); frames [5] the display pipes fetch themselves (8-bit
// only), handed to the GPU client as [6] 8-bit and [7] half float, converted by the CPU as [8] 8-bit and [9] half float. A render server
// that takes the device for a virtual machine draws half float (QuartzCore's IOMFBDisplay::framebuffer_pixel_format), which the display pipes
// cannot fetch: every such frame costs one more full-screen pass.
extern "C" {volatile uint32_t native_legacy_formats[10];}
static inline void countFormat(unsigned index) {native_legacy_formats[index]=native_legacy_formats[index]+1;}
extern "C" uint32_t native_ufs_dpu_map(unsigned slot,const uint64_t *pages,unsigned count);
extern "C" volatile uint32_t native_ufs_dpu_state;
static void noteSurface(OSObject *surface,IOMemoryDescriptor *memory)
{
    static OSObject *seen[4];
    native_legacy_surfaces[1]=native_legacy_surfaces[1]+1;
    for(OSObject *known:seen)if(known==surface)return;
    const unsigned k=native_legacy_surfaces[0];
    native_legacy_surfaces[0]=k+1;
    if(k>=4)return;
    seen[k]=surface;
    if(memory->prepare()!=kIOReturnSuccess)return;
    uint32_t segments=0;uint64_t largest=0;
    for(IOByteCount offset=0,length=0;offset<memory->getLength() && segments<100000;offset+=length,++segments) {
        if(!memory->getPhysicalSegment(offset,&length,kIOMemoryMapperNone) || !length)break;
        if(length>largest)largest=length;
    }
    memory->complete();
    native_legacy_surfaces[2+3*k]=uint32_t(memory->getLength());native_legacy_surfaces[3+3*k]=segments;native_legacy_surfaces[4+3*k]=uint32_t(largest>>10);
}
extern "C" void native_legacy_gpu_fallback_observed(int status);
// Swaps retired when the GPU client took the frame (before its copy finished), and copies that then failed after such a retirement.
extern "C" {volatile uint64_t native_legacy_early_retires,native_legacy_early_failures;}
// Swaps the family gave up on after waiting 5 s for them (cancelSwapsAfterTimeout).
extern "C" {volatile uint64_t native_legacy_swap_timeouts;}
// Display refresh tick (boot-arg vsync=<Hz>, 0 or absent: off). The original family sends the compositor's vsync message (type 5)
// through native_legacy_vsync_notify, the unchanged original sender, but only a platform subclass calls it from the panel's vblank and
// that subclass is not part of this port: without it the render server never saw a vsync. The GOP scanout has no vblank interrupt, so a
// work-loop timer stands in for it while at least one client has vsync notifications enabled. Events: 0 armed, 1 sent, 2 idle (no client),
// 3 late (deadline passed, cadence restarted), 4 started, 5 refresh properties reported at that rate.
extern "C" void native_legacy_vsync_notify(void *display,uint64_t timestamp,uint64_t continuousTime,uint64_t interval);
// The panel's refresh rate in Hz for the tick and the refresh properties below (0: none, the render server's own 1/60 s). By default
// boot-arg vsync; a platform may answer otherwise (its display device's mode).
extern "C" __attribute__((weak)) unsigned native_legacy_refresh_hz(void) {
    unsigned hz=0;PE_parse_boot_argn("vsync",&hz,sizeof(hz));return hz;
}
// The unchanged original setDisplayRefreshProperties: publishes IOMFBDisplayRefresh from slot 301 (getRefreshAttributes below).
extern "C" bool native_legacy_set_refresh_properties(void *display);
extern "C" void native_legacy_vsync_observed(unsigned event,unsigned hz);
extern "C" uint64_t mach_continuous_time(void);
extern "C" void flush_dcache64(addr64_t addr,unsigned count,int phys);
extern "C" vm_map_address_t phystokv_range(uint64_t pa, vm_size_t *max_len);
// 32-bit BGRA, plain ('BGRA') or in Apple's lossless-compressed spelling ('&BGA', one plane): the GPU that renders the surface here writes plain rows
// either way (no compression is implemented), so the bytes are the same.
static inline bool nativeBgra(uint32_t format,uint32_t planes) {
    return (format==0x42475241 && !planes) || (format==0x26424741 && planes<=1);
}
// 64-bit RGBA half float ('RGhA', one plane): iPadOS 27's render server picks it for this panel's framebuffer once a Metal device renders
// (every Metal frame was refused while only BGRA was taken). The copy converts it to the scanout's BGRA (convertHalfRows below).
static inline bool nativeHalf(uint32_t format,uint32_t planes) {return format==0x52476841 && !planes;}
static inline bool nativeScanoutFormat(uint32_t format,uint32_t planes) {return nativeBgra(format,planes) || nativeHalf(format,planes);}
// One byte per positive half bit pattern (32768); negative values and NaNs give 0, values of 1.0 and above 255.
static uint8_t *halfTable() {
    static uint8_t *table;
    if(table)return table;
    uint8_t *made=static_cast<uint8_t *>(IOMalloc(32768));
    if(!made)return nullptr;
    unsigned mode=1;PE_parse_boot_argn("fb-half",&mode,sizeof(mode));
    const uint16_t *thresholds=mode==2?native_half::kEncoded:native_half::kLinear;
    unsigned code=0;
    for(unsigned bits=0;bits<32768;++bits) {
        while(code<255 && bits>=thresholds[code])++code;
        made[bits]=(bits>=0x7c00)?(bits==0x7c00?255:0):uint8_t(code);
    }
    if(!__sync_bool_compare_and_swap(&table,(uint8_t *)nullptr,made))IOFree(made,32768);
    return table;
}
// Rows of RGBA half floats to the scanout's BGRA rows (alpha opaque). Returns false when the table cannot be made or a row runs past either end.
static bool convertHalfRows(volatile void *dst,uint64_t dstLength,uint64_t dstStride,const void *src,uint64_t srcLength,uint64_t srcStride,
                            uint32_t width,uint32_t height) {
    const uint8_t *table=halfTable();
    if(!table || dstStride<uint64_t(width)*4 || srcStride<uint64_t(width)*8 || !height ||
       dstStride*(height-1)+uint64_t(width)*4>dstLength || srcStride*(height-1)+uint64_t(width)*8>srcLength)return false;
    for(uint32_t y=0;y<height;++y) {
        const uint64_t *in=reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(src)+srcStride*y);
        volatile uint32_t *out=reinterpret_cast<volatile uint32_t *>(static_cast<volatile uint8_t *>(dst)+dstStride*y);
        for(uint32_t x=0;x<width;++x) {
            const uint64_t p=in[x];
            const uint32_t r=uint32_t(p)&0xffff,g=uint32_t(p>>16)&0xffff,b=uint32_t(p>>32)&0xffff;
            const uint32_t rv=(r&0x8000)?0:table[r],gv=(g&0x8000)?0:table[g],bv=(b&0x8000)?0:table[b];
            out[x]=0xff000000u|(rv<<16)|(gv<<8)|bv;
        }
    }
    return true;
}
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
// macOS: the family's swap-info sender (swap_info_notify_dispatch_gated, bound by the build) and this kernel's own async result
// sender (protected in IOUserClient.h).
extern "C" void native_legacy_swap_info_dispatch(void *display,void *blob);
IOReturn nativeSendAsyncResult(io_user_reference_t *reference,IOReturn result,io_user_reference_t *args,UInt32 count,IOOptionBits options)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");
// macOS reads the display's modes from its timing and color elements (CoreDisplay, WindowServer): IOAVFamily's constructors, bound
// by the build (IOAVVideoTimingElement::withData, ::setColorElements, IOAVVideoColorElement::withCapabilities). The enumerations
// are passed as their integer values.
extern "C" OSObject *native_legacy_ioav_timing(const void *data,uint32_t standardType,uint32_t timingStandard);
extern "C" void native_legacy_ioav_timing_colors(OSObject *timing,OSArray *colors);
// IOMobileFramebufferLegacy::hotPlug_notify(unsigned long long) (macOS): the digital out state IOMobileFramebufferGetDigitalOutState answers.
extern "C" void native_legacy_hotplug_notify(void *display,uint64_t state);
// The request fields validateSwap reads (rectangles, layer masks, options, dimensions, surfaces), for the rejection report of the board probe.
extern "C" const unsigned native_legacy_request_layout[6]={kRequestRect0,kRequestRect1,kRequestMasks,kRequestOptions,kRequestDims,kRequestSurfaces};
extern "C" OSObject *native_legacy_ioav_color(uint32_t standardType,uint32_t depth,uint32_t encoding,uint32_t range,uint32_t eotf,
    uint32_t colorimetry,bool,const OSDictionary *,const OSDictionary *,const OSDictionary *,const OSSet *);
// IOAVElement: its ID (u64) and score (u32); the byte after the score marks an invalid score (IOAVElement::init clears the ID,
// copyProperties reads all three, hasValidScore tests the byte, 26C5035r).
static constexpr unsigned kIOAVElementID=16,kIOAVElementScore=24;
static constexpr uint64_t kDisplayColorID=100,kDisplayTimingID=1000;
#endif
class NativeLegacyDisplay;

struct XyKickWorker {
    IOLock *lock;
    NativeLegacyDisplay *display;
    uint32_t kickSeq;
    bool started;
    bool initTried;
};

static XyKickWorker xyKickWorker;
static_assert(sizeof(gCopyJob) + sizeof(xyKickWorker) + sizeof(xyPhysSegs) +
    sizeof(xyPhysSegsInUse) < 320, "Display worker static storage budget");

static bool xyAttachKickWorker(NativeLegacyDisplay *display);
static void xyDetachKickWorker(NativeLegacyDisplay *display);
static bool xySignalKickWorker(NativeLegacyDisplay *display);

static void xyFenceWakeCallback(void *ctx)
{
    xySignalKickWorker(static_cast<NativeLegacyDisplay *>(ctx));
}

static NativeLegacyDisplay *gDirectDisplay = nullptr;
static IOLock *gSnapshotLock = nullptr;
extern "C" void native_legacy_direct_snapshot(void);
class NativeLegacyDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(NativeLegacyDisplay)
    IOMemoryMap *bootMapping=nullptr;
    bool bootMappingWC=false;
    void *shadow=nullptr;uint64_t shadowBytes=0;bool shadowValid=false;
    bool primary=false;
    bool logicalPM=false;
    bool transferred=false;
    // Every request the validator accepted and the family has not retired yet. A client may submit swap N+1 while swap N is still on the GPU
    // (int-131: swap 3 was validated during swap 2's GPU copy and one remembered pointer lost swap 2, which then never retired and left
    // every wait on it busy), so more than one can be pending.
    const OriginalLegacySwapRequest *validated[8]={};
    bool isValidated(const OriginalLegacySwapRequest *request) const {
        if(!request)return false;
        for(auto entry: validated)if(entry==request)return true;
        return false;
    }
    void removeValidated(const OriginalLegacySwapRequest *request) {for(unsigned i=0;i<8;++i)if(validated[i]==request){validated[i]=nullptr;validatedAt[i]=0;traceRequestIds[i]=0;}}
    uint64_t traceRequestIds[8];
    uint64_t traceNextRequest=0;
    uint64_t traceId(const OriginalLegacySwapRequest *r) {for(unsigned i=0;i<8;++i)if(validated[i]==r){if(!traceRequestIds[i])traceRequestIds[i]=++traceNextRequest;return traceRequestIds[i];}return 0;}
    uint64_t validatedAt[8];   // no initializer: IOKit objects are allocated zeroed, and a member memset would push the constructor's call to the original C2 out of the binding check's window
    static uint64_t nowUs() {uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;}
    unsigned validatedCount() const {unsigned n=0;for(auto entry: validated)if(entry)++n;return n;}
    void stat(unsigned index) {native_legacy_swapstat[index]=native_legacy_swapstat[index]+1;}
    void note(unsigned event,int slot,const OriginalLegacySwapRequest *request) {
        uint32_t outstanding=0;
#if !defined(NATIVE_LEGACY_CPU_GOP)
        if(&native_gpu_trace_enabled && native_gpu_trace_enabled()) {
            OSObject *surface=nullptr;
            if(request)memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+kRequestSurfaces,sizeof(surface));
            IOMemoryDescriptor *memory=surface?native_legacy_surface_descriptor(surface):nullptr;
            uint64_t physical=0;
            // Validation precedes prepare(). Only a retained direct slot owns wired pages.
            for(const auto &wired:directSlots)if(wired.surface==surface && wired.memory==memory){physical=wired.physical;break;}
            gpuTraceEvent(GpuTraceDisplay,0,traceId(request),event,uint64_t(uintptr_t(request)),uint64_t(uintptr_t(surface)),physical,
                          slot,shownSlot,pendingSlot,validatedCount());
            if(surface && (event==1 || event==4))gpuTraceEvent(GpuTraceDisplaySurface,0,traceId(request),physical,native_legacy_surface_width(surface),
                native_legacy_surface_height(surface),native_legacy_surface_stride(surface),native_legacy_surface_format(surface),
                native_legacy_surface_allocation(surface),memory?memory->getLength():0);
        }
        uint32_t submitted=0,retired=0;
        if(&native_adreno_fences && native_adreno_fences(&submitted,&retired)){const int32_t d=int32_t(submitted-retired);outstanding=d>0?(d>255?255:uint32_t(d)):0;}
#endif
        if(!native_legacy_ring_cap)return;
        const uint32_t n=native_legacy_ring_count;volatile uint64_t *at=native_legacy_ring[n&(native_legacy_ring_cap-1)];
        at[0]=nowUs();
        at[1]=uint64_t(event)<<56|uint64_t(slot+1)<<48|uint64_t(validatedCount()&255)<<40|uint64_t(outstanding)<<24|((uintptr_t(request)>>4)&0xffffff);
        native_legacy_ring_count=n+1;
    }
    // Microseconds since this request was validated, 0 when it is not tracked.
    uint64_t sinceValidated(const OriginalLegacySwapRequest *request) const {
        for(unsigned i=0;i<8;++i)if(validated[i]==request && validatedAt[i])return nowUs()-validatedAt[i];
        return 0;
    }
    void noteFlipDelay(const OriginalLegacySwapRequest *request) {
        const uint64_t us=sinceValidated(request);
        if(!us)return;
        native_legacy_swapstat[14]=native_legacy_swapstat[14]+uint32_t(us);
        if(us>native_legacy_swapstat[13])native_legacy_swapstat[13]=uint32_t(us>0xffffffffull?0xffffffffull:us);
        if(us>100000) {
            stat(12);
            if(!native_legacy_snap_count && native_legacy_ring_cap) {
                const uint32_t n=native_legacy_ring_count;
                for(unsigned i=0;i<64;++i) {
                    const uint32_t from=n>=64?n-64+i:i;
                    const uint32_t mask=native_legacy_ring_cap-1;native_legacy_snap[i][0]=from<n?native_legacy_ring[from&mask][0]:0;native_legacy_snap[i][1]=from<n?native_legacy_ring[from&mask][1]:0;
                }
                native_legacy_snap_count=1;
            }
        }
    }
    void storeValidated(unsigned slot, const OriginalLegacySwapRequest *request)
    {
        validated[slot] = request;
        validatedAt[slot] = nowUs();
        if (traceValidation)
            validatedActivity[slot] = observeFlipActivity();
    }

    void addValidated(const OriginalLegacySwapRequest *request) {
        if (isValidated(request))
            return;
        for (unsigned i = 0; i < sizeof(validated) / sizeof(validated[0]); ++i) {
            if (!validated[i]) {
                storeValidated(i, request);
                return;
            }
        }
        storeValidated(0, request);
    }
    const OriginalLegacySwapRequest *gpuRequest=nullptr;
    uint64_t gpuTraceRequest=0;
    uint64_t gpuLength=0;
    bool gpuBypass=false;
    // The swap of the frame the GPU client is copying already retired (boot-arg early-retire, default 1). Retiring the offered
    // swap releases the frame shown before it, whose copy has finished (transferred held this one back); the offered frame itself stays
    // in use until the next swap retires, so the compositor never writes a frame the GPU is still reading.
    bool gpuRetired=false;
    // How a half-float surface is encoded (boot-arg fb-half=2: values already sRGB-encoded), as the GPU client converts it.
    static uint32_t halfOfferFormat() {
        unsigned mode=1;PE_parse_boot_argn("fb-half",&mode,sizeof(mode));
        return mode==2?NGP_RGBA16F_ENCODED:NGP_RGBA16F_LINEAR;
    }
    // The refresh tick runs on the family's work loop, the loop of the command gate that registers and removes the vsync clients, so the
    // client queue (kLegacyVsyncClients) never changes while the sender walks it.
    IOTimerEventSource *vsyncTimer=nullptr;
    IOTimerEventSource *deferredKickTimer = nullptr;
    bool deferredKickPending = false;
    uint64_t vsyncInterval=0,vsyncNext=0;
    uint64_t lastHwLatchMach = 0;
    bool flipCoarseWake = false;
    bool fenceWakeRegistered = false;
    uint32_t xyCachedWidth = 0, xyCachedHeight = 0;
    const OriginalLegacySwapRequest *xyAnimRequest = nullptr;
    uint64_t xyAnimPrePrepUs = 0, xyAnimPreWaitUs = 0;
    unsigned vsyncHz=0;
    bool vsyncArmed=false;
    bool drrEnabled = false;
    unsigned drrHz = 0, drrPanelHz = 0, drrMinHz = 0, drrMaxHz = 0;
    unsigned drrSwitches = 0, drrPanelOk = 0, drrPanelFail = 0, drrWakes = 0, drrStaticSkips = 0;
    uint64_t drrInterval = 0, drrLastActivityMs = 0, drrLastSwapMs = 0, drrLastLogMs = 0;
    uint64_t drrLastTouchMs = 0;
    uint32_t drrSeenAppSubmits = 0;
    uint64_t drrLastAppSubmitMs = 0;
    uint64_t drrLastSwapUs = 0;
    uint8_t drrFastStreak = 0;
    uint8_t drrBusyStreak = 0;
    uint8_t xyAnimStreak = 0;
    uint32_t drrSeenTouches = 0, drrLastHwFrame = 0;

    static uint64_t drrNowMs() {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns / 1000000ull;
    }

    uint64_t activeVsyncInterval() const {
        return (drrEnabled && drrInterval) ? drrInterval : vsyncInterval;
    }

    void drrApplyHz(unsigned wantHz, bool rearmNow) {
        if (!drrEnabled || !wantHz)
            return;
        const unsigned wantPanelHz = (wantHz == 30u) ? 60u : wantHz;
        uint32_t fc = 0;
        xuanyuan_panel_request_refresh_hz(wantPanelHz);
        xuanyuan_panel_get_status(&drrPanelHz, &drrPanelOk, &drrPanelFail, &fc);
        lastHwLatchMach = 0; // A latch sampled before the rate change has a different phase reference.
        drrHz = wantHz;
        nanoseconds_to_absolutetime(1000000000ull / drrHz, &drrInterval);
        __atomic_store_n(&xyDrrCurrentHz, drrHz, __ATOMIC_RELEASE);
        if (!drrMinHz || drrHz < drrMinHz)
            drrMinHz = drrHz;
        if (drrHz > drrMaxHz)
            drrMaxHz = drrHz;
        ++drrSwitches;
        if (drrSwitches <= 32u || drrHz == 1u || drrHz == 10u) {
            kprintf("XGPU DRR hz=%u panel=%u sw=%u ok=%u fail=%u wakes=%u hw_frame=%u\n",
                drrHz, drrPanelHz, drrSwitches, drrPanelOk, drrPanelFail, drrWakes, fc);
        }
        if (rearmNow && vsyncTimer && vsyncArmed) {
            const uint64_t now = mach_absolute_time();
            if (vsyncNext > now + drrInterval) {
                vsyncNext = now + drrInterval;
                vsyncTimer->wakeAtTime(kIOTimeOptionsWithLeeway, vsyncNext, 0);
            }
        }
    }

    public:
    void premapFlipSpare()
    {
        if (flipSpare)
            return;
        ++flipMapAttempts;
        auto *spare = IODeviceMemory::withRange(FlipAddress[1], FlipBytes);
        flipMapResult = spare ? 1u : 0u;
        if (spare) {
            const IOOptionBits modes[] = {kIOMapWriteCombineCache, kIOMapInhibitCache};
            for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
                flipSpare = spare->map(kIOMapAnywhere | modes[i]);
                if (!flipSpare)
                    continue;
                flipMapResult |= 2u << i;
                flipMapAddress = flipSpare->getPhysicalAddress();
                flipMapLength = flipSpare->getLength();
                if (flipSpare->getVirtualAddress() && flipMapLength == FlipBytes && flipMapAddress == FlipAddress[1])
                    break;
                OSSafeReleaseNULL(flipSpare);
            }
            spare->release();
        }
        kprintf("XGPU XFLIP premap ok=%u pa=%llx size=%llu\n",
            flipSpare ? 1u : 0u,
            static_cast<unsigned long long>(flipMapAddress),
            static_cast<unsigned long long>(flipMapLength));
    }

    void drrNoteActivity(bool fromTouch) {
        const uint64_t nowMs = drrNowMs();
        if (fromTouch) {
            xyAnimStreak = 0;
            xyExtendAnimUntil(nowMs + 750ull);
            xyInhibitPsciRetention(384000ULL); // 20 ms at 19.2 MHz
            if (xuanyuan_cpufreq_wake) xuanyuan_cpufreq_wake();
            if (drrEnabled && drrHz != vsyncHz && adreno830_dcvs_submit)
                adreno830_dcvs_submit();
            drrLastTouchMs = nowMs;
            drrLastActivityMs = nowMs;
            drrBusyStreak = 0;
            drrFastStreak = 0;
            uint32_t pHz = vsyncHz;
            xuanyuan_panel_get_status(&pHz, nullptr, nullptr, nullptr);
            drrPanelHz = pHz;
            if (drrEnabled && drrHz != vsyncHz) {
                ++drrWakes;
                __atomic_fetch_add(&xyDrrWakes, 1u, __ATOMIC_RELAXED);
                drrApplyHz(vsyncHz, true);
            }
        } else {
            const uint64_t nowUsVal = xyAnimNowUs();
            const uint64_t dtUs = (drrLastSwapUs && nowUsVal > drrLastSwapUs) ? (nowUsVal - drrLastSwapUs) : 0ull;
            drrLastSwapUs = nowUsVal;
            drrLastSwapMs = nowMs;
            const uint64_t sinceTouchMs = (nowMs >= drrLastTouchMs) ? (nowMs - drrLastTouchMs) : 0ull;
            // [24B119-W48-ANIM-EXT]
            if (drrLastTouchMs && drrHz >= 120u && dtUs > 0ull && dtUs <= 36000ull && sinceTouchMs < 2200ull) {
                if (xyAnimStreak < 16u)
                    ++xyAnimStreak;
                if (xyAnimStreak >= 2u) {
                    xyExtendAnimUntil(nowMs + 220ull);
                    if (sinceTouchMs < 1500ull)
                        xyInhibitPsciRetention(192000ULL); // 10 ms at 19.2 MHz
                }
            } else {
                xyAnimStreak = 0;
            }
            // Keep a touch-initiated high refresh while the GPU is still
            // presenting interactive work. Never wake a low-rate panel here.
            const uint32_t busyPermille = __atomic_load_n(&xuanyuan_gpu_live_diag[1], __ATOMIC_RELAXED);
            if (drrEnabled && drrHz >= 120u && drrLastTouchMs && sinceTouchMs < 10000ull &&
                dtUs >= 4000ull && dtUs <= 25000ull && busyPermille >= 450u && busyPermille <= 1000u) {
                if (drrBusyStreak < 4u) ++drrBusyStreak;
                if (drrBusyStreak == 4u) drrLastActivityMs = nowMs;
            } else {
                drrBusyStreak = 0;
            }
            if (dtUs > 0ull && dtUs <= 11000ull && sinceTouchMs < 1500ull) {
                if (drrFastStreak < 16u)
                    ++drrFastStreak;
                if (drrFastStreak >= 4u) {
                    // Confirmed sustained >90 Hz animation following a touch (never triggered by idle 60 Hz wallpaper).
                    drrLastActivityMs = nowMs;
                    if (drrEnabled && drrHz < vsyncHz) {
                        ++drrWakes;
                        __atomic_fetch_add(&xyDrrWakes, 1u, __ATOMIC_RELAXED);
                        drrApplyHz(vsyncHz, true);
                    }
                }
            } else {
                drrFastStreak = 0;
                if (drrEnabled && drrHz < 10u) {
                    // Sparse background update wakes deep 1 Hz idle to 10 Hz only (never 120 Hz).
                    drrApplyHz(10u, true);
                }
            }
        }
    }
    protected:
    // Direct scanout state, used on the work loop only. DPU 9.2 inside the MDP block (0xae01000): VIG 0 and 1 at 0x4000 and 0x6000 (source
    // address 0 at +0x14, stride 0 at +0x24; VIG 1 takes the right half through its own source x), CTL 0 at 0x15000 (flush at +0x18, VIG 0
    // and 1 are bits 0 and 1). i562: a flush of the two pipes latched within 5.4 ms with no start (the panel refreshes by itself).
    struct DirectSlot {OSObject *surface;IOMemoryDescriptor *memory;uint32_t iova;uint64_t used,physical;};
    static constexpr unsigned kDirectSlots=4;
    DirectSlot directSlots[kDirectSlots]={};
    IOMemoryMap *mdpMap=nullptr;
    volatile uint32_t *mdp=nullptr;
    uint64_t *directPages=nullptr;
    IOTimerEventSource *latchTimer=nullptr;
    const OriginalLegacySwapRequest *latchRequest=nullptr;
    uint64_t latchStart=0,directClock=0;
    int shownSlot=-1,pendingSlot=-1;
    uint32_t shownStride=0;
    // Keep the first successful fence snapshot for this request across pending and busy polls.
    const OriginalLegacySwapRequest *fenceFor=nullptr;
    uint32_t fenceTarget=0;
    uint64_t fenceSince=0;
    bool fenceCaptured=false,fenceSlow=false;
    IOTimerEventSource *fenceTimer=nullptr;
    bool directOn=false,directBoot=true;
    // The firmware reserves [0xfc800000, 0xff300000) for the splash scanout.
    // Both frame addresses were read by the dual-VIG route in the xds trials.
    static constexpr uint32_t FlipAddress[] = {0xfc800000u, 0xfda00000u};
    static constexpr uint32_t FlipWidth = 1440u, FlipHeight = 3200u;
    static constexpr uint32_t FlipStride = FlipWidth * sizeof(uint32_t);
    static constexpr uint32_t FlipBytes = FlipStride * FlipHeight;
    static constexpr unsigned FlipPipes[] = {0x5000u, 0x7000u};
    static constexpr unsigned FlipCtl = 0x16000u, FlipIntf = 0x36000u;
    static constexpr unsigned FlipFlush = FlipCtl + 0x18u;
    static constexpr unsigned FlipFrame = FlipIntf + 0xacu;
    static constexpr unsigned FlipAutoRefresh = FlipIntf + 0x2b4u;
    static constexpr uint32_t FlipAutoRefreshEnable = 1u << 31;
    static constexpr uint32_t FlipMask = (1u << 17) | 3u;
    static_assert(FlipAddress[0] + FlipBytes <= FlipAddress[1]);
    static_assert(FlipAddress[1] + FlipBytes <= 0xff300000u);

    IOMemoryMap *flipRegisters = nullptr;
    IOMemoryMap *flipSpare = nullptr;
    volatile uint32_t *flipMmio = nullptr;
    bool flipTried = false, flipActive = false, flipLost = false;
    unsigned flipFront = 0, flipCount = 0, flipStage = 0;
    uint32_t flipRoute[13] = {};
    uint64_t flipMapAddress = 0, flipMapLength = 0, nextMapAttempt = 0;
    unsigned flipMapAttempts = 0, flipMapResult = 0;
    struct FlipActivity {
        unsigned vsyncs, accepted, rejected, reason;
    } validatedActivity[sizeof(validated) / sizeof(validated[0])] = {};
    unsigned flipRejected = 0, lastFlipReject = 0;

    struct FlipTiming {
        uint64_t validatedUs, fenceBegan, fenceReady;
        FlipActivity activity;
    } preparingFlip = {};

    struct FlipRequest {
        const OriginalLegacySwapRequest *swap;
        uint64_t bytes, began;
        uint32_t frame;
        unsigned slot;
        bool blank, triggered, retired;
        FlipTiming timing;
    } pendingFlip = {};

    const OriginalLegacySwapRequest *producerRequest = nullptr;
    uint64_t producerBegan = 0;
    uint32_t producerTarget = 0, producerGeneration = 0;
    bool producerCaptured = false, producerFenceEnabled = false;
    unsigned producerWaits = 0;
    unsigned flipPollMs = 3u, cadencePhase = 0;
    bool cadenceEnabled = false, pollProducerDirectly = false, traceFlipTiming = false;
    bool traceValidation = false;
    struct FlipGap {
        uint64_t previous, submitted, latched;
        FlipTiming timing;
        FlipActivity previousActivity;
        unsigned frame;
        bool blank;
    };
    struct FlipCadence {
        uint64_t began = 0, previous = 0;
        uint64_t maxGapUs = 0, maxLatchUs = 0, maxFenceUs = 0;
        unsigned frames = 0, gapsOver25 = 0, gapsOver34 = 0, gapsOver50 = 0;
        unsigned fencesOver8 = 0, fencePolls = 0;
        FlipActivity previousActivity = {};
        FlipGap longest = {};
    } cadence;

    static uint64_t flipTimeUs(uint64_t tick)
    {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(tick, &ns);
        return ns / 1000u;
    }

    FlipActivity observeFlipActivity() const
    {
        return {vscDeliveries, native_legacy_swapstat[0], flipRejected, lastFlipReject};
    }

    void beginFlipTiming(const OriginalLegacySwapRequest *request)
    {
        preparingFlip = {};
        if (!cadencePhase)
            return;
        for (unsigned i = 0; i < sizeof(validated) / sizeof(validated[0]); ++i) {
            if (validated[i] == request) {
                // A blank swap skips the producer fence.
                const uint64_t now = mach_absolute_time();
                preparingFlip = {validatedAt[i], now, now, validatedActivity[i]};
                return;
            }
        }
    }

    void setDeferredKickTimeoutUS(unsigned delayUs)
    {
        uint64_t interval = 0;
        nanoseconds_to_absolutetime(static_cast<uint64_t>(delayUs) * 1000ull, &interval);
        deferredKickTimer->setTimeout(kIOTimeOptionsWithLeeway, interval, 0);
    }

    void deferPresentationUS(unsigned delayUs)
    {
        __atomic_store_n(&deferredKickPending, true, __ATOMIC_RELEASE);
        setDeferredKickTimeoutUS(delayUs);
    }

    void armFlipPollTimer(bool initial)
    {
        if (initial && (!drrEnabled || drrHz == vsyncHz) && lastHwLatchMach) {
            const uint64_t period = activeVsyncInterval();
            const uint64_t now = mach_absolute_time();
            if (period && now >= lastHwLatchMach && now - lastHwLatchMach <= period * 16ull) {
                const uint64_t phase = (now - lastHwLatchMach) % period;
                const uint64_t rem = period - phase;
                uint64_t leadAbs = 0, pollAbs = 0;
                // [24B119-W48-LATCH-WAKE]
                // Stage 1: wake 750 us before the predicted latch.
                nanoseconds_to_absolutetime(750000ull, &leadAbs);
                nanoseconds_to_absolutetime(150000ull, &pollAbs);
                if (rem > leadAbs + pollAbs && rem < period) {
                    const uint64_t deadline = now + rem - leadAbs;
                    flipCoarseWake = true;
                    __atomic_store_n(&deferredKickPending, true, __ATOMIC_RELEASE);
                    deferredKickTimer->wakeAtTime(kIOTimeOptionsWithLeeway, deadline, 0);
                    return;
                }
            }
        }
        // Stage 2: poll the latch at 150 us intervals.
        flipCoarseWake = false;
        deferPresentationUS(150u);
    }

    void disarmProducerWatch()
    {
        if (fenceWakeRegistered)
            xuanyuan_a830_disarm_fence_watch();
    }

    void clearPendingProducer()
    {
        disarmProducerWatch();
        producerRequest = nullptr;
        xyAnimRequest = nullptr;
    }

    // All timer state changes run under the work-loop gate. Cancellation
    // invalidates a callout that has expired but is still waiting for the gate.
    void cancelDeferredKick()
    {
        if (__atomic_exchange_n(&deferredKickPending, false, __ATOMIC_ACQ_REL) && deferredKickTimer)
            deferredKickTimer->cancelTimeout();
    }

    // Returns false while a timer is armed, or after discarding a stale
    // submission. The previous completed frame remains on screen.
    bool waitForProducer(const OriginalLegacySwapRequest *request, bool consume = true)
    {
        if (!producerFenceEnabled)
            return true;

        uint32_t fence[3] = {};
        const int state = xuanyuan_a830_present_fences(fence);
        const bool preWatch = !consume && pendingFlip.swap;
        if (preWatch && state != 1)
            return false;
        if (producerRequest != request) {
            if (producerRequest)
                disarmProducerWatch();
            producerRequest = request;
            producerBegan = mach_absolute_time();
            producerGeneration = fence[2];
            producerTarget = 0;
            producerCaptured = false;
            if (!preWatch)
                xyAnimCur.fence_polls = 0;
        } else if (!preWatch) {
            ++xyAnimCur.fence_polls;
        }
        if (state == 1 && fence[2] == producerGeneration) {
            if (!producerCaptured) {
                producerTarget = fence[0];
                producerCaptured = true;
            }
            if (int32_t(fence[1] - producerTarget) >= 0) {
                disarmProducerWatch();
                if (!consume)
                    return true;
                if (cadencePhase) {
                    const uint64_t now = mach_absolute_time();
                    if (traceFlipTiming) {
                        preparingFlip.fenceBegan = producerBegan;
                        preparingFlip.fenceReady = now;
                    }
                    const uint64_t usec = flipTimeUs(now - producerBegan);
                    if (usec > cadence.maxFenceUs)
                        cadence.maxFenceUs = usec;
                    cadence.fencesOver8 += usec > 8000u;
                }
                xyAnimCur.t_fence_us = xyAnimNowUs();
                const uint64_t kickUs = xyAnimCur.t_kick_us;
                if (kickUs && xyAnimCur.t_fence_us > kickUs &&
                    xyAnimCur.t_fence_us - kickUs > 20000ull) {
                    __atomic_fetch_add(&xuanyuan_gpu_live_diag[12], 1u, __ATOMIC_RELAXED);
                    const uint64_t fncUs = xyAnimCur.t_fence_us - kickUs;
                    const uint32_t fncUs32 = static_cast<uint32_t>(fncUs > 0xFFFFFFFFull ? 0xFFFFFFFFull : fncUs);
                    const uint64_t prePrepUs = xyAnimPrePrepUs ? xyAnimPrePrepUs : xyAnimPreWaitUs;
                    const uint64_t prePrep = prePrepUs >= kickUs ? prePrepUs - kickUs : 0;
                    const uint64_t prepScan = xyAnimPreWaitUs >= prePrepUs ?
                        xyAnimPreWaitUs - prePrepUs : 0;
                    if (fncUs32 > __atomic_load_n(&xuanyuan_gpu_live_diag[13], __ATOMIC_RELAXED)) {
                        const uint32_t prePrep32 = static_cast<uint32_t>(
                            prePrep > 0xFFFFFFFFull ? 0xFFFFFFFFull : prePrep);
                        const uint32_t prepScan32 = static_cast<uint32_t>(
                            prepScan > 0xFFFFFFFFull ? 0xFFFFFFFFull : prepScan);
                        const uint32_t pending = static_cast<uint32_t>(fence[0] - fence[1]) & 0xFFu;
                        const uint32_t packed = (xyAnimCur.fence_polls & 0xFFFFu) |
                            ((static_cast<uint32_t>(state) & 0xFFu) << 16) | (pending << 24);
                        __atomic_store_n(&xuanyuan_gpu_live_diag[13], fncUs32, __ATOMIC_RELAXED);
                        __atomic_store_n(&xySlowFncPrePrepUs, prePrep32, __ATOMIC_RELAXED);
                        __atomic_store_n(&xuanyuan_gpu_live_diag[14], prepScan32, __ATOMIC_RELAXED);
                        __atomic_store_n(&xuanyuan_gpu_live_diag[15], packed, __ATOMIC_RELAXED);
                    }
                    static uint32_t slowFenceLogs = 0;
                    if (__atomic_load_n(&slowFenceLogs, __ATOMIC_RELAXED) < 32u &&
                        __atomic_fetch_add(&slowFenceLogs, 1u, __ATOMIC_RELAXED) < 32u) {
                        kprintf("XGPU SLOW_FNC fnc_us=%llu pre_prep=%llu prep_scan=%llu polls=%u st=%d tgt=%u done=%u iss=%u\n",
                            static_cast<unsigned long long>(fncUs),
                            static_cast<unsigned long long>(prePrep),
                            static_cast<unsigned long long>(prepScan),
                            xyAnimCur.fence_polls, state, producerTarget, fence[1], fence[0]);
                    }
                }
                producerRequest = nullptr;
                xyAnimRequest = nullptr;
                return true;
            }
        }
        if (preWatch) {
            // The flip owns the shared timer. Leave producer drops to the next drain.
            if (fenceWakeRegistered && producerCaptured)
                xuanyuan_a830_arm_fence_watch(producerTarget, producerGeneration);
            return false;
        }
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - producerBegan, &ns);
        if (state < 0 || fence[2] != producerGeneration || ns >= 250000000u) {
            kprintf("XGPU XFENCE drop state=%d seq=%u/%u gen=%u/%u ms=%llu\n",
                state, producerTarget, fence[1], producerGeneration, fence[2],
                static_cast<unsigned long long>(ns / 1000000u));
            clearPendingProducer();
            cancelDeferredKick();
            transferred = true;
            native_legacy_transfer_observed(kIOReturnNotReady, request, 0);
            finishTransfer(request);
            return false;
        }
        if (++producerWaits <= 6u || producerWaits % 1200u == 0u)
            kprintf("XGPU XFENCE wait n=%u target=%u issued=%u done=%u\n",
                producerWaits, producerTarget, fence[0], fence[1]);
        if (fenceWakeRegistered && producerCaptured && state == 1) {
            xuanyuan_a830_arm_fence_watch(producerTarget, producerGeneration);
            // [24B119-W48-FENCE-POLL]
            deferPresentationUS(4000u);
        } else {
            deferPresentationUS(250u);
        }
        return false;
    }

    bool pollPendingProducer()
    {
        if (!pollProducerDirectly || !producerRequest)
            return true;
        const OriginalLegacySwapRequest *current = pendingSwapRequest();
        if (current != producerRequest) {
            // The producer has moved on to a newer frame.  Discard the stale
            // tracking state and start polling the new request immediately
            // instead of letting drainValidatedSwaps enter waitForProducer
            // cold.  This avoids paying an extra full GPU-render-cycle penalty
            // on every frame boundary during home-screen and scroll animations.
            clearPendingProducer();
            if (!current || !isValidated(current))
                return true;
            // Track the new request now so an unfinished fence can arm its wake.
            if (cadencePhase)
                ++cadence.fencePolls;
            return waitForProducer(current, false);
        }
        if (!isValidated(producerRequest)) {
            clearPendingProducer();
            return true;
        }
        if (cadencePhase)
            ++cadence.fencePolls;
        // Keep the same target and generation for the copy path to consume.
        return waitForProducer(producerRequest, false);
    }

    uint32_t readFlip(unsigned offset) const
    {
        return flipMmio[offset / sizeof(uint32_t)];
    }

    void writeFlip(unsigned offset, uint32_t value)
    {
        flipMmio[offset / sizeof(uint32_t)] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }

    bool flipRouteMatches() const
    {
        constexpr uint32_t half = (FlipHeight << 16) | (FlipWidth / 2u);
        if (readFlip(0x1000u) != 0xc0000000u || readFlip(FlipCtl + 0xf4u) != 2u ||
            readFlip(FlipCtl + 0xfcu) != 0x30000u || readFlip(FlipFlush) != 0u ||
            readFlip(FlipIntf) != 0u || readFlip(FlipIntf + 4u) != 0x00800000u ||
            readFlip(FlipFrame) == UINT32_MAX)
            return false;

        for (unsigned i = 0; i < 2u; ++i) {
            const unsigned pipe = FlipPipes[i];
            const unsigned x = i * FlipWidth / 2u;
            if (readFlip(pipe) != half || readFlip(pipe + 8u) != x ||
                readFlip(pipe + 0xcu) != half || readFlip(pipe + 0x10u) != x ||
                readFlip(pipe + 0x14u) != FlipAddress[0] ||
                readFlip(pipe + 0x24u) != FlipStride ||
                readFlip(pipe + 0x30u) != 0x000237ffu)
                return false;
        }
        return true;
    }

    void startPageFlip()
    {
        if (flipTried || mach_absolute_time() < nextMapAttempt)
            return;
        flipTried = true;
        unsigned fenceMode = 0;
        unsigned enabled = 0;
        PE_parse_boot_argn("xfence", &fenceMode, sizeof(fenceMode));
        PE_parse_boot_argn("xflip", &enabled, sizeof(enabled));
        const bool flipEnabled = enabled >= 1u && enabled <= 7u;
        producerFenceEnabled = xuanyuan_a830_present_fences && deferredKickTimer &&
            (fenceMode == 1u || (flipEnabled && enabled >= 2u));
        if (!flipEnabled)
            return;
        cadenceEnabled = enabled >= 3u;
        flipPollMs = enabled >= 4u ? 1u : 3u;
        pollProducerDirectly = enabled >= 5u;
        traceFlipTiming = enabled >= 6u;
        traceValidation = enabled == 7u;
        flipStage = 1;
        // CPU copies with an IOWorkLoop timer can wait for the hardware latch.
        // Mapped physical pages belong to the board's firmware splash region.
        PE_Video mode = {};
        if (!deferredKickTimer || directOn || PE_current_console(&mode) ||
            mode.v_baseAddr != FlipAddress[0] || bootMapping->getPhysicalAddress() != FlipAddress[0] ||
            mode.v_rowBytes != FlipStride || mode.v_width != FlipWidth || mode.v_height != FlipHeight ||
            mode.v_depth != 32 || mode.v_rotate) {
            kprintf("XGPU XFLIP disabled mode\n");
            return;
        }
        flipStage = 2;

        auto *registers = IODeviceMemory::withRange(0x0ae00000u, 0x38000u);
        flipRegisters = registers ? registers->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(registers);
        flipMmio = flipRegisters ? reinterpret_cast<volatile uint32_t *>(flipRegisters->getVirtualAddress()) : nullptr;
        auto check = [](void *context) -> bool {
            auto *self = static_cast<NativeLegacyDisplay *>(context);
            self->flipStage = 3;
            const unsigned offsets[] = {0x1000u, FlipCtl + 0xf4u, FlipCtl + 0xfcu, FlipFlush,
                FlipIntf, FlipIntf + 4u, FlipPipes[0] + 0x14u, FlipPipes[1] + 0x14u,
                FlipPipes[0] + 0x24u, FlipPipes[1] + 0x24u, FlipPipes[0] + 0x30u,
                FlipPipes[1] + 0x30u, FlipFrame};
            for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i)
                self->flipRoute[i] = self->readFlip(offsets[i]);
            if (!self->flipRouteMatches()) {
                kprintf("XGPU XFLIP disabled route ver=%x ctl=%x/%x intf=%x/%x addr=%x/%x stride=%x/%x\n",
                    self->readFlip(0x1000u), self->readFlip(FlipCtl + 0xf4u), self->readFlip(FlipCtl + 0xfcu),
                    self->readFlip(FlipIntf), self->readFlip(FlipIntf + 4u),
                    self->readFlip(FlipPipes[0] + 0x14u), self->readFlip(FlipPipes[1] + 0x14u),
                    self->readFlip(FlipPipes[0] + 0x24u), self->readFlip(FlipPipes[1] + 0x24u));
                return false;
            }
            return true;
        };
        if (!flipMmio || !xuanyuan_dpu_with_clock(check, this)) {
            kprintf("XGPU XFLIP disabled mapping or clock\n");
            OSSafeReleaseNULL(flipRegisters);
            flipMmio = nullptr;
            return;
        }
        flipStage = 4;

        if (!flipSpare)
            premapFlipSpare();
        if (!flipSpare) {
            kprintf("XGPU XFLIP disabled buffer try=%u result=%u pa=%llx size=%llu\n", flipMapAttempts, flipMapResult,
                static_cast<unsigned long long>(flipMapAddress), static_cast<unsigned long long>(flipMapLength));
            OSSafeReleaseNULL(flipRegisters);
            flipMmio = nullptr;
            if (flipMapAttempts < 3u) {
                clock_interval_to_deadline(1000, kMillisecondScale, &nextMapAttempt);
                flipTried = false;
            }
            return;
        }
        flipActive = true;
        flipStage = 5;
        kprintf("XGPU XFLIP enabled stride=%u alt=%x\n", FlipStride, FlipAddress[1]);
    }

    unsigned flipFrameMs() const
    {
        uint32_t pHz = 120u;
        xuanyuan_panel_get_status(&pHz, nullptr, nullptr, nullptr);
        if (pHz < 10u)
            pHz = 10u;
        if (pHz > 120u)
            pHz = 120u;
        return (1000u + pHz - 1u) / pHz;
    }

    bool latchPageFlipClocked(unsigned slot)
    {
        const unsigned frameMs = flipFrameMs();
        const unsigned triggerAtMs = frameMs + 20u > 23u ? frameMs + 20u : 23u;
        const unsigned maxWaitMs = frameMs * 2u + 60u > 120u ? frameMs * 2u + 60u : 120u;
        const uint32_t first = readFlip(FlipFrame);
        if (first == UINT32_MAX)
            return false;
        const uint32_t address = FlipAddress[slot];
        for (unsigned pipe : FlipPipes)
            writeFlip(pipe + 0x14u, address);
        writeFlip(FlipFlush, FlipMask);
        for (unsigned waited = 0; waited < maxWaitMs; ++waited) {
            const uint32_t frame = readFlip(FlipFrame);
            const uint32_t pending = readFlip(FlipFlush);
            if (frame != first && frame != UINT32_MAX && pending == 0u &&
                readFlip(FlipPipes[0] + 0x14u) == address && readFlip(FlipPipes[1] + 0x14u) == address) {
                flipFront = slot;
                IOMemoryMap *front = slot == 0u ? bootMapping : flipSpare;
                __atomic_store_n(&xyVisibleGop, static_cast<uintptr_t>(front->getVirtualAddress()), __ATOMIC_RELEASE);
                if (++flipCount <= 8u || flipCount % 600u == 0u)
                    kprintf("XGPU XFLIP latched n=%u slot=%u frame=%u/%u wait-ms=%u\n",
                        flipCount, slot, first, frame, waited);
                return true;
            }
            // The inherited command-mode route may need a one-shot trigger.
            if (waited == triggerAtMs && pending == FlipMask &&
                !(readFlip(FlipAutoRefresh) & FlipAutoRefreshEnable))
                writeFlip(FlipCtl + 0x1cu, 1u);
            IOSleep(1);
        }
        kprintf("XGPU XFLIP timeout slot=%u flush=%x frame=%u/%u\n",
            slot, readFlip(FlipFlush), first, readFlip(FlipFrame));
        return false;
    }

    bool latchPageFlip(unsigned slot)
    {
        struct Flip {
            NativeLegacyDisplay *display;
            unsigned slot;
        } context = {this, slot};
        return xuanyuan_dpu_with_clock([](void *opaque) -> bool {
            auto &flip = *static_cast<Flip *>(opaque);
            return flip.display->latchPageFlipClocked(flip.slot);
        }, &context);
    }

    void finishPresentation(const OriginalLegacySwapRequest *request, uint64_t bytes, bool blank, bool shown, bool alreadyRetired = false)
    {
        if (shown)
            xyNoteDisplayBlank(blank);
        native_legacy_transfer_observed(shown ? kIOReturnSuccess : kIOReturnIOError, request, shown ? bytes : 0);
        bool canDrain = alreadyRetired;
        bool recoverStale = false;
        if (!alreadyRetired) {
            canDrain = retireSwap(request, false);
            if (!canDrain) {
                unsigned retire = 0, cpuPresent = 0;
                PE_parse_boot_argn("offline-legacy-retire", &retire, sizeof(retire));
                PE_parse_boot_argn("offline-legacy-cpu-present", &cpuPresent, sizeof(cpuPresent));
                recoverStale = retire == 1 || cpuPresent == 1;
                if (recoverStale)
                    removeValidated(request);
            }
        }
        // [24B119-W48-LATE-HOOK]
        const uint64_t prevDoneUs = drrLastSwapUs;
        const uint64_t doneUs = xyAnimNowUs();
        xyAnimCur.t_done_us = doneUs;
        if (!blank) {
            if (shown && (!drrEnabled || drrHz >= 120u) && prevDoneUs && doneUs > prevDoneUs) {
                const uint64_t dtUs = doneUs - prevDoneUs;
                const uint64_t fncUs = (xyAnimCur.t_fence_us > xyAnimCur.t_kick_us) ?
                    (xyAnimCur.t_fence_us - xyAnimCur.t_kick_us) : 0ull;
                // [24B119-W50-LATE-THRESH]
                // A producer can finish work before the fence is sampled. Include a
                // missed 120 Hz interval under load, still subject to normal DCVS caps.
                const uint32_t busy = __atomic_load_n(&xuanyuan_gpu_live_diag[1], __ATOMIC_RELAXED);
                const bool lateBusy = dtUs >= 14000ull && busy >= 300u && busy <= 1000u;
                if (adreno830_dcvs_late_frame && (fncUs >= 2000ull ||
                    (dtUs > 11500ull && dtUs < 100000ull && (fncUs >= 1500ull || lateBusy))))
                    adreno830_dcvs_late_frame(static_cast<uint32_t>(dtUs > 8333ull ? (dtUs - 8333ull) : fncUs));
            }
            drrNoteActivity(false);
        }
        if (blank) xyAnimCur.flags |= 1u;
        if (shown) xyAnimCur.flags |= 8u;
        xyAnimCur.vsync_n = vscDeliveries;
        xyAnimCur.rej_n = flipRejected;
        xyAnimCur.last_rej = lastFlipReject;
        xyAnimCur.drr_hz = __atomic_load_n(&xyDrrCurrentHz, __ATOMIC_RELAXED);
        xyAnimCur.gpu_mhz = __atomic_load_n(&xuanyuan_gpu_live_diag[0], __ATOMIC_RELAXED);
        xyAnimCur.gpu_busy = __atomic_load_n(&xuanyuan_gpu_live_diag[1], __ATOMIC_RELAXED);
        xyAnimCur.cpu_d0_mhz = __atomic_load_n(&xuanyuan_gpu_live_diag[2], __ATOMIC_RELAXED);
        xyAnimCur.cpu_d1_mhz = __atomic_load_n(&xuanyuan_gpu_live_diag[3], __ATOMIC_RELAXED);
        if (!xyAnimRing) xyAnimRing = static_cast<XyAnimFrame *>(IOMallocZeroData(sizeof(XyAnimFrame) * kXyAnimCap));
        if (xyAnimRing) {
            const uint32_t seq = __atomic_load_n(&xyAnimWriteSeq, __ATOMIC_RELAXED) + 1u;
            xyAnimCur.seq = seq;
            xyAnimRing[(seq - 1u) % kXyAnimCap] = xyAnimCur;
            __atomic_store_n(&xyAnimWriteSeq, seq, __ATOMIC_RELEASE);
        }
        if (recoverStale) {
            transferred = false;
            kickSwapQueue();
        } else if (canDrain) {
            transferred = false;
            if (kicking) {
                rekick = true;
            } else {
                drainValidatedSwaps();
            }
        }
    }

    void abandonPageFlip()
    {
        lastHwLatchMach = 0;
        flipCoarseWake = false;
        // Restore a confirmed front buffer before allowing another write.
        flipLost = !latchPageFlip(0);
        flipActive = false;
        flipStage = 6;
        kprintf("XGPU XFLIP fallback restored=%u\n", !flipLost);
    }

    void queuePageFlip(const OriginalLegacySwapRequest *request, uint64_t bytes, bool blank)
    {
        if (!flipActive) {
            finishPresentation(request, bytes, blank, true);
            return;
        }
        pendingFlip = {request, bytes, mach_absolute_time(), 0u, 1u - flipFront, blank, false, false, preparingFlip};
        const auto submit = [](void *opaque) -> bool {
            auto *self = static_cast<NativeLegacyDisplay *>(opaque);
            auto &flip = self->pendingFlip;
            flip.frame = self->readFlip(FlipFrame);
            if (flip.frame == UINT32_MAX || self->readFlip(FlipFlush))
                return false;
            for (unsigned pipe : FlipPipes)
                self->writeFlip(pipe + 0x14u, FlipAddress[flip.slot]);
            self->writeFlip(FlipFlush, FlipMask);
            // Waiting for the panel lock or an OLED wake is not time
            // spent waiting for the newly posted flush to latch.
            const uint64_t posted = mach_absolute_time();
            uint64_t queueNs = 0;
            absolutetime_to_nanoseconds(posted - flip.began, &queueNs);
            flip.began = posted;
            if (queueNs >= 1000000ull)
                xuanyuan_flip_submit_delay(uint32_t(queueNs / 1000ull), false);
            return true;
        };
        if (xuanyuan_dpu_with_clock(submit, this)) {
            xyAnimCur.slot = pendingFlip.slot;
            xyAnimCur.t_flip_us = xyAnimNowUs();
            xyAnimCur.flip_polls = 0;
            if (!blank && retireSwap(request, false)) {
                pendingFlip.retired = true;
                xyAnimCur.flags |= 16u;
            }
            armFlipPollTimer(true);
            return;
        }
        pendingFlip = {};
        abandonPageFlip();
        finishPresentation(request, bytes, blank, false);
    }

    void pollPageFlip()
    {
        const uint64_t frameMs = flipFrameMs();
        const uint64_t oneShotNs = (frameMs + 20u > 24u ? frameMs + 20u : 24u) * 1000000ull;
        const uint64_t timeoutNs = (frameMs * 2u + 60u > 120u ? frameMs * 2u + 60u : 120u) * 1000000ull;
        struct Check {
            NativeLegacyDisplay *display;
            uint64_t started;
            uint64_t oneShotNs;
            uint64_t elapsed = 0;
            uint32_t frame = 0;
            bool entered = false;
            bool contended = false;
        } check = {this, mach_absolute_time(), oneShotNs};
        const bool latched = xuanyuan_dpu_with_clock([](void *opaque) -> bool {
            auto &check = *static_cast<Check *>(opaque);
            auto *self = check.display;
            auto &flip = self->pendingFlip;
            const uint64_t now = mach_absolute_time();
            uint64_t waitNs = 0;
            absolutetime_to_nanoseconds(now - check.started, &waitNs);
            absolutetime_to_nanoseconds(now - flip.began, &check.elapsed);
            check.entered = true;
            check.contended = waitNs >= 20000000ull;
            check.frame = self->readFlip(FlipFrame);
            const uint32_t flush = self->readFlip(FlipFlush);
            const uint32_t address = FlipAddress[flip.slot];
            if (!flush && check.frame != flip.frame && check.frame != UINT32_MAX &&
                self->readFlip(FlipPipes[0] + 0x14u) == address && self->readFlip(FlipPipes[1] + 0x14u) == address)
                return true;
            if (!flip.triggered && !check.contended && check.elapsed >= check.oneShotNs &&
                flush == FlipMask && !(self->readFlip(FlipAutoRefresh) & FlipAutoRefreshEnable)) {
                xuanyuan_flip_submit_delay(uint32_t(check.elapsed / 1000ull), true);
                self->writeFlip(FlipCtl + 0x1cu, 1u);
                flip.triggered = true;
            }
            return false;
        }, &check);
        if (!check.entered) {
            // Clock acquisition can fail during a blank test before the callback runs.
            const uint64_t now = mach_absolute_time();
            uint64_t waitNs = 0;
            absolutetime_to_nanoseconds(now - check.started, &waitNs);
            absolutetime_to_nanoseconds(now - pendingFlip.began, &check.elapsed);
            check.contended = waitNs >= 20000000ull;
        }
        const uint64_t elapsed = check.elapsed;
        ++xyAnimCur.flip_polls;
        // Give AUTO_REFRESH another poll after a contended panel wake.
        if (!latched && (check.contended || elapsed < timeoutNs)) {
            armFlipPollTimer(false);
            return;
        }
        const FlipRequest flip = pendingFlip;
        pendingFlip = {};
        const bool coarseWake = flipCoarseWake;
        flipCoarseWake = false;
        if (latched) {
            const uint64_t latchMach = mach_absolute_time();
            if (!coarseWake || xyAnimCur.flip_polls >= 2u) {
                lastHwLatchMach = latchMach;
            } else {
                const uint64_t period = activeVsyncInterval();
                if (lastHwLatchMach && period && latchMach > lastHwLatchMach) {
                    const uint64_t steps = (latchMach - lastHwLatchMach + period / 2ull) / period;
                    lastHwLatchMach = steps ? (lastHwLatchMach + steps * period) : latchMach;
                    if (lastHwLatchMach > latchMach) lastHwLatchMach = latchMach;
                } else {
                    lastHwLatchMach = latchMach;
                }
            }
            flipFront = flip.slot;
            IOMemoryMap *front = flipFront == 0u ? bootMapping : flipSpare;
            __atomic_store_n(&xyVisibleGop, static_cast<uintptr_t>(front->getVirtualAddress()), __ATOMIC_RELEASE);
            if (cadencePhase) {
                const uint64_t now = latchMach;
                if (cadence.previous) {
                    const uint64_t usec = flipTimeUs(now - cadence.previous);
                    if (usec > cadence.maxGapUs) {
                        cadence.maxGapUs = usec;
                        if (traceFlipTiming)
                            cadence.longest = {cadence.previous, flip.began, now, flip.timing,
                                               cadence.previousActivity, flipCount + 1u, flip.blank};
                    }
                    cadence.gapsOver25 += usec > 25000u;
                    cadence.gapsOver34 += usec > 34000u;
                    cadence.gapsOver50 += usec > 50000u;
                }
                cadence.previous = now;
                if (traceValidation)
                    cadence.previousActivity = observeFlipActivity();
                ++cadence.frames;
                if (elapsed / 1000u > cadence.maxLatchUs)
                    cadence.maxLatchUs = elapsed / 1000u;
            }
            if (++flipCount <= 8u || flipCount % 600u == 0u)
                kprintf("XGPU XFLIP latched n=%u slot=%u frame=%u/%u us=%llu\n",
                    flipCount, flipFront, flip.frame, check.frame, static_cast<unsigned long long>(elapsed / 1000u));
        } else {
            kprintf("XGPU XFLIP timeout slot=%u frame=%u/%u\n", flip.slot, flip.frame, check.frame);
            abandonPageFlip();
        }
        finishPresentation(flip.swap, flip.bytes, flip.blank, latched, flip.retired);
    }

    void stopPageFlip()
    {
        if (flipMmio && (pendingFlip.swap || flipFront != 0u || flipLost) && !latchPageFlip(0u))
            kprintf("XGPU XFLIP stop restore unconfirmed\n");
        pendingFlip = {};
        __atomic_store_n(&xyVisibleGop, uintptr_t{0}, __ATOMIC_RELEASE);
        flipMmio = nullptr;
        flipActive = false;
        cadencePhase = 0;
        clearPendingProducer();
        OSSafeReleaseNULL(flipSpare);
        OSSafeReleaseNULL(flipRegisters);
    }

    static constexpr uint32_t kVig[2]={0x4000,0x6000},kCtlFlush=0x15018,kBootIova=0xb8000000U,kBootStride=0x2fa0;
    void startDirect() {
#if defined(NATIVE_LEGACY_CPU_GOP)
        return;
#else
        unsigned mode=0;PE_parse_boot_argn("dpu-scanout",&mode,sizeof(mode));
        if(mode<2 || !&native_ufs_dpu_map || !&native_ufs_dpu_state || !(native_ufs_dpu_state>>31) || !primary)return;
        IODeviceMemory *memory=IODeviceMemory::withRange(0xae01000,0x8f000);
        mdpMap=memory?memory->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        if(memory)memory->release();
        directPages=static_cast<uint64_t *>(IOMallocData(8192*sizeof(uint64_t)));
        IOWorkLoop *loop=getWorkLoop();
        latchTimer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::latchFired):nullptr;
        fenceTimer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::fenceFired):nullptr;
        if(!mdpMap || !directPages || !latchTimer || !fenceTimer || loop->addEventSource(fenceTimer)!=kIOReturnSuccess || loop->addEventSource(latchTimer)!=kIOReturnSuccess) {
            OSSafeReleaseNULL(mdpMap);OSSafeReleaseNULL(latchTimer);OSSafeReleaseNULL(fenceTimer);
            if(directPages){IOFreeData(directPages,8192*sizeof(uint64_t));directPages=nullptr;}
            return;
        }
        mdp=reinterpret_cast<volatile uint32_t *>(mdpMap->getVirtualAddress());
        if (!__atomic_load_n(&gSnapshotLock, __ATOMIC_ACQUIRE)) {
            IOLock *fresh = IOLockAlloc();
            IOLock *expected = nullptr;
            if (fresh && !__atomic_compare_exchange_n(&gSnapshotLock, &expected, fresh, false,
                                                     __ATOMIC_RELEASE, __ATOMIC_RELAXED))
                IOLockFree(fresh);
        }
        directOn = true;
        if (__atomic_load_n(&gSnapshotLock, __ATOMIC_ACQUIRE))
            __atomic_store_n(&gDirectDisplay, this, __ATOMIC_RELEASE);
#endif
    }
    // The diagnostic screenshot reads the boot memory, which the display no longer scans: draw the surface on screen into it (rows of the
    // visible width) so the picture shows what the panel shows.
    friend void native_legacy_direct_snapshot(void);
    void snapshotLocked() {
        if(!directOn || directBoot || shownSlot<0 || !bootMapping || !shownStride)return;
        IOMemoryDescriptor *source=directSlots[shownSlot].memory;
        PE_Video video={};uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        if(!source || PE_current_console(&video) || video.v_baseAddr!=bootMapping->getPhysicalAddress() || video.v_width!=width || video.v_height!=height)return;
        uint8_t *out=reinterpret_cast<uint8_t *>(bootMapping->getVirtualAddress());
        for(uint32_t y=0;y<height && uint64_t(y+1)*video.v_rowBytes<=bootMapping->getLength();++y)
            if(source->readBytes(uint64_t(y)*shownStride,out+uint64_t(y)*video.v_rowBytes,uint64_t(width)*4)!=uint64_t(width)*4)return;
    }
    void flip(uint32_t iova,uint32_t stride) {
        shownStride=stride;
        for(uint32_t vig:kVig){mdp[(vig+0x14)/4]=iova;mdp[(vig+0x24)/4]=stride&0xffff;}
        __asm__ volatile("dsb sy" ::: "memory");
        mdp[kCtlFlush/4]=0x3;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    // The slot that holds this surface, mapping it into a free one (never the one on screen or the one waiting to latch) the first time.
    int directSlot(OSObject *surface,IOMemoryDescriptor *memory) {
#if defined(NATIVE_LEGACY_CPU_GOP)
        return -1;
#else
        ++directClock;
        int pick=-1;
        for(unsigned k=0;k<kDirectSlots;++k)if(directSlots[k].surface==surface && directSlots[k].memory==memory){directSlots[k].used=directClock;return int(k);}
        for(unsigned k=0;k<kDirectSlots;++k) {
            if(int(k)==shownSlot || int(k)==pendingSlot)continue;
            if(pick<0 || !directSlots[k].surface || (directSlots[pick].surface && directSlots[k].used<directSlots[pick].used))pick=int(k);
        }
        if(pick<0)return -1;
        DirectSlot &slot=directSlots[pick];
        if(slot.surface) {
            slot.memory->complete();OSSafeReleaseNULL(slot.memory);OSSafeReleaseNULL(slot.surface);
            native_legacy_direct[6]=native_legacy_direct[6]+1;
        }
        if(memory->getLength()>8192ull*4096 || memory->prepare()!=kIOReturnSuccess){native_legacy_direct[2]=native_legacy_direct[2]+1;return -1;}
        unsigned count=0;bool ok=true;
        for(IOByteCount offset=0;offset<memory->getLength() && ok;) {
            IOByteCount length=0;
            const addr64_t pa=memory->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
            if(!pa || (pa&0xfff) || !length){ok=false;break;}
            for(IOByteCount at=0;at<length && offset+at<memory->getLength();at+=4096)directPages[count++]=pa+at;
            offset+=length;
        }
        const uint32_t iova=ok?native_ufs_dpu_map(unsigned(pick),directPages,count):0;
        if(!iova){memory->complete();native_legacy_direct[2]=native_legacy_direct[2]+1;return -1;}
        surface->retain();memory->retain();
        slot={surface,memory,iova,directClock,directPages[0]};
        native_legacy_direct[1]=native_legacy_direct[1]+1;
        return pick;
#endif
    }
    // A provider's failed query is not completion. Poll without blocking the display work loop;
    // a slow GPU leaves the previous frame on screen until completion or family cancellation.
    bool traceGpuComplete=false;
    bool gpuWrote(const OriginalLegacySwapRequest *request) {
#if defined(NATIVE_LEGACY_CPU_GOP)
        return false;
#else
        traceGpuComplete=false;
        if(fenceFor!=request) {
            fenceFor=request;fenceTarget=0;fenceSince=0;fenceCaptured=false;fenceSlow=false;
        }
        uint32_t submitted=0,retired=0,detail[3]={0,0,4};
        // Preserve the CPU-only backend when no GPU fence interface is linked.
        if(!&native_adreno_fences_detail && !&native_adreno_fences) {
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),0,0,0,0,0,0,0,4);return true;
        }
        const bool known=&native_adreno_fences_detail?native_adreno_fences_detail(&submitted,&retired,detail):
            (&native_adreno_fences && native_adreno_fences(&submitted,&retired));
        if(known && !fenceCaptured) {
            fenceTarget=submitted;fenceCaptured=true;
        }
        if(known && int32_t(retired-fenceTarget)>=0) {
            traceGpuComplete=true;
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),1,fenceTarget,submitted,retired,0,detail[0],detail[1],detail[2]);
            if(fenceSince)note(3,-1,request);
            if(fenceSince) {
                uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-fenceSince,&ns);
                const uint32_t us=uint32_t(ns/1000);
                native_legacy_direct[10]=native_legacy_direct[10]+us;
                if(us>native_legacy_direct[11])native_legacy_direct[11]=us;
                if(us>=8000)native_legacy_direct[13]=native_legacy_direct[13]+1;
            }
            fenceFor=nullptr;return true;
        }
        if (!fenceSince) {
            fenceSince = mach_absolute_time();
            __atomic_store_n(&native_legacy_last_display_wait, fenceSince, __ATOMIC_RELAXED);
            native_legacy_direct[9]=native_legacy_direct[9]+1;stat(6);note(2,-1,request);
        }
        uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-fenceSince,&ns);
        if(ns>=250000000ull && !fenceSlow) {
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),2,fenceTarget,submitted,retired,ns,detail[0],detail[1],detail[2]);
            native_legacy_direct[12]=native_legacy_direct[12]+1;
            fenceSlow=true;
        }
        gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),known?3:4,fenceTarget,submitted,retired,ns,detail[0],detail[1],detail[2]);
        fenceTimer->setTimeoutUS(200);
        return false;
#endif
    }
    static void fenceFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->fenceTick();}
    void fenceTick() {transferred=false;kickSwapQueue();}
    static void latchFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->latchTick();}
    void latchTick() {
        if(!latchRequest)return;
        uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-latchStart,&ns);
        gpuTraceEvent(GpuTraceDisplayLatch,0,traceId(latchRequest),mdp[kCtlFlush/4],ns,shownSlot,pendingSlot);
        if((mdp[kCtlFlush/4]&0x3) && ns<50000000ull){latchTimer->setTimeoutUS(500);return;}
        if(ns>=50000000ull)native_legacy_direct[3]=native_legacy_direct[3]+1;
        const uint32_t us=uint32_t(ns/1000);
        if(us>native_legacy_direct[4])native_legacy_direct[4]=us;
        native_legacy_direct[5]=native_legacy_direct[5]+us;
        shownSlot=pendingSlot;pendingSlot=-1;
        stat(10);note(5,shownSlot,latchRequest);
        const OriginalLegacySwapRequest *request=latchRequest;latchRequest=nullptr;
        finishTransfer(request,true);
    }
    // Back to the boot loader's memory (the blank frame and the copy are drawn there).
    void directToBoot() {
        if(!directOn || directBoot)return;
        flip(kBootIova,kBootStride);directBoot=true;shownSlot=-1;
        native_legacy_direct[8]=native_legacy_direct[8]+1;
    }
    bool vsyncWanted() const {
        const void *head=nullptr;memcpy(&head,reinterpret_cast<const unsigned char *>(this)+kLegacyVsyncClients,sizeof(head));return head;
    }
    // bh-477: the iPadOS client (backboardd) registers its display-link notifications on type 0,
    // not on the family's type-5 VSync queue, so the tick must deliver to whichever type it uses.
    bool vsyncWantedType(unsigned type) const {
        const void *head=nullptr;
        memcpy(&head,reinterpret_cast<const unsigned char *>(this)+6760u+16u*type,sizeof(head));
        return head;
    }
    unsigned vscDeliveries=0;
    void deliverVsyncTo(unsigned type,uint64_t now) {
        unsigned char *self=reinterpret_cast<unsigned char *>(this);
        uint64_t head=0,saved=0;
        memcpy(&head,self+6760u+16u*type,8);
        if(!head)return;
        memcpy(&saved,self+6840,8);
        memcpy(self+6840,&head,8);
        native_legacy_vsync_notify(this,now,mach_continuous_time(),activeVsyncInterval());
        memcpy(self+6840,&saved,8);
    }
public:
    // bh-476: notification-injection probe with selectable payload and bisect cascade. The family's
    // sender only walks the type-5 (VSync) queue at display+6840, so the probe redirects that head
    // to the notification type's list for the duration of the call. Boot args:
    //   xy-notify=<mask>       bit0 type 0, bit1 type 9; 4 = type cascade 0 -> 9 -> both;
    //                          8 = payload sweep on xy-notify-target (kind 0..3)
    //   xy-notify-hz=<rate>    injection rate, default 2 Hz
    //   xy-notify-phase=<n>    sends per phase, default 20
    //   xy-notify-payload=<k>  payload kind 0..3 (see injectNotifyTo)
    //   xy-notify-sends=<n>    stop after n sends (0 unlimited)
    //   xy-notify-target=<t>   target type for sweep mode (0 or 9)
    unsigned ninjMode=0,ninjStarted=0,ninjRequested=0,ninjSent=0,ninjLastValidated=0;
    unsigned ninjRateHz=2,ninjPhaseSends=20,ninjPhase=0,ninjPhaseSent=0;
    unsigned ninjPayloadKind=0,ninjSends=0,ninjTargetType=0;
    uint64_t ninjInterval=0;
    unsigned ninjMask() const {
        if(ninjMode==4u) {
            if(ninjPhase==0u)return 1u;
            if(ninjPhase==1u)return 2u;
            if(ninjPhase==2u)return 3u;
            return 0u;
        }
        if(ninjMode==8u) return ninjPhase<=3u ? (1u<<ninjTargetType) : 0u;
        return ninjMode&3u;
    }
    unsigned ninjKind() const {
        if(ninjMode==8u) return ninjPhase<=3u?ninjPhase:0u;
        return ninjPayloadKind&3u;
    }
    void injectNotifyTo(unsigned type,uint64_t now) {
        unsigned char *self=reinterpret_cast<unsigned char *>(this);
        uint64_t head=0,saved=0,a1=0,a2=0,a3=0;
        memcpy(&head,self+6760u+16u*type,8);
        if(!head)return;
        const unsigned kind=ninjKind();
        switch(kind) {
        case 1: a1=(uint64_t)native_legacy_swapstat[0];a2=0;a3=0;break;
        case 2: a1=now;a2=(uint64_t)native_legacy_swapstat[0];a3=vsyncInterval;break;
        case 3: a1=0;a2=0;a3=0;break;
        default:a1=now;a2=mach_continuous_time();a3=vsyncInterval;break;
        }
        memcpy(&saved,self+6840,8);
        memcpy(self+6840,&head,8);
        native_legacy_vsync_notify(this,a1,a2,a3);
        memcpy(self+6840,&saved,8);
    }
    void startNotifyInjection() {
        if(ninjStarted||!ninjMode||!vsyncTimer)return;
        ninjStarted=1;ninjLastValidated=native_legacy_swapstat[0];
        if(!ninjInterval) {
            unsigned hz=ninjRateHz?ninjRateHz:2u;
            nanoseconds_to_absolutetime(1000000000ull/hz,&ninjInterval);
        }
        kprintf("XGPU NINJ start mode=%u hz=%u phase=%u payload=%u target=%u val=%u kicks=%u\n",
            ninjMode,ninjRateHz,ninjPhaseSends,ninjPayloadKind,ninjTargetType,
            native_legacy_swapstat[0],native_legacy_swapstat[1]);
        const unsigned mask=ninjMask();
        if(mask)kprintf("XGPU NINJ PHASE p=%u mask=%u kind=%u\n",ninjPhase,mask,ninjKind());
        vsyncArmed=true;vsyncNext=mach_absolute_time()+ninjInterval;
        vsyncTimer->wakeAtTime(kIOTimeOptionsWithLeeway, vsyncNext, 0);
    }
    void requestNotifyInjection() {
        if(ninjStarted||ninjRequested||!ninjMode)return;
        ninjRequested=1;
        IOWorkLoop *loop=getWorkLoop();
        if(!loop){startNotifyInjection();return;}
        loop->runAction([](OSObject *owner,void *,void *,void *,void *)->IOReturn {
            static_cast<NativeLegacyDisplay *>(owner)->startNotifyInjection();return kIOReturnSuccess;
        },this);
    }
    void injectNotifyTick() {
        const uint64_t now=mach_absolute_time();
        const unsigned mask=ninjMask();
        const unsigned kind=ninjKind();
        if(mask&1u)injectNotifyTo(0,now);
        if(mask&2u)injectNotifyTo(9,now);
        if(mask) {
            ++ninjSent;++ninjPhaseSent;
            const uint32_t val=native_legacy_swapstat[0];
            if(val!=ninjLastValidated) {
                ninjLastValidated=val;
                kprintf("XGPU NINJ RECOVER n=%u val=%u kicks=%u timeouts=%llu\n",
                    ninjSent,val,native_legacy_swapstat[1],
                    (unsigned long long)native_legacy_swap_timeouts);
            } else if(ninjSent<=12u||(ninjSent%20u)==0u) {
                kprintf("XGPU NINJ n=%u mask=%u kind=%u p=%u/%u val=%u kicks=%u trans=%u\n",
                    ninjSent,mask,kind,ninjPhase,ninjPhaseSent,val,
                    native_legacy_swapstat[1],transferred?1u:0u);
            }
            if(ninjSends&&ninjSent>=ninjSends) {
                kprintf("XGPU NINJ stop n=%u val=%u kicks=%u reason=sends\n",ninjSent,
                    native_legacy_swapstat[0],native_legacy_swapstat[1]);
                return;
            }
            if((ninjMode==4u||ninjMode==8u)&&ninjPhaseSent>=ninjPhaseSends) {
                ++ninjPhase;ninjPhaseSent=0;
                const unsigned next=ninjMask();
                if(!next) {
                    kprintf("XGPU NINJ stop n=%u val=%u kicks=%u reason=phases\n",ninjSent,
                        native_legacy_swapstat[0],native_legacy_swapstat[1]);
                    return;
                }
                kprintf("XGPU NINJ PHASE p=%u mask=%u kind=%u sent=%u\n",
                    ninjPhase,next,ninjKind(),ninjSent);
            }
        }
        vsyncNext+=ninjInterval;
        if(vsyncNext<=now){vsyncNext=now+ninjInterval;}
        vsyncArmed=true;
        vsyncTimer->wakeAtTime(kIOTimeOptionsWithLeeway, vsyncNext, 0);
    }
    // Selector 72's registration of a vsync client ends in kickSwapQueue (slot 290), which arms the tick; the tick stops by itself once
    // the last client is removed.
    void armVsync() {
        if(!vsyncTimer || vsyncArmed)return;
        vsyncArmed=true;vsyncNext=mach_absolute_time()+vsyncInterval;
        vsyncTimer->wakeAtTime(kIOTimeOptionsWithLeeway, vsyncNext, 0);
        native_legacy_vsync_observed(0,vsyncHz);
    }
    static void vsyncFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->vsyncTick();}
    void vsyncTick() {
        if (!vsyncTimer || ninjStarted) {
            vsyncArmed = false;
            if (vsyncTimer)
                injectNotifyTick();
            return;
        }
        // A client notification can kick the queue again while this tick owns the timer.
        const uint32_t tNow = pagani_input_touch_events;
        if (tNow != drrSeenTouches) {
            drrSeenTouches = tNow;
            drrNoteActivity(true);
        }
        const uint64_t nowMs = drrNowMs();
        if (drrEnabled) {
            const bool drrReady = native_legacy_swapstat[0] >= 200u && nowMs >= 95000ull;
            const uint64_t touchIdleMs = (nowMs >= drrLastActivityMs) ? (nowMs - drrLastActivityMs) : 0ull;
            const uint64_t swapIdleMs = (nowMs >= drrLastSwapMs) ? (nowMs - drrLastSwapMs) : 0ull;
            if (native_adreno_app_submits) {
                const uint32_t submits = native_adreno_app_submits();
                if (submits != drrSeenAppSubmits) {
                    drrSeenAppSubmits = submits;
                    drrLastAppSubmitMs = nowMs;
                }
            }
            const bool appRendering = drrLastAppSubmitMs && nowMs >= drrLastAppSubmitMs &&
                nowMs - drrLastAppSubmitMs < 1000ull;
            unsigned wantHz = vsyncHz;
            if (drrReady) {
                const uint32_t idleCfg = __atomic_load_n(&xy_sched_drr_idle_ms, __ATOMIC_RELAXED);
                const bool configured = __atomic_load_n(&xy_sched_profile, __ATOMIC_ACQUIRE) &&
                    idleCfg >= 110u && idleCfg <= 2000u;
                const uint64_t step60 = configured ? idleCfg : 1600ull;
                const uint64_t step10 = configured ? idleCfg + 600ull : 2200ull;
                const uint64_t step1 = configured ? idleCfg + 1900ull : 3500ull;
                if (touchIdleMs >= step1)
                    wantHz = appRendering ? 60u : ((swapIdleMs >= 1200ull) ? 1u : 10u);
                else if (touchIdleMs >= step10)
                    wantHz = appRendering ? 60u : 10u;
                else if (touchIdleMs >= step60)
                    wantHz = 60u;
            }
            if (wantHz != drrHz)
                drrApplyHz(wantHz, false);
            if (nowMs >= drrLastLogMs + 30000ull) {
                uint32_t fcNow = 0u;
                xuanyuan_panel_get_status(&drrPanelHz, &drrPanelOk, &drrPanelFail, &fcNow);
                const uint32_t dfc = (drrLastHwFrame && fcNow >= drrLastHwFrame) ? (fcNow - drrLastHwFrame) : 0u;
                const uint64_t dtMs = nowMs - drrLastLogMs;
                const unsigned hwHz = dtMs ? static_cast<unsigned>((uint64_t(dfc) * 1000ull + dtMs / 2ull) / dtMs) : 0u;
                drrLastHwFrame = fcNow;
                drrLastLogMs = nowMs;
                kprintf("XGPU DRR STAT hz=%u panel=%u hw_hz=%u min=%u max=%u sw=%u ok=%u fail=%u wakes=%u skip=%u idle_ms=%llu\n",
                    drrHz, drrPanelHz, hwHz, drrMinHz, drrMaxHz, drrSwitches, drrPanelOk, drrPanelFail, drrWakes, drrStaticSkips,
                    static_cast<unsigned long long>(touchIdleMs));
            }
        }
        const uint64_t stepInterval = activeVsyncInterval();
        const unsigned curHz = drrEnabled ? drrHz : vsyncHz;
        const bool want5=vsyncWantedType(5),want0=vsyncWantedType(0);
        xyVscWantMask=(want5?2u:0u)|(want0?1u:0u);
        const bool hasClients = want5 || want0;
        if (hasClients) {
            const uint64_t now = mach_absolute_time();
            if(want5)native_legacy_vsync_notify(this,now,mach_continuous_time(),stepInterval);
            if(want0)deliverVsyncTo(0,now);
            ++vscDeliveries;
            xyVscDeliveries=vscDeliveries;
            if(vscDeliveries<=5u||(vscDeliveries%600u)==0u)
                kprintf("XGPU VSD n=%u t5=%u t0=%u hz=%u val=%u kicks=%u copy=%u retire=%u\n",
                    vscDeliveries,want5?1u:0u,want0?1u:0u,curHz,native_legacy_swapstat[0],
                    native_legacy_swapstat[1],native_legacy_swapstat[7],native_legacy_swapstat[11]);
            native_legacy_vsync_observed(1,curHz);
        } else {
            native_legacy_vsync_observed(2,curHz);
        }

        const uint64_t now = mach_absolute_time();
        uint64_t next = vsyncNext + stepInterval;
        if (next <= now) {
            next = now + stepInterval;
            if (hasClients)
                native_legacy_vsync_observed(3,curHz);
        }

        if ((!drrEnabled || drrHz == vsyncHz) && lastHwLatchMach) {
            uint64_t ageNs = 0;
            absolutetime_to_nanoseconds(now - lastHwLatchMach, &ageNs);
            if (ageNs <= 50000000ull) {
                // Wrap to the nearest latch edge. One quarter of the signed
                // phase error moves the deadline by at most one eighth of a period.
                const int64_t interval = static_cast<int64_t>(stepInterval);
                int64_t error = static_cast<int64_t>((next - lastHwLatchMach) % stepInterval);
                if (error > interval / 2)
                    error -= interval;
                const int64_t correction = error / 4;
                if (correction < 0)
                    next += static_cast<uint64_t>(-correction);
                else
                    next -= static_cast<uint64_t>(correction);
            }
        }

        // Preserve a quarter-period margin without advancing by a whole extra tick.
        const uint64_t earliest = now + stepInterval / 4u + 1u;
        vsyncNext = next < earliest ? earliest : next;
        vsyncTimer->wakeAtTime(kIOTimeOptionsWithLeeway, vsyncNext, 0);
    }
    void startVsync() {
        unsigned hz=native_legacy_refresh_hz();
        if(!hz || hz>240 || !primary || !bootMapping || vsyncTimer)return;
        IOWorkLoop *loop=getWorkLoop();
        if(!loop)return;
        IOTimerEventSource *timer=IOTimerEventSource::timerEventSource(
            kIOTimerEventSourceOptionsPriorityHigh, this, &NativeLegacyDisplay::vsyncFired);
        if(!timer)return;
        if(loop->addEventSource(timer)!=kIOReturnSuccess){timer->release();return;}
        nanoseconds_to_absolutetime(1000000000ull/hz,&vsyncInterval);
        vsyncHz=hz;vsyncTimer=timer;native_legacy_vsync_observed(4,hz);
        unsigned drrArg = 0;
        PE_parse_boot_argn("xy-drr", &drrArg, sizeof(drrArg));
        if (drrArg == 1u && hz >= 60u) {
            drrEnabled = true;
            drrHz = drrPanelHz = drrMinHz = drrMaxHz = hz;
            drrInterval = vsyncInterval;
            drrLastLogMs = drrNowMs();
            drrSeenTouches = pagani_input_touch_events;
            xuanyuan_panel_request_refresh_hz(hz);
            xuanyuan_panel_get_status(nullptr, nullptr, nullptr, &drrLastHwFrame);
            __atomic_store_n(&xyDrrCurrentHz, hz, __ATOMIC_RELEASE);
        }
        kprintf("XGPU DRR INIT max_hz=%u enabled=%u\n", hz, unsigned(drrEnabled));
        unsigned ninj=0;PE_parse_boot_argn("xy-notify",&ninj,sizeof(ninj));ninjMode=ninj&0xfu;
        unsigned ninjHz=0,ninjPh=0,ninjPl=0,ninjN=0,ninjT=0;
        if(PE_parse_boot_argn("xy-notify-hz",&ninjHz,sizeof(ninjHz))&&ninjHz)ninjRateHz=ninjHz;
        if(PE_parse_boot_argn("xy-notify-phase",&ninjPh,sizeof(ninjPh))&&ninjPh)ninjPhaseSends=ninjPh;
        if(PE_parse_boot_argn("xy-notify-payload",&ninjPl,sizeof(ninjPl)))ninjPayloadKind=ninjPl&3u;
        if(PE_parse_boot_argn("xy-notify-sends",&ninjN,sizeof(ninjN)))ninjSends=ninjN;
        if(PE_parse_boot_argn("xy-notify-target",&ninjT,sizeof(ninjT)))ninjTargetType=ninjT&1u;
        // A client may already have registered: arm under the gate, like the registration does.
        loop->runAction([](OSObject *owner,void *,void *,void *,void *)->IOReturn {
            static_cast<NativeLegacyDisplay *>(owner)->armVsync();return kIOReturnSuccess;
        },this);
    }
    void stopVsync() {
        if(!vsyncTimer)return;
        vsyncTimer->cancelTimeout();
        if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(vsyncTimer);
        OSSafeReleaseNULL(vsyncTimer);vsyncArmed=false;
    }
public:
    IOReturn samplePresentedFrame(uint32_t *output, unsigned scale)
    {
        struct Capture {
            NativeLegacyDisplay *display;
            uint32_t *pixels;
            unsigned scale;
        } capture = {this, output, scale};
        IOWorkLoop *loop = getWorkLoop();
        if (!loop)
            return kIOReturnNotReady;
        auto sample = [](OSObject *, void *context, void *, void *, void *) -> IOReturn {
            auto &args = *static_cast<Capture *>(context);
            auto *display = args.display;
            IOMemoryMap *front = display->flipFront == 0u ? display->bootMapping : display->flipSpare;
            if (!front || display->flipLost || front->getLength() < FlipBytes)
                return kIOReturnNotReady;
            const auto *pixels = reinterpret_cast<const volatile uint32_t *>(front->getVirtualAddress());
            const unsigned step = args.scale;
            uint32_t *out = args.pixels;
            for (unsigned y = 0; y < FlipHeight; y += step)
                for (unsigned x = 0; x < FlipWidth; x += step)
                    *out++ = pixels[y * FlipWidth + x];
            return kIOReturnSuccess;
        };
        return loop->runAction(sample, this, &capture);
    }

    void printPresentationState()
    {
        auto report = [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *d = static_cast<NativeLegacyDisplay *>(owner);
            const auto &r = d->flipRoute;
            kprintf("XGPU XFLIP state=%u active=%u lost=%u front=%u frames=%u fence=%u waits=%u timer=%u\n",
                d->flipStage, d->flipActive, d->flipLost, d->flipFront, d->flipCount,
                d->producerFenceEnabled, d->producerWaits, d->deferredKickTimer != nullptr);
            kprintf("XGPU XFLIP route ver=%x ctl=%x/%x flush=%x intf=%x/%x addr=%x/%x stride=%x/%x fmt=%x/%x frame=%u\n",
                r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12]);
            kprintf("XGPU XFLIP buffer tries=%u result=%u pa=%llx length=%llu\n",
                d->flipMapAttempts, d->flipMapResult, static_cast<unsigned long long>(d->flipMapAddress),
                static_cast<unsigned long long>(d->flipMapLength));
            return kIOReturnSuccess;
        };
        if (IOWorkLoop *loop = getWorkLoop())
            loop->runAction(report, this);
    }

    bool setCadencePhase(unsigned phase)
    {
        auto change = [](OSObject *owner, void *argument, void *, void *, void *) -> IOReturn {
            auto *display = static_cast<NativeLegacyDisplay *>(owner);
            if (!display->cadenceEnabled || !display->flipActive)
                return kIOReturnNotReady;
            const auto next = *static_cast<unsigned *>(argument);
            const uint64_t now = mach_absolute_time();
            const auto &stats = display->cadence;
            if (display->cadencePhase) {
                uint64_t elapsed = 0;
                absolutetime_to_nanoseconds(now - stats.began, &elapsed);
                static const char *const phaseNames[] = {nullptr, "home", "stress", "scroll"};
                const char *phaseName = phaseNames[display->cadencePhase];
                kprintf("XGPU XCADENCE phase=%s poll-ms=%u window-us=%llu flips=%u gt25=%u gt34=%u gt50=%u max-gap-us=%llu latch-max-us=%llu fence-max-us=%llu fence-gt8=%u poll-only=%u\n",
                        phaseName, display->flipPollMs,
                        static_cast<unsigned long long>(elapsed / 1000u), stats.frames,
                        stats.gapsOver25, stats.gapsOver34, stats.gapsOver50,
                        static_cast<unsigned long long>(stats.maxGapUs), static_cast<unsigned long long>(stats.maxLatchUs),
                        static_cast<unsigned long long>(stats.maxFenceUs), stats.fencesOver8, stats.fencePolls);
                const auto &gap = stats.longest;
                if (display->traceFlipTiming && gap.frame) {
                    kprintf("XGPU XGAP phase=%s flip=%u blank=%u prev=%llu valid=%llu fence=%llu ready=%llu submit=%llu done=%llu\n",
                            phaseName, gap.frame, static_cast<unsigned>(gap.blank),
                            static_cast<unsigned long long>(flipTimeUs(gap.previous)),
                            static_cast<unsigned long long>(gap.timing.validatedUs),
                            static_cast<unsigned long long>(flipTimeUs(gap.timing.fenceBegan)),
                            static_cast<unsigned long long>(flipTimeUs(gap.timing.fenceReady)),
                            static_cast<unsigned long long>(flipTimeUs(gap.submitted)),
                            static_cast<unsigned long long>(flipTimeUs(gap.latched)));
                    if (display->traceValidation) {
                        const auto &first = gap.previousActivity;
                        const auto &last = gap.timing.activity;
                        const bool waiting = gap.timing.validatedUs > flipTimeUs(gap.previous);
                        const unsigned rejected = waiting ? last.rejected - first.rejected : 0u;
                        kprintf("XGPU XGAP activity phase=%s flip=%u vsync=%u accepted=%u rejected=%u reason=%u\n",
                                phaseName, gap.frame, waiting ? last.vsyncs - first.vsyncs : 0u,
                                waiting ? last.accepted - first.accepted : 0u,
                                rejected, rejected ? last.reason : 0u);
                    }
                }
            }
            display->cadence = {};
            display->cadence.began = now;
            display->cadencePhase = next;
            return kIOReturnSuccess;
        };
        IOWorkLoop *loop = getWorkLoop();
        return loop && phase <= 3u && loop->runAction(change, this, &phase) == kIOReturnSuccess;
    }

    // Called by the GPU client's completion (any thread): the swap is finished on the framebuffer's work loop.
    void gpuComplete(int status) {
        struct Args {NativeLegacyDisplay *display;int status;} args={this,status};
        IOWorkLoop *loop=getWorkLoop();
        auto action=[](OSObject *,void *a0,void *,void *,void *)->IOReturn {
            Args *a=static_cast<Args *>(a0);a->display->finishGpuSwap(a->status);return kIOReturnSuccess;
        };
        if(loop)loop->runAction(action,this,&args);else finishGpuSwap(status);
    }
    void quiesceFramePresentation()
    {
        if (fenceWakeRegistered) {
            xuanyuan_a830_register_fence_wake(nullptr, nullptr);
            fenceWakeRegistered = false;
        }
        xyDetachKickWorker(this);
        stopVsync();
        lastHwLatchMach = 0;
        flipCoarseWake = false;
        transferred=false;for(auto &entry: validated)entry=nullptr;gpuRequest=nullptr;gpuRetired=false;
        directToBoot();latchRequest=nullptr;pendingSlot=-1;
        if (deferredKickTimer) {
            __atomic_store_n(&deferredKickPending, false, __ATOMIC_RELEASE);
            deferredKickTimer->cancelTimeout();
            if (IOWorkLoop *loop = getWorkLoop())
                loop->removeEventSource(deferredKickTimer);
            OSSafeReleaseNULL(deferredKickTimer);
        }
        stopPageFlip();
        if(fenceTimer){fenceTimer->cancelTimeout();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(fenceTimer);OSSafeReleaseNULL(fenceTimer);}
        if(latchTimer){latchTimer->cancelTimeout();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(latchTimer);OSSafeReleaseNULL(latchTimer);}
        directOn=false;
        primary=false;
    }

    void stopFramePresentation()
    {
        // Wait for any snapshot before quiescing presentation on the work loop.
        if (IOLock *lock = __atomic_load_n(&gSnapshotLock, __ATOMIC_ACQUIRE)) {
            IOLockLock(lock);
            NativeLegacyDisplay *expected = this;
            __atomic_compare_exchange_n(&gDirectDisplay, &expected, nullptr, false,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED);
            IOLockUnlock(lock);
        }
        // A copy holds the gate through its worker join. Take the gate before
        // releasing any display state or mappings used during presentation.
        if (IOWorkLoop *loop = getWorkLoop()) {
            loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                static_cast<NativeLegacyDisplay *>(owner)->quiesceFramePresentation();
                return kIOReturnSuccess;
            }, this);
        } else {
            quiesceFramePresentation();
        }
    }

    void free() override {
        stopFramePresentation();
        if(logicalPM){PMstop();logicalPM=false;}
        OSSafeReleaseNULL(bootMapping);IOMobileFramebufferLegacy::free();
    }
    void stop(IOService *provider) override {
        __atomic_store_n(&xy_sched_wake_cb, nullptr, __ATOMIC_RELEASE);
        stopFramePresentation();
        if(logicalPM){PMstop();logicalPM=false;}
        IOMobileFramebufferLegacy::stop(provider);OSSafeReleaseNULL(bootMapping);
    }
    // The panel is already lit by the firmware's GOP framebuffer, which is the one thing the original code's power-state word (the "powered" word
    // of the state pair) is meant to say; the platform subclass that normally writes it is not part of this
    // port, so without it the user client's wait (selector 6) answers kIOReturnBusy forever and the compositor never presents. This is the
    // original state setter (the virtual the original code calls with this same request shape) with only the powered word named.
    void announcePoweredByFirmware() {
        OriginalLegacyStateRequest request={1,0,0,1,1,{}};
        applyStateRequest(&request,false);
    }
    bool start(IOService *provider) override {
        xyTrace("start");
        xyDisplayObject=(uintptr_t)this;
        if(!startDisplay(provider))return false;
        __atomic_store_n(&xy_sched_wake_cb, &xySchedWakeHandler, __ATOMIC_RELEASE);
        publishOneLayer();
        startVsync();
        startDeferredFrameCopy();
        startDirect();
        return true;
    }
    // CoreAnimation reads how many layers the display scans out from IOMFBNumLayers (MaxNumLayers). Without the property it may hand a
    // full-screen layer (an app's Metal layer) to the display as a detached layer of its own, copied through the IOSurfaceAccelerator
    // scaler, which does not exist here (backboardd aborts: "Failed to create IOSurfaceAccelerator"). This display scans out one layer.
    void publishOneLayer() {
        OSDictionary *layers=OSDictionary::withCapacity(1);
        OSNumber *count=OSNumber::withNumber(1ULL,32);
        if(layers && count && layers->setObject("MaxNumLayers",count))setProperty("IOMFBNumLayers",layers);
        OSSafeReleaseNULL(count);OSSafeReleaseNULL(layers);
    }
    bool startDisplay(IOService *provider) {
        if(!IOMobileFramebufferLegacy::start(provider))return false;
        if(!native_legacy_ring) {
            const uint32_t cap=65536;
            volatile uint64_t (*memory)[2]=(volatile uint64_t (*)[2])IOMallocZero(sizeof(uint64_t)*2*cap);
            if(memory) {native_legacy_ring=memory;native_legacy_ring_cap=cap;}
        }
        if(primary && bootMapping) {
            announcePoweredByFirmware();
            xyDisplayObject=(uintptr_t)this;
            xyProbeSwapFlag(true);
        }
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-pm",&enabled,sizeof(enabled));
        if(!enabled)return true;
        unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
        if(enabled!=1 || phase!=4 || !provider || !bootMapping || !primary) {
            native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;
        }
        // Actual IOKit PM lifecycle for logical scanout scheduling only. GOP
        // provides no panel power switch: neither state advertises physical
        // power output, power control or a hardware power transition.
        static IOPMPowerState states[2]={};
        states[0].version=states[1].version=1;
        states[1].capabilityFlags=kIOPMDeviceUsable;
        PMinit();logicalPM=initialized;
        if(!logicalPM){native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;}
        provider->joinPMtree(this);
        IOReturn status=registerPowerDriver(this,states,2);native_legacy_pm_observed(1,status,0);
        if(status==kIOReturnSuccess){status=changePowerStateToPriv(1);native_legacy_pm_observed(2,status,1);}
        if(status!=kIOReturnSuccess){PMstop();logicalPM=false;IOMobileFramebufferLegacy::stop(provider);return false;}
        return true;
    }
    IOReturn setPowerState(unsigned long ordinal,IOService *device) override {
        xyTrace("setPowerState");
        if(!logicalPM)return IOMobileFramebufferLegacy::setPowerState(ordinal,device);
        if(ordinal>1 || !bootMapping){native_legacy_pm_observed(3,kIOReturnUnsupported,ordinal);return kIOReturnUnsupported;}
        native_legacy_pm_observed(3,kIOReturnSuccess,ordinal);
        IOReturn status=IOMobileFramebufferLegacy::setPowerState(ordinal,device);
        native_legacy_pm_observed(4,status,ordinal);return status;
    }
    // The explicit offline system-client experiment publishes only the real
    // GOP mode. Unknown backend calls retain their stop-with-caller guards.
    void registerService(IOOptionBits options=0) override {
        xyTrace("registerService");
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-register",&enabled,sizeof(enabled));
        if(enabled!=1)native_legacy_backend_guard(84,this,__builtin_return_address(0));
        // Nothing in the family publishes IOMFBDisplayRefresh (its platform subclass does), and without it the render server keeps its own
        // 1/60 s heartbeat (int-210: refresh=0). Publish it before any client can find the display, only when vsync asks for more.
        unsigned hz=native_legacy_refresh_hz();
        if(primary && hz>60 && hz<=240)native_legacy_set_refresh_properties(this);
        IOService::registerService(options);native_legacy_registration_observed(this);
    }
    bool isMainDisplay() override {xyTrace("isMainDisplay");return primary;}
// bh-434: family virtuals the render server may call before the first swap is ever submitted.
    void getDisplayDimensions(uint32_t *width,uint32_t *height) override {
        xyTrace("getDisplayDimensions");
        IOMobileFramebufferLegacy::getDisplayDimensions(width,height);
    }
    void completeCurrentSwap() override {
        xyTrace("completeCurrentSwap");
        IOMobileFramebufferLegacy::completeCurrentSwap();
    }
    void create_default_fb_surface() override {
        xyTrace("create_default_fb_surface");
        IOMobileFramebufferLegacy::create_default_fb_surface();
    }
    int applyStateRequest(OriginalLegacyStateRequest *request,bool force) override {
        xyTrace("applyStateRequest");
        const int result=IOMobileFramebufferLegacy::applyStateRequest(request,force);
        if(request) {
            xyLastState[0]=request->skipRequested;xyLastState[1]=request->requested;
            xyLastState[2]=request->skipPowered;xyLastState[3]=request->powered;
            xyLastState[4]=(uint32_t)request->changed;xyLastState[5]=(uint32_t)result;
            __atomic_add_fetch(&xyStateCalls,1u,__ATOMIC_RELAXED);
        }
        return result;
    }
    // The render server paces its display timer by the minimum refresh interval in IOMFBDisplayRefresh (int-209: no vsync client ever
    // registered, frames came every 16.7 ms), and the generic slot 301 fixes it at 1/60 s. With vsync=<Hz> it reports the panel's
    // own rate instead; the maximum interval and the step keep the original values. Words in 32.32 seconds, then their mach times.
    // The original maximum interval is 1/24 s (int-240), which offers the render server a 24 to vsync Hz range. The panel has no
    // variable refresh, so vsync-fixed=1 reports the maximum interval equal to the minimum: one fixed rate.
    bool getRefreshAttributes(uint64_t *words,bool fixed) override {
        xyTrace("getRefreshAttributes");
        if(!IOMobileFramebufferLegacy::getRefreshAttributes(words,fixed) || !words)return false;
        unsigned hz=native_legacy_refresh_hz();
        if(hz<=60 || hz>240)return true;
        unsigned locked=0;PE_parse_boot_argn("vsync-fixed",&locked,sizeof(locked));
        const uint64_t interval=(1ull<<32)/hz;
        uint64_t machTime=0;nanoseconds_to_absolutetime(interval*1000000000ull>>32,&machTime);
        words[0]=interval;words[1]=machTime;
        if(fixed || locked==1){words[2]=interval;words[3]=machTime;}
        native_legacy_vsync_observed(5,hz);
        return true;
    }
    // A swap the client submitted while the previous one was still on its way (transferred) is not kicked by the family again: without the
    // re-kick after each retirement it waited for the next submission (int-143: every offer came one frame late, a still screen showed the
    // previous frame until the user touched it again). A retirement inside a kick only asks the running kick to loop.
    bool kicking=false,rekick=false;
    static IOReturn kickWorkerAction(OSObject *owner, void *, void *, void *, void *)
    {
        auto *display = static_cast<NativeLegacyDisplay *>(owner);
        if (!display->primary || display->pendingFlip.swap)
            return kIOReturnSuccess;
        if (display->pollPendingProducer())
            display->drainValidatedSwaps();
        return kIOReturnSuccess;
    }

    static void deferredKickFired(OSObject *owner, IOTimerEventSource *) {
        auto *display = static_cast<NativeLegacyDisplay *>(owner);
        __atomic_store_n(&display->deferredKickPending, false, __ATOMIC_RELEASE);
        if (display->pendingFlip.swap)
            display->pollPageFlip();
        else if (display->pollPendingProducer())
            display->drainValidatedSwaps();
    }

    void startDeferredFrameCopy() {
        unsigned enabled = 0;
        if (!PE_parse_boot_argn("xy-async-frame", &enabled, sizeof(enabled)) || enabled != 1)
            return;
        IOWorkLoop *loop = getWorkLoop();
        if (!loop)
            return;
        IOTimerEventSource *timer = IOTimerEventSource::timerEventSource(
            kIOTimerEventSourceOptionsPriorityHigh, this, &NativeLegacyDisplay::deferredKickFired);
        if (!timer)
            return;
        const auto install = [](OSObject *owner, void *source, void *workLoop, void *, void *) -> IOReturn {
            auto *display = static_cast<NativeLegacyDisplay *>(owner);
            auto *timer = static_cast<IOTimerEventSource *>(source);
            auto *loop = static_cast<IOWorkLoop *>(workLoop);
            const IOReturn status = loop->addEventSource(timer);
            if (status != kIOReturnSuccess)
                return status;
            display->deferredKickTimer = timer;
            // [24B119-W50-WL-PRIO] Keep the workloop's default priority.
            if (display->primary && xyAttachKickWorker(display) &&
                xuanyuan_a830_register_fence_wake && xuanyuan_a830_arm_fence_watch &&
                xuanyuan_a830_disarm_fence_watch) {
                xuanyuan_a830_register_fence_wake(&xyFenceWakeCallback, display);
                display->fenceWakeRegistered = true;
            }
            return kIOReturnSuccess;
        };
        if (loop->runAction(install, this, timer, loop) != kIOReturnSuccess) {
            timer->release();
            return;
        }
        kprintf("XGPU FRAME deferred work-loop copy enabled\n");
    }

    void kickSwapQueue() override {
        // The family's submissions are gated. The diagnostic probe can also
        // kick from its own thread and must serialize with timeout cancellation.
        if (IOWorkLoop *loop = getWorkLoop()) {
            if (!loop->inGate()) {
                loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                    static_cast<NativeLegacyDisplay *>(owner)->kickSwapQueue();
                    return kIOReturnSuccess;
                }, this);
                return;
            }
        }
        xyTrace("kickSwapQueue");
        const uint32_t kicks=++xyKickCalls;
        const OriginalLegacySwapRequest *head=pendingSwapRequest();
        if(kicks<=10)kprintf("XGPU KICK n=%u head=%p valid=%u depth=%u transferred=%u\n",
            kicks,head,head&&isValidated(head)?1u:0u,validatedCount(),transferred?1u:0u);
        armVsync();
        if (kicking) {
            rekick = true;
            return;
        }
        if (pendingFlip.swap) {
            if (head && isValidated(head) && head != pendingFlip.swap)
                (void)waitForProducer(head, false);
            return;
        }
        if (xySignalKickWorker(this))
            return;
        if (deferredKickTimer) {
            if (!__atomic_exchange_n(&deferredKickPending, true, __ATOMIC_ACQ_REL))
                setDeferredKickTimeoutUS(20u);
            return;
        }
        drainValidatedSwaps();
    }

    void drainValidatedSwaps() {
        if (pendingFlip.swap)
            return;
        // A direct drain consumes the work queued for any pending kick.
        cancelDeferredKick();
        kicking=true;
        do {
            rekick=false;
            kickOnce();
            gpuBypass=false;
        } while(rekick && !transferred);
        kicking=false;
    }
    void kickOnce() {
        static int xyTransferArg = -1;
        static unsigned enabled = 0;
        if (xyTransferArg == -1) {
            PE_parse_boot_argn("offline-legacy-transfer", &enabled, sizeof(enabled));
            xyTransferArg = enabled == 1u;
        }
        stat(1);
        const bool trace=++xyKickTrace<=24;
        if(enabled!=1 || !logicalPM || !bootMapping || !primary){stat(3);if(trace)kprintf("XGPU KR3 enabled=%u pm=%u boot=%u prim=%u\n",enabled,logicalPM,bootMapping!=nullptr,primary);return;}
        if(transferred){stat(2);if(trace)kprintf("XGPU KR2 transfer in flight\n");return;}
        const OriginalLegacySwapRequest *request=pendingSwapRequest();
        if(!request || !isValidated(request)){stat(4);if(trace)kprintf("XGPU KR4 head=%p valid=%u depth=%u\n",request,request&&isValidated(request)?1u:0u,validatedCount());return;}
        if(trace)kprintf("XGPU KX go head=%p depth=%u\n",request,validatedCount());
        startPageFlip();
        if (flipLost)
            return;
        if (traceFlipTiming)
            beginFlipTiming(request);
        const bool producerTracked = producerRequest == request;
        if (!producerTracked || xyAnimRequest != request) {
            const uint32_t fencePolls = (producerTracked && xyAnimRequest == request) ? xyAnimCur.fence_polls : 0u;
            xyAnimRequest = request;
            xyAnimPrePrepUs = xyAnimPreWaitUs = 0;
            xyAnimCur = {};
            xyAnimCur.fence_polls = fencePolls;
            for (unsigned vi = 0; vi < sizeof(validated) / sizeof(validated[0]); ++vi) {
                if (validated[vi] == request) { xyAnimCur.t_valid_us = validatedAt[vi]; break; }
            }
            xyAnimCur.t_kick_us = xyAnimNowUs();
        }
        IOMemoryMap *target = flipActive && flipFront == 0u ? flipSpare : bootMapping;
        // This bounded first-frame transfer preserves the original queue's
        // resource ownership. Separately gated retirement follows the copy;
        // neither path signals a hardware fence, announces a vblank or
        // claims general producer synchronization.
        // The owned GPU instrument completes its work before submission.
        // The separate original software-renderer experiment uses completed
        // synchronous CPU surfaces, with no GPU or display fence fabricated.
        OSObject *surface=nullptr;
        memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+kRequestSurfaces,sizeof(surface));
        if (surface && !surface->metaCast("IOSurface")) return;
        if (!xyCachedWidth || !xyCachedHeight)
            getDisplayDimensions(&xyCachedWidth, &xyCachedHeight);
        if(!surface) {
            // Validated blank swap (all layers disabled over black): solid-fill the actual GOP.
            PE_Video blank={};
            const uint32_t bw = xyCachedWidth, bh = xyCachedHeight;
            uint64_t blankLength=(uint64_t)bw*bh*4;
            if(PE_current_console(&blank) || blank.v_baseAddr!=bootMapping->getPhysicalAddress() ||
               blank.v_width!=bw || blank.v_height!=bh || blank.v_depth!=32 || blank.v_rotate ||
               !native_legacy_surface_bounds(bw,bh,blank.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
                native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
            }
            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
            directToBoot();
            if(!native_legacy_fill_pixels(reinterpret_cast<volatile void *>(target->getVirtualAddress()),
                target->getLength(),blank.v_rowBytes,bw,bh,0xff000000U)) {
                native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
            }
            __asm__ volatile("dsb sy" ::: "memory");
            shadowValid=false;
            transferred=true;
            native_legacy_frame_observed(1,0,0,0,0,0);
            stat(8);note(8,-1,request);
            {const uint32_t colors[4]={0xff000000U,0,0,0};const uint64_t counts[4]={(uint64_t)bw*bh,0,0,0};native_legacy_frame_colors_observed(colors,counts,0);}
            queuePageFlip(request, blankLength, true);
            return;
        }
        IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
        PE_Video video={};
        const uint32_t width = xyCachedWidth, height = xyCachedHeight;
        uint64_t length=(uint64_t)width*height*4;
        uint64_t sourceStride=native_legacy_surface_stride(surface);
        const uint64_t allocation = memory ? memory->getLength() : 0;
        if(!memory || !memory->metaCast("IOMemoryDescriptor") || !native_legacy_surface_bounds(width,height,sourceStride,allocation,allocation) ||
           native_legacy_surface_width(surface)<width || native_legacy_surface_height(surface)<height ||
           !nativeScanoutFormat(native_legacy_surface_format(surface),native_legacy_surface_planes(surface)) ||
           PE_current_console(&video) || video.v_baseAddr!=bootMapping->getPhysicalAddress() ||
           video.v_width!=width || video.v_height!=height || video.v_depth!=32 || video.v_rotate ||
           !native_legacy_surface_bounds(width,height,video.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
            native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
        }
        // The diagnostic renderer repaints the page over the scanout until it is told the system owns the display; the GPU path needs that as much
        // as the CPU copy (int-093: accepted swaps were GPU-copied under a page that kept drawing).
        if(!gpuBypass) {
            const uint64_t tPrePrep = xyAnimPrePrepUs ? 0 : xyAnimNowUs();
            const bool scanoutReady = native_legacy_prepare_scanout();
            if (tPrePrep) {
                // End the sample before the optional surface diagnostics.
                const uint64_t tPreWait = xyAnimNowUs();
                xyAnimPrePrepUs = tPrePrep;
                xyAnimPreWaitUs = tPreWait;
            }
            if (!scanoutReady) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
        }
        static int xyQuietFrameArg = -1;
        if (xyQuietFrameArg == -1) {
            unsigned arg = 0;
            PE_parse_boot_argn("xy-quiet-frame", &arg, sizeof(arg));
            xyQuietFrameArg = arg == 1u;
        }
        const int quietFrame = xyQuietFrameArg;
        if (quietFrame != 1)
            noteSurface(surface,memory);
        const bool half=nativeHalf(native_legacy_surface_format(surface),native_legacy_surface_planes(surface));
        if (half && quietFrame != 1) {
            // Every 32nd half-float frame: the centre pixel's four raw components and the sample count, for the boot log. They tell
            // whether a compositor writes linear or encoded values (a mid grey is 0.214 linear and 0.5 encoded).
            static uint32_t tick;
            if((tick++&31)==0) {
                uint16_t pixel[4]={};
                IOMemoryDescriptor *descriptor=OSDynamicCast(IOMemoryDescriptor,memory);
                const uint64_t offset=(uint64_t)(height/2)*sourceStride+(uint64_t)(width/2)*8;
                if(descriptor && offset+8<=descriptor->getLength() && descriptor->readBytes(offset,pixel,8)==8) {
                    native_legacy_center_half[0]=(uint64_t)pixel[0]|(uint64_t)pixel[1]<<16|(uint64_t)pixel[2]<<32|(uint64_t)pixel[3]<<48;
                    native_legacy_center_half[1]=native_legacy_center_half[1]+1;
                }
            }
        }
        if(directOn && !half && !gpuBypass && latchRequest)stat(5);
        if(directOn && !half && !gpuBypass && !latchRequest) {
            if(!gpuWrote(request)) {transferred=true;return;}
            const int slot=directSlot(surface,memory);
            if(slot>=0) {
                native_legacy_swap_stage(1);
                flip(directSlots[slot].iova,uint32_t(sourceStride));directBoot=false;
                native_legacy_direct[0]=native_legacy_direct[0]+1;countFormat(5);
                stat(9);note(4,slot,request);noteFlipDelay(request);
                xyNoteDisplayBlank(false);
                shadowValid=false;pendingSlot=slot;latchRequest=request;transferred=true;
                latchStart=mach_absolute_time();latchTimer->setTimeoutUS(500);
                return;
            }
            native_legacy_direct[7]=native_legacy_direct[7]+1;
        }
        directToBoot();
        stat(7);note(7,-1,request);
        if (!xyAnimPreWaitUs)
            xyAnimPreWaitUs = xyAnimNowUs();
        if (!waitForProducer(request)) return;
        if(!flipActive && !gpuBypass && native_legacy_gpu_offer(this,memory,sourceStride,width,height,half?halfOfferFormat():NGP_BGRX8888)) {
            // The GPU writes the scanout memory behind the CPU's back: the differential copy's picture of it is stale from now on.
            native_legacy_swap_stage(1);countFormat(half?7:6);
            shadowValid=false;gpuRequest=request;gpuTraceRequest=traceId(request);gpuLength=length;transferred=true;
            // The compositor renders the next frame only after this swap retires, so retiring at the end of the copy serialized render and
            // copy (int-243: about 4.4 ms render then about 3 ms copy per frame). Retire now: the presenter holds its own reference to this
            // frame's memory, the previous frame's copy has finished (transferred held this one back), and the next swap still waits for
            // the copy because transferred stays set until finishGpuSwap.
            unsigned early=1;PE_parse_boot_argn("early-retire",&early,sizeof(early));
            if(early==1 && !producerFenceEnabled && retireSwap(request,true)) {
                gpuRetired=true;native_legacy_early_retires=native_legacy_early_retires+1;
            }
            return;
        }
        // Surfaces may be write-combined (iPadOS 27 display surfaces are): reading them uncached costs seconds per frame. Read through
        // a cacheable view, after cleaning and invalidating it so lines from the previous frame are not reused.
        const uint64_t rowBytes = (uint64_t)width * 4u;
        const uint64_t srcTotalBytes = (uint64_t)height * sourceStride;
        if (!half && video.v_rowBytes == rowBytes && sourceStride >= rowBytes &&
            srcTotalBytes <= allocation && srcTotalBytes <= memory->getLength() && length <= target->getLength() &&
            !(target->getVirtualAddress() & 7u)) {
            if (!native_legacy_prepare_scanout()) {
                native_legacy_transfer_observed(kIOReturnNotReady, request, 0);
                return;
            }
            uint64_t t0, t1;
            __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(t0));
            const bool prepared = (memory->prepare() == kIOReturnSuccess);
            __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(t1));
            xyAnimCur.t_prep_us = xyAnimNowUs();
            uint64_t flushTicks = 0;
            const uintptr_t dstBase = static_cast<uintptr_t>(target->getVirtualAddress());
            const bool useStnp = (target == flipSpare) || bootMappingWC;
            XyPhysSeg stackBatch[kXyPhysBatchCap];
            XyPhysSeg *heapSegs = prepared ? xyAcquirePhysSegs() : nullptr;
            XyPhysSeg *batch = heapSegs ? heapSegs : stackBatch;
            const uint32_t capacity = heapSegs ? kXyPhysSegCap : kXyPhysBatchCap;
            uint32_t nb = 0;
            const auto flushBatch = [&] {
                if (heapSegs)
                    xyRunParallelCopy(batch, nb, useStnp, flushTicks);
                else
                    xyFlushAndCopyBatch(batch, nb, useStnp, flushTicks);
                nb = 0;
            };
            const auto append = [&](const XyPhysSeg &segment) {
                batch[nb++] = segment;
                if (nb == capacity)
                    flushBatch();
            };
            uint64_t off = 0;
            unsigned segs = 0;
            bool physOk = prepared;
            if (sourceStride == rowBytes) {
                while (physOk && off < length) {
                    IOByteCount segLen = 0;
                    const addr64_t pa = memory->getPhysicalSegment(static_cast<IOByteCount>(off), &segLen, kIOMemoryMapperNone);
                    if (!pa || !segLen) { physOk = false; break; }
                    uint64_t chunk = segLen;
                    if (chunk > length - off) chunk = length - off;
                    if (chunk > kXyPhysChunkMax) chunk = kXyPhysChunkMax;
                    vm_size_t mapped = static_cast<vm_size_t>(chunk);
                    const vm_map_address_t kv = phystokv_range(pa, &mapped);
                    if (!kv || !mapped) { physOk = false; break; }
                    if (mapped < chunk) chunk = mapped;
                    append({static_cast<uintptr_t>(kv), dstBase + static_cast<uintptr_t>(off),
                        static_cast<uint32_t>(chunk)});
                    off += chunk;
                    ++segs;
                }
            } else {
                while (physOk && off < srcTotalBytes) {
                    IOByteCount segLen = 0;
                    const addr64_t pa = memory->getPhysicalSegment(static_cast<IOByteCount>(off), &segLen, kIOMemoryMapperNone);
                    if (!pa || !segLen) { physOk = false; break; }
                    uint64_t chunk = segLen;
                    if (chunk > srcTotalBytes - off) chunk = srcTotalBytes - off;
                    if (chunk > kXyPhysChunkMax) chunk = kXyPhysChunkMax;
                    vm_size_t mapped = static_cast<vm_size_t>(chunk);
                    const vm_map_address_t kv = phystokv_range(pa, &mapped);
                    if (!kv || !mapped) { physOk = false; break; }
                    if (mapped < chunk) chunk = mapped;
                    uint64_t pos = 0;
                    while (pos < chunk) {
                        const uint64_t cur = off + pos;
                        const uint64_t row = cur / sourceStride;
                        const uint64_t col = cur - row * sourceStride;
                        if (col >= rowBytes) {
                            const uint64_t skip = sourceStride - col;
                            pos += (skip < chunk - pos) ? skip : (chunk - pos);
                            continue;
                        }
                        uint64_t take = rowBytes - col;
                        if (take > chunk - pos) take = chunk - pos;
                        append({
                            static_cast<uintptr_t>(kv + pos),
                            dstBase + static_cast<uintptr_t>(row * rowBytes + col),
                            static_cast<uint32_t>(take)
                        });
                        pos += take;
                    }
                    off += chunk;
                    ++segs;
                }
            }
            if (physOk && nb)
                flushBatch();
            if (prepared) {
                // All ranges have joined. Drain the main CPU's stores even
                // when physical translation failed after copying a full batch.
                __asm__ volatile("dsb sy" ::: "memory");
                memory->complete();
            }
            if (heapSegs)
                __atomic_store_n(&xyPhysSegsInUse, false, __ATOMIC_RELEASE);
            const uint64_t expectEnd = (sourceStride == rowBytes) ? length : srcTotalBytes;
            if (physOk && off == expectEnd) {
                uint64_t t2;
                __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(t2));
                xyAnimCur.t_copy_us = xyAnimNowUs();
                xyAnimCur.flush_us = static_cast<uint32_t>((flushTicks * 1000000ull) / 19200000ull);
                xyAnimCur.flags |= 2u;
                static uint32_t physLog = 0;
                if (++physLog <= 5u) {
                    uint64_t prepNs = 0, totNs = 0;
                    absolutetime_to_nanoseconds(t1 - t0, &prepNs);
                    absolutetime_to_nanoseconds(t2 - t0, &totNs);
                    kprintf("XGPU PHYSCOPY n=%u segs=%u stride=%llu wc=%u prep_us=%llu total_us=%llu\n",
                        physLog, segs, static_cast<unsigned long long>(sourceStride), unsigned(useStnp),
                        static_cast<unsigned long long>(prepNs / 1000u), static_cast<unsigned long long>(totNs / 1000u));
                }
                sampleFrame(reinterpret_cast<const void *>(target->getVirtualAddress()),
                    reinterpret_cast<const void *>(target->getVirtualAddress()),
                    target->getLength(), video.v_rowBytes, target->getLength(), video.v_rowBytes, width, height, false);
                native_legacy_copy_timing_observed(t2 - t0, length);
                shadowValid = false;
                transferred = true;
                countFormat(8);
                queuePageFlip(request, length, false);
                return;
            }
            static uint32_t physFallbackLogged = 0;
            if (++physFallbackLogged <= 4u) {
                kprintf("XGPU PHYSCOPY fallback n=%u prep=%u stride=%llu off=%llu segs=%u\n",
                    physFallbackLogged, unsigned(prepared), static_cast<unsigned long long>(sourceStride),
                    static_cast<unsigned long long>(off), segs);
            }
        }
        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);
        if(!source || !source->getVirtualAddress() || source->getLength()<allocation) {
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNoMemory,request,0);return;
        }
        flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)source->getLength(),false);
        if(half) {
            if(!native_legacy_prepare_scanout()) {OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
            uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
            if(!convertHalfRows(reinterpret_cast<volatile void *>(target->getVirtualAddress()),target->getLength(),video.v_rowBytes,
                reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,width,height)) {
                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
            }
            __asm__ volatile("dsb sy" ::: "memory");
            sampleFrame(reinterpret_cast<const void *>(source->getVirtualAddress()),
                reinterpret_cast<const void *>(target->getVirtualAddress()),
                source->getLength(),sourceStride,target->getLength(),video.v_rowBytes,width,height,true);
            {uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,length);}
            shadowValid=false;OSSafeReleaseNULL(source);transferred=true;countFormat(9);
            queuePageFlip(request, length, false);
            return;
        }
        if(!native_legacy_copy_layout(reinterpret_cast<volatile void *>(target->getVirtualAddress()),
            target->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
            source->getLength(),sourceStride,width,height)) {
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
        }
        if(!native_legacy_prepare_scanout()) {
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
        }
        uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
        uint64_t stored=UINT64_MAX;
        {
            // Store only what changed since the previous frame (the scanout memory is slow device memory).
            uint64_t need=(uint64_t)width*height*4;
            // Differential copy is opt-in (fb-diff=1): on hardware it reads the whole source every frame and was not faster
            // than the plain copy (143-285 ms per swap either way), and the first boots with it were followed by an unresponsive
            // lock screen that disappeared with the plain copy (int-005).
            static int diffOff=-1;
            if(diffOff<0){unsigned v=0;PE_parse_boot_argn("fb-diff",&v,sizeof v);diffOff=(v!=1);}
            if(!flipActive && !diffOff && !shadow && need<=(64ull<<20)){shadow=IOMallocAligned((vm_size_t)need,16384);if(shadow){shadowBytes=need;shadowValid=false;}}
            if(!flipActive && !diffOff && shadow && shadowBytes>=need)
                stored=native_legacy_copy_diff(reinterpret_cast<volatile void *>(target->getVirtualAddress()),
                    target->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
                    source->getLength(),sourceStride,width,height,shadow,shadowValid);
            if(stored!=UINT64_MAX)shadowValid=true;
        }
        if(stored==UINT64_MAX) {
            shadowValid=false;
            if(!native_legacy_copy_pixels(reinterpret_cast<volatile void *>(target->getVirtualAddress()),
                target->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
                source->getLength(),sourceStride,width,height)) {
                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
            }
            stored=length;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        sampleFrame(reinterpret_cast<const void *>(source->getVirtualAddress()),
            reinterpret_cast<const void *>(target->getVirtualAddress()),
            source->getLength(),sourceStride,target->getLength(),video.v_rowBytes,width,height,false);
        {uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,stored);}
        xyAnimCur.t_copy_us = xyAnimNowUs();
        xyAnimCur.flags |= 4u;
        OSSafeReleaseNULL(source);transferred=true;countFormat(8);
        queuePageFlip(request, length, false);
    }
    // The GPU client reported its copy (status 0) or lost it. Success retires the swap like a finished copy; anything else uses the CPU copy.
    void finishGpuSwap(int status) {
        const OriginalLegacySwapRequest *request=gpuRequest;
        if(xyKickTrace<=40)kprintf("XGPU FGS status=%d req=%p transferred=%u\n",status,request,transferred?1u:0u);
        if(!request)return;
        gpuRequest=nullptr;
        if(gpuRetired) {
            // The swap retired when the client took it; its copy ending only releases the next frame. A failed copy loses this frame
            // (the next one takes the CPU copy).
            gpuRetired=false;
            if(status==0){native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);xyNoteDisplayBlank(false);}
            else {native_legacy_early_failures=native_legacy_early_failures+1;native_legacy_gpu_fallback_observed(status);gpuBypass=true;}
            transferred=false;kickSwapQueue();return;
        }
        if(status==0) {
            xyNoteDisplayBlank(false);
            native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);
            finishTransfer(request,true);return;
        }
        native_legacy_gpu_fallback_observed(status);
        transferred=false;gpuBypass=true;kickSwapQueue();
    }
    // Hands the pending head to the unchanged family's completion. Leaves transferred alone: the callers decide when the next frame may go.
    bool retireSwap(const OriginalLegacySwapRequest *request,bool force) {
        unsigned retire=0,cpuPresent=0;
        PE_parse_boot_argn("offline-legacy-retire",&retire,sizeof(retire));
        PE_parse_boot_argn("offline-legacy-cpu-present",&cpuPresent,sizeof(cpuPresent));
        if(!(retire==1 || cpuPresent==1 || force))return false;
        if(!activateOnlyPendingSwap(request))return false;
        stat(11);note(6,-1,request);
        removeValidated(request);
        xyAnimCur.t_retire_us = xyAnimNowUs();
        IOMobileFramebufferLegacy::completeCurrentSwap();
        native_legacy_retirement_observed(this);
        return true;
    }
    // Separately gated retirement after a real scanout store, shared by copied and blank frames.
    void finishTransfer(const OriginalLegacySwapRequest *request,bool force=false) {
        // Only after the real copy and store barrier: select the actual pending head and let the unchanged family release it and wake
        // waiters. This reports memory scanout completion, not a panel vblank or hardware fence.
        if (!retireSwap(request, force)) {
            unsigned retire = 0, cpuPresent = 0;
            PE_parse_boot_argn("offline-legacy-retire", &retire, sizeof(retire));
            PE_parse_boot_argn("offline-legacy-cpu-present", &cpuPresent, sizeof(cpuPresent));
            if (retire == 1 || cpuPresent == 1 || force) {
                removeValidated(request);
                transferred = false;
                const auto *head = pendingSwapRequest();
                if (head && head != request) kickSwapQueue();
            }
            return;
        }
        // The unchanged family has retired this generation and released its current reference. Permit the next independently validated
        // single pending frame. Keep the latch set while completion can reenter this method, and whenever retirement remains disabled.
        transferred=false;
        kickSwapQueue();
    }
#if defined(NATIVE_LEGACY_CANCEL_SWAPS) && NATIVE_LEGACY_CANCEL_SWAPS
    // swap_wait_gated gives up on a swap that has not completed in 5 s ("CommandWake didn't happen even after 5 seconds ... cancelling
    // swaps") and calls this first, then cancels its own queue. Forget the swaps this class tracks: a GPU copy that ends later finds no
    // request (finishGpuSwap), a request the family cancelled is no longer its queue's head, so nothing completes twice and the next
    // frame is not held behind the cancelled one. The family only logs the result; the slot used to be a guard that panicked.
    bool cancelSwapsAfterTimeout() override {
        native_legacy_swap_timeouts=native_legacy_swap_timeouts+1;
        cancelDeferredKick();
        clearPendingProducer();
        if (pendingFlip.swap) {
            pendingFlip = {};
            abandonPageFlip();
        }
        if(fenceTimer)fenceTimer->cancelTimeout();
        fenceFor=nullptr;fenceTarget=0;fenceSince=0;fenceCaptured=false;fenceSlow=false;traceGpuComplete=false;
        for(auto &entry: validated)entry=nullptr;
        gpuRequest=nullptr;gpuRetired=false;transferred=false;
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
        // macOS names this slot are_timings_enabled: disp_has_no_clients_gated reprograms the display with a dummy swap when it is
        // true. The virtual-machine display answers false, as a display with no timing generator does.
        return false;
#else
        return true;
#endif
    }
#endif
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    // macOS: the family calls this slot (notify_swap_done_gated) as the current swap completes. Its swap info goes to the clients
    // that asked for it (swap_info_notify_dispatch_gated, which calls doSwapInfoNotify per request) unless notifications are held,
    // then the held ones go first. Layout and words as the virtual-machine display fills them: swap ID, then the family's swap time,
    // 0, and the swap's two completion words.
    struct SwapInfo {uint32_t swapID,pad;uint64_t words[5];};
    static_assert(sizeof(SwapInfo)==48,"IOMobileFramebufferLegacy::SwapInfoBlob");
    static constexpr unsigned kSwapInfoRing=6;
    SwapInfo swapInfo[kSwapInfoRing];   // no initializers: IOKit objects are allocated zeroed (see validatedAt)
    unsigned swapInfoRead,swapInfoWrite;
    IOReturn collectCompletionReports(uint32_t swapID,void *,uint32_t *,uint32_t) override {
        auto self=reinterpret_cast<unsigned char *>(this);
        const unsigned char *swap=nullptr;memcpy(&swap,self+kLegacyCurrentSwap,sizeof(swap));
        uint32_t dropped=0;
        if(swap)memcpy(&dropped,swap+kRequestDropReasons,4);
        if(!swap || dropped)return kIOReturnUnsupported;
        SwapInfo &info=swapInfo[swapInfoWrite];
        info={};info.swapID=swapID;
        memcpy(&info.words[0],self+kLegacySwapInfoTime,8);
        memcpy(&info.words[2],swap+kRequestSwapInfoA,8);
        uint32_t second=0;memcpy(&second,swap+kRequestSwapInfoB,4);info.words[3]=second;
        uint16_t held=0;memcpy(&held,self+kLegacySwapInfoHeld,2);
        if(held){swapInfoWrite=(swapInfoWrite+1)%kSwapInfoRing;return kIOReturnSuccess;}
        for(;swapInfoRead!=swapInfoWrite;swapInfoRead=(swapInfoRead+1)%kSwapInfoRing)native_legacy_swap_info_dispatch(this,&swapInfo[swapInfoRead]);
        native_legacy_swap_info_dispatch(this,&info);
        return kIOReturnSuccess;
    }
    // The client's async result: the mask, the swap ID and each word the mask asks for (word 1 is the time since its previous
    // notification), as 64-bit values or, with mask bit 31, 32-bit halves; at most 12 values.
    IOReturn doSwapInfoNotify(void *request,const void *blob) override {
        auto r=static_cast<unsigned char *>(request);
        auto info=static_cast<const SwapInfo *>(blob);
        uint32_t mask=0;memcpy(&mask,r+kNotifyMask,4);
        uint64_t last=0;memcpy(&last,r+kNotifyLastTime,8);
        io_user_reference_t args[12]={mask,info->swapID};
        unsigned count=2;
        for(unsigned word=0;word<5;++word) {
            if(!(mask>>word&1))continue;
            const uint64_t value=word==1?info->words[0]-last:info->words[word];
            const unsigned need=mask>>31?2:1;
            if(count+need>12){IOLog("IOMFB Packer put: ran out of space\n");continue;}
            if(need==2){args[count++]=uint32_t(value);args[count++]=value>>32;}
            else args[count++]=value;
        }
        memcpy(r+kNotifyLastTime,&info->words[0],8);
        return nativeSendAsyncResult(reinterpret_cast<io_user_reference_t *>(r+kNotifyAsyncReference),kIOReturnSuccess,args,count,
                                     kIOUserNotifyOptionCanDrop);
    }
    // Swap info notifications (type 3) keep their word mask in the request; the display has no other notification type.
    IOReturn setNotifyTagMaskGated(uint32_t type,void *request,uint32_t mask) override {
        if(type!=3)return kIOReturnBadArgument;
        memcpy(static_cast<unsigned char *>(request)+kNotifyMask,&mask,4);return kIOReturnSuccess;
    }
    // No factory calibration, frame-info trace or CRC on a GOP scanout.
    IOReturn factoryPortal(void *,task_t) override {return kIOReturnUnsupported;}
    IOReturn executeFactoryConfigurations() override {return kIOReturnUnsupported;}
    IOReturn setFrameInfoNotificationState(void *,bool) override {return kIOReturnSuccess;}
    IOReturn notifyCrcReady(uint32_t) override {return kIOReturnSuccess;}
#else
    IOReturn collectCompletionReports(uint32_t swapID,void *buffer,uint32_t *count,uint32_t flags) override {
        xyTrace("collectCompletionReports");
        if (xyCcrCalls < 64u) {
            ++xyCcrCalls;
            xyCcrArgs[0] = swapID;
            xyCcrArgs[1] = (uint64_t)(uintptr_t)buffer;
            xyCcrArgs[2] = (uint64_t)(uintptr_t)count;
            xyCcrArgs[3] = flags;
            xyCcrStatus = (uint32_t)kIOReturnUnsupported;
            if (xyCcrPrint < 12u) {
                ++xyCcrPrint;
                kprintf("XGPU CCR n=%u id=%u buf=%p count=%p fl=%u\n",
                    xyCcrCalls, swapID, buffer, count, flags);
            }
        }
        // The original completion helper passes null optional outputs and
        // ignores this IOReturn. GOP exposes no hardware completion telemetry.
        if(count)*count=0;
        return kIOReturnUnsupported;
    }
#endif
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    bool consoleReleased=false;
#endif
    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        xyTrace("validateSwap");
        // Qualified original request fields are packed; use memcpy for each
        // access. Accept only one full-frame, untransformed, nonplanar BGRA
        // surface with real original backing memory. No generic capability
        // or success is supplied for other layer/format/geometry contracts.
        auto bytes=reinterpret_cast<const unsigned char *>(request);
        auto word=[&](unsigned offset){uint32_t value=0;memcpy(&value,bytes+offset,4);return value;};
        OSObject *surface=nullptr;unsigned reason=1;bool accepted=false;
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-validate",&enabled,sizeof(enabled));
        if(enabled==1 && logicalPM && primary && bootMapping && request) {
            reason=2;OSObject *surfaces[4]={};memcpy(surfaces,bytes+kRequestSurfaces,sizeof(surfaces));surface=surfaces[0];
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            if(surface && surface->metaCast("IOSurface") && !surfaces[1] && !surfaces[2] && !surfaces[3] &&
               native_legacy_single_layer_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8))) {
                reason=3;bool rectangles=true;
                const unsigned rectOffsets[]={kRequestRect0,kRequestRect1};
                for(unsigned offset: rectOffsets) {
                    uint32_t rect[4]={};memcpy(rect,bytes+offset,sizeof(rect));
                    rectangles=rectangles && rect[0]==0 && rect[1]==0 && rect[2]==width && rect[3]==height;
                }
                bool options=true;for(unsigned offset=kRequestOptions;offset<=kRequestOptions+8;offset+=4)options=options && word(offset)==0;
                if(width && height && rectangles && options && word(kRequestDims)==width && word(kRequestDims+4)==height) {
                    reason=4;
                    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
                    // A surface larger than the display (rows or lines padded to the GPU's alignment) is accepted: only the visible rectangle,
                    // which the request's rectangles already name as the whole display, is copied.
                    const uint32_t format=native_legacy_surface_format(surface),planes=native_legacy_surface_planes(surface);
                    if(native_legacy_surface_width(surface)>=width && native_legacy_surface_height(surface)>=height &&
                       nativeScanoutFormat(format,planes) &&
                       memory && memory->metaCast("IOMemoryDescriptor") &&
                       native_legacy_surface_bounds(width,height,native_legacy_surface_stride(surface),
                           native_legacy_surface_allocation(surface),memory->getLength())) {
                        reason=0;accepted=true;
                        countFormat(nativeHalf(format,planes)?2:format==0x26424741?1:0);
                    } else {
                        if(!nativeScanoutFormat(format,planes)) {countFormat(3);native_legacy_formats[4]=format;}
                        native_legacy_surface_rejected(native_legacy_surface_width(surface),native_legacy_surface_height(surface),
                            native_legacy_surface_format(surface),native_legacy_surface_planes(surface),native_legacy_surface_stride(surface),
                            native_legacy_surface_allocation(surface),memory?memory->getLength():0);
                    }
                }
            }
        }
        if(!accepted && reason==2 && !surface && enabled==1) {
            // No surface in any slot and every updated layer disabled over black: present a blank screen.
            OSObject *none[4]={};memcpy(none,bytes+kRequestSurfaces,sizeof(none));
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            bool options=true;for(unsigned offset=kRequestOptions;offset<=kRequestOptions+8;offset+=4)options=options && word(offset)==0;
            if(!none[0] && !none[1] && !none[2] && !none[3] && width && height && options &&
               word(kRequestDims)==width && word(kRequestDims+4)==height && native_legacy_blank_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8))) {
                reason=5;accepted=true;
            }
        }
        if(accepted){
            // The OS's compositor now owns the panel: the kernel console stops drawing into the framebuffer and stays on the serial
            // console, as IOFramebuffer does when the window server takes a Mac's display over. With vc-text=1 (text console on the
            // boot framebuffer), console lines kept landing over the compositor's frames (macOS run35).
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
            if(!consoleReleased){consoleReleased=true;PE_initialize_console(nullptr,kPEDisableScreen);}
#endif
            addValidated(request);stat(0);note(1,-1,request);const unsigned depth=validatedCount();if(depth>native_legacy_swapstat[15])native_legacy_swapstat[15]=depth;}
        else {
            if (traceValidation) {
                ++flipRejected;
                lastFlipReject = reason;
            }
            removeValidated(request);
        }
        if(accepted)xyKickPending=1;
        native_legacy_swap_validation_observed(accepted,reason,request,surface);return accepted;
    }
    // The original slot-188 caller passes a uint32_t output and consumes an
    // IOReturn. Its implementation assumes an AppleARMIODevice provider.
    // Query our actual generic provider instead; GOP supplies no dot pitch.
    IOReturn getDotPitch(uint32_t *pitch) override {
        xyTrace("getDotPitch");
        if(!pitch)return kIOReturnBadArgument;
        *pitch=0;IOService *provider=getProvider();if(!provider)return kIOReturnNotReady;
        OSObject *property=provider->getProperty("dot-pitch");
        if(!property)return kIOReturnNotFound;
        OSData *data=OSDynamicCast(OSData,property);
        if(!data || data->getLength()!=sizeof(*pitch))return kIOReturnBadArgument;
        memcpy(pitch,data->getBytesNoCopy(),sizeof(*pitch));return kIOReturnSuccess;
    }
    // Selector 74 enumerates optional frame-info trace keys, not display
    // modes. This backend implements no trace-key subscription contract.
    IOReturn supportedFrameInfo(uint32_t,uint32_t *count,char *key,uint32_t *mask) override {
        xyTrace("supportedFrameInfo");
        if(!count || !key || !mask)return kIOReturnBadArgument;
        *count=0;*mask=0;bzero(key,64);return kIOReturnUnsupported;
    }
    IOReturn newUserClient(task_t task,void *security,UInt32 type,IOUserClient **client) override {
        xyTrace("newUserClient");
        native_legacy_client_enter(task,type);
        IOReturn status=IOMobileFramebufferLegacy::newUserClient(task,security,type,client);
        if(status==kIOReturnSuccess && client && *client) {
            const uint32_t slot=__atomic_fetch_add(&xyUserClientCount,1u,__ATOMIC_RELAXED);
            if(slot<8)xyUserClients[slot]=(uintptr_t)*client;
        }
        native_legacy_client_observed(status,status==kIOReturnSuccess && client?*client:nullptr);return status;
    }
    bool startHardware() override {
        xyTrace("startHardware");
        unsigned enabled=0;
        PE_parse_boot_argn("offline-legacy-gop",&enabled,sizeof(enabled));
        if(enabled!=1)return false;
        PE_Video video={};IOService *provider=getProvider();
        if(!provider || PE_current_console(&video) || !video.v_baseAddr ||
           !video.v_width || !video.v_height || video.v_depth!=32 || video.v_rotate ||
           video.v_width>16384 || video.v_height>16384 || video.v_rowBytes<video.v_width*4 ||
           video.v_rowBytes>UINT64_MAX/video.v_height)return false;
        bool mappedWC = true;
        IOMemoryMap *mapping=provider->mapDeviceMemoryWithIndex(0,kIOMapWriteCombineCache);
        if(!mapping) { mappedWC = false; mapping=provider->mapDeviceMemoryWithIndex(0,kIOMapInhibitCache); }
        if(!mapping)return false;
        bool valid=mapping->getVirtualAddress() && mapping->getPhysicalAddress()==video.v_baseAddr &&
                   mapping->getLength()==video.v_rowBytes*video.v_height;
        if(valid) {
            installBootDimensions((uint32_t)video.v_width,(uint32_t)video.v_height);
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            valid=width==video.v_width && height==video.v_height;
            if(valid) {
                OSSafeReleaseNULL(bootMapping);bootMapping=mapping;bootMappingWC=mappedWC;mapping=nullptr;primary=video.v_display==1;premapFlipSpare();
                kprintf("XGPU BOOTMAP wc=%u pa=%llx len=%llu\n", unsigned(bootMappingWC), (unsigned long long)bootMapping->getPhysicalAddress(), (unsigned long long)bootMapping->getLength());
                valid=native_legacy_gop_mapping_observed(this,bootMapping,width,height);
#if defined(NATIVE_LEGACY_DEFAULT_SURFACE) && NATIVE_LEGACY_DEFAULT_SURFACE
                // The family calls its void slot 316 after startHardware. Our backend supplies the client's default surface.
                if(valid)valid=installDefaultSurface(width,height);
#endif
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
                if(valid && !publishDisplayAttributes(width,height))IOLog("NativeLegacyDisplay: display attributes not published\n");
                if(valid)publishDisplayContainer(width,height);
                // The panel is always connected: reported plugged in, as Apple's virtual-machine display does in start_hardware. While the
                // state stays unplugged, WindowServer keeps this display disabled and composites a virtual main display (macOS-DroidVM).
                if(valid)native_legacy_hotplug_notify(this,1);
#endif
            }
        }
        OSSafeReleaseNULL(mapping);return valid;
    }
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    static bool putNumber(OSDictionary *d,const char *key,uint64_t value,unsigned bits=32) {
        OSNumber *n=OSNumber::withNumber(value,bits);bool ok=n && d->setObject(key,n);OSSafeReleaseNULL(n);return ok;
    }
    static bool putString(OSDictionary *d,const char *key,const char *value) {
        OSString *v=OSString::withCString(value);bool ok=v && d->setObject(key,v);OSSafeReleaseNULL(v);return ok;
    }
    static OSDictionary *point(uint32_t x,uint32_t y) {
        OSDictionary *d=OSDictionary::withCapacity(3);
        if(d && (!putNumber(d,"X",x) || !putNumber(d,"Y",y)))OSSafeReleaseNULL(d);
        return d;
    }
    static bool putPoint(OSDictionary *d,const char *key,uint32_t x,uint32_t y) {
        OSDictionary *v=point(x,y);bool ok=v && d->setObject(key,v);OSSafeReleaseNULL(v);return ok;
    }
    // The display as macOS reads it: one timing element and one color element, the display attributes, the transport and the
    // source and scaling limits, as the virtual-machine display (AppleParavirtDisplay) publishes them for its single mode.
    // What is measured: the active size is the GOP mode this backend scans out, the refresh rate is the rate of its own refresh
    // tick (vsync=, 60 by default). What is derived: the blanking, from the CVT reduced-blanking rule for that size (a GOP display
    // has no timing generator), and the pixel clock from it. The color element is 8-bit RGB SDR with sRGB chromaticities. The
    // physical size comes only from the provider's dot pitch; without one it is left out, as no panel size is known here.
    bool publishDisplayAttributes(uint32_t width,uint32_t height) {
        unsigned hz=60;PE_parse_boot_argn("vsync",&hz,sizeof(hz));if(!hz || hz>240)hz=60;
        uint8_t timingData[80]={};
        uint32_t hTotal=width+160,vTotal=height+23;
        auto word=[&](unsigned offset,uint32_t value){memcpy(timingData+offset,&value,4);};
        word(4,hTotal);word(8,width);word(12,32);word(16,80);word(20,48);word(28,1);
        word(36,vTotal);word(40,height);word(44,6);word(48,14);word(52,3);word(56,hz<<16);
        word(68,(uint32_t)((uint64_t)hTotal*vTotal*hz));
        OSObject *timing=native_legacy_ioav_timing(timingData,2,4);
        OSObject *color=native_legacy_ioav_color(2,8,0,0,0,16,false,nullptr,nullptr,nullptr,nullptr);
        OSDictionary *attributes=OSDictionary::withCapacity(16),*product=OSDictionary::withCapacity(8),*chromaticity=OSDictionary::withCapacity(3);
        OSDictionary *white=point(20493,21561),*transport=OSDictionary::withCapacity(2),*source=OSDictionary::withCapacity(5),*scaling=OSDictionary::withCapacity(2);
        OSArray *colors=OSArray::withCapacity(1),*timings=OSArray::withCapacity(1),*timingColors=OSArray::withCapacity(1);
        bool done=false;
        do {
            if(!timing || !color || !attributes || !product || !chromaticity || !white || !transport || !source || !scaling ||
               !colors || !timings || !timingColors)break;
            auto ident=[](OSObject *element,uint64_t id){
                auto base=reinterpret_cast<uint8_t *>(element);uint32_t score=(uint32_t)id;
                memcpy(base+kIOAVElementID,&id,8);memcpy(base+kIOAVElementScore,&score,4);
            };
            ident(color,kDisplayColorID);ident(timing,kDisplayTimingID);
            if(!colors->setObject(color) || !timingColors->setObject(color) || !timings->setObject(timing))break;
            native_legacy_ioav_timing_colors(timing,timingColors);
            if(!putString(product,"ManufacturerID","UNX") || !putNumber(product,"ProductID",0) || !putNumber(product,"SerialNumber",0) ||
               !putString(product,"ProductName","UniXNU Display"))break;
            if(!putPoint(chromaticity,"Red",41943,21627) || !putPoint(chromaticity,"Green",19661,39322) ||
               !putPoint(chromaticity,"Blue",9830,3932) || !putNumber(white,"Gamma",144179))break;
            if(!attributes->setObject("SupportsPQEOTF",kOSBooleanFalse) || !attributes->setObject("ProductAttributes",product) ||
               !attributes->setObject("Chromaticity",chromaticity) || !attributes->setObject("DefaultColorSpaceIsSRGB",kOSBooleanFalse) ||
               !attributes->setObject("DefaultWhitePoint",white) || !attributes->setObject("SupportsStandby",kOSBooleanTrue) ||
               !putNumber(attributes,"ContinuousFrequencySupport",3) ||
               !putNumber(attributes,"NativeFormatHorizontalPixels",width) || !putNumber(attributes,"NativeFormatVerticalPixels",height) ||
               !putNumber(attributes,"PreciseAspectRatio",((uint64_t)width<<16)/height))break;
            uint32_t pitch=0;
            if(getDotPitch(&pitch)==kIOReturnSuccess && pitch) {
                // Dot pitch in dots per inch; image size in centimetres.
                if(!putNumber(attributes,"MaxHorizontalImageSize",(width*254ULL/pitch+50)/100) ||
                   !putNumber(attributes,"MaxVerticalImageSize",(height*254ULL/pitch+50)/100))break;
            }
            if(!putString(transport,"Upstream","Other") || !putString(transport,"Downstream","Other"))break;
            if(!putNumber(source,"MaxSrcBufferWidth",16384) || !putNumber(source,"MaxSrcBufferHeight",16384) ||
               !putNumber(source,"MaxSrcRectWidth",8192) || !putNumber(source,"MaxSrcRectTotal",0) ||
               !putNumber(source,"IOMFBMaxCompressedSizeInBytes",0))break;
            if(!putNumber(scaling,"RGBLayer_MinScaleFraction",4) || !putNumber(scaling,"RGBLayer_MaxScale",4))break;
            done=setProperty("DisplayAttributes",attributes) && setProperty("Transport",transport) && setProperty("ColorElements",colors) &&
                 setProperty("TimingElements",timings) && setProperty("IOMFBMaxSrcPixels",source) && setProperty("IOMFBScalingLimits",scaling);
        } while(false);
        OSSafeReleaseNULL(attributes);OSSafeReleaseNULL(product);OSSafeReleaseNULL(chromaticity);OSSafeReleaseNULL(white);
        OSSafeReleaseNULL(transport);OSSafeReleaseNULL(source);OSSafeReleaseNULL(scaling);OSSafeReleaseNULL(colors);
        OSSafeReleaseNULL(timings);OSSafeReleaseNULL(timingColors);OSSafeReleaseNULL(color);OSSafeReleaseNULL(timing);
        return done;
    }
    // The display's container identifier, as macOS ties a touch screen to its display: WindowServer (WSHIDDisplayEventListener) takes
    // a digitizer's kUSBContainerID string as a UUID and finds the display whose CoreDisplay container ID equals it
    // (CGXDisplayDeviceWithContainerID). CoreDisplay reads that ID (IODisplayCreateInfoDictionary, "ContainerID") from the IODisplayEDID of
    // the first IODisplay at or below the display's service: the Container ID data block (tag 0x29, revision 0, 16 bytes) of a
    // DisplayID extension (tag 0x70). So a display object of the original IOGraphicsFamily class, never started or registered (no
    // IOGraphics display behavior), sits below this framebuffer with a 256-byte EDID: a base block describing the scanned-out mode
    // (the same derived timing as the timing element) and that extension. The touch screen (ShengHidInput) publishes the same UUID.
    static void containerID(uint8_t uuid[16]) {
        // FNV-1a of /chosen/unique-chip-id, then of the label; name-based (version 5 bits), RFC 4122 variant. The touch device makes it the
        // same way (NativeHidInput.cpp); without a chip id both use the label alone.
        uint64_t seed=0;
        if(IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane)) {
            OSData *id=OSDynamicCast(OSData,chosen->getProperty("unique-chip-id"));
            if(id && id->getLength()>=sizeof(seed))memcpy(&seed,id->getBytesNoCopy(),sizeof(seed));
            chosen->release();
        }
        static const char label[]="builtin-display-container";
        uint64_t h=0xcbf29ce484222325ull;
        for(unsigned i=0;i<8;++i)h=(h^((seed>>(8*i))&0xff))*0x100000001b3ull;
        for(unsigned half=0;half<2;++half) {
            for(const char *c=label;*c;++c)h=(h^(uint8_t)*c)*0x100000001b3ull;
            h=(h^half)*0x100000001b3ull;
            for(unsigned i=0;i<8;++i)uuid[half*8+i]=(uint8_t)(h>>(8*i));
        }
        uuid[6]=(uint8_t)((uuid[6]&0x0f)|0x50);uuid[8]=(uint8_t)((uuid[8]&0x3f)|0x80);
    }
    void publishDisplayContainer(uint32_t width,uint32_t height) {
        uint8_t edid[256]={};
        static const uint8_t header[8]={0x00,0xff,0xff,0xff,0xff,0xff,0xff,0x00};
        memcpy(edid,header,8);
        edid[8]=0x55;edid[9]=0xd8;            // manufacturer "UNX", as the display attributes' ManufacturerID
        edid[10]=0x01;                         // product 1
        edid[17]=2026-1990;edid[18]=1;edid[19]=4;   // EDID 1.4
        edid[20]=0xa0;                         // digital, 8 bits per color
        uint32_t pitch=0;
        uint32_t widthMm=0,heightMm=0;
        if(getDotPitch(&pitch)==kIOReturnSuccess && pitch){widthMm=(uint32_t)(width*254ULL/pitch/10);heightMm=(uint32_t)(height*254ULL/pitch/10);}
        edid[21]=(uint8_t)((widthMm+5)/10>255?255:(widthMm+5)/10);edid[22]=(uint8_t)((heightMm+5)/10>255?255:(heightMm+5)/10);
        edid[23]=120;                          // gamma 2.2
        edid[24]=0x02;                         // RGB 4:4:4; the preferred timing is the native mode
        static const uint8_t srgb[10]={0xee,0x91,0xa3,0x54,0x4c,0x99,0x26,0x0f,0x50,0x54};
        memcpy(edid+25,srgb,10);
        for(unsigned i=38;i<54;++i)edid[i]=0x01;   // no standard timings
        // Detailed timing: the derived reduced-blanking timing of publishDisplayAttributes (blanking 160 x 23, sync 32 x 6, front 48 x 3).
        unsigned hz=60;PE_parse_boot_argn("vsync",&hz,sizeof(hz));if(!hz || hz>240)hz=60;
        const uint32_t hBlank=160,vBlank=23,hFront=48,hSync=32,vFront=3,vSync=6;
        uint64_t clock=(uint64_t)(width+hBlank)*(height+vBlank)*hz/10000;if(clock>0xffff)clock=0xffff;
        uint8_t *d=edid+54;
        d[0]=(uint8_t)clock;d[1]=(uint8_t)(clock>>8);
        d[2]=(uint8_t)width;d[3]=(uint8_t)hBlank;d[4]=(uint8_t)(((width>>8)&0xf)<<4|((hBlank>>8)&0xf));
        d[5]=(uint8_t)height;d[6]=(uint8_t)vBlank;d[7]=(uint8_t)(((height>>8)&0xf)<<4|((vBlank>>8)&0xf));
        d[8]=(uint8_t)hFront;d[9]=(uint8_t)hSync;d[10]=(uint8_t)((vFront&0xf)<<4|(vSync&0xf));d[11]=0;
        d[12]=(uint8_t)widthMm;d[13]=(uint8_t)heightMm;d[14]=(uint8_t)(((widthMm>>8)&0xf)<<4|((heightMm>>8)&0xf));
        d[17]=0x1a;                            // digital separate sync, h- v+ (CVT reduced blanking)
        static const uint8_t name[18]={0,0,0,0xfc,0,'U','n','i','X','N','U','\n',' ',' ',' ',' ',' ',' '};
        memcpy(edid+72,name,18);
        for(unsigned at=90;at<126;at+=18)edid[at+3]=0x10;   // dummy descriptors
        edid[126]=1;
        uint8_t *x=edid+128;
        x[0]=0x70;x[1]=0x20;x[2]=19;x[3]=0;x[4]=0;   // DisplayID 2.0 section: 19 bytes of data blocks
        x[5]=0x29;x[6]=0;x[7]=16;containerID(x+8);
        unsigned sum=0;for(unsigned i=1;i<24;++i)sum+=x[i];x[24]=(uint8_t)(0x100-(sum&0xff));
        for(unsigned block=0;block<2;++block) {
            unsigned total=0;for(unsigned i=0;i<127;++i)total+=edid[block*128+i];edid[block*128+127]=(uint8_t)(0x100-(total&0xff));
        }
        // The display's UUID, read by QuartzCore's IOMFB display (IOMobileFramebufferCopyProperty "IOMFBUUID", a string) before it makes
        // one up. WindowServer ties a touch screen to the display whose UUID is the digitizer's "displayUUID" property
        // (WSHIDDisplayEventListener::handle_digitizer_added; macOS run41: "no usable displayUUID property; treating as no digitizer
        // added"), so the framebuffer gives the one the touch device publishes: the container UUID.
        {
            uint8_t u[16];containerID(u);char text[37];
            snprintf(text,sizeof(text),"%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",u[0],u[1],u[2],u[3],u[4],u[5],u[6],u[7],
                     u[8],u[9],u[10],u[11],u[12],u[13],u[14],u[15]);
            setProperty("IOMFBUUID",text);
        }
        OSData *data=OSData::withBytes(edid,sizeof(edid));
        if(!data)return;
        setProperty("NativeDisplayEDID",data);   // kept for the worker below, which attaches the display object
        data->release();
        retain();
        thread_t thread=nullptr;
        if(kernel_thread_start(attachDisplayObject,this,&thread)==KERN_SUCCESS)thread_deallocate(thread);
        else release();
    }
    // The IODisplay class is IOGraphicsFamily's, loaded here if nothing has loaded it yet (outside the framebuffer's start).
    static void attachDisplayObject(void *context,wait_result_t) {
        NativeLegacyDisplay *self=static_cast<NativeLegacyDisplay *>(context);
        const OSReturn loaded=OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
        OSObject *object=(loaded==kOSReturnSuccess || loaded==kOSKextReturnStartStopError)?OSMetaClass::allocClassWithName("IODisplay"):nullptr;
        IOService *display=OSDynamicCast(IOService,object);
        OSData *edid=OSDynamicCast(OSData,self->getProperty("NativeDisplayEDID"));
        bool attached=false;
        if(display && edid && display->init()) {
            const uint8_t *bytes=static_cast<const uint8_t *>(edid->getBytesNoCopy());
            display->setProperty("IODisplayEDID",edid);
            display->setProperty("DisplayVendorID",(unsigned long long)(bytes[8]<<8|bytes[9]),32);
            display->setProperty("DisplayProductID",(unsigned long long)(bytes[10]|bytes[11]<<8),32);
            display->setName("NativeDisplay");
            attached=display->attach(self);
        }
        IOLog("NativeLegacyDisplay: display object %s (kext %d)\n",attached?"attached":"not attached",(int)loaded);
        OSSafeReleaseNULL(object);
        self->release();
        thread_terminate(current_thread());
    }
    // Family slots whose IOMobileFramebufferLegacy code answers kIOReturnUnsupported and that macOS's display clients call to bring
    // the display up, implemented as the virtual-machine display does. The mode is the one color and timing element published
    // above; the active size stays the GOP mode the backend scans out.
    uint32_t colorRemapMode = 0;
    IOReturn setDigitalOutMode(uint32_t colorID,uint32_t timingID) override {
        if(colorID!=kDisplayColorID || timingID!=kDisplayTimingID)return kIOReturnBadArgument;
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        setProperty("DisplayWidth",width,32);setProperty("DisplayHeight",height,32);setProperty("DPTimingModeId",timingID,32);
        return kIOReturnSuccess;
    }
    IOReturn setDisplayDevice(uint32_t) override {return kIOReturnSuccess;}
    // No gamma hardware: the scanout is the surface as given. The family's get_gamma_table keeps answering unsupported.
    IOReturn setGammaTable(void *) override {return kIOReturnSuccess;}
    IOReturn setColorRemapMode(uint32_t mode) override {colorRemapMode=mode;return kIOReturnSuccess;}
    IOReturn getColorRemapMode(uint32_t *mode) override {if(!mode)return kIOReturnBadArgument;*mode=colorRemapMode;return kIOReturnSuccess;}
    // No color matrix hardware either; the compositor's matrix is accepted, as the virtual-machine display accepts it.
    IOReturn swapSetColorMatrix(void *,uint32_t,uint32_t) override {return kIOReturnSuccess;}
#endif
    // bh-439: probe-thread entry that lets our own transfer/retire path run on a validated swap.
    // The original state setter updates the requested word and runs its
    // display callback. Use the work-loop gate, as with ordinary IOKit actions.
    bool probeRequestDisplayState() {
        IOWorkLoop *loop = getWorkLoop();
        if (!loop)
            return false;
        return loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *display = static_cast<NativeLegacyDisplay *>(owner);
            OriginalLegacyStateRequest request = {0, 1, 1, 0, 1, {}};
            const int result = display->applyStateRequest(&request, false);
            kprintf("XGPU SWSTATE requested=1 result=0x%x\n", result);
            xyProbeSwapFlag(false);
            return result;
        }, this) == kIOReturnSuccess;
    }

    void probeKick() { kickSwapQueue(); }
    // bh-472: dump the family's swap/notification state after a presentation stall.
    void stallReport(unsigned n,unsigned stalledMs);

// bh-441: three source and three scanout pixels of the first frames, for the boot log. A frame that
// reaches the scanout all-zero says the compositor's surface was blank; content in the surface but a
// black scanout points at the copy instead.
void sampleFrame(const void *source,const void *scanout,uint64_t sourceLength,uint64_t sourceStride,
                 uint64_t scanoutLength,uint64_t scanoutStride,uint32_t width,uint32_t height,bool half) {
    static uint32_t samples;
    if(samples>=8||!source||!scanout||width<2||height<2)return;
    ++samples;
    const uint64_t pixelBytes=half?8u:4u;
    const uint64_t srcCentre=((uint64_t)(height/2))*sourceStride+((uint64_t)(width/2))*pixelBytes;
    const uint64_t srcLast=((uint64_t)(height-1))*sourceStride+((uint64_t)(width-1))*pixelBytes;
    const uint64_t dstCentre=((uint64_t)(height/2))*scanoutStride+((uint64_t)(width/2))*4u;
    const uint64_t dstLast=((uint64_t)(height-1))*scanoutStride+((uint64_t)(width-1))*4u;
    uint32_t s[3]={},d[3]={};
    const volatile uint32_t *src=reinterpret_cast<const volatile uint32_t *>(source);
    const volatile uint32_t *dst=reinterpret_cast<const volatile uint32_t *>(scanout);
    if(sourceLength>=4u)s[0]=src[0];
    if(srcCentre+4u<=sourceLength)s[1]=src[srcCentre/4u];
    if(srcLast+4u<=sourceLength)s[2]=src[srcLast/4u];
    if(scanoutLength>=4u)d[0]=dst[0];
    if(dstCentre+4u<=scanoutLength)d[1]=dst[dstCentre/4u];
    if(dstLast+4u<=scanoutLength)d[2]=dst[dstLast/4u];
    kprintf("XGPU PIX fmt=%u s=%08x,%08x,%08x d=%08x,%08x,%08x\n",
        half?1u:0u,s[0],s[1],s[2],d[0],d[1],d[2]);
}
    // bh-440: the swap verification path (family verify_swap 0xa28f000) calls these unnamed
    // slots. slot 314 must return nonzero and slot 368 must return 0 for verification to pass, so
    // both keep the stock semantics; the layer hook is forwarded to the original implementation.
    int slot314(void *swap) override {
        xyTrace("slot314");
        if(++xySlotTrace<=12)kprintf("XGPU S314 swap=%p ret 1\n", swap);
        return 1;
    }
    int slot368(void *swap,unsigned layer) override {
        if(layer<4u){xyTrace("slot368");if(++xySlotEnter<=16u)kprintf("XGPU S368 enter swap=%p layer=%u\n",swap,layer);}
        const int result=IOMobileFramebufferLegacy::slot368(swap,layer);
        if(layer<4u&&++xySlotTrace<=12)kprintf("XGPU S368 ret swap=%p layer=%u r=%d\n",swap,layer,result);
        return result;
    }
#define LEAF(n) __attribute__((noreturn,noinline)) void opaque##n() override { native_legacy_backend_guard(n,this,__builtin_return_address(0)); }
    NATIVE_LEGACY_LEAVES(LEAF)
#undef LEAF
};
OSDefineMetaClassAndStructors(NativeLegacyDisplay,IOMobileFramebufferLegacy)

static void xyKickWorkerEntry(void *context, wait_result_t)
{
    auto &worker = *static_cast<XyKickWorker *>(context);
    // Compare with the initial sequence even if a kick arrived before startup.
    uint32_t processed = 0;
    for (;;) {
        IOLockLock(worker.lock);
        while (worker.kickSeq == processed)
            IOLockSleep(worker.lock, &worker.kickSeq, THREAD_UNINT);
        auto *display = worker.display;
        processed = worker.kickSeq;
        if (display)
            display->retain();
        IOLockUnlock(worker.lock);

        // Signal and detach can hold the display gate while taking the lock.
        if (display) {
            if (IOWorkLoop *loop = display->getWorkLoop())
                loop->runAction(&NativeLegacyDisplay::kickWorkerAction, display);
            display->release();
        }
    }
}

static bool xyAttachKickWorker(NativeLegacyDisplay *display)
{
    auto &worker = xyKickWorker;
    if (!__atomic_exchange_n(&worker.initTried, true, __ATOMIC_RELAXED)) {
        worker.lock = IOLockAlloc();
        if (!worker.lock)
            return false;
        thread_t thread = THREAD_NULL;
        // [24B119-W50-KICK-PRIO]
        if (kernel_thread_start_priority(&xyKickWorkerEntry, &worker, 92u, &thread) != KERN_SUCCESS) {
            IOLockFree(worker.lock);
            worker.lock = nullptr;
            return false;
        }
        thread_deallocate(thread);
        // Publish the lock to callers on other work loops after startup succeeds.
        __atomic_store_n(&worker.started, true, __ATOMIC_RELEASE);
    }
    if (!__atomic_load_n(&worker.started, __ATOMIC_ACQUIRE))
        return false;
    IOLockLock(worker.lock);
    const bool available = !worker.display || worker.display == display;
    if (available)
        worker.display = display;
    IOLockUnlock(worker.lock);
    return available;
}

static void xyDetachKickWorker(NativeLegacyDisplay *display)
{
    auto &worker = xyKickWorker;
    if (!__atomic_load_n(&worker.started, __ATOMIC_ACQUIRE))
        return;
    IOLockLock(worker.lock);
    if (worker.display == display)
        worker.display = nullptr;
    IOLockUnlock(worker.lock);
}

static bool xySignalKickWorker(NativeLegacyDisplay *display)
{
    auto &worker = xyKickWorker;
    if (!__atomic_load_n(&worker.started, __ATOMIC_ACQUIRE))
        return false;
    IOLockLock(worker.lock);
    const bool attached = worker.display == display;
    if (attached) {
        ++worker.kickSeq;
        IOLockWakeup(worker.lock, &worker.kickSeq, true);
    }
    IOLockUnlock(worker.lock);
    return attached;
}

extern "C" void native_legacy_queue_report(void);
// bh-472: stall detector. Once a swap has been accepted, if neither a kick nor a validation has
// happened for 4 s the compositor has stopped presenting; dump the family's swap/notification
// state (at most 8 times, at least 8 s apart) so the boot log shows why it stopped.
static uint32_t xyStallKicks,xyStallValidated,xyStallPrints;
static uint64_t xyStallLastProgress,xyStallLastPrint;
void NativeLegacyDisplay::stallReport(unsigned n,unsigned stalledMs)
{
    const unsigned char *self=reinterpret_cast<const unsigned char *>(this);
    uint64_t current=0,head=0,tail=0;
    memcpy(&current,self+6720,8);memcpy(&head,self+6728,8);memcpy(&tail,self+6736,8);
    const OriginalLegacySwapRequest *pending=pendingSwapRequest();
    kprintf("XGPU STALL n=%u stalled=%ums kicks=%u val=%u copy=%u retire=%u pend=%p cur=%llx head=%llx tail=%llx\n",
        n,stalledMs,native_legacy_swapstat[1],native_legacy_swapstat[0],native_legacy_swapstat[7],
        native_legacy_swapstat[11],pending,(unsigned long long)current,
        (unsigned long long)head,(unsigned long long)tail);
    kprintf("XGPU STALL2 trans=%u gpuReq=%p gpuRet=%u direct=%u early=%llu/%llu timeouts=%llu fc=%u ff=%u kickok=%u\n",
        transferred?1u:0u,gpuRequest,gpuRetired?1u:0u,directOn?1u:0u,
        (unsigned long long)native_legacy_early_retires,(unsigned long long)native_legacy_early_failures,
        (unsigned long long)native_legacy_swap_timeouts,native_legacy_formats[6],
        native_legacy_formats[8],xyKickCalls);
    kprintf("XGPU STALL3 ss=%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x\n",
        native_legacy_swapstat[0],native_legacy_swapstat[1],native_legacy_swapstat[2],
        native_legacy_swapstat[3],native_legacy_swapstat[4],native_legacy_swapstat[5],
        native_legacy_swapstat[6],native_legacy_swapstat[7],native_legacy_swapstat[8],
        native_legacy_swapstat[9],native_legacy_swapstat[10],native_legacy_swapstat[11],
        native_legacy_swapstat[12],native_legacy_swapstat[13],native_legacy_swapstat[14],
        native_legacy_swapstat[15]);
    kprintf("XGPU STALL5 ninj=%u/%u/%u\n",ninjMode,ninjStarted,ninjSent);
    kprintf("XGPU STALL4 fmt=%x,%x,%x,%x,%x,%x,%x,%x ccr=%u args=%llx,%llx,%llx,%llx st=%x\n",
        native_legacy_formats[0],native_legacy_formats[1],native_legacy_formats[2],
        native_legacy_formats[3],native_legacy_formats[4],native_legacy_formats[5],
        native_legacy_formats[6],native_legacy_formats[7],xyCcrCalls,
        (unsigned long long)xyCcrArgs[0],(unsigned long long)xyCcrArgs[1],
        (unsigned long long)xyCcrArgs[2],(unsigned long long)xyCcrArgs[3],xyCcrStatus);
    native_legacy_queue_report();
}
extern "C" void native_legacy_diag_stall(void)
{
    if(!xyDisplayObject)return;
    const uint32_t kicks=native_legacy_swapstat[1],validated=native_legacy_swapstat[0];
    const uint64_t now=mach_absolute_time();
    if(kicks!=xyStallKicks||validated!=xyStallValidated) {
        xyStallKicks=kicks;xyStallValidated=validated;xyStallLastProgress=now;return;
    }
    if(!validated||xyStallPrints>=8u)return;
    uint64_t since=0;absolutetime_to_nanoseconds(now-xyStallLastProgress,&since);
    if(since<4000000000ull)return;
    if(xyStallLastPrint) {
        uint64_t gap=0;absolutetime_to_nanoseconds(now-xyStallLastPrint,&gap);
        if(gap<8000000000ull)return;
    }
    xyStallLastPrint=now;++xyStallPrints;
    NativeLegacyDisplay *display=static_cast<NativeLegacyDisplay *>((void *)(uintptr_t)xyDisplayObject);
    display->stallReport(xyStallPrints,(unsigned)(since/1000000ull));
    display->requestNotifyInjection();
}
extern "C" void native_legacy_probe_kick(void)
{
    if (!xyDisplayObject)
        return;
    unsigned mode = 0, kick = 0;
    PE_parse_boot_argn("xysw", &mode, sizeof(mode));
    PE_parse_boot_argn("xykick", &kick, sizeof(kick));
    unsigned delaySeconds = 0;
    if (PE_parse_boot_argn("xy-swap-seconds", &delaySeconds, sizeof(delaySeconds)) && delaySeconds) {
        uint64_t now = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &now);
        if (now / 1000000000ull < delaySeconds)
            return;
    }
    if (mode == 3u && !xyKickArmed) {
        xyKickArmed = true;
        xyProbeSwapFlag(true);
    }
    if (mode == 4u && !xyKickArmed) {
        auto *display = reinterpret_cast<NativeLegacyDisplay *>(xyDisplayObject);
        xyKickArmed = display->probeRequestDisplayState();
    }
    if (kick && xyKickPending) {
        xyKickPending = 0;
        NativeLegacyDisplay *display = (NativeLegacyDisplay *)(uintptr_t)xyDisplayObject;
        kprintf("XGPU PROBE kick\\n");
        display->probeKick();
    }
}
extern "C" void native_legacy_direct_snapshot(void)
{
    IOLock *lock = __atomic_load_n(&gSnapshotLock, __ATOMIC_ACQUIRE);
    if (!lock)
        return;
    IOLockLock(lock);
    if (NativeLegacyDisplay *display = __atomic_load_n(&gDirectDisplay, __ATOMIC_ACQUIRE))
        display->snapshotLocked();
    IOLockUnlock(lock);
}
IOService *native_legacy_display_allocate(void) {return new NativeLegacyDisplay;}
extern "C" void native_legacy_gpu_complete(void *display,int status) {if(display)static_cast<NativeLegacyDisplay *>(display)->gpuComplete(status);}

extern "C" volatile uint32_t native_legacy_swap_accepted_count;
extern "C" void native_legacy_power_snapshot(uint32_t out[8])
{
    out[0]=native_legacy_swap_accepted_count;
    out[1]=native_legacy_swapstat[8];
    out[2]=native_legacy_swapstat[7];
    out[3]=native_legacy_swapstat[11];
    out[4]=xyDisplayObject?*(volatile uint32_t *)((unsigned char *)(uintptr_t)xyDisplayObject+0x1c0c):0xdeadbeefu;
    out[5]=xyVscDeliveries;
    out[6]=xyVscWantMask;
    out[7]=xyStateCalls;
}

extern "C" uintptr_t native_legacy_visible_gop(void)
{
    return __atomic_load_n(&xyVisibleGop, __ATOMIC_ACQUIRE);
}

extern "C" bool native_legacy_sample_presented(uint32_t *pixels, unsigned scale)
{
    if (!xyDisplayObject || !pixels ||
        (scale != 1u && scale != 2u && scale != 4u && scale != 8u))
        return false;
    auto *display = reinterpret_cast<NativeLegacyDisplay *>(xyDisplayObject);
    return display->samplePresentedFrame(pixels, scale) == kIOReturnSuccess;
}

extern "C" void native_legacy_print_presentation_state()
{
    if (xyDisplayObject)
        reinterpret_cast<NativeLegacyDisplay *>(xyDisplayObject)->printPresentationState();
}

extern "C" bool native_legacy_cadence_phase(unsigned phase)
{
    auto *display = reinterpret_cast<NativeLegacyDisplay *>(xyDisplayObject);
    return display && display->setCadencePhase(phase);
}

extern "C" void native_legacy_drr_wake(void)
{
    if (!xyDisplayObject)
        return;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const uint64_t nowMs = ns / 1000000ull;
    xyExtendAnimUntil(nowMs + 750ull);
    xyInhibitPsciRetention(384000ULL); // 20 ms at 19.2 MHz
    if (__atomic_load_n(&xyDrrCurrentHz, __ATOMIC_ACQUIRE) >= 120u)
        return;
    auto *display = reinterpret_cast<NativeLegacyDisplay *>(xyDisplayObject);
    if (IOWorkLoop *loop = display->getWorkLoop()) {
        loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            static_cast<NativeLegacyDisplay *>(owner)->drrNoteActivity(true);
            return kIOReturnSuccess;
        }, display);
    }
}

static void xySchedWakeHandler(uint32_t hint_id, uint32_t dur_ms)
{
    if (hint_id < 1u || hint_id > 5u || !__atomic_load_n(&xy_sched_profile, __ATOMIC_ACQUIRE))
        return;
    const uint32_t hold = dur_ms < 1500u ? dur_ms : 1500u;
    xyExtendAnimUntil(xy_sched_now_ms() + hold);
    native_legacy_drr_wake();
    if (xuanyuan_cpufreq_wake) xuanyuan_cpufreq_wake();
    if (adreno830_dcvs_submit) adreno830_dcvs_submit();
}

extern "C" uint32_t native_legacy_anim_read(void *out, uint32_t max_bytes)
{
    if (!out || max_bytes < sizeof(XyAnimFrame) || !xyAnimRing) return 0;
    const uint32_t head = __atomic_load_n(&xyAnimWriteSeq, __ATOMIC_ACQUIRE);
    if (!head) return 0;
    const uint32_t max_entries = max_bytes / sizeof(XyAnimFrame);
    uint32_t count = head < kXyAnimCap ? head : kXyAnimCap;
    if (count > max_entries) count = max_entries;
    const uint32_t start = head - count;
    auto *dst = static_cast<XyAnimFrame *>(out);
    for (uint32_t i = 0; i < count; ++i) {
        dst[i] = xyAnimRing[(start + i) % kXyAnimCap];
    }
    return count * static_cast<uint32_t>(sizeof(XyAnimFrame));
}

extern "C" uint32_t native_legacy_thermal_read(uint32_t *out, uint32_t max_words)
{
    if (!out || max_words < 25u) return 0u;
    for (uint32_t i = 0; i < 12u; ++i)
        out[i] = __atomic_load_n(&xuanyuan_gpu_live_diag[i], __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < 4u; ++i)
        out[12u + i] = __atomic_load_n(&xuanyuan_ufs_live_diag[i], __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < 8u; ++i)
        out[16u + i] = __atomic_load_n(&xuanyuan_batt_diag[i], __ATOMIC_RELAXED);
    out[24] = __atomic_load_n(&xyDrrCurrentHz, __ATOMIC_RELAXED);
    if (max_words < 33u) return 25u;
    // Words 25 through 28 are populated by the sysctl handler.
    for (uint32_t i = 0; i < 4u; ++i) {
        out[25u + i] = 0u;
        out[29u + i] = __atomic_load_n(&xuanyuan_gpu_live_diag[12u + i], __ATOMIC_RELAXED);
    }
    if (max_words < 36u) return 33u;
    uint32_t pHz = 0u, pOk = 0u, pFail = 0u;
    xuanyuan_panel_get_status(&pHz, &pOk, &pFail, nullptr);
    out[33] = (pHz & 0xFFFFu) | ((pOk & 0xFFFFu) << 16);
    out[34] = (pFail & 0xFFFFu) | ((__atomic_load_n(&xyDrrWakes, __ATOMIC_RELAXED) & 0xFFFFu) << 16);
    out[35] = __atomic_load_n(&xySlowFncPrePrepUs, __ATOMIC_RELAXED);
    return 36u;
}
