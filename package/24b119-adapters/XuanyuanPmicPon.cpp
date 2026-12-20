// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared SPMI reader for the xuanyuan power and volume keys.
//
// XuanyuanHwProbe.cpp already walks the PMIC arbiter once at boot and prints what it found. The power key needs a
// repeating read instead, so this file owns the discovery, keeps the observer aperture mapped for the rest of the
// boot, and exposes a two-function interface: xuanyuan_pmic_pon_read() for a raw status byte and
// xuanyuan_pmic_pon_pressed() for the debounced-friendly boolean. XuanyuanButtonHid.cpp is the only consumer
// (boot arg xpk=1).
//
// Android DT: SPMI bus 0 / EE0 with core 0x0c400000, cnfg 0x0c42d000 and obsrvr 0x0c440000. V7 maps PPIDs
// through core+0x2000 and bus-local owners from cnfg+0; the PON peripheral is PPID 0x013 and identifies with
// 0x0901 at register 4. Register 0x10 is the real-time key status; bit 7 is the KPDPWR line (the boot probe
// printed the same bit as "power").
//
// No write is issued except the observer command word that starts each read transaction, and those two
// read transactions (id at register 4, status at register 0x10) are the only ones allowed through.
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <stdint.h>
extern "C" IOLock *xuanyuan_spmi_lock(void);

namespace {

constexpr uint64_t coreBase = 0x0c400000;
constexpr uint64_t configBase = 0x0c42d000;
constexpr uint64_t observerBase = 0x0c440000;
constexpr unsigned coreBytes = 0x3000;
constexpr unsigned configBytes = 0x4000;
constexpr unsigned observerBytes = 0x8000;
constexpr unsigned ponPpid = 0x013;
constexpr unsigned ponIdentification = 0x0901;
constexpr unsigned ponStatusRegister = 0x10;
constexpr uint32_t ponPressedBit = 0x80;
// PM8550 USID 1, GPIO6 lies at 0x8800 + (6 - 1) * 0x100.
constexpr unsigned volumeUpPpid = 0x18d;
constexpr unsigned volumeUpIdentification = 0x1310;
constexpr unsigned gpioStatusRegister = 0x10;
constexpr uint32_t arbiterVersion = 0x70020000;

enum class Access { ReadOnly, PmicObserver };

// Same register contract as XuanyuanHwProbe.cpp::Registers, reduced to the reads this file performs.
class Aperture {
    IOMemoryDescriptor *descriptor = nullptr;
    IOMemoryMap *mapping = nullptr;
    const unsigned length;
    const Access access;

    bool contains(unsigned offset) const {
        return mapping && !(offset & 3) && offset <= length - sizeof(uint32_t);
    }

public:
    Aperture(uint64_t physical, unsigned bytes, Access mode)
        : descriptor(IOMemoryDescriptor::withPhysicalAddress(
              physical, bytes, mode == Access::ReadOnly ? kIODirectionIn : kIODirectionInOut)),
          mapping(descriptor ? descriptor->map(kIOMapInhibitCache |
              (mode == Access::ReadOnly ? kIOMapReadOnly : 0)) : nullptr),
          length(bytes), access(mode) {}
    ~Aperture() {
        if (mapping)
            mapping->release();
        if (descriptor)
            descriptor->release();
    }
    Aperture(const Aperture &) = delete;
    Aperture &operator=(const Aperture &) = delete;

    bool mapped() const { return mapping != nullptr; }

    uint32_t read(unsigned offset) const {
        if (!contains(offset))
            return UINT32_MAX;
        const auto *reg = reinterpret_cast<const volatile uint32_t *>(
            mapping->getVirtualAddress() + offset);
        uint32_t value = *reg;
        __asm__ volatile("dsb sy" ::: "memory");
        return value;
    }

    // PMIC arbiter v7 observer aperture for EE0. Only the key probe's identification and real-time status
    // transactions are allowed, exactly as in the boot probe.
    bool readPmic(unsigned apid, unsigned reg, unsigned bytes, uint32_t &value) const {
        const unsigned channel = apid * 0x20;
        const bool allowed = (reg == 4 && bytes == 2) || (reg == 0x10 && bytes == 1);
        if (access != Access::PmicObserver || apid >= 1024 || !contains(channel + 0x18) || !allowed)
            return false;
        auto *command = reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress() + channel);
        // One bounded observer transaction, on the button poller thread.
        auto *lock = xuanyuan_spmi_lock();
        if (!lock) return false;
        IOLockLock(lock);
        *command = (1u << 27) | (reg << 4) | (bytes - 1);
        __asm__ volatile("dsb sy" ::: "memory");
        uint32_t status = 0;
        for (unsigned elapsed = 0; elapsed < 2000; elapsed += 5) {
            status = read(channel + 8);
            if (status & 1)
                break;
            IODelay(5);
        }
        const bool done = (status & 0xf) == 1;
        if (done) value = read(channel + 0x18);
        IOLockUnlock(lock);
        return done;
    }
};

// Discovery runs once. A failed discovery is not retried: the arbiter layout does not change at runtime, and a
// retry loop would only add SPMI traffic to every poll.
struct PonState {
    Aperture *observer;      // mapped in place on first use, never released
    unsigned apid;
    unsigned attempted;
    unsigned ready;
    unsigned firstSample;
    unsigned readErrors;
    unsigned raw;
    int lastResult;
};

PonState pon = {nullptr, 0, 0, 0, 0, 0, 0, -1};

// The PON channel is the bus-local channel whose route carries PPID 0x013. Several can exist (one per system that
// may write through it); as Linux and the reference PMIC button driver choose, take the first one this execution
// environment owns, and otherwise the first one at all. Every match is logged so a surprising map is visible.
bool discover(unsigned ppid, unsigned &apid, bool requireOwner)
{
    const char *tag = requireOwner ? "XVUP" : "XPON";
    Aperture core(coreBase, coreBytes, Access::ReadOnly);
    Aperture config(configBase, configBytes, Access::ReadOnly);
    if (!core.mapped() || !config.mapped()) {
        kprintf("%s DISCOVER core=%u config=%u\n", tag, core.mapped(), config.mapped());
        return false;
    }
    const uint32_t version = core.read(0);
    const unsigned channels = core.read(4) & 0x7ff;
    kprintf("%s ARB version=%08x channels=%u\n", tag, version, channels);
    if (version != arbiterVersion || !channels || channels > 1024)
        return false;
    bool found = false, owned = false;
    for (unsigned channel = 0; channel < channels; ++channel) {
        const uint32_t route = core.read(0x2000 + 4 * channel);
        if (((route >> 8) & 0xfff) != ppid)
            continue;
        const uint32_t owner = config.read(4 * channel) & 7;
        kprintf("%s MAP ppid=%03x channel=%u route=%08x owner=%u\n", tag, ppid, channel, route, owner);
        if (requireOwner && owner != 0)
            continue;
        if (!found || (!owned && owner == 0)) {
            found = true;
            owned = owner == 0;
            apid = channel;
        }
    }
    if (!found)
        kprintf("%s UNREADY no-ppid=%03x\n", tag, ppid);
    return found;
}

} // namespace

// Returns 0 and the raw status byte, or -1 when the PON is not readable. The status byte is the whole register:
// bit 7 is the KPDPWR line and the remaining bits are logged unchanged so a latched-versus-level surprise shows
// up in the capture instead of being smoothed over.
extern "C" int xuanyuan_pmic_pon_read(unsigned *status)
{
    if (!pon.attempted) {
        pon.attempted = 1;
        unsigned apid = 0;
        if (discover(ponPpid, apid, false)) {
            pon.apid = apid;
            pon.observer = new Aperture(observerBase, observerBytes, Access::PmicObserver);
            uint32_t identification = 0;
            if (pon.observer && pon.observer->mapped() &&
                pon.observer->readPmic(apid, 4, 2, identification) &&
                (identification & 0xffff) == ponIdentification) {
                pon.ready = 1;
                kprintf("XPON READY ppid=%03x apid=%u id=%04x status-reg=%02x pressed-bit=%02x\n",
                    ponPpid, apid, identification & 0xffff, ponStatusRegister, ponPressedBit);
            } else {
                kprintf("XPON UNREADY apid=%u id=%04x mapped=%u\n", apid, identification & 0xffff,
                    pon.observer && pon.observer->mapped() ? 1u : 0u);
            }
        } else {
            kprintf("XPON UNREADY discover=0\n");
        }
    }
    if (!pon.ready || !pon.observer)
        return -1;
    uint32_t value = 0;
    if (!pon.observer->readPmic(pon.apid, ponStatusRegister, 1, value)) {
        if (!pon.readErrors++)
            kprintf("XPON READ-ERROR apid=%u reg=%02x\n", pon.apid, ponStatusRegister);
        return -1;
    }
    pon.raw = value & 0xff;
    if (!pon.firstSample++) {
        if (status)
            *status = pon.raw;
        kprintf("XPON SAMPLE raw=%02x pressed=%u\n", pon.raw, (pon.raw & ponPressedBit) ? 1u : 0u);
        return 0;
    }
    if (status)
        *status = pon.raw;
    return 0;
}

// Read the real-time input latch. Bit zero is clear when the stock active-low
// volume-up switch is held. The HID poller calls this after a successful PON read.
extern "C" int xuanyuan_pmic_volume_up_read(unsigned *raw)
{
    static bool attempted = false;
    static bool ready = false;
    static unsigned apid = 0;
    static bool first = true;
    static bool errorReported = false;

    if (!pon.ready || !pon.observer || !raw)
        return -1;
    if (!attempted) {
        attempted = true;
        uint32_t identification = 0;
        const bool found = discover(volumeUpPpid, apid, true);
        ready = found && pon.observer->readPmic(apid, 4, 2, identification) &&
            (identification & 0xffff) == volumeUpIdentification;
        kprintf("XVUP %s ppid=%03x apid=%u id=%04x status-reg=%02x\n",
            ready ? "READY" : "UNREADY", volumeUpPpid, apid, identification & 0xffff, gpioStatusRegister);
    }
    if (!ready)
        return -1;

    uint32_t value = 0;
    if (!pon.observer->readPmic(apid, gpioStatusRegister, 1, value)) {
        if (!errorReported) {
            errorReported = true;
            kprintf("XVUP READ-ERROR apid=%u reg=%02x\n", apid, gpioStatusRegister);
        }
        return -1;
    }
    *raw = value & 0xff;
    if (first) {
        first = false;
        kprintf("XVUP SAMPLE raw=%02x pressed=%u\n", *raw, !(*raw & 1));
    }
    return 0;
}
