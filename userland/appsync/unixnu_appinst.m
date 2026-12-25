// SPDX-License-Identifier: GPL-3.0-or-later
// The 24A446 backend for the UniXNU appinst command.
#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>
#import <dlfcn.h>
#import <objc/runtime.h>

@interface NSObject (UniXNUAppInstall)
+ (id)defaultWorkspace;
+ (id)installerWithProgressBlock:(id)progress;
- (id)initWithBundleID:(NSString *)identifier;
- (id)initWithLegacyOptionsDictionary:(NSDictionary *)options;
- (BOOL)installApplication:(NSURL *)url withOptions:(NSDictionary *)options error:(NSError **)error;
- (void)installURL:(NSURL *)url identity:(id)identity targetingDomain:(NSUInteger)domain
       withOptions:(id)options returningResultInfo:(BOOL)returnDetails
        completion:(void (^)(BOOL, id, id, NSError *))completion;
@end

static NSError *fail(NSInteger code, NSString *message) {
    return [NSError errorWithDomain:@"org.unixnu.appinst" code:code
                           userInfo:@{NSLocalizedDescriptionKey: message}];
}

static BOOL checkedClientABI(Class cls) {
    SEL selector = @selector(installURL:identity:targetingDomain:withOptions:returningResultInfo:completion:);
    Method method = class_getInstanceMethod(cls, selector);
    if (!method || method_getNumberOfArguments(method) != 8) return NO;
    const char *types[] = {"v", "@", "@", "Q", "@", "B", "@?"};
    char actual[32];
    method_getReturnType(method, actual, sizeof actual);
    if (strcmp(actual, types[0])) return NO;
    for (unsigned index = 1; index < sizeof(types) / sizeof(types[0]); ++index) {
        method_getArgumentType(method, index + 1, actual, sizeof actual);
        if (strcmp(actual, types[index])) return NO;
    }
    return YES;
}

static BOOL installWithMobileInstallation(NSURL *url, NSString *identifier, NSDictionary *legacy,
                                           NSError **error, BOOL *pending) {
    void *content = dlopen("/System/Library/PrivateFrameworks/InstalledContentLibrary.framework/InstalledContentLibrary", RTLD_NOW);
    void *framework = dlopen("/System/Library/PrivateFrameworks/MobileInstallation.framework/MobileInstallation", RTLD_NOW);
    Class clientClass = objc_getClass("MIInstallerClient");
    Class optionsClass = objc_getClass("MIInstallOptions");
    Class identityClass = objc_getClass("MIAppIdentity");
    NSString *(*domainName)(NSUInteger) = content ? dlsym(content, "MIStringForInstallationDomain") : NULL;
    const NSUInteger defaultDomain = 1;
    if (!framework || !domainName || ![domainName(defaultDomain) isEqual:@"MIInstallationDomainDefault"] ||
        ![clientClass respondsToSelector:@selector(installerWithProgressBlock:)] ||
        ![optionsClass instancesRespondToSelector:@selector(initWithLegacyOptionsDictionary:)] ||
        ![identityClass instancesRespondToSelector:@selector(initWithBundleID:)] || !checkedClientABI(clientClass)) {
        *error = fail(3, @"Unsupported MobileInstallation interface");
        return NO;
    }
    id identity = [[identityClass alloc] initWithBundleID:identifier];
    id options = [[optionsClass alloc] initWithLegacyOptionsDictionary:legacy];
    id client = [clientClass installerWithProgressBlock:nil];
    if (!identity || !options || !client) {
        *error = fail(4, @"Could not create MobileInstallation request");
        return NO;
    }
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block BOOL installed = NO;
    __block NSError *failure = nil;
    [client installURL:url identity:identity targetingDomain:defaultDomain withOptions:options returningResultInfo:NO
        completion:^(BOOL success, __unused id reference, __unused id result, NSError *problem) {
            installed = success && !problem;
            failure = problem;
            dispatch_semaphore_signal(done);
        }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 90 * NSEC_PER_SEC))) {
        *pending = YES;
        *error = fail(5, @"MobileInstallation did not complete within 90 seconds");
        return NO;
    }
    *error = failure ?: (installed ? nil : fail(6, @"MobileInstallation refused the request"));
    return installed;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2 && argc != 3) {
            fprintf(stderr, "usage: unixnu-appinst [BUNDLE_ID] FILE.ipa\n");
            return 2;
        }
        NSString *identifier = argc == 3 ? @(argv[1]) : nil;
        NSDictionary *options = identifier.length ? @{@"CFBundleIdentifier": identifier, @"ApplicationType": @"User"} :
            @{@"ApplicationType": @"User"};
        dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
        Class cls = objc_getClass("LSApplicationWorkspace");
        id workspace = [cls respondsToSelector:@selector(defaultWorkspace)] ? [cls defaultWorkspace] : nil;
        if (![workspace respondsToSelector:@selector(installApplication:withOptions:error:)]) return 3;

        NSFileManager *files = NSFileManager.defaultManager;
        NSString *directory = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
        NSError *error = nil;
        if (![files createDirectoryAtPath:directory withIntermediateDirectories:NO
              attributes:@{NSFilePosixPermissions: @0755} error:&error]) {
            fprintf(stderr, "Unable to prepare installer directory: %s\n", error.description.UTF8String);
            return 4;
        }
        NSString *staged = [directory stringByAppendingPathComponent:@"install.ipa"];
        BOOL installed = NO, pending = NO;
        @try {
            // The installer may consume its input. Preserve the verified IPA.
            if ([files copyItemAtPath:@(argv[argc - 1]) toPath:staged error:&error]) {
                NSURL *url = [NSURL fileURLWithPath:staged];
                installed = [workspace installApplication:url withOptions:options error:&error];
                if (!installed && identifier.length && [error.domain isEqual:NSOSStatusErrorDomain] && error.code == -4) {
                    fprintf(stderr, "The legacy entry point is unavailable. Using the 24A446 MobileInstallation client.\n");
                    installed = installWithMobileInstallation(url, identifier, options, &error, &pending);
                }
            }
            if (!installed) fprintf(stderr, "Install failed: %s\n", error.description.UTF8String ?: "(no error details)");
        } @catch (NSException *exception) {
            fprintf(stderr, "Install exception: %s\n", exception.description.UTF8String ?: "(no exception details)");
        } @finally {
            if (!pending) [files removeItemAtPath:directory error:NULL];
        }
        return installed ? 0 : 1;
    }
}
