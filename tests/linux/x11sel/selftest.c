/* tests/linux/x11sel/selftest.c: the X11 layer's selections, clipboard and drag and drop, driven the way GTK and Qt
   drive them, on this Mac (run.sh builds it with linux/lx_x11.c, lx_x11mac.m and lx_common.c and Debian's X11
   headers). The program side here is a small toolkit: it owns selections and answers SelectionRequests (INCR past
   100 KB, as GTK does past its request size), and asks for conversions and reads INCR answers. The Mac's pasteboard is
   a private named one (DAISY_X11_PASTEBOARD), never the person's; windows are hidden (DAISY_X11_HIDDEN). Exit 0 when
   every arm passes. */
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <stdint.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "lx_x11.h"

void *lx_x11_sym(const char *lib, const char *name);
uint64_t lx_bridge_stub(const char *name) { (void)name; return 0; }
void *lx_guest_malloc(uint64_t n) { return malloc(n); }

#define MAC_CLIP_WIN 0x1ffffeu
#define MAC_DND_WIN 0x1ffffdu
static int fails;
static void arm(const char *name, int ok, const char *got) { printf("%s  %s%s%s\n", ok ? "ok   " : "FAIL ", name, ok || !got ? "" : "   got: ", ok || !got ? "" : got); if (!ok) fails++; }

static Display *dpy;
static Atom (*InternAtom)(Display *, const char *, Bool);
static int (*ChangeProperty)(Display *, Window, Atom, Atom, int, int, const unsigned char *, int);
static int (*GetWindowProperty)(Display *, Window, Atom, long, long, Bool, Atom, Atom *, int *, unsigned long *, unsigned long *, unsigned char **);
static int (*DeleteProperty)(Display *, Window, Atom);
static Status (*SendEvent)(Display *, Window, Bool, long, XEvent *);
static int (*NextEvent)(Display *, XEvent *);
static int (*Pending)(Display *);
static int (*SelectInput)(Display *, Window, long);
static int (*SetSelectionOwner)(Display *, Atom, Window, Time);
static Window (*GetSelectionOwner)(Display *, Atom);
static int (*ConvertSelection)(Display *, Atom, Atom, Atom, Window, Time);
static Atom A(const char *n) { return InternAtom(dpy, n, False); }

/* what the toolkit side offers when it owns a selection */
typedef struct { Atom target; const unsigned char *d; size_t n; } offer;
static offer offers[8]; static int noffers;
static struct { Window req; Atom pa, type; const unsigned char *d; size_t n, off; int on; } out;   /* our INCR to a requestor */
static int incr_used;

/* the toolkit's event handling: answer SelectionRequests (TARGETS and each offer; INCR past 100 KB), feed our INCR */
static XEvent last_client; static int nclient;
static void handle(XEvent *e) {
    if (e->type == SelectionRequest) {
        XSelectionRequestEvent *r = &e->xselectionrequest; int ok = 0;
        if (r->target == A("TARGETS")) {
            long l[9]; int n = 0; l[n++] = (long)A("TARGETS");
            for (int k = 0; k < noffers; k++) l[n++] = (long)offers[k].target;
            ChangeProperty(dpy, r->requestor, r->property, XA_ATOM, 32, PropModeReplace, (unsigned char *)l, n); ok = 1;
        } else for (int k = 0; k < noffers; k++) if (offers[k].target == r->target) {
            if (offers[k].n > 100000) {
                long sz = (long)offers[k].n; SelectInput(dpy, r->requestor, PropertyChangeMask);
                ChangeProperty(dpy, r->requestor, r->property, A("INCR"), 32, PropModeReplace, (unsigned char *)&sz, 1);
                out.req = r->requestor; out.pa = r->property; out.type = r->target; out.d = offers[k].d; out.n = offers[k].n; out.off = 0; out.on = 1;
                incr_used++;
            } else ChangeProperty(dpy, r->requestor, r->property, r->target, 8, PropModeReplace, offers[k].d, (int)offers[k].n);
            ok = 1;
        }
        XEvent n; memset(&n, 0, sizeof n); n.type = SelectionNotify; n.xselection.requestor = r->requestor; n.xselection.selection = r->selection;
        n.xselection.target = r->target; n.xselection.property = ok ? r->property : None; n.xselection.time = r->time;
        SendEvent(dpy, r->requestor, False, 0, &n);
    } else if (e->type == PropertyNotify && out.on && e->xproperty.window == out.req && e->xproperty.atom == out.pa && e->xproperty.state == PropertyDelete) {
        size_t c = out.n - out.off; if (c > 100000) c = 100000;
        ChangeProperty(dpy, out.req, out.pa, out.type, 8, PropModeReplace, out.d + out.off, (int)c);
        out.off += c; if (!c) out.on = 0;
    } else if (e->type == ClientMessage) { last_client = *e; nclient++; }
}
static void run(int rounds) { for (int k = 0; k < rounds; k++) { while (Pending(dpy)) { XEvent e; NextEvent(dpy, &e); handle(&e); } usleep(2000); } }

/* the toolkit as a requestor: convert, then read the answer (INCR pieces too) */
static unsigned char *convert(Window w, Atom sel, Atom target, size_t *n, Atom *type_out) {
    Atom pa = A("TEST_PROP"); *n = 0; if (type_out) *type_out = None;
    ConvertSelection(dpy, sel, target, pa, w, CurrentTime);
    for (int k = 0; k < 500; k++) {
        XEvent e; if (!Pending(dpy)) { usleep(2000); continue; }
        NextEvent(dpy, &e);
        if (e.type != SelectionNotify || e.xselection.requestor != w) { handle(&e); continue; }
        if (e.xselection.property == None) return 0;
        Atom type; int fmt; unsigned long nn, after; unsigned char *d = 0;
        GetWindowProperty(dpy, w, pa, 0, 1L << 28, True, AnyPropertyType, &type, &fmt, &nn, &after, &d);
        if (type_out) *type_out = type;
        if (type != A("INCR")) { *n = fmt == 32 ? nn * sizeof(long) : nn; return d; }
        free(d); unsigned char *buf = 0; size_t len = 0;
        for (int j = 0; j < 5000; j++) {   /* each NewValue: read with delete, to the empty end */
            XEvent p; if (!Pending(dpy)) { usleep(1000); continue; }
            NextEvent(dpy, &p);
            if (p.type != PropertyNotify || p.xproperty.window != w || p.xproperty.atom != pa || p.xproperty.state != PropertyNewValue) { handle(&p); continue; }
            GetWindowProperty(dpy, w, pa, 0, 1L << 28, True, AnyPropertyType, &type, &fmt, &nn, &after, &d);
            if (!nn) { free(d); *n = len; return buf ? buf : calloc(1, 1); }
            buf = realloc(buf, len + nn + 1); memcpy(buf + len, d, nn); len += nn; buf[len] = 0; free(d);
        }
        free(buf); return 0;
    }
    return 0;
}

int main(void) {
    char pbn[64]; snprintf(pbn, sizeof pbn, "daisy-x11-selftest-%d", getpid());
    setenv("DAISY_X11_PASTEBOARD", pbn, 1); setenv("DAISY_X11_HIDDEN", "1", 1);
    Display *(*XOpenDisplay_)(const char *) = lx_x11_sym("x11", "XOpenDisplay");
    Window (*XCreateSimpleWindow_)(Display *, Window, int, int, unsigned, unsigned, unsigned, unsigned long, unsigned long) = lx_x11_sym("x11", "XCreateSimpleWindow");
    int (*XDestroyWindow_)(Display *, Window) = lx_x11_sym("x11", "XDestroyWindow");
    InternAtom = lx_x11_sym("x11", "XInternAtom"); ChangeProperty = lx_x11_sym("x11", "XChangeProperty");
    GetWindowProperty = lx_x11_sym("x11", "XGetWindowProperty"); DeleteProperty = lx_x11_sym("x11", "XDeleteProperty");
    SendEvent = lx_x11_sym("x11", "XSendEvent"); NextEvent = lx_x11_sym("x11", "XNextEvent"); Pending = lx_x11_sym("x11", "XPending");
    SelectInput = lx_x11_sym("x11", "XSelectInput"); SetSelectionOwner = lx_x11_sym("x11", "XSetSelectionOwner");
    GetSelectionOwner = lx_x11_sym("x11", "XGetSelectionOwner"); ConvertSelection = lx_x11_sym("x11", "XConvertSelection");
    arm("the layer hands out XSetSelectionOwner, XGetSelectionOwner and XConvertSelection (GTK's selection calls)",
        SetSelectionOwner && GetSelectionOwner && ConvertSelection, 0);
    if (!SetSelectionOwner || !GetSelectionOwner || !ConvertSelection) { printf("FAIL: %d failed\n", fails); return 1; }
    dpy = XOpenDisplay_(0);
    Window w = XCreateSimpleWindow_(dpy, DefaultRootWindow(dpy), 0, 0, 200, 100, 0, 0, 0);
    Window w2 = XCreateSimpleWindow_(dpy, DefaultRootWindow(dpy), 0, 0, 50, 50, 0, 0, 0);
    SelectInput(dpy, w, PropertyChangeMask); SelectInput(dpy, w2, PropertyChangeMask);
    char got[160];

    /* copy out: text, HTML and a 600 KB picture (INCR) onto the Mac's pasteboard together */
    static unsigned char png[600000]; for (size_t k = 0; k < sizeof png; k++) png[k] = (unsigned char)(k * 7 + 3);
    memcpy(png, "\x89PNG\r\n\x1a\n", 8);
    const char *txt = "copied from X", *html = "<b>copied</b> from X";
    offers[0] = (offer){A("UTF8_STRING"), (const unsigned char *)txt, strlen(txt)};
    offers[1] = (offer){A("text/html"), (const unsigned char *)html, strlen(html)};
    offers[2] = (offer){A("image/png"), png, sizeof png}; noffers = 3;
    SetSelectionOwner(dpy, A("CLIPBOARD"), w, CurrentTime);
    run(300);
    size_t tn = 0, hn = 0, pn = 0; unsigned char *t = mx_paste_data(MX_TEXT, &tn), *h = mx_paste_data(MX_HTML, &hn), *p = mx_paste_data(MX_PNG, &pn);
    snprintf(got, sizeof got, "text %zu, html %zu, png %zu bytes, INCR used %d", tn, hn, pn, incr_used);
    arm("copy out: the program's text, HTML and a 600 KB PNG (sent INCR, in 100 KB pieces) reach the Mac's pasteboard together",
        t && tn == strlen(txt) && !memcmp(t, txt, tn) && h && hn == strlen(html) && !memcmp(h, html, hn) && p && pn == sizeof png && !memcmp(p, png, pn) && incr_used == 1, got);
    free(t); free(h); free(p);
    arm("the program still owns CLIPBOARD after its own copy reached the pasteboard", GetSelectionOwner(dpy, A("CLIPBOARD")) == w, 0);

    /* another Mac app copies: the program is told (SelectionClear), the Mac owns CLIPBOARD; paste in, 700 KB INCR */
    static char big[700001]; for (size_t k = 0; k < 700000; k++) big[k] = (char)('a' + k % 26); big[700000] = 0;
    const char *mh = "<i>from the Mac</i>";
    mx_paste_put(big, 700000, mh, strlen(mh), 0, 0);
    Window o = GetSelectionOwner(dpy, A("CLIPBOARD"));
    int cleared = 0; for (int k = 0; k < 50 && !cleared; k++) { while (Pending(dpy)) { XEvent e; NextEvent(dpy, &e); if (e.type == SelectionClear && e.xselectionclear.window == w) cleared = 1; else handle(&e); } usleep(1000); }
    arm("a copy in another Mac app ends the program's ownership (SelectionClear) and the Mac owns CLIPBOARD", o == MAC_CLIP_WIN && cleared, 0);
    size_t n = 0; unsigned char *tg = convert(w, A("CLIPBOARD"), A("TARGETS"), &n, 0);
    int has_u = 0, has_h = 0, has_p = 0;
    for (size_t k = 0; tg && k < n / sizeof(long); k++) { Atom a = (Atom)((long *)tg)[k]; has_u |= a == A("UTF8_STRING"); has_h |= a == A("text/html"); has_p |= a == A("image/png"); }
    free(tg);
    arm("paste in: TARGETS lists what the pasteboard holds (text and HTML) and not what it lacks (no image/png)", has_u && has_h && !has_p, 0);
    Atom ty = 0; unsigned char *pt = convert(w, A("CLIPBOARD"), A("UTF8_STRING"), &n, &ty);
    snprintf(got, sizeof got, "%zu bytes, first type %s", n, ty == A("INCR") ? "INCR" : "not INCR");
    arm("paste in: 700 KB of text comes as INCR (over 256 KB), piece by piece as the program deletes the property, whole", pt && n == 700000 && !memcmp(pt, big, n) && ty == A("INCR"), got);
    free(pt);
    unsigned char *ph = convert(w, A("CLIPBOARD"), A("text/html"), &n, 0);
    arm("paste in: the pasteboard's HTML as text/html", ph && n == strlen(mh) && !memcmp(ph, mh, n), 0);
    free(ph);
    arm("negative control: image/png the pasteboard does not hold is refused (property None)", !convert(w, A("CLIPBOARD"), A("image/png"), &n, 0), 0);
    unsigned char *ts = convert(w, A("CLIPBOARD"), A("TIMESTAMP"), &n, &ty);
    arm("TIMESTAMP: an INTEGER, the time the Mac's side came to own CLIPBOARD (not zero)", ts && ty == XA_INTEGER && n == sizeof(long) && ((long *)ts)[0] != 0, 0);
    free(ts);
    {   /* MULTIPLE: three (target, property) pairs in one request; the one the Mac lacks comes back with property None */
        long pairs[6] = {(long)A("text/html"), (long)A("P1"), (long)A("image/png"), (long)A("P2"), (long)A("TIMESTAMP"), (long)A("P3")};
        ChangeProperty(dpy, w, A("MPAIRS"), A("ATOM_PAIR"), 32, PropModeReplace, (unsigned char *)pairs, 6);
        ConvertSelection(dpy, A("CLIPBOARD"), A("MULTIPLE"), A("MPAIRS"), w, CurrentTime);
        int notified = 0;
        for (int k = 0; k < 200 && !notified; k++) { while (Pending(dpy)) { XEvent e; NextEvent(dpy, &e); if (e.type == SelectionNotify && e.xselection.target == A("MULTIPLE")) notified = e.xselection.property == A("MPAIRS") ? 1 : -1; } usleep(1000); }
        Atom t1, t3, tp; int f1, f3, fp; unsigned long n1, n3, np, a1; unsigned char *d1 = 0, *d3 = 0, *dp = 0;
        GetWindowProperty(dpy, w, A("MPAIRS"), 0, 64, False, AnyPropertyType, &tp, &fp, &np, &a1, &dp);
        GetWindowProperty(dpy, w, A("P1"), 0, 1024, True, AnyPropertyType, &t1, &f1, &n1, &a1, &d1);
        GetWindowProperty(dpy, w, A("P3"), 0, 4, True, AnyPropertyType, &t3, &f3, &n3, &a1, &d3);
        long *pr = (long *)dp;
        snprintf(got, sizeof got, "notified %d, pairs %lu, P1 %lu bytes, P2 -> %ld, P3 type %lu", notified, np, n1, pr && np == 6 ? pr[3] : -1L, (unsigned long)t3);
        arm("MULTIPLE: each pair converted (text/html into P1, TIMESTAMP into P3), the missing image/png's property set to None, one SelectionNotify",
            notified == 1 && pr && np == 6 && pr[1] == (long)A("P1") && pr[3] == None && pr[5] == (long)A("P3")
            && d1 && n1 == strlen(mh) && !memcmp(d1, mh, n1) && t3 == XA_INTEGER, got);
        free(d1); free(d3); free(dp);
    }

    /* PRIMARY: kept in the layer, never on the pasteboard; it outlives its owner window */
    long before = mx_paste_count();
    const char *sel = "selected words";
    offers[0] = (offer){A("UTF8_STRING"), (const unsigned char *)sel, strlen(sel)}; noffers = 1;
    SetSelectionOwner(dpy, XA_PRIMARY, w2, CurrentTime);
    run(100);
    XDestroyWindow_(dpy, w2);
    Window po = GetSelectionOwner(dpy, XA_PRIMARY);
    unsigned char *pp = convert(w, XA_PRIMARY, A("UTF8_STRING"), &n, 0);
    char *pb = mx_paste_get();
    arm("PRIMARY: the selection is kept in the layer after its window is gone (middle-click still pastes it), and the Mac's pasteboard is untouched",
        po == MAC_CLIP_WIN && pp && n == strlen(sel) && !memcmp(pp, sel, n) && mx_paste_count() == before && pb && strlen(pb) == 700000, 0);
    free(pp); free(pb);

    /* a drop from the Mac: XdndEnter, XdndPosition, the program's Status, XdndDrop, the uri-list, XdndFinished */
    arm("negative control: a window without XdndAware takes no drop", !x11_drop_accepts(w), 0);
    long v = 5; ChangeProperty(dpy, w, A("XdndAware"), XA_ATOM, 32, PropModeReplace, (unsigned char *)&v, 1);
    arm("a window with XdndAware takes drops", x11_drop_accepts(w) == 1, 0);
    nclient = 0; x11_drop(w, 10, 20, "file:///Volumes/Data/a.txt\r\n", 0);
    run(5);
    int entered = 0; XEvent pos = last_client;
    if (nclient >= 2 && pos.xclient.message_type == A("XdndPosition")) entered = 1;
    Window src = (Window)pos.xclient.data.l[0];
    XEvent st; memset(&st, 0, sizeof st); st.type = ClientMessage; st.xclient.window = src; st.xclient.message_type = A("XdndStatus"); st.xclient.format = 32;
    st.xclient.data.l[0] = (long)w; st.xclient.data.l[1] = 1; st.xclient.data.l[4] = (long)A("XdndActionCopy");
    nclient = 0; SendEvent(dpy, src, False, 0, &st); run(5);
    int dropped = nclient == 1 && last_client.xclient.message_type == A("XdndDrop");
    unsigned char *ul = convert(w, A("XdndSelection"), A("text/uri-list"), &n, 0);
    snprintf(got, sizeof got, "enter+position %d, drop %d, uri-list %zu bytes", entered, dropped, n);
    arm("a drop from the Mac: XdndEnter and XdndPosition, then XdndDrop once the program accepts, and the files as text/uri-list",
        entered && src == MAC_DND_WIN && dropped && ul && n == strlen("file:///Volumes/Data/a.txt\r\n"), got);
    free(ul);
    XEvent fin = st; fin.xclient.message_type = A("XdndFinished"); SendEvent(dpy, src, False, 0, &fin); run(2);
    arm("XdndFinished ends the drop: XdndSelection is no longer the Mac's", GetSelectionOwner(dpy, A("XdndSelection")) != MAC_DND_WIN, 0);

    /* a drag from the Mac moving over the window: Position at every move, the program's Status decides */
    nclient = 0;
    int en = x11_drag_enter(w, 5, 5, 0, "dragged text"); run(3);
    int after_enter = nclient;
    int m0 = x11_drag_motion(w, 20, 30); run(3);
    long where = last_client.xclient.message_type == A("XdndPosition") ? last_client.xclient.data.l[2] : -1;
    XEvent sr = st; sr.xclient.data.l[1] = 0; SendEvent(dpy, MAC_DND_WIN, False, 0, &sr);
    int m1 = x11_drag_motion(w, 21, 31);
    XEvent sa = st; sa.xclient.data.l[1] = 1; SendEvent(dpy, MAC_DND_WIN, False, 0, &sa);
    int m2 = x11_drag_motion(w, 22, 32); run(3);
    snprintf(got, sizeof got, "enter %d (%d messages), motion before Status %d at %#lx, refused %d, accepted %d, positions %d", en, after_enter, m0, where, m1, m2, nclient);
    arm("a Mac drag over the window: Enter then a Position at every move (root x<<16|y), the answer following the program's XdndStatus (none, refused, accepted)",
        en && after_enter == 2 && !m0 && where == ((20L << 16) | 30) && !m1 && m2 == 1 && nclient == 5, got);
    nclient = 0; x11_drag_leave(w); run(3);
    arm("the drag leaves the window: XdndLeave, and XdndSelection is no longer the Mac's",
        nclient == 1 && last_client.xclient.message_type == A("XdndLeave") && GetSelectionOwner(dpy, A("XdndSelection")) != MAC_DND_WIN, 0);
    x11_drag_enter(w, 5, 5, 0, "late"); run(3); nclient = 0;
    x11_drop(w, 6, 6, 0, 0); run(3);
    int waited = nclient == 0;
    SendEvent(dpy, MAC_DND_WIN, False, 0, &sr); run(3);
    arm("let go before the program answered: nothing until its Status, then a refusal ends it with XdndLeave (no Drop)",
        waited && nclient == 1 && last_client.xclient.message_type == A("XdndLeave"), 0);

    /* a drag out of the program: its XdndSelection data is fetched and handed to the Mac while button 1 is held */
    const char *uri = "file:///Volumes/Data/out.txt\r\n";
    offers[0] = (offer){A("text/uri-list"), (const unsigned char *)uri, strlen(uri)};
    offers[1] = (offer){A("UTF8_STRING"), (const unsigned char *)"out", 3}; noffers = 2;
    SelectInput(dpy, w, PropertyChangeMask | ButtonPressMask | ButtonReleaseMask);
    x11_button(w, 1, 1, Button1Mask, 5, 5);
    SetSelectionOwner(dpy, A("XdndSelection"), w, CurrentTime);
    run(50);
    char *ou = 0, *ot = 0; int dout = x11_drag_out(w, &ou, &ot);
    arm("a drag out: the program's uri-list and text are handed to the Mac while its button is held",
        dout && ou && !strcmp(ou, uri) && ot && !strcmp(ot, "out"), 0);
    free(ou); free(ot);
    x11_drag_out_done(w, 300, 300);
    int released = 0; while (Pending(dpy)) { XEvent e; NextEvent(dpy, &e); if (e.type == ButtonRelease) released = 1; }
    char *u2 = 0, *t2 = 0;
    arm("the Mac's drag over: the program gets its button release, and no drag is offered after", released && !x11_drag_out(w, &u2, &t2), 0);
    free(u2); free(t2);

    /* the reviewer's batch: XCB replies by cookie, grabs, button state, window teardown, STRING, the WM messages */
    {
        unsigned (*intern)(void *, uint8_t, uint16_t, const char *) = lx_x11_sym("xcb", "xcb_intern_atom");
        struct { uint8_t rt, pad; uint16_t seq; uint32_t len; uint32_t atom; } *(*intern_reply)(void *, unsigned, void **) = lx_x11_sym("xcb", "xcb_intern_atom_reply");
        char *(*atom_name)(Display *, Atom) = lx_x11_sym("x11", "XGetAtomName");
        unsigned ck[200]; char nm[200][24]; int good = 0;
        for (int k = 0; k < 200; k++) { snprintf(nm[k], sizeof nm[k], "DAISY_ATOM_%d", k); ck[k] = intern(0, 0, (uint16_t)strlen(nm[k]), nm[k]); }
        for (int k = 0; k < 200; k++) {
            void *r = intern_reply(0, ck[k], 0); if (!r) continue;
            char *n = atom_name(dpy, (Atom)((uint32_t *)r)[2]); good += n && !strcmp(n, nm[k]); free(n); free(r);
        }
        snprintf(got, sizeof got, "%d of 200", good);
        arm("200 xcb_intern_atom requests before the first reply: every reply names its own atom (no table by cookie & 63)", good == 200, got);
    }
    Window pop = XCreateSimpleWindow_(dpy, DefaultRootWindow(dpy), 100, 100, 50, 50, 0, 0, 0);
    Window mainw = XCreateSimpleWindow_(dpy, DefaultRootWindow(dpy), 0, 0, 300, 300, 0, 0, 0);
    SelectInput(dpy, pop, ButtonPressMask | ButtonReleaseMask); SelectInput(dpy, mainw, ButtonPressMask | ButtonReleaseMask);
    while (Pending(dpy)) { XEvent e; NextEvent(dpy, &e); }
    int (*grab)(Display *, Window, Bool, unsigned, int, int, Window, Cursor, Time) = lx_x11_sym("x11", "XGrabPointer");
    int (*ungrab)(Display *, Time) = lx_x11_sym("x11", "XUngrabPointer");
    grab(dpy, pop, False, ButtonPressMask | ButtonReleaseMask, 1, 1, None, None, CurrentTime);
    x11_button(mainw, 1, 1, Button1Mask, 10, 20);
    XEvent ge; memset(&ge, 0, sizeof ge); int gn = 0; while (Pending(dpy)) { NextEvent(dpy, &ge); gn++; }
    snprintf(got, sizeof got, "%d events, window %#lx, at %d,%d", gn, (unsigned long)ge.xbutton.window, ge.xbutton.x, ge.xbutton.y);
    arm("a pointer grab (owner_events False): a click on another window goes to the grab window, in its coordinates (10,20 -> -90,-80)",
        gn == 1 && ge.type == ButtonPress && ge.xbutton.window == pop && ge.xbutton.x == -90 && ge.xbutton.y == -80, got);
    arm("X's button state is the one before the event: a press of button 1 has no Button1Mask", !(ge.xbutton.state & Button1Mask), 0);
    x11_button(mainw, 0, 1, 0, 10, 20); while (Pending(dpy)) NextEvent(dpy, &ge);
    arm("... and its release has it", ge.type == ButtonRelease && (ge.xbutton.state & Button1Mask), 0);
    x11_app_active(0); gn = 0; while (Pending(dpy)) { NextEvent(dpy, &ge); if (ge.xbutton.window == pop && ge.xbutton.x < -1000) gn++; }
    arm("another Mac app activated during a grab: the grab window gets a click outside itself (a popup menu closes)", gn == 2, 0);
    ungrab(dpy, CurrentTime); x11_button(mainw, 1, 1, 0, 10, 20); while (Pending(dpy)) NextEvent(dpy, &ge);
    arm("negative control: after XUngrabPointer the click goes to the window it was on", ge.xbutton.window == mainw, 0);
    x11_button(mainw, 0, 1, Button1Mask, 10, 20); while (Pending(dpy)) NextEvent(dpy, &ge);

    Window (*create)(Display *, Window, int, int, unsigned, unsigned, unsigned, unsigned long, unsigned long) = lx_x11_sym("x11", "XCreateSimpleWindow");
    Window par = create(dpy, DefaultRootWindow(dpy), 0, 0, 100, 100, 0, 0, 0), kid = create(dpy, par, 0, 0, 10, 10, 0, 0, 0);
    SelectInput(dpy, par, SubstructureNotifyMask | StructureNotifyMask); SelectInput(dpy, kid, StructureNotifyMask);
    while (Pending(dpy)) NextEvent(dpy, &ge);
    XDestroyWindow_(dpy, par);
    int kid_self = 0, kid_par = 0, par_self = 0; while (Pending(dpy)) { NextEvent(dpy, &ge);
        if (ge.type == DestroyNotify && ge.xdestroywindow.window == kid && ge.xdestroywindow.event == kid) kid_self++;
        if (ge.type == DestroyNotify && ge.xdestroywindow.window == kid && ge.xdestroywindow.event == par) kid_par++;
        if (ge.type == DestroyNotify && ge.xdestroywindow.window == par) par_self++; }
    snprintf(got, sizeof got, "child to itself %d, child to parent %d, parent %d", kid_self, kid_par, par_self);
    arm("destroying a window destroys its child first: the child's DestroyNotify to itself and to the parent's substructure, then the parent's",
        kid_self == 1 && kid_par == 1 && par_self == 1, got);

    mx_paste_put("caf\xc3\xa9", 5, 0, 0, 0, 0);
    unsigned char *lat = convert(w, A("CLIPBOARD"), XA_STRING, &n, &ty);
    snprintf(got, sizeof got, "%zu bytes, last %02x", n, lat && n ? lat[n - 1] : 0);
    arm("STRING is ISO Latin-1 (ICCCM): the pasteboard's UTF-8 \"caf\u00e9\" comes as 4 bytes ending e9", lat && n == 4 && lat[3] == 0xe9 && ty == XA_STRING, got);
    free(lat);

    XEvent ws; memset(&ws, 0, sizeof ws); ws.type = ClientMessage; ws.xclient.window = mainw; ws.xclient.message_type = A("_NET_WM_STATE");
    ws.xclient.format = 32; ws.xclient.data.l[0] = 1; ws.xclient.data.l[1] = (long)A("_NET_WM_STATE_FULLSCREEN");
    SendEvent(dpy, DefaultRootWindow(dpy), False, SubstructureRedirectMask | SubstructureNotifyMask, &ws);
    Atom st_t; int st_f; unsigned long st_n, st_a; unsigned char *st_d = 0;
    GetWindowProperty(dpy, mainw, A("_NET_WM_STATE"), 0, 16, False, XA_ATOM, &st_t, &st_f, &st_n, &st_a, &st_d);
    arm("_NET_WM_STATE add FULLSCREEN to the root: the Mac window is told, and the window's _NET_WM_STATE lists it",
        st_d && st_n == 1 && ((long *)st_d)[0] == (long)A("_NET_WM_STATE_FULLSCREEN"), 0);
    free(st_d);

    printf("%s: %d failed\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
