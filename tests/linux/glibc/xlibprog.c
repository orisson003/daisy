/* A plain Xlib program built for Linux against Debian's libx11-dev and libxext-dev, run on the layer's own X11 on
   AppKit (docs/LINUX.md section 6, linux/lx_x11.c). It opens the display, makes a window (hidden under
   DAISY_X11_HIDDEN, as tests/linux/build.sh runs it), names it, asks for WM_DELETE_WINDOW, maps it, waits for the
   Expose, draws a filled rectangle, a line and text with a core font, sends itself a key event (XSendEvent), waits for
   it through ConnectionNumber and poll() as an event loop does, reads it with XLookupString, and reads the pixels back
   with XGetImage (XGetPixel and XDestroyImage are Xlib's macros over the image's own function pointers). MIT-SHM: an
   XShm image in a shmget segment goes into a pixmap. With "unimplemented" it calls XkbGetKeyboard, which the layer
   does not have: the program must stop and name it (the negative control). BAD on a wrong value; "done", status 42. */
#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/extensions/XShm.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>

int main(int argc, char **argv) {
    Display *d = XOpenDisplay(NULL);
    if (!d) { printf("BAD XOpenDisplay\n"); return 1; }
    if (argc > 1 && !strcmp(argv[1], "unimplemented")) { XkbGetKeyboard(d, XkbAllComponentsMask, XkbUseCoreKbd); printf("BAD returned\n"); return 1; }
    int s = DefaultScreen(d);
    printf("display %s, vendor %s, screen %dx%d, depth %d, visual class %d\n", DisplayString(d), ServerVendor(d),
           DisplayWidth(d, s), DisplayHeight(d, s), DefaultDepth(d, s), DefaultVisual(d, s)->class);
    if (DefaultDepth(d, s) != 24 || DefaultVisual(d, s)->class != TrueColor) printf("BAD visual\n");
    Window w = XCreateSimpleWindow(d, RootWindow(d, s), 10, 10, 200, 120, 1, BlackPixel(d, s), WhitePixel(d, s));
    XSelectInput(d, w, ExposureMask | KeyPressMask | StructureNotifyMask);
    XStoreName(d, w, "DAISY Xlib");
    Atom del = XInternAtom(d, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(d, w, &del, 1);
    XMapWindow(d, w);
    XEvent e; int mapped = 0, exposed = 0;
    while (!exposed) { XNextEvent(d, &e); if (e.type == MapNotify) mapped = 1; if (e.type == Expose) exposed = 1; }
    printf("MapNotify %d, Expose %d (%dx%d)\n", mapped, exposed, e.xexpose.width, e.xexpose.height);
    if (!mapped || e.xexpose.width != 200 || e.xexpose.height != 120) printf("BAD map/expose\n");
    GC gc = XCreateGC(d, w, 0, NULL);
    XSetForeground(d, gc, 0x2080c0); XFillRectangle(d, w, gc, 20, 20, 100, 50);
    XSetForeground(d, gc, 0xff0000); XDrawLine(d, w, gc, 0, 115, 199, 115);
    XFontStruct *f = XLoadQueryFont(d, "fixed");
    if (!f) printf("BAD font\n");
    XSetFont(d, gc, f->fid); XSetForeground(d, gc, BlackPixel(d, s));
    XDrawString(d, w, gc, 10, 100, "Hello X11", 9);
    printf("font ascent %d descent %d width of text %d\n", f->ascent, f->descent, XTextWidth(f, "Hello X11", 9));
    XFlush(d);
    /* a key event sent to ourselves, found through the display's descriptor */
    XEvent k; memset(&k, 0, sizeof k);
    k.xkey.type = KeyPress; k.xkey.display = d; k.xkey.window = w; k.xkey.root = RootWindow(d, s);
    k.xkey.keycode = XKeysymToKeycode(d, XK_a); k.xkey.state = ShiftMask; k.xkey.same_screen = True;
    if (!XSendEvent(d, w, False, KeyPressMask, &k)) printf("BAD XSendEvent\n");
    struct pollfd pf = {ConnectionNumber(d), POLLIN, 0};
    int pr = poll(&pf, 1, 1000);
    printf("poll on ConnectionNumber %d: %d\n", ConnectionNumber(d), pr);
    if (pr != 1) printf("BAD poll did not wake\n");
    XNextEvent(d, &e);
    char buf[8] = {0}; KeySym ks = 0;
    int n = e.type == KeyPress ? XLookupString(&e.xkey, buf, sizeof buf, &ks, NULL) : -1;
    printf("event %d, send_event %d, keycode %u, XLookupString \"%s\" (%d), keysym %s\n", e.type, e.xany.send_event,
           e.xkey.keycode, buf, n, XKeysymToString(ks));
    if (e.type != KeyPress || !e.xany.send_event || strcmp(buf, "A") || ks != XK_A) printf("BAD key event\n");
    /* the pixels */
    XImage *im = XGetImage(d, w, 0, 0, 200, 120, AllPlanes, ZPixmap);
    unsigned long rect = XGetPixel(im, 50, 40), bg = XGetPixel(im, 150, 10), ln = XGetPixel(im, 100, 115);
    int ink = 0;
    for (int y = 85; y < 104; y++) for (int x = 10; x < 10 + XTextWidth(f, "Hello X11", 9); x++) if ((XGetPixel(im, x, y) & 0xffffff) < 0x808080) ink++;
    printf("XGetImage: rectangle %06lx, background %06lx, line %06lx, dark text pixels %d\n", rect, bg, ln, ink);
    if (rect != 0x2080c0 || bg != 0xffffff || ln != 0xff0000) printf("BAD pixels\n");
    if (ink < 30) printf("BAD no text drawn\n");
    XDestroyImage(im);
    /* properties */
    char *name = NULL; XFetchName(d, w, &name);
    printf("WM_NAME \"%s\", atom WM_DELETE_WINDOW %lu = %s\n", name ? name : "", del, XGetAtomName(d, del));
    if (!name || strcmp(name, "DAISY Xlib")) printf("BAD WM_NAME\n");
    XFree(name);
    /* extensions: MIT-SHM is there, RENDER is not */
    int op, ev, er;
    printf("MIT-SHM %d, RENDER %d\n", XQueryExtension(d, "MIT-SHM", &op, &ev, &er), XQueryExtension(d, "RENDER", &op, &ev, &er));
    if (!XShmQueryExtension(d)) printf("BAD XShmQueryExtension\n");
    XShmSegmentInfo si; XImage *sh = XShmCreateImage(d, DefaultVisual(d, s), 24, ZPixmap, NULL, &si, 16, 16);
    si.shmid = shmget(IPC_PRIVATE, (size_t)sh->bytes_per_line * sh->height, IPC_CREAT | 0600);
    si.shmaddr = sh->data = shmat(si.shmid, NULL, 0); si.readOnly = False;
    if (si.shmid < 0 || si.shmaddr == (char *)-1) printf("BAD shm segment\n");
    XShmAttach(d, &si);
    for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) XPutPixel(sh, x, y, 0x00ff80);
    Pixmap pm = XCreatePixmap(d, w, 16, 16, 24);
    XShmPutImage(d, pm, gc, sh, 0, 0, 0, 0, 16, 16, False);
    XImage *back = XGetImage(d, pm, 0, 0, 16, 16, AllPlanes, ZPixmap);
    printf("XShmPutImage into a pixmap: %06lx\n", XGetPixel(back, 7, 7));
    if (XGetPixel(back, 7, 7) != 0x00ff80) printf("BAD shm image\n");
    XDestroyImage(back); XShmDetach(d, &si); shmdt(si.shmaddr); shmctl(si.shmid, IPC_RMID, NULL);
    XFreePixmap(d, pm); XFreeGC(d, gc); XFreeFont(d, f);
    XDestroyWindow(d, w); XCloseDisplay(d);
    printf("done\n");
    return 42;
}
