// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included at file scope in WifiNet.cpp after the IO80211Interface metaclass definition.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <mach/mach_types.h>
#include "WifiAwdlCore.h"
extern "C" void xuanyuan_wifi_awdl_client_ready(void);
extern "C" void xuanyuan_wifi_awdl_station_ready(void);

namespace {

constexpr char kAwdlSandboxProcesses[] = "wifip2pd,wifid,sharingd,mDNSResponder,rapportd,unixnu-autotest";
constexpr uint32_t kAwdlEflags = 0x003e0000u;
constexpr int32_t SHENG_A80211_IOC_GATEWAY_ADDRESS = 450;
static_assert(sizeof(sheng_awdl_iouc_event_meta) == 0x30u, "IOUC event metadata ABI");
static_assert(sizeof(sheng_awdl_iouc_ring_state) == 8u, "IOUC event state ABI");

static ifnet_t gAwdlIfp;
static uint8_t gAwdlMac[6];
static int (*gAwdlOutput)(mbuf_t);
static int (*gAwdlRequest)(unsigned long, void *);
static int (*gAwdlKernelRequest)(unsigned long, void *, void *, uint32_t);
static bool gAwdlLink;

// Allocated before either service publishes and kept for the lifetime of the interfaces.
static IOLock *gAwdlEventPipeLock;
static uint32_t gAwdlEventPipeEvents;
static uint32_t gAwdlClientDiagCount;
static uint32_t gAwdlPipeDiagCount;
static uint32_t gAwdlIoctlDiagCount;

void awdlInterfaceDiag(uint32_t *count, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void awdlInterfaceDiag(uint32_t *count, const char *fmt, ...) {
    constexpr uint32_t kLimit = 64;
    if (count) {
        uint32_t used = __atomic_load_n(count, __ATOMIC_RELAXED);
        do {
            if (used >= kLimit) return;
        } while (!__atomic_compare_exchange_n(count, &used, used + 1, false,
                                              __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    }
    char line[160];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof line, fmt, args);
    va_end(args);
    xuanyuan_wifi_diag_append("AWDL", line);
}

bool awdlTraceIoctl(int32_t type) {
    switch (type) {
    case SHENG_A80211_CARD_CAPS:
    case SHENG_A80211_DRIVER_VERSION:
    case SHENG_A80211_VIRTUAL_IF_ROLE:
    case SHENG_A80211_VIRTUAL_IF_PARENT:
    case SHENG_A80211_AWDL_SYNC_ENABLED:
    case SHENG_A80211_AWDL_SERVICE_PARAMS:
    case SHENG_A80211_AWDL_PEER_SVC_REQ:
    case SHENG_A80211_AWDL_OOB_REQ:
    case SHENG_A80211_AWDL_SERVICES:
    case SHENG_A80211_AWDL_PEER_TRAFFIC:
    case SHENG_A80211_AWDL_OPER_MODE:
    case SHENG_A80211_AWDL_OOB_AUTO_REQ:
    case SHENG_A80211_AWDL_ADVERTISERS:
    case SHENG_A80211_AWDL_PEER_PRESENCE:
        return true;
    default:
        return false;
    }
}

int awdlStationRequest(unsigned long cmd, void *wire, void *payload, uint32_t length) {
    apple80211req rq;
    memcpy(&rq, wire, sizeof rq);
    rq.req_kernel = 1;
    rq.req_data = length ? reinterpret_cast<user_addr_t>(payload) : 0;
    rq.req_len = length;
    const int rc = if_ioctl(kKernelRequest, cmd, &rq);
    rq.req_kernel = 0;
    rq.req_data = 0;
    memcpy(wire, &rq, sizeof rq);
    return rc;
}

}  // namespace

class XuanyuanAwdlUserClient;
static XuanyuanAwdlUserClient *gAwdlEventPipeClients;

//   0  Apple80211 request/reply
//   1  one byte: kernel interface available
//   2  async registration: saves OSAsyncReference64 for awdl0 event pipe wakeups
//   3  initialize awdl0 shared-memory event pipe (ringBuffer + ringState)
//   4  halt awdl0 event pipe and release async notification port
//   5  one byte: events come through this connection's event pipe (0 on en0 -> KEV socket; 1 on awdl0 -> IOUC pipe)
//   7  one byte: the driver is a DriverKit one (no)
class XuanyuanAwdlUserClient : public IOUserClient {
    OSDeclareDefaultStructors(XuanyuanAwdlUserClient)
    enum { kInputSize = 0x3c30, kRequestAt = 0x3c08, kDataAt = 8, kDataMax = 0x3c00 };
    bool administrator = false;
    bool isAwdl = false;
    IOBufferMemoryDescriptor *eventRingBuffer = nullptr;
    IOBufferMemoryDescriptor *eventRingState = nullptr;
    OSAsyncReference64 eventAsyncRef = {};
    bool eventHaveAsyncRef = false;
    bool eventPipeRegistered = false;
    bool eventPipeClosed = false;
    uint16_t eventSeq = 0;
    XuanyuanAwdlUserClient *eventPipeNext = nullptr;

    static bool hasBooleanEntitlement(task_t task, const char *key) {
        OSObject *value = IOUserClient::copyClientEntitlement(task, key);
        const bool granted = value == kOSBooleanTrue;
        OSSafeReleaseNULL(value);
        return granted;
    }

public:
    void setIsAwdl(bool value) { isAwdl = value; }
    bool isAdministrator() const { return administrator; }
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override {
        if (!IOUserClient::initWithTask(owningTask, securityID, type)) return false;
        administrator =
            clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess ||
            hasBooleanEntitlement(owningTask, "com.apple.wifi_awdl.event_monitor") ||
            hasBooleanEntitlement(owningTask, "com.apple.wifi.manager-access") ||
            hasBooleanEntitlement(owningTask, "com.apple.wifip2p.daemon_monitor");
        return true;
    }
    void haltEventPipe(bool closing = false) {
        OSAsyncReference64 oldRef = {};
        bool releaseOld = false;
        bool trace = false;
        IOBufferMemoryDescriptor *ring = nullptr;
        IOBufferMemoryDescriptor *state = nullptr;
        IOLock *lock = gAwdlEventPipeLock;
        if (lock) {
            IOLockLock(lock);
            trace = isAwdl && !eventPipeClosed;
            eventPipeClosed |= closing;
            if (eventPipeRegistered) {
                for (XuanyuanAwdlUserClient **cur = &gAwdlEventPipeClients; *cur; cur = &(*cur)->eventPipeNext) {
                    if (*cur == this) {
                        *cur = eventPipeNext;
                        break;
                    }
                }
                eventPipeNext = nullptr;
                eventPipeRegistered = false;
            }
            if (eventHaveAsyncRef) {
                memcpy(oldRef, eventAsyncRef, sizeof(oldRef));
                memset(eventAsyncRef, 0, sizeof(eventAsyncRef));
                eventHaveAsyncRef = false;
                releaseOld = true;
            }
            if (closing) {
                ring = eventRingBuffer;
                state = eventRingState;
                eventRingBuffer = nullptr;
                eventRingState = nullptr;
            }
            IOLockUnlock(lock);
        }
        if (releaseOld) releaseAsyncReference64(oldRef);
        OSSafeReleaseNULL(ring);
        OSSafeReleaseNULL(state);
        if (trace)
            awdlInterfaceDiag(&gAwdlPipeDiagCount, "haltEventPipe closing=%u", static_cast<unsigned>(closing));
    }
    IOReturn initEventPipe() {
        if (!isAwdl) return kIOReturnUnsupported;
        IOLock *lock = gAwdlEventPipeLock;
        if (!lock) return kIOReturnNoMemory;
        IOBufferMemoryDescriptor *ring = nullptr;
        IOBufferMemoryDescriptor *state = nullptr;
        IOLockLock(lock);
        const bool needAlloc = !eventRingBuffer || !eventRingState;
        IOLockUnlock(lock);
        if (needAlloc) {
            const IOOptionBits memOpts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                         static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
            ring = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, memOpts, SHENG_AWDL_IOUC_RING_BYTES, page_size);
            state = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, memOpts, SHENG_AWDL_IOUC_STATE_BYTES, page_size);
            if (!ring || !state) {
                OSSafeReleaseNULL(ring);
                OSSafeReleaseNULL(state);
                return kIOReturnNoMemory;
            }
        }
        IOLockLock(lock);
        if (eventPipeClosed) {
            IOLockUnlock(lock);
            OSSafeReleaseNULL(ring);
            OSSafeReleaseNULL(state);
            return kIOReturnNotOpen;
        }
        if (!eventRingBuffer && ring) {
            eventRingBuffer = ring;
            ring = nullptr;
        }
        if (!eventRingState && state) {
            eventRingState = state;
            state = nullptr;
        }
        if (eventRingBuffer) memset(eventRingBuffer->getBytesNoCopy(), 0, eventRingBuffer->getLength());
        if (eventRingState) memset(eventRingState->getBytesNoCopy(), 0, eventRingState->getLength());
        eventSeq = 0;
        if (!eventPipeRegistered) {
            eventPipeNext = gAwdlEventPipeClients;
            gAwdlEventPipeClients = this;
            eventPipeRegistered = true;
        }
        IOLockUnlock(lock);
        OSSafeReleaseNULL(ring);
        OSSafeReleaseNULL(state);
        return kIOReturnSuccess;
    }
    IOReturn registerEventAsync(IOExternalMethodArguments *args) {
        if (!isAwdl) return kIOReturnUnsupported;
        if (!args || !args->asyncReference || args->asyncWakePort == MACH_PORT_NULL) return kIOReturnBadArgument;
        IOLock *lock = gAwdlEventPipeLock;
        if (!lock) return kIOReturnNoMemory;
        OSAsyncReference64 nextRef = {};
        const uint32_t count = args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count;
        memcpy(nextRef, args->asyncReference, count * sizeof(io_user_reference_t));
        OSAsyncReference64 oldRef = {};
        bool releaseOld = false;
        IOLockLock(lock);
        if (eventPipeClosed) {
            IOLockUnlock(lock);
            return kIOReturnNotOpen;
        }
        if (eventHaveAsyncRef) {
            memcpy(oldRef, eventAsyncRef, sizeof(oldRef));
            releaseOld = true;
        }
        memcpy(eventAsyncRef, nextRef, sizeof(eventAsyncRef));
        eventHaveAsyncRef = true;
        if (!eventPipeRegistered && eventRingBuffer && eventRingState) {
            eventPipeNext = gAwdlEventPipeClients;
            gAwdlEventPipeClients = this;
            eventPipeRegistered = true;
        }
        IOLockUnlock(lock);
        if (releaseOld) releaseAsyncReference64(oldRef);
        return kIOReturnSuccess;
    }
    void pushAwdlEventLocked(uint32_t code, const void *payload, size_t length, uint64_t sec, uint64_t usec) {
        if (!eventRingBuffer || !eventRingState) return;
        uint8_t *ring = static_cast<uint8_t *>(eventRingBuffer->getBytesNoCopy());
        auto *state = static_cast<volatile sheng_awdl_iouc_ring_state *>(eventRingState->getBytesNoCopy());
        if (!ring || !state) return;
        if (!sheng_awdl_iouc_ring_write(ring, SHENG_AWDL_IOUC_RING_BYTES, state,
                                        &eventSeq, code, "awdl0", payload, length, sec, usec)) return;
        ++gAwdlEventPipeEvents;
        if (eventHaveAsyncRef)
            sendAsyncResult64WithOptions(eventAsyncRef, kIOReturnSuccess, nullptr, 0, kIOUserNotifyOptionCanDrop);
    }
    XuanyuanAwdlUserClient *nextEventPipeClient() const { return eventPipeNext; }
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        if (!isAwdl || !options || !memory) return kIOReturnUnsupported;
        IOLock *lock = gAwdlEventPipeLock;
        if (!lock) return kIOReturnNotReady;
        IOReturn rc = kIOReturnBadArgument;
        IOLockLock(lock);
        if (eventPipeClosed) {
            rc = kIOReturnNotOpen;
        } else if (type == 1 && eventRingBuffer) {
            *options = kIOMapReadOnly;
            eventRingBuffer->retain();
            *memory = eventRingBuffer;
            rc = kIOReturnSuccess;
        } else if (type == 2 && eventRingState) {
            *options = 0;
            eventRingState->retain();
            *memory = eventRingState;
            rc = kIOReturnSuccess;
        }
        IOLockUnlock(lock);
        return rc;
    }
    IOReturn clientClose() override {
        haltEventPipe(true);
        terminate();
        return kIOReturnSuccess;
    }
    void stop(IOService *provider) override {
        haltEventPipe(true);
        IOUserClient::stop(provider);
    }
    void free() override {
        haltEventPipe(true);
        IOUserClient::free();
    }
    static IOReturn answerByte(IOExternalMethodArguments *args, uint8_t value) {
        if (!args->structureOutput || args->structureOutputSize < 1) return kIOReturnBadArgument;
        *static_cast<uint8_t *>(args->structureOutput) = value;
        args->structureOutputSize = 1;
        return kIOReturnSuccess;
    }
    IOReturn request(IOExternalMethodArguments *args) {
        auto handler = isAwdl ? __atomic_load_n(&gAwdlKernelRequest, __ATOMIC_ACQUIRE) : awdlStationRequest;
        if (!handler) return kIOReturnNotReady;
        uint8_t *input = static_cast<uint8_t *>(IOMallocData(kInputSize));
        if (!input) return kIOReturnNoMemory;
        IOReturn result = kIOReturnBadArgument;
        bool have = false;
        if (IOMemoryDescriptor *in = args->structureInputDescriptor) {
            // The caller's pages are wired for the copy (readBytes of an unprepared descriptor panics).
            if (in->getLength() == kInputSize && in->prepare() == kIOReturnSuccess) {
                have = in->readBytes(0, input, kInputSize) == kInputSize;
                in->complete();
            }
        } else if (args->structureInput && args->structureInputSize == kInputSize) {
            memcpy(input, args->structureInput, kInputSize); have = true;
        }
        if (have) {
            uint32_t code, sent, length;
            memcpy(&code, input, 4); memcpy(&sent, input + 4, 4); memcpy(&length, input + kRequestAt + 24, 4);
            const bool set = code == SIOCSA80211;
            // The request's own length field is not filled. A set's payload has the length sent in front of it; a get that brings
            // an output buffer has that buffer's size (4 bytes: the value alone).
            const uint32_t room = args->structureOutputDescriptor ? args->structureOutputDescriptorSize : args->structureOutputSize;
            if (!length) {
                if (set) length = sent;
                else if (room > 4) length = room < kDataMax ? room : static_cast<uint32_t>(kDataMax);
                memcpy(input + kRequestAt + 24, &length, 4);
            }
            if ((set || code == SIOCGA80211) && length <= kDataMax && sent <= kDataMax) {
                int32_t reqType = 0;
                memcpy(&reqType, input + kRequestAt + 16, 4);
                if (set && !administrator) {
                    result = kIOReturnNotPrivileged;
                    awdlInterfaceDiag(&gAwdlClientDiagCount, "awdl_uc_denied isAwdl=%u type=%d",
                                      static_cast<unsigned>(isAwdl), reqType);
                } else {
                    if (sent < length) memset(input + kDataAt + sent, 0, length - sent);   // what the caller did not send is zero
                    if (!isAwdl && set && reqType == SHENG_A80211_IOC_GATEWAY_ADDRESS) {
                        result = 0;
                    } else {
                        result = static_cast<IOReturn>(handler(code, input + kRequestAt, input + kDataAt, length));
                    }
                    // Station activation can follow an early administrative down
                    // before awdl0's first event pipe. Never modify flags on GET.
                    if (!result && set && !isAwdl && administrator && gPower &&
                        (reqType == kScanReq || reqType == kScanReqMultiple || reqType == kAssociate))
                        xuanyuan_wifi_awdl_station_ready();
                    if (!result && !set && !isAwdl && reqType == kCardCaps) {
                        uint32_t capsLen = 0;
                        memcpy(&capsLen, input + kRequestAt + 24, sizeof capsLen);
                        if (capsLen < kAwdlExtendedCapsBytes && room >= kAwdlExtendedCapsBytes) {
                            memset(input + kDataAt + capsLen, 0, kAwdlExtendedCapsBytes - capsLen);
                            capsLen = kAwdlExtendedCapsBytes;
                            memcpy(input + kRequestAt + 24, &capsLen, sizeof capsLen);
                        }
                    }
                    if (!result && !set) {
                        uint32_t value; memcpy(&value, input + kRequestAt + 20, 4);
                        memcpy(&length, input + kRequestAt + 24, 4);
                        // The station's non-byte GET handlers leave req_len equal to the input
                        // capacity. Limit all output to the caller's mapped capacity below.
                        if (length > kDataMax) length = kDataMax;
                        const void *from = length ? static_cast<const void *>(input + kDataAt) : &value;
                        const uint32_t bytes = length ? length : 4;
                        if (IOMemoryDescriptor *out = args->structureOutputDescriptor) {
                            const uint32_t n = bytes < args->structureOutputDescriptorSize ? bytes : args->structureOutputDescriptorSize;
                            if (out->prepare() != kIOReturnSuccess) result = kIOReturnVMError;
                            else {
                                if (out->writeBytes(0, from, n) != n) result = kIOReturnVMError;
                                else args->structureOutputDescriptorSize = n;
                                out->complete();
                            }
                        } else if (args->structureOutput) {
                            const uint32_t n = bytes < args->structureOutputSize ? bytes : args->structureOutputSize;
                            memcpy(args->structureOutput, from, n); args->structureOutputSize = n;
                        }
                    }
                }
            }
        }
        IOFreeData(input, kInputSize);
        return result;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override {
        if (!args || (args->asyncWakePort != MACH_PORT_NULL && selector != 2))
            return kIOReturnBadArgument;
        switch (selector) {
        case 0: return request(args);
        case 1: return answerByte(args, 1);
        case 2: {
            const IOReturn rc = registerEventAsync(args);
            if (isAwdl && rc == kIOReturnSuccess) xuanyuan_wifi_awdl_client_ready();
            if (isAwdl) awdlInterfaceDiag(&gAwdlPipeDiagCount, "registerEventAsync rc=0x%x", static_cast<unsigned>(rc));
            return rc;
        }
        case 3: {
            const IOReturn rc = initEventPipe();
            if (isAwdl && rc == kIOReturnSuccess) xuanyuan_wifi_awdl_client_ready();
            if (isAwdl) awdlInterfaceDiag(&gAwdlPipeDiagCount, "initEventPipe rc=0x%x", static_cast<unsigned>(rc));
            return rc;
        }
        case 4:
            if (!isAwdl) return kIOReturnUnsupported;
            haltEventPipe();
            return kIOReturnSuccess;
        case 5: return answerByte(args, isAwdl ? 1 : 0);
        case 7: return answerByte(args, 0);
        default: return kIOReturnUnsupported;
        }
    }
};

OSDefineMetaClassAndStructors(XuanyuanAwdlUserClient, IOUserClient)

class IO80211P2PInterface : public IO80211Interface {
    OSDeclareDefaultStructors(IO80211P2PInterface);
public:
    IOReturn newUserClient(task_t task, void *securityID, UInt32 type,
                           OSDictionary *, IOUserClient **handler) override;
};

OSDefineMetaClassAndStructors(IO80211P2PInterface, IO80211Interface)

namespace {

IOReturn awdl_new_user_client(IOService *provider, task_t task, void *securityID, UInt32 type,
                              IOUserClient **handler, bool isAwdl) {
    bool admin = false;
    const auto finish = [isAwdl, type, &admin](IOReturn rc) {
        awdlInterfaceDiag(&gAwdlClientDiagCount, "awdl_new_user_client isAwdl=%u type=%u admin=%u rc=0x%x",
                          static_cast<unsigned>(isAwdl), type, static_cast<unsigned>(admin), static_cast<unsigned>(rc));
        return rc;
    };
    if (!handler) return finish(kIOReturnBadArgument);
    *handler = nullptr;
    if (!awdl_interface_enabled()) return finish(kIOReturnUnsupported);
    auto *client = OSTypeAlloc(XuanyuanAwdlUserClient);
    if (!client) return finish(kIOReturnNoMemory);
    client->setIsAwdl(isAwdl);
    const bool initialized = client->initWithTask(task, securityID, type);
    admin = client->isAdministrator();
    if (!initialized || !client->attach(provider)) {
        client->release();
        return finish(kIOReturnNotAttached);
    }
    if (!client->start(provider)) {
        client->detach(provider);
        client->release();
        return finish(kIOReturnNotReady);
    }
    *handler = client;
    if (isAwdl) xuanyuan_wifi_awdl_client_ready();
    else if (admin && gPower) xuanyuan_wifi_awdl_station_ready();
    return finish(kIOReturnSuccess);
}

errno_t awdl_if_output(ifnet_t, mbuf_t packet) {
    if (auto output = __atomic_load_n(&gAwdlOutput, __ATOMIC_ACQUIRE)) return output(packet);
    mbuf_freem(packet);
    return ENETDOWN;
}

errno_t awdl_if_ioctl(ifnet_t, unsigned long cmd, void *data) {
    switch (cmd) {
    case SIOCSA80211:
    case SIOCGA80211: {
        const auto *rq = static_cast<const apple80211req *>(data);
        const int32_t type = rq ? rq->req_type : 0;
        const uint32_t length = rq ? rq->req_len : 0;
        auto request = __atomic_load_n(&gAwdlRequest, __ATOMIC_ACQUIRE);
        const int rc = request ? request(cmd, data) : ENXIO;
        if (awdlTraceIoctl(type)) {
            awdlInterfaceDiag(&gAwdlIoctlDiagCount, "awdl_if_ioctl %s type=%d len=%u out=%u rc=%d",
                              cmd == SIOCSA80211 ? "SET" : "GET", type, length, rq->req_len, rc);
        }
        return rc;
    }
    case SIOCGIFMEDIA: {
        auto *media = static_cast<struct ifmediareq *>(data);
        media->ifm_current = IFM_IEEE80211 | IFM_AUTO;
        media->ifm_mask = 0;
        media->ifm_status = IFM_AVALID | (__atomic_load_n(&gAwdlLink, __ATOMIC_RELAXED) ? IFM_ACTIVE : 0);
        media->ifm_active = media->ifm_current;
        media->ifm_count = 1;
        return 0;
    }
    case SIOCSIFFLAGS:
    case SIOCSIFMTU:
    case SIOCADDMULTI:
    case SIOCDELMULTI:
    case SIOCSIFADDR:
    case SIOCSIFMEDIA:
        return 0;
    default:
        return EOPNOTSUPP;
    }
}

// Returns an attached and started service. WifiNet publishes it after en0.
IOService *awdl_start_interface(const uint8_t primary_mac[6], IOService *controller) {
    const auto reportStart = [](IOService *service, const char *stage, int rc, ifnet_t ifp = nullptr) {
        awdlInterfaceDiag(nullptr,
                          "awdl_start_interface stage=%s rc=%d ifp=%p eflags=0x%x mac=%02x:%02x:%02x:%02x:%02x:%02x",
                          stage, rc, static_cast<void *>(ifp), ifp ? ifnet_eflags(ifp) : 0u,
                          gAwdlMac[0], gAwdlMac[1], gAwdlMac[2], gAwdlMac[3], gAwdlMac[4], gAwdlMac[5]);
        return service;
    };
    uint32_t awdl_arg = 1;
    PE_parse_boot_argn("awdl", &awdl_arg, sizeof awdl_arg);
    if (awdl_arg == 0) return reportStart(nullptr, "disabled", 0);
    sheng_awdl_derive_mac(primary_mac, gAwdlMac);

    auto *service = OSTypeAlloc(IO80211P2PInterface);
    if (!service) return reportStart(nullptr, "alloc", ENOMEM);
    if (!service->init()) {
        service->release();
        return reportStart(nullptr, "init", ENXIO);
    }
    const bool haveProperties =
        service->setProperty("IOInterfaceName", "awdl0") &&
        service->setProperty("BSD Name", "awdl0") &&
        service->setProperty("IOInterfaceNamePrefix", "awdl") &&
        service->setProperty("IOInterfaceType", IFT_ETHER, 32) &&
        service->setProperty("IOInterfaceUnit", 0ULL, 32) &&
        service->setProperty("IOBuiltin", true) &&
        service->setProperty("IOPrimaryInterface", false) &&
        service->setProperty("IO80211VirtualInterfaceRole", "AirLink") &&
        service->setProperty("IOMACAddress", gAwdlMac, sizeof gAwdlMac) &&
        service->setProperty("local-mac-address", gAwdlMac, sizeof gAwdlMac) &&
        service->setProperty("IOClassNameOverride", "IO80211P2PInterface") &&
        service->setProperty("NativeSandboxGrantProcess", kAwdlSandboxProcesses);
    service->setName("awdl0");
    if (!haveProperties || !service->attach(controller)) {
        service->release();
        return reportStart(nullptr, haveProperties ? "attach" : "properties", ENXIO);
    }
    if (!service->start(controller)) {
        service->detach(controller);
        service->release();
        return reportStart(nullptr, "start", ENXIO);
    }
    gAwdlEventPipeLock = IOLockAlloc();
    errno_t error = gAwdlEventPipeLock ? 0 : ENOMEM;
    ifnet_t ifp = nullptr;
    bool attached = false;

    if (!error) {
        struct ifnet_init_eparams params{};
        static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
        params.ver = IFNET_INIT_CURRENT_VERSION;
        params.len = sizeof params;
        params.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
        params.name = "awdl";
        params.unit = 0;
        params.family = IFNET_FAMILY_ETHERNET;
        params.subfamily = IFNET_SUBFAMILY_WIFI;
        params.type = IFT_ETHER;
        params.output = awdl_if_output;
        params.ioctl = awdl_if_ioctl;
        params.demux = ether_demux;
        params.add_proto = ether_add_proto;
        params.del_proto = ether_del_proto;
        params.check_multi = ether_check_multi;
        params.framer = ether_frameout;
        params.event = if_event_stub;
        params.broadcast_addr = bcast;
        params.broadcast_len = sizeof bcast;
        error = ifnet_allocate_extended(&params, &ifp);
    }
    if (!error) {
        ifnet_set_mtu(ifp, 1500);
        ifnet_set_flags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff);
        ifnet_set_hdrlen(ifp, 14);
        ifnet_set_addrlen(ifp, sizeof gAwdlMac);
        ifnet_set_baudrate(ifp, 54000000ULL);
        error = ifnet_set_eflags(ifp, kAwdlEflags, kAwdlEflags);
        log(error ? 3 : 6, "wifi-awdl: set eflags 0x%x -> %d", kAwdlEflags, error);
    }
    if (!error) {
        error = ifnet_attach(ifp, nullptr);
        attached = error == 0;
    }
    if (!error) error = ifnet_set_lladdr(ifp, gAwdlMac, sizeof gAwdlMac);
    if (!error) error = bpf_attach(ifp, DLT_EN10MB, 14, nullptr, nullptr);
    if (!error) error = ifnet_set_flags(ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
    if (!error) {
        __atomic_store_n(&gAwdlIfp, ifp, __ATOMIC_RELEASE);
        xuanyuan_wifi_awdl_start(primary_mac);
        if (__atomic_load_n(&gAwdlOutput, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&gAwdlEnabled, true, __ATOMIC_RELEASE);
            xuanyuan_wifi_awdl_client_ready();
            return reportStart(service, "ready", 0, ifp);
        }
        __atomic_store_n(&gAwdlIfp, nullptr, __ATOMIC_RELEASE);
        error = ENXIO;
    }

    log(3, "wifi-awdl: interface startup failed: %d", error);
    reportStart(nullptr, "ifnet", error, ifp);
    if (attached) ifnet_detach(ifp);
    if (ifp) ifnet_release(ifp);
    if (gAwdlEventPipeLock) IOLockFree(gAwdlEventPipeLock);
    gAwdlEventPipeLock = nullptr;
    service->stop(controller);
    service->detach(controller);
    service->release();
    return nullptr;
}

}  // namespace

IOReturn IO80211P2PInterface::newUserClient(task_t task, void *securityID, UInt32 type,
                                           OSDictionary *, IOUserClient **handler) {
    return awdl_new_user_client(this, task, securityID, type, handler, true);
}

extern "C" bool xuanyuan_awdl_if_attach(int (*output)(mbuf_t), int (*request)(unsigned long, void *),
                                        int (*kernelRequest)(unsigned long, void *, void *, uint32_t)) {
    if (!xuanyuan_awdl_ifnet() || !output || !request || !kernelRequest) return false;
    __atomic_store_n(&gAwdlKernelRequest, kernelRequest, __ATOMIC_RELEASE);
    __atomic_store_n(&gAwdlRequest, request, __ATOMIC_RELEASE);
    __atomic_store_n(&gAwdlOutput, output, __ATOMIC_RELEASE);
    return true;
}

extern "C" void xuanyuan_awdl_if_link(bool up) {
    ifnet_t ifp = xuanyuan_awdl_ifnet();
    if (!ifp) return;
    ifnet_set_flags(ifp, up ? IFF_RUNNING : 0, IFF_RUNNING);
    __atomic_store_n(&gAwdlLink, up, __ATOMIC_RELAXED);
}

extern "C" ifnet_t xuanyuan_awdl_ifnet(void) {
    return __atomic_load_n(&gAwdlIfp, __ATOMIC_ACQUIRE);
}

extern "C" bool xuanyuan_awdl_if_mac(uint8_t out[6]) {
    if (!out || !xuanyuan_awdl_ifnet()) return false;
    memcpy(out, gAwdlMac, sizeof gAwdlMac);
    return true;
}

extern "C" void xuanyuan_awdl_if_post_event(uint32_t code, const void *payload, size_t length) {
    if (!gAwdlEventPipeLock) return;
    clock_sec_t sec = 0;
    clock_usec_t usec = 0;
    clock_get_calendar_microtime(&sec, &usec);
    IOLockLock(gAwdlEventPipeLock);
    for (auto *client = gAwdlEventPipeClients; client; client = client->nextEventPipeClient())
        client->pushAwdlEventLocked(code, payload, length, sec, usec);
    IOLockUnlock(gAwdlEventPipeLock);
}

extern "C" void xuanyuan_awdl_if_iouc_stats(uint32_t *clients_out, uint32_t *events_out,
                                            uint32_t *if_up_out, uint32_t *link_out) {
    uint32_t clients = 0, events = 0;
    if (gAwdlEventPipeLock) {
        IOLockLock(gAwdlEventPipeLock);
        for (auto *client = gAwdlEventPipeClients; client; client = client->nextEventPipeClient()) ++clients;
        events = gAwdlEventPipeEvents;
        IOLockUnlock(gAwdlEventPipeLock);
    }
    if (clients_out) *clients_out = clients;
    if (events_out) *events_out = events;
    if (ifnet_t ifp = xuanyuan_awdl_ifnet()) {
        if (if_up_out) *if_up_out = (ifnet_flags(ifp) & IFF_UP) != 0;
    } else if (if_up_out) {
        *if_up_out = 0;
    }
    if (link_out) *link_out = __atomic_load_n(&gAwdlLink, __ATOMIC_RELAXED);
}
