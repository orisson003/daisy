/* Generalized Steamworks bridge for DAISY iOS / iPadOS.
 *
 * Supports three legitimate ownership-verification modes (parameterized by pe2_ios_steam_appid):
 *  1. Build-time Mac provisioning (`tools/steam_ios_helper.py --provision`): verifies ownership
 *     against the Mac's live Steam client and embeds `SteamProfile.plist`. On first iPad launch,
 *     the profile is persisted into the iOS Keychain (`kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly`)
 *     so subsequent launches run fully offline without a Mac.
 *  2. Live TLS-pinned Wi-Fi pairing (`tools/steam_ios_helper.py --wifi`): verifies live sign-in
 *     and ownership over LAN HTTPS with certificate pinning + Bearer token, then saves the offline
 *     profile into Keychain.
 *  3. Paired-device `devicectl` mailbox fallback.
 */
#import "daisy_ios.h"
#import <Security/Security.h>
#include <stdlib.h>
#include <string.h>

/* ---- TLS-pinned LAN HTTPS client (from WiFiPairing.plist) ---- */
@interface DaisySteamWiFi : NSObject <NSURLSessionTaskDelegate>
@property(nonatomic, strong) NSURLSession *session;
@property(nonatomic, strong) NSURL *endpoint;
@property(nonatomic, strong) NSURL *bonjourEndpoint;
@property(nonatomic, strong) NSURL *addressEndpoint;
@property(nonatomic, strong) NSData *certificate;
@property(nonatomic, copy) NSString *token;
+ (instancetype)fromBundle;
- (NSDictionary *)exchange:(NSDictionary *)request;
- (void)close;
@end

@implementation DaisySteamWiFi
+ (instancetype)fromBundle {
    NSURL *url = [NSBundle.mainBundle URLForResource:@"WiFiPairing" withExtension:@"plist"];
    NSDictionary *cfg = url ? [NSDictionary dictionaryWithContentsOfURL:url] : nil;
    if (!cfg) return nil;
    NSString *host = cfg[@"Host"];
    NSURLComponents *ep = [NSURLComponents new];
    ep.scheme = @"https";
    ep.host = host;
    ep.port = cfg[@"Port"];
    ep.path = @"/steam";
    if (!ep.URL || ![host hasSuffix:@".local"]) return nil;

    DaisySteamWiFi *c = [DaisySteamWiFi new];
    c.bonjourEndpoint = c.endpoint = ep.URL;
    NSString *addr = cfg[@"Address"];
    if (addr.length) { ep.host = addr; c.addressEndpoint = ep.URL; }
    c.certificate = cfg[@"Certificate"];
    c.token = cfg[@"Token"];
    NSURLSessionConfiguration *sc = NSURLSessionConfiguration.ephemeralSessionConfiguration;
    sc.timeoutIntervalForRequest = 5;
    sc.timeoutIntervalForResource = 6;
    c.session = [NSURLSession sessionWithConfiguration:sc delegate:c delegateQueue:nil];
    return c;
}

- (void)URLSession:(NSURLSession *)session didReceiveChallenge:(NSURLAuthenticationChallenge *)challenge
 completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential *))complete {
    SecTrustRef trust = challenge.protectionSpace.serverTrust;
    NSString *host = challenge.protectionSpace.host;
    if (trust && ([host isEqualToString:self.bonjourEndpoint.host] ||
                  [host isEqualToString:self.addressEndpoint.host])) {
        NSArray *chain = CFBridgingRelease(SecTrustCopyCertificateChain(trust));
        SecCertificateRef leaf = (__bridge SecCertificateRef)chain.firstObject;
        if (leaf) {
            NSData *bytes = CFBridgingRelease(SecCertificateCopyData(leaf));
            if ([bytes isEqualToData:self.certificate] &&
                SecTrustSetAnchorCertificates(trust, (__bridge CFArrayRef)@[chain.firstObject]) == errSecSuccess &&
                SecTrustSetAnchorCertificatesOnly(trust, YES) == errSecSuccess &&
                SecTrustEvaluateWithError(trust, NULL)) {
                complete(NSURLSessionAuthChallengeUseCredential, [NSURLCredential credentialForTrust:trust]);
                return;
            }
        }
    }
    complete(NSURLSessionAuthChallengeCancelAuthenticationChallenge, nil);
}

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
 willPerformHTTPRedirection:(NSHTTPURLResponse *)response newRequest:(NSURLRequest *)request
 completionHandler:(void (^)(NSURLRequest *))complete {
    complete(nil);
}

- (NSDictionary *)exchange:(NSDictionary *)request at:(NSURL *)endpoint {
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:endpoint];
    req.HTTPMethod = @"POST";
    req.HTTPBody = [NSJSONSerialization dataWithJSONObject:request options:0 error:nil];
    [req setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
    [req setValue:[@"Bearer " stringByAppendingString:self.token ?: @""] forHTTPHeaderField:@"Authorization"];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSDictionary *reply = nil;
    NSURLSessionDataTask *task = [self.session dataTaskWithRequest:req
                                                 completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
        if (!err && [(NSHTTPURLResponse *)resp statusCode] == 200 && data.length && data.length <= 8192) {
            id doc = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
            if ([doc isKindOfClass:NSDictionary.class] && [doc[@"session"] isEqual:request[@"session"]] &&
                [doc[@"request"] isEqual:request[@"request"]] && [doc[@"op"] isEqual:request[@"op"]]) {
                reply = doc;
            }
        }
        dispatch_semaphore_signal(done);
    }];
    [task resume];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 7 * NSEC_PER_SEC))) {
        [task cancel];
        return nil;
    }
    return reply;
}

- (NSDictionary *)exchange:(NSDictionary *)request {
    NSDictionary *reply = [self exchange:request at:self.endpoint];
    if (reply) return reply;
    NSURL *alt = [self.endpoint isEqual:self.bonjourEndpoint] ? self.addressEndpoint : self.bonjourEndpoint;
    if (!alt) return nil;
    reply = [self exchange:request at:alt];
    if (reply) self.endpoint = alt;
    return reply;
}

- (void)close {
    [self.session invalidateAndCancel];
    self.session = nil;
}
@end

/* ---- Steam session state & Keychain persistence ---- */
static uint32_t g_generation, g_warning_hook;
static uint32_t g_client_obj, g_user_obj, g_apps_obj, g_input_obj, g_utils_obj, g_generic_obj;
static int32_t  g_user_handle, g_pipe_handle;
static NSURL   *g_mailbox_dir;
static NSString *g_session_id;
static DaisySteamWiFi *g_wifi;
static BOOL g_wifi_connected, g_live_signin, g_saved_offline;
static NSDictionary *g_offline_profile;

static uint32_t currentAppID(void) { return pe2_ios_steam_appid; }

static NSDictionary *keychainQuery(void) {
    NSString *svc = NSBundle.mainBundle.bundleIdentifier ?: @"local.daisy.ios";
    NSString *acct = [NSString stringWithFormat:@"DaisySteamProfile-%u", currentAppID()];
    return @{
        (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
        (__bridge id)kSecAttrService: svc,
        (__bridge id)kSecAttrAccount: acct,
    };
}

static NSDictionary *validateProfile(id doc) {
    uint32_t aid = currentAppID();
    if (!aid || ![doc isKindOfClass:NSDictionary.class]) return nil;
    if (![doc[@"app_id"] isEqual:@(aid)] || ![doc[@"owned"] isEqual:@YES]) return nil;
    if (![doc[@"low"] isKindOfClass:NSNumber.class] || ![doc[@"high"] isKindOfClass:NSNumber.class]) return nil;
    if (![doc[@"high"] unsignedIntValue] ||
        [doc[@"low"] unsignedLongLongValue] > UINT32_MAX ||
        [doc[@"high"] unsignedLongLongValue] > UINT32_MAX) return nil;
    return doc;
}

static NSDictionary *loadKeychainProfile(void) {
    NSMutableDictionary *q = [keychainQuery() mutableCopy];
    q[(__bridge id)kSecReturnData] = @YES;
    CFTypeRef res = NULL;
    if (SecItemCopyMatching((__bridge CFDictionaryRef)q, &res) != errSecSuccess) return nil;
    NSData *data = CFBridgingRelease(res);
    return validateProfile([NSPropertyListSerialization propertyListWithData:data
                                                                     options:NSPropertyListImmutable
                                                                      format:NULL error:nil]);
}

static NSDictionary *loadBundledProfile(void) {
    NSURL *url = [NSBundle.mainBundle URLForResource:@"SteamProfile" withExtension:@"plist"];
    NSData *data = url ? [NSData dataWithContentsOfURL:url] : nil;
    if (!data) return nil;
    return validateProfile([NSPropertyListSerialization propertyListWithData:data
                                                                     options:NSPropertyListImmutable
                                                                      format:NULL error:nil]);
}

static OSStatus saveKeychainProfile(NSDictionary *doc) {
    NSDictionary *profile = @{
        @"app_id": @(currentAppID()),
        @"owned": @YES,
        @"low": doc[@"low"],
        @"high": doc[@"high"],
    };
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:profile
                                                              format:NSPropertyListBinaryFormat_v1_0
                                                             options:0 error:nil];
    if (!data) return errSecDecode;
    NSMutableDictionary *item = [keychainQuery() mutableCopy];
    item[(__bridge id)kSecAttrAccessible] = (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly;
    item[(__bridge id)kSecValueData] = data;
    OSStatus st = SecItemAdd((__bridge CFDictionaryRef)item, NULL);
    if (st == errSecDuplicateItem) {
        st = SecItemUpdate((__bridge CFDictionaryRef)keychainQuery(),
                           (__bridge CFDictionaryRef)@{(__bridge id)kSecValueData: data});
    }
    return st;
}

static NSDictionary *offlineReply(NSString *op) {
    if ([op isEqualToString:@"restart"]) return @{@"restart": @NO};
    if ([op isEqualToString:@"init"]) return @{@"initialized": @YES, @"app_id": @(currentAppID())};
    if ([op isEqualToString:@"client"]) return @{@"available": @YES};
    if ([op isEqualToString:@"hook-on"]) return @{@"registered": @YES};
    if ([op isEqualToString:@"hook-off"]) return @{@"registered": @NO};
    if ([op isEqualToString:@"user-handle"]) return @{@"handle": @1};
    if ([op isEqualToString:@"user"] || [op isEqualToString:@"apps"] || [op isEqualToString:@"input"])
        return @{@"available": @YES, @"handle": @1};
    if ([op isEqualToString:@"logged-on"]) return @{@"logged_on": @YES};
    if ([op isEqualToString:@"launch-command"]) return @{@"count": @0, @"data": @""};
    if ([op isEqualToString:@"steam-id"]) return g_offline_profile;
    return @{};
}

void pe2_ios_steam_begin(void) {
    NSURL *docs = [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask].firstObject;
    g_mailbox_dir = [docs URLByAppendingPathComponent:@"DaisySteam" isDirectory:YES];
    g_warning_hook = g_client_obj = g_user_obj = g_apps_obj = g_input_obj = g_utils_obj = g_generic_obj = 0;
    g_user_handle = g_pipe_handle = 0;
    g_generation = 0;
    g_session_id = NSUUID.UUID.UUIDString.lowercaseString;
    [g_wifi close];
    g_wifi = nil;
    g_wifi_connected = g_live_signin = g_saved_offline = NO;
    g_offline_profile = nil;

    if (!currentAppID()) return;

    g_offline_profile = loadKeychainProfile();
    if (!g_offline_profile) {
        g_offline_profile = loadBundledProfile();
        if (g_offline_profile) {
            OSStatus st = saveKeychainProfile(g_offline_profile);
            g_saved_offline = (st == errSecSuccess);
            pe2_ios_report_status(@"Stored verified Mac Steam profile in Keychain for offline play.");
        }
    }
    if (g_offline_profile) {
        pe2_ios_report_status(@"Starting with verified offline Steam profile (Keychain).");
        return;
    }

    g_wifi = [DaisySteamWiFi fromBundle];
    /* Clean up stale devicectl mailbox replies older than 1 hour. */
    NSFileManager *fm = NSFileManager.defaultManager;
    NSArray *entries = [fm contentsOfDirectoryAtURL:g_mailbox_dir
                         includingPropertiesForKeys:@[NSURLContentModificationDateKey] options:0 error:nil];
    for (NSURL *e in entries) {
        if (![e.lastPathComponent hasPrefix:@"reply-"] || ![e.pathExtension isEqualToString:@"json"]) continue;
        NSDate *mod = nil;
        if ([e getResourceValue:&mod forKey:NSURLContentModificationDateKey error:nil] &&
            mod && mod.timeIntervalSinceNow < -3600) {
            [fm removeItemAtURL:e error:nil];
        }
    }
}

static NSDictionary *makeRequest(NSString *op) {
    return @{
        @"session": g_session_id ?: @"",
        @"request": NSUUID.UUID.UUIDString.lowercaseString,
        @"op": op,
        @"app_id": @(currentAppID()),
        @"expires": @([NSDate dateWithTimeIntervalSinceNow:180].timeIntervalSince1970),
    };
}

static NSString *writeMailboxRequest(NSString *op) {
    NSError *err = nil;
    if (![NSFileManager.defaultManager createDirectoryAtURL:g_mailbox_dir
                                withIntermediateDirectories:YES attributes:nil error:&err]) return nil;
    NSDictionary *doc = makeRequest(op);
    NSData *body = [NSJSONSerialization dataWithJSONObject:doc options:0 error:nil];
    if (![body writeToURL:[g_mailbox_dir URLByAppendingPathComponent:@"request.json"]
                  options:NSDataWritingAtomic error:nil]) return nil;
    return doc[@"request"];
}

static void deliverWarnings(NSArray *warnings) {
    if (!g_warning_hook || ![warnings isKindOfClass:NSArray.class]) return;
    for (id item in warnings) {
        if (![item isKindOfClass:NSArray.class] || [item count] != 2 ||
            ![item[0] isKindOfClass:NSNumber.class] || ![item[1] isKindOfClass:NSString.class]) continue;
        NSData *data = [[NSData alloc] initWithBase64EncodedString:item[1] options:0];
        if (!data || data.length > 480) continue;
        char *msg = lo_alloc((uint32_t)data.length + 1, 1);
        if (!msg) break;
        [data getBytes:msg length:data.length];
        uint32_t args[2] = {[item[0] unsignedIntValue], A32(msg)};
        pe2_callback(g_warning_hook, args, 2);
        lo_free(msg);
    }
}

static NSDictionary *steamExchange(NSString *op) {
    if (g_offline_profile) return offlineReply(op);
    if (g_wifi) {
        if (!g_wifi_connected) pe2_ios_report_status(@"Connecting to Mac Steam helper over Wi-Fi…");
        NSDictionary *req = makeRequest(op);
        NSDictionary *doc = [g_wifi exchange:req] ?: [g_wifi exchange:req];
        if (doc) {
            if (!g_wifi_connected) pe2_ios_report_status(@"Connected to Mac Steam helper over Wi-Fi.");
            g_wifi_connected = YES;
            if ([doc[@"error"] isKindOfClass:NSString.class]) { pe2_ios_report_status(doc[@"error"]); return nil; }
            deliverWarnings(doc[@"warnings"]);
            return doc;
        }
        if (g_wifi_connected) { pe2_ios_report_status(@"Lost Wi-Fi connection to Mac Steam helper."); return nil; }
        [g_wifi close];
        g_wifi = nil;
        pe2_ios_report_status(@"Wi-Fi helper unreachable; falling back to paired-device helper.");
    }
    pe2_ios_report_status([NSString stringWithFormat:@"Waiting for Mac Steam helper (%@)…", op]);
    NSString *reqID = writeMailboxRequest(op);
    if (!reqID) return nil;
    NSURL *replyURL = [g_mailbox_dir URLByAppendingPathComponent:[NSString stringWithFormat:@"reply-%@.json", reqID]];
    double deadline = NSProcessInfo.processInfo.systemUptime + 180.0;
    while (NSProcessInfo.processInfo.systemUptime < deadline) {
        @autoreleasepool {
            NSData *bytes = [NSData dataWithContentsOfURL:replyURL];
            if (bytes && bytes.length <= 8192) {
                NSDictionary *doc = [NSJSONSerialization JSONObjectWithData:bytes options:0 error:nil];
                if ([doc isKindOfClass:NSDictionary.class] && [doc[@"session"] isEqual:g_session_id] &&
                    [doc[@"request"] isEqual:reqID] && [doc[@"op"] isEqual:op]) {
                    if ([doc[@"error"] isKindOfClass:NSString.class]) { pe2_ios_report_status(doc[@"error"]); return nil; }
                    deliverWarnings(doc[@"warnings"]);
                    return doc;
                }
            }
        }
        [NSThread sleepForTimeInterval:0.2];
    }
    pe2_ios_report_status(@"Timed out waiting for Mac Steam helper.");
    return nil;
}

void pe2_ios_steam_finish(void) {
    if (g_wifi_connected) [g_wifi exchange:makeRequest(@"finished")];
    else if (!g_offline_profile && g_mailbox_dir && currentAppID()) writeMailboxRequest(@"finished");
    [g_wifi close];
    g_wifi = nil;
    g_wifi_connected = NO;
    g_offline_profile = nil;
}

/* ---- Guest COM/vtable proxy builders ---- */
NATIVE(daisy_steam, Nop0, 0) { return 0; }
NATIVE(daisy_steam, True0, 0) { return 1; }

static uint32_t buildProxy(unsigned slots) {
    uint32_t *obj = lo_alloc((slots + 1) * sizeof(uint32_t), 1);
    if (!obj) return 0;
    obj[0] = A32(obj + 1);
    uint32_t nop = pe2_native_addr("daisy_steam.dll", "Nop0");
    for (unsigned i = 0; i < slots; ++i) obj[1 + i] = nop;
    return A32(obj);
}
static void setProxySlot(uint32_t objAddr, unsigned slot, const char *method) {
    if (!objAddr) return;
    uint32_t *vtable = P(*(uint32_t *)P(objAddr));
    vtable[slot] = pe2_native_addr("daisy_steam.dll", method);
}

/* ---- Steamworks C API exports (steam_api.dll) ---- */
CDECL(steam_api, SteamAPI_RestartAppIfNecessary) {
    if (!currentAppID()) return 0;
    if (a[0] && a[0] != currentAppID()) return 0;
    NSDictionary *doc = steamExchange(@"restart");
    return [doc[@"restart"] boolValue] ? 1 : 0;
}
CDECL(steam_api, SteamAPI_Init) {
    if (!currentAppID()) { g_generation = 1; return 1; }
    NSDictionary *doc = steamExchange(@"init");
    if (![doc[@"initialized"] isEqual:@YES]) return 0;
    g_generation = 1;
    g_user_handle = 1;
    g_pipe_handle = 1;
    return 1;
}
CDECL(steam_api, SteamAPI_InitFlat) {
    if (a[0]) ((char *)P(a[0]))[0] = 0;
    return n_steam_api_SteamAPI_Init(a) ? 0 : 1; /* k_ESteamAPIInitResult_OK = 0 */
}
CDECL(steam_api, SteamAPI_InitSafe) { return n_steam_api_SteamAPI_Init(a); }
CDECL(steam_api, SteamAPI_Shutdown) { g_generation = 0; return 0; }
CDECL(steam_api, SteamAPI_RunCallbacks) { return 0; }
CDECL(steam_api, SteamAPI_IsSteamRunning) { return g_generation ? 1 : 0; }
CDECL(steam_api, SteamAPI_RegisterCallback) { return 0; }
CDECL(steam_api, SteamAPI_UnregisterCallback) { return 0; }
CDECL(steam_api, SteamAPI_RegisterCallResult) { return 0; }
CDECL(steam_api, SteamAPI_UnregisterCallResult) { return 0; }

CDECL(steam_api, SteamAPI_GetHSteamUser) {
    if (!g_generation) return 0;
    NSDictionary *doc = steamExchange(@"user-handle");
    NSNumber *h = doc[@"handle"];
    g_user_handle = h ? h.intValue : 1;
    return (uint32_t)g_user_handle;
}
CDECL(steam_api, SteamAPI_GetHSteamPipe) {
    if (!g_generation) return 0;
    g_pipe_handle = 1;
    return (uint32_t)g_pipe_handle;
}

CDECL(steam_api, SteamInternal_ContextInit) {
    if (!g_generation || pe2_ios_image_bytes(a[0]) < 12) return 0;
    uint32_t *desc = P(a[0]);
    uint32_t ctx = a[0] + 8;
    if (desc[1] != g_generation) {
        if (desc[0] && pe2_is_program_code(desc[0])) pe2_callback(desc[0], &ctx, 1);
        desc[1] = g_generation;
    }
    return ctx;
}

static const char *readInterfaceVersion(uint32_t addr) {
    size_t maxLen = MIN(96u, pe2_ios_image_bytes(addr));
    if (!maxLen) maxLen = 96u;
    const char *s = addr ? P(addr) : NULL;
    if (!s || !memchr(s, 0, maxLen)) return "";
    return s;
}

/* ---- Interface method implementations ---- */
NATIVE(daisy_steam, SetWarningMessageHook, 1) {
    uint32_t cb = a[0];
    if (cb && !pe2_is_program_code(cb)) return 0;
    g_warning_hook = cb;
    steamExchange(cb ? @"hook-on" : @"hook-off");
    return 0;
}
NATIVE(daisy_steam, BLoggedOn, 0) {
    NSDictionary *doc = steamExchange(@"logged-on");
    BOOL on = [doc[@"logged_on"] boolValue];
    if (!g_offline_profile) g_live_signin = on;
    return on ? 1 : 0;
}
NATIVE(daisy_steam, GetSteamID, 1) {
    uint32_t dest = a[0];
    if (!dest) return 0;
    NSDictionary *doc = steamExchange(@"steam-id");
    uint32_t words[2] = {[doc[@"low"] unsignedIntValue], [doc[@"high"] unsignedIntValue]};
    memcpy(P(dest), words, sizeof(words));
    if (g_wifi_connected && g_live_signin && !g_saved_offline && words[1] &&
        [doc[@"owned"] isEqual:@YES] && [doc[@"app_id"] isEqual:@(currentAppID())]) {
        g_saved_offline = (saveKeychainProfile(doc) == errSecSuccess);
        if (g_saved_offline) pe2_ios_report_status(@"Saved verified offline Steam profile to Keychain.");
    }
    return dest;
}
NATIVE(daisy_steam, GetLaunchCommandLine, 2) {
    uint32_t dest = a[0], size = a[1];
    if (!dest || !size) return 0;
    NSDictionary *doc = steamExchange(@"launch-command");
    NSString *encoded = [doc[@"data"] isKindOfClass:NSString.class] ? doc[@"data"] : @"";
    NSData *bytes = [[NSData alloc] initWithBase64EncodedString:encoded options:0];
    size_t copyLen = bytes ? MIN(bytes.length, (size_t)size - 1) : 0;
    if (copyLen) [bytes getBytes:P(dest) length:copyLen];
    ((char *)P(dest))[copyLen] = 0;
    return [doc[@"count"] unsignedIntValue];
}
NATIVE(daisy_steam, BIsSubscribed, 0) { return g_offline_profile || g_live_signin ? 1 : 0; }
NATIVE(daisy_steam, BIsSubscribedApp, 1) { return (a[0] == currentAppID() && (g_offline_profile || g_live_signin)) ? 1 : 0; }
NATIVE(daisy_steam, GetCurrentGameLanguage, 0) {
    static char *lang;
    if (!lang) lang = lo_strdup("english");
    return A32(lang);
}
NATIVE(daisy_steam, InputInit, 1) {
    if (g_offline_profile) return pe2_ios_window_container() != nil ? 1 : 0;
    NSDictionary *doc = steamExchange((a[0] & 0xff) ? @"input-init-manual" : @"input-init-auto");
    return [doc[@"initialized"] boolValue] ? 1 : 0;
}
NATIVE(daisy_steam, GetAppID, 0) { return currentAppID(); }

static uint32_t getClientInterface(void) {
    if (!g_client_obj) {
        steamExchange(@"client");
        g_client_obj = buildProxy(48);
        setProxySlot(g_client_obj, 22, "SetWarningMessageHook");
    }
    return g_client_obj;
}
static uint32_t getUserInterface(void) {
    if (!g_user_obj) {
        steamExchange(@"user");
        g_user_obj = buildProxy(40);
        setProxySlot(g_user_obj, 1, "BLoggedOn");
        setProxySlot(g_user_obj, 2, "GetSteamID");
    }
    return g_user_obj;
}
static uint32_t getAppsInterface(void) {
    if (!g_apps_obj) {
        steamExchange(@"apps");
        g_apps_obj = buildProxy(40);
        setProxySlot(g_apps_obj, 0, "BIsSubscribed");
        setProxySlot(g_apps_obj, 5, "GetCurrentGameLanguage");
        setProxySlot(g_apps_obj, 6, "BIsSubscribedApp");
        setProxySlot(g_apps_obj, 26, "GetLaunchCommandLine");
    }
    return g_apps_obj;
}
static uint32_t getInputInterface(void) {
    if (!g_input_obj) {
        steamExchange(@"input");
        g_input_obj = buildProxy(56);
        setProxySlot(g_input_obj, 0, "InputInit");
    }
    return g_input_obj;
}
static uint32_t getUtilsInterface(void) {
    if (!g_utils_obj) {
        g_utils_obj = buildProxy(48);
        setProxySlot(g_utils_obj, 9, "GetAppID");
    }
    return g_utils_obj;
}
static uint32_t getGenericInterface(void) {
    if (!g_generic_obj) g_generic_obj = buildProxy(64);
    return g_generic_obj;
}

static uint32_t resolveInterfaceByName(const char *ver) {
    if (!strncasecmp(ver, "SteamClient", 11)) return getClientInterface();
    if (!strncasecmp(ver, "SteamUserStats", 14)) return getGenericInterface();
    if (!strncasecmp(ver, "SteamUser", 9)) return getUserInterface();
    if (!strncasecmp(ver, "STEAMAPPS_INTERFACE", 19) || !strncasecmp(ver, "SteamApps", 9)) return getAppsInterface();
    if (!strncasecmp(ver, "SteamInput", 10)) return getInputInterface();
    if (!strncasecmp(ver, "SteamUtils", 10)) return getUtilsInterface();
    /* Return a safe no-op interface object for secondary Steamworks interfaces (Friends, RemoteStorage, etc.). */
    return getGenericInterface();
}

CDECL(steam_api, SteamInternal_CreateInterface) {
    return resolveInterfaceByName(readInterfaceVersion(a[0]));
}
CDECL(steam_api, SteamInternal_FindOrCreateUserInterface) {
    return resolveInterfaceByName(readInterfaceVersion(a[1]));
}
CDECL(steam_api, SteamInternal_FindOrCreateGameServerInterface) {
    return getGenericInterface();
}
CDECL(steam_api, SteamClient) { return getClientInterface(); }
CDECL(steam_api, SteamUser) { return getUserInterface(); }
CDECL(steam_api, SteamApps) { return getAppsInterface(); }
CDECL(steam_api, SteamUtils) { return getUtilsInterface(); }
CDECL(steam_api, SteamInput) { return getInputInterface(); }
CDECL(steam_api, SteamUserStats) { return getGenericInterface(); }
CDECL(steam_api, SteamFriends) { return getGenericInterface(); }
CDECL(steam_api, SteamRemoteStorage) { return getGenericInterface(); }
