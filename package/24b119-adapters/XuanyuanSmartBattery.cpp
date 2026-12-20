// SPDX-License-Identifier: BSD-2-Clause-Patent
// AppleSmartBattery IOService backed by the bq27z561 fuel gauge over QUP1 SE5 I2C (boot arg xpw=1).
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

#include "GeniI2c.h"
#include "PianoMca.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread);
void xuanyuan_battery_static_init(void) __asm__("__GLOBAL__sub_I_XuanyuanSmartBattery.cpp");
volatile uint32_t xuanyuan_batt_diag[8] = {};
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
extern int xuanyuan_charger_get_state(struct XuanyuanChargerState *out);
extern void xuanyuan_charger_note_batt_temp(int valid, int32_t celsius);
#include "GeniI2c.c"
}

namespace {

constexpr uint64_t wrapperBase = 0x00ac0000;
constexpr uint64_t se5Base = 0x00a94000;
constexpr uint8_t gaugeAddress = 0x55;
constexpr uint32_t pollPeriodMs = 5000;

class Region {
    IOMemoryDescriptor *descriptor = nullptr;
    IOMemoryMap *mapping = nullptr;
    uint32_t length = 0;

public:
    Region(uint64_t physical, uint32_t size) : length(size) {
        descriptor = IOMemoryDescriptor::withPhysicalAddress(physical, size, kIODirectionInOut);
        if (descriptor)
            mapping = descriptor->map(kIOMapInhibitCache);
    }
    ~Region() {
        if (mapping)
            mapping->release();
        if (descriptor)
            descriptor->release();
    }
    Region(const Region &) = delete;
    Region &operator=(const Region &) = delete;
    bool ok() const { return mapping != nullptr; }
    uint32_t read(uint32_t offset) const {
        if (!mapping || (offset & 3u) || offset > length - sizeof(uint32_t))
            return 0;
        const auto *pointer = reinterpret_cast<const volatile uint32_t *>(mapping->getVirtualAddress() + offset);
        __asm__ volatile("dsb sy" ::: "memory");
        const uint32_t value = *pointer;
        __asm__ volatile("dsb sy" ::: "memory");
        return value;
    }
    void write(uint32_t offset, uint32_t value) const {
        if (!mapping || (offset & 3u) || offset > length - sizeof(uint32_t))
            return;
        auto *pointer = reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress() + offset);
        __asm__ volatile("dsb sy" ::: "memory");
        *pointer = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

uint32_t seRead(void *cookie, uint32_t reg) { return static_cast<const Region *>(cookie)->read(reg); }
void seWrite(void *cookie, uint32_t reg, uint32_t value) { static_cast<const Region *>(cookie)->write(reg, value); }
uint32_t wrapperRead(void *cookie, uint32_t reg) { return static_cast<const Region *>(cookie)->read(reg); }
void busDelay(void *, unsigned microseconds) { IODelay(microseconds); }

struct GaugeSample {
    unsigned voltage_mv = 0;
    unsigned current_ma = 0;
    unsigned remaining_mah = 0;
    unsigned full_mah = 0;
    unsigned soc = 0;
    unsigned soh = 0;
    unsigned cycles = 0;
    unsigned temperature_dk = 0;
};

} // namespace

class AppleSmartBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(AppleSmartBattery)
    Region *wrapper = nullptr;
    Region *se = nullptr;
    struct geni_i2c bus = {};
    bool busReady = false;
    bool errorLogged = false;
    bool chgLogged = false;
    bool lastChgExt = false;
    bool lastChgActive = false;
    XuanyuanChargerState lastChg = {};

    bool ensureBus() {
        if (!wrapper)
            wrapper = new Region(wrapperBase, 0x1000);
        if (!se)
            se = new Region(se5Base, 0x4000);
        if (!wrapper || !se || !wrapper->ok() || !se->ok())
            return false;
        if (busReady)
            return true;
        bus = {};
        bus.se.ctx = se;
        bus.se.rd = seRead;
        bus.se.wr = seWrite;
        bus.se.delay_us = busDelay;
        bus.wrapper.ctx = wrapper;
        bus.wrapper.rd = wrapperRead;
        if (geni_i2c_read_info(&bus) || bus.info.protocol != GENI_PROTO_I2C)
            return false;
        if (geni_i2c_init(&bus) || geni_i2c_set_clock(&bus, 400000, 19200000, 7))
            return false;
        busReady = true;
        return true;
    }

    bool readGauge(GaugeSample *sample) {
        if (!ensureBus()) {
            busReady = false;
            return false;
        }
        const struct {
            uint8_t reg;
            unsigned *out;
        } map[] = {
            {0x08, &sample->voltage_mv},
            {0x0C, &sample->current_ma},
            {0x10, &sample->remaining_mah},
            {0x12, &sample->full_mah},
            {0x2C, &sample->soc},
            {0x2E, &sample->soh},
            {0x2A, &sample->cycles},
            {0x06, &sample->temperature_dk},
        };
        for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); ++i) {
            uint8_t pair[2] = {0, 0};
            if (geni_i2c_read_regs(&bus, gaugeAddress, map[i].reg, pair, 2)) {
                busReady = false;
                return false;
            }
            *map[i].out = unsigned(pair[1] << 8 | pair[0]);
        }
        return true;
    }

    void setNumProp(const char *key, int64_t value) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSNumber *num = OSNumber::withNumber(uint64_t(value), 32);
        if (sym && num)
            setPSProperty(sym, num);
        OSSafeReleaseNULL(num);
        OSSafeReleaseNULL(sym);
    }

    void setFlagProp(const char *key, bool value) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        if (sym)
            setPSProperty(sym, value ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(sym);
    }

    void publishChargerTelemetry(const XuanyuanChargerState &chg) {
        setProperty("XuanyuanChargerType", chg.charger_type, 32);
        setProperty("XuanyuanBusVoltageMv", chg.vbus_mv, 32);
        setProperty("XuanyuanBusCurrentMa", chg.ibus_ma, 32);
        setProperty("XuanyuanInputCurrentLimitMa", chg.icl_ma, 32);
        setProperty("XuanyuanChargeCurrentLimitMa", chg.fcc_ma, 32);
        setProperty("XuanyuanAiclEnabled", chg.aicl_enable, 32);
        setProperty("XuanyuanAiclStatus", chg.aicl_status, 32);
        setProperty("XuanyuanMcaWritesOk", chg.writes_ok, 32);
        setProperty("XuanyuanMcaWritesFailed", chg.writes_failed, 32);
        setProperty("XuanyuanSdpBackoff", chg.sdp_backoff, 32);
        setProperty("XuanyuanTerminationVoltageMv", chg.term_volt_mv, 32);
    }

    void publishAdapterDetails(const XuanyuanChargerState &chg, bool attached, const char *typeName) {
        if (!attached) {
            removeProperty("AdapterDetails");
            return;
        }
        OSDictionary *dict = OSDictionary::withCapacity(6);
        if (!dict)
            return;
        const uint32_t currMa = chg.icl_ma ? chg.icl_ma : chg.ibus_ma;
        const uint32_t watts = (chg.vbus_mv && currMa) ? ((chg.vbus_mv * currMa) + 500000u) / 1000000u : 0u;
        auto addNum = [&](const char *k, uint32_t v) {
            OSNumber *n = OSNumber::withNumber(uint64_t(v), 32);
            if (n) {
                dict->setObject(k, n);
                n->release();
            }
        };
        addNum("AdapterID", 0u);
        addNum("Current", currMa);
        addNum("Voltage", chg.vbus_mv);
        addNum("Watts", watts ? watts : (chg.vbus_mv >= 8000u ? 18u : 5u));
        if (OSString *description = OSString::withCString(typeName)) {
            dict->setObject("Description", description);
            description->release();
        }
        dict->setObject("IsWireless", kOSBooleanFalse);
        setProperty("AdapterDetails", dict);
        dict->release();
    }

    void publishSample(const GaugeSample &sample, bool valid, bool initial) {
        const int32_t current = int32_t(int16_t(sample.current_ma));
        const unsigned percent = sample.soc > 100u ? 100u : sample.soc;
        const bool tempValid = valid && sample.temperature_dk >= 2331u && sample.temperature_dk <= 3631u;
        const int32_t tempCentiC = tempValid ? (int32_t(sample.temperature_dk) - 2731) * 10 : 2500;
        if (xuanyuan_charger_note_batt_temp) {
            if (tempValid)
                xuanyuan_charger_note_batt_temp(1, (int32_t(sample.temperature_dk) - 2731) / 10);
            else if (!valid)
                xuanyuan_charger_note_batt_temp(0, 25);
        }
        XuanyuanChargerState chg = {};
        const bool hasChg = xuanyuan_charger_get_state && xuanyuan_charger_get_state(&chg) != 0;
        const bool chgAttached = hasChg && chg.attached != 0 && chg.vbus_mv >= 4000u;
        const bool external = chgAttached || (valid && current > 0);
        const bool firmwareFull = hasChg && (chg.charge_status == 4u || chg.charge_status == 5u);
        const bool fullyCharged = external && (firmwareFull || (valid && current >= 0 && percent >= 100u));
        const bool charging = external && !fullyCharged &&
            ((hasChg && chg.charge_status == 1u) || (valid && current > 0) ||
             (hasChg && chg.charge_enable != 0 && chg.input_suspend == 0 && chg.charge_status != 2u));
        const char *typeName = piano_mca_type_name(static_cast<int>(chg.charger_type));
        if (hasChg && (!chgLogged || lastChgExt != external || lastChgActive != charging ||
                       lastChg.icl_ma != chg.icl_ma || lastChg.charge_status != chg.charge_status ||
                       lastChg.charger_type != chg.charger_type || lastChg.fcc_ma != chg.fcc_ma ||
                       lastChg.aicl_enable != chg.aicl_enable || lastChg.sdp_backoff != chg.sdp_backoff ||
                       lastChg.writes_ok != chg.writes_ok || lastChg.writes_failed != chg.writes_failed)) {
            chgLogged = true;
            lastChgExt = external;
            lastChgActive = charging;
            lastChg = chg;
            kprintf("XGPU XBATT CHG ext=%u chg=%u full=%u soc=%u ibatt=%d vbus=%u ibus=%u icl=%u st=%u en=%u susp=%u type=%s fcc=%u aicl=%u backoff=%u wok=%u wfail=%u\n",
                external ? 1u : 0u, charging ? 1u : 0u, fullyCharged ? 1u : 0u, valid ? percent : 0u,
                valid ? current : 0, chg.vbus_mv, chg.ibus_ma, chg.icl_ma,
                chg.charge_status, chg.charge_enable, chg.input_suspend, typeName, chg.fcc_ma,
                chg.aicl_enable, chg.sdp_backoff, chg.writes_ok, chg.writes_failed);
        }
        setBatteryInstalled(valid);
        publishChargerTelemetry(hasChg ? chg : XuanyuanChargerState{});
        publishAdapterDetails(chg, chgAttached, typeName);
        if (valid) {
            setCurrentCapacity(percent);
            setMaxCapacity(100);
            setVoltage(sample.voltage_mv);
            setAmperage(current);
            setCycleCount(sample.cycles);
            setIsCharging(charging);
            setExternalConnected(external);
            setExternalChargeCapable(external);
            setAtCriticalLevel(percent != 0 && percent <= 2);
            setAtWarnLevel(percent != 0 && percent <= 10);
            // 0 means "0 minutes left" to powerd and triggers immediate shutdown.
            setTimeRemaining(0xffff);
            setFlagProp("FullyCharged", fullyCharged);
            setNumProp("InstantAmperage", current);
            setNumProp("NominalChargeCapacity", sample.full_mah);
            setNumProp("DesignCapacity", sample.full_mah);
            setNumProp("AppleRawCurrentCapacity", sample.remaining_mah);
            setNumProp("AppleRawMaxCapacity", sample.full_mah);
            setNumProp("Temperature", tempCentiC);
            setNumProp("StateOfCharge", percent);
            setNumProp("StateOfHealth", sample.soh);
        }
        if (initial)
            setProperty("DeviceName", "bq27z561");
        updateStatus();
        xuanyuan_batt_diag[1] = xuanyuan_batt_diag[1] + 1u;
        if (!valid) {
            xuanyuan_batt_diag[2] = xuanyuan_batt_diag[2] + 1u;
            if (!errorLogged) {
                errorLogged = true;
                kprintf("XGPU XBATT read-error polls=%u\n", xuanyuan_batt_diag[1]);
            }
            return;
        }
        xuanyuan_batt_diag[3] = percent;
        xuanyuan_batt_diag[4] = sample.voltage_mv;
        xuanyuan_batt_diag[5] = uint32_t(current);
        xuanyuan_batt_diag[6] = charging ? 1u : 0u;
        xuanyuan_batt_diag[7] = uint32_t(tempCentiC);
        if (initial) {
            kprintf("XGPU XBATT PUBLISH read=%u current=%u max=%u mv=%u ma=%d soc=%u soh=%u charging=%u temp_cc=%d\n",
                valid ? 1u : 0u, sample.remaining_mah, sample.full_mah, sample.voltage_mv,
                int(current), percent, sample.soh, charging ? 1u : 0u, int(tempCentiC));
        }
    }

public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider))
            return false;
        GaugeSample sample = {};
        const bool ok = readGauge(&sample);
        publishSample(sample, ok, true);
        registerService();
        return true;
    }

    void refresh() {
        GaugeSample sample = {};
        const bool ok = readGauge(&sample);
        publishSample(sample, ok, false);
    }

    void free() override {
        delete wrapper;
        wrapper = nullptr;
        delete se;
        se = nullptr;
        IOService::free();
    }
};

OSDefineMetaClassAndStructors(AppleSmartBattery, IOPMPowerSource)

namespace {

AppleSmartBattery *g_battery = nullptr;

void xuanyuan_battery_poll_worker(void *argument __unused, wait_result_t result __unused)
{
    thread_set_thread_name(current_thread(), "xuanyuan-battery");
    for (;;) {
        IOSleep(pollPeriodMs);
        if (g_battery)
            g_battery->refresh();
    }
}

} // namespace

extern "C" void xuanyuan_battery_start(void)
{
    static bool started = false;
    unsigned enabled = 0;
    if (started)
        return;
    if (!PE_parse_boot_argn("xpw", &enabled, sizeof(enabled)) || enabled != 1u)
        return;
    started = true;

    const OSSymbol *sym = OSSymbol::withCString("AppleSmartBattery");
    const OSMetaClass *existing = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
    OSSafeReleaseNULL(sym);
    if (!existing) {
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) {
            kprintf("XGPU XBATT preModLoad-failed\n");
            return;
        }
        xuanyuan_battery_static_init();
        if (OSMetaClass::postModLoad(handle)) {
            kprintf("XGPU XBATT postModLoad-failed\n");
            return;
        }
    }

    auto *battery = new AppleSmartBattery;
    if (!battery || !battery->init()) {
        kprintf("XGPU XBATT init-failed\n");
        if (battery)
            battery->release();
        return;
    }
    battery->attach(IOService::getServiceRoot());
    if (!battery->start(nullptr)) {
        kprintf("XGPU XBATT start-failed\n");
        battery->detachAll(nullptr);
        battery->release();
        return;
    }
    g_battery = battery;
    xuanyuan_batt_diag[0] = 1u;
    kprintf("XGPU XBATT REGISTERED class=AppleSmartBattery\n");

    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(xuanyuan_battery_poll_worker, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
}
