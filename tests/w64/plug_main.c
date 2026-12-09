/* The entry of a converted 64-bit Windows VST 2 plug-in (tools/daisy64.py --plugin): the helper a converted
   plug-in's shim starts. The program's modules are loaded as for a game, the plug-in DLL last (its DllMain runs),
   then its VSTPluginMain is called with our audioMaster; the protocol, threads and self-test are shared with the
   32-bit helpers (m32/shim/plughost.h). Its functions are 64-bit Windows code, called directly (ms_abi). The editor
   is a child of a hidden window of the window layer (w64/plugwin.h). */
#include "w64/w64.h"
#include <pthread.h>
#include <dispatch/dispatch.h>
#include <mach-o/dyld.h>
#include <libgen.h>
#include "m32/shim/plughost.h"
#include "tests/w64/vst3host.h"

int w64_offline = 1;
extern const w64_mod *const app_mods[];
void w64_main_loop(void);
extern int w64_plugin_mode;
uint32_t w64_plug_open(pipc_shm *sh, int w, int h);
void w64_plug_opened(int w, int h);
void w64_plug_close(void);
void w64_plug_input(const pipc_input *in);
void w64_plug_place(int x, int y);
void w64_plug_pump(void);
void w64_plug_service_hook(void (*f)(int));
uint64_t w64_plug_open64(pipc_shm *sh, int w, int h);

typedef WINAPI64 intptr_t (*dispfn)(void *, int32_t, int32_t, intptr_t, void *, float);
typedef WINAPI64 float (*getfn)(void *, int32_t);
typedef WINAPI64 void (*setfn)(void *, int32_t, float);
typedef WINAPI64 void (*procfn)(void *, float **, float **, int32_t);
static WINAPI64 intptr_t master(void *e, int32_t op, int32_t index, intptr_t value, void *ptr, float opt) { (void)e; return (intptr_t)ph_master(op, index, value, (uint64_t)(uintptr_t)ptr, opt); }
static int64_t d64(uint64_t ae, int32_t op, int32_t i, int64_t v, uint64_t p, float o) { return ((dispfn)(uintptr_t)ph_field(PH_DISPATCHER))((void *)(uintptr_t)ae, op, i, (intptr_t)v, (void *)(uintptr_t)p, o); }
static float g64(uint64_t ae, int32_t i) { return ((getfn)(uintptr_t)ph_field(PH_GETPARAM))((void *)(uintptr_t)ae, i); }
static void s64(uint64_t ae, int32_t i, float v) { ((setfn)(uintptr_t)ph_field(PH_SETPARAM))((void *)(uintptr_t)ae, i, v); }
static void p64(uint64_t ae, uint64_t fn, uint64_t ins, uint64_t outs, int32_t n) { ((procfn)(uintptr_t)fn)((void *)(uintptr_t)ae, (float **)(uintptr_t)ins, (float **)(uintptr_t)outs, n); }
static void *alloc(uint32_t n, int zero) { return zero ? calloc(1, n ? n : 1) : malloc(n ? n : 1); }

/* a VST 3 plug-in (vst3host.h) answering the helper's VST 2 shaped calls */
static int64_t v3d64(uint64_t ae, int32_t op, int32_t i, int64_t v, uint64_t p, float o) {
    char *s = (char *)(uintptr_t)p; static int16_t rect[4]; static uint8_t *chunk; int w, h;
    switch (op) {
    case 1: v3_activate(0); return 0;                                                 /* effClose */
    case 6: if (s) v3_str(i, s, 1); return 0;                                         /* effGetParamLabel */
    case 7: if (s) v3_str(i, s, 2); return 0;                                         /* effGetParamDisplay */
    case 8: if (s) v3_str(i, s, 0); return 0;                                         /* effGetParamName */
    case 10: { int was = V3.active; if (was) v3_activate(0); V3.rate = o > 0 ? o : V3.rate; if (was) v3_activate(1); return 0; }
    case 11: V3.block = v > 0 ? (int32_t)v : V3.block; return 0;
    case 12: v3_activate(v != 0); return 0;                                           /* effMainsChanged */
    case 13: if (!s || !v3_editor_rect(&w, &h)) return 0; rect[0] = 0; rect[1] = 0; rect[2] = (int16_t)h; rect[3] = (int16_t)w; *(int16_t **)s = rect; return 1;
    case 14: return v3_editor_open(p, &w, &h);                                        /* effEditOpen: p is the parent window */
    case 15: v3_editor_close(); return 0;
    case 23: { int64_t cap = PIPC_CHUNK; free(chunk); chunk = malloc((size_t)cap); int64_t n = v3_getchunk(chunk, cap); if (s) *(void **)s = chunk; return n; }
    case 24: if (s) v3_setchunk((const uint8_t *)s, v); return 0;
    case 25: if (s) { int32_t n; memcpy(&n, s, 4); void **evp = (void **)(s + 16); static uint8_t buf[PIPC_EVENTS];
               if (n > (int32_t)(PIPC_EVENTS / 32)) n = PIPC_EVENTS / 32;
               for (int k = 0; k < n; k++) memcpy(buf + 32 * k, evp[k], 32); v3_events(buf, n); } return 1;
    case 35: return V3.synth ? 2 : 1;                                                 /* effGetPlugCategory: synth or effect */
    case 45: case 48: if (s) snprintf(s, 64, "%s", V3.name); return 1;
    case 47: if (s) snprintf(s, 64, "%s", V3.vendor); return 1;
    case 51: return s && (!strcmp(s, "receiveVstEvents") || !strcmp(s, "receiveVstMidiEvent")) ? 1 : 0;
    case 58: return 2400;
    }
    return 0;
}
static float v3g64(uint64_t ae, int32_t i) { return (float)v3_get(i); }
static void v3s64(uint64_t ae, int32_t i, float v) { v3_set(i, v); }
static void v3p64(uint64_t ae, uint64_t fn, uint64_t ins, uint64_t outs, int32_t n) { v3_process((float **)(uintptr_t)ins, (float **)(uintptr_t)outs, n); }
static uint64_t ed_open(void) { return w64_plug_open64(ph_sh, (int)ph_sh->ed_w, (int)ph_sh->ed_h); }

static int g_ac; static char **g_av; static dispatch_semaphore_t g_ready;
static void *plugin_thread(void *x) {
    (void)x;
    if (getenv("M32_SERVE")) ph_log_to_file();
    w64_init(); dispatch_semaphore_signal(g_ready);
    int i = 0; while (app_mods[i + 1]) i++;
    w64_prepare(app_mods[i], g_ac, g_av);
    for (int k = 0; k <= i; k++) if (w64_load(app_mods[k])) { fprintf(stderr, "vst: %s did not load\n", app_mods[k]->name); fflush(0); exit(1); }
    void *e = w64_export(app_mods[i], "VSTPluginMain"); if (!e) e = w64_export(app_mods[i], "main");
    void *gf = e ? NULL : w64_export(app_mods[i], "GetPluginFactory");   /* a VST 3 plug-in */
    if (!e && !gf) { fprintf(stderr, "vst: %s has no VSTPluginMain or GetPluginFactory\n", app_mods[i]->name); fflush(0); exit(1); }
    uint64_t ae;
    if (gf) {
        ph = (ph_platform){NULL, NULL, alloc, free, w64_thread_attach, ed_open, w64_plug_opened, w64_plug_close, w64_plug_input, w64_plug_place, w64_plug_pump, 1, v3d64, v3g64, v3s64, v3p64};
        ae = v3_load(gf, w64_export(app_mods[i], "InitDll"));
        if (!ae) { fflush(0); exit(1); }
        uint64_t *fp = (uint64_t *)(uintptr_t)ae; fp[1] = fp[2] = fp[3] = fp[4] = 1; *(uint64_t *)((uint8_t *)fp + 120) = 1;   /* never called: the calls above answer */
    } else {
        ph = (ph_platform){NULL, NULL, alloc, free, w64_thread_attach, ed_open, w64_plug_opened, w64_plug_close, w64_plug_input, w64_plug_place, w64_plug_pump, 1, d64, g64, s64, p64};
        ae = (uint64_t)(uintptr_t)((WINAPI64 void *(*)(void *))e)((void *)master);
    }
    int rc;
    if (getenv("M32_SERVE")) { w64_plug_service_hook(ph_service); rc = ph_serve(getenv("M32_SERVE"), ae); }
    else rc = ph_selftest(ae);
    fflush(0); exit(rc);
}
int main(int argc, char **argv) {
    /* the plug-in's own files are in data/ beside the helper (Contents/Helpers/data) */
    if (!getenv("W64_ROOT")) { char p[2048], r[2048]; uint32_t n = sizeof p; if (!_NSGetExecutablePath(p, &n) && realpath(p, r)) { snprintf(p, sizeof p, "%s/data", dirname(r)); setenv("W64_ROOT", p, 1); } }
    w64_plugin_mode = 1;
    g_ac = argc; g_av = argv; g_ready = dispatch_semaphore_create(0);
    pthread_t t; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64 << 20);
    if (pthread_create(&t, &at, plugin_thread, 0)) return 1;
    dispatch_semaphore_wait(g_ready, DISPATCH_TIME_FOREVER);
    w64_main_loop();
    return 0;
}
