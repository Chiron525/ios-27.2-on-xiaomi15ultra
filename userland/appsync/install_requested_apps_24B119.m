#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>
#import <dlfcn.h>
#import <fcntl.h>
#import <objc/runtime.h>
#import <pwd.h>
#import <spawn.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

@interface NSObject (UniXNUApplicationProxy)
+ (id)defaultWorkspace;
+ (id)applicationProxyForIdentifier:(NSString *)identifier;
- (NSArray *)allApplications;
- (NSString *)applicationIdentifier;
- (NSString *)bundleIdentifier;
- (NSURL *)bundleURL;
- (BOOL)isPlaceholder;
- (BOOL)registerApplication:(NSURL *)url;
- (BOOL)_LSPrivateRebuildApplicationDatabasesForSystemApps:(BOOL)system internal:(BOOL)internal user:(BOOL)user;
- (BOOL)openApplicationWithBundleID:(NSString *)bundleID;
@end

static NSString *const Installer = @"/usr/libexec/unixnu-appinst";
static NSString *const Intake = @"/private/var/ngpu/requested-apps-24B119";
extern char **environ;

struct unixnu_ipa_req {
    uint32_t block_off;
    uint32_t block_cnt;
};

struct unixnu_ipa_entry {
    uint32_t first_block;
    uint32_t size_bytes;
    uint8_t sha256[32];
} __attribute__((packed));

struct unixnu_ipa_header {
    char magic[8];
    uint32_t version;
    uint32_t count;
    struct unixnu_ipa_entry entries[16];
} __attribute__((packed));

static BOOL readIpaBlocks(uint32_t blockOff, uint32_t blockCnt, void *buf) {
    struct unixnu_ipa_req req = { blockOff, blockCnt };
    size_t outLen = (size_t)blockCnt * 4096U;
    int rc = sysctlbyname("kern.unixnu_ipa_read", buf, &outLen, &req, sizeof(req));
    return rc == 0 && outLen == (size_t)blockCnt * 4096U;
}

static NSDictionary *prepareInstallStaging(void) {
    const gid_t installerGroup = 33;
    const struct passwd *installer = getpwnam("_installd");
    if (geteuid() != 0 || !installer || installer->pw_uid != 33 || installer->pw_gid != installerGroup) {
        return @{@"status": @"unexpected install service account"};
    }
    int dir = open("/private/var/containers/Temp", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) return @{@"status": @"open failed", @"errno": @(errno)};
    @try {
        struct stat before;
        if (fstat(dir, &before)) return @{@"status": @"stat failed", @"errno": @(errno)};
        mode_t mode = before.st_mode & 07777;
        NSMutableDictionary *result = [@{@"uid": @(before.st_uid), @"before_gid": @(before.st_gid),
            @"before_mode": [NSString stringWithFormat:@"%04o", (unsigned)mode]} mutableCopy];
        if (before.st_uid == 0 && before.st_gid == installerGroup && mode == 0710) {
            result[@"status"] = @"ready";
        } else if (before.st_uid == 0 && (before.st_gid == 0 || before.st_gid == installerGroup) && mode == 0700) {
            if (fchown(dir, (uid_t)-1, installerGroup)) {
                result[@"status"] = @"group change failed";
                result[@"errno"] = @(errno);
            } else if (fchmod(dir, 0710)) {
                result[@"status"] = @"mode change failed";
                result[@"errno"] = @(errno);
            } else {
                result[@"status"] = @"repaired";
            }
        } else {
            result[@"status"] = @"unexpected directory metadata";
        }
        struct stat after;
        if (!fstat(dir, &after)) {
            result[@"gid"] = @(after.st_gid);
            result[@"mode"] = [NSString stringWithFormat:@"%04o", (unsigned)(after.st_mode & 07777)];
        }
        return result;
    } @finally {
        close(dir);
    }
}

static NSDictionary *bundleAtURL(NSString *identifier, NSURL *url, NSNumber *expectedBytes) {
    if (!url.isFileURL) return nil;
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfURL:[url URLByAppendingPathComponent:@"Info.plist"]];
    NSString *executable = info[@"CFBundleExecutable"];
    if (![info[@"CFBundleIdentifier"] isEqual:identifier] || !executable.length) return nil;
    NSString *program = [url.path stringByAppendingPathComponent:executable];
    struct stat metadata;
    if (stat(program.fileSystemRepresentation, &metadata) || !S_ISREG(metadata.st_mode) ||
        !(metadata.st_mode & 0111) || (expectedBytes && metadata.st_size != expectedBytes.longLongValue)) return nil;
    return @{@"bundle": identifier, @"path": url.path,
        @"version": info[@"CFBundleShortVersionString"] ?: @"",
        @"bundle_version": [info[@"CFBundleVersion"] description] ?: @""};
}

static id applicationWorkspace(void) {
    Class workspaceClass = objc_getClass("LSApplicationWorkspace");
    return [workspaceClass respondsToSelector:@selector(defaultWorkspace)]
        ? [workspaceClass defaultWorkspace] : nil;
}

static NSDictionary *workspaceApplications(void) {
    id workspace = applicationWorkspace();
    NSMutableDictionary *result = [NSMutableDictionary dictionary];
    if (![workspace respondsToSelector:@selector(allApplications)]) return result;
    for (id app in [workspace allApplications]) {
        NSString *identifier = [app respondsToSelector:@selector(bundleIdentifier)] ? [app bundleIdentifier] : nil;
        if (!identifier.length && [app respondsToSelector:@selector(applicationIdentifier)]) identifier = [app applicationIdentifier];
        if (identifier.length) result[identifier] = app;
    }
    return result;
}

static NSDictionary *registeredApp(NSString *identifier, NSDictionary *enumerated, NSNumber *expectedBytes) {
    Class proxyClass = objc_getClass("LSApplicationProxy");
    id proxy = enumerated[identifier];
    if (!proxy && [proxyClass respondsToSelector:@selector(applicationProxyForIdentifier:)])
        proxy = [proxyClass applicationProxyForIdentifier:identifier];
    if (![proxy respondsToSelector:@selector(bundleURL)]
        || ([proxy respondsToSelector:@selector(isPlaceholder)] && [proxy isPlaceholder])) return nil;
    return bundleAtURL(identifier, [proxy bundleURL], expectedBytes);
}

static BOOL requestedVersionMatches(NSDictionary *record, NSDictionary *requested) {
    if (!record) return NO;
    return [record[@"version"] isEqual:requested[@"version"]] &&
        (!requested[@"bundle_version"] || [record[@"bundle_version"] isEqual:requested[@"bundle_version"]]);
}

static NSUInteger registeredStockCount(NSArray *system, NSDictionary *stockFiles, NSDictionary *workspace) {
    NSUInteger result = 0;
    for (NSString *identifier in system) {
        if (registeredApp(identifier, workspace, stockFiles[identifier][@"bytes"])) result++;
    }
    return result;
}

static NSDictionary *refreshStockRegistry(NSArray *system, NSDictionary *stockFiles, NSArray *visibleFiles) {
    NSUInteger before = registeredStockCount(system, stockFiles, workspaceApplications());
    NSUInteger after = before;
    NSString *status = @"registered";
    if (before != system.count) {
        id registrar = applicationWorkspace();
        if (visibleFiles.count != system.count) {
            status = @"stock bundle view incomplete";
        } else if (![registrar respondsToSelector:@selector(_LSPrivateRebuildApplicationDatabasesForSystemApps:internal:user:)]) {
            status = @"system registration service unavailable";
        } else {
            @try {
                BOOL accepted = [registrar _LSPrivateRebuildApplicationDatabasesForSystemApps:YES internal:NO user:NO];
                status = accepted ? @"system rebuild accepted" : @"system rebuild refused";
                for (unsigned sample = 0; sample < 8; sample++) {
                    after = registeredStockCount(system, stockFiles, workspaceApplications());
                    if (after == system.count || !accepted) break;
                    sleep(1);
                }
            } @catch (NSException *problem) {
                status = problem.name;
            }
        }
    }
    return @{@"status": status, @"before": @(before), @"after": @(after), @"stock_files": @(visibleFiles.count)};
}

static NSString *hexSha256(const uint8_t hash[CC_SHA256_DIGEST_LENGTH]) {
    NSMutableString *s = [NSMutableString stringWithCapacity:64];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) [s appendFormat:@"%02x", hash[i]];
    return s;
}

static BOOL matchesArchive(NSURL *file, NSDictionary *item) {
    NSNumber *size = nil;
    if (![file getResourceValue:&size forKey:NSURLFileSizeKey error:NULL]
        || ![size isEqual:item[@"bytes"]]) return NO;
    FILE *input = fopen(file.fileSystemRepresentation, "rb");
    if (!input) return NO;
    CC_SHA256_CTX digest;
    CC_SHA256_Init(&digest);
    unsigned char bytes[65536], hash[CC_SHA256_DIGEST_LENGTH];
    size_t readCount;
    while ((readCount = fread(bytes, 1, sizeof(bytes), input)) > 0)
        CC_SHA256_Update(&digest, bytes, (CC_LONG)readCount);
    BOOL good = !ferror(input);
    fclose(input);
    CC_SHA256_Final(hash, &digest);
    return good && [hexSha256(hash) isEqual:item[@"sha256"]];
}

static NSString *extractFromWindow(const struct unixnu_ipa_header *hdr, NSUInteger idx, NSURL *local, NSDictionary *item) {
    if (matchesArchive(local, item)) return nil;
    if (!hdr || idx >= hdr->count) return @"IPA window header missing or index out of range";
    const struct unixnu_ipa_entry *ent = &hdr->entries[idx];
    uint64_t expectedBytes = [item[@"bytes"] unsignedLongLongValue];
    if (ent->size_bytes != expectedBytes) {
        return [NSString stringWithFormat:@"Window entry size %u != manifest %llu", ent->size_bytes, expectedBytes];
    }
    if (![hexSha256(ent->sha256) isEqual:item[@"sha256"]]) {
        return @"Window entry header SHA-256 differs from manifest";
    }
    int fd = open(local.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return [NSString stringWithFormat:@"open failed errno=%d", errno];
    const uint32_t chunkBlocks = 64;
    const size_t chunkBytes = (size_t)chunkBlocks * 4096U;
    uint8_t *buf = (uint8_t *)malloc(chunkBytes);
    if (!buf) { close(fd); return @"malloc failed"; }

    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    uint64_t remaining = expectedBytes;
    uint32_t curBlock = ent->first_block;
    NSString *problem = nil;
    while (remaining > 0) {
        uint32_t wantBlocks = (uint32_t)((remaining + 4095ULL) / 4096ULL);
        if (wantBlocks > chunkBlocks) wantBlocks = chunkBlocks;
        if (!readIpaBlocks(curBlock, wantBlocks, buf)) {
            problem = [NSString stringWithFormat:@"sysctl kern.unixnu_ipa_read failed at blk=%u cnt=%u errno=%d", curBlock, wantBlocks, errno];
            break;
        }
        size_t toWrite = (remaining < (uint64_t)wantBlocks * 4096ULL) ? (size_t)remaining : (size_t)wantBlocks * 4096U;
        size_t written = 0;
        while (written < toWrite) {
            ssize_t w = write(fd, buf + written, toWrite - written);
            if (w <= 0) {
                problem = [NSString stringWithFormat:@"write failed errno=%d", errno];
                break;
            }
            written += (size_t)w;
        }
        if (problem) break;
        CC_SHA256_Update(&ctx, buf, (CC_LONG)toWrite);
        remaining -= toWrite;
        curBlock += wantBlocks;
    }
    free(buf);
    close(fd);
    if (problem) {
        unlink(local.fileSystemRepresentation);
        return problem;
    }
    uint8_t actual[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(actual, &ctx);
    if (![hexSha256(actual) isEqual:item[@"sha256"]]) {
        unlink(local.fileSystemRepresentation);
        return @"Extracted IPA SHA-256 mismatch";
    }
    return nil;
}

static int installPackage(NSDictionary *item, NSURL *local, NSString *logPath) {
    NSString *identifier = item[@"bundle"];
    char *argv[] = {(char *)Installer.fileSystemRepresentation, (char *)identifier.UTF8String,
        (char *)local.fileSystemRepresentation, NULL};
    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (error) return -error;
    error = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, logPath.fileSystemRepresentation,
        O_WRONLY | O_CREAT | O_TRUNC, 0600);
    pid_t child = 0;
    if (!error) error = posix_spawn(&child, argv[0], &actions, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (error) return -error;
    int status;
    while (waitpid(child, &status, 0) < 0) if (errno != EINTR) return -errno;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -EINTR;
}

int main(void) {
    @autoreleasepool {
        NSDictionary *manifest = [NSDictionary dictionaryWithContentsOfFile:@"/usr/libexec/unixnu-requested-apps.plist"];
        NSArray *requested = manifest[@"apps"];
        NSArray *system = manifest[@"system"];
        NSDictionary *stockFiles = manifest[@"stock_files"];
        if (requested.count < 1 || requested.count > 8 || system.count < 1 || stockFiles.count != system.count) return 2;
        if (![NSFileManager.defaultManager createDirectoryAtPath:Intake withIntermediateDirectories:YES
            attributes:@{NSFilePosixPermissions: @0700} error:NULL]) return 3;
        if (!dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW)) return 4;

        NSString *build = NSProcessInfo.processInfo.operatingSystemVersionString;
        NSURL *intake = [NSURL fileURLWithPath:Intake isDirectory:YES];

        // Single-instance lock so StartInterval re-triggers cannot overlap an active install
        int lockFd = open([[intake URLByAppendingPathComponent:@".lock"].path fileSystemRepresentation], O_CREAT | O_RDWR, 0600);
        if (lockFd < 0 || flock(lockFd, LOCK_EX | LOCK_NB) != 0) {
            return 0;
        }

        NSDictionary *staging = [build hasSuffix:@"(Build 24B119)"] ? prepareInstallStaging() :
            @{@"status": @"different OS build", @"build": build ?: @""};

        // 1. Refresh 24B119 stock system apps mounted via owner-staged-apps=1
        NSMutableArray *visibleFiles = [NSMutableArray arrayWithCapacity:system.count];
        for (NSString *identifier in system) {
            NSDictionary *file = stockFiles[identifier];
            NSURL *url = [NSURL fileURLWithPath:file[@"path"] isDirectory:YES];
            if (bundleAtURL(identifier, url, file[@"bytes"])) [visibleFiles addObject:identifier];
        }
        NSDictionary *stockRefresh = refreshStockRegistry(system, stockFiles, visibleFiles);
        {
            NSData *payload = [NSJSONSerialization dataWithJSONObject:stockRefresh options:NSJSONWritingPrettyPrinted error:NULL];
            [payload writeToURL:[intake URLByAppendingPathComponent:@"stock-registration-repair.json"] atomically:YES];
        }

        // 2. Read offline UXIPAB01 header from UFS gap via kern.unixnu_ipa_read
        uint8_t hdrBlock[4096];
        BOOL hasWindow = readIpaBlocks(0, 1, hdrBlock) && memcmp(hdrBlock, "UXIPAB01", 8) == 0;
        const struct unixnu_ipa_header *hdr = hasWindow ? (const struct unixnu_ipa_header *)hdrBlock : NULL;
        if (hdr && (hdr->version != 1 || hdr->count == 0 || hdr->count > 16)) {
            hasWindow = NO;
            hdr = NULL;
        }

        // 3. Install each requested IPA if not already registered
        NSDictionary *workspace = workspaceApplications();
        NSMutableArray *apps = [NSMutableArray arrayWithCapacity:requested.count];
        for (NSUInteger idx = 0; idx < requested.count; idx++) {
            NSDictionary *item = requested[idx];
            NSString *identifier = item[@"bundle"];
            NSString *version = item[@"version"];
            NSString *name = [NSString stringWithFormat:@"%lu.ipa", (unsigned long)(idx + 1)];
            NSURL *local = [intake URLByAppendingPathComponent:name];
            NSDictionary *record = registeredApp(identifier, workspace, nil);
            if (requestedVersionMatches(record, item)) {
                [NSFileManager.defaultManager removeItemAtURL:local error:NULL];
                [apps addObject:@{@"bundle": identifier, @"registered": @YES,
                    @"version": version, @"bundle_version": record[@"bundle_version"],
                    @"path": record[@"path"], @"status": @"present"}];
                continue;
            }
            NSString *problem = extractFromWindow(hdr, idx, local, item);
            BOOL transferred = !problem;
            NSString *logPath = [local.path stringByAppendingString:@".install.log"];
            int status = transferred ? installPackage(item, local, logPath) : -ENOENT;
            if (status == 0) {
                for (unsigned wait = 0; wait < 15; wait++) {
                    record = registeredApp(identifier, workspaceApplications(), nil);
                    if (requestedVersionMatches(record, item)) break;
                    sleep(1);
                }
            }
            BOOL registered = requestedVersionMatches(record, item);
            if (registered) {
                [NSFileManager.defaultManager removeItemAtURL:local error:NULL];
            }
            NSString *diagnostic = @"";
            if (transferred) {
                NSFileHandle *log = [NSFileHandle fileHandleForReadingAtPath:logPath];
                NSData *data = [log readDataOfLength:4096];
                if (data.length) diagnostic = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: @"";
                [log closeFile];
            }
            [apps addObject:@{@"bundle": identifier, @"registered": @(registered), @"archive_verified": @(transferred),
                @"exit": @(status), @"version": record[@"version"] ?: @"",
                @"bundle_version": record[@"bundle_version"] ?: @"", @"path": record[@"path"] ?: @"",
                @"transfer_error": problem ?: @"", @"install_error": diagnostic}];
            // Flush incremental receipt after every app so partial progress is always preserved!
            NSData *inc = [NSJSONSerialization dataWithJSONObject:@{@"build": build ?: @"", @"window_present": @(hasWindow),
                @"requested": apps, @"install_staging": staging, @"uptime": @(NSProcessInfo.processInfo.systemUptime)}
                options:NSJSONWritingPrettyPrinted error:NULL];
            [inc writeToURL:[intake URLByAppendingPathComponent:@"ipa-receipt.json"] atomically:YES];
        }

        // 4. Final full receipt
        workspace = workspaceApplications();
        NSMutableArray *registered = [NSMutableArray array], *missing = [NSMutableArray array];
        for (NSString *identifier in system) {
            NSDictionary *file = stockFiles[identifier];
            NSDictionary *record = registeredApp(identifier, workspace, file[@"bytes"]);
            if (record) [registered addObject:record];
            else [missing addObject:identifier];
        }
        NSDictionary *receipt = @{@"build": build ?: @"", @"window_present": @(hasWindow),
            @"workspace_count": @(workspace.count), @"requested": apps,
            @"stock_registered_count": @(registered.count), @"stock_missing": missing,
            @"stock_visible_files_count": @(visibleFiles.count), @"stock_refresh": stockRefresh,
            @"install_staging": staging, @"uptime": @(NSProcessInfo.processInfo.systemUptime)};
        NSData *body = [NSJSONSerialization dataWithJSONObject:receipt options:NSJSONWritingPrettyPrinted error:NULL];
        if (body) [body writeToURL:[intake URLByAppendingPathComponent:@"receipt.json"] atomically:YES];

        // 5. Launch landscape verification app if configured & registered
        NSString *launchTest = [manifest[@"launch_test_bundle"] isKindOfClass:NSString.class]
            ? manifest[@"launch_test_bundle"] : nil;
        if (launchTest.length && registeredApp(launchTest, workspace, nil)) {
            NSURL *launchMarker = [intake URLByAppendingPathComponent:@"launch-test-receipt.json"];
            if (![NSFileManager.defaultManager fileExistsAtPath:launchMarker.path]) {
                BOOL lsOk = NO;
                int sbsRc = -1;
                typedef int (*SbsLaunchFn)(CFStringRef, Boolean);
                SbsLaunchFn sbsLaunch = NULL;
                void *sbs = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_NOW);
                if (sbs) sbsLaunch = (SbsLaunchFn)dlsym(sbs, "SBSLaunchApplicationWithIdentifier");
                id ws = applicationWorkspace();
                for (unsigned attempt = 0; attempt < 3; attempt++) {
                    if ([ws respondsToSelector:@selector(openApplicationWithBundleID:)]) {
                        lsOk = [ws openApplicationWithBundleID:launchTest];
                    }
                    if (!lsOk && sbsLaunch) {
                        sbsRc = sbsLaunch((__bridge CFStringRef)launchTest, false);
                    }
                    if (lsOk || sbsRc == 0) break;
                    sleep(5);
                }
                NSDictionary *launchReceipt = @{
                    @"bundle": launchTest,
                    @"uptime": @(NSProcessInfo.processInfo.systemUptime),
                    @"ls_ok": @(lsOk),
                    @"sbs_rc": @(sbsRc),
                };
                NSData *lbody = [NSJSONSerialization dataWithJSONObject:launchReceipt options:NSJSONWritingPrettyPrinted error:NULL];
                if (lbody) [lbody writeToURL:launchMarker atomically:YES];
            }
        }
        close(lockFd);
        return 0;
    }
}
