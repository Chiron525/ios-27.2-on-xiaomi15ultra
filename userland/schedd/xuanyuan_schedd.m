#import "../../wave86-boot413-src/userspace/xy_sched_policy.h"

#import <objc/message.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/file.h>
#include <unistd.h>

enum {
    XYMemorystatusCmdGetPriorityList = 1,
    XYJetsamPriorityForeground = 100,
    XYMemorystatusSuspended = 0x001,
    XYMemorystatusActive = 0x080,
    XYProcPidPathMax = 4096,
};

typedef struct {
    pid_t pid;
    int32_t priority;
    uint64_t user_data;
    int32_t limit;
    uint32_t state;
} XYMemorystatusEntry;

_Static_assert(sizeof(XYMemorystatusEntry) == 24, "XYMemorystatusEntry ABI mismatch");
extern int memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t buffersize);
extern int proc_pidpath(int pid, void *buffer, uint32_t buffersize);

static volatile sig_atomic_t stopped;

static void stop(int sig)
{
    (void)sig;
    stopped = 1;
}

static NSString *bundleIdForAppPath(const char *path, NSMutableDictionary<NSString *, NSString *> *cache)
{
    if (!path[0] || strstr(path, ".appex/") || strstr(path, "/PlugIns/") ||
        strstr(path, "/CoreServices/") || strstr(path, "/InputUI.app/") ||
        strstr(path, "/SpringBoard.app/") || strstr(path, "/Setup.app/")) return nil;

    const char *app = strstr(path, ".app/");
    if (!app) return nil;

    const size_t length = (size_t)(app - path) + sizeof(".app") - 1;
    NSString *bundlePath = [[NSString alloc] initWithBytes:path length:length encoding:NSUTF8StringEncoding];
    if (!bundlePath) return nil;

    NSString *bundleId = cache[bundlePath];
    if (bundleId) return bundleId;

    id identifier = [NSDictionary dictionaryWithContentsOfFile:
                     [bundlePath stringByAppendingPathComponent:@"Info.plist"]][@"CFBundleIdentifier"];
    if ([identifier isKindOfClass:[NSString class]] && [identifier length] > 0) {
        bundleId = identifier;
    } else {
        bundleId = bundlePath.lastPathComponent.stringByDeletingPathExtension;
    }

    if (cache.count >= 128) [cache removeAllObjects];
    cache[bundlePath] = bundleId;
    return bundleId;
}

static NSString *frontmost(BOOL *available, NSMutableDictionary<NSString *, NSString *> *cache)
{
    static XYMemorystatusEntry *buf;
    static size_t cap;
    const size_t maxCapacity = 65536;

    *available = NO;
    const int needed = memorystatus_control(XYMemorystatusCmdGetPriorityList, 0, 0, NULL, 0);
    if (needed <= 0) return nil;

    size_t capacity = (size_t)needed + 512;
    if (capacity > maxCapacity) capacity = maxCapacity;
    if (cap < capacity) {
        XYMemorystatusEntry *grown = realloc(buf, capacity);
        if (!grown) return nil;
        buf = grown;
        cap = capacity;
    }

    const int filled = memorystatus_control(XYMemorystatusCmdGetPriorityList, 0, 0, buf, cap);
    if (filled <= 0 || (size_t)filled > cap) return nil;
    *available = YES;

    NSString *bestBundle = nil;
    BOOL bestActive = NO;
    pid_t bestPid = 0;
    for (size_t i = 0; i < (size_t)filled / sizeof(*buf); ++i) {
        const XYMemorystatusEntry e = buf[i];
        if (e.pid <= 0 || e.priority != XYJetsamPriorityForeground ||
            (e.state & XYMemorystatusSuspended)) continue;

        char path[XYProcPidPathMax];
        if (proc_pidpath(e.pid, path, sizeof(path)) <= 0) continue;
        path[sizeof(path) - 1] = '\0';

        NSString *bundle = bundleIdForAppPath(path, cache);
        if (!bundle) continue;

        const BOOL active = (e.state & XYMemorystatusActive) != 0;
        if (!bestBundle || (active && !bestActive) || (active == bestActive && e.pid > bestPid)) {
            bestBundle = bundle;
            bestActive = active;
            bestPid = e.pid;
        }
    }
    return bestBundle;
}

static void dispatchHint(NSDictionary *hints, NSString *name, int duration)
{
    if (![name isKindOfClass:[NSString class]]) return;
    NSDictionary *hint = XYDictionary(hints[name]);
    int code;
    if (XYInteger(hint[@"id"], 1, 7, &code)) (void)XYHint(code, duration);
}

static void dispatchRule(NSDictionary *hints, NSDictionary *rule, int fallbackDuration)
{
    int duration;
    if (!XYInteger(rule[@"duration_ms"], 50, 5000, &duration)) duration = fallbackDuration;
    dispatchHint(hints, rule[@"hint"], duration);
}

static void applyBrowserAndMediaDefaultsOnce(void)
{
    const CFStringRef safari = CFSTR("com.apple.mobilesafari");
    const CFStringRef coremedia = CFSTR("com.apple.coremedia");
    const CFStringRef video = CFSTR("com.apple.VideoProcessing");
    const CFStringRef user = kCFPreferencesCurrentUser;
    const CFStringRef host = kCFPreferencesAnyHost;
    CFPreferencesSetValue(CFSTR("WebKitExperimentalPreferPageRenderingUpdatesNear60fps"),
                          kCFBooleanFalse, safari, user, host);
    CFPreferencesSetValue(CFSTR("WebKitExperimentalPreferPageRenderingUpdatesNear60FPS"),
                          kCFBooleanFalse, safari, user, host);
    CFPreferencesSetValue(CFSTR("PreferPageRenderingUpdatesNear60fps"),
                          kCFBooleanFalse, safari, user, host);
    CFPreferencesSetValue(CFSTR("ThreadCountH264SWDecoder"), (__bridge CFNumberRef)@(6), coremedia, user, host);
    CFPreferencesSetValue(CFSTR("threading"), CFSTR("auto"), video, user, host);
    CFPreferencesSetValue(CFSTR("max-threads"), (__bridge CFNumberRef)@(6), video, user, host);

    @try {
        // Keep WebKit loaded for the lifetime of its Objective-C classes.
        if (dlopen("/System/Library/Frameworks/WebKit.framework/WebKit", RTLD_LAZY | RTLD_LOCAL)) {
            Class preferences = NSClassFromString(@"WKPreferences");
            for (NSString *name in @[@"_experimentalFeatures", @"_features"]) {
                @try {
                    SEL selector = NSSelectorFromString(name);
                    if (![preferences respondsToSelector:selector]) continue;
                    id features = ((id (*)(id, SEL))objc_msgSend)(preferences, selector);
                    if (![features conformsToProtocol:@protocol(NSFastEnumeration)]) continue;
                    for (id item in features) {
                        @try {
                            id key = [item valueForKey:@"key"];
                            if (![key isKindOfClass:[NSString class]] ||
                                [key rangeOfString:@"PreferPageRenderingUpdatesNear60"
                                           options:NSCaseInsensitiveSearch].location == NSNotFound) continue;
                            NSString *experimental = [@"WebKitExperimental" stringByAppendingString:key];
                            CFPreferencesSetValue((__bridge CFStringRef)experimental, kCFBooleanFalse, safari, user, host);
                            CFPreferencesSetValue((__bridge CFStringRef)key, kCFBooleanFalse, safari, user, host);
                        } @catch (__unused NSException *exception) {
                        }
                    }
                } @catch (__unused NSException *exception) {
                }
            }
        }
    } @catch (__unused NSException *exception) {
    }

    (void)CFPreferencesSynchronize(safari, user, host);
    (void)CFPreferencesSynchronize(coremedia, user, host);
    (void)CFPreferencesSynchronize(video, user, host);
}

int main(void)
{
    @autoreleasepool {
        signal(SIGTERM, stop);
        signal(SIGINT, stop);
        NSDictionary *policy = XYLoadPolicy(XYPolicyPath);
        if (!policy || XYApply(policy, policy[@"default_profile"])) {
            fputs("xuanyuan-schedd: could not load scheduling policy\n", stderr);
            return 1;
        }
        applyBrowserAndMediaDefaultsOnce();
        NSDictionary *hints = policy[@"hints"], *rules = policy[@"app_rules"];
        NSMutableDictionary<NSString *, NSString *> *bundleCache = [NSMutableDictionary dictionary];
        NSString *previous = nil;
        unsigned heavyPolls = 0;
        int prevDrr = 0;
        const int lock = open(XYCLIPath, O_RDONLY | O_CLOEXEC);
        if (lock < 0) return 1;
        while (!stopped) {
            useconds_t sleepFor = 150000;
            @autoreleasepool {
                char stats[384];
                if (!XYStats(stats)) {
                    const int drr = XYStat(stats, "drr"), busy = XYStat(stats, "gbusy");
                    const int hint = XYStat(stats, "hint"), remaining = XYStat(stats, "rem_ms");
                    if (drr <= 30) sleepFor = 500000;
                    if (XYStat(stats, "prof") > 0 && drr >= 0 && busy >= 0 && hint >= 0 && remaining >= 0 &&
                        flock(lock, LOCK_EX | LOCK_NB) == 0) {
                        BOOL available;
                        NSString *front = frontmost(&available, bundleCache);
                        const BOOL changed = available && front != previous && ![front isEqualToString:previous];
                        NSDictionary *rule = front ? XYDictionary(rules[front]) : nil;
                        heavyPolls = (front != nil && drr >= 120 && busy >= 600) ? (heavyPolls < 3 ? heavyPolls + 1 : 3) : 0;
                        int minimum = 0;
                        const BOOL game = [rule[@"hint"] isEqual:@"HIGH_LOAD_GAME"] &&
                            (!rule[@"gpu_busy_min"] || (XYInteger(rule[@"gpu_busy_min"], 0, 1000, &minimum) && busy >= minimum));
                        if (changed) {
                            NSString *event = front ? @"default_app_switch" : @"com.apple.springboard";
                            dispatchRule(hints, XYDictionary(rules[event]), front ? 1200 : 750);
                            previous = front;
                        } else if (prevDrr > 0 && prevDrr <= 30 && drr >= 120 && remaining == 0) {
                            dispatchHint(hints, @"INTERACTION", 600);
                        } else if (front != nil && drr > 60 && (game || heavyPolls >= 3) &&
                                   (remaining == 0 || (hint == 5 && remaining < 700))) {
                            dispatchHint(hints, @"HIGH_LOAD_GAME", 1800);
                        } else if (front != nil && [rule[@"browser_scroll"] isEqual:@YES] &&
                                   drr >= 120 && busy >= 120 &&
                                   (remaining == 0 || (hint == 4 && remaining < 250))) {
                            dispatchHint(hints, @"FAST_SCROLL", 600);
                        } else if (front != nil && remaining == 0 && drr <= 60 && busy >= 100 && busy <= 450 &&
                                   [rule[@"passive_media"] isEqual:@YES]) {
                            dispatchRule(hints, rule, 1500);
                        } else if (remaining == 0 && drr <= 10 && busy < 100) {
                            dispatchHint(hints, @"LOW_POWER_IDLE", 2000);
                        }
                        prevDrr = drr;
                        (void)flock(lock, LOCK_UN);
                    }
                } else {
                    sleepFor = 500000;
                }
            }
            if (!stopped) usleep(sleepFor);
        }
        close(lock);
    }
    return 0;
}
