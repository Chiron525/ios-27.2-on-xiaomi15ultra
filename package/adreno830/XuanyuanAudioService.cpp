// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <libkern/c++/OSMetaClass.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "XuanyuanAudioAbi.h"
#include "XuanyuanHaptic.h"
#include "XuanyuanSensors.h"
#include "XuanyuanTorch.h"

extern "C" IOBufferMemoryDescriptor *xuanyuan_audio_memory(uint32_t type);
extern "C" void xuanyuan_ufs_quiesce(void) __attribute__((weak));
extern "C" void xuanyuan_usb_quiesce(void) __attribute__((weak));
extern "C" int xuanyuan_audio_request(uint32_t selector);
extern "C" int xuanyuan_audio_set_route(uint32_t route);
extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" uint64_t pmap_find_pa(void *pmap, uint64_t va);

extern "C" {
volatile int32_t xuanyuan_audio_service[8];
volatile uint64_t xuanyuan_audio_clock[4];
}

static IOReturn setHostClock(task_t task, uint64_t address)
{
    constexpr uint64_t kApple = 0x4176e36000000000ULL; // 24000000.0
    xuanyuan_audio_clock[1] = address;
    xuanyuan_audio_clock[2] = 0;
    xuanyuan_audio_clock[3] = 0;
    xuanyuan_audio_clock[0] = 1;
    kprintf("XGPU XADSP HAL host_clock enter addr=0x%llx\n", address);
    if ((address & 7) || address < 0x180000000ULL || address >= 0x400000000ULL)
        return kIOReturnBadArgument;
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(address, 8, kIODirectionOut, task);
    if (!memory) return kIOReturnNoMemory;
    xuanyuan_audio_clock[0] = 2;
    IOReturn r = memory->prepare();
    if (r != kIOReturnSuccess) {
        memory->release();
        return r;
    }
    uint64_t seen = 0;
    xuanyuan_audio_clock[0] = 3;
    r = copyin(address, &seen, 8) ? kIOReturnNotReadable : kIOReturnNoResources;
    xuanyuan_audio_clock[3] = seen;
    const uint64_t pa = r == kIOReturnNoResources ? pmap_find_pa(get_task_pmap(task), address) : 0;
    xuanyuan_audio_clock[2] = pa;
    if (pa) {
        xuanyuan_audio_clock[0] = 4;
        volatile uint64_t *value = reinterpret_cast<volatile uint64_t *>(phystokv(pa));
        mach_timebase_info_data_t tb;
        clock_timebase_info(&tb);
        const uint64_t hz = 1000000000ULL * tb.denom / tb.numer;
        const unsigned top = 63 - (unsigned)__builtin_clzll(hz);
        const uint64_t bits = (uint64_t)(1023 + top) << 52 | ((hz << (52 - top)) & ((1ULL << 52) - 1));
        r = kIOReturnUnsupported;
        if (*value == seen && (seen == kApple || seen == bits)) {
            xuanyuan_audio_clock[0] = 5;
            *value = bits;
            __asm__ volatile("dsb sy" ::: "memory");
            xuanyuan_audio_clock[0] = 0;
            r = kIOReturnSuccess;
        }
    }
    memory->complete();
    memory->release();
    kprintf("XGPU XADSP HAL host_clock step=%llu rc=0x%x seen=0x%llx pa=0x%llx\n",
            xuanyuan_audio_clock[0], r, xuanyuan_audio_clock[3], xuanyuan_audio_clock[2]);
    return r;
}

class XuanyuanAudio : public IOService {
    OSDeclareDefaultStructors(XuanyuanAudio)
    uint64_t reserved[8] = {};
public:
    bool startAudio()
    {
        setProperty("NativeSandboxGrantProcess", "audiomxd,mediaserverd");
        setProperty("IOUserClientClass", "XuanyuanAudioUserClient");
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(XuanyuanAudio, IOService)

class AHSFirmwareReadyNotifier : public IOService {
    OSDeclareDefaultStructors(AHSFirmwareReadyNotifier)
};
OSDefineMetaClassAndStructors(AHSFirmwareReadyNotifier, IOService)

static void publishHapticNotifier()
{
    IOService *provider = IOService::getResourceService();
    if (!provider) provider = IOService::getPlatform();
    auto *notifier = OSTypeAlloc(AHSFirmwareReadyNotifier);
    bool registered = false;
    if (notifier && notifier->init() && provider && notifier->attach(provider)) {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        if (notifier->setProperty("FirmwareReadyTimestamp", ns / 1000000ULL, 64) &&
            notifier->start(provider)) {
            notifier->registerService();
            registered = true;
        } else {
            notifier->detach(provider);
        }
    }
    if (notifier) notifier->release();
    kprintf("XGPU XHAP AHSFirmwareReadyNotifier registered=%u\n", unsigned(registered));
}

class XuanyuanAudioUserClient : public IOUserClient {
    OSDeclareDefaultStructors(XuanyuanAudioUserClient)
    task_t owner = nullptr;
public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override
    {
        if (!IOUserClient::initWithTask(task, security, type, properties)) return false;
        owner = task;
        return true;
    }
    bool start(IOService *provider) override
    {
        if (!OSDynamicCast(XuanyuanAudio, provider) || !IOUserClient::start(provider)) return false;
        xuanyuan_audio_service[1] = xuanyuan_audio_service[1] + 1;
        kprintf("XGPU XADSP HAL client opened count=%d\n", xuanyuan_audio_service[1]);
        return true;
    }
    IOReturn clientClose() override
    {
        xuanyuan_haptic_stop();
        xuanyuan_audio_request(XuanyuanAudioStopOutput);
        xuanyuan_audio_request(XuanyuanAudioStopInput);
        xuanyuan_audio_set_route(XuanyuanAudioRouteSpeaker);
        xuanyuan_audio_service[2] = xuanyuan_audio_service[2] + 1;
        kprintf("XGPU XADSP HAL client closed count=%d\n", xuanyuan_audio_service[2]);
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override
    {
        IOBufferMemoryDescriptor *m = xuanyuan_audio_memory(type);
        if (!m) return kIOReturnBadArgument;
        *options = 0;
        *memory = m;
        xuanyuan_audio_service[5] = xuanyuan_audio_service[5] + 1;
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override
    {
        if (!args) return kIOReturnBadArgument;
        if (selector == XuanyuanAudioSetRoute) {
            if (args->scalarInputCount != 1 || !args->scalarInput || args->structureInputSize ||
                args->scalarInput[0] > XuanyuanAudioRouteReceiver)
                return kIOReturnBadArgument;
            return xuanyuan_audio_set_route(uint32_t(args->scalarInput[0])) ? kIOReturnError : kIOReturnSuccess;
        }
        if (selector == XuanyuanAudioSetHostClock && args->scalarInputCount == 1 &&
            args->scalarInput && !args->structureInputSize)
            return setHostClock(owner, args->scalarInput[0]);
        if (selector == XuanyuanAudioStartHaptic || selector == XuanyuanAudioStopHaptic) {
            if (args->scalarInputCount || args->structureInputSize) return kIOReturnBadArgument;
            if (selector == XuanyuanAudioStartHaptic)
                return xuanyuan_haptic_start() ? kIOReturnNotReady : kIOReturnSuccess;
            xuanyuan_haptic_stop();
            return kIOReturnSuccess;
        }
        if (selector > XuanyuanAudioStopInput || args->scalarInputCount || args->structureInputSize)
            return kIOReturnBadArgument;
        xuanyuan_audio_service[3] = xuanyuan_audio_service[3] + 1;
        kprintf("XGPU XADSP HAL selector=%u\n", selector);
        if (xuanyuan_audio_request(selector)) {
            xuanyuan_audio_service[4] = xuanyuan_audio_service[4] + 1;
            return kIOReturnNotReady;
        }
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(XuanyuanAudioUserClient, IOUserClient)

class XuanyuanSensorsService : public IOService {
    OSDeclareDefaultStructors(XuanyuanSensorsService)
public:
    bool startSensors()
    {
        setProperty("NativeSandboxGrantProcess", "backboardd,SpringBoard");
        setProperty("IOUserClientClass", "XuanyuanSensorsUserClient");
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(XuanyuanSensorsService, IOService)

class XuanyuanSensorsUserClient : public IOUserClient {
    OSDeclareDefaultStructors(XuanyuanSensorsUserClient)
public:
    bool start(IOService *provider) override
    {
        return OSDynamicCast(XuanyuanSensorsService, provider) && IOUserClient::start(provider);
    }
    IOReturn clientClose() override
    {
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override
    {
        if (!args) return kIOReturnBadArgument;
        if (selector == XuanyuanSensorsMethodGetSample) {
            if (args->scalarInputCount || args->structureInputSize || !args->structureOutput ||
                args->structureOutputSize != sizeof(XuanyuanSensorSample))
                return kIOReturnBadArgument;
            const int err = xuanyuan_sensors_get_sample(static_cast<XuanyuanSensorSample *>(args->structureOutput));
            return err == 0 ? kIOReturnSuccess : (err == ENXIO ? kIOReturnNotReady : kIOReturnBadArgument);
        }
        if (selector == XuanyuanSensorsMethodGetSampleV2) {
            if (args->scalarInputCount || args->scalarOutputCount || args->structureInputSize ||
                !args->structureOutput || args->structureOutputSize != sizeof(XuanyuanSensorSampleV2))
                return kIOReturnBadArgument;
            const int err = xuanyuan_sensors_get_sample_v2(
                static_cast<XuanyuanSensorSampleV2 *>(args->structureOutput));
            return err == 0 ? kIOReturnSuccess : (err == ENXIO ? kIOReturnNotReady : kIOReturnBadArgument);
        }
        if (selector == XuanyuanSensorsMethodControl) {
            char line[65];
            size_t length = args->structureInputSize;
            if (args->scalarInputCount || args->structureOutputSize || !args->structureInput ||
                !length || length >= sizeof(line))
                return kIOReturnBadArgument;
            memcpy(line, args->structureInput, length);
            if (line[length - 1] == '\0') --length;
            if (!length || memchr(line, '\0', length)) return kIOReturnBadArgument;
            line[length] = '\0';
            const int err = xuanyuan_sensors_control(line);
            return err == 0 ? kIOReturnSuccess : (err == ENXIO ? kIOReturnNotReady : kIOReturnBadArgument);
        }
        return kIOReturnBadArgument;
    }
};
OSDefineMetaClassAndStructors(XuanyuanSensorsUserClient, IOUserClient)

static void publishSensorsService()
{
    IOService *provider = IOService::getResourceService();
    if (!provider) provider = IOService::getPlatform();
    auto *sensors = OSTypeAlloc(XuanyuanSensorsService);
    bool published = false;
    if (sensors && sensors->init() && provider && sensors->attach(provider)) {
        published = sensors->start(provider) && sensors->startSensors();
        if (!published) sensors->detach(provider);
    }
    if (sensors) sensors->release();
    kprintf("XGPU XSNS service published=%u\n", unsigned(published));
}

class XuanyuanALSRegistryNode : public IOService {
    OSDeclareDefaultStructors(XuanyuanALSRegistryNode)
};
OSDefineMetaClassAndStructors(XuanyuanALSRegistryNode, IOService)

class XuanyuanCompassRegistryNode : public IOService {
    OSDeclareDefaultStructors(XuanyuanCompassRegistryNode)
};
OSDefineMetaClassAndStructors(XuanyuanCompassRegistryNode, IOService)

class XuanyuanPressureRegistryNode : public IOService {
    OSDeclareDefaultStructors(XuanyuanPressureRegistryNode)
};
OSDefineMetaClassAndStructors(XuanyuanPressureRegistryNode, IOService)

static bool publishSensorNode(IOService *node, IOService *provider, const char *name,
                              uint32_t page, uint32_t usage)
{
    bool published = false;
    if (node && provider && node->init() && node->attach(provider)) {
        if (name) node->setName(name);
        if (node->setProperty("PrimaryUsagePage", page, 32) &&
            node->setProperty("PrimaryUsage", usage, 32) && node->start(provider)) {
            node->registerService();
            published = true;
        } else {
            node->detach(provider);
        }
    }
    if (node) node->release();
    return published;
}

static void publishSensorNodes()
{
    auto *resources = IOService::getResourceService();
    auto *alsProvider = resources ? resources : IOService::getPlatform();
    const bool als = publishSensorNode(OSTypeAlloc(XuanyuanALSRegistryNode), alsProvider, nullptr, 0xff00, 4);
    const bool compass = publishSensorNode(OSTypeAlloc(XuanyuanCompassRegistryNode), resources, "compass", 0xff00, 10);
    const bool pressure = publishSensorNode(OSTypeAlloc(XuanyuanPressureRegistryNode), resources, "pressure", 0x20, 0x31);
    kprintf("XGPU XSNS als_node published=%u\n", unsigned(als));
    kprintf("XGPU XSNS compass_node published=%u pressure_node published=%u\n", unsigned(compass), unsigned(pressure));
}

class XuanyuanTorchService : public IOService {
    OSDeclareDefaultStructors(XuanyuanTorchService)
public:
    bool start(IOService *provider) override
    {
        if (!IOService::start(provider)) return false;
        setProperty("NativeSandboxGrantProcess", "cameracaptured,mediaserverd,SpringBoard,unixnu-autotest");
        setProperty("IOUserClientClass", "XuanyuanTorchUserClient");
        PMinit();
        provider->joinPMtree(this);
        registerService();
        return true;
    }

    void stop(IOService *provider) override
    {
        if (xuanyuan_usb_quiesce) xuanyuan_usb_quiesce();
        xuanyuan_torch_quiesce();
        if (xuanyuan_ufs_quiesce) xuanyuan_ufs_quiesce();
        PMstop();
        IOService::stop(provider);
    }

    void systemWillShutdown(IOOptionBits specifier) override
    {
        if (xuanyuan_usb_quiesce) xuanyuan_usb_quiesce();
        xuanyuan_torch_quiesce();
        if (xuanyuan_ufs_quiesce) xuanyuan_ufs_quiesce();
        IOService::systemWillShutdown(specifier);
    }
};
OSDefineMetaClassAndStructors(XuanyuanTorchService, IOService)

class XuanyuanTorchUserClient : public IOUserClient {
    OSDeclareDefaultStructors(XuanyuanTorchUserClient)
public:
    bool start(IOService *provider) override
    {
        return OSDynamicCast(XuanyuanTorchService, provider) && IOUserClient::start(provider);
    }

    IOReturn clientClose() override
    {
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override
    {
        if (!args || args->structureInputSize) return kIOReturnBadArgument;
        if (selector == XuanyuanTorchMethodGetState) {
            if (args->scalarInputCount || args->scalarOutputCount || !args->structureOutput ||
                args->structureOutputSize != sizeof(XuanyuanTorchState))
                return kIOReturnBadArgument;
            xuanyuan_torch_get_state(static_cast<XuanyuanTorchState *>(args->structureOutput));
            return kIOReturnSuccess;
        }
        if (selector == XuanyuanTorchMethodSetLevel) {
            if (args->structureOutputSize || args->scalarInputCount != 1 || !args->scalarInput ||
                args->scalarOutputCount != 1 || !args->scalarOutput || args->scalarInput[0] > 1000)
                return kIOReturnBadArgument;
            uint32_t applied = 0;
            const int err = xuanyuan_torch_set_level(uint32_t(args->scalarInput[0]), &applied);
            args->scalarOutput[0] = applied;
            return err == 0 ? kIOReturnSuccess : (err == ENXIO ? kIOReturnNotReady : kIOReturnError);
        }
        return kIOReturnBadArgument;
    }
};
OSDefineMetaClassAndStructors(XuanyuanTorchUserClient, IOUserClient)

static void publishTorchService()
{
    auto *provider = IOService::getPlatform();
    auto *service = OSTypeAlloc(XuanyuanTorchService);
    if (service && provider && service->init() && service->attach(provider)) {
        if (!service->start(provider)) service->detach(provider);
    }
    if (service) service->release();
}

extern "C" void xuanyuan_iris_service_start(void);

extern "C" void xuanyuan_audio_service_start(bool hapticReady)
{
    kprintf("XGPU XADSP HAL service start begin\n");
    XuanyuanAudio *audio = OSTypeAlloc(XuanyuanAudio);
    if (!audio || !audio->init() || !audio->attach(IOService::getPlatform())) {
        if (audio) audio->release();
        xuanyuan_audio_service[0] = -1;
        kprintf("XGPU XADSP HAL service start fail rc=%d\n", xuanyuan_audio_service[0]);
        return;
    }
    if (!audio->start(IOService::getPlatform()) || !audio->startAudio()) {
        xuanyuan_audio_service[0] = -2;
        kprintf("XGPU XADSP HAL service start fail rc=%d\n", xuanyuan_audio_service[0]);
        audio->detach(IOService::getPlatform());
        audio->release();
        return;
    }
    if (hapticReady) publishHapticNotifier();
    publishSensorsService();
    publishSensorNodes();
    xuanyuan_torch_init();
    publishTorchService();
    xuanyuan_iris_service_start();
    xuanyuan_audio_service[0] = 1;
    kprintf("XGPU XADSP HAL service start done rc=1\n");
    audio->release();
}
