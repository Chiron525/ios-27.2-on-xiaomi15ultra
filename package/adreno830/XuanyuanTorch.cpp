// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include "XuanyuanHaptic.h"
#include "XuanyuanTorch.h"

extern "C" volatile uint32_t xuanyuan_batt_diag[8] __attribute__((weak));

namespace {
constexpr uint32_t kMissingApid = 0xffffu;
constexpr uint32_t kTimer0 = 0x3e, kTimer3 = 0x41, kCurrent0 = 0x42, kCurrent3 = 0x45;
constexpr uint32_t kModule = 0x46, kResolution = 0x49, kStrobe0 = 0x4a, kStrobe3 = 0x4d, kLED = 0x4e;
constexpr uint32_t kMs = 1000000;
constexpr uint32_t kWatchdogMs = 100, kMaxOnMs = 60000;

struct Window {
    IOMemoryMap *map;
    volatile uint32_t *base;

    bool open(uint64_t address, uint64_t size, IOOptionBits options = 0)
    {
        auto *memory = IODeviceMemory::withRange(address, size);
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

struct Torch {
    IOLock *lock;
    Window observer, channel;
    XuanyuanTorchState state;
    uint32_t alarmApid;
    uint8_t revision, alarmSubtype, alarmStatus;
    uint8_t timer0, timer3, ires, origTimer0, origTimer3, origIres;
    uint64_t deadline;
    uint32_t trip, tripAlarm;
    uint32_t verifyFail;
    bool offPending;
    bool quiesced;
} torch;
IOLock *publishedLock;

uint32_t waitStatus(volatile uint32_t *r)
{
    for (unsigned i = 0; i < 2000; ++i) {
        const uint32_t status = r[0x08 / 4];
        if (status & 1u) {
            __asm__ volatile("dsb sy" ::: "memory");
            return status;
        }
        IODelay(1);
    }
    return 0;
}

bool readReg(uint32_t apid, uint32_t reg, uint8_t &value)
{
    if (!torch.observer.base || apid >= 1024) return false;
    auto *lock = xuanyuan_spmi_lock();
    if (!lock) return false;
    auto *r = torch.observer.base + (0x20 / 4) * apid;
    IOLockLock(lock);
    bool ok = false;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        if (attempt) IODelay(50 * attempt);
        r[0] = (1u << 27) | (reg << 4);
        __asm__ volatile("dsb sy" ::: "memory");
        if ((waitStatus(r) & 0xfu) != 1u) continue;
        value = uint8_t(r[0x18 / 4]);
        __asm__ volatile("dsb sy" ::: "memory");
        ok = true;
        break;
    }
    IOLockUnlock(lock);
    return ok;
}

bool readFlash(uint32_t reg, uint8_t &value) { return readReg(torch.state.apid, reg, value); }

bool readFlash(uint32_t reg, uint32_t &value)
{
    uint8_t byte;
    if (!readFlash(reg, byte)) return false;
    value = byte;
    return true;
}

bool writeReg(uint32_t reg, uint8_t value)
{
    if (!torch.state.writable || !torch.channel.base ||
        !((reg >= kTimer0 && reg <= kModule) || (reg >= kResolution && reg <= kLED)))
        return false;
    auto *lock = xuanyuan_spmi_lock();
    if (!lock) return false;
    auto *r = torch.channel.base;
    IOLockLock(lock);
    bool ok = false;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        if (attempt) IODelay(50 * attempt);
        r[0x10 / 4] = value;
        __asm__ volatile("dsb sy" ::: "memory");
        r[0] = reg << 4; // Extended Register Write Long, one byte.
        __asm__ volatile("dsb sy" ::: "memory");
        if ((waitStatus(r) & 0xfu) != 1u) continue;
        ok = true;
        break;
    }
    IOLockUnlock(lock);
    return ok;
}

bool writeVerified(uint32_t reg, uint8_t value)
{
    uint8_t actual;
    if (writeReg(reg, value)) {
        if (readFlash(reg, actual) && actual == value) return true;
        IOSleep(1);
        if (readFlash(reg, actual) && actual == value) return true;
    }
    if (!torch.verifyFail) torch.verifyFail = reg;
    kprintf("XGPU XTORCH VERIFY_FAIL reg=0x%x lit=%u\n", reg, torch.state.lit);
    torch.state.broken = 1;
    return false;
}

bool refreshOutputs()
{
    auto &s = torch.state;
    bool ok = readFlash(kModule, s.mod_en);
    ok = readFlash(kLED, s.led_en) && ok;
    ok = readFlash(kCurrent0, s.it0) && ok;
    ok = readFlash(kCurrent3, s.it3) && ok;
    return ok;
}

bool refreshSafety()
{
    auto &s = torch.state;
    const bool alarmTypeOK = torch.alarmSubtype == 0x08 || torch.alarmSubtype == 0x09;
    for (unsigned retry = 0;; ++retry) {
        bool ok = readFlash(0x06, s.st1);
        ok = readFlash(0x07, s.st2) && ok;
        ok = readFlash(0x10, s.rt) && ok;
        const bool alarmOK = readReg(torch.alarmApid, 0x08, torch.alarmStatus) && alarmTypeOK;
        s.alarm_stage = !alarmOK ? 0xffu :
            (torch.alarmSubtype == 0x08 ? torch.alarmStatus & 3u : (torch.alarmStatus >> 4) & 7u);
        s.temp_cc = xuanyuan_batt_diag ? int32_t(xuanyuan_batt_diag[7]) : 0;
        s.overheated = (s.st2 & 0x30u) || (alarmOK && s.alarm_stage) || s.temp_cc >= 4500;
        // Reject any nonzero STATUS2, including low supply, input-current
        // limits and boost thermal flags. Missing battery telemetry is unsafe.
        if (!alarmTypeOK || s.st1 || s.st2 || (s.rt & 1u) || s.overheated || s.temp_cc <= 0)
            return false;
        if (ok && alarmOK) return true;
        // Retry incomplete safety reads while the watchdog still permits operation.
        if (retry == 2 || (s.lit && mach_absolute_time() >= torch.deadline)) return false;
        IODelay(200);
    }
}

void logSet(int result)
{
    const auto &s = torch.state;
    kprintf("XGPU XTORCH SET level=%u lit=%u ma=%u code=%u mod=0x%02x en=0x%02x it0=0x%02x it3=0x%02x rc=%d broken=%u\n",
            s.level, s.lit, s.ma, s.code, s.mod_en, s.led_en, s.it0, s.it3, result, s.broken);
}

// Called with torch.lock held. Always attempt each shutdown write.
bool powerDown()
{
    auto &s = torch.state;
    bool ok = writeVerified(kLED, 0);
    ok = writeVerified(kModule, 0) && ok;
    ok = writeVerified(kCurrent0, 0) && ok;
    ok = writeVerified(kCurrent3, 0) && ok;
    ok = writeVerified(kTimer0, torch.origTimer0) && ok;
    ok = writeVerified(kTimer3, torch.origTimer3) && ok;
    ok = writeVerified(kResolution, torch.origIres) && ok;
    const bool outputs = refreshOutputs();
    const bool dark = outputs && s.mod_en == 0 && s.led_en == 0;
    torch.offPending = !dark;
    s.lit = !dark;
    if (dark) {
        s.level = s.ma = s.code = 0;
        torch.deadline = 0;
    }
    bool defaults = readFlash(kTimer0, torch.timer0);
    defaults = readFlash(kTimer3, torch.timer3) && defaults;
    defaults = readFlash(kResolution, torch.ires) && defaults;
    ok = ok && dark && s.it0 == 0 && s.it3 == 0 && defaults &&
        torch.timer0 == torch.origTimer0 && torch.timer3 == torch.origTimer3 && torch.ires == torch.origIres;
    if (!ok) s.broken = 1;
    logSet(ok ? 0 : EIO);
    return ok;
}

bool powerOn(uint8_t code)
{
    // Keep module setup stable during live changes. Any difference or
    // incomplete read fails closed through the original powerDown path.
    if (torch.state.lit) {
        uint8_t a, b, t0, t3, resolution;
        if (!readFlash(kStrobe0, a) || !readFlash(kStrobe3, b) ||
            ((a | b) & 0x74u) ||
            !readFlash(kTimer0, t0) || t0 != (torch.origTimer0 & ~0x80u) ||
            !readFlash(kTimer3, t3) || t3 != (torch.origTimer3 & ~0x80u) ||
            !readFlash(kResolution, resolution) || resolution != (torch.origIres | 0x09u) ||
            !refreshOutputs() || torch.state.mod_en != 0x80u || torch.state.led_en != 0x09u ||
            torch.state.it0 != torch.state.code || torch.state.it3 != torch.state.code ||
            mach_absolute_time() >= torch.deadline) return false;
        return writeVerified(kCurrent0, code) && writeVerified(kCurrent3, code) &&
               refreshSafety() && refreshOutputs() && torch.state.mod_en == 0x80u &&
               torch.state.led_en == 0x09u && torch.state.it0 == code && torch.state.it3 == code &&
               mach_absolute_time() < torch.deadline;
    }
    uint8_t strobe0, strobe3;
    if (!(readFlash(kStrobe0, strobe0) && readFlash(kStrobe3, strobe3) &&
          writeVerified(kStrobe0, strobe0 & ~0x74u) && writeVerified(kStrobe3, strobe3 & ~0x74u) &&
          writeVerified(kTimer0, torch.origTimer0 & ~0x80u) &&
          writeVerified(kTimer3, torch.origTimer3 & ~0x80u) &&
          writeVerified(kResolution, torch.origIres | 0x09u) &&
          writeVerified(kCurrent0, code) && writeVerified(kCurrent3, code)))
        return false;

    torch.timer0 = torch.origTimer0 & ~0x80u;
    torch.timer3 = torch.origTimer3 & ~0x80u;
    torch.ires = torch.origIres | 0x09u;
    if (!refreshSafety()) return false;
    if (!torch.state.lit && !(writeVerified(kModule, 0x80) && writeVerified(kLED, 0x09))) return false;
    return refreshOutputs() && torch.state.mod_en == 0x80u && torch.state.led_en == 0x09u &&
        torch.state.it0 == code && torch.state.it3 == code;
}

// Every live status read must act on the same safety decision as the
// watchdog. Caller holds torch.lock. Never wait for a second alarm sample.
void monitorSafetyLocked()
{
    auto &s = torch.state;
    if (torch.offPending) {
        powerDown();
        return;
    }
    const bool safe = refreshSafety();
    if (!s.lit) return;
    if (!safe) {
        torch.trip = (s.st1 << 16) | (s.st2 << 8) | s.rt;
        torch.tripAlarm = s.alarm_stage;
        ++s.faults;
        powerDown();
    } else if (mach_absolute_time() >= torch.deadline) {
        ++s.timeouts;
        powerDown();
    }
}

void watchdog(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "xuanyuan-torch");
    auto *lock = torch.lock;
    IOLockLock(lock);
    for (;;) {
        if (!torch.state.lit && !torch.offPending) {
            assert_wait(&torch, THREAD_UNINT);
            IOLockUnlock(lock);
            thread_block(THREAD_CONTINUE_NULL);
            IOLockLock(lock);
            continue;
        }
        monitorSafetyLocked();
        if (torch.state.lit || torch.offPending) {
            uint64_t deadline;
            clock_interval_to_deadline(kWatchdogMs, kMs, &deadline);
            if (!torch.offPending && deadline > torch.deadline) deadline = torch.deadline;
            IOLockSleepDeadline(lock, &torch, deadline, THREAD_UNINT);
        }
    }
}

void probe()
{
    auto &s = torch.state;
    s.apid = torch.alarmApid = kMissingApid;
    s.owner = 0xffu;
    Window core{}, config{};
    if (core.open(0x0c400000, 0x3000, kIOMapReadOnly) && core.base[0] == 0x70020000u &&
        config.open(0x0c42d000, 0x4000, kIOMapReadOnly)) {
        const uint32_t count = core.base[1] & 0x7ffu;
        for (uint32_t apid = 0; count <= 1024 && apid < count; ++apid) {
            const uint32_t ppid = (core.base[0x2000 / 4 + apid] >> 8) & 0xfffu;
            const uint32_t owner = config.base[apid] & 7u;
            if (ppid == 0x1eeu && owner == 0 && s.apid == kMissingApid) {
                s.apid = apid;
                s.owner = owner;
            }
            if (ppid == 0x10au && torch.alarmApid == kMissingApid) torch.alarmApid = apid;
        }
    }
    core.close();
    config.close();

    s.found = s.apid != kMissingApid;
    if (torch.observer.open(0x0c440000, 0x8000)) {
        readReg(torch.alarmApid, 0x05, torch.alarmSubtype);
        refreshSafety();
        if (s.found) {
            uint8_t strobe0, strobe3;
            const bool channel = torch.channel.open(0x0c500000ULL + 0x1000ULL * s.apid, 0x1000);
            readFlash(0x00, torch.revision);
            readFlash(0x04, s.type);
            readFlash(0x05, s.subtype);
            bool defaults = readFlash(kTimer0, torch.origTimer0);
            defaults = readFlash(kTimer3, torch.origTimer3) && defaults;
            defaults = readFlash(kResolution, torch.origIres) && defaults;
            const bool outputs = refreshOutputs();
            bool strobes = readFlash(kStrobe0, strobe0);
            strobes = readFlash(kStrobe3, strobe3) && strobes;
            torch.timer0 = torch.origTimer0;
            torch.timer3 = torch.origTimer3;
            torch.ires = torch.origIres;
            s.ready = s.found && s.type == 0x18u && s.subtype == 0x07u;
            s.writable = s.ready && s.owner == 0 && channel && defaults && outputs && strobes;
        }
    }
    kprintf("XGPU XTORCH PROBE found=%u apid=%u owner=%u type=0x%02x sub=0x%02x st1=0x%02x st2=0x%02x rt=0x%02x tmr0=0x%02x tmr3=0x%02x ires=0x%02x alarm_apid=%u alarm_sub=0x%02x alarm_st=0x%02x\n",
            s.found, s.apid, s.owner, s.type, s.subtype, s.st1, s.st2, s.rt, torch.timer0, torch.timer3,
            torch.ires, torch.alarmApid, torch.alarmSubtype, torch.alarmStatus);
}

int stateSysctl SYSCTL_HANDLER_ARGS
{
    XuanyuanTorchState s{};
    uint32_t timer0 = 0, timer3 = 0, ires = 0, trip = 0, tripAlarm = 0;
    uint32_t failReg = 0;
    bool darkRead = false;
    auto *lock = __atomic_load_n(&publishedLock, __ATOMIC_ACQUIRE);
    if (lock) {
        IOLockLock(lock);
        monitorSafetyLocked();
        // Read the actual outputs for every dark snapshot. Never infer dark
        // from cached values, and never start a new load after a mismatch.
        if (torch.state.ready && torch.state.writable && !torch.state.lit &&
            !torch.offPending && !torch.quiesced) {
            const auto &out = torch.state;
            darkRead = refreshOutputs() && !out.mod_en && !out.led_en && !out.it0 && !out.it3;
            if (!darkRead) torch.state.broken = 1;
        }
        if (torch.offPending) thread_wakeup(&torch);
        failReg = torch.verifyFail;
        s = torch.state;
        if (torch.quiesced) s.writable = 0;
        timer0 = torch.timer0;
        timer3 = torch.timer3;
        ires = torch.ires;
        trip = torch.trip;
        tripAlarm = torch.tripAlarm;
        IOLockUnlock(lock);
    }
    char line[512];
    snprintf(line, sizeof(line),
             "found=%u apid=%u owner=%u type=0x%02x sub=0x%02x ready=%u writable=%u lit=%u level=%u ma=%u code=%u "
             "mod=0x%02x en=0x%02x it0=0x%02x it3=0x%02x st1=0x%02x st2=0x%02x rt=0x%02x tmr0=0x%02x tmr3=0x%02x "
             "ires=0x%02x alarm=0x%02x temp_cc=%d overheated=%u broken=%u sets=%u faults=%u timeouts=%u wd_trip=0x%06x wd_alarm=0x%02x dark_read=%u fail_reg=0x%02x",
             s.found, s.apid, s.owner, s.type, s.subtype, s.ready, s.writable, s.lit, s.level, s.ma, s.code,
             s.mod_en, s.led_en, s.it0, s.it3, s.st1, s.st2, s.rt, timer0, timer3, ires, s.alarm_stage,
             s.temp_cc, s.overheated, s.broken, s.sets, s.faults, s.timeouts, trip, tripAlarm, unsigned(darkRead), failReg);
    return sysctl_handle_string(oidp, line, sizeof(line), req);
}

int levelSysctl SYSCTL_HANDLER_ARGS
{
    XuanyuanTorchState s{};
    xuanyuan_torch_get_state(&s);
    int level = int(s.level);
    const int error = sysctl_handle_int(oidp, &level, 0, req);
    if (error || !req->newptr) return error;
    return xuanyuan_torch_set_level(uint32_t(level), nullptr);
}
} // namespace

SYSCTL_DECL(_kern);
#if XNU_KERNEL_PRIVATE
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_torch_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                  0, 0, stateSysctl, "A", "Xuanyuan PMIC torch state");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_torch_level, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  0, 0, levelSysctl, "I", "Xuanyuan PMIC torch level");
#else
SYSCTL_PROC(_kern, OID_AUTO, xuanyuan_torch_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            0, 0, stateSysctl, "A", "Xuanyuan PMIC torch state");
SYSCTL_PROC(_kern, OID_AUTO, xuanyuan_torch_level, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            0, 0, levelSysctl, "I", "Xuanyuan PMIC torch level");
#endif

extern "C" void xuanyuan_torch_init(void)
{
    static bool started;
    if (__atomic_exchange_n(&started, true, __ATOMIC_ACQ_REL)) return;
    if (!xuanyuan_spmi_lock() || !(torch.lock = IOLockAlloc())) return;
    probe();
    if (torch.state.writable) {
        thread_t thread = THREAD_NULL;
        if (kernel_thread_start(watchdog, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
        else torch.state.writable = 0;
    }
    __atomic_store_n(&publishedLock, torch.lock, __ATOMIC_RELEASE);
    sysctl_register_oid(&sysctl__kern_xuanyuan_torch_state);
    sysctl_register_oid(&sysctl__kern_xuanyuan_torch_level);
}

extern "C" int xuanyuan_torch_set_level(uint32_t permille, uint32_t *applied_out)
{
    if (permille > 1000) return EINVAL;
    auto *lock = __atomic_load_n(&publishedLock, __ATOMIC_ACQUIRE);
    if (!lock) return ENXIO;
    IOLockLock(lock);
    auto &s = torch.state;
    int rc = 0;
    if (!s.ready || !s.writable || torch.quiesced || (s.broken && permille)) {
        rc = ENXIO;
    } else if (!permille) {
        if (!s.lit && !s.level && !s.broken && !s.mod_en && !s.led_en &&
            !s.it0 && !s.it3 && !s.faults && !s.timeouts && !s.overheated && !torch.offPending) {
            if (applied_out) *applied_out = 0;
            IOLockUnlock(lock);
            return 0;
        }
        if (!powerDown()) rc = EIO;
    } else if (s.faults || s.timeouts || torch.offPending) {
        // Latch every protection trip until reboot. A later brightness event
        // must never re-energize the LEDs. The zero-level path stays available.
        if (s.lit || torch.offPending) powerDown();
        rc = EIO;
    } else if (!refreshSafety() || (s.lit && mach_absolute_time() >= torch.deadline)) {
        if (s.lit && mach_absolute_time() >= torch.deadline) ++s.timeouts;
        else {
            torch.trip = (s.st1 << 16) | (s.st2 << 8) | s.rt;
            torch.tripAlarm = s.alarm_stage;
            ++s.faults;
        }
        if (s.lit) powerDown();
        rc = EBUSY;
    } else {
        const uint32_t ma = 10 + ((permille - 1) * 70) / 999;
        const uint8_t code = uint8_t(ma / 5 - 1); // 1..15 throughout this range.
        if (powerOn(code)) {
            // A level change must never extend the continuous-on limit.
            if (!s.lit) clock_interval_to_deadline(kMaxOnMs, kMs, &torch.deadline);
            s.lit = 1;
            s.level = permille;
            s.code = code;
            s.ma = (code + 1u) * 5u;
            logSet(0);
        } else {
            kprintf("XGPU XTORCH ON_FAIL lit=%u broken=%u st1=%x st2=%x rt=%x alarm=%x mod=%x led=%x it0=%x it3=%x\n",
                    s.lit, s.broken, s.st1, s.st2, s.rt, s.alarm_stage, s.mod_en, s.led_en, s.it0, s.it3);
            // Save the last sampled trip before shutdown can replace evidence.
            torch.trip = (s.st1 << 16) | (s.st2 << 8) | s.rt;
            torch.tripAlarm = s.alarm_stage;
            s.broken = 1;
            ++s.faults;
            powerDown();
            rc = EIO;
        }
    }
    if (!rc) ++s.sets;
    if (applied_out) *applied_out = s.level;
    thread_wakeup(&torch);
    IOLockUnlock(lock);
    return rc;
}

extern "C" void xuanyuan_torch_get_state(XuanyuanTorchState *out)
{
    if (!out) return;
    auto *lock = __atomic_load_n(&publishedLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        *out = {};
        return;
    }
    IOLockLock(lock);
    monitorSafetyLocked();
    if (torch.offPending) thread_wakeup(&torch);
    *out = torch.state;
    if (torch.quiesced) out->writable = 0;
    IOLockUnlock(lock);
}

extern "C" void xuanyuan_torch_quiesce(void)
{
    auto *lock = __atomic_load_n(&publishedLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    torch.quiesced = true;
    if (torch.state.writable && (!torch.state.broken || torch.offPending)) powerDown();
    thread_wakeup(&torch);
    IOLockUnlock(lock);
}
