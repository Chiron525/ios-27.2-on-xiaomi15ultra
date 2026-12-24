#import <Foundation/Foundation.h>
#import <CoreLocation/CoreLocation.h>
#import <objc/message.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <time.h>
#include <math.h>
#include <notify.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <signal.h>
#include <sys/sysctl.h>
#include <unistd.h>

@interface CLLocationManager (Wave78EffectiveBundle)
- (instancetype)initWithEffectiveBundleIdentifier:(NSString *)identifier;
- (instancetype)initWithEffectiveBundlePath:(NSString *)path;
@end

@protocol Wave78LocationSimulation <NSObject>
- (id)connection;
- (void)setLocationDeliveryBehavior:(unsigned char)behavior;
- (void)setLocationRepeatBehavior:(unsigned char)behavior;
- (void)clearSimulatedLocations;
- (void)appendSimulatedLocation:(CLLocation *)location;
- (void)startLocationSimulation;
- (void)stopLocationSimulation;
- (void)flush;
@end

static volatile sig_atomic_t stopping;

static void handleSignal(int signo) {
    (void)signo;
    stopping = 1;
}

static NSDictionary<NSString *, NSString *> *readGpsState(void) {
    char summary[2816];
    size_t size = sizeof(summary);
    if (sysctlbyname("kern.xuanyuan_gps_state", summary, &size, NULL, 0) != 0 ||
        !size || size > sizeof(summary) || summary[size - 1] != '\0') return nil;
    NSString *value = @(summary);
    NSMutableDictionary *state = [NSMutableDictionary dictionary];
    for (NSString *token in [value componentsSeparatedByString:@" "]) {
        NSRange split = [token rangeOfString:@"="];
        if (split.location != NSNotFound)
            state[[token substringToIndex:split.location]] = [token substringFromIndex:NSMaxRange(split)];
    }
    return state;
}

static id<Wave78LocationSimulation> openSimulation(BOOL *available) {
    Class managerClass = NSClassFromString(@"CLSimulationManager");
    *available = managerClass != Nil;
    if (!*available) return nil;
    id<Wave78LocationSimulation> manager = [[managerClass alloc] init];
    if (![manager respondsToSelector:@selector(clearSimulatedLocations)] ||
        ![manager respondsToSelector:@selector(appendSimulatedLocation:)] ||
        ![manager respondsToSelector:@selector(startLocationSimulation)] ||
        ![manager respondsToSelector:@selector(stopLocationSimulation)] ||
        ![manager respondsToSelector:@selector(flush)]) {
        *available = NO;
        return nil;
    }
    if ([manager respondsToSelector:@selector(setLocationDeliveryBehavior:)])
        [manager setLocationDeliveryBehavior:1];
    if ([manager respondsToSelector:@selector(setLocationRepeatBehavior:)])
        [manager setLocationRepeatBehavior:0];
    return manager;
}

static void stopSimulation(id<Wave78LocationSimulation> manager) {
    @try {
        [manager stopLocationSimulation];
        [manager clearSimulatedLocations];
        [manager flush];
    } @catch (NSException *exception) {
        NSLog(@"xuanyuan-gnssd stop: %@", exception.reason);
    }
}

static NSString *const ownClient = @"org.unixnu.xuanyuan-gnssd";
static const char *const demandNotification = "org.unixnu.gps.demand";
static const char *const ctrlName = "kern.xuanyuan_gps_ctrl";

typedef CFTypeRef (*CopyLocationStatus)(void);

static BOOL servicesEnabled(void) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return [CLLocationManager locationServicesEnabled];
#pragma clang diagnostic pop
}

static void authorizeLocationClients(void) {
    Class cls = CLLocationManager.class;
    for (NSString *client in @[@"com.apple.Maps", @"com.apple.mobilesafari", @"com.apple.WebBrowsingServices",
        @"/System/Library/LocationBundles/WebBrowsingServices.bundle", @"com.apple.compass",
        @"com.apple.weather", @"org.unixnu.autotest", ownClient,
        @"com.apple.mobilecal", @"com.apple.mobilecal.widget", @"com.apple.CalendarWidget",
        @"com.apple.Maps.GeneralMapsWidget", @"com.apple.Maps.SiriTrafficIncidents",
        @"com.apple.weather.widget", @"com.apple.weather.WeatherIntents",
        @"com.apple.weather.WeatherAppIntents", @"com.apple.mobilesafari.SafariWidgetExtension"]) {
        BOOL isPath = [client hasPrefix:@"/"];
        SEL status = isPath ? NSSelectorFromString(@"authorizationStatusForBundlePath:")
                            : NSSelectorFromString(@"authorizationStatusForBundleIdentifier:");
        SEL authorize = isPath ? NSSelectorFromString(@"setAuthorizationStatusByType:forBundlePath:")
                               : NSSelectorFromString(@"setAuthorizationStatusByType:forBundleIdentifier:");
        if (![cls respondsToSelector:status] || ![cls respondsToSelector:authorize]) continue;
        int value = ((int (*)(id, SEL, id))objc_msgSend)(cls, status, client);
        if (value == kCLAuthorizationStatusNotDetermined)
            ((void (*)(id, SEL, int, id))objc_msgSend)(cls, authorize, kCLAuthorizationStatusAuthorizedAlways, client);
    }
    SEL widget = NSSelectorFromString(@"setAuthorizedForWidgetUpdates:forBundleIdentifier:");
    SEL authorize = NSSelectorFromString(@"setAuthorizationStatusByType:forBundleIdentifier:");
    for (NSString *client in @[@"com.apple.Maps", @"com.apple.weather"]) {
        if ([cls respondsToSelector:widget])
            ((void (*)(id, SEL, BOOL, id))objc_msgSend)(cls, widget, YES, client);
        else if ([cls respondsToSelector:authorize])
            ((void (*)(id, SEL, int, id))objc_msgSend)(cls, authorize, kCLAuthorizationStatusAuthorizedAlways, client);
    }
}

static BOOL prepareLocationd(void) {
    for (NSString *path in @[@"/private/var/root/Library/Caches/locationd",
                              @"/private/var/db/locationd", @"/private/var/mobile/Library/locationd"]) {
        NSError *error = nil;
        if (![NSFileManager.defaultManager createDirectoryAtPath:path withIntermediateDirectories:YES
                                                      attributes:@{NSFilePosixPermissions: @0755} error:&error])
            NSLog(@"xuanyuan-gnssd mkdir %@: %@", path, error);
        struct stat info;
        if (lstat(path.fileSystemRepresentation, &info) == 0 && S_ISDIR(info.st_mode)) {
            if ((info.st_mode & 0777) != 0755 && chmod(path.fileSystemRepresentation, 0755) != 0)
                NSLog(@"xuanyuan-gnssd chmod %@: %d", path, errno);
            if ([path hasPrefix:@"/private/var/mobile/"] && info.st_uid == 0 &&
                chown(path.fileSystemRepresentation, 501, 501) != 0)
                NSLog(@"xuanyuan-gnssd chown %@: %d", path, errno);
        }
    }

    authorizeLocationClients();
    CFStringRef key = CFSTR("LocationServicesEnabledIn8.0"), app = CFSTR("com.apple.locationd");
    CFTypeRef current = CFPreferencesCopyValue(key, app, CFSTR("mobile"), kCFPreferencesCurrentHost);
    BOOL seeded = NO;
    if (current) {
        CFRelease(current);
    } else {
        CFPreferencesSetValue(key, kCFBooleanTrue, app, CFSTR("mobile"), kCFPreferencesCurrentHost);
        seeded = CFPreferencesSynchronize(app, CFSTR("mobile"), kCFPreferencesCurrentHost);
    }

    return seeded;
}

static BOOL collectionHasValues(id value) {
    return ([value respondsToSelector:@selector(count)] && [value count] > 0) ||
        ([value isKindOfClass:NSString.class] && [value length] > 0) ||
        ([value isKindOfClass:NSNumber.class] && [value unsignedLongLongValue] != 0);
}

static NSArray<NSString *> *clientKeys(NSDictionary *entry) {
    NSMutableArray<NSString *> *keys = [NSMutableArray array];
    for (id key in entry) {
        if ([key isKindOfClass:NSString.class]) [keys addObject:key];
    }
    return [keys sortedArrayUsingSelector:@selector(compare:)];
}

static BOOL clientName(id value) {
    return [value isKindOfClass:NSString.class] &&
        ([value containsString:@"."] || [value hasPrefix:@"/"]) &&
        ![value containsString:@"xuanyuan-gnssd"];
}

static BOOL activeClientEntry(NSDictionary *entry, BOOL hasCopyActive) {
    id isActive = entry[@"isActive"], active = entry[@"active"];
    if (([isActive respondsToSelector:@selector(boolValue)] && [isActive boolValue]) ||
        ([active respondsToSelector:@selector(boolValue)] && [active boolValue])) return YES;
    if (hasCopyActive)
        return ![isActive respondsToSelector:@selector(boolValue)] &&
               ![active respondsToSelector:@selector(boolValue)];
    id started = entry[@"LocationTimeStarted"], stopped = entry[@"LocationTimeStopped"];
    return [started isKindOfClass:NSNumber.class] && [started doubleValue] > 0 &&
        (!stopped || ([stopped respondsToSelector:@selector(doubleValue)] && [started doubleValue] > [stopped doubleValue]));
}

static void collectClients(id value, NSMutableSet<NSString *> *clients, BOOL hasCopyActive,
                           NSArray<NSString *> * __strong *sampleKeys, unsigned depth) {
    if (!value || depth > 3) return;
    if ([value isKindOfClass:NSString.class]) {
        if (hasCopyActive && clientName(value)) [clients addObject:value];
    } else if ([value isKindOfClass:NSDictionary.class]) {
        NSDictionary *entries = value;
        for (NSString *key in @[@"bundleIdentifier", @"bundleID", @"identifier", @"bundlePath"]) {
            id name = entries[key];
            if (![name isKindOfClass:NSString.class]) continue;
            if (!*sampleKeys) *sampleKeys = clientKeys(entries);
            if (clientName(name) && activeClientEntry(entries, hasCopyActive)) [clients addObject:name];
            return;
        }
        NSArray<NSString *> *keys = *sampleKeys ? entries.allKeys : clientKeys(entries);
        for (id key in keys) {
            id info = entries[key];
            if ([info isKindOfClass:NSDictionary.class] && clientName(key)) {
                if (!*sampleKeys) *sampleKeys = clientKeys(info);
                if (activeClientEntry(info, hasCopyActive)) [clients addObject:key];
                continue;
            }
            if (hasCopyActive && clientName(key) &&
                (![info isKindOfClass:NSNumber.class] || [info boolValue])) [clients addObject:key];
            if ([info isKindOfClass:NSArray.class] || [info isKindOfClass:NSDictionary.class])
                collectClients(info, clients, hasCopyActive, sampleKeys, depth + 1);
        }
    } else if ([value isKindOfClass:NSArray.class] || [value isKindOfClass:NSSet.class]) {
        for (id entry in value) collectClients(entry, clients, hasCopyActive, sampleKeys, depth + 1);
    }
}

static id copyLocationStatus(CopyLocationStatus copy) {
    return copy ? CFBridgingRelease(copy()) : nil;
}

static BOOL safeLun(NSDictionary *state) {
    return [state[@"lun5_phys_wr"] isEqual:@"0"];
}

static BOOL beginControl(int mode, NSDictionary *state, unsigned *generation) {
    if (!state[@"ctrl_generation"]) return NO;
    struct {
        int value;
        uint32_t generation;
    } command = {mode, (uint32_t)[state[@"ctrl_generation"] longLongValue]};
    if (sysctlbyname(ctrlName, NULL, NULL, &command, sizeof(command)) != 0) return NO;
    *generation = command.generation + 1;
    return YES;
}

static BOOL coarseAuthorizationBlocked(CLAuthorizationStatus status) {
    return status == kCLAuthorizationStatusDenied || status == kCLAuthorizationStatusRestricted;
}

@interface Wave78CoarseLocation : NSObject <CLLocationManagerDelegate>
@property(nonatomic, strong) CLLocation *fix;
@property(nonatomic) BOOL failed;
@property(nonatomic, copy) NSString *effectiveBundle;
@property(nonatomic) CLAuthorizationStatus authStatus;
@property(nonatomic) NSInteger lastErrorCode;
@property(nonatomic, copy) NSString *lastErrorDomain;
@property(nonatomic) NSUInteger attempts;
- (CLLocationManager *)start;
@end

@implementation Wave78CoarseLocation
- (CLLocationManager *)start {
    CLLocationManager *manager = nil;
    self.effectiveBundle = nil;
    self.authStatus = kCLAuthorizationStatusNotDetermined;
    self.failed = NO;
    self.lastErrorDomain = nil;
    self.lastErrorCode = 0;
    for (NSString *bundle in @[@"com.apple.compass",
        @"/System/Library/LocationBundles/WebBrowsingServices.bundle", @"com.apple.mobilesafari"]) {
        @try {
            BOOL isPath = [bundle hasPrefix:@"/"];
            SEL initializer = isPath ? @selector(initWithEffectiveBundlePath:) : @selector(initWithEffectiveBundleIdentifier:);
            if (![CLLocationManager instancesRespondToSelector:initializer]) continue;
            self.attempts++;
            manager = isPath ? [[CLLocationManager alloc] initWithEffectiveBundlePath:bundle] :
                               [[CLLocationManager alloc] initWithEffectiveBundleIdentifier:bundle];
            if (!manager) continue;
            self.effectiveBundle = bundle;
            self.authStatus = manager.authorizationStatus;
            if (self.authStatus >= kCLAuthorizationStatusAuthorizedAlways) break;
            manager = nil;
        } @catch (__unused NSException *exception) {
            manager = nil;
        }
    }
    if (!manager) {
        self.lastErrorDomain = self.effectiveBundle ? kCLErrorDomain : NSPOSIXErrorDomain;
        self.lastErrorCode = self.effectiveBundle ? (NSInteger)kCLErrorDenied : ENODEV;
        return nil;
    }
    @try {
        manager.delegate = self;
        manager.desiredAccuracy = kCLLocationAccuracyHundredMeters;
        [manager startUpdatingLocation];
        return manager;
    } @catch (__unused NSException *exception) {
        manager.delegate = nil;
        self.lastErrorDomain = NSPOSIXErrorDomain;
        self.lastErrorCode = EIO;
        return nil;
    }
}

- (void)recordAuthorization:(CLAuthorizationStatus)status manager:(CLLocationManager *)manager {
    self.authStatus = status;
    if (coarseAuthorizationBlocked(status)) {
        self.lastErrorCode = kCLErrorDenied;
        self.lastErrorDomain = kCLErrorDomain;
        self.failed = YES;
        [manager stopUpdatingLocation];
    }
}

- (void)locationManagerDidChangeAuthorization:(CLLocationManager *)manager {
    [self recordAuthorization:manager.authorizationStatus manager:manager];
}

- (void)locationManager:(CLLocationManager *)manager didChangeAuthorizationStatus:(CLAuthorizationStatus)status {
    [self recordAuthorization:status manager:manager];
}
- (void)locationManager:(CLLocationManager *)manager didUpdateLocations:(NSArray<CLLocation *> *)locations {
    for (CLLocation *fix in locations.reverseObjectEnumerator) {
        CLLocationCoordinate2D coord = fix.coordinate;
        if (CLLocationCoordinate2DIsValid(coord) && (coord.latitude || coord.longitude) &&
            fix.horizontalAccuracy > 0 && fix.horizontalAccuracy <= 10000 &&
            fabs(fix.timestamp.timeIntervalSinceNow) <= 20 &&
            !fix.sourceInformation.isSimulatedBySoftware && !fix.sourceInformation.isProducedByAccessory) {
            self.fix = fix;
            [manager stopUpdatingLocation];
            break;
        }
    }
}
- (void)locationManager:(CLLocationManager *)manager didFailWithError:(NSError *)error {
    self.authStatus = manager.authorizationStatus;
    self.lastErrorCode = error.code;
    self.lastErrorDomain = error.domain;
    if ([error.domain isEqual:kCLErrorDomain] && error.code == kCLErrorLocationUnknown) return;
    self.failed = YES;
    [manager stopUpdatingLocation];
}
@end

typedef struct {
    uint32_t totalSize;
    uint16_t totalParts, part, dataLength, format;
    uint8_t data[1024];
} Wave78OrbitPart;
_Static_assert(sizeof(Wave78OrbitPart) == 1036, "XTRA sysctl ABI");

static const NSUInteger xtraLimit = 512 * 1024;
static const int kQmiNotSupported = 94;
@interface Wave78Xtra : NSObject <NSURLSessionDataDelegate>
@property(nonatomic, strong) NSMutableData *buffer;
@property(nonatomic) BOOL completed;
@property(nonatomic) NSUInteger endpoint;
@property(nonatomic) NSUInteger downloaded;
@property(nonatomic) int errorCode;
@end

static int uploadOrbits(NSData *data) {
    NSDictionary *initial = readGpsState();
    if (!safeLun(initial) || ![initial[@"session_running"] isEqual:@"1"]) return ENXIO;
    NSUInteger chunk = [initial[@"max_part_size"] integerValue] > 0 ?
        MIN((NSUInteger)[initial[@"max_part_size"] integerValue], 1024u) : 1024u;
    NSUInteger total = (data.length + chunk - 1) / chunk;
    if (total > UINT16_MAX) return EINVAL;
    for (NSUInteger offset = 0, index = 1; offset < data.length; offset += chunk, ++index) {
        NSDictionary *state = readGpsState();
        if (!safeLun(state) || ![state[@"session_running"] isEqual:@"1"]) return ENXIO;
        long long previousOK = [state[@"xtra_parts_ok"] longLongValue];
        Wave78OrbitPart part = {(uint32_t)data.length, (uint16_t)total, (uint16_t)index,
                                (uint16_t)MIN(chunk, data.length - offset), 0, {0}};
        [data getBytes:part.data range:NSMakeRange(offset, part.dataLength)];
        NSTimeInterval deadline = NSProcessInfo.processInfo.systemUptime + 2.0;
        for (;;) {
            state = readGpsState();
            if (!safeLun(state)) return ENXIO;
            if ([state[@"xtra_rc"] intValue] == kQmiNotSupported) return ENOTSUP;
            if (sysctlbyname("kern.xuanyuan_gps_xtra", NULL, NULL, &part, sizeof(part)) == 0) break;
            if (errno != EBUSY) return errno;
            if (NSProcessInfo.processInfo.systemUptime >= deadline) return EBUSY;
            usleep(25000);
        }
        // The modem exchange has a one-second timeout after dispatch from its poller.
        deadline = NSProcessInfo.processInfo.systemUptime + 2.0;
        do {
            state = readGpsState();
            if (!safeLun(state) || ![state[@"session_running"] isEqual:@"1"]) return ENXIO;
            if ([state[@"xtra_parts_ok"] longLongValue] > previousOK) break;
            int rc = [state[@"xtra_rc"] intValue], ind = [state[@"xtra_ind"] intValue];
            if (rc == kQmiNotSupported) return ENOTSUP;
            if ((rc != 0 && rc != -1) || (rc == 0 && ind != 0 && ind != -1)) return EIO;
            if (NSProcessInfo.processInfo.systemUptime >= deadline) return ETIMEDOUT;
            usleep(25000);
        } while (YES);
    }
    return 0;
}

@implementation Wave78Xtra
- (void)start {
    NSURLSessionConfiguration *configuration = NSURLSessionConfiguration.ephemeralSessionConfiguration;
    configuration.timeoutIntervalForRequest = configuration.timeoutIntervalForResource = 8;
    configuration.URLCache = nil;
    self.buffer = [NSMutableData data];
    NSURLSession *session = [NSURLSession sessionWithConfiguration:configuration delegate:self delegateQueue:nil];
    NSString *address = self.endpoint == 0 ? @"https://pathcf.prod.xtracloud.cn/xtra3Mgrbeji.bin" :
                                            @"https://path1.xtracloud.net/xtra3grcej.bin";
    [[session dataTaskWithURL:[NSURL URLWithString:address]] resume];
}
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task
didReceiveResponse:(NSURLResponse *)response completionHandler:(void (^)(NSURLSessionResponseDisposition))reply {
    (void)session;
    (void)task;
    NSInteger status = [response isKindOfClass:NSHTTPURLResponse.class] ? [(NSHTTPURLResponse *)response statusCode] : 0;
    reply(status == 200 && [response.URL.scheme isEqualToString:@"https"] &&
          response.expectedContentLength <= (int64_t)xtraLimit &&
          ![response.MIMEType.lowercaseString containsString:@"html"] ? NSURLSessionResponseAllow : NSURLSessionResponseCancel);
}
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveData:(NSData *)data {
    (void)session;
    if (data.length > xtraLimit - self.buffer.length || !safeLun(readGpsState())) {
        [task cancel];
        return;
    }
    [self.buffer appendData:data];
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error {
    (void)task;
    [session finishTasksAndInvalidate];
    NSData *data = [self.buffer copy];
    self.buffer = nil;
    const uint8_t *bytes = data.bytes;
    NSUInteger first = data.length >= 3 && bytes[0] == 0xef && bytes[1] == 0xbb && bytes[2] == 0xbf ? 3 : 0;
    while (first < data.length && (bytes[first] == ' ' || bytes[first] == '\r' ||
                                   bytes[first] == '\n' || bytes[first] == '\t')) ++first;
    BOOL nonzero = NO;
    for (NSUInteger i = first; i < data.length && !nonzero; ++i) nonzero = bytes[i] != 0;
    BOOL valid = !error && nonzero && bytes[first] != '<';
    dispatch_async(dispatch_get_main_queue(), ^{
        const BOOL safe = safeLun(readGpsState());
        if (!valid && safe && self.endpoint == 0) {
            self.endpoint = 1;
            [self start];
            return;
        }
        if (!safe || !valid) {
            self.errorCode = !safe ? ENXIO : (error ? (int)error.code : EIO);
            self.completed = YES;
            return;
        }
        self.downloaded = data.length;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            int rc = uploadOrbits(data);
            dispatch_async(dispatch_get_main_queue(), ^{
                self.errorCode = rc;
                self.completed = YES;
            });
        });
    });
}
@end

static const time_t kMinValidUtc = 1767225600;

static BOOL networkHasAddress(void) {
    struct ifaddrs *interfaces = NULL;
    if (getifaddrs(&interfaces) != 0) return NO;
    BOOL usable = NO;
    for (const struct ifaddrs *entry = interfaces; entry && !usable; entry = entry->ifa_next) {
        if (!entry->ifa_addr || !(entry->ifa_flags & IFF_UP) || (entry->ifa_flags & IFF_LOOPBACK)) continue;
        if (entry->ifa_addr->sa_family == AF_INET) {
            const struct sockaddr_in *address = (const struct sockaddr_in *)entry->ifa_addr;
            const uint32_t ip = ntohl(address->sin_addr.s_addr);
            usable = ip != 0 && (ip >> 16) != 0xa9fe;
        } else if (entry->ifa_addr->sa_family == AF_INET6) {
            const struct sockaddr_in6 *address = (const struct sockaddr_in6 *)entry->ifa_addr;
            usable = !IN6_IS_ADDR_LINKLOCAL(&address->sin6_addr) && !IN6_IS_ADDR_UNSPECIFIED(&address->sin6_addr);
        }
    }
    freeifaddrs(interfaces);
    return usable;
}

static BOOL probeSNTP(const char *host, struct timeval *utc) {
    static const uint64_t ntpEpoch = 2208988800ULL;
    struct timeval now;
    if (gettimeofday(&now, NULL) != 0) return NO;

    uint8_t request[48] = {0x23};
    const uint32_t transmit[] = {
        htonl((uint32_t)((uint64_t)now.tv_sec + ntpEpoch)),
        htonl((uint32_t)(((uint64_t)now.tv_usec << 32) / 1000000ULL)),
    };
    memcpy(request + 40, transmit, sizeof(transmit));

    const struct addrinfo hints = {
        .ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM, .ai_protocol = IPPROTO_UDP,
    };
    struct addrinfo *addresses = NULL;
    if (getaddrinfo(host, "123", &hints, &addresses) != 0) return NO;

    BOOL found = NO;
    double deadline = NSProcessInfo.processInfo.systemUptime + 2.0;
    for (const struct addrinfo *address = addresses; address; address = address->ai_next) {
        double remaining = deadline - NSProcessInfo.processInfo.systemUptime;
        if (remaining < 0.000001) break;
        struct timeval timeout = {
            .tv_sec = (time_t)remaining,
            .tv_usec = (suseconds_t)((remaining - floor(remaining)) * 1000000.0),
        };
        int fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (fd < 0) continue;

        uint8_t reply[48];
        ssize_t received = -1;
        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
            connect(fd, address->ai_addr, address->ai_addrlen) == 0 &&
            send(fd, request, sizeof(request), 0) == (ssize_t)sizeof(request)) {
            received = recv(fd, reply, sizeof(reply), 0);
        }
        close(fd);

        if (received != (ssize_t)sizeof(reply)) continue;
        uint8_t version = (reply[0] >> 3) & 7;
        if ((reply[0] & 7) != 4 || (version != 3 && version != 4) || (reply[0] >> 6) == 3 ||
            reply[1] == 0 || reply[1] > 15 || memcmp(reply + 24, request + 40, sizeof(transmit))) {
            continue;
        }

        uint32_t seconds, fraction;
        memcpy(&seconds, reply + 40, sizeof(seconds));
        memcpy(&fraction, reply + 44, sizeof(fraction));
        uint64_t ntpSeconds = ntohl(seconds);
        if (ntpSeconds <= ntpEpoch + (uint64_t)kMinValidUtc) continue;
        utc->tv_sec = (time_t)(ntpSeconds - ntpEpoch);
        utc->tv_usec = (suseconds_t)(((uint64_t)ntohl(fraction) * 1000000ULL) >> 32);
        found = YES;
        break;
    }
    freeaddrinfo(addresses);
    return found;
}

// Anchor live network UTC to system uptime so it is usable before the wall clock syncs.
static BOOL probeNetworkUtcOffset(NSTimeInterval *clockOffset) {
    static const char *const hosts[] = {"ntp.aliyun.com", "time.apple.com", "cn.pool.ntp.org"};
    for (NSUInteger i = 0; i < sizeof(hosts) / sizeof(hosts[0]); ++i) {
        struct timeval utc;
        if (!probeSNTP(hosts[i], &utc) || utc.tv_sec < kMinValidUtc) continue;
        const NSTimeInterval uptime = NSProcessInfo.processInfo.systemUptime;
        *clockOffset = (double)utc.tv_sec + utc.tv_usec / 1000000.0 - uptime;
        return YES;
    }
    return NO;
}

static NSString *bootSessionID(void) {
    char uuid[64] = {0};
    size_t length = sizeof(uuid);
    if (sysctlbyname("kern.bootsessionuuid", uuid, &length, NULL, 0) != 0 ||
        length < 2 || length > sizeof(uuid) || uuid[length - 1] != '\0') return nil;
    return [NSString stringWithUTF8String:uuid];
}

static int enqueueUtc(long long utcMs) {
    char command[48];
    const int length = snprintf(command, sizeof(command), "utc %lld 2000", utcMs);
    if (length <= 0 || (size_t)length >= sizeof(command)) return EINVAL;
    return sysctlbyname("kern.xuanyuan_gps_inject", NULL, NULL, command, (size_t)length + 1) == 0 ? 0 : errno;
}

static BOOL enqueueCoarse(CLLocation *fix) {
    CLLocationCoordinate2D coord = fix.coordinate;
    const long long lat = llround(coord.latitude * 1e7), lon = llround(coord.longitude * 1e7);
    if (!lat && !lon) return NO;
    char command[96];
    int length = snprintf(command, sizeof(command), "pos %lld %lld %lld %lld", lat, lon,
                          MAX(1LL, llround(fix.horizontalAccuracy * 1000)),
                          llround(fix.timestamp.timeIntervalSince1970 * 1000));
    return length > 0 && (size_t)length < sizeof(command) &&
        sysctlbyname("kern.xuanyuan_gps_inject", NULL, NULL, command, (size_t)length + 1) == 0;
}

static void writeTelemetry(NSDictionary *state, NSDictionary *daemon) {
    NSMutableDictionary *report = [daemon mutableCopy];
    for (NSString *key in @[@"stage1_ok", @"session_mode", @"session_rc", @"session_running", @"op_mode",
                            @"pos_reports", @"sv_reports", @"sv_vis", @"sv_trk", @"sv_dual_freq", @"max_snr_mdb",
                            @"fix_valid", @"fix_count", @"lun5_phys_wr", @"start_utc_s", @"valid_hours", @"req_time",
                            @"req_orbits", @"req_pos", @"inj_pos_rc", @"inj_pos_ind", @"inj_pos_ok",
                            @"inj_utc_rc", @"inj_utc_ind", @"xtra_parts_ok", @"xtra_rc", @"xtra_ind",
                            @"ctrl", @"ctrl_generation", @"hacc_mm", @"mb_rc", @"mb_ind", @"tb_rc", @"tb_ind"]) {
        NSString *value = state[key];
        report[key] = value ? @(value.longLongValue) : (id)NSNull.null;
    }
    report[@"sig_mask"] = state[@"sig_mask"] ?: @"";
    NSData *json = [NSJSONSerialization dataWithJSONObject:report options:0 error:NULL];
    [json writeToFile:@"/var/tmp/xuanyuan_gnssd.json" atomically:YES];
}

int main(void) {
    struct sigaction action = {.sa_handler = handleSignal};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, NULL) != 0 || sigaction(SIGINT, &action, NULL) != 0) return 1;

    @autoreleasepool {
        void *framework = dlopen("/System/Library/Frameworks/CoreLocation.framework/CoreLocation", RTLD_NOW | RTLD_LOCAL);
        CopyLocationStatus copyActive = framework ? dlsym(framework, "CLCopyActiveClientsUsingLocation") : NULL;
        CopyLocationStatus copyApps = framework ? dlsym(framework, "CLCopyAppsUsingLocation") : NULL;
        CopyLocationStatus copyTech = framework ? dlsym(framework, "CLCopyTechnologiesInUse") : NULL;
        BOOL seeded = prepareLocationd();
        BOOL appliedSeededEnable = NO;
        SEL enableServices = NSSelectorFromString(@"setLocationServicesEnabled:");
        int demandToken = -1, changed = 0;
        if (notify_register_check(demandNotification, &demandToken) == NOTIFY_STATUS_OK)
            (void)notify_check(demandToken, &changed);
        else
            demandToken = -1;

        id<Wave78LocationSimulation> sim = nil;
        Wave78CoarseLocation *coarse = [Wave78CoarseLocation new];
        CLLocationManager *passive = nil;
        NSSet<NSString *> *clientsBeforePassive = nil;
        Wave78Xtra *xtra = nil;
        NSString *bootID = bootSessionID();
        NSData *savedData = bootID ? [NSData dataWithContentsOfFile:@"/var/tmp/xuanyuan_gnssd.json"] : nil;
        id savedJSON = savedData ? [NSJSONSerialization JSONObjectWithData:savedData options:0 error:NULL] : nil;
        NSDictionary *saved = [savedJSON isKindOfClass:NSDictionary.class] &&
            [savedJSON[@"boot_session_id"] isEqual:bootID] ? savedJSON : nil;
        NSUInteger xtraAttempts = [saved[@"xtra_attempts"] unsignedIntegerValue];
        NSTimeInterval xtraRetryAt = [saved[@"xtra_retry_at"] doubleValue];
        NSTimeInterval xtraSucceededAt = [saved[@"xtra_succeeded_at"] doubleValue];
        NSUInteger xtraDownloaded = [saved[@"xtra_downloaded_bytes"] unsignedIntegerValue];
        long long xtraBaseline = 0;
        long long xtraValidUntil = [saved[@"xtra_valid_until"] longLongValue];
        int xtraLastError = [saved[@"xtra_last_error"] intValue];
        BOOL xtraUnsupported = [saved[@"xtra_unsupported"] boolValue];
        unsigned utcAttempts = [saved[@"utc_attempts"] unsignedIntValue];
        unsigned utcSuccesses = [saved[@"utc_successes"] unsignedIntValue];
        BOOL utcPending = NO, utcCorrection = [saved[@"utc_correction"] boolValue];
        BOOL utcSessionRestarted = [saved[@"utc_session_restarted"] boolValue];
        BOOL utcRestartPending = NO;
        int utcRC = saved ? [saved[@"utc_inject_rc"] intValue] : -1;
        long long utcMs = [saved[@"utc_inject_ms"] longLongValue];
        NSTimeInterval utcRetryAt = 0, utcDeadline = 0, nextNtpProbe = 0, verifiedUntil = 0;
        NSTimeInterval utcOffset = [saved[@"utc_offset"] doubleValue];
        NSTimeInterval verifiedOffset = 0;
        __block BOOL probingNtp = NO, ntpConfirmed = NO;
        __block NSTimeInterval ntpOffset = 0;
        BOOL available = NO, simActive = NO, connected = NO, owned = NO;
        BOOL demand = NO, triedStart = NO, coarseQueued = NO, coarseInjected = NO;
        double coarseHacc = 0;
        long long coarseBaseline = 0, lastCount = 0;
        unsigned generation = 0, pushed = 0;
        int ownedMode = 0;
        NSSet<NSString *> *previousClients = nil;
        const NSTimeInterval started = NSProcessInfo.processInfo.systemUptime;
        NSTimeInterval lastFix = 0, lastDemand = started, notifiedUntil = 0, passiveUntil = 0, retryPassiveAfter = 0;
        NSTimeInterval nextServicesCheck = 0, nextSimulationProbe = 0;
        BOOL enabled = NO;
        while (!stopping) {
            @autoreleasepool {
                NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
                if (now >= nextServicesCheck) {
                    enabled = servicesEnabled();
                    nextServicesCheck = now + 3;
                    if (seeded && !appliedSeededEnable) {
                        if (enabled) {
                            appliedSeededEnable = YES;
                            authorizeLocationClients();
                        } else if ([CLLocationManager respondsToSelector:enableServices]) {
                            ((void (*)(id, SEL, bool))objc_msgSend)(CLLocationManager.class, enableServices, true);
                        }
                    }
                }
                NSDictionary *state = readGpsState();
                BOOL safe = safeLun(state);
                BOOL ready = safe && [state[@"stage1_ok"] isEqual:@"1"] && [state[@"offline"] isEqual:@"0"];
                BOOL running = [state[@"session_running"] isEqual:@"1"];
                BOOL notified = demandToken >= 0 &&
                    notify_check(demandToken, &changed) == NOTIFY_STATUS_OK && changed;
                if (notified) notifiedUntil = now + 3.0;
                NSMutableSet<NSString *> *clients = [NSMutableSet set];
                id activeClients = enabled ? copyLocationStatus(copyActive) : nil;
                BOOL hasCopyActive = (activeClients != nil);
                NSArray<NSString *> *sampleKeys = nil;
                if (enabled)
                    collectClients(activeClients ?: copyLocationStatus(copyApps), clients, hasCopyActive, &sampleKeys, 0);
                // A bundle that was already active still represents an external request.
                if (passive && coarse.effectiveBundle) {
                    NSMutableSet<NSString *> *passiveNames = [NSMutableSet setWithObject:coarse.effectiveBundle];
                    if ([coarse.effectiveBundle hasSuffix:@"/WebBrowsingServices.bundle"])
                        [passiveNames addObject:@"com.apple.WebBrowsingServices"];
                    [passiveNames minusSet:clientsBeforePassive];
                    [clients minusSet:passiveNames];
                }
                // The bridge's own passive request and simulated feed can keep a technology active.
                BOOL tech = enabled && !passive && !simActive && collectionHasValues(copyLocationStatus(copyTech));
                BOOL notificationDemand = enabled && now < notifiedUntil;
                demand = enabled && (clients.count || tech || notificationDemand);
                if (demand) lastDemand = now;
                if (!demand || notified || ![clients isSubsetOfSet:previousClients ?: [NSSet set]]) triedStart = NO;
                previousClients = [clients copy];
                int ctrl = [state[@"ctrl"] intValue];
                if (owned && state[@"ctrl_generation"] &&
                    (unsigned)[state[@"ctrl_generation"] longLongValue] != generation) {
                    owned = NO;
                    triedStart = demand;
                }
                if (utcRestartPending) {
                    if (!ready || ctrl != 0 || !state[@"ctrl_generation"] ||
                        (unsigned)[state[@"ctrl_generation"] longLongValue] != generation) {
                        utcRestartPending = NO;
                        triedStart = demand;
                    } else if (!running && [state[@"stop_pending"] isEqual:@"0"]) {
                        if ([state[@"stop_rc"] isEqual:@"0"] && beginControl(2, state, &generation)) {
                            owned = YES;
                            ownedMode = 2;
                            utcSessionRestarted = YES;
                        }
                        utcRestartPending = NO;
                        triedStart = owned;
                    }
                } else if (owned && ready && demand && ownedMode == 2 && ctrl == 0 &&
                    [state[@"session_rc"] intValue] > 0) {
                    if (beginControl(1, state, &generation)) ownedMode = 1;
                } else if (owned && state[@"ctrl_generation"] && (!safe || !enabled || now - lastDemand > 15.0)) {
                    if (ctrl == ownedMode) {
                        if (beginControl(0, state, &generation)) owned = NO;
                    } else {
                        owned = NO;
                    }
                } else if (!owned && !triedStart && demand && ready && ctrl == 0 && !running) {
                    owned = beginControl(2, state, &generation);
                    triedStart = owned;
                    ownedMode = 2;
                }
                if (owned && ctrl == 0 && [state[@"session_rc"] intValue] < -1) owned = NO;

                const time_t wall = time(NULL);
                const BOOL network = safe && networkHasAddress();
                const long long startUtc = [state[@"start_utc_s"] longLongValue];
                const long long validUntil = startUtc + [state[@"valid_hours"] longLongValue] * 3600LL;
                const BOOL requested = [state[@"req_orbits"] longLongValue] > 0;
                const BOOL expired = startUtc == 0 || validUntil < wall;
                const long long partsOK = [state[@"xtra_parts_ok"] longLongValue];
                if (partsOK > 0 && !xtraSucceededAt) xtraSucceededAt = now;
                if (startUtc > 0 && validUntil >= wall && xtraSucceededAt) xtraValidUntil = validUntil;
                xtraUnsupported |= [state[@"xtra_rc"] intValue] == kQmiNotSupported;
                if (xtra.completed) {
                    xtraDownloaded = xtra.downloaded;
                    xtraLastError = xtra.errorCode;
                    xtraUnsupported |= xtraLastError == ENOTSUP;
                    if (partsOK > xtraBaseline) xtraSucceededAt = now;
                    xtraRetryAt = now + 15.0;
                    xtra = nil;
                }
                const BOOL validityEnded = xtraValidUntil > 0 && wall > xtraValidUntil;
                const BOOL repeatDue = xtraSucceededAt > 0 && now - xtraSucceededAt >= 60.0 && (requested || expired);
                if (ready && running && network && !xtraUnsupported && !xtra && xtraAttempts < 3 && now >= xtraRetryAt &&
                    ((!xtraSucceededAt && (requested || expired)) || validityEnded || repeatDue)) {
                    if (validityEnded) xtraValidUntil = 0;
                    xtraBaseline = partsOK;
                    ++xtraAttempts;
                    xtraRetryAt = now + 15.0;
                    xtra = [Wave78Xtra new];
                    [xtra start];
                }

                const NSTimeInterval clockOffset = NSDate.date.timeIntervalSince1970 - now;
                if (utcPending) {
                    const int reply = state[@"inj_utc_rc"] ? [state[@"inj_utc_rc"] intValue] : -1;
                    const int indication = state[@"inj_utc_ind"] ? [state[@"inj_utc_ind"] intValue] : -1;
                    if (reply == 0 && indication == 0) {
                        ++utcSuccesses;
                        utcRC = 0;
                        utcPending = NO;
                        if (utcSuccesses == 1 && ready && running && ctrl != 0 &&
                            [state[@"fix_valid"] isEqual:@"0"] && [state[@"req_time"] longLongValue] > 0 &&
                            !utcSessionRestarted && beginControl(0, state, &generation)) {
                            // Wait for the modem's stop reply before requesting mode 2.
                            utcRestartPending = YES;
                            owned = NO;
                            running = NO;
                        }
                    } else if (reply != -1 || now >= utcDeadline) {
                        utcRC = reply == -1 ? ETIMEDOUT : EIO;
                        utcPending = NO;
                        utcRetryAt = now + 1.0;
                    }
                }
                if (utcSuccesses == 1 && !utcCorrection && fabs(clockOffset - utcOffset) > 60.0) {
                    utcCorrection = YES;
                    utcAttempts = 0;
                    nextNtpProbe = 0;
                    verifiedUntil = 0;
                }
                if (ntpConfirmed) {
                    verifiedOffset = ntpOffset;
                    verifiedUntil = now + 30.0;
                    ntpConfirmed = NO;
                }
                const BOOL needsUtc = utcSuccesses == 0 || (utcCorrection && utcSuccesses == 1);
                if (needsUtc && utcAttempts < 3 && network) {
                    const BOOL verified = now < verifiedUntil && verifiedOffset >= (double)kMinValidUtc - now;
                    if (!verified && !probingNtp && now >= nextNtpProbe) {
                        probingNtp = YES;
                        nextNtpProbe = now + 5.0;
                        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                            NSTimeInterval offset = 0;
                            const BOOL confirmed = probeNetworkUtcOffset(&offset);
                            dispatch_async(dispatch_get_main_queue(), ^{
                                ntpConfirmed = confirmed;
                                ntpOffset = offset;
                                probingNtp = NO;
                            });
                        });
                    } else if (verified && ready && !utcPending && now >= utcRetryAt) {
                        ++utcAttempts;
                        utcMs = llround((now + verifiedOffset) * 1000.0);
                        utcRC = enqueueUtc(utcMs);
                        utcPending = utcRC == 0;
                        if (utcPending) utcRC = -1;
                        utcOffset = verifiedOffset;
                        utcDeadline = now + 4.5;
                        utcRetryAt = now + 1.0;
                    }
                }

                if (coarseQueued && [state[@"inj_pos_ok"] longLongValue] > coarseBaseline) coarseInjected = YES;
                if (passive && (!demand || !safe || simActive || coarse.fix || coarse.failed || now >= passiveUntil)) {
                    passive.delegate = nil;
                    [passive stopUpdatingLocation];
                    passive = nil;
                    retryPassiveAfter = now + 10.0;
                }
                if (!simActive && demand && ready && running && !coarseQueued && coarse.fix) {
                    if (fabs(coarse.fix.timestamp.timeIntervalSinceNow) > 20.0) {
                        coarse.fix = nil;
                    } else if (enqueueCoarse(coarse.fix)) {
                        coarseBaseline = [state[@"inj_pos_ok"] longLongValue];
                        coarseQueued = YES;
                        coarseHacc = coarse.fix.horizontalAccuracy;
                        coarse.fix = nil;
                    }
                }
                if (!passive && !coarse.fix && !coarseQueued && !simActive && demand &&
                    ready && running && now >= retryPassiveAfter) {
                    clientsBeforePassive = [clients copy];
                    passive = [coarse start];
                    passiveUntil = now + 8.0;
                    if (!passive) retryPassiveAfter = now + 10.0;
                }

                if (!sim && ready && now >= nextSimulationProbe) {
                    nextSimulationProbe = now + 5.0;
                    @try {
                        sim = openSimulation(&available);
                    } @catch (NSException *exception) {
                        NSLog(@"xuanyuan-gnssd probe: %@", exception.reason);
                    }
                }
                long long count = [state[@"fix_count"] longLongValue];
                BOOL valid = [state[@"fix_valid"] isEqual:@"1"];
                long long lat = [state[@"lat_e7"] longLongValue], lon = [state[@"lon_e7"] longLongValue];
                long long hacc = [state[@"hacc_mm"] longLongValue];
                if (enabled && safe && sim && valid && running && count > lastCount && (lat || lon) &&
                    lat >= -900000000 && lat <= 900000000 && lon >= -1800000000 && lon <= 1800000000 &&
                    hacc > 0 && hacc <= 200000) {
                    passive.delegate = nil;
                    [passive stopUpdatingLocation];
                    passive = nil;
                    coarse.fix = nil;
                    const long long utc = [state[@"utc_ms"] longLongValue];
                    NSDate *timestamp = utc > 0 ? [NSDate dateWithTimeIntervalSince1970:utc / 1e3] : NSDate.date;
                    CLLocationCoordinate2D coordinate = {lat / 1e7, lon / 1e7};
                    CLLocation *fix = [[CLLocation alloc] initWithCoordinate:coordinate
                        altitude:[state[@"alt_mm"] longLongValue] / 1e3 horizontalAccuracy:hacc / 1e3
                        verticalAccuracy:[state[@"vacc_mm"] longLongValue] / 1e3
                        course:[state[@"heading_mdeg"] longLongValue] / 1e3
                        speed:[state[@"speed_mm_s"] longLongValue] / 1e3 timestamp:timestamp];
                    @try {
                        [sim clearSimulatedLocations];
                        [sim appendSimulatedLocation:fix];
                        if (!simActive) {
                            simActive = YES;
                            [sim startLocationSimulation];
                        }
                        [sim flush];
                        lastFix = now;
                        ++pushed;
                        connected = [sim respondsToSelector:@selector(connection)] && [sim connection] != nil;
                    } @catch (NSException *exception) {
                        if (simActive) stopSimulation(sim);
                        simActive = connected = NO;
                        NSLog(@"xuanyuan-gnssd push: %@", exception.reason);
                    }
                }
                if (state[@"fix_count"] && (running || !valid || count < lastCount)) lastCount = count;
                if (simActive && (!enabled || !safe || now - lastFix > 8.0)) {
                    stopSimulation(sim);
                    simActive = NO;
                }
                writeTelemetry(state, @{
                    @"pid": @(getpid()), @"uptime": @(now - started), @"loc_services_enabled": @(enabled),
                    @"seeded_loc_pref": @(seeded), @"active_client_count": @(clients.count),
                    @"active_clients": [clients.allObjects sortedArrayUsingSelector:@selector(compare:)],
                    @"has_copy_active": @(hasCopyActive), @"sample_client_keys": sampleKeys ?: @[],
                    @"demand_active": @(demand), @"gnss_started_by_demand": @(owned),
                    @"demand_from_clients": @(clients.count > 0), @"demand_from_notification": @(notificationDemand),
                    @"demand_from_technologies": @(tech),
                    @"coarse_auth_status": @(coarse.authStatus), @"coarse_bundle": coarse.effectiveBundle ?: (id)NSNull.null,
                    @"coarse_attempts": @(coarse.attempts),
                    @"coarse_error": coarse.lastErrorDomain ? @{@"domain": coarse.lastErrorDomain,
                        @"code": @(coarse.lastErrorCode)} : (id)NSNull.null,
                    @"boot_session_id": bootID ?: @"",
                    @"xtra_attempted": @(xtraAttempts > 0), @"xtra_attempts": @(xtraAttempts),
                    @"xtra_downloaded_bytes": @(xtra ? xtra.downloaded : xtraDownloaded),
                    @"xtra_error": @(xtraLastError), @"xtra_last_error": @(xtraLastError),
                    @"xtra_retry_at": @(xtraRetryAt), @"xtra_succeeded_at": @(xtraSucceededAt),
                    @"xtra_valid_until": @(xtraValidUntil), @"xtra_unsupported": @(xtraUnsupported),
                    @"utc_injected": @(utcSuccesses > 0), @"utc_inject_rc": @(utcRC), @"utc_inject_ms": @(utcMs),
                    @"utc_attempts": @(utcAttempts), @"utc_successes": @(utcSuccesses),
                    @"utc_offset": @(utcOffset), @"utc_correction": @(utcCorrection),
                    @"utc_session_restarted": @(utcSessionRestarted),
                    @"coarse_injected": @(coarseInjected),
                    @"coarse_hacc_m": @(coarseHacc), @"cl_sim_available": @(available),
                    @"cl_sim_connected": @(connected), @"pushed_fixes": @(pushed), @"sim_active": @(simActive),
                    @"fake_coords_injected": @NO,
                });
            }
            NSTimeInterval wake = NSProcessInfo.processInfo.systemUptime + (demand ? 0.5 : 1.0);
            while (!stopping && NSProcessInfo.processInfo.systemUptime < wake) {
                if (![[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                             beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]]) usleep(50000);
            }
        }
        [passive stopUpdatingLocation];
        if (simActive) stopSimulation(sim);
        NSDictionary *state = readGpsState();
        if (owned && (unsigned)[state[@"ctrl_generation"] longLongValue] == generation &&
            [state[@"ctrl"] intValue] == ownedMode) (void)beginControl(0, state, &generation);
        if (demandToken >= 0) notify_cancel(demandToken);
    }
    return 0;
}
