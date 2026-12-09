/* The helper a Linux VST 2 plug-in (an x86-64 .so) runs in, rewritten with it into a native Mac program.

   This file is built for Linux (clang -target x86_64-linux-gnu against Debian's glibc) and elf2mac lifts it together
   with the plug-in it loads (--dlopen), the way it lifts any Linux program and the libraries it opens. It serves the
   same protocol as the Windows and old-Mac helpers (m32/shim/plughost.h), so the plug-in gets the same VST 2, VST 3,
   CLAP and Audio Unit fronts. A Linux VST 2 plug-in's AEffect has the 64-bit layout and calling convention of a Mac
   one, so its functions are called directly. Its editor is an X11 window, which a Mac host cannot show: the plug-in
   is offered without one and hosts show their own controls for its parameters.

   Built once, with DAISY (app/build_app.sh, kit/linux/lxplug):
     clang -target x86_64-linux-gnu --sysroot=<Debian root> -fuse-ld=lld -O1 -pthread linux/plug/lxplug.c -ldl -lm
   The converter writes the plug-in's file name into PLUG_SO's slot of a copy (elf2mac.py plugslot) and lifts that
   copy with the plug-in, so the user's Mac needs no Linux compiler. */
#define _GNU_SOURCE
#include <dlfcn.h>
/* the slot the converter fills: a marker, then zeros to 256 bytes (in the file, as initialised data) */
#define PLUG_SLOT_MARK "DAISY-LXPLUG-SLOT"
static volatile char plug_slot[256] = PLUG_SLOT_MARK;
#ifndef PLUG_SO
#define PLUG_SO ((const char *)plug_slot)
#endif
#include "../../m32/shim/plughost.h"

typedef intptr_t (*dispfn)(void *, int32_t, int32_t, intptr_t, void *, float);
typedef float (*getfn)(void *, int32_t);
typedef void (*setfn)(void *, int32_t, float);
typedef void (*procfn)(void *, float **, float **, int32_t);
static intptr_t master(void *e, int32_t op, int32_t index, intptr_t value, void *ptr, float opt) { (void)e; return (intptr_t)ph_master(op, index, value, (uint64_t)(uintptr_t)ptr, opt); }
static int64_t d64(uint64_t ae, int32_t op, int32_t i, int64_t v, uint64_t p, float o) { return ((dispfn)(uintptr_t)ph_field(PH_DISPATCHER))((void *)(uintptr_t)ae, op, i, (intptr_t)v, (void *)(uintptr_t)p, o); }
static float g64(uint64_t ae, int32_t i) { return ((getfn)(uintptr_t)ph_field(PH_GETPARAM))((void *)(uintptr_t)ae, i); }
static void s64(uint64_t ae, int32_t i, float v) { ((setfn)(uintptr_t)ph_field(PH_SETPARAM))((void *)(uintptr_t)ae, i, v); }
static void p64(uint64_t ae, uint64_t fn, uint64_t ins, uint64_t outs, int32_t n) { ((procfn)(uintptr_t)fn)((void *)(uintptr_t)ae, (float **)(uintptr_t)ins, (float **)(uintptr_t)outs, n); }
static void *alloc(uint32_t n, int zero) { return zero ? calloc(1, n ? n : 1) : malloc(n ? n : 1); }
static uint64_t ed_open(void) { return 0; }
static void ed_opened(int w, int h) { (void)w; (void)h; }
static void ed_none(void) {}
static void ed_input(const pipc_input *in) { (void)in; }
static void ed_place(int x, int y) { (void)x; (void)y; }

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    if (getenv("M32_SERVE")) ph_log_to_file();
    /* still the marker (compared past its first 6 bytes: the whole marker must be in the file once, in the slot) */
    if (!strcmp(PLUG_SO + 6, "LXPLUG-SLOT")) { fprintf(stderr, "vst: no plug-in named in this helper (elf2mac.py plugslot)\n"); return 1; }
    void *h = dlopen(PLUG_SO, RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "vst: %s did not load: %s\n", PLUG_SO, dlerror()); return 1; }
    void *(*entry)(void *) = (void *(*)(void *))dlsym(h, "VSTPluginMain"); if (!entry) entry = (void *(*)(void *))dlsym(h, "main");
    if (!entry) { fprintf(stderr, "vst: %s has no VSTPluginMain\n", PLUG_SO); return 1; }
    ph = (ph_platform){NULL, NULL, alloc, free, NULL, ed_open, ed_opened, ed_none, ed_input, ed_place, ed_none, 1, d64, g64, s64, p64};
    uint8_t *ae = entry((void *)master);
    if (!ae) { fprintf(stderr, "vst: %s made no plug-in\n", PLUG_SO); return 1; }
    *(int32_t *)(ae + 56) &= ~1;   /* effFlagsHasEditor off (flags: after magic, four pointers, four counts) */
    int rc = getenv("M32_SERVE") ? ph_serve(getenv("M32_SERVE"), (uint64_t)(uintptr_t)ae) : ph_selftest((uint64_t)(uintptr_t)ae);
    fflush(0); return rc;
}
