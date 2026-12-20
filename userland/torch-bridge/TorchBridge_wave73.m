// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <dispatch/dispatch.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <math.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>

#include "XuanyuanTorch.h"

@protocol Wave73FlashlightNotifications <NSObject>
- (void)_postNotification:(NSString *)name withValue:(id)value;
@end

static struct {
    __typeof__(IOServiceMatching) *matching;
    __typeof__(IOServiceGetMatchingService) *getMatchingService;
    __typeof__(IOServiceOpen) *open;
    __typeof__(IOServiceClose) *close;
    __typeof__(IOConnectCallScalarMethod) *callScalar;
    __typeof__(IOConnectCallStructMethod) *callStruct;
    __typeof__(IOObjectRelease) *release;
} io;

static os_unfair_lock torchLock = OS_UNFAIR_LOCK_INIT;
static io_connect_t connection;
static float gTorchLevel;
static kern_return_t lastOpen = kIOReturnNotReady, lastCall = kIOReturnNotReady;
static BOOL hooked, pulseGuarded, cameraProcess;
static bool hookCheckQueued, hooksComplete;

static BOOL connectTorch(void) {
    if (connection) return YES;
    if (!io.matching || !io.getMatchingService || !io.open || !io.close ||
        !io.callScalar || !io.callStruct || !io.release) {
        lastOpen = kIOReturnUnsupported;
        return NO;
    }
    CFMutableDictionaryRef match = io.matching("XuanyuanTorchService");
    io_service_t service = match ? io.getMatchingService(MACH_PORT_NULL, match) : MACH_PORT_NULL;
    if (!service) {
        lastOpen = kIOReturnNotFound;
        return NO;
    }
    lastOpen = io.open(service, mach_task_self(), 0, &connection);
    io.release(service);
    return lastOpen == KERN_SUCCESS && connection != MACH_PORT_NULL;
}

static void recordCall(kern_return_t rc) {
    lastCall = rc;
    if (connection && (rc == MACH_SEND_INVALID_DEST || rc == kIOReturnIPCError)) {
        io.close(connection);
        connection = MACH_PORT_NULL;
    }
}

static BOOL queryTorchLocked(XuanyuanTorchState *state) {
    if (!connectTorch()) return NO;
    size_t size = sizeof(*state);
    recordCall(io.callStruct(connection, XuanyuanTorchMethodGetState, NULL, 0, state, &size));
    if (lastCall || size != sizeof(*state)) return NO;
    gTorchLevel = state->level / 1000.0f;
    return YES;
}

static BOOL queryTorch(XuanyuanTorchState *state) {
    os_unfair_lock_lock(&torchLock);
    const BOOL ok = queryTorchLocked(state);
    os_unfair_lock_unlock(&torchLock);
    return ok;
}

static BOOL stateAvailable(const XuanyuanTorchState *state) {
    return state->ready && state->writable && !state->broken && !state->overheated;
}

static void writeDiagnosticLocked(const char *action, uint32_t requested, BOOL ok) {
    @autoreleasepool {
        NSDictionary *result = @{
            @"process": @(getprogname()), @"action": @(action), @"hooked": @(hooked),
            @"pulse_guarded": @(pulseGuarded), @"connected": @(connection != MACH_PORT_NULL),
            @"open_rc": @((uint32_t)lastOpen), @"call_rc": @((uint32_t)lastCall),
            @"requested_permille": @(requested), @"applied_level": @(gTorchLevel), @"ok": @(ok),
        };
        NSData *json = [NSJSONSerialization dataWithJSONObject:result options:0 error:NULL];
        if (!json.length) return;
        NSString *directory = @"/var/mobile/Library/Caches/com.apple.cameracaptured";
        NSString *path = [directory stringByAppendingPathComponent:@"xuanyuan_torch_bridge.json"];
        [[NSFileManager defaultManager] createDirectoryAtPath:directory withIntermediateDirectories:YES
                                                   attributes:nil error:NULL];
        if (![json writeToFile:path options:NSDataWritingAtomic error:NULL])
            [json writeToFile:@"/var/tmp/xuanyuan_torch_bridge.json" options:NSDataWritingAtomic error:NULL];
    }
}

static void postValue(id<Wave73FlashlightNotifications> object, const char *symbol, NSNumber *value) {
    NSString *const __unsafe_unretained *name = (NSString *const __unsafe_unretained *)dlsym(RTLD_DEFAULT, symbol);
    if (name && *name && [object respondsToSelector:@selector(_postNotification:withValue:)])
        [object _postNotification:*name withValue:value];
}

static BOOL setTorch(uint32_t permille, float *applied) {
    os_unfair_lock_lock(&torchLock);
    BOOL ok = NO;
    if (connectTorch()) {
        const uint64_t input = permille;
        uint64_t output = 0;
        uint32_t count = 1;
        recordCall(io.callScalar(connection, XuanyuanTorchMethodSetLevel, &input, 1, &output, &count));
        ok = lastCall == KERN_SUCCESS && count == 1 && output <= 1000;
        if (ok) gTorchLevel = output / 1000.0f;
    }
    if (!permille && !ok) gTorchLevel = 0.0f;
    if (applied) *applied = gTorchLevel;
    writeDiagnosticLocked("set", permille, ok);
    os_unfair_lock_unlock(&torchLock);
    return ok;
}

static BOOL torchIsAvailable(id self, SEL cmd) {
    XuanyuanTorchState state = {0};
    return queryTorch(&state) && stateAvailable(&state);
}

static BOOL torchIsOverheated(id self, SEL cmd) {
    XuanyuanTorchState state = {0};
    return queryTorch(&state) && state.overheated;
}

static int32_t torchPowerOn(id self, SEL cmd) {
    return torchIsAvailable(self, cmd) ? 0 : -12783;
}

static int32_t torchPowerOff(id self, SEL cmd) {
    setTorch(0, NULL);
    postValue(self, "kFigFlashlightNotification_Level", @0.0f);
    return 0;
}

static int32_t torchSetLevel(id self, SEL cmd, float level) {
    if (!isfinite(level)) return -12780;
    if (level > 1.0f) level = 1.0f;
    uint32_t permille = level <= 0.0f ? 0u : (uint32_t)lroundf(level * 1000.0f);
    if (!permille && level > 0.0f) permille = 1;
    float applied;
    if (!setTorch(permille, &applied)) return -12783;
    postValue(self, "kFigFlashlightNotification_Level", @(applied));
    return 0;
}

static float torchGetLevel(id self, SEL cmd) {
    XuanyuanTorchState state = {0};
    if (queryTorch(&state)) return state.level / 1000.0f;
    os_unfair_lock_lock(&torchLock);
    const float level = gTorchLevel;
    os_unfair_lock_unlock(&torchLock);
    return level;
}

static int32_t torchSetUpDevice(id self, SEL cmd) { return 0; }

static void torchTeardown(id self, SEL cmd, BOOL notify) {
    if (torchGetLevel(self, cmd) > 0.0f) setTorch(0, NULL);
    if (notify) postValue(self, "kFigFlashlightNotification_Level", @0.0f);
}

static void torchNotifyState(id self, SEL cmd) {
    XuanyuanTorchState state = {0};
    const BOOL ok = queryTorch(&state);
    postValue(self, "kFigFlashlightNotification_Available", @(ok && stateAvailable(&state)));
    postValue(self, "kFigFlashlightNotification_Overheated", @(ok && state.overheated));
    postValue(self, "kFigFlashlightNotification_Level", @(state.level / 1000.0f));
}

static BOOL pulseUnsupported(id self, SEL cmd) { return NO; }
static id pulseNoInstance(id self, SEL cmd) { return nil; }
static id pulseNoInit(id __attribute__((ns_consumed)) self, SEL cmd) __attribute__((ns_returns_retained));
static id pulseNoInit(id __attribute__((ns_consumed)) self, SEL cmd) { return nil; }

// Replace an inherited method on this class only.
static BOOL replaceMethod(Class cls, const char *name, IMP replacement) {
    SEL sel = sel_registerName(name);
    Method method = class_getInstanceMethod(cls, sel);
    if (!method) return NO;
    class_replaceMethod(cls, sel, replacement, method_getTypeEncoding(method));
    return YES;
}

static void installTorchHooks(void) {
    os_unfair_lock_lock(&torchLock);
    BOOL changed = NO;
    Class pulse = cameraProcess && !pulseGuarded ? objc_getClass("FigPulseGenerator") : Nil;
    if (pulse) {
        Class meta = object_getClass(pulse);
        const BOOL supported = replaceMethod(meta, "isSupported", (IMP)pulseUnsupported);
        const BOOL shared = replaceMethod(meta, "sharedInstance", (IMP)pulseNoInstance);
        const BOOL init = replaceMethod(pulse, "init", (IMP)pulseNoInit);
        pulseGuarded = supported || shared || init;
        changed |= pulseGuarded;
    }
    Class flashlight = !hooked ? objc_getClass("FigFlashlightLocal") : Nil;
    if (flashlight) {
        replaceMethod(flashlight, "isAvailable", (IMP)torchIsAvailable);
        replaceMethod(flashlight, "isOverheated", (IMP)torchIsOverheated);
        replaceMethod(flashlight, "powerOn", (IMP)torchPowerOn);
        replaceMethod(flashlight, "powerOff", (IMP)torchPowerOff);
        replaceMethod(flashlight, "setLevel:", (IMP)torchSetLevel);
        replaceMethod(flashlight, "level", (IMP)torchGetLevel);
        replaceMethod(flashlight, "_setUpDevice", (IMP)torchSetUpDevice);
        replaceMethod(flashlight, "_teardownDeviceAndNotify:", (IMP)torchTeardown);
        replaceMethod(flashlight, "_setLevelInternal:", (IMP)torchSetLevel);
        replaceMethod(flashlight, "notifyForCurrentState", (IMP)torchNotifyState);
        hooked = changed = YES;
    }
    if (hooked && (pulseGuarded || !cameraProcess))
        __atomic_store_n(&hooksComplete, true, __ATOMIC_RELEASE);
    if (changed) writeDiagnosticLocked("hooks", 0, hooked);
    os_unfair_lock_unlock(&torchLock);
}

static void torchImageAdded(const struct mach_header *header, intptr_t slide) {
    // dyld can be holding its loader lock when this notification arrives.
    if (__atomic_load_n(&hooksComplete, __ATOMIC_ACQUIRE) ||
        __atomic_exchange_n(&hookCheckQueued, true, __ATOMIC_ACQ_REL)) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        __atomic_store_n(&hookCheckQueued, false, __ATOMIC_RELEASE);
        installTorchHooks();
    });
}

__attribute__((constructor))
static void startTorchBridge(void) {
    const char *process = getprogname();
    if (!process) return;
    cameraProcess = !strcmp(process, "cameracaptured");
    if (!cameraProcess && strcmp(process, "mediaserverd")) return;
    @autoreleasepool {
        void *kit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY | RTLD_LOCAL);
        if (kit) {
            io.matching = dlsym(kit, "IOServiceMatching");
            io.getMatchingService = dlsym(kit, "IOServiceGetMatchingService");
            io.open = dlsym(kit, "IOServiceOpen");
            io.close = dlsym(kit, "IOServiceClose");
            io.callScalar = dlsym(kit, "IOConnectCallScalarMethod");
            io.callStruct = dlsym(kit, "IOConnectCallStructMethod");
            io.release = dlsym(kit, "IOObjectRelease");
        }
        installTorchHooks();
        os_unfair_lock_lock(&torchLock);
        XuanyuanTorchState state = {0};
        const BOOL ok = queryTorchLocked(&state);
        writeDiagnosticLocked("init", 0, ok);
        os_unfair_lock_unlock(&torchLock);
        _dyld_register_func_for_add_image(torchImageAdded);
    }
}
