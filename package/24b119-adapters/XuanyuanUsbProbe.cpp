// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <sys/errno.h>
#include <sys/systm.h>

extern "C" IOLock *xuanyuan_spmi_lock(void);
extern "C" int xuanyuan_ucsi_get_state(uint32_t out[6]) __attribute__((weak));

namespace {
constexpr uint32_t kUnavailable = 0xffffffffu;
constexpr uint32_t kUsbPowerOn = 0x80000000u;

class ReadWindow {
    IOMemoryMap *map;

public:
    ReadWindow(uint64_t address, uint64_t size)
    {
        auto *memory = IODeviceMemory::withRange(address, size);
        map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
        if (memory) memory->release();
    }

    ~ReadWindow() { if (map) map->release(); }
    bool mapped() const { return map != nullptr; }

    uint32_t read32(uint32_t offset) const
    {
        if (!map) return kUnavailable;
        const auto *base = reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress());
        return base[offset / 4];
    }
};

struct UsbStage1 {
    uint32_t gdsc, bcr, pwrOn;
    uint32_t gsnpsid, gctl, dsts, ghwparams0, ghwparams3, qscratchHs, qmpTypec;
    uint32_t eusb2Mapped, repObserverStatus;
    int repApid, repOwner;
};

UsbStage1 probeHardware()
{
    const ReadWindow gcc(0x00100000, 0x40000);
    UsbStage1 s{};
    s.gdsc = gcc.read32(0x39004);
    s.bcr = gcc.read32(0x39000);
    s.pwrOn = s.gdsc != kUnavailable && (s.gdsc & kUsbPowerOn) != 0;
    s.gsnpsid = s.gctl = s.dsts = s.ghwparams0 = s.ghwparams3 = kUnavailable;
    s.qscratchHs = s.qmpTypec = s.repObserverStatus = kUnavailable;
    s.repApid = s.repOwner = -1;

    if (s.pwrOn) {
        const ReadWindow dwc3(0x0a600000, 0x10000), qscratch(0x0a6f8800, 0x1000);
        const ReadWindow eusb2(0x088e3000, 0x1000), qmp(0x088e8000, 0x3000);
        s.gsnpsid = dwc3.read32(0xc120);
        s.gctl = dwc3.read32(0xc110);
        s.dsts = dwc3.read32(0xc70c);
        s.ghwparams0 = dwc3.read32(0xc140);
        s.ghwparams3 = dwc3.read32(0xc14c);
        s.qscratchHs = qscratch.read32(0x10);
        s.eusb2Mapped = eusb2.mapped();
        s.qmpTypec = qmp.read32(0x10);
    }

    const ReadWindow core(0x0c400000, 0x3000), config(0x0c42d000, 0x4000);
    auto *lock = xuanyuan_spmi_lock();
    if (!lock) return s;
    IOLockLock(lock);
    if (core.read32(0) == 0x70020000u && config.mapped()) {
        const uint32_t count = core.read32(4) & 0x7ffu;
        for (uint32_t apid = 0; count <= 1024 && apid < count; ++apid) {
            if (((core.read32(0x2000 + 4 * apid) >> 8) & 0xfffu) != 0x7fdu) continue;
            s.repApid = int(apid);
            s.repOwner = int(config.read32(4 * apid) & 7u);
            const ReadWindow observer(0x0c440000, 0x8000);
            // The observer status is passive. PMIC payload reads require writing a
            // command to OBS_CMD, even for a read of repeater registers 08/46/e8.
            s.repObserverStatus = observer.read32(0x20 * apid + 0x08);
            break;
        }
    }
    IOLockUnlock(lock);
    return s;
}
}

int xuanyuan_usb_stage1_summary(char *summary, size_t size)
{
    static IOLock *probeLock;
    static bool probed;
    static UsbStage1 snapshot;
    auto *lock = __atomic_load_n(&probeLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        auto *candidate = IOLockAlloc();
        if (!candidate) return -ENOMEM;
        if (__atomic_compare_exchange_n(&probeLock, &lock, candidate, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            lock = candidate;
        else
            IOLockFree(candidate);
    }

    uint32_t ucsi[6] = {};
    if (xuanyuan_ucsi_get_state) xuanyuan_ucsi_get_state(ucsi);
    IOLockLock(lock);
    if (!probed) {
        snapshot = probeHardware();
        probed = true;
        kprintf("XGPU XUSB STAGE1 gdsc=0x%08x id=0x%08x gctl=0x%08x dsts=0x%08x "
                "rep_apid=%d rep_own=%d rep_st=0x%02x ucsi_st=%u ucsi_ver=0x%x\n",
                snapshot.gdsc, snapshot.gsnpsid, snapshot.gctl, snapshot.dsts,
                snapshot.repApid, snapshot.repOwner, 0xffu, ucsi[0], ucsi[1]);
    }
    const UsbStage1 s = snapshot;
    IOLockUnlock(lock);

    return snprintf(summary, size,
        "gdsc=0x%08x bcr=0x%08x pwr_on=%u gsnpsid=0x%08x gctl=0x%08x dsts=0x%08x "
        "ghwparams0=0x%08x ghwparams3=0x%08x qscratch_hs=0x%08x qmp_typec=0x%08x eusb2_mapped=%u "
        "rep_apid=%d rep_owner=%d rep_st=0x%02x rep_en=0x%02x rep_force_en5=0x%02x rep_regs_valid=0 "
        "rep_obs_status=0x%08x ucsi_st=%u ucsi_ver=0x%x ucsi_cci=0x%08x ucsi_status=0x%x "
        "ucsi_reads=%u ucsi_errors=%u writes=0",
        s.gdsc, s.bcr, s.pwrOn, s.gsnpsid, s.gctl, s.dsts, s.ghwparams0, s.ghwparams3,
        s.qscratchHs, s.qmpTypec, s.eusb2Mapped, s.repApid, s.repOwner, 0xffu, 0xffu, 0xffu,
        s.repObserverStatus, ucsi[0], ucsi[1], ucsi[2], ucsi[3], ucsi[4], ucsi[5]);
}
#ifndef XY_USB_DEVICE_ENABLED
#define XY_USB_DEVICE_ENABLED 1
#endif
#if !XY_USB_DEVICE_ENABLED
extern "C" void qcom_dwc3_vbus(int) {}
extern "C" void xuanyuan_usb_dwc3_start(void) {}
extern "C" void xuanyuan_usb_quiesce(void) {}
#endif
