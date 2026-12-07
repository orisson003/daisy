/* Generalized WinMM mciSendStringA/W -> AVPlayer cutscene playback on iOS / iPadOS.
 * Supports arbitrary MCI aliases (not hardcoded to a single game) and resolves pre-transcoded
 * MP4/MOV assets inside the bundle's Movies/Films directory (or beside the game's data path).
 */
#import "daisy_ios.h"
#import <AVFoundation/AVFoundation.h>
#include <stdatomic.h>

static AVPlayer *g_player;
static UIView *g_movie_view;
static AVPlayerLayer *g_movie_layer;
static UIButton *g_skip_button;
static id g_finished_observer, g_failed_observer;
static NSString *g_alias;
static uint32_t g_parent_hwnd;
static bool g_playing, g_notify_on_finish;
static CGSize g_movie_size;

enum { escInactive, escWaitingForPoll, escReady, escPressed };
static atomic_int g_escape_state;

uint32_t pe2_ios_movie_escape_state(void) {
    int state = escPressed;
    if (atomic_compare_exchange_strong(&g_escape_state, &state, escReady))
        return 1;
    if (state == escWaitingForPoll &&
        atomic_compare_exchange_strong(&g_escape_state, &state, escReady)) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (atomic_load(&g_escape_state) == escReady) g_skip_button.hidden = NO;
        });
    }
    return 0;
}

void pe2_ios_close_movie(void) {
    atomic_store(&g_escape_state, escInactive);
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    if (g_finished_observer) [nc removeObserver:g_finished_observer];
    if (g_failed_observer) [nc removeObserver:g_failed_observer];
    g_finished_observer = g_failed_observer = nil;
    [g_player pause];
    [g_movie_view removeFromSuperview];
    g_movie_view = nil;
    g_skip_button = nil;
    g_movie_layer = nil;
    g_player = nil;
    g_alias = nil;
    g_playing = g_notify_on_finish = false;
    g_movie_size = CGSizeZero;
    g_parent_hwnd = 0;
}

static void movieEnded(uint32_t result) {
    atomic_store(&g_escape_state, escInactive);
    g_playing = false;
    [g_movie_view removeFromSuperview];
    if (g_notify_on_finish && g_parent_hwnd)
        pe2_ios_post_window_message(g_parent_hwnd, 0x03b9 /* MM_MCINOTIFY */, result, 1);
}

static NSURL *resolveMovieURL(NSString *winPath) {
    NSString *normalized = [winPath stringByReplacingOccurrencesOfString:@"\\" withString:@"/"];
    NSString *base = [[normalized lastPathComponent] stringByDeletingPathExtension];
    NSString *subdir = (pe2_ios_movies_dir && pe2_ios_movies_dir[0])
        ? [NSString stringWithUTF8String:pe2_ios_movies_dir] : @"Films";
    NSArray<NSString *> *exts = @[@"mp4", @"m4v", @"mov"];
    NSArray<NSString *> *names = @[base, base.lowercaseString, base.uppercaseString];
    for (NSString *n in names) {
        for (NSString *e in exts) {
            NSURL *u = [NSBundle.mainBundle URLForResource:n withExtension:e subdirectory:subdir];
            if (u) return u;
            u = [NSBundle.mainBundle URLForResource:n withExtension:e];
            if (u) return u;
        }
    }
    char *host = win2host(winPath.UTF8String);
    if (host) {
        NSString *hp = [NSString stringWithUTF8String:host];
        free(host);
        if ([NSFileManager.defaultManager isReadableFileAtPath:hp]) return [NSURL fileURLWithPath:hp];
        NSString *stem = [hp stringByDeletingPathExtension];
        for (NSString *e in exts) {
            NSString *cand = [stem stringByAppendingPathExtension:e];
            if ([NSFileManager.defaultManager isReadableFileAtPath:cand]) return [NSURL fileURLWithPath:cand];
        }
    }
    return nil;
}

static uint32_t mciOpen(NSString *command) {
    NSString *rest = [[command substringFromIndex:4] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    NSString *path = nil;
    if ([rest hasPrefix:@"\""]) {
        NSRange endq = [rest rangeOfString:@"\"" options:0 range:NSMakeRange(1, rest.length - 1)];
        if (endq.location == NSNotFound) return 259;
        path = [rest substringWithRange:NSMakeRange(1, endq.location - 1)];
    } else {
        NSRange sp = [rest rangeOfCharacterFromSet:NSCharacterSet.whitespaceCharacterSet];
        path = sp.location == NSNotFound ? rest : [rest substringToIndex:sp.location];
    }
    NSURL *url = resolveMovieURL(path);
    if (!url) return 275;
    pe2_ios_close_movie();

    NSRange aliasRange = [command rangeOfString:@" alias " options:NSCaseInsensitiveSearch];
    if (aliasRange.location != NSNotFound) {
        NSString *after = [[command substringFromIndex:NSMaxRange(aliasRange)]
                           stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        NSRange sp = [after rangeOfCharacterFromSet:NSCharacterSet.whitespaceCharacterSet];
        g_alias = (sp.location == NSNotFound ? after : [after substringToIndex:sp.location]).lowercaseString;
    } else {
        g_alias = path.lowercaseString;
    }
    NSRange parentRange = [command rangeOfString:@" parent " options:NSCaseInsensitiveSearch];
    if (parentRange.location != NSNotFound)
        g_parent_hwnd = (uint32_t)[[command substringFromIndex:NSMaxRange(parentRange)] longLongValue];

    AVPlayerItem *item = [AVPlayerItem playerItemWithURL:url];
    g_player = [AVPlayer playerWithPlayerItem:item];
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    g_finished_observer = [nc addObserverForName:AVPlayerItemDidPlayToEndTimeNotification
                                          object:item queue:NSOperationQueue.mainQueue
                                      usingBlock:^(NSNotification *note) { movieEnded(1); }];
    g_failed_observer = [nc addObserverForName:AVPlayerItemFailedToPlayToEndTimeNotification
                                        object:item queue:NSOperationQueue.mainQueue
                                    usingBlock:^(NSNotification *note) { movieEnded(8); }];
    return 0;
}

static uint32_t mciPlay(BOOL notify, uint32_t callbackHwnd) {
    if (!g_player || g_player.currentItem.status == AVPlayerItemStatusFailed) return 257;
    UIView *root = pe2_ios_window_container();
    if (!root) return 257;
    if (callbackHwnd) g_parent_hwnd = callbackHwnd;
    g_notify_on_finish = notify;
    [g_movie_view removeFromSuperview];
    g_movie_view = [[UIView alloc] initWithFrame:root.bounds];
    g_movie_view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    g_movie_view.backgroundColor = UIColor.blackColor;
    g_movie_layer = [AVPlayerLayer playerLayerWithPlayer:g_player];
    g_movie_layer.frame = g_movie_view.bounds;
    if (g_movie_size.width > 0 && g_movie_size.height > 0) {
        CGFloat scale = MIN(CGRectGetWidth(g_movie_view.bounds) / g_movie_size.width,
                            CGRectGetHeight(g_movie_view.bounds) / g_movie_size.height);
        CGSize sz = CGSizeMake(g_movie_size.width * scale, g_movie_size.height * scale);
        g_movie_layer.frame = CGRectMake((CGRectGetWidth(g_movie_view.bounds) - sz.width) / 2,
                                         (CGRectGetHeight(g_movie_view.bounds) - sz.height) / 2,
                                         sz.width, sz.height);
    }
    g_movie_layer.videoGravity = AVLayerVideoGravityResizeAspect;
    [g_movie_view.layer addSublayer:g_movie_layer];

    UIButtonConfiguration *cfg = [UIButtonConfiguration filledButtonConfiguration];
    cfg.title = @"Skip";
    cfg.cornerStyle = UIButtonConfigurationCornerStyleCapsule;
    cfg.baseForegroundColor = UIColor.whiteColor;
    cfg.baseBackgroundColor = [UIColor colorWithWhite:0.12 alpha:0.85];
    cfg.contentInsets = NSDirectionalEdgeInsetsMake(8, 20, 8, 20);
    UIButton *btn = [UIButton buttonWithConfiguration:cfg primaryAction:nil];
    btn.accessibilityLabel = @"Skip cutscene";
    btn.hidden = YES;
    btn.translatesAutoresizingMaskIntoConstraints = NO;
    [btn addAction:[UIAction actionWithHandler:^(UIAction *action) {
        if (action.sender != g_skip_button) return;
        int state = escReady;
        if (atomic_compare_exchange_strong(&g_escape_state, &state, escPressed))
            g_skip_button.enabled = NO;
    }] forControlEvents:UIControlEventTouchUpInside];
    [g_movie_view addSubview:btn];
    UILayoutGuide *safe = g_movie_view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [btn.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-16],
        [btn.topAnchor constraintEqualToAnchor:safe.topAnchor constant:12],
        [btn.heightAnchor constraintGreaterThanOrEqualToConstant:44],
    ]];
    g_skip_button = btn;
    atomic_store(&g_escape_state, escWaitingForPoll);
    [root addSubview:g_movie_view];
    g_playing = true;
    [g_player play];
    return 0;
}

static uint32_t runMciCommand(NSString *command, char *outBuf, uint32_t outCap, uint32_t callbackHwnd) {
    NSString *lower = [command.lowercaseString stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    __block uint32_t result = 261;
    __block const char *mode = NULL;
    dispatch_sync(dispatch_get_main_queue(), ^{
        if ([lower hasPrefix:@"open "]) {
            result = mciOpen(command);
        } else if ([lower hasPrefix:@"close "]) {
            pe2_ios_close_movie();
            result = 0;
        } else if ([lower hasPrefix:@"stop "]) {
            [g_player pause];
            movieEnded(4);
            result = 0;
        } else if ([lower hasPrefix:@"pause "]) {
            [g_player pause];
            g_playing = false;
            result = 0;
        } else if ([lower hasPrefix:@"put "] && [lower containsString:@" window at "]) {
            NSRange at = [lower rangeOfString:@" window at "];
            int x = 0, y = 0, w = 0, h = 0;
            if (sscanf([lower substringFromIndex:NSMaxRange(at)].UTF8String, "%d %d %d %d", &x, &y, &w, &h) == 4 && w > 0 && h > 0) {
                g_movie_size = CGSizeMake(w, h);
                result = g_player ? 0 : 257;
            } else {
                result = 259;
            }
        } else if ([lower hasPrefix:@"play "]) {
            result = mciPlay([lower containsString:@" notify"], callbackHwnd);
        } else if ([lower hasPrefix:@"status "] && [lower hasSuffix:@" mode"]) {
            if (g_player.currentItem.status == AVPlayerItemStatusFailed && g_playing) movieEnded(8);
            mode = g_playing ? "playing" : "stopped";
            result = g_player ? 0 : 257;
        }
    });
    if (!result && mode && outBuf && outCap) strlcpy(outBuf, mode, outCap);
    return result;
}

NATIVE(winmm, mciSendStringA, 4) {
    if (!a[0]) return 259;
    NSString *cmd = [NSString stringWithUTF8String:P(a[0])];
    if (!cmd) return 259;
    return runMciCommand(cmd, a[1] ? P(a[1]) : NULL, a[2], a[3]);
}
NATIVE(winmm, mciSendStringW, 4) {
    if (!a[0]) return 259;
    char *u = w2u(P(a[0]));
    NSString *cmd = u ? [NSString stringWithUTF8String:u] : nil;
    free(u);
    if (!cmd) return 259;
    char tmp[128] = {0};
    uint32_t r = runMciCommand(cmd, tmp, sizeof tmp, a[3]);
    if (!r && tmp[0] && a[1] && a[2]) u2w(tmp, P(a[1]), a[2]);
    return r;
}
