/* The two halves of the X11 layer (docs/LINUX.md section 6) and what they say to each other. Xlib's headers and
   AppKit's cannot share a file (both define Cursor, Picture, Region, ...), so linux/lx_x11.c speaks Xlib to the
   program with Debian's own X11 headers, and linux/lx_x11mac.m speaks AppKit, CoreText and CGL to the Mac; this header
   uses neither's types. Pixels are 32-bit 0x00RRGGBB (X's TrueColor at depth 24), rows top to bottom. */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct mx_win mx_win;

/* AppKit (lx_x11mac.m): the application, windows, events. hidden: windows are made but never shown (tests) */
void mx_init(int hidden, int *screen_w, int *screen_h, int *screen_mm_w, int *screen_mm_h);
mx_win *mx_window_new(uint64_t xid, int x, int y, int w, int h);
void mx_window_show(mx_win *m, int show);
void mx_window_title(mx_win *m, const char *utf8);
void mx_window_frame(mx_win *m, int x, int y, int w, int h);
void mx_window_destroy(mx_win *m);
void mx_window_minimize(mx_win *m);
void mx_window_fullscreen(mx_win *m, int on);   /* the Mac's full screen, on or off */
void mx_window_zoom(mx_win *m, int on);         /* maximized (the Mac's zoom), on or off */
void mx_window_drag(mx_win *m);                 /* the person's mouse drag moves the window (_NET_WM_MOVERESIZE move) */
void mx_window_present(mx_win *m, const uint32_t *px, int w, int h);   /* what the window shows */
void mx_pump(double seconds);          /* run the Mac's events for up to seconds (0: what is waiting) */
/* the Mac's pasteboard (DAISY_X11_PASTEBOARD names a private one instead of the general pasteboard: DAISY's tests).
   As text (mx_paste_get: malloc'd UTF-8, or 0 when it holds none), and by kind: plain text, HTML, a PNG picture (a
   TIFF or other picture the pasteboard holds comes out as PNG). mx_paste_put replaces what it holds with every kind
   given (n 0: that kind absent). Its change count says whether another Mac app copied since. */
enum { MX_TEXT = 1, MX_HTML = 2, MX_PNG = 4 };
char *mx_paste_get(void);
void mx_paste_set(const char *utf8, int n);
int mx_paste_kinds(void);
unsigned char *mx_paste_data(int kind, size_t *n);
void mx_paste_put(const char *text, size_t tn, const char *html, size_t hn, const unsigned char *png, size_t pn);
long mx_paste_count(void);

/* text with the Mac's fixed-pitch font (CoreText), for X's core fonts: metrics, and drawing into a pixel buffer */
void mx_font_metrics(int px_size, int *ascent, int *descent, int *advance);
void mx_draw_text(uint32_t *px, int w, int h, int x, int baseline, const char *s, int n, uint32_t rgb, int px_size);

/* GLX on CGL: a legacy (2.1) context; making it current on a drawable binds a framebuffer object of the drawable's
   size, which SwapBuffers reads back into the drawable's pixels */
typedef struct mx_gl mx_gl;
mx_gl *mx_gl_new(mx_gl *share);
void mx_gl_free(mx_gl *g);
int mx_gl_make_current(mx_gl *g, uint64_t drawable, int w, int h);   /* g 0: none current */
void mx_gl_swap(mx_gl *g, uint32_t *px, int w, int h);                /* the drawable's framebuffer into px */
unsigned mx_gl_default_fbo(void);      /* the current drawable's framebuffer: what "framebuffer 0" means */
void *mx_gl_override(const char *name);   /* GL entry points the layer answers itself (framebuffer 0) */

/* the Xlib half (lx_x11.c) hears about input and window changes, on the main thread inside mx_pump */
void x11_key(uint64_t win, int press, unsigned keycode, unsigned state, int x, int y);
void x11_button(uint64_t win, int press, unsigned button, unsigned state, int x, int y);
void x11_motion(uint64_t win, unsigned state, int x, int y);
void x11_crossing(uint64_t win, int enter, int x, int y);
void x11_focus(uint64_t win, int in);
void x11_configure(uint64_t win, int x, int y, int w, int h);
void x11_close(uint64_t win);
void x11_app_active(int active);       /* the app became active (1) or another app did (0) */
/* drag and drop with the Mac (XDND on the X side). A drop from the Mac (Finder files as a text/uri-list of file://
   URIs, text as UTF-8): x11_drop_accepts says whether the window under it takes drops (XdndAware), x11_drop delivers
   it at window pixels x, y. A drag out of the program: x11_drag_out answers 1, with malloc'd copies, while the program
   is dragging (it owns XdndSelection with a button held) and its data is fetched; x11_drag_out_done ends the program's
   drag (a button release at x, y) once the Mac's drag is over. */
int x11_drop_accepts(uint64_t win);
int x11_drag_enter(uint64_t win, int x, int y, const char *uris, const char *text);   /* XdndEnter + Position; 0: not taken */
int x11_drag_motion(uint64_t win, int x, int y);   /* XdndPosition; 1 while the program's last XdndStatus accepts */
void x11_drag_leave(uint64_t win);
void x11_drop(uint64_t win, int x, int y, const char *uris, const char *text);   /* uris/text only when not entered */
int x11_drag_out(uint64_t win, char **uris, char **text);
void x11_drag_out_done(uint64_t win, int x, int y);
