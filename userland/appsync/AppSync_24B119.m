// SPDX-License-Identifier: GPL-3.0-or-later
// UniXNU 24B119 adaptation of AppSync's installation and FrontBoard strategy,
// plus FBSApplicationLibrary fallback for com.apple.springboard on union-mounted CoreServices.
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <dlfcn.h>
#include <stdio.h>
#include <unistd.h>
#import "Signing.h"

#define AS_VERIFIER "MICodeSigningVerifier"
#define AS_TRUST "FBSSignatureValidationService"

@interface NSObject (UniXNUAppSyncPrivate)
- (NSURL *)bundleURL;
- (id)bundle;
- (BOOL)allowAdhocSigning;
- (BOOL)verifyTrustCachePresence;
- (BOOL)performOnlineAuthorization;
- (BOOL)skipProfileIDValidation;
- (void)setAllowAdhocSigning:(BOOL)value;
- (void)setVerifyTrustCachePresence:(BOOL)value;
- (void)setPerformOnlineAuthorization:(BOOL)value;
- (void)setSkipProfileIDValidation:(BOOL)value;
+ (id)applicationProxyForBundleURL:(NSURL *)url;
+ (id)applicationProxyForIdentifier:(NSString *)identifier;
- (id)initWithApplicationProxy:(id)proxy;
- (id)_initWithBundleProxy:(id)proxy overrideURL:(NSURL *)url;
- (id)_initWithBundleIdentifier:(NSString *)identifier url:(NSURL *)url;
- (id)initWithURL:(NSURL *)url allowPlaceholder:(BOOL)allowPlaceholder error:(NSError **)error;
- (id)compatibilityObject;
@end

static BOOL (*originalValidation)(id, SEL, NSError **);
static NSUInteger (*originalTrust)(id, SEL, id);
static id (*originalAppInfoForBundleID)(id, SEL, NSString *);
static id gFallbackSystemAppInfo = nil;

static BOOL userBundle(NSURL *url) {
    if (![url isKindOfClass:[NSURL class]] || !url.isFileURL) return NO;
    NSString *path = url.URLByResolvingSymlinksInPath.URLByStandardizingPath.path;
    if (![path hasPrefix:@"/private/var/"] && ![path hasPrefix:@"/var/"]) return NO;
    for (NSString *component in path.pathComponents)
        if ([component hasSuffix:@".app"] && component.length > 4) return YES;
    return NO;
}

static BOOL validate(id self, SEL command, NSError **error) {
    id bundle = [self bundle];
    if (![bundle respondsToSelector:@selector(bundleURL)] || !userBundle([bundle bundleURL]))
        return originalValidation(self, command, error);
    BOOL adhoc = [self allowAdhocSigning], trust = [self verifyTrustCachePresence];
    BOOL online = [self performOnlineAuthorization], profile = [self skipProfileIDValidation];
    [self setAllowAdhocSigning:YES];
    [self setVerifyTrustCachePresence:NO];
    [self setPerformOnlineAuthorization:NO];
    [self setSkipProfileIDValidation:YES];
    @try {
        return ASValidateUserBundle([bundle bundleURL], ^BOOL(NSError **nativeError) {
            return originalValidation(self, command, nativeError);
        }, error);
    } @finally {
        [self setAllowAdhocSigning:adhoc];
        [self setVerifyTrustCachePresence:trust];
        [self setPerformOnlineAuthorization:online];
        [self setSkipProfileIDValidation:profile];
    }
}

static NSUInteger trustState(id self, SEL command, id application) {
    NSUInteger state = originalTrust(self, command, application);
    if (state == 8 || ![application respondsToSelector:@selector(bundleURL)]) return state;
    return userBundle([application bundleURL]) ? 8 : state;
}

static id synthesizeSpringBoardAppInfo(NSString *bundleID) {
    if (gFallbackSystemAppInfo) return gFallbackSystemAppInfo;
    NSURL *sbURL = [NSURL fileURLWithPath:@"/System/Library/CoreServices/SpringBoard.app" isDirectory:YES];
    Class infoCls = objc_getClass("SBApplicationInfo") ?: objc_getClass("FBSApplicationInfo");
    if (!infoCls) return nil;
    id info = nil;
    @try {
        Class proxyCls = objc_getClass("LSApplicationProxy");
        id proxy = nil;
        if ([proxyCls respondsToSelector:@selector(applicationProxyForBundleURL:)]) {
            proxy = [proxyCls applicationProxyForBundleURL:sbURL];
        }
        if (!proxy) {
            Class recCls = objc_getClass("LSApplicationRecord");
            if (recCls && [recCls instancesRespondToSelector:@selector(initWithURL:allowPlaceholder:error:)]) {
                NSError *err = nil;
                id rec = [[recCls alloc] initWithURL:sbURL allowPlaceholder:NO error:&err];
                if (rec && [rec respondsToSelector:@selector(compatibilityObject)]) {
                    proxy = [rec compatibilityObject];
                }
            }
        }
        if (proxy) {
            if ([infoCls instancesRespondToSelector:@selector(initWithApplicationProxy:)]) {
                info = [[infoCls alloc] initWithApplicationProxy:proxy];
            } else if ([infoCls instancesRespondToSelector:@selector(_initWithBundleProxy:overrideURL:)]) {
                info = [[infoCls alloc] _initWithBundleProxy:proxy overrideURL:sbURL];
            }
        }
        if (!info && [infoCls instancesRespondToSelector:@selector(_initWithBundleIdentifier:url:)]) {
            info = [[infoCls alloc] _initWithBundleIdentifier:bundleID url:sbURL];
        }
    } @catch (NSException *ex) {
        NSLog(@"[UniXNU AppSync] synthesizeSpringBoardAppInfo exception: %@", ex);
    }
    if (info) {
        gFallbackSystemAppInfo = info;
        NSLog(@"[UniXNU AppSync] synthesized _systemAppInfo (%@) for %@ from %@",
            NSStringFromClass([info class]), bundleID, sbURL.path);
    }
    return info;
}

static id hookedAppInfoForBundleID(id self, SEL command, NSString *bundleID) {
    id info = originalAppInfoForBundleID(self, command, bundleID);
    if (!info && [bundleID isEqualToString:@"com.apple.springboard"]) {
        info = synthesizeSpringBoardAppInfo(bundleID);
    }
    return info;
}

// --- SpringBoard non-Grape HID digitizer edge-gesture adapter ---
// Xiaomi 15 Ultra S3910 HID digitizer does not emit Apple Grape firmware edge flags (_edgeType == 4).
// Mirror Apple's own non-Grape path (ignoreHIDEdgeFlags = YES, shouldUseGrapeFlags = NO) so
// UIScreenEdgePanGestureRecognizer uses pure geometric screen-edge detection for Lock Screen unlock,
// Control Center, and bottom Home Bar swipe-up from apps.
static void (*origSetIgnoreHIDEdgeFlags)(id, SEL, BOOL);
static void (*origSetShouldUseGrapeFlags)(id, SEL, BOOL);

static void hookedSetIgnoreHIDEdgeFlags(id self, SEL cmd, BOOL ignored) {
    (void)ignored;
    if (origSetIgnoreHIDEdgeFlags) origSetIgnoreHIDEdgeFlags(self, cmd, YES);
}

static BOOL hookedGetIgnoreHIDEdgeFlags(id self, SEL cmd) {
    (void)self; (void)cmd;
    return YES;
}

static void hookedSetShouldUseGrapeFlags(id self, SEL cmd, BOOL useGrape) {
    (void)useGrape;
    if (origSetShouldUseGrapeFlags) origSetShouldUseGrapeFlags(self, cmd, NO);
}

static BOOL hookedGetUseGrapeFlagsFalse(id self, SEL cmd) {
    (void)self; (void)cmd;
    return NO;
}

static void installSpringBoardEdgeGestureFix(void) {
    dlopen("/System/Library/PrivateFrameworks/UIKitCore.framework/UIKitCore", RTLD_NOW);
    int installed = 0;
    Class settingsCls = objc_getClass("_UISEGestureFeatureSettings");
    if (settingsCls) {
        Method mSet = class_getInstanceMethod(settingsCls, sel_registerName("setIgnoreHIDEdgeFlags:"));
        if (mSet) {
            origSetIgnoreHIDEdgeFlags = (void (*)(id, SEL, BOOL))method_setImplementation(mSet, (IMP)hookedSetIgnoreHIDEdgeFlags);
            installed |= 1;
        }
        Method mGet = class_getInstanceMethod(settingsCls, sel_registerName("ignoreHIDEdgeFlags"));
        if (mGet) {
            method_setImplementation(mGet, (IMP)hookedGetIgnoreHIDEdgeFlags);
            installed |= 2;
        }
    }
    Class recCls = objc_getClass("_UIScreenEdgePanRecognizer");
    if (recCls) {
        Method mSetG = class_getInstanceMethod(recCls, sel_registerName("setShouldUseGrapeFlags:"));
        if (mSetG) {
            origSetShouldUseGrapeFlags = (void (*)(id, SEL, BOOL))method_setImplementation(mSetG, (IMP)hookedSetShouldUseGrapeFlags);
            installed |= 4;
        }
        Method mGetG = class_getInstanceMethod(recCls, sel_registerName("shouldUseGrapeFlags"));
        if (mGetG) {
            method_setImplementation(mGetG, (IMP)hookedGetUseGrapeFlagsFalse);
            installed |= 8;
        }
        Method mUseG = class_getInstanceMethod(recCls, sel_registerName("useGrapeFlags"));
        if (mUseG) {
            method_setImplementation(mUseG, (IMP)hookedGetUseGrapeFlagsFalse);
            installed |= 16;
        }
    }
    NSLog(@"[UniXNU AppSync] SpringBoard non-Grape edge-gesture adapter active (mask=0x%x)", installed);
}

static BOOL signature(Method method, const char *result, unsigned count, const char **args) {
    if (!method || method_getNumberOfArguments(method) != count + 2) return NO;
    char type[64];
    method_getReturnType(method, type, sizeof(type));
    if (strcmp(type, result)) return NO;
    for (unsigned i = 0; i < count; ++i) {
        method_getArgumentType(method, i + 2, type, sizeof(type));
        const char *plain = type;
        while (*plain && strchr("rnNoORV", *plain)) ++plain;
        if (strcmp(plain, args[i])) return NO;
    }
    return YES;
}

static void ensureSimplifiedChineseLocale(BOOL syncUserDefaults) {
    NSString *prefsDir = @"/var/mobile/Library/Preferences";
    NSString *plistPath = [prefsDir stringByAppendingPathComponent:@".GlobalPreferences.plist"];
    NSFileManager *fm = [NSFileManager defaultManager];
    [fm createDirectoryAtPath:prefsDir withIntermediateDirectories:YES attributes:nil error:nil];
    NSMutableDictionary *dict = [NSMutableDictionary dictionaryWithContentsOfFile:plistPath] ?: [NSMutableDictionary dictionary];
    NSArray *langs = dict[@"AppleLanguages"];
    NSString *locale = dict[@"AppleLocale"];
    BOOL needWrite = ![langs isKindOfClass:[NSArray class]] || langs.count == 0 ||
        ![langs.firstObject isKindOfClass:[NSString class]] ||
        ![(NSString *)langs.firstObject hasPrefix:@"zh-Hans"] ||
        ![locale isKindOfClass:[NSString class]] || ![locale isEqualToString:@"zh_CN"];
    if (needWrite) {
        NSArray *zhLangs = @[@"zh-Hans-CN", @"en-US"];
        dict[@"AppleLanguages"] = zhLangs;
        dict[@"AppleLocale"] = @"zh_CN";
        dict[@"NSLanguages"] = zhLangs;
        NSData *data = [NSPropertyListSerialization dataWithPropertyList:dict
                                                                  format:NSPropertyListBinaryFormat_v1_0
                                                                 options:0
                                                                   error:nil];
        if (data && [data writeToFile:plistPath atomically:YES]) {
            if (getuid() == 0) {
                chown("/var/mobile/Library/Preferences", 501, 501);
                chown(plistPath.fileSystemRepresentation, 501, 501);
            }
        }
        if (syncUserDefaults) {
            NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
            NSMutableDictionary *globalDomain = [[defaults persistentDomainForName:NSGlobalDomain] mutableCopy] ?: [NSMutableDictionary dictionary];
            globalDomain[@"AppleLanguages"] = zhLangs;
            globalDomain[@"AppleLocale"] = @"zh_CN";
            globalDomain[@"NSLanguages"] = zhLangs;
            [defaults setPersistentDomain:globalDomain forName:NSGlobalDomain];
            [defaults synchronize];
        }
        NSLog(@"[UniXNU AppSync] enforced Simplified Chinese locale (zh-Hans-CN / zh_CN)");
    }
}

__attribute__((constructor)) static void start(void) {
    @autoreleasepool {
        NSString *process = NSProcessInfo.processInfo.processName;
        if ([process isEqual:@"installd"] || [process isEqual:@"com.apple.MobileInstallationHelperService"]) {
            ensureSimplifiedChineseLocale(NO);
            dlopen("/System/Library/PrivateFrameworks/InstalledContentLibrary.framework/InstalledContentLibrary", RTLD_NOW);
            Class cls = objc_getClass(AS_VERIFIER);
            SEL selector = @selector(performValidationWithError:);
            Method method = class_getInstanceMethod(cls, selector);
            const char *arguments[] = {"^@"};
            const char *getters[] = {"allowAdhocSigning", "verifyTrustCachePresence", "performOnlineAuthorization", "skipProfileIDValidation"};
            const char *setters[] = {"setAllowAdhocSigning:", "setVerifyTrustCachePresence:", "setPerformOnlineAuthorization:", "setSkipProfileIDValidation:"};
            BOOL valid = signature(method, "B", 1, arguments) &&
                signature(class_getInstanceMethod(cls, @selector(bundle)), "@", 0, NULL);
            const char *boolean[] = {"B"};
            for (unsigned i = 0; i < 4; ++i)
                valid &= signature(class_getInstanceMethod(cls, sel_registerName(getters[i])), "B", 0, NULL) &&
                    signature(class_getInstanceMethod(cls, sel_registerName(setters[i])), "v", 1, boolean);
            if (!valid) { NSLog(@"[UniXNU AppSync] installation ABI mismatch; inactive"); return; }
            originalValidation = (void *)method_setImplementation(method, (IMP)validate);
            NSLog(@"[UniXNU AppSync] installation adapter active (all user bundles)");
        } else if ([process isEqual:@"SpringBoard"]) {
            ensureSimplifiedChineseLocale(YES);
            dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
            dlopen("/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices", RTLD_NOW);
            dlopen("/System/Library/PrivateFrameworks/FrontBoard.framework/FrontBoard", RTLD_NOW);
            Method method = class_getInstanceMethod(objc_getClass(AS_TRUST),
                @selector(trustStateForApplication:));
            const char *arguments[] = {"@"};
            if (!signature(method, "Q", 1, arguments)) {
                NSLog(@"[UniXNU AppSync] FrontBoard ABI mismatch; inactive"); return;
            }
            originalTrust = (void *)method_setImplementation(method, (IMP)trustState);
            // Guard against LaunchServices dropping com.apple.springboard on union-mounted CoreServices
            Class libCls = objc_getClass("FBSApplicationLibrary");
            Method appInfoM = class_getInstanceMethod(libCls, @selector(installedApplicationWithBundleIdentifier:));
            if (signature(appInfoM, "@", 1, arguments)) {
                originalAppInfoForBundleID = (void *)method_setImplementation(appInfoM, (IMP)hookedAppInfoForBundleID);
                NSLog(@"[UniXNU AppSync] FBSApplicationLibrary installedApplicationWithBundleIdentifier: guard active");
            }
            installSpringBoardEdgeGestureFix();
            NSLog(@"[UniXNU AppSync] FrontBoard adapter active (all user bundles)");
        }
    }
}
