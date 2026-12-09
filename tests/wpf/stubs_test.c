/* Selftest for w64/wpfstubs.c: the answers that put WPF on its no-accessibility, no-TSF, no-pen paths, the version
   checks, and the PresentationNative window wrappers forwarding to user32 with their arguments intact.

     clang -DDAISY_MANAGED -fsanitize=address -g -O0 -I w64 tests/wpf/stubs_test.c w64/wpfstubs.c -o build/wpf/stubs_test \
       && build/wpf/stubs_test */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int32_t w_presentationnative_cor3_IsWindows10RS5OrGreater(void), w_presentationnative_cor3_IsWindows7OrGreater(void),
        w_presentationnative_cor3_IsWindowsServer(void);
void *w_presentationnative_cor3_GetParentWrapper(void *);
intptr_t w_presentationnative_cor3_SetWindowLongPtrWrapper(void *, int32_t, intptr_t);
int32_t w_presentationnative_cor3_GetWindowTextWrapper(void *, char *, int32_t);
int32_t w_presentationnative_cor3_MapWindowPointsWrapper(void *, void *, void *, int32_t);
int32_t w_presentationnative_cor3_EnableWindowWrapper(void *, int32_t);
uint16_t w_presentationnative_cor3_GlobalDeleteAtomWrapper(uint16_t);
uint32_t w_msctf_TF_CreateThreadMgr(void **);
int32_t w_uiautomationcore_UiaHasServerSideProvider(void *);
uint32_t w_uiautomationcore_UiaNodeFromHandle(void *, void **);
uint32_t w_uiautomationcore_InvokePattern_Invoke(void *);
void *w_penimc_cor3_RegisterDllForSxSCOM(void);
int32_t w_penimc_cor3_CreateResetEvent(void **);

/* user32 and kernel32 as the layer's table would answer, recording what reached them */
static void *last_h; static int32_t last_i; static intptr_t last_v; static const char *last_fn;
static void *f_parent(void *h) { last_fn = "GetParent"; last_h = h; return (void *)0xbeef; }
static intptr_t f_setptr(void *h, int32_t i, intptr_t v) { last_fn = "SetWindowLongPtrW"; last_h = h; last_i = i; last_v = v; return 77; }
static int32_t f_text(void *h, char *b, int32_t n) { last_fn = "GetWindowTextA"; snprintf(b, n, "Greenshot"); return 9; }
static int32_t f_map(void *a, void *b, void *p, int32_t n) { last_fn = "MapWindowPoints"; last_i = n; return 5; }
static uint16_t f_atom(uint16_t a) { last_fn = "GlobalDeleteAtom"; return 0; }
void *w64_native_fn(const char *dll, const char *nm) {
    if (!strcmp(dll, "user32.dll")) {
        if (!strcmp(nm, "GetParent")) return f_parent;
        if (!strcmp(nm, "SetWindowLongPtrW")) return f_setptr;
        if (!strcmp(nm, "GetWindowTextA")) return f_text;
        if (!strcmp(nm, "MapWindowPoints")) return f_map;
    }
    if (!strcmp(dll, "kernel32.dll") && !strcmp(nm, "GlobalDeleteAtom")) return f_atom;
    return 0;   /* EnableWindow: not in this table, to prove the wrapper fails soft */
}

static int ok, bad;
static void arm(const char *name, int cond, const char *fmt, ...) {
    char got[200]; va_list ap; va_start(ap, fmt); vsnprintf(got, sizeof got, fmt, ap); va_end(ap);
    printf("%s %s (got %s)\n", cond ? "ok  " : "FAIL", name, got); if (cond) ok++; else bad++;
}

int main(void) {
    arm("Windows 10 RS5 and 7 or greater, not a server: what RtlGetVersion's build 19045 workstation implies",
        w_presentationnative_cor3_IsWindows10RS5OrGreater() == 1 && w_presentationnative_cor3_IsWindows7OrGreater() == 1 && w_presentationnative_cor3_IsWindowsServer() == 0,
        "%d %d %d", w_presentationnative_cor3_IsWindows10RS5OrGreater(), w_presentationnative_cor3_IsWindows7OrGreater(), w_presentationnative_cor3_IsWindowsServer());
    void *p = w_presentationnative_cor3_GetParentWrapper((void *)0x10);
    arm("GetParentWrapper is user32's GetParent with the same window", p == (void *)0xbeef && last_h == (void *)0x10 && !strcmp(last_fn, "GetParent"), "%p from %s", p, last_fn);
    intptr_t r = w_presentationnative_cor3_SetWindowLongPtrWrapper((void *)0x20, -4, 0x123456789);
    arm("SetWindowLongPtrWrapper passes a 64-bit value through untouched", r == 77 && last_i == -4 && last_v == 0x123456789, "%ld idx %d val %lx", (long)r, last_i, (long)last_v);
    char b[32] = {0}; int32_t n = w_presentationnative_cor3_GetWindowTextWrapper((void *)0x30, b, sizeof b);
    arm("GetWindowTextWrapper (CharSet.Auto: UTF-8 on a Mac target) is GetWindowTextA", n == 9 && !strcmp(b, "Greenshot") && !strcmp(last_fn, "GetWindowTextA"), "%d '%s' via %s", n, b, last_fn);
    int32_t m = w_presentationnative_cor3_MapWindowPointsWrapper(0, 0, b, 2);
    arm("MapWindowPointsWrapper forwards the point count", m == 5 && last_i == 2, "%d count %d", m, last_i);
    arm("a wrapper whose user32 function is missing returns 0 instead of jumping to nothing", w_presentationnative_cor3_EnableWindowWrapper((void *)1, 1) == 0, "0");
    arm("GlobalDeleteAtomWrapper goes to kernel32", w_presentationnative_cor3_GlobalDeleteAtomWrapper(0xc001) == 0 && !strcmp(last_fn, "GlobalDeleteAtom"), "%s", last_fn);
    void *tm = (void *)1; uint32_t hr = w_msctf_TF_CreateThreadMgr(&tm);
    arm("TF_CreateThreadMgr fails with E_FAIL and a null manager: WPF's TextServicesLoader reads no text services", hr == 0x80004005 && !tm, "%08x %p", hr, tm);
    void *node = (void *)1; uint32_t nh = w_uiautomationcore_UiaNodeFromHandle((void *)5, &node);
    arm("UI Automation: no server-side provider, no nodes, no patterns",
        w_uiautomationcore_UiaHasServerSideProvider((void *)5) == 0 && nh == 0x80004001 && !node && w_uiautomationcore_InvokePattern_Invoke(0) == 0x80004001, "%08x %p", nh, node);
    void *ev = (void *)1;
    arm("penimc refuses: no SxS cookie (PenImcRcw throws by name) and no reset event",
        w_penimc_cor3_RegisterDllForSxSCOM() == 0 && w_penimc_cor3_CreateResetEvent(&ev) == 0 && !ev, "%p", ev);
    printf("%d ok, %d failed\n", ok, bad);
    return bad != 0;
}
