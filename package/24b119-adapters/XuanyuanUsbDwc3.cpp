// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef XY_USB_HOST_ENABLED
#define XY_USB_HOST_ENABLED 0
#endif

#include "Adreno830Device.h"
#include "OriginalUsbXdciABI.h"
#if XY_USB_HOST_ENABLED
#include "OriginalUsbXhciABI.h"
#endif
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

extern "C" {
IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
IOReturn armcpu_spi_mask(uint32_t, bool);
IOReturn armcpu_spi_state_owned(uint32_t, uint32_t *);
uint64_t armcpu_spi_count(uint32_t);
int sm8750_smmu_configuration_take(uint32_t owner);
int sm8750_smmu_configuration_give(uint32_t owner);
extern kmod_info_t g_kernel_kmod_info;
void xuanyuan_usb_dwc3_static_init() __asm__("__GLOBAL__sub_I_XuanyuanUsbDwc3.cpp");
}

extern "C" IOLock *xuanyuan_spmi_lock(void);

class QcomDwc3Nub;
class QcomDwc3Xdci;

namespace {
constexpr uint64_t kCore = 0x0a600000, kAppleWindow = 0x0a60c000, kQscratch = 0x0a6f8800;
constexpr size_t kScratchOffset = kQscratch & 0xfff;
constexpr unsigned kQscr08 = kScratchOffset + 0x08, kQscr10 = kScratchOffset + 0x10;
constexpr unsigned kQscr30 = kScratchOffset + 0x30;
constexpr unsigned kUsbBcr = 0x39000, kUsbGdsc = 0x39004, kQusb2PhyBcr = 0x12000;
constexpr unsigned kMasterCbcr = 0x39018, kSleepCbcr = 0x39028, kMockUtmiCbcr = 0x3902c;
constexpr unsigned kCfgNocAxiCbcr = 0x3908c, kAggreAxiCbcr = 0x39090;
constexpr uint32_t kGdscOn = 1u << 31, kClockOff = 1u << 31;
constexpr uint32_t kUnread = 0xffffffffu;
constexpr uint32_t kIrq = 165, kSid = 0x40, kSmmuOwner = 0x55534220; // USB
constexpr unsigned kSmmuBytes = 0x100000;
constexpr uint32_t kSmmuFaultMask = 0x800001feu; // FSR format bit 10 is not a fault.
constexpr uint32_t kGctl = 0x110, kGsnpsid = 0x120, kGusb2 = 0x200, kGusb3 = 0x2c0;
constexpr uint64_t kTcsrBase = 0x0f204000, kM31PhyBase = 0x088e3000;
constexpr unsigned kUsb2ClkrefEn = 0x2008; // TCSR_USB2_CLKREF_EN at 0x0f206008
constexpr unsigned kEventAddrLo = 0x400, kEventAddrHi = 0x404, kEventSize = 0x408;
constexpr unsigned kEventCount = 0x40c;
constexpr uint32_t kDcfg = 0x700, kDctl = 0x704, kDalePena = 0x720, kDsts = 0x70c;
constexpr uint32_t kDevten = 0x708;
bool gSuperSpeed = false;
enum Role : unsigned { Detached, Device, Host };

void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }

struct Region {
    IOMemoryMap *map;
    volatile uint32_t *va;
    uint32_t read(unsigned offset) const { return va[offset / 4]; }
    void write(unsigned offset, uint32_t value) const { va[offset / 4] = value; }
    bool open(uint64_t address, size_t size, IOOptionBits options = 0) {
        IODeviceMemory *memory = IODeviceMemory::withRange(address, size);
        map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache | options) : nullptr;
        OSSafeReleaseNULL(memory);
        va = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
        return va != nullptr;
    }
};

struct TemporaryRegion : Region {
    ~TemporaryRegion() { OSSafeReleaseNULL(map); }
};

Region gGcc, gScratch, gCore, gSmmu;
IOBufferMemoryDescriptor *gTable;
IOLock *gLifecycle;
IOLock *gSetPropsKeysLock;
IOSimpleLock *gIrqLock;
bool gStartedWorker, gStopping, gDeviceEnabled, gScratchOwned;
int gVbusState = -1;
unsigned gRole;
QcomDwc3Nub *gDeviceNub;
QcomDwc3Xdci *gDevice;

struct DwcTraceSnapshot {
    uint32_t gsbuscfg0, gsbuscfg1, gsts, gtxfifo0, grxfifo0, hw0, hw6, hw7;
    uint32_t params[4];
    uint8_t devDesc[18], ep0Snap[64], lastSetup[8];
    unsigned ep0Length;
    bool hasDevDesc, hasSetup;
};

struct Diagnostics {
    int stage, slot, bank, xdciLoad, xhciLoad, resetRc;
    unsigned id, replaced, started, powerOn, powerOff, irqs, quiesceCalls, gfsr, fsr;
    uint32_t qscr08_before, qscr08_after;
    int smmuStep;
    uint32_t smmuId0, smmuId1, smmuScr0;
    uint32_t smmuMatchSmr, smmuMatchS2cr;
    IOReturn cableRc = kIOReturnNotReady;
    int pwrState = -1;
    int nubPwr = -1;
    int rootPwr = -1;
    uint32_t nubSetCalls = 0;
    IOReturn directSpsRc = kIOReturnNotReady;
    uint32_t cableRetries = 0;
    uint32_t fsReenumerate = 0, fsState = 0;
    unsigned vrmMask = 0, vrmOk = 0;
    int xoRc = -ENXIO, sn2Rc = -ENXIO;
    volatile uint32_t gccBefore[8] = {}; // Retain snapshots for the kernel debugger.
    unsigned clkMask = 0, rcgOk = 0;
    uint32_t tcsrBefore = kUnread, tcsrAfter = kUnread;
    int repApid = -1;
    uint32_t repBefore08 = kUnread, repBefore46 = kUnread, repAfter08 = kUnread;
    unsigned repOk = 0;
    volatile uint32_t phyBefore[5] = {};
    unsigned phyErr = 0;
    uint32_t eudVal = kUnread;
    volatile uint32_t setPropsCalls = 0;
    volatile IOReturn setPropsLastRc = kIOReturnNotReady;
    char setPropsKeys[128] = {};
    uint32_t rstTcsr = kUnread, rstRep08 = kUnread;
    uint32_t rstPhy50 = kUnread, rstPhy54 = kUnread, rstPhy64 = kUnread;
    uint32_t rstPhy94 = kUnread, rstPhyb8 = kUnread, rstReinit = 0;
    struct IrqSample {
        uint32_t n, evcnt, dsts, dcfg, dctl, dalepena;
        uint8_t setup[8], ep0[16];
        uint8_t hasSetup, hasEp0;
    };
    IrqSample irqLog[32] = {};
    uint32_t irqLogged = 0;
    uint64_t irqFirstAt = 0;
    uint64_t evPhys = 0;
    uint32_t evSiz = 0, evCountCaptured = 0;
    uint32_t evWords[96] = {};
    DwcTraceSnapshot dwc = {};
};
Diagnostics gDiag = {0, -1, -1, -1, -1, -1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

// AppleUSBXDCI log layout in 24B119.
constexpr unsigned kXdciDebugFlags = 0x1f4;
constexpr unsigned kXdciLogBufSize = 0x2638;
constexpr unsigned kXdciLogBufStart = 0x2640;
constexpr unsigned kXdciLogBufCursor = 0x2648;
constexpr uint32_t kXdciLogBytes = 16384u;

// IOUSBDeviceController layout in 24B119.
constexpr unsigned kEp0BufferOffset = 0x0f8, kEp0LengthOffset = 0x100;
constexpr unsigned kDeviceDescriptorOffset = 0x138, kEp0RequestOffset = 0x1e8;
constexpr unsigned kSetupOffset = 16;
constexpr uint8_t kStringDescriptor = 3;

bool kernelRange(uintptr_t address, size_t bytes)
{
    return address >= 0xffff000000000000ULL && bytes && bytes - 1 <= UINTPTR_MAX - address;
}

const volatile uint8_t *controllerBuffer(uintptr_t base, unsigned offset)
{
    return *reinterpret_cast<const uint8_t *const volatile *>(base + offset);
}

bool readSetup(uintptr_t base, uint8_t (&setup)[8])
{
    const auto *request = controllerBuffer(base, kEp0RequestOffset);
    if (!kernelRange(reinterpret_cast<uintptr_t>(request), kSetupOffset + sizeof(setup))) return false;
    for (unsigned i = 0; i < sizeof(setup); ++i) setup[i] = request[kSetupOffset + i];
    return true;
}

unsigned readEp0(uintptr_t base, uint8_t *output, unsigned capacity, const uint8_t *setup)
{
    const auto *buffer = controllerBuffer(base, kEp0BufferOffset);
    const uint32_t length = *reinterpret_cast<const volatile uint32_t *>(base + kEp0LengthOffset);
    unsigned count = length < capacity ? length : capacity;
    if (count < 2 || !kernelRange(reinterpret_cast<uintptr_t>(buffer), count)) return 0;
    const uint8_t descriptorLength = buffer[0], type = buffer[1];
    if (type == kStringDescriptor) {
        // USB string payloads can contain device identifiers.
        output[0] = descriptorLength;
        output[1] = type;
        for (unsigned i = 2; i < capacity; ++i) output[i] = 0;
        return count;
    }

    // Bounds from GET_DESCRIPTOR keep stale bytes and other EP0 traffic out of the trace.
    if (!setup || setup[0] != 0x80 || setup[1] != 6 || setup[3] != type) return 0;
    const unsigned requested = unsigned(setup[6]) | (unsigned(setup[7]) << 8);
    if (count > requested) count = requested;
    unsigned extent = descriptorLength;
    switch (type) {
    case 1: // Device
        if (descriptorLength != 18) return 0;
        break;
    case 6: // Device qualifier
        if (descriptorLength != 10) return 0;
        break;
    case 2: // Configuration
    case 7: // Other speed configuration
        if (descriptorLength != 9 || count < 4) return 0;
        extent = unsigned(buffer[2]) | (unsigned(buffer[3]) << 8);
        if (extent < descriptorLength) return 0;
        break;
    default:
        return 0;
    }
    if (count > extent) count = extent;
    if (count < 2) return 0;

    output[0] = descriptorLength;
    output[1] = type;
    for (unsigned i = 2; i < count; ++i) output[i] = buffer[i];
    uint8_t currentSetup[8];
    if (controllerBuffer(base, kEp0BufferOffset) != buffer || buffer[0] != descriptorLength ||
        buffer[1] != type || !readSetup(base, currentSetup) ||
        memcmp(currentSetup, setup, sizeof(currentSetup)) != 0) {
        for (unsigned i = 0; i < capacity; ++i) output[i] = 0;
        return 0;
    }
    return count;
}

void stage(int value) { __atomic_store_n(&gDiag.stage, value, __ATOMIC_RELEASE); }
bool stopping() { return __atomic_load_n(&gStopping, __ATOMIC_ACQUIRE); }
bool vbusPresent() { return __atomic_load_n(&gVbusState, __ATOMIC_ACQUIRE) != 0; }

bool waitBits(const Region &region, unsigned offset, uint32_t mask, uint32_t value, unsigned pollUs = 10)
{
    for (unsigned i = 0; i < 1000; ++i) {
        if ((region.read(offset) & mask) == value) return true;
        IODelay(pollUs);
    }
    return false;
}

void voteUsbRails()
{
    const auto *db = adreno830_cmd_db();
    const auto *io = adreno830_drv2_io();
    if (!db || db->bytes != Sm8750CmdDbBytes || !io) return;

    constexpr struct { const char *name; uint32_t mv, mode; } rails[] = {
        {"ldod2", 880, 7}, {"ldof1", 880, 7}, {"ldog3", 1200, 7},
        {"ldob15", 1800, 7}, {"ldob5", 3100, 7},
    };
    Sm8750RpmhResult vote = {};
    for (unsigned i = 0; i < sizeof(rails) / sizeof(rails[0]); ++i) {
        const auto &rail = rails[i];
        uint32_t addr = 0;
        if (Sm8750CmdDbVrm(db, rail.name, &addr)) continue;
        const Sm8750RpmhCmd commands[] = {{addr, rail.mv}, {addr + 8, rail.mode}, {addr + 4, 1}};
        if (!Sm8750RpmhWriteActive(io, commands, 3, 7, &vote)) {
            gDiag.vrmMask |= 1u << i;
            ++gDiag.vrmOk;
        }
    }

    Sm8750RpmhArc xo = {};
    unsigned count = 0;
    gDiag.xoRc = Sm8750CmdDbArc(db, "xo.lvl", &xo.addr, xo.vlvl, &count);
    if (!gDiag.xoRc) {
        xo.count = count;
        xo.present = 1;
        // XO on is hardware level 3. The ARC lookup takes a virtual level.
        constexpr unsigned kXoOnHlvl = 3;
        Sm8750RpmhCmd command = {xo.addr, 0};
        gDiag.xoRc = Sm8750RpmhRange;
        if (count > kXoOnHlvl && xo.vlvl[kXoOnHlvl])
            gDiag.xoRc = Sm8750RpmhArcLevel(&xo, xo.vlvl[kXoOnHlvl], &command.data);
        if (gDiag.xoRc || command.data != kXoOnHlvl)
            gDiag.xoRc = Sm8750RpmhArcTop(&xo, &command.data);
        if (!gDiag.xoRc) gDiag.xoRc = Sm8750RpmhWriteActive(io, &command, 1, 1, &vote);
    }

    constexpr uint32_t kUsbPeakKbps = 700000;
    Sm8750RpmhCmd sn2 = {};
    uint32_t unit = 0;
    uint16_t width = 0;
    uint8_t vcd = 0;
    gDiag.sn2Rc = Sm8750CmdDbBcm(db, "SN2", &sn2.addr, &unit, &width, &vcd);
    if (gDiag.sn2Rc) {
        Sm8750CmdDbEntry entry = {};
        gDiag.sn2Rc = Sm8750CmdDbFind(db, "SN2", Sm8750CmdDbSlaveBcm, &entry);
        if (gDiag.sn2Rc) return;
        sn2.addr = entry.addr;
        unit = 0;
    }
    uint32_t units = unit ? kUsbPeakKbps * 1000u / unit : kUsbPeakKbps;
    if (!units) units = 1;
    if (units > Sm8750RpmhBcmVoteMask) units = Sm8750RpmhBcmVoteMask;
    sn2.data = Sm8750BcmCommand(1, 1, units, units);
    gDiag.sn2Rc = Sm8750RpmhWriteActive(io, &sn2, 1, 1, &vote);
}

void pulseReset(unsigned offset, unsigned delayUs)
{
    gGcc.write(offset, gGcc.read(offset) | 1u);
    barrier();
    IODelay(delayUs);
    gGcc.write(offset, gGcc.read(offset) & ~1u);
    barrier();
}

bool updateUsbRcg(unsigned cmd, uint32_t sourceAndDivider)
{
    const unsigned cfg = cmd + 4;
    gGcc.write(cfg, (gGcc.read(cfg) & ~0x71fu) | sourceAndDivider);
    barrier();
    gGcc.write(cmd, gGcc.read(cmd) | 1u);
    barrier();
    return waitBits(gGcc, cmd, 1u, 0);
}

bool clocksAndResets()
{
    constexpr unsigned registers[] = {
        kUsbBcr, kUsbGdsc, kMasterCbcr, kSleepCbcr, kMockUtmiCbcr,
        kCfgNocAxiCbcr, kAggreAxiCbcr, kQusb2PhyBcr,
    };
    for (unsigned i = 0; i < sizeof(registers) / sizeof(registers[0]); ++i)
        gDiag.gccBefore[i] = gGcc.read(registers[i]);

    TemporaryRegion tcsr{};
    if (!tcsr.open(kTcsrBase, 0x4000)) return false;
    gDiag.tcsrBefore = tcsr.read(kUsb2ClkrefEn);

    pulseReset(kUsbBcr, 20);
    gDiag.rcgOk = updateUsbRcg(0x39030, (1u << 8) | 5u); // GPLL0_MAIN / 3, 200 MHz
    gDiag.rcgOk += updateUsbRcg(0x39048, 0); // BI_TCXO, 19.2 MHz

    constexpr unsigned branches[] = {
        kAggreAxiCbcr, kCfgNocAxiCbcr, kMasterCbcr, kMockUtmiCbcr, kSleepCbcr,
    };
    for (unsigned i = 0; i < sizeof(branches) / sizeof(branches[0]); ++i) {
        const unsigned cbcr = branches[i];
        gGcc.write(cbcr, gGcc.read(cbcr) | 1u);
        barrier();
        if (waitBits(gGcc, cbcr, kClockOff, 0, 100)) gDiag.clkMask |= 1u << i;
    }

    tcsr.write(kUsb2ClkrefEn, tcsr.read(kUsb2ClkrefEn) | 1u);
    barrier();
    gDiag.tcsrAfter = tcsr.read(kUsb2ClkrefEn);
    if (gDiag.clkMask != 0x1fu || gDiag.rcgOk != 2 || !(gDiag.tcsrAfter & 1u) ||
        !(gGcc.read(kUsbGdsc) & kGdscOn))
        return false;

    return true;
}

// The caller holds the shared SPMI lock and has validated the repeater APID.
bool repeaterTransfer(const Region &window, unsigned base, unsigned reg, uint32_t &value,
                      bool write, uint64_t deadline = 0)
{
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        if (deadline && mach_absolute_time() >= deadline) return false;
        if (attempt) IODelay(50 * attempt);
        if (deadline && mach_absolute_time() >= deadline) return false;
        if (write) {
            window.write(base + 0x10, value);
            barrier();
        }
        window.write(base, (write ? 0u : 1u << 27) | (reg << 4));
        barrier();
        for (unsigned poll = 0; poll < 2000; ++poll) {
            if (deadline && mach_absolute_time() >= deadline) return false;
            const uint32_t status = window.read(base + 0x08);
            if (status & 1u) {
                if ((status & 0xfu) != 1u) break;
                if (!write) value = window.read(base + 0x18) & 0xffu;
                return true;
            }
            IODelay(1);
        }
    }
    return false;
}

bool isRepeaterPpid(uint32_t apidEntry)
{
    const uint32_t ppid = (apidEntry >> 8) & 0xfffu;
    if (ppid == 0x1eeu) return false; // PM8550 flash LED
    return ppid == 0x7fdu; // PMIH010X eUSB2 repeater, SID 7 / peripheral 0xfd
}

bool initRepeater()
{
    TemporaryRegion core{}, config{}, observer{}, channel{};
    if (!core.open(0x0c400000, 0x3000, kIOMapReadOnly) || core.read(0) != 0x70020000u ||
        !config.open(0x0c42d000, 0x4000, kIOMapReadOnly))
        return false;

    const unsigned count = core.read(4) & 0x7ffu;
    if (count > 1024) return false;
    int repeaterApid = -1;
    for (unsigned apid = 0; apid < count; ++apid) {
        if (!isRepeaterPpid(core.read(0x2000 + 4 * apid))) continue;
        const uint32_t owner = config.read(4 * apid) & 7u;
        if (repeaterApid < 0 || owner == 0) repeaterApid = int(apid);
        if (owner == 0) break;
    }
    __atomic_store_n(&gDiag.repApid, repeaterApid, __ATOMIC_RELAXED);
    if (repeaterApid < 0) return false;
    const unsigned apid = unsigned(repeaterApid);
    if (!observer.open(0x0c440000, 0x8000) ||
        !channel.open(0x0c500000ULL + 0x1000ULL * apid, 0x1000))
        return false;
    auto *lock = xuanyuan_spmi_lock();
    if (!lock) return false;

    const unsigned obs = 0x20 * apid;
    IOLockLock(lock);
    gDiag.repOk = 0;
    if (isRepeaterPpid(core.read(0x2000 + 4 * apid)) &&
        repeaterTransfer(observer, obs, 0x08, gDiag.repBefore08, false) &&
        repeaterTransfer(observer, obs, 0x46, gDiag.repBefore46, false)) {
        constexpr struct { unsigned reg; uint32_t value; } settings[] = {

            {0x51, 0x0a}, {0x54, 0x04}, {0x57, 0x03}, // Xiaomi device-mode tuning
            {0xe8, 0x00}, {0xed, 0x00}, // FORCE_EN_5 and FORCE_VAL_5
        };
        // Match the PMIC driver's masked RPTR_EN pulse. Keep unrelated bits.
        uint32_t enable = gDiag.repBefore46 & 0x7fu;
        bool written = repeaterTransfer(channel, 0, 0x46, enable, true);
        enable |= 0x80u;
        written = written && repeaterTransfer(channel, 0, 0x46, enable, true);
        for (const auto &setting : settings) {
            if (!written) break;
            uint32_t value = setting.value;
            if (!repeaterTransfer(channel, 0, setting.reg, value, true)) {
                written = false;
                break;
            }
        }
        if (written) {
            IODelay(50);
            uint64_t deadline;
            clock_interval_to_deadline(5, kMillisecondScale, &deadline);
            for (unsigned poll = 0; poll < 50; ++poll) {
                if (!repeaterTransfer(observer, obs, 0x08, gDiag.repAfter08, false, deadline)) break;
                if (gDiag.repAfter08 & 0x80u) {
                    gDiag.repOk = 1;
                    break;
                }
                IODelay(100);
            }
        }
    }
    IOLockUnlock(lock);
    return gDiag.repOk != 0;
}

bool initM31Phy()
{
    TemporaryRegion phy{}, eud{};
    if (!eud.open(0x088e2000, 0x1000, kIOMapReadOnly)) return false;
    gDiag.eudVal = eud.read(0);
    if (!phy.open(kM31PhyBase, 0x1000)) return false;
    gDiag.phyErr = 0;

    constexpr unsigned registers[] = {0x50, 0x54, 0x64, 0x94, 0xb8};
    for (unsigned i = 0; i < sizeof(registers) / sizeof(registers[0]); ++i)
        gDiag.phyBefore[i] = phy.read(registers[i]);

    constexpr struct { unsigned reg; uint32_t mask, value; } sequence[] = {
        {0x94, 0x02, 1}, {0x50, 0x02, 1}, {0xb8, 0x01, 1},
        {0x54, 0x70, 6}, // FSEL, 38.4 MHz
        {0x16c, 0x0c, 0}, {0x17c, 0x0f, 7}, {0x168, 0x07, 0}, {0x15c, 0x03, 0},
        {0x64, 0x08, 1}, {0x64, 0x04, 1}, {0x3c, 0x01, 1}, {0x54, 0x02, 1},
        {0x54, 0x04, 0}, {0x50, 0x02, 0}, {0x64, 0x08, 0}, {0x94, 0x02, 0},
    };
    for (const auto &entry : sequence) {
        const uint32_t bits = (entry.value << __builtin_ctz(entry.mask)) & entry.mask;
        phy.write(entry.reg, (phy.read(entry.reg) & ~entry.mask) | bits);
        barrier();
        if ((phy.read(entry.reg) & entry.mask) != bits) ++gDiag.phyErr;
    }
    IOSleep(2);
    return gDiag.phyErr == 0;
}

bool finishHardwareBringUp(int failureStage = 0)
{
    kprintf("XGPU XUSB HW vrm=%u/0x%x clk=0x%x/rcg=%u tcsr=0x%x->0x%x "
            "rep=%d/0x%x->0x%x/ok=%u phy_err=%u eud=0x%x\n",
            gDiag.vrmOk, gDiag.vrmMask, gDiag.clkMask, gDiag.rcgOk, gDiag.tcsrBefore,
            gDiag.tcsrAfter, __atomic_load_n(&gDiag.repApid, __ATOMIC_RELAXED),
            gDiag.repBefore08, gDiag.repAfter08, gDiag.repOk, gDiag.phyErr, gDiag.eudVal);
    if (failureStage) stage(failureStage);
    return failureStage == 0;
}

bool validDwc3Id(uint32_t id)
{
    const auto family = id >> 16;
    return family == 0x5533 || family == 0x3331 || family == 0x3332;
}

// SM8750 xuanyuan only. Sun GCC IDs 25/27, not upstream reset ordinals.
// No role, switch, VBUS, SPMI or DP link operations here.
struct SsResources {
    uint32_t domain, aux, common, pipe, mux, ref, pad, cfg;
    bool acquired, pcs, clockChanged, pinChanged;
    bool inherited, resetTouched;
    uint32_t globalBcr, phyBcr, reject, selSaved, selActual, rawPin;
    bool swSelect;
} ss{};
Region ssTcsr{}, ssPad{}, ssQmp{};
unsigned ssStep;
uint32_t ssStatus = kUnread;
constexpr unsigned ssDomain=0x50018, ssGlobal=0x50008, ssPhy=0x50000;
constexpr unsigned ssAux=0x39064, ssCommon=0x39068, ssPipe=0x3906c;
constexpr unsigned ssMux=0x39070, ssRcg=0x39074, ssRef=0x3008;
constexpr uint64_t ssPin=0x0f13d000, ssBase=0x088e8000;
static void masked(const Region &r, unsigned o, uint32_t mask, uint32_t v)
{
    r.write(o, (r.read(o) & ~mask) | (v & mask));
    barrier();
}

void stopSs()
{
    if (!ss.acquired) return;
    Region &t=ssTcsr, &pin=ssPad, &q=ssQmp;
    if (ss.pcs) {
        q.write(0x1e40,0); barrier();
        (void)q.read(0x1e40);
        if (ss.swSelect) {
            q.write(0x10,ss.selSaved); barrier();
            ss.swSelect=false;
        }
        ss.pcs=false;
    }
    if (ss.resetTouched) {
        // Return to the firmware reset state only after PCS shutdown.
        masked(gGcc,ssGlobal,1,ss.globalBcr);
        masked(gGcc,ssPhy,1,ss.phyBcr);
    }
    if (!ss.inherited) {
        masked(gGcc,ssPipe,1,0);
        masked(gGcc,ssMux,3,ss.mux);
        masked(gGcc,ssPipe,1,ss.pipe);
        masked(gGcc,ssAux,1,ss.aux);
        masked(gGcc,ssCommon,1,ss.common);
    }
    if (ss.clockChanged) updateUsbRcg(ssRcg,ss.cfg & 0x71fu);
    masked(t,ssRef,1,ss.ref);
    if (ss.pinChanged && (pin.read(0)&0x3ffu)==9)
        masked(pin,0,0x1ffu,ss.pad);
    if (ss.domain & 1u) masked(gGcc,ssDomain,1,1);
    ss.acquired=false;
}

bool prepareSs()
{
    Region &t=ssTcsr, &pin=ssPad, &q=ssQmp;
    ssStep=1;
    if (gDiag.vrmMask!=31 || gDiag.xoRc || gDiag.sn2Rc || stopping() ||
        !t.open(kTcsrBase,0x4000) || !pin.open(ssPin,0x1000) || !q.open(ssBase,0x3000)) return false;
    ss.pad=pin.read(0);
    ss.domain=gGcc.read(ssDomain);
    ss.aux=gGcc.read(ssAux);
    ss.common=gGcc.read(ssCommon);
    ss.pipe=gGcc.read(ssPipe);
    ss.mux=gGcc.read(ssMux);
    ss.ref=t.read(ssRef);
    ss.cfg=gGcc.read(ssRcg+4);
    kprintf("XGPU XUSB SS handoff pad=%x in=%x gdsc=%x aux=%x com=%x pipe=%x mux=%x ref=%x cfg=%x\n",
            ss.pad,pin.read(4)&1u,ss.domain,ss.aux,ss.common,ss.pipe,ss.mux,ss.ref,ss.cfg);
    // Boot 320: the firmware leaves AUX and COM running at XO. PIPE is
    // enabled but stopped and REF is disabled. Do not gate shared branches
    // or retune their active RCG. Reject any other partial handoff.
    ss.globalBcr=gGcc.read(ssGlobal);
    ss.phyBcr=gGcc.read(ssPhy);
    // Match functional fields, ignoring unrelated HW status. Only the
    // stopped PIPE with REF off may be taken over from idle firmware.
    ss.inherited=(ss.domain&(kGdscOn|1u))==kGdscOn &&
        (ss.aux&(kClockOff|1u))==1 && (ss.common&(kClockOff|1u))==1 &&
        (ss.pipe&(kClockOff|3u))==(kClockOff|1u) && !(ss.mux&3u) &&
        !(ss.ref&1u) && (ss.cfg&0x71fu)<=1;
    kprintf("XGPU XUSB SS inherited=%u resets=%x,%x\n",unsigned(ss.inherited),
            gGcc.read(ssGlobal),gGcc.read(ssPhy));
    ssStep=2;
    const unsigned fn=(ss.pad>>2)&15u;
    if ((fn!=0 && fn!=2) || (ss.pad&0x200u)) ss.reject|=1;
    if (ss.domain==kUnread || ss.globalBcr==kUnread || ss.phyBcr==kUnread ||
        ss.mux==kUnread || ss.cfg==kUnread || ss.ref==kUnread) ss.reject|=2;
    if (!ss.inherited && ((ss.common|ss.pipe|ss.aux)&1u)) ss.reject|=4;
    // The stock reset sequence starts by asserting both BCRs. For an
    // inherited stopped PHY it is legal for firmware to have done this.
    if (!ss.inherited && ((ss.globalBcr|ss.phyBcr)&1u)) ss.reject|=8;
    if (ss.reject) return false;
    ss.acquired=true;
    ssStep=3;
    if (!ss.inherited) masked(gGcc,ssDomain,1,0);
    if (!waitBits(gGcc,ssDomain,kGdscOn,kGdscOn)) return false;
    ssStep=4;
    // DT pinctrl default, USB_PHY input, 2mA, pull down. Hardware follows CC.
    ss.pinChanged=true;
    masked(pin,0,0x1ffu,9);
    if ((pin.read(0)&0x3ffu)!=9) return false;
    masked(t,ssRef,1,1);
    IODelay(10);
    if (!(t.read(ssRef)&1u)) return false;
    ssStep=5;
    if (!ss.inherited) {
        ss.clockChanged=true;
        if (!updateUsbRcg(ssRcg,1)) return false;
        masked(gGcc,ssCommon,1,1);
        masked(gGcc,ssAux,1,1);
    }
    if (!waitBits(gGcc,ssCommon,kClockOff,0) || !waitBits(gGcc,ssAux,kClockOff,0)) return false;
    ssStep=6;
    if (!ss.inherited) {
        masked(gGcc,ssMux,3,0);
        masked(gGcc,ssPipe,1,1);
    }
    IODelay(10);
    if ((gGcc.read(ssMux)&3u) || !(gGcc.read(ssPipe)&1u)) return false;

    // Stock combo reset before selecting the device lane.
    ss.resetTouched=true;
    masked(gGcc,ssGlobal,1,1);
    masked(gGcc,ssPhy,1,1);
    IODelay(10);
    masked(gGcc,ssPhy,1,0);
    masked(gGcc,ssGlobal,1,0);
    IODelay(10);
    ssStep=7;
    if ((gGcc.read(ssGlobal)|gGcc.read(ssPhy))&1u) return false;
    q.write(8,1); q.write(0x1e40,1); barrier();
    ss.pcs=true;
    q.write(4,1); q.write(4,0); barrier();
    // Pin 61 can change as the PHY comes out of reset. Test lane B
    // for either stable input, once, while the device controller is idle.
    // Neither lane select drives the pin or changes VBUS/CC roles.
    ss.rawPin=pin.read(4)&1u;
    IODelay(100);
    ss.selSaved=q.read(0x10)&3u;
    if ((pin.read(4)&1u)!=ss.rawPin || (ss.selSaved&2u)) return false;
    q.write(0x1c,15);
    q.write(0x10,3);
    barrier();
    ss.swSelect=true;
    ss.selActual=q.read(0x10)&3u;
    q.write(0,3);
    (void)q.read(0);
    q.write(0x1c,0); barrier();
    if (ss.selActual!=3) return false;
    q.write(8,1); q.write(0x1e40,1); barrier();
    // Exact 166 DT pairs then device eye tuning. Sentinel index 6 is absent.
    static constexpr struct { uint16_t reg; uint8_t val; } init[] = {
        {0x1000,0xc0},{0x1004,0x01},{0x1010,0x02},{0x1014,0x16},{0x1018,0x36},
        {0x101c,0x04},{0x1020,0x16},{0x1024,0x41},{0x1028,0x41},{0x102c,0x00},
        {0x1030,0x55},{0x1034,0x75},{0x1038,0x01},{0x103c,0x01},{0x1048,0x25},
        {0x104c,0x02},{0x1050,0x5c},{0x1054,0x0f},{0x1058,0x5c},{0x105c,0x0f},
        {0x1060,0xc0},{0x1064,0x01},{0x1070,0x02},{0x1074,0x16},{0x1078,0x36},
        {0x1080,0x08},{0x1084,0x1a},{0x1088,0x41},{0x108c,0x00},{0x1090,0x55},
        {0x1094,0x75},{0x1098,0x01},{0x10a8,0x25},{0x10ac,0x02},{0x10bc,0x0a},
        {0x10c0,0x01},{0x10cc,0x62},{0x10d0,0x02},{0x10e8,0x0c},{0x1110,0x1a},
        {0x1124,0x14},{0x1140,0x04},{0x1170,0x20},{0x1174,0x16},{0x11a4,0xb6},
        {0x11a8,0x4a},{0x11ac,0x36},{0x11b4,0x0c},{0x1434,0x00},{0x1438,0x00},
        {0x143c,0x1f},{0x1440,0x09},{0x1484,0xf5},{0x148c,0x11},{0x1490,0x31},
        {0x1494,0x5f},{0x14a4,0x12},{0x14e4,0x21},{0x1608,0x0a},{0x1614,0x06},
        {0x1630,0x2f},{0x1634,0x7f},{0x163c,0xff},{0x1640,0x0f},{0x1644,0x99},
        {0x164c,0x08},{0x1650,0x08},{0x1654,0x00},{0x1658,0x0a},{0x1660,0x20},
        {0x16d4,0x54},{0x16d8,0x0f},{0x16dc,0x13},{0x16ec,0x0e},{0x16f0,0x4a},
        {0x16f4,0x0a},{0x16f8,0x07},{0x16fc,0x00},{0x1710,0x27},{0x1718,0x0c},
        {0x171c,0x04},{0x1724,0x0e},{0x175c,0x3f},{0x1760,0xbf},{0x1764,0xff},
        {0x1768,0xdf},{0x176c,0xed},{0x1770,0x19},{0x1774,0x09},{0x1778,0x91},
        {0x177c,0xb7},{0x1780,0xaa},{0x17a0,0x04},{0x17a4,0x38},{0x17a8,0x0c},
        {0x17b0,0x10},{0x17e4,0x14},{0x17f8,0x08},{0x1834,0x00},{0x1838,0x00},
        {0x183c,0x1f},{0x1840,0x09},{0x1884,0xf5},{0x188c,0x11},{0x1890,0x31},
        {0x1894,0x5f},{0x18a4,0x12},{0x18e4,0x05},{0x1a08,0x0a},{0x1a14,0x06},
        {0x1a30,0x2f},{0x1a34,0x7f},{0x1a3c,0xff},{0x1a40,0x0f},{0x1a44,0x99},
        {0x1a4c,0x08},{0x1a50,0x08},{0x1a54,0x00},{0x1a58,0x0a},{0x1a60,0x20},
        {0x1ad4,0x54},{0x1ad8,0x0f},{0x1adc,0x13},{0x1aec,0x0e},{0x1af0,0x4a},
        {0x1af4,0x0a},{0x1af8,0x07},{0x1afc,0x00},{0x1b10,0x27},{0x1b18,0x0c},
        {0x1b1c,0x04},{0x1b24,0x0e},{0x1b5c,0x3f},{0x1b60,0xbf},{0x1b64,0xff},
        {0x1b68,0xdf},{0x1b6c,0xed},{0x1b70,0x19},{0x1b74,0x09},{0x1b78,0x91},
        {0x1b7c,0xb7},{0x1b80,0xaa},{0x1ba0,0x04},{0x1ba4,0x38},{0x1ba8,0x0c},
        {0x1bb0,0x10},{0x1be4,0x14},{0x1bf8,0x08},{0x1ec4,0xc4},{0x1ec8,0x89},
        {0x1ecc,0x20},{0x1ed8,0x13},{0x1edc,0x21},{0x1f88,0x55},{0x1f90,0xe7},
        {0x1f94,0x03},{0x1fb0,0x0a},{0x1fc0,0x88},{0x1fc4,0x13},{0x1fd0,0x0c},
        {0x1fdc,0x4b},{0x1fec,0x10},{0x2118,0xf8},{0x213c,0x07},{0x2140,0x40},
        {0x2144,0x00},{0x1f38,0x1f},{0x1f6c,0x16},
    };
    static_assert(sizeof(init)/sizeof(init[0])==168,"xuanyuan QMP data");
    for (const auto &e : init) q.write(e.reg,e.val);
    barrier();
    q.write(0x1e00,0); q.write(0x1e44,3); barrier();
    ssStep=8;
    const bool ready=waitBits(q,0x1e14,64,0,2);
    ssStatus=q.read(0x1e14);
    kprintf("XGPU XUSB SS pcs=%x typec=%x in=%x pipe=%x mode=%x\n",
            ssStatus,q.read(0x10),pin.read(4)&1u,gGcc.read(ssPipe),q.read(0));
    if (!ready || (ssStatus&64) || (q.read(0x1e44)&3u)!=3 || (q.read(0x10)&3u)!=3 ||
        !waitBits(gGcc,ssPipe,kClockOff,0) || stopping()) return false;
    ssStep=9;
    gDiag.qscr08_before=gScratch.read(kQscr08);
    if (gDiag.qscr08_before & 0x109u) {
        masked(gScratch,kQscr08,0x100,0x100); IODelay(100);
        masked(gScratch,kQscr08,9,0); IODelay(100);
        masked(gScratch,kQscr08,0x100,0);
    }
    gDiag.qscr08_after=gScratch.read(kQscr08);
    return !(gDiag.qscr08_after&0x109u);
}

// Sticky read-only samples, not a substitute for the negotiated DSTS speed.
uint32_t ssLtMask, ssSpeedMask, ssPreMask, ssLiveMask;
uint32_t ssBusMask, ssRxMask, ssAddressSeen;
uint32_t ssOther, ssOtherIrq, ssOtherDsts, ssOtherDcfg, ssOtherEps, ssOtherStates, ssOtherActive;
void sampleSpeed(uint32_t dsts)
{
    // Raw DSTS may show Gen 1 with no cable activity before xDCI even powers on.
    // Preserve that history and separately latch every sample from IRQ 1 onward.
    const uint32_t bit = 1u << (dsts & 7u);
    const bool live = __atomic_load_n(&gDiag.irqs, __ATOMIC_ACQUIRE) != 0;
    __atomic_fetch_or(&ssSpeedMask, bit, __ATOMIC_RELAXED);
    __atomic_fetch_or(live ? &ssLiveMask : &ssPreMask, bit, __ATOMIC_RELAXED);
    if (!live) return;
    // Raw IRQ history remains intact. Only initial, unaddressed Rx.Detect
    // with exactly the control pair enabled is separate from the bus mask.
    // Address/data activity permanently closes this exception, even on reset.
    const uint32_t state = (dsts >> 18) & 15u;
    const bool armed = __atomic_load_n(&ssAddressSeen, __ATOMIC_ACQUIRE) != 0;
    uint32_t cfg = 0, eps = 0;
    if (!armed || bit != (1u << 5)) {
        cfg = gCore.read(kDcfg);
        eps = gCore.read(kDalePena);
        if ((cfg & 0x3f8u) || (eps & ~3u))
            __atomic_store_n(&ssAddressSeen, 1u, __ATOMIC_RELEASE);
    }
    const bool rx = !armed && state == 5u && eps == 3u && (cfg & 0x3ffu) == 5u &&
                    !__atomic_load_n(&ssAddressSeen, __ATOMIC_ACQUIRE);
    __atomic_fetch_or(rx ? &ssRxMask : &ssBusMask, bit, __ATOMIC_RELAXED);
    if (bit != (1u << 5)) {
        __atomic_fetch_or(&ssOtherStates, 1u << state, __ATOMIC_RELAXED);
        if ((eps & ~3u) || (cfg & 0x3f8u) || state <= 3)
            __atomic_fetch_or(&ssOtherActive, bit, __ATOMIC_RELAXED);
        if (__atomic_fetch_add(&ssOther, 1u, __ATOMIC_RELAXED) == 0) {
            __atomic_store_n(&ssOtherDsts, dsts, __ATOMIC_RELAXED);
            __atomic_store_n(&ssOtherDcfg, cfg, __ATOMIC_RELAXED);
            __atomic_store_n(&ssOtherEps, eps, __ATOMIC_RELAXED);
            __atomic_store_n(&ssOtherIrq, __atomic_load_n(&gDiag.irqs, __ATOMIC_RELAXED), __ATOMIC_RELEASE);
        }
    }
}
void sampleLt(uint32_t dsts)
{
    if (!gSuperSpeed) return;
    const uint32_t lt=(gCore.read(0x164)>>22)&15u;
    __atomic_fetch_or(&ssLtMask,1u<<lt,__ATOMIC_RELAXED);
    sampleSpeed(dsts);
}

void selectUtmiClock()
{
    constexpr uint32_t kPipeClockDisable = 1u << 8;
    constexpr uint32_t kUtmiClockSelect = (1u << 0) | (1u << 3);
    gDiag.qscr08_before = gScratch.read(kQscr08);
    gScratch.write(kQscr08, gDiag.qscr08_before | kPipeClockDisable);
    barrier();
    IOSleep(1);
    gScratch.write(kQscr08, gScratch.read(kQscr08) | kUtmiClockSelect);
    barrier();
    IOSleep(1);
    gScratch.write(kQscr08, gScratch.read(kQscr08) & ~kPipeClockDisable);
    barrier();
    gDiag.qscr08_after = gScratch.read(kQscr08);
}

void vbusOverride(bool on)
{
    // QSCRATCH is recorded at 0x0a6f8800, inside the page beginning at 0x0a6f8000.
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(gIrqLock);
    if (gScratchOwned && (gGcc.read(kUsbGdsc) & kGdscOn)) {
        constexpr uint32_t kHsVbus = (1u << 20) | (1u << 28);
        constexpr uint32_t kSsLane0PwrPresent = 1u << 24;
        const bool valid = on && !stopping() && vbusPresent();
        gScratch.write(kQscr10, (gScratch.read(kQscr10) & ~kHsVbus) | (valid ? kHsVbus : 0u));
        gScratch.write(kQscr30, (gScratch.read(kQscr30) & ~kSsLane0PwrPresent) |
                       (valid ? kSsLane0PwrPresent : 0u));
        barrier();
    }
    IOSimpleLockUnlockEnableInterrupt(gIrqLock, state);
}

struct SmmuLease {
    bool held = false;
    SmmuLease() {
        for (unsigned i = 0; i < 10000; ++i) {
            if (!sm8750_smmu_configuration_take(kSmmuOwner)) { held = true; return; }
            IODelay(1);
        }
    }
    ~SmmuLease() {
        if (held && sm8750_smmu_configuration_give(kSmmuOwner))
            panic("USB APPS SMMU lock lost");
    }
};

constexpr unsigned smr(unsigned slot) { return 0x800 + 4 * slot; }
constexpr unsigned s2cr(unsigned slot) { return 0xc00 + 4 * slot; }

struct SmmuRoute {
    unsigned slot, bank, cb, gr1, asid;
    uint32_t oldSmr, oldS2cr, newSmr, newS2cr;
    uint32_t oldSctlr, oldCbar, oldCba2r, oldTcr2, oldTcr, oldTtbr[4], oldMair[2];
    bool replaced, active, extended;
};
SmmuRoute gRoute;

int selectRoute(SmmuRoute &route)
{
    const uint32_t id0 = gSmmu.read(0x20), id1 = gSmmu.read(0x24), scr0 = gSmmu.read(0);
    const unsigned groups = id0 & 255u, banks = id1 & 255u, s2Banks = (id1 >> 16) & 255u;
    const unsigned stride = (id1 & (1u << 31)) ? 0x10000 : 0x1000;
    const unsigned globalBytes = stride << (((id1 >> 28) & 7) + 1);
    const bool extended = (scr0 & (1u << 3)) != 0;
    if (!(id0 & (1u << 27)) || !(id0 & (1u << 30)) || (scr0 & 1) ||
        (extended && !(id0 & (1u << 8))) || groups == 0 || groups > 128 ||
        banks < 2 || banks > 128 || s2Banks >= banks || globalBytes + banks * stride > kSmmuBytes)
        return -6;
    const unsigned sidMask = extended ? 0xffffu : (1u << ((id0 >> 9) & 15)) - 1;
    if (kSid & ~sidMask) return -6;

    const uint32_t validBit = extended ? 1u << 10 : 1u << 31;
    bool usedBanks[128] = {}, usedAsids[256] = {};
    unsigned freeSlot = groups, matched = groups;
    for (unsigned slot = 0; slot < groups; ++slot) {
        const uint32_t match = gSmmu.read(smr(slot)), routeWord = gSmmu.read(s2cr(slot));
        const unsigned type = (routeWord >> 16) & 3u;
        if (!((extended ? routeWord : match) & validBit)) {
            if (freeSlot == groups && type != 3) freeSlot = slot;
            continue;
        }
        const unsigned bank = routeWord & 255u;
        if (type == 0 && bank < banks) usedBanks[bank] = true;
        const unsigned mask = (match >> 16) & (extended ? 0xffffu : 0x7fffu);
        if ((match ^ kSid) & sidMask & ~mask) continue;
        gDiag.smmuMatchSmr = match;
        gDiag.smmuMatchS2cr = routeWord;
        // Allow replacing exact-match bypass, fault, and halted UEFI translation routes.
        // Reject overlapping masks, reserved types, out-of-range translation banks, and duplicates.
        const bool replaceable = !mask && matched == groups &&
            (type == 1u || type == 2u || (type == 0u && bank < banks));
        if (!replaceable) return -7;
        matched = slot;
    }
    if (matched == groups && freeSlot == groups) return -8;

    unsigned bank = banks;
    for (unsigned i = s2Banks; i < banks; ++i) {
        const unsigned cb = globalBytes + i * stride;
        const bool enabled = (gSmmu.read(cb) & 1u) != 0;
        if (enabled) {
            if (gSmmu.read(stride + 0x800 + i * 4) & 1u) {
                usedAsids[(gSmmu.read(cb + 0x24) >> 16) & 255u] = true;
                usedAsids[(gSmmu.read(cb + 0x2c) >> 16) & 255u] = true;
            } else {
                usedAsids[gSmmu.read(cb + 0x34) & 255u] = true;
            }
        }
        // Reserve Touch, sensor/audio/storage banks, and the firmware bypass bank.
        if (i != 5 && (i < 78 || i > 82) && i != banks - 1 && !usedBanks[i] &&
            !enabled && !(gSmmu.read(cb + 0x58) & kSmmuFaultMask) &&
            ((gSmmu.read(stride + i * 4) >> 16) & 3u) != 3u) bank = i;
    }
    unsigned asid = 255;
    while (asid && usedAsids[asid]) --asid;
    if (bank == banks || !asid) return -9;

    route.slot = matched == groups ? freeSlot : matched;
    route.bank = bank;
    route.cb = globalBytes + bank * stride;
    route.gr1 = stride;
    route.asid = asid;
    route.replaced = matched != groups;
    route.extended = extended;
    route.oldSmr = gSmmu.read(smr(route.slot));
    route.oldS2cr = gSmmu.read(s2cr(route.slot));
    route.newSmr = route.replaced ? route.oldSmr : kSid | (extended ? 0 : validBit);
    route.newS2cr = bank | (extended ? validBit : 0);
    return 0;
}

bool invalidateContext(const SmmuRoute &route)
{
    gSmmu.write(route.cb + 0x610, route.asid);
    gSmmu.write(route.cb + 0x7f0, 0);
    barrier();
    return waitBits(gSmmu, route.cb + 0x7f4, 1, 0);
}

bool restoreRouteLocked()
{
    auto &r = gRoute;
    if (!r.active) return true;
    const uint32_t match = gSmmu.read(smr(r.slot)), route = gSmmu.read(s2cr(r.slot));
    if ((match != r.oldSmr && match != r.newSmr) || (route != r.oldS2cr && route != r.newS2cr))
        return false;
    gDiag.gfsr = gSmmu.read(0x48);
    gDiag.fsr = gSmmu.read(r.cb + 0x58);
    if (r.replaced) {
        // QHEE can raise a fatal SError if the stale firmware S2CR is written back.
        // Keep the identity mapping and its backing table in place.
        r.active = false;
        return true;
    }
    // Disable this match using the register that supplies its valid bit.
    if (!r.extended) {
        gSmmu.write(smr(r.slot), r.oldSmr);
        barrier();
    }
    gSmmu.write(s2cr(r.slot), r.oldS2cr);
    barrier();
    if (r.extended) gSmmu.write(smr(r.slot), r.oldSmr);
    barrier();
    if (gSmmu.read(smr(r.slot)) != r.oldSmr || gSmmu.read(s2cr(r.slot)) != r.oldS2cr)
        return false;
    gSmmu.write(r.cb, r.oldSctlr);
    barrier();
    if (!invalidateContext(r)) return false;
    gSmmu.write(r.gr1 + r.bank * 4, r.oldCbar);
    gSmmu.write(r.gr1 + 0x800 + r.bank * 4, r.oldCba2r);
    gSmmu.write(r.cb + 0x10, r.oldTcr2);
    gSmmu.write(r.cb + 0x30, r.oldTcr);
    for (unsigned i = 0; i < 4; ++i) gSmmu.write(r.cb + 0x20 + 4 * i, r.oldTtbr[i]);
    for (unsigned i = 0; i < 2; ++i) gSmmu.write(r.cb + 0x38 + 4 * i, r.oldMair[i]);
    barrier();
    r.active = false;
    return true;
}

int smmuIdentity()
{
    if (!gSmmu.open(0x15000000, kSmmuBytes)) return -1;
    gTable = IOBufferMemoryDescriptor::withOptions(
        unsigned(kIODirectionInOut) | unsigned(kIOMemoryPhysicallyContiguous), 4096, 4096);
    if (!gTable) return -2;
    if (gTable->prepare() != kIOReturnSuccess) { OSSafeReleaseNULL(gTable); return -3; }
    auto *table = static_cast<uint64_t *>(gTable->getBytesNoCopy());
    const uint64_t pa = gTable->getPhysicalSegment(0, nullptr, 0);
    if (!table || !pa || pa >= (1ull << 40) || (pa & 4095u)) return -4;
    bzero(table, 4096);
    // 64 GiB input aperture with 1 GiB blocks. The low 2 GiB contains MMIO.
    // AF, inner shareable, AP allowing device requests, attribute 0 (WB).
    for (uint64_t i = 2; i < 64; ++i)
        table[i] = (i << 30) | (1ull << 10) | (3ull << 8) | (1ull << 6) | 1ull;
    for (unsigned i = 0; i < 4096; i += 64)
        __asm__ volatile("dc cvac, %0" :: "r"(reinterpret_cast<uintptr_t>(table) + i) : "memory");
    barrier();

    SmmuLease lease;
    auto &r = gRoute;
    if (!lease.held) return -5;
    const int routeStep = selectRoute(r);
    if (routeStep) return routeStep;
    r.oldSctlr = gSmmu.read(r.cb);
    r.oldCbar = gSmmu.read(r.gr1 + r.bank * 4);
    r.oldCba2r = gSmmu.read(r.gr1 + 0x800 + r.bank * 4);
    r.oldTcr2 = gSmmu.read(r.cb + 0x10);
    r.oldTcr = gSmmu.read(r.cb + 0x30);
    for (unsigned i = 0; i < 4; ++i) r.oldTtbr[i] = gSmmu.read(r.cb + 0x20 + 4 * i);
    for (unsigned i = 0; i < 2; ++i) r.oldMair[i] = gSmmu.read(r.cb + 0x38 + 4 * i);
    // Claim the software record before writes so every partial install can be
    // cleaned up under the same lease.
    r.active = true;
    gDiag.slot = int(r.slot); gDiag.bank = int(r.bank); gDiag.replaced = r.replaced;
    gSmmu.write(r.gr1 + 0x800 + r.bank * 4, 1); // CBA2R: AArch64
    gSmmu.write(r.gr1 + r.bank * 4, (1u << 16) | (15u << 12) | (3u << 8));
    gSmmu.write(r.cb + 0x10, 2u | (7u << 15)); // 40-bit output
    gSmmu.write(r.cb + 0x30, 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23));
    gSmmu.write(r.cb + 0x20, uint32_t(pa));
    gSmmu.write(r.cb + 0x24, uint32_t(pa >> 32) | (r.asid << 16));
    gSmmu.write(r.cb + 0x28, 0); gSmmu.write(r.cb + 0x2c, 0);
    gSmmu.write(r.cb + 0x38, 0xff); gSmmu.write(r.cb + 0x3c, 0);
    barrier();
    if (!invalidateContext(r)) {
        // The stream still uses its original routing.
        return -10;
    }
    gSmmu.write(r.cb, 1u | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 12));
    barrier();
    if (!(gSmmu.read(r.cb) & 1u)) return -11;
    if (!r.replaced && r.extended) {
        gSmmu.write(smr(r.slot), r.newSmr);
        barrier();
    }
    gSmmu.write(s2cr(r.slot), r.newS2cr);
    barrier();
    if (!r.replaced && !r.extended) gSmmu.write(smr(r.slot), r.newSmr);
    barrier();
    if (gSmmu.read(smr(r.slot)) != r.newSmr || gSmmu.read(s2cr(r.slot)) != r.newS2cr)
        return -12;
    return 0;
}
} // namespace

namespace {
uint32_t readResetRepeater08()
{
    const unsigned apid = unsigned(__atomic_load_n(&gDiag.repApid, __ATOMIC_RELAXED));
    if (apid >= 1024) return kUnread;
    TemporaryRegion core{}, observer{};
    if (!core.open(0x0c400000, 0x3000, kIOMapReadOnly) ||
        !observer.open(0x0c440000, 0x8000))
        return kUnread;
    auto *lock = xuanyuan_spmi_lock();
    if (!lock) return kUnread;

    uint32_t value = kUnread;
    IOLockLock(lock);
    if (isRepeaterPpid(core.read(0x2000 + 4 * apid)))
        repeaterTransfer(observer, 0x20 * apid, 0x08, value, false);
    IOLockUnlock(lock);
    return value;
}

void checkResetPhy()
{
    TemporaryRegion tcsr{}, phy{};
    const uint32_t tcsrValue = tcsr.open(kTcsrBase, 0x4000) ? tcsr.read(kUsb2ClkrefEn) : kUnread;
    const uint32_t rep08 = readResetRepeater08();
    const bool phyMapped = phy.open(kM31PhyBase, 0x1000, kIOMapReadOnly);
    const uint32_t phy50 = phyMapped ? phy.read(0x50) : kUnread;
    const uint32_t phy54 = phyMapped ? phy.read(0x54) : kUnread;
    const uint32_t phy64 = phyMapped ? phy.read(0x64) : kUnread;
    const uint32_t phy94 = phyMapped ? phy.read(0x94) : kUnread;
    const uint32_t phyb8 = phyMapped ? phy.read(0xb8) : kUnread;
    __atomic_store_n(&gDiag.rstTcsr, tcsrValue, __ATOMIC_RELAXED);
    __atomic_store_n(&gDiag.rstRep08, rep08, __ATOMIC_RELAXED);
    __atomic_store_n(&gDiag.rstPhy50, phy50, __ATOMIC_RELAXED);
    __atomic_store_n(&gDiag.rstPhy54, phy54, __ATOMIC_RELAXED);
    __atomic_store_n(&gDiag.rstPhy64, phy64, __ATOMIC_RELAXED);
    __atomic_store_n(&gDiag.rstPhy94, phy94, __ATOMIC_RELAXED);
    __atomic_store_n(&gDiag.rstPhyb8, phyb8, __ATOMIC_RELAXED);

    const bool drifted = tcsrValue != 1u || rep08 == kUnread || (rep08 & 0x80u) == 0 ||
        (phy54 & 0x70u) != 0x60u || (phy50 & 0x02u) != 0 ||
        (phy94 & 0x02u) != 0 || (phy64 & 0x08u) != 0;
    if (drifted) {
        if (tcsr.va && !(tcsrValue & 1u)) {
            tcsr.write(kUsb2ClkrefEn, tcsr.read(kUsb2ClkrefEn) | 1u);
            barrier();
        }
        initRepeater();
        initM31Phy();
        if (!gSuperSpeed) selectUtmiClock();
    }
    __atomic_store_n(&gDiag.rstReinit, unsigned(drifted), __ATOMIC_RELEASE);
}

void recordSetPropsKeys(OSDictionary *dict)
{
    auto *lock = gSetPropsKeysLock;
    if (!lock) return;
    auto iterator = OSCollectionIterator::withCollection(dict);
    if (!iterator) return;

    IOLockLock(lock);
    auto &keys = gDiag.setPropsKeys;
    size_t used = strlen(keys);
    for (unsigned recorded = 0; recorded < 4;) {
        auto *symbol = OSDynamicCast(OSSymbol, iterator->getNextObject());
        if (!symbol) break;
        const char *key = symbol->getCStringNoCopy();
        size_t len = 0;
        while (len < sizeof(keys) && key[len] >= '!' && key[len] <= '~' &&
               key[len] != ',' && key[len] != '|' && key[len] != '=')
            ++len;
        if (!len || len == sizeof(keys) || key[len] != '\0') continue;
        if (len + (used != 0) >= sizeof(keys) - used) continue;
        if (used) keys[used++] = recorded ? ',' : '|';
        memcpy(keys + used, key, len);
        used += len;
        keys[used] = '\0';
        ++recorded;
    }
    IOLockUnlock(lock);
    OSSafeReleaseNULL(iterator);
}

OSDictionary *filterDeviceDescription(OSDictionary *dict, unsigned &beforeCfgs, unsigned &afterCfgs)
{
    auto *command = OSDynamicCast(OSString, dict->getObject("USBDeviceCommand"));
    if (!command || !command->isEqualTo("SetDeviceDescription")) return nullptr;

    auto *param = OSDynamicCast(OSDictionary, dict->getObject("USBDeviceCommandParameter"));
    if (!param) return nullptr;
    auto *configs = OSDynamicCast(OSArray, param->getObject("ConfigurationDescriptors"));
    if (!configs) return nullptr;

    beforeCfgs = configs->getCount();
    auto *filtered = OSArray::withCapacity(beforeCfgs);
    if (!filtered) return nullptr;

    for (unsigned i = 0; i < beforeCfgs; ++i) {
        auto *config = OSDynamicCast(OSDictionary, configs->getObject(i));
        if (!config) continue;
        auto *interfaces = OSDynamicCast(OSArray, config->getObject("Interfaces"));
        if (!interfaces) continue;
        const unsigned interfaceCount = interfaces->getCount();
        if (!interfaceCount) continue;

        unsigned j = 0;
        for (; j < interfaceCount; ++j) {
            auto *name = OSDynamicCast(OSString, interfaces->getObject(j));
            if (!name || (!name->isEqualTo("PTP") && !name->isEqualTo("AppleUSBMux"))) break;
        }
        if (j == interfaceCount && !filtered->setObject(config)) {
            filtered->release();
            return nullptr;
        }
    }

    afterCfgs = filtered->getCount();
    OSDictionary *wrapped = nullptr;
    if (afterCfgs > 0 && afterCfgs < beforeCfgs) {
        auto *paramCopy = OSDictionary::withDictionary(param);
        if (paramCopy && paramCopy->setObject("ConfigurationDescriptors", filtered)) {
            wrapped = OSDictionary::withDictionary(dict);
            if (wrapped && !wrapped->setObject("USBDeviceCommandParameter", paramCopy)) {
                OSSafeReleaseNULL(wrapped);
            }
        }
        OSSafeReleaseNULL(paramCopy);
    }
    filtered->release();
    return wrapped;
}

constexpr char kResetTraceFormat[] =
    "rst_tcsr=0x%x rst_rep08=0x%x rst_phy50=0x%x rst_phy54=0x%x rst_phy64=0x%x "
    "rst_phy94=0x%x rst_reinit=%u";
int formatResetTrace(char *buffer, size_t capacity)
{
    const uint32_t reinit = __atomic_load_n(&gDiag.rstReinit, __ATOMIC_ACQUIRE);
    return snprintf(buffer, capacity, kResetTraceFormat,
        __atomic_load_n(&gDiag.rstTcsr, __ATOMIC_RELAXED),
        __atomic_load_n(&gDiag.rstRep08, __ATOMIC_RELAXED),
        __atomic_load_n(&gDiag.rstPhy50, __ATOMIC_RELAXED),
        __atomic_load_n(&gDiag.rstPhy54, __ATOMIC_RELAXED),
        __atomic_load_n(&gDiag.rstPhy64, __ATOMIC_RELAXED),
        __atomic_load_n(&gDiag.rstPhy94, __ATOMIC_RELAXED), reinit);
}
} // namespace

class QcomDwc3Nub : public IOService {
    OSDeclareDefaultStructors(QcomDwc3Nub)
    IOInterruptAction action = nullptr;
    OSObject *target = nullptr;
    void *refcon = nullptr;
    bool enabled = false;
    bool pmJoined = false;
    volatile uint32_t setPowerCalls = 0;
    volatile uint32_t enableCalls = 0, disableCalls = 0;
    static QcomDwc3Nub *active;
    static bool attached;
    static bool stormMasked;
    static unsigned inFlight;
    static void primary(void *) {
        const unsigned irqs = __atomic_add_fetch(&gDiag.irqs, 1u, __ATOMIC_RELAXED);
        if (irqs == 1)
            __atomic_store_n(&gDiag.irqFirstAt, mach_absolute_time(), __ATOMIC_RELEASE);
        IOSimpleLockLock(gIrqLock);
        auto *nub = active;
        const auto callback = nub ? nub->action : nullptr;
        if (!callback || stopping()) {
            armcpu_spi_mask(kIrq, true);
            IOSimpleLockUnlock(gIrqLock);
            return;
        }
        if (stormMasked || (irqs > 500000u && gCore.va && gCore.read(kDalePena) == 0)) {
            armcpu_spi_mask(kIrq, true);
            stormMasked = true;
            stage(-27);
            IOSimpleLockUnlock(gIrqLock);
            return;
        }
        auto *owner = nub->target;
        void *context = nub->refcon;
        const uintptr_t deviceBase = nub == gDeviceNub ? reinterpret_cast<uintptr_t>(gDevice) : 0;
        __atomic_add_fetch(&inFlight, 1u, __ATOMIC_RELAXED);
        IOSimpleLockUnlock(gIrqLock);
        if (stopping()) {
            armcpu_spi_mask(kIrq, true);
        } else {
            const unsigned idx = irqs - 1;
            auto *sample = idx < sizeof(gDiag.irqLog) / sizeof(gDiag.irqLog[0]) && gCore.va
                ? &gDiag.irqLog[idx] : nullptr;
            if (sample) {
                sample->evcnt = gCore.read(kEventCount) & 0xffffu;
                sample->dsts = gCore.read(kDsts);
                sampleLt(sample->dsts);
                sample->dcfg = gCore.read(kDcfg);
                sample->dctl = gCore.read(kDctl);
                sample->dalepena = gCore.read(kDalePena);
            } else if (deviceBase && gSuperSpeed && gCore.va) {
                sampleSpeed(gCore.read(kDsts));
            }
            callback(owner, context, nub, 0);
            if (sample) {
                if (!stopping() && kernelRange(deviceBase, kEp0RequestOffset + sizeof(void *))) {
                    sample->hasSetup = readSetup(deviceBase, sample->setup);
                    sample->hasEp0 = readEp0(deviceBase, sample->ep0, sizeof(sample->ep0),
                                            sample->hasSetup ? sample->setup : nullptr) != 0;
                }
                __atomic_store_n(&sample->n, irqs, __ATOMIC_RELEASE);
                __atomic_add_fetch(&gDiag.irqLogged, 1u, __ATOMIC_RELAXED);
            }
        }
        __atomic_sub_fetch(&inFlight, 1u, __ATOMIC_RELEASE);
    }
    void updateLine() {
        if (active == this && attached)
            armcpu_spi_mask(kIrq, !enabled || !action || stopping() || stormMasked);
    }
public:
    IOReturn setPowerState(unsigned long ordinal, IOService *) override {
        __atomic_add_fetch(&setPowerCalls, 1u, __ATOMIC_RELAXED);
        return ordinal <= 1ul ? kIOPMAckImplied : kIOReturnUnsupported;
    }
    uint32_t powerCallbacks() const { return __atomic_load_n(&setPowerCalls, __ATOMIC_ACQUIRE); }
    bool isInterruptEnabled() const {
        const IOInterruptState state = IOSimpleLockLockDisableInterrupt(gIrqLock);
        const bool value = enabled;
        IOSimpleLockUnlockEnableInterrupt(gIrqLock, state);
        return value;
    }
    uint32_t enableCount() const { return __atomic_load_n(&enableCalls, __ATOMIC_RELAXED); }
    uint32_t disableCount() const { return __atomic_load_n(&disableCalls, __ATOMIC_RELAXED); }
    static bool isStormMasked() {
        const IOInterruptState state = IOSimpleLockLockDisableInterrupt(gIrqLock);
        const bool value = stormMasked;
        IOSimpleLockUnlockEnableInterrupt(gIrqLock, state);
        return value;
    }
    static unsigned inflightCount() { return __atomic_load_n(&inFlight, __ATOMIC_ACQUIRE); }
    void joinPMtree(IOService *driver) override {
        // The controller gets its domain flags from this nub.
        addPowerChild(driver);
    }
    bool initPowerDomain() {
        for (unsigned i = 0; i < 20 && !IOService::getPMRootDomain(); ++i)
            IOSleep(50);
        IOPMrootDomain *root = IOService::getPMRootDomain();
        if (!root) {
            kprintf("XGPU XUSB %s nub PM root unavailable\n", getName());
            return false;
        }

        static IOPMPowerState kNubPowerStates[2] = {};
        kNubPowerStates[0].version = kIOPMPowerStateVersion1;
        kNubPowerStates[0].capabilityFlags = kIOPMPowerOn | kIOPMDeviceUsable;
        kNubPowerStates[0].outputPowerCharacter = kIOPMPowerOn;
        kNubPowerStates[0].inputPowerRequirement = 0;
        kNubPowerStates[1].version = kIOPMPowerStateVersion1;
        kNubPowerStates[1].capabilityFlags = kIOPMPowerOn | kIOPMDeviceUsable;
        kNubPowerStates[1].outputPowerCharacter = kIOPMPowerOn;
        kNubPowerStates[1].inputPowerRequirement = 0;

        PMinit();
        IOReturn addRc = root->addPowerChild(this);
        IOReturn regRc = (addRc == kIOReturnSuccess) ? registerPowerDriver(this, kNubPowerStates, 2) : addRc;
        IOReturn chgRc = (regRc == kIOReturnSuccess) ? changePowerStateToPriv(1) : regRc;
        if (addRc == kIOReturnSuccess && regRc == kIOReturnSuccess && chgRc == kIOReturnSuccess) {
            for (unsigned i = 0; i < 5 && getPowerState() != 1; ++i)
                IOSleep(10);
            pmJoined = true;
        }
        kprintf("XGPU XUSB %s nub PM add=0x%x reg=0x%x chg=0x%x pwr=%u root_pwr=%lu set=%u\n",
                getName(), unsigned(addRc), unsigned(regRc), unsigned(chgRc), unsigned(getPowerState()),
                static_cast<unsigned long>(root->getPowerState()), powerCallbacks());
        if (pmJoined) return true;
        PMstop();
        return false;
    }
    void stopPowerDomain() {
        if (pmJoined) {
            PMstop();
            pmJoined = false;
        }
    }
    void stop(IOService *provider) override {
        stopPowerDomain();
        IOService::stop(provider);
    }
    static bool attachLine() {
        if (armcpu_spi_attach(kIrq, false, primary, nullptr, nullptr, nullptr) != kIOReturnSuccess)
            return false;
        attached = true;
        return armcpu_spi_mask(kIrq, true) == kIOReturnSuccess;
    }
    static void route(QcomDwc3Nub *nub) {
        const IOInterruptState state = IOSimpleLockLockDisableInterrupt(gIrqLock);
        if (attached) armcpu_spi_mask(kIrq, true);
        active = nub;
        if (nub) nub->updateLine();
        IOSimpleLockUnlockEnableInterrupt(gIrqLock, state);
    }
    IOReturn getInterruptType(int source, int *type) override {
        if (source || !type) return kIOReturnNoInterrupt;
        *type = kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }
    IOReturn registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) override {
        if (source || !handler) return kIOReturnNoInterrupt;
        const IOInterruptState state = IOSimpleLockLockDisableInterrupt(gIrqLock);
        IOReturn rc = kIOReturnNoResources;
        if (!action && attached) {
            action = handler; target = owner; refcon = context;
            enabled = false;
            updateLine();
            rc = kIOReturnSuccess;
        }
        IOSimpleLockUnlockEnableInterrupt(gIrqLock, state);
        return rc;
    }
    IOReturn unregisterInterrupt(int source) override {
        if (source) return kIOReturnNoInterrupt;
        const IOInterruptState state = IOSimpleLockLockDisableInterrupt(gIrqLock);
        enabled = false;
        updateLine();
        action = nullptr; target = nullptr; refcon = nullptr;
        IOSimpleLockUnlockEnableInterrupt(gIrqLock, state);
        while (__atomic_load_n(&inFlight, __ATOMIC_ACQUIRE)) IODelay(1);
        return kIOReturnSuccess;
    }
    IOReturn enableInterrupt(int source) override { return setInterrupt(source, true); }
    IOReturn disableInterrupt(int source) override { return setInterrupt(source, false); }
private:
    IOReturn setInterrupt(int source, bool on) {
        if (source) return kIOReturnNoInterrupt;
        const IOInterruptState state = IOSimpleLockLockDisableInterrupt(gIrqLock);
        __atomic_add_fetch(on ? &enableCalls : &disableCalls, 1u, __ATOMIC_RELAXED);
        enabled = on;
        updateLine();
        IOSimpleLockUnlockEnableInterrupt(gIrqLock, state);
        return kIOReturnSuccess;
    }
};
QcomDwc3Nub *QcomDwc3Nub::active;
bool QcomDwc3Nub::attached;
bool QcomDwc3Nub::stormMasked;
unsigned QcomDwc3Nub::inFlight;
OSDefineMetaClassAndStructors(QcomDwc3Nub, IOService)

class QcomDwc3Xdci : public AppleUSBXDCI {
    OSDeclareDefaultStructors(QcomDwc3Xdci)
    template<class T> T &member(unsigned offset) {
        return *reinterpret_cast<T *>(reinterpret_cast<uint8_t *>(this) + offset);
    }
public:
    bool start(IOService *provider) override {
        auto *map = provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
        if (!map) return false;
        member<IOMemoryMap *>(kXdciMap) = map;
        member<uint64_t>(kXdciRegisters) = map->getVirtualAddress();
        if (member<uint32_t>(kXdciLogBufSize) == 0 && member<char *>(kXdciLogBufStart) == nullptr) {
            if (auto *buf = static_cast<char *>(IOMallocZeroData(kXdciLogBytes))) {
                member<uint32_t>(kXdciLogBufSize) = kXdciLogBytes;
                member<char *>(kXdciLogBufStart) = buf;
                member<char *>(kXdciLogBufCursor) = buf;
                member<uint32_t>(kXdciDebugFlags) = 0x0000037fu;
            }
        }
        return AppleUSBXDCI::start(provider);
    }
    IOReturn setProperties(OSObject *properties) override {
        unsigned beforeCfgs = 0, afterCfgs = 0;
        OSDictionary *wrapped = nullptr;
        if (auto *dict = OSDynamicCast(OSDictionary, properties)) {
            recordSetPropsKeys(dict);
            wrapped = filterDeviceDescription(dict, beforeCfgs, afterCfgs);
        }
        const IOReturn rc = AppleUSBXDCI::setProperties(wrapped ? wrapped : properties);
        OSSafeReleaseNULL(wrapped);
        const uint32_t calls = __atomic_add_fetch(&gDiag.setPropsCalls, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&gDiag.setPropsLastRc, rc, __ATOMIC_RELAXED);
        kprintf("XGPU XUSB SETPROPS call=%u rc=0x%x cfgs=%u->%u\n", calls, unsigned(rc), beforeCfgs, afterCfgs);
        return rc;
    }
    bool XDCI_KEEP_CONFIGURATIONS() override { return false; }
    bool XDCI_TRANSPORT_ACTIVE() override {
#if XY_USB_HOST_ENABLED
        return __atomic_load_n(&gDeviceEnabled, __ATOMIC_ACQUIRE) && !stopping();
#else
        return !stopping();
#endif
    }
    uint32_t XDCI_DESIRED_POWER() override {
        return (__atomic_load_n(&gDeviceEnabled, __ATOMIC_ACQUIRE) && !stopping())
            ? AppleUSBXDCI::XDCI_DESIRED_POWER() : 0;
    }
    IOReturn XDCI_POWER_ON() override {
        __atomic_add_fetch(&gDiag.powerOn, 1u, __ATOMIC_RELAXED);
        vbusOverride(XDCI_TRANSPORT_ACTIVE());
        return kIOReturnSuccess;
    }
    IOReturn XDCI_POWER_OFF() override {
        __atomic_add_fetch(&gDiag.powerOff, 1u, __ATOMIC_RELAXED);
        vbusOverride(false);
        return kIOReturnSuccess;
    }
    void XDCI_PARAMETERS() override {
        auto *fields = &member<uint32_t>(kXdciParameters);
        fields[0] = 1; fields[1] = 0; fields[2] = 4; fields[3] = 4;
    }
    IOReturn XDCI_CONTROLLER_RESET() override {
        checkResetPhy();
        const uint32_t gusb2Before = gCore.read(kGusb2);
        const uint32_t gusb3Before = gCore.read(kGusb3);
        const uint32_t gctlBefore = gCore.read(kGctl);
        const uint32_t dctlBefore = gCore.read(kDctl);
        gCore.write(kGusb2, gusb2Before & ~((1u << 6) | (1u << 8)));
        gCore.write(kGusb3, gusb3Before & ~(1u << 17));
        gCore.write(kGctl, (gctlBefore & ~(3u << 12)) | (2u << 12) | 1u);
        barrier();
        IODelay(100);
        const IOReturn result = AppleUSBXDCI::XDCI_CONTROLLER_RESET();
        __atomic_store_n(&gDiag.resetRc, result, __ATOMIC_RELAXED);
        char resetTrace[192];
        formatResetTrace(resetTrace, sizeof(resetTrace));
        kprintf("XGPU XUSB RESET rc=0x%x gusb2=0x%x->0x%x gusb3=0x%x->0x%x "
                "gctl=0x%x->0x%x dctl=0x%x->0x%x dsts=0x%x %s\n",
                unsigned(result), gusb2Before, gCore.read(kGusb2), gusb3Before, gCore.read(kGusb3),
                gctlBefore, gCore.read(kGctl), dctlBefore, gCore.read(kDctl), gCore.read(kDsts),
                resetTrace);
        if (result != kIOReturnSuccess) return result;
        auto *fields = &member<uint32_t>(kXdciParameters);
        const uint32_t gctl = gCore.read(kGctl);
        fields[1] = gctl >> 19;
        gCore.write(kGctl, (gctl & ~(3u << 12)) | (2u << 12));
        const uint32_t hw0 = gCore.read(0x140), hw6 = gCore.read(0x158), hw7 = gCore.read(0x15c);
        const uint32_t width = ((hw0 >> 8) & 0xffu) | (((hw6 >> 8) & 3u) << 8);
        const uint32_t ram = (hw7 >> 16) * width / 8;
        const unsigned packets = ram > 40 ? (ram - 40) / 1024 : 0;
        fields[2] = packets > 16 ? 16 : packets ? packets : 1;
        gCore.write(kGusb2, gCore.read(kGusb2) & ~((1u << 6) | (1u << 8)));
        gCore.write(kGusb3, gCore.read(kGusb3) & ~(1u << 17));
        if (!gSuperSpeed) gCore.write(kDcfg, gCore.read(kDcfg) & ~7u);
        barrier();
        return result;
    }
    uint32_t XDCI_PERIODIC_USAGE() override { return member<uint32_t>(kXdciPeriodicUsage) != 0; }
    void XDCI_PERIODIC_SET(uint32_t) override {}
    IOReturn cable(bool connected) { return changePowerStateTo(connected ? 4 : 0); }
};
OSDefineMetaClassAndStructors(QcomDwc3Xdci, AppleUSBXDCI)

#if XY_USB_HOST_ENABLED
class QcomDwc3Xhci : public AppleUSBXHCI {
    OSDeclareDefaultStructors(QcomDwc3Xhci)
public:
    uint32_t XHCI_DESIRED_POWER() override { return 3; }
    uint64_t XHCI_READ64(void *base, uint32_t offset) override {
        const auto *reg = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        const uint32_t low = reg[0];
        return low | (uint64_t(reg[1]) << 32);
    }
    void XHCI_WRITE64(void *base, uint32_t offset, uint64_t value) override {
        auto *reg = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        reg[1] = uint32_t(value >> 32);
        barrier();
        reg[0] = uint32_t(value);
        barrier();
    }
};
OSDefineMetaClassAndStructors(QcomDwc3Xhci, AppleUSBXHCI)
#endif

namespace {
#if XY_USB_HOST_ENABLED
QcomDwc3Nub *gHostNub;
#endif
bool gDeviceHalted = true;
bool gDirectPowerActive = false;
bool gDmaUncertain;

template<class T>
bool publishController(QcomDwc3Nub *&published, T *&controller, bool host)
{
    auto *nub = OSTypeAlloc(QcomDwc3Nub);
    auto *driver = OSTypeAlloc(T);
    auto *memory = IODeviceMemory::withRange(host ? kCore : kAppleWindow, host ? 0x8000 : 0x1000);
    const OSObject *range[] = {memory};
    auto *ranges = memory ? OSArray::withObjects(range, 1) : nullptr;
    const uint32_t zero = 0;
    auto *bus = OSData::withBytes(&zero, host ? sizeof(zero) : 1);
    auto *config = host ? nullptr : OSData::withBytes("standardMuxPTP", sizeof("standardMuxPTP"));
    const bool usb2Device = !host && !gSuperSpeed;
    const uint32_t usbVersion = 0x0200;
    auto *bcdUsb = usb2Device ? OSData::withBytes(&usbVersion, sizeof(usbVersion)) : nullptr;
    bool started = false;
    if (nub && driver && ranges && bus && (host || config) && (!usb2Device || bcdUsb) &&
        nub->init() && driver->init()) {
        nub->setName(host ? "usb-host0" : "usb-drd0");
        nub->setDeviceMemory(ranges);
        nub->setProperty("bus-number", bus);
        if (bcdUsb) nub->setProperty("bcd-usb-version", bcdUsb);
        if (!host) {
            nub->setProperty("configuration-string", config);
            nub->setProperty("u1-init-disable", true);
            nub->setProperty("u2-init-disable", true);
        }
        auto *platform = IOService::getPlatform();
        if (nub->attach(platform)) {
            if (nub->initPowerDomain()) {
                nub->registerService();
                QcomDwc3Nub::route(nub);
                if (driver->attach(nub)) {
                    started = driver->start(nub);
                    if (!started) {
                        driver->detach(nub);
                        gDmaUncertain = true;
                    }
                }
            }
            if (!started) {
                QcomDwc3Nub::route(nullptr);
                nub->stopPowerDomain();
                nub->terminate(kIOServiceSynchronous);
            }
        }
    }
    OSSafeReleaseNULL(bcdUsb);
    OSSafeReleaseNULL(config);
    OSSafeReleaseNULL(bus);
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(memory);
    if (started) {
        const IOInterruptState state = IOSimpleLockLockDisableInterrupt(gIrqLock);
        published = nub;
        controller = driver;
        IOSimpleLockUnlockEnableInterrupt(gIrqLock, state);
    } else {
        OSSafeReleaseNULL(driver);
        OSSafeReleaseNULL(nub);
    }
    return started;
}

bool haltDevice()
{
    if (!gCore.va) return true;
    gCore.write(kDctl, gCore.read(kDctl) & ~(1u << 31));
    barrier();
    gDeviceHalted = waitBits(gCore, kDsts, 1u << 22, 1u << 22);
    return gDeviceHalted;
}

void leaveDevice()
{
    IOService::getResourceService()->removeProperty("AppleUSBCableType");
    __atomic_store_n(&gDeviceEnabled, false, __ATOMIC_RELEASE);
    if (gDevice) {
        const unsigned before = __atomic_load_n(&gDiag.powerOff, __ATOMIC_RELAXED);
        gDiag.cableRc = gDevice->cable(false);
        if (gDirectPowerActive) {
            gDevice->powerStateWillChangeTo(0, 0, gDevice);
            gDevice->setPowerState(0, gDevice);
            gDevice->powerStateDidChangeTo(0, 0, gDevice);
            gDirectPowerActive = false;
        }
        for (unsigned i = 0; i < 100 && !gDeviceHalted; ++i) {
            if (__atomic_load_n(&gDiag.powerOff, __ATOMIC_RELAXED) != before) break;
            IOSleep(10);
        }
    }
    vbusOverride(false);
    haltDevice();
    QcomDwc3Nub::route(nullptr);
}

bool leaveHost()
{
#if XY_USB_HOST_ENABLED
    if (!gHostNub) return true;
    const bool stopped = gHostNub->terminate(kIOServiceSynchronous);
    QcomDwc3Nub::route(nullptr);
    if (stopped) OSSafeReleaseNULL(gHostNub);
    return stopped;
#else
    return true;
#endif
}

struct RegisterSnapshot {
    uint32_t dsts, dalepena, dcfg, gctl, gusb2, qscr08, qscr10, gfsr, fsr;
};

RegisterSnapshot readRegisters()
{
    // Called with the lifecycle lock held, including during failed bring-up.
    RegisterSnapshot regs = {};
    if (gCore.va && validDwc3Id(gDiag.id) && (gGcc.read(kUsbGdsc) & kGdscOn)) {
        regs.dsts = gCore.read(kDsts);
        regs.dalepena = gCore.read(kDalePena);
        regs.dcfg = gCore.read(kDcfg);
        regs.gctl = gCore.read(kGctl);
        regs.gusb2 = gCore.read(kGusb2);
        regs.qscr08 = gScratch.read(kQscr08);
        regs.qscr10 = gScratch.read(kQscr10);
    }
    regs.gfsr = gSmmu.va ? gSmmu.read(0x48) : gDiag.gfsr;
    regs.fsr = gRoute.active ? gSmmu.read(gRoute.cb + 0x58) : gDiag.fsr;
    return regs;
}

void logDiagnostics(const char *event, bool locked)
{
    const auto regs = locked ? readRegisters() : RegisterSnapshot{};
    if (locked) {
        gDiag.pwrState = gDevice ? int(gDevice->getPowerState()) : -1;
        gDiag.nubPwr = gDeviceNub ? int(gDeviceNub->getPowerState()) : -1;
        auto *root = IOService::getPMRootDomain();
        gDiag.rootPwr = root ? int(root->getPowerState()) : -1;
        gDiag.nubSetCalls = gDeviceNub ? gDeviceNub->powerCallbacks() : 0u;
    }
    if (locked && ss.pcs && gCore.va && (gGcc.read(ssDomain)&kGdscOn) &&
        (gGcc.read(kUsbGdsc)&kGdscOn) && !(gGcc.read(ssAux)&kClockOff)) {
        kprintf("XGPU XUSB SS %s pcs=%x pipe=%x mux=%x pwr=%x lt=%x states=%x speeds=%x cfg=%x pin=%x\n",
                event,ssQmp.read(0x1e14),gGcc.read(ssPipe),gGcc.read(ssMux),
                gScratch.read(kQscr30),gCore.read(0x164),
                __atomic_load_n(&ssLtMask,__ATOMIC_RELAXED),
                __atomic_load_n(&ssSpeedMask,__ATOMIC_RELAXED),gCore.read(kGusb3),ssPad.read(4)&1u);
    }
    kprintf("XGPU XUSB %s stage=%d gsnpsid=0x%x slot=%d bank=%d xdci=%d started=%u "
            "role=%u pon=%u poff=%u irqs=%u rst=%d dsts=0x%x dalepena=0x%x dcfg=0x%x "
            "gctl=0x%x gusb2=0x%x qscr08=0x%x qscr10=0x%x gfsr=0x%x fsr=0x%x "
            "qscr08_before=0x%x qscr08_after=0x%x "
            "smmu_step=%d smmu_id0=0x%x smmu_id1=0x%x smmu_scr0=0x%x "
            "smmu_smr=0x%x smmu_s2cr=0x%x smmu_cb_fault=0x%x cable_rc=0x%x cable_retries=%u pwr_state=%d nub_pwr=%d "
            "root_pwr=%d nub_set=%u sps_rc=0x%x\n",
            event, __atomic_load_n(&gDiag.stage, __ATOMIC_ACQUIRE), gDiag.id, gDiag.slot,
            gDiag.bank, gDiag.xdciLoad, gDiag.started, __atomic_load_n(&gRole, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gDiag.powerOn, __ATOMIC_RELAXED),
            __atomic_load_n(&gDiag.powerOff, __ATOMIC_RELAXED),
            __atomic_load_n(&gDiag.irqs, __ATOMIC_RELAXED),
            __atomic_load_n(&gDiag.resetRc, __ATOMIC_RELAXED),
            regs.dsts, regs.dalepena, regs.dcfg, regs.gctl, regs.gusb2, regs.qscr08, regs.qscr10,
            regs.gfsr, regs.fsr, gDiag.qscr08_before, gDiag.qscr08_after,
            gDiag.smmuStep, gDiag.smmuId0, gDiag.smmuId1, gDiag.smmuScr0,
            gDiag.smmuMatchSmr, gDiag.smmuMatchS2cr, regs.fsr & kSmmuFaultMask,
            unsigned(locked ? gDiag.cableRc : kIOReturnNotReady),
            locked ? gDiag.cableRetries : 0u, locked ? gDiag.pwrState : -1,
            locked ? gDiag.nubPwr : -1, locked ? gDiag.rootPwr : -1,
            locked ? gDiag.nubSetCalls : 0u, unsigned(locked ? gDiag.directSpsRc : kIOReturnNotReady));
}

void setRole(Role wanted)
{
    const auto current = Role(__atomic_load_n(&gRole, __ATOMIC_ACQUIRE));
    if (current == wanted) return;
    if (current == Device) leaveDevice();
#if XY_USB_HOST_ENABLED
    if (current == Host && !leaveHost()) { stage(-18); return; }
    if (wanted == Host && !haltDevice()) {
        stage(-19);
        wanted = Detached;
    }
#endif

    if (wanted != Detached) {
#if XY_USB_HOST_ENABLED
        const uint32_t mode = wanted == Host ? 1u : 2u;
#else
        const uint32_t mode = 2u;
#endif
        gCore.write(kGctl, (gCore.read(kGctl) & ~(3u << 12)) | (mode << 12));
        barrier();
    }
#if XY_USB_HOST_ENABLED
    if (wanted == Host) {
        QcomDwc3Xhci *host = nullptr;
        if (publishController(gHostNub, host, true)) host->release();
        else { stage(-20); wanted = Detached; }
    } else
#endif
    if (wanted == Device) {
        QcomDwc3Nub::route(gDeviceNub);
        __atomic_store_n(&gDeviceEnabled, true, __ATOMIC_RELEASE);
        IOService::getResourceService()->setProperty("AppleUSBCableType", "USBHost");
        gDeviceHalted = false;
        gDiag.cableRc = gDevice->cable(true);
    }
    __atomic_store_n(&gRole, unsigned(wanted), __ATOMIC_RELEASE);
    if (current != wanted) logDiagnostics("ROLE", true);
}

bool releaseHardware()
{
    if (ss.acquired) { selectUtmiClock(); stopSs(); }
    if (gRoute.active) {
        SmmuLease lease;
        if (!lease.held || !restoreRouteLocked()) return false;
    }
    if (gTable && !gRoute.replaced) {
        gTable->complete();
        OSSafeReleaseNULL(gTable);
    }
    return true;
}

static int usbSysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp; (void)arg1; (void)arg2;
    char summary[1792];
    char resetTrace[192];
    formatResetTrace(resetTrace, sizeof(resetTrace));
    auto *lock = __atomic_load_n(&gLifecycle, __ATOMIC_ACQUIRE);
    if (lock) IOLockLock(lock);
    const auto regs = lock ? readRegisters() : RegisterSnapshot{};
    if (lock) {
        gDiag.pwrState = gDevice ? int(gDevice->getPowerState()) : -1;
        gDiag.nubPwr = gDeviceNub ? int(gDeviceNub->getPowerState()) : -1;
        auto *root = IOService::getPMRootDomain();
        gDiag.rootPwr = root ? int(root->getPowerState()) : -1;
        gDiag.nubSetCalls = gDeviceNub ? gDeviceNub->powerCallbacks() : 0u;
    }
    const int n = snprintf(summary, sizeof(summary),
        "stage=%d gsnpsid=0x%x smmu_slot=%d smmu_bank=%d smmu_replaced=%u xdci_load=%d xhci_load=%d "
        "started=%u power_on=%u power_off=%u irqs=%u reset_rc=%d dsts=0x%x dalepena=0x%x dcfg=0x%x "
        "gctl=0x%x gusb2=0x%x qscr08=0x%x qscr10=0x%x role=%u smmu_gfsr=0x%x smmu_cb_fsr=0x%x smmu_cb_fault=0x%x "
        "cable_rc=0x%x cable_retries=%u pwr_state=%d nub_pwr=%d quiesce_calls=%u "
        "smmu_step=%d smmu_id0=0x%x smmu_scr0=0x%x smmu_id1=0x%x "
        "smmu_smr=0x%x smmu_s2cr=0x%x root_pwr=%d nub_set=%u sps_rc=0x%x "
        "vrm_ok=%u clk_mask=0x%x tcsr_u2=0x%x rep_apid=%d rep_st=0x%x phy_err=%u eud=0x%x "
        "xo_rc=%d sn2_rc=%d rep_en_before=0x%x setprops=%u setprops_rc=0x%x fs_retry=%u fs_state=%u ss_step=%u ss_pcs=0x%x ss_on=%u "
        "ss_pad=0x%x ss_domain=0x%x ss_aux=0x%x ss_common=0x%x ss_pipe=0x%x ss_mux=0x%x "
        "ss_ref=0x%x ss_cfg=0x%x ss_bcr=0x%x ss_phy=0x%x ss_reject=%u ss_lt=0x%x ss_speeds=0x%x ss_pre=0x%x ss_live=0x%x ss_bus=0x%x ss_rx=0x%x ss_addr=%u ss_n=%u ss_i=%u ss_d=0x%x ss_c=0x%x ss_e=0x%x ss_s=0x%x ss_a=0x%x ss_pin=%u ss_select=%u ss_now=%u ss_saved=%u %s",
        __atomic_load_n(&gDiag.stage, __ATOMIC_ACQUIRE), gDiag.id, gDiag.slot, gDiag.bank, gDiag.replaced,
        gDiag.xdciLoad, gDiag.xhciLoad, gDiag.started, __atomic_load_n(&gDiag.powerOn, __ATOMIC_RELAXED),
        __atomic_load_n(&gDiag.powerOff, __ATOMIC_RELAXED), __atomic_load_n(&gDiag.irqs, __ATOMIC_RELAXED),
        __atomic_load_n(&gDiag.resetRc, __ATOMIC_RELAXED),
        regs.dsts, regs.dalepena, regs.dcfg, regs.gctl, regs.gusb2, regs.qscr08, regs.qscr10,
        __atomic_load_n(&gRole, __ATOMIC_ACQUIRE), regs.gfsr, regs.fsr,
        regs.fsr & kSmmuFaultMask, unsigned(lock ? gDiag.cableRc : kIOReturnNotReady),
        lock ? gDiag.cableRetries : 0u, lock ? gDiag.pwrState : -1, lock ? gDiag.nubPwr : -1,
        __atomic_load_n(&gDiag.quiesceCalls, __ATOMIC_RELAXED),
        gDiag.smmuStep, gDiag.smmuId0, gDiag.smmuScr0, gDiag.smmuId1,
        gDiag.smmuMatchSmr, gDiag.smmuMatchS2cr, lock ? gDiag.rootPwr : -1,
        lock ? gDiag.nubSetCalls : 0u, unsigned(lock ? gDiag.directSpsRc : kIOReturnNotReady),
        gDiag.vrmOk, gDiag.clkMask, gDiag.tcsrAfter, __atomic_load_n(&gDiag.repApid, __ATOMIC_RELAXED),
        gDiag.repAfter08, gDiag.phyErr, gDiag.eudVal, gDiag.xoRc, gDiag.sn2Rc, gDiag.repBefore46,
        __atomic_load_n(&gDiag.setPropsCalls, __ATOMIC_RELAXED),
        unsigned(__atomic_load_n(&gDiag.setPropsLastRc, __ATOMIC_RELAXED)), lock ? gDiag.fsReenumerate : 0u, lock ? gDiag.fsState : 0u, ssStep, ssStatus, unsigned(gSuperSpeed),
        ss.pad, ss.domain, ss.aux, ss.common, ss.pipe, ss.mux, ss.ref, ss.cfg, ss.globalBcr,
        ss.phyBcr, ss.reject, __atomic_load_n(&ssLtMask,__ATOMIC_RELAXED),
        __atomic_load_n(&ssSpeedMask,__ATOMIC_RELAXED),
        __atomic_load_n(&ssPreMask,__ATOMIC_RELAXED), __atomic_load_n(&ssLiveMask,__ATOMIC_RELAXED),
        __atomic_load_n(&ssBusMask,__ATOMIC_RELAXED), __atomic_load_n(&ssRxMask,__ATOMIC_RELAXED),
        __atomic_load_n(&ssAddressSeen,__ATOMIC_ACQUIRE),
        __atomic_load_n(&ssOther,__ATOMIC_RELAXED), __atomic_load_n(&ssOtherIrq,__ATOMIC_ACQUIRE),
        __atomic_load_n(&ssOtherDsts,__ATOMIC_RELAXED), __atomic_load_n(&ssOtherDcfg,__ATOMIC_RELAXED),
        __atomic_load_n(&ssOtherEps,__ATOMIC_RELAXED), __atomic_load_n(&ssOtherStates,__ATOMIC_RELAXED),
        __atomic_load_n(&ssOtherActive,__ATOMIC_RELAXED), ss.rawPin, ss.selActual,
        lock && ss.pcs ? ssPad.read(4)&1u : 2u, ss.selSaved, resetTrace);
    if (lock) IOLockUnlock(lock);
    if (n < 0 || unsigned(n) >= sizeof(summary)) return EOVERFLOW;
    return SYSCTL_OUT(req, summary, unsigned(n) + 1);
}
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_usb_dwc3, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                 nullptr, 0, usbSysctl, "A", "Xuanyuan native USB DWC3 diagnostics");

static void traceHex(char *output, const uint8_t *bytes, unsigned count)
{
    constexpr char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < count; ++i) {
        *output++ = digits[bytes[i] >> 4];
        *output++ = digits[bytes[i] & 0xfu];
    }
    *output = '\0';
}

static int usbTraceSysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp; (void)arg1; (void)arg2;
    char summary[4096];
    char keys[sizeof(gDiag.setPropsKeys)] = {};
    if (auto *lock = gSetPropsKeysLock) {
        IOLockLock(lock);
        memcpy(keys, gDiag.setPropsKeys, sizeof(keys));
        IOLockUnlock(lock);
    }

    uint64_t evPhys = 0;
    uint32_t evSiz = 0, evCount = 0;
    uint32_t evWords[sizeof(gDiag.evWords) / sizeof(gDiag.evWords[0])];
    DwcTraceSnapshot dwc = {};
    char live[256] = {};
    int liveLength = 0;
    if (auto *lock = __atomic_load_n(&gLifecycle, __ATOMIC_ACQUIRE)) {
        IOLockLock(lock);
        evPhys = gDiag.evPhys;
        evSiz = gDiag.evSiz;
        evCount = gDiag.evCountCaptured;
        memcpy(evWords, gDiag.evWords, evCount * sizeof(evWords[0]));
        dwc = gDiag.dwc;
        if (gCore.va != nullptr) {
            uint32_t gicState = 0;
            const IOReturn gicRc = armcpu_spi_state_owned(kIrq, &gicState);
            const auto *nub = gDeviceNub;
            liveLength = snprintf(live, sizeof(live),
                " live=evsiz:0x%x/evcnt:0x%x/devten:0x%x/dctl:0x%x/dsts:0x%x/dalep:0x%x"
                "/gic:0x%x/gic_rc:0x%x/spi:%llu/nub:%u,%u,%u/en:%u,%u",
                gCore.read(kEventSize), gCore.read(kEventCount), gCore.read(kDevten),
                gCore.read(kDctl), gCore.read(kDsts), gCore.read(kDalePena),
                gicState, unsigned(gicRc), static_cast<unsigned long long>(armcpu_spi_count(kIrq)),
                nub ? unsigned(nub->isInterruptEnabled()) : 0u,
                nub ? QcomDwc3Nub::inflightCount() : 0u,
                nub ? unsigned(QcomDwc3Nub::isStormMasked()) : 0u,
                nub ? nub->enableCount() : 0u, nub ? nub->disableCount() : 0u);
        }
        IOLockUnlock(lock);
    }
    if (liveLength < 0 || size_t(liveLength) >= sizeof(live)) return EOVERFLOW;

    constexpr unsigned kMaxTraceEvents = 48;
    unsigned evTotal = 0, evOff = 0;
    for (unsigned i = evCount; i > 0; --i) {
        if (evWords[i - 1] && ++evTotal <= kMaxTraceEvents) evOff = i - 1;
    }
    int n = snprintf(summary, sizeof(summary),
                     "setprops_keys=%s ev_phys=0x%llx ev_siz=0x%x ev_n=%u ev_total=%u ev_off=%u ev=",
                     keys, static_cast<unsigned long long>(evPhys), evSiz, evCount, evTotal, evOff);
    if (n < 0 || size_t(n) >= sizeof(summary)) return EOVERFLOW;
    size_t used = size_t(n);
    for (unsigned i = evOff; i < evCount; ++i) {
        if (!evWords[i]) continue;
        n = snprintf(summary + used, sizeof(summary) - used, "%s%08x", i == evOff ? "" : ",", evWords[i]);
        if (n < 0 || size_t(n) >= sizeof(summary) - used) return EOVERFLOW;
        used += size_t(n);
    }
    char devDesc[2 * sizeof(dwc.devDesc) + 1];
    char lastSetup[2 * sizeof(dwc.lastSetup) + 1];
    char ep0Snap[2 * sizeof(dwc.ep0Snap) + 1];
    traceHex(devDesc, dwc.devDesc, dwc.hasDevDesc ? sizeof(dwc.devDesc) : 0);
    traceHex(lastSetup, dwc.lastSetup, dwc.hasSetup ? sizeof(dwc.lastSetup) : 0);
    traceHex(ep0Snap, dwc.ep0Snap, dwc.ep0Length);
    n = snprintf(summary + used, sizeof(summary) - used,
                 " dwc_cfg=gsb0:0x%x/gsb1:0x%x/gsts:0x%x/tx0:0x%x/rx0:0x%x/hw:%x,%x,%x/p:%x,%x,%x,%x"
                 "%s%s%s%s%s%s%s irqs=",
                 dwc.gsbuscfg0, dwc.gsbuscfg1, dwc.gsts, dwc.gtxfifo0, dwc.grxfifo0,
                 dwc.hw0, dwc.hw6, dwc.hw7, dwc.params[0], dwc.params[1], dwc.params[2], dwc.params[3],
                 dwc.hasDevDesc ? " dev_desc=" : "", devDesc,
                 dwc.hasSetup ? " last_setup=" : "", lastSetup,
                 dwc.ep0Length ? " ep0_snap=" : "", ep0Snap, live);
    if (n < 0 || size_t(n) >= sizeof(summary) - used) return EOVERFLOW;
    used += size_t(n);

    bool first = true;
    for (const auto &sample : gDiag.irqLog) {
        const uint32_t irq = __atomic_load_n(&sample.n, __ATOMIC_ACQUIRE);
        if (!irq) continue;
        char setup[17], ep0[17];
        if (sample.hasSetup) traceHex(setup, sample.setup, 8);
        if (sample.hasEp0) traceHex(ep0, sample.ep0, 8);
        n = snprintf(summary + used, sizeof(summary) - used, "%s%u:%x/%x/%x/%s/%s/%x/%x",
                     first ? "" : ",", irq, sample.evcnt, sample.dsts, sample.dcfg,
                     sample.hasSetup ? setup : "-", sample.hasEp0 ? ep0 : "-", sample.dctl, sample.dalepena);
        if (n < 0 || size_t(n) >= sizeof(summary) - used) return EOVERFLOW;
        used += size_t(n);
        first = false;
    }
    return SYSCTL_OUT(req, summary, used + 1);
}
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_usb_trace, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                 nullptr, 0, usbTraceSysctl, "A", "Xuanyuan native USB DWC3 event trace");

// The caller holds gLifecycle to keep the driver and log allocation alive.
static size_t copyXdciLog(char *output, size_t capacity)
{
    if (!gDevice) return 0;
    const uintptr_t base = reinterpret_cast<uintptr_t>(gDevice);
    if (!kernelRange(base, kXdciLogBufCursor + sizeof(char *))) return 0;

    const uint32_t size = *reinterpret_cast<const volatile uint32_t *>(base + kXdciLogBufSize);
    const auto *ring = controllerBuffer(base, kXdciLogBufStart);
    const uintptr_t start = reinterpret_cast<uintptr_t>(ring);
    const uintptr_t cursor = reinterpret_cast<uintptr_t>(controllerBuffer(base, kXdciLogBufCursor));
    if (size != kXdciLogBytes || !kernelRange(start, size) ||
        cursor < start || cursor - start >= size) return 0;

    const size_t offset = cursor - start;
    const size_t prefixEnd = offset + (ring[offset] != 0);
    const size_t prefixStart = prefixEnd > capacity ? prefixEnd - capacity : 0;
    const size_t prefixLength = prefixEnd - prefixStart;

    // A previous pass can leave log bytes beyond the cursor.
    size_t suffixStart = offset + 1, suffixEnd = size;
    while (suffixEnd > suffixStart && !ring[suffixEnd - 1]) --suffixEnd;
    while (suffixStart < suffixEnd && !ring[suffixStart]) ++suffixStart;
    const size_t available = capacity - prefixLength;
    if (suffixEnd - suffixStart > available) suffixStart = suffixEnd - available;
    const size_t suffixLength = suffixEnd - suffixStart;

    const size_t length = suffixLength + prefixLength;
    for (size_t i = 0; i < length; ++i) {
        const size_t index = i < suffixLength ? suffixStart + i : prefixStart + i - suffixLength;
        const uint8_t byte = ring[index];
        output[i] = (byte >= 0x20 && byte <= 0x7e) || byte == '\n' ? char(byte) : ' ';
    }
    return length;
}

static int usbXdciLogSysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp; (void)arg1; (void)arg2;
    // Snapshot on demand, keeping the full ring off the kernel stack.
    constexpr size_t capacity = kXdciLogBytes + 1;
    auto *log = static_cast<char *>(IOMallocZeroData(capacity));
    if (!log) return ENOMEM;
    size_t length = 0;
    if (auto *lock = __atomic_load_n(&gLifecycle, __ATOMIC_ACQUIRE)) {
        IOLockLock(lock);
        length = copyXdciLog(log, capacity - 1);
        IOLockUnlock(lock);
    }
    log[length] = '\0';
    const int error = SYSCTL_OUT(req, log, length + 1);
    IOFreeData(log, capacity);
    return error;
}
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_usb_xdci_log, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                 nullptr, 0, usbXdciLogSysctl, "A", "Xuanyuan AppleUSBXDCI debug log");
} // namespace

extern "C" bool qcom_dwc3_bring_up()
{
    stage(1);
    if (!gGcc.open(0x00100000, 0x60000) || !gScratch.open(kQscratch - kScratchOffset, 0x2000)) {
        stage(-1);
        return false;
    }
    const uint32_t gdsc = gGcc.read(kUsbGdsc);
    if (!(gdsc & kGdscOn)) {
        gGcc.write(kUsbGdsc, gdsc & ~1u); // Clear SW_COLLAPSE.
        barrier();
        // The handoff registers still require their access clocks after power-up.
        if (!waitBits(gGcc, kUsbGdsc, kGdscOn, kGdscOn, 100) ||
            ((gGcc.read(kMasterCbcr) | gGcc.read(kCfgNocAxiCbcr)) & kClockOff)) {
            stage(-2);
            return false;
        }
    }
    stage(2);
    if (!gCore.open(kAppleWindow, 0x1000)) { stage(-3); return false; }
    const auto id = gCore.read(kGsnpsid);
    if (!validDwc3Id(id)) { stage(-4); return false; }
    gDiag.id = id;
    // Require the UEFI handoff to be idle before taking ownership of DMA.
    const auto mode = (gCore.read(kGctl) >> 12) & 3u;
    if ((mode == 1) || (gCore.read(kDctl) & (1u << 31))) { stage(-5); return false; }
    // Suppress core register snapshots until the clocks and controller ID are reverified.
    gDiag.id = 0;
    voteUsbRails();
    if (!clocksAndResets()) return finishHardwareBringUp(-28);
    stage(5);
    gDiag.smmuStep = smmuIdentity();
    if (gSmmu.va) {
        gDiag.smmuId0 = gSmmu.read(0x20);
        gDiag.smmuId1 = gSmmu.read(0x24);
        gDiag.smmuScr0 = gSmmu.read(0);
    }
    if (gDiag.smmuStep) return finishHardwareBringUp(-6);
    if (!initRepeater()) return finishHardwareBringUp(-29);
    pulseReset(kQusb2PhyBcr, 150);
    if (!initM31Phy()) return finishHardwareBringUp(-30);
    gSuperSpeed=prepareSs();
    kprintf("XGPU XUSB SS step=%u enabled=%u\n",ssStep,unsigned(gSuperSpeed));
    if (!gSuperSpeed) {
        selectUtmiClock();
        stopSs();
    }
    gDiag.id = gCore.read(kGsnpsid);
    if (!validDwc3Id(gDiag.id)) return finishHardwareBringUp(-31);
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(gIrqLock);
    gScratchOwned = true;
    IOSimpleLockUnlockEnableInterrupt(gIrqLock, state);
    return finishHardwareBringUp();
}

extern "C" void qcom_dwc3_vbus(int online)
{
    __atomic_store_n(&gVbusState, online, __ATOMIC_RELEASE);
}

namespace {
bool loaded(int rc) { return rc == kOSReturnSuccess || rc == kOSKextReturnStartStopError; }

bool startControllers()
{
    if (!qcom_dwc3_bring_up()) return false;
    stage(7);
    gDiag.xdciLoad = OSKextLoadKextWithIdentifier("com.apple.driver.AppleUSBXDCI");
    bool controllersLoaded = loaded(gDiag.xdciLoad);
#if XY_USB_HOST_ENABLED
    gDiag.xhciLoad = OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI");
    controllersLoaded = controllersLoaded && loaded(gDiag.xhciLoad);
#endif
    if (!controllersLoaded) { stage(-8); return false; }
    stage(8);
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { stage(-9); return false; }
    xuanyuan_usb_dwc3_static_init();
    if (OSMetaClass::postModLoad(handle)) { stage(-10); return false; }
    stage(10);
    if (!QcomDwc3Nub::attachLine()) { stage(-26); return false; }
    __atomic_store_n(&gDeviceEnabled, true, __ATOMIC_RELEASE);
    const bool published = publishController(gDeviceNub, gDevice, false);
    __atomic_store_n(&gDeviceEnabled, published && vbusPresent(), __ATOMIC_RELEASE);
    if (published) {
        gDeviceHalted = (gCore.read(kDsts) & (1u << 22)) != 0;
        gDiag.started = 1;
    }
    // An IRQ storm can be detected before controller publication finishes.
    int starting = 10;
    __atomic_compare_exchange_n(&gDiag.stage, &starting, published ? 12 : -11, false,
                                __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    return published;
}

// Called once under the lifecycle lock after the initial IRQ activity.
void captureEventBuffer()
{
    auto &dwc = gDiag.dwc;
    dwc.gsbuscfg0 = gCore.read(0x100);
    dwc.gsbuscfg1 = gCore.read(0x104);
    dwc.gsts = gCore.read(0x118);
    dwc.gtxfifo0 = gCore.read(0x300);
    dwc.grxfifo0 = gCore.read(0x380);
    dwc.hw0 = gCore.read(0x140);
    dwc.hw6 = gCore.read(0x158);
    dwc.hw7 = gCore.read(0x15c);
    const uintptr_t base = reinterpret_cast<uintptr_t>(gDevice);
    if (kernelRange(base, kXdciParameters + sizeof(dwc.params))) {
        const auto *params = reinterpret_cast<const volatile uint32_t *>(base + kXdciParameters);
        for (unsigned i = 0; i < sizeof(dwc.params) / sizeof(dwc.params[0]); ++i)
            dwc.params[i] = params[i];

        const auto *descriptor = controllerBuffer(base, kDeviceDescriptorOffset);
        if (kernelRange(reinterpret_cast<uintptr_t>(descriptor), sizeof(dwc.devDesc)) &&
            descriptor[0] == sizeof(dwc.devDesc) && descriptor[1] == 1) {
            for (unsigned i = 0; i < sizeof(dwc.devDesc); ++i) dwc.devDesc[i] = descriptor[i];
            dwc.hasDevDesc = dwc.devDesc[0] == sizeof(dwc.devDesc) && dwc.devDesc[1] == 1;
        }
        dwc.hasSetup = readSetup(base, dwc.lastSetup);
        dwc.ep0Length = readEp0(base, dwc.ep0Snap, sizeof(dwc.ep0Snap),
                               dwc.hasSetup ? dwc.lastSetup : nullptr);
    }

    const uint32_t evLo = gCore.read(kEventAddrLo);
    const uint32_t evHi = gCore.read(kEventAddrHi);
    const uint32_t evSiz = gCore.read(kEventSize);
    const uint64_t evPhys = (uint64_t(evHi) << 32) | evLo;
    if (evPhys < 0x80000000ULL || evPhys >= 0x1000000000ULL || (evPhys & 3u)) return;
    gDiag.evPhys = evPhys;
    gDiag.evSiz = evSiz;

    constexpr unsigned pageBytes = 4096;
    const unsigned offset = unsigned(evPhys & (pageBytes - 1));
    const unsigned pageWords = (pageBytes - offset) / sizeof(uint32_t);
    const unsigned ringWords = (evSiz & 0xffffu) / sizeof(uint32_t);
    unsigned count = sizeof(gDiag.evWords) / sizeof(gDiag.evWords[0]);
    if (count > pageWords) count = pageWords;
    if (count > ringWords) count = ringWords;
    if (!count) return;

    auto memory = IOMemoryDescriptor::withPhysicalAddress(evPhys & ~4095ULL, pageBytes, kIODirectionIn);
    if (!memory) return;
    auto map = memory->map(kIOMapAnywhere | kIOMapReadOnly);
    // The controller can reprogram the event buffer while the mapping is created.
    if (map && map->getVirtualAddress() && gCore.read(kEventAddrLo) == evLo &&
        gCore.read(kEventAddrHi) == evHi && gCore.read(kEventSize) == evSiz) {
        const auto *words = reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress() + offset);
        barrier();
        for (unsigned i = 0; i < count; ++i) gDiag.evWords[i] = words[i];
        gDiag.evCountCaptured = count;
    }
    OSSafeReleaseNULL(map);
    OSSafeReleaseNULL(memory);
}

void worker(void *, wait_result_t)
{
    for (unsigned elapsed = 0; elapsed < 3000 && !stopping(); elapsed += 1000)
        IOSleep(1000);
    auto *lock = __atomic_load_n(&gLifecycle, __ATOMIC_ACQUIRE);
#if XY_USB_HOST_ENABLED
    unsigned forceHost = 0;
    PE_parse_boot_argn("usb-host", &forceHost, sizeof(forceHost));
#endif
    constexpr unsigned kSnapshotIntervalMs = 15000;
    uint64_t nextSnapshot = 0;
    uint64_t nextCableRetry = 0;
    uint64_t fsQuietUntil = 0, fsExpire = 0;
    unsigned fsIrqs = 0;
    bool fsRetryClosed = false;
    uint64_t directSpsDeadline = 0;
    bool directSpsTried = false;
    bool evCaptured = false;
    unsigned lastIrqs = 0;
    uint64_t irqChangedAt = 0, irqQuietInterval, irqCaptureLimit;
    clock_interval_to_absolutetime_interval(2, kSecondScale, &irqQuietInterval);
    clock_interval_to_absolutetime_interval(5, kSecondScale, &irqCaptureLimit);
    unsigned snapshots = 0;
    bool ready = false;
    IOLockLock(lock);
    if (!stopping()) {
        ready = startControllers();
        if (!ready && !gDmaUncertain && !releaseHardware()) stage(-21);
        logDiagnostics("START", true);
        if (ready) clock_interval_to_deadline(kSnapshotIntervalMs, kMillisecondScale, &nextSnapshot);
    }
    IOLockUnlock(lock);
    while (ready && !stopping()) {
        IOLockLock(lock);
        if (!stopping() && !gDmaUncertain) {
            const int vbus = __atomic_load_n(&gVbusState, __ATOMIC_ACQUIRE);
#if XY_USB_HOST_ENABLED
            const Role wanted = vbus != 0 ? Device : forceHost ? Host : Detached;
#else
            const Role wanted = vbus != 0 ? Device : Detached;
#endif
            setRole(wanted);
            if (wanted==Device && gSuperSpeed && gCore.va) sampleLt(gCore.read(kDsts));
            // The role poll runs every 250 ms. Give the configurator a second between cable requests.
            const bool deviceRole = __atomic_load_n(&gRole, __ATOMIC_ACQUIRE) == Device;
            if (deviceRole && gDevice && gDiag.cableRc != kIOReturnSuccess) {
                uint64_t now;
                clock_get_uptime(&now);
                if (!nextCableRetry) {
                    clock_interval_to_deadline(1000, kMillisecondScale, &nextCableRetry);
                } else if (now >= nextCableRetry) {
                    const IOReturn rc = gDevice->cable(true);
                    ++gDiag.cableRetries;
                    gDiag.cableRc = rc;
                    clock_interval_to_deadline(1000, kMillisecondScale, &nextCableRetry);
                    if (rc == kIOReturnSuccess)
                        logDiagnostics("CABLE_OK", true);
                }
            } else {
                nextCableRetry = 0;
            }
            // Acknowledged OFF after the single FS retry closes the first
            // power epoch. Preserve the lifetime counters for diagnostics.
            const auto needsDevicePower = []() {
                const unsigned on = __atomic_load_n(&gDiag.powerOn, __ATOMIC_ACQUIRE);
                if (on == 0) return true;
                return gDiag.fsReenumerate == 1 && gDiag.fsState == 7 && on == 1 &&
                       __atomic_load_n(&gDiag.powerOff, __ATOMIC_ACQUIRE) == 1 &&
                       !gDirectPowerActive && gDevice && gDevice->getPowerState() == 0 &&
                       vbusPresent() && !stopping() && (gCore.read(kDsts) & (1u << 22)) &&
                       !(gCore.read(kDctl) & (1u << 31));
            };
            if (!deviceRole) {
                directSpsDeadline = 0;
                directSpsTried = false;
            } else if (gDevice && gDiag.cableRc == kIOReturnSuccess && !directSpsTried &&
                       needsDevicePower()) {
                uint64_t now;
                clock_get_uptime(&now);
                if (!directSpsDeadline) {
                    clock_interval_to_deadline(5000, kMillisecondScale, &directSpsDeadline);
                } else if (now >= directSpsDeadline &&
                           needsDevicePower()) {
                    directSpsTried = true;
                    gDevice->powerStateWillChangeTo(kIOPMPowerOn, 4, gDevice);
                    const IOReturn spsRc = gDevice->setPowerState(4, gDevice);
                    if (spsRc == kIOReturnSuccess) {
                        gDevice->powerStateDidChangeTo(kIOPMPowerOn, 4, gDevice);
                    }
                    gDiag.directSpsRc = spsRc;
                    gDirectPowerActive = (spsRc == kIOReturnSuccess);
                    logDiagnostics("DIRECT_SPS", true);
                }
            }
            if (!evCaptured && gCore.va) {
                const unsigned irqs = __atomic_load_n(&gDiag.irqs, __ATOMIC_RELAXED);
                if (irqs) {
                    const uint64_t firstIrqAt = __atomic_load_n(&gDiag.irqFirstAt, __ATOMIC_ACQUIRE);
                    const uint64_t now = mach_absolute_time();
                    if (irqs != lastIrqs) {
                        lastIrqs = irqs;
                        irqChangedAt = now;
                    }
                    const bool quiet = now - irqChangedAt >= irqQuietInterval &&
                        irqs == __atomic_load_n(&gDiag.irqs, __ATOMIC_RELAXED);
                    if (quiet || (firstIrqAt && now - firstIrqAt >= irqCaptureLimit)) {
                        evCaptured = true;
                        captureEventBuffer();
                    }
                }
            }
            // A failed initial HS handshake can leave EP0 in FS suspend with
            // no setup packets. Never cycle an addressed or configured session.
            if (!fsRetryClosed && deviceRole && gDevice && !gSuperSpeed && gCore.va &&
                __atomic_load_n(&gDiag.irqs, __ATOMIC_ACQUIRE) != 0 &&
                __atomic_load_n(&gDiag.powerOn, __ATOMIC_RELAXED) != 0) {
                if (!fsExpire) clock_interval_to_deadline(45000, kMillisecondScale, &fsExpire);
                const unsigned irqs = __atomic_load_n(&gDiag.irqs, __ATOMIC_ACQUIRE);
                const uint32_t dcfg = gCore.read(kDcfg), eps = gCore.read(kDalePena);
                const uint32_t dsts = gCore.read(kDsts);
                if (mach_absolute_time() >= fsExpire || (dcfg & 0x3f8u) || (eps & ~3u) || irqs > 16 ||
                    __atomic_load_n(&gDiag.powerOff, __ATOMIC_RELAXED) != 0) {
                    gDiag.fsState = mach_absolute_time() >= fsExpire ? 5u : 1u;
                    fsRetryClosed = true;
                } else if (!evCaptured || irqs < 9 || !vbusPresent() || eps != 3 ||
                           gDiag.cableRc != kIOReturnSuccess || __atomic_load_n(&gDiag.powerOn, __ATOMIC_RELAXED) != 1 ||
                           (dsts & 0x7c0007u) != 0x0c0001u ||
                           (gCore.read(kEventCount) & 0xffffu) || !(gCore.read(kDctl) & (1u << 31))) {
                    gDiag.fsState = 2;
                    fsQuietUntil = 0;
                } else if (!fsQuietUntil || fsIrqs != irqs) {
                    gDiag.fsState = 3;
                    fsIrqs = irqs;
                    clock_interval_to_deadline(12000, kMillisecondScale, &fsQuietUntil);
                } else if (mach_absolute_time() >= fsQuietUntil) {
                    fsRetryClosed = true;
                    gDiag.fsState = 4;
                    bool failedHandshake = gDiag.evCountCaptured >= 9;
                    for (unsigned i = 0; failedHandshake && i < 9; ++i) {
                        const unsigned expected[] = {0x101u, 0x201u, 0x30601u};
                        failedHandshake = gDiag.evWords[i] == expected[i % 3];
                    }
                    if (failedHandshake && !stopping() && vbusPresent() &&
                        gCore.read(kDalePena) == 3 && !(gCore.read(kDcfg) & 0x3f8u) &&
                        !(gCore.read(kEventCount) & 0xffffu) &&
                        irqs == __atomic_load_n(&gDiag.irqs, __ATOMIC_ACQUIRE)) {
                        ++gDiag.fsReenumerate;
                        setRole(Detached);
                        gDiag.fsState = 6;
                        if (!gDeviceHalted) { ready = false; stage(-32); }
                        if (gDeviceHalted && !stopping() && vbusPresent() && gGcc.va &&
                            __atomic_load_n(&gDiag.powerOff, __ATOMIC_RELAXED) != 0 &&
                            !(gCore.read(kDctl) & (1u << 31))) {
                            gDiag.fsState = 8;
                            if (initRepeater()) {
                                pulseReset(kQusb2PhyBcr, 150);
                                if (initM31Phy()) {
                                    selectUtmiClock();
                                    gDiag.fsState = 7;
                                }
                            }
                        }
                        if (gDiag.fsState == 8) { ready = false; stage(-33); }
                        directSpsDeadline = 0;
                        directSpsTried = false;
                        nextCableRetry = 0;
                        // Existing 250 ms poll checks VBUS and stop state before reattachment.
                    }
                }
            }
            if (snapshots < 4) {
                uint64_t now;
                clock_get_uptime(&now);
                if (now >= nextSnapshot) {
                    logDiagnostics("POLL", true);
                    ++snapshots;
                    clock_interval_to_deadline(kSnapshotIntervalMs, kMillisecondScale, &nextSnapshot);
                }
            }
        }
        IOLockUnlock(lock);
        IOSleep(250);
    }
    thread_terminate(current_thread());
}
} // namespace

extern "C" void xuanyuan_usb_dwc3_start()
{
    if (__atomic_exchange_n(&gStartedWorker, true, __ATOMIC_ACQ_REL) || stopping()) return;
    auto *lock = IOLockAlloc();
    gIrqLock = IOSimpleLockAlloc();
    gSetPropsKeysLock = IOLockAlloc();
    sysctl_register_oid(&sysctl__kern_xuanyuan_usb_dwc3);
    sysctl_register_oid(&sysctl__kern_xuanyuan_usb_trace);
    sysctl_register_oid(&sysctl__kern_xuanyuan_usb_xdci_log);
    if (!lock || !gIrqLock) { stage(-22); return; }
    __atomic_store_n(&gLifecycle, lock, __ATOMIC_RELEASE);
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else stage(-23);
}

extern "C" void xuanyuan_usb_quiesce()
{
    __atomic_add_fetch(&gDiag.quiesceCalls, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&gStopping, true, __ATOMIC_RELEASE);
    auto *lock = __atomic_load_n(&gLifecycle, __ATOMIC_ACQUIRE);
    if (!lock) {
        logDiagnostics("QUIESCE", false);
        return;
    }
    IOLockLock(lock);
    const auto role = Role(__atomic_load_n(&gRole, __ATOMIC_ACQUIRE));
    if (gDevice && role != Host) leaveDevice();
    const bool hostStopped = leaveHost();
    QcomDwc3Nub::route(nullptr);
    vbusOverride(false);
    const bool deviceStopped = !gDeviceNub || gDeviceNub->terminate(kIOServiceSynchronous);
    if (deviceStopped) {
        OSSafeReleaseNULL(gDevice);
        OSSafeReleaseNULL(gDeviceNub);
    }
    if (hostStopped && deviceStopped && gDeviceHalted && !gDmaUncertain) {
        if (!releaseHardware()) stage(-24);
        else __atomic_store_n(&gRole, unsigned(Detached), __ATOMIC_RELEASE);
    } else stage(-25);
    logDiagnostics("QUIESCE", true);
    IOLockUnlock(lock);
}
