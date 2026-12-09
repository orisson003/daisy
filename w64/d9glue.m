/* What the shared Direct3D 9 / DirectSound code (runtime/, built here with DAISY_W64) needs from a 64-bit program:
   method bodies by name, memory below 4 GB for its own objects, vtables of typed entry points, the window's layer. */
#include "w64.h"
#include <TargetConditionals.h>
#if TARGET_OS_IOS
#import <UIKit/UIKit.h>
typedef UIView W64NativeView;
#else
#import <Cocoa/Cocoa.h>
typedef NSView W64NativeView;
#endif
#import <QuartzCore/QuartzCore.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "d9compat.h"
typedef pe2_fn d9_fn;
void *w64_native_fn(const char *dll, const char *name);
void *w64_proc_or_missing(const char *dll, const char *name);
W64NativeView *w64_view(void *h);
void w64_client_size(void *p, int *a, int *b);

static uint64_t no_body(const uint64_t *a) { (void)a; return 0x80004001u; /* E_NOTIMPL */ }
d9_fn d9_find(const char *dll, const char *name) {
    unsigned long n; const d9_body *r = (void *)getsectiondata((void *)&_mh_execute_header, "__DATA", "d9body", &n);
    for (unsigned long i = 0; r && i < n / sizeof *r; i++) if (!strcmp(r[i].dll, dll) && !strcmp(r[i].name, name)) return r[i].fn;
    fprintf(stderr, "w64: MISSING %s!%s called\n", dll, name);
    return no_body;
}

/* below 4 GB: the shared code keeps its own objects in 32-bit fields. A bump arena, never freed (objects are
   32 bytes; a game that makes a million of them uses 32 MB). */
static pthread_mutex_t g_lom = PTHREAD_MUTEX_INITIALIZER; static uint8_t *g_lop, *g_loe;
static uint64_t g_lohint = 0x30000000ull;
#ifdef __aarch64__
uint64_t d9_lobase;
/* the 4 GB window: reserved once (8 GB, trimmed to a 4 GB-aligned 4 GB), made usable 16 MB at a time; the first
   64 KB stay unmapped so a MAKEINTRESOURCE-sized value is never an object */
static int lo_window(size_t chunk) {
    if (!d9_lobase) {
        uint8_t *r = mmap(0, 2ull << 32, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0); if (r == MAP_FAILED) return 0;
        uint64_t b = ((uint64_t)(uintptr_t)r + 0xffffffffull) & ~0xffffffffull;
        if (b > (uint64_t)(uintptr_t)r) munmap(r, b - (uint64_t)(uintptr_t)r);
        munmap((void *)(uintptr_t)(b + (1ull << 32)), (uint64_t)(uintptr_t)r + (2ull << 32) - b - (1ull << 32));
        d9_lobase = b; g_lohint = 0x10000;
    }
    if (g_lohint + chunk >= 0xff000000ull) return 0;
    uint8_t *m = (uint8_t *)(uintptr_t)(d9_lobase + g_lohint);
    if (mprotect(m, chunk, PROT_READ | PROT_WRITE)) return 0;
    g_lohint += chunk; g_lop = m; g_loe = m + chunk; return 1;
}
#endif
void *lo_alloc(uint32_t size, int zero) {
    (void)zero; size = (size + 15) & ~15u; pthread_mutex_lock(&g_lom);
#ifdef __aarch64__
    if (!g_lop || g_lop + size > g_loe) {
        size_t chunk = size > (16u << 20) ? ((size_t)size + 0x3fff) & ~(size_t)0x3fff : 16u << 20;
        if (!lo_window(chunk)) { fprintf(stderr, "w64: d3d9: no memory left in the object window\n"); abort(); } }
#else
    if (!g_lop || g_lop + size > g_loe) {
        size_t chunk = size > (16u << 20) ? size : 16u << 20; uint8_t *m = MAP_FAILED;
        for (; g_lohint + chunk < 0xff000000ull; g_lohint += chunk) {
            m = mmap((void *)g_lohint, chunk, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
            if (m != MAP_FAILED && (uint64_t)m + chunk <= 0xffffffffull) break;
            if (m != MAP_FAILED) munmap(m, chunk); m = MAP_FAILED; }
        if (m == MAP_FAILED) { fprintf(stderr, "w64: d3d9: no memory left below 4 GB for objects\n"); abort(); }
        g_lohint += chunk; g_lop = m; g_loe = m + chunk; }
#endif
    void *r = g_lop; g_lop += size; pthread_mutex_unlock(&g_lom); return r; /* mmap memory is already zero */ }
uint32_t d9_lo32(const void *p) {
#ifdef __aarch64__
    if (p && (uint64_t)(uintptr_t)p - d9_lobase < 0x100000000ull) return (uint32_t)(uintptr_t)p;
#endif
    if ((uint64_t)(uintptr_t)p > 0xffffffffull) { fprintf(stderr, "w64: d3d9: object %p above 4 GB\n", p); abort(); } return (uint32_t)(uintptr_t)p; }
char *lo_strdup(const char *s) { size_t n = strlen(s) + 1; return memcpy(lo_alloc((uint32_t)n, 1), s, n); }
gp pages_alloc(uint32_t size) { void *m = mmap(0, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0); return m == MAP_FAILED ? 0 : (gp)(uintptr_t)m; }
void pages_free(gp addr, uint32_t size) { if (addr) munmap((void *)(uintptr_t)addr, size); }

uint32_t com_vtable(const char *iface, const char *const *methods, uint32_t n) {
    char dll[96]; snprintf(dll, sizeof dll, "%s.dll", iface);
    uint64_t *vt = lo_alloc(8 * n, 1);
    for (uint32_t i = 0; i < n; i++) vt[i] = (uint64_t)(uintptr_t)w64_proc_or_missing(dll, methods[i]);
    return d9_lo32(vt);
}
void *com_new(uint32_t vtbl, uint32_t size) {
    uint32_t *o = lo_alloc(size < 24 ? 24 : size + 8, 1);
    o[0] = vtbl; o[CO_REF] = 1;     /* o[1] is the high half of the 64-bit vtable pointer (0, or the arm64 window's) */
    o[1] = (uint32_t)(d9_p(vtbl) >> 32);
    return o;
}

CAMetalLayer *pe2_window_layer(gp h) {
    W64NativeView *v = w64_view((void *)(uintptr_t)h); if (!v) return nil;
    CAMetalLayer *ly = [CAMetalLayer layer];
#if TARGET_OS_IOS
    void (^at)(void) = ^{
        [CATransaction begin]; [CATransaction setDisableActions:YES];
        ly.frame = v.layer.bounds; ly.opaque = YES; ly.contentsScale = UIScreen.mainScreen.scale;
        [v.layer addSublayer:ly];
        [CATransaction commit]; [CATransaction flush];
        fprintf(stderr, "d3d: ios layer on %s %.0fx%.0f\n", NSStringFromClass(v.class).UTF8String, v.bounds.size.width, v.bounds.size.height); };
#else
    void (^at)(void) = ^{ ly.frame = v.bounds; ly.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
        [CATransaction begin]; [CATransaction setDisableActions:YES]; v.wantsLayer = YES; ly.frame = v.layer.bounds; ly.opaque = YES; [v.layer addSublayer:ly]; [CATransaction commit]; [CATransaction flush];   /* on top of the window's own layer, as Direct3D 11 */
        fprintf(stderr, "d3d: layer on %s %.0fx%.0f\n", v.className.UTF8String, v.bounds.size.width, v.bounds.size.height); };
#endif
    if (pthread_main_np()) at(); else dispatch_sync(dispatch_get_main_queue(), at);
    return ly;
}
#if TARGET_OS_IOS
#import <Metal/Metal.h>
id<MTLFence> pe2_present_fence;
int pe2_present_surface(CAMetalLayer *ly, id<MTLTexture> src, id<MTLCommandBuffer> cb, void (*draw)(id<MTLTexture>, id<MTLTexture>)) {
    /* On iOS/iPadOS, CAMetalLayer nextDrawable works natively and directly; return 0 so callers use the standard Metal drawable path. */
    (void)ly; (void)src; (void)cb; (void)draw; return 0;
}
void pe2_layer_trace(CAMetalLayer *ly) {
    dispatch_async(dispatch_get_main_queue(), ^{
        fprintf(stderr, "d3d: ios layer trace: frame %.0fx%.0f drawable %.0fx%.0f hidden %d opacity %.1f\n",
                ly.frame.size.width, ly.frame.size.height, ly.drawableSize.width, ly.drawableSize.height, ly.hidden, ly.opacity); });
}
#else
/* Frames reach the window as IOSurfaces set as the layer's contents, the way the window's own drawing reaches it.
   CAMetalLayer drawables presented from a converted program were never shown (presentedTime 0 on Intel and Apple-silicon Macs)
   although the layer itself was on screen. Three surfaces in turn, so the compositor always sees a new one. */
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
@interface PE2Ring : NSObject { @public IOSurfaceRef s[3]; id<MTLTexture> t[3]; int n, w, h; MTLPixelFormat f; } @end
@implementation PE2Ring - (void)dealloc { for (int i = 0; i < 3; i++) { if (s[i]) CFRelease(s[i]); [t[i] release]; } [super dealloc]; } @end
id<MTLFence> pe2_present_fence;   /* set by a caller whose frame is finished behind a fence (Direct3D 12) */
int pe2_present_surface(CAMetalLayer *ly, id<MTLTexture> src, id<MTLCommandBuffer> cb, void (*draw)(id<MTLTexture>, id<MTLTexture>)) {   /* draw: converts other formats */
    static char key; PE2Ring *r = objc_getAssociatedObject(ly, &key);
    int w = (int)src.width, h = (int)src.height; MTLPixelFormat f = src.pixelFormat;
    int copy = f == MTLPixelFormatBGRA8Unorm || f == MTLPixelFormatBGRA8Unorm_sRGB; if (!copy && !draw) { static int said; if (!said++) fprintf(stderr, "d3d: frames in format %lu cannot be shown through IOSurfaces\n", (unsigned long)f); return 0; }   /* other formats need a drawing pass */
    if (!copy) f = MTLPixelFormatBGRA8Unorm;
    if (!r || r->w != w || r->h != h || r->f != f) {
        r = [[PE2Ring new] autorelease]; r->w = w; r->h = h; r->f = f;
        for (int i = 0; i < 3; i++) {
            NSDictionary *pr = @{(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h), (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')};
            r->s[i] = IOSurfaceCreate((__bridge CFDictionaryRef)pr); if (!r->s[i]) { fprintf(stderr, "d3d: IOSurface %dx%d not made\n", w, h); return 0; }
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO]; d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            d.storageMode = cb.device.hasUnifiedMemory ? MTLStorageModeShared : MTLStorageModeManaged;
            r->t[i] = [cb.device newTextureWithDescriptor:d iosurface:r->s[i] plane:0]; if (!r->t[i]) { fprintf(stderr, "d3d: no texture on IOSurface %dx%d format %lu\n", w, h, (unsigned long)f); return 0; }
        }
        objc_setAssociatedObject(ly, &key, r, OBJC_ASSOCIATION_RETAIN);
        dispatch_async(dispatch_get_main_queue(), ^{ ly.contentsGravity = kCAGravityResize; });
        fprintf(stderr, "d3d: frames shown through IOSurfaces %dx%d\n", w, h);
    }
    int i = r->n++ % 3; if (!copy) draw(src, r->t[i]);
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder]; if (pe2_present_fence) [e waitForFence:pe2_present_fence];
    if (copy) [e copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toTexture:r->t[i] destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    if (!cb.device.hasUnifiedMemory) [e synchronizeResource:r->t[i]];   /* a discrete GPU writes the surface's memory only when asked */
    [e endEncoding];
    IOSurfaceRef sf = r->s[i]; CFRetain(sf);
    [cb addCompletedHandler:^(id<MTLCommandBuffer> c) { (void)c; dispatch_async(dispatch_get_main_queue(), ^{
        [CATransaction begin]; [CATransaction setDisableActions:YES]; ly.contents = (__bridge id)sf; [CATransaction commit]; [CATransaction flush]; CFRelease(sf); }); }];
    return 1;
}
void pe2_layer_trace(CAMetalLayer *ly) { dispatch_async(dispatch_get_main_queue(), ^{
    if (getenv("PE2_LAYER_COLOR")) { [CATransaction begin]; ly.superlayer.backgroundColor = CGColorCreateGenericRGB(1, 0, 0, 1); ly.backgroundColor = CGColorCreateGenericRGB(0, 1, 0, 1); [CATransaction commit]; [CATransaction flush]; }
    CALayer *sup = ly.superlayer; NSWindow *wn = nil; for (NSWindow *w in NSApp.windows) if (w.contentView.layer == sup || w.contentView.layer == ly) wn = w;
    fprintf(stderr, "d3d: layer trace: super %p in window '%s' visible %d, frame %.0fx%.0f at %.0f,%.0f, hidden %d opacity %.1f, drawable %.0fx%.0f, %lu windows, key window content layer %p with %lu sublayers, contents %p\n",
        (void *)sup, wn ? wn.title.UTF8String : "none", wn ? (int)wn.isVisible : -1, ly.frame.size.width, ly.frame.size.height, ly.frame.origin.x, ly.frame.origin.y, ly.hidden, ly.opacity,
        ly.drawableSize.width, ly.drawableSize.height, (unsigned long)NSApp.windows.count, (void *)NSApp.keyWindow.contentView.layer, (unsigned long)NSApp.keyWindow.contentView.layer.sublayers.count, (void *)sup.contents);
    if (wn) fprintf(stderr, "d3d: window alpha %.2f opaque %d occlusion %lu, content view hidden %d alpha %.2f subviews %lu\n", wn.alphaValue, wn.isOpaque, (unsigned long)wn.occlusionState, wn.contentView.isHidden, wn.contentView.alphaValue, (unsigned long)wn.contentView.subviews.count); }); }
#endif
void pe2_window_size(gp h, int *cw, int *ch) { *cw = 800; *ch = 600; if (h && w64_view((void *)(uintptr_t)h)) w64_client_size((void *)(uintptr_t)h, cw, ch); if (*cw <= 0) *cw = 800; if (*ch <= 0) *ch = 600; }
void pe2_display_size(uint32_t *w, uint32_t *h) { CGSize s = w64_screen(); if (w) *w = (uint32_t)(s.width > 0 ? s.width : 1024); if (h) *h = (uint32_t)(s.height > 0 ? s.height : 768); }
void pe2_set_mode(gp h, int w, int hh) { (void)h; (void)w; (void)hh; }  /* fullscreen is the window's size on the Mac */
void pe2_pump_events(void) {}            /* the program's own message loop pumps on 64-bit */
void pe2_autoclick_frame(uint64_t f) { (void)f; }

typedef WINAPI64 uint64_t (*cb4)(uint64_t, uint64_t, uint64_t, uint64_t);
void d9_callback4(gp fn, gp a, gp b, gp c, gp d) { ((cb4)A64_FN((void *)(uintptr_t)fn))(a, b, c, d); }
uint64_t pe2_set_event_native(gp h) { static WINAPI64 int (*se)(void *); if (!se) se = w64_native_fn("KERNEL32.dll", "SetEvent"); return h && se ? se((void *)(uintptr_t)h) : 0; }
