/* A rewritten 32-bit Windows VST 2 plug-in (a DLL), as the helper process a converted plug-in's shim starts
   (built by tools/build.py --plugin). The protocol with the shim, the threads and the self-test are shared with the
   Mac plug-in helper (m32/shim/plughost.h); this file loads the DLL and says how to call it.

   Threads: the Mac main thread serves the window layer (Cocoa works there only), the plug-in thread is the Windows
   "host thread" (it loads the DLL, answers the host's control requests and owns the editor's windows and their
   messages), and the audio thread is the shared one. The editor's windows are the full 32-bit window layer
   (w64/plugwin.h): the plug-in's editor is a child of a hidden window whose picture the host's view shows. */
#ifdef PE2_PLUGIN
#include "pe2.h"
#include <pthread.h>
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>
#include "../m32/shim/plughost.h"

long double pe2_callback_fp(uint32_t orig, const uint32_t *args, uint32_t n);
void pe2_set_cmdline(const char *exe_win, int argc, char **argv);
void pe2_set_cwd_win(const char *w);
extern uint32_t pe2_exe_base;
/* the window layer's side of the editor (w64/plugwin.h) */
extern int w64_plugin_mode;
uint32_t w64_plug_open(pipc_shm *sh, int w, int h);
void w64_plug_opened(int w, int h);
void w64_plug_close(void);
void w64_plug_input(const pipc_input *in);
void w64_plug_place(int x, int y);
void w64_plug_pump(void);
void w64_plug_service_hook(void (*f)(int));
void w64_main_loop(void);

/* the plug-in's calls to its host: audioMaster(AEffect *, opcode, index, value, ptr, float opt), cdecl */
CDECL(daisyvst, audioMaster) { float opt; memcpy(&opt, &a[5], 4); return (uint32_t)ph_master((int32_t)a[1], (int32_t)a[2], (int32_t)a[3], a[4], opt); }

static uint64_t call(uint32_t fn, const uint32_t *args, uint32_t n) { return pe2_callback(fn, args, n); }
static float call_fp(uint32_t fn, const uint32_t *args, uint32_t n) { return (float)pe2_callback_fp(fn, args, n); }
static void *alloc(uint32_t n, int zero) { return lo_alloc(n, zero); }
/* a native thread that calls the plug-in: a Windows thread block of its own, and DLL_THREAD_ATTACH as Windows sends */
static void thread_init(void) {
    pe2_teb = pe2_new_teb(1u << 20);
    *teb32(TEB_TID) = (uint32_t)pthread_mach_thread_np(pthread_self());
    pe2_thread_attach(1);
}
static uint64_t ed_open(void) { return w64_plug_open(ph_sh, (int)ph_sh->ed_w, (int)ph_sh->ed_h); }

static int g_argc; static char **g_argv; static dispatch_semaphore_t g_ready;
static void *plugin_thread(void *x) {
    (void)x;
    if (getenv("M32_SERVE")) ph_log_to_file();
    pe2_init(g_argc, g_argv); dispatch_semaphore_signal(g_ready);
    *teb32(TEB_TID) = (uint32_t)pthread_mach_thread_np(pthread_self());
    char dll_win[300]; snprintf(dll_win, sizeof dll_win, "%s\\%s", pe2_gamedir_win, pe2_program_exe);
    pe2_set_cmdline(dll_win, 0, NULL);
    pe2_set_cwd_win(pe2_gamedir_win);
    ph = (ph_platform){call, call_fp, alloc, lo_free, thread_init, ed_open, w64_plug_opened, w64_plug_close, w64_plug_input, w64_plug_place, w64_plug_pump};
    ph.base = (uint8_t *)P(0);          /* the plug-in's address 0 here: NULL on Intel, its 4 GB window's base on arm64 */
    uint32_t h = pe2_load_library(pe2_program_exe);
    if (!h) { fprintf(stderr, "vst: %s did not load\n", pe2_program_exe); fflush(0); exit(1); }
    pe2_exe_base = h;                   /* the plug-in's GetModuleHandle(NULL) and GetModuleFileName(NULL) name its own file */
    uint32_t entry = pe2_get_proc(h, "VSTPluginMain", 0); if (!entry) entry = pe2_get_proc(h, "main", 0);
    if (!entry) { fprintf(stderr, "vst: %s has no VSTPluginMain\n", pe2_program_exe); fflush(0); exit(1); }
    uint32_t master = pe2_native_addr("daisyvst.dll", "audioMaster");
    uint32_t ae = (uint32_t)pe2_callback(entry, &master, 1);
    if (getenv("M32_TRACE")) fprintf(stderr, "vst helper: AEffect %#x\n", ae);
    int rc;
    if (getenv("M32_SERVE")) { w64_plug_service_hook(ph_service); rc = ph_serve(getenv("M32_SERVE"), ae); }
    else rc = ph_selftest(ae);
    fflush(0); exit(rc);
}
int main(int argc, char **argv) {
    w64_plugin_mode = 1;
    g_argc = argc; g_argv = argv; g_ready = dispatch_semaphore_create(0);
    pthread_t t; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64 << 20);
    if (pthread_create(&t, &at, plugin_thread, 0)) { fprintf(stderr, "vst: cannot start the plug-in thread\n"); return 1; }
    dispatch_semaphore_wait(g_ready, DISPATCH_TIME_FOREVER);
    w64_main_loop();
    return 0;
}
#endif
