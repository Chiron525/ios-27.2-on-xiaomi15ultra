#import "xy_sched_policy.h"

#include <limits.h>
#include <stdlib.h>
#include <sys/proc.h>

static BOOL number(const char *arg, int base, unsigned max, unsigned *value)
{
    if (!arg[0] || arg[0] == '-' || arg[0] == '+' || arg[0] == ' ') return NO;
    char *end;
    errno = 0;
    const unsigned long n = strtoul(arg, &end, base);
    if (errno || *end || end == arg || n > max) return NO;
    *value = (unsigned)n;
    return YES;
}

static int hintID(NSString *input)
{
    unsigned n;
    if (number(input.UTF8String, 10, 7, &n)) return (int)n;
    NSDictionary *names = @{
        @"CLEAR": @0, @"INTERACTION": @1, @"LAUNCH": @2, @"ANIM": @3, @"ANIM_TRANSITION": @3,
        @"SCROLL": @4, @"FAST_SCROLL": @4, @"GAME": @5, @"HIGH_LOAD_GAME": @5,
        @"IDLE": @6, @"LOW_POWER_IDLE": @6, @"VIDEO": @7, @"VIDEO_PLAYBACK": @7,
    };
    NSNumber *value = names[input.uppercaseString];
    return value ? value.intValue : -1;
}

static int scheddRunning(void)
{
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0};
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        size_t size = 0;
        if (sysctl(mib, 4, NULL, &size, NULL, 0)) return -1;
        size += 16 * sizeof(struct kinfo_proc);
        struct kinfo_proc *procs = malloc(size);
        if (!procs) return -1;
        int result = sysctl(mib, 4, procs, &size, NULL, 0);
        const int error = errno;
        if (!result) {
            for (size_t i = 0; i < size / sizeof(*procs); ++i) {
                if (!strcmp(procs[i].kp_proc.p_comm, "xuanyuan-schedd")) {
                    result = 1;
                    break;
                }
            }
        }
        free(procs);
        errno = error;
        if (result >= 0 || error != ENOMEM) return result;
    }
    return -1;
}

static int usage(void)
{
    fputs("Usage: xy-schedctl status | apply-policy [json_path] | dump-policy [json_path] | "
          "profile <name|0..3> | hint <name|0..7> [duration_ms] | "
          "perflock <opcode_hex> <value> [duration_ms]\n"
          "PerfLock frequency values use MHz (or kHz for values >= 100000). Frequency overrides persist.\n",
          stderr);
    return 2;
}

static int failure(const char *operation)
{
    fprintf(stderr, "xy-schedctl: %s: %s\n", operation, strerror(errno));
    return 1;
}

static int perflock(NSDictionary *policy, unsigned opcode, unsigned value, unsigned duration)
{
    NSString *key = [NSString stringWithFormat:@"0x%08x", opcode];
    NSDictionary *action = XYDictionary(XYDictionary(policy[@"perflock_map"])[key]);
    NSString *hint = !value && action[@"zero_value_hint"] ? action[@"zero_value_hint"] : action[@"hint"];
    if ([hint isKindOfClass:[NSString class]]) {
        const int code = hintID(hint);
        if (code < 0) return usage();
        return XYHint(code, (int)duration) ? failure("kern.xy_sched_hint") : 0;
    }
    NSString *sysctlName = action[@"sysctl"];
    for (unsigned i = 0; i < XYKnobCount; ++i) {
        const XYKnob *knob = &XYKnobs[i];
        char name[64];
        XYKnobName(name, knob);
        if (![sysctlName isEqual:@(name)]) continue;
        if (value >= 100000) value /= 1000;
        if (!(knob->zero && value == 0) && (value < (unsigned)knob->min || value > (unsigned)knob->max)) {
            errno = ERANGE;
            return failure(name);
        }
        return XYWrite(name, (int)value) ? failure(name) : 0;
    }
    fputs("xy-schedctl: unsupported PerfLock opcode\n", stderr);
    return 2;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc < 2) return usage();
        const char *command = argv[1];
        if (!strcmp(command, "status") && argc == 2) {
            char stats[384];
            int loaded;
            if (XYStats(stats) || XYRead("kern.xy_sched_policy_loaded", &loaded)) return failure("status sysctl");
            const int running = scheddRunning();
            if (running < 0) return failure("process lookup");
            printf("%s\npolicy_loaded=%d\nschedd_running=%d\n", stats, loaded, running);
            return 0;
        }
        if (!strcmp(command, "hint") && (argc == 3 || argc == 4)) {
            NSString *arg = [NSString stringWithUTF8String:argv[2]];
            const int idValue = arg ? hintID(arg) : -1;
            unsigned duration = 0;
            if (idValue < 0 || (argc == 4 && !number(argv[3], 10, 65535, &duration))) return usage();
            return XYHint(idValue, (int)duration) ? failure("kern.xy_sched_hint") : 0;
        }

        BOOL apply = !strcmp(command, "apply-policy"), dump = !strcmp(command, "dump-policy");
        BOOL profile = !strcmp(command, "profile"), perf = !strcmp(command, "perflock");
        if (!(((apply || dump) && argc <= 3) || (profile && argc == 3) ||
              (perf && (argc == 4 || argc == 5)))) return usage();
        NSString *path = (apply || dump) && argc == 3 ? [NSString stringWithUTF8String:argv[2]] : XYPolicyPath;
        NSDictionary *policy = path ? XYLoadPolicy(path) : nil;
        if (!policy) {
            fputs("xy-schedctl: unreadable or invalid scheduling policy\n", stderr);
            return 1;
        }
        if (dump) {
            NSData *json = [NSJSONSerialization dataWithJSONObject:policy
                options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:NULL];
            if (!json || fwrite(json.bytes, 1, json.length, stdout) != json.length || putchar('\n') == EOF)
                return failure("dump-policy");
            return 0;
        }
        if (perf) {
            unsigned opcode, value, duration = 0;
            if (!number(argv[2], 16, UINT_MAX, &opcode) || !number(argv[3], 10, UINT_MAX, &value) ||
                (argc == 5 && !number(argv[4], 10, 65535, &duration))) return usage();
            return perflock(policy, opcode, value, duration);
        }
        NSString *selected = policy[@"default_profile"];
        if (profile) {
            NSArray *names = @[@"legacy", @"balanced", @"performance", @"powersave"];
            unsigned n;
            selected = number(argv[2], 10, 3, &n) ? names[n] : [NSString stringWithUTF8String:argv[2]].lowercaseString;
            if (!selected || ![names containsObject:selected]) return usage();
        }
        return XYApply(policy, selected) ? failure(command) : 0;
    }
}
