// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "XuanyuanHaptic.h"

extern "C" IOLock *xuanyuan_spmi_lock(void)
{
    static IOLock *sharedLock;
    auto *lock = __atomic_load_n(&sharedLock, __ATOMIC_ACQUIRE);
    if (lock) return lock;
    auto *candidate = IOLockAlloc();
    if (!candidate) return __atomic_load_n(&sharedLock, __ATOMIC_ACQUIRE);
    if (__atomic_compare_exchange_n(&sharedLock, &lock, candidate, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return candidate;
    IOLockFree(candidate);
    return lock;
}

namespace {
constexpr uint32_t kMissingApid = 0xffffu;
constexpr unsigned kCfg = 0, kPtn = 1, kPeripherals = 3;
constexpr uint32_t kRevision = 0x01, kFaultStatus = 0x0c, kFifoReady = 0x08;
constexpr uint32_t kEnable = 0x46, kVmax = 0x48, kWaveform = 0x49, kPlay = 0x4c;
constexpr uint32_t kAutoresCfg = 0x63;
constexpr uint8_t kHardFaultMask = 0x05u, kAutoResErrBit = 0x02u;
constexpr uint32_t kBrake = 0x50, kTlraHigh = 0x5c, kTlraLow = 0x5d, kFaultClear = 0x66;
constexpr uint32_t kDirectPlay = 0x26;
constexpr uint32_t kCycleFrames = 282, kSafetyCycles = 170;
constexpr uint32_t kRingFrames = XUANYUAN_AUDIO_HAPTIC_RING_FRAMES;
constexpr uint32_t kMillisecond = 1000000;

struct Window {
    IOMemoryMap *map;
    volatile uint32_t *base;

    bool open(uint64_t address, uint64_t length, IOOptionBits options = 0)
    {
        auto *memory = IODeviceMemory::withRange(address, length);
        map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache | options) : nullptr;
        if (memory) memory->release();
        base = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
        return base != nullptr;
    }

    void close()
    {
        if (map) map->release();
        map = nullptr;
        base = nullptr;
    }
};

struct Haptic {
    IOLock *lock;
    XuanyuanAudioControl *control;
    int16_t *ring;
    Window observer, channel[kPeripherals];
    uint32_t apid[kPeripherals];
    uint8_t rev[kPeripherals], fault, fifoReady;
    int enable, play, amplitude, vmax;
    bool ready, active, havePrevious;
    int32_t previous;
    uint64_t readPos, silenceDeadline, safetyDeadline, cooldownDeadline;
    uint32_t runCycles, silentCycles, bursts, faultRun, preplayFault;
    uint32_t starts, stops, writes, frames, activeCycles, peak, maxVmax, safetyStops, errors;
} haptic;

uint64_t deadlineMs(uint32_t ms)
{
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecond, &deadline);
    return deadline;
}

uint32_t waitStatus(volatile uint32_t *registers)
{
    for (unsigned attempt = 0; attempt < 2000; ++attempt) {
        const uint32_t status = registers[0x08 / 4];
        if (status & 1u) {
            __asm__ volatile("dsb sy" ::: "memory");
            return status;
        }
        IODelay(1);
    }
    return 0;
}

bool readReg(unsigned peripheral, uint32_t reg, uint8_t &value)
{
    volatile uint32_t *r = haptic.observer.base + (0x20 / 4) * haptic.apid[peripheral];
    auto *lock = xuanyuan_spmi_lock();
    if (!lock) return false;
    IOLockLock(lock);
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        if (attempt) IODelay(50 * attempt);
        r[0] = (1u << 27) | (reg << 4);
        __asm__ volatile("dsb sy" ::: "memory");
        if ((waitStatus(r) & 0xfu) != 1u) continue;
        value = uint8_t(r[0x18 / 4] & 0xffu);
        __asm__ volatile("dsb sy" ::: "memory");
        IOLockUnlock(lock);
        return true;
    }
    IOLockUnlock(lock);
    return false;
}

bool writeReg(unsigned peripheral, uint32_t reg, uint8_t value)
{
    volatile uint32_t *r = haptic.channel[peripheral].base;
    auto *lock = xuanyuan_spmi_lock();
    if (!lock) return false;
    IOLockLock(lock);
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        if (attempt) IODelay(50 * attempt);
        r[0x10 / 4] = value;
        __asm__ volatile("dsb sy" ::: "memory");
        r[0] = reg << 4; // Extended Register Write Long, one byte.
        __asm__ volatile("dsb sy" ::: "memory");
        if ((waitStatus(r) & 0xfu) != 1u) continue;
        ++haptic.writes;
        IOLockUnlock(lock);
        return true;
    }
    IOLockUnlock(lock);
    return false;
}

bool writeChanged(unsigned peripheral, uint32_t reg, uint8_t value, int &shadow)
{
    if (shadow == value) return true;
    const bool ok = writeReg(peripheral, reg, value);
    shadow = ok ? value : -1;
    return ok;
}

bool powerDown()
{
    // Try every off command even if one fails, including the last-resort disable.
    const bool play = writeChanged(kCfg, kPlay, 0, haptic.play);
    const bool amplitude = writeChanged(kPtn, kDirectPlay, 0, haptic.amplitude);
    const bool enable = writeChanged(kCfg, kEnable, 0, haptic.enable);
    haptic.runCycles = 0;
    haptic.safetyDeadline = 0;
    return play && amplitude && enable;
}

void abortStreamTransient()
{
    ++haptic.errors;
    if (!powerDown()) ++haptic.errors;
    haptic.active = false;
    __atomic_store_n(&haptic.control->haptic_state, 0u, __ATOMIC_RELEASE);
}

void failStream()
{
    haptic.faultRun = haptic.runCycles;
    haptic.ready = false;
    abortStreamTransient();
}

bool discover()
{
    Window core{}, config{};
    bool valid = core.open(0x0c400000, 0x3000, kIOMapReadOnly) &&
        core.base[0] == 0x70020000u && config.open(0x0c42d000, 0x4000, kIOMapReadOnly);
    if (valid) {
        const uint32_t count = core.base[1] & 0x7ffu;
        valid = count <= 1024;
        for (uint32_t apid = 0; valid && apid < count; ++apid) {
            const uint32_t ppid = (core.base[0x2000 / 4 + apid] >> 8) & 0xfffu;
            if (ppid < 0x7f0 || ppid > 0x7f2 || (config.base[apid] & 7u)) continue;
            const unsigned index = ppid - 0x7f0;
            if (haptic.apid[index] != kMissingApid) {
                valid = false;
                break;
            }
            haptic.apid[index] = apid;
        }
    }
    core.close();
    config.close();
    for (const auto apid : haptic.apid)
        if (apid == kMissingApid) return false;
    return valid;
}

bool configureIdle()
{
    for (unsigned i = 0; i < kPeripherals; ++i)
        if (!readReg(i, kRevision, haptic.rev[i])) return false;
    // Never acknowledge a supply or short-circuit fault during initialization.
    // A residual auto-resonance error is the only clearable status.
    if (!readReg(kCfg, kFaultStatus, haptic.fault) ||
        (haptic.fault & ~kAutoResErrBit) || !readReg(kPtn, kFifoReady, haptic.fifoReady)) return false;
    if ((haptic.fault & kAutoResErrBit) && !writeReg(kCfg, kFaultClear, kAutoResErrBit)) return false;
    if (!readReg(kCfg, kFaultStatus, haptic.fault) || haptic.fault || !powerDown()) return false;

    const struct { uint32_t reg; uint8_t value; } defaults[] = {
        {kTlraHigh, 0x04}, {kTlraLow, 0x98}, {kWaveform, 0x11}, {kBrake, 0x41}, {kVmax, 0x29}, {kAutoresCfg, 0x00},
    };
    for (const auto &setting : defaults) {
        uint8_t readback = 0;
        bool readOk = false;
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            if (attempt) IODelay(100);
            readOk = false;
            if (!writeReg(kCfg, setting.reg, setting.value)) continue;
            IODelay(20);
            readOk = readReg(kCfg, setting.reg, readback);
            if (readOk && readback == setting.value) break;
        }
        if (!readOk || readback != setting.value) {
            kprintf("XGPU XHAP CFG_FAIL reg=0x%02x expect=0x%02x got=0x%02x rd_ok=%u\n",
                    unsigned(setting.reg), unsigned(setting.value),
                    readOk ? unsigned(readback) : 0u, unsigned(readOk));
            return false;
        }
    }
    haptic.vmax = haptic.maxVmax = 0x29;
    return true;
}

int prepareHardware()
{
    if (!discover() || !haptic.observer.open(0x0c440000, 0x8000)) return ENXIO;
    for (unsigned i = 0; i < kPeripherals; ++i) {
        const uint64_t address = 0x0c500000ULL + 0x1000ULL * haptic.apid[i];
        if (!haptic.channel[i].open(address, 0x1000)) return ENXIO;
    }
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        if (attempt) {
            IOSleep(10);
            haptic.enable = haptic.play = haptic.amplitude = haptic.vmax = -1;
        }
        if (configureIdle()) return 0;
        if (haptic.fault & ~kAutoResErrBit) break;
    }
    if (!powerDown()) ++haptic.errors;
    return EIO;
}

uint32_t magnitude(int32_t sample)
{
    return uint32_t(sample < 0 ? -sample : sample);
}

bool readCycle(uint32_t &metric)
{
    auto *control = haptic.control;
    const uint32_t seq = __atomic_load_n(&control->haptic_seq, __ATOMIC_ACQUIRE);
    if (seq & 1u) return false;
    const uint64_t written = __atomic_load_n(&control->haptic_written, __ATOMIC_ACQUIRE);
    uint64_t pos = haptic.readPos;
    bool havePrevious = haptic.havePrevious;
    if (written < pos || written - pos > kRingFrames) {
        pos = written >= kCycleFrames ? written - kCycleFrames : 0;
        havePrevious = false;
    }
    if (written - pos < kCycleFrames) return false;

    uint32_t peak = 0, maxDiff = 0;
    int32_t previous = haptic.previous;
    for (uint32_t i = 0; i < kCycleFrames; ++i) {
        const int32_t sample = __atomic_load_n(&haptic.ring[(pos + i) % kRingFrames], __ATOMIC_RELAXED);
        const uint32_t level = magnitude(sample);
        if (peak < level) peak = level;
        if (havePrevious) {
            const uint32_t diff = magnitude(sample - previous);
            if (maxDiff < diff) maxDiff = diff;
        }
        previous = sample;
        havePrevious = true;
    }
    __atomic_thread_fence(__ATOMIC_ACQ_REL);
    if (__atomic_load_n(&control->haptic_seq, __ATOMIC_ACQUIRE) != seq) return false;

    haptic.readPos = pos + kCycleFrames;
    haptic.previous = previous;
    haptic.havePrevious = true;
    haptic.frames += kCycleFrames;
    if (haptic.peak < peak) haptic.peak = peak;

    const uint32_t strength = (maxDiff * 48000u) / (2u * 3u * 130u);
    metric = strength > peak ? strength : peak;
    if (metric > 32767) metric = 32767;
    return true;
}

void safetyStop()
{
    ++haptic.safetyStops;
    haptic.cooldownDeadline = deadlineMs(1000);
    if (!powerDown()) abortStreamTransient();
}

void consumeCycle()
{
    const uint64_t now = mach_absolute_time();
    if (haptic.safetyDeadline && now >= haptic.safetyDeadline) safetyStop();
    if (!haptic.active) return;
    uint32_t metric = 0;
    if (!readCycle(metric)) {
        // A producer that stalls must never leave the motor running.
        if (haptic.runCycles && now >= haptic.silenceDeadline) {
            haptic.havePrevious = false;
            if (!powerDown()) abortStreamTransient();
        }
        return;
    }

    if (metric < 320) {
        if (haptic.silentCycles < 2 && ++haptic.silentCycles == 2 && !powerDown()) abortStreamTransient();
        return;
    }
    haptic.silentCycles = 0;
    if (now < haptic.cooldownDeadline) return;
    if (haptic.runCycles >= kSafetyCycles) {
        safetyStop();
        return;
    }

    const bool faultRead = readReg(kCfg, kFaultStatus, haptic.fault);
    if (haptic.fault & kHardFaultMask) {
        failStream();
        return;
    }
    if (!faultRead || (haptic.fault & ~kAutoResErrBit)) {
        failStream();
        return;
    }
    if (haptic.fault & kAutoResErrBit) {
        if (!writeReg(kCfg, kFaultClear, kAutoResErrBit) ||
            !readReg(kCfg, kFaultStatus, haptic.fault) || haptic.fault) {
            failStream();
            return;
        }
    }
    if (!haptic.runCycles) haptic.safetyDeadline = deadlineMs(1000);
    ++haptic.runCycles;
    haptic.silenceDeadline = deadlineMs(12);

    uint32_t vmax = (1300 + (metric * 2300) / 32767) / 50;
    if (haptic.runCycles > 6 && vmax > 0x29) vmax = 0x29;
    uint32_t amplitude = (metric * 127) / 32767;
    if (amplitude < 0x18) amplitude = 0x18;
    if (!writeChanged(kCfg, kVmax, uint8_t(vmax), haptic.vmax) ||
        !writeChanged(kPtn, kDirectPlay, uint8_t(amplitude), haptic.amplitude) ||
        !writeChanged(kCfg, kEnable, 0x80, haptic.enable)) {
        abortStreamTransient();
        return;
    }
    // Allow module enable to settle with PLAY still off. No SPMI lock
    // crosses this delay. Never replay or acknowledge a hard fault.
    if (haptic.play == 0) {
        ++haptic.bursts;
        IODelay(500);
        if (!readReg(kCfg, kFaultStatus, haptic.fault)) {
            abortStreamTransient();
            return;
        }
        if (haptic.fault & kHardFaultMask) {
            ++haptic.preplayFault;
            failStream();
            return;
        }
        if (haptic.fault || mach_absolute_time() >= haptic.silenceDeadline ||
            mach_absolute_time() >= haptic.safetyDeadline) {
            abortStreamTransient();
            return;
        }
    }
    if (!writeChanged(kCfg, kPlay, 0x88, haptic.play)) {
        abortStreamTransient();
        return;
    }
    if (haptic.maxVmax < vmax) haptic.maxVmax = vmax;
    ++haptic.activeCycles;
}

void worker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "xuanyuan-haptic");
    IOLockLock(haptic.lock);
    for (;;) {
        while (!haptic.active)
            IOLockSleep(haptic.lock, &haptic.active, THREAD_UNINT);
        consumeCycle();
        if (haptic.active) {
            uint64_t deadline = deadlineMs(5);
            if (haptic.safetyDeadline && haptic.safetyDeadline < deadline)
                deadline = haptic.safetyDeadline;
            IOLockSleepDeadline(haptic.lock, &haptic.active, deadline, THREAD_UNINT);
        }
    }
}

int hapticDiag SYSCTL_HANDLER_ARGS
{
    char line[512];
    if (haptic.lock) IOLockLock(haptic.lock);
    snprintf(line, sizeof(line),
             "ready=%u apids=%u/%u/%u rev=%u/%u/%u fault=0x%02x en=%u starts=%u stops=%u "
             "writes=%u frames=%u active_cycles=%u peak=%u max_vmax=%u safety_stops=%u errors=%u bursts=%u fault_run=%u preplay_fault=%u",
             unsigned(haptic.ready), haptic.apid[0], haptic.apid[1], haptic.apid[2],
             unsigned(haptic.rev[0]), unsigned(haptic.rev[1]), unsigned(haptic.rev[2]),
             unsigned(haptic.fault), unsigned(haptic.enable != 0), haptic.starts, haptic.stops,
             haptic.writes, haptic.frames, haptic.activeCycles, haptic.peak, haptic.maxVmax,
             haptic.safetyStops, haptic.errors, haptic.bursts, haptic.faultRun, haptic.preplayFault);
    if (haptic.lock) IOLockUnlock(haptic.lock);
    return sysctl_handle_string(oidp, line, sizeof(line), req);
}
} // namespace

SYSCTL_DECL(_kern);
#if XNU_KERNEL_PRIVATE
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_haptic_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                  0, 0, hapticDiag, "A", "Xuanyuan haptics diagnostics");
#else
SYSCTL_PROC(_kern, OID_AUTO, xuanyuan_haptic_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            0, 0, hapticDiag, "A", "Xuanyuan haptics diagnostics");
#endif

int xuanyuan_haptic_init(XuanyuanAudioControl *control, int16_t *ring)
{
    haptic.control = control;
    haptic.ring = ring;
    for (auto &apid : haptic.apid) apid = kMissingApid;
    haptic.enable = haptic.play = haptic.amplitude = haptic.vmax = -1;
    haptic.lock = IOLockAlloc();
    int rc = haptic.lock && control && ring ? prepareHardware() : ENOMEM;
    if (!rc) {
        thread_t thread = THREAD_NULL;
        if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) {
            haptic.ready = true;
            thread_deallocate(thread);
        } else {
            rc = ENXIO;
        }
    }
    if (rc) {
        ++haptic.errors;
        for (auto &channel : haptic.channel) channel.close();
        haptic.observer.close();
    }
    sysctl_register_oid(&sysctl__kern_xuanyuan_haptic_diag);
    kprintf("XGPU XHAP INIT ready=%u apids=%u/%u/%u rev=%u/%u/%u fault=0x%02x rc=%d\n",
            unsigned(haptic.ready), haptic.apid[0], haptic.apid[1], haptic.apid[2],
            unsigned(haptic.rev[0]), unsigned(haptic.rev[1]), unsigned(haptic.rev[2]),
            unsigned(haptic.fault), rc);
    return rc;
}

int xuanyuan_haptic_start()
{
    if (!haptic.lock) return ENXIO;
    IOLockLock(haptic.lock);
    const int rc = haptic.ready ? 0 : ENXIO;
    if (haptic.ready && !haptic.active) {
        haptic.readPos = __atomic_load_n(&haptic.control->haptic_written, __ATOMIC_ACQUIRE);
        haptic.silentCycles = 0;
        haptic.havePrevious = false;
        haptic.active = true;
        ++haptic.starts;
        __atomic_store_n(&haptic.control->haptic_state, 1u, __ATOMIC_RELEASE);
        thread_wakeup(&haptic.active);
    }
    IOLockUnlock(haptic.lock);
    return rc;
}

void xuanyuan_haptic_stop()
{
    if (!haptic.lock) return;
    IOLockLock(haptic.lock);
    if (haptic.active) {
        haptic.active = false;
        ++haptic.stops;
        __atomic_store_n(&haptic.control->haptic_state, 0u, __ATOMIC_RELEASE);
        if (!powerDown()) abortStreamTransient();
        thread_wakeup(&haptic.active);
    }
    IOLockUnlock(haptic.lock);
}
