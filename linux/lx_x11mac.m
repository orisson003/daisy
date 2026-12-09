/* The Mac half of the X11 layer (linux/lx_x11.h): AppKit windows that show an X window's pixels, the Mac's events
   turned into X input for lx_x11.c, CoreText for X's core fonts, CGL for GLX. Everything here runs on the main thread:
   the lifted program's main thread is the process's (lx_rt.c), and X calls arrive there. Built without ARC. */
#define GL_SILENCE_DEPRECATION 1
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreText/CoreText.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <dlfcn.h>
#include "lx_x11.h"

static int hidden;
static void main_async(void (^b)(void));
static CGFloat screen_h;

/* X's modifier state bits (X.h): Shift 1, Lock 2, Control 4, Mod1 (Alt/Option) 8, Mod4 (Super) 64, Button1-3
   256/512/1024. Command is X's Control and Control is Super, as DAISY does for every converted desktop program (w64:
   "Ctrl is Command"): Command-C copies and Command-S saves in a Linux editor as they do in a Mac one (lx_x11.c's key
   table swaps the two keys' keysyms the same way) */
static unsigned xstate(NSEventModifierFlags f, NSUInteger buttons) {
    unsigned s = 0;
    if (f & NSEventModifierFlagShift) s |= 1;
    if (f & NSEventModifierFlagCapsLock) s |= 2;
    if (f & NSEventModifierFlagCommand) s |= 4;
    if (f & NSEventModifierFlagOption) s |= 8;
    if (f & NSEventModifierFlagControl) s |= 64;
    if (buttons & 1) s |= 256;
    if (buttons & 2) s |= 1024;
    if (buttons & 4) s |= 512;
    return s;
}

@interface MXView : NSView <NSDraggingSource> { @public uint64_t xid; int dragging_out; }
@end
@implementation MXView
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)wantsUpdateLayer { return YES; }
- (NSPoint)at:(NSEvent *)e { return [self convertPoint:[e locationInWindow] fromView:nil]; }
- (void)keyEvent:(NSEvent *)e press:(int)press {
    NSPoint p = [self convertPoint:[[self window] mouseLocationOutsideOfEventStream] fromView:nil];
    /* X keycodes are the Mac's virtual key codes + 8 (X keycodes start at 8); lx_x11.c maps them to keysyms */
    x11_key(xid, press, (unsigned)[e keyCode] + 8, xstate([e modifierFlags], [NSEvent pressedMouseButtons]), (int)p.x, (int)p.y);
}
- (void)keyDown:(NSEvent *)e { [self keyEvent:e press:1]; }
- (void)keyUp:(NSEvent *)e { [self keyEvent:e press:0]; }
- (void)flagsChanged:(NSEvent *)e {
    static NSEventModifierFlags prev;
    NSEventModifierFlags now = [e modifierFlags] & NSEventModifierFlagDeviceIndependentFlagsMask;
    [self keyEvent:e press:(now & ~prev) != 0]; prev = now;
}
- (void)button:(NSEvent *)e press:(int)press number:(unsigned)b {
    NSPoint p = [self at:e];
    x11_button(xid, press, b, xstate([e modifierFlags], [NSEvent pressedMouseButtons]), (int)p.x, (int)p.y);
}
- (void)mouseDown:(NSEvent *)e { [self button:e press:1 number:1]; }
- (void)mouseUp:(NSEvent *)e { [self button:e press:0 number:1]; }
- (void)rightMouseDown:(NSEvent *)e { [self button:e press:1 number:3]; }
- (void)rightMouseUp:(NSEvent *)e { [self button:e press:0 number:3]; }
- (void)otherMouseDown:(NSEvent *)e { [self button:e press:1 number:2]; }
- (void)otherMouseUp:(NSEvent *)e { [self button:e press:0 number:2]; }
- (void)scrollWheel:(NSEvent *)e {
    /* X's wheel is buttons 4 (up) and 5 (down), 6 (left) and 7 (right), each a press and a release per notch. A mouse
       wheel's event is in lines (one click each); a trackpad's is in points, gathered until a line's worth (10 points)
       is there, so a flick scrolls by its size and a small move does not jump a whole click. Both axes are reported */
    static CGFloat acc[2]; CGFloat d[2] = {[e scrollingDeltaY], [e scrollingDeltaX]}; NSPoint p = [self at:e];
    unsigned s = xstate([e modifierFlags], 0);
    for (int ax = 0; ax < 2; ax++) {
        int clicks;
        if ([e hasPreciseScrollingDeltas]) { acc[ax] += d[ax]; clicks = (int)(acc[ax] / 10); acc[ax] -= clicks * 10; }
        else clicks = d[ax] > 0 ? (int)ceil(d[ax]) : d[ax] < 0 ? (int)floor(d[ax]) : 0;
        if ([e phase] == NSEventPhaseEnded || [e momentumPhase] == NSEventPhaseEnded) acc[ax] = 0;
        unsigned b = ax == 0 ? (clicks > 0 ? 4 : 5) : (clicks > 0 ? 6 : 7);
        for (int k = 0, n = clicks < 0 ? -clicks : clicks; k < n && k < 20; k++) {
            x11_button(xid, 1, b, s, (int)p.x, (int)p.y); x11_button(xid, 0, b, s, (int)p.x, (int)p.y);
        }
    }
}
- (void)motion:(NSEvent *)e { NSPoint p = [self at:e]; x11_motion(xid, xstate([e modifierFlags], [NSEvent pressedMouseButtons]), (int)p.x, (int)p.y); }
- (void)mouseMoved:(NSEvent *)e { [self motion:e]; }
- (void)mouseDragged:(NSEvent *)e {
    [self motion:e];
    /* a drag the program started (XDND) that leaves its window becomes the Mac's drag: Finder and other apps take it */
    NSPoint p = [self at:e]; char *uris = 0, *text = 0;
    if (dragging_out || NSPointInRect(p, [self bounds]) || !x11_drag_out(xid, &uris, &text)) return;
    NSMutableArray *items = [NSMutableArray array];
    if (uris) for (NSString *ln in [[NSString stringWithUTF8String:uris] componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
        NSString *t = [ln stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        if (![t length] || [t hasPrefix:@"#"]) continue;
        NSURL *u = [NSURL URLWithString:t]; if (!u) continue;
        NSDraggingItem *it = [[[NSDraggingItem alloc] initWithPasteboardWriter:u] autorelease];
        [it setDraggingFrame:NSMakeRect(p.x - 16, p.y - 16, 32, 32) contents:[[NSWorkspace sharedWorkspace] iconForFile:[u path] ?: @"/"]];
        [items addObject:it];
    }
    if (![items count] && text) {
        NSDraggingItem *it = [[[NSDraggingItem alloc] initWithPasteboardWriter:[NSString stringWithUTF8String:text] ?: @""] autorelease];
        [it setDraggingFrame:NSMakeRect(p.x - 16, p.y - 16, 32, 32) contents:nil];
        [items addObject:it];
    }
    free(uris); free(text);
    if (![items count]) return;
    dragging_out = 1;
    [self beginDraggingSessionWithItems:items event:e source:self];
}
- (NSDragOperation)draggingSession:(NSDraggingSession *)s sourceOperationMaskForDraggingContext:(NSDraggingContext)c {
    (void)s; (void)c; return NSDragOperationCopy;
}
- (void)draggingSession:(NSDraggingSession *)s endedAtPoint:(NSPoint)at operation:(NSDragOperation)op {
    (void)s; (void)op; dragging_out = 0;
    NSPoint p = [self convertPoint:[[self window] convertPointFromScreen:at] fromView:nil];
    x11_drag_out_done(xid, (int)p.x, (int)p.y);
}
/* a drag from the Mac: files (as file:// URIs, one per line) and text, to the program through XDND - Enter as it comes
   over the window, Position at every move (the program's XdndStatus says whether it takes it there), Leave, Drop */
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)i {
    NSPasteboard *pb = [i draggingPasteboard];
    NSArray *urls = [pb readObjectsForClasses:@[[NSURL class]] options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}];
    NSMutableString *u = [NSMutableString string];
    for (NSURL *f in urls) [u appendFormat:@"%@\r\n", [f absoluteString]];   /* text/uri-list: CRLF after each */
    NSString *t = [pb stringForType:NSPasteboardTypeString];
    NSPoint p = [self convertPoint:[i draggingLocation] fromView:nil];
    return x11_drag_enter(xid, (int)p.x, (int)p.y, [u length] ? [u UTF8String] : 0, t ? [t UTF8String] : 0) ? NSDragOperationCopy : NSDragOperationNone;
}
- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)i {
    NSPoint p = [self convertPoint:[i draggingLocation] fromView:nil];
    return x11_drag_motion(xid, (int)p.x, (int)p.y) ? NSDragOperationCopy : NSDragOperationNone;
}
- (void)draggingExited:(id<NSDraggingInfo>)i { (void)i; x11_drag_leave(xid); }
- (BOOL)performDragOperation:(id<NSDraggingInfo>)i {
    NSPoint p = [self convertPoint:[i draggingLocation] fromView:nil];
    x11_drop(xid, (int)p.x, (int)p.y, 0, 0);
    return YES;
}
- (void)rightMouseDragged:(NSEvent *)e { [self motion:e]; }
- (void)otherMouseDragged:(NSEvent *)e { [self motion:e]; }
- (void)mouseEntered:(NSEvent *)e { NSPoint p = [self at:e]; x11_crossing(xid, 1, (int)p.x, (int)p.y); }
- (void)mouseExited:(NSEvent *)e { NSPoint p = [self at:e]; x11_crossing(xid, 0, (int)p.x, (int)p.y); }
- (void)updateTrackingAreas {
    for (NSTrackingArea *t in [self trackingAreas]) [self removeTrackingArea:t];
    NSTrackingArea *t = [[NSTrackingArea alloc] initWithRect:[self bounds]
        options:NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved | NSTrackingActiveInKeyWindow owner:self userInfo:nil];
    [self addTrackingArea:t]; [t release];
    [super updateTrackingAreas];
}
@end

@interface MXDelegate : NSObject <NSWindowDelegate> { @public uint64_t xid; }
@end
@implementation MXDelegate
- (BOOL)windowShouldClose:(id)w { (void)w; x11_close(xid); return NO; }   /* the program decides (WM_DELETE_WINDOW) */
- (void)report:(NSWindow *)w {
    NSRect c = [w contentRectForFrameRect:[w frame]];
    x11_configure(xid, (int)c.origin.x, (int)(screen_h - c.origin.y - c.size.height), (int)c.size.width, (int)c.size.height);
}
- (void)windowDidResize:(NSNotification *)n { [self report:[n object]]; }
- (void)windowDidMove:(NSNotification *)n { [self report:[n object]]; }
- (void)windowDidBecomeKey:(NSNotification *)n { (void)n; x11_focus(xid, 1); }
- (void)windowDidResignKey:(NSNotification *)n { (void)n; x11_focus(xid, 0); }
@end

struct mx_win { NSWindow *w; MXView *v; MXDelegate *d; };

void mx_init(int hid, int *sw, int *sh, int *mmw, int *mmh) {
    hidden = hid;
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:hidden ? NSApplicationActivationPolicyProhibited : NSApplicationActivationPolicyRegular];
    [NSApp finishLaunching];
    [[NSNotificationCenter defaultCenter] addObserverForName:NSApplicationDidResignActiveNotification object:nil queue:nil
        usingBlock:^(NSNotification *n) { (void)n; x11_app_active(0); }];
    [[NSNotificationCenter defaultCenter] addObserverForName:NSApplicationDidBecomeActiveNotification object:nil queue:nil
        usingBlock:^(NSNotification *n) { (void)n; x11_app_active(1); }];
    NSScreen *s = [NSScreen mainScreen];
    NSRect f = s ? [s frame] : NSMakeRect(0, 0, 1920, 1080);
    screen_h = f.size.height;
    *sw = (int)f.size.width; *sh = (int)f.size.height;
    CGSize mm = s ? CGDisplayScreenSize([[[s deviceDescription] objectForKey:@"NSScreenNumber"] unsignedIntValue]) : CGSizeZero;
    *mmw = mm.width > 0 ? (int)mm.width : (int)(f.size.width * 25.4 / 96); *mmh = mm.height > 0 ? (int)mm.height : (int)(f.size.height * 25.4 / 96);
}

static mx_win *mx_window_new_main(uint64_t xid, int x, int y, int w, int h) {
    mx_win *m = calloc(1, sizeof *m);
    NSRect r = NSMakeRect(x, screen_h - y - h, w < 1 ? 1 : w, h < 1 ? 1 : h);
    m->w = [[NSWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
            NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable backing:NSBackingStoreBuffered defer:YES];
    [m->w setReleasedWhenClosed:NO];
    m->v = [[MXView alloc] initWithFrame:NSMakeRect(0, 0, r.size.width, r.size.height)];
    m->v->xid = xid; [m->v setWantsLayer:YES];
    m->v.layer.contentsGravity = kCAGravityTopLeft;
    m->v.layer.magnificationFilter = kCAFilterNearest;
    [m->w setContentView:m->v];
    [m->v registerForDraggedTypes:@[NSPasteboardTypeFileURL, NSPasteboardTypeString]];
    m->d = [[MXDelegate alloc] init]; m->d->xid = xid; [m->w setDelegate:m->d];
    [m->w setAcceptsMouseMovedEvents:YES];
    return m;
}
static void mx_window_show_main(mx_win *m, int show) {
    if (hidden) return;
    if (show) { [m->w makeKeyAndOrderFront:nil]; [m->w makeFirstResponder:m->v]; [NSApp activateIgnoringOtherApps:YES]; }
    else [m->w orderOut:nil];
}
static void mx_window_title_main(mx_win *m, const char *s) { [m->w setTitle:[NSString stringWithUTF8String:s ? s : ""] ?: @""]; }
static void mx_window_frame_main(mx_win *m, int x, int y, int w, int h) {
    [m->w setFrame:[m->w frameRectForContentRect:NSMakeRect(x, screen_h - y - h, w < 1 ? 1 : w, h < 1 ? 1 : h)] display:NO];
}
static void mx_window_minimize_main(mx_win *m) { if (!hidden) [m->w miniaturize:nil]; }
static void mx_window_fullscreen_main(mx_win *m, int on) {
    if (hidden) return;
    [m->w setCollectionBehavior:[m->w collectionBehavior] | NSWindowCollectionBehaviorFullScreenPrimary];
    if ((([m->w styleMask] & NSWindowStyleMaskFullScreen) != 0) != (on != 0)) [m->w toggleFullScreen:nil];
}
static void mx_window_zoom_main(mx_win *m, int on) { if (!hidden && ([m->w isZoomed] != (on != 0))) [m->w zoom:nil]; }
static void mx_window_drag_main(mx_win *m) {
    NSEvent *e = [NSApp currentEvent];   /* a drag the person is making now: only a mouse-down or drag event can start one */
    if (!hidden && e && ([e type] == NSEventTypeLeftMouseDown || [e type] == NSEventTypeLeftMouseDragged)) [m->w performWindowDragWithEvent:e];
}
void mx_window_fullscreen(mx_win *m, int on) { main_async(^{ mx_window_fullscreen_main(m, on); }); }
void mx_window_zoom(mx_win *m, int on) { main_async(^{ mx_window_zoom_main(m, on); }); }
void mx_window_drag(mx_win *m) { main_async(^{ mx_window_drag_main(m); }); }
static void mx_window_destroy_main(mx_win *m) {
    [m->w setDelegate:nil]; [m->w orderOut:nil]; [m->w close];
    [m->w release]; [m->v release]; [m->d release]; free(m);
}
static void release_px(void *info, const void *data, size_t size) { (void)info; (void)size; free((void *)data); }
static void mx_window_present_main(mx_win *m, void *copy, int w, int h) {
    size_t n = (size_t)w * h * 4;
    CGDataProviderRef dp = CGDataProviderCreateWithData(0, copy, n, release_px);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGImageRef img = CGImageCreate((size_t)w, (size_t)h, 8, 32, (size_t)w * 4, cs,
                                   kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst, dp, 0, false, kCGRenderingIntentDefault);
    [CATransaction begin]; [CATransaction setDisableActions:YES];
    m->v.layer.contents = (id)img;
    m->v.layer.contentsScale = 1.0;
    [CATransaction commit];
    CGImageRelease(img); CGColorSpaceRelease(cs); CGDataProviderRelease(dp);
}
void mx_pump(double seconds) {
    NSDate *until = seconds > 0 ? [NSDate dateWithTimeIntervalSinceNow:seconds] : [NSDate distantPast];
    for (;;) {
        @autoreleasepool {
            NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:until inMode:NSDefaultRunLoopMode dequeue:YES];
            if (!e) break;
            [NSApp sendEvent:e];
            until = [NSDate distantPast];   /* after the first, only what is already waiting */
        }
    }
}

/* ---------------------------------------------------------------- core fonts on CoreText */
static CTFontRef font_of(int size) {
    static CTFontRef cache[64];
    if (size < 6) size = 6; if (size > 63) size = 63;
    if (!cache[size]) cache[size] = CTFontCreateWithName(CFSTR("Menlo-Regular"), size, 0);
    return cache[size];
}
void mx_font_metrics(int size, int *ascent, int *descent, int *advance) {
    CTFontRef f = font_of(size);
    *ascent = (int)ceil(CTFontGetAscent(f)); *descent = (int)ceil(CTFontGetDescent(f));
    UniChar c = 'M'; CGGlyph g; CGSize adv;
    CTFontGetGlyphsForCharacters(f, &c, &g, 1); CTFontGetAdvancesForGlyphs(f, kCTFontOrientationHorizontal, &g, &adv, 1);
    *advance = (int)lround(adv.width);
}
void mx_draw_text(uint32_t *px, int w, int h, int x, int baseline, const char *s, int n, uint32_t rgb, int size) {
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef cg = CGBitmapContextCreate(px, (size_t)w, (size_t)h, 8, (size_t)w * 4, cs, kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst);
    CGColorSpaceRelease(cs);
    if (!cg) return;
    CGContextSetShouldAntialias(cg, true);
    CFStringRef str = CFStringCreateWithBytes(0, (const UInt8 *)s, n, kCFStringEncodingISOLatin1, false);
    CGColorRef col = CGColorCreateGenericRGB(((rgb >> 16) & 255) / 255.0, ((rgb >> 8) & 255) / 255.0, (rgb & 255) / 255.0, 1);
    CFStringRef keys[] = {kCTFontAttributeName, kCTForegroundColorAttributeName};
    CFTypeRef vals[] = {font_of(size), col};
    CFDictionaryRef at = CFDictionaryCreate(0, (const void **)keys, (const void **)vals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef as = CFAttributedStringCreate(0, str, at);
    CTLineRef line = CTLineCreateWithAttributedString(as);
    CGContextSetTextPosition(cg, x, h - baseline);   /* CoreGraphics counts rows from the bottom */
    CTLineDraw(line, cg);
    CFRelease(line); CFRelease(as); CFRelease(at); CGColorRelease(col); CFRelease(str); CGContextRelease(cg);
}

/* ---------------------------------------------------------------- GLX on CGL */
struct mx_gl { CGLContextObj ctx; uint64_t drawable; GLuint fbo, color, depth; int w, h; };
static mx_gl *current;
mx_gl *mx_gl_new(mx_gl *share) {
    CGLPixelFormatAttribute at[] = {kCGLPFAAccelerated, kCGLPFAColorSize, 24, kCGLPFAAlphaSize, 8, kCGLPFADepthSize, 24,
                                    kCGLPFAStencilSize, 8, kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_Legacy, 0};
    CGLPixelFormatObj pf; GLint n;
    if (CGLChoosePixelFormat(at, &pf, &n) || !pf) return 0;
    mx_gl *g = calloc(1, sizeof *g);
    if (CGLCreateContext(pf, share ? share->ctx : 0, &g->ctx)) { CGLDestroyPixelFormat(pf); free(g); return 0; }
    CGLDestroyPixelFormat(pf);
    return g;
}
void mx_gl_free(mx_gl *g) { if (!g) return; if (current == g) { CGLSetCurrentContext(0); current = 0; } CGLDestroyContext(g->ctx); free(g); }
/* framebuffer 0 is the drawable: a framebuffer object of its size, made (or remade) when the context is made current
   on it. The program's glBindFramebuffer(..., 0) binds this one (mx_gl_override) */
int mx_gl_make_current(mx_gl *g, uint64_t drawable, int w, int h) {
    if (!g) { CGLSetCurrentContext(0); current = 0; return 1; }
    if (CGLSetCurrentContext(g->ctx)) return 0;
    current = g;
    if (g->fbo && (g->drawable != drawable || g->w != w || g->h != h)) {
        glDeleteFramebuffersEXT(1, &g->fbo); glDeleteRenderbuffersEXT(1, &g->color); glDeleteRenderbuffersEXT(1, &g->depth); g->fbo = 0;
    }
    if (!g->fbo) {
        glGenFramebuffersEXT(1, &g->fbo); glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, g->fbo);
        glGenRenderbuffersEXT(1, &g->color); glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, g->color);
        glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_RGBA8, w, h);
        glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_RENDERBUFFER_EXT, g->color);
        glGenRenderbuffersEXT(1, &g->depth); glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, g->depth);
        glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_DEPTH24_STENCIL8_EXT, w, h);
        glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_DEPTH_ATTACHMENT_EXT, GL_RENDERBUFFER_EXT, g->depth);
        glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_STENCIL_ATTACHMENT_EXT, GL_RENDERBUFFER_EXT, g->depth);
        g->drawable = drawable; g->w = w; g->h = h;
        glViewport(0, 0, w, h);   /* what a new GLX context's viewport is: the drawable */
    }
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, g->fbo);
    return 1;
}
unsigned mx_gl_default_fbo(void) { return current ? current->fbo : 0; }
void mx_gl_swap(mx_gl *g, uint32_t *px, int w, int h) {
    if (!g || !g->fbo || g->w != w || g->h != h) return;
    GLint prev = 0; glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT, &prev);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, g->fbo);
    glFinish();
    /* BGRA bytes are 0xAARRGGBB words; GL's rows run bottom to top, X's top to bottom */
    uint32_t *tmp = malloc((size_t)w * h * 4);
    glReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, tmp);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) px[(size_t)y * w + x] = tmp[(size_t)(h - 1 - y) * w + x] & 0xffffff;
    free(tmp);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, (GLuint)prev);
}
static void bind_fb(GLenum target, GLuint fb) { glBindFramebufferEXT(target, fb ? fb : mx_gl_default_fbo()); }
static void bind_fb_core(GLenum target, GLuint fb) {
    static void (*real)(GLenum, GLuint);
    if (!real) real = (void (*)(GLenum, GLuint))dlsym(RTLD_DEFAULT, "glBindFramebuffer");
    if (real) real(target, fb ? fb : mx_gl_default_fbo()); else bind_fb(target, fb);
}
void *mx_gl_override(const char *name) {
    if (!strcmp(name, "glBindFramebufferEXT")) return (void *)bind_fb;
    if (!strcmp(name, "glBindFramebuffer")) return (void *)bind_fb_core;
    return 0;
}

/* the Mac's pasteboard: what the X clipboard (CLIPBOARD) holds when no window of the program owns it, and where a copy
   in the program goes (lx_x11.c, the selection bridge). DAISY_X11_PASTEBOARD: a named pasteboard of its own, so a test
   never reads or replaces what the person copied */
static NSPasteboard *pboard(void) {
    const char *n = getenv("DAISY_X11_PASTEBOARD");
    return n && *n ? [NSPasteboard pasteboardWithName:[NSString stringWithUTF8String:n]] : [NSPasteboard generalPasteboard];
}
char *mx_paste_get(void) {
    @autoreleasepool {
        NSString *t = [pboard() stringForType:NSPasteboardTypeString];
        return t ? strdup([t UTF8String]) : 0;
    }
}
void mx_paste_set(const char *utf8, int n) { mx_paste_put(utf8, (size_t)(n < 0 ? 0 : n), 0, 0, 0, 0); }
int mx_paste_kinds(void) {
    @autoreleasepool {
        NSPasteboard *pb = pboard(); int k = 0;
        if ([pb availableTypeFromArray:@[NSPasteboardTypeString]]) k |= MX_TEXT;
        if ([pb availableTypeFromArray:@[NSPasteboardTypeHTML]]) k |= MX_HTML;
        if ([pb availableTypeFromArray:@[NSPasteboardTypePNG, NSPasteboardTypeTIFF]]) k |= MX_PNG;
        return k;
    }
}
unsigned char *mx_paste_data(int kind, size_t *n) {
    @autoreleasepool {
        NSPasteboard *pb = pboard(); NSData *d = nil; *n = 0;
        if (kind == MX_TEXT) { NSString *t = [pb stringForType:NSPasteboardTypeString]; d = [t dataUsingEncoding:NSUTF8StringEncoding]; }
        else if (kind == MX_HTML) d = [pb dataForType:NSPasteboardTypeHTML];
        else if (kind == MX_PNG) {
            d = [pb dataForType:NSPasteboardTypePNG];
            if (!d) {   /* a TIFF (what most Mac apps copy a picture as) re-encoded: X programs ask for image/png */
                NSData *tiff = [pb dataForType:NSPasteboardTypeTIFF];
                NSBitmapImageRep *r = tiff ? [NSBitmapImageRep imageRepWithData:tiff] : nil;
                d = r ? [r representationUsingType:NSBitmapImageFileTypePNG properties:@{}] : nil;
            }
        }
        if (!d) return 0;
        unsigned char *b = malloc([d length] + 1); memcpy(b, [d bytes], [d length]); b[[d length]] = 0; *n = [d length];
        return b;
    }
}
void mx_paste_put(const char *text, size_t tn, const char *html, size_t hn, const unsigned char *png, size_t pn) {
    @autoreleasepool {
        NSPasteboard *pb = pboard(); [pb clearContents];
        if (text && tn) { NSString *t = [[[NSString alloc] initWithBytes:text length:tn encoding:NSUTF8StringEncoding] autorelease]; if (t) [pb setString:t forType:NSPasteboardTypeString]; }
        if (html && hn) [pb setData:[NSData dataWithBytes:html length:hn] forType:NSPasteboardTypeHTML];
        if (png && pn) [pb setData:[NSData dataWithBytes:png length:pn] forType:NSPasteboardTypePNG];
    }
}
long mx_paste_count(void) { return (long)[pboard() changeCount]; }

/* ---------------------------------------------------------------- AppKit on the main thread */
/* the window calls are AppKit's, which only the main thread may make: one from another thread (Qt's XCB thread, a
   GTK worker) is sent to the main thread - waited for when it returns a window, queued otherwise (the main thread runs
   it at its next pump: every wait it makes pumps while a display is open) */
static void main_async(void (^b)(void)) { if ([NSThread isMainThread]) b(); else dispatch_async(dispatch_get_main_queue(), b); }
mx_win *mx_window_new(uint64_t xid, int x, int y, int w, int h) {
    if ([NSThread isMainThread]) return mx_window_new_main(xid, x, y, w, h);
    __block mx_win *m = 0;
    dispatch_sync(dispatch_get_main_queue(), ^{ m = mx_window_new_main(xid, x, y, w, h); });
    return m;
}
void mx_window_show(mx_win *m, int show) { main_async(^{ mx_window_show_main(m, show); }); }
void mx_window_title(mx_win *m, const char *s) { char *c = strdup(s ? s : ""); main_async(^{ mx_window_title_main(m, c); free(c); }); }
void mx_window_frame(mx_win *m, int x, int y, int w, int h) { main_async(^{ mx_window_frame_main(m, x, y, w, h); }); }
void mx_window_minimize(mx_win *m) { main_async(^{ mx_window_minimize_main(m); }); }
void mx_window_destroy(mx_win *m) { main_async(^{ mx_window_destroy_main(m); }); }
void mx_window_present(mx_win *m, const uint32_t *px, int w, int h) {
    /* a copy, made here: the program goes on drawing into its own pixels while the window shows this frame */
    size_t n = (size_t)w * h * 4; void *copy = malloc(n); memcpy(copy, px, n);
    main_async(^{ mx_window_present_main(m, copy, w, h); });
}
