#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

static NSString *const XYPolicyPath = @"/usr/libexec/xuanyuan-android-sched-policy.json";
static const char XYCLIPath[] = "/usr/libexec/xy-schedctl";

typedef struct {
    const char *name;
    int min;
    int max;
    BOOL zero;
} XYKnob;

static const XYKnob XYKnobs[] = {
    {"gpu_touch_mhz", 160, 832, NO}, {"gpu_idle_ms", 40, 300, NO},
    {"drr_idle_ms", 110, 2000, YES}, {"d0_min_mhz", 384, 3532, YES},
    {"d0_max_mhz", 384, 3532, YES}, {"d1_min_mhz", 1017, 4320, YES},
    {"d1_max_mhz", 1017, 4320, YES},
};

enum { XYKnobCount = sizeof(XYKnobs) / sizeof(XYKnobs[0]) };

static inline int XYRead(const char *name, int *value)
{
    size_t size = sizeof(*value);
    return sysctlbyname(name, value, &size, NULL, 0);
}

static inline int XYWrite(const char *name, int value)
{
    return sysctlbyname(name, NULL, NULL, &value, sizeof(value));
}

static inline int XYHint(int hint, int duration)
{
    return XYWrite("kern.xy_sched_hint", hint | (duration << 8));
}

static inline int XYStats(char stats[384])
{
    size_t length = 384;
    int result = sysctlbyname("kern.xy_sched_stats", stats, &length, NULL, 0);
    stats[383] = '\0';
    return result;
}

static inline int XYStat(const char *stats, const char *key)
{
    const size_t n = strlen(key);
    while (stats && *stats) {
        if (strncmp(stats, key, n) == 0 && stats[n] == '=') {
            int value = -1;
            (void)sscanf(stats + n + 1, "%d", &value);
            return value;
        }
        stats = strchr(stats, ' ');
        if (stats) ++stats;
    }
    return -1;
}

static inline NSDictionary *XYDictionary(id value)
{
    return [value isKindOfClass:[NSDictionary class]] ? value : nil;
}

static inline BOOL XYInteger(id value, int min, int max, int *out)
{
    if (![value isKindOfClass:[NSNumber class]] ||
        CFGetTypeID((__bridge CFTypeRef)value) == CFBooleanGetTypeID()) return NO;
    const double number = [value doubleValue];
    if (!(number >= min && number <= max) || number != (int)number) return NO;
    *out = (int)number;
    return YES;
}

static inline NSDictionary *XYLoadPolicy(NSString *path)
{
    NSData *data = [NSData dataWithContentsOfFile:path];
    if (!data.length || data.length > 65536) return nil;
    id json = [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];
    NSDictionary *policy = XYDictionary(json);
    int version;
    if (!XYInteger(policy[@"schema_version"], 1, 1, &version) ||
        !XYDictionary(policy[@"defaults"]) || !XYDictionary(policy[@"profiles"]) ||
        !XYDictionary(policy[@"hints"]) || !XYDictionary(policy[@"perflock_map"]) ||
        !XYDictionary(policy[@"app_rules"]) ||
        ![policy[@"default_profile"] isKindOfClass:[NSString class]]) return nil;
    return policy;
}

static inline void XYKnobName(char name[64], const XYKnob *knob)
{
    snprintf(name, 64, "kern.xy_sched_%s", knob->name);
}

static inline int XYApply(NSDictionary *policy, NSString *profile)
{
    NSArray *profiles = @[@"legacy", @"balanced", @"performance", @"powersave"];
    const NSUInteger index = [profiles indexOfObject:profile];
    if (index == NSNotFound) {
        errno = EINVAL;
        return -1;
    }
    NSDictionary *selected = XYDictionary(XYDictionary(policy[@"profiles"])[profile]);
    NSDictionary *defaults = XYDictionary(policy[@"defaults"]);
    NSDictionary *overrides = XYDictionary(selected[@"overrides"]);
    int idValue, values[XYKnobCount], previous[XYKnobCount];
    if (!defaults || !overrides || !XYInteger(selected[@"id"], (int)index, (int)index, &idValue)) {
        errno = EINVAL;
        return -1;
    }
    char names[XYKnobCount][64];
    for (unsigned i = 0; i < XYKnobCount; ++i) {
        const XYKnob *knob = &XYKnobs[i];
        NSString *key = @(knob->name);
        id value = overrides[key] ?: defaults[key];
        if (!XYInteger(value, knob->zero ? 0 : knob->min, knob->max, &values[i]) ||
            (values[i] && values[i] < knob->min)) {
            errno = EINVAL;
            return -1;
        }
        XYKnobName(names[i], knob);
        if (XYRead(names[i], &previous[i])) return -1;
    }
    int oldProfile, oldLoaded;
    if (XYRead("kern.xy_sched_profile", &oldProfile) ||
        XYRead("kern.xy_sched_policy_loaded", &oldLoaded) ||
        XYWrite("kern.xy_sched_policy_loaded", 0)) return -1;
    unsigned written = 0;
    while (written < XYKnobCount && !XYWrite(names[written], values[written])) ++written;
    if (written == XYKnobCount && !XYWrite("kern.xy_sched_profile", idValue) &&
        !XYWrite("kern.xy_sched_policy_loaded", 1)) return 0;

    const int error = errno;
    while (written) {
        --written;
        (void)XYWrite(names[written], previous[written]);
    }
    (void)XYWrite("kern.xy_sched_profile", oldProfile);
    (void)XYWrite("kern.xy_sched_policy_loaded", oldLoaded);
    errno = error;
    return -1;
}
