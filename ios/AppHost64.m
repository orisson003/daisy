/* Generic UIKit host for DAISY 64-bit (PE32+ / w64) iOS / iPadOS applications.
 *
 * Lifecycle:
 *  1. Starts UIKit on the main thread (UIApplicationMain) with a full-screen container view.
 *  2. Atomically seeds read-only bundled `data/` into writable Application Support/<AppName>/data.
 *  3. Sets W64_ROOT (and optional W64_SUB / W64_ARGS) and launches the 64-bit guest thread (8 MiB stack).
 *  4. Calls w64_init(), w64_prepare(), w64_load() for every bundled DLL, and w64_run() for the main EXE.
 *  5. Forwards hardware keyboard presses and provides the root view/VC for w64/user32.m UIKit windows & alerts.
 */
#import <UIKit/UIKit.h>
#import <AVFoundation/AVFoundation.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "w64/w64.h"

extern const w64_mod *const app_mods[];
extern void w64_prepare(const w64_mod *, int, char **);
extern int w64_map_images(char *err, size_t errcap);
extern void w64_ios_handle_presses(NSSet<UIPress *> *presses, BOOL down);

__attribute__((weak)) const char *daisy64_ios_app_name = NULL;
__attribute__((weak)) const char *daisy64_ios_sub = NULL;
__attribute__((weak)) const char *daisy64_ios_args = NULL;
__attribute__((weak)) int w64_offline = 0;

static UIView *g_host_view = nil;
static UIViewController *g_root_vc = nil;
static NSString *const Daisy64StatusNotification = @"Daisy64StatusNotification";

UIView *w64_ios_host_view(void) { return g_host_view; }
UIViewController *w64_ios_root_vc(void) { return g_root_vc; }

static NSString *appDisplayName(void) {
    if (daisy64_ios_app_name && daisy64_ios_app_name[0]) {
        return [NSString stringWithUTF8String:daisy64_ios_app_name];
    }
    NSString *name = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleDisplayName"]
                  ?: [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleName"];
    return name.length ? name : @"DAISY64App";
}

static void reportStatus(NSString *msg) {
    if (!msg) return;
    NSLog(@"[DAISY64 iOS] %@", msg);
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSNotificationCenter.defaultCenter postNotificationName:Daisy64StatusNotification object:msg];
    });
}

/* Atomically copy bundled read-only `data/` into writable Application Support/<AppName>/data once. */
static NSURL *prepareWritableDataDir(NSError **error) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSURL *support = [fm URLsForDirectory:NSApplicationSupportDirectory inDomains:NSUserDomainMask].firstObject;
    NSURL *root = [support URLByAppendingPathComponent:appDisplayName() isDirectory:YES];
    NSURL *data = [root URLByAppendingPathComponent:@"data" isDirectory:YES];
    NSURL *marker = [root URLByAppendingPathComponent:@".daisy64-seeded"];

    NSURL *bundleData = [NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:@"data" isDirectory:YES];
    BOOL isDir = NO;
    BOOL hasBundleData = [fm fileExistsAtPath:bundleData.path isDirectory:&isDir] && isDir;

    if ([fm fileExistsAtPath:marker.path] && [fm fileExistsAtPath:data.path]) return data;
    if (![fm createDirectoryAtURL:root withIntermediateDirectories:YES attributes:nil error:error]) return nil;
    [root setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:nil];

    if (!hasBundleData) {
        if (![fm createDirectoryAtURL:data withIntermediateDirectories:YES attributes:nil error:error]) return nil;
        return data;
    }

    NSURL *staging = [root URLByAppendingPathComponent:@"data-installing" isDirectory:YES];
    [fm removeItemAtURL:staging error:nil];
    reportStatus(@"Preparing program files (first launch)…");
    if (![fm copyItemAtURL:bundleData toURL:staging error:error]) return nil;
    if ([fm fileExistsAtPath:data.path]) [fm removeItemAtURL:data error:nil];
    if (![fm moveItemAtURL:staging toURL:data error:nil]) return nil;
    NSString *ver = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleVersion"] ?: @"1";
    [ver writeToURL:marker atomically:YES encoding:NSUTF8StringEncoding error:nil];
    return data;
}

@interface Daisy64RootViewController : UIViewController
@property(nonatomic, strong) UILabel *statusLabel;
@property(nonatomic, strong) UIView *canvasHost;
@end

@implementation Daisy64RootViewController
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = UIColor.blackColor;

    UILabel *label = [UILabel new];
    label.translatesAutoresizingMaskIntoConstraints = NO;
    label.textColor = [UIColor colorWithWhite:0.92 alpha:1.0];
    label.font = [UIFont monospacedSystemFontOfSize:15 weight:UIFontWeightRegular];
    label.numberOfLines = 0;
    label.textAlignment = NSTextAlignmentCenter;
    label.text = [NSString stringWithFormat:@"Starting %@ (64-bit)…", appDisplayName()];
    [self.view addSubview:label];
    self.statusLabel = label;

    UIView *host = [[UIView alloc] initWithFrame:self.view.bounds];
    host.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    host.backgroundColor = UIColor.clearColor;
    [self.view addSubview:host];
    self.canvasHost = host;
    g_host_view = host;

    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [label.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:24],
        [label.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-24],
        [label.centerYAnchor constraintEqualToAnchor:safe.centerYAnchor],
    ]];
}

- (BOOL)prefersStatusBarHidden { return YES; }
- (BOOL)prefersHomeIndicatorAutoHidden { return YES; }

- (void)pressesBegan:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    w64_ios_handle_presses(presses, YES);
    [super pressesBegan:presses withEvent:event];
}
- (void)pressesEnded:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    w64_ios_handle_presses(presses, NO);
    [super pressesEnded:presses withEvent:event];
}
- (void)pressesCancelled:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    w64_ios_handle_presses(presses, NO);
    [super pressesCancelled:presses withEvent:event];
}
@end

static void *guest64ThreadMain(void *arg) {
    (void)arg;
    @autoreleasepool {
        NSError *err = nil;
        NSURL *dataDir = prepareWritableDataDir(&err);
        if (!dataDir) {
            reportStatus([NSString stringWithFormat:@"Failed to prepare data folder:\n%@",
                          err.localizedDescription ?: @"unknown error"]);
            return NULL;
        }
        setenv("W64_ROOT", dataDir.fileSystemRepresentation, 1);
        if (daisy64_ios_sub && daisy64_ios_sub[0]) setenv("W64_SUB", daisy64_ios_sub, 0);
        if (daisy64_ios_args && daisy64_ios_args[0]) setenv("W64_ARGS", daisy64_ios_args, 0);

        char *av[64];
        int ac = 0;
        av[ac++] = (char *)"app.exe";
        const char *extra = getenv("W64_ARGS");
        char *copy = (extra && *extra) ? strdup(extra) : NULL;
        if (copy) {
            for (char *t = strtok(copy, ","); t && ac < 63; t = strtok(NULL, ",")) av[ac++] = t;
        }
        av[ac] = NULL;

        int last = 0;
        while (app_mods[last] && app_mods[last + 1]) last++;
        if (!app_mods[last]) {
            reportStatus(@"No 64-bit Windows modules linked.");
            free(copy);
            return NULL;
        }

        char mapErr[256] = {0};
        if (w64_map_images(mapErr, sizeof mapErr) != 0) {
            const w64_mod *mainMod = app_mods[last];
            size_t mlen = mainMod ? strlen(mainMod->name) : 0;
            BOOL isMainExe = mlen > 0 && strncmp(mapErr, mainMod->name, mlen) == 0 && mapErr[mlen] == ':'
                             && mainMod->base >= 0x100000000ULL;
            NSString *hint = isMainExe
                ? @"This is the main executable's preferred ImageBase, which --base64 does not move. Run DaisyProbe64 on this device to check available 64-bit virtual address ranges."
                : @"Try rebuilding with a different --base64 address (run DaisyProbe64 on this device to check available 64-bit virtual address ranges).";
            reportStatus([NSString stringWithFormat:@"Memory mapping failed:\n%s\n\n%@",
                          mapErr[0] ? mapErr : "unable to map 64-bit Windows image", hint]);
            free(copy);
            return NULL;
        }

        w64_init();
        w64_prepare(app_mods[last], ac, av);
        for (int i = 0; i < last; i++) {
            if (w64_load(app_mods[i])) {
                reportStatus([NSString stringWithFormat:@"Failed to load DLL %s", app_mods[i]->name]);
                free(copy);
                return NULL;
            }
        }
        int r = w64_run(app_mods[last], ac, av);
        fflush(NULL);
        free(copy);
        reportStatus([NSString stringWithFormat:@"%@ exited (code %d).", appDisplayName(), r]);
    }
    return NULL;
}

@interface DaisySceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) Daisy64RootViewController *rootVC;
@end

@implementation DaisySceneDelegate
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)connectionOptions {
    (void)session; (void)connectionOptions;
    if (![scene isKindOfClass:[UIWindowScene class]]) return;
    UIWindowScene *ws = (UIWindowScene *)scene;

    self.window = [[UIWindow alloc] initWithWindowScene:ws];
    self.rootVC = [Daisy64RootViewController new];
    g_root_vc = self.rootVC;
    self.window.rootViewController = self.rootVC;
    [self.window makeKeyAndVisible];

    __weak typeof(self) weakSelf = self;
    [NSNotificationCenter.defaultCenter addObserverForName:Daisy64StatusNotification
                                                    object:nil
                                                     queue:NSOperationQueue.mainQueue
                                                usingBlock:^(NSNotification *note) {
        if ([note.object isKindOfClass:NSString.class]) {
            weakSelf.rootVC.statusLabel.text = note.object;
        }
    }];

    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 8 << 20);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_create(&t, &at, guest64ThreadMain, NULL);
        pthread_attr_destroy(&at);
    });
}
@end

@interface Daisy64AppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation Daisy64AppDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
    (void)application; (void)launchOptions;
    [[AVAudioSession sharedInstance] setCategory:AVAudioSessionCategoryPlayback error:nil];
    [[AVAudioSession sharedInstance] setActive:YES error:nil];
    return YES;
}

- (UISceneConfiguration *)application:(UIApplication *)application
configurationForConnectingSceneSession:(UISceneSession *)connectingSceneSession
                              options:(UISceneConnectionOptions *)options {
    (void)application; (void)options;
    UISceneConfiguration *cfg = [[UISceneConfiguration alloc] initWithName:@"Default Configuration"
                                                              sessionRole:connectingSceneSession.role];
    cfg.delegateClass = DaisySceneDelegate.class;
    return cfg;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(Daisy64AppDelegate.class));
    }
}
