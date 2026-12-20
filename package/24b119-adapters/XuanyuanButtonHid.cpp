// SPDX-License-Identifier: BSD-2-Clause-Patent
// Physical power and volume keys for iPadOS (boot arg xpk=1).
//
// The board reaches the PON key only through SPMI, and nothing in this kernel turns that into an IOHID event, so a
// short press needs a HID event to wake the display. This file publishes one Consumer Control device and
// reports debounced power and volume states from the PON and PM8550 GPIO.
//
// Registration mirrors XuanyuanTouchHid.cpp, because IOHIDDevice lives in the prelinked IOHIDFamily kext and is not
// linkable from this kernel:
//   * the subclass is compiled against the audited 21H461 ABI in OriginalHidDeviceABI.h
//     (scripts/xuanyuan_hid_abi.py), and scripts/build-native-legacy-display.py checks the compiled vtable slot by
//     slot before binding the original IOHIDDevice/IOHIDEventDriver targets;
//   * this file's static initializer is kept out of the boot path (make_late) and invoked explicitly, inside a
//     preModLoad/postModLoad window, the first time the device is wanted;
//   * the IOHIDInterface -> IOHIDEventDriver binding is waited for before the first report is sent.
//
// Boot args:
//   xpk=1                 poll PON, log every raw change, publish the HID device and report presses
//   xvup=0                disable the PM8550 GPIO6 reader
//   xpk-poll-ms=N         poll period (default 20, clamped to 5..1000)
//   xtl=N emit one synthetic press N seconds after the lock screen is confirmed, so the wake path
//                         can be exercised without a human at the device; it prints what it did and how far the
//                         swap counter moved. Real PON presses keep working in the same boot.
#include "OriginalHidDeviceABI.h"
#include "DesktopSwipeReport.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>

// bh-481: quarter-resolution screenshot taken while the volume HUD should be on screen.
extern "C" __attribute__((weak)) int xuanyuan_shot_quarter(void) { return -1; }
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSUnserialize.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern "C" kmod_info_t g_kernel_kmod_info;

extern "C" void xuanyuanButtonHidStaticInit() __asm__("__GLOBAL__sub_I_XuanyuanButtonHid.cpp");

extern "C" int xuanyuan_pmic_pon_read(unsigned *status);
extern "C" int xuanyuan_pmic_volume_up_read(unsigned *raw);
extern "C" void xuanyuan_powerkey_lock_seen(void);
extern "C" volatile uint32_t pagani_input_touch_events;

extern volatile uint32_t native_legacy_swap_accepted_count;

namespace {

constexpr char product[] = "Xuanyuan Power Button";
constexpr char transport[] = "PMIC";

// Consumer Control with three one-bit usages: Power, Volume Increment, Volume Decrement. One byte per report, no
// report ID: bit 0 = Power, bit 1 = Volume Increment, bit 2 = Volume Decrement, five constant pad bits.
const uint8_t powerDescriptor[] = {
    0x05, 0x0C,        // Usage Page (Consumer)
    0x09, 0x01,        // Usage (Consumer Control)
    0xA1, 0x01,        // Collection (Application)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x01,        //   Logical Maximum (1)
    0x75, 0x01,        //   Report Size (1)
    0x95, 0x03,        //   Report Count (3)
    0x09, 0x30,        //   Usage (Power)
    0x09, 0xE9,        //   Usage (Volume Increment)
    0x09, 0xEA,        //   Usage (Volume Decrement)
    0x81, 0x02,        //   Input (Data, Variable, Absolute)
    0x95, 0x05,        //   Report Count (5)
    0x81, 0x03,        //   Input (Constant, Variable, Absolute)
    0xC0,              // End Collection
};
constexpr uint8_t keyPower = 0x01, keyVolumeUp = 0x02, keyVolumeDown = 0x04;

// Same shape as the digitizer personality: a scoped IOHIDEventDriver binding for this product only.
constexpr char personalityXml[] =
    "<array><dict>"
    "<key>IOClass</key><string>IOHIDEventDriver</string>"
    "<key>IOProviderClass</key><string>IOHIDInterface</string>"
    "<key>CFBundleIdentifier</key><string>com.apple.iokit.IOHIDFamily</string>"
    "<key>HIDDefaultBehavior</key><string></string>"
    "<key>Transport</key><string>PMIC</string>"
    "<key>IOPropertyMatch</key><dict>"
    "<key>Product</key><string>Xuanyuan Power Button</string></dict>"
    "<key>DeviceUsagePairs</key><array><dict>"
    "<key>DeviceUsagePage</key><integer>12</integer>"
    "<key>DeviceUsage</key><integer>1</integer></dict></array>"
    "<key>PrimaryUsagePage</key><integer>12</integer>"
    "<key>PrimaryUsage</key><integer>1</integer>"
    "<key>Built-In</key><true/>"
    "</dict></array>";

constexpr char swipeProduct[] = "Xuanyuan Startup Touchscreen";
constexpr char swipeTransport[] = "SPI";
constexpr char swipePersonalityXml[] =
    "<array><dict>"
    "<key>IOClass</key><string>IOHIDEventDriver</string>"
    "<key>IOProviderClass</key><string>IOHIDInterface</string>"
    "<key>CFBundleIdentifier</key><string>com.apple.iokit.IOHIDFamily</string>"
    "<key>HIDDefaultBehavior</key><string></string>"
    "<key>Transport</key><string>SPI</string>"
    "<key>IOPropertyMatch</key><dict>"
    "<key>Product</key><string>Xuanyuan Startup Touchscreen</string></dict>"
    "<key>DeviceUsagePairs</key><array><dict>"
    "<key>DeviceUsagePage</key><integer>13</integer>"
    "<key>DeviceUsage</key><integer>4</integer></dict></array>"
    "<key>PrimaryUsagePage</key><integer>13</integer>"
    "<key>PrimaryUsage</key><integer>4</integer>"
    "<key>Built-In</key><true/>"
    "<key>DisplayIntegrated</key><true/>"
    "<key>DigitizerCollectionDispatch</key><true/>"
    "</dict></array>";

const OSMetaClass *lookupClass(const char *name)
{
    const OSSymbol *symbol = OSSymbol::withCString(name);
    if (!symbol)
        return nullptr;
    const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(symbol);
    symbol->release();
    return meta;
}

IOService *copyChildService(IORegistryEntry *parent, const char *className)
{
    auto *children = parent->getChildIterator(gIOServicePlane);
    if (!children)
        return nullptr;
    IOService *found = nullptr;
    while (auto *object = children->getNextObject()) {
        auto *child = OSDynamicCast(IOService, object);
        if (child && child->metaCast(className) && !child->isInactive()) {
            child->retain();
            found = child;
            break;
        }
    }
    children->release();
    return found;
}

unsigned bootArg(const char *name)
{
    unsigned value = 0;
    return PE_parse_boot_argn(name, &value, sizeof(value)) ? value : 0;
}

bool volumeUpEnabled()
{
    unsigned requested = 0;
    return !PE_parse_boot_argn("xvup", &requested, sizeof(requested)) || requested != 0;
}

unsigned pollPeriodMs()
{
    unsigned period = bootArg("xpk-poll-ms");
    if (!period)
        return 20;
    if (period < 5)
        return 5;
    if (period > 1000)
        return 1000;
    return period;
}

} // namespace

/* bh-459: the button's own view, printed by the adapter every 8 ticks. */
extern "C" volatile uint64_t xuanyuan_button_probe[8];
volatile uint64_t xuanyuan_button_probe[8];

class XuanyuanButtonHid : public IOHIDDevice {
    OSDeclareDefaultStructors(XuanyuanButtonHid)

    IOWorkLoop *workLoop = nullptr;
    OSDictionary *matching = nullptr;
    IOService *eventDriver = nullptr;
    bool swipeFixture = false;
    bool touchPrimed = false;
    unsigned reports = 0;
    unsigned rejected = 0;
    touch_v1_frame lastTouch = {};

public:
    void useSwipeDescriptor() { swipeFixture = true; }

    bool isTouchOpen()
    {
        if (!swipeFixture || !bound() || !eventDriver || !eventDriver->isOpen())
            return false;
        auto *interface = copyChildService(this, "IOHIDInterface");
        const bool opened = interface && interface->isOpen(eventDriver);
        OSSafeReleaseNULL(interface);
        return opened;
    }

    bool submitTouchFrame(const touch_v1_frame &current)
    {
        if (!isTouchOpen())
            return false;
        uint8_t report[TOUCH_HID_REPORT_BYTES] = {};
        if (touch_hid_encode(&current, &lastTouch, report, sizeof(report)) != 0) {
            ++rejected;
            return false;
        }
        auto *memory = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
        if (!memory) {
            ++rejected;
            return false;
        }
        const IOReturn status = handleReport(memory, kIOHIDReportTypeInput, 0);
        memory->release();
        if (status != kIOReturnSuccess) {
            ++rejected;
            return false;
        }
        lastTouch = current;
        ++reports;
        return true;
    }

    bool primeTouch()
    {
        if (touchPrimed)
            return isTouchOpen();
        if (!submitTouchFrame(touch_v1_frame{}))
            return false;
        touchPrimed = true;
        return true;
    }

    bool sendSwipe()
    {
        if (!submitTouchFrame(touch_v1_frame{}))
            return false;
        touch_v1_frame active = {};
        constexpr unsigned finger = 7;
        constexpr unsigned moves = 16;
        active.objects = active.contacts = 1;
        active.active_mask = 1u << finger;
        auto &contact = active.contact[finger];
        contact.active = contact.classification = 1;
        contact.x = 719;
        unsigned sent = 0;
        for (unsigned step = 0; step <= moves; ++step) {
            contact.y = 3182u - (3182u - 2080u) * step / moves;
            if (!submitTouchFrame(active))
                break;
            ++sent;
            IOSleep(24);
        }
        const bool released = sent && submitTouchFrame(touch_v1_frame{});
        kprintf("XDESK SWIPE active=%u released=%u\n", sent, released);
        return sent == moves + 1 && released;
    }

    IOReturn emit(uint8_t mask)
    {
        if (!bound() && !ensureBound())
            return kIOReturnNotReady;
        if (!eventDriver || eventDriver->isInactive() || isInactive())
            return kIOReturnNotReady;
        uint8_t report[1] = {mask};
        auto *buffer = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
        if (!buffer)
            return kIOReturnNoMemory;
        const IOReturn status = handleReport(buffer, kIOHIDReportTypeInput, 0);
        buffer->release();
        if (status == kIOReturnSuccess)
            ++reports;
        else
            ++rejected;
        xuanyuan_button_probe[1] = reports;
        xuanyuan_button_probe[2] = rejected;
        return status;
    }

    unsigned reportCount() const { return reports; }
    unsigned rejectedCount() const { return rejected; }
    bool bound() const { return eventDriver && !eventDriver->isInactive(); }

    // bh-459: the event driver is matched asynchronously; re-scan the child services on demand instead of
    // relying on the single 3 s waitForBinding() window right after publish.
    bool ensureBound()
    {
        if (bound()) {
            xuanyuan_button_probe[0] = 1u;
            xuanyuan_button_probe[3] = (unsigned long long)eventDriver->getRegistryEntryID();
            return true;
        }
        OSSafeReleaseNULL(eventDriver);
        xuanyuan_button_probe[4] = lookupClass("IOHIDEventDriver") ? 1u : 0u;
        xuanyuan_button_probe[6] = gIOCatalogue ? 1u : 0u;
        OSObject *interfaceObject = copyChildService(this, "IOHIDInterface");
        IOService *interface = OSDynamicCast(IOService, interfaceObject);
        xuanyuan_button_probe[5] = interface ? 1u : 0u;
        if (!interface) {
            OSSafeReleaseNULL(interfaceObject);
            if (!matching)
                installMatching();
            xuanyuan_button_probe[0] = 0;
            return false;
        }
        OSObject *driverObject = copyChildService(interface, "IOHIDEventDriver");
        IOService *driver = OSDynamicCast(IOService, driverObject);
        interfaceObject->release();
        if (!driver) {
            OSSafeReleaseNULL(driverObject);
            xuanyuan_button_probe[0] = 0;
            return false;
        }
        eventDriver = driver;
        xuanyuan_button_probe[0] = bound() ? 1u : 0u;
        xuanyuan_button_probe[3] = (unsigned long long)eventDriver->getRegistryEntryID();
        return bound();
    }

    bool installMatching()
    {
        OSObject *object = OSUnserializeXML(swipeFixture ? swipePersonalityXml : personalityXml);
        auto *array = OSDynamicCast(OSArray, object);
        auto *entry = array ? OSDynamicCast(OSDictionary, array->getObject(0)) : nullptr;
        if (entry && gIOCatalogue && gIOCatalogue->addDrivers(array, false)) {
            entry->retain();
            matching = entry;
        }
        OSSafeReleaseNULL(object);
        return matching != nullptr;
    }

    bool removeMatching()
    {
        if (!matching)
            return true;
        const bool removed = gIOCatalogue && gIOCatalogue->removeDrivers(matching, false);
        OSSafeReleaseNULL(matching);
        return removed;
    }

    bool start(IOService *provider) override
    {
        workLoop = IOWorkLoop::workLoop();
        const bool displayProperties = !swipeFixture ||
            (setProperty("DisplayIntegrated", true) && setProperty("DigitizerCollectionDispatch", true));
        return workLoop && displayProperties && setProperty("HIDDefaultBehavior", true) &&
            setProperty("Built-In", true) && IOHIDDevice::start(provider);
    }

    void free() override
    {
        OSSafeReleaseNULL(eventDriver);
        OSSafeReleaseNULL(matching);
        OSSafeReleaseNULL(workLoop);
        IOHIDDevice::free();
    }

    IOWorkLoop *getWorkLoop() const override { return workLoop; }
    OSString *newTransportString() const override { return OSString::withCString(swipeFixture ? swipeTransport : transport); }
    OSString *newProductString() const override { return OSString::withCString(swipeFixture ? swipeProduct : product); }

    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override
    {
        if (!out)
            return kIOReturnBadArgument;
        *out = swipeFixture
            ? IOBufferMemoryDescriptor::withBytes(touch_hid_descriptor, sizeof(touch_hid_descriptor), kIODirectionNone)
            : IOBufferMemoryDescriptor::withBytes(powerDescriptor, sizeof(powerDescriptor), kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }

    bool waitForBinding()
    {
        bool seenInterface = false;
        for (unsigned attempt = 0; attempt < 60 && !isInactive(); ++attempt) {
            auto *interface = copyChildService(this, "IOHIDInterface");
            if (interface) {
                seenInterface = true;
                auto *driver = copyChildService(interface, "IOHIDEventDriver");
                interface->release();
                if (driver) {
                    eventDriver = driver;
                    break;
                }
            }
            IOSleep(50);
        }
        kprintf("XPOWERHID BIND interface=%u bound=%u driver-id=%llu\n", seenInterface, bound() ? 1u : 0u,
            eventDriver ? (unsigned long long)eventDriver->getRegistryEntryID() : 0ULL);
        return bound();
    }

    void close()
    {
        OSSafeReleaseNULL(eventDriver);
        const bool removed = removeMatching();
        const bool terminating = terminate(kIOServiceRequired);
        kprintf("XPOWERHID CLOSE reports=%u rejected=%u personality-removed=%u terminate=%u\n",
            reports, rejected, removed, terminating);
        release();
    }
};

OSDefineMetaClassAndStructors(XuanyuanButtonHid, IOHIDDevice)

static XuanyuanButtonHid *g_button;
static volatile unsigned g_lockSeen;

static XuanyuanButtonHid *g_touch_digitizer;

static XuanyuanButtonHid *xuanyuan_touch_digitizer_open(void)
{
    if (g_touch_digitizer)
        return g_touch_digitizer;
    const bool family = lookupClass("IOHIDDevice") == &IOHIDDevice::gMetaClass;
    const bool events = lookupClass("IOHIDEventDriver") != nullptr;
    IOService *provider = IOService::getResourceService();
    if (!family || !events || !provider || provider->isInactive())
        return nullptr;
    if (!lookupClass("XuanyuanButtonHid")) {
        void *load = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!load)
            return nullptr;
        xuanyuanButtonHidStaticInit();
        if (OSMetaClass::postModLoad(load))
            return nullptr;
    }
    if (lookupClass("XuanyuanButtonHid") != &XuanyuanButtonHid::gMetaClass)
        return nullptr;
    auto *device = new XuanyuanButtonHid;
    const bool initialized = device && device->init();
    if (initialized)
        device->useSwipeDescriptor();
    const bool attached = initialized && device->installMatching() && device->attach(provider);
    const bool started = attached && device->start(provider);
    if (!started) {
        if (attached)
            device->detach(provider);
        if (device) {
            device->removeMatching();
            device->release();
        }
        kprintf("XDESK HID start=0 init=%u attach=%u\n", initialized, attached);
        return nullptr;
    }
    device->registerService();
    g_touch_digitizer = device;
    return g_touch_digitizer;
}

extern "C" bool xuanyuan_touch_hid_ready(void)
{
    auto *fixture = xuanyuan_touch_digitizer_open();
    if (!fixture)
        return false;
    if (!fixture->bound() && !fixture->waitForBinding())
        return false;
    return fixture->primeTouch();
}

extern "C" bool xuanyuan_touch_hid_submit(const touch_v1_frame *frame)
{
    if (!frame || !g_touch_digitizer)
        return false;
    if (frame->contacts > 0)
        __atomic_fetch_add(&pagani_input_touch_events, 1u, __ATOMIC_RELAXED);
    return g_touch_digitizer->submitTouchFrame(*frame);
}


extern "C" int xuanyuan_touch_inject_single(uint32_t active, uint32_t x, uint32_t y)
{
    if (!g_touch_digitizer)
        return -1;
    touch_v1_frame frame = {};
    if (active) {
        if (x > TOUCH_HID_X_MAX) x = TOUCH_HID_X_MAX;
        if (y > TOUCH_HID_Y_MAX) y = TOUCH_HID_Y_MAX;
        frame.objects = 1;
        frame.contacts = 1;
        frame.active_mask = 1;
        frame.contact[0].active = 1;
        frame.contact[0].classification = 1;
        frame.contact[0].x = x;
        frame.contact[0].y = y;
        frame.contact[0].pressure = 128;
        frame.contact[0].width_x = 12;
        frame.contact[0].width_y = 12;
    }
    return xuanyuan_touch_hid_submit(&frame) ? 0 : -2;
}

extern "C" bool xuanyuan_desktop_fixture_swipe(void)
{
    auto *fixture = xuanyuan_touch_digitizer_open();
    if (!fixture)
        return false;
    if (!fixture->bound() && !fixture->waitForBinding()) {
        kprintf("XDESK HID bound=0\n");
        return false;
    }
    const bool delivered = fixture->sendSwipe();
    kprintf("XDESK HID delivered=%u\n", delivered);
    return delivered;
}

extern "C" bool xuanyuan_powerkey_probe_tap(void)
{
    if (!g_button || !g_button->bound())
        return false;
    const IOReturn down = g_button->emit(keyPower);
    IOSleep(85);
    const IOReturn up = g_button->emit(0);
    kprintf("XPN KEY down=%08x up=%08x\n", down, up);
    return down == kIOReturnSuccess && up == kIOReturnSuccess;
}


// The lock observer in XuanyuanGopProbe.cpp calls this once the lock screen is confirmed.
extern "C" void xuanyuan_powerkey_lock_seen(void)
{
    __atomic_store_n(&g_lockSeen, 1u, __ATOMIC_RELEASE);
}

// One poll loop owns the PON read. It logs every distinct raw status byte, debounces the pressed bit three samples
// deep, and mirrors state changes onto the HID device when it bound. A read error does not stop the loop.
static void xuanyuan_powerkey_worker(void *argument __unused, wait_result_t result __unused)
{
    thread_set_thread_name(current_thread(), "xuanyuan-powerkey");
    const unsigned period = pollPeriodMs();
    const bool readVolumeUp = volumeUpEnabled();
    uint8_t last = 0, candidate = 0;
    // A key that already reads as held before it has been seen released is not believed: the reference PMIC button
    // driver makes the same call, and it keeps a held-at-boot key from becoming a phantom press for the session.
    bool live = false;
    unsigned same = 0, reads = 0, errors = 0, changes = 0;
    int lastRaw = -1;
    for (;;) {
        IOSleep(period);
        unsigned raw = 0;
        if (xuanyuan_pmic_pon_read(&raw)) {
            if (!errors++)
                kprintf("XPOWERKEY READ-ERROR period-ms=%u\n", period);
            continue;
        }
        ++reads;
        if ((int)raw != lastRaw) {
            lastRaw = (int)raw;
            kprintf("XPOWERKEY raw=%02x pressed=%u reads=%u\n", raw, (raw & 0x80) ? 1u : 0u, reads);
        }
        // One status byte carries two keys: bit 7 KPDPWR (power) and bit 6 RESIN (volume down, the
        // qcom,pmk8350-resin node with linux,code = 0x72).  Volume up is the PM8550 pad read below.
        uint8_t mask = 0;
        if (raw & 0x80)
            mask |= keyPower;
        if (raw & 0x40)
            mask |= keyVolumeDown;
        unsigned padRaw = 1;
        int padResult = -2;
        if (readVolumeUp) {
            padResult = xuanyuan_pmic_volume_up_read(&padRaw);
            // Preserve the last reported state during a failed read.
            if (padResult == 0 ? !(padRaw & 1) : (last & keyVolumeUp))
                mask |= keyVolumeUp;
        }
        if (!live) {
            if (!mask) {
                live = true;
                last = 0;
                kprintf("XPOWERKEY LIVE released-once reads=%u volume-up-pad=%d\n", reads, padResult);
            }
            continue;
        }
        if (mask == last) {
            same = 0;
            continue;
        }
        if (mask != candidate) {
            candidate = mask;
            same = 0;
        }
        if (++same < 3)
            continue;
        same = 0;
        const uint8_t previous = last;
        last = mask;
        ++changes;
        const IOReturn status = g_button ? g_button->emit(mask) : kIOReturnNotAttached;
        kprintf("XPOWERKEY mask=%02x changes=%u reads=%u errors=%u status=%x reports=%u bound=%u\n",
            mask, changes, reads, errors, status,
            g_button ? g_button->reportCount() : 0u, g_button && g_button->bound() ? 1u : 0u);
        if ((mask ^ previous) & keyVolumeUp)
            kprintf("XVOLUME up=%u pad-rt=%02x reads=%u\n", (mask & keyVolumeUp) ? 1u : 0u, padRaw, reads);
        if ((mask ^ previous) & keyVolumeDown)
            kprintf("XVOLUME down=%u pon-raw=%02x reads=%u\n", (mask & keyVolumeDown) ? 1u : 0u, raw & 0xffu, reads);
    }
}

// Unattended wake test: after the lock screen is confirmed, wait the requested delay and send one short press.
// Nothing else in the boot touches the button, so the swap counter and the panel answer the question directly.
static void xuanyuan_powerkey_test_worker(void *argument __unused, wait_result_t result __unused)
{
    thread_set_thread_name(current_thread(), "xuanyuan-powerkey-test");
    const unsigned delay = bootArg("xtl");
    if (!delay || delay > 600) {
        kprintf("XPOWERTEST disabled\n");
        (void)thread_terminate(current_thread());
        return;
    }
    // Wait for the display client to be drawing rather than for the lock-screen signature: the signature depends on
    // the wallpaper and the clock, and the boot that needed this test did not match it.
    /* bh-452: the gate is a boot argument (xsw) so a boot that draws only a few frames can still run
     * the press test; 0/absent keeps the original 100. */
    const unsigned swapGateArg = bootArg("xsw");
    const unsigned swapGate = swapGateArg ? swapGateArg : 100u;
    unsigned observed = 0;
    for (unsigned attempt = 0; attempt < 1800; ++attempt) {
        observed = native_legacy_swap_accepted_count;
        if (observed >= swapGate)
            break;
        IOSleep(100);
    }
    if (observed < swapGate) {
        kprintf("XPOWERTEST skipped=display-quiet swaps=%u\n", observed);
        (void)thread_terminate(current_thread());
        return;
    }
    kprintf("XPOWERTEST READY swaps=%u delay-s=%u\n", observed, delay);
    /* bh-455: the HID device binds to IOHIDEventDriver asynchronously; wait for it before pressing. */
    for (unsigned wait = 0; wait < 480 && !(g_button && g_button->ensureBound()); ++wait)
        IOSleep(250);
    if (!(g_button && g_button->ensureBound()))
        kprintf("XPOWERTEST no-bind\n");
    /* bh-464: volume keys force the volume HUD through the compositor, so they prove whether injected
     * input actually reaches userland (the power key can be ignored when the display is already up). */
    unsigned shotKeys = 0;
    (void)PE_parse_boot_argn("xy-shot-keys", &shotKeys, sizeof(shotKeys));
    if (g_button && g_button->ensureBound()) {
        for (unsigned round = 0; round < 2; ++round) {
            const uint8_t key = (round == 0) ? keyVolumeUp : keyVolumeDown;
            for (unsigned press = 0; press < 3; ++press) {
                const unsigned before = native_legacy_swap_accepted_count;
                g_button->emit(key);
                IOSleep(120);
                g_button->emit(0);
                IOSleep(500);
                kprintf("XPOWERTEST %s n=%u swaps-before=%u swaps-after=%u grew=%u bound=%u\n",
                    round ? "VOLDOWN" : "VOLUP", press + 1u, before, native_legacy_swap_accepted_count,
                    native_legacy_swap_accepted_count != before ? 1u : 0u, g_button->bound() ? 1u : 0u);
                if (shotKeys && press == 0) {
                    const int rc = xuanyuan_shot_quarter();
                    kprintf("XGPU SHOTKEY n=%u rc=%d swaps=%u\n", round + 1u, rc, native_legacy_swap_accepted_count);
                }
            }
        }
    }
    IOSleep(delay * 1000);
    const unsigned swapsBefore = native_legacy_swap_accepted_count;
    const IOReturn down = g_button ? g_button->emit(keyPower) : kIOReturnNotAttached;
    kprintf("XPOWERTEST PRESS status=%x swaps=%u bound=%u\n", down, swapsBefore,
        g_button && g_button->bound() ? 1u : 0u);
    IOSleep(3250);
    const IOReturn up = g_button ? g_button->emit(0) : kIOReturnNotAttached;
    kprintf("XPOWERTEST RELEASE status=%x reports=%u\n", up, g_button ? g_button->reportCount() : 0u);
    // Report what the display did within a few seconds of the press.
    for (unsigned second = 1; second <= 10; ++second) {
        IOSleep(500);
        kprintf("XPOWERTEST WATCH second=%u swaps=%u grew=%u\n", second,
            native_legacy_swap_accepted_count,
            native_legacy_swap_accepted_count != swapsBefore ? 1u : 0u);
    }
    kprintf("XPOWERTEST RESULT swaps-before=%u swaps-after=%u reports=%u rejected=%u\n", swapsBefore,
        native_legacy_swap_accepted_count, g_button ? g_button->reportCount() : 0u,
        g_button ? g_button->rejectedCount() : 0u);

    /* bh-469: sustained input, but only after the boot has settled (bh-468's early loop reset the device
     * deterministically at ~126 s). 10 presses, 15 s apart, 30 s after the power test. */
    if (g_button && g_button->ensureBound()) {
        IOSleep(30000);
        for (unsigned i = 0; i < 12; ++i) {
            const uint8_t key = (i & 1u) ? keyVolumeDown : keyVolumeUp;
            const unsigned before = native_legacy_swap_accepted_count;
            g_button->emit(key);
            IOSleep(150);
            g_button->emit(0);
            IOSleep(12850);
            kprintf("XPOWERTEST SUSTAIN2 n=%u key=%s swaps=%u grew=%u bound=%u\n", i + 1u,
                (i & 1u) ? "down" : "up", native_legacy_swap_accepted_count,
                native_legacy_swap_accepted_count != before ? 1u : 0u, g_button->bound() ? 1u : 0u);
        if (shotKeys && i == 0) {
            const int rc = xuanyuan_shot_quarter();
            kprintf("XGPU SHOTKEY s2 rc=%d swaps=%u\n", rc, native_legacy_swap_accepted_count);
        }
        }
    }
    /* bh-453: optional repeated presses (`xtn` presses every `xsp` seconds) to measure how reliably
     * the input path wakes the compositor. */
    const unsigned repeatCount = bootArg("xtn");
    const unsigned spacing = bootArg("xsp") ? bootArg("xsp") : 10u;
    for (unsigned i = 0; i < repeatCount && i < 20; ++i) {
        IOSleep(spacing * 1000);
        if (!(g_button && g_button->ensureBound()))
            continue;
        const unsigned before = native_legacy_swap_accepted_count;
        if (g_button)
            g_button->emit(keyPower);
        IOSleep(200);
        if (g_button)
            g_button->emit(0);
        IOSleep(1500);
        const unsigned after = native_legacy_swap_accepted_count;
        kprintf("XPOWERTEST REPEAT n=%u swaps-before=%u swaps-after=%u grew=%u\n",
            i + 1u, before, after, after != before ? 1u : 0u);
    }
    (void)thread_terminate(current_thread());
}

static bool xuanyuan_button_publish(void);

// bh-462: publish happens early in the boot, but the IOHID event stack is loaded later by userland.
// Keep retrying the bind in the background (and record whether the class ever appears) so the log shows
// whether a late bind is possible at all.
static void xuanyuan_button_bind_worker(void *argument __unused, wait_result_t result __unused)
{
    thread_set_thread_name(current_thread(), "xuanyuan-hid-bind");
    for (unsigned attempt = 0; attempt < 600; ++attempt) {
        IOSleep(2000);
        xuanyuan_button_probe[4] = lookupClass("IOHIDEventDriver") ? 1u : 0u;
        if (!g_button) {
            if (xuanyuan_button_publish()) {
                kprintf("XPOWERHID LATE-PUBLISH ok attempt=%u seconds=%u\n", attempt, attempt * 2u);
            } else if ((attempt % 15u) == 14u) {
                kprintf("XPOWERHID LATE-PUBLISH wait attempt=%u ev=%llu\n", attempt,
                    (unsigned long long)xuanyuan_button_probe[4]);
            }
            continue;
        }
        if (g_button->ensureBound()) {
            kprintf("XPOWERHID LATEBIND ok attempt=%u seconds=%u\n", attempt, attempt * 2u);
            (void)thread_terminate(current_thread());
            return;
        }
        if ((attempt % 15u) == 14u)
            kprintf("XPOWERHID LATEBIND wait attempt=%u seconds=%u ev=%llu iface=%llu bound=%llu\n",
                attempt, attempt * 2u + 2u, (unsigned long long)xuanyuan_button_probe[4],
                (unsigned long long)xuanyuan_button_probe[5], (unsigned long long)xuanyuan_button_probe[0]);
    }
    kprintf("XPOWERHID LATEBIND giveup ev=%llu iface=%llu\n",
        (unsigned long long)xuanyuan_button_probe[4], (unsigned long long)xuanyuan_button_probe[5]);
    (void)thread_terminate(current_thread());
}

// bh-463: publish can only succeed once the IOHID event stack exists; userland loads it late, so this
// is a function called both from boot time and from the background worker.
static bool xuanyuan_button_publish(void)
{
    if (g_button)
        return true;
    const bool family = lookupClass("IOHIDDevice") == &IOHIDDevice::gMetaClass;
    const bool events = lookupClass("IOHIDEventDriver") != nullptr;
    IOService *provider = IOService::getResourceService();
    xuanyuan_button_probe[4] = events ? 1u : 0u;
    xuanyuan_button_probe[6] = gIOCatalogue ? 1u : 0u;
    if (!family || !events || !provider || provider->isInactive())
        return false;
    // Never enter an OSMetaClass registration window for a subclass of a prelinked kext class before that
    // kext family exists (v319 stalled inside OSMetaClass with family=0).
    if (!lookupClass("XuanyuanButtonHid")) {
        void *load = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!load) {
            kprintf("XPOWERHID LATE-PUBLISH meta=0 pre-load=0\n");
            return false;
        }
        xuanyuanButtonHidStaticInit();
        const OSReturn status = OSMetaClass::postModLoad(load);
        if (status) {
            kprintf("XPOWERHID LATE-PUBLISH meta=0 post-load=%x\n", status);
            return false;
        }
    }
    if (lookupClass("XuanyuanButtonHid") != &XuanyuanButtonHid::gMetaClass) {
        kprintf("XPOWERHID LATE-PUBLISH meta=0 mismatch\n");
        return false;
    }
    auto *device = new XuanyuanButtonHid;
    const bool initialized = device && device->init();
    const bool attached = initialized && device->installMatching() && device->attach(provider);
    const bool started = attached && device->start(provider);
    kprintf("XPOWERHID LATE-PUBLISH initialized=%u attached=%u started=%u device-id=%llu\n",
        initialized, attached, started, started ? (unsigned long long)device->getRegistryEntryID() : 0ULL);
    if (started) {
        device->registerService();
        g_button = device;
        if (!device->waitForBinding())
            kprintf("XPOWERHID UNBOUND continuing log-only\n");
        return true;
    }
    if (device) {
        if (attached)
            device->detach(provider);
        device->removeMatching();
        device->release();
    }
    return false;
}

extern "C" void xuanyuan_powerkey_start(void)
{
    static bool attempted = false;
    unsigned enabled = 0;
    if (attempted)
        return;
    if (!PE_parse_boot_argn("xpk", &enabled, sizeof(enabled)) || enabled < 1)
        return;
    attempted = true;

    const bool family = lookupClass("IOHIDDevice") == &IOHIDDevice::gMetaClass;
    const bool events = lookupClass("IOHIDEventDriver") != nullptr;
    IOService *provider = IOService::getResourceService();
    kprintf("XPOWERHID PREP family=%u events=%u provider=%u poll-ms=%u test-after-lock=%u\n",
        family, events, provider != nullptr, pollPeriodMs(), bootArg("xtl"));

    // Never enter an OSMetaClass registration window for a subclass of a prelinked kext class before that kext
    // family exists: v319 did and the boot thread stalled inside OSMetaClass (log 20261115-214156-usb, family=0).
    /* bh-463: publish now if the HID stack already exists; otherwise the bind worker publishes later. */
    if (!xuanyuan_button_publish())
        kprintf("XPOWERHID PUBLISH deferred family=%u events=%u provider=%u\n",
            family ? 1u : 0u, events ? 1u : 0u, provider != nullptr ? 1u : 0u);

    // The poller runs whether or not the HID half came up: the PON read is the part that must be measured.
    thread_t worker = THREAD_NULL;
    if (kernel_thread_start(xuanyuan_powerkey_worker, nullptr, &worker) == KERN_SUCCESS) {
        kprintf("XPOWERKEY thread started period=%ums\n", pollPeriodMs());
        thread_deallocate(worker);
    } else {
        kprintf("XPOWERKEY thread start failed\n");
    }
    if (bootArg("xtl") && kernel_thread_start(xuanyuan_powerkey_test_worker, nullptr, &worker) ==
            KERN_SUCCESS)
        thread_deallocate(worker);
    if (kernel_thread_start(xuanyuan_button_bind_worker, nullptr, &worker) == KERN_SUCCESS) {
        kprintf("XPOWERHID bind-worker started\n");
        thread_deallocate(worker);
    }
}
