// SPDX-License-Identifier: BSD-2-Clause-Patent
// iPadOS 27 CoreBrightness backlight service for Xiaomi 15 Ultra (xuanyuan, boot arg xbl=1).
// Impersonates AppleARMPlatform's AppleARMBacklight metaclass on arm64e (preserving IOService ancestry)
// and drives the OLED panel DBV register (MIPI DCS 0x51/0x52) over SM8750 DPU/DSI during TE blanking.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void xuanyuan_backlight27_static_init(void) __asm__("__GLOBAL__sub_I_XuanyuanBacklight27.cpp");
volatile uint32_t xuanyuan_bl_diag[8] = {};
}

namespace {

constexpr uint16_t minLit = 0x0f;
constexpr uint16_t maxSdrLevel = 4095;
constexpr uint32_t nitsUnit = 1u << 16;
constexpr uint32_t minNitsInt = 2;
constexpr uint32_t minNits = minNitsInt * nitsUnit;
constexpr uint32_t secondNits = 1800u * nitsUnit;
constexpr uint16_t secondLevel = 12285;
constexpr uint32_t maxSdrNits = minNits +
    uint64_t(maxSdrLevel - minLit) * (secondNits - minNits) / (secondLevel - minLit);
constexpr unsigned marketingSamples = 33;
constexpr uint32_t marketingNitsAt(unsigned i)
{
    constexpr uint64_t last = marketingSamples - 1;
    const uint64_t ii = uint64_t(i) * uint64_t(i);
    const uint64_t num = 12ull * ii * last + 88ull * ii * uint64_t(i);
    const uint64_t den = 100ull * last * last * last;
    return minNits + uint32_t((uint64_t(maxSdrNits - minNits) * num) / den);
}
constexpr uint32_t midNits = marketingNitsAt((marketingSamples - 1u) / 2u);
constexpr uint32_t maxSdrMilliNits = uint32_t((uint64_t(maxSdrNits) * 1000u) >> 16);
constexpr uint32_t minMilliNits = minNitsInt * 1000u;
constexpr uint32_t stepMs = 32;
constexpr uint32_t kBlankDebounceMs = 500u;
constexpr uint64_t reqPresent = 1ull << 63;

constexpr uint32_t bootFb = 0xfc800000;
constexpr unsigned vig0 = 0x5000, vig1 = 0x7000, ctl0 = 0x16000, intf1 = 0x36000;
constexpr unsigned sourceAddress = 0x14, flush = ctl0 + 0x18;
constexpr unsigned frameCount = intf1 + 0xac, tearIntCount = intf1 + 0x298;
constexpr unsigned tearVsyncConfig = intf1 + 0x288, tearWriteLine = intf1 + 0x2b0, autoRefresh = intf1 + 0x2b4;
constexpr uint32_t externalTeEnable = 1u << 20, autoRefreshEnable = 1u << 31;

constexpr unsigned ctrl = 0x004, status = 0x008, clocks = 0x00c;
constexpr unsigned dmaConfig = 0x03c, dmaLength = 0x04c, dmaConfig1 = 0x390;
constexpr unsigned rxData = 0x06c, triggerConfig = 0x084, trigger = 0x090;
constexpr unsigned interrupts = 0x110, pattern = 0x15c, fifo = 0x17c;
constexpr unsigned rxControl = 0x1d4, fifoReset = 0x1ec;
constexpr uint32_t dmaDone = 1u, btaDone = 1u << 20;
constexpr uint32_t irqStatus = 0x51115501;
constexpr uint32_t softwareTrigger = 4;
constexpr uint32_t dmaTriggerMask = 0x000f000f;
constexpr uint32_t expectedClocks = 0x11110000;
constexpr uint8_t getBrightness = 0x52, setBrightness = 0x51;

uint64_t timeUs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000u;
}

uint16_t levelForNits(int32_t fixedNits)
{
    if (fixedNits <= 0)
        return 0;
    const uint32_t nits = uint32_t(fixedNits);
    if (nits <= minNits)
        return minLit;
    if (nits >= maxSdrNits)
        return maxSdrLevel;
    return uint16_t(minLit + uint64_t(nits - minNits) * (secondLevel - minLit) / (secondNits - minNits));
}

uint16_t levelForScalar(int32_t req)
{
    if (req <= 0)
        return 0;
    if (uint32_t(req) >= maxSdrLevel)
        return maxSdrLevel;
    const uint64_t r = uint64_t(req);
    const uint64_t m = uint64_t(maxSdrLevel);
    const uint64_t rr = r * r;
    const uint64_t num = 12ull * rr * m + 88ull * rr * r;
    const uint64_t den = 100ull * m * m * m;
    const uint16_t lv = uint16_t(minLit + (uint64_t(maxSdrLevel - minLit) * num) / den);
    return lv < minLit ? minLit : lv;
}

uint32_t milliNitsForLevel(uint16_t level)
{
    if (level == 0)
        return 0;
    if (level <= minLit)
        return minMilliNits;
    const uint64_t nits16 = minNits + uint64_t(level - minLit) * (secondNits - minNits) / (secondLevel - minLit);
    return uint32_t((nits16 * 1000u) >> 16);
}

bool branchOn(uint32_t value)
{
    constexpr uint32_t enable = 1, hwGate = 2, clockOff = 1u << 31;
    return value != UINT32_MAX && (value & enable) && (!(value & clockOff) || (value & hwGate));
}

class Aperture {
    IOMemoryDescriptor *descriptor = nullptr;
    IOMemoryMap *mapping = nullptr;
    unsigned length = 0;
    bool writable = false;

    bool contains(unsigned offset) const {
        return mapping && !(offset & 3u) && offset <= length - sizeof(uint32_t);
    }

public:
    Aperture(uint64_t physical, unsigned bytes, bool write) : length(bytes), writable(write) {
        descriptor = IOMemoryDescriptor::withPhysicalAddress(
            physical, bytes, write ? kIODirectionInOut : kIODirectionIn);
        if (descriptor) {
            mapping = descriptor->map(kIOMapInhibitCache | (write ? 0 : kIOMapReadOnly));
        }
    }
    ~Aperture() {
        if (mapping)
            mapping->release();
        if (descriptor)
            descriptor->release();
    }
    Aperture(const Aperture &) = delete;
    Aperture &operator=(const Aperture &) = delete;

    bool ok() const { return mapping != nullptr; }

    uint32_t read(unsigned offset) const {
        if (!contains(offset))
            return UINT32_MAX;
        const auto *reg = reinterpret_cast<const volatile uint32_t *>(mapping->getVirtualAddress() + offset);
        const uint32_t value = *reg;
        __asm__ volatile("dsb sy" ::: "memory");
        return value;
    }

    void write(unsigned offset, uint32_t value) const {
        if (!writable || !contains(offset))
            return;
        auto *reg = reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress() + offset);
        *reg = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

struct PanelMMIO {
    Aperture *gccDisp = nullptr;
    Aperture *dispcc = nullptr;
    Aperture *dispAhb = nullptr;
    Aperture *dpu = nullptr;
    Aperture *dsi = nullptr;
    bool initialized = false;
    bool mappedOk = false;

    bool initOnce() {
        if (initialized)
            return mappedOk;
        initialized = true;
        gccDisp = new Aperture(0x00127000, 0x1000, false);
        dispcc = new Aperture(0x0af00000, 0x10000, false);
        dispAhb = new Aperture(0x0af08000, 0x1000, true);
        dpu = new Aperture(0x0ae00000, 0x38000, true);
        dsi = new Aperture(0x0ae94000, 0x1000, true);
        mappedOk = gccDisp && dispcc && dispAhb && dpu && dsi &&
            gccDisp->ok() && dispcc->ok() && dispAhb->ok() && dpu->ok() && dsi->ok();
        return mappedOk;
    }
};

PanelMMIO g_mmio;

bool scanoutAtSplashBuffer(const Aperture &dpu)
{
    const uint32_t front = dpu.read(vig0 + sourceAddress);
    return dpu.read(flush) == 0 && (front == bootFb || front == 0xfda00000u) &&
        dpu.read(vig1 + sourceAddress) == front;
}

class DesktopAhbVote {
    const Aperture &gccDisp;
    const Aperture &dispcc;
    const Aperture &dispAhb;
    bool borrowed = false;

    bool setAhb(bool enabled) const {
        constexpr unsigned cbcr = 0xb0;
        const uint32_t current = dispAhb.read(cbcr);
        if (current == UINT32_MAX || (current & 2u))
            return false;
        const uint32_t next = (current & ~1u) | uint32_t(enabled);
        if (next != current)
            dispAhb.write(cbcr, next);
        return true;
    }

public:
    DesktopAhbVote(const PanelMMIO &m)
        : gccDisp(*m.gccDisp), dispcc(*m.dispcc), dispAhb(*m.dispAhb) {}

    bool acquire() {
        const auto gdsc = dispcc.read(0x9000);
        if (gdsc == UINT32_MAX || !(gdsc & (1u << 31)) || !branchOn(gccDisp.read(4)) ||
            !branchOn(dispcc.read(0x8010)))
            return false;
        const auto saved = dispAhb.read(0xb0);
        if (branchOn(saved))
            return true;
        if (saved != 0x88000000u || !setAhb(true))
            return false;
        borrowed = true;
        for (unsigned wait = 0; wait < 1000; wait += 5) {
            if (branchOn(dispAhb.read(0xb0)))
                return true;
            IODelay(5);
        }
        return false;
    }

    ~DesktopAhbVote() {
        if (borrowed)
            setAhb(false);
    }
};

// Panel power and the saved registers are all protected by g_panelLock.
IOLock *g_panelLock = nullptr;
bool g_panelBlanked = false;
bool g_arHeldPaused = false;
bool g_panelWakePending = false;
uint32_t g_heldSavedTe = 0;
uint32_t g_heldSavedRefresh = 0;
uint8_t g_lastMode0A = 0;
uint32_t g_blankCount = 0, g_unblankCount = 0, g_blankErrors = 0;
bool g_drrRefreshUncertain = false;

volatile uint32_t g_drrReqHz = 120u;
volatile uint32_t g_drrDeferredBlank = 0u;
volatile uint32_t g_drrPanelHz = 120u;
volatile uint32_t g_drrPanelOk = 0u;
volatile uint32_t g_drrPanelFail = 0u;
volatile uint32_t g_drrFailStep = 0u, g_drrFailD0 = 0u, g_drrFailD1 = 0u;
volatile uint32_t g_blFailStep = 0u, g_blFailD0 = 0u, g_blFailD1 = 0u;

// Updated and sampled under g_panelLock.
uint32_t g_drainTimeouts = 0, g_resumeTimeouts = 0, g_wakeFrames = 0;
uint32_t g_prePauseTimeouts = 0, g_restoreTimeouts = 0;
uint32_t g_alignedStops = 0, g_waitedStops = 0, g_wakeSettled = 0;

// DSI 0x00c is FIFO status. Keep all sticky error bits untouched.
constexpr uint32_t fifoUnderflowMask = 0x88880080u;
uint32_t g_fifoPre = 0, g_fifoArm = 0, g_fifoScan = 0, g_fifoSeen = 0;
uint32_t g_flipMaxQueueUs = 0, g_flipSlowCount = 0, g_flipOneShots = 0, g_flipForceUs = 0;
uint32_t g_teInit = 0, g_dupeWake = 0, g_flipWake = 0, g_wakeStop = 0;
uint32_t g_teBefore = 0, g_teArm = 0, g_teGuarded = 0, g_teMiss = 0, g_firstBadStop = 0;
uint32_t g_teTicks = 0, g_teWaitUs = 0, g_wakeCleanScans = 0;

class CommandWindow {
    const Aperture &host;
    const Aperture &dpu;
    uint32_t savedTe = 0;
    uint32_t savedRefresh = 0;
    bool engaged = false;

    bool linkIdle() const {
        const uint32_t clock = host.read(clocks);
        return clock != UINT32_MAX && (clock & expectedClocks) == expectedClocks &&
            host.read(status) == 0u && host.read(pattern) == 0u;
    }

    bool atFrameBoundary() const {
        const uint32_t ptr = dpu.read(tearWriteLine);
        const uint32_t line = ptr & 0xffffu;
        return ptr != UINT32_MAX && (line == 0u || line >= 3200u) && linkIdle();
    }

    bool setRefresh(bool pause) const {
        if (pause) {
            dpu.write(autoRefresh, savedRefresh & ~autoRefreshEnable);
            // Leave TE connected until the last accepted scan has drained.
            // A cleared CTL flush by itself does not mean DSI is idle.
            if (dpu.read(autoRefresh) & autoRefreshEnable)
                return false;
            const uint64_t drainEnd = timeUs() + 40000u;
            for (;;) {
                const uint32_t frame = dpu.read(frameCount);
                if (frame != UINT32_MAX && atFrameBoundary()) {
                    IODelay(30);
                    if (frame == dpu.read(frameCount) && atFrameBoundary())
                        break;
                }
                if (timeUs() >= drainEnd) {
                    ++g_drainTimeouts;
                    return false;
                }
                IOSleep(1);
            }
            dpu.write(tearVsyncConfig, savedTe & ~externalTeEnable);
            if ((dpu.read(tearVsyncConfig) & externalTeEnable) ||
                (dpu.read(autoRefresh) & autoRefreshEnable))
                return false;
            const uint64_t deadline = timeUs() + 40000u;
            uint32_t frame = UINT32_MAX;
            do {
                const uint32_t pointer = dpu.read(tearWriteLine);
                const uint32_t now = dpu.read(frameCount);
                const uint32_t line = pointer & 0xffffu;
                if (pointer != UINT32_MAX && now != UINT32_MAX && now == frame &&
                    (line == 0 || line >= 3200u) && scanoutAtSplashBuffer(dpu))
                    return true;
                frame = now;
                IODelay(50);
            } while (timeUs() < deadline);
            return false;
        }
        const bool wake = g_arHeldPaused && (savedTe & externalTeEnable) &&
                          (savedRefresh & autoRefreshEnable);
        if (wake) {
            g_fifoPre = host.read(clocks);
            g_fifoSeen |= g_fifoPre & fifoUnderflowMask;
        }
        dpu.write(tearVsyncConfig, savedTe);
        IODelay(10);
        if (wake) {
            // At 120 Hz leave two full TE periods for display-on and
            // resynchronization before enabling the first automatic DMA.
            // Some INTF revisions gate frameCount while AR is paused.
            const uint64_t start = timeUs();
            const uint32_t base = dpu.read(frameCount);
            g_teBefore = dpu.read(tearIntCount);
            IOSleep(17);
            g_teTicks = dpu.read(frameCount) - base;
            g_teWaitUs = uint32_t(timeUs() - start);
            g_fifoArm = host.read(clocks);
            g_fifoSeen |= g_fifoArm & fifoUnderflowMask;
            g_fifoScan = 0;
            g_wakeCleanScans = 0;
        }
        // INTF_TEAR_INT_COUNT_VAL tracks the read pointer independently
        // of the write counter. Avoid arming AR at the tail of a scan.
        if ((savedTe & externalTeEnable) && (savedRefresh & autoRefreshEnable) &&
            __atomic_load_n(&g_drrPanelHz, __ATOMIC_ACQUIRE) == 120u) {
            // The inherited TE interval starts at VSYNC_INIT_VAL (not at line zero).
            g_teInit = dpu.read(intf1 + 0x294) & 0xffffu;
            auto lineFromTe = [](uint32_t count) -> uint32_t {
                return ((count & 0xffffu) - g_teInit) & 0xffffu;
            };
            uint32_t phase = dpu.read(tearIntCount);
            if (phase != UINT32_MAX && (wake || lineFromTe(phase) >= 3000u)) {
                const uint64_t limit = timeUs() + (wake ? 11000u : 1100u);
                const uint32_t initial = phase;
                do {
                    if (wake) IOSleep(1);
                    else IODelay(40);
                    phase = dpu.read(tearIntCount);
                    if (phase == UINT32_MAX) break;
                    if (((phase ^ initial) >> 16 || (phase & 0xffffu) < (initial & 0xffffu)) &&
                        lineFromTe(phase) < 2800u) break;
                } while (timeUs() < limit);
                ++g_teGuarded;
                if (phase == UINT32_MAX || lineFromTe(phase) >= 2800u) ++g_teMiss;
            }
            if (wake) g_teArm = phase;
        }
        dpu.write(autoRefresh, savedRefresh);
        return dpu.read(autoRefresh) == savedRefresh && dpu.read(tearVsyncConfig) == savedTe;
    }

public:
    bool keepPaused = false;

    CommandWindow(const Aperture &dsi, const Aperture &mdp)
        : host(dsi), dpu(mdp),
          savedTe(g_arHeldPaused ? g_heldSavedTe : dpu.read(tearVsyncConfig)),
          savedRefresh(g_arHeldPaused ? g_heldSavedRefresh : dpu.read(autoRefresh)) {}

    ~CommandWindow() {
        if (engaged && !keepPaused)
            (void)restoreRefresh();
    }

    void holdRefreshPaused() {
        if (!g_arHeldPaused) {
            g_heldSavedTe = savedTe;
            g_heldSavedRefresh = savedRefresh;
        }
        keepPaused = true;
        g_arHeldPaused = true;
    }

    bool restoreRefresh() {
        const uint64_t deadline = timeUs() + 5000u;
        while (!linkIdle() && timeUs() < deadline)
            IODelay(10);
        IODelay(100);
        const bool idle = linkIdle();
        if (!idle)
            ++g_restoreTimeouts;
        const bool waking = g_arHeldPaused;
        const uint32_t before = dpu.read(frameCount);
        // Always restore the borrowed registers, including on timeout.
        if (!setRefresh(false))
            return false;
        engaged = false;
        g_arHeldPaused = false;
        if (!waking)
            return idle;
        // A register echo is insufficient. Observe scanout followed by idle
        // before letting the next brightness or LTPO request acquire the panel.
        // Sample three successive scan-to-idle transitions under the flip lock.
        const uint64_t wakeEnd = timeUs() + 100000u;
        uint32_t observed = before;
        uint32_t complete = 0;
        bool scanning = false;
        do {
            const uint32_t ptr = dpu.read(tearWriteLine);
            const uint32_t line = ptr & 0xffffu;
            const uint32_t frame = dpu.read(frameCount);
            const uint32_t fifoNow = host.read(clocks);
            g_fifoScan |= fifoNow & fifoUnderflowMask;
            g_fifoSeen |= fifoNow & fifoUnderflowMask;
            if (ptr != UINT32_MAX && line > 0 && line < 3200u)
                scanning = true;
            if (scanning && before != UINT32_MAX && frame != UINT32_MAX &&
                frame != observed && atFrameBoundary()) {
                if (!g_fifoScan) ++g_wakeCleanScans;
                if (++complete == 3u) {
                    ++g_wakeSettled;
                    ++g_wakeFrames;
                    return idle;
                }
                observed = frame;
                scanning = false;
            }
            if (line >= 2800u && line < 3200u)
                IODelay(65);
            else
                IOSleep(1);
        } while (timeUs() < wakeEnd);
        ++g_resumeTimeouts;
        return false;
    }

    bool begin() {
        if (savedTe == UINT32_MAX || savedRefresh == UINT32_MAX)
            return false;
        if (!g_arHeldPaused) {
            // CTL_FLUSH can already be clear while a split-pipe frame is
            // still feeding DSI. Stop AR only at a confirmed idle boundary.
            bool waited = false;
            const unsigned hz = __atomic_load_n(&g_drrPanelHz, __ATOMIC_ACQUIRE);
            const uint64_t pollDeadline = timeUs() + (hz < 60u ? 150000u : 50000u);
            while (true) {
                const uint32_t sticky = host.read(clocks) & fifoUnderflowMask;
                if (sticky && !g_firstBadStop) g_firstBadStop = g_alignedStops + 1u;
                g_fifoSeen |= sticky;
                const uint32_t activePattern = host.read(pattern);
                if (activePattern == UINT32_MAX)
                    return false;
                if (activePattern == 0u && scanoutAtSplashBuffer(dpu) && atFrameBoundary()) {
                    const uint32_t frame = dpu.read(frameCount);
                    IODelay(12);
                    if (frame != UINT32_MAX && frame == dpu.read(frameCount) &&
                        scanoutAtSplashBuffer(dpu) && atFrameBoundary()) {
                        ++g_alignedStops;
                        if (waited) ++g_waitedStops;
                        break;
                    }
                }
                waited = true;
                if (timeUs() >= pollDeadline) {
                    ++g_prePauseTimeouts;
                    return false;
                }
                const uint32_t line = dpu.read(tearWriteLine) & 0xffffu;
                if (line >= 2700u && line <= 3200u && activePattern == 0u)
                    IODelay(50);
                else
                    IOSleep(1);
            }
            engaged = true;
            if (!setRefresh(true))
                return false;
        }
        const uint64_t deadline = timeUs() + 5000u;
        do {
            const uint32_t busy = host.read(status);
            const uint32_t clock = host.read(clocks);
            if (!busy && clock != UINT32_MAX && (clock & expectedClocks) == expectedClocks)
                return true;
            IODelay(10);
        } while (timeUs() < deadline);
        return false;
    }

    bool send(uint32_t header, uint32_t payload, bool longPacket, bool readBack) const {
        const uint32_t irq = host.read(interrupts);
        const uint32_t trigs = host.read(triggerConfig);
        const uint32_t config = host.read(dmaConfig);
        const uint32_t extended = host.read(dmaConfig1);
        const uint32_t length = host.read(dmaLength);
        if (irq == UINT32_MAX || trigs == UINT32_MAX || config == UINT32_MAX ||
            extended == UINT32_MAX || length == UINT32_MAX)
            return false;

        const uint32_t events = dmaDone | (readBack ? btaDone : 0);
        host.write(interrupts, (irq & ~irqStatus) | events);
        if (readBack) {
            host.write(rxControl, 1);
            host.write(rxControl, 0);
        }
        host.write(triggerConfig, (trigs & ~dmaTriggerMask) | softwareTrigger);
        host.write(pattern, 0x30006);
        host.write(fifo, header);
        host.write(fifo, longPacket ? payload : 0);
        host.write(dmaConfig, (config & 0x2bffffffu) | 0x14000000u);
        host.write(dmaConfig1, extended & ~2u);
        host.write(dmaLength, longPacket ? 8u : 4u);
        const uint32_t before = host.read(interrupts);
        host.write(trigger, 1);
        uint32_t completed = before, rx = 0;
        const uint64_t deadline = timeUs() + 5000u;
        do {
            completed = host.read(interrupts);
            rx = readBack ? host.read(rxControl) : 0;
            if (completed != UINT32_MAX && (completed & dmaDone) &&
                (!readBack || (rx != UINT32_MAX && (rx >> 16) >= 4)))
                break;
            IODelay(10);
        } while (timeUs() < deadline);

        host.write(interrupts, (irq & ~irqStatus) | events);
        host.write(pattern, 0);
        host.write(fifoReset, 1);
        IODelay(1);
        host.write(fifoReset, 0);
        host.write(dmaLength, length);
        host.write(dmaConfig1, extended);
        host.write(dmaConfig, config);
        host.write(triggerConfig, trigs);
        return !(before & dmaDone) && completed != UINT32_MAX && (completed & dmaDone);
    }

    bool sendPacket(const uint32_t *words, unsigned wordCount, bool hsMode) const {
        if (!words || !wordCount)
            return false;
        const uint32_t irq = host.read(interrupts);
        const uint32_t trigs = host.read(triggerConfig);
        const uint32_t config = host.read(dmaConfig);
        const uint32_t extended = host.read(dmaConfig1);
        const uint32_t length = host.read(dmaLength);
        if (irq == UINT32_MAX || trigs == UINT32_MAX || config == UINT32_MAX ||
            extended == UINT32_MAX || length == UINT32_MAX)
            return false;

        host.write(interrupts, (irq & ~irqStatus) | dmaDone);
        host.write(triggerConfig, (trigs & ~dmaTriggerMask) | softwareTrigger);
        host.write(pattern, 0x30006);
        host.write(fifo, words[0]);
        if (wordCount == 1u) {
            host.write(fifo, 0u);
        } else {
            for (unsigned i = 1u; i < wordCount; ++i)
                host.write(fifo, words[i]);
        }
        host.write(dmaConfig, (config & 0x2bffffffu) | (hsMode ? 0x10000000u : 0x14000000u));
        host.write(dmaConfig1, extended & ~2u);
        host.write(dmaLength, wordCount * 4u);
        const uint32_t before = host.read(interrupts);
        host.write(trigger, 1);
        uint32_t completed = before;
        const uint64_t deadline = timeUs() + 5000u;
        do {
            completed = host.read(interrupts);
            if (completed != UINT32_MAX && (completed & dmaDone))
                break;
            IODelay(10);
        } while (timeUs() < deadline);

        host.write(interrupts, (irq & ~irqStatus) | dmaDone);
        host.write(pattern, 0);
        host.write(fifoReset, 1);
        IODelay(1);
        host.write(fifoReset, 0);
        host.write(dmaLength, length);
        host.write(dmaConfig1, extended);
        host.write(dmaConfig, config);
        host.write(triggerConfig, trigs);
        return !(before & dmaDone) && completed != UINT32_MAX && (completed & dmaDone);
    }

    bool sendLong3(uint8_t b0, uint8_t b1, uint8_t b2) const {
        const uint32_t payload = 0xff000000u | uint32_t(b0) |
            (uint32_t(b1) << 8) | (uint32_t(b2) << 16);
        return send(0xc0390003u, payload, true, false);
    }

    bool sendPanelPowerCmd(uint8_t cmd) const {
        const bool unlocked = sendLong3(0x9fu, 0xa5u, 0xa5u);
        const bool sent = unlocked && send(0x80050000u | uint32_t(cmd), 0, false, false);
        if (unlocked)
            IOSleep(21);
        const bool locked = sendLong3(0x9fu, 0x5au, 0x5au);
        return sent && locked;
    }

    bool readDcs1(uint8_t reg, uint8_t *out, uint32_t *rawCountOut = nullptr,
                  uint32_t *rawDataOut = nullptr) const {
        const bool sent = out && send(0x80370002u, 0, false, false) &&
            send(0xa0060000u | uint32_t(reg), 0, false, true);
        const uint32_t count = sent ? host.read(rxControl) >> 16 : 0;
        const uint32_t data = sent ? host.read(rxData) : 0;
        if (rawCountOut) *rawCountOut = count;
        if (rawDataOut) *rawDataOut = data;
        const uint32_t type = (data >> 24) & 0x3fu;
        if ((count == 4u || count == 8u) && (type == 0x22u || type == 0x21u)) {
            // The high byte of the DBV response payload carries the first DCS byte.
            *out = uint8_t((data >> 16) & 0xffu);
            if (type == 0x21u && !*out)
                *out = uint8_t((data >> 8) & 0xffu);
            return true;
        }
        static bool loggedFailure;
        if (!loggedFailure) {
            loggedFailure = true; // The panel lock serializes command windows.
            kprintf("XGPU XBL M0A_FAIL reg=0x%02x cnt=%u data=0x%08x\n",
                    unsigned(reg), count, data);
        }
        return false;
    }

    bool writeDbv(uint16_t val) const {
        return sendLong3(setBrightness, uint8_t(val >> 8), uint8_t(val));
    }

    bool requestDbv() const {
        return send(0x80370002u, 0, false, false) &&
            send(0xa0060000u | getBrightness, 0, false, true);
    }

    bool readDbvResponse(uint16_t &dbv, uint32_t &format) const {
        const uint32_t count = host.read(rxControl) >> 16;
        const uint32_t data = host.read(rxData);
        const uint32_t type = (data >> 24) & 0x3fu;
        dbv = uint16_t((data >> 8) & 0xffffu);
        format = (count << 16) | type;
        return (count == 4u || count == 8u) && type == 0x22u && dbv <= 0x3fffu;
    }

    bool sendShort1(uint8_t cmd, uint8_t val) const {
        const uint32_t w = 0x80150000u | (uint32_t(val) << 8) | uint32_t(cmd);
        return sendPacket(&w, 1u, true);
    }

    bool sendLong6(uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3, uint8_t b4, uint8_t b5) const {
        const uint32_t w[3] = {
            0xc0390006u,
            uint32_t(b0) | (uint32_t(b1) << 8) | (uint32_t(b2) << 16) | (uint32_t(b3) << 24),
            uint32_t(b4) | (uint32_t(b5) << 8) | 0xffff0000u,
        };
        return sendPacket(w, 3u, true);
    }
};

bool applyRefreshHzOnWindow(const CommandWindow &window, unsigned hz)
{
    const uint8_t mode = hz >= 120u ? 0x00u : hz >= 60u ? 0x01u : hz >= 10u ? 0x08u : 0x09u;
    // A failed command can leave the DDIC partway through a refresh change.
    g_drrRefreshUncertain = true;
    if (!window.sendShort1(0x6du, mode))
        return false;
    if (hz < 60u &&
        !(window.sendLong6(0xf0u, 0x55u, 0xaau, 0x52u, 0x08u, 0x00u) &&
          window.sendShort1(0x6fu, 0xdeu) &&
          window.sendShort1(0xbau, 0x00u) &&
          window.sendShort1(0x8cu, 0x00u)))
        return false;
    const bool ok = window.sendShort1(0x6fu, 0x14u) &&
        window.sendShort1(0x35u, 0x66u) &&
        window.sendShort1(0x6fu, 0x04u) &&
        window.sendShort1(0x35u, hz >= 120u ? 0x00u : 0x01u);
    g_drrRefreshUncertain = !ok;
    return ok;
}

// The low two bits hold the action. Pending blanks also carry their start time in us.
volatile uint64_t g_blankAction = 0;
volatile bool g_blankSelfTestActive = false;
volatile uint32_t g_lastLitLevel = maxSdrLevel / 2u;

void cancelPendingBlank(uint64_t queued)
{
    if ((queued & 3u) == 1u)
        (void)__atomic_compare_exchange_n(&g_blankAction, &queued, 0ull, false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

struct PanelLockGuard {
    IOLock *lock = nullptr;
    PanelLockGuard() {
        IOLock *lk = __atomic_load_n(&g_panelLock, __ATOMIC_ACQUIRE);
        if (!lk) {
            IOLock *cand = IOLockAlloc();
            IOLock *expected = nullptr;
            if (cand && __atomic_compare_exchange_n(&g_panelLock, &expected, cand, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                lk = cand;
            } else {
                if (cand) IOLockFree(cand);
                lk = expected;
            }
        }
        lock = lk;
        if (lock) IOLockLock(lock);
    }
    ~PanelLockGuard() {
        if (lock) IOLockUnlock(lock);
    }
};

void logFirstPanelFailure(const char *operation, bool &logged, bool mmioReady,
                          uint32_t step, uint32_t d0, uint32_t d1)
{
    if (__atomic_exchange_n(&logged, true, __ATOMIC_RELAXED))
        return;
    // Early failures can occur without a usable display AHB clock.
    kprintf("XGPU XBL %s_FAIL step=%u d0=0x%x d1=0x%x dsi_status=0x%x "
            "dpu_wrline=0x%x dpu_ar=0x%x dpu_te=0x%x dpu_flush=0x%x\n",
            operation, step, d0, d1,
            mmioReady ? g_mmio.dsi->read(status) : UINT32_MAX,
            mmioReady ? g_mmio.dpu->read(tearWriteLine) : UINT32_MAX,
            mmioReady ? g_mmio.dpu->read(autoRefresh) : UINT32_MAX,
            mmioReady ? g_mmio.dpu->read(tearVsyncConfig) : UINT32_MAX,
            mmioReady ? g_mmio.dpu->read(flush) : UINT32_MAX);
}

bool panelBrightnessDiag(int target, uint16_t *level, uint32_t *failStep, uint32_t *d0, uint32_t *d1)
{
    static bool loggedFailure = false;
    bool mmioReady = false;
    auto fail = [&](uint32_t s, uint32_t a, uint32_t b) -> bool {
        __atomic_store_n(&g_blFailD0, a, __ATOMIC_RELAXED);
        __atomic_store_n(&g_blFailD1, b, __ATOMIC_RELAXED);
        __atomic_store_n(&g_blFailStep, s, __ATOMIC_RELEASE);
        if (failStep) *failStep = s;
        if (d0) *d0 = a;
        if (d1) *d1 = b;
        logFirstPanelFailure("BRIGHTNESS", loggedFailure, mmioReady, s, a, b);
        return false;
    };
    if (failStep) *failStep = 0;
    if (d0) *d0 = 0;
    if (d1) *d1 = 0;
    if (!level || target < -1 || target > 0x3fff)
        return fail(1, uint32_t(target), 0);
    PanelLockGuard guard;
    if (!guard.lock || !g_mmio.initOnce())
        return fail(1, 0xdead0001u, 0);
    DesktopAhbVote vote(g_mmio);
    if (!vote.acquire())
        return fail(2, g_mmio.dispcc->read(0x9000), g_mmio.dispAhb->read(0xb0));
    mmioReady = true;
    const Aperture &dpu = *g_mmio.dpu;
    const Aperture &dsi = *g_mmio.dsi;
    const uint32_t dsiId = dsi.read(0);
    const uint32_t dsiCtrl = dsi.read(ctrl);
    const uint32_t dpuRev = dpu.read(0x1000);
    if (dsiId != 0x20090000u || (dsiCtrl & 7u) != 5u || (dpuRev >> 28) != 12u)
        return fail(3, dsiId, dsiCtrl);
    CommandWindow window(dsi, dpu);
    if (!window.begin()) {
        const uint32_t v0 = dpu.read(vig0 + sourceAddress);
        const uint32_t v1 = (dpu.read(flush) << 16) | (dsi.read(status) & 0xffffu);
        return fail(4, v0, v1);
    }
    if (target >= 0 && !window.writeDbv(uint16_t(target)))
        return fail(5, dsi.read(status), dsi.read(interrupts));
    if (!window.requestDbv())
        return fail(6, dsi.read(status), dsi.read(interrupts));
    uint16_t got = 0;
    uint32_t format = 0;
    if (!window.readDbvResponse(got, format))
        return fail(7, format, got);
    *level = got;
    if (target >= 0 && got != uint16_t(target))
        return fail(7, format, got);
    return true;
}

constexpr uint8_t displayOnBit = 0x04u;

struct PanelBlankDiag {
    uint32_t step = 0;
    uint32_t rx_count = 0, rx_data = 0;
    uint8_t mode0a_before = 0, mode0a_after = 0;
    uint16_t dbv = 0;
    bool ar_paused = false, ar_restored = false;
};

bool panelIdentityOk(const Aperture &dsi, const Aperture &dpu)
{
    return dsi.read(0) == 0x20090000u && (dsi.read(ctrl) & 7u) == 5u &&
        (dpu.read(0x1000) >> 28) == 12u;
}

uint16_t clampRestoreDbv(uint16_t dbv)
{
    return dbv < minLit ? minLit : (dbv > maxSdrLevel ? maxSdrLevel : dbv);
}

bool panelMode0aProbe(uint8_t *mode = nullptr, uint32_t *rxCount = nullptr,
                     uint32_t *rxData = nullptr)
{
    PanelLockGuard guard;
    if (!guard.lock || !g_mmio.initOnce())
        return false;
    DesktopAhbVote vote(g_mmio);
    if (!vote.acquire() || !panelIdentityOk(*g_mmio.dsi, *g_mmio.dpu))
        return false;
    CommandWindow window(*g_mmio.dsi, *g_mmio.dpu);
    if (!window.begin() || !window.readDcs1(0x0au, &g_lastMode0A, rxCount, rxData))
        return false;
    if (mode)
        *mode = g_lastMode0A;
    return true;
}

bool panelPowerBlankDiagLocked(bool blank, uint16_t restoreDbv, PanelBlankDiag *out)
{
    PanelBlankDiag &diag = *out;
    diag = {};

    auto transition = [&]() -> uint32_t {
        DesktopAhbVote vote(g_mmio);
        if (!vote.acquire())
            return 2;
        const Aperture &dpu = *g_mmio.dpu;
        const Aperture &dsi = *g_mmio.dsi;
        if (!panelIdentityOk(dsi, dpu))
            return 3;
        CommandWindow window(dsi, dpu);
        if (!window.begin())
            return 4;

        uint32_t beforeCount = 0, beforeData = 0;
        const bool readBefore = window.readDcs1(0x0au, &diag.mode0a_before, &beforeCount, &beforeData);
        if (readBefore)
            g_lastMode0A = diag.mode0a_before;

        if (blank) {
            if (!readBefore) {
                diag.rx_count = beforeCount;
                diag.rx_data = beforeData;
                return 5;
            }
            const bool alreadyBlanked = g_panelBlanked && g_arHeldPaused;
            const uint32_t refresh = dpu.read(autoRefresh);
            diag.ar_paused = refresh != UINT32_MAX && !(refresh & autoRefreshEnable);
            if (alreadyBlanked && !(diag.mode0a_before & displayOnBit) && diag.ar_paused) {
                diag.mode0a_after = diag.mode0a_before;
                diag.rx_count = beforeCount;
                diag.rx_data = beforeData;
                return 0;
            }
            if (g_drrRefreshUncertain || __atomic_load_n(&g_drrPanelHz, __ATOMIC_ACQUIRE) != 120u) {
                if (!applyRefreshHzOnWindow(window, 120u))
                    return 12;
                __atomic_store_n(&g_drrPanelHz, 120u, __ATOMIC_RELEASE);
                __atomic_store_n(&g_drrReqHz, 120u, __ATOMIC_RELEASE);
                IOSleep(2);
            }
            const bool dark = window.writeDbv(0);
            bool sentOff = false;
            bool readAfter = false;
            if (dark) {
                IOSleep(2);
                sentOff = window.sendPanelPowerCmd(0x28u);
                readAfter = window.readDcs1(0x0au, &diag.mode0a_after, &diag.rx_count, &diag.rx_data);
                if (readAfter)
                    g_lastMode0A = diag.mode0a_after;
            }
            const uint32_t afterRefresh = dpu.read(autoRefresh);
            diag.ar_paused = afterRefresh != UINT32_MAX && !(afterRefresh & autoRefreshEnable);
            if (sentOff && readAfter && !(diag.mode0a_after & displayOnBit) && diag.ar_paused) {
                window.holdRefreshPaused();
                g_panelBlanked = true;
                g_panelWakePending = false;
                ++g_blankCount;
                return 0;
            }

            // A lost completion or readback can leave the panel off. Attempt to relight it
            // before releasing the command window and restoring the original DPU registers.
            const bool sentOn = window.sendPanelPowerCmd(0x29u);
            const auto lastLit = uint16_t(__atomic_load_n(&g_lastLitLevel, __ATOMIC_ACQUIRE));
            const bool relit = window.writeDbv(clampRestoreDbv(lastLit));
            uint8_t recoveredMode = 0;
            const bool recovered = window.readDcs1(0x0au, &recoveredMode);
            if (recovered) {
                g_lastMode0A = recoveredMode;
                g_panelBlanked = !(recoveredMode & displayOnBit);
            }
            g_panelWakePending = !sentOn || !relit || !recovered || g_panelBlanked;
            if (g_arHeldPaused && !window.restoreRefresh())
                g_panelWakePending = true;
            if (!dark)
                return 6;
            if (!sentOff)
                return 7;
            if (!readAfter)
                return 8;
            return (diag.mode0a_after & displayOnBit) ? 9 : 10;
        }

        // The page-flip path can already have completed the hardware wake.
        // For an independently confirmed ON panel, only reconcile DBV.
        const bool duplicate = readBefore && (diag.mode0a_before & displayOnBit) &&
            !g_panelBlanked && !g_panelWakePending && !g_arHeldPaused && !g_drrRefreshUncertain;
        if (duplicate) {
            ++g_dupeWake;
            const uint16_t level = clampRestoreDbv(restoreDbv);
            uint32_t fmt = 0;
            if (!window.requestDbv() || !window.readDbvResponse(diag.dbv, fmt)) return 11;
            if (diag.dbv != level && (!window.writeDbv(level) || !window.requestDbv() ||
                !window.readDbvResponse(diag.dbv, fmt) || diag.dbv != level)) return 11;
            if (!window.readDcs1(0x0au, &diag.mode0a_after, &diag.rx_count, &diag.rx_data)) return 8;
            if (!(diag.mode0a_after & displayOnBit)) return 9;
            diag.ar_restored = window.restoreRefresh() && (dpu.read(autoRefresh) & autoRefreshEnable);
            return diag.ar_restored ? 0u : 10u;
        }
        const bool sentOn = window.sendPanelPowerCmd(0x29u);
        restoreDbv = clampRestoreDbv(restoreDbv);
        const bool wroteDbv = window.writeDbv(restoreDbv);
        const bool refreshed = applyRefreshHzOnWindow(window, 120u);
        if (refreshed)
            __atomic_store_n(&g_drrPanelHz, 120u, __ATOMIC_RELEASE);
        const bool readAfter = window.readDcs1(0x0au, &diag.mode0a_after, &diag.rx_count, &diag.rx_data);
        if (readAfter) {
            g_lastMode0A = diag.mode0a_after;
            g_panelBlanked = !(diag.mode0a_after & displayOnBit);
        }
        uint32_t dbvFormat = 0;
        const bool verifiedDbv = wroteDbv && window.requestDbv() &&
            window.readDbvResponse(diag.dbv, dbvFormat) && diag.dbv == restoreDbv;
        const bool restored = window.restoreRefresh();
        const uint32_t refresh = dpu.read(autoRefresh);
        diag.ar_restored = restored && refresh != UINT32_MAX && (refresh & autoRefreshEnable);
        g_panelWakePending = true;
        if (!sentOn)
            return 7;
        if (!readAfter)
            return 8;
        if (g_panelBlanked)
            return 9;
        if (!diag.ar_restored)
            return 10;
        if (!verifiedDbv)
            return 11;
        if (!refreshed)
            return 12;
        g_panelWakePending = false;
        g_wakeStop = g_alignedStops;
        ++g_unblankCount;
        return 0;
    };

    diag.step = transition();
    if (diag.step)
        ++g_blankErrors;
    kprintf("XGPU XBL BLANK to=%u ok=%u m0a=0x%02x->0x%02x ar=%u dbv=%u err=%u\n",
        unsigned(blank), unsigned(diag.step == 0), unsigned(diag.mode0a_before),
        unsigned(diag.mode0a_after), unsigned(blank ? diag.ar_paused : diag.ar_restored),
        unsigned(diag.dbv), g_blankErrors);
    return diag.step == 0;
}

bool panelPowerBlankDiag(bool blank, uint16_t restoreDbv, PanelBlankDiag *out)
{
    PanelLockGuard guard;
    if (!guard.lock || !g_mmio.initOnce()) {
        *out = {};
        out->step = guard.lock ? 1u : 0u;
        return false;
    }
    return panelPowerBlankDiagLocked(blank, restoreDbv, out);
}

bool panelNeedsWake()
{
    PanelLockGuard guard;
    return guard.lock && (g_panelBlanked || g_arHeldPaused || g_panelWakePending);
}

bool panelBrightness(int target, uint16_t *level)
{
    return panelBrightnessDiag(target, level, nullptr, nullptr, nullptr);
}

} // namespace

class XuanyuanBacklight27 : public IOService {
    OSDeclareDefaultStructors(XuanyuanBacklight27)
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *timer = nullptr;
    bool timerAdded = false;
    bool published = false;
    volatile uint64_t pending = 0;
    uint16_t applied = maxSdrLevel / 2;
    uint16_t target = maxSdrLevel / 2;
    uint32_t failures = 0;
    uint32_t retryPowerAction = 0;
    uint64_t lastBlankAttempt = 0;

    static inline const OSMetaClass *gAppleClass = nullptr;
    static inline bool gImpersonating = false;
    static inline XuanyuanBacklight27 *g_activeBacklight = nullptr;

    void publishLevel(uint16_t value) {
        auto *brightness = OSDictionary::withCapacity(3);
        auto *milliNits = OSDictionary::withCapacity(3);
        auto *parameters = OSDictionary::withCapacity(2);
        auto *min = OSNumber::withNumber(0ULL, 32);
        auto *max = OSNumber::withNumber(maxSdrLevel, 32);
        auto *cur = OSNumber::withNumber(value, 32);
        auto *minMilli = OSNumber::withNumber(minMilliNits, 32);
        auto *maxMilli = OSNumber::withNumber(maxSdrMilliNits, 32);
        auto *curMilli = OSNumber::withNumber(milliNitsForLevel(value), 32);
        if (brightness && milliNits && parameters && min && max && cur && minMilli && maxMilli && curMilli) {
            brightness->setObject("min", min);
            brightness->setObject("max", max);
            brightness->setObject("value", cur);
            milliNits->setObject("min", minMilli);
            milliNits->setObject("max", maxMilli);
            milliNits->setObject("value", curMilli);
            parameters->setObject("brightness", brightness);
            parameters->setObject("BrightnessMilliNits", milliNits);
            setProperty("IODisplayParameters", parameters);
        }
        OSSafeReleaseNULL(min);
        OSSafeReleaseNULL(max);
        OSSafeReleaseNULL(cur);
        OSSafeReleaseNULL(minMilli);
        OSSafeReleaseNULL(maxMilli);
        OSSafeReleaseNULL(curMilli);
        OSSafeReleaseNULL(brightness);
        OSSafeReleaseNULL(milliNits);
        OSSafeReleaseNULL(parameters);
    }

    void publishCalibration() {
        int32_t table[marketingSamples];
        for (unsigned i = 0; i < marketingSamples; ++i)
            table[i] = int32_t(marketingNitsAt(i));
        if (OSData *marketing = OSData::withBytes(table, sizeof(table))) {
            setProperty("backlight-marketing-table", marketing);
            marketing->release();
        }
        if (OSData *lmax = OSData::withBytes(&table[marketingSamples - 1u], sizeof(table[0]))) {
            setProperty("LmaxProduct", lmax);
            lmax->release();
        }
        const struct {
            const char *key;
            uint32_t val;
        } products[] = {{"LminProduct", minNits}, {"LmidProduct", midNits}};
        for (const auto &p : products) {
            if (OSNumber *num = OSNumber::withNumber(p.val, 32)) {
                setProperty(p.key, num);
                num->release();
            }
        }
        if (OSDictionary *cal = OSDictionary::withCapacity(6)) {
            const struct {
                const char *key;
                uint32_t val16;
            } fields[] = {
                {"lMinProduct", minNits}, {"lMidProduct", midNits}, {"lMaxProduct", maxSdrNits},
                {"lMinPanel", minNits},   {"lMidPanel", midNits},   {"lMaxPanel", maxSdrNits},
            };
            for (const auto &f : fields) {
                if (OSNumber *num = OSNumber::withNumber(f.val16, 32)) {
                    cal->setObject(f.key, num);
                    num->release();
                }
            }
            setProperty("backlight-calibration-parameters", cal);
            cal->release();
        }
    }

    void publishBlankStatusLocked() {
        setProperty("XuanyuanPanelBlanked", uint64_t(g_panelBlanked), 32);
        setProperty("XuanyuanPanelMode0A", g_lastMode0A, 32);
        setProperty("XuanyuanPanelArPaused", uint64_t(g_arHeldPaused), 32);
        setProperty("XuanyuanBlankCount", g_blankCount, 32);
        setProperty("XuanyuanUnblankCount", g_unblankCount, 32);
        setProperty("XuanyuanBlankErrors", g_blankErrors, 32);
        setProperty("XuanyuanDrrFailStep", __atomic_load_n(&g_drrFailStep, __ATOMIC_ACQUIRE), 32);
        setProperty("XuanyuanDrrFailD0", __atomic_load_n(&g_drrFailD0, __ATOMIC_RELAXED), 32);
        setProperty("XuanyuanDrrFailD1", __atomic_load_n(&g_drrFailD1, __ATOMIC_RELAXED), 32);
        setProperty("XuanyuanBlFailStep", __atomic_load_n(&g_blFailStep, __ATOMIC_ACQUIRE), 32);
        setProperty("XuanyuanBlFailD0", __atomic_load_n(&g_blFailD0, __ATOMIC_RELAXED), 32);
        setProperty("XuanyuanBlFailD1", __atomic_load_n(&g_blFailD1, __ATOMIC_RELAXED), 32);
    }

    void publishBlankStatus() {
        PanelLockGuard guard;
        if (guard.lock)
            publishBlankStatusLocked();
    }

    void noteApplied(uint16_t dbv) {
        failures = 0;
        applied = dbv;
        xuanyuan_bl_diag[2] = dbv;
        xuanyuan_bl_diag[4] = xuanyuan_bl_diag[4] + 1u;
    }

    IOReturn runBlankSelfTest(uint32_t command) {
        if (command == 3u) {
            PanelLockGuard guard;
            if (!guard.lock)
                return kIOReturnNoMemory;
            auto *dict = OSDictionary::withCapacity(32);
            if (!dict)
                return kIOReturnNoMemory;

            struct Field { const char *key; uint32_t value; };
            auto addFields = [dict](const auto &fields) {
                for (const auto &field : fields) {
                    auto *number = OSNumber::withNumber(field.value, 32);
                    if (!number)
                        return false;
                    const bool added = dict->setObject(field.key, number);
                    number->release();
                    if (!added)
                        return false;
                }
                return true;
            };

            const Field software[] = {
                {"pause_timeouts", g_prePauseTimeouts},
                {"aligned_stops", g_alignedStops}, {"waited_stops", g_waitedStops},
                {"wake_settled", g_wakeSettled},
                {"flip_queue_max_us", g_flipMaxQueueUs}, {"flip_slow", g_flipSlowCount},
                {"flip_forced", g_flipOneShots}, {"flip_force_us", g_flipForceUs},
                {"te_init", g_teInit}, {"duplicate_wake", g_dupeWake},
                {"flip_wake", g_flipWake}, {"wake_stop", g_wakeStop},
                {"te_before", g_teBefore}, {"te_arm", g_teArm},
                {"te_guarded", g_teGuarded}, {"te_miss", g_teMiss},
                {"first_bad_stop", g_firstBadStop},
                {"fifo_pre", g_fifoPre}, {"fifo_arm", g_fifoArm},
                {"fifo_scan", g_fifoScan}, {"fifo_seen", g_fifoSeen},
                {"te_ticks", g_teTicks}, {"te_wait_us", g_teWaitUs},
                {"wake_clean_scans", g_wakeCleanScans},
                {"drain_timeouts", g_drainTimeouts},
                {"restore_timeouts", g_restoreTimeouts},
                {"resume_timeouts", g_resumeTimeouts},
                {"wake_frames", g_wakeFrames},
                {"drr_fail_step", __atomic_load_n(&g_drrFailStep, __ATOMIC_ACQUIRE)},
                {"drr_fail_d0", __atomic_load_n(&g_drrFailD0, __ATOMIC_RELAXED)},
                {"drr_fail_d1", __atomic_load_n(&g_drrFailD1, __ATOMIC_RELAXED)},
                {"bl_fail_step", __atomic_load_n(&g_blFailStep, __ATOMIC_ACQUIRE)},
                {"bl_fail_d0", __atomic_load_n(&g_blFailD0, __ATOMIC_RELAXED)},
                {"bl_fail_d1", __atomic_load_n(&g_blFailD1, __ATOMIC_RELAXED)},
                {"drr_panel_hz", __atomic_load_n(&g_drrPanelHz, __ATOMIC_ACQUIRE)},
                {"drr_req_hz", __atomic_load_n(&g_drrReqHz, __ATOMIC_ACQUIRE)},
                {"drr_defer_blank", __atomic_load_n(&g_drrDeferredBlank, __ATOMIC_RELAXED)},
                {"drr_panel_ok", __atomic_load_n(&g_drrPanelOk, __ATOMIC_ACQUIRE)},
                {"drr_panel_fail", __atomic_load_n(&g_drrPanelFail, __ATOMIC_ACQUIRE)},
                {"panel_blanked", g_panelBlanked},
                {"ar_held_paused", g_arHeldPaused},
                {"panel_wake_pending", g_panelWakePending},
            };
            bool ok = addFields(software);
            if (ok && g_mmio.initOnce()) {
                DesktopAhbVote vote(g_mmio);
                if (vote.acquire()) {
                    const Aperture &dsi = *g_mmio.dsi;
                    const Aperture &dpu = *g_mmio.dpu;
                    const Field mmio[] = {
                        {"dsi_ctrl", dsi.read(ctrl)},
                        {"dsi_status", dsi.read(status)},
                        {"dsi_clocks", dsi.read(clocks)},
                        {"dsi_irq", dsi.read(interrupts)},
                        {"dsi_pattern", dsi.read(pattern)},
                        {"dpu_flush", dpu.read(flush)},
                        {"dpu_vig0", dpu.read(vig0 + sourceAddress)},
                        {"dpu_vig1", dpu.read(vig1 + sourceAddress)},
                        {"dpu_ar", dpu.read(autoRefresh)},
                        {"dpu_te", dpu.read(tearVsyncConfig)},
                        {"dpu_wrline", dpu.read(tearWriteLine)},
                        {"dpu_frame", dpu.read(frameCount)}, {"te_read", dpu.read(tearIntCount)},
                        {"dispcc_gdsc", g_mmio.dispcc->read(0x9000)},
                        {"disp_ahb", g_mmio.dispAhb->read(0xb0)},
                    };
                    ok = addFields(mmio);
                }
            }
            if (ok)
                ok = setProperty("XuanyuanPanelDiagSnapshot", dict);
            dict->release();
            publishBlankStatusLocked();
            return ok ? kIOReturnSuccess : kIOReturnNoMemory;
        }

        __atomic_store_n(&g_blankSelfTestActive, true, __ATOMIC_RELEASE);
        struct SelfTestScope {
            ~SelfTestScope() {
                __atomic_store_n(&g_blankSelfTestActive, false, __ATOMIC_RELEASE);
            }
        } selfTestScope;
        if (command == 2u) {
            const bool ok = panelMode0aProbe();
            publishBlankStatus();
            return ok ? kIOReturnSuccess : kIOReturnIOError;
        }
        removeProperty("XuanyuanBlankSelfTestResult");
        auto *result = OSDictionary::withCapacity(16);
        if (!result)
            return kIOReturnNoMemory;
        const uint16_t preDbv = clampRestoreDbv(applied ? applied : maxSdrLevel / 2u);
        uint8_t preMode = 0;
        uint32_t preCount = 0, preData = 0;
        PanelBlankDiag blank = {}, wake = {};
        bool ok = false;
        if (panelMode0aProbe(&preMode, &preCount, &preData) && (preMode & displayOnBit)) {
            bool blankOk = false, wakeOk = false;
            {
                // A flip must not poll with the panel lock held between these transitions.
                PanelLockGuard guard;
                if (guard.lock && g_mmio.initOnce()) {
                    blankOk = panelPowerBlankDiagLocked(true, 0, &blank);
                    if (blankOk) {
                        noteApplied(0);
                        publishLevel(0);
                        publishBlankStatusLocked();
                        IOSleep(25);
                    }
                    wakeOk = panelPowerBlankDiagLocked(false, preDbv, &wake);
                }
            }
            if (wakeOk) {
                if (!target)
                    target = wake.dbv;
                noteApplied(wake.dbv);
                publishLevel(wake.dbv);
            } else {
                target = preDbv;
                retryPowerAction = 2u;
                failures = 0;
                timer->setTimeoutMS(stepMs);
            }
            ok = blankOk && wakeOk && blank.ar_paused && wake.ar_restored &&
                !(blank.mode0a_after & displayOnBit) && (wake.mode0a_after & displayOnBit) &&
                wake.dbv == preDbv;
        } else {
            blank.step = 5;
        }
        const struct { const char *key; uint32_t value; } fields[] = {
            {"ok", ok}, {"pre_mode0a", preMode}, {"blank_mode0a", blank.mode0a_after},
            {"wake_mode0a", wake.mode0a_after}, {"blank_ar_paused", blank.ar_paused},
            {"wake_ar_restored", wake.ar_restored}, {"pre_dbv", preDbv}, {"wake_dbv", wake.dbv},
            {"blank_step", blank.step}, {"wake_step", wake.step},
            {"pre_rx_count", preCount}, {"pre_rx_data", preData},
            {"blank_rx_count", blank.rx_count}, {"blank_rx_data", blank.rx_data},
            {"wake_rx_count", wake.rx_count}, {"wake_rx_data", wake.rx_data},
        };
        for (const auto &field : fields) {
            if (auto *number = OSNumber::withNumber(field.value, 32)) {
                result->setObject(field.key, number);
                number->release();
            }
        }
        publishBlankStatus();
        setProperty("XuanyuanBlankSelfTestResult", result);
        result->release();
        return kIOReturnSuccess;
    }

    static IOReturn blankSelfTestAction(OSObject *owner, void *arg, void *, void *, void *) {
        return static_cast<XuanyuanBacklight27 *>(owner)->runBlankSelfTest(
            static_cast<OSNumber *>(arg)->unsigned32BitValue());
    }

    static void updateFired(OSObject *owner, IOTimerEventSource *) {
        auto *self = static_cast<XuanyuanBacklight27 *>(owner);
        if (!self)
            return;
        const uint64_t req = __atomic_exchange_n(&self->pending, 0ull, __ATOMIC_ACQ_REL);
        uint64_t queued = __atomic_load_n(&g_blankAction, __ATOMIC_ACQUIRE);
        uint32_t blankAct = uint32_t(queued & 3u);
        const bool hasRequest = (req & reqPresent) != 0;
        if (hasRequest) {
            self->target = uint16_t(req >> 16);
            self->failures = 0;
            if (self->target > 0u) {
                self->retryPowerAction = 0u;
                __atomic_store_n(&g_lastLitLevel, self->target, __ATOMIC_RELEASE);
            }
        }
        if (blankAct == 1u) {
            const uint64_t elapsedUs = timeUs() - (queued >> 2);
            constexpr uint64_t debounceUs = kBlankDebounceMs * 1000u;
            if (hasRequest && self->target > 0u) {
                cancelPendingBlank(queued);
                blankAct = 0u;
            } else if (elapsedUs < debounceUs) {
                const uint32_t remainingMs = uint32_t((debounceUs - elapsedUs + 999u) / 1000u);
                self->scheduleFromBlank(remainingMs < 16u ? 16u : remainingMs, queued);
                blankAct = 0u;
            } else if (queued != self->lastBlankAttempt) {
                self->lastBlankAttempt = queued;
                self->failures = 0;
            }
        } else if (blankAct == 2u) {
            if (__atomic_compare_exchange_n(&g_blankAction, &queued, 0ull, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                self->failures = 0;
            else
                blankAct = 0u;
        }
        uint32_t action = blankAct ? blankAct : self->retryPowerAction;
        if (action == 2u && self->target == 0u) {
            const uint32_t saved = __atomic_load_n(&g_lastLitLevel, __ATOMIC_ACQUIRE);
            self->target = clampRestoreDbv(uint16_t(saved));
        }
        if (!action && panelNeedsWake()) {
            if (!self->target)
                return;
            action = 2u;
        }
        self->retryPowerAction = 0u;
        if (!action && self->target == self->applied)
            return;

        const uint16_t prev = self->applied;
        uint16_t observed = prev;
        uint32_t fstep = 0, fd0 = 0, fd1 = 0;
        bool ok;
        if (action) {
            PanelBlankDiag diag = {};
            if (action == 1u) {
                PanelLockGuard guard;
                if (queued != __atomic_load_n(&g_blankAction, __ATOMIC_ACQUIRE))
                    return;
                const uint64_t pendingReq = __atomic_load_n(&self->pending, __ATOMIC_ACQUIRE);
                if ((pendingReq & reqPresent) && uint16_t(pendingReq >> 16) > 0u) {
                    cancelPendingBlank(queued);
                    return;
                }
                ok = guard.lock && g_mmio.initOnce() && panelPowerBlankDiagLocked(true, 0, &diag);
                if (ok) {
                    self->target = 0u;
                    cancelPendingBlank(queued);
                }
            } else {
                ok = panelPowerBlankDiag(false, self->target, &diag);
            }
            observed = diag.dbv;
            fstep = diag.step;
            fd0 = diag.mode0a_before;
            fd1 = diag.mode0a_after;
            self->publishBlankStatus();
        } else {
            ok = panelBrightnessDiag(self->target, &observed, &fstep, &fd0, &fd1);
            if (!ok)
                self->publishBlankStatus();
        }
        if (ok) {
            self->noteApplied(observed);
            if (action)
                self->publishLevel(observed);
            if (xuanyuan_bl_diag[4] <= 12u || observed == 0u || observed <= 32u || prev == 0u || action || (xuanyuan_bl_diag[4] % 10u) == 0u) {
                kprintf("XGPU XBL APPLY ok=1 dbv=%u prev=%u blank=%u count=%u\n",
                    observed, prev, action ? 1u : 0u, xuanyuan_bl_diag[4]);
            }
        } else {
            ++self->failures;
            xuanyuan_bl_diag[5] = xuanyuan_bl_diag[5] + 1u;
            if (xuanyuan_bl_diag[5] <= 32u) {
                kprintf("XGPU XBL APPLY ok=0 target=%u att=%u step=%u d0=0x%x d1=0x%x\n",
                    self->target, self->failures, fstep, fd0, fd1);
            }
            if (action == 1u) {
                if (self->failures < 16u)
                    self->scheduleFromBlank(stepMs, queued);
                else
                    cancelPendingBlank(queued);
            } else if (self->failures < 16u && self->timer) {
                self->retryPowerAction = action;
                self->timer->setTimeoutMS(stepMs);
            }
        }
    }

public:
    bool startBacklight(IOService *provider, const OSMetaClass *appleMeta) {
        if (!IOService::start(provider))
            return false;
        loop = IOWorkLoop::workLoop();
        timer = IOTimerEventSource::timerEventSource(this, updateFired);
        timerAdded = loop && timer && loop->addEventSource(timer) == kIOReturnSuccess;
        if (!timerAdded)
            return false;

        uint16_t initial = 0;
        bool readOk = false;
        for (unsigned attempt = 0; attempt < 3u && !readOk; ++attempt) {
            readOk = panelBrightness(-1, &initial);
            if (!readOk)
                IOSleep(50);
        }
        if (!readOk)
            initial = maxSdrLevel / 2;
        if (initial > maxSdrLevel)
            initial = maxSdrLevel;

        bool writeOk = false;
        if (readOk) {
            uint16_t verified = 0;
            writeOk = panelBrightness(initial, &verified);
            if (writeOk) {
                initial = verified;
                xuanyuan_bl_diag[4] = 1u;
            } else {
                xuanyuan_bl_diag[5] = xuanyuan_bl_diag[5] + 1u;
            }
        }

        applied = target = initial;
        if (initial > 0u)
            __atomic_store_n(&g_lastLitLevel, initial, __ATOMIC_RELEASE);
        xuanyuan_bl_diag[1] = initial;
        xuanyuan_bl_diag[2] = initial;

        gAppleClass = appleMeta;
        __atomic_store_n(&gImpersonating, true, __ATOMIC_RELEASE);
        xuanyuan_bl_diag[7] = 1u;

        setProperty("NativeSandboxGrantProcess", "backboardd");
        setProperty("Built-In", true);
        setProperty("backlight-control", true);
        publishCalibration();
        publishLevel(applied);
        publishBlankStatus();
        registerService();
        published = true;
        __atomic_store_n(&g_activeBacklight, this, __ATOMIC_RELEASE);
        xuanyuan_bl_diag[0] = 4u;
        kprintf("XGPU XBL READY stage=4 read=%u write=%u init-dbv=%u id=%llu\n",
            readOk ? 1u : 0u, writeOk ? 1u : 0u, initial, getRegistryEntryID());
        return true;
    }

    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dictionary = OSDynamicCast(OSDictionary, properties);
        if (!dictionary || !published)
            return dictionary ? kIOReturnNotReady : kIOReturnBadArgument;

        if (OSObject *test = dictionary->getObject("XuanyuanBlankSelfTest")) {
            auto *number = OSDynamicCast(OSNumber, test);
            const uint64_t command = number ? number->unsigned64BitValue() : 0u;
            if (command < 1u || command > 3u)
                return kIOReturnBadArgument;
            return loop->runAction(blankSelfTestAction, this, number);
        }

        uint16_t goal = 0;
        bool hasChange = false;
        int32_t reqFixed = -1;
        if (OSNumber *nits = OSDynamicCast(OSNumber, dictionary->getObject("brightness-nits"))) {
            const int32_t fixed = int32_t(nits->unsigned32BitValue());
            reqFixed = fixed;
            goal = levelForNits(fixed);
            xuanyuan_bl_diag[6] = fixed > 0 ? uint32_t(fixed >> 16) : 0u;
            hasChange = true;
        } else if (OSNumber *brt = OSDynamicCast(OSNumber, dictionary->getObject("brightness"))) {
            const int32_t req = int32_t(brt->unsigned32BitValue());
            goal = levelForScalar(req);
            hasChange = true;
        }
        if (!hasChange) {
            static unsigned ignored = 0;
            const unsigned count = __atomic_add_fetch(&ignored, 1u, __ATOMIC_RELAXED);
            if (count <= 8u || (count % 32u) == 0u) {
                if (auto *keys = OSCollectionIterator::withCollection(dictionary)) {
                    for (unsigned i = 0; i < 4; ++i) {
                        auto *key = OSDynamicCast(OSSymbol, keys->getNextObject());
                        if (!key)
                            break;
                        auto *value = OSDynamicCast(OSNumber, dictionary->getObject(key));
                        kprintf("XGPU XBL SET ignored=%u key=%s numeric=%u value=0x%x\n",
                            count, key->getCStringNoCopy(), value != nullptr,
                            value ? value->unsigned32BitValue() : 0u);
                    }
                    keys->release();
                }
            }
            return kIOReturnSuccess;
        }

        if (goal > 0u)
            __atomic_store_n(&g_lastLitLevel, goal, __ATOMIC_RELEASE);
        xuanyuan_bl_diag[3] = xuanyuan_bl_diag[3] + 1u;
        if (xuanyuan_bl_diag[3] <= 12u || goal == 0u || goal <= 32u || applied == 0u || (xuanyuan_bl_diag[3] % 10u) == 0u) {
            const uint32_t fx = reqFixed > 0 ? uint32_t(reqFixed) : 0u;
            kprintf("XGPU XBL REQ n=%u goal=%u app=%u nits=%u.%02u\n",
                xuanyuan_bl_diag[3], goal, applied, fx >> 16, ((fx & 0xffffu) * 100u) >> 16);
        }
        __atomic_store_n(&pending, reqPresent | (uint64_t(goal) << 16), __ATOMIC_RELEASE);
        if (goal > 0u)
            cancelPendingBlank(__atomic_load_n(&g_blankAction, __ATOMIC_ACQUIRE));
        if (timer)
            timer->setTimeoutMS(16);
        publishLevel(goal);
        return kIOReturnSuccess;
    }

    void scheduleFromBlank(uint32_t delayMs, uint64_t queued) {
        if (!published || !timer)
            return;
        timer->setTimeoutMS(delayMs);
        // A newer request may have set a short timeout while this timer was being armed.
        if (delayMs > 16u &&
            (queued != __atomic_load_n(&g_blankAction, __ATOMIC_ACQUIRE) ||
             __atomic_load_n(&pending, __ATOMIC_ACQUIRE)))
            timer->setTimeoutMS(16);
    }

    static void triggerBlank(bool blank) {
        uint64_t queued = 2u;
        if (blank) {
            queued = (timeUs() << 2) | 1u;
            uint64_t previous = __atomic_load_n(&g_blankAction, __ATOMIC_ACQUIRE);
            do {
                if ((previous & 3u) == 1u)
                    return;
            } while (!__atomic_compare_exchange_n(&g_blankAction, &previous, queued, false,
                                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
        } else {
            __atomic_store_n(&g_blankAction, queued, __ATOMIC_RELEASE);
        }
        if (auto *bl = __atomic_load_n(&g_activeBacklight, __ATOMIC_ACQUIRE))
            bl->scheduleFromBlank(blank ? kBlankDebounceMs : 16u, queued);
    }

    void free() override {
        auto *expected = this;
        (void)__atomic_compare_exchange_n(&g_activeBacklight, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        if (timer) {
            timer->cancelTimeout();
            if (timerAdded && loop)
                loop->removeEventSource(timer);
        }
        timerAdded = false;
        OSSafeReleaseNULL(timer);
        OSSafeReleaseNULL(loop);
        IOService::free();
    }
};

#if __has_feature(ptrauth_calls)
XuanyuanBacklight27::MetaClass XuanyuanBacklight27::gMetaClass;
const OSMetaClass *const XuanyuanBacklight27::metaClass = &XuanyuanBacklight27::gMetaClass;
const OSMetaClass *const XuanyuanBacklight27::superClass = &IOService::gMetaClass;
XuanyuanBacklight27::XuanyuanBacklight27(const OSMetaClass *meta) : IOService(meta) {}
XuanyuanBacklight27::~XuanyuanBacklight27() {}
const OSMetaClass *XuanyuanBacklight27::getMetaClass() const
{
    return __atomic_load_n(&gImpersonating, __ATOMIC_ACQUIRE) && gAppleClass ? gAppleClass : &gMetaClass;
}
OSMetaClassConstructorInit(XuanyuanBacklight27, IOService, )
OSDefineDefaultStructors(XuanyuanBacklight27, IOService)
#else
OSDefineMetaClassAndStructors(XuanyuanBacklight27, IOService)
#endif

extern "C" void xuanyuan_backlight27_start(void)
{
    static bool started = false;
    static unsigned checks = 0;
    unsigned enabled = 0;
    if (started)
        return;
    if (!PE_parse_boot_argn("xbl", &enabled, sizeof(enabled)) || enabled != 1u)
        return;

    const OSSymbol *appleSym = OSSymbol::withCString("AppleARMBacklight");
    const OSMetaClass *appleMeta = appleSym ? OSMetaClass::getMetaClassWithName(appleSym) : nullptr;
    OSSafeReleaseNULL(appleSym);
    if (!appleMeta) {
        if (++checks == 1u || checks == 15u)
            kprintf("XGPU XBL waiting-meta checks=%u\n", checks);
        return;
    }

    started = true;
    const OSSymbol *selfSym = OSSymbol::withCString("XuanyuanBacklight27");
    const OSMetaClass *selfMeta = selfSym ? OSMetaClass::getMetaClassWithName(selfSym) : nullptr;
    OSSafeReleaseNULL(selfSym);
    if (!selfMeta) {
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) {
            kprintf("XGPU XBL preModLoad-failed\n");
            return;
        }
        xuanyuan_backlight27_static_init();
        if (OSMetaClass::postModLoad(handle)) {
            kprintf("XGPU XBL postModLoad-failed\n");
            return;
        }
    }

    IOService *platform = IOService::getPlatform();
    auto *bl = OSTypeAlloc(XuanyuanBacklight27);
    if (!platform || !bl || !bl->init() || !bl->attach(platform) || !bl->startBacklight(platform, appleMeta)) {
        if (bl) {
            bl->detach(platform);
            bl->release();
        }
        kprintf("XGPU XBL start-failed\n");
        return;
    }
    bl->release();
}

extern "C" void xuanyuan_backlight27_display_blank(bool blank)
{
    XuanyuanBacklight27::triggerBlank(blank);
}

extern "C" bool xuanyuan_xbl_hw_test(int target, uint16_t *level, uint32_t *failStep, uint32_t *d0, uint32_t *d1)
{
    return panelBrightnessDiag(target, level, failStep, d0, d1);
}

// Called only from the clocked page-flip actions under g_panelLock.
extern "C" void xuanyuan_flip_submit_delay(uint32_t us, bool trigger)
{
    if (trigger) {
        ++g_flipOneShots;
        g_flipForceUs = us;
    } else {
        if (us > g_flipMaxQueueUs) g_flipMaxQueueUs = us;
        if (us >= 29000u) ++g_flipSlowCount;
    }
}

extern "C" bool xuanyuan_dpu_with_clock(bool (*action)(void *), void *context)
{
    if (!action)
        return false;
    PanelLockGuard guard;
    if (!guard.lock || !g_mmio.initOnce())
        return false;
    if (g_arHeldPaused) {
        if (__atomic_load_n(&g_blankSelfTestActive, __ATOMIC_ACQUIRE))
            return false;
        cancelPendingBlank(__atomic_load_n(&g_blankAction, __ATOMIC_ACQUIRE));
        const auto lastLit = uint16_t(__atomic_load_n(&g_lastLitLevel, __ATOMIC_ACQUIRE));
        ++g_flipWake;
        PanelBlankDiag wakeDiag = {};
        if (!panelPowerBlankDiagLocked(false, clampRestoreDbv(lastLit), &wakeDiag))
            return false;
    }
    DesktopAhbVote vote(g_mmio);
    return vote.acquire() && action(context);
}

extern "C" uint32_t xuanyuan_panel_frame_count(void)
{
    PanelLockGuard guard;
    if (!guard.lock || !g_mmio.initOnce())
        return 0u;
    DesktopAhbVote vote(g_mmio);
    if (!vote.acquire())
        return 0u;
    const uint32_t fc = g_mmio.dpu->read(frameCount);
    return (fc == UINT32_MAX) ? 0u : fc;
}

static bool applyPanelRefreshLocked(const PanelLockGuard &guard, unsigned hz, uint32_t *outFrameCount)
{
    static bool loggedFailure = false;
    bool mmioReady = false;
    auto fail = [&](uint32_t step, uint32_t d0 = 0u, uint32_t d1 = 0u) -> bool {
        __atomic_store_n(&g_drrFailD0, d0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_drrFailD1, d1, __ATOMIC_RELAXED);
        __atomic_store_n(&g_drrFailStep, step, __ATOMIC_RELEASE);
        logFirstPanelFailure("DRR", loggedFailure, mmioReady, step, d0, d1);
        return false;
    };
    if (!guard.lock || !g_mmio.initOnce() || g_panelBlanked || g_arHeldPaused)
        return fail(1);
    DesktopAhbVote vote(g_mmio);
    if (!vote.acquire())
        return fail(2, g_mmio.dispcc->read(0x9000), g_mmio.dispAhb->read(0xb0));
    mmioReady = true;
    const Aperture &dpu = *g_mmio.dpu;
    const Aperture &dsi = *g_mmio.dsi;
    if (!panelIdentityOk(dsi, dpu))
        return fail(3, dsi.read(0), dsi.read(ctrl));
    CommandWindow window(dsi, dpu);
    if (!window.begin())
        return fail(4, dpu.read(vig0 + sourceAddress),
                    (dpu.read(flush) << 16) | (dsi.read(status) & 0xffffu));

    const bool ok = applyRefreshHzOnWindow(window, hz);
    if (outFrameCount)
        *outFrameCount = dpu.read(frameCount);
    if (!ok)
        return fail(5, dsi.read(status), dsi.read(interrupts));

    __atomic_store_n(&g_drrPanelHz, hz, __ATOMIC_RELEASE);
    return true;
}

extern "C" bool xuanyuan_panel_set_refresh_hz(unsigned hz, uint32_t *outFrameCount)
{
    PanelLockGuard guard;
    return applyPanelRefreshLocked(guard, hz, outFrameCount);
}

namespace {

volatile uint32_t g_drrWorkerStarted = 0u;
volatile uint32_t g_drrHwFrame = 0u;

IOLock *g_drrWakeLock = nullptr;
volatile uint32_t g_drrWakeSeq = 0u;

void drrWorkerThread(void *context, wait_result_t)
{
    auto *lock = static_cast<IOLock *>(context);
    auto *event = const_cast<uint32_t *>(&g_drrWakeSeq);
    uint32_t requestSeq = 0u;
    uint64_t deadline = 0u;

    IOLockLock(lock);
    for (;;) {
        const unsigned req = __atomic_load_n(&g_drrReqHz, __ATOMIC_ACQUIRE);
        // Blank and wake can also change the panel rate under the panel lock.
        const unsigned applied = __atomic_load_n(&g_drrPanelHz, __ATOMIC_ACQUIRE);
        if (requestSeq != g_drrWakeSeq) {
            requestSeq = g_drrWakeSeq;
            deadline = 0u;
        }

        if (req == applied) {
            if (!deadline)
                clock_interval_to_deadline(5000, kMillisecondScale, &deadline);
            if (IOLockSleepDeadline(lock, event, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
                requestSeq == g_drrWakeSeq) {
                IOLockUnlock(lock);
                const uint32_t fc = xuanyuan_panel_frame_count();
                if (fc)
                    __atomic_store_n(&g_drrHwFrame, fc, __ATOMIC_RELEASE);
                IOLockLock(lock);
                deadline = 0u;
            }
            continue;
        }

        if (req < applied && !deadline)
            clock_interval_to_deadline(80, kMillisecondScale, &deadline);
        if (deadline &&
            (IOLockSleepDeadline(lock, event, deadline, THREAD_UNINT) != THREAD_TIMED_OUT ||
             requestSeq != g_drrWakeSeq))
            continue;

        IOLockUnlock(lock);
        uint32_t fc = 0u;
        bool defer = false, ok = false;
        {
            // Test eligibility and issue the command in the same critical
            // section. Leave the requested rate pending through OLED blank.
            PanelLockGuard guard;
            defer = guard.lock && (g_panelBlanked || g_arHeldPaused || g_panelWakePending);
            if (!defer) ok = applyPanelRefreshLocked(guard, req, &fc);
        }
        if (defer) {
            __atomic_add_fetch(&g_drrDeferredBlank, 1u, __ATOMIC_RELAXED);
            IOLockLock(lock);
            clock_interval_to_deadline(50, kMillisecondScale, &deadline);
            continue;
        }
        if (ok) {
            __atomic_add_fetch(&g_drrPanelOk, 1u, __ATOMIC_RELAXED);
            if (fc)
                __atomic_store_n(&g_drrHwFrame, fc, __ATOMIC_RELEASE);
        } else {
            __atomic_add_fetch(&g_drrPanelFail, 1u, __ATOMIC_RELAXED);
        }
        IOLockLock(lock);

        deadline = 0u;
        if (!ok && requestSeq == g_drrWakeSeq)
            clock_interval_to_deadline(50, kMillisecondScale, &deadline);
    }
}

} // namespace

extern "C" void xuanyuan_panel_request_refresh_hz(unsigned hz)
{
    const unsigned want = hz ? hz : 120u;
    IOLock *lock = __atomic_load_n(&g_drrWakeLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        IOLock *allocated = IOLockAlloc();
        if (!allocated)
            return;
        if (__atomic_compare_exchange_n(&g_drrWakeLock, &lock, allocated, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            lock = allocated;
        else
            IOLockFree(allocated);
    }

    const unsigned prevReq = __atomic_load_n(&g_drrReqHz, __ATOMIC_ACQUIRE);
    if (want != prevReq || want != __atomic_load_n(&g_drrPanelHz, __ATOMIC_ACQUIRE)) {
        IOLockLock(lock);
        // Only a change of target invalidates the worker's existing deadline.
        if (want != __atomic_exchange_n(&g_drrReqHz, want, __ATOMIC_ACQ_REL))
            ++g_drrWakeSeq;
        IOLockWakeup(lock, const_cast<uint32_t *>(&g_drrWakeSeq), true);
        IOLockUnlock(lock);
    }

    uint32_t stopped = 0u;
    if (__atomic_load_n(&g_drrWorkerStarted, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_compare_exchange_n(&g_drrWorkerStarted, &stopped, 1u, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        thread_t thread = THREAD_NULL;
        if (kernel_thread_start(drrWorkerThread, lock, &thread) == KERN_SUCCESS && thread != THREAD_NULL)
            thread_deallocate(thread);
        else
            __atomic_store_n(&g_drrWorkerStarted, 0u, __ATOMIC_RELEASE);
    }
}

extern "C" void xuanyuan_panel_get_status(uint32_t *outPanelHz, uint32_t *outOk, uint32_t *outFail, uint32_t *outHwFrame)
{
    if (outPanelHz)
        *outPanelHz = __atomic_load_n(&g_drrPanelHz, __ATOMIC_ACQUIRE);
    if (outOk)
        *outOk = __atomic_load_n(&g_drrPanelOk, __ATOMIC_ACQUIRE);
    if (outFail)
        *outFail = __atomic_load_n(&g_drrPanelFail, __ATOMIC_ACQUIRE);
    if (outHwFrame)
        *outHwFrame = __atomic_load_n(&g_drrHwFrame, __ATOMIC_ACQUIRE);
}
