/* The X11 layer (docs/LINUX.md section 6): an in-process Xlib, MIT-SHM, GLX, and the extensions a program asks about
   (RENDER, XInput2, RandR: answered "absent"), on the Mac (linux/lx_x11mac.m) instead of a server.

   The program's calls come through the bridge (tools/elf2mac.py BRIDGES libX11.so.6, libXext.so.6, libGL.so.1's glX
   functions, libXrender.so.1, libXi.so.6, libXrandr.so.2; linux/lx_bridge.c, host "self"). This file is compiled with
   Debian's own X11 headers from the kit: the structures a program reads through Xlib's macros (Display, Screen, Visual,
   XImage, XEvent, XFontStruct) are these, and LP64 lays them out the same on both sides.

   Drawables (windows and pixmaps) are pixel buffers here, 0x00RRGGBB, top row first; drawing is done in software,
   exactly (no smoothing), so XGetImage reads back what was drawn. A window's buffer is shown by an NSWindow whenever
   the program flushes (XFlush, XSync, or reading events). Events: the Mac's input, window changes, and the program's
   own XSendEvent go into one queue per display; a pipe holds a byte while the queue is not empty, so ConnectionNumber
   is a descriptor poll() and select() wake on (the layer's poll pumps the Mac's events while it waits on it). */
#include "lx_x11.h"
#include "lx_common.h"
#if !__has_include(<X11/Xlib.h>) && defined(LX_X11_REQUIRE)
#error "lx_x11.c: no X11 headers (X11/Xlib.h): the layer would compile to nothing (tests/linux/x11sel/run.sh fetches Debian's)"
#endif
#if __has_include(<X11/Xlib.h>)
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include <X11/extensions/XShm.h>
#include <GL/glx.h>
#include <xcb/xcb.h>
#include <xcb/xproto.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

uint64_t lx_bridge_stub(const char *name);         /* lx_bridge.c: a bridged function's guest address */
void *lx_guest_malloc(uint64_t n);                 /* lx_rt.c: the program's own malloc */

typedef struct { int len; Atom name, type; int format; unsigned long n; unsigned char *data; } prop;
typedef struct drawable {
    XID id; int is_window, mapped, x, y, w, h, depth, border;
    uint32_t *px;
    XID parent; long mask; unsigned long bg; int has_bg;
    mx_win *mac; int wm_delete;
    prop *props; int nprops;
    struct drawable *next;
} drawable;
/* a GC: Xlib's struct _XGC is private (Xlibint.h) and programs only hold the pointer */
typedef struct { void *ext_data; GContext gid; XGCValues v; int font_size; } xgc;
static xgc *xgcs[64];          /* XCB's GCs, named by id */

static Display *dpy0;
static Screen scr;
static Visual vis;
static Depth depth24;
static ScreenFormat formats[2];
static int pipefd[2] = {-1, -1};
static XEvent *queue; static int qhead, qn, qcap;
static unsigned long serial = 1;
static XID next_id = 0x400000;
static drawable *drawables;
static int hidden;
static int (*error_handler)(Display *, XErrorEvent *);

static Window focus_win;
static struct timespec t0;

static Time now_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (Time)((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000);
}
static drawable *find(XID id) { for (drawable *d = drawables; d; d = d->next) if (d->id == id) return d; return 0; }
static drawable *new_drawable(XID id, int w, int h, int win) {
    drawable *d = calloc(1, sizeof *d);
    d->id = id; d->w = w < 1 ? 1 : w; d->h = h < 1 ? 1 : h; d->depth = 24; d->is_window = win;
    d->px = calloc((size_t)d->w * d->h, 4);
    d->next = drawables; drawables = d;
    return d;
}

/* ---------------------------------------------------------------- the event queue */
/* Threads: AppKit is the main thread's (the lifted program's main thread is the process's), so only the main thread
   pumps the Mac's events (pump), and the window calls into lx_x11mac.m from another thread are sent to it. Another
   thread may wait for events (Qt's XCB reader thread sits in xcb_wait_for_event): the queue is under one recursive
   lock, and such a thread sleeps on a condition the main thread's pushes signal. The windows, properties and
   selections are changed by the main thread (the X calls Qt and GTK make from it, and the Mac's input, which arrives
   in pump) */
static pthread_mutex_t xq;
static pthread_cond_t xq_cv = PTHREAD_COND_INITIALIZER;
static pthread_once_t xq_once = PTHREAD_ONCE_INIT;
static void xq_init(void) { pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE); pthread_mutex_init(&xq, &a); }
static void QL(void) { pthread_once(&xq_once, xq_init); pthread_mutex_lock(&xq); }
static void QU(void) { pthread_mutex_unlock(&xq); }
static void wake(void) { if (qn == 1 && pipefd[1] >= 0) { char b = 1; (void)write(pipefd[1], &b, 1); } pthread_cond_broadcast(&xq_cv); }
static void drain_pipe(void) { if (!qn && pipefd[0] >= 0) { char b[64]; while (read(pipefd[0], b, sizeof b) > 0) {} } }
static void push_event(const XEvent *e) {
    QL();
    if (qn == qcap) {
        int nc = qcap ? qcap * 2 : 64; XEvent *q = malloc(sizeof *q * (size_t)nc);
        for (int k = 0; k < qn; k++) q[k] = queue[(qhead + k) % qcap];
        free(queue); queue = q; qcap = nc; qhead = 0;
    }
    queue[(qhead + qn) % qcap] = *e; qn++;
    if (dpy0) ((_XPrivDisplay)dpy0)->qlen = qn;
    wake(); QU();
}
static void pop_event(int k, XEvent *out) {
    QL();
    int at = (qhead + k) % qcap; *out = queue[at];
    for (int j = k; j > 0; j--) queue[(qhead + j) % qcap] = queue[(qhead + j - 1) % qcap];
    qhead = (qhead + 1) % qcap; qn--;
    if (dpy0) ((_XPrivDisplay)dpy0)->qlen = qn;
    drain_pipe(); QU();
}
/* the first event, if there is one (one step under the lock: another thread may take it between a look and a pop) */
static int take_first(XEvent *out) { QL(); int got = qn > 0; if (got) pop_event(0, out); QU(); return got; }
static void base_event(XEvent *e, int type, Window w) {
    memset(e, 0, sizeof *e); e->xany.type = type; e->xany.serial = serial; e->xany.display = dpy0; e->xany.window = w;
}
static int wants(drawable *d, long m) { return d && (d->mask & m); }
static void expose(drawable *d) {
    if (!wants(d, ExposureMask)) return;
    XEvent e; base_event(&e, Expose, d->id); e.xexpose.width = d->w; e.xexpose.height = d->h; push_event(&e);
}
static void present_all(void) {
    for (drawable *d = drawables; d; d = d->next)
        if (d->is_window && d->mapped && d->mac) mx_window_present(d->mac, d->px, d->w, d->h);
}
static void test_run(void);
static void pump(double s) {
    if (pthread_main_np()) { test_run(); present_all(); mx_pump(s); return; }
    /* another thread: the main thread pumps; this one waits (up to s) for an event it pushes */
    if (s > 0) {
        QL();
        if (!qn) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); long ns = t.tv_nsec + (long)(s * 1e9);
                   t.tv_sec += ns / 1000000000; t.tv_nsec = ns % 1000000000; pthread_cond_timedwait(&xq_cv, &xq, &t); }
        QU();
    }
}

/* input from the Mac (lx_x11mac.m) */
static unsigned button_state;
/* grabs (XGrabPointer, XGrabKeyboard and XCB's): while one is on, the device's events that the program's own windows
   would not take as their own go to the grab window, in its coordinates, by the grab's event mask - owner_events True:
   a window of the program that selected the event gets it as usual; False: the grab window gets everything. A popup
   menu grabs the pointer, so a click outside it reaches it and closes it */
static Window grab_ptr, grab_kbd; static int grab_ptr_owner, grab_kbd_owner; static long grab_ptr_mask;
static int grab_route(Window grab, int owner, long need, uint64_t *win, int *x, int *y) {
    if (!grab || *win == grab) return 0;
    drawable *src = find(*win), *g = find(grab);
    if (!g) return 0;
    if (owner && wants(src, need)) return 0;
    *x = (src ? src->x : 0) + *x - g->x; *y = (src ? src->y : 0) + *y - g->y; *win = grab;
    return 1;
}
void x11_key(uint64_t win, int press, unsigned keycode, unsigned state, int x, int y) {
    long need = press ? KeyPressMask : KeyReleaseMask;
    int grabbed = grab_route(grab_kbd, grab_kbd_owner, need, &win, &x, &y);
    drawable *d = find(win); if (!d || (!grabbed && !wants(d, need))) return;
    XEvent e; base_event(&e, press ? KeyPress : KeyRelease, win);
    e.xkey.root = scr.root; e.xkey.time = now_ms(); e.xkey.x = x; e.xkey.y = y; e.xkey.x_root = d->x + x; e.xkey.y_root = d->y + y;
    e.xkey.state = state; e.xkey.keycode = keycode; e.xkey.same_screen = True;
    push_event(&e);
}
void x11_button(uint64_t win, int press, unsigned button, unsigned state, int x, int y) {
    /* X's state is the one BEFORE the event: a press of button 1 does not have Button1Mask yet, its release has it. The
       Mac reports the buttons held after it, so the button's own bit is turned around; button_state follows the
       buttons actually down */
    unsigned bit = button >= 1 && button <= 5 ? (Button1Mask << (button - 1)) : 0;
    unsigned before = press ? (state & ~bit) : (state | bit);
    button_state = press ? (state | bit) : (state & ~bit);
    long need = press ? ButtonPressMask : ButtonReleaseMask;
    int grabbed = grab_route(grab_ptr, grab_ptr_owner, need, &win, &x, &y);
    drawable *d = find(win); if (!d || (grabbed ? !(grab_ptr_mask & need) : !wants(d, need))) return;
    XEvent e; base_event(&e, press ? ButtonPress : ButtonRelease, win);
    e.xbutton.root = scr.root; e.xbutton.time = now_ms(); e.xbutton.x = x; e.xbutton.y = y; e.xbutton.x_root = d->x + x;
    e.xbutton.y_root = d->y + y; e.xbutton.state = before; e.xbutton.button = button; e.xbutton.same_screen = True;
    push_event(&e);
}
void x11_motion(uint64_t win, unsigned state, int x, int y) {
    long need = PointerMotionMask | ((state & 0x700) ? ButtonMotionMask : 0);
    int grabbed = grab_route(grab_ptr, grab_ptr_owner, need, &win, &x, &y);
    drawable *d = find(win);
    if (!d || (grabbed ? !(grab_ptr_mask & need) : !wants(d, need))) return;
    XEvent e; base_event(&e, MotionNotify, win);
    e.xmotion.root = scr.root; e.xmotion.time = now_ms(); e.xmotion.x = x; e.xmotion.y = y; e.xmotion.x_root = d->x + x;
    e.xmotion.y_root = d->y + y; e.xmotion.state = state; e.xmotion.same_screen = True;
    push_event(&e);
}
void x11_crossing(uint64_t win, int enter, int x, int y) {
    drawable *d = find(win); if (!wants(d, enter ? EnterWindowMask : LeaveWindowMask)) return;
    XEvent e; base_event(&e, enter ? EnterNotify : LeaveNotify, win);
    e.xcrossing.root = scr.root; e.xcrossing.time = now_ms(); e.xcrossing.x = x; e.xcrossing.y = y; e.xcrossing.same_screen = True;
    e.xcrossing.focus = focus_win == win;
    push_event(&e);
}
void x11_focus(uint64_t win, int in) {
    if (in) focus_win = win;
    drawable *d = find(win); if (!wants(d, FocusChangeMask)) return;
    XEvent e; base_event(&e, in ? FocusIn : FocusOut, win); e.xfocus.mode = NotifyNormal; e.xfocus.detail = NotifyNonlinear;
    push_event(&e);
}
void x11_configure(uint64_t win, int x, int y, int w, int h) {
    drawable *d = find(win); if (!d) return;
    int grew = w != d->w || h != d->h;
    d->x = x; d->y = y;
    if (grew) {
        /* the buffer keeps what fits and the new area gets the background (X's bit gravity: NorthWest) */
        uint32_t *n = calloc((size_t)w * h, 4);
        for (int k = 0; k < w * h && d->has_bg; k++) n[k] = (uint32_t)d->bg;
        for (int r = 0; r < h && r < d->h; r++) memcpy(n + (size_t)r * w, d->px + (size_t)r * d->w, 4 * (size_t)(w < d->w ? w : d->w));
        free(d->px); d->px = n; d->w = w; d->h = h;
    }
    if (wants(d, StructureNotifyMask)) {
        XEvent e; base_event(&e, ConfigureNotify, win);
        e.xconfigure.event = win; e.xconfigure.x = x; e.xconfigure.y = y; e.xconfigure.width = w; e.xconfigure.height = h;
        push_event(&e);
    }
    if (grew) expose(d);
}
static Atom atom_of(const char *name, int create);
void x11_close(uint64_t win) {
    drawable *d = find(win);
    if (d && d->wm_delete) {
        /* the window manager's polite request, which the program answers by closing the window itself */
        XEvent e; base_event(&e, ClientMessage, win);
        e.xclient.message_type = atom_of("WM_PROTOCOLS", 1); e.xclient.format = 32;
        e.xclient.data.l[0] = (long)atom_of("WM_DELETE_WINDOW", 1); e.xclient.data.l[1] = (long)now_ms();
        push_event(&e);
        return;
    }
    fflush(0); _exit(0);   /* no WM_DELETE_WINDOW: the window manager would kill the client */
}

/* the layer's poll (lx_sys.c), when the program waits on the display's descriptor: the Mac's events are pumped while
   it waits, in slices, or nothing would ever arrive (they come through this thread's run loop, not a socket) */
int lx_x11_fd(void) { return dpy0 ? pipefd[0] : -1; }
int lx_x11_poll(struct pollfd *fds, int n, int timeout) {
    if (!pthread_main_np()) return poll(fds, (nfds_t)n, timeout);   /* the display's pipe wakes it: the main thread pumps */
    struct timespec s; clock_gettime(CLOCK_MONOTONIC, &s);
    for (;;) {
        pump(0);
        int r = poll(fds, (nfds_t)n, 0);
        if (r) return r;
        struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
        long el = (t.tv_sec - s.tv_sec) * 1000 + (t.tv_nsec - s.tv_nsec) / 1000000;
        if (timeout >= 0 && el >= timeout) return 0;
        long slice = timeout < 0 ? 10 : timeout - el < 10 ? timeout - el : 10;
        mx_pump(slice / 1000.0);
    }
}

/* ---------------------------------------------------------------- atoms */
static const char *const predefined[] = {0, "PRIMARY", "SECONDARY", "ARC", "ATOM", "BITMAP", "CARDINAL", "COLORMAP",
    "CURSOR", "CUT_BUFFER0", "CUT_BUFFER1", "CUT_BUFFER2", "CUT_BUFFER3", "CUT_BUFFER4", "CUT_BUFFER5", "CUT_BUFFER6",
    "CUT_BUFFER7", "DRAWABLE", "FONT", "INTEGER", "PIXMAP", "POINT", "RECTANGLE", "RESOURCE_MANAGER", "RGB_COLOR_MAP",
    "RGB_BEST_MAP", "RGB_BLUE_MAP", "RGB_DEFAULT_MAP", "RGB_GRAY_MAP", "RGB_GREEN_MAP", "RGB_RED_MAP", "STRING",
    "VISUALID", "WINDOW", "WM_COMMAND", "WM_HINTS", "WM_CLIENT_MACHINE", "WM_ICON_NAME", "WM_ICON_SIZE", "WM_NAME",
    "WM_NORMAL_HINTS", "WM_SIZE_HINTS", "WM_ZOOM_HINTS", "MIN_SPACE", "NORM_SPACE", "MAX_SPACE", "END_SPACE",
    "SUPERSCRIPT_X", "SUPERSCRIPT_Y", "SUBSCRIPT_X", "SUBSCRIPT_Y", "UNDERLINE_POSITION", "UNDERLINE_THICKNESS",
    "STRIKEOUT_ASCENT", "STRIKEOUT_DESCENT", "ITALIC_ANGLE", "X_HEIGHT", "QUAD_WIDTH", "WEIGHT", "POINT_SIZE",
    "RESOLUTION", "COPYRIGHT", "NOTICE", "FONT_NAME", "FAMILY_NAME", "FULL_NAME", "CAP_HEIGHT", "WM_CLASS",
    "WM_TRANSIENT_FOR"};
static char **atoms; static int natoms, catoms;
static Atom atom_of(const char *name, int create) {
    int np = (int)(sizeof predefined / sizeof *predefined);
    for (int k = 1; k < np; k++) if (!strcmp(predefined[k], name)) return (Atom)k;
    for (int k = 0; k < natoms; k++) if (!strcmp(atoms[k], name)) return (Atom)(np + k);
    if (!create) return None;
    if (natoms == catoms) { catoms = catoms ? catoms * 2 : 64; atoms = realloc(atoms, sizeof *atoms * (size_t)catoms); }
    atoms[natoms++] = strdup(name);
    return (Atom)(np + natoms - 1);
}
static const char *atom_name(Atom a) {
    int np = (int)(sizeof predefined / sizeof *predefined);
    if (a > 0 && (int)a < np) return predefined[a];
    if ((int)a >= np && (int)a < np + natoms) return atoms[a - (Atom)np];
    return 0;
}

/* ---------------------------------------------------------------- the display */
static int x_error_text(Display *d, int code, char *buf, int n) { (void)d; snprintf(buf, (size_t)n, "X error %d", code); return 0; }
static XID alloc_id(Display *d) { (void)d; return next_id++; }
#define MAC_CLIP_WIN 0x1ffffeu   /* the Mac's pasteboard as an X client and owner (selections, below) */
#define MAC_DND_WIN 0x1ffffdu    /* the Mac's side of a drop (XDND source) */
static void mac_event(Window w, const XEvent *e);
static void sel_window_gone(Window w);
static void fetch_piece(Atom pa);
static void incr_out_deleted(Window w, Atom pa);
static void test_start(void);
static Display *x_open(const char *name) {
    if (dpy0) return dpy0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    hidden = getenv("DAISY_X11_HIDDEN") != 0;
    int sw, sh, mmw, mmh; mx_init(hidden, &sw, &sh, &mmw, &mmh);
    if (pipe(pipefd)) return 0;
    for (int k = 0; k < 2; k++) { fcntl(pipefd[k], F_SETFL, O_NONBLOCK); fcntl(pipefd[k], F_SETFD, FD_CLOEXEC); }
    _XPrivDisplay p = calloc(1, 4096);          /* the public part, and room for the private part programs never read */
    p->fd = pipefd[0]; p->proto_major_version = 11; p->proto_minor_version = 0;
    p->vendor = "NullMoth DAISY"; p->release = 12101000; p->byte_order = LSBFirst; p->bitmap_unit = 32; p->bitmap_pad = 32;
    p->bitmap_bit_order = LSBFirst; p->nformats = 2; p->pixmap_format = formats;
    formats[0] = (ScreenFormat){0, 1, 1, 32}; formats[1] = (ScreenFormat){0, 24, 32, 32};
    p->display_name = strdup(name && *name ? name : ":0"); p->default_screen = 0; p->nscreens = 1; p->screens = &scr;
    p->min_keycode = 8; p->max_keycode = 255; p->max_request_size = 65535; p->resource_alloc = alloc_id;
    vis.visualid = 0x21; vis.class = TrueColor; vis.red_mask = 0xff0000; vis.green_mask = 0xff00; vis.blue_mask = 0xff;
    vis.bits_per_rgb = 8; vis.map_entries = 256;
    depth24.depth = 24; depth24.nvisuals = 1; depth24.visuals = &vis;
    scr.display = (Display *)p; scr.root = 0x100; scr.width = sw; scr.height = sh; scr.mwidth = mmw; scr.mheight = mmh;
    scr.ndepths = 1; scr.depths = &depth24; scr.root_depth = 24; scr.root_visual = &vis; scr.cmap = 0x20;
    scr.white_pixel = 0xffffff; scr.black_pixel = 0; scr.max_maps = 1; scr.min_maps = 1; scr.backing_store = NotUseful;
    scr.save_unders = False; scr.root_input_mask = 0;
    dpy0 = (Display *)p;
    xgc *g = calloc(1, sizeof *g); g->v.foreground = 0; g->v.background = 0xffffff; g->v.line_width = 0; g->font_size = 12;
    scr.default_gc = (GC)g;
    drawable *root = new_drawable(scr.root, 1, 1, 1); root->w = sw; root->h = sh; root->mapped = 1;
    new_drawable(MAC_CLIP_WIN, 1, 1, 1);   /* the Mac's pasteboard as a client: it asks the program for its copy (below) */
    new_drawable(MAC_DND_WIN, 1, 1, 1);
    test_start();
    return dpy0;
}

/* ---------------------------------------------------------------- drawing (software, exact) */
static inline void plot(drawable *d, int x, int y, uint32_t c) { if (x >= 0 && y >= 0 && x < d->w && y < d->h) d->px[(size_t)y * d->w + x] = c; }
static void fill(drawable *d, int x, int y, int w, int h, uint32_t c) {
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y, x1 = x + w > d->w ? d->w : x + w, y1 = y + h > d->h ? d->h : y + h;
    for (int r = y0; r < y1; r++) for (int k = x0; k < x1; k++) d->px[(size_t)r * d->w + k] = c;
}
static void line(drawable *d, int x0, int y0, int x1, int y1, uint32_t c, int lw) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1, dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1, err = dx + dy;
    int half = lw > 1 ? lw / 2 : 0;
    for (;;) {
        if (half) fill(d, x0 - half, y0 - half, lw, lw, c); else plot(d, x0, y0, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}
static void arc(drawable *d, int x, int y, unsigned w, unsigned h, int a1, int a2, uint32_t c, int filled) {
    /* angles in 64ths of a degree, counter-clockwise from three o'clock, as X has them */
    double cx = x + w / 2.0, cy = y + h / 2.0, rx = w / 2.0, ry = h / 2.0;
    if (filled) {
        for (int r = y; r < y + (int)h; r++) for (int k = x; k < x + (int)w; k++) {
            double u = (k + 0.5 - cx) / rx, v = (r + 0.5 - cy) / ry;
            if (u * u + v * v > 1) continue;
            if (a2 < 360 * 64 && a2 > -360 * 64) {
                double ang = atan2(-v, u) * 180 / 3.14159265358979 * 64; if (ang < 0) ang += 360 * 64;
                double lo = a1, hi = a1 + a2; if (hi < lo) { double t = lo; lo = hi; hi = t; }
                while (lo < 0) { lo += 360 * 64; hi += 360 * 64; }
                if (!((ang >= lo && ang <= hi) || (ang + 360 * 64 >= lo && ang + 360 * 64 <= hi))) continue;
            }
            plot(d, k, r, c);
        }
        return;
    }
    int steps = (int)(w + h) * 4 + 8;
    for (int s = 0; s <= steps; s++) {
        double t = (a1 + (double)a2 * s / steps) / 64.0 * 3.14159265358979 / 180;
        plot(d, (int)lround(cx + rx * cos(t)), (int)lround(cy - ry * sin(t)), c);
    }
}
static void polygon(drawable *d, XPoint *p, int n, int mode, uint32_t c) {
    int ymin = 1 << 30, ymax = -(1 << 30), cx = 0, cy = 0;
    XPoint *q = malloc(sizeof *q * (size_t)n);
    for (int k = 0; k < n; k++) {
        q[k] = p[k];
        if (mode == CoordModePrevious && k) { q[k].x += q[k - 1].x; q[k].y += q[k - 1].y; }
        if (q[k].y < ymin) ymin = q[k].y; if (q[k].y > ymax) ymax = q[k].y;
    }
    (void)cx; (void)cy;
    int *xs = malloc(sizeof(int) * (size_t)n);
    for (int y = ymin; y <= ymax; y++) {
        int m = 0; double sy = y + 0.5;
        for (int k = 0; k < n; k++) {
            XPoint a = q[k], b = q[(k + 1) % n];
            if ((a.y <= sy && b.y > sy) || (b.y <= sy && a.y > sy)) xs[m++] = (int)lround(a.x + (sy - a.y) * (b.x - a.x) / (double)(b.y - a.y));
        }
        for (int i = 1; i < m; i++) for (int j = i; j > 0 && xs[j - 1] > xs[j]; j--) { int t = xs[j]; xs[j] = xs[j - 1]; xs[j - 1] = t; }
        for (int i = 0; i + 1 < m; i += 2) fill(d, xs[i], y, xs[i + 1] - xs[i], 1, c);
    }
    free(xs); free(q);
}
#define D_(dr) drawable *dd = find(dr); if (!dd) return BadDrawable
#define G_(gc) xgc *g = (xgc *)(gc); uint32_t fg = (uint32_t)g->v.foreground & 0xffffff

/* ---------------------------------------------------------------- core fonts (the Mac's fixed-pitch font) */
static XFontStruct *font_struct(Font fid, int size) {
    int asc, desc, adv; mx_font_metrics(size, &asc, &desc, &adv);
    XFontStruct *f = calloc(1, sizeof *f);
    f->fid = fid; f->direction = FontLeftToRight; f->min_char_or_byte2 = 32; f->max_char_or_byte2 = 255;
    f->default_char = ' '; f->all_chars_exist = True; f->ascent = asc; f->descent = desc;
    f->min_bounds.width = f->max_bounds.width = (short)adv; f->min_bounds.ascent = f->max_bounds.ascent = (short)asc;
    f->min_bounds.descent = f->max_bounds.descent = (short)desc; f->max_bounds.rbearing = (short)adv;
    return f;
}
static int size_from_name(const char *n) {
    /* "fixed" is 13 pixels; an XLFD names its pixel size in the seventh field (-misc-fixed-medium-r-normal--13-...) */
    int dashes = 0;
    for (const char *p = n; p && *p; p++) if (*p == '-' && ++dashes == 7) { int v = atoi(p + 1); if (v > 4) return v; break; }
    return 13;
}

/* ---------------------------------------------------------------- images */
static int img_destroy(XImage *i) { if (i->obdata == (XPointer)1) free(i->data); free(i); return 1; }
static unsigned long img_get(XImage *i, int x, int y) { return ((uint32_t *)(i->data + (size_t)y * i->bytes_per_line))[x] & 0xffffff; }
static int img_put(XImage *i, int x, int y, unsigned long v) { ((uint32_t *)(i->data + (size_t)y * i->bytes_per_line))[x] = (uint32_t)v; return 1; }
static XImage *img_new(int w, int h, char *data, int owns);
static XImage *img_sub(XImage *i, int x, int y, unsigned w, unsigned h) {
    XImage *o = img_new((int)w, (int)h, calloc((size_t)w * h, 4), 1);
    for (unsigned r = 0; r < h; r++) memcpy(o->data + (size_t)r * o->bytes_per_line, i->data + (size_t)(y + r) * i->bytes_per_line + 4 * x, 4 * w);
    return o;
}
static int img_add(XImage *i, long v) { for (int y = 0; y < i->height; y++) for (int x = 0; x < i->width; x++) img_put(i, x, y, img_get(i, x, y) + (unsigned long)v); return 1; }
/* the function pointers in an XImage are called by the program through Xlib's macros (XDestroyImage, XGetPixel...):
   they must be guest code, so they are the bridge stubs of lx_XDestroyImage and its kind, which land in the
   functions above */
static void img_funcs(XImage *i) {
    i->f.destroy_image = (int (*)(XImage *))(uintptr_t)lx_bridge_stub("lx_XDestroyImage");
    i->f.get_pixel = (unsigned long (*)(XImage *, int, int))(uintptr_t)lx_bridge_stub("lx_XGetPixel");
    i->f.put_pixel = (int (*)(XImage *, int, int, unsigned long))(uintptr_t)lx_bridge_stub("lx_XPutPixel");
    i->f.sub_image = (XImage *(*)(XImage *, int, int, unsigned, unsigned))(uintptr_t)lx_bridge_stub("lx_XSubImage");
    i->f.add_pixel = (int (*)(XImage *, long))(uintptr_t)lx_bridge_stub("lx_XAddPixel");
}
static XImage *img_new(int w, int h, char *data, int owns) {
    XImage *i = calloc(1, sizeof *i);
    i->width = w; i->height = h; i->format = ZPixmap; i->data = data; i->byte_order = LSBFirst; i->bitmap_unit = 32;
    i->bitmap_bit_order = LSBFirst; i->bitmap_pad = 32; i->depth = 24; i->bytes_per_line = w * 4; i->bits_per_pixel = 32;
    i->red_mask = 0xff0000; i->green_mask = 0xff00; i->blue_mask = 0xff; i->obdata = owns ? (XPointer)1 : 0;
    img_funcs(i);
    return i;
}
static XImage *x_create_image(Display *d, Visual *v, unsigned depth, int format, int offset, char *data, unsigned w, unsigned h, int pad, int bpl) {
    (void)d; (void)v; (void)depth; (void)offset; (void)pad;
    XImage *i = img_new((int)w, (int)h, data, 0); i->format = format;
    if (bpl) i->bytes_per_line = bpl;
    return i;
}
static int x_init_image(XImage *i) { img_funcs(i); if (!i->bytes_per_line) i->bytes_per_line = i->width * 4; return 1; }
static void put_image(drawable *dd, XImage *im, int sx, int sy, int dx, int dy, unsigned w, unsigned h) {
    if (!im || !im->data || im->bits_per_pixel != 32) return;
    for (unsigned r = 0; r < h; r++) for (unsigned k = 0; k < w; k++) {
        uint32_t v = ((uint32_t *)(im->data + (size_t)(sy + (int)r) * im->bytes_per_line))[sx + (int)k];
        plot(dd, dx + (int)k, dy + (int)r, v & 0xffffff);
    }
}

/* ---------------------------------------------------------------- the Xlib functions */
static int x_close(Display *d) { (void)d; return 0; }
static Window x_root(Display *d, int s) { (void)d; (void)s; return scr.root; }
static Window x_default_root(Display *d) { (void)d; return scr.root; }
static int x_default_screen(Display *d) { (void)d; return 0; }
static Screen *x_screen_of(Display *d, int s) { (void)d; (void)s; return &scr; }
static Screen *x_default_screen_of(Display *d) { (void)d; return &scr; }
static Visual *x_default_visual(Display *d, int s) { (void)d; (void)s; return &vis; }
static int x_default_depth(Display *d, int s) { (void)d; (void)s; return 24; }
static Colormap x_default_cmap(Display *d, int s) { (void)d; (void)s; return scr.cmap; }
static unsigned long x_black(Display *d, int s) { (void)d; (void)s; return 0; }
static unsigned long x_white(Display *d, int s) { (void)d; (void)s; return 0xffffff; }
static int x_dw(Display *d, int s) { (void)d; (void)s; return scr.width; }
static int x_dh(Display *d, int s) { (void)d; (void)s; return scr.height; }
static int x_dwmm(Display *d, int s) { (void)d; (void)s; return scr.mwidth; }
static int x_dhmm(Display *d, int s) { (void)d; (void)s; return scr.mheight; }
static int x_conn(Display *d) { (void)d; return pipefd[0]; }
static GC x_default_gc(Display *d, int s) { (void)d; (void)s; return scr.default_gc; }
static int x_free(void *p) { free(p); return 1; }
static int x_flush(Display *d) { (void)d; pump(0); return 1; }
static int x_sync(Display *d, Bool discard) { (void)d; pump(0); if (discard) { while (qn) { XEvent e; pop_event(0, &e); } } return 1; }
static int x_pending(Display *d) { (void)d; pump(0); return qn; }
static int x_events_queued(Display *d, int mode) { (void)d; if (mode != QueuedAlready) pump(0); return qn; }
static int x_next_event(Display *d, XEvent *e) {
    (void)d;
    while (!take_first(e)) pump(0.05);
    serial++;
    return 0;
}
static int x_peek_event(Display *d, XEvent *e) {
    (void)d;
    for (;;) { QL(); if (qn) { *e = queue[qhead]; QU(); return 0; } QU(); pump(0.05); }
}
/* XPutBackEvent: the event goes in front of the others */
static int x_put_back(Display *d, XEvent *e) {
    (void)d; QL();
    push_event(e);                                   /* (grows the ring when full, and wakes) */
    XEvent t = queue[(qhead + qn - 1) % qcap];       /* now move it from the back to the front */
    for (int k = qn - 1; k > 0; k--) queue[(qhead + k) % qcap] = queue[(qhead + k - 1) % qcap];
    queue[qhead] = t; QU();
    return 0;
}
typedef int (*pred_t)(Display *, XEvent *, XPointer);
static int match(int k, Window w, long mask, int type) {
    XEvent *e = &queue[(qhead + k) % qcap];
    static const struct { int t; long m; } tm[] = {{KeyPress, KeyPressMask}, {KeyRelease, KeyReleaseMask}, {ButtonPress, ButtonPressMask},
        {ButtonRelease, ButtonReleaseMask}, {MotionNotify, PointerMotionMask | ButtonMotionMask}, {EnterNotify, EnterWindowMask},
        {LeaveNotify, LeaveWindowMask}, {FocusIn, FocusChangeMask}, {FocusOut, FocusChangeMask}, {Expose, ExposureMask},
        {ConfigureNotify, StructureNotifyMask}, {MapNotify, StructureNotifyMask}, {UnmapNotify, StructureNotifyMask},
        {DestroyNotify, StructureNotifyMask}, {PropertyNotify, PropertyChangeMask}};
    if (w && e->xany.window != w) return 0;
    if (type && e->type != type) return 0;
    if (mask) { int ok = 0; for (unsigned j = 0; j < sizeof tm / sizeof *tm; j++) if (tm[j].t == e->type && (tm[j].m & mask)) ok = 1; if (!ok) return 0; }
    return 1;
}
static Bool check_take(Window w, long mask, int type, XEvent *out) {
    pump(0);
    QL();
    for (int k = 0; k < qn; k++) if (match(k, w, mask, type)) { pop_event(k, out); QU(); return True; }
    QU(); return False;
}
static Bool x_check_window_event(Display *d, Window w, long m, XEvent *e) { (void)d; return check_take(w, m, 0, e); }
static Bool x_check_mask_event(Display *d, long m, XEvent *e) { (void)d; return check_take(0, m, 0, e); }
static Bool x_check_typed_event(Display *d, int t, XEvent *e) { (void)d; return check_take(0, 0, t, e); }
static Bool x_check_typed_window_event(Display *d, Window w, int t, XEvent *e) { (void)d; return check_take(w, 0, t, e); }
static int x_window_event(Display *d, Window w, long m, XEvent *e) { (void)d; while (!check_take(w, m, 0, e)) pump(0.05); return 0; }
static int x_mask_event(Display *d, long m, XEvent *e) { (void)d; while (!check_take(0, m, 0, e)) pump(0.05); return 0; }
static Bool x_check_if_event(Display *d, XEvent *e, pred_t p, XPointer arg) {
    pump(0);
    QL();
    for (int k = 0; k < qn; k++) if (p(d, &queue[(qhead + k) % qcap], arg)) { pop_event(k, e); QU(); return True; }
    QU(); return False;
}
static int x_if_event(Display *d, XEvent *e, pred_t p, XPointer arg) { while (!x_check_if_event(d, e, p, arg)) pump(0.05); return 0; }
static int x_select_input(Display *d, Window w, long m) { (void)d; drawable *dd = find(w); if (dd) dd->mask = m; return 1; }
/* the window-manager messages (EWMH 1.5) a program sends to the root window, answered by the Mac's window: _NET_WM_STATE
   (full screen, maximized, hidden: added, removed or toggled; the window's _NET_WM_STATE property kept to match),
   _NET_WM_MOVERESIZE's move (the Mac drags the window with the mouse; its eight resize edges have no Mac call and are
   left to the window's own edges), _NET_ACTIVE_WINDOW, and WM_CHANGE_STATE to iconic (ICCCM 4.1.4) */
static prop *find_prop(drawable *d, Atom a);
static int x_change_property(Display *dp, Window w, Atom name, Atom type, int format, int mode, const unsigned char *data, int n);
static drawable *top_of(Window w) {
    drawable *d = find(w);
    while (d && !d->mac && d->parent && d->parent != scr.root) d = find(d->parent);
    return d && d->mac ? d : 0;
}
static int wm_state_has(drawable *d, Atom a) {
    prop *p = find_prop(d, atom_of("_NET_WM_STATE", 1));
    for (unsigned long k = 0; p && p->format == 32 && k < p->n; k++) if ((Atom)((long *)p->data)[k] == a) return 1;
    return 0;
}
static void wm_state_set(drawable *d, Atom a, int on) {
    prop *p = find_prop(d, atom_of("_NET_WM_STATE", 1)); long l[16]; int n = 0;
    for (unsigned long k = 0; p && p->format == 32 && k < p->n && n < 15; k++) if ((Atom)((long *)p->data)[k] != a) l[n++] = ((long *)p->data)[k];
    if (on) l[n++] = (long)a;
    x_change_property(dpy0, d->id, atom_of("_NET_WM_STATE", 1), XA_ATOM, 32, PropModeReplace, (unsigned char *)l, n);
}
static int wm_message(const XEvent *ev) {
    Atom m = ev->xclient.message_type; drawable *d = top_of(ev->xclient.window);
    if (m == atom_of("_NET_WM_STATE", 1)) {
        if (!d) return 1;
        long act = ev->xclient.data.l[0];
        for (int k = 1; k <= 2; k++) {
            Atom a = (Atom)ev->xclient.data.l[k]; if (!a) continue;
            int on = act == 1 ? 1 : act == 0 ? 0 : !wm_state_has(d, a);
            if (a == atom_of("_NET_WM_STATE_FULLSCREEN", 1)) mx_window_fullscreen(d->mac, on);
            else if (a == atom_of("_NET_WM_STATE_MAXIMIZED_VERT", 1) || a == atom_of("_NET_WM_STATE_MAXIMIZED_HORZ", 1)) mx_window_zoom(d->mac, on);
            else if (a == atom_of("_NET_WM_STATE_HIDDEN", 1)) { if (on) mx_window_minimize(d->mac); }
            else continue;
            wm_state_set(d, a, on);
        }
        return 1;
    }
    if (m == atom_of("_NET_WM_MOVERESIZE", 1)) { if (d && ev->xclient.data.l[2] == 8) mx_window_drag(d->mac); return 1; }   /* 8: _NET_WM_MOVERESIZE_MOVE */
    if (m == atom_of("_NET_ACTIVE_WINDOW", 1)) { if (d) mx_window_show(d->mac, 1); return 1; }
    if (m == atom_of("WM_CHANGE_STATE", 1)) { if (d && ev->xclient.data.l[0] == IconicState) mx_window_minimize(d->mac); return 1; }
    return 0;
}
static Status x_send_event(Display *d, Window w, Bool prop_, long mask, XEvent *ev) {
    (void)d; (void)prop_;
    if (w == MAC_CLIP_WIN || w == MAC_DND_WIN) { mac_event(w, ev); return 1; }   /* to the Mac's side: answered there */
    if (w == scr.root && ev->type == ClientMessage && wm_message(ev)) return 1;   /* to the window manager: the Mac's */
    drawable *dd = find(w == PointerWindow || w == InputFocus ? focus_win : w);
    if (mask && dd && !(dd->mask & mask) && w != scr.root) return 1;   /* nobody selected it: sent, not delivered */
    XEvent e = *ev; e.xany.send_event = True; e.xany.serial = serial; e.xany.display = dpy0;
    push_event(&e);
    return 1;
}
static void *x_set_error_handler(void *h) { void *o = (void *)error_handler; error_handler = h; return o; }
static void *x_set_io_error_handler(void *h) { (void)h; return 0; }
static Status x_init_threads(void) { return 1; }
static void x_nothing(void) {}
static int x_ok(void) { return 1; }
static int x_zero(void) { return 0; }
static void *x_synchronize(Display *d, Bool on) { (void)d; (void)on; return 0; }

/* windows */
static Window create_window_id(XID id, Window parent, int x, int y, unsigned w, unsigned h, unsigned bw, unsigned long bg, int has_bg, long mask) {
    drawable *d = new_drawable(id, (int)w, (int)h, 1);
    d->parent = parent; d->x = x; d->y = y; d->border = (int)bw; d->bg = bg; d->has_bg = has_bg; d->mask = mask;
    if (has_bg) for (int k = 0; k < d->w * d->h; k++) d->px[k] = (uint32_t)bg;
    /* children of the root are Mac windows; deeper ones draw into their top-level's pixels (not carried yet: they
       keep their own buffer, shown only through XCopyArea) */
    if (parent == scr.root) { d->mac = mx_window_new(id, x, y, d->w, d->h); mx_window_title(d->mac, ""); }
    return id;
}
static Window create_window(Window parent, int x, int y, unsigned w, unsigned h, unsigned bw, unsigned long bg, int has_bg, long mask) {
    return create_window_id(next_id++, parent, x, y, w, h, bw, bg, has_bg, mask);
}
static Window x_create_simple_window(Display *dp, Window parent, int x, int y, unsigned w, unsigned h, unsigned bw, unsigned long border, unsigned long bg) {
    (void)dp; (void)border; return create_window(parent, x, y, w, h, bw, bg, 1, 0);
}
static Window x_create_window(Display *dp, Window parent, int x, int y, unsigned w, unsigned h, unsigned bw, int depth, unsigned cls,
                              Visual *v, unsigned long vm, XSetWindowAttributes *a) {
    (void)dp; (void)depth; (void)cls; (void)v;
    return create_window(parent, x, y, w, h, bw, a && (vm & CWBackPixel) ? a->background_pixel : 0, a && (vm & CWBackPixel),
                         a && (vm & CWEventMask) ? a->event_mask : 0);
}
static int x_change_window_attributes(Display *dp, Window w, unsigned long vm, XSetWindowAttributes *a) {
    (void)dp; drawable *d = find(w); if (!d || !a) return 1;
    if (vm & CWEventMask) d->mask = a->event_mask;
    if (vm & CWBackPixel) { d->bg = a->background_pixel; d->has_bg = 1; }
    return 1;
}
static int x_set_window_background(Display *dp, Window w, unsigned long p) { (void)dp; drawable *d = find(w); if (d) { d->bg = p; d->has_bg = 1; } return 1; }
static int x_map(Display *dp, Window w) {
    (void)dp; drawable *d = find(w); if (!d || d->mapped) return 1;
    d->mapped = 1;
    if (d->mac) { mx_window_present(d->mac, d->px, d->w, d->h); mx_window_show(d->mac, 1); }
    if (wants(d, StructureNotifyMask)) { XEvent e; base_event(&e, MapNotify, w); e.xmap.event = w; push_event(&e); }
    expose(d);
    return 1;
}
static int x_unmap(Display *dp, Window w) {
    (void)dp; drawable *d = find(w); if (!d || !d->mapped) return 1;
    d->mapped = 0; if (d->mac) mx_window_show(d->mac, 0);
    if (wants(d, StructureNotifyMask)) { XEvent e; base_event(&e, UnmapNotify, w); e.xunmap.event = w; push_event(&e); }
    return 1;
}
static void free_props(drawable *d) { for (int k = 0; k < d->nprops; k++) free(d->props[k].data); free(d->props); d->props = 0; d->nprops = 0; }
static int x_destroy_window(Display *dp, Window w) {
    /* the children first, each told (X destroys the subtree bottom-up), then this one: UnmapNotify if it was mapped,
       DestroyNotify to itself and to a parent listening for its substructure; focus and grabs on it end */
    for (;;) {
        Window child = 0;
        for (drawable *c = drawables; c; c = c->next) if (c->parent == w && c->id != w && c->is_window) { child = c->id; break; }
        if (!child) break;
        x_destroy_window(dp, child);
    }
    drawable *self = find(w), *par = self ? find(self->parent) : 0;
    if (self && self->mapped) {
        if (wants(self, StructureNotifyMask)) { XEvent e; base_event(&e, UnmapNotify, w); e.xunmap.event = w; e.xunmap.window = w; push_event(&e); }
        if (wants(par, SubstructureNotifyMask)) { XEvent e; base_event(&e, UnmapNotify, par->id); e.xunmap.event = par->id; e.xunmap.window = w; push_event(&e); }
    }
    if (wants(par, SubstructureNotifyMask)) { XEvent e; base_event(&e, DestroyNotify, par->id); e.xdestroywindow.event = par->id; e.xdestroywindow.window = w; push_event(&e); }
    if (focus_win == w) focus_win = 0;
    if (grab_ptr == w) grab_ptr = 0;
    if (grab_kbd == w) grab_kbd = 0;
    for (drawable **pp = &drawables; *pp; pp = &(*pp)->next) if ((*pp)->id == w) {
        drawable *d = *pp; *pp = d->next;
        if (wants(d, StructureNotifyMask)) { XEvent e; base_event(&e, DestroyNotify, w); e.xdestroywindow.event = w; e.xdestroywindow.window = w; push_event(&e); }
        if (d->mac) mx_window_destroy(d->mac);
        free_props(d); free(d->px); free(d);
        sel_window_gone(w);
        break;
    }
    return 1;
}
static void move_resize(drawable *d, int x, int y, int w, int h) {
    if (d->mac) mx_window_frame(d->mac, x, y, w, h);
    x11_configure(d->id, x, y, w, h);
}
static int x_move_resize(Display *dp, Window w, int x, int y, unsigned wd, unsigned h) { (void)dp; drawable *d = find(w); if (d) move_resize(d, x, y, (int)wd, (int)h); return 1; }
static int x_resize(Display *dp, Window w, unsigned wd, unsigned h) { (void)dp; drawable *d = find(w); if (d) move_resize(d, d->x, d->y, (int)wd, (int)h); return 1; }
static int x_move(Display *dp, Window w, int x, int y) { (void)dp; drawable *d = find(w); if (d) move_resize(d, x, y, d->w, d->h); return 1; }
static int x_configure_window(Display *dp, Window w, unsigned m, XWindowChanges *c) {
    (void)dp; drawable *d = find(w); if (!d || !c) return 1;
    move_resize(d, m & CWX ? c->x : d->x, m & CWY ? c->y : d->y, m & CWWidth ? c->width : d->w, m & CWHeight ? c->height : d->h);
    return 1;
}
static Status x_get_geometry(Display *dp, Drawable dr, Window *root, int *x, int *y, unsigned *w, unsigned *h, unsigned *bw, unsigned *depth) {
    (void)dp; drawable *d = find(dr); if (!d) return 0;
    if (root) *root = scr.root; if (x) *x = d->x; if (y) *y = d->y; if (w) *w = (unsigned)d->w; if (h) *h = (unsigned)d->h;
    if (bw) *bw = (unsigned)d->border; if (depth) *depth = (unsigned)d->depth;
    return 1;
}
static Status x_get_window_attributes(Display *dp, Window w, XWindowAttributes *a) {
    (void)dp; drawable *d = find(w); if (!d || !a) return 0;
    memset(a, 0, sizeof *a);
    a->x = d->x; a->y = d->y; a->width = d->w; a->height = d->h; a->border_width = d->border; a->depth = 24; a->visual = &vis;
    a->root = scr.root; a->class = InputOutput; a->colormap = scr.cmap; a->map_state = d->mapped ? IsViewable : IsUnmapped;
    a->your_event_mask = d->mask; a->all_event_masks = d->mask; a->screen = &scr;
    return 1;
}
static int x_clear_area(Display *dp, Window w, int x, int y, unsigned wd, unsigned h, Bool exp) {
    (void)dp; drawable *d = find(w); if (!d) return 1;
    if (!wd) wd = (unsigned)(d->w - x); if (!h) h = (unsigned)(d->h - y);
    if (d->has_bg) fill(d, x, y, (int)wd, (int)h, (uint32_t)d->bg);
    if (exp && wants(d, ExposureMask)) { XEvent e; base_event(&e, Expose, w); e.xexpose.x = x; e.xexpose.y = y; e.xexpose.width = (int)wd; e.xexpose.height = (int)h; push_event(&e); }
    return 1;
}
static int x_clear_window(Display *dp, Window w) { return x_clear_area(dp, w, 0, 0, 0, 0, False); }
static int x_raise(Display *dp, Window w) { (void)dp; drawable *d = find(w); if (d && d->mac && d->mapped) mx_window_show(d->mac, 1); return 1; }
static int x_map_raised(Display *dp, Window w) { x_map(dp, w); return x_raise(dp, w); }
static Status x_query_tree(Display *dp, Window w, Window *root, Window *parent, Window **kids, unsigned *n) {
    (void)dp; drawable *d = find(w);
    *root = scr.root; *parent = d ? d->parent : 0; *n = 0; *kids = 0;
    for (drawable *c = drawables; c; c = c->next) if (c->is_window && c->parent == w) { *kids = realloc(*kids, sizeof **kids * (*n + 1)); (*kids)[(*n)++] = c->id; }
    return 1;
}
static Bool x_translate(Display *dp, Window src, Window dst, int x, int y, int *dx, int *dy, Window *child) {
    (void)dp; drawable *s = find(src), *d = find(dst);
    int ax = x + (s && src != scr.root ? s->x : 0), ay = y + (s && src != scr.root ? s->y : 0);
    *dx = ax - (d && dst != scr.root ? d->x : 0); *dy = ay - (d && dst != scr.root ? d->y : 0); if (child) *child = None;
    return True;
}
static Bool x_query_pointer(Display *dp, Window w, Window *root, Window *child, int *rx, int *ry, int *wx, int *wy, unsigned *mask) {
    (void)dp; (void)w; *root = scr.root; *child = None; *rx = *ry = *wx = *wy = 0; *mask = button_state; return True;
}
static int x_set_input_focus(Display *dp, Window w, int rt, Time t) { (void)dp; (void)rt; (void)t; focus_win = w; return 1; }
static int x_get_input_focus(Display *dp, Window *w, int *rt) { (void)dp; *w = focus_win ? focus_win : PointerRoot; *rt = RevertToParent; return 1; }

/* properties */
static prop *find_prop(drawable *d, Atom a) { for (int k = 0; k < d->nprops; k++) if (d->props[k].name == a) return &d->props[k]; return 0; }
static void title_from(drawable *d, Atom a) {
    if (!d->mac || (a != XA_WM_NAME && a != atom_of("_NET_WM_NAME", 1))) return;
    prop *p = find_prop(d, atom_of("_NET_WM_NAME", 1)); if (!p) p = find_prop(d, XA_WM_NAME);
    if (p) mx_window_title(d->mac, (const char *)p->data);
}
static int x_change_property(Display *dp, Window w, Atom name, Atom type, int format, int mode, const unsigned char *data, int n) {
    (void)dp; drawable *d = find(w); if (!d) return 1;
    size_t el = format == 32 ? sizeof(long) : (size_t)format / 8, add = el * (size_t)n;
    prop *p = find_prop(d, name);
    if (!p) { d->props = realloc(d->props, sizeof *p * (size_t)(d->nprops + 1)); p = &d->props[d->nprops++]; memset(p, 0, sizeof *p); p->name = name; mode = PropModeReplace; }
    size_t old = p->n * (p->format == 32 ? sizeof(long) : (size_t)p->format / 8);
    unsigned char *nd = malloc(old + add + 1);
    if (mode == PropModeAppend) { memcpy(nd, p->data, old); memcpy(nd + old, data, add); p->n += (unsigned long)n; }
    else if (mode == PropModePrepend) { memcpy(nd, data, add); memcpy(nd + add, p->data, old); p->n += (unsigned long)n; }
    else { memcpy(nd, data, add); p->n = (unsigned long)n; }
    nd[(mode == PropModeReplace ? 0 : old) + add] = 0;
    free(p->data); p->data = nd; p->type = type; p->format = format;
    title_from(d, name);
    if (name == atom_of("WM_PROTOCOLS", 1)) for (unsigned long k = 0; k < p->n; k++) if (((long *)p->data)[k] == (long)atom_of("WM_DELETE_WINDOW", 1)) d->wm_delete = 1;
    if (wants(d, PropertyChangeMask)) { XEvent e; base_event(&e, PropertyNotify, w); e.xproperty.atom = name; e.xproperty.time = now_ms(); e.xproperty.state = PropertyNewValue; push_event(&e); }
    if (w == MAC_CLIP_WIN) fetch_piece(name);   /* an owner's INCR piece to the Mac's side */
    return 1;
}
static int x_delete_property(Display *dp, Window w, Atom name);
static int x_get_window_property(Display *dp, Window w, Atom name, long off, long len, Bool del, Atom req, Atom *type, int *format,
                                 unsigned long *n, unsigned long *after, unsigned char **ret) {
    (void)dp; drawable *d = find(w); prop *p = d ? find_prop(d, name) : 0;
    *ret = 0; *n = 0; *after = 0;
    if (!p) { *type = None; *format = 0; return Success; }
    *type = p->type; *format = p->format;
    if (req != AnyPropertyType && req != p->type) { *after = p->n; return Success; }
    size_t el = p->format == 32 ? sizeof(long) : (size_t)p->format / 8, unit = p->format == 32 ? 1 : 4 / el;
    unsigned long start = (unsigned long)off * unit, cnt = (unsigned long)len * unit;
    if (start > p->n) start = p->n;
    if (cnt > p->n - start) cnt = p->n - start;
    *ret = malloc(cnt * el + 1); memcpy(*ret, p->data + start * el, cnt * el); (*ret)[cnt * el] = 0;
    *n = cnt; *after = (p->n - start - cnt) * (p->format == 32 ? 4 : el);
    if (del && !*after) x_delete_property(dp, w, name);   /* read to its end with delete: gone (INCR's step, ICCCM 2.7.2) */
    return Success;
}
static int x_delete_property(Display *dp, Window w, Atom name) {
    (void)dp; drawable *d = find(w); if (!d) return 1;
    for (int k = 0; k < d->nprops; k++) if (d->props[k].name == name) {
        free(d->props[k].data); d->props[k] = d->props[--d->nprops];
        if (wants(d, PropertyChangeMask)) { XEvent e; base_event(&e, PropertyNotify, w); e.xproperty.atom = name; e.xproperty.time = now_ms(); e.xproperty.state = PropertyDelete; push_event(&e); }
        incr_out_deleted(w, name);   /* a requestor taking an INCR piece from the Mac's side: the next */
        break;
    }
    return 1;
}
static int x_store_name(Display *dp, Window w, const char *s) { return x_change_property(dp, w, XA_WM_NAME, XA_STRING, 8, PropModeReplace, (const unsigned char *)s, (int)strlen(s)); }
static int x_set_icon_name(Display *dp, Window w, const char *s) { return x_change_property(dp, w, XA_WM_ICON_NAME, XA_STRING, 8, PropModeReplace, (const unsigned char *)s, (int)strlen(s)); }
static Status x_fetch_name(Display *dp, Window w, char **out) {
    Atom t; int f; unsigned long n, a; unsigned char *v;
    x_get_window_property(dp, w, XA_WM_NAME, 0, 1 << 20, False, AnyPropertyType, &t, &f, &n, &a, &v);
    *out = (char *)v; return v != 0;
}
static void x_set_wm_name(Display *dp, Window w, XTextProperty *tp) { if (tp) x_change_property(dp, w, XA_WM_NAME, tp->encoding, tp->format, PropModeReplace, tp->value, (int)tp->nitems); }
static Status x_set_wm_protocols(Display *dp, Window w, Atom *a, int n) {
    return (Status)x_change_property(dp, w, atom_of("WM_PROTOCOLS", 1), XA_ATOM, 32, PropModeReplace, (const unsigned char *)a, n);
}
static int x_set_standard_properties(Display *dp, Window w, const char *name, const char *icon, Pixmap p, char **argv, int argc, XSizeHints *h) {
    (void)p; (void)argv; (void)argc; (void)h;
    if (name) x_store_name(dp, w, name); if (icon) x_set_icon_name(dp, w, icon); return 1;
}
static void x_set_wm_properties(Display *dp, Window w, XTextProperty *name, XTextProperty *icon, char **argv, int argc, XSizeHints *nh, XWMHints *wh, XClassHint *ch) {
    (void)icon; (void)argv; (void)argc; (void)nh; (void)wh; (void)ch;
    if (name) x_set_wm_name(dp, w, name);
}
static void x_utf8_set_wm_properties(Display *dp, Window w, const char *name, const char *icon, char **argv, int argc, XSizeHints *nh, XWMHints *wh, XClassHint *ch) {
    (void)icon; (void)argv; (void)argc; (void)nh; (void)wh; (void)ch;
    if (name) x_change_property(dp, w, atom_of("_NET_WM_NAME", 1), atom_of("UTF8_STRING", 1), 8, PropModeReplace, (const unsigned char *)name, (int)strlen(name));
}
static Status x_string_list_to_text_property(char **list, int n, XTextProperty *tp) {
    size_t len = 0; for (int k = 0; k < n; k++) len += strlen(list[k]) + 1;
    char *v = calloc(len + 1, 1), *o = v; for (int k = 0; k < n; k++) { strcpy(o, list[k]); o += strlen(list[k]) + 1; }
    tp->value = (unsigned char *)v; tp->encoding = XA_STRING; tp->format = 8; tp->nitems = len ? len - 1 : 0;
    return 1;
}
static void *x_alloc_zero(void) { return calloc(1, 256); }   /* XAllocSizeHints, XAllocWMHints, XAllocClassHint */
static Atom x_intern_atom(Display *dp, const char *name, Bool only) { (void)dp; return atom_of(name, !only); }
static Status x_intern_atoms(Display *dp, char **names, int n, Bool only, Atom *out) { (void)dp; for (int k = 0; k < n; k++) out[k] = atom_of(names[k], !only); return 1; }
static char *x_get_atom_name(Display *dp, Atom a) { (void)dp; const char *n = atom_name(a); return n ? strdup(n) : 0; }

/* GCs and drawing */
static GC x_create_gc(Display *dp, Drawable dr, unsigned long m, XGCValues *v) {
    (void)dp; (void)dr;
    xgc *g = calloc(1, sizeof *g); g->v.foreground = 0; g->v.background = 0xffffff; g->font_size = 13; g->v.function = GXcopy;
    if (v) {
        if (m & GCForeground) g->v.foreground = v->foreground;
        if (m & GCBackground) g->v.background = v->background;
        if (m & GCLineWidth) g->v.line_width = v->line_width;
        if (m & GCFunction) g->v.function = v->function;
        if (m & GCFont) { g->v.font = v->font; g->font_size = (int)(v->font >> 24) ? (int)(v->font >> 24) : 13; }
    }
    g->gid = next_id++;
    return (GC)g;
}
static int x_change_gc(Display *dp, GC gc, unsigned long m, XGCValues *v) {
    (void)dp; xgc *g = (xgc *)gc;
    if (m & GCForeground) g->v.foreground = v->foreground;
    if (m & GCBackground) g->v.background = v->background;
    if (m & GCLineWidth) g->v.line_width = v->line_width;
    if (m & GCFont) { g->v.font = v->font; g->font_size = (int)(v->font >> 24) ? (int)(v->font >> 24) : 13; }
    return 1;
}
static int x_free_gc(Display *dp, GC gc) { (void)dp; if (gc != scr.default_gc) free(gc); return 1; }
static int x_set_foreground(Display *dp, GC gc, unsigned long p) { (void)dp; ((xgc *)gc)->v.foreground = p; return 1; }
static int x_set_background(Display *dp, GC gc, unsigned long p) { (void)dp; ((xgc *)gc)->v.background = p; return 1; }
static int x_set_line_attributes(Display *dp, GC gc, unsigned w, int ls, int cs, int js) { (void)dp; (void)ls; (void)cs; (void)js; ((xgc *)gc)->v.line_width = (int)w; return 1; }
static int x_set_font(Display *dp, GC gc, Font f) { (void)dp; ((xgc *)gc)->v.font = f; ((xgc *)gc)->font_size = (int)(f >> 24) ? (int)(f >> 24) : 13; return 1; }
static int x_fill_rectangle(Display *dp, Drawable dr, GC gc, int x, int y, unsigned w, unsigned h) { (void)dp; D_(dr); G_(gc); fill(dd, x, y, (int)w, (int)h, fg); return 1; }
static int x_fill_rectangles(Display *dp, Drawable dr, GC gc, XRectangle *r, int n) { (void)dp; D_(dr); G_(gc); for (int k = 0; k < n; k++) fill(dd, r[k].x, r[k].y, r[k].width, r[k].height, fg); return 1; }
static int x_draw_rectangle(Display *dp, Drawable dr, GC gc, int x, int y, unsigned w, unsigned h) {
    (void)dp; D_(dr); G_(gc); int lw = g->v.line_width;
    line(dd, x, y, x + (int)w, y, fg, lw); line(dd, x + (int)w, y, x + (int)w, y + (int)h, fg, lw);
    line(dd, x + (int)w, y + (int)h, x, y + (int)h, fg, lw); line(dd, x, y + (int)h, x, y, fg, lw);
    return 1;
}
static int x_draw_line(Display *dp, Drawable dr, GC gc, int x0, int y0, int x1, int y1) { (void)dp; D_(dr); G_(gc); line(dd, x0, y0, x1, y1, fg, g->v.line_width); return 1; }
static int x_draw_lines(Display *dp, Drawable dr, GC gc, XPoint *p, int n, int mode) {
    (void)dp; D_(dr); G_(gc); int px = p[0].x, py = p[0].y;
    for (int k = 1; k < n; k++) { int nx = mode == CoordModePrevious ? px + p[k].x : p[k].x, ny = mode == CoordModePrevious ? py + p[k].y : p[k].y; line(dd, px, py, nx, ny, fg, g->v.line_width); px = nx; py = ny; }
    return 1;
}
static int x_draw_point(Display *dp, Drawable dr, GC gc, int x, int y) { (void)dp; D_(dr); G_(gc); plot(dd, x, y, fg); return 1; }
static int x_draw_points(Display *dp, Drawable dr, GC gc, XPoint *p, int n, int mode) {
    (void)dp; D_(dr); G_(gc); int x = 0, y = 0;
    for (int k = 0; k < n; k++) { x = mode == CoordModePrevious && k ? x + p[k].x : p[k].x; y = mode == CoordModePrevious && k ? y + p[k].y : p[k].y; plot(dd, x, y, fg); }
    return 1;
}
static int x_draw_arc(Display *dp, Drawable dr, GC gc, int x, int y, unsigned w, unsigned h, int a1, int a2) { (void)dp; D_(dr); G_(gc); arc(dd, x, y, w, h, a1, a2, fg, 0); return 1; }
static int x_fill_arc(Display *dp, Drawable dr, GC gc, int x, int y, unsigned w, unsigned h, int a1, int a2) { (void)dp; D_(dr); G_(gc); arc(dd, x, y, w, h, a1, a2, fg, 1); return 1; }
static int x_fill_polygon(Display *dp, Drawable dr, GC gc, XPoint *p, int n, int shape, int mode) { (void)dp; (void)shape; D_(dr); G_(gc); polygon(dd, p, n, mode, fg); return 1; }
static int x_draw_string(Display *dp, Drawable dr, GC gc, int x, int y, const char *s, int n) {
    (void)dp; D_(dr); G_(gc); mx_draw_text(dd->px, dd->w, dd->h, x, y, s, n, fg, g->font_size); return 1;
}
static int x_draw_image_string(Display *dp, Drawable dr, GC gc, int x, int y, const char *s, int n) {
    (void)dp; D_(dr); G_(gc);
    int asc, desc, adv; mx_font_metrics(g->font_size, &asc, &desc, &adv);
    fill(dd, x, y - asc, adv * n, asc + desc, (uint32_t)g->v.background & 0xffffff);
    mx_draw_text(dd->px, dd->w, dd->h, x, y, s, n, fg, g->font_size); return 1;
}
/* a font id carries its pixel size in its top byte, so a GC that names it draws at that size */
static Font x_load_font(Display *dp, const char *name) { (void)dp; return ((Font)size_from_name(name) << 24) | (next_id++ & 0xffffff); }
static XFontStruct *x_load_query_font(Display *dp, const char *name) { Font f = x_load_font(dp, name); return font_struct(f, (int)(f >> 24)); }
static XFontStruct *x_query_font(Display *dp, XID f) { (void)dp; return font_struct((Font)f, (int)(f >> 24) ? (int)(f >> 24) : 13); }
static int x_free_font(Display *dp, XFontStruct *f) { (void)dp; free(f); return 1; }
static int x_text_width(XFontStruct *f, const char *s, int n) { (void)s; return f->max_bounds.width * n; }
static char **x_list_fonts(Display *dp, const char *pat, int max, int *n) {
    (void)dp; (void)pat; (void)max; char **l = malloc(2 * sizeof *l); l[0] = strdup("-misc-fixed-medium-r-normal--13-120-75-75-c-70-iso8859-1"); l[1] = 0; *n = 1; return l;
}
static int x_free_font_names(char **l) { if (l) { for (char **p = l; *p; p++) free(*p); free(l); } return 1; }

/* pixmaps and images */
static Pixmap x_create_pixmap(Display *dp, Drawable dr, unsigned w, unsigned h, unsigned depth) { (void)dp; (void)dr; XID id = next_id++; drawable *d = new_drawable(id, (int)w, (int)h, 0); d->depth = (int)depth; return id; }
static int x_free_pixmap(Display *dp, Pixmap p) { return x_destroy_window(dp, p); }
static int x_copy_area(Display *dp, Drawable s, Drawable dst, GC gc, int sx, int sy, unsigned w, unsigned h, int dx, int dy) {
    (void)dp; (void)gc; drawable *a = find(s), *b = find(dst); if (!a || !b) return BadDrawable;
    uint32_t *tmp = malloc((size_t)w * h * 4);
    for (unsigned r = 0; r < h; r++) for (unsigned k = 0; k < w; k++) {
        int x = sx + (int)k, y = sy + (int)r;
        tmp[(size_t)r * w + k] = x >= 0 && y >= 0 && x < a->w && y < a->h ? a->px[(size_t)y * a->w + x] : 0;
    }
    for (unsigned r = 0; r < h; r++) for (unsigned k = 0; k < w; k++) plot(b, dx + (int)k, dy + (int)r, tmp[(size_t)r * w + k]);
    free(tmp); return 1;
}
static XImage *x_get_image(Display *dp, Drawable dr, int x, int y, unsigned w, unsigned h, unsigned long planes, int format) {
    (void)dp; (void)planes; (void)format; drawable *d = find(dr); if (!d) return 0;
    XImage *i = img_new((int)w, (int)h, calloc((size_t)w * h, 4), 1);
    for (unsigned r = 0; r < h; r++) for (unsigned k = 0; k < w; k++) {
        int sx = x + (int)k, sy = y + (int)r;
        ((uint32_t *)i->data)[(size_t)r * w + k] = sx >= 0 && sy >= 0 && sx < d->w && sy < d->h ? d->px[(size_t)sy * d->w + sx] : 0;
    }
    return i;
}
static int x_put_image(Display *dp, Drawable dr, GC gc, XImage *im, int sx, int sy, int dx, int dy, unsigned w, unsigned h) {
    (void)dp; (void)gc; D_(dr); put_image(dd, im, sx, sy, dx, dy, w, h); return 1;
}

/* MIT-SHM: the segment is plain memory (the layer's shmget/shmat), so these are XPutImage and XGetImage */
static Bool x_shm_query_extension(Display *dp) { (void)dp; return True; }
static Bool x_shm_query_version(Display *dp, int *maj, int *min, Bool *pix) { (void)dp; *maj = 1; *min = 2; *pix = False; return True; }
static int x_shm_pixmap_format(Display *dp) { (void)dp; return ZPixmap; }
static XImage *x_shm_create_image(Display *dp, Visual *v, unsigned depth, int format, char *data, XShmSegmentInfo *si, unsigned w, unsigned h) {
    (void)dp; (void)v; (void)depth; (void)si; XImage *i = img_new((int)w, (int)h, data, 0); i->format = format; i->obdata = (XPointer)si; return i;
}
static Bool x_shm_attach(Display *dp, XShmSegmentInfo *si) { (void)dp; (void)si; return True; }
static Bool x_shm_put_image(Display *dp, Drawable dr, GC gc, XImage *im, int sx, int sy, int dx, int dy, unsigned w, unsigned h, Bool ev) {
    (void)ev; x_put_image(dp, dr, gc, im, sx, sy, dx, dy, w, h); return True;
}
static Bool x_shm_get_image(Display *dp, Drawable dr, XImage *im, int x, int y, unsigned long planes) {
    (void)dp; (void)planes; drawable *d = find(dr); if (!d || !im->data) return False;
    for (int r = 0; r < im->height; r++) for (int k = 0; k < im->width; k++) {
        int sx = x + k, sy = y + r;
        ((uint32_t *)(im->data + (size_t)r * im->bytes_per_line))[k] = sx < d->w && sy < d->h ? d->px[(size_t)sy * d->w + sx] : 0;
    }
    return True;
}
static Bool x_query_extension(Display *dp, const char *name, int *op, int *ev, int *err) {
    (void)dp; *op = *ev = *err = 0;
    if (!strcmp(name, "MIT-SHM")) { *op = 130; *ev = 65; *err = 128; return True; }
    if (!strcmp(name, "GLX")) { *op = 131; *ev = 66; *err = 129; return True; }
    return False;   /* RENDER, XInputExtension, RANDR, XKEYBOARD, ...: absent */
}
static char **x_list_extensions(Display *dp, int *n) { (void)dp; char **l = malloc(3 * sizeof *l); l[0] = strdup("MIT-SHM"); l[1] = strdup("GLX"); l[2] = 0; *n = 2; return l; }

/* colours: TrueColor 24, so a colour is its pixel */
static Status x_alloc_color(Display *dp, Colormap cm, XColor *c) {
    (void)dp; (void)cm; c->pixel = (unsigned long)(c->red >> 8) << 16 | (unsigned long)(c->green >> 8) << 8 | (c->blue >> 8); return 1;
}
static const struct { const char *n; unsigned rgb; } named[] = {{"black", 0}, {"white", 0xffffff}, {"red", 0xff0000}, {"green", 0x00ff00},
    {"blue", 0x0000ff}, {"yellow", 0xffff00}, {"cyan", 0x00ffff}, {"magenta", 0xff00ff}, {"gray", 0xbebebe}, {"grey", 0xbebebe},
    {"orange", 0xffa500}, {"purple", 0xa020f0}, {"brown", 0xa52a2a}, {"pink", 0xffc0cb}, {"navy", 0x000080}, {"darkgray", 0xa9a9a9},
    {"lightgray", 0xd3d3d3}, {"darkgreen", 0x006400}};
static Status x_parse_color(Display *dp, Colormap cm, const char *spec, XColor *c) {
    (void)dp; (void)cm; unsigned v = 0; int ok = 0;
    if (spec[0] == '#' && strlen(spec) == 7) { v = (unsigned)strtoul(spec + 1, 0, 16); ok = 1; }
    else if (!strncmp(spec, "rgb:", 4)) { unsigned r, g, b; if (sscanf(spec + 4, "%x/%x/%x", &r, &g, &b) == 3) { v = (r & 255) << 16 | (g & 255) << 8 | (b & 255); ok = 1; } }
    else for (unsigned k = 0; k < sizeof named / sizeof *named; k++) if (!strcasecmp(spec, named[k].n)) { v = named[k].rgb; ok = 1; }
    if (!ok) return 0;
    c->red = (unsigned short)(((v >> 16) & 255) * 257); c->green = (unsigned short)(((v >> 8) & 255) * 257); c->blue = (unsigned short)((v & 255) * 257);
    c->flags = DoRed | DoGreen | DoBlue; c->pixel = v;
    return 1;
}
static Status x_alloc_named_color(Display *dp, Colormap cm, const char *name, XColor *s, XColor *e) {
    if (!x_parse_color(dp, cm, name, e)) return 0; *s = *e; return 1;
}
static int x_query_color(Display *dp, Colormap cm, XColor *c) {
    (void)dp; (void)cm; c->red = (unsigned short)(((c->pixel >> 16) & 255) * 257); c->green = (unsigned short)(((c->pixel >> 8) & 255) * 257);
    c->blue = (unsigned short)((c->pixel & 255) * 257); c->flags = DoRed | DoGreen | DoBlue; return 1;
}
static int x_query_colors(Display *dp, Colormap cm, XColor *c, int n) { for (int k = 0; k < n; k++) x_query_color(dp, cm, &c[k]); return 1; }
static Colormap x_create_colormap(Display *dp, Window w, Visual *v, int alloc) { (void)dp; (void)w; (void)v; (void)alloc; return scr.cmap; }
static XVisualInfo *visual_info(void) {
    XVisualInfo *i = calloc(1, sizeof *i);
    i->visual = &vis; i->visualid = vis.visualid; i->screen = 0; i->depth = 24; i->class = TrueColor; i->red_mask = 0xff0000;
    i->green_mask = 0xff00; i->blue_mask = 0xff; i->colormap_size = 256; i->bits_per_rgb = 8;
    return i;
}
static Status x_match_visual_info(Display *dp, int s, int depth, int cls, XVisualInfo *out) {
    (void)dp; (void)s; if (depth != 24 || cls != TrueColor) return 0; XVisualInfo *i = visual_info(); *out = *i; free(i); return 1;
}
static XVisualInfo *x_get_visual_info(Display *dp, long mask, XVisualInfo *tmpl, int *n) {
    (void)dp;
    if ((mask & VisualDepthMask && tmpl->depth != 24) || (mask & VisualClassMask && tmpl->class != TrueColor) ||
        (mask & VisualIDMask && tmpl->visualid != vis.visualid)) { *n = 0; return 0; }
    *n = 1; return visual_info();
}
static VisualID x_visual_id(Visual *v) { return v ? v->visualid : 0; }

/* keyboard: X keycode = the Mac's virtual key code + 8 (lx_x11mac.m); keysyms for a US layout */
static const struct { unsigned char mac; KeySym plain, shifted; } keys[] = {
    {0, 'a', 'A'}, {1, 's', 'S'}, {2, 'd', 'D'}, {3, 'f', 'F'}, {4, 'h', 'H'}, {5, 'g', 'G'}, {6, 'z', 'Z'}, {7, 'x', 'X'},
    {8, 'c', 'C'}, {9, 'v', 'V'}, {11, 'b', 'B'}, {12, 'q', 'Q'}, {13, 'w', 'W'}, {14, 'e', 'E'}, {15, 'r', 'R'}, {16, 'y', 'Y'},
    {17, 't', 'T'}, {18, '1', '!'}, {19, '2', '@'}, {20, '3', '#'}, {21, '4', '$'}, {22, '6', '^'}, {23, '5', '%'}, {24, '=', '+'},
    {25, '9', '('}, {26, '7', '&'}, {27, '-', '_'}, {28, '8', '*'}, {29, '0', ')'}, {30, ']', '}'}, {31, 'o', 'O'}, {32, 'u', 'U'},
    {33, '[', '{'}, {34, 'i', 'I'}, {35, 'p', 'P'}, {36, XK_Return, XK_Return}, {37, 'l', 'L'}, {38, 'j', 'J'}, {39, '\'', '"'},
    {40, 'k', 'K'}, {41, ';', ':'}, {42, '\\', '|'}, {43, ',', '<'}, {44, '/', '?'}, {45, 'n', 'N'}, {46, 'm', 'M'}, {47, '.', '>'},
    {48, XK_Tab, XK_ISO_Left_Tab}, {49, ' ', ' '}, {50, '`', '~'}, {51, XK_BackSpace, XK_BackSpace}, {53, XK_Escape, XK_Escape},
    {55, XK_Control_L, XK_Control_L}, {54, XK_Control_R, XK_Control_R}, {56, XK_Shift_L, XK_Shift_L}, {57, XK_Caps_Lock, XK_Caps_Lock}, {58, XK_Alt_L, XK_Alt_L},
    {59, XK_Super_L, XK_Super_L}, {60, XK_Shift_R, XK_Shift_R}, {61, XK_Alt_R, XK_Alt_R}, {62, XK_Super_R, XK_Super_R},   /* Command is Control (lx_x11mac.m) */
    {76, XK_KP_Enter, XK_KP_Enter}, {96, XK_F5, XK_F5}, {97, XK_F6, XK_F6}, {98, XK_F7, XK_F7}, {99, XK_F3, XK_F3}, {100, XK_F8, XK_F8},
    {101, XK_F9, XK_F9}, {103, XK_F11, XK_F11}, {109, XK_F10, XK_F10}, {111, XK_F12, XK_F12}, {115, XK_Home, XK_Home},
    {116, XK_Prior, XK_Prior}, {117, XK_Delete, XK_Delete}, {118, XK_F4, XK_F4}, {119, XK_End, XK_End}, {120, XK_F2, XK_F2},
    {121, XK_Next, XK_Next}, {122, XK_F1, XK_F1}, {123, XK_Left, XK_Left}, {124, XK_Right, XK_Right}, {125, XK_Down, XK_Down},
    {126, XK_Up, XK_Up}};
static KeySym keysym_of(unsigned keycode, int index) {
    for (unsigned k = 0; k < sizeof keys / sizeof *keys; k++) if (keys[k].mac + 8u == keycode) return index & 1 ? keys[k].shifted : keys[k].plain;
    return NoSymbol;
}
static KeySym x_keycode_to_keysym(Display *dp, KeyCode kc, int index) { (void)dp; return keysym_of(kc, index); }
static KeySym x_kb_keycode_to_keysym(Display *dp, KeyCode kc, unsigned group, unsigned level) { (void)dp; (void)group; return keysym_of(kc, (int)level); }
static KeySym x_lookup_keysym(XKeyEvent *e, int index) { return keysym_of(e->keycode, index); }
static KeyCode x_keysym_to_keycode(Display *dp, KeySym ks) {
    (void)dp;
    if (ks >= 'A' && ks <= 'Z') ks += 32;
    for (unsigned k = 0; k < sizeof keys / sizeof *keys; k++) if (keys[k].plain == ks || keys[k].shifted == ks) return (KeyCode)(keys[k].mac + 8);
    return 0;
}
static int x_lookup_string(XKeyEvent *e, char *buf, int n, KeySym *ks, XComposeStatus *cs) {
    (void)cs; int shift = (e->state & ShiftMask) != 0, caps = (e->state & LockMask) != 0;
    KeySym s = keysym_of(e->keycode, shift);
    if (caps && s >= 'a' && s <= 'z') s -= 32;
    if (ks) *ks = s;
    char c = 0;
    if (s >= 0x20 && s < 0x100) c = (char)s;
    else if (s == XK_Return || s == XK_KP_Enter) c = '\r'; else if (s == XK_Tab) c = '\t'; else if (s == XK_BackSpace) c = '\b';
    else if (s == XK_Escape) c = 0x1b; else if (s == XK_Delete) c = 0x7f;
    if (c && (e->state & ControlMask) && ((c >= '@' && c <= '_') || (c >= 'a' && c <= 'z'))) c &= 0x1f;
    if (!c || n < 1) return 0;
    buf[0] = c; if (n > 1) buf[1] = 0;
    return 1;
}
static const struct { const char *n; KeySym k; } ksnames[] = {{"Return", XK_Return}, {"Escape", XK_Escape}, {"Tab", XK_Tab},
    {"BackSpace", XK_BackSpace}, {"Delete", XK_Delete}, {"space", ' '}, {"Left", XK_Left}, {"Right", XK_Right}, {"Up", XK_Up},
    {"Down", XK_Down}, {"Home", XK_Home}, {"End", XK_End}, {"Prior", XK_Prior}, {"Next", XK_Next}, {"Shift_L", XK_Shift_L},
    {"Shift_R", XK_Shift_R}, {"Control_L", XK_Control_L}, {"Control_R", XK_Control_R}, {"Alt_L", XK_Alt_L}, {"Alt_R", XK_Alt_R},
    {"Super_L", XK_Super_L}, {"Caps_Lock", XK_Caps_Lock}, {"KP_Enter", XK_KP_Enter}, {"F1", XK_F1}, {"F2", XK_F2}, {"F3", XK_F3},
    {"F4", XK_F4}, {"F5", XK_F5}, {"F6", XK_F6}, {"F7", XK_F7}, {"F8", XK_F8}, {"F9", XK_F9}, {"F10", XK_F10}, {"F11", XK_F11}, {"F12", XK_F12}};
static KeySym x_string_to_keysym(const char *s) {
    if (s && s[0] && !s[1]) return (KeySym)(unsigned char)s[0];
    for (unsigned k = 0; k < sizeof ksnames / sizeof *ksnames; k++) if (!strcmp(ksnames[k].n, s)) return ksnames[k].k;
    return NoSymbol;
}
static char *x_keysym_to_string(KeySym k) {
    static char one[2];
    if (k >= 0x20 && k < 0x7f) { one[0] = (char)k; return one; }
    for (unsigned j = 0; j < sizeof ksnames / sizeof *ksnames; j++) if (ksnames[j].k == k) return (char *)ksnames[j].n;
    return 0;
}
static int x_display_keycodes(Display *dp, int *lo, int *hi) { (void)dp; *lo = 8; *hi = 255; return 1; }
static KeySym *x_get_keyboard_mapping(Display *dp, KeyCode first, int count, int *per) {
    (void)dp; *per = 2; KeySym *m = calloc((size_t)count * 2, sizeof *m);
    for (int k = 0; k < count; k++) { m[2 * k] = keysym_of(first + (unsigned)k, 0); m[2 * k + 1] = keysym_of(first + (unsigned)k, 1); }
    return m;
}
static Cursor x_create_font_cursor(Display *dp, unsigned shape) { (void)dp; (void)shape; return next_id++; }
static char *x_set_locale_modifiers(const char *m) { (void)m; return ""; }
static char *x_display_name(const char *n) { return (char *)(n && *n ? n : ":0"); }
static char *x_get_default(Display *dp, const char *p, const char *o) { (void)dp; (void)p; (void)o; return 0; }
static int x_get_error_text(Display *dp, int code, char *buf, int n) { return x_error_text(dp, code, buf, n); }

/* ---------------------------------------------------------------- GLX on CGL (lx_x11mac.m) */
typedef struct { mx_gl *g; XID drawable; } glxctx;
static glxctx *cur_ctx;
static int cfg_attrs[] = {0};
static Bool glx_query_extension(Display *dp, int *e, int *v) { (void)dp; if (e) *e = 129; if (v) *v = 66; return True; }
static Bool glx_query_version(Display *dp, int *maj, int *min) { (void)dp; *maj = 1; *min = 4; return True; }
static XVisualInfo *glx_choose_visual(Display *dp, int s, int *attr) { (void)dp; (void)s; (void)attr; return visual_info(); }
static GLXContext glx_create_context(Display *dp, XVisualInfo *v, GLXContext share, Bool direct) {
    (void)dp; (void)v; (void)direct;
    glxctx *c = calloc(1, sizeof *c); c->g = mx_gl_new(share ? ((glxctx *)share)->g : 0);
    if (!c->g) { free(c); return 0; }
    return (GLXContext)c;
}
static GLXContext glx_create_new_context(Display *dp, GLXFBConfig cfg, int type, GLXContext share, Bool direct) { (void)cfg; (void)type; return glx_create_context(dp, 0, share, direct); }
static GLXContext glx_create_context_attribs(Display *dp, GLXFBConfig cfg, GLXContext share, Bool direct, const int *attr) { (void)cfg; (void)attr; return glx_create_context(dp, 0, share, direct); }
static void glx_destroy_context(Display *dp, GLXContext c) { (void)dp; if (!c) return; if ((glxctx *)c == cur_ctx) cur_ctx = 0; mx_gl_free(((glxctx *)c)->g); free(c); }
static Bool glx_make_current(Display *dp, GLXDrawable d, GLXContext c) {
    (void)dp;
    if (!c) { mx_gl_make_current(0, 0, 0, 0); cur_ctx = 0; return True; }
    drawable *dd = find(d); if (!dd) return False;
    if (!mx_gl_make_current(((glxctx *)c)->g, d, dd->w, dd->h)) return False;
    cur_ctx = (glxctx *)c; cur_ctx->drawable = d;
    return True;
}
static Bool glx_make_context_current(Display *dp, GLXDrawable d, GLXDrawable r, GLXContext c) { (void)r; return glx_make_current(dp, d, c); }
static void glx_swap_buffers(Display *dp, GLXDrawable d) {
    (void)dp; drawable *dd = find(d);
    if (!dd || !cur_ctx || cur_ctx->drawable != d) return;
    mx_gl_swap(cur_ctx->g, dd->px, dd->w, dd->h);
    if (dd->mac && dd->mapped) mx_window_present(dd->mac, dd->px, dd->w, dd->h);
    mx_pump(0);
}
static GLXContext glx_get_current_context(void) { return (GLXContext)cur_ctx; }
static GLXDrawable glx_get_current_drawable(void) { return cur_ctx ? cur_ctx->drawable : 0; }
static Display *glx_get_current_display(void) { return dpy0; }
static Bool glx_is_direct(Display *dp, GLXContext c) { (void)dp; (void)c; return True; }
static const char *glx_extensions(Display *dp, int s) { (void)dp; (void)s; return "GLX_ARB_create_context GLX_ARB_get_proc_address"; }
static const char *glx_string(Display *dp, int name) { (void)dp; return name == 1 ? "NullMoth DAISY" : name == 2 ? "1.4" : "GLX_ARB_create_context GLX_ARB_get_proc_address"; }
static const char *glx_server_string(Display *dp, int s, int name) { (void)s; return glx_string(dp, name); }
static GLXFBConfig *glx_choose_fb_config(Display *dp, int s, const int *attr, int *n) {
    (void)dp; (void)s; (void)attr; GLXFBConfig *l = malloc(sizeof *l); l[0] = (GLXFBConfig)cfg_attrs; *n = 1; return l;
}
static int glx_get_fb_config_attrib(Display *dp, GLXFBConfig c, int a, int *v) {
    (void)dp; (void)c;
    switch (a) {
    case GLX_RED_SIZE: case GLX_GREEN_SIZE: case GLX_BLUE_SIZE: case GLX_ALPHA_SIZE: case GLX_STENCIL_SIZE: *v = 8; break;
    case GLX_DEPTH_SIZE: *v = 24; break;
    case GLX_BUFFER_SIZE: *v = 32; break;
    case GLX_DOUBLEBUFFER: case GLX_X_RENDERABLE: *v = True; break;
    case GLX_RENDER_TYPE: *v = GLX_RGBA_BIT; break;
    case GLX_DRAWABLE_TYPE: *v = GLX_WINDOW_BIT | GLX_PIXMAP_BIT; break;
    case GLX_X_VISUAL_TYPE: *v = GLX_TRUE_COLOR; break;
    case GLX_VISUAL_ID: *v = (int)vis.visualid; break;
    case GLX_FBCONFIG_ID: *v = 1; break;
    default: *v = 0;
    }
    return Success;
}
static XVisualInfo *glx_get_visual_from_fb_config(Display *dp, GLXFBConfig c) { (void)dp; (void)c; return visual_info(); }
static int glx_get_config(Display *dp, XVisualInfo *v, int a, int *val) {
    (void)v; if (a == GLX_USE_GL || a == GLX_RGBA || a == GLX_DOUBLEBUFFER) { *val = True; return Success; }
    return glx_get_fb_config_attrib(dp, 0, a, val);
}
static GLXWindow glx_create_window(Display *dp, GLXFBConfig c, Window w, const int *a) { (void)dp; (void)c; (void)a; return w; }

/* ---------------------------------------------------------------- XCB on the same windows */
/* An XCB client gets the same display (one per process), screen, windows, pixels and event queue as Xlib's. Requests
   answer at once: a cookie's sequence number is all a reply call needs. Replies and events are the program's to free(),
   so they come from its own malloc (lx_guest_malloc). Event masks: XCB's numbers are X's. */
static xcb_screen_t xscr;
static xcb_setup_t *xsetup;
static unsigned xseq;
static xcb_connection_t *xc_connect(const char *name, int *screen) {
    if (!x_open(name)) return 0;
    if (screen) *screen = 0;
    if (!xsetup) {
        xsetup = calloc(1, 256);
        xsetup->status = 1; xsetup->protocol_major_version = 11; xsetup->release_number = 12101000;
        xsetup->resource_id_base = 0x600000; xsetup->resource_id_mask = 0x1fffff; xsetup->roots_len = 1;
        xsetup->min_keycode = 8; xsetup->max_keycode = 255; xsetup->image_byte_order = XCB_IMAGE_ORDER_LSB_FIRST;
        xscr.root = (xcb_window_t)scr.root; xscr.default_colormap = (xcb_colormap_t)scr.cmap; xscr.white_pixel = 0xffffff;
        xscr.black_pixel = 0; xscr.width_in_pixels = (uint16_t)scr.width; xscr.height_in_pixels = (uint16_t)scr.height;
        xscr.width_in_millimeters = (uint16_t)scr.mwidth; xscr.height_in_millimeters = (uint16_t)scr.mheight;
        xscr.min_installed_maps = xscr.max_installed_maps = 1; xscr.root_visual = (xcb_visualid_t)vis.visualid; xscr.root_depth = 24;
    }
    return (xcb_connection_t *)dpy0;
}
static int xc_has_error(xcb_connection_t *c) { return c ? 0 : XCB_CONN_ERROR; }
static void xc_disconnect(xcb_connection_t *c) { (void)c; }
static const xcb_setup_t *xc_get_setup(xcb_connection_t *c) { (void)c; return xsetup; }
static xcb_screen_iterator_t xc_roots(const xcb_setup_t *s) { (void)s; xcb_screen_iterator_t i = {&xscr, 1, 0}; return i; }
static void xc_screen_next(xcb_screen_iterator_t *i) { i->data++; i->rem--; i->index += (int)sizeof(xcb_screen_t); }
static uint32_t xc_generate_id(xcb_connection_t *c) { (void)c; return (uint32_t)next_id++; }
static int xc_fd(xcb_connection_t *c) { (void)c; return pipefd[0]; }
static int xc_flush(xcb_connection_t *c) { (void)c; pump(0); return 1; }
static unsigned cookie(void) { return ++xseq; }
static unsigned xc_create_window(xcb_connection_t *c, uint8_t depth, xcb_window_t wid, xcb_window_t parent, int16_t x, int16_t y,
                                 uint16_t w, uint16_t h, uint16_t bw, uint16_t cls, xcb_visualid_t v, uint32_t mask, const void *list) {
    (void)c; (void)depth; (void)cls; (void)v;
    const uint32_t *l = list; unsigned long bg = 0; int has_bg = 0; long ev = 0;
    /* the value list holds one 32-bit value per bit of mask, in bit order */
    for (unsigned b = 0, k = 0; b < 15; b++) if (mask & (1u << b)) {
        uint32_t val = l ? l[k++] : 0;
        if ((1u << b) == XCB_CW_BACK_PIXEL) { bg = val; has_bg = 1; }
        if ((1u << b) == XCB_CW_EVENT_MASK) ev = (long)val;
    }
    create_window_id(wid, parent, x, y, w, h, bw, bg, has_bg, ev);
    return cookie();
}
static int x11_trace(void);   /* DAISY_X11_TRACE, read once (below): 1 names what the layer lacks and the map/put_image evidence */
static unsigned xc_map(xcb_connection_t *c, xcb_window_t w) {
    (void)c; x_map(dpy0, w);
    if (x11_trace()) { drawable *d = find(w); fprintf(stderr, "x11: xcb_map_window %#x %dx%d\n", (unsigned)w, d ? d->w : 0, d ? d->h : 0); }
    return cookie();
}
static unsigned xc_unmap(xcb_connection_t *c, xcb_window_t w) { (void)c; x_unmap(dpy0, w); return cookie(); }
static unsigned xc_destroy(xcb_connection_t *c, xcb_window_t w) { (void)c; x_destroy_window(dpy0, w); return cookie(); }
static unsigned xc_change_property(xcb_connection_t *c, uint8_t mode, xcb_window_t w, xcb_atom_t p, xcb_atom_t t, uint8_t fmt, uint32_t n, const void *data) {
    (void)c;
    if (fmt == 32) {   /* Xlib keeps 32-bit items as longs; XCB hands 32-bit ones */
        long *l = malloc(sizeof(long) * (n ? n : 1)); for (uint32_t k = 0; k < n; k++) l[k] = (long)((const uint32_t *)data)[k];
        x_change_property(dpy0, w, p, t, 32, mode, (unsigned char *)l, (int)n); free(l);
    } else x_change_property(dpy0, w, p, t, fmt, mode, data, (int)n);
    return cookie();
}
/* interning answers through the reply ring (lx_common.c), kept by its own cookie: Qt interns 100 and more atoms before
   it collects the first reply, which a 64-slot table by cookie & 63 once answered with the wrong atoms */
static void *xc_reply(size_t n);
static unsigned xc_with(void *r);
static void *xc_take(unsigned ck, xcb_generic_error_t **e);
static unsigned xc_intern_atom(xcb_connection_t *c, uint8_t only, uint16_t len, const char *name) {
    (void)c; char buf[256]; snprintf(buf, sizeof buf, "%.*s", (int)len, name);
    xcb_intern_atom_reply_t *r = xc_reply(sizeof *r); r->atom = (xcb_atom_t)atom_of(buf, !only);
    return xc_with(r);
}
static xcb_intern_atom_reply_t *xc_intern_atom_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }
static unsigned xc_create_gc(xcb_connection_t *c, xcb_gcontext_t gid, xcb_drawable_t d, uint32_t mask, const void *list) {
    (void)c; (void)d; xgc *g = calloc(1, sizeof *g); g->gid = gid; g->font_size = 13; g->v.background = 0xffffff;
    const uint32_t *l = list;
    for (unsigned b = 0, k = 0; b < 23; b++) if (mask & (1u << b)) {
        uint32_t val = l ? l[k++] : 0;
        if ((1u << b) == XCB_GC_FOREGROUND) g->v.foreground = val;
        if ((1u << b) == XCB_GC_BACKGROUND) g->v.background = val;
        if ((1u << b) == XCB_GC_LINE_WIDTH) g->v.line_width = (int)val;
    }
    /* XCB names a GC by id: kept as a pixmap-less drawable entry would be overkill, so in a small table */
    for (int k = 0; k < 64; k++) if (!xgcs[k]) { xgcs[k] = g; break; }
    return cookie();
}
static xgc *xc_gc(uint32_t id) { for (int k = 0; k < 64; k++) if (xgcs[k] && xgcs[k]->gid == id) return xgcs[k]; return (xgc *)scr.default_gc; }
static unsigned xc_change_gc(xcb_connection_t *c, xcb_gcontext_t gid, uint32_t mask, const void *list) {
    (void)c; xgc *g = xc_gc(gid); const uint32_t *l = list;
    for (unsigned b = 0, k = 0; b < 23; b++) if (mask & (1u << b)) {
        uint32_t val = l ? l[k++] : 0;
        if ((1u << b) == XCB_GC_FOREGROUND) g->v.foreground = val;
        if ((1u << b) == XCB_GC_BACKGROUND) g->v.background = val;
    }
    return cookie();
}
static unsigned xc_free_gc(xcb_connection_t *c, xcb_gcontext_t gid) { (void)c; for (int k = 0; k < 64; k++) if (xgcs[k] && xgcs[k]->gid == gid) { free(xgcs[k]); xgcs[k] = 0; } return cookie(); }
static unsigned xc_fill_rects(xcb_connection_t *c, xcb_drawable_t d, xcb_gcontext_t gid, uint32_t n, const xcb_rectangle_t *r) {
    (void)c; drawable *dd = find(d); xgc *g = xc_gc(gid);
    for (uint32_t k = 0; dd && k < n; k++) fill(dd, r[k].x, r[k].y, r[k].width, r[k].height, (uint32_t)g->v.foreground & 0xffffff);
    return cookie();
}
/* GetImage: the pixels are read when the request is made (as a server would), the reply kept in the ring by cookie */
static unsigned xc_get_image(xcb_connection_t *c, uint8_t fmt, xcb_drawable_t dr, int16_t x, int16_t y, uint16_t w, uint16_t h, uint32_t planes) {
    (void)c; (void)fmt; (void)planes;
    drawable *d = find(dr);
    if (!d) return cookie();   /* no reply: the program's _reply gets none (an error, as a server's BadDrawable) */
    xcb_get_image_reply_t *r = xc_reply(sizeof *r + (size_t)w * h * 4);
    r->depth = 24; r->length = (uint32_t)(w * h); r->visual = (xcb_visualid_t)vis.visualid;
    uint32_t *o = (uint32_t *)(r + 1);
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) {
        int sx = x + i, sy = y + j; o[(size_t)j * w + i] = sx >= 0 && sy >= 0 && sx < d->w && sy < d->h ? d->px[(size_t)sy * d->w + sx] : 0;
    }
    return xc_with(r);
}
static xcb_get_image_reply_t *xc_get_image_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }
static uint8_t *xc_get_image_data(const xcb_get_image_reply_t *r) { return (uint8_t *)(r + 1); }
static int xc_get_image_data_length(const xcb_get_image_reply_t *r) { return (int)r->length * 4; }
static xcb_generic_error_t *xc_request_check(xcb_connection_t *c, unsigned ck) { (void)c; (void)ck; return 0; }
/* X's event, as XCB's 32 bytes */
static void to_xcb_more(const XEvent *e, xcb_generic_event_t *g);
static xcb_generic_event_t *to_xcb(const XEvent *e) {
    xcb_generic_event_t *g = lx_guest_malloc(32); memset(g, 0, 32);
    g->response_type = (uint8_t)(e->type | (e->xany.send_event ? 0x80 : 0)); g->sequence = (uint16_t)e->xany.serial;
    switch (e->type) {
    case Expose: { xcb_expose_event_t *x = (void *)g; x->window = (uint32_t)e->xexpose.window; x->x = (uint16_t)e->xexpose.x; x->y = (uint16_t)e->xexpose.y;
                   x->width = (uint16_t)e->xexpose.width; x->height = (uint16_t)e->xexpose.height; x->count = (uint16_t)e->xexpose.count; break; }
    case KeyPress: case KeyRelease: case ButtonPress: case ButtonRelease: case MotionNotify: {
        xcb_key_press_event_t *x = (void *)g; const XKeyEvent *k = &e->xkey;
        x->detail = (uint8_t)(e->type == ButtonPress || e->type == ButtonRelease ? e->xbutton.button : e->type == MotionNotify ? 0 : k->keycode);
        x->time = (uint32_t)k->time; x->root = (uint32_t)k->root; x->event = (uint32_t)k->window; x->root_x = (int16_t)k->x_root;
        x->root_y = (int16_t)k->y_root; x->event_x = (int16_t)k->x; x->event_y = (int16_t)k->y; x->state = (uint16_t)k->state; x->same_screen = 1;
        break; }
    case ConfigureNotify: { xcb_configure_notify_event_t *x = (void *)g; x->event = x->window = (uint32_t)e->xconfigure.window;
        x->x = (int16_t)e->xconfigure.x; x->y = (int16_t)e->xconfigure.y; x->width = (uint16_t)e->xconfigure.width; x->height = (uint16_t)e->xconfigure.height; break; }
    case MapNotify: case UnmapNotify: case DestroyNotify: { xcb_map_notify_event_t *x = (void *)g; x->event = x->window = (uint32_t)e->xany.window; break; }
    case ClientMessage: { xcb_client_message_event_t *x = (void *)g; x->format = (uint8_t)e->xclient.format; x->window = (uint32_t)e->xclient.window;
        x->type = (uint32_t)e->xclient.message_type; for (int k = 0; k < 5; k++) x->data.data32[k] = (uint32_t)e->xclient.data.l[k]; break; }
    default: to_xcb_more(e, g);
    }
    return g;
}
static xcb_generic_event_t *xc_poll_for_event(xcb_connection_t *c) { (void)c; pump(0); XEvent e; if (!take_first(&e)) return 0; return to_xcb(&e); }
static xcb_generic_event_t *xc_wait_for_event(xcb_connection_t *c) { (void)c; XEvent e; x_next_event(dpy0, &e); return to_xcb(&e); }
/* an event the program sends itself: XCB's 32 bytes back into X's */
static unsigned xc_send_event(xcb_connection_t *c, uint8_t prop_, xcb_window_t w, uint32_t mask, const char *ev) {
    (void)c; (void)prop_; const xcb_generic_event_t *g = (const void *)ev;
    XEvent e; base_event(&e, g->response_type & 0x7f, w);
    if (e.type == KeyPress || e.type == KeyRelease || e.type == ButtonPress || e.type == ButtonRelease) {
        const xcb_key_press_event_t *k = (const void *)ev;
        e.xkey.keycode = k->detail; e.xkey.state = k->state; e.xkey.x = k->event_x; e.xkey.y = k->event_y; e.xkey.time = k->time;
        e.xkey.root = scr.root; e.xkey.same_screen = True; if (e.type == ButtonPress || e.type == ButtonRelease) e.xbutton.button = k->detail;
    } else if (e.type == SelectionNotify) {
        const xcb_selection_notify_event_t *s = (const void *)ev;
        e.xselection.requestor = s->requestor; e.xselection.selection = s->selection; e.xselection.target = s->target;
        e.xselection.property = s->property; e.xselection.time = s->time;
    } else if (e.type == SelectionRequest) {
        const xcb_selection_request_event_t *s = (const void *)ev;
        e.xselectionrequest.owner = s->owner; e.xselectionrequest.requestor = s->requestor; e.xselectionrequest.selection = s->selection;
        e.xselectionrequest.target = s->target; e.xselectionrequest.property = s->property; e.xselectionrequest.time = s->time;
    } else if (e.type == ClientMessage) {
        const xcb_client_message_event_t *m = (const void *)ev;
        e.xclient.format = m->format; e.xclient.message_type = m->type; for (int k = 0; k < 5; k++) e.xclient.data.l[k] = (long)m->data.data32[k];
    }
    x_send_event(dpy0, w, False, (long)mask, &e);
    return cookie();
}

/* ---------------------------------------------------------------- XCB for Qt's xcb platform plugin */
/* What Qt 5 and Qt 6's libqxcb.so (and the xcb-util helpers it links: icccm, image, keysyms, util, render-util, cursor)
   ask of core XCB beyond the above, measured with tools/lx_census.py on JuffEd (Qt 5) and FeatherPad (Qt 6), Debian 13.
   Requests answer at once as above; a request with a reply makes the reply then, kept by its cookie until the program
   asks for it (a ring of 256: a reply never asked for is dropped when its slot comes round). No X extension is
   present to XCB (xcb_get_extension_data answers "not present" for every one: their libraries are absent stand-ins,
   tools/elf2mac.py ABSENT_LIBS), so Qt takes core requests for everything: core keyboard map, no XInput2, no SHM. */
/* the ring is lx_common.c's (lxc_reply_*): host buffers until asked, copied into the program's malloc then (it frees
   them); one never asked for is freed when its slot is reused, or by xcb_discard_reply */
static unsigned xc_with(void *r) {
    unsigned k = cookie();
    ((xcb_generic_reply_t *)r)->response_type = 1; ((xcb_generic_reply_t *)r)->sequence = (uint16_t)k;
    lxc_reply_keep(k, r);
    return k;
}
static void *xc_take(unsigned ck, xcb_generic_error_t **e) { if (e) *e = 0; return lxc_reply_take(ck, lx_guest_malloc); }
static void *xc_reply(size_t n) { return lxc_reply_new(n); }
static void xc_discard(xcb_connection_t *c, unsigned ck) { (void)c; lxc_reply_drop(ck); }
static unsigned xc_no_op(xcb_connection_t *c) { (void)c; return cookie(); }
static int xc_popcount(uint32_t m) { return __builtin_popcount(m); }
static int xc_str_sizeof(const void *s) { return 1 + ((const uint8_t *)s)[0]; }   /* xcb_str_t: a length byte, then the bytes */
static uint32_t xc_max_request(xcb_connection_t *c) { (void)c; return 4 << 20; }  /* words: big requests, as a server with BIG-REQUESTS offers */

/* the extensions: none present (see above); the answer is the connection's, kept for the program to read */
static xcb_query_extension_reply_t xc_absent_ext = {1, 0, 0, 0, 0, 0, 0, 0};
static const xcb_query_extension_reply_t *xc_get_extension_data(xcb_connection_t *c, xcb_extension_t *ext) { (void)c; (void)ext; return &xc_absent_ext; }
static void xc_prefetch_extension_data(xcb_connection_t *c, xcb_extension_t *ext) { (void)c; (void)ext; }
static unsigned xc_query_extension(xcb_connection_t *c, uint16_t n, const char *name) {
    (void)c; (void)n; (void)name; xcb_query_extension_reply_t *r = xc_reply(sizeof *r); return xc_with(r);
}
static xcb_query_extension_reply_t *xc_query_extension_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }

/* the setup's pixmap formats and the screen's depths and visual: one TrueColor visual of depth 24, as xscr says */
static xcb_format_t xc_formats[3] = {{1, 1, 32, {0}}, {24, 32, 32, {0}}, {32, 32, 32, {0}}};
static struct { xcb_depth_t d; xcb_visualtype_t v; } xc_depth24;
static xcb_visualtype_t *xc_visual(void) {
    if (!xc_depth24.d.depth) {
        xc_depth24.d.depth = 24; xc_depth24.d.visuals_len = 1;
        xc_depth24.v.visual_id = (xcb_visualid_t)vis.visualid; xc_depth24.v._class = XCB_VISUAL_CLASS_TRUE_COLOR;
        xc_depth24.v.bits_per_rgb_value = 8; xc_depth24.v.colormap_entries = 256;
        xc_depth24.v.red_mask = 0xff0000; xc_depth24.v.green_mask = 0xff00; xc_depth24.v.blue_mask = 0xff;
        xscr.allowed_depths_len = 1;
    }
    return &xc_depth24.v;
}
static xcb_format_t *xc_setup_formats(const xcb_setup_t *s) { (void)s; return xc_formats; }
static int xc_setup_formats_length(const xcb_setup_t *s) { (void)s; return 3; }
static xcb_format_iterator_t xc_setup_formats_iterator(const xcb_setup_t *s) { (void)s; xcb_format_iterator_t i = {xc_formats, 3, 0}; return i; }
static void xc_format_next(xcb_format_iterator_t *i) { i->data++; i->rem--; i->index += (int)sizeof(xcb_format_t); }
static xcb_depth_iterator_t xc_allowed_depths(const xcb_screen_t *s) { (void)s; xc_visual(); xcb_depth_iterator_t i = {&xc_depth24.d, 1, 0}; return i; }
static void xc_depth_next(xcb_depth_iterator_t *i) { i->data = 0; i->rem = 0; i->index += (int)sizeof xc_depth24; }
static xcb_visualtype_iterator_t xc_depth_visuals(const xcb_depth_t *d) { (void)d; xcb_visualtype_iterator_t i = {xc_visual(), 1, 0}; return i; }
static void xc_visualtype_next(xcb_visualtype_iterator_t *i) { i->data++; i->rem--; i->index += (int)sizeof(xcb_visualtype_t); }

/* windows */
static unsigned xc_change_window_attributes(xcb_connection_t *c, xcb_window_t w, uint32_t mask, const void *list) {
    (void)c; const uint32_t *l = list; XSetWindowAttributes a; memset(&a, 0, sizeof a); unsigned long vm = 0;
    for (unsigned b = 0, k = 0; b < 15; b++) if (mask & (1u << b)) {
        uint32_t val = l ? l[k++] : 0;
        if ((1u << b) == XCB_CW_BACK_PIXEL) { a.background_pixel = val; vm |= CWBackPixel; }
        if ((1u << b) == XCB_CW_EVENT_MASK) { a.event_mask = (long)val; vm |= CWEventMask; }
        if ((1u << b) == XCB_CW_OVERRIDE_REDIRECT) { a.override_redirect = (Bool)val; vm |= CWOverrideRedirect; }
        if ((1u << b) == XCB_CW_CURSOR) { a.cursor = val; vm |= CWCursor; }
    }
    x_change_window_attributes(dpy0, w, vm, &a); return cookie();
}
static unsigned xc_configure_window(xcb_connection_t *c, xcb_window_t w, uint16_t mask, const void *list) {
    (void)c; const uint32_t *l = list; XWindowChanges ch; memset(&ch, 0, sizeof ch); unsigned m = 0;
    for (unsigned b = 0, k = 0; b < 7; b++) if (mask & (1u << b)) {
        int32_t val = l ? (int32_t)l[k++] : 0;
        switch (1u << b) {
        case XCB_CONFIG_WINDOW_X: ch.x = val; m |= CWX; break;            case XCB_CONFIG_WINDOW_Y: ch.y = val; m |= CWY; break;
        case XCB_CONFIG_WINDOW_WIDTH: ch.width = val; m |= CWWidth; break;  case XCB_CONFIG_WINDOW_HEIGHT: ch.height = val; m |= CWHeight; break;
        case XCB_CONFIG_WINDOW_BORDER_WIDTH: ch.border_width = val; m |= CWBorderWidth; break;
        case XCB_CONFIG_WINDOW_SIBLING: ch.sibling = (Window)(uint32_t)val; m |= CWSibling; break;
        case XCB_CONFIG_WINDOW_STACK_MODE: ch.stack_mode = val; m |= CWStackMode; break;
        }
    }
    x_configure_window(dpy0, w, m, &ch); return cookie();
}
static unsigned xc_reparent_window(xcb_connection_t *c, xcb_window_t w, xcb_window_t parent, int16_t x, int16_t y) {
    (void)c; drawable *d = find(w); if (d) { d->parent = parent; d->x = x; d->y = y; } return cookie();
}
static unsigned xc_clear_area(xcb_connection_t *c, uint8_t exp, xcb_window_t w, int16_t x, int16_t y, uint16_t wd, uint16_t h) {
    (void)c; x_clear_area(dpy0, w, x, y, wd, h, exp); return cookie();
}
static unsigned xc_get_geometry(xcb_connection_t *c, xcb_drawable_t d) {
    (void)c; Window root; int x = 0, y = 0; unsigned w = 0, h = 0, bw = 0, depth = 0;
    xcb_get_geometry_reply_t *r = xc_reply(sizeof *r);
    if (x_get_geometry(dpy0, d, &root, &x, &y, &w, &h, &bw, &depth)) {
        r->root = (xcb_window_t)root; r->x = (int16_t)x; r->y = (int16_t)y; r->width = (uint16_t)w; r->height = (uint16_t)h;
        r->border_width = (uint16_t)bw; r->depth = (uint8_t)depth;
    }
    return xc_with(r);
}
static xcb_get_geometry_reply_t *xc_get_geometry_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }
static unsigned xc_get_window_attributes(xcb_connection_t *c, xcb_window_t w) {
    (void)c; XWindowAttributes a; memset(&a, 0, sizeof a); xcb_get_window_attributes_reply_t *r = xc_reply(sizeof *r);
    if (x_get_window_attributes(dpy0, w, &a)) {
        r->visual = (xcb_visualid_t)vis.visualid; r->_class = XCB_WINDOW_CLASS_INPUT_OUTPUT; r->map_state = (uint8_t)a.map_state;
        r->override_redirect = (uint8_t)a.override_redirect; r->colormap = (xcb_colormap_t)scr.cmap;
        r->all_event_masks = r->your_event_mask = (uint32_t)a.your_event_mask; r->map_is_installed = 1;
    }
    return xc_with(r);
}
static xcb_get_window_attributes_reply_t *xc_get_window_attributes_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }
static unsigned xc_query_tree(xcb_connection_t *c, xcb_window_t w) {
    (void)c; Window root = 0, parent = 0, *kids = 0; unsigned n = 0;
    x_query_tree(dpy0, w, &root, &parent, &kids, &n);
    xcb_query_tree_reply_t *r = xc_reply(sizeof *r + 4 * (size_t)n);
    r->root = (xcb_window_t)root; r->parent = (xcb_window_t)parent; r->children_len = (uint16_t)n; r->length = n;
    for (unsigned k = 0; k < n; k++) ((xcb_window_t *)(r + 1))[k] = (xcb_window_t)kids[k];
    free(kids);
    return xc_with(r);
}
static xcb_query_tree_reply_t *xc_query_tree_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }
static xcb_window_t *xc_query_tree_children(const xcb_query_tree_reply_t *r) { return (xcb_window_t *)(r + 1); }
static int xc_query_tree_children_length(const xcb_query_tree_reply_t *r) { return r->children_len; }
static unsigned xc_translate_coordinates(xcb_connection_t *c, xcb_window_t src, xcb_window_t dst, int16_t x, int16_t y) {
    (void)c; int dx = 0, dy = 0; Window child = 0; xcb_translate_coordinates_reply_t *r = xc_reply(sizeof *r);
    r->same_screen = (uint8_t)x_translate(dpy0, src, dst, x, y, &dx, &dy, &child);
    r->dst_x = (int16_t)dx; r->dst_y = (int16_t)dy; r->child = (xcb_window_t)child;
    return xc_with(r);
}
static xcb_translate_coordinates_reply_t *xc_translate_coordinates_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }
static unsigned xc_query_pointer(xcb_connection_t *c, xcb_window_t w) {
    (void)c; Window root = 0, child = 0; int rx = 0, ry = 0, wx = 0, wy = 0; unsigned mask = 0;
    xcb_query_pointer_reply_t *r = xc_reply(sizeof *r);
    r->same_screen = (uint8_t)x_query_pointer(dpy0, w, &root, &child, &rx, &ry, &wx, &wy, &mask);
    r->root = (xcb_window_t)root; r->child = (xcb_window_t)child; r->root_x = (int16_t)rx; r->root_y = (int16_t)ry;
    r->win_x = (int16_t)wx; r->win_y = (int16_t)wy; r->mask = (uint16_t)mask;
    return xc_with(r);
}
static xcb_query_pointer_reply_t *xc_query_pointer_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }
/* the pointer is the Mac's, which a program does not move (a person moves it): answered, not done */
static unsigned xc_warp_pointer(xcb_connection_t *c, xcb_window_t s, xcb_window_t d, int16_t sx, int16_t sy, uint16_t sw, uint16_t sh, int16_t dx, int16_t dy) {
    (void)c; (void)s; (void)d; (void)sx; (void)sy; (void)sw; (void)sh; (void)dx; (void)dy; return cookie();
}
static unsigned xc_set_input_focus(xcb_connection_t *c, uint8_t revert, xcb_window_t w, uint32_t t) { (void)c; x_set_input_focus(dpy0, w, revert, t); return cookie(); }
static unsigned xc_get_input_focus(xcb_connection_t *c) {
    (void)c; Window w = 0; int rt = 0; x_get_input_focus(dpy0, &w, &rt);
    xcb_get_input_focus_reply_t *r = xc_reply(sizeof *r); r->focus = (xcb_window_t)w; r->revert_to = (uint8_t)rt; return xc_with(r);
}
static xcb_get_input_focus_reply_t *xc_get_input_focus_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }

/* grabs: one process holds the whole display, so a grab always succeeds and changes nothing */
static unsigned xc_grab_pointer(xcb_connection_t *c, uint8_t oe, xcb_window_t w, uint16_t m, uint8_t pm, uint8_t km, xcb_window_t confine, xcb_cursor_t cur, uint32_t t) {
    (void)c; (void)pm; (void)km; (void)confine; (void)cur; (void)t;
    grab_ptr = w; grab_ptr_owner = oe; grab_ptr_mask = m;
    xcb_grab_pointer_reply_t *r = xc_reply(sizeof *r); r->status = XCB_GRAB_STATUS_SUCCESS; return xc_with(r);
}
static xcb_grab_pointer_reply_t *xc_grab_pointer_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }
static unsigned xc_grab_keyboard(xcb_connection_t *c, uint8_t oe, xcb_window_t w, uint32_t t, uint8_t pm, uint8_t km) {
    (void)c; (void)t; (void)pm; (void)km;
    grab_kbd = w; grab_kbd_owner = oe;
    xcb_grab_keyboard_reply_t *r = xc_reply(sizeof *r); r->status = XCB_GRAB_STATUS_SUCCESS; return xc_with(r);
}
static xcb_grab_keyboard_reply_t *xc_grab_keyboard_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }
static unsigned xc_ungrab_pointer(xcb_connection_t *c, uint32_t t) { (void)c; (void)t; grab_ptr = 0; return cookie(); }
static unsigned xc_ungrab_keyboard(xcb_connection_t *c, uint32_t t) { (void)c; (void)t; grab_kbd = 0; return cookie(); }
static unsigned xc_grab_server(xcb_connection_t *c) { (void)c; return cookie(); }
static unsigned xc_bell(xcb_connection_t *c, int8_t pct) { (void)c; (void)pct; return cookie(); }
static unsigned xc_change_keyboard_control(xcb_connection_t *c, uint32_t m, const void *l) { (void)c; (void)m; (void)l; return cookie(); }

/* properties */
static unsigned xc_get_property(xcb_connection_t *c, uint8_t del, xcb_window_t w, xcb_atom_t p, xcb_atom_t t, uint32_t off, uint32_t len) {
    (void)c; Atom type = 0; int fmt = 0; unsigned long n = 0, after = 0; unsigned char *data = 0;
    x_get_window_property(dpy0, w, p, (long)off, (long)len, (Bool)del, t ? t : AnyPropertyType, &type, &fmt, &n, &after, &data);
    size_t bytes = fmt == 32 ? 4 * n : fmt == 16 ? 2 * n : n;
    xcb_get_property_reply_t *r = xc_reply(sizeof *r + bytes + 4);
    r->type = (xcb_atom_t)type; r->format = (uint8_t)fmt; r->value_len = (uint32_t)n; r->bytes_after = (uint32_t)after;
    r->length = (uint32_t)((bytes + 3) / 4);
    if (data && fmt == 32) for (unsigned long k = 0; k < n; k++) ((uint32_t *)(r + 1))[k] = (uint32_t)((long *)data)[k];   /* Xlib's longs back to 32 bits */
    else if (data) memcpy(r + 1, data, bytes);
    free(data);
    return xc_with(r);
}
static xcb_get_property_reply_t *xc_get_property_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }
static void *xc_get_property_value(const xcb_get_property_reply_t *r) { return (void *)(r + 1); }
static int xc_get_property_value_length(const xcb_get_property_reply_t *r) { return (int)(r->format == 32 ? 4 * r->value_len : r->format == 16 ? 2 * r->value_len : r->value_len); }
static unsigned xc_delete_property(xcb_connection_t *c, xcb_window_t w, xcb_atom_t p) { (void)c; x_delete_property(dpy0, w, p); return cookie(); }
static unsigned xc_get_atom_name(xcb_connection_t *c, xcb_atom_t a) {
    (void)c; const char *n = atom_name(a); size_t l = n ? strlen(n) : 0;
    xcb_get_atom_name_reply_t *r = xc_reply(sizeof *r + l + 1); r->name_len = (uint16_t)l; r->length = (uint32_t)((l + 3) / 4);
    if (n) memcpy(r + 1, n, l);
    return xc_with(r);
}
static xcb_get_atom_name_reply_t *xc_get_atom_name_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }
static char *xc_get_atom_name_name(const xcb_get_atom_name_reply_t *r) { return (char *)(r + 1); }
static int xc_get_atom_name_name_length(const xcb_get_atom_name_reply_t *r) { return r->name_len; }

/* ---------------------------------------------------------------- selections, the Mac's pasteboard, drag and drop */
/* The program's windows own selections by atom (owners[]); a conversion asked of an owner reaches it as a
   SelectionRequest, as a server forwards it. All the program's windows are one client, so a window taking a selection
   from another of them gets no SelectionClear (X sends that only across clients). Two windows of the layer stand for
   the Mac: MAC_CLIP_WIN (the pasteboard, and the layer's PRIMARY buffer) and MAC_DND_WIN (the source of a drop from the
   Mac).
   Copy out: when the program takes CLIPBOARD, PRIMARY or XdndSelection (a drag starting), the layer asks the owner at
   once, as a clipboard manager would: TARGETS, then each kind it keeps (text; for CLIPBOARD also HTML and PNG; for a
   drag also the uri-list), one at a time, into a property of MAC_CLIP_WIN per selection. An answer of type INCR
   (ICCCM 2.7.2, data too large for one request: GTK past 256 KB) is read piece by piece, the layer deleting the
   property after each, to an end of zero length; at most 256 MB. CLIPBOARD's kinds then go onto the Mac's pasteboard
   together; PRIMARY's text stays in the layer (its X-side buffer: selecting never replaces what the person copied on
   the Mac), and answers PRIMARY once no window owns it; a drag's are handed to the Mac as the drag leaves the window.
   Paste in: CLIPBOARD with no owner in the program, or once another Mac app copied (the owner then gets
   SelectionClear), is the Mac's: TARGETS and each kind the pasteboard holds are answered from it; more than 256 KB goes
   as INCR, a piece each time the requestor deletes the property. A drop from the Mac goes through XDND (Enter,
   Position, then Drop once the program's Status accepts it), its data answered the same way as XdndSelection. */
#define INCR_CHUNK (256u << 10)
#define FETCH_MAX (256u << 20)
enum { K_TEXT, K_HTML, K_PNG, K_URIS, NK };
static struct { Atom sel; Window owner; } owners[8];
static long clip_count = -1;                 /* the pasteboard's change count when the program last took or set it */
static unsigned char *prim_buf; static size_t prim_n;
static struct { unsigned char *d[NK]; size_t n[NK]; Window target; int state, accepted, drop; Time t; } dnd_in;
/* state 1: entered (Position sent at each move; accepted: the program's last XdndStatus), 2: dropped. drop: the Mac
   let go before the program said yes or no: Drop (or Leave) goes when its Status comes */
typedef struct {
    Atom sel, pa; Window owner; int busy, ready, stage;   /* stage 0: TARGETS asked, 1: the kinds */
    Atom want[NK]; int kind[NK]; int nwant, at;            /* at: the next to ask (want[at - 1] is in flight) */
    int incr; unsigned char *buf; size_t n;
    unsigned char *got[NK]; size_t gotn[NK];
} fetch;
static fetch fx[3];                          /* CLIPBOARD, PRIMARY, XdndSelection */
static Time mac_time[3];                     /* when the Mac's side came to own each (TIMESTAMP) */
static struct { Window req; Atom pa, type; unsigned char *d; size_t n, off; int last; } incr_out[4];

static Atom A(const char *n) { return atom_of(n, 1); }
static int fetch_index(Atom sel) { return sel == A("CLIPBOARD") ? 0 : sel == XA_PRIMARY ? 1 : sel == A("XdndSelection") ? 2 : -1; }
static void fetch_clear(fetch *f) {
    for (int k = 0; k < NK; k++) { free(f->got[k]); f->got[k] = 0; f->gotn[k] = 0; }
    free(f->buf); f->buf = 0; f->n = 0; f->incr = f->busy = f->ready = f->stage = f->nwant = f->at = 0;
}
static void fetch_ask(fetch *f, Atom target) {
    XEvent e; base_event(&e, SelectionRequest, f->owner);
    e.xselectionrequest.owner = f->owner; e.xselectionrequest.requestor = MAC_CLIP_WIN; e.xselectionrequest.selection = f->sel;
    e.xselectionrequest.target = target; e.xselectionrequest.property = f->pa; e.xselectionrequest.time = now_ms();
    push_event(&e);
}
static void fetch_start(int i, Atom sel, Window owner) {
    fetch *f = &fx[i]; fetch_clear(f);
    char pn[32]; snprintf(pn, sizeof pn, "DAISY_SELECTION_%d", i);
    f->sel = sel; f->owner = owner; f->pa = A(pn); f->busy = 1;
    fetch_ask(f, A("TARGETS"));
}
static void fetch_want(fetch *f, Atom a, int kind) { if (f->nwant < NK) { f->want[f->nwant] = a; f->kind[f->nwant++] = kind; } }
/* what to ask for, from the owner's TARGETS (n < 0: it gave none; then UTF8_STRING, and a drag's uri-list) */
static void fetch_plan(int i, const Atom *offer, int n) {
    fetch *f = &fx[i]; f->stage = 1; f->nwant = f->at = 0;
    if (n < 0) { if (i == 2) fetch_want(f, A("text/uri-list"), K_URIS); fetch_want(f, A("UTF8_STRING"), K_TEXT); return; }
    #define OFFERED(a_) ({ Atom q_ = (a_); int y_ = 0; for (int j_ = 0; j_ < n; j_++) if (offer[j_] == q_) y_ = 1; y_; })
    if (i == 2 && OFFERED(A("text/uri-list"))) fetch_want(f, A("text/uri-list"), K_URIS);
    static const char *const text[] = {"UTF8_STRING", "text/plain;charset=utf-8", "STRING", "TEXT", "text/plain"};
    for (unsigned k = 0; k < sizeof text / sizeof *text; k++) if (OFFERED(A(text[k]))) { fetch_want(f, A(text[k]), K_TEXT); break; }
    if (i == 0 && OFFERED(A("text/html"))) fetch_want(f, A("text/html"), K_HTML);
    if (i == 0 && OFFERED(A("image/png"))) fetch_want(f, A("image/png"), K_PNG);
    #undef OFFERED
}
static void fetch_done(int i) {
    fetch *f = &fx[i]; f->busy = 0; f->ready = 1;
    if (i == 0 && (f->got[K_TEXT] || f->got[K_HTML] || f->got[K_PNG])) {
        mx_paste_put((const char *)f->got[K_TEXT], f->gotn[K_TEXT], (const char *)f->got[K_HTML], f->gotn[K_HTML], f->got[K_PNG], f->gotn[K_PNG]);
        clip_count = mx_paste_count();
        if (x11_trace()) fprintf(stderr, "x11: the program's copy onto the Mac's pasteboard: text %zu, html %zu, png %zu bytes\n",
                                 f->gotn[K_TEXT], f->gotn[K_HTML], f->gotn[K_PNG]);
    }
    if (i == 1) {
        free(prim_buf); prim_buf = f->got[K_TEXT]; prim_n = f->gotn[K_TEXT]; f->got[K_TEXT] = 0; f->gotn[K_TEXT] = 0;
        if (x11_trace()) fprintf(stderr, "x11: PRIMARY kept in the layer, %zu bytes\n", prim_n);
    }
    if (i == 2 && x11_trace()) fprintf(stderr, "x11: the program's drag: uri-list %zu, text %zu bytes\n", f->gotn[K_URIS], f->gotn[K_TEXT]);
}
static void fetch_next(int i) { fetch *f = &fx[i]; if (f->at < f->nwant) fetch_ask(f, f->want[f->at++]); else fetch_done(i); }
/* ICCCM 2.6.2: STRING is ISO Latin-1, not UTF-8 - converted at the boundary both ways (a character Latin-1 lacks
   becomes '?') */
static unsigned char *latin1_to_utf8(const unsigned char *d, size_t n, size_t *out) {
    unsigned char *o = malloc(2 * n + 1); size_t k = 0;
    for (size_t j = 0; j < n; j++) { if (d[j] < 0x80) o[k++] = d[j]; else { o[k++] = (unsigned char)(0xc0 | d[j] >> 6); o[k++] = (unsigned char)(0x80 | (d[j] & 0x3f)); } }
    o[k] = 0; *out = k; return o;
}
static size_t utf8_to_latin1(unsigned char *d, size_t n) {   /* in place: never longer */
    size_t k = 0;
    for (size_t j = 0; j < n; ) {
        unsigned c = d[j], len = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 ? 4 : 1;
        if (j + len > n) len = 1;
        unsigned cp = len == 1 ? c : len == 2 ? ((c & 0x1f) << 6 | (d[j + 1] & 0x3f)) : 0x100;
        d[k++] = cp < 0x100 ? (unsigned char)cp : '?'; j += len;
    }
    d[k] = 0; return k;
}
static void fetch_keep(fetch *f, unsigned char *d, size_t n) {
    int k = f->at > 0 ? f->kind[f->at - 1] : K_TEXT;
    if (f->at > 0 && f->want[f->at - 1] == XA_STRING && d) { size_t m; unsigned char *u = latin1_to_utf8(d, n, &m); free(d); d = u; n = m; }
    free(f->got[k]); f->got[k] = d; f->gotn[k] = n;
}
/* the owner's SelectionNotify to MAC_CLIP_WIN: its answer is in the property (None: it has none of that target) */
static void fetch_answer(Atom sel, Atom target, Atom pa) {
    int i = fetch_index(sel); if (i < 0) return;
    fetch *f = &fx[i]; (void)target;
    if (!f->busy || f->incr) return;
    Atom type = 0; int fmt = 0; unsigned long n = 0, after = 0; unsigned char *data = 0;
    if (pa) x_get_window_property(dpy0, MAC_CLIP_WIN, pa, 0, 1L << 28, False, AnyPropertyType, &type, &fmt, &n, &after, &data);
    if (f->stage == 0) {
        Atom offer[64]; int no = -1;
        if (data && fmt == 32) { no = n < 64 ? (int)n : 64; for (int k = 0; k < no; k++) offer[k] = (Atom)((long *)data)[k]; }
        free(data); if (pa) x_delete_property(dpy0, MAC_CLIP_WIN, pa);
        fetch_plan(i, offer, no); fetch_next(i); return;
    }
    if (pa && type == A("INCR")) {   /* in pieces: deleting the property asks for the first */
        free(data); f->incr = 1; free(f->buf); f->buf = 0; f->n = 0;
        x_delete_property(dpy0, MAC_CLIP_WIN, pa); return;
    }
    if (data && fmt == 8 && n) fetch_keep(f, data, n); else free(data);
    if (pa) x_delete_property(dpy0, MAC_CLIP_WIN, pa);
    fetch_next(i);
}
/* a piece of an INCR answer: the owner wrote the property of MAC_CLIP_WIN again (length 0: the end) */
static void fetch_piece(Atom pa) {
    for (int i = 0; i < 3; i++) {
        fetch *f = &fx[i]; if (!f->busy || !f->incr || f->pa != pa) continue;
        drawable *d = find(MAC_CLIP_WIN); prop *p = d ? find_prop(d, pa) : 0;
        size_t len = p && p->format == 8 ? p->n : 0;
        if (len && f->n + len > FETCH_MAX) {
            fprintf(stderr, "x11: a selection over %u MB was not taken\n", FETCH_MAX >> 20);
            fetch_clear(f); x_delete_property(dpy0, MAC_CLIP_WIN, pa); return;
        }
        if (len) {
            f->buf = realloc(f->buf, f->n + len + 1); memcpy(f->buf + f->n, p->data, len); f->n += len; f->buf[f->n] = 0;
            x_delete_property(dpy0, MAC_CLIP_WIN, pa);
        } else {
            fetch_keep(f, f->buf, f->n); f->buf = 0; f->n = 0; f->incr = 0;
            x_delete_property(dpy0, MAC_CLIP_WIN, pa);
            fetch_next(i);
        }
        return;
    }
}

static void dnd_in_end(void);
static Window sel_owner(Atom sel) {
    for (int k = 0; k < 8; k++) if (owners[k].sel == sel && owners[k].owner) {
        if (sel == A("CLIPBOARD") && owners[k].owner != MAC_CLIP_WIN && mx_paste_count() != clip_count) {
            /* another Mac program copied since: the program's ownership ends (SelectionClear), the Mac owns it */
            XEvent e; base_event(&e, SelectionClear, owners[k].owner); e.xselectionclear.selection = sel; e.xselectionclear.time = now_ms();
            push_event(&e); owners[k].owner = 0; break;
        }
        return owners[k].owner;
    }
    int i = fetch_index(sel); Window m = 0;
    if (sel == A("CLIPBOARD")) m = mx_paste_kinds() ? MAC_CLIP_WIN : 0;
    else if (sel == XA_PRIMARY) m = prim_buf ? MAC_CLIP_WIN : 0;
    if (i >= 0) { if (!m) mac_time[i] = 0; else if (!mac_time[i]) mac_time[i] = now_ms(); }   /* TIMESTAMP: since the Mac's side has it */
    return m;
}
static void sel_set_owner(Window owner, Atom sel, Time t) {
    (void)t; int k = 0;
    while (k < 8 && owners[k].sel && owners[k].sel != sel) k++;
    if (k == 8) return;
    owners[k].sel = sel; owners[k].owner = owner;
    int i = fetch_index(sel);
    if (i < 0) return;
    mac_time[i] = owner == MAC_DND_WIN || owner == MAC_CLIP_WIN ? (t ? t : now_ms()) : 0;
    if (owner && owner != MAC_DND_WIN && owner != MAC_CLIP_WIN) { if (i == 0) clip_count = mx_paste_count(); fetch_start(i, sel, owner); }
    else if (!owner && fx[i].busy) fetch_clear(&fx[i]);
}
/* a window going away gives up what it owns, and a transfer to it ends */
static void sel_window_gone(Window w) {
    for (int k = 0; k < 8; k++) if (owners[k].owner == w) owners[k].owner = 0;
    for (int i = 0; i < 3; i++) if (fx[i].owner == w && fx[i].busy) fetch_clear(&fx[i]);
    for (int k = 0; k < 4; k++) if (incr_out[k].d && incr_out[k].req == w) { free(incr_out[k].d); memset(&incr_out[k], 0, sizeof incr_out[k]); }
    if (dnd_in.state && dnd_in.target == w) dnd_in_end();
}

/* the Mac's side as an owner: CLIPBOARD from the pasteboard, PRIMARY from the layer's buffer, XdndSelection from a drop */
static int mac_kinds(Atom sel) {
    int k = 0;
    if (sel == A("CLIPBOARD")) { int m = mx_paste_kinds(); if (m & MX_TEXT) k |= 1 << K_TEXT; if (m & MX_HTML) k |= 1 << K_HTML; if (m & MX_PNG) k |= 1 << K_PNG; }
    else if (sel == XA_PRIMARY) { if (prim_buf) k |= 1 << K_TEXT; }
    else if (sel == A("XdndSelection")) { for (int j = 0; j < NK; j++) if (dnd_in.d[j]) k |= 1 << j; }
    return k;
}
static unsigned char *mac_data(Atom sel, int kind, size_t *n) {
    if (sel == A("CLIPBOARD")) return mx_paste_data(kind == K_TEXT ? MX_TEXT : kind == K_HTML ? MX_HTML : MX_PNG, n);
    const unsigned char *s = 0; *n = 0;
    if (sel == XA_PRIMARY && kind == K_TEXT) { s = prim_buf; *n = prim_n; }
    else if (sel == A("XdndSelection")) { s = dnd_in.d[kind]; *n = dnd_in.n[kind]; }
    if (!s) return 0;
    unsigned char *c = malloc(*n + 1); memcpy(c, s, *n); c[*n] = 0; return c;
}
static int target_kind(Atom t) {
    static const char *const text[] = {"UTF8_STRING", "text/plain;charset=utf-8", "STRING", "TEXT", "text/plain", "COMPOUND_TEXT"};
    for (unsigned k = 0; k < sizeof text / sizeof *text; k++) if (t == A(text[k])) return K_TEXT;
    return t == A("text/html") ? K_HTML : t == A("image/png") ? K_PNG : t == A("text/uri-list") ? K_URIS : -1;
}
static void incr_out_start(Window req, Atom pa, Atom type, unsigned char *d, size_t n) {
    int s = 0; while (s < 4 && incr_out[s].d) s++;
    if (s == 4) { s = 0; free(incr_out[0].d); }   /* four at once at most: the oldest is given up */
    incr_out[s].req = req; incr_out[s].pa = pa; incr_out[s].type = type; incr_out[s].d = d; incr_out[s].n = n; incr_out[s].off = 0; incr_out[s].last = 0;
    long size = (long)n;
    x_change_property(dpy0, req, pa, A("INCR"), 32, PropModeReplace, (unsigned char *)&size, 1);
}
/* the requestor deleted a property: if it is an INCR transfer's, the next piece (after the last, an empty one) */
static void incr_out_deleted(Window w, Atom pa) {
    for (int s = 0; s < 4; s++) {
        if (!incr_out[s].d || incr_out[s].req != w || incr_out[s].pa != pa) continue;
        if (incr_out[s].last) { free(incr_out[s].d); memset(&incr_out[s], 0, sizeof incr_out[s]); return; }
        size_t c = incr_out[s].n - incr_out[s].off; if (c > INCR_CHUNK) c = INCR_CHUNK;
        if (!c) incr_out[s].last = 1;
        unsigned char *at = incr_out[s].d + incr_out[s].off; incr_out[s].off += c;
        x_change_property(dpy0, w, pa, incr_out[s].type, 8, PropModeReplace, at, (int)c);
        return;
    }
}
/* one conversion by the Mac's side into req's property pa: 1 done, 0 not a target it has */
static int mac_convert(Window req, Atom sel, Atom target, Atom pa) {
    int kinds = mac_kinds(sel), k = target_kind(target), i = fetch_index(sel);
    if (target == A("TARGETS")) {
        long l[14]; int n = 0; l[n++] = (long)A("TARGETS"); l[n++] = (long)A("TIMESTAMP"); l[n++] = (long)A("MULTIPLE");
        if (kinds & 1 << K_URIS) l[n++] = (long)A("text/uri-list");
        if (kinds & 1 << K_TEXT) { l[n++] = (long)A("UTF8_STRING"); l[n++] = (long)A("text/plain;charset=utf-8"); l[n++] = (long)A("STRING"); l[n++] = (long)A("TEXT"); l[n++] = (long)A("text/plain"); }
        if (kinds & 1 << K_HTML) l[n++] = (long)A("text/html");
        if (kinds & 1 << K_PNG) l[n++] = (long)A("image/png");
        x_change_property(dpy0, req, pa, XA_ATOM, 32, PropModeReplace, (unsigned char *)l, n); return 1;
    }
    if (target == A("TIMESTAMP")) {   /* ICCCM 2.6.2: the time the owner took the selection, an INTEGER */
        long tm = (long)(i >= 0 ? mac_time[i] : 0);
        x_change_property(dpy0, req, pa, XA_INTEGER, 32, PropModeReplace, (unsigned char *)&tm, 1); return 1;
    }
    if (k < 0 || !(kinds & 1 << k)) return 0;
    size_t n = 0; unsigned char *d = mac_data(sel, k, &n);
    if (!d) return 0;
    Atom type = target == A("TEXT") || target == A("COMPOUND_TEXT") ? A("UTF8_STRING") : target;
    if (target == XA_STRING) n = utf8_to_latin1(d, n);
    if (n > INCR_CHUNK) incr_out_start(req, pa, type, d, n);
    else { x_change_property(dpy0, req, pa, type, 8, PropModeReplace, d, (int)n); free(d); }
    return 1;
}
static void mac_answer(Window req, Atom sel, Atom target, Atom pa, Time t) {
    if (!pa) pa = target;
    int ok;
    if (target == A("MULTIPLE")) {
        /* ICCCM 2.6.2: pa holds (target, property) ATOM_PAIRs; each is converted, and a pair that fails gets None for its
           property, written back before the one SelectionNotify */
        Atom type = 0; int fmt = 0; unsigned long n = 0, after = 0; unsigned char *data = 0;
        x_get_window_property(dpy0, req, pa, 0, 1L << 20, False, AnyPropertyType, &type, &fmt, &n, &after, &data);
        ok = data && fmt == 32 && n >= 2;
        if (ok) {
            long *l = (long *)data;
            for (unsigned long j = 0; j + 1 < n; j += 2)
                if (!l[j + 1] || (Atom)l[j] == A("MULTIPLE") || !mac_convert(req, sel, (Atom)l[j], (Atom)l[j + 1])) l[j + 1] = None;
            x_change_property(dpy0, req, pa, type, 32, PropModeReplace, data, (int)n);
        }
        free(data);
    } else ok = mac_convert(req, sel, target, pa);
    XEvent e; base_event(&e, SelectionNotify, req); e.xselection.requestor = req; e.xselection.selection = sel; e.xselection.target = target;
    e.xselection.property = ok ? pa : None; e.xselection.time = t;
    push_event(&e);
}
/* a conversion asked of the owner (SelectionRequest to it); with no owner, the requestor is told at once (property None) */
static void sel_convert(Window req, Atom sel, Atom target, Atom pa, Time t) {
    Window owner = sel_owner(sel);
    if (owner == MAC_CLIP_WIN || owner == MAC_DND_WIN) { mac_answer(req, sel, target, pa, t); return; }
    XEvent e;
    if (owner) {
        base_event(&e, SelectionRequest, owner); e.xselectionrequest.owner = owner; e.xselectionrequest.requestor = req;
        e.xselectionrequest.selection = sel; e.xselectionrequest.target = target; e.xselectionrequest.property = pa; e.xselectionrequest.time = t;
    } else {
        base_event(&e, SelectionNotify, req); e.xselection.requestor = req; e.xselection.selection = sel; e.xselection.target = target;
        e.xselection.property = None; e.xselection.time = t;
    }
    push_event(&e);
}

/* XDND with the Mac (freedesktop XDND, version up to 5) */
static long xdnd_version(Window w) {
    drawable *d = find(w); prop *p = d ? find_prop(d, A("XdndAware")) : 0;
    return p && p->n && p->format == 32 ? ((long *)p->data)[0] : 0;
}
static Window xdnd_target(Window w) {   /* the window itself, else the top-level window it is in, that takes drops */
    for (drawable *d = find(w); d; d = d->parent && d->parent != scr.root ? find(d->parent) : 0) if (xdnd_version(d->id) > 0) return d->id;
    return 0;
}
static void dnd_send(Window to, const char *msg, long l1, long l2, long l3, long l4) {
    XEvent e; base_event(&e, ClientMessage, to); e.xclient.message_type = A(msg); e.xclient.format = 32;
    e.xclient.data.l[0] = (long)MAC_DND_WIN; e.xclient.data.l[1] = l1; e.xclient.data.l[2] = l2; e.xclient.data.l[3] = l3; e.xclient.data.l[4] = l4;
    push_event(&e);
}
static void dnd_in_end(void) {
    for (int k = 0; k < NK; k++) { free(dnd_in.d[k]); dnd_in.d[k] = 0; dnd_in.n[k] = 0; }
    dnd_in.state = dnd_in.accepted = dnd_in.drop = 0; dnd_in.target = 0;
    for (int k = 0; k < 8; k++) if (owners[k].sel == A("XdndSelection") && owners[k].owner == MAC_DND_WIN) owners[k].owner = 0;
}
int x11_drop_accepts(uint64_t win) { return xdnd_target((Window)win) != 0; }
static void dnd_position(Window win, int x, int y) {
    drawable *d = find(win); if (!d || !dnd_in.state) return;
    int rx = d->x + x, ry = d->y + y;
    dnd_send(dnd_in.target, "XdndPosition", 0, ((long)rx << 16) | (ry & 0xffff), (long)now_ms(), (long)A("XdndActionCopy"));
}
/* the Mac's drag comes over the window: XdndEnter with the types it carries, and its first XdndPosition */
int x11_drag_enter(uint64_t win, int x, int y, const char *uris, const char *text) {
    Window t = xdnd_target((Window)win);
    if (!t || (!uris && !text)) return 0;
    if (dnd_in.state) dnd_in_end();
    if (uris) { dnd_in.n[K_URIS] = strlen(uris); dnd_in.d[K_URIS] = (unsigned char *)strdup(uris); }
    if (text) { dnd_in.n[K_TEXT] = strlen(text); dnd_in.d[K_TEXT] = (unsigned char *)strdup(text); }
    sel_set_owner(MAC_DND_WIN, A("XdndSelection"), now_ms());
    long v = xdnd_version(t); if (v > 5) v = 5;
    Atom ty[3] = {0, 0, 0}; int n = 0;
    if (uris) ty[n++] = A("text/uri-list");
    if (text) { ty[n++] = A("UTF8_STRING"); ty[n++] = A("text/plain;charset=utf-8"); }
    dnd_send(t, "XdndEnter", v << 24, (long)ty[0], (long)ty[1], (long)ty[2]);
    dnd_in.target = t; dnd_in.state = 1; dnd_in.accepted = 0; dnd_in.drop = 0;
    dnd_position((Window)win, x, y);
    if (x11_trace()) fprintf(stderr, "x11: a drag from the Mac enters %#lx at %d,%d (XDND %ld)\n", (unsigned long)t, x, y, v);
    return 1;
}
/* each move over the window: XdndPosition; the answer is the program's last XdndStatus */
int x11_drag_motion(uint64_t win, int x, int y) {
    if (dnd_in.state != 1) return 0;
    dnd_position((Window)win, x, y);
    return dnd_in.accepted;
}
void x11_drag_leave(uint64_t win) {
    (void)win;
    if (dnd_in.state == 1 && !dnd_in.drop) { dnd_send(dnd_in.target, "XdndLeave", 0, 0, 0, 0); dnd_in_end(); }
}
/* the Mac lets go: XdndDrop if the program's last Status accepted, else when its Status comes. With no drag entered
   (DAISY_X11_TEST's d step), the enter and one position come first. */
void x11_drop(uint64_t win, int x, int y, const char *uris, const char *text) {
    if (dnd_in.state != 1 && !x11_drag_enter(win, x, y, uris, text)) return;
    if (dnd_in.accepted) { dnd_send(dnd_in.target, "XdndDrop", 0, (long)now_ms(), 0, 0); dnd_in.state = 2; }
    else dnd_in.drop = 1;
    if (x11_trace()) fprintf(stderr, "x11: a drop from the Mac onto %#lx at %d,%d\n", (unsigned long)dnd_in.target, x, y);
}
/* the program's XDND messages to the Mac's side: Status (with the Mac already let go: Drop, or Leave), Finished */
static void dnd_message(const XEvent *e) {
    Atom m = e->xclient.message_type;
    if (m == A("XdndStatus") && dnd_in.state == 1) {
        dnd_in.accepted = (int)(e->xclient.data.l[1] & 1);
        if (dnd_in.drop) {
            if (dnd_in.accepted) { dnd_send(dnd_in.target, "XdndDrop", 0, (long)now_ms(), 0, 0); dnd_in.state = 2; }
            else { dnd_send(dnd_in.target, "XdndLeave", 0, 0, 0, 0); dnd_in_end(); }
        }
        if (x11_trace()) fprintf(stderr, "x11: XdndStatus: %s\n", dnd_in.accepted ? "accepts" : "refuses");
    } else if (m == A("XdndFinished")) dnd_in_end();
}
/* an event the program sends to one of the Mac's windows */
static void mac_event(Window w, const XEvent *e) {
    if (w == MAC_CLIP_WIN && e->type == SelectionNotify) fetch_answer(e->xselection.selection, e->xselection.target, e->xselection.property);
    else if (w == MAC_DND_WIN && e->type == ClientMessage) dnd_message(e);
}
int x11_drag_out(uint64_t win, char **uris, char **text) {
    (void)win; fetch *f = &fx[2]; *uris = *text = 0;
    if (!f->ready || !(button_state & Button1Mask) || sel_owner(A("XdndSelection")) != f->owner) return 0;
    if (f->got[K_URIS]) *uris = strndup((const char *)f->got[K_URIS], f->gotn[K_URIS]);
    if (f->got[K_TEXT]) *text = strndup((const char *)f->got[K_TEXT], f->gotn[K_TEXT]);
    return *uris || *text;
}
void x11_drag_out_done(uint64_t win, int x, int y) {
    x11_button(win, 0, 1, Button1Mask, x, y); button_state = 0;   /* the program's drag ends with the button's release */
    fx[2].ready = 0;
}
static int x_set_selection_owner(Display *dp, Atom sel, Window owner, Time t) { (void)dp; sel_set_owner(owner, sel, t); return 1; }
static Window x_get_selection_owner(Display *dp, Atom sel) { (void)dp; return sel_owner(sel); }
static int x_convert_selection(Display *dp, Atom sel, Atom target, Atom pa, Window req, Time t) { (void)dp; sel_convert(req, sel, target, pa, t); return 1; }

/* XCB's selection requests */
static unsigned xc_set_selection_owner(xcb_connection_t *c, xcb_window_t owner, xcb_atom_t sel, uint32_t t) { (void)c; sel_set_owner(owner, sel, t); return cookie(); }
static unsigned xc_get_selection_owner(xcb_connection_t *c, xcb_atom_t sel) {
    (void)c; xcb_get_selection_owner_reply_t *r = xc_reply(sizeof *r); r->owner = (xcb_window_t)sel_owner(sel); return xc_with(r);
}
static xcb_get_selection_owner_reply_t *xc_get_selection_owner_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }
static unsigned xc_convert_selection(xcb_connection_t *c, xcb_window_t req, xcb_atom_t sel, xcb_atom_t target, xcb_atom_t pa, uint32_t t) {
    (void)c; sel_convert(req, sel, target, pa, t); return cookie();
}

/* pixmaps, colormaps, cursors, fonts: pixmaps are drawables; colormaps the one TrueColor map; cursors and fonts ids */
static unsigned xc_create_pixmap(xcb_connection_t *c, uint8_t depth, xcb_pixmap_t pid, xcb_drawable_t d, uint16_t w, uint16_t h) {
    (void)c; (void)d; drawable *p = new_drawable(pid, w ? w : 1, h ? h : 1, 0); p->depth = depth; return cookie();
}
static unsigned xc_free_pixmap(xcb_connection_t *c, xcb_pixmap_t p) { (void)c; x_free_pixmap(dpy0, p); return cookie(); }
static unsigned xc_copy_area(xcb_connection_t *c, xcb_drawable_t s, xcb_drawable_t d, xcb_gcontext_t gc, int16_t sx, int16_t sy, int16_t dx, int16_t dy, uint16_t w, uint16_t h) {
    (void)c; x_copy_area(dpy0, s, d, (GC)xc_gc(gc), sx, sy, w, h, dx, dy); return cookie();
}
/* a ZPixmap of 32 bits per pixel (the only format the setup offers at depth 24 and 32), rows padded to 32 bits */
static unsigned xc_put_image(xcb_connection_t *c, uint8_t fmt, xcb_drawable_t d, xcb_gcontext_t gc, uint16_t w, uint16_t h, int16_t x, int16_t y,
                             uint8_t pad, uint8_t depth, uint32_t len, const uint8_t *data) {
    (void)c; (void)gc; (void)pad; (void)len;
    drawable *dd = find(d);
    if (!dd || !w || !h) return cookie();
    if (fmt == XCB_IMAGE_FORMAT_Z_PIXMAP && depth >= 24) {
        XImage *im = img_new(w, h, (char *)data, 0); put_image(dd, im, 0, 0, x, y, w, h); free(im);
        if (x11_trace()) {   /* a test's evidence that the program drew: how many pixels differ from the first */
            unsigned diff = 0; const uint32_t *px = (const uint32_t *)data;
            for (size_t k = 0; k < (size_t)w * h; k++) diff += (px[k] & 0xffffff) != (px[0] & 0xffffff);
            fprintf(stderr, "x11: xcb_put_image %#x %ux%u at %d,%d, %u pixels unlike the first\n", (unsigned)d, w, h, x, y, diff);
        }
    } else if (depth == 1) {   /* a bitmap (XY): set pixels white, clear black, each row padded to 32 bits */
        size_t bpl = ((size_t)w + 31) / 32 * 4;
        for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) {
            int bit = (data[j * bpl + i / 8] >> (i % 8)) & 1, sx = x + i, sy = y + j;
            if (sx >= 0 && sy >= 0 && sx < dd->w && sy < dd->h) dd->px[(size_t)sy * dd->w + sx] = bit ? 0xffffff : 0;
        }
    }
    return cookie();
}
static unsigned xc_create_colormap(xcb_connection_t *c, uint8_t alloc, xcb_colormap_t m, xcb_window_t w, xcb_visualid_t v) { (void)c; (void)alloc; (void)m; (void)w; (void)v; return cookie(); }
static unsigned xc_free_id(xcb_connection_t *c, uint32_t id) { (void)c; (void)id; return cookie(); }
static unsigned xc_create_cursor(xcb_connection_t *c, xcb_cursor_t cid, xcb_pixmap_t src, xcb_pixmap_t mask, uint16_t fr, uint16_t fg, uint16_t fb,
                                 uint16_t br, uint16_t bg_, uint16_t bb, uint16_t x, uint16_t y) {
    (void)c; (void)cid; (void)src; (void)mask; (void)fr; (void)fg; (void)fb; (void)br; (void)bg_; (void)bb; (void)x; (void)y; return cookie();
}
static unsigned xc_create_glyph_cursor(xcb_connection_t *c, xcb_cursor_t cid, xcb_font_t sf, xcb_font_t mf, uint16_t sc, uint16_t mc,
                                       uint16_t fr, uint16_t fg, uint16_t fb, uint16_t br, uint16_t bg_, uint16_t bb) {
    (void)c; (void)cid; (void)sf; (void)mf; (void)sc; (void)mc; (void)fr; (void)fg; (void)fb; (void)br; (void)bg_; (void)bb; return cookie();
}
static unsigned xc_open_font(xcb_connection_t *c, xcb_font_t fid, uint16_t n, const char *name) { (void)c; (void)fid; (void)n; (void)name; return cookie(); }
static unsigned xc_set_clip_rectangles(xcb_connection_t *c, uint8_t ord, xcb_gcontext_t gc, int16_t x, int16_t y, uint32_t n, const xcb_rectangle_t *r) {
    (void)c; (void)ord; (void)gc; (void)x; (void)y; (void)n; (void)r; return cookie();   /* Qt draws into images it clips itself */
}

/* the keyboard: the core map Xlib keeps (two keysyms per keycode) and the modifier map from its modifier keys */
static unsigned xc_get_keyboard_mapping(xcb_connection_t *c, uint8_t first, uint8_t count) {
    (void)c; int per = 2; KeySym *m = x_get_keyboard_mapping(dpy0, first, count, &per);
    xcb_get_keyboard_mapping_reply_t *r = xc_reply(sizeof *r + 4 * (size_t)count * per);
    r->keysyms_per_keycode = (uint8_t)per; r->length = (uint32_t)count * per;
    for (int k = 0; k < count * per; k++) ((xcb_keysym_t *)(r + 1))[k] = (xcb_keysym_t)m[k];
    free(m);
    return xc_with(r);
}
static xcb_get_keyboard_mapping_reply_t *xc_get_keyboard_mapping_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }
static xcb_keysym_t *xc_get_keyboard_mapping_keysyms(const xcb_get_keyboard_mapping_reply_t *r) { return (xcb_keysym_t *)(r + 1); }
static unsigned xc_get_modifier_mapping(xcb_connection_t *c) {
    (void)c;
    /* Shift, Lock, Control, Mod1 (Alt), Mod2 (Num Lock), Mod3, Mod4 (Super), Mod5: two keycodes each */
    static const KeySym want[8][2] = {{0xffe1, 0xffe2}, {0xffe5, 0}, {0xffe3, 0xffe4}, {0xffe9, 0xffea}, {0xff7f, 0}, {0, 0}, {0xffeb, 0xffec}, {0, 0}};
    xcb_get_modifier_mapping_reply_t *r = xc_reply(sizeof *r + 16);
    r->keycodes_per_modifier = 2; r->length = 4;
    uint8_t *kc = (uint8_t *)(r + 1);
    for (int m = 0; m < 8; m++) for (int j = 0; j < 2; j++) {
        kc[m * 2 + j] = 0;
        if (want[m][j]) for (unsigned k = 8; k < 256; k++) if (keysym_of(k, 0) == want[m][j]) { kc[m * 2 + j] = (uint8_t)k; break; }
    }
    return xc_with(r);
}
static xcb_get_modifier_mapping_reply_t *xc_get_modifier_mapping_reply(xcb_connection_t *c, unsigned ck, xcb_generic_error_t **e) { (void)c; return xc_take(ck, e); }
static xcb_keycode_t *xc_get_modifier_mapping_keycodes(const xcb_get_modifier_mapping_reply_t *r) { return (xcb_keycode_t *)(r + 1); }
static int xc_get_modifier_mapping_keycodes_length(const xcb_get_modifier_mapping_reply_t *r) { return r->keycodes_per_modifier * 8; }

/* an event already queued, without pumping the Mac's (xcb_poll_for_queued_event's promise: no reading from the
   connection) */
static xcb_generic_event_t *xc_poll_for_queued_event(xcb_connection_t *c) { (void)c; XEvent e; if (!take_first(&e)) return 0; return to_xcb(&e); }

/* the X events Qt reads beyond the above, in XCB's 32 bytes (focus, crossing, properties, selections, reparenting) */
static void to_xcb_more(const XEvent *e, xcb_generic_event_t *g) {
    switch (e->type) {
    case FocusIn: case FocusOut: { xcb_focus_in_event_t *x = (void *)g; x->event = (uint32_t)e->xfocus.window; x->mode = (uint8_t)e->xfocus.mode; x->detail = (uint8_t)e->xfocus.detail; break; }
    case EnterNotify: case LeaveNotify: { xcb_enter_notify_event_t *x = (void *)g; const XCrossingEvent *c = &e->xcrossing;
        x->time = (uint32_t)c->time; x->root = (uint32_t)c->root; x->event = (uint32_t)c->window; x->child = (uint32_t)c->subwindow;
        x->root_x = (int16_t)c->x_root; x->root_y = (int16_t)c->y_root; x->event_x = (int16_t)c->x; x->event_y = (int16_t)c->y;
        x->state = (uint16_t)c->state; x->mode = (uint8_t)c->mode; x->detail = (uint8_t)c->detail; x->same_screen_focus = (uint8_t)(c->same_screen ? 2 : 0) | (c->focus ? 1 : 0); break; }
    case PropertyNotify: { xcb_property_notify_event_t *x = (void *)g; x->window = (uint32_t)e->xproperty.window; x->atom = (uint32_t)e->xproperty.atom;
        x->time = (uint32_t)e->xproperty.time; x->state = (uint8_t)e->xproperty.state; break; }
    case SelectionRequest: { xcb_selection_request_event_t *x = (void *)g; const XSelectionRequestEvent *r = &e->xselectionrequest;
        x->time = (uint32_t)r->time; x->owner = (uint32_t)r->owner; x->requestor = (uint32_t)r->requestor; x->selection = (uint32_t)r->selection;
        x->target = (uint32_t)r->target; x->property = (uint32_t)r->property; break; }
    case SelectionNotify: { xcb_selection_notify_event_t *x = (void *)g; const XSelectionEvent *r = &e->xselection;
        x->time = (uint32_t)r->time; x->requestor = (uint32_t)r->requestor; x->selection = (uint32_t)r->selection; x->target = (uint32_t)r->target;
        x->property = (uint32_t)r->property; break; }
    case SelectionClear: { xcb_selection_clear_event_t *x = (void *)g; x->owner = (uint32_t)e->xselectionclear.window; x->selection = (uint32_t)e->xselectionclear.selection;
        x->time = (uint32_t)e->xselectionclear.time; break; }
    case ReparentNotify: { xcb_reparent_notify_event_t *x = (void *)g; x->event = x->window = (uint32_t)e->xreparent.window; x->parent = (uint32_t)e->xreparent.parent;
        x->x = (int16_t)e->xreparent.x; x->y = (int16_t)e->xreparent.y; break; }
    }
}

/* Xlib calls Qt 5's xcb plugin and libX11-using libraries in the closure make that the layer did not answer */
static int x_draw_rectangles(Display *dp, Drawable d, GC gc, XRectangle *r, int n) { for (int k = 0; k < n; k++) x_draw_rectangle(dp, d, gc, r[k].x, r[k].y, r[k].width, r[k].height); return 1; }
static Pixmap x_create_bitmap_from_data(Display *dp, Drawable d, const char *data, unsigned w, unsigned h) {
    Pixmap p = x_create_pixmap(dp, d, w, h, 1); drawable *pd = find(p); size_t bpl = ((size_t)w + 7) / 8;
    for (unsigned j = 0; pd && j < h; j++) for (unsigned i = 0; i < w; i++) pd->px[(size_t)j * pd->w + i] = ((data[j * bpl + i / 8] >> (i % 8)) & 1) ? 0xffffff : 0;
    return p;
}
static int x_gc_ignored(void) { return 1; }   /* clip origin, dashes, fill rule, stipple, tile origin, tile: the layer draws solid */
static Status x_get_rgb_colormaps(Display *dp, Window w, void *maps, int *n, Atom prop_) { (void)dp; (void)w; (void)maps; (void)prop_; if (n) *n = 0; return 0; }
static int x_store_colors(Display *dp, Colormap m, XColor *c, int n) { (void)dp; (void)m; (void)c; (void)n; return 1; }   /* TrueColor: nothing to store */
static int x_mb_text_list_to_text_property(Display *dp, char **list, int n, int style, XTextProperty *tp) {
    (void)dp; (void)style; return x_string_list_to_text_property(list, n, tp) ? Success : XNoMemory;
}

/* ---------------------------------------------------------------- what GTK 3, GDK and cairo ask beyond the above */
/* measured with tools/lx_census.py on mousepad's closure (Debian 13): the libX11 calls it imports that the
   layer did not answer. The display has no internal connections (it is in-process), so a connection watch is accepted
   and never called; extensions a library registers itself (cairo's close-display hook) get codes of their own; the
   XKB extension is reported absent (XkbQueryExtension False), so GDK keeps the core keyboard map, and the rest of the
   Xkb calls answer "no" safely if asked anyway */
static Status x_add_connection_watch(Display *dp, void *proc, XPointer data) { (void)dp; (void)proc; (void)data; return 1; }
static void x_remove_connection_watch(Display *dp, void *proc, XPointer data) { (void)dp; (void)proc; (void)data; }
static void x_process_internal_connection(Display *dp, int fd) { (void)dp; (void)fd; }
static XExtCodes *x_add_extension(Display *dp) {
    (void)dp; static int next = 128; XExtCodes *c = calloc(1, sizeof *c);
    c->extension = next++; c->major_opcode = 0; c->first_event = 0; c->first_error = 0; return c;
}
static XExtCodes *x_init_extension(Display *dp, const char *name) { (void)dp; (void)name; return 0; }   /* not present */
static void *x_eset(Display *dp, int ext, void *proc) { (void)dp; (void)ext; (void)proc; return 0; }   /* XESet*: the previous hook (none) */
static Cursor x_create_pixmap_cursor(Display *dp, Pixmap s, Pixmap m, XColor *fg, XColor *bg, unsigned x, unsigned y) {
    (void)dp; (void)s; (void)m; (void)fg; (void)bg; (void)x; (void)y; return next_id++;
}
static Status x_query_best_cursor(Display *dp, Drawable d, unsigned w, unsigned h, unsigned *rw, unsigned *rh) { (void)dp; (void)d; *rw = w; *rh = h; return 1; }
static long x_max_request_size(Display *dp) { return ((_XPrivDisplay)dp)->max_request_size; }
static long x_extended_max_request_size(Display *dp) { (void)dp; return 0; }   /* no BIG-REQUESTS: the plain size above */
static unsigned long x_next_request(Display *dp) { (void)dp; return serial + 1; }
static unsigned long x_last_known_request(Display *dp) { (void)dp; return serial; }
static Bool x_get_event_data(Display *dp, void *cookie) { (void)dp; (void)cookie; return False; }   /* no generic (XI2) events */
static void x_free_event_data(Display *dp, void *cookie) { (void)dp; (void)cookie; }
static void *x_get_motion_events(Display *dp, Window w, Time a, Time b, int *n) { (void)dp; (void)w; (void)a; (void)b; *n = 0; return 0; }
/* the modifier map XCB answers too: Shift, Lock, Control (Command), Mod1 (Option), Mod2 (Num Lock), Mod4 (Super) */
static XModifierKeymap *x_get_modifier_mapping(Display *dp) {
    (void)dp; static const KeySym want[8][2] = {{0xffe1, 0xffe2}, {0xffe5, 0}, {0xffe3, 0xffe4}, {0xffe9, 0xffea}, {0xff7f, 0}, {0, 0}, {0xffeb, 0xffec}, {0, 0}};
    XModifierKeymap *m = calloc(1, sizeof *m); m->max_keypermod = 2; m->modifiermap = calloc(16, 1);
    for (int i = 0; i < 8; i++) for (int j = 0; j < 2; j++)
        if (want[i][j]) for (unsigned k = 8; k < 256; k++) if (keysym_of(k, 0) == want[i][j]) { m->modifiermap[i * 2 + j] = (KeyCode)k; break; }
    return m;
}
static int x_free_modifiermap(XModifierKeymap *m) { if (m) { free(m->modifiermap); free(m); } return 1; }
static int x_refresh_keyboard_mapping(XMappingEvent *e) { (void)e; return 1; }
/* WM_NORMAL_HINTS read back as XSizeHints (the property is 18 longs: flags, then the fields in order) */
static Status x_get_wm_normal_hints(Display *dp, Window w, XSizeHints *h, long *supplied) {
    drawable *d = find(w); prop *p = d ? find_prop(d, XA_WM_NORMAL_HINTS) : 0;
    (void)dp; if (supplied) *supplied = 0;
    if (!p || p->format != 32 || p->n < 15) return 0;
    long *l = (long *)p->data; memset(h, 0, sizeof *h);
    h->flags = l[0]; h->x = (int)l[1]; h->y = (int)l[2]; h->width = (int)l[3]; h->height = (int)l[4]; h->min_width = (int)l[5];
    h->min_height = (int)l[6]; h->max_width = (int)l[7]; h->max_height = (int)l[8]; h->width_inc = (int)l[9]; h->height_inc = (int)l[10];
    h->min_aspect.x = (int)l[11]; h->min_aspect.y = (int)l[12]; h->max_aspect.x = (int)l[13]; h->max_aspect.y = (int)l[14];
    if (p->n >= 18) { h->base_width = (int)l[15]; h->base_height = (int)l[16]; h->win_gravity = (int)l[17]; }
    if (supplied) *supplied = p->n >= 18 ? 0x3ff : 0x0ff;
    return 1;
}
static int x_grab_key(void) { return 1; }
static int x_grab_pointer(Display *dp, Window w, Bool owner, unsigned mask, int pm, int km, Window confine, Cursor cur, Time t) {
    (void)dp; (void)pm; (void)km; (void)confine; (void)cur; (void)t;
    grab_ptr = w; grab_ptr_owner = owner; grab_ptr_mask = (long)mask; return GrabSuccess;
}
static int x_ungrab_pointer(Display *dp, Time t) { (void)dp; (void)t; grab_ptr = 0; return 1; }
static int x_grab_keyboard(Display *dp, Window w, Bool owner, int pm, int km, Time t) { (void)dp; (void)pm; (void)km; (void)t; grab_kbd = w; grab_kbd_owner = owner; return GrabSuccess; }
static int x_ungrab_keyboard(Display *dp, Time t) { (void)dp; (void)t; grab_kbd = 0; return 1; }
/* the person clicked another Mac app (this one stopped being active): a pointer grab (a popup menu, a combo box's list)
   is told by a click outside it, as a click elsewhere on Linux would, so it closes */
void x11_app_active(int active) {
    if (active || !grab_ptr) return;
    Window g = grab_ptr; drawable *d = find(g); if (!d) { grab_ptr = 0; return; }
    for (int press = 1; press >= 0; press--) {
        if (!(grab_ptr_mask & (press ? ButtonPressMask : ButtonReleaseMask))) continue;
        XEvent e; base_event(&e, press ? ButtonPress : ButtonRelease, g);
        e.xbutton.root = scr.root; e.xbutton.time = now_ms(); e.xbutton.x = -10000; e.xbutton.y = -10000; e.xbutton.x_root = d->x - 10000;
        e.xbutton.y_root = d->y - 10000; e.xbutton.button = 1; e.xbutton.state = press ? 0 : Button1Mask; e.xbutton.same_screen = True;
        push_event(&e);
    }
}                       /* XGrabKey, XUngrabKey, XGrabServer, XUngrabServer */
static Status x_iconify_window(Display *dp, Window w, int screen) { (void)dp; (void)screen; drawable *d = find(w); if (d && d->mac) mx_window_minimize(d->mac); return 1; }
static Status x_withdraw_window(Display *dp, Window w, int screen) { (void)screen; return x_unmap(dp, w); }
static Status x_reconfigure_wm_window(Display *dp, Window w, int screen, unsigned m, XWindowChanges *c) { (void)screen; return x_configure_window(dp, w, m, c); }
static int x_reparent_window(Display *dp, Window w, Window parent, int x, int y) {
    (void)dp; drawable *d = find(w); if (!d) return 1;
    d->parent = parent; d->x = x; d->y = y;
    if (wants(d, StructureNotifyMask)) { XEvent e; base_event(&e, ReparentNotify, w); e.xreparent.event = w; e.xreparent.window = w; e.xreparent.parent = parent; e.xreparent.x = x; e.xreparent.y = y; push_event(&e); }
    return 1;
}
static int x_restack_windows(Display *dp, Window *ws, int n) { (void)dp; (void)ws; (void)n; return 1; }
static int x_screen_number_of_screen(Screen *s) { (void)s; return 0; }
static int x_set_window_background_pixmap(Display *dp, Window w, Pixmap p) { (void)dp; (void)p; drawable *d = find(w); if (d) d->has_bg = 0; return 1; }
static void x_mb_set_wm_properties(Display *dp, Window w, const char *name, const char *icon, char **argv, int argc, XSizeHints *nh, XWMHints *wh, XClassHint *ch) {
    x_utf8_set_wm_properties(dp, w, name, icon, argv, argc, nh, wh, ch);   /* the locale is UTF-8 */
    if (name) x_store_name(dp, w, name);
}
/* a text property as a list of strings (the locale is UTF-8, so STRING and UTF8_STRING read the same) */
static int x_mb_text_property_to_text_list(Display *dp, const XTextProperty *tp, char ***list, int *count) {
    (void)dp; *list = 0; *count = 0;
    if (!tp || !tp->value || tp->format != 8) return XNoMemory;
    int n = 1; for (unsigned long k = 0; k < tp->nitems; k++) if (!tp->value[k]) n++;
    char **l = calloc((size_t)n + 1, sizeof *l); const char *s = (const char *)tp->value; int j = 0;
    for (unsigned long k = 0; j < n; ) { size_t len = strnlen(s + k, tp->nitems - k); l[j++] = strndup(s + k, len); k += len + 1; if (k > tp->nitems) break; }
    *list = l; *count = j; return Success;
}
/* XKB: absent (the core keyboard map is the one there is) */
static Bool x_xkb_library_version(int *major, int *minor) { if (major) *major = 1; if (minor) *minor = 0; return True; }
static Bool x_xkb_query_extension(Display *dp, int *op, int *ev, int *err, int *major, int *minor) {
    (void)dp; (void)op; (void)ev; (void)err; (void)major; (void)minor; return False;
}
static Bool x_false(void) { return False; }                     /* XkbSelectEvents, XkbSelectEventDetails, XkbBell */
static void *x_null(void) { return 0; }                         /* XkbGetMap */
static Status x_bad_implementation(void) { return BadImplementation; }   /* XkbGetUpdatedMap, XkbGetNames, XkbGetState, XkbGetControls */
static void x_nothing_v(void) {}                                /* XkbFreeKeyboard */
static unsigned x_xkb_keysym_to_modifiers(Display *dp, KeySym ks) { (void)dp; (void)ks; return 0; }
static void xc_prefetch_max_request(xcb_connection_t *c) { (void)c; }

/* ---------------------------------------------------------------- the test hook */
/* DAISY_X11_TEST="<ms>:<step>,<step>,...": DAISY's own test runs drive the program from inside, after <ms>; unset,
   nothing runs. The steps go into the program's own event queue only (never to the Mac's), run in pump() on the
   program's thread, as the Mac's events are:
     t<text>      type it (letters, digits, space, . , - / : ;) into the focused window, key press and release each
     k<name>      one key by its keysym name (Return, BackSpace, Home, Down, ...); ^<name> the same with Control (Command)
     c<x>/<y>     a click of button 1 at window pixels x, y
     z<w>x<h>     resize the window as the Mac would (the Mac window's frame, then ConfigureNotify and Expose)
     p<text>      put text on the Mac's pasteboard, as a copy in another Mac app would
     P<path>      write the Mac's pasteboard text to a file (what the program copied)
     h<html>      put HTML on the Mac's pasteboard;  H<path>  write the pasteboard's HTML to a file
     i<path>      put a PNG file on the Mac's pasteboard;  I<path>  write the pasteboard's picture (PNG) to a file
     s<path>      write the layer's PRIMARY buffer (the program's last selection) to a file
     d<drop>      drop onto the window's middle from the Mac: a path starting with / is a file, else text
     #<path>      save the window's pixels as a PPM (P6) file
     w<ms>        wait
   The window is the focused one, else the largest mapped top-level window. Each step prints "x11: test ..." */
typedef struct { char op; char arg[512]; } tstep;
static tstep tq[128]; static int tq_n, tq_head; static pthread_mutex_t tq_m = PTHREAD_MUTEX_INITIALIZER;
static drawable *test_win(void) {
    drawable *best = focus_win ? find(focus_win) : 0;
    if (best && best->mapped) return best;
    best = 0;
    for (drawable *d = drawables; d; d = d->next)
        if (d->is_window && d->mapped && d->mac && (!best || d->w * d->h > best->w * best->h)) best = d;
    return best;
}
static void test_key(drawable *d, KeySym ks, unsigned state) {
    unsigned kc = (unsigned)x_keysym_to_keycode(dpy0, ks); int shifted = 0;
    if (!kc) for (unsigned k = 8; k < 256 && !kc; k++) if (keysym_of(k, 1) == ks) { kc = k; shifted = 1; }
    if (!kc) { fprintf(stderr, "x11: test key %#lx: no key makes it\n", (unsigned long)ks); return; }
    unsigned st = state | (shifted ? ShiftMask : 0);
    x11_key(d->id, 1, kc, st, 1, 1); x11_key(d->id, 0, kc, st, 1, 1);
}
static void test_do(const tstep *t) {
    drawable *d = test_win();
    if (!d && !strchr("pPhHiIs", t->op)) { fprintf(stderr, "x11: test %c: no window\n", t->op); return; }
    switch (t->op) {
    case 't': for (const char *c = t->arg; *c; c++) test_key(d, (KeySym)(unsigned char)*c, 0);
        fprintf(stderr, "x11: test typed \"%s\" into %#lx\n", t->arg, (unsigned long)d->id); break;
    case 'k': case '^': {
        const char *n = t->arg; KeySym ks = x_string_to_keysym(n);
        if (ks == NoSymbol && n[0] && !n[1]) ks = (unsigned char)n[0];
        test_key(d, ks, t->op == '^' ? ControlMask : 0);
        fprintf(stderr, "x11: test key %s%s into %#lx\n", t->op == '^' ? "Control+" : "", n, (unsigned long)d->id); break; }
    case 'c': { int x = 0, y = 0; sscanf(t->arg, "%d/%d", &x, &y);
        x11_button(d->id, 1, 1, 0, x, y); x11_button(d->id, 0, 1, Button1Mask, x, y);
        fprintf(stderr, "x11: test click %d,%d in %#lx\n", x, y, (unsigned long)d->id); break; }
    case 'z': { int w = 0, h = 0; sscanf(t->arg, "%dx%d", &w, &h);
        if (w > 0 && h > 0) { if (d->mac) mx_window_frame(d->mac, d->x, d->y, w, h); x11_configure(d->id, d->x, d->y, w, h); }
        fprintf(stderr, "x11: test resize %#lx to %dx%d\n", (unsigned long)d->id, d->w, d->h); break; }
    case 'p': mx_paste_set(t->arg, (int)strlen(t->arg)); fprintf(stderr, "x11: test pasteboard set to \"%s\"\n", t->arg); break;
    case 'P': { char *s_ = mx_paste_get(); FILE *f = fopen(t->arg, "w"); if (f) { if (s_) fputs(s_, f); fclose(f); }
        fprintf(stderr, "x11: test pasteboard (%zu bytes) to %s\n", s_ ? strlen(s_) : 0, t->arg); free(s_); break; }
    case 'h': mx_paste_put(0, 0, t->arg, strlen(t->arg), 0, 0); fprintf(stderr, "x11: test pasteboard HTML set (%zu bytes)\n", strlen(t->arg)); break;
    case 'H': case 'I': {
        size_t n = 0; unsigned char *b = mx_paste_data(t->op == 'H' ? MX_HTML : MX_PNG, &n); FILE *f = fopen(t->arg, "wb");
        if (f) { if (b) fwrite(b, 1, n, f); fclose(f); }
        fprintf(stderr, "x11: test pasteboard %s (%zu bytes) to %s\n", t->op == 'H' ? "HTML" : "PNG", n, t->arg); free(b); break; }
    case 'i': {
        FILE *f = fopen(t->arg, "rb"); unsigned char *b = 0; size_t n = 0;
        if (f) { fseek(f, 0, SEEK_END); long l = ftell(f); fseek(f, 0, SEEK_SET); if (l > 0) { b = malloc((size_t)l); n = fread(b, 1, (size_t)l, f); } fclose(f); }
        mx_paste_put(0, 0, 0, 0, b, n); free(b);
        fprintf(stderr, "x11: test pasteboard PNG set (%zu bytes)\n", n); break; }
    case 's': { FILE *f = fopen(t->arg, "wb"); if (f) { if (prim_buf) fwrite(prim_buf, 1, prim_n, f); fclose(f); }
        fprintf(stderr, "x11: test PRIMARY (%zu bytes) to %s\n", prim_buf ? prim_n : 0, t->arg); break; }
    case 'd': {
        char u[600]; int file = t->arg[0] == '/';
        if (file) snprintf(u, sizeof u, "file://%s\r\n", t->arg);
        x11_drop(d->id, d->w / 2, d->h / 2, file ? u : 0, file ? 0 : t->arg);
        fprintf(stderr, "x11: test drop of %s into %#lx\n", t->arg, (unsigned long)d->id); break; }
    case '#': { FILE *f = fopen(t->arg, "wb"); if (!f) { fprintf(stderr, "x11: test picture: cannot write %s\n", t->arg); break; }
        fprintf(f, "P6\n%d %d\n255\n", d->w, d->h);
        for (size_t k = 0; k < (size_t)d->w * d->h; k++) { uint32_t p = d->px[k]; unsigned char rgb[3] = {(unsigned char)(p >> 16), (unsigned char)(p >> 8), (unsigned char)p}; fwrite(rgb, 1, 3, f); }
        fclose(f); fprintf(stderr, "x11: test picture %#lx %dx%d to %s\n", (unsigned long)d->id, d->w, d->h, t->arg); break; }
    }
}
static void test_run(void) {
    for (;;) {
        tstep t; pthread_mutex_lock(&tq_m);
        if (tq_head == tq_n) { pthread_mutex_unlock(&tq_m); return; }
        t = tq[tq_head++ % 128]; pthread_mutex_unlock(&tq_m);
        test_do(&t);
    }
}
static void *test_thread(void *a) {
    const char *e = a; usleep((useconds_t)atoi(e) * 1000);
    const char *p = strchr(e, ':');
    while (p && *++p) {
        tstep t = {0}; const char *q = p + 1;
        if (*p == '^') t.op = '^';
        else t.op = *p;
        const char *end = strchr(q, ','); size_t n = end ? (size_t)(end - q) : strlen(q);
        if (n >= sizeof t.arg) n = sizeof t.arg - 1; memcpy(t.arg, q, n);
        if (t.op == 'w') usleep((useconds_t)atoi(t.arg) * 1000);
        else {
            pthread_mutex_lock(&tq_m); if (tq_n - tq_head < 128) tq[tq_n++ % 128] = t; pthread_mutex_unlock(&tq_m);
            write(pipefd[1], "", 1);   /* the program's poll on the display wakes and reads events: pump runs the step */
            usleep(300000);            /* the program draws what the step changed before the next */
        }
        p = end ? end : q + strlen(q);   /* an over-long step is cut to its arg, never parsed as more steps */
    }
    return 0;
}
static void test_start(void) {
    const char *e = getenv("DAISY_X11_TEST"); pthread_t th;
    if (e && *e) pthread_create(&th, 0, test_thread, strdup(e));
}

/* ---------------------------------------------------------------- the names */
static void *absent0(void) { return 0; }
static int bad_request(void) { return 1; }   /* XIQueryVersion's BadRequest: no XInput2 */
static const struct { const char *lib, *name; void *fn; } table[] = {
    {"x11", "XOpenDisplay", x_open}, {"x11", "XCloseDisplay", x_close}, {"x11", "XDisplayName", x_display_name},
    {"x11", "XRootWindow", x_root}, {"x11", "XDefaultRootWindow", x_default_root}, {"x11", "XDefaultScreen", x_default_screen},
    {"x11", "XScreenOfDisplay", x_screen_of}, {"x11", "XDefaultScreenOfDisplay", x_default_screen_of},
    {"x11", "XRootWindowOfScreen", x_default_root}, {"x11", "XDefaultVisual", x_default_visual}, {"x11", "XDefaultDepth", x_default_depth},
    {"x11", "XDefaultColormap", x_default_cmap}, {"x11", "XBlackPixel", x_black}, {"x11", "XWhitePixel", x_white},
    {"x11", "XDisplayWidth", x_dw}, {"x11", "XDisplayHeight", x_dh}, {"x11", "XDisplayWidthMM", x_dwmm}, {"x11", "XDisplayHeightMM", x_dhmm},
    {"x11", "XConnectionNumber", x_conn}, {"x11", "XDefaultGC", x_default_gc}, {"x11", "XFree", x_free},
    {"x11", "XFlush", x_flush}, {"x11", "XSync", x_sync}, {"x11", "XPending", x_pending}, {"x11", "XEventsQueued", x_events_queued},
    {"x11", "XNextEvent", x_next_event}, {"x11", "XPeekEvent", x_peek_event}, {"x11", "XPutBackEvent", x_put_back},
    {"x11", "XCheckWindowEvent", x_check_window_event}, {"x11", "XCheckMaskEvent", x_check_mask_event},
    {"x11", "XCheckTypedEvent", x_check_typed_event}, {"x11", "XCheckTypedWindowEvent", x_check_typed_window_event},
    {"x11", "XWindowEvent", x_window_event}, {"x11", "XMaskEvent", x_mask_event}, {"x11", "XCheckIfEvent", x_check_if_event},
    {"x11", "XIfEvent", x_if_event}, {"x11", "XSelectInput", x_select_input}, {"x11", "XSendEvent", x_send_event},
    {"x11", "XSetErrorHandler", x_set_error_handler}, {"x11", "XSetIOErrorHandler", x_set_io_error_handler},
    {"x11", "XInitThreads", x_init_threads}, {"x11", "XLockDisplay", x_nothing}, {"x11", "XUnlockDisplay", x_nothing},
    {"x11", "XSynchronize", x_synchronize}, {"x11", "XNoOp", x_ok}, {"x11", "XBell", x_ok},
    {"x11", "XCreateWindow", x_create_window}, {"x11", "XCreateSimpleWindow", x_create_simple_window},
    {"x11", "XChangeWindowAttributes", x_change_window_attributes}, {"x11", "XSetWindowBackground", x_set_window_background},
    {"x11", "XMapWindow", x_map}, {"x11", "XMapRaised", x_map_raised}, {"x11", "XUnmapWindow", x_unmap},
    {"x11", "XDestroyWindow", x_destroy_window}, {"x11", "XMoveResizeWindow", x_move_resize}, {"x11", "XResizeWindow", x_resize},
    {"x11", "XMoveWindow", x_move}, {"x11", "XConfigureWindow", x_configure_window}, {"x11", "XRaiseWindow", x_raise},
    {"x11", "XLowerWindow", x_ok}, {"x11", "XGetGeometry", x_get_geometry}, {"x11", "XGetWindowAttributes", x_get_window_attributes},
    {"x11", "XClearWindow", x_clear_window}, {"x11", "XClearArea", x_clear_area}, {"x11", "XQueryTree", x_query_tree},
    {"x11", "XTranslateCoordinates", x_translate}, {"x11", "XQueryPointer", x_query_pointer}, {"x11", "XWarpPointer", x_ok},
    {"x11", "XGrabPointer", x_grab_pointer}, {"x11", "XUngrabPointer", x_ungrab_pointer}, {"x11", "XGrabKeyboard", x_grab_keyboard}, {"x11", "XUngrabKeyboard", x_ungrab_keyboard},
    {"x11", "XSetInputFocus", x_set_input_focus}, {"x11", "XGetInputFocus", x_get_input_focus},
    {"x11", "XDefineCursor", x_ok}, {"x11", "XUndefineCursor", x_ok}, {"x11", "XCreateFontCursor", x_create_font_cursor}, {"x11", "XFreeCursor", x_ok},
    {"x11", "XChangeProperty", x_change_property}, {"x11", "XGetWindowProperty", x_get_window_property},
    {"x11", "XDeleteProperty", x_delete_property}, {"x11", "XSetSelectionOwner", x_set_selection_owner},
    {"x11", "XGetSelectionOwner", x_get_selection_owner}, {"x11", "XConvertSelection", x_convert_selection}, {"x11", "XStoreName", x_store_name}, {"x11", "XSetIconName", x_set_icon_name},
    {"x11", "XFetchName", x_fetch_name}, {"x11", "XSetWMName", x_set_wm_name}, {"x11", "XSetWMIconName", x_ok},
    {"x11", "XSetWMProtocols", x_set_wm_protocols}, {"x11", "XSetStandardProperties", x_set_standard_properties},
    {"x11", "XSetWMProperties", x_set_wm_properties}, {"x11", "Xutf8SetWMProperties", x_utf8_set_wm_properties},
    {"x11", "XStringListToTextProperty", x_string_list_to_text_property},
    {"x11", "XSetWMNormalHints", x_ok}, {"x11", "XSetWMHints", x_ok}, {"x11", "XSetClassHint", x_ok}, {"x11", "XSetNormalHints", x_ok},
    {"x11", "XSetWMSizeHints", x_ok}, {"x11", "XSetTransientForHint", x_ok}, {"x11", "XSetCommand", x_ok},
    {"x11", "XAllocSizeHints", x_alloc_zero}, {"x11", "XAllocWMHints", x_alloc_zero}, {"x11", "XAllocClassHint", x_alloc_zero},
    {"x11", "XInternAtom", x_intern_atom}, {"x11", "XInternAtoms", x_intern_atoms}, {"x11", "XGetAtomName", x_get_atom_name},
    {"x11", "XCreateGC", x_create_gc}, {"x11", "XChangeGC", x_change_gc}, {"x11", "XFreeGC", x_free_gc},
    {"x11", "XSetForeground", x_set_foreground}, {"x11", "XSetBackground", x_set_background}, {"x11", "XSetFunction", x_ok},
    {"x11", "XSetLineAttributes", x_set_line_attributes}, {"x11", "XSetFont", x_set_font}, {"x11", "XSetFillStyle", x_ok},
    {"x11", "XSetGraphicsExposures", x_ok}, {"x11", "XSetClipMask", x_ok}, {"x11", "XSetClipRectangles", x_ok},
    {"x11", "XFillRectangle", x_fill_rectangle}, {"x11", "XFillRectangles", x_fill_rectangles}, {"x11", "XDrawRectangle", x_draw_rectangle},
    {"x11", "XDrawLine", x_draw_line}, {"x11", "XDrawLines", x_draw_lines}, {"x11", "XDrawPoint", x_draw_point},
    {"x11", "XDrawPoints", x_draw_points}, {"x11", "XDrawArc", x_draw_arc}, {"x11", "XFillArc", x_fill_arc},
    {"x11", "XFillPolygon", x_fill_polygon}, {"x11", "XDrawString", x_draw_string}, {"x11", "XDrawImageString", x_draw_image_string},
    {"x11", "XLoadFont", x_load_font}, {"x11", "XLoadQueryFont", x_load_query_font}, {"x11", "XQueryFont", x_query_font},
    {"x11", "XFreeFont", x_free_font}, {"x11", "XUnloadFont", x_ok}, {"x11", "XTextWidth", x_text_width},
    {"x11", "XListFonts", x_list_fonts}, {"x11", "XFreeFontNames", x_free_font_names},
    {"x11", "XCreatePixmap", x_create_pixmap}, {"x11", "XFreePixmap", x_free_pixmap}, {"x11", "XCopyArea", x_copy_area},
    {"x11", "XCreateImage", x_create_image}, {"x11", "XInitImage", x_init_image}, {"x11", "XGetImage", x_get_image},
    {"x11", "XPutImage", x_put_image},
    {"x11", "lx_XDestroyImage", img_destroy}, {"x11", "lx_XGetPixel", img_get}, {"x11", "lx_XPutPixel", img_put},
    {"x11", "lx_XSubImage", img_sub}, {"x11", "lx_XAddPixel", img_add},
    {"x11", "XQueryExtension", x_query_extension}, {"x11", "XListExtensions", x_list_extensions}, {"x11", "XFreeExtensionList", x_free_font_names},
    {"x11", "XAllocColor", x_alloc_color}, {"x11", "XParseColor", x_parse_color}, {"x11", "XAllocNamedColor", x_alloc_named_color},
    {"x11", "XLookupColor", x_alloc_named_color}, {"x11", "XQueryColor", x_query_color}, {"x11", "XQueryColors", x_query_colors},
    {"x11", "XCreateColormap", x_create_colormap}, {"x11", "XFreeColormap", x_ok}, {"x11", "XFreeColors", x_ok},
    {"x11", "XInstallColormap", x_ok}, {"x11", "XSetWindowColormap", x_ok},
    {"x11", "XMatchVisualInfo", x_match_visual_info}, {"x11", "XGetVisualInfo", x_get_visual_info}, {"x11", "XVisualIDFromVisual", x_visual_id},
    {"x11", "XLookupString", x_lookup_string}, {"x11", "XLookupKeysym", x_lookup_keysym}, {"x11", "XKeycodeToKeysym", x_keycode_to_keysym},
    {"x11", "XkbKeycodeToKeysym", x_kb_keycode_to_keysym}, {"x11", "XKeysymToKeycode", x_keysym_to_keycode},
    {"x11", "XStringToKeysym", x_string_to_keysym}, {"x11", "XKeysymToString", x_keysym_to_string},
    {"x11", "XDisplayKeycodes", x_display_keycodes}, {"x11", "XGetKeyboardMapping", x_get_keyboard_mapping},
    {"x11", "XAutoRepeatOn", x_ok}, {"x11", "XAutoRepeatOff", x_ok}, {"x11", "XkbSetDetectableAutoRepeat", x_ok},
    {"x11", "XAddConnectionWatch", x_add_connection_watch}, {"x11", "XRemoveConnectionWatch", x_remove_connection_watch},
    {"x11", "XProcessInternalConnection", x_process_internal_connection}, {"x11", "XAddExtension", x_add_extension},
    {"x11", "XInitExtension", x_init_extension}, {"x11", "XESetCloseDisplay", x_eset}, {"x11", "XESetCreateGC", x_eset},
    {"x11", "XESetCopyGC", x_eset}, {"x11", "XESetFreeGC", x_eset}, {"x11", "XESetFlushGC", x_eset}, {"x11", "XESetError", x_eset},
    {"x11", "XCreatePixmapCursor", x_create_pixmap_cursor}, {"x11", "XQueryBestCursor", x_query_best_cursor},
    {"x11", "XMaxRequestSize", x_max_request_size}, {"x11", "XExtendedMaxRequestSize", x_extended_max_request_size},
    {"x11", "XNextRequest", x_next_request}, {"x11", "XLastKnownRequestProcessed", x_last_known_request},
    {"x11", "XGetEventData", x_get_event_data}, {"x11", "XFreeEventData", x_free_event_data}, {"x11", "XGetMotionEvents", x_get_motion_events},
    {"x11", "XGetModifierMapping", x_get_modifier_mapping}, {"x11", "XFreeModifiermap", x_free_modifiermap},
    {"x11", "XRefreshKeyboardMapping", x_refresh_keyboard_mapping}, {"x11", "XGetWMNormalHints", x_get_wm_normal_hints},
    {"x11", "XGrabKey", x_grab_key}, {"x11", "XUngrabKey", x_grab_key}, {"x11", "XGrabServer", x_grab_key}, {"x11", "XUngrabServer", x_grab_key},
    {"x11", "XIconifyWindow", x_iconify_window}, {"x11", "XWithdrawWindow", x_withdraw_window},
    {"x11", "XReconfigureWMWindow", x_reconfigure_wm_window}, {"x11", "XReparentWindow", x_reparent_window},
    {"x11", "XRestackWindows", x_restack_windows}, {"x11", "XScreenNumberOfScreen", x_screen_number_of_screen},
    {"x11", "XSetWindowBackgroundPixmap", x_set_window_background_pixmap}, {"x11", "XmbSetWMProperties", x_mb_set_wm_properties},
    {"x11", "XmbTextPropertyToTextList", x_mb_text_property_to_text_list}, {"x11", "Xutf8TextPropertyToTextList", x_mb_text_property_to_text_list},
    {"x11", "XkbLibraryVersion", x_xkb_library_version}, {"x11", "XkbQueryExtension", x_xkb_query_extension},
    {"x11", "XkbSelectEvents", x_false}, {"x11", "XkbSelectEventDetails", x_false}, {"x11", "XkbBell", x_false},
    {"x11", "XkbGetMap", x_null}, {"x11", "XkbGetUpdatedMap", x_bad_implementation}, {"x11", "XkbGetNames", x_bad_implementation},
    {"x11", "XkbGetState", x_bad_implementation}, {"x11", "XkbGetControls", x_bad_implementation}, {"x11", "XkbFreeKeyboard", x_nothing_v},
    {"x11", "XkbKeysymToModifiers", x_xkb_keysym_to_modifiers}, {"xcb", "xcb_prefetch_maximum_request_length", xc_prefetch_max_request},
    {"x11", "XSetLocaleModifiers", x_set_locale_modifiers}, {"x11", "XSupportsLocale", x_ok}, {"x11", "XGetDefault", x_get_default},
    {"x11", "XResourceManagerString", absent0}, {"x11", "XrmInitialize", x_nothing}, {"x11", "XGetErrorText", x_get_error_text},
    {"x11", "XOpenIM", absent0}, {"x11", "XFilterEvent", x_zero}, {"x11", "XFreeStringList", x_free_font_names},
    {"xext", "XShmQueryExtension", x_shm_query_extension}, {"xext", "XShmQueryVersion", x_shm_query_version},
    {"xext", "XShmPixmapFormat", x_shm_pixmap_format}, {"xext", "XShmCreateImage", x_shm_create_image},
    {"xext", "XShmAttach", x_shm_attach}, {"xext", "XShmDetach", x_shm_attach}, {"xext", "XShmPutImage", x_shm_put_image},
    {"xext", "XShmGetImage", x_shm_get_image},
    {"glx", "glXQueryExtension", glx_query_extension}, {"glx", "glXQueryVersion", glx_query_version},
    {"glx", "glXChooseVisual", glx_choose_visual}, {"glx", "glXCreateContext", glx_create_context},
    {"glx", "glXCreateNewContext", glx_create_new_context}, {"glx", "glXCreateContextAttribsARB", glx_create_context_attribs},
    {"glx", "glXDestroyContext", glx_destroy_context}, {"glx", "glXMakeCurrent", glx_make_current},
    {"glx", "glXMakeContextCurrent", glx_make_context_current}, {"glx", "glXSwapBuffers", glx_swap_buffers},
    {"glx", "glXGetCurrentContext", glx_get_current_context}, {"glx", "glXGetCurrentDrawable", glx_get_current_drawable},
    {"glx", "glXGetCurrentDisplay", glx_get_current_display}, {"glx", "glXIsDirect", glx_is_direct},
    {"glx", "glXQueryExtensionsString", glx_extensions}, {"glx", "glXGetClientString", glx_string},
    {"glx", "glXQueryServerString", glx_server_string}, {"glx", "glXChooseFBConfig", glx_choose_fb_config},
    {"glx", "glXGetFBConfigs", glx_choose_fb_config}, {"glx", "glXGetFBConfigAttrib", glx_get_fb_config_attrib},
    {"glx", "glXGetVisualFromFBConfig", glx_get_visual_from_fb_config}, {"glx", "glXGetConfig", glx_get_config},
    {"glx", "glXCreateWindow", glx_create_window}, {"glx", "glXDestroyWindow", x_nothing}, {"glx", "glXWaitGL", x_nothing},
    {"glx", "glXWaitX", x_nothing}, {"glx", "glXSwapIntervalEXT", x_nothing}, {"glx", "glXSwapIntervalMESA", x_zero},
    {"absent", "XIQueryVersion", bad_request},
    {"xcb", "xcb_connect", xc_connect}, {"xcb", "xcb_connection_has_error", xc_has_error}, {"xcb", "xcb_disconnect", xc_disconnect},
    {"xcb", "xcb_get_setup", xc_get_setup}, {"xcb", "xcb_setup_roots_iterator", xc_roots}, {"xcb", "xcb_screen_next", xc_screen_next},
    {"xcb", "xcb_generate_id", xc_generate_id}, {"xcb", "xcb_get_file_descriptor", xc_fd}, {"xcb", "xcb_flush", xc_flush},
    {"xcb", "xcb_create_window", xc_create_window}, {"xcb", "xcb_create_window_checked", xc_create_window},
    {"xcb", "xcb_map_window", xc_map}, {"xcb", "xcb_map_window_checked", xc_map}, {"xcb", "xcb_unmap_window", xc_unmap},
    {"xcb", "xcb_destroy_window", xc_destroy}, {"xcb", "xcb_change_property", xc_change_property},
    {"xcb", "xcb_change_property_checked", xc_change_property}, {"xcb", "xcb_intern_atom", xc_intern_atom},
    {"xcb", "xcb_intern_atom_unchecked", xc_intern_atom}, {"xcb", "xcb_intern_atom_reply", xc_intern_atom_reply},
    {"xcb", "xcb_create_gc", xc_create_gc}, {"xcb", "xcb_change_gc", xc_change_gc}, {"xcb", "xcb_free_gc", xc_free_gc},
    {"xcb", "xcb_poly_fill_rectangle", xc_fill_rects}, {"xcb", "xcb_get_image", xc_get_image},
    {"xcb", "xcb_get_image_unchecked", xc_get_image}, {"xcb", "xcb_get_image_reply", xc_get_image_reply},
    {"xcb", "xcb_get_image_data", xc_get_image_data}, {"xcb", "xcb_get_image_data_length", xc_get_image_data_length},
    {"xcb", "xcb_request_check", xc_request_check}, {"xcb", "xcb_poll_for_event", xc_poll_for_event},
    {"xcb", "xcb_wait_for_event", xc_wait_for_event}, {"xcb", "xcb_send_event", xc_send_event},
    /* Qt's xcb platform plugin (Qt 5 and 6) and the xcb-util helpers: tools/lx_census.py's list */
    {"xcb", "xcb_get_extension_data", xc_get_extension_data}, {"xcb", "xcb_prefetch_extension_data", xc_prefetch_extension_data},
    {"xcb", "xcb_query_extension", xc_query_extension}, {"xcb", "xcb_query_extension_unchecked", xc_query_extension},
    {"xcb", "xcb_query_extension_reply", xc_query_extension_reply},
    {"xcb", "xcb_discard_reply", xc_discard}, {"xcb", "xcb_no_operation", xc_no_op}, {"xcb", "xcb_no_operation_checked", xc_no_op},
    {"xcb", "xcb_popcount", xc_popcount}, {"xcb", "xcb_str_sizeof", xc_str_sizeof}, {"xcb", "xcb_get_maximum_request_length", xc_max_request},
    {"xcb", "xcb_setup_pixmap_formats", xc_setup_formats}, {"xcb", "xcb_setup_pixmap_formats_length", xc_setup_formats_length},
    {"xcb", "xcb_setup_pixmap_formats_iterator", xc_setup_formats_iterator}, {"xcb", "xcb_format_next", xc_format_next},
    {"xcb", "xcb_screen_allowed_depths_iterator", xc_allowed_depths}, {"xcb", "xcb_depth_next", xc_depth_next},
    {"xcb", "xcb_depth_visuals_iterator", xc_depth_visuals}, {"xcb", "xcb_visualtype_next", xc_visualtype_next},
    {"xcb", "xcb_change_window_attributes", xc_change_window_attributes}, {"xcb", "xcb_change_window_attributes_checked", xc_change_window_attributes},
    {"xcb", "xcb_configure_window", xc_configure_window}, {"xcb", "xcb_configure_window_checked", xc_configure_window},
    {"xcb", "xcb_reparent_window", xc_reparent_window}, {"xcb", "xcb_clear_area", xc_clear_area},
    {"xcb", "xcb_get_geometry", xc_get_geometry}, {"xcb", "xcb_get_geometry_unchecked", xc_get_geometry}, {"xcb", "xcb_get_geometry_reply", xc_get_geometry_reply},
    {"xcb", "xcb_get_window_attributes", xc_get_window_attributes}, {"xcb", "xcb_get_window_attributes_unchecked", xc_get_window_attributes},
    {"xcb", "xcb_get_window_attributes_reply", xc_get_window_attributes_reply},
    {"xcb", "xcb_query_tree", xc_query_tree}, {"xcb", "xcb_query_tree_unchecked", xc_query_tree}, {"xcb", "xcb_query_tree_reply", xc_query_tree_reply},
    {"xcb", "xcb_query_tree_children", xc_query_tree_children}, {"xcb", "xcb_query_tree_children_length", xc_query_tree_children_length},
    {"xcb", "xcb_translate_coordinates", xc_translate_coordinates}, {"xcb", "xcb_translate_coordinates_unchecked", xc_translate_coordinates},
    {"xcb", "xcb_translate_coordinates_reply", xc_translate_coordinates_reply},
    {"xcb", "xcb_query_pointer", xc_query_pointer}, {"xcb", "xcb_query_pointer_reply", xc_query_pointer_reply}, {"xcb", "xcb_warp_pointer", xc_warp_pointer},
    {"xcb", "xcb_set_input_focus", xc_set_input_focus}, {"xcb", "xcb_get_input_focus", xc_get_input_focus}, {"xcb", "xcb_get_input_focus_reply", xc_get_input_focus_reply},
    {"xcb", "xcb_grab_pointer", xc_grab_pointer}, {"xcb", "xcb_grab_pointer_reply", xc_grab_pointer_reply},
    {"xcb", "xcb_grab_keyboard", xc_grab_keyboard}, {"xcb", "xcb_grab_keyboard_reply", xc_grab_keyboard_reply},
    {"xcb", "xcb_ungrab_pointer", xc_ungrab_pointer}, {"xcb", "xcb_ungrab_keyboard", xc_ungrab_keyboard}, {"xcb", "xcb_grab_server", xc_grab_server}, {"xcb", "xcb_ungrab_server", xc_grab_server},
    {"xcb", "xcb_bell", xc_bell}, {"xcb", "xcb_change_keyboard_control", xc_change_keyboard_control},
    {"xcb", "xcb_get_property", xc_get_property}, {"xcb", "xcb_get_property_unchecked", xc_get_property}, {"xcb", "xcb_get_property_reply", xc_get_property_reply},
    {"xcb", "xcb_get_property_value", xc_get_property_value}, {"xcb", "xcb_get_property_value_length", xc_get_property_value_length},
    {"xcb", "xcb_delete_property", xc_delete_property},
    {"xcb", "xcb_get_atom_name", xc_get_atom_name}, {"xcb", "xcb_get_atom_name_reply", xc_get_atom_name_reply},
    {"xcb", "xcb_get_atom_name_name", xc_get_atom_name_name}, {"xcb", "xcb_get_atom_name_name_length", xc_get_atom_name_name_length},
    {"xcb", "xcb_set_selection_owner", xc_set_selection_owner}, {"xcb", "xcb_get_selection_owner", xc_get_selection_owner},
    {"xcb", "xcb_get_selection_owner_reply", xc_get_selection_owner_reply}, {"xcb", "xcb_convert_selection", xc_convert_selection},
    {"xcb", "xcb_create_pixmap", xc_create_pixmap}, {"xcb", "xcb_create_pixmap_checked", xc_create_pixmap},
    {"xcb", "xcb_free_pixmap", xc_free_pixmap}, {"xcb", "xcb_free_pixmap_checked", xc_free_pixmap}, {"xcb", "xcb_copy_area", xc_copy_area},
    {"xcb", "xcb_put_image", xc_put_image}, {"xcb", "xcb_create_gc_checked", xc_create_gc}, {"xcb", "xcb_change_gc_checked", xc_change_gc},
    {"xcb", "xcb_set_clip_rectangles", xc_set_clip_rectangles},
    {"xcb", "xcb_create_colormap", xc_create_colormap}, {"xcb", "xcb_free_colormap", xc_free_id},
    {"xcb", "xcb_create_cursor", xc_create_cursor}, {"xcb", "xcb_create_glyph_cursor", xc_create_glyph_cursor}, {"xcb", "xcb_free_cursor", xc_free_id},
    {"xcb", "xcb_open_font", xc_open_font}, {"xcb", "xcb_close_font", xc_free_id},
    {"xcb", "xcb_get_keyboard_mapping", xc_get_keyboard_mapping}, {"xcb", "xcb_get_keyboard_mapping_reply", xc_get_keyboard_mapping_reply},
    {"xcb", "xcb_get_keyboard_mapping_keysyms", xc_get_keyboard_mapping_keysyms},
    {"xcb", "xcb_get_modifier_mapping", xc_get_modifier_mapping}, {"xcb", "xcb_get_modifier_mapping_reply", xc_get_modifier_mapping_reply},
    {"xcb", "xcb_get_modifier_mapping_keycodes", xc_get_modifier_mapping_keycodes}, {"xcb", "xcb_get_modifier_mapping_keycodes_length", xc_get_modifier_mapping_keycodes_length},
    {"xcb", "xcb_poll_for_queued_event", xc_poll_for_queued_event},
    {"x11", "XDrawRectangles", x_draw_rectangles}, {"x11", "XCreateBitmapFromData", x_create_bitmap_from_data},
    {"x11", "XSetClipOrigin", x_gc_ignored}, {"x11", "XSetDashes", x_gc_ignored}, {"x11", "XSetFillRule", x_gc_ignored},
    {"x11", "XSetStipple", x_gc_ignored}, {"x11", "XSetTSOrigin", x_gc_ignored}, {"x11", "XSetTile", x_gc_ignored},
    {"x11", "XGetRGBColormaps", x_get_rgb_colormaps}, {"x11", "XStoreColors", x_store_colors},
    {"x11", "XmbTextListToTextProperty", x_mb_text_list_to_text_property},
};
/* RENDER, XInput2, RandR and the rest of the "absent" libraries: every function answers 0 (False, NULL, none found)
   unless named above, which is how a program learns an extension is not there */
/* DAISY_X11_TRACE=1: each X function the program calls that the layer does not carry is named once, as it is first
   called (the bridge resolves a name then): answered 0, or missing (the bridge stops on it). =2 names every function. */
static int x11_trace(void) { static int t = -1; if (t < 0) { const char *e = getenv("DAISY_X11_TRACE"); t = e ? atoi(e) : 0; } return t; }
void *lx_x11_sym(const char *lib, const char *name) {
    int glx = !strncmp(name, "glX", 3);
    for (unsigned k = 0; k < sizeof table / sizeof *table; k++)
        if (!strcmp(table[k].name, name) && (glx || !strcmp(table[k].lib, lib) || !strcmp(lib, "absent") || !strcmp(lib, "x11") || !strcmp(lib, "xext"))) {
            if (x11_trace() > 1) fprintf(stderr, "x11: %s %s\n", lib, name);
            return table[k].fn;
        }
    if (!strcmp(lib, "absent") || !strcmp(lib, "xext")) {                       /* XShape, XSync, DPMS...: not there */
        if (x11_trace()) fprintf(stderr, "x11: %s %s: not in the layer, answered 0\n", lib, name);
        return (void *)absent0;
    }
    if (x11_trace()) fprintf(stderr, "x11: %s %s: not in the layer, missing\n", lib, name);
    return 0;
}
/* the layer's GL overrides first (framebuffer 0 is the GLX drawable's), then Apple's */
void *lx_gl_override(const char *name) { return mx_gl_override(name); }
#else
/* built without the kit's X11 headers: no X11 layer, and the AppKit half's callbacks go nowhere */
void *lx_x11_sym(const char *lib, const char *name) { (void)lib; (void)name; return 0; }
void *lx_gl_override(const char *name) { (void)name; return 0; }
int lx_x11_fd(void) { return -1; }
struct pollfd;
int lx_x11_poll(struct pollfd *fds, int n, int timeout) { (void)fds; (void)n; (void)timeout; return -1; }
void x11_key(uint64_t w, int p, unsigned k, unsigned s, int x, int y) { (void)w; (void)p; (void)k; (void)s; (void)x; (void)y; }
void x11_button(uint64_t w, int p, unsigned b, unsigned s, int x, int y) { (void)w; (void)p; (void)b; (void)s; (void)x; (void)y; }
void x11_motion(uint64_t w, unsigned s, int x, int y) { (void)w; (void)s; (void)x; (void)y; }
void x11_crossing(uint64_t w, int e, int x, int y) { (void)w; (void)e; (void)x; (void)y; }
void x11_focus(uint64_t w, int i) { (void)w; (void)i; }
void x11_configure(uint64_t w, int x, int y, int ww, int h) { (void)w; (void)x; (void)y; (void)ww; (void)h; }
void x11_close(uint64_t w) { (void)w; }
void x11_app_active(int a) { (void)a; }
int x11_drop_accepts(uint64_t w) { (void)w; return 0; }
int x11_drag_enter(uint64_t w, int x, int y, const char *u, const char *t) { (void)w; (void)x; (void)y; (void)u; (void)t; return 0; }
int x11_drag_motion(uint64_t w, int x, int y) { (void)w; (void)x; (void)y; return 0; }
void x11_drag_leave(uint64_t w) { (void)w; }
void x11_drop(uint64_t w, int x, int y, const char *u, const char *t) { (void)w; (void)x; (void)y; (void)u; (void)t; }
int x11_drag_out(uint64_t w, char **u, char **t) { (void)w; *u = *t = 0; return 0; }
void x11_drag_out_done(uint64_t w, int x, int y) { (void)w; (void)x; (void)y; }
#endif
