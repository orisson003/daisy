/* The CEF bridge's fixed half (tools/cefgen.py writes the rest from the pinned version's own C headers). A Windows
   program's libcef.dll is answered by the Mac's Chromium Embedded Framework of the same version:

   - every CEF object crosses as a table of function pointers with a reference count (cef_base_ref_counted_t first).
     An object CEF made is handed to the program as a proxy: a table of the same type whose functions take the Windows
     convention and call the Mac object's. An object the program made (its client, app, handlers, tasks) is handed to
     CEF as a wrapper: a table whose Mac functions call the program's with the Windows convention. Each proxy and
     wrapper keeps the other side's pointer in a header just before its table (so a derived table - cef_window_t embeds
     cef_panel_t embeds cef_view_t - finds it at the same place), and the maps below find it again, so an object keeps
     one face per side and crosses back as itself. Reference counts are the object's own: add_ref and release go
     through, and the proxy or wrapper goes when release says the object went.
   - cef_string_t is UTF-16 on both sides (CEF_STRING_TYPE_UTF16); a string's destructor is called on the side that
     made it. cef_string_wide_* (wchar_t is 16 bits on Windows, 32 on the Mac) stops by name.
   - the window: the program's parent HWND is DAISY's NSView for it (w64_view); cef_window_info_t is read in the Windows
     layout and written in the Mac one (and back, for on_before_popup); a window handle CEF gives back is not an HWND,
     so the program gets 0 and the browser's view follows its parent's size by itself.
   - start-up: cef_main_args_t is the process's argc/argv; settings get no sandbox, the framework and bundle paths of
     the app, and an external message pump when the program asked for CEF's own message-loop thread (which the Mac
     does not have); NSApp gets the CefAppProtocol methods Chromium checks for. Subprocesses run the app's own program
     through its helper bundles (tools/cef_helper.c), which reaches cef_execute_process here.
   This file is copied into a program's build only when tools/daisy64.py takes the CEF route; it is not part of w64/. */
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <crt_externs.h>
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <CoreFoundation/CoreFoundation.h>

static __attribute__((noreturn)) void cef_stop(const char *why, const char *what) {
    fprintf(stderr, "w64: CEF bridge: %s: %s\n", why, what ? what : "?"); fflush(0); _exit(79);
}
static void *cef_lib(void) {
    static void *h;
    if (h) return h;
    char exe[1024]; uint32_t n = sizeof exe;
    if (_NSGetExecutablePath(exe, &n)) cef_stop("cannot find the program's own path", "");
    char *s = strrchr(exe, '/'); if (s) *s = 0;
    char p[1300]; snprintf(p, sizeof p, "%s/../Frameworks/Chromium Embedded Framework.framework/Chromium Embedded Framework", exe);
    h = dlopen(p, RTLD_NOW | RTLD_LOCAL);
    if (!h) cef_stop("the Mac's Chromium Embedded Framework did not load", dlerror());
    return h;
}
static void *cfn(const char *name) {
    void *f = dlsym(cef_lib(), name);
    if (!f) cef_stop("the Mac CEF has no function of this name", name);
    return f;
}
static int cef_mac_owned(const void *fn) {   /* a function of the Mac CEF (a string's destructor it set) */
    Dl_info i; return fn && dladdr(fn, &i) && i.dli_fname && strstr(i.dli_fname, "Chromium Embedded Framework");
}

/* ---------------------------------------------------------------- calls into the program's code */
#if W64_LIFTED
uint64_t a64_last_x0(void);
static uint64_t gcall(const void *fn, int n, const uint64_t *v) { w64_thread_attach(); return a64_call64((uint64_t)(uintptr_t)fn, n, v); }
#endif
static inline uint64_t bits_d(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static inline uint64_t bits_f(float f) { uint64_t u = 0; memcpy(&u, &f, 4); return u; }

/* ---------------------------------------------------------------- the two faces of an object */
typedef void (*cef_fill)(void *table);
/* before a proxy's or wrapper's table: the other side's pointer, which face it is, and the fill that made its table
   (the face's type: an address freed on one side and reused for an object of another type must not get the old
   table back) */
typedef struct { void *other; uint32_t kind; uint32_t magic; cef_fill fill; } cef_hdr;
#define CEF_HDR(p) ((cef_hdr *)((char *)(p) - sizeof(cef_hdr)))
enum { K_PX = 1, K_WR = 2 };
/* the maps: (pointer, kind) -> pointer. Kinds: 1 proxy -> its Mac object, 2 Mac object -> its proxy, 3 wrapper -> its
   program object, 4 program object -> its wrapper */
#define MAPN (1 << 16)
static struct { void *k, *v; uint32_t kind; } cef_map[MAPN];
static pthread_mutex_t cef_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t mslot(void *k, uint32_t kind) { uint64_t h = (uint64_t)(uintptr_t)k * 0x9e3779b97f4a7c15ull + kind; return (uint32_t)(h >> 48); }
static void *mget(void *k, uint32_t kind) {
    for (uint32_t i = mslot(k, kind), n = 0; n < MAPN; i = (i + 1) & (MAPN - 1), n++) {
        if (!cef_map[i].k && !cef_map[i].kind) return 0;
        if (cef_map[i].k == k && cef_map[i].kind == kind) return cef_map[i].v;
    }
    return 0;
}
static void mput(void *k, uint32_t kind, void *v) {
    for (uint32_t i = mslot(k, kind), n = 0; n < MAPN; i = (i + 1) & (MAPN - 1), n++)
        if (!cef_map[i].k || (cef_map[i].k == k && cef_map[i].kind == kind)) { cef_map[i].k = k; cef_map[i].kind = kind; cef_map[i].v = v; return; }
    cef_stop("more live CEF objects than the bridge's map holds", "65536");
}
static void mdel(void *k, uint32_t kind) {
    for (uint32_t i = mslot(k, kind), n = 0; n < MAPN; i = (i + 1) & (MAPN - 1), n++) {
        if (!cef_map[i].k && !cef_map[i].kind) return;
        if (cef_map[i].k == k && cef_map[i].kind == kind) {
            cef_map[i].k = 0; cef_map[i].v = 0;              /* kind stays: a tombstone, so later probes go past it */
            /* a tombstone with an empty slot after it ends no probe: it and the tombstones before it become empty.
               Without this, a long-running browser (every callback hands over new objects) fills the table with
               tombstones and every lookup of a new object walks all 65,536 slots under the lock */
            if (!cef_map[(i + 1) & (MAPN - 1)].k && !cef_map[(i + 1) & (MAPN - 1)].kind)
                for (uint32_t j = i; !cef_map[j].k && cef_map[j].kind; j = (j - 1) & (MAPN - 1)) cef_map[j].kind = 0;
            return;
        }
    }
}
static void *cef_face(size_t size, void *other, uint32_t kind, cef_fill fill) {
    char *m = calloc(1, sizeof(cef_hdr) + size); if (!m) cef_stop("no memory", "a CEF object");
    cef_hdr *h = (cef_hdr *)m; h->other = other; h->kind = kind; h->magic = 0x43454642; h->fill = fill;
    void *t = m + sizeof(cef_hdr);
    *(size_t *)t = size;                                  /* base.size: every CEF table starts with it */
    fill(t);
    return t;
}
static void cef_unface(void *t) { free((char *)t - sizeof(cef_hdr)); }
/* a program pointer -> the pointer CEF gets: the Mac object behind a proxy, or the program object's wrapper */
static void *to_mac(void *p, size_t size, cef_fill fill) {
    if (!p) return 0;
    pthread_mutex_lock(&cef_mu);
    void *r = mget(p, 1);
    if (!r) {
        r = mget(p, 4);
        /* a wrapper whose table is another type: the program object it was made for went without CEF releasing it
           through the wrapper, and another took its address. A new wrapper; the old face is left (CEF may still hold it) */
        if (r && CEF_HDR(r)->fill != fill) { mdel(r, 3); r = 0; }
    }
    if (!r) { r = cef_face(size, p, K_WR, fill); mput(p, 4, r); mput(r, 3, p); }
    pthread_mutex_unlock(&cef_mu);
    return r;
}
/* a CEF pointer -> the pointer the program gets: the program object behind a wrapper, or the Mac object's proxy */
static void *to_app(void *m, size_t size, cef_fill fill) {
    if (!m) return 0;
    pthread_mutex_lock(&cef_mu);
    void *r = mget(m, 3);
    if (!r) {
        r = mget(m, 2);
        /* a proxy whose table is another type: the Mac object it was made for went when CEF dropped its last reference
           (the program had released its own, which returned 0), and an object of another type took its address. A new
           proxy; the old face is left (the program may still hold the stale pointer) */
        if (r && CEF_HDR(r)->fill != fill) { mdel(r, 1); r = 0; }
    }
    if (!r) { r = cef_face(size, m, K_PX, fill); mput(m, 2, r); mput(r, 1, m); }
    pthread_mutex_unlock(&cef_mu);
    return r;
}
static void cef_drop(void *face) {            /* the object went: its face and both map entries with it */
    pthread_mutex_lock(&cef_mu);
    cef_hdr *h = CEF_HDR(face);
    if (h->kind == K_PX) { mdel(face, 1); mdel(h->other, 2); } else { mdel(face, 3); mdel(h->other, 4); }
    pthread_mutex_unlock(&cef_mu);
    cef_unface(face);
}

/* ---------------------------------------------------------------- reference counting, both faces */
typedef struct { size_t size; void (*add_ref)(void *); int (*release)(void *); int (*has_one_ref)(void *); int (*has_at_least_one_ref)(void *); } cef_rc;
typedef struct { size_t size; void (*del)(void *); } cef_sc;
static WINAPI64 void px_add_ref(void *s) { cef_rc *m = CEF_HDR(s)->other; m->add_ref(m); }
static WINAPI64 int px_release(void *s) { cef_rc *m = CEF_HDR(s)->other; int r = m->release(m); if (r) cef_drop(s); return r; }
static WINAPI64 int px_has_one_ref(void *s) { cef_rc *m = CEF_HDR(s)->other; return m->has_one_ref(m); }
static WINAPI64 int px_has_at_least_one_ref(void *s) { cef_rc *m = CEF_HDR(s)->other; return m->has_at_least_one_ref ? m->has_at_least_one_ref(m) : 1; }
static WINAPI64 void px_del(void *s) { cef_sc *m = CEF_HDR(s)->other; m->del(m); cef_drop(s); }
static uint64_t wcall(const void *fn, int n, const uint64_t *v) {
#if W64_LIFTED
    return gcall(fn, n, v);
#else
    switch (n) {   /* integer and pointer arguments only: the reference-count functions */
    case 1: return ((WINAPI64 uint64_t (*)(uint64_t))fn)(v[0]);
    default: return ((WINAPI64 uint64_t (*)(uint64_t, uint64_t))fn)(v[0], v[1]);
    }
#endif
}
static void wr_add_ref(void *s) { cef_rc *a = CEF_HDR(s)->other; if (a->add_ref) { uint64_t v[1] = {(uint64_t)(uintptr_t)a}; wcall((void *)a->add_ref, 1, v); } }
static int wr_release(void *s) {
    cef_rc *a = CEF_HDR(s)->other; if (!a->release) return 0;
    uint64_t v[1] = {(uint64_t)(uintptr_t)a}; int r = (int)wcall((void *)a->release, 1, v);
    if (r) cef_drop(s);
    return r;
}
static int wr_has_one_ref(void *s) { cef_rc *a = CEF_HDR(s)->other; uint64_t v[1] = {(uint64_t)(uintptr_t)a}; return a->has_one_ref ? (int)wcall((void *)a->has_one_ref, 1, v) : 1; }
static int wr_has_at_least_one_ref(void *s) { cef_rc *a = CEF_HDR(s)->other; uint64_t v[1] = {(uint64_t)(uintptr_t)a}; return a->has_at_least_one_ref ? (int)wcall((void *)a->has_at_least_one_ref, 1, v) : 1; }
static void wr_del(void *s) { cef_sc *a = CEF_HDR(s)->other; uint64_t v[1] = {(uint64_t)(uintptr_t)a}; if (a->del) wcall((void *)a->del, 1, v); cef_drop(s); }
static void fill_rc_px(void *t, int full) { cef_rc *b = t; b->add_ref = (void *)px_add_ref; b->release = (void *)px_release; b->has_one_ref = (void *)px_has_one_ref; if (full) b->has_at_least_one_ref = (void *)px_has_at_least_one_ref; }
static void fill_rc_wr(void *t, int full) { cef_rc *b = t; b->add_ref = wr_add_ref; b->release = wr_release; b->has_one_ref = wr_has_one_ref; if (full) b->has_at_least_one_ref = wr_has_at_least_one_ref; }
static void fill_sc_px(void *t) { ((cef_sc *)t)->del = (void *)px_del; }
static void fill_sc_wr(void *t) { ((cef_sc *)t)->del = wr_del; }

/* ---------------------------------------------------------------- strings: a destructor runs on its own side */
typedef struct { uint16_t *str; size_t length; void (*dtor)(uint16_t *); } cef_s16;
static void s16_clear(cef_s16 *s) {
    if (!s) return;
    if (s->dtor && s->str) {
        if (cef_mac_owned((void *)s->dtor)) s->dtor(s->str);
        else { uint64_t v[1] = {(uint64_t)(uintptr_t)s->str}; wcall((void *)s->dtor, 1, v); }   /* the program's own */
    }
    s->str = 0; s->length = 0; s->dtor = 0;
}
static void s16_from_utf8(const char *u, cef_s16 *out) {
    ((int (*)(const char *, size_t, cef_s16 *))cfn("cef_string_utf8_to_utf16"))(u, strlen(u), out);
}
static int s16_to_utf8(const cef_s16 *s, char *o, size_t n) {   /* ASCII and UTF-16 to UTF-8, for paths */
    size_t k = 0;
    for (size_t i = 0; s && s->str && i < s->length && k + 4 < n; i++) {
        uint32_t c = s->str[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < s->length) { c = 0x10000 + ((c - 0xd800) << 10) + (s->str[++i] - 0xdc00); }
        if (c < 0x80) o[k++] = (char)c;
        else if (c < 0x800) { o[k++] = (char)(0xc0 | c >> 6); o[k++] = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { o[k++] = (char)(0xe0 | c >> 12); o[k++] = (char)(0x80 | (c >> 6 & 63)); o[k++] = (char)(0x80 | (c & 63)); }
        else { o[k++] = (char)(0xf0 | c >> 18); o[k++] = (char)(0x80 | (c >> 12 & 63)); o[k++] = (char)(0x80 | (c >> 6 & 63)); o[k++] = (char)(0x80 | (c & 63)); }
    }
    o[k] = 0; return (int)k;
}
int w64_hpath(const char *w, char *o, int n);
/* a Windows path in a CEF string (a cache folder, a log file) -> the Mac path, in a new string CEF owns */
static void s16_path(cef_s16 *s) {
    char u[1100], m[1100];
    if (!s || !s->str || !s->length) return;
    s16_to_utf8(s, u, sizeof u);
    if (!w64_hpath(u, m, sizeof m)) return;
    cef_s16 t = {0}; s16_from_utf8(m, &t); *s = t;   /* the program's own string is left to it */
}

/* ---------------------------------------------------------------- the Mac application and the message pump */
static signed char cef_handling;
static IMP cef_send_orig;
static signed char app_is_handling(id self, SEL s) { (void)self; (void)s; return cef_handling; }
static void app_set_handling(id self, SEL s, signed char v) { (void)self; (void)s; cef_handling = v; }
static void app_send_event(id self, SEL s, id e) {
    signed char o = cef_handling; cef_handling = 1;
    ((void (*)(id, SEL, id))cef_send_orig)(self, s, e);
    cef_handling = o;
}
static void cef_mac_app(void) {
    static int done; if (done++) return;
    id app = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSApplication"), sel_registerName("sharedApplication"));
    Class c = object_getClass(app);
    class_addMethod(c, sel_registerName("isHandlingSendEvent"), (IMP)app_is_handling, "c@:");
    class_addMethod(c, sel_registerName("setHandlingSendEvent:"), (IMP)app_set_handling, "v@:c");
    Method m = class_getInstanceMethod(c, sel_registerName("sendEvent:"));
    if (m) cef_send_orig = method_setImplementation(m, (IMP)app_send_event);
    const char *protos[] = {"CrAppProtocol", "CrAppControlProtocol", "CefAppProtocol"};
    for (int k = 0; k < 3; k++) { Protocol *p = objc_getProtocol(protos[k]); if (p) class_addProtocol(c, p); }
}
/* The external pump: CEF's work done from the Mac's main run loop. cef_do_message_loop_work must not run inside itself
   (the timer fires in every common mode, so a modal loop a CEF callback opens - a message box, a file dialog - would
   enter it again from inside the callback), and never after cef_shutdown (the program's own window teardown still
   turns the run loop). */
static CFRunLoopTimerRef cef_pump_timer;
static int cef_in_pump;
static void cef_pump(CFRunLoopTimerRef t, void *i) {
    (void)t; (void)i;
    if (cef_in_pump) return;
    cef_in_pump = 1; ((void (*)(void))cfn("cef_do_message_loop_work"))(); cef_in_pump = 0;
}
static void cef_start_pump(void) {
    if (cef_pump_timer) return;
    cef_pump_timer = CFRunLoopTimerCreate(0, CFAbsoluteTimeGetCurrent() + 0.01, 1.0 / 60, 0, 0, cef_pump, 0);
    CFRunLoopAddTimer(CFRunLoopGetMain(), cef_pump_timer, kCFRunLoopCommonModes);
}
static void cef_stop_pump(void) {
    if (!cef_pump_timer) return;
    CFRunLoopTimerInvalidate(cef_pump_timer); CFRelease(cef_pump_timer); cef_pump_timer = 0;
}
void *w64_view(void *hwnd);   /* the NSView of a window of the program (w64/win.h) */
static void cef_view_follow(void *view) {   /* the browser's view takes its parent's size from now on */
    if (view) ((void (*)(id, SEL, unsigned long))objc_msgSend)((id)view, sel_registerName("setAutoresizingMask:"), 2 | 16);
}
