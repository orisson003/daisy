/* ---- other Mac programs' windows. A screenshot or window tool (Greenshot, ShareX, AutoHotkey scripts) lists every
   window on the desktop with EnumWindows, reads each one's title, rectangle, style and owning process, and captures the
   one it picks with PrintWindow. The other programs' windows on a Mac are not this program's, so the list held only its
   own and "capture window" could reach nothing else. Every on-screen window of another program (layer 0 in
   CGWindowListCopyWindowInfo) now gets a handle of its own: a small record the window functions recognise and answer
   from the window server's description (title, bounds in Windows screen coordinates, owner pid). PrintWindow draws that
   window's own picture (user32.m, after the screen capture). A window's title and picture need Screen Recording
   permission, the same as a full-screen capture; without it the title is the owning program's name.
   A record is never freed: a handle a program kept stays safe to pass back, and IsWindow says no once the window is
   gone. A slot is reused only when the table is full, the oldest gone record first. */
#include <CoreGraphics/CoreGraphics.h>
typedef struct fwin { uint32_t magic; uint32_t id; int pid, live, x, y, w, h; uint64_t gone; uint16_t t[256]; } fwin;
#define FW_MAGIC 0x46573634u
#define FW(h) ((uint64_t)(h) > 0x10000 && (uint64_t)(h) < 0xffff800000000000ull && ((fwin *)(h))->magic == FW_MAGIC ? (fwin *)(h) : 0)
enum { NFW = 1024 };
typedef struct { uint32_t id; fwin *f; } fzent;   /* f == 0: a window of this program, matched by its window number */
static fwin *g_fw[NFW]; static int g_nfw; static fzent g_fz[NFW]; static int g_nfz; static uint64_t g_fwat;
static pthread_mutex_t g_fwm = PTHREAD_MUTEX_INITIALIZER;

static int fw_num(CFDictionaryRef d, CFStringRef k, int64_t *o) { CFNumberRef n = CFDictionaryGetValue(d, k); return n && CFNumberGetValue(n, kCFNumberSInt64Type, o); }
static fwin *fw_slot(uint32_t id, uint64_t now) {
    for (int i = 0; i < g_nfw; i++) if (g_fw[i]->id == id) return g_fw[i];
    if (g_nfw < NFW) { fwin *f = calloc(1, sizeof *f); f->magic = FW_MAGIC; f->id = id; return g_fw[g_nfw++] = f; }
    fwin *old = 0; for (int i = 0; i < g_nfw; i++) if (!g_fw[i]->live && g_fw[i]->gone && (!old || g_fw[i]->gone < old->gone)) old = g_fw[i];
    if (old) { memset(old->t, 0, sizeof old->t); old->id = id; old->gone = 0; }
    return old;
}
/* the window server's list, front to back; taken again when older than 100 ms (a window picker asks per mouse move) */
static void fw_snap(void) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    pthread_mutex_lock(&g_fwm);
    if (g_fwat && now - g_fwat < 100000000ull) { pthread_mutex_unlock(&g_fwm); return; }
    CFArrayRef a = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (!a) { pthread_mutex_unlock(&g_fwm); return; }   /* the window server did not answer: keep the last list */
    for (int i = 0; i < g_nfw; i++) g_fw[i]->live = 0;
    int me = getpid(); g_nfz = 0;
    for (CFIndex i = 0, n = CFArrayGetCount(a); i < n && g_nfz < NFW; i++) {
        CFDictionaryRef d = CFArrayGetValueAtIndex(a, i); int64_t layer = -1, pid = 0, id = 0; double alpha = 1;
        if (!fw_num(d, kCGWindowLayer, &layer) || layer != 0 || !fw_num(d, kCGWindowOwnerPID, &pid) || !fw_num(d, kCGWindowNumber, &id)) continue;
        CFNumberRef al = CFDictionaryGetValue(d, kCGWindowAlpha); if (al) CFNumberGetValue(al, kCFNumberDoubleType, &alpha);
        CGRect r; CFDictionaryRef b = CFDictionaryGetValue(d, kCGWindowBounds);
        if (alpha <= 0 || !b || !CGRectMakeWithDictionaryRepresentation(b, &r) || r.size.width < 1 || r.size.height < 1) continue;
        if (pid == me) { g_fz[g_nfz++] = (fzent){(uint32_t)id, 0}; continue; }
        fwin *f = fw_slot((uint32_t)id, now); if (!f) continue;
        f->pid = (int)pid; f->x = (int)r.origin.x; f->y = (int)r.origin.y; f->w = (int)r.size.width; f->h = (int)r.size.height; f->live = 1;
        CFStringRef s = CFDictionaryGetValue(d, kCGWindowName);   /* nil without Screen Recording permission */
        if (!s || !CFStringGetLength(s)) s = CFDictionaryGetValue(d, kCGWindowOwnerName);
        CFIndex k = s ? CFStringGetLength(s) : 0; if (k > 255) k = 255;
        if (k) CFStringGetCharacters(s, CFRangeMake(0, k), f->t); f->t[k] = 0;
        g_fz[g_nfz++] = (fzent){(uint32_t)id, f};
    }
    for (int i = 0; i < g_nfw; i++) if (!g_fw[i]->live && !g_fw[i]->gone) g_fw[i]->gone = now;
    CFRelease(a); g_fwat = now; pthread_mutex_unlock(&g_fwm);
}
static fwin *FWL(void *h) { fwin *f = FW(h); if (f) fw_snap(); return f && f->live ? f : 0; }   /* a foreign window still on screen */
/* what Windows reports for an ordinary top-level window: WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPSIBLINGS, WS_EX_WINDOWEDGE */
static int64_t fw_long(fwin *f, int i) { switch (i) { case -16: return 0x14cf0000; case -20: return 0x100; default: return 0; } }
static int fw_text(fwin *f, uint16_t *o, int n) { int k = 0; if (n <= 0) return 0; pthread_mutex_lock(&g_fwm); for (; f->t[k] && k < n - 1; k++) o[k] = f->t[k]; o[k] = 0; pthread_mutex_unlock(&g_fwm); return k; }
static int fw_textlen(fwin *f) { int k = 0; while (k < 255 && f->t[k]) k++; return k; }
static const char fw_class[] = "DaisyMacWindow";
/* the thread id a program sees for a foreign window: not one of this program's threads, stable per process */
static uint32_t fw_tid(fwin *f) { return 0x40000000u | ((uint32_t)f->pid << 2); }
static void fw_activate(fwin *f) {
    int pid = f->pid;
    on_main(^{ NSRunningApplication *a = [NSRunningApplication runningApplicationWithProcessIdentifier:pid]; [a activateWithOptions:NSApplicationActivateIgnoringOtherApps]; });
}
/* the frontmost foreign window at a point (Windows screen coordinates), or of a process */
static fwin *fw_at(int x, int y, int pid) {
    fw_snap(); fwin *r = 0; pthread_mutex_lock(&g_fwm);
    for (int i = 0; i < g_nfz && !r; i++) { fwin *f = g_fz[i].f; if (!f) continue;   /* ours: WindowFromPoint has already asked whether one of ours is on top there */
        if (pid >= 0 ? f->pid == pid : (x >= f->x && y >= f->y && x < f->x + f->w && y < f->y + f->h)) r = f; }
    pthread_mutex_unlock(&g_fwm); return r;
}
