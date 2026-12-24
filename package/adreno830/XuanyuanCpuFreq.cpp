// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 Oryon CPU dynamic frequency governor via CPUCP SCMI v4.0 FastChannels (xuanyuan).
// Scales Cluster 0 (CPUs 0..5: 384.0..3532.8 MHz) and Cluster 1 (CPUs 6..7: 1017.6..4320.0 MHz)
// using per-CPU recount busy time, touch events, display animation, and CPU TSENS.

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" {
bool xuanyuan_cpu_busy_ticks(unsigned cpu, uint64_t *active_mach, uint64_t *idle_mach);
extern volatile uint32_t pagani_input_touch_events;
extern volatile uint32_t xuanyuan_gpu_live_diag[16];
extern volatile uint32_t xyDrrCurrentHz;
extern volatile uint64_t xyAnimActiveUntilMs;
extern volatile uint32_t xy_psci_ret_enable;
extern volatile uint32_t xy_psci_ret_errs;
extern volatile uint64_t xy_psci_ret_hits[8];
extern volatile uint32_t xy_psci_deep_enable;
extern volatile uint64_t xy_psci_cl5_hits;
extern volatile uint64_t xy_psci_ss3_hits;
extern volatile uint64_t xy_psci_deep_denied;
void native_legacy_drr_wake(void);
void xuanyuan_cpufreq_start(void);
}

extern "C" int32_t adreno830_thermal_state(uint32_t *flags) __attribute__((weak));

extern "C" {
extern volatile uint32_t xy_sched_profile, xy_sched_hint_active;
extern volatile uint64_t xy_sched_hint_until_ms;
extern volatile uint32_t xy_sched_d0_min_mhz, xy_sched_d0_max_mhz;
extern volatile uint32_t xy_sched_d1_min_mhz, xy_sched_d1_max_mhz;
}

namespace {

IOLock *gCpuFreqWakeLock = nullptr;
volatile uint32_t gCpuFreqWakeSeq = 0u;

constexpr uint64_t kScmiShmemPhys = 0x17b4e000ull;
constexpr uint64_t kCpucpTxPhys = 0x17830000ull;
constexpr uint64_t kTsens0TmPhys = 0x0c228000ull; // sensors 1..12: cpu-0-*
constexpr uint64_t kTsens1TmPhys = 0x0c229000ull; // sensors 1..4: cpu-1-*
constexpr uint32_t kPageBytes = 0x1000u;

constexpr unsigned kDomains = 2u;
constexpr unsigned kCpus = 8u;
constexpr unsigned kMaxOpps = 32u;

struct Opp {
    uint32_t khz;
    uint32_t index;
};

struct Window {
    IOMemoryMap *map = nullptr;
    uintptr_t base = 0;

    bool open(uint64_t phys, uint64_t size, IOOptionBits opts = kIOMapInhibitCache) {
        const uint64_t page = phys & ~0xFFFull;
        const uint64_t off = phys & 0xFFFull;
        auto *mem = IODeviceMemory::withRange(page, (off + size + 0xFFFull) & ~0xFFFull);
        map = mem ? mem->map(kIOMapAnywhere | opts) : nullptr;
        if (mem)
            mem->release();
        if (!map)
            return false;
        base = static_cast<uintptr_t>(map->getVirtualAddress()) + off;
        return true;
    }

    uint32_t read32(uint32_t off) const {
        return *reinterpret_cast<const volatile uint32_t *>(base + off);
    }

    void write32(uint32_t off, uint32_t val) const {
        *reinterpret_cast<volatile uint32_t *>(base + off) = val;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

uint64_t nowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

uint64_t timerTicks()
{
    uint64_t v = 0;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(v));
    return v;
}

bool scmiRingAndWait(volatile uint32_t *shmem, uintptr_t txBase,
                     uint32_t protoId, uint32_t msgId, uint32_t token,
                     const uint32_t *req, unsigned reqWords,
                     uint32_t *resp, unsigned maxRespWords, unsigned *outRespWords)
{
    for (unsigned i = 0; i < maxRespWords; ++i)
        resp[i] = 0;
    if (outRespWords)
        *outRespWords = 0;

    const uint64_t waitDeadline = timerTicks() + 10ull * 19200ull;
    while ((shmem[1] & 1u) == 0u && timerTicks() < waitDeadline)
        __asm__ volatile("yield" ::: "memory");

    const uint32_t hdr = (msgId & 0xFFu) | ((protoId & 0xFFu) << 10) | ((token & 0x3FFu) << 18);
    shmem[0] = 0;
    shmem[2] = 0;
    shmem[3] = 0;
    shmem[4] = 0;
    shmem[5] = static_cast<uint32_t>(4u * (1u + reqWords));
    shmem[6] = hdr;
    for (unsigned i = 0; i < reqWords; ++i)
        shmem[7 + i] = req[i];
    __asm__ volatile("dsb sy" ::: "memory");
    shmem[1] = 0;
    __asm__ volatile("dsb sy" ::: "memory");

    *reinterpret_cast<volatile uint32_t *>(txBase + 0x104u) = hdr;
    __asm__ volatile("dsb sy" ::: "memory");

    const uint64_t deadline = timerTicks() + 20ull * 19200ull;
    while ((shmem[1] & 1u) == 0u) {
        if (timerTicks() >= deadline)
            return false;
        __asm__ volatile("yield" ::: "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");

    const uint32_t respLen = shmem[5];
    unsigned words = (respLen >= 4u) ? (respLen / 4u - 1u) : 0u;
    if (words > maxRespWords)
        words = maxRespWords;
    for (unsigned i = 0; i < words; ++i)
        resp[i] = shmem[7 + i];
    if (outRespWords)
        *outRespWords = words;
    return words > 0;
}

int32_t readClusterTempDeci(const Window &tm, bool ok, unsigned first, unsigned last)
{
    if (!ok)
        return -1000;
    int32_t hottest = -1000;
    for (unsigned s = first; s <= last; ++s) {
        for (unsigned t = 0; t < 3u; ++t) {
            const uint32_t w = tm.read32(0xA0u + 4u * s);
            if (w != UINT32_MAX && (w & (1u << 21))) {
                const uint32_t raw = w & 0xFFFu;
                const int32_t deci = (raw & 0x800u) ? (static_cast<int32_t>(raw) - 0x1000) : static_cast<int32_t>(raw);
                if (deci >= -400 && deci <= 1500 && deci > hottest)
                    hottest = deci;
                break;
            }
        }
    }
    return hottest;
}

struct DomainState {
    Opp opps[kMaxOpps] = {};
    unsigned count = 0;
    bool useIndex = true;
    Window fcSet;
    Window fcGet;
    bool hasFcSet = false;
    bool hasFcGet = false;

    unsigned curIdx = 0;
    unsigned downCount = 0;
    unsigned thermCap = 0;
    uint64_t lastThermStepMs = 0;

    unsigned changes = 0;
    unsigned winMinIdx = 0;
    unsigned winMaxIdx = 0;
    unsigned lifeMinIdx = 0;
    unsigned lifeMaxIdx = 0;
};

void cpufreqGovernorThread(void *, wait_result_t)
{
    Window shmemWin, txWin, tsens0, tsens1;
    if (!shmemWin.open(kScmiShmemPhys, kPageBytes) || !txWin.open(kCpucpTxPhys, kPageBytes)) {
        kprintf("XGPU CPUFREQ map failed\n");
        thread_terminate(current_thread());
        return;
    }
    const bool tsens0Ok = tsens0.open(kTsens0TmPhys, kPageBytes, kIOMapInhibitCache | kIOMapReadOnly);
    const bool tsens1Ok = tsens1.open(kTsens1TmPhys, kPageBytes, kIOMapInhibitCache | kIOMapReadOnly);

    constexpr unsigned kScmiRespWords = 121u;
    auto *shmem = reinterpret_cast<volatile uint32_t *>(shmemWin.base);
    uint32_t resp[128] = {};
    unsigned respWords = 0;
    uint32_t token = 100;

    if (!scmiRingAndWait(shmem, txWin.base, 0x13u, 0x00u, token++, nullptr, 0, resp, kScmiRespWords, &respWords) ||
        respWords < 2 || resp[0] != 0u) {
        kprintf("XGPU CPUFREQ PERF ver failed\n");
        thread_terminate(current_thread());
        return;
    }
    const uint32_t perfVer = resp[1];
    const unsigned entryWords = (perfVer >= 0x40000u) ? 5u : 3u;

    DomainState dom[kDomains];
    for (unsigned d = 0; d < kDomains; ++d) {
        auto &st = dom[d];
        uint32_t req1[1] = {d};
        uint32_t domAttr = 0, curVal = 0, limMax = 0;
        int limRc = -99;

        if (scmiRingAndWait(shmem, txWin.base, 0x13u, 0x03u, token++, req1, 1, resp, kScmiRespWords, &respWords) &&
            respWords >= 2 && resp[0] == 0u) {
            domAttr = resp[1];
        }
        if (scmiRingAndWait(shmem, txWin.base, 0x13u, 0x06u, token++, req1, 1, resp, kScmiRespWords, &respWords) &&
            respWords >= 1) {
            limRc = static_cast<int>(resp[0]);
            if (limRc == 0 && respWords >= 3)
                limMax = resp[1];
        }
        if (scmiRingAndWait(shmem, txWin.base, 0x13u, 0x08u, token++, req1, 1, resp, kScmiRespWords, &respWords) &&
            respWords >= 2 && resp[0] == 0u) {
            curVal = resp[1];
        }

        uint32_t levelIndex = 0;
        for (unsigned page = 0; page < kMaxOpps && st.count < kMaxOpps; ++page) {
            uint32_t req2[2] = {d, levelIndex};
            if (!scmiRingAndWait(shmem, txWin.base, 0x13u, 0x04u, token++, req2, 2, resp, kScmiRespWords, &respWords) ||
                respWords < 2 || resp[0] != 0u)
                break;
            const unsigned numReturned = resp[1] & 0xFFFu;
            const unsigned numRemaining = (resp[1] >> 16) & 0xFFFFu;
            if (!numReturned)
                break;
            for (unsigned i = 0; i < numReturned && st.count < kMaxOpps; ++i) {
                const unsigned w = 2u + i * entryWords;
                if (w >= respWords)
                    break;
                const uint32_t khz = (perfVer >= 0x40000u && (w + 3u) < respWords && resp[w + 3u] != 0u)
                                         ? resp[w + 3u]
                                         : resp[w];
                st.opps[st.count].khz = khz;
                st.opps[st.count].index = (perfVer >= 0x40000u && (w + 4u) < respWords) ? resp[w + 4u] : st.count;
                ++st.count;
            }
            levelIndex += numReturned;
            if (!numRemaining)
                break;
        }
        if (st.count < 16u) {
            kprintf("XGPU CPUFREQ D%u short count=%u perfVer=0x%x\n", d, st.count, perfVer);
        }
        for (unsigned i = 1; i < st.count; ++i) {
            const Opp key = st.opps[i];
            unsigned j = i;
            while (j > 0 && st.opps[j - 1].khz > key.khz) {
                st.opps[j] = st.opps[j - 1];
                --j;
            }
            st.opps[j] = key;
        }
        if (!st.count) {
            kprintf("XGPU CPUFREQ D%u no levels\n", d);
            thread_terminate(current_thread());
            return;
        }
        st.useIndex = (perfVer >= 0x40000u && ((domAttr >> 25) & 1u) != 0u) || (curVal < st.opps[0].khz);
        const uint32_t maxArg = st.useIndex ? st.opps[st.count - 1u].index : st.opps[st.count - 1u].khz;
        const uint32_t minArg = st.useIndex ? st.opps[0].index : st.opps[0].khz;
        if (limRc == 0 && limMax > 0u && limMax < maxArg) {
            uint32_t reqLim[3] = {d, maxArg, minArg};
            (void)scmiRingAndWait(shmem, txWin.base, 0x13u, 0x05u, token++, reqLim, 3, resp, kScmiRespWords, &respWords);
        }

        uint32_t fcReq[2] = {d, 0x07u};
        if (scmiRingAndWait(shmem, txWin.base, 0x13u, 0x0bu, token++, fcReq, 2, resp, kScmiRespWords, &respWords) &&
            respWords >= 6 && resp[0] == 0u) {
            const uint32_t attr = resp[1];
            const uint64_t pa = (static_cast<uint64_t>(resp[4]) << 32) | resp[3];
            const uint32_t sz = resp[5];
            if (!(attr & 1u) && pa != 0 && sz == 4u)
                st.hasFcSet = st.fcSet.open(pa, 4u);
        }
        fcReq[1] = 0x08u;
        if (scmiRingAndWait(shmem, txWin.base, 0x13u, 0x0bu, token++, fcReq, 2, resp, kScmiRespWords, &respWords) &&
            respWords >= 6 && resp[0] == 0u) {
            const uint64_t pa = (static_cast<uint64_t>(resp[4]) << 32) | resp[3];
            const uint32_t sz = resp[5];
            if (pa != 0 && sz == 4u)
                st.hasFcGet = st.fcGet.open(pa, 4u, kIOMapInhibitCache | kIOMapReadOnly);
        }

        unsigned initIdx = 0;
        for (unsigned i = 0; i < st.count; ++i) {
            const uint32_t match = st.useIndex ? st.opps[i].index : st.opps[i].khz;
            if (match == curVal) {
                initIdx = i;
                break;
            }
        }
        st.curIdx = initIdx;
        st.thermCap = st.count - 1u;
        st.winMinIdx = st.winMaxIdx = st.lifeMinIdx = st.lifeMaxIdx = initIdx;
    }

    const auto idxAtMostKhz = [](const DomainState &st, uint32_t maxKhz) -> unsigned {
        for (unsigned i = st.count; i > 0u; --i) {
            if (st.opps[i - 1u].khz <= maxKhz)
                return i - 1u;
        }
        return 0u;
    };
    const auto idxAtLeastKhz = [](const DomainState &st, uint64_t minKhz) -> unsigned {
        for (unsigned i = 0; i < st.count; ++i) {
            if (st.opps[i].khz >= minKhz)
                return i;
        }
        return st.count - 1u;
    };

    auto setDomainLevel = [&](unsigned d, unsigned idx) {
        auto &st = dom[d];
        const uint32_t arg = st.useIndex ? st.opps[idx].index : st.opps[idx].khz;
        if (st.hasFcSet) {
            st.fcSet.write32(0, arg);
        } else {
            uint32_t reqSet[2] = {d, arg};
            (void)scmiRingAndWait(shmem, txWin.base, 0x13u, 0x07u, token++, reqSet, 2, resp, kScmiRespWords, &respWords);
        }
        st.curIdx = idx;
        if (d < 2u) __atomic_store_n(&xuanyuan_gpu_live_diag[2u + d], st.opps[idx].khz / 1000u, __ATOMIC_RELAXED);
        ++st.changes;
        if (idx < st.winMinIdx) st.winMinIdx = idx;
        if (idx > st.winMaxIdx) st.winMaxIdx = idx;
        if (idx < st.lifeMinIdx) st.lifeMinIdx = idx;
        if (idx > st.lifeMaxIdx) st.lifeMaxIdx = idx;
    };

    auto getDomainMHz = [&](unsigned d) -> unsigned {
        const auto &st = dom[d];
        if (st.hasFcGet) {
            const uint32_t raw = st.fcGet.read32(0);
            for (unsigned i = 0; i < st.count; ++i) {
                const uint32_t match = st.useIndex ? st.opps[i].index : st.opps[i].khz;
                if (match == raw)
                    return st.opps[i].khz / 1000u;
            }
        }
        return st.opps[st.curIdx].khz / 1000u;
    };

    kprintf("XGPU CPUFREQ INIT d0=%u..%u(%u) d1=%u..%u(%u) fc=%u/%u\n",
            dom[0].opps[0].khz / 1000u, dom[0].opps[dom[0].count - 1u].khz / 1000u, dom[0].count,
            dom[1].opps[0].khz / 1000u, dom[1].opps[dom[1].count - 1u].khz / 1000u, dom[1].count,
            unsigned(dom[0].hasFcSet), unsigned(dom[1].hasFcSet));

    // Initial startup boost to max while boot services finish launching.
    setDomainLevel(0, dom[0].count - 1u);
    setDomainLevel(1, dom[1].count - 1u);

    uint64_t prevActive[kCpus] = {};
    uint64_t prevIdle[kCpus] = {};
    bool havePrev[kCpus] = {};
    unsigned prevBusy[kCpus] = {};
    uint8_t staleTicks[kCpus] = {};

    uint32_t seenTouches = pagani_input_touch_events;
    const uint64_t bootStartMs = nowMs();
    const uint64_t bootBoostUntil = bootStartMs + 75000ull;
    bool bootDone = false;
    uint64_t touchBoostUntil = nowMs() + 220ull;
    uint64_t lastTouchRefillMs = 0ull;
    uint32_t touchBoosts = 0;
    unsigned winMaxBusy[kDomains] = {};
    uint64_t winBusySum[kDomains] = {};
    uint64_t winCpu6Sum = 0;
    uint64_t winCpu7Sum = 0;
    unsigned winSamples = 0;
    constexpr unsigned domCores[2] = {6u, 2u};

    __atomic_store_n(&gCpuFreqWakeLock, IOLockAlloc(), __ATOMIC_RELEASE);
    uint32_t seenWakeSeq = 0u;
    uint64_t lastTickMs = nowMs();
    uint64_t lastLogMs = lastTickMs;
    uint64_t prevWallMach = mach_absolute_time();
    int32_t turboCreditMs[kDomains] = {20, 24};
    bool turboActive[kDomains] = {false, false};
    bool prevInteractive = false;
    uint32_t prevHint = 0;

    for (;;) {
        const uint32_t curDrrHz = __atomic_load_n(&xyDrrCurrentHz, __ATOMIC_RELAXED);
        const bool curInteractive = lastTickMs < touchBoostUntil ||
            lastTickMs < __atomic_load_n(&xyAnimActiveUntilMs, __ATOMIC_RELAXED);
        const uint32_t pollMs = (curDrrHz <= 30u && !curInteractive &&
            dom[0].curIdx <= 2u && dom[1].curIdx == 0u) ? 25u : 10u;
        IOLock *wakeLock = __atomic_load_n(&gCpuFreqWakeLock, __ATOMIC_ACQUIRE);
        if (wakeLock) {
            uint64_t deadline;
            clock_interval_to_deadline(pollMs, kMillisecondScale, &deadline);
            IOLockLock(wakeLock);
            if (seenWakeSeq == gCpuFreqWakeSeq)
                IOLockSleepDeadline(wakeLock, const_cast<uint32_t *>(&gCpuFreqWakeSeq), deadline, THREAD_UNINT);
            seenWakeSeq = gCpuFreqWakeSeq;
            IOLockUnlock(wakeLock);
        } else {
            IOSleep(pollMs);
        }
        const uint64_t now = nowMs();
        const uint64_t nowMach = mach_absolute_time();
        const uint64_t dtWall = (nowMach > prevWallMach) ? (nowMach - prevWallMach) : 19200ull;
        prevWallMach = nowMach;
        const uint64_t dtMs = (now >= lastTickMs) ? now - lastTickMs : 0ull;
        lastTickMs = now;

        unsigned maxBusy[kDomains] = {};
        unsigned sumBusy[kDomains] = {};
        unsigned avgBusy[kDomains];
        unsigned cpu6Busy = 0;
        unsigned cpu7Busy = 0;
        for (unsigned cpu = 0; cpu < kCpus; ++cpu) {
            uint64_t act = 0, idl = 0;
            if (!xuanyuan_cpu_busy_ticks(cpu, &act, &idl))
                continue;
            if (!havePrev[cpu]) {
                prevActive[cpu] = act;
                prevIdle[cpu] = idl;
                havePrev[cpu] = true;
                continue;
            }
            const uint64_t dAct = (act >= prevActive[cpu]) ? (act - prevActive[cpu]) : 0ull;
            prevActive[cpu] = act;
            prevIdle[cpu] = idl;
            unsigned busy = 0u;
            if (dAct > 0ull) {
                const uint64_t rawBusy = (dAct * 1000ull) / dtWall;
                busy = (rawBusy > 1000ull) ? 1000u : static_cast<unsigned>(rawBusy);
                prevBusy[cpu] = busy;
                staleTicks[cpu] = 0u;
            } else {
                // At 10ms (>= XNU quantum), zero active Mach ticks means the core is genuinely asleep -> instant 0%!
                busy = 0u;
                prevBusy[cpu] = 0u;
                staleTicks[cpu] = 1u;
            }
            if (cpu == 6u)
                cpu6Busy = busy;
            else if (cpu == 7u)
                cpu7Busy = busy;
            const unsigned d = (cpu < domCores[0]) ? 0u : 1u;
            if (busy > maxBusy[d])
                maxBusy[d] = busy;
            sumBusy[d] += busy;
        }
        ++winSamples;
        winCpu6Sum += cpu6Busy;
        winCpu7Sum += cpu7Busy;
        for (unsigned d = 0; d < kDomains; ++d) {
            avgBusy[d] = sumBusy[d] / domCores[d];
            winBusySum[d] += maxBusy[d];
            if (maxBusy[d] > winMaxBusy[d])
                winMaxBusy[d] = maxBusy[d];
        }

        const int32_t tempDeci[kDomains] = {
            readClusterTempDeci(tsens0, tsens0Ok, 1u, 12u),
            readClusterTempDeci(tsens1, tsens1Ok, 1u, 4u),
        };

        const uint32_t profile = __atomic_load_n(&xy_sched_profile, __ATOMIC_ACQUIRE);
        const uint32_t activeHint = profile &&
            now < __atomic_load_n(&xy_sched_hint_until_ms, __ATOMIC_ACQUIRE) ?
            __atomic_load_n(&xy_sched_hint_active, __ATOMIC_RELAXED) : 0u;
        const int32_t rechargeCap = profile == 2u ? 420 : 260;
        if (activeHint != prevHint && activeHint >= 1u && activeHint <= 4u) {
            const int32_t launch[2] = {900, 1100};
            const int32_t anim[2] = {500, 650};
            const int32_t scroll[2] = {420, 560};
            const int32_t *credit = activeHint == 2u ? launch : (activeHint == 3u ? anim : scroll);
            const int32_t cap = profile == 2u ? 1500 : 1200;
            for (unsigned d = 0; d < kDomains; ++d) {
                if (tempDeci[d] < 760) {
                    const int32_t refill = credit[d] + (profile == 2u ? 200 : 0);
                    if (turboCreditMs[d] < refill)
                        turboCreditMs[d] = refill < cap ? refill : cap;
                    turboActive[d] = true;
                }
            }
        }
        prevHint = activeHint;

        const uint32_t curTouches = pagani_input_touch_events;
        if (curTouches != seenTouches) {
            seenTouches = curTouches;
            if (now >= touchBoostUntil || now >= lastTouchRefillMs + 80ull) {
                const int32_t touchCredit[kDomains] = {profile ? 400 : 260, profile ? 520 : 300};
                const int32_t touchCap = profile ? 600 : 360;
                for (unsigned d = 0; d < kDomains; ++d) {
                    if (tempDeci[d] < 740) {
                        if (turboCreditMs[d] < touchCredit[d])
                            turboCreditMs[d] = touchCredit[d] < touchCap ? touchCredit[d] : touchCap;
                        if (!profile && turboCreditMs[d] > touchCap)
                            turboCreditMs[d] = touchCap;
                        turboActive[d] = true;
                    }
                }
                lastTouchRefillMs = now;
            }
            touchBoostUntil = now + 550ull;
            ++touchBoosts;
            native_legacy_drr_wake();
        }

        if (touchBoosts > 0u && now >= bootStartMs + 25000ull)
            bootDone = true;
        const bool bootActive = !bootDone && (now < bootBoostUntil);

        const bool curInterLoop = (now < touchBoostUntil) ||
            (now < __atomic_load_n(&xyAnimActiveUntilMs, __ATOMIC_RELAXED));
        if (curInterLoop && !prevInteractive) {
            const int32_t interactiveCredit[kDomains] = {200, 240};
            for (unsigned d = 0; d < kDomains; ++d) {
                if (tempDeci[d] < 740) {
                    if (turboCreditMs[d] < interactiveCredit[d])
                        turboCreditMs[d] = interactiveCredit[d];
                    turboActive[d] = true;
                }
            }
        }
        prevInteractive = curInterLoop;

        uint32_t gpuFlags = 0;
        if (adreno830_thermal_state)
            adreno830_thermal_state(&gpuFlags);

        for (unsigned d = 0; d < kDomains; ++d) {
            auto &st = dom[d];
            const int32_t td = tempDeci[d];
            const auto stepThermDown = [&](uint32_t floorKhz, uint64_t intervalMs) {
                const unsigned floorIdx = idxAtLeastKhz(st, floorKhz);
                if (now - st.lastThermStepMs >= intervalMs && st.thermCap > floorIdx) {
                    --st.thermCap;
                    st.lastThermStepMs = now;
                }
            };
            const auto stepThermUp = [&](uint64_t intervalMs) {
                if (now - st.lastThermStepMs >= intervalMs && st.thermCap + 1u < st.count) {
                    ++st.thermCap;
                    st.lastThermStepMs = now;
                }
            };
            const auto clampTherm = [&](uint32_t capKhz) {
                const unsigned capIdx = idxAtMostKhz(st, capKhz);
                if (st.thermCap > capIdx)
                    st.thermCap = capIdx;
                st.lastThermStepMs = now;
            };
            if (d == 0u) {
                if (td >= 960)
                    clampTherm(1152000u);
                else if (td >= 900)
                    clampTherm(1363200u);
                else if (td >= 840)
                    clampTherm(1555200u);
                else if (td >= 780)
                    stepThermDown(1785600u, 250ull);
                else if (td >= 760)
                    stepThermDown(2227200u, 400ull);
                else if (td > -400 && td < 740)
                    stepThermUp(120ull);
            } else if (td >= 960) {
                clampTherm(1017600u);
            } else if (td >= 900) {
                clampTherm(1689600u);
            } else if (td >= 840) {
                clampTherm(2035200u);
            } else if (td >= 800) {
                stepThermDown(2438400u, 250ull);
            } else if (td >= 780) {
                stepThermDown(2841600u, 400ull);
            } else if (td > -400 && td < 760) {
                stepThermUp(120ull);
            }

            const bool animActive = (now < __atomic_load_n(&xyAnimActiveUntilMs, __ATOMIC_RELAXED));
            const bool freshTouch = (now < touchBoostUntil);
            const bool interactive = freshTouch || animActive;
            const uint32_t drrHz = __atomic_load_n(&xyDrrCurrentHz, __ATOMIC_RELAXED);
            const unsigned busy = maxBusy[d];
            const unsigned avgB = avgBusy[d];
            const uint32_t curKhz = st.opps[st.curIdx].khz;
            const int32_t stepMs = (dtMs > 100ull) ? 100 : static_cast<int32_t>(dtMs);

            if (d == 0u) {
                if (curKhz > 1996800u) {
                    turboCreditMs[0] -= stepMs;
                    if (turboCreditMs[0] <= 0) {
                        turboCreditMs[0] = 0;
                        turboActive[0] = false;
                    }
                } else if (avgB < 280u && td < 700 && turboCreditMs[0] < rechargeCap) {
                    turboCreditMs[0] += stepMs;
                    if (turboCreditMs[0] > rechargeCap)
                        turboCreditMs[0] = rechargeCap;
                    if (turboCreditMs[0] >= 40)
                        turboActive[0] = true;
                }
            } else {
                if (curKhz > 2438400u) {
                    turboCreditMs[1] -= stepMs;
                    if (turboCreditMs[1] <= 0) {
                        turboCreditMs[1] = 0;
                        turboActive[1] = false;
                    }
                } else if (busy < 460u && td < 700 && turboCreditMs[1] < rechargeCap) {
                    turboCreditMs[1] += stepMs;
                    if (turboCreditMs[1] > rechargeCap)
                        turboCreditMs[1] = rechargeCap;
                    if (turboCreditMs[1] >= 40)
                        turboActive[1] = true;
                }
            }

            unsigned wantIdx = 0u;
            if (d == 0u) {
                if (bootActive) {
                    if (busy >= 450u)
                        wantIdx = idxAtMostKhz(st, (td < 760) ? 3532800u : 2918400u);
                    else if (busy >= 220u)
                        wantIdx = idxAtMostKhz(st, (td < 760) ? 2918400u : 2227200u);
                    else if (busy >= 80u)
                        wantIdx = idxAtMostKhz(st, 2227200u);
                    else
                        wantIdx = idxAtMostKhz(st, 1555200u);
                } else if (busy < 180u) {
                    wantIdx = 0u;
                } else if (interactive) {
                    if (((avgB >= 300u && busy >= 780u) || busy >= 820u) && turboActive[0]) {
                        wantIdx = idxAtMostKhz(st, 2745600u);
                    } else {
                        const unsigned effBusy = (busy >= 500u) ? busy :
                            ((avgB >= 240u) ? busy : ((avgB * 3u > 1000u) ? 1000u : (avgB * 3u)));
                        wantIdx = idxAtLeastKhz(st, static_cast<uint64_t>(curKhz) * effBusy / 840ull);
                        uint32_t floorKhz = 0u;
                        uint32_t capKhz = 1363200u;
                        if (busy >= 700u) {
                            floorKhz = 1996800u;
                            capKhz = turboActive[0] ? 2534400u : 2227200u;
                        } else if (busy >= 500u) {
                            floorKhz = 1555200u;
                            capKhz = 1996800u;
                        } else if (busy >= 320u) {
                            floorKhz = 1152000u;
                            capKhz = 1555200u;
                        }
                        const unsigned cruiseFloor = idxAtLeastKhz(st, floorKhz);
                        if (wantIdx < cruiseFloor)
                            wantIdx = cruiseFloor;
                        const unsigned cruiseCap = idxAtMostKhz(st, capKhz);
                        if (wantIdx > cruiseCap)
                            wantIdx = cruiseCap;
                    }
                } else {
                    // Let a busy single core ramp even when the rest of the cluster is idle.
                    const unsigned effBusy = (busy >= 750u) ? busy : ((avgB * 2u > 1000u) ? 1000u : (avgB * 2u));
                    const unsigned targetBusy = busy >= 750u ? 700u : 920u;
                    wantIdx = idxAtLeastKhz(st, static_cast<uint64_t>(curKhz) * effBusy / targetBusy);
                    const uint32_t bgCapKhz = (busy >= 850u) ? 2227200u : ((busy >= 750u) ? 1785600u :
                        ((avgB >= 700u) ? 1555200u : ((avgB >= 280u) ? 1152000u : ((avgB >= 120u) ? 748800u : 556800u))));
                    const unsigned bgCapIdx = idxAtMostKhz(st, bgCapKhz);
                    if (wantIdx > bgCapIdx)
                        wantIdx = bgCapIdx;
                }
            } else {
                // d1 (2 Prime cores - SpringBoard / UIKit main thread)
                if (bootActive) {
                    if (busy >= 350u)
                        wantIdx = idxAtMostKhz(st, (td < 780) ? 4320000u : 3513600u);
                    else if (busy >= 150u)
                        wantIdx = idxAtMostKhz(st, 3513600u);
                    else if (busy >= 40u)
                        wantIdx = idxAtMostKhz(st, 2649600u);
                    else
                        wantIdx = idxAtMostKhz(st, 1689600u);
                } else if (busy < 120u || (busy < 220u && !(animActive && drrHz >= 120u))) {
                    wantIdx = 0u;
                } else if (interactive) {
                    if (busy >= 750u && turboActive[1]) {
                        wantIdx = idxAtMostKhz(st, 3513600u);
                    } else {
                        wantIdx = idxAtLeastKhz(st, static_cast<uint64_t>(curKhz) * busy / 800ull);
                        uint32_t floorKhz = 0u;
                        if (busy >= 600u)
                            floorKhz = 2649600u;
                        else if (busy >= 420u)
                            floorKhz = 2246400u;
                        else if (busy >= 260u)
                            floorKhz = 1843200u;
                        else if (busy >= 120u && animActive && drrHz >= 120u)
                            floorKhz = 1478400u;
                        const unsigned cruiseFloor = idxAtLeastKhz(st, floorKhz);
                        if (wantIdx < cruiseFloor)
                            wantIdx = cruiseFloor;
                        if (!turboActive[1]) {
                            const uint32_t d1CapKhz = (busy >= 600u) ? 2841600u : 2438400u;
                            const unsigned cruiseCap = idxAtMostKhz(st, d1CapKhz);
                            if (wantIdx > cruiseCap)
                                wantIdx = cruiseCap;
                        }
                    }
                } else if (busy >= 820u) {
                    wantIdx = idxAtMostKhz(st, 3513600u);
                } else if (busy >= 650u) {
                    wantIdx = idxAtMostKhz(st, 2649600u);
                } else if (avgB >= 800u) {
                    // Genuine 80%+ both-Prime-cores background storm guard (prevents XNU interrupts_disabled panic)
                    wantIdx = idxAtMostKhz(st, 1689600u);
                } else {
                    // TRUE Race-to-Idle: the instant animation/touch ends, snap Prime cores straight to 1017.6 MHz!
                    wantIdx = 0u;
                }
            }

            if (freshTouch) {
                const uint32_t touchKhz = d == 0u ? (profile ? 1152000u : 1555200u) : 1843200u;
                const unsigned touchFloor = idxAtLeastKhz(st, touchKhz);
                if (wantIdx < touchFloor)
                    wantIdx = touchFloor;
            }
            if (!interactive && drrHz <= 30u && !bootActive) {
                const bool quietIdle = (d == 0u) ? (busy < 750u && avgB < 700u) : (busy < 650u && avgB < 800u);
                if (quietIdle) {
                    const uint32_t idleCapKhz = (d == 0u) ? ((avgB < 180u) ? 556800u : 748800u) : 1017600u;
                    const unsigned idleCapIdx = idxAtMostKhz(st, idleCapKhz);
                    if (wantIdx > idleCapIdx)
                        wantIdx = idleCapIdx;
                }
            }

            if (drrHz > 0u && drrHz <= 10u && !interactive && !bootActive) {
                // On a static LTPO display, cap a single busy core without changing interactive ramp-up.
                if (d == 0u && avgB < 240u) {
                    const unsigned cap = idxAtMostKhz(st, 1363200u);
                    if (wantIdx > cap)
                        wantIdx = cap;
                } else if (d == 1u && avgB < 500u) {
                    const unsigned cap = idxAtMostKhz(st, 2246400u);
                    if (wantIdx > cap)
                        wantIdx = cap;
                }
            }

            if (profile) {
                const bool prime = d == 1u;
                uint32_t floor = 0, cap = 0;
                const uint32_t effHint = (freshTouch && (activeHint == 6u || activeHint == 7u)) ? 0u : activeHint;
                switch (effHint) {
                case 2: // Launch
                    floor = prime ? (busy >= 450u && td < 740 ? 4089600u : 3283200u)
                                  : (busy >= 500u ? 2745600u : 2227200u);
                    break;
                case 3: // Home and recents
                    floor = prime ? (busy >= 550u ? 3513600u : 2438400u)
                                  : (busy >= 600u ? 2227200u : 1785600u);
                    break;
                case 1:
                case 4: // Interaction and fast scroll
                    floor = prime ? (busy >= 500u ? 3513600u : 2246400u) : 1152000u;
                    break;
                case 5: // Game and sustained GPU work
                    floor = prime ? (td < 740 && busy >= 500u ? 3513600u : 2841600u)
                                  : (busy >= 550u ? 2745600u : 1996800u);
                    break;
                case 7:
                    if (!bootActive && busy < (prime ? 700u : 750u))
                        cap = prime ? 2438400u : 1785600u;
                    break;
                case 6:
                    if (!bootActive && drrHz <= 30u && busy < (prime ? 650u : 750u))
                        cap = prime ? 1017600u : (avgB < 180u ? 556800u : 748800u);
                    break;
                }
                if (profile == 2u && (interactive || (activeHint >= 1u && activeHint <= 5u))) {
                    const uint32_t interactiveFloor = prime ? 2438400u : 1555200u;
                    if (floor < interactiveFloor)
                        floor = interactiveFloor;
                }
                if (profile == 3u && !freshTouch && busy < 850u) {
                    const uint32_t powerCap = prime ? 2246400u : 1785600u;
                    if (!cap || cap > powerCap)
                        cap = powerCap;
                }
                const uint32_t userMin = __atomic_load_n(
                    prime ? &xy_sched_d1_min_mhz : &xy_sched_d0_min_mhz, __ATOMIC_RELAXED) * 1000u;
                const uint32_t userMax = __atomic_load_n(
                    prime ? &xy_sched_d1_max_mhz : &xy_sched_d0_max_mhz, __ATOMIC_RELAXED) * 1000u;
                if (userMin > floor)
                    floor = userMin;
                // Userspace expresses the maximum in the same whole MHz as the diagnostics.
                if (userMax && (!cap || userMax + 999u < cap))
                    cap = userMax + 999u;
                if (floor) {
                    const unsigned idx = idxAtLeastKhz(st, floor);
                    if (wantIdx < idx)
                        wantIdx = idx;
                }
                if (cap) {
                    const unsigned idx = idxAtMostKhz(st, cap);
                    if (wantIdx > idx)
                        wantIdx = idx;
                }
            }

            if (gpuFlags & 2u) { // A830ThermalLimiting
                const unsigned gpuCap = idxAtMostKhz(st, d == 0u ? 2227200u : 2649600u);
                if (wantIdx > gpuCap)
                    wantIdx = gpuCap;
            }

            unsigned nextIdx = wantIdx;
            if (nextIdx > st.thermCap)
                nextIdx = st.thermCap;
            st.downCount = 0u;

            if (nextIdx != st.curIdx)
                setDomainLevel(d, nextIdx);
        }

        __atomic_store_n(&xuanyuan_gpu_live_diag[4], static_cast<uint32_t>(tempDeci[0]), __ATOMIC_RELAXED);
        __atomic_store_n(&xuanyuan_gpu_live_diag[5], static_cast<uint32_t>(tempDeci[1]), __ATOMIC_RELAXED);
        __atomic_store_n(&xuanyuan_gpu_live_diag[7], maxBusy[0], __ATOMIC_RELAXED);
        __atomic_store_n(&xuanyuan_gpu_live_diag[8], maxBusy[1], __ATOMIC_RELAXED);
        __atomic_store_n(&xuanyuan_gpu_live_diag[9], dom[0].opps[dom[0].thermCap].khz / 1000u, __ATOMIC_RELAXED);
        __atomic_store_n(&xuanyuan_gpu_live_diag[10], dom[1].opps[dom[1].thermCap].khz / 1000u, __ATOMIC_RELAXED);

        if (now >= lastLogMs + 5000ull) {
            lastLogMs = now;
            const unsigned denom = winSamples ? winSamples : 1u;
            const unsigned d0Avg = static_cast<unsigned>(winBusySum[0] / denom);
            const unsigned d1Avg = static_cast<unsigned>(winBusySum[1] / denom);
            const unsigned c6Avg = static_cast<unsigned>(winCpu6Sum / denom);
            const unsigned c7Avg = static_cast<unsigned>(winCpu7Sum / denom);
            kprintf("XGPU CPUFREQ d0=%u(%u..%u|%u..%u)MHz hw=%u b=%u/%u chg=%u t=%dC | d1=%u(%u..%u|%u..%u)MHz hw=%u b=%u/%u c6=%u c7=%u chg=%u t=%dC tb=%u cap=%u/%u"
                    " psci=%u e=%u c4=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu cl5=%llu ss3=%llu den=%llu de=%u\n",
                    dom[0].opps[dom[0].curIdx].khz / 1000u,
                    dom[0].opps[dom[0].winMinIdx].khz / 1000u,
                    dom[0].opps[dom[0].winMaxIdx].khz / 1000u,
                    dom[0].opps[dom[0].lifeMinIdx].khz / 1000u,
                    dom[0].opps[dom[0].lifeMaxIdx].khz / 1000u,
                    getDomainMHz(0), d0Avg, winMaxBusy[0], dom[0].changes, tempDeci[0] / 10,
                    dom[1].opps[dom[1].curIdx].khz / 1000u,
                    dom[1].opps[dom[1].winMinIdx].khz / 1000u,
                    dom[1].opps[dom[1].winMaxIdx].khz / 1000u,
                    dom[1].opps[dom[1].lifeMinIdx].khz / 1000u,
                    dom[1].opps[dom[1].lifeMaxIdx].khz / 1000u,
                    getDomainMHz(1), d1Avg, winMaxBusy[1], c6Avg, c7Avg, dom[1].changes, tempDeci[1] / 10,
                    touchBoosts,
                    dom[0].opps[dom[0].thermCap].khz / 1000u,
                    dom[1].opps[dom[1].thermCap].khz / 1000u,
                    __atomic_load_n(&xy_psci_ret_enable, __ATOMIC_RELAXED),
                    __atomic_load_n(&xy_psci_ret_errs, __ATOMIC_RELAXED),
                    static_cast<unsigned long long>(__atomic_load_n(&xy_psci_ret_hits[0], __ATOMIC_RELAXED)),
                    static_cast<unsigned long long>(__atomic_load_n(&xy_psci_ret_hits[1], __ATOMIC_RELAXED)),
                    static_cast<unsigned long long>(__atomic_load_n(&xy_psci_ret_hits[2], __ATOMIC_RELAXED)),
                    static_cast<unsigned long long>(__atomic_load_n(&xy_psci_ret_hits[3], __ATOMIC_RELAXED)),
                    static_cast<unsigned long long>(__atomic_load_n(&xy_psci_ret_hits[4], __ATOMIC_RELAXED)),
                    static_cast<unsigned long long>(__atomic_load_n(&xy_psci_ret_hits[5], __ATOMIC_RELAXED)),
                    static_cast<unsigned long long>(__atomic_load_n(&xy_psci_ret_hits[6], __ATOMIC_RELAXED)),
                    static_cast<unsigned long long>(__atomic_load_n(&xy_psci_ret_hits[7], __ATOMIC_RELAXED)),
                    static_cast<unsigned long long>(__atomic_load_n(&xy_psci_cl5_hits, __ATOMIC_RELAXED)),
                    static_cast<unsigned long long>(__atomic_load_n(&xy_psci_ss3_hits, __ATOMIC_RELAXED)),
                    static_cast<unsigned long long>(__atomic_load_n(&xy_psci_deep_denied, __ATOMIC_RELAXED)),
                    __atomic_load_n(&xy_psci_deep_enable, __ATOMIC_RELAXED));
            for (unsigned d = 0; d < kDomains; ++d) {
                dom[d].winMinIdx = dom[d].curIdx;
                dom[d].winMaxIdx = dom[d].curIdx;
                winMaxBusy[d] = 0u;
                winBusySum[d] = 0ull;
            }
            winCpu6Sum = 0ull;
            winCpu7Sum = 0ull;
            winSamples = 0u;
        }
    }
}

} // namespace

extern "C" __attribute__((visibility("default"))) void xuanyuan_cpufreq_wake(void)
{
    IOLock *lock = __atomic_load_n(&gCpuFreqWakeLock, __ATOMIC_ACQUIRE);
    if (!lock)
        return;
    IOLockLock(lock);
    ++gCpuFreqWakeSeq;
    IOLockWakeup(lock, const_cast<uint32_t *>(&gCpuFreqWakeSeq), true);
    IOLockUnlock(lock);
}

extern "C" void xuanyuan_cpufreq_start(void)
{
    static volatile uint32_t started = 0;
    if (__atomic_exchange_n(&started, 1u, __ATOMIC_ACQ_REL) != 0u)
        return;
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(cpufreqGovernorThread, nullptr, &thread) == KERN_SUCCESS && thread != THREAD_NULL)
        thread_deallocate(thread);
}
