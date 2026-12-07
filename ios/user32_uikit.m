/* user32 + UIKit / CAMetalLayer / touch / pointer / keyboard host for DAISY iOS / iPadOS. */
#import "daisy_ios.h"
#import <CoreFoundation/CoreFoundation.h>
#import <QuartzCore/QuartzCore.h>
#import <QuartzCore/CAMetalLayer.h>
#include "input.h"
#include <math.h>
#include <pthread.h>
#include <stdlib.h>

/* ---- shared DirectInput / Win32 input state (runtime/input.h) ---- */
uint8_t pe2_dik[256], pe2_vk[256], pe2_mouse_btn[8], pe2_mouse_press[8];
int32_t pe2_mouse_dx, pe2_mouse_dy, pe2_mouse_dz;
int     pe2_mouse_captured;

typedef struct { uint8_t scan, down; uint32_t time, seq; } DikEvent;
static DikEvent g_kb[256];
static uint32_t g_kh, g_kt, g_kseq;
static pthread_mutex_t g_input_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t nowMs(void) { return (uint32_t)(NSProcessInfo.processInfo.systemUptime * 1000.0); }

void pe2_dik_event(uint8_t scan, int down) {
    pthread_mutex_lock(&g_input_lock);
    if ((g_kt + 1) % 256 == g_kh) g_kh = (g_kh + 1) % 256;
    g_kb[g_kt] = (DikEvent){scan, (uint8_t)(down ? 1 : 0), nowMs(), g_kseq++};
    g_kt = (g_kt + 1) % 256;
    pthread_mutex_unlock(&g_input_lock);
}
int pe2_dik_pop(uint8_t *scan, int *down, uint32_t *time, uint32_t *seq) {
    pthread_mutex_lock(&g_input_lock);
    if (g_kh == g_kt) { pthread_mutex_unlock(&g_input_lock); return 0; }
    DikEvent e = g_kb[g_kh];
    g_kh = (g_kh + 1) % 256;
    pthread_mutex_unlock(&g_input_lock);
    *scan = e.scan; *down = e.down; *time = e.time; *seq = e.seq;
    return 1;
}
void pe2_pump_events(void) { /* UIKit pumps events on the main runloop; guest runs on its own thread. */ }
void pe2_set_mouse_capture(int on) { pe2_mouse_captured = on ? 1 : 0; }

/* ---- Win32 constants & tables ---- */
enum {
    WM_CREATE = 1, WM_DESTROY = 2, WM_SIZE = 5, WM_ACTIVATE = 6, WM_SETFOCUS = 7,
    WM_PAINT = 15, WM_CLOSE = 16, WM_QUIT = 18, WM_SHOWWINDOW = 24, WM_ACTIVATEAPP = 28,
    WM_SETFONT = 48, WM_NCCREATE = 129, WM_NCDESTROY = 130,
    WM_KEYDOWN = 256, WM_KEYUP = 257, WM_CHAR = 258, WM_COMMAND = 273, WM_TIMER = 275,
    WM_MOUSEMOVE = 0x200, WM_LBUTTONDOWN = 0x201, WM_LBUTTONUP = 0x202,
    WM_RBUTTONDOWN = 0x204, WM_RBUTTONUP = 0x205
};
enum { windowBase = 0x10010, fontBase = 0x20000, desktopHwnd = 0x10000 };
static const uint32_t childStyle = 0x40000000u, visibleStyle = 0x10000000u;

typedef struct {
    NSString *name;
    uint32_t proc, instance, style, cursor;
} WindowClass;

typedef struct {
    uint32_t handle, proc, instance, style, exstyle, userdata, parent, font;
    int32_t x, y, width, height;
    bool visible, destroying;
} GuestWindow;

typedef struct {
    uint32_t window, message, wparam, lparam, time;
    int32_t x, y;
} GuestMessage;

static WindowClass g_classes[64];
static unsigned g_class_count;
static GuestWindow g_windows[64];
static UIFont *g_fonts[256];
static NSUInteger g_font_count;
static uint32_t g_screen_w = 1024, g_screen_h = 768;
static uint32_t g_display_w = 1024, g_display_h = 768;
static uint32_t g_active_hwnd;

static int32_t g_cursor_x, g_cursor_y;
static bool g_lbtn_down, g_lbtn_pressed, g_rbtn_down, g_rbtn_pressed;
static int32_t g_cursor_show_count;

static GuestMessage g_queue[512];
static size_t g_qcount;
static pthread_mutex_t g_qlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_qready = PTHREAD_COND_INITIALIZER;

static UIView *g_root_view;
static NSMutableDictionary<NSNumber *, UIView *> *g_views;
static NSMutableDictionary<NSNumber *, UILabel *> *g_paint_labels;
static CADisplayLink *g_display_link;

static void postMessage(GuestMessage msg);
static void updatePointer(uint32_t handle, CGPoint point, uint32_t msg);

/* ---- UIKit views: CAMetalLayer-backed canvas supports GDI, DirectDraw, and D3D9 ---- */
@interface DaisyGuestCanvas : UIView
@property(nonatomic) uint32_t guestHandle;
@end

@implementation DaisyGuestCanvas
+ (Class)layerClass { return CAMetalLayer.class; }

- (instancetype)initWithFrame:(CGRect)frame {
    if ((self = [super initWithFrame:frame])) {
        self.multipleTouchEnabled = YES;
        self.backgroundColor = UIColor.blackColor;
        UIHoverGestureRecognizer *hover = [[UIHoverGestureRecognizer alloc] initWithTarget:self action:@selector(handleHover:)];
        [self addGestureRecognizer:hover];
        UITapGestureRecognizer *twoFingerTap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(handleRightClick:)];
        twoFingerTap.numberOfTouchesRequired = 2;
        [self addGestureRecognizer:twoFingerTap];
    }
    return self;
}

- (void)handleHover:(UIHoverGestureRecognizer *)rec {
    if (rec.state == UIGestureRecognizerStateBegan || rec.state == UIGestureRecognizerStateChanged) {
        updatePointer(self.guestHandle, [rec locationInView:self], WM_MOUSEMOVE);
    }
}

- (void)handleRightClick:(UITapGestureRecognizer *)rec {
    CGPoint pt = [rec locationInView:self];
    updatePointer(self.guestHandle, pt, WM_RBUTTONDOWN);
    updatePointer(self.guestHandle, pt, WM_RBUTTONUP);
}

- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    if (event.allTouches.count >= 2) return;
    UITouch *t = touches.anyObject;
    updatePointer(self.guestHandle, [t locationInView:self], WM_LBUTTONDOWN);
}
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    if (event.allTouches.count >= 2) return;
    UITouch *t = touches.anyObject;
    updatePointer(self.guestHandle, [t locationInView:self], WM_MOUSEMOVE);
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    UITouch *t = touches.anyObject;
    updatePointer(self.guestHandle, [t locationInView:self], WM_LBUTTONUP);
}
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    [self touchesEnded:touches withEvent:event];
}
@end

@interface DaisyGuestPanel : UIView
@property(nonatomic) uint32_t guestHandle;
@property(nonatomic, strong) DaisyGuestCanvas *canvas;
@property(nonatomic) CGSize guestSize;
@property(nonatomic, strong) UIImageView *frameView;
@end

@implementation DaisyGuestPanel
- (void)layoutSubviews {
    [super layoutSubviews];
    CGSize sz = self.guestSize;
    if (sz.width <= 0 || sz.height <= 0) return;
    CGFloat scale = MIN(self.bounds.size.width / sz.width, self.bounds.size.height / sz.height);
    self.canvas.transform = CGAffineTransformMakeScale(MAX(scale, 0.01), MAX(scale, 0.01));
    self.canvas.center = CGPointMake(CGRectGetMidX(self.bounds), CGRectGetMidY(self.bounds));
}
@end

@interface DaisyGdiPresenter : NSObject
- (void)presentFrames:(CADisplayLink *)link;
@end

@implementation DaisyGdiPresenter
- (void)presentFrames:(CADisplayLink *)link {
    (void)link;
    for (UIView *view in g_views.objectEnumerator) {
        if (view.hidden || ![view isKindOfClass:DaisyGuestPanel.class]) continue;
        DaisyGuestPanel *panel = (DaisyGuestPanel *)view;
        CGImageRef frame = pe2_ios_copy_gdi_frame(panel.guestHandle);
        if (!frame) continue;
        panel.frameView.image = [UIImage imageWithCGImage:frame];
        CGImageRelease(frame);
    }
}
@end

/* ---- Cross-module host hooks ---- */
void pe2_display_size(uint32_t *w, uint32_t *h) {
    if (w) *w = g_display_w;
    if (h) *h = g_display_h;
}

static GuestWindow *windowFor(uint32_t handle) {
    if (handle < windowBase || handle - windowBase >= sizeof(g_windows) / sizeof(*g_windows)) return NULL;
    GuestWindow *w = &g_windows[handle - windowBase];
    return w->handle == handle ? w : NULL;
}

bool pe2_ios_client_size(uint32_t handle, int32_t *width, int32_t *height) {
    GuestWindow *w = windowFor(handle);
    if (!w) return false;
    if (width) *width = w->width;
    if (height) *height = w->height;
    return w->width > 0 && w->height > 0;
}

void pe2_window_size(gp h, int *cw, int *ch) {
    GuestWindow *w = windowFor(h);
    if (cw) *cw = w && w->width > 0 ? w->width : (int)g_display_w;
    if (ch) *ch = w && w->height > 0 ? w->height : (int)g_display_h;
}

void pe2_set_mode(gp h, int mw, int mh) {
    if (mw <= 0 || mh <= 0) return;
    g_display_w = (uint32_t)mw;
    g_display_h = (uint32_t)mh;
    GuestWindow *w = windowFor(h);
    if (w) {
        w->width = mw;
        w->height = mh;
        dispatch_async(dispatch_get_main_queue(), ^{
            UIView *v = g_views[@(h)];
            if ([v isKindOfClass:DaisyGuestPanel.class]) {
                DaisyGuestPanel *p = (DaisyGuestPanel *)v;
                p.guestSize = CGSizeMake(mw, mh);
                p.canvas.bounds = CGRectMake(0, 0, mw, mh);
                [p setNeedsLayout];
            }
        });
    }
}

void pe2_autoclick_frame(uint64_t f) { (void)f; }

UIView *pe2_hwnd_view(uint32_t h) {
    __block UIView *res = nil;
    void (^lookup)(void) = ^{
        UIView *v = h ? g_views[@(h)] : nil;
        if (!v) {
            for (UIView *cand in g_views.objectEnumerator) {
                if ([cand isKindOfClass:DaisyGuestPanel.class]) { v = cand; break; }
            }
        }
        if ([v isKindOfClass:DaisyGuestPanel.class]) res = ((DaisyGuestPanel *)v).canvas;
        else res = v;
    };
    if (pthread_main_np()) lookup();
    else dispatch_sync(dispatch_get_main_queue(), lookup);
    return res;
}

CAMetalLayer *pe2_window_layer(gp h) {
    UIView *v = pe2_hwnd_view(h);
    if (!v) return nil;
    __block CAMetalLayer *ly = nil;
    void (^get)(void) = ^{
        if ([v.layer isKindOfClass:CAMetalLayer.class]) {
            ly = (CAMetalLayer *)v.layer;
            ly.contentsScale = 1.0;
        }
    };
    if (pthread_main_np()) get();
    else dispatch_sync(dispatch_get_main_queue(), get);
    return ly;
}

void pe2_ios_attach_windows(UIView *root) {
    g_root_view = root;
    g_views = [NSMutableDictionary new];
    g_paint_labels = [NSMutableDictionary new];
    CGSize sz = UIScreen.mainScreen.bounds.size;
    g_screen_w = g_display_w = (uint32_t)MAX(1, sz.width);
    g_screen_h = g_display_h = (uint32_t)MAX(1, sz.height);
    g_display_link = [CADisplayLink displayLinkWithTarget:[DaisyGdiPresenter new] selector:@selector(presentFrames:)];
    g_display_link.preferredFrameRateRange = CAFrameRateRangeMake(30, 60, 60);
    g_display_link.paused = YES;
    [g_display_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}

UIView *pe2_ios_window_container(void) { return g_root_view; }

void pe2_ios_remove_windows(void) {
    [g_display_link invalidate];
    g_display_link = nil;
    pe2_ios_close_movie();
    for (UIView *v in g_views.allValues) [v removeFromSuperview];
    [g_views removeAllObjects];
    [g_paint_labels removeAllObjects];
    memset(g_windows, 0, sizeof(g_windows));
    g_class_count = 0;
    g_active_hwnd = 0;
    pthread_mutex_lock(&g_qlock);
    g_qcount = 0;
    pthread_mutex_unlock(&g_qlock);
}

/* ---- Hardware keyboard (UIKey -> Windows VK + DirectInput scancode) ---- */
static bool hidToWin(UIKeyboardHIDUsage code, uint8_t *vk, uint8_t *scan) {
    if (code >= UIKeyboardHIDUsageKeyboardA && code <= UIKeyboardHIDUsageKeyboardZ) {
        static const uint8_t kScan[26] = {30,48,46,32,18,33,34,35,23,36,37,38,50,49,24,25,16,19,31,20,22,47,17,45,21,44};
        NSInteger idx = code - UIKeyboardHIDUsageKeyboardA;
        *vk = (uint8_t)('A' + idx); *scan = kScan[idx]; return true;
    }
    if (code >= UIKeyboardHIDUsageKeyboard1 && code <= UIKeyboardHIDUsageKeyboard9) {
        NSInteger idx = code - UIKeyboardHIDUsageKeyboard1;
        *vk = (uint8_t)('1' + idx); *scan = (uint8_t)(2 + idx); return true;
    }
    switch (code) {
        case UIKeyboardHIDUsageKeyboard0: *vk = '0'; *scan = 11; return true;
        case UIKeyboardHIDUsageKeyboardReturnOrEnter: *vk = 0x0D; *scan = 28; return true;
        case UIKeyboardHIDUsageKeyboardEscape: *vk = 0x1B; *scan = 1; return true;
        case UIKeyboardHIDUsageKeyboardDeleteOrBackspace: *vk = 0x08; *scan = 14; return true;
        case UIKeyboardHIDUsageKeyboardTab: *vk = 0x09; *scan = 15; return true;
        case UIKeyboardHIDUsageKeyboardSpacebar: *vk = 0x20; *scan = 57; return true;
        case UIKeyboardHIDUsageKeyboardLeftArrow: *vk = 0x25; *scan = 0xCB; return true;
        case UIKeyboardHIDUsageKeyboardRightArrow: *vk = 0x27; *scan = 0xCD; return true;
        case UIKeyboardHIDUsageKeyboardDownArrow: *vk = 0x28; *scan = 0xD0; return true;
        case UIKeyboardHIDUsageKeyboardUpArrow: *vk = 0x26; *scan = 0xC8; return true;
        case UIKeyboardHIDUsageKeyboardLeftShift: case UIKeyboardHIDUsageKeyboardRightShift: *vk = 0x10; *scan = 42; return true;
        case UIKeyboardHIDUsageKeyboardLeftControl: case UIKeyboardHIDUsageKeyboardRightControl: *vk = 0x11; *scan = 29; return true;
        case UIKeyboardHIDUsageKeyboardLeftAlt: case UIKeyboardHIDUsageKeyboardRightAlt: *vk = 0x12; *scan = 56; return true;
        default:
            if (code >= UIKeyboardHIDUsageKeyboardF1 && code <= UIKeyboardHIDUsageKeyboardF12) {
                NSInteger idx = code - UIKeyboardHIDUsageKeyboardF1;
                *vk = (uint8_t)(0x70 + idx);
                *scan = (uint8_t)(idx < 10 ? 59 + idx : (idx == 10 ? 87 : 88));
                return true;
            }
            return false;
    }
}

void pe2_ios_handle_presses(NSSet<UIPress *> *presses, BOOL down) {
    uint32_t target = g_active_hwnd;
    for (UIPress *p in presses) {
        UIKey *k = p.key;
        if (!k) continue;
        uint8_t vk = 0, scan = 0;
        if (!hidToWin(k.keyCode, &vk, &scan)) continue;
        pe2_dik[scan] = down ? 0x80 : 0;
        pe2_vk[vk] = down ? 0x80 : 0;
        pe2_dik_event(scan, down ? 1 : 0);
        uint32_t lp = 1u | ((uint32_t)(scan & 0x7f) << 16) | ((scan & 0x80) ? (1u << 24) : 0) | (down ? 0 : (3u << 30));
        if (target) {
            postMessage((GuestMessage){.window = target, .message = down ? WM_KEYDOWN : WM_KEYUP, .wparam = vk, .lparam = lp});
            if (down && k.characters.length == 1) {
                unichar ch = [k.characters characterAtIndex:0];
                if (ch >= 0x20 && ch < 0x7f) {
                    postMessage((GuestMessage){.window = target, .message = WM_CHAR, .wparam = ch, .lparam = lp});
                }
            }
        }
    }
}

/* ---- Message queue ---- */
static void postMessage(GuestMessage msg) {
    msg.time = nowMs();
    pthread_mutex_lock(&g_qlock);
    if (msg.message == WM_PAINT) {
        for (size_t i = 0; i < g_qcount; ++i) {
            if (g_queue[i].message == WM_PAINT && g_queue[i].window == msg.window) {
                pthread_mutex_unlock(&g_qlock);
                return;
            }
        }
    }
    if (msg.message == WM_MOUSEMOVE && g_qcount && g_queue[g_qcount - 1].message == WM_MOUSEMOVE &&
        g_queue[g_qcount - 1].window == msg.window) {
        g_queue[g_qcount - 1] = msg;
    } else if (g_qcount < sizeof(g_queue) / sizeof(*g_queue)) {
        g_queue[g_qcount++] = msg;
        pthread_cond_signal(&g_qready);
    }
    pthread_mutex_unlock(&g_qlock);
}

void pe2_ios_post_window_message(uint32_t handle, uint32_t msg, uint32_t wp, uint32_t lp) {
    postMessage((GuestMessage){.window = handle, .message = msg, .wparam = wp, .lparam = lp});
}

static bool validatePaint(uint32_t handle) {
    pthread_mutex_lock(&g_qlock);
    for (size_t i = 0; i < g_qcount; ++i) {
        if (g_queue[i].window == handle && g_queue[i].message == WM_PAINT) {
            --g_qcount;
            memmove(g_queue + i, g_queue + i + 1, (g_qcount - i) * sizeof(*g_queue));
            pthread_mutex_unlock(&g_qlock);
            return true;
        }
    }
    pthread_mutex_unlock(&g_qlock);
    return false;
}

static void updatePointer(uint32_t handle, CGPoint point, uint32_t msg) {
    int32_t x = (int32_t)point.x, y = (int32_t)point.y;
    pthread_mutex_lock(&g_qlock);
    pe2_mouse_dx += x - g_cursor_x;
    pe2_mouse_dy += y - g_cursor_y;
    g_cursor_x = x;
    g_cursor_y = y;
    if (msg == WM_LBUTTONDOWN) { g_lbtn_down = g_lbtn_pressed = true; pe2_mouse_btn[0] = pe2_mouse_press[0] = 0x80; pe2_vk[1] = 0x80; }
    if (msg == WM_LBUTTONUP)   { g_lbtn_down = false; pe2_mouse_btn[0] = 0; pe2_vk[1] = 0; }
    if (msg == WM_RBUTTONDOWN) { g_rbtn_down = g_rbtn_pressed = true; pe2_mouse_btn[1] = pe2_mouse_press[1] = 0x80; pe2_vk[2] = 0x80; }
    if (msg == WM_RBUTTONUP)   { g_rbtn_down = false; pe2_mouse_btn[1] = 0; pe2_vk[2] = 0; }
    uint32_t buttons = (g_lbtn_down ? 1u : 0u) | (g_rbtn_down ? 2u : 0u);
    pthread_mutex_unlock(&g_qlock);
    postMessage((GuestMessage){
        .window = handle, .message = msg, .wparam = buttons,
        .lparam = (uint16_t)x | ((uint32_t)(uint16_t)y << 16), .x = x, .y = y
    });
}

static bool readMessage(GuestMessage *out, const uint32_t *args, bool remove, bool wait) {
    pthread_mutex_lock(&g_qlock);
    do {
        for (size_t i = 0; i < g_qcount; ++i) {
            GuestMessage m = g_queue[i];
            if (m.message != WM_QUIT &&
                ((args[1] && m.window != args[1]) ||
                 ((args[2] || args[3]) && (m.message < args[2] || m.message > args[3])))) continue;
            *out = m;
            if (remove) {
                --g_qcount;
                memmove(g_queue + i, g_queue + i + 1, (g_qcount - i) * sizeof(*g_queue));
            }
            pthread_mutex_unlock(&g_qlock);
            return true;
        }
        if (wait) pthread_cond_wait(&g_qready, &g_qlock);
    } while (wait);
    pthread_mutex_unlock(&g_qlock);
    return false;
}

static uint32_t sendWindowMessage(GuestWindow *w, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (!w || !w->proc) return 0;
    uint32_t args[4] = {w->handle, msg, wp, lp};
    return (uint32_t)pe2_callback(w->proc, args, 4);
}

static NSString *ansiText(uint32_t addr, int32_t len) {
    if (!addr) return @"";
    const char *bytes = P(addr);
    size_t count = len < 0 ? strlen(bytes) : (size_t)len;
    NSStringEncoding big5 = CFStringConvertEncodingToNSStringEncoding(kCFStringEncodingBig5);
    return [[NSString alloc] initWithBytes:bytes length:count encoding:NSUTF8StringEncoding]
        ?: [[NSString alloc] initWithBytes:bytes length:count encoding:big5]
        ?: [[NSString alloc] initWithBytes:bytes length:count encoding:NSISOLatin1StringEncoding]
        ?: @"";
}

static NSString *wideText(uint32_t addr, int32_t len) {
    if (!addr) return @"";
    const unichar *chars = P(addr);
    NSUInteger count = 0;
    if (len < 0) while (chars[count]) ++count;
    else count = (NSUInteger)len;
    return [NSString stringWithCharacters:chars length:count];
}

/* ---- Fonts (shared with ios/gdi_uikit.m) ---- */
uint32_t pe2_ios_create_font(int32_t height, const char *face) {
    NSUInteger limit = sizeof(g_fonts) / sizeof(*g_fonts);
    NSUInteger slot = 0;
    while (slot < g_font_count && g_fonts[slot]) ++slot;
    if (slot == limit) { set_last_error(8); return 0; }
    double sz = fabs((double)height);
    NSString *name = face && face[0] ? [NSString stringWithUTF8String:face] : nil;
    g_fonts[slot] = (name ? [UIFont fontWithName:name size:sz ?: 12] : nil) ?: [UIFont systemFontOfSize:sz ?: 12];
    if (slot == g_font_count) ++g_font_count;
    return fontBase + (uint32_t)slot;
}
uint32_t pe2_ios_select_font(uint32_t hwnd, uint32_t hfont) {
    GuestWindow *w = windowFor(hwnd);
    uint32_t idx = hfont - fontBase;
    if (!w || idx >= g_font_count || !g_fonts[idx]) return 0;
    uint32_t old = w->font;
    w->font = hfont;
    return old;
}
uint32_t pe2_ios_delete_font(uint32_t hfont) {
    uint32_t idx = hfont - fontBase;
    if (idx >= g_font_count || !g_fonts[idx]) return 0;
    for (size_t i = 0; i < sizeof(g_windows) / sizeof(*g_windows); ++i)
        if (g_windows[i].handle && g_windows[i].font == hfont) return 0;
    g_fonts[idx] = nil;
    return 1;
}

NATIVE(gdi32, CreateFontA, 14) {
    NSString *face = ansiText(a[13], -1);
    return pe2_ios_create_font((int32_t)a[0], face.UTF8String);
}
NATIVE(gdi32, CreateFontW, 14) {
    NSString *face = wideText(a[13], -1);
    return pe2_ios_create_font((int32_t)a[0], face.UTF8String);
}

/* ---- Window classes & creation ---- */
static bool classMatches(unsigned idx, uint32_t ident, NSString *name) {
    if (ident < 0x10000) return ident == 0xc001u + idx;
    return [g_classes[idx].name caseInsensitiveCompare:name] == NSOrderedSame;
}

static uint32_t registerClassImpl(uint32_t proc, uint32_t instance, uint32_t style, uint32_t cursor, NSString *name) {
    if (!proc || !pe2_is_program_code(proc) || !name.length) { set_last_error(87); return 0; }
    for (unsigned i = 0; i < g_class_count; ++i) {
        if ([g_classes[i].name caseInsensitiveCompare:name] == NSOrderedSame && g_classes[i].instance == instance) {
            set_last_error(1410);
            return 0;
        }
    }
    if (g_class_count == sizeof(g_classes) / sizeof(*g_classes)) { set_last_error(8); return 0; }
    WindowClass *e = &g_classes[g_class_count++];
    e->name = name; e->proc = proc; e->instance = instance; e->style = style; e->cursor = cursor;
    return 0xc000u + g_class_count;
}

NATIVE(user32, RegisterClassA, 1) {
    if (!a[0]) { set_last_error(87); return 0; }
    const uint32_t *c = P(a[0]);
    if (c[9] < 0x10000) { set_last_error(87); return 0; }
    return registerClassImpl(c[1], c[4], c[0], c[6], ansiText(c[9], -1));
}
NATIVE(user32, RegisterClassW, 1) {
    if (!a[0]) { set_last_error(87); return 0; }
    const uint32_t *c = P(a[0]);
    if (c[9] < 0x10000) { set_last_error(87); return 0; }
    return registerClassImpl(c[1], c[4], c[0], c[6], wideText(c[9], -1));
}
NATIVE(user32, RegisterClassExA, 1) {
    if (!a[0]) { set_last_error(87); return 0; }
    const uint32_t *c = P(a[0]);
    if (c[0] != 48 || c[10] < 0x10000) { set_last_error(87); return 0; }
    return registerClassImpl(c[2], c[5], c[1], c[7], ansiText(c[10], -1));
}
NATIVE(user32, RegisterClassExW, 1) {
    if (!a[0]) { set_last_error(87); return 0; }
    const uint32_t *c = P(a[0]);
    if (c[0] != 48 || c[10] < 0x10000) { set_last_error(87); return 0; }
    return registerClassImpl(c[2], c[5], c[1], c[7], wideText(c[10], -1));
}
NATIVE(user32, UnregisterClassA, 2) { return 1; }
NATIVE(user32, UnregisterClassW, 2) { return 1; }

static uint32_t createWindowImpl(const uint32_t *a, bool wide) {
    bool isAtom = a[1] < 0x10000;
    NSString *name = isAtom ? @"" : (wide ? wideText(a[1], -1) : ansiText(a[1], -1));
    bool isButton = a[1] == 0x80 || [name caseInsensitiveCompare:@"Button"] == NSOrderedSame;
    WindowClass *cls = NULL;
    for (unsigned i = 0; i < g_class_count; ++i) {
        if (classMatches(i, a[1], name) && (!a[10] || !g_classes[i].instance || g_classes[i].instance == a[10])) {
            cls = &g_classes[i];
            break;
        }
    }
    bool child = (a[3] & childStyle) != 0;
    if (child && !windowFor(a[8])) { set_last_error(1400); return 0; }
    if (child ? (!isButton && !cls) : !cls) {
        set_last_error(1407);
        return 0;
    }
    size_t idx = 0;
    while (idx < sizeof(g_windows) / sizeof(*g_windows) && g_windows[idx].handle) ++idx;
    if (idx == sizeof(g_windows) / sizeof(*g_windows)) { set_last_error(8); return 0; }

    GuestWindow *w = &g_windows[idx];
    uint32_t handle = windowBase + (uint32_t)idx;
    int32_t width = (int32_t)a[6], height = (int32_t)a[7];
    if (!child && (width == INT32_MIN || width <= 0)) width = (int32_t)g_display_w;
    if (!child && (height == INT32_MIN || height <= 0)) height = (int32_t)g_display_h;
    int32_t x = (int32_t)a[4] == INT32_MIN ? 0 : (int32_t)a[4];
    int32_t y = (int32_t)a[5] == INT32_MIN ? 0 : (int32_t)a[5];
    *w = (GuestWindow){
        .handle = handle, .proc = cls ? cls->proc : 0, .instance = a[10],
        .style = a[3], .exstyle = a[0], .parent = child ? a[8] : 0,
        .x = x, .y = y, .width = MAX(1, width), .height = MAX(1, height)
    };

    if (cls) {
        uint32_t *cs = lo_alloc(12 * sizeof(*cs), 0);
        if (!cs) { *w = (GuestWindow){0}; set_last_error(8); return 0; }
        uint32_t fields[12] = {a[11], a[10], a[9], a[8], (uint32_t)w->height, (uint32_t)w->width,
                               (uint32_t)w->y, (uint32_t)w->x, a[3], a[2], a[1], a[0]};
        memcpy(cs, fields, sizeof(fields));
        bool ok = sendWindowMessage(w, WM_NCCREATE, 0, A32(cs)) != 0 &&
                  sendWindowMessage(w, WM_CREATE, 0, A32(cs)) != UINT32_MAX;
        lo_free(cs);
        if (!ok || !w->handle) { *w = (GuestWindow){0}; return 0; }
    }

    GuestWindow model = *w;
    NSString *title = wide ? wideText(a[2], -1) : ansiText(a[2], -1);
    uint32_t controlID = a[9] & 0xffffu;
    bool visible = (a[3] & visibleStyle) != 0;
    w->visible = visible;
    if (!child) g_active_hwnd = handle;

    dispatch_async(dispatch_get_main_queue(), ^{
        CGRect rect = CGRectMake(model.x, model.y, model.width, model.height);
        if (child && isButton && !cls) {
            UIView *parent = g_views[@(model.parent)];
            if ([parent isKindOfClass:DaisyGuestPanel.class]) parent = ((DaisyGuestPanel *)parent).canvas;
            UIButton *btn = [UIButton buttonWithType:UIButtonTypeSystem];
            btn.frame = rect;
            btn.backgroundColor = UIColor.tertiarySystemFillColor;
            btn.layer.cornerRadius = 6;
            [btn setTitle:title forState:UIControlStateNormal];
            btn.titleLabel.adjustsFontSizeToFitWidth = YES;
            [btn addAction:[UIAction actionWithHandler:^(UIAction *action) {
                postMessage((GuestMessage){.window = model.parent, .message = WM_COMMAND, .wparam = controlID, .lparam = handle});
            }] forControlEvents:UIControlEventTouchUpInside];
            btn.hidden = !visible;
            g_views[@(handle)] = btn;
            [parent addSubview:btn];
        } else {
            DaisyGuestPanel *panel = [[DaisyGuestPanel alloc] initWithFrame:g_root_view.bounds];
            panel.guestHandle = handle;
            panel.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
            panel.backgroundColor = UIColor.blackColor;
            panel.accessibilityLabel = title;
            panel.guestSize = CGSizeMake(MAX(1, model.width), MAX(1, model.height));
            DaisyGuestCanvas *canvas = [[DaisyGuestCanvas alloc] initWithFrame:(CGRect){CGPointZero, panel.guestSize}];
            canvas.guestHandle = handle;
            panel.canvas = canvas;
            panel.frameView = [[UIImageView alloc] initWithFrame:canvas.bounds];
            panel.frameView.contentMode = UIViewContentModeScaleAspectFit;
            panel.frameView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
            [canvas addSubview:panel.frameView];
            [panel addSubview:canvas];
            panel.hidden = !visible;
            g_views[@(handle)] = panel;
            [g_root_view addSubview:panel];
            g_display_link.paused = NO;
        }
    });
    if (visible && !child) postMessage((GuestMessage){.window = handle, .message = WM_PAINT});
    return handle;
}

NATIVE(user32, CreateWindowExA, 12) { return createWindowImpl(a, false); }
NATIVE(user32, CreateWindowExW, 12) { return createWindowImpl(a, true); }

/* ---- Window state, geometry, and messages ---- */
NATIVE(user32, GetSystemMetrics, 1) {
    switch (a[0]) {
        case 0: return g_display_w;
        case 1: return g_display_h;
        case 16: return g_display_w;
        case 17: return g_display_h;
        case 78: return g_display_w;
        case 79: return g_display_h;
        default: return 0;
    }
}
NATIVE(user32, GetDesktopWindow, 0) { return desktopHwnd; }
NATIVE(user32, GetActiveWindow, 0) { return g_active_hwnd; }
NATIVE(user32, GetForegroundWindow, 0) { return g_active_hwnd; }
NATIVE(user32, SetForegroundWindow, 1) { if (windowFor(a[0])) g_active_hwnd = a[0]; return 1; }
NATIVE(user32, SetActiveWindow, 1) { uint32_t old = g_active_hwnd; if (windowFor(a[0])) g_active_hwnd = a[0]; return old; }
NATIVE(user32, SetFocus, 1) { uint32_t old = g_active_hwnd; if (windowFor(a[0])) g_active_hwnd = a[0]; return old; }
NATIVE(user32, GetFocus, 0) { return g_active_hwnd; }
NATIVE(user32, IsWindow, 1) { return windowFor(a[0]) != NULL; }
NATIVE(user32, IsWindowVisible, 1) { GuestWindow *w = windowFor(a[0]); return w ? w->visible : 0; }
NATIVE(user32, IsIconic, 1) { return 0; }
NATIVE(user32, SetWindowTextA, 2) { return windowFor(a[0]) != NULL; }
NATIVE(user32, SetWindowTextW, 2) { return windowFor(a[0]) != NULL; }
NATIVE(user32, AdjustWindowRect, 3) { return 1; }
NATIVE(user32, AdjustWindowRectEx, 4) { return 1; }
NATIVE(user32, SetCapture, 1) { return a[0]; }
NATIVE(user32, ReleaseCapture, 0) { return 1; }
NATIVE(user32, ClipCursor, 1) { return 1; }
NATIVE(user32, SetCursor, 1) { return a[0]; }
NATIVE(user32, SystemParametersInfoA, 4) { return 1; }

static uint32_t getWindowLongImpl(uint32_t hwnd, int32_t idx) {
    GuestWindow *w = windowFor(hwnd);
    if (!w) { set_last_error(1400); return 0; }
    switch (idx) {
        case -4: return w->proc;
        case -6: return w->instance;
        case -16: return w->style;
        case -20: return w->exstyle;
        case -21: return w->userdata;
    }
    set_last_error(1413);
    return 0;
}
static uint32_t setWindowLongImpl(uint32_t hwnd, int32_t idx, uint32_t val) {
    GuestWindow *w = windowFor(hwnd);
    if (!w) { set_last_error(1400); return 0; }
    uint32_t old = 0;
    switch (idx) {
        case -4: old = w->proc; w->proc = val; return old;
        case -6: old = w->instance; w->instance = val; return old;
        case -16: old = w->style; w->style = val; return old;
        case -20: old = w->exstyle; w->exstyle = val; return old;
        case -21: old = w->userdata; w->userdata = val; return old;
    }
    set_last_error(1413);
    return 0;
}
NATIVE(user32, GetWindowLongA, 2) { return getWindowLongImpl(a[0], (int32_t)a[1]); }
NATIVE(user32, GetWindowLongW, 2) { return getWindowLongImpl(a[0], (int32_t)a[1]); }
NATIVE(user32, SetWindowLongA, 3) { return setWindowLongImpl(a[0], (int32_t)a[1], a[2]); }
NATIVE(user32, SetWindowLongW, 3) { return setWindowLongImpl(a[0], (int32_t)a[1], a[2]); }

NATIVE(user32, GetClientRect, 2) {
    GuestWindow *w = windowFor(a[0]);
    if (!w && a[0] != desktopHwnd) { set_last_error(1400); return 0; }
    if (!a[1]) { set_last_error(87); return 0; }
    int32_t r[4] = {0, 0, w ? w->width : (int32_t)g_display_w, w ? w->height : (int32_t)g_display_h};
    memcpy(P(a[1]), r, sizeof(r));
    return 1;
}
NATIVE(user32, GetWindowRect, 2) {
    GuestWindow *w = windowFor(a[0]);
    if (!w && a[0] != desktopHwnd) { set_last_error(1400); return 0; }
    if (!a[1]) { set_last_error(87); return 0; }
    int32_t x = w ? w->x : 0, y = w ? w->y : 0;
    int32_t rw = w ? w->width : (int32_t)g_display_w, rh = w ? w->height : (int32_t)g_display_h;
    int32_t r[4] = {x, y, x + rw, y + rh};
    memcpy(P(a[1]), r, sizeof(r));
    return 1;
}
NATIVE(user32, ClientToScreen, 2) { return a[1] != 0; }
NATIVE(user32, ScreenToClient, 2) { return a[1] != 0; }

NATIVE(user32, MoveWindow, 6) {
    GuestWindow *w = windowFor(a[0]);
    if (!w) { set_last_error(1400); return 0; }
    if ((int32_t)a[3] < 0 || (int32_t)a[4] < 0) { set_last_error(87); return 0; }
    bool resized = w->width != (int32_t)a[3] || w->height != (int32_t)a[4];
    w->x = (int32_t)a[1]; w->y = (int32_t)a[2]; w->width = (int32_t)a[3]; w->height = (int32_t)a[4];
    uint32_t handle = a[0];
    CGRect rect = CGRectMake(w->x, w->y, w->width, w->height);
    dispatch_async(dispatch_get_main_queue(), ^{
        UIView *view = g_views[@(handle)];
        if ([view isKindOfClass:DaisyGuestPanel.class]) {
            DaisyGuestPanel *panel = (DaisyGuestPanel *)view;
            panel.guestSize = CGSizeMake(MAX(1, rect.size.width), MAX(1, rect.size.height));
            panel.canvas.bounds = (CGRect){CGPointZero, panel.guestSize};
            [panel setNeedsLayout];
        } else {
            view.frame = rect;
        }
    });
    if (resized) sendWindowMessage(w, WM_SIZE, 0, (uint16_t)a[3] | ((uint32_t)(uint16_t)a[4] << 16));
    if (a[5]) postMessage((GuestMessage){.window = handle, .message = WM_PAINT});
    return 1;
}
NATIVE(user32, SetWindowPos, 7) {
    GuestWindow *w = windowFor(a[0]);
    if (!w) return 0;
    uint32_t flags = a[6];
    int32_t nx = (flags & 2) ? w->x : (int32_t)a[2];
    int32_t ny = (flags & 2) ? w->y : (int32_t)a[3];
    int32_t nw = (flags & 1) ? w->width : (int32_t)a[4];
    int32_t nh = (flags & 1) ? w->height : (int32_t)a[5];
    uint32_t mv[6] = {a[0], (uint32_t)nx, (uint32_t)ny, (uint32_t)nw, (uint32_t)nh, 1};
    return n_user32_MoveWindow(mv);
}
NATIVE(user32, InvalidateRect, 3) {
    if (!windowFor(a[0])) { set_last_error(1400); return 0; }
    postMessage((GuestMessage){.window = a[0], .message = WM_PAINT});
    return 1;
}
NATIVE(user32, GetAsyncKeyState, 1) {
    if (a[0] == 0x1b) {
        uint32_t esc = pe2_ios_movie_escape_state();
        if (esc) return esc;
    }
    if (a[0] == 1) {
        pthread_mutex_lock(&g_qlock);
        uint32_t st = (g_lbtn_down ? 0x8000u : 0u) | (g_lbtn_pressed ? 1u : 0u);
        g_lbtn_pressed = false;
        pthread_mutex_unlock(&g_qlock);
        return st;
    }
    if (a[0] == 2) {
        pthread_mutex_lock(&g_qlock);
        uint32_t st = (g_rbtn_down ? 0x8000u : 0u) | (g_rbtn_pressed ? 1u : 0u);
        g_rbtn_pressed = false;
        pthread_mutex_unlock(&g_qlock);
        return st;
    }
    return a[0] < 256 && pe2_vk[a[0]] ? 0x8000u : 0u;
}
NATIVE(user32, GetKeyState, 1) { return a[0] < 256 && pe2_vk[a[0]] ? 0x8000u : 0u; }
NATIVE(user32, GetKeyboardState, 1) { if (!a[0]) return 0; memcpy(P(a[0]), pe2_vk, 256); return 1; }
NATIVE(user32, MapVirtualKeyA, 2) { return a[0]; }
NATIVE(user32, GetCursorPos, 1) {
    if (!a[0]) return 0;
    pthread_mutex_lock(&g_qlock);
    int32_t pt[2] = {g_cursor_x, g_cursor_y};
    pthread_mutex_unlock(&g_qlock);
    memcpy(P(a[0]), pt, sizeof(pt));
    return 1;
}
NATIVE(user32, SetCursorPos, 2) {
    pthread_mutex_lock(&g_qlock);
    g_cursor_x = (int32_t)a[0]; g_cursor_y = (int32_t)a[1];
    pthread_mutex_unlock(&g_qlock);
    return 1;
}
NATIVE(user32, GetInputState, 0) {
    pthread_mutex_lock(&g_qlock);
    bool any = false;
    for (size_t i = 0; i < g_qcount; ++i)
        if ((g_queue[i].message >= 0x200 && g_queue[i].message <= 0x20e) ||
            (g_queue[i].message >= 0x100 && g_queue[i].message <= 0x108)) { any = true; break; }
    pthread_mutex_unlock(&g_qlock);
    return any;
}
NATIVE(user32, ShowCursor, 1) { g_cursor_show_count += a[0] ? 1 : -1; return (uint32_t)g_cursor_show_count; }
NATIVE(user32, ChangeDisplaySettingsA, 2) {
    if (!a[0]) { g_display_w = g_screen_w; g_display_h = g_screen_h; return 0; }
    const uint8_t *mode = P(a[0]);
    uint16_t sz = 0; memcpy(&sz, mode + 36, sizeof(sz));
    if (sz < 116) return (uint32_t)-5;
    uint32_t dims[2]; memcpy(dims, mode + 108, sizeof(dims));
    if (!dims[0] || !dims[1] || dims[0] > 4096 || dims[1] > 4096) return (uint32_t)-2;
    if (!(a[1] & 2)) { g_display_w = dims[0]; g_display_h = dims[1]; }
    return 0;
}
NATIVE(user32, LoadCursorA, 2) { if (!a[0] && a[1] >= 32512 && a[1] <= 32651) return 0x30000u + a[1]; set_last_error(1814); return 0; }
NATIVE(user32, LoadCursorW, 2) { return n_user32_LoadCursorA(a); }
NATIVE(user32, LoadIconA, 2) {
    if (a[0] && a[1] && pe2_find_resource(a[0], a[1], 14, NULL)) return 0x40000u + (a[1] & 0xffffu);
    if (!a[0] && a[1] >= 32512 && a[1] <= 32518) return 0x40000u + a[1];
    set_last_error(1814);
    return 0;
}
NATIVE(user32, LoadIconW, 2) { return n_user32_LoadIconA(a); }
NATIVE(user32, FindWindowA, 2) {
    if (a[1]) return 0;
    NSString *cls = a[0] >= 0x10000 ? ansiText(a[0], -1) : @"";
    for (size_t i = 0; i < sizeof(g_windows) / sizeof(*g_windows); ++i) {
        const GuestWindow *w = &g_windows[i];
        if (!w->handle || w->parent) continue;
        if (!a[0]) return w->handle;
        for (unsigned j = 0; j < g_class_count; ++j)
            if (w->proc == g_classes[j].proc && classMatches(j, a[0], cls)) return w->handle;
    }
    return 0;
}
NATIVE(user32, FindWindowW, 2) { return a[1] ? 0 : n_user32_FindWindowA(a); }

static uint32_t showMessageBox(NSString *title, NSString *message, uint32_t flags) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block uint32_t choice = 1;
    unsigned style = flags & 0xfu;
    dispatch_async(dispatch_get_main_queue(), ^{
        UIAlertController *alert = [UIAlertController alertControllerWithTitle:title message:message preferredStyle:UIAlertControllerStyleAlert];
        void (^add)(NSString *, uint32_t, UIAlertActionStyle) = ^(NSString *n, uint32_t v, UIAlertActionStyle s) {
            [alert addAction:[UIAlertAction actionWithTitle:n style:s handler:^(UIAlertAction *act) {
                choice = v;
                dispatch_semaphore_signal(done);
            }]];
        };
        switch (style) {
            case 1: add(@"OK", 1, UIAlertActionStyleDefault); add(@"Cancel", 2, UIAlertActionStyleCancel); break;
            case 2: add(@"Abort", 3, UIAlertActionStyleDestructive); add(@"Retry", 4, UIAlertActionStyleDefault); add(@"Ignore", 5, UIAlertActionStyleDefault); break;
            case 3: add(@"Yes", 6, UIAlertActionStyleDefault); add(@"No", 7, UIAlertActionStyleDefault); add(@"Cancel", 2, UIAlertActionStyleCancel); break;
            case 4: add(@"Yes", 6, UIAlertActionStyleDefault); add(@"No", 7, UIAlertActionStyleCancel); break;
            case 5: add(@"Retry", 4, UIAlertActionStyleDefault); add(@"Cancel", 2, UIAlertActionStyleCancel); break;
            case 6: add(@"Cancel", 2, UIAlertActionStyleCancel); add(@"Try Again", 10, UIAlertActionStyleDefault); add(@"Continue", 11, UIAlertActionStyleDefault); break;
            default: add(@"OK", 1, UIAlertActionStyleDefault); break;
        }
        UIViewController *presenter = g_root_view.window.rootViewController;
        if (presenter && !presenter.presentedViewController) [presenter presentViewController:alert animated:YES completion:nil];
        else dispatch_semaphore_signal(done);
    });
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    return choice;
}
NATIVE(user32, MessageBoxA, 4) { return showMessageBox(ansiText(a[2], -1), ansiText(a[1], -1), a[3]); }
NATIVE(user32, MessageBoxW, 4) { return showMessageBox(wideText(a[2], -1), wideText(a[1], -1), a[3]); }

static void destroyWindowImpl(GuestWindow *w) {
    if (w->destroying) return;
    w->destroying = true;
    uint32_t handle = w->handle;
    sendWindowMessage(w, WM_DESTROY, 0, 0);
    for (size_t i = 0; i < sizeof(g_windows) / sizeof(*g_windows); ++i)
        if (g_windows[i].handle && g_windows[i].parent == handle) destroyWindowImpl(&g_windows[i]);
    sendWindowMessage(w, WM_NCDESTROY, 0, 0);
    *w = (GuestWindow){0};
    if (g_active_hwnd == handle) g_active_hwnd = 0;
    validatePaint(handle);
    pe2_ios_drop_gdi_surface(handle);
    dispatch_async(dispatch_get_main_queue(), ^{
        [g_views[@(handle)] removeFromSuperview];
        [g_views removeObjectForKey:@(handle)];
        [g_paint_labels removeObjectForKey:@(handle)];
    });
}
NATIVE(user32, DestroyWindow, 1) {
    GuestWindow *w = windowFor(a[0]);
    if (!w) { set_last_error(1400); return 0; }
    destroyWindowImpl(w);
    return 1;
}
NATIVE(user32, DefWindowProcA, 4) {
    if (a[1] == WM_NCCREATE) return 1;
    GuestWindow *w = windowFor(a[0]);
    if (w && a[1] == WM_CLOSE) destroyWindowImpl(w);
    return 0;
}
NATIVE(user32, DefWindowProcW, 4) { return n_user32_DefWindowProcA(a); }

NATIVE(user32, ShowWindow, 2) {
    GuestWindow *w = windowFor(a[0]);
    if (!w) return 0;
    bool wasVis = w->visible, show = a[1] != 0;
    w->visible = show;
    uint32_t handle = a[0];
    dispatch_async(dispatch_get_main_queue(), ^{ g_views[@(handle)].hidden = !show; });
    if (show && !wasVis) {
        uint32_t sz = (uint16_t)w->width | ((uint32_t)(uint16_t)w->height << 16);
        sendWindowMessage(w, WM_SIZE, 0, sz);
        if (w->handle && !w->parent) postMessage((GuestMessage){.window = handle, .message = WM_PAINT});
    }
    return wasVis;
}
NATIVE(user32, UpdateWindow, 1) {
    GuestWindow *w = windowFor(a[0]);
    if (!w) { set_last_error(1400); return 0; }
    if (w->visible && validatePaint(a[0])) sendWindowMessage(w, WM_PAINT, 0, 0);
    return 1;
}
NATIVE(user32, SendMessageA, 4) {
    GuestWindow *w = windowFor(a[0]);
    if (!w) return 0;
    if (a[1] == WM_SETFONT) {
        uint32_t fidx = a[2] - fontBase, handle = a[0];
        UIFont *f = fidx < g_font_count ? g_fonts[fidx] : nil;
        dispatch_async(dispatch_get_main_queue(), ^{
            UIView *v = g_views[@(handle)];
            if ([v isKindOfClass:UIButton.class] && f) ((UIButton *)v).titleLabel.font = f;
        });
        return 0;
    }
    return sendWindowMessage(w, a[1], a[2], a[3]);
}
NATIVE(user32, SendMessageW, 4) { return n_user32_SendMessageA(a); }
NATIVE(user32, PostMessageA, 4) { postMessage((GuestMessage){.window = a[0], .message = a[1], .wparam = a[2], .lparam = a[3]}); return 1; }
NATIVE(user32, PostMessageW, 4) { return n_user32_PostMessageA(a); }
NATIVE(user32, GetMessageA, 4) {
    if (!a[0]) { set_last_error(87); return UINT32_MAX; }
    readMessage(P(a[0]), a, true, true);
    return ((GuestMessage *)P(a[0]))->message != WM_QUIT;
}
NATIVE(user32, GetMessageW, 4) { return n_user32_GetMessageA(a); }
NATIVE(user32, PeekMessageA, 5) { return a[0] && readMessage(P(a[0]), a, (a[4] & 1) != 0, false); }
NATIVE(user32, PeekMessageW, 5) { return n_user32_PeekMessageA(a); }
NATIVE(user32, TranslateMessage, 1) { return 0; }
NATIVE(user32, DispatchMessageA, 1) {
    if (!a[0]) return 0;
    const GuestMessage *m = P(a[0]);
    return sendWindowMessage(windowFor(m->window), m->message, m->wparam, m->lparam);
}
NATIVE(user32, DispatchMessageW, 1) { return n_user32_DispatchMessageA(a); }
NATIVE(user32, PostQuitMessage, 1) { postMessage((GuestMessage){.message = WM_QUIT, .wparam = a[0]}); return 0; }
NATIVE(user32, SetTimer, 4) { return a[1] ? a[1] : 1; }
NATIVE(user32, KillTimer, 2) { return 1; }

NATIVE(user32, BeginPaint, 2) {
    GuestWindow *w = windowFor(a[0]);
    if (!w || !a[1]) return 0;
    validatePaint(a[0]);
    uint32_t paint[16] = {a[0], 0, 0, 0, (uint32_t)w->width, (uint32_t)w->height};
    memcpy(P(a[1]), paint, sizeof(paint));
    return a[0];
}
NATIVE(user32, EndPaint, 2) { return windowFor(a[0]) != NULL && a[1] != 0; }

static uint32_t drawTextImpl(uint32_t hwnd, NSString *text, uint32_t rectAddr, uint32_t flags) {
    GuestWindow *w = windowFor(hwnd);
    if (!w || !rectAddr) return 0;
    const int32_t *r = P(rectAddr);
    CGRect rect = CGRectMake(r[0], r[1], MAX(0, (double)r[2] - r[0]), MAX(0, (double)r[3] - r[1]));
    uint32_t fidx = w->font - fontBase;
    UIFont *font = (fidx < g_font_count ? g_fonts[fidx] : nil) ?: [UIFont systemFontOfSize:12];
    if (flags & 0x400) return (uint32_t)ceil(font.lineHeight);
    if (flags & 0x20) {
        CGFloat lh = MIN(ceil(font.lineHeight), rect.size.height);
        if (flags & 4) rect.origin.y += (rect.size.height - lh) / 2;
        else if (flags & 8) rect.origin.y += rect.size.height - lh;
        rect.size.height = lh;
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        UIView *view = g_views[@(hwnd)];
        if (![view isKindOfClass:DaisyGuestPanel.class]) return;
        UILabel *label = g_paint_labels[@(hwnd)];
        if (!label) {
            label = [UILabel new];
            label.userInteractionEnabled = NO;
            label.textColor = UIColor.whiteColor;
            g_paint_labels[@(hwnd)] = label;
            [((DaisyGuestPanel *)view).canvas addSubview:label];
        }
        label.frame = rect;
        label.font = font;
        label.text = text;
        label.textAlignment = (flags & 1) ? NSTextAlignmentCenter : ((flags & 2) ? NSTextAlignmentRight : NSTextAlignmentLeft);
        label.numberOfLines = (flags & 0x20) ? 1 : 0;
    });
    return (uint32_t)ceil(font.lineHeight);
}
NATIVE(user32, DrawTextA, 5) { return drawTextImpl(a[0], ansiText(a[1], (int32_t)a[2]), a[3], a[4]); }
NATIVE(user32, DrawTextW, 5) { return drawTextImpl(a[0], wideText(a[1], (int32_t)a[2]), a[3], a[4]); }
