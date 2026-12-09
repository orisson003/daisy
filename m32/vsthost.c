/* A rewritten 32-bit Mac VST 2 plug-in, driven from 64-bit code.

   The plug-in's own code (its VSTPluginMain, dispatcher and process functions) runs rewritten; this file is the host
   side of the boundary for the m32 runtime: calls into the plug-in pass 32-bit arguments on its own stack, and its
   calls back to the host (audioMaster) arrive at a native function here. The protocol with the shim a 64-bit host
   loads, the threads and the self-test are shared with the Windows plug-in helper (shim/plughost.h).

   Why a helper process: a 64-bit host reserves its whole low 4 GB (__PAGEZERO), and the rewritten code needs its
   image, stack and heap there.

   The editor: the plug-in gets a Carbon window (carbon.m) that is never shown; what it draws there is the picture the
   shim's view shows inside the host, and the view's mouse and keys come back as that window's events. */
#include "m32.h"
#include <stdio.h>
#include <stdlib.h>
#include "shim/plughost.h"

uint32_t m32_native_addr(const char *name);
uint32_t m32_export_addr(const char *name);

/* the plug-in's calls to its host: (AEffect *, opcode, index, value, ptr, float opt) -> intptr */
MAC(m32_audio_master) { float opt; memcpy(&opt, &a[5], 4); return (uint32_t)ph_master((int32_t)a[1], (int32_t)a[2], (int32_t)a[3], a[4], opt); }
/* operator new / delete of the plug-in's C++ (libstdc++ of the time): low memory */
MAC(_Znwm) { return A32(lo_alloc(a[0] ? a[0] : 1, 1)); }
MAC(_Znam) { return A32(lo_alloc(a[0] ? a[0] : 1, 1)); }
MAC(_ZdlPv) { if (a[0]) lo_free(P(a[0])); return 0; }
MAC(_ZdaPv) { if (a[0]) lo_free(P(a[0])); return 0; }

static uint64_t call(uint32_t fn, const uint32_t *args, uint32_t n) { return m32_call(fn, args, n); }
static float call_fp(uint32_t fn, const uint32_t *args, uint32_t n) { return (float)m32_call_fp(fn, args, n); }
static void *alloc(uint32_t n, int zero) { return lo_alloc(n, zero); }

/* the Carbon side of the editor (carbon.m) */
uint32_t m32_plug_open(pipc_shm *sh, int w, int h);
void m32_plug_opened(int w, int h);
void m32_plug_close(void);
void m32_plug_input(const pipc_input *in);
void m32_plug_place(int x, int y);
void m32_plug_pump(void);
void m32_plug_service_hook(void (*f)(int));
static uint64_t ed_open(void) { return m32_plug_open(ph_sh, (int)ph_sh->ed_w, (int)ph_sh->ed_h); }

int m32_plugin_host(void) {
    if (getenv("M32_SERVE")) ph_log_to_file();
    ph = (ph_platform){call, call_fp, alloc, lo_free, NULL, ed_open, m32_plug_opened, m32_plug_close, m32_plug_input, m32_plug_place, m32_plug_pump};
#ifdef __aarch64__
    ph.base = (uint8_t *)P(0);   /* the plug-in's addresses are offsets in the 4 GB window (runtime/arm64/glue.c) */
#endif
    uint32_t entry = m32_export_addr("_VSTPluginMain"); if (!entry) entry = m32_export_addr("_main_macho");
    if (!entry) {   /* an Audio Unit: its Component Manager entry, <Name>Entry (au.m) */
        extern int m32_au_host(uint32_t, uint64_t (*)(uint32_t, const uint32_t *, uint32_t), float (*)(uint32_t, const uint32_t *, uint32_t),
                               uint64_t (*)(void), void (*)(int, int), void (*)(void), void (*)(const pipc_input *), void (*)(int, int), void (*)(void));
        for (const m32_export *x = m32_modules[0]->exports; x < m32_modules[0]->exports + m32_modules[0]->nexports; x++) {
            size_t l = strlen(x->name);
            if (l > 6 && !strcmp(x->name + l - 5, "Entry")) return m32_au_host((uint32_t)x->addr, call, call_fp, ed_open, m32_plug_opened, m32_plug_close, m32_plug_input, m32_plug_place, m32_plug_pump);
        }
        fprintf(stderr, "vst: the bundle has no VSTPluginMain and no Audio Unit entry\n"); return 1;
    }
    uint32_t master = m32_native_addr("_m32_audio_master");
    uint32_t ae = (uint32_t)m32_call(entry, &master, 1);
    if (getenv("M32_TRACE")) fprintf(stderr, "vst helper: AEffect %#x\n", ae);
    if (getenv("M32_SERVE")) { m32_plug_service_hook(ph_service); return ph_serve(getenv("M32_SERVE"), ae); }   /* started by the shim inside a host */
    return ph_selftest(ae);
}
