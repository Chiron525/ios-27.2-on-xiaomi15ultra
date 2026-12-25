// SPDX-License-Identifier: GPL-3.0-or-later
// One-shot boot guard (runs once at boot as root, ~5ms when healthy):
// Ensures com.apple.springboard is registered in LaunchServices (repairs via
// registerApplication: or _LSPrivateRebuildApplicationDatabasesForSystemApps:YES internal:YES user:YES
// if an unclean reboot or union-mounted CoreServices dropped it).
#import <Foundation/Foundation.h>
#import <dlfcn.h>
#import <objc/runtime.h>
#include <unistd.h>

@interface NSObject (UniXNULSGuard)
+ (id)defaultWorkspace;
+ (id)applicationProxyForIdentifier:(NSString *)identifier;
- (NSURL *)bundleURL;
- (BOOL)isPlaceholder;
- (BOOL)registerApplication:(NSURL *)url;
- (BOOL)_LSPrivateRebuildApplicationDatabasesForSystemApps:(BOOL)system internal:(BOOL)internal user:(BOOL)user;
@end

static BOOL isSpringBoardRegistered(void) {
    Class proxyCls = objc_getClass("LSApplicationProxy");
    id proxy = [proxyCls respondsToSelector:@selector(applicationProxyForIdentifier:)]
        ? [proxyCls applicationProxyForIdentifier:@"com.apple.springboard"] : nil;
    if (![proxy respondsToSelector:@selector(bundleURL)]) return NO;
    if ([proxy respondsToSelector:@selector(isPlaceholder)] && [proxy isPlaceholder]) return NO;
    NSURL *url = [proxy bundleURL];
    return url.isFileURL && [url.path isEqualToString:@"/System/Library/CoreServices/SpringBoard.app"];
}

int main(void) {
    @autoreleasepool {
        if (!dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW)) return 1;
        if (isSpringBoardRegistered()) return 0;

        Class wsCls = objc_getClass("LSApplicationWorkspace");
        id ws = [wsCls respondsToSelector:@selector(defaultWorkspace)] ? [wsCls defaultWorkspace] : nil;
        NSURL *sbURL = [NSURL fileURLWithPath:@"/System/Library/CoreServices/SpringBoard.app" isDirectory:YES];

        BOOL regOk = NO, rebuildOk = NO;
        for (unsigned attempt = 0; attempt < 3 && !isSpringBoardRegistered(); ++attempt) {
            if ([ws respondsToSelector:@selector(registerApplication:)]) {
                regOk = [ws registerApplication:sbURL];
            }
            if (isSpringBoardRegistered()) break;
            if ([ws respondsToSelector:@selector(_LSPrivateRebuildApplicationDatabasesForSystemApps:internal:user:)]) {
                rebuildOk = [ws _LSPrivateRebuildApplicationDatabasesForSystemApps:YES internal:YES user:YES];
            }
            for (unsigned wait = 0; wait < 8 && !isSpringBoardRegistered(); ++wait) sleep(1);
        }
        NSDictionary *report = @{
            @"registered_after": @(isSpringBoardRegistered()),
            @"register_ok": @(regOk),
            @"rebuild_ok": @(rebuildOk),
            @"uptime": @(NSProcessInfo.processInfo.systemUptime),
        };
        NSData *json = [NSJSONSerialization dataWithJSONObject:report options:NSJSONWritingPrettyPrinted error:NULL];
        if (json) [json writeToFile:@"/private/var/ngpu/sb-ls-guard.json" atomically:YES];
        return isSpringBoardRegistered() ? 0 : 2;
    }
}
