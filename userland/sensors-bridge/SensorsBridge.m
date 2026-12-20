// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <dispatch/dispatch.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <math.h>
#include <notify.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "XuanyuanSensors.h"

typedef struct __IOHIDEvent *HIDEvent;
typedef struct __IOHIDEventSystemClient *HIDClient;
typedef struct __IOHIDServiceClient *HIDService;

typedef struct {
    uint64_t version;
    void (*notification)(void *, void *, HIDService, uint32_t, CFDictionaryRef);
    Boolean (*setProperty)(void *, void *, HIDService, CFStringRef, CFTypeRef);
    CFTypeRef (*copyProperty)(void *, void *, HIDService, CFStringRef);
    HIDEvent (*copyEvent)(void *, void *, HIDService, uint32_t, HIDEvent, uint32_t);
    int (*setOutputEvent)(void *, void *, HIDService, HIDEvent);
    CFTypeRef (*copyMatchingEvent)(void *, void *, HIDService, CFDictionaryRef);
} HIDCallbacks;

typedef HIDEvent (*MotionEvent)(CFAllocatorRef, uint64_t, double, double, double, uint32_t);
typedef HIDEvent (*UsageEvent)(CFAllocatorRef, uint64_t, uint32_t, uint32_t);

static struct {
    HIDClient (*createClient)(CFAllocatorRef, int, CFDictionaryRef);
    void (*schedule)(HIDClient, dispatch_queue_t);
    HIDService (*createService)(HIDClient, CFDictionaryRef, const HIDCallbacks *, void *, void *);
    Boolean (*removeService)(HIDService);
    Boolean (*sendEvent)(HIDService, HIDEvent);
    Boolean (*conformsTo)(HIDService, uint32_t, uint32_t);
    CFTypeRef (*getRegistryID)(HIDService);
    MotionEvent accel, gyro, compass;
    HIDEvent (*pressure)(CFAllocatorRef, uint64_t, double, uint32_t, uint32_t);
    HIDEvent (*vendor)(CFAllocatorRef, uint64_t, uint32_t, uint32_t, uint32_t, const uint8_t *, CFIndex, uint32_t);
    UsageEvent orientation, proximity;
    HIDEvent (*als)(CFAllocatorRef, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*setFloat)(HIDEvent, uint32_t, double);
    void (*setInt)(HIDEvent, uint32_t, CFIndex);
} hid;

static struct {
    __typeof__(IOServiceMatching) *matching;
    __typeof__(IOServiceGetMatchingService) *getMatchingService;
    CFMutableDictionaryRef (*registryIDMatching)(uint64_t);
    kern_return_t (*getRegistryEntryID)(io_registry_entry_t, uint64_t *);
    __typeof__(IOServiceOpen) *open;
    __typeof__(IOServiceClose) *close;
    __typeof__(IOConnectCallStructMethod) *callStructMethod;
    __typeof__(IOObjectRelease) *release;
} iokit;

enum SensorKind { Accel, Gyro, Als, Prox, SensorCount };
enum BridgeStage { Init, WaitingBKHID, Attaching, Running, HIDMissing, AttachFailed };
enum { HIDAccel = 13, HIDGyro = 20, HIDAls = 12, HIDProx = 14 };
typedef struct {
    enum SensorKind kind;
    CFMutableDictionaryRef props;
    HIDService service;
    bool opened;
    uint32_t reportInterval;
} SensorService;

static const char rawOrientationName[] = "com.apple.backboardd.rawOrientation";
static const char effectiveOrientationName[] = "com.apple.backboardd.orientation";
static const char statusCacheDir[] = "/var/mobile/Library/Caches/com.apple.backboardd";
static const char statusCachePath[] = "/var/mobile/Library/Caches/com.apple.backboardd/xuanyuan_sensors_bridge.json";
static const char statusTmpPath[] = "/var/tmp/xuanyuan_sensors_bridge.json";

static SensorService services[SensorCount];
static dispatch_queue_t callbackQueue, workQueue;
static enum BridgeStage stage = Init;
static uint32_t symMask;
static unsigned attachAttempts;
static int clientType, sampleErrno, ctlErrno;
static io_connect_t sensorConn;
static kern_return_t ioOpenRc, ioSampleRc, ioCtlRc;
static bool sampleViaIOKit;
static bool bkhidReady, sampleErrorLogged;
static bool ready, dirty;
static bool fusionNeedsGyro;
static uint8_t orientLast, previousOverrides;
static const char *orientVia = "none";
static uint32_t accelLastCount, gyroLastCount;
static uint32_t alsLastMlux, proxMode, proxMaxMode;
static bool alsContinuous;
static uint64_t alsLastTime, statusLastTime;
static uint64_t orientDispatches, alsDispatches, proxModeChanges, proxNearDispatches, proxFarDispatches;
static uint64_t rawOrientation, effectiveOrientation;
static bool proxSent, proxLastNear;

// ALS diagnostics are updated and read on workQueue once callbacks are active.
static uint64_t alsCopyEvents;
static NSMutableArray<NSString *> *alsPropKeys;

// The CoreBrightness hook publishes these diagnostics to the status writer.
static bool cbABHooked;
static uint32_t cbABAlsMapped;
static uint32_t cbABFactorSynced;
static int32_t cbABSyncedFactorMilli;
static uint32_t cbABStatusSynced;
static const uint8_t *cbABAabcPtr;
static bool cbABAabcSeen;
static int32_t cbABAabcState, cbABAabcFactorMilli, cbABAabcActive, cbABAabcEnabled, cbABAabcFlag178, cbABAabcLockAB;
static int32_t cbABAabcDFMilli, cbABAabcALSCount, cbABAabcESensorMilli, cbABAabcETrustedMilli;
static int32_t cbABAabcLTargetMilli, cbABAabcLCurrentMilli;
static uint8_t cbABAabcRamp;
static bool cbABSyncTxDisabled;
static uint8_t cbABDispSyncTx;
static int32_t cbABDispVirtual, cbABDispLogicalMilli, cbABDispTimerHzMilli;
static bool cbABDispSeen;
static uint64_t sensorsKernelRegID;
static uint32_t cbABAlsMappedWritten, cbABFactorSyncedWritten, cbABStatusSyncedWritten;

// CopyEvent readers take only this short lock. HID property callbacks use their
// own queue and share no lock with polling, service registration, or sysctls.
static os_unfair_lock sampleLock = OS_UNFAIR_LOCK_INIT;
static XuanyuanSensorSample latestSample;

// Startup and then workQueue own the connection and transport diagnostics.
static bool ensureSensorClient(void) {
    if (sensorConn) return true;

    kern_return_t rc = kIOReturnUnsupported;
    if (iokit.matching && iokit.getMatchingService && iokit.open && iokit.close &&
        iokit.callStructMethod && iokit.release) {
        CFMutableDictionaryRef match = iokit.matching("XuanyuanSensorsService");
        io_service_t service = match ? iokit.getMatchingService(MACH_PORT_NULL, match) : MACH_PORT_NULL;
        rc = kIOReturnNotFound;
        if (service) {
            io_connect_t conn = MACH_PORT_NULL;
            rc = iokit.open(service, mach_task_self(), 0, &conn);
            iokit.release(service);
            if (rc == KERN_SUCCESS) sensorConn = conn;
        }
    }
    if (ioOpenRc != rc) {
        ioOpenRc = rc;
        dirty = true;
    }
    static bool openedLogged, openErrorLogged;
    if (sensorConn && !openedLogged) {
        openedLogged = true;
        NSLog(@"[UniXNU sensors] opened XuanyuanSensorsService");
    } else if (!sensorConn && !openErrorLogged) {
        openErrorLogged = true;
        NSLog(@"[UniXNU sensors] XuanyuanSensorsService open rc=0x%x", (unsigned)rc);
    }
    return sensorConn != MACH_PORT_NULL;
}

static kern_return_t callSensorClient(uint32_t selector, const void *input, size_t inputSize,
                                     void *output, size_t *outputSize) {
    const kern_return_t rc = iokit.callStructMethod(sensorConn, selector, input, inputSize, output, outputSize);
    if (rc == MACH_SEND_INVALID_DEST || rc == kIOReturnIPCError) {
        iokit.close(sensorConn);
        sensorConn = MACH_PORT_NULL;
    }
    return rc;
}

static bool readSensorSample(XuanyuanSensorSample *sample) {
    size_t size = sizeof(*sample);
    const bool viaIOKit = ensureSensorClient();
    int error = 0;
    kern_return_t rc = KERN_SUCCESS;
    if (viaIOKit) {
        rc = callSensorClient(XuanyuanSensorsMethodGetSample, NULL, 0, sample, &size);
        if (ioSampleRc != rc) {
            ioSampleRc = rc;
            dirty = true;
        }
    } else if (sysctlbyname("kern.xuanyuan_sensor_sample", sample, &size, NULL, 0) != 0) {
        error = errno;
    }
    if (sampleViaIOKit != viaIOKit || sampleErrno != error) {
        sampleViaIOKit = viaIOKit;
        sampleErrno = error;
        dirty = true;
    }
    if ((rc || error) && !sampleErrorLogged) {
        sampleErrorLogged = true;
        NSLog(@"[UniXNU sensors] sample io_rc=0x%x errno=%d", (unsigned)rc, error);
    }
    return !rc && !error && size == sizeof(*sample) && sample->version == 1;
}

static XuanyuanSensorSample copySensorSample(void) {
    os_unfair_lock_lock(&sampleLock);
    XuanyuanSensorSample sample = latestSample;
    os_unfair_lock_unlock(&sampleLock);
    return sample;
}

static void cacheSensorSample(XuanyuanSensorSample sample) {
    os_unfair_lock_lock(&sampleLock);
    latestSample = sample;
    os_unfair_lock_unlock(&sampleLock);
}

static void sensorControl(const char *command) {
    if (fusionNeedsGyro && !strcmp(command, "gyro=0")) return;
    const size_t size = strlen(command) + 1;
    int error = 0;
    kern_return_t rc = KERN_SUCCESS;
    if (ensureSensorClient()) {
        rc = callSensorClient(XuanyuanSensorsMethodControl, command, size, NULL, NULL);
        if (ioCtlRc != rc) {
            ioCtlRc = rc;
            dirty = true;
            if (rc) NSLog(@"[UniXNU sensors] %s failed io_rc=0x%x", command, (unsigned)rc);
        }
    } else if (sysctlbyname("kern.xuanyuan_sensor_ctl", NULL, NULL, (void *)command, size) != 0) {
        error = errno;
    }
    if (ctlErrno != error) {
        ctlErrno = error;
        dirty = true;
        if (error) NSLog(@"[UniXNU sensors] %s failed errno=%d", command, error);
    }
}

static bool ensureIOKitSymbols(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *ioKit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
        if (ioKit) {
            iokit.matching = dlsym(ioKit, "IOServiceMatching");
            iokit.getMatchingService = dlsym(ioKit, "IOServiceGetMatchingService");
            iokit.registryIDMatching = dlsym(ioKit, "IORegistryEntryIDMatching");
            iokit.getRegistryEntryID = dlsym(ioKit, "IORegistryEntryGetRegistryEntryID");
            iokit.open = dlsym(ioKit, "IOServiceOpen");
            iokit.close = dlsym(ioKit, "IOServiceClose");
            iokit.callStructMethod = dlsym(ioKit, "IOConnectCallStructMethod");
            iokit.release = dlsym(ioKit, "IOObjectRelease");
        }
#define RESOLVE(bit, field, name) do { \
    hid.field = dlsym(RTLD_DEFAULT, name); \
    if (!hid.field && ioKit) hid.field = dlsym(ioKit, name); \
    if (hid.field) symMask |= 1u << (bit); \
} while (0)
        RESOLVE(0, createClient, "IOHIDEventSystemClientCreateWithType");
        RESOLVE(1, schedule, "IOHIDEventSystemClientScheduleWithDispatchQueue");
        RESOLVE(2, createService, "IOHIDVirtualServiceClientCreateWithCallbacks");
        RESOLVE(3, removeService, "IOHIDVirtualServiceClientRemove");
        RESOLVE(4, sendEvent, "IOHIDVirtualServiceClientDispatchEvent");
        RESOLVE(5, accel, "IOHIDEventCreateAccelerometerEvent");
        RESOLVE(6, gyro, "IOHIDEventCreateGyroEvent");
        RESOLVE(7, orientation, "IOHIDEventCreateDeviceOrientationEventWithUsage");
        RESOLVE(8, als, "IOHIDEventCreateAmbientLightSensorEvent");
        RESOLVE(9, setFloat, "IOHIDEventSetFloatValue");
        RESOLVE(10, setInt, "IOHIDEventSetIntegerValue");
        RESOLVE(11, proximity, "IOHIDEventCreateProximtyEvent");
        if (!hid.proximity) RESOLVE(11, proximity, "IOHIDEventCreateProximityEvent");
        RESOLVE(12, conformsTo, "IOHIDServiceClientConformsTo");
        RESOLVE(13, getRegistryID, "IOHIDServiceClientGetRegistryID");
        RESOLVE(14, compass, "IOHIDEventCreateCompassEvent");
        RESOLVE(15, pressure, "IOHIDEventCreateAtmosphericPressureEvent");
        RESOLVE(16, vendor, "IOHIDEventCreateVendorDefinedEvent");
#undef RESOLVE
        NSLog(@"[UniXNU sensors] resolved sym_mask=0x%03x", symMask);
    });
    return hid.createClient && hid.schedule && hid.createService && hid.sendEvent;
}

static uint64_t lookupXuanyuanSensorsRegistryID(void) {
    if (!iokit.matching || !iokit.getMatchingService || !iokit.getRegistryEntryID || !iokit.release) return 0;
    CFMutableDictionaryRef match = iokit.matching("XuanyuanSensorsService");
    io_service_t service = match ? iokit.getMatchingService(MACH_PORT_NULL, match) : MACH_PORT_NULL;
    if (!service) return 0;
    uint64_t regID = 0;
    const kern_return_t rc = iokit.getRegistryEntryID(service, &regID);
    iokit.release(service);
    return rc == KERN_SUCCESS ? regID : 0;
}

static Ivar findObjectIvar(Class cls, const char *name) {
    Ivar ivar = class_getInstanceVariable(cls, name);
    const char *type = ivar ? ivar_getTypeEncoding(ivar) : NULL;
    return type && type[0] == '@' ? ivar : NULL;
}

@protocol XuanyuanCBModule <NSObject>
@optional
- (id)copyPropertyForKey:(NSString *)key;
- (BOOL)setProperty:(id)property forKey:(NSString *)key;
@end

static BOOL (*origAddHIDServiceClient)(id, SEL, HIDService);

static int32_t coreBrightnessMilli(float value) {
    const double milli = round((double)value * 1000.0);
    if (!isfinite(milli) || milli < INT32_MIN || milli > INT32_MAX) return 0;
    return (int32_t)milli;
}

static void snapshotCoreBrightnessAabcFromPtr(const uint8_t *aabc) {
    int32_t state, active, enabled, flag178, lockAB, alsCount;
    float df, factor, eSensor, eTrusted, lTarget, lCurrent;
    uint8_t ramp;
    memcpy(&state, aabc + 0xc8, sizeof(state));
    memcpy(&df, aabc + 0x15c, sizeof(df));
    memcpy(&factor, aabc + 0x160, sizeof(factor));
    memcpy(&active, aabc + 0x170, sizeof(active));
    memcpy(&enabled, aabc + 0x174, sizeof(enabled));
    memcpy(&flag178, aabc + 0x178, sizeof(flag178));
    memcpy(&eSensor, aabc + 0x198, sizeof(eSensor));
    memcpy(&eTrusted, aabc + 0x19c, sizeof(eTrusted));
    memcpy(&alsCount, aabc + 0x208, sizeof(alsCount));
    memcpy(&lTarget, aabc + 0x21c, sizeof(lTarget));
    memcpy(&lCurrent, aabc + 0x220, sizeof(lCurrent));
    memcpy(&ramp, aabc + 0x228, sizeof(ramp));
    memcpy(&lockAB, aabc + 0x410, sizeof(lockAB));

    __atomic_store_n(&cbABAabcState, state, __ATOMIC_RELAXED);
    __atomic_store_n(&cbABAabcFactorMilli, coreBrightnessMilli(factor), __ATOMIC_RELAXED);
    __atomic_store_n(&cbABAabcActive, active, __ATOMIC_RELAXED);
    __atomic_store_n(&cbABAabcEnabled, enabled, __ATOMIC_RELAXED);
    __atomic_store_n(&cbABAabcFlag178, flag178, __ATOMIC_RELAXED);
    __atomic_store_n(&cbABAabcLockAB, lockAB, __ATOMIC_RELAXED);
    __atomic_store_n(&cbABAabcDFMilli, coreBrightnessMilli(df), __ATOMIC_RELAXED);
    __atomic_store_n(&cbABAabcALSCount, alsCount, __ATOMIC_RELAXED);
    __atomic_store_n(&cbABAabcESensorMilli, coreBrightnessMilli(eSensor), __ATOMIC_RELAXED);
    __atomic_store_n(&cbABAabcETrustedMilli, coreBrightnessMilli(eTrusted), __ATOMIC_RELAXED);
    __atomic_store_n(&cbABAabcLTargetMilli, coreBrightnessMilli(lTarget), __ATOMIC_RELAXED);
    __atomic_store_n(&cbABAabcLCurrentMilli, coreBrightnessMilli(lCurrent), __ATOMIC_RELAXED);
    __atomic_store_n(&cbABAabcRamp, ramp, __ATOMIC_RELAXED);
    __atomic_store_n(&cbABAabcSeen, true, __ATOMIC_RELAXED);

    const uint8_t *disp = NULL;
    memcpy(&disp, aabc + 0xf0, sizeof(disp));
    if (disp != NULL) {
        uint8_t syncTx;
        int32_t useVirtual;
        float logicalNits, timerHz;
        memcpy(&syncTx, disp + 0x159, sizeof(syncTx));
        memcpy(&useVirtual, disp + 0x20, sizeof(useVirtual));
        memcpy(&logicalNits, disp + 0x550, sizeof(logicalNits));
        memcpy(&timerHz, disp + 0x3128, sizeof(timerHz));
        __atomic_store_n(&cbABDispSyncTx, syncTx, __ATOMIC_RELAXED);
        __atomic_store_n(&cbABDispVirtual, useVirtual, __ATOMIC_RELAXED);
        __atomic_store_n(&cbABDispLogicalMilli, coreBrightnessMilli(logicalNits), __ATOMIC_RELAXED);
        __atomic_store_n(&cbABDispTimerHzMilli, coreBrightnessMilli(timerHz), __ATOMIC_RELAXED);
        __atomic_store_n(&cbABDispSeen, true, __ATOMIC_RELAXED);
    }
}

static BOOL hookedAddHIDServiceClient(id self, SEL cmd, HIDService service) {
    ensureIOKitSymbols();
    if (!service || !hid.conformsTo || !hid.getRegistryID || !hid.conformsTo(service, 0xFF00, 4) ||
        !iokit.registryIDMatching || !iokit.getMatchingService || !iokit.release)
        return origAddHIDServiceClient(self, cmd, service);

    // On 24B119, IOHIDServiceClientGetRegistryID loads the CFNumber from this slot.
    CFTypeRef current = hid.getRegistryID(service);
    CFTypeRef *slot = (CFTypeRef *)((uintptr_t)service + 0x10);
    int64_t rawID = 0;
    if (!current || *slot != current || CFGetTypeID(current) != CFNumberGetTypeID() ||
        !CFNumberGetValue(current, kCFNumberSInt64Type, &rawID))
        return origAddHIDServiceClient(self, cmd, service);

    CFMutableDictionaryRef match = iokit.registryIDMatching((uint64_t)rawID);
    if (!match) return origAddHIDServiceClient(self, cmd, service);
    io_service_t existing = iokit.getMatchingService(MACH_PORT_NULL, match);
    if (existing) {
        iokit.release(existing);
        return origAddHIDServiceClient(self, cmd, service);
    }

    const uint64_t kernelRegID = lookupXuanyuanSensorsRegistryID();
    if (!kernelRegID || *slot != current) return origAddHIDServiceClient(self, cmd, service);

    __attribute__((objc_precise_lifetime)) NSNumber *kernelNum = @(kernelRegID);
    NSLog(@"[UniXNU sensors] CBABModuleiOS mapped virtual ALS -> kernel regID=0x%llx",
          (unsigned long long)kernelRegID);
    CFTypeRef saved = *slot;
    BOOL added;
    @try {
        *slot = (__bridge CFTypeRef)kernelNum;
        __atomic_store_n(&sensorsKernelRegID, kernelRegID, __ATOMIC_RELAXED);
        __atomic_add_fetch(&cbABAlsMapped, 1, __ATOMIC_RELEASE);
        added = origAddHIDServiceClient(self, cmd, service);
    } @finally {
        *slot = saved;
    }

    if (added && [self respondsToSelector:@selector(setProperty:forKey:)]) {
        Ivar displayIvar = findObjectIvar(object_getClass(self), "_display");
        id display = displayIvar ? object_getIvar(self, displayIvar) : nil;
        if ([display respondsToSelector:@selector(setProperty:forKey:)]) {
            const BOOL disabled = [(id<XuanyuanCBModule>)display setProperty:@NO forKey:@"DisplaySyncBrightnessTransactions"];
            __atomic_store_n(&cbABSyncTxDisabled, disabled, __ATOMIC_RELAXED);
            NSLog(@"[UniXNU sensors] CBABModuleiOS DisplaySyncBrightnessTransactions=NO ok=%d", (int)disabled);
        }
        id factor = nil, autoEnabled = nil;
        if ([display respondsToSelector:@selector(copyPropertyForKey:)]) {
            factor = [(id<XuanyuanCBModule>)display copyPropertyForKey:@"DisplayBrightnessFactor"];
            autoEnabled = [(id<XuanyuanCBModule>)display copyPropertyForKey:@"DisplayBrightnessAuto"];
        }
        if (!factor) factor = @(1.0f);
        if ([factor isKindOfClass:[NSNumber class]] && [factor floatValue] > 0.0f) {
            [(id<XuanyuanCBModule>)self setProperty:factor forKey:@"DisplayBrightnessFactor"];
            __atomic_store_n(&cbABSyncedFactorMilli, (int32_t)([factor floatValue] * 1000.0f + 0.5f),
                             __ATOMIC_RELAXED);
            __atomic_add_fetch(&cbABFactorSynced, 1, __ATOMIC_RELEASE);
            NSLog(@"[UniXNU sensors] CBABModuleiOS synced DisplayBrightnessFactor=%.3f", [factor floatValue]);
        }
        if (![autoEnabled isKindOfClass:[NSNumber class]]) autoEnabled = @YES;
        [(id<XuanyuanCBModule>)self setProperty:autoEnabled forKey:@"DisplayBrightnessAuto"];
        [(id<XuanyuanCBModule>)self setProperty:@NO forKey:@"ALSLockScreenAutoBrightness"];
        [(id<XuanyuanCBModule>)self setProperty:@{@"DisplayAutoBrightnessActive": @YES,
                                                  @"DisplayAutoBrightnessDelay": @(0.0f)}
                                        forKey:@"DisplayAutoBrightnessStatus"];
        Ivar aabcIvar = class_getInstanceVariable(object_getClass(self), "_AABC");
        const char *type = aabcIvar ? ivar_getTypeEncoding(aabcIvar) : NULL;
        if (type && type[0] == '^') {
            const uint8_t *module = (__bridge const void *)self;
            const uint8_t *aabc = NULL;
            memcpy(&aabc, module + ivar_getOffset(aabcIvar), sizeof(aabc));
            if (aabc) {
                snapshotCoreBrightnessAabcFromPtr(aabc);
                __atomic_store_n(&cbABAabcPtr, aabc, __ATOMIC_RELEASE);
            }
        }
        __atomic_add_fetch(&cbABStatusSynced, 1, __ATOMIC_RELEASE);
    }
    return added;
}

static void installCoreBrightnessALSHook(void) {
    Class cls = objc_getClass("CBABModuleiOS");
    Method method = class_getInstanceMethod(cls, sel_registerName("addHIDServiceClient:"));
    if (!method || method_getNumberOfArguments(method) != 3) return;
    char resultType[8];
    method_getReturnType(method, resultType, sizeof(resultType));
    if (strcmp(resultType, "B") && strcmp(resultType, "c")) return;

    origAddHIDServiceClient = (BOOL (*)(id, SEL, HIDService))method_getImplementation(method);
    method_setImplementation(method, (IMP)hookedAddHIDServiceClient);
    __atomic_store_n(&cbABHooked, true, __ATOMIC_RELAXED);
}

static HIDEvent makeEvent(enum SensorKind kind, const XuanyuanSensorSample *sample, uint64_t ts) {
    HIDEvent event = NULL;
    switch (kind) {
        case Accel:
            if (!hid.accel) break;
            event = hid.accel(NULL, ts, -(double)sample->accel_mg[0] / 1000.0,
                              -(double)sample->accel_mg[1] / 1000.0, -(double)sample->accel_mg[2] / 1000.0, 0);
            break;
        case Gyro:
            if (!hid.gyro) break;
            event = hid.gyro(NULL, ts, sample->gyro_mrads[0] / 1000.0,
                             sample->gyro_mrads[1] / 1000.0, sample->gyro_mrads[2] / 1000.0, 0);
            break;
        case Als: {
            if (!hid.als) break;
            const float lux = (float)sample->als_mlux / 1000.0f;
            const uint32_t level = sample->als_mlux / 1000;
            event = hid.als(NULL, ts, level, level, level, level, level, 0);
            if (event) {
                if (hid.setFloat) hid.setFloat(event, 0xC000B, lux);
                if (hid.setInt) hid.setInt(event, 0xC0000, level);
            }
            break;
        }
        case Prox:
            if (hid.proximity) event = hid.proximity(NULL, ts, sample->prox_near ? 0x0040u : 0u, 0);
            break;
        case SensorCount:
            break;
    }
    if (event && hid.setInt) hid.setInt(event, 0x0004, 1);  // kIOHIDEventFieldIsBuiltIn
    return event;
}

static bool sendEvent(enum SensorKind kind, HIDEvent event) {
    if (!event) return false;
    HIDService service = services[kind].service;
    bool sent = service && hid.sendEvent(service, event);
    CFRelease(event);
    return sent;
}

static void dispatchProx(bool near, uint64_t ts) {
    const XuanyuanSensorSample state = {.prox_near = near};
    if (!sendEvent(Prox, makeEvent(Prox, &state, ts))) return;
    if (!proxSent) NSLog(@"[UniXNU sensors] first prox dispatch near=%d", near);
    proxSent = true;
    proxLastNear = near;
    if (near) ++proxNearDispatches;
    else ++proxFarDispatches;
    dirty = true;
}

static uint32_t propertyNumber(CFTypeRef value) {
    if (!value) return 0;
    if (CFGetTypeID(value) == CFBooleanGetTypeID()) return CFBooleanGetValue(value);
    int64_t number;
    if (CFGetTypeID(value) != CFNumberGetTypeID() ||
        !CFNumberGetValue(value, kCFNumberSInt64Type, &number) || number < 0 || number > UINT32_MAX)
        return 0;
    return (uint32_t)number;
}

static void setOpened(SensorService *sensor, bool opened) {
    if (sensor->opened == opened) return;
    sensor->opened = opened;
    dirty = true;
}

static void setDetectionMode(SensorService *sensor, uint32_t mode) {
    setOpened(sensor, sensor->opened || mode != 0);
    if (proxMode != mode) {
        NSLog(@"[UniXNU sensors] DetectionMode %u -> %u", proxMode, mode);
        proxMode = mode;
        if (mode > proxMaxMode) proxMaxMode = mode;
        ++proxModeChanges;
        dirty = true;
    }
    sensorControl(mode == 2 ? "prox=2" : mode == 3 ? "prox=1" : "prox=0");
    if (mode == 2) {
        XuanyuanSensorSample sample;
        if (!readSensorSample(&sample)) sample = copySensorSample();
        dispatchProx(sample.prox_valid && sample.prox_near, mach_absolute_time());
    } else if (mode < 2) {
        dispatchProx(false, mach_absolute_time());
    }
}

static Boolean setProperty(__unused void *target, void *context, __unused HIDService service,
                           CFStringRef key, CFTypeRef value) {
    SensorService *sensor = context;
    if (!sensor || !key || CFGetTypeID(key) != CFStringGetTypeID()) return false;
    const bool als = sensor->kind == Als;
    if (als) {
        NSString *propertyKey = [(__bridge NSString *)key copy];
        dispatch_async(workQueue, ^{
            if (alsPropKeys.count >= 12 || [alsPropKeys containsObject:propertyKey]) return;
            if (!alsPropKeys) alsPropKeys = [NSMutableArray arrayWithCapacity:12];
            [alsPropKeys addObject:propertyKey];
            dirty = true;
        });
    }
    if (!sensor->props) return false;
    const bool interval = CFEqual(key, CFSTR("ReportInterval")) || CFEqual(key, CFSTR("ReportIntervalUS")) ||
                          CFEqual(key, CFSTR("SensorPropertyReportInterval"));
    const bool batch = CFEqual(key, CFSTR("BatchInterval"));
    const bool opened = CFEqual(key, CFSTR("DeviceOpenedByEventSystem"));
    const bool continuousMode = als && CFEqual(key, CFSTR("IOHIDALSContinuousMode"));
    const bool alsProperty = als && (continuousMode || CFEqual(key, CFSTR("ALSIntegrationMode")) ||
                                    CFEqual(key, CFSTR("IOHIDBacklightLevel")));
    const bool mode = sensor->kind == Prox &&
                      (CFEqual(key, CFSTR("DetectionMode")) || CFEqual(key, CFSTR("ProximityDetectionMode")) ||
                       CFEqual(key, CFSTR("ProxDetectionMode")));
    if (!interval && !batch && !opened && !mode && !alsProperty) return false;

    const uint32_t number = propertyNumber(value);
    if (value) CFDictionarySetValue(sensor->props, key, value);
    else CFDictionaryRemoveValue(sensor->props, key);
    if (mode || interval || batch) {
        // Normalize aliases and preserve a readable canonical value on reset.
        CFStringRef canonical = mode ? CFSTR("DetectionMode") :
                                batch ? CFSTR("BatchInterval") : CFSTR("ReportInterval");
        CFNumberRef normalized = CFNumberCreate(NULL, kCFNumberSInt64Type, &(int64_t){number});
        if (normalized) {
            CFDictionarySetValue(sensor->props, canonical, normalized);
            CFRelease(normalized);
        }
    }
    if (mode || interval || opened || continuousMode) dispatch_async(workQueue, ^{
        if (mode) {
            setDetectionMode(sensor, number <= 3 ? number : 0);
        } else if (interval) {
            if (sensor->kind == Als && sensor->reportInterval != number) dirty = true;
            sensor->reportInterval = number;
            if (number) setOpened(sensor, true);
            if (sensor->kind == Gyro) sensorControl(number ? "gyro=1" : "gyro=0");
        } else if (continuousMode) {
            const bool continuous = number != 0;
            if (alsContinuous != continuous) {
                alsContinuous = continuous;
                dirty = true;
            }
        } else {
            setOpened(sensor, number != 0);
        }
    });
    return true;
}

static CFTypeRef copyProperty(__unused void *target, void *context, __unused HIDService service, CFStringRef key) {
    const SensorService *sensor = context;
    CFTypeRef value = sensor->props ? CFDictionaryGetValue(sensor->props, key) : NULL;
    return value ? CFRetain(value) : NULL;
}

static HIDEvent copyEvent(__unused void *target, void *context, __unused HIDService service,
                          uint32_t type, __unused HIDEvent matching, __unused uint32_t options) {
    SensorService *sensor = context;
    static const uint32_t eventTypes[] = {HIDAccel, HIDGyro, HIDAls, HIDProx};
    const bool matches = type == eventTypes[sensor->kind];
    if (sensor->kind == Als) dispatch_async(workQueue, ^{
        ++alsCopyEvents;
        dirty = true;
        if (matches) setOpened(sensor, true);
    });
    if (!matches) return NULL;
    XuanyuanSensorSample sample = copySensorSample();
    const uint64_t ts = sensor->kind == Als || !sample.timestamp_abs ? mach_absolute_time() : sample.timestamp_abs;
    return makeEvent(sensor->kind, &sample, ts);
}

static void serviceNotification(__unused void *target, __unused void *context, __unused HIDService service,
                                __unused uint32_t type, __unused CFDictionaryRef properties) {
    // Open and close are reported through DeviceOpenedByEventSystem.
}

static const HIDCallbacks callbacks = {
    .version = 2,
    .notification = serviceNotification,
    .setProperty = setProperty,
    .copyProperty = copyProperty,
    .copyEvent = copyEvent,
};

static CFMutableDictionaryRef makeProperties(enum SensorKind kind) {
    static const uint32_t usages[] = {3, 9, 4, 8};
    NSArray *products = @[@"Xuanyuan Accelerometer", @"Xuanyuan Gyroscope",
                          @"Xuanyuan Ambient Light Sensor", @"Xuanyuan Proximity Sensor"];
    NSNumber *page = @0xFF00, *usage = @(usages[kind]);
    NSDictionary *props = @{
        @"DeviceUsagePairs": @[@{@"DeviceUsagePage": page, @"DeviceUsage": usage}],
        @"PrimaryUsagePage": page, @"PrimaryUsage": usage, @"DeviceUsagePage": page, @"DeviceUsage": usage,
        @"Built-In": @YES, @"Transport": @"SSC", @"Manufacturer": @"Xuanyuan", @"Product": products[kind],
        @"VendorID": @0, @"ProductID": @0, @"ReportInterval": @0, @"BatchInterval": @0,
    };
    CFMutableDictionaryRef result = CFDictionaryCreateMutableCopy(NULL, 0, (__bridge CFDictionaryRef)props);
    if (!result) return NULL;
    if (kind == Als || kind == Prox) {
        const int32_t one = 1;
        CFNumberRef placement = CFNumberCreate(NULL, kCFNumberSInt32Type, &one);
        if (!placement) {
            CFRelease(result);
            return NULL;
        }
        CFDictionarySetValue(result, CFSTR("Placement"), placement);
        if (kind == Als) {
            CFDictionarySetValue(result, CFSTR("Orientation"), placement);
            CFDictionarySetValue(result, CFSTR("supports-float-lux"), placement);
        }
        CFRelease(placement);
    }
    if (kind == Als) CFDictionarySetValue(result, CFSTR("ColorSupport"), kCFBooleanFalse);
    if (kind == Prox) {
        CFDictionarySetValue(result, CFSTR("NeedsHostState"), kCFBooleanFalse);
        CFDictionarySetValue(result, CFSTR("DetectionMode"), (__bridge CFNumberRef)@0);
    }
    return result;
}

static void attachWave73Services(HIDClient client);

static uint32_t attachSensors(void) {
    static const int types[] = {2, 3};  // simple, rate-controlled
    static HIDClient clients[sizeof(types) / sizeof(types[0])];
    for (unsigned index = 0; index < sizeof(types) / sizeof(types[0]); ++index) {
        if (clientType && clientType != types[index]) continue;
        HIDClient client = clients[index];
        if (!client) {
            client = clients[index] = hid.createClient(NULL, types[index], NULL);
            if (!client) continue;
            hid.schedule(client, callbackQueue);
        }
        uint32_t added = 0;
        for (unsigned i = 0; i < SensorCount; ++i) {
            SensorService *sensor = &services[i];
            if (sensor->service) continue;
            if (!sensor->props) sensor->props = makeProperties(sensor->kind);
            if (!sensor->props) continue;
            // IOKit may request properties as soon as each service is created.
            sensor->service = hid.createService(client, sensor->props, &callbacks, NULL, sensor);
            if (sensor->service) added |= 1u << i;
        }
        if (added) clientType = types[index];
        if (clientType) {
            attachWave73Services(client);
            return added;
        }
    }
    return 0;
}

static void updateAttachments(uint64_t now) {
    static uint64_t retryAt, openDeadline;
    static uint32_t attached, awaitingOpen;
    const uint32_t all = (1u << SensorCount) - 1;
    // Yield to the work queue between polls so it can apply the open callbacks.
    if (awaitingOpen) {
        for (unsigned i = 0; i < SensorCount; ++i) {
            if (services[i].opened) awaitingOpen &= ~(1u << i);
        }
        if (awaitingOpen && now < openDeadline) return;
        awaitingOpen = 0;
    }
    if (attached == all || attachAttempts == 30) {
        stage = attached == all ? Running : AttachFailed;
        dirty = true;
        NSLog(@"[UniXNU sensors] attach result=%s client_type=%d attempts=%u service_mask=0x%x",
              attached == all ? "running" : "attach_failed", clientType, attachAttempts, attached);
        return;
    }
    if (now < retryAt) return;
    ++attachAttempts;
    awaitingOpen = attachSensors();
    attached |= awaitingOpen;
    openDeadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 500 * NSEC_PER_MSEC;
    retryAt = now + NSEC_PER_SEC;
    dirty = true;
}

static id sharedInstance(const char *className) {
    Class cls = objc_getClass(className);
    SEL selector = sel_registerName("sharedInstance");
    return [cls respondsToSelector:selector] ? ((id (*)(id, SEL))objc_msgSend)(cls, selector) : nil;
}

static bool waitForBKHID(uint64_t start) {
    const uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 90 * NSEC_PER_SEC;
    do {
        @autoreleasepool {
            if (sharedInstance("BKHIDSystemInterface")) {
                const unsigned elapsed = (unsigned)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / NSEC_PER_SEC);
                NSLog(@"[UniXNU sensors] BKHIDSystemInterface ready after %us", elapsed);
                return true;
            }
        }
        usleep(500000);
    } while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < deadline);
    NSLog(@"[UniXNU sensors] BKHIDSystemInterface unavailable after 90s of polling");
    return false;
}

static bool dispatchOrientation(uint8_t orientation, uint64_t ts) {
    id interface = sharedInstance("BKHIDSystemInterface");
    SEL received = sel_registerName("hidSystem:receivedUpdatedDeviceOrientation:");
    if ([interface respondsToSelector:received]) {
        SEL system = sel_registerName("system");
        id hidSystem = [interface respondsToSelector:system] ? ((id (*)(id, SEL))objc_msgSend)(interface, system) : nil;
        ((void (*)(id, SEL, id, NSInteger))objc_msgSend)(interface, received, hidSystem, orientation);
        orientVia = "BKHIDSystemInterface";
        return true;
    }
    // Apple sensor HID orientation usages are 0x65 (portrait) through 0x6a (face down).
    if (!hid.orientation) return false;
    HIDEvent event = hid.orientation(NULL, ts, 0x64u + orientation, 0);
    if (event && hid.setInt) hid.setInt(event, 0x0004, 1);
    if (!sendEvent(Accel, event)) return false;
    orientVia = "IOHIDVirtualService";
    return true;
}

static bool writeStatusAtPath(NSMutableDictionary *status, const char *path) {
    status[@"status_path"] = @(path);
    NSData *json = [NSJSONSerialization dataWithJSONObject:status options:NSJSONWritingSortedKeys error:NULL];
    if (!json) return false;
    char temp[PATH_MAX];
    const int length = snprintf(temp, sizeof(temp), "%s.XXXXXX", path);
    if (length < 0 || (size_t)length >= sizeof(temp)) return false;
    int fd = mkstemp(temp);
    if (fd < 0) return false;
    FILE *stream = fdopen(fd, "wb");
    bool ok = false;
    if (stream) {
        ok = fchmod(fd, 0644) == 0 && fwrite(json.bytes, 1, json.length, stream) == json.length;
        ok = fclose(stream) == 0 && ok;
    } else {
        close(fd);
    }
    if (ok && rename(temp, path) == 0) return true;
    unlink(temp);
    return false;
}


enum Wave73Kind { Mag, Fusion, Barometer, Wave73Count };
enum Wave73Property { ReportPeriod, BatchPeriod, DeviceOpen, Reporting, Power };

typedef struct {
    enum Wave73Kind kind;
    HIDService service;
    CFMutableDictionaryRef props;
    bool opened, hasDeviceOpen, deviceOpen, reporting, powered;
    bool reportingRequested, powerRequested;
    uint32_t reportInterval, batchInterval;
    uint64_t lastEvent, batchStart, dispatches;
    HIDEvent latest;
    HIDEvent pending[32];
    unsigned pendingCount;
} Wave73Service;

static Wave73Service wave73[Wave73Count];
static HIDClient wave73Client;
static uint64_t wave73AttachAt;
static os_unfair_lock wave73EventLock = OS_UNFAIR_LOCK_INIT;
static double magLastUT[3], baroLastKPa;
static uint32_t magLastCount, baroLastCount, baroSequence;
static uint32_t fusionAccelCount, fusionGyroCount;
static uint64_t fusionTime;
static double q[4] = {0, 0, 0, 1};

typedef struct __attribute__((packed)) {
    uint8_t type;
    uint16_t status;
    uint8_t pad0;
    uint64_t client_id;
    float qx, qy, qz, qw;
    float rx, ry, rz;
    float ax, ay, az;
} Wave73MotionPacket;
_Static_assert(sizeof(Wave73MotionPacket) == 52, "SPU Type 3 motion payload");
_Static_assert(offsetof(Wave73MotionPacket, qx) == 12, "SPU quaternion offset");

static bool readWave73Sample(XuanyuanSensorSampleV2 *sample, bool *hasV2) {
    *hasV2 = false;
    if (ensureSensorClient()) {
        size_t size = sizeof(*sample);
        const kern_return_t rc = callSensorClient(XuanyuanSensorsMethodGetSampleV2, NULL, 0, sample, &size);
        if (!rc && size == sizeof(*sample) && sample->base.version == 1) {
            if (!sampleViaIOKit || sampleErrno || ioSampleRc) dirty = true;
            sampleViaIOKit = true;
            sampleErrno = ioSampleRc = 0;
            *hasV2 = true;
            return true;
        }
    }
    return readSensorSample(&sample->base);
}

static void flushWave73Batch(Wave73Service *sensor, bool deliver) {
    for (unsigned i = 0; i < sensor->pendingCount; ++i) {
        HIDEvent event = sensor->pending[i];
        if (deliver && sensor->service && hid.sendEvent(sensor->service, event)) {
            ++sensor->dispatches;
            dirty = true;
        }
        CFRelease(event);
    }
    sensor->pendingCount = 0;
    sensor->batchStart = 0;
}

static Boolean wave73SetProperty(__unused void *target, void *context, __unused HIDService service,
                                 CFStringRef key, CFTypeRef value) {
    Wave73Service *sensor = context;
    if (!sensor || !key) return false;
    enum Wave73Property property;
    CFStringRef canonical = key;
    if (CFEqual(key, CFSTR("ReportInterval")) || CFEqual(key, CFSTR("ReportIntervalUS")) ||
        CFEqual(key, CFSTR("SensorPropertyReportInterval"))) {
        property = ReportPeriod;
        canonical = CFSTR("ReportInterval");
    } else if (CFEqual(key, CFSTR("BatchInterval")) || CFEqual(key, CFSTR("SensorPropertyBatchInterval"))) {
        property = BatchPeriod;
        canonical = CFSTR("BatchInterval");
    } else if (CFEqual(key, CFSTR("DeviceOpenedByEventSystem"))) {
        property = DeviceOpen;
    } else if (CFEqual(key, CFSTR("SensorPropertyReportingState"))) {
        property = Reporting;
    } else if (CFEqual(key, CFSTR("SensorPropertyPowerState"))) {
        property = Power;
    } else {
        return false;
    }

    const uint32_t number = propertyNumber(value);
    const bool reset = value == NULL;
    CFDictionarySetValue(sensor->props, canonical, (__bridge CFNumberRef)@(number));
    dispatch_async(workQueue, ^{
        switch (property) {
            case ReportPeriod: sensor->reportInterval = number; break;
            case BatchPeriod: sensor->batchInterval = number; break;
            case DeviceOpen: sensor->hasDeviceOpen = !reset; sensor->deviceOpen = number != 0; break;
            case Reporting:
                sensor->reporting = reset || number != 0;
                sensor->reportingRequested = !reset && number != 0;
                break;
            case Power:
                sensor->powered = reset || number != 0;
                sensor->powerRequested = !reset && number != 0;
                break;
        }
        const bool requested = sensor->reportInterval || sensor->reportingRequested || sensor->powerRequested;
        const bool opened = sensor->powered && sensor->reporting &&
            (sensor->hasDeviceOpen ? sensor->deviceOpen : requested);
        if (opened != sensor->opened) {
            sensor->opened = opened;
            sensor->lastEvent = 0;
            if (sensor->kind == Fusion) {
                fusionNeedsGyro = opened;
                fusionTime = 0;
                fusionAccelCount = fusionGyroCount = 0;
                sensorControl(opened || services[Gyro].reportInterval ? "gyro=1" : "gyro=0");
            }
            if (!opened) {
                flushWave73Batch(sensor, false);
                os_unfair_lock_lock(&wave73EventLock);
                HIDEvent latest = sensor->latest;
                sensor->latest = NULL;
                os_unfair_lock_unlock(&wave73EventLock);
                if (latest) CFRelease(latest);
            }
        }
        if (opened && property == BatchPeriod) flushWave73Batch(sensor, true);
        dirty = true;
    });
    return true;
}

static CFTypeRef wave73CopyProperty(__unused void *target, void *context, __unused HIDService service,
                                      CFStringRef key) {
    const Wave73Service *sensor = context;
    CFTypeRef value = sensor && key ? CFDictionaryGetValue(sensor->props, key) : NULL;
    return value ? CFRetain(value) : NULL;
}

static HIDEvent wave73CopyEvent(__unused void *target, void *context, __unused HIDService service,
                              uint32_t type, __unused HIDEvent matching, __unused uint32_t options) {
    const Wave73Service *sensor = context;
    // Compass, VendorDefined and AtmosphericPressure from IOHIDEventTypes.
    static const uint32_t types[] = {21, 1, 31};
    if (!sensor || type != types[sensor->kind]) return NULL;
    os_unfair_lock_lock(&wave73EventLock);
    HIDEvent result = sensor->latest ? (HIDEvent)CFRetain(sensor->latest) : NULL;
    os_unfair_lock_unlock(&wave73EventLock);
    return result;
}

static const HIDCallbacks wave73Callbacks = {
    .version = 2,
    .notification = serviceNotification,
    .setProperty = wave73SetProperty,
    .copyProperty = wave73CopyProperty,
    .copyEvent = wave73CopyEvent,
};

static void attachWave73Services(HIDClient client) {
    wave73Client = client;
    const bool supported[] = {hid.compass != NULL, hid.vendor != NULL, hid.pressure != NULL};
    static const uint32_t pages[] = {0xFF0C, 0xFF0C, 0x20}, usages[] = {4, 5, 0x31};
    NSArray *products = @[@"Xuanyuan Magnetometer", @"Xuanyuan Device Motion", @"Xuanyuan Barometer"];
    for (unsigned i = 0; i < Wave73Count; ++i) {
        Wave73Service *sensor = &wave73[i];
        if (!supported[i] || sensor->service) continue;
        if (!sensor->props) {
            NSNumber *page = @(pages[i]), *usage = @(usages[i]);
            NSDictionary *props = @{
                @"DeviceUsagePairs": @[@{@"DeviceUsagePage": page, @"DeviceUsage": usage}],
                @"PrimaryUsagePage": page, @"PrimaryUsage": usage, @"DeviceUsagePage": page, @"DeviceUsage": usage,
                @"Built-In": @YES, @"Transport": @"SSC", @"VendorID": @0, @"ProductID": @0,
                @"ReportInterval": @0, @"BatchInterval": @0, @"Product": products[i],
            };
            sensor->props = CFDictionaryCreateMutableCopy(NULL, 0, (__bridge CFDictionaryRef)props);
            sensor->kind = i;
            sensor->powered = sensor->reporting = true;
        }
        if (!sensor->props) continue;
        sensor->service = hid.createService(client, sensor->props, &wave73Callbacks, NULL, sensor);
        if (sensor->service) dirty = true;
    }
}

static bool wave73Due(const Wave73Service *sensor, uint64_t now) {
    return sensor->service && sensor->powered && sensor->reporting &&
        (!sensor->hasDeviceOpen || sensor->deviceOpen) &&
        (!sensor->lastEvent || now - sensor->lastEvent >= (uint64_t)sensor->reportInterval * NSEC_PER_USEC);
}

static void publishWave73Event(Wave73Service *sensor, HIDEvent event, uint64_t now) {
    if (!event) return;
    if (hid.setInt) hid.setInt(event, 0x0004, 1);
    os_unfair_lock_lock(&wave73EventLock);
    HIDEvent previous = sensor->latest;
    sensor->latest = (HIDEvent)CFRetain(event);
    os_unfair_lock_unlock(&wave73EventLock);
    if (previous) CFRelease(previous);

    sensor->lastEvent = now;
    sensor->pending[sensor->pendingCount++] = event;
    if (!sensor->batchStart) sensor->batchStart = now;
    if (!sensor->batchInterval || sensor->pendingCount == sizeof(sensor->pending) / sizeof(sensor->pending[0]))
        flushWave73Batch(sensor, true);
}

static void pollFusion(const XuanyuanSensorSample *s, uint64_t now) {
    Wave73Service *sensor = &wave73[Fusion];
    if (!sensor->opened || !s->accel_samples || !s->gyro_samples || (s->override_mask & 1) ||
        (s->accel_samples == fusionAccelCount && s->gyro_samples == fusionGyroCount))
        return;
    if (s->accel_samples < fusionAccelCount || s->gyro_samples < fusionGyroCount) fusionTime = 0;
    fusionAccelCount = s->accel_samples;
    fusionGyroCount = s->gyro_samples;

    const uint64_t ts = s->timestamp_abs ?: mach_absolute_time();
    static mach_timebase_info_data_t timebase;
    if (!timebase.denom && mach_timebase_info(&timebase) != KERN_SUCCESS) return;
    const double dt = fusionTime && ts > fusionTime ?
        ((double)(ts - fusionTime) * timebase.numer / timebase.denom) / 1.0e9 : 0;
    const double a[] = {-s->accel_mg[0] / 1000.0, -s->accel_mg[1] / 1000.0, -s->accel_mg[2] / 1000.0};
    const double r[] = {s->gyro_mrads[0] / 1000.0, s->gyro_mrads[1] / 1000.0, s->gyro_mrads[2] / 1000.0};
    const double norm = sqrt(a[0]*a[0] + a[1]*a[1] + a[2]*a[2]);
    if (!fusionTime || dt > 0.25) {
        if (norm < 0.5 || norm > 1.5) return;
        const double roll = atan2(a[1], a[2]) * 0.5;
        const double pitch = atan2(-a[0], hypot(a[1], a[2])) * 0.5;
        q[0] = sin(roll) * cos(pitch);
        q[1] = cos(roll) * sin(pitch);
        q[2] = -sin(roll) * sin(pitch);
        q[3] = cos(roll) * cos(pitch);
    } else if (dt > 0) {
        const double x = q[0], y = q[1], z = q[2], w = q[3];
        const double gx = 2 * (x*z - w*y), gy = 2 * (y*z + w*x), gz = 1 - 2 * (x*x + y*y);
        double wx = r[0], wy = r[1], wz = r[2];
        if (norm > 0.8 && norm < 1.2) {
            // Accelerometer feedback corrects gyro tilt drift in the gravity direction.
            wx += 2 * (a[1]*gz - a[2]*gy) / norm;
            wy += 2 * (a[2]*gx - a[0]*gz) / norm;
            wz += 2 * (a[0]*gy - a[1]*gx) / norm;
        }
        q[0] += 0.5 * dt * (w*wx + y*wz - z*wy);
        q[1] += 0.5 * dt * (w*wy + z*wx - x*wz);
        q[2] += 0.5 * dt * (w*wz + x*wy - y*wx);
        q[3] -= 0.5 * dt * (x*wx + y*wy + z*wz);
        const double length = sqrt(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
        for (unsigned i = 0; i < 4; ++i) q[i] /= length;
    }
    fusionTime = ts;
    if (!hid.vendor || !wave73Due(sensor, now)) return;

    const double gx = 2 * (q[0]*q[2] - q[3]*q[1]);
    const double gy = 2 * (q[1]*q[2] + q[3]*q[0]);
    const double gz = 1 - 2 * (q[0]*q[0] + q[1]*q[1]);
    const Wave73MotionPacket packet = {
        .type = 3, .status = 0x0100, .pad0 = 0, .client_id = 0,
        .qx = q[0], .qy = q[1], .qz = q[2], .qw = q[3],
        .rx = r[0], .ry = r[1], .rz = r[2], .ax = a[0]-gx, .ay = a[1]-gy, .az = a[2]-gz,
    };
    publishWave73Event(sensor, hid.vendor(kCFAllocatorDefault, ts, 0xFF0C, 5, 0, (const uint8_t *)&packet,
                                         sizeof(packet), 0), now);
}

static void pollWave73(const XuanyuanSensorSampleV2 *sample, bool hasV2, uint64_t now) {
    if (wave73Client && now >= wave73AttachAt) {
        wave73AttachAt = now + NSEC_PER_SEC;
        attachWave73Services(wave73Client);
    }
    const uint64_t ts = sample->base.timestamp_abs ?: mach_absolute_time();
    if (hasV2 && !sample->mag_samples) magLastCount = 0;
    if (hasV2 && !sample->pressure_samples) baroLastCount = 0;
    if (hasV2 && sample->mag_samples && sample->mag_samples != magLastCount && wave73Due(&wave73[Mag], now)) {
        magLastCount = sample->mag_samples;
        for (unsigned i = 0; i < 3; ++i) magLastUT[i] = sample->mag_mut[i] / 1000.0;
        publishWave73Event(&wave73[Mag], hid.compass(kCFAllocatorDefault, ts, magLastUT[0], magLastUT[1],
                                                  magLastUT[2], 0), now);
    }
    if (hasV2 && sample->pressure_samples && sample->pressure_samples != baroLastCount &&
        wave73Due(&wave73[Barometer], now)) {
        baroLastCount = sample->pressure_samples;
        const double raw = sample->pressure_mhpa / 1000.0;
        const double kpa = raw > 20000.0 ? raw / 1000.0 : (raw > 200.0 ? raw / 10.0 : raw);
        if (kpa >= 30.0 && kpa <= 120.0) {
            baroLastKPa = kpa;
            publishWave73Event(&wave73[Barometer], hid.pressure(kCFAllocatorDefault, ts, kpa, baroSequence++, 0), now);
        }
    }
    pollFusion(&sample->base, now);
    for (unsigned i = 0; i < Wave73Count; ++i) {
        Wave73Service *sensor = &wave73[i];
        if (sensor->batchStart && now - sensor->batchStart >= (uint64_t)sensor->batchInterval * NSEC_PER_USEC)
            flushWave73Batch(sensor, true);
    }
}

static bool writeStatus(void) {
    static NSString *const stages[] = {@"init", @"waiting_bkhid", @"attaching", @"running", @"hid_missing", @"attach_failed"};
    const XuanyuanSensorSample sample = copySensorSample();
    const uint32_t alsMapped = __atomic_load_n(&cbABAlsMapped, __ATOMIC_ACQUIRE);
    const uint32_t factorSynced = __atomic_load_n(&cbABFactorSynced, __ATOMIC_ACQUIRE);
    const uint32_t statusSynced = __atomic_load_n(&cbABStatusSynced, __ATOMIC_ACQUIRE);
    const uint8_t *aabc = __atomic_load_n(&cbABAabcPtr, __ATOMIC_ACQUIRE);
    if (aabc) snapshotCoreBrightnessAabcFromPtr(aabc);
    NSMutableDictionary *status = [@{
        @"ready": @(ready), @"pid": @(getpid()),
        @"stage": stages[stage], @"sym_mask": @(symMask), @"client_type": @(clientType),
        @"attach_attempts": @(attachAttempts), @"sample_errno": @(sampleErrno), @"ctl_errno": @(ctlErrno),
        @"transport": sampleViaIOKit ? @"iokit" : @"sysctl",
        @"io_open_rc": @(ioOpenRc), @"io_sample_rc": @(ioSampleRc), @"io_ctl_rc": @(ioCtlRc),
        @"bkhid_ready": @(bkhidReady),
        @"vhid_accel": @(services[Accel].service != NULL), @"vhid_gyro": @(services[Gyro].service != NULL),
        @"vhid_als": @(services[Als].service != NULL), @"vhid_prox": @(services[Prox].service != NULL),
        @"accel_opened": @(services[Accel].opened), @"gyro_opened": @(services[Gyro].opened),
        @"als_opened": @(services[Als].opened), @"prox_opened": @(services[Prox].opened),
        @"magDispatches": @(wave73[Mag].dispatches), @"fusionDispatches": @(wave73[Fusion].dispatches),
        @"baroDispatches": @(wave73[Barometer].dispatches),
        @"magLastUT": @[@(magLastUT[0]), @(magLastUT[1]), @(magLastUT[2])], @"baroLastKPa": @(baroLastKPa),
        @"magOpened": @(wave73[Mag].opened), @"fusionOpened": @(wave73[Fusion].opened),
        @"baroOpened": @(wave73[Barometer].opened),
        @"orient_last": @(orientLast), @"orient_dispatches": @(orientDispatches), @"orient_via": @(orientVia),
        @"als_dispatches": @(alsDispatches), @"als_last_mlux": @(alsLastMlux),
        @"als_copy_events": @(alsCopyEvents), @"als_report_interval": @(services[Als].reportInterval),
        @"als_continuous": @(alsContinuous),
        @"als_prop_keys": alsPropKeys ?: @[],
        @"cb_ab_hooked": @(__atomic_load_n(&cbABHooked, __ATOMIC_RELAXED)),
        @"cb_ab_als_mapped": @(alsMapped),
        @"cb_ab_factor_synced": @(factorSynced),
        @"cb_ab_synced_factor_milli": @(__atomic_load_n(&cbABSyncedFactorMilli, __ATOMIC_RELAXED)),
        @"cb_ab_status_synced": @(statusSynced),
        @"cb_ab_aabc_seen": @(__atomic_load_n(&cbABAabcSeen, __ATOMIC_RELAXED)),
        @"cb_ab_aabc_state": @(__atomic_load_n(&cbABAabcState, __ATOMIC_RELAXED)),
        @"cb_ab_aabc_factor_milli": @(__atomic_load_n(&cbABAabcFactorMilli, __ATOMIC_RELAXED)),
        @"cb_ab_aabc_active": @(__atomic_load_n(&cbABAabcActive, __ATOMIC_RELAXED)),
        @"cb_ab_aabc_enabled": @(__atomic_load_n(&cbABAabcEnabled, __ATOMIC_RELAXED)),
        @"cb_ab_aabc_flag178": @(__atomic_load_n(&cbABAabcFlag178, __ATOMIC_RELAXED)),
        @"cb_ab_aabc_lock_ab": @(__atomic_load_n(&cbABAabcLockAB, __ATOMIC_RELAXED)),
        @"cb_ab_aabc_df_milli": @(__atomic_load_n(&cbABAabcDFMilli, __ATOMIC_RELAXED)),
        @"cb_ab_aabc_als_count": @(__atomic_load_n(&cbABAabcALSCount, __ATOMIC_RELAXED)),
        @"cb_ab_aabc_esensor_milli": @(__atomic_load_n(&cbABAabcESensorMilli, __ATOMIC_RELAXED)),
        @"cb_ab_aabc_etrusted_milli": @(__atomic_load_n(&cbABAabcETrustedMilli, __ATOMIC_RELAXED)),
        @"cb_ab_aabc_ltarget_milli": @(__atomic_load_n(&cbABAabcLTargetMilli, __ATOMIC_RELAXED)),
        @"cb_ab_aabc_lcurrent_milli": @(__atomic_load_n(&cbABAabcLCurrentMilli, __ATOMIC_RELAXED)),
        @"cb_ab_aabc_ramp": @(__atomic_load_n(&cbABAabcRamp, __ATOMIC_RELAXED)),
        @"cb_ab_sync_tx_disabled": @(__atomic_load_n(&cbABSyncTxDisabled, __ATOMIC_RELAXED)),
        @"cb_ab_disp_seen": @(__atomic_load_n(&cbABDispSeen, __ATOMIC_RELAXED)),
        @"cb_ab_disp_sync_tx": @(__atomic_load_n(&cbABDispSyncTx, __ATOMIC_RELAXED)),
        @"cb_ab_disp_virtual": @(__atomic_load_n(&cbABDispVirtual, __ATOMIC_RELAXED)),
        @"cb_ab_disp_logical_milli": @(__atomic_load_n(&cbABDispLogicalMilli, __ATOMIC_RELAXED)),
        @"cb_ab_disp_timer_hz_milli": @(__atomic_load_n(&cbABDispTimerHzMilli, __ATOMIC_RELAXED)),
        @"sensors_kernel_reg_id": @(__atomic_load_n(&sensorsKernelRegID, __ATOMIC_RELAXED)),
        @"prox_mode": @(proxMode), @"prox_max_mode": @(proxMaxMode), @"prox_mode_changes": @(proxModeChanges),
        @"prox_dispatches": @(proxNearDispatches + proxFarDispatches),
        @"prox_near_dispatches": @(proxNearDispatches), @"prox_far_dispatches": @(proxFarDispatches),
        @"prox_valid": @(sample.prox_valid != 0), @"prox_near": @(sample.prox_near != 0),
        @"raw_orientation": @(rawOrientation), @"effective_orientation": @(effectiveOrientation),
    } mutableCopy];
    const bool cacheWritten = writeStatusAtPath(status, statusCachePath);
    const bool tmpWritten = writeStatusAtPath(status, statusTmpPath);
    if (cacheWritten || tmpWritten) {
        cbABAlsMappedWritten = alsMapped;
        cbABFactorSyncedWritten = factorSynced;
        cbABStatusSyncedWritten = statusSynced;
    }
    return cacheWritten || tmpWritten;
}

static void pollSensorEvents(const XuanyuanSensorSample *sample, const XuanyuanSensorSample *previous, uint64_t now) {
    const uint64_t ts = sample->timestamp_abs ?: mach_absolute_time();
    const unsigned changedOverrides = sample->override_mask ^ previousOverrides;
    if (sample->orient >= 1 && sample->orient <= 6 && sample->orient != orientLast &&
        dispatchOrientation(sample->orient, ts)) {
        orientLast = sample->orient;
        if (++orientDispatches == 1) NSLog(@"[UniXNU sensors] first orient dispatch orientation=%u via=%s", orientLast, orientVia);
        dirty = true;
    }
    const bool overriddenAccel = sample->override_mask & 1;
    if (services[Accel].reportInterval && (sample->accel_samples || overriddenAccel) &&
        (sample->accel_samples != accelLastCount || (changedOverrides & 1) ||
         memcmp(previous->accel_mg, sample->accel_mg, sizeof(sample->accel_mg)))) {
        if (sendEvent(Accel, makeEvent(Accel, sample, ts))) accelLastCount = sample->accel_samples;
    }
    if (services[Gyro].reportInterval && sample->gyro_samples && sample->gyro_samples != gyroLastCount) {
        if (sendEvent(Gyro, makeEvent(Gyro, sample, ts))) gyroLastCount = sample->gyro_samples;
    }

    const bool alsChanged = !alsDispatches || sample->als_mlux != alsLastMlux || (changedOverrides & 2);
    const bool alsHeartbeat = (services[Als].opened || alsContinuous || (sample->override_mask & 2)) &&
                              now - alsLastTime >= 200 * NSEC_PER_MSEC;
    if ((alsChanged || alsHeartbeat) && sendEvent(Als, makeEvent(Als, sample, mach_absolute_time()))) {
        alsLastMlux = sample->als_mlux;
        alsLastTime = now;
        if (++alsDispatches == 1) NSLog(@"[UniXNU sensors] first ALS dispatch mlux=%u", alsLastMlux);
        dirty = true;
    }

    const bool proxActive = proxMode >= 2 || (sample->override_mask & 4);
    const bool near = sample->prox_valid && sample->prox_near;
    if ((proxActive && (!proxSent || near != proxLastNear || (changedOverrides & 4))) ||
        (!proxActive && (changedOverrides & 4) && proxLastNear))
        dispatchProx(proxActive && near, ts);
    if (sample->prox_valid != previous->prox_valid || sample->prox_near != previous->prox_near) dirty = true;
    previousOverrides = sample->override_mask;
}

static int orientationToken(const char *name) {
    int token = NOTIFY_TOKEN_INVALID;
    if (notify_register_check(name, &token) != NOTIFY_STATUS_OK) return NOTIFY_TOKEN_INVALID;
    return token;
}

static uint64_t readOrientation(int token) {
    uint64_t state = 0;
    if (token != NOTIFY_TOKEN_INVALID) notify_get_state(token, &state);
    return state;
}

static void *bridgeThread(__unused void *unused) {
    pthread_setname_np("xuanyuan-sensors-bridge");
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    @autoreleasepool {
        mkdir(statusCacheDir, 0755);
        writeStatus();
    }
    sleep(2);
    @autoreleasepool {
        const bool hidAvailable = ensureIOKitSymbols();
        XuanyuanSensorSample initial;
        if (readSensorSample(&initial)) cacheSensorSample(initial);
        stage = WaitingBKHID;
        writeStatus();
        bkhidReady = waitForBKHID(start);
        if (!hidAvailable || !bkhidReady) {
            stage = HIDMissing;
            if (!hidAvailable) NSLog(@"[UniXNU sensors] IOKit HID SPI unavailable");
            writeStatus();
            return NULL;
        }

        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        callbackQueue = dispatch_queue_create("xuanyuan.sensors.vhid", attr);
        workQueue = dispatch_queue_create("xuanyuan.sensors.poll", DISPATCH_QUEUE_SERIAL);
        for (unsigned i = 0; i < SensorCount; ++i) services[i].kind = i;
        stage = Attaching;
        writeStatus();
    }

    const int rawToken = orientationToken(rawOrientationName);
    const int effectiveToken = orientationToken(effectiveOrientationName);
    for (;;) {
        @autoreleasepool {
            __block unsigned delay = 150000;
            dispatch_sync(workQueue, ^{
                const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                if (stage == Attaching) {
                    updateAttachments(now);
                    delay = 40000;
                }
                XuanyuanSensorSampleV2 sampleV2 = {0};
                bool hasV2;
                if (readWave73Sample(&sampleV2, &hasV2)) {
                    XuanyuanSensorSample sample = sampleV2.base;
                    const XuanyuanSensorSample previous = copySensorSample();
                    cacheSensorSample(sample);
                    if (clientType) {
                        if (!ready) dirty = ready = true;
                        pollSensorEvents(&sample, &previous, now);
                        pollWave73(&sampleV2, hasV2, now);
                        if (sample.override_mask) delay = 40000;
                    }
                }
                if (alsContinuous || services[Accel].reportInterval || services[Gyro].reportInterval || proxMode >= 2)
                    delay = 40000;

                if (fusionNeedsGyro || wave73[Mag].opened || wave73[Barometer].opened) delay = 40000;

                const uint64_t raw = readOrientation(rawToken), effective = readOrientation(effectiveToken);
                if (raw != rawOrientation || effective != effectiveOrientation) {
                    rawOrientation = raw;
                    effectiveOrientation = effective;
                    dirty = true;
                }
                const bool alsMappingChanged = __atomic_load_n(&cbABAlsMapped, __ATOMIC_RELAXED) != cbABAlsMappedWritten;
                const bool factorSyncChanged = __atomic_load_n(&cbABFactorSynced, __ATOMIC_RELAXED) != cbABFactorSyncedWritten;
                const bool statusSyncChanged = __atomic_load_n(&cbABStatusSynced, __ATOMIC_RELAXED) != cbABStatusSyncedWritten;
                if ((dirty || alsMappingChanged || factorSyncChanged || statusSyncChanged || !statusLastTime) &&
                    now - statusLastTime >= NSEC_PER_SEC / 5) {
                    statusLastTime = now;
                    dirty = !writeStatus();
                }
            });
            usleep(delay);
        }
    }
}

static void (*originalSetup)(id, SEL, id);
static Ivar backlightIvar, accelerometerIvar, userLockManagerIvar, systemLockManagerIvar;
static Ivar orientationLockValidatorIvar;
static __weak id traitsPipeline;
static __weak id traitsArbiter;
static int sbRawToken = NOTIFY_TOKEN_INVALID;
static uint64_t sbSyncCalls, sbDirectDispatches, sbDeferralCalls;
static const char sbTraitsTmpPath[] = "/var/tmp/xuanyuan_sb_traits.json";
static const char sbTraitsCacheDir[] = "/var/mobile/Library/Caches/com.apple.SpringBoard";
static const char sbTraitsCachePath[] = "/var/mobile/Library/Caches/com.apple.SpringBoard/xuanyuan_sb_traits.json";

static BOOL readBoolProperty(id object, SEL selector) {
    return [object respondsToSelector:selector] && ((BOOL (*)(id, SEL))objc_msgSend)(object, selector);
}

static NSInteger readIntegerProperty(id object, SEL selector) {
    return [object respondsToSelector:selector] ? ((NSInteger (*)(id, SEL))objc_msgSend)(object, selector) : 0;
}

static NSString *readStatusDescription(id object, SEL selector) {
    if (![object respondsToSelector:selector]) return @"";
    id value = ((id (*)(id, SEL))objc_msgSend)(object, selector);
    if (![value isKindOfClass:[NSString class]]) return @"";
    NSString *description = value;
    NSUInteger limit = 3072;
    if (description.length <= limit) return description;
    if (CFStringIsSurrogateHighCharacter([description characterAtIndex:limit - 1])) --limit;
    return [description substringToIndex:limit];
}

static void writeSpringBoardTraitsStatus(id pipeline, id accelerometer, BOOL screenOn, BOOL backlightOn,
                                         uint64_t raw, NSInteger arbitratedDevice, NSInteger arbitratedInterface) {
    id userLock = pipeline && userLockManagerIvar ? object_getIvar(pipeline, userLockManagerIvar) : nil;
    id systemLock = pipeline && systemLockManagerIvar ? object_getIvar(pipeline, systemLockManagerIvar) : nil;
    id validator = pipeline && orientationLockValidatorIvar ? object_getIvar(pipeline, orientationLockValidatorIvar) : nil;
    NSMutableDictionary *status = [@{
        @"pid": @(getpid()), @"hooked": @YES, @"pipeline_seen": @(pipeline != nil),
        @"screen_is_on": @(screenOn), @"backlight_on": @(backlightOn),
        @"display_on": @(screenOn || backlightOn),
        @"accel_events_enabled": @(readBoolProperty(accelerometer, sel_registerName("orientationEventsEnabled"))),
        @"user_locked": @(readBoolProperty(userLock, sel_registerName("isUserLocked"))),
        @"sys_locked": @(readBoolProperty(systemLock, sel_registerName("isEffectivelyLocked"))),
        @"last_raw": @(raw), @"arbitrated_device": @(arbitratedDevice), @"arbitrated_interface": @(arbitratedInterface),
        @"sync_calls": @(sbSyncCalls), @"direct_dispatches": @(sbDirectDispatches),
        @"deferral_calls": @(sbDeferralCalls),
        @"prefers_deferring": @(readBoolProperty(validator, sel_registerName("prefersDeferringOrientationUpdates"))),
        @"orientation_state_desc": readStatusDescription(pipeline, sel_registerName("_orientationStateDescription")),
        @"arbiter_desc": readStatusDescription(traitsArbiter, sel_registerName("debugDescription")),
    } mutableCopy];
    writeStatusAtPath(status, sbTraitsTmpPath);
    writeStatusAtPath(status, sbTraitsCachePath);
}

static void syncSpringBoardOrientation(id pipeline, uint64_t raw) {
    if (!pipeline) return;
    Class cls = objc_getClass("SBBacklightController");
    SEL existing = sel_registerName("sharedInstanceIfExists");
    id backlight = [cls respondsToSelector:existing] ? ((id (*)(id, SEL))objc_msgSend)(cls, existing) :
                   sharedInstance("SBBacklightController");
    const BOOL screenOn = readBoolProperty(backlight, sel_registerName("screenIsOn"));

    BOOL *backlightOn = (BOOL *)((uint8_t *)(__bridge void *)pipeline + ivar_getOffset(backlightIvar));
    const BOOL displayOn = screenOn || *backlightOn;
    id accelerometer = accelerometerIvar ? object_getIvar(pipeline, accelerometerIvar) : nil;
    SEL eventsEnabled = sel_registerName("orientationEventsEnabled");
    const bool needsUpdate = displayOn && [accelerometer respondsToSelector:eventsEnabled] &&
                             !((BOOL (*)(id, SEL))objc_msgSend)(accelerometer, eventsEnabled);
    const bool backlightWasOff = displayOn && !*backlightOn;
    if (backlightWasOff) *backlightOn = YES;
    if (needsUpdate) {
        SEL enable = sel_registerName("setOrientationEventsEnabled:");
        if ([accelerometer respondsToSelector:enable]) ((void (*)(id, SEL, BOOL))objc_msgSend)(accelerometer, enable, YES);
    }
    if (backlightWasOff || needsUpdate) {
        SEL update = sel_registerName("_updateOrientationEventsEnabledState");
        if ([pipeline respondsToSelector:update]) ((void (*)(id, SEL))objc_msgSend)(pipeline, update);
    }
    if (displayOn) {
        SEL deferral = sel_registerName("_updateOrientationInputsDeferralAnimated:");
        if ([pipeline respondsToSelector:deferral]) {
            ((void (*)(id, SEL, BOOL))objc_msgSend)(pipeline, deferral, NO);
            ++sbDeferralCalls;
        }
    }

    SEL deviceOrientation = sel_registerName("systemArbitratedDeviceOrientation");
    SEL interfaceOrientation = sel_registerName("systemArbitratedInterfaceOrientation");
    NSInteger arbitratedDevice = readIntegerProperty(pipeline, deviceOrientation);
    NSInteger arbitratedInterface = readIntegerProperty(pipeline, interfaceOrientation);
    SEL received = sel_registerName("accelerometer:didChangeDeviceOrientation:");
    if (displayOn && raw >= 1 && raw <= 6 && (needsUpdate || arbitratedDevice != (NSInteger)raw) &&
        [pipeline respondsToSelector:received]) {
        ((void (*)(id, SEL, id, NSInteger))objc_msgSend)(pipeline, received, accelerometer, (NSInteger)raw);
        ++sbDirectDispatches;
        arbitratedDevice = readIntegerProperty(pipeline, deviceOrientation);
        arbitratedInterface = readIntegerProperty(pipeline, interfaceOrientation);
    }
    ++sbSyncCalls;
    writeSpringBoardTraitsStatus(pipeline, accelerometer, screenOn, *backlightOn, raw, arbitratedDevice, arbitratedInterface);
}

static void setupTraitsPipeline(id self, SEL cmd, id arbiter) {
    originalSetup(self, cmd, arbiter);
    dispatch_block_t sync = ^{
        traitsPipeline = self;
        traitsArbiter = arbiter;
        syncSpringBoardOrientation(self, readOrientation(sbRawToken));
        for (unsigned delay = 2; delay <= 6; delay += 4) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
                syncSpringBoardOrientation(traitsPipeline, readOrientation(sbRawToken));
            });
        }
    };
    if (pthread_main_np()) sync();
    else dispatch_async(dispatch_get_main_queue(), sync);
}

static bool installSpringBoardHook(void) {
    Class cls = objc_getClass("SBTraitsEmbeddedDisplayPipelineManager");
    if (!cls) return false;
    Method method = class_getInstanceMethod(cls, sel_registerName("_setupDefaultPipelineForArbiter:"));
    if (!method) method = class_getInstanceMethod(cls, sel_registerName("setupDefaultPipelineForArbiter:"));
    backlightIvar = class_getInstanceVariable(cls, "_backlightIsOn");
    if (!method || !backlightIvar || method_getNumberOfArguments(method) != 3) return false;
    const char *ivarType = ivar_getTypeEncoding(backlightIvar);
    char resultType[8];
    method_getReturnType(method, resultType, sizeof(resultType));
    if (!ivarType || (strcmp(ivarType, "B") && strcmp(ivarType, "c")) || strcmp(resultType, "v")) return false;

    accelerometerIvar = findObjectIvar(cls, "_accelerometer");
    userLockManagerIvar = findObjectIvar(cls, "_userOrientationLockManager");
    systemLockManagerIvar = findObjectIvar(cls, "_systemOrientationLockManager");
    orientationLockValidatorIvar = findObjectIvar(cls, "_orientationLockInputsValidator");
    if (notify_register_dispatch(rawOrientationName, &sbRawToken, dispatch_get_main_queue(), ^(int token) {
        syncSpringBoardOrientation(traitsPipeline, readOrientation(token));
    }) != NOTIFY_STATUS_OK) sbRawToken = NOTIFY_TOKEN_INVALID;
    originalSetup = (void (*)(id, SEL, id))method_getImplementation(method);
    method_setImplementation(method, (IMP)setupTraitsPipeline);
    mkdir(sbTraitsCacheDir, 0755);
    writeSpringBoardTraitsStatus(nil, nil, NO, NO, 0, 0, 0);
    return true;
}

__attribute__((constructor))
static void startSensorsBridge(void) {
    const char *name = getprogname();
    if (!name) return;
    if (!strcmp(name, "backboardd")) {
        @autoreleasepool {
            dlopen("/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness", RTLD_NOW);
            ensureIOKitSymbols();
            installCoreBrightnessALSHook();
        }
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) != 0) return;
        pthread_t thread;
        if (pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) == 0)
            pthread_create(&thread, &attr, bridgeThread, NULL);
        pthread_attr_destroy(&attr);
    } else if (!strcmp(name, "SpringBoard")) {
        @autoreleasepool {
            if (installSpringBoardHook()) NSLog(@"[UniXNU sensors] SpringBoard traits_hook=%d", 1);
            else dispatch_async(dispatch_get_main_queue(), ^{
                NSLog(@"[UniXNU sensors] SpringBoard traits_hook=%d", installSpringBoardHook());
            });
        }
    }
}
