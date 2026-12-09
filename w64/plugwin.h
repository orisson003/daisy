/* A Windows VST 2 plug-in's editor, in the helper process (runtime/plughost.c, shim/plughost.h).

   The plug-in makes its editor as a child of the window a host gives it. Here that parent is a top-level window of
   our own, kept invisible (no alpha, no mouse) and always where the host's view is on the screen, so the plug-in's
   own menus and pop-ups open over its editor. Its picture (the window's surface, draw.h) is copied into the shared
   block for the shim's view, and the view's mouse and keys come back as this window's input, exactly as a click in
   a shown window would arrive (mouse(), keyev()), so capture, child routing and double clicks work as usual.

   Included at the end of win.h (same translation unit as the window layer). */
#include "../m32/shim/plugipc.h"

int w64_plugin_mode;                    /* the process is a plug-in helper: no Dock icon, never takes focus by itself */
void *w64_plug_root;                    /* the editor's parent window */
uint32_t *w64_plug_fb; volatile uint32_t *w64_plug_seq;   /* where its picture goes (draw.h show()) */
static pipc_shm *g_plug_sh;
static void (*g_plug_hook)(int);        /* answers the host while the plug-in runs a modal loop */
static pthread_t g_plug_thread;

static WINAPI64 int64_t plug_root_proc(void *h, uint32_t m, uint64_t wp, int64_t lp) {
    if (m == 0x14) return 1;            /* WM_ERASEBKGND: the plug-in's editor covers it */
    return w_user32_DefWindowProcW(h, m, wp, lp);
}
/* the parent the plug-in's effEditOpen receives, w x h, as the 32-bit handle the plug-in sees */
uint32_t w64_plug_open(pipc_shm *sh, int w, int h) {
    static const uint16_t cls[] = {'D', 'a', 'i', 's', 'y', 'P', 'l', 'u', 'g', 'P', 'a', 'r', 'e', 'n', 't', 0};
    static int reg;
    if (!reg) {                          /* WNDCLASSW, 64-bit layout */
        uint8_t wc[72] = {0}; void *proc = (void *)plug_root_proc; const void *name = cls;
        memcpy(wc + 8, &proc, 8); memcpy(wc + 64, &name, 8);
        w_user32_RegisterClassW(wc); reg = 1;
    }
    g_plug_sh = sh; g_plug_thread = pthread_self();
    w64_plug_fb = sh->fb; w64_plug_seq = &sh->ed_seq;
    int x = sh->ed_sx > -100000 ? sh->ed_sx : 0, y = sh->ed_sy > -100000 ? sh->ed_sy : 0;
    /* WS_POPUP | WS_CLIPCHILDREN, WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW */
    void *r = w_user32_CreateWindowExW(0x08000080, cls, NULL, 0x82000000u, x, y, w > 0 ? w : 1, h > 0 ? h : 1, NULL, NULL, NULL, NULL);
    w64win *o = W(r);
    if (!o) return 0;
#if TARGET_OS_IOS
    on_main(^{ if (o->win) { o->win.alpha = 0; o->win.userInteractionEnabled = NO; } });
#else
    on_main(^{ if (o->win) { o->win.alphaValue = 0; o->win.ignoresMouseEvents = YES; o->win.hasShadow = NO; } });
#endif
    w_user32_ShowWindow(r, 4 /* SW_SHOWNOACTIVATE */);
    w64_plug_root = o;
#ifdef DAISY_W32
    if ((uint64_t)(uintptr_t)r >= 0xc0000000ull) fprintf(stderr, "plug-in: the editor's parent window handle %p is not a 32-bit value\n", r);
#endif
    return (uint32_t)(uintptr_t)r;
}
/* the same for a 64-bit plug-in, which takes the handle whole */
uint64_t w64_plug_open64(pipc_shm *sh, int w, int h) { w64_plug_open(sh, w, h); return (uint64_t)(uintptr_t)w64_plug_root; }
/* the plug-in's editor is made; the parent takes its size (it may have chosen a different one while opening) */
void w64_plug_opened(int w, int h) {
    w64win *o = W(w64_plug_root); if (!o) return;
    w_user32_SetWindowPos(o, NULL, 0, 0, w, h, 0x0002 | 0x0004 | 0x0010);   /* SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE */
    invalall(o);
}
void w64_plug_close(void) {
    w64win *o = W(w64_plug_root);
    w64_plug_root = NULL; w64_plug_fb = NULL;
    if (o) w_user32_DestroyWindow(o);
}
/* the host's view moved: the hidden parent goes there too (its menus, pop-ups and ClientToScreen follow) */
void w64_plug_place(int x, int y) {
    w64win *o = W(w64_plug_root); if (!o) return;
    w_user32_SetWindowPos(o, NULL, x, y, 0, 0, 0x0001 | 0x0004 | 0x0010);   /* SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE */
}
/* one event from the host's view, as the window layer makes it from a real Cocoa event */
void w64_plug_input(const pipc_input *in) {
    w64win *o = W(w64_plug_root); if (!o) return;
    g_key[0x10] = g_key[0xa0] = in->mods & PM_SHIFT ? 0x80 : 0;
    g_key[0x11] = g_key[0xa2] = in->mods & (PM_CTRL | PM_CMD) ? 0x80 : 0;   /* Command is the Mac's Control: fine adjust, multi-select */
    g_key[0x12] = g_key[0xa4] = in->mods & PM_ALT ? 0x80 : 0;
    if (in->type != PI_KEYDOWN && in->type != PI_KEYUP && in->type != PI_LEAVE) { g_mx = in->x; g_my = in->y; }
    static const uint32_t dn[3] = {0x201, 0x204, 0x207}, up[3] = {0x202, 0x205, 0x208}, vk[3] = {1, 2, 4}, bd[3] = {1, 4, 0x10}, bu[3] = {2, 8, 0x20};
    int b = in->button >= 0 && in->button < 3 ? in->button : 0;
    switch (in->type) {
    case PI_MOVE: mouse(o, 0x200, 0, 0, 0, 0); break;
    case PI_DOWN: mouse(o, in->clicks == 2 ? dn[b] + 2 : dn[b], (int)vk[b], 1, bd[b], 0); break;
    case PI_UP: mouse(o, up[b], (int)vk[b], 0, bu[b], 0); break;
    case PI_WHEEL: if (in->wheel) mouse(o, 0x20a, 0, 0, 0x400, (uint64_t)(uint16_t)(int16_t)in->wheel << 16); break;
    case PI_KEYDOWN: case PI_KEYUP: { w64win *f = W(g_focus); keyev(f && top(f) == o ? f : o, in->keycode, in->type == PI_KEYDOWN, 0);
        if (in->type == PI_KEYDOWN && in->chr >= 32 && in->chr < 0xf700 && !(in->mods & (PM_CTRL | PM_CMD))) post(f && top(f) == o ? f : o, 0x102, in->chr, 1);
        break; }
    case PI_LEAVE: break;
    }
}
/* the plug-in thread's messages and timers, without waiting, and its picture */
void w64_plug_pump(void) {
    msg64 m;
    for (int i = 0; i < 64 && w_user32_PeekMessageW(&m, NULL, 0, 0, 1); i++) { w_user32_TranslateMessage(&m); w_user32_DispatchMessageW(&m); }
    w64_surface_flush();
}
void w64_plug_service_hook(void (*f)(int)) { g_plug_hook = f; }
/* called by the window layer's waits (GetMessage, MsgWaitForMultipleObjects): the plug-in's own modal loops */
static void plug_wait_hook(void) { if (g_plug_hook && w64_plug_root && pthread_equal(pthread_self(), g_plug_thread)) g_plug_hook(0); }
