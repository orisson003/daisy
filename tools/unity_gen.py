#!/usr/bin/env python3
"""unity_gen.py: the C that joins a Unity engine (Windows code: rewritten x86-64, or lifted on arm64) to the Mac build
of Unity's Mono fork running ahead-of-time code (docs/UNITY.md, section 4).

  unity_gen.py all <game folder> <out dir>        mono_bridge.c + mono_thunks.c + unity_gen.json for one game
  unity_gen.py bridge <names file|UnityPlayer.dll> <out.c>
  unity_gen.py thunks <boundary.json> <out.c>     (unity.py boundary --json)
  unity_gen.py check-headers <fork source> <names file|UnityPlayer.dll>
  unity_gen.py --selftest

mono_bridge.c: one W64(mono_bridge, mono_x, ...) per function the engine takes (w64/loader.c answers its LoadLibrary of
mono-2.0-bdwgc.dll with mono_bridge.dll). Each forwards to the Mac runtime, which it opens from the app's Frameworks
folder. Every one of these functions takes and returns integers and pointers only (check-headers proves it against
the fork's own headers), and both conventions let a callee ignore arguments it does not take, so each forwards eight
64-bit arguments and returns 64 bits: no prototype is needed, and a wrong guess about a function's arity cannot
drop an argument. What needs knowledge is written per function in the tables below: path arguments (DAISY's
C:\\daisy paths become Mac paths), engine callbacks (the runtime calls them with the Mac convention, so each is
replaced by a Mac function that calls the engine's with the Windows one), and the few with their own adapter.

mono_thunks.c: from the census (unity.py boundary): one thunk per internal call the scripts declare and per P/Invoke
into a game DLL, typed by its shape, calling the engine's function with the Windows convention; and a fixed pool of
Windows-convention entries per delegate shape, for callbacks the scripts hand to native code. All of it is made here,
at build time; nothing is made while the game runs.
"""
import sys; sys.dont_write_bytecode = True   # no .pyc cache: it records the folder the tools ran from
import json, os, re, subprocess, tempfile, shutil
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
H = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# ---------------------------------------------------------------------------------------------------------------
# What the bridge must know per function. Argument positions count from 0. "unsure" marks the Unity-specific ones whose
# argument order is from memory of the fork, not read from its headers here: check-headers settles them on the build
# machine, and the positions of a callback that turned out wrong would only hand the runtime the engine's pointer
# (which then faults by name in the w64 fault report), never drop an argument.

PATHS = {   # arguments that are file paths the engine built from DAISY's Windows paths
    'mono_set_dirs': (0, 1), 'mono_domain_assembly_open': (1,), 'mono_assembly_open': (0,), 'mono_assembly_open_full': (0,),
    'mono_assembly_load_from': (1,), 'mono_assembly_load_from_full': (1,), 'mono_image_open': (0,), 'mono_image_open_full': (0,),
    'mono_image_open_from_data_with_name': (5,), 'mono_image_loaded': (0,), 'mono_config_parse': (0,), 'mono_unity_set_data_dir': (0,),
    'mono_unity_domain_set_config': (1, 2), 'mono_domain_create_appdomain': (1,), 'mono_set_config_dir': (0,), 'mono_set_assemblies_path': (0,),
}
MULTIPATH = {'mono_set_assemblies_path_null_separated': 0}   # several paths, each ended by a NUL, the list by two
SYNC = {    # callbacks the runtime calls before the function returns, on the calling thread (foreach, stack walks)
    'mono_assembly_foreach': (0,), 'mono_stack_walk': (0,), 'mono_stack_walk_no_il': (0,),
    'mono_unity_class_for_each': (0,), 'mono_unity_gc_heap_foreach': (0,), 'mono_unity_gc_handles_foreach_get_target': (0,),
    'mono_unity_root_domain_mempool_chunk_foreach': (0,), 'mono_unity_image_set_mempool_chunk_foreach': (0,),
    'mono_unity_domain_mempool_chunk_foreach': (1,), 'mono_unity_assembly_mempool_chunk_foreach': (1,),
    'mono_unity_type_get_name_full_chunked': (1,), 'mono_profiler_get_coverage_data': (2,), 'mono_profiler_get_all_coverage_data': (1,),
}
KEEP = {    # callbacks the runtime keeps and calls later, from any thread
    'mono_trace_set_log_handler': (0,), 'mono_profiler_install': (1,), 'mono_profiler_install_gc': (0, 1),
    'mono_profiler_set_coverage_filter_callback': (1,),
    # (filter, max count, register callback, user data, reallocate callback): the 2021.3 fork's unity-liveness.c has
    # five arguments, so there is no sixth to wrap (it held whatever the register did)
    'mono_unity_liveness_allocate_struct': (2, 4),
    'mono_install_unhandled_exception_hook': (0,), 'mono_install_assembly_preload_hook': (0,),
    'mono_install_assembly_search_hook': (0,), 'mono_install_assembly_refonly_preload_hook': (0,),
}
UNSURE = {'mono_unity_gc_heap_foreach', 'mono_unity_gc_handles_foreach_get_target', 'mono_unity_root_domain_mempool_chunk_foreach',
          'mono_unity_image_set_mempool_chunk_foreach', 'mono_unity_domain_mempool_chunk_foreach', 'mono_unity_assembly_mempool_chunk_foreach',
          'mono_unity_type_get_name_full_chunked', 'mono_profiler_get_all_coverage_data', 'mono_unity_liveness_allocate_struct',
          'mono_unity_class_for_each', 'mono_profiler_get_coverage_data', 'mono_unity_domain_set_config'}
SPECIAL = {
    'mono_add_internal_call': 'the engine function is bound into its thunk by name (mono_thunks.c); the thunk is registered',
    'mono_jit_init_version': 'mono_jit_set_aot_mode(MONO_AOT_MODE_FULL) first, then init, then the bridge\'s own dl fallback',
    'mono_dllmap_insert': 'a mapping to "__Internal" is dropped: on Windows that searched every module (kernel32 too), on the Mac only this binary',
    'mono_unity_lock_dynamic_function_access_tables64': 'answered here: Windows-only in the fork (oop.c, not built for the Mac), NULL there too',
    'mono_unity_unlock_dynamic_function_access_tables64': 'pairs with the above: nothing to unlock',
    'mono_dl_fallback_register': 'not forwarded: the bridge\'s fallback (w64_module + P/Invoke thunks) does what the engine\'s does',
    'mono_dl_fallback_unregister': 'pairs with the above',
    'mono_set_find_plugin_callback': 'not forwarded: the engine answers with a Windows path to a PE file; the dl fallback finds plug-ins',
    'mono_unity_set_vprintf_func': 'the Mac va_list is formatted here; the engine gets "%s" and a Windows va_list of the finished text',
    'mono_unity_install_unitytls_interface': 'the runtime gets a table of Mac stand-ins for the engine\'s TLS functions (TLS_C); callbacks go back through Windows-convention stand-ins',
}
# A legacy engine (Unity 5 to 2018, built for Mono 2.6) on the MonoBleedingEdge runtime (unity.py detect: runtime
# "mbe"). Of the 215 runtime functions a 5.6 engine resolves, 206 are MBE's under the same name with the same
# arguments; these are answered here. Their bodies are C, with a0..a7 the engine's arguments. The ones that call the
# runtime name what they call; none calls the function of its own name unless REAL is in its body.
LEGACY = {
    # Mono 2.6's loader kept a per-thread "last error"; MBE reports through MonoError and keeps none
    'mono_loader_get_last_error': ['return 0;   /* no pending loader error: MBE reports each where it happens */'],
    'mono_loader_error_prepare_exception': ['return 0;   /* only ever called with a last error, of which there is none */'],
    # (argc, argv, base dir): Unity's 2.6 extension; the base dir only fed AppDomain setup, which MBE does itself
    'mono_set_commandline_arguments': ['return rt("mono_runtime_set_main_args")(a0, a1, 0, 0, 0, 0, 0, 0);'],
    # the 2.6 liveness API: begin = allocate the state, then stop the world; end = finalize, start the world, free.
    # MBE allocates its blocks through a callback it is given (a Mac realloc here) and names the world stop differently
    'mono_unity_liveness_allocate_struct': ['return rt("mono_unity_liveness_allocate_struct")(a0, a1, keep(a2), a3, (uint64_t)(uintptr_t)lv_realloc, 0, 0, 0);'],
    'mono_unity_liveness_calculation_begin': ['uint64_t st = rt("mono_unity_liveness_allocate_struct")(a0, a1, keep(a2), a3, (uint64_t)(uintptr_t)lv_realloc, 0, 0, 0);',
                                              'rt("mono_unity_stop_gc_world")(0, 0, 0, 0, 0, 0, 0, 0);', 'return st;'],
    'mono_unity_liveness_calculation_end': ['rt("mono_unity_liveness_finalize")(a0, 0, 0, 0, 0, 0, 0, 0);', 'rt("mono_unity_start_gc_world")(0, 0, 0, 0, 0, 0, 0, 0);',
                                            'return rt("mono_unity_liveness_free_struct")(a0, 0, 0, 0, 0, 0, 0, 0);'],
    'mono_unity_liveness_stop_gc_world': ['return rt("mono_unity_stop_gc_world")(0, 0, 0, 0, 0, 0, 0, 0);'],
    'mono_unity_liveness_start_gc_world': ['return rt("mono_unity_start_gc_world")(0, 0, 0, 0, 0, 0, 0, 0);'],
    # Windows SEH: the engine hands the runtime an EXCEPTION_POINTERS from its own __except, for a fault in managed code.
    # On the Mac the runtime catches its own faults (signals) before any Windows handler sees them, so what reaches the
    # engine's filter is never the runtime's: EXCEPTION_CONTINUE_SEARCH, the engine's crash path goes on
    'mono_unity_seh_handler': ['return 0;   /* EXCEPTION_CONTINUE_SEARCH */'],
    # the engine's crash reporter, called by 2.6's SEH for a fault nobody handled: no Windows SEH in this runtime
    'mono_unity_set_unhandled_exception_handler': ['return 0;'],
    # lengths were 32-bit (mono_array_size_t = guint32 in 2.6) and are 64-bit now: the engine's upper half is not defined
    'mono_array_new': ['REAL(mono_array_new);', 'return f_(a0, a1, (uint32_t)a2, 0, 0, 0, 0, 0);'],
    'mono_array_new_specific': ['REAL(mono_array_new_specific);', 'return f_(a0, (uint32_t)a1, 0, 0, 0, 0, 0, 0);'],
    'mono_array_new_full': ['REAL(mono_array_new_full);', 'int rank = (int)rt("mono_class_get_rank")(a1, 0, 0, 0, 0, 0, 0, 0); if (rank < 1 || rank > 32) rank = 1;',
                            'uintptr_t n[32]; intptr_t lo[32]; const uint32_t *ln = (const uint32_t *)(uintptr_t)a2; const int32_t *lb = (const int32_t *)(uintptr_t)a3;',
                            'for (int i = 0; i < rank; i++) { n[i] = ln ? ln[i] : 0; lo[i] = lb ? lb[i] : 0; }',
                            'return f_(a0, a1, (uint64_t)(uintptr_t)n, lb ? (uint64_t)(uintptr_t)lo : 0, 0, 0, 0, 0);'],
    # MBE added a MonoError argument: a local one; a failure answers NULL, as 2.6 did for a missing attribute
    'mono_reflection_get_custom_attrs_by_type': ['REAL(mono_reflection_get_custom_attrs_by_type);', '_Alignas(16) uint8_t e[128] = {0};',
                                                 'uint64_t r = f_(a0, a1, (uint64_t)(uintptr_t)e, 0, 0, 0, 0, 0);',
                                                 'if (*(uint16_t *)e) { rt("mono_error_cleanup")((uint64_t)(uintptr_t)e, 0, 0, 0, 0, 0, 0, 0); return 0; }', 'return r;'],
    'mono_reflection_type_get_handle': ['mfn t = (mfn)dlsym(rt_open(), "mono_reflection_type_get_type"); if (t) return t(a0, 0, 0, 0, 0, 0, 0, 0);',
                                        '_Alignas(16) uint8_t e[128] = {0}; uint64_t r = rt("mono_reflection_type_get_handle")(a0, (uint64_t)(uintptr_t)e, 0, 0, 0, 0, 0, 0);',
                                        'if (*(uint16_t *)e) { rt("mono_error_cleanup")((uint64_t)(uintptr_t)e, 0, 0, 0, 0, 0, 0, 0); return 0; }', 'return r;'],
    # MBE added an exception callback: none
    'mono_domain_try_unload': ['REAL(mono_domain_try_unload);', 'return f_(a0, a1, 0, 0, 0, 0, 0, 0);'],
}
LEGACY_RUNTIME_VERSION = 'v4.0.30319'   # the only runtime MBE has; a 5.6 engine asks for v2.0.50727
LEGACY_C = r"""
/* MBE's liveness allocates its blocks through this (a size of 0 frees) */
static void *lv_realloc(void *p, int size, void *ud) { if (!size) { free(p); return 0; } return realloc(p, (size_t)size); }
"""
MONO_AOT_MODE_FULL = 3   # enum MonoAotMode: NONE 0, NORMAL 1, HYBRID 2, FULL 3, LLVMONLY 4, INTERP 5 (mono/mini/jit.h)
NARGS = 8
RPOOL = 512   # Mac entries per shape for GetDelegateForFunctionPointer (fp_c, rpool)

def names_from(path):
    """the engine's mono_* names: a text file (one per line, a tab and a note allowed) or the engine binary itself"""
    with open(path, 'rb') as f: head = f.read(2)
    if head == b'MZ':
        import unity
        return unity.mono_names(path)
    return sorted({l.split('\t')[0].strip() for l in open(path) if l.strip().startswith(('mono_', 'unity_mono_'))})

def cstr(s):
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'

A8 = ', '.join(f'uint64_t a{i}' for i in range(NARGS)); P8 = ', '.join(f'a{i}' for i in range(NARGS))

BRIDGE_HEAD = r'''/* generated by tools/unity_gen.py - do not edit. The Unity engine's Mono functions, served by the Mac build of
   Unity's Mono fork (docs/UNITY.md 4.2). Every function forwards eight 64-bit arguments and returns 64 bits: all of
   them take integers and pointers only, and a callee ignores arguments it does not take. */
#include "w64.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mach-o/dyld.h>
void *w64_module(const char *), *w64_proc(void *, const char *);
int w64_hpath(const char *w, char *o, int n);
void w64_thread_attach(void);
const void *unity_icall_bind(const char *name, const void *engine_fn);
const void *unity_pinvoke_bind(const char *module, const char *entry, const void *target);
const void *unity_ftnptr_to_native(const char *type, const void *mac), *unity_ftnptr_from_native(const char *type, const void *fn);
typedef uint64_t (*mfn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

static void stop(const char *m, const char *n) { fprintf(stderr, "mono_bridge: %s%s\n", m, n ? n : ""); _exit(70); }
static int logging(void) { static int l = -1; if (l < 0) l = getenv("DAISY_UNITY_LOG") != 0; return l; }

/* the runtime: <app>/Contents/Frameworks/libmono*-2.0.dylib (unity_aot.sh names it after the fork's build), opened
   global so the ahead-of-time images (linked with -undefined dynamic_lookup) bind to it */
static void *rt_open(void) {
    static void *h; if (h) return h;
    const char *ov = getenv("DAISY_MONO_RUNTIME");
    if (ov) h = dlopen(ov, RTLD_NOW | RTLD_GLOBAL);
    else {
        char e[1024], d[1200]; uint32_t n = sizeof e;
        if (_NSGetExecutablePath(e, &n)) stop("the executable's path is too long", 0);
        char *q = strrchr(e, '/'); if (q) *q = 0;
        /* the last is the legacy runtime's (Mono 2.6, Unity 5 to 2018 with the .NET 3.5 profile) */
        static const char *const libs[] = {"libmonobdwgc-2.0.dylib", "libmonoboehm-2.0.dylib", "libmono-2.0.dylib", "libmono.0.dylib"};
        for (int i = 0; !h && i < 4; i++) { snprintf(d, sizeof d, "%s/../Frameworks/%s", e, libs[i]); h = dlopen(d, RTLD_NOW | RTLD_GLOBAL); }
    }
    if (!h) stop("the Mac Mono runtime is not in the app's Frameworks folder: ", dlerror());
    return h;
}
/* a function the Mac runtime does not have (a Windows-only one such as the dynamic function tables) answers 0, and
   says so once by name */
static uint64_t absent(void) { return 0; }
static mfn rt(const char *name) {
    void *f = dlsym(rt_open(), name);
    if (!f) { fprintf(stderr, "mono_bridge: the Mac runtime has no %s; it answers 0\n", name); return (mfn)absent; }
    return (mfn)f;
}
#define REAL(nm) static mfn f_; if (!f_) f_ = rt(#nm)

/* a DAISY Windows path (C:\daisy\... = the game's folder, C:\<path> = the Mac's /<path>) as the Mac path; anything
   else unchanged. Copied: the runtime may keep the pointer. */
static uint64_t wpath(uint64_t a) {
    const char *s = (const char *)(uintptr_t)a; char b[2048];
    if (!s || !*s || !((s[0] && s[1] == ':') || strchr(s, '\\'))) return a;
    if (!w64_hpath(s, b, sizeof b)) return a;
    return (uint64_t)(uintptr_t)strdup(b);
}
static uint64_t wpaths0(uint64_t a) {   /* NUL-separated list ended by an empty string */
    const char *s = (const char *)(uintptr_t)a; if (!s) return a;
    size_t cap = 4096, k = 0; char *o = malloc(cap); if (!o) return a;
    for (const char *p = s; *p; p += strlen(p) + 1) {
        const char *t = (const char *)(uintptr_t)wpath((uint64_t)(uintptr_t)p); size_t n = strlen(t) + 1;
        while (k + n + 1 > cap) { cap *= 2; o = realloc(o, cap); if (!o) return a; }
        memcpy(o + k, t, n); k += n;
    }
    o[k] = 0; return (uint64_t)(uintptr_t)o;
}

/* a call into the engine with the Windows convention, from any thread (one the runtime made gets its Windows thread
   block first). Callbacks take integers and pointers only; six are passed, the callee reads what it takes. */
static uint64_t eng(const void *f, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t g) {
    w64_thread_attach();
#if W64_LIFTED
    const uint64_t v[6] = {a, b, c, d, e, g}; return a64_call64((uint64_t)(uintptr_t)f, 6, v);
#else
    return ((WINAPI64 uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t))f)(a, b, c, d, e, g);
#endif
}

/* callbacks the runtime keeps: one Mac function per engine pointer, from a fixed pool */
#define KEEPN 32
static const void *g_keep[KEEPN]; static pthread_mutex_t g_keepm = PTHREAD_MUTEX_INITIALIZER;
#define KEEP(k) static uint64_t keep_##k(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t g) { return eng(g_keep[k], a, b, c, d, e, g); }
KEEP(0) KEEP(1) KEEP(2) KEEP(3) KEEP(4) KEEP(5) KEEP(6) KEEP(7) KEEP(8) KEEP(9) KEEP(10) KEEP(11) KEEP(12) KEEP(13) KEEP(14) KEEP(15)
KEEP(16) KEEP(17) KEEP(18) KEEP(19) KEEP(20) KEEP(21) KEEP(22) KEEP(23) KEEP(24) KEEP(25) KEEP(26) KEEP(27) KEEP(28) KEEP(29) KEEP(30) KEEP(31)
typedef uint64_t (*kfn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static const kfn keep_tab[KEEPN] = {keep_0, keep_1, keep_2, keep_3, keep_4, keep_5, keep_6, keep_7, keep_8, keep_9, keep_10, keep_11,
    keep_12, keep_13, keep_14, keep_15, keep_16, keep_17, keep_18, keep_19, keep_20, keep_21, keep_22, keep_23, keep_24, keep_25,
    keep_26, keep_27, keep_28, keep_29, keep_30, keep_31};
static uint64_t keep(uint64_t fn) {
    if (!fn) return 0;
    pthread_mutex_lock(&g_keepm); int k = 0;
    for (; k < KEEPN && g_keep[k] && g_keep[k] != (const void *)(uintptr_t)fn; k++) ;
    if (k < KEEPN && !g_keep[k]) g_keep[k] = (const void *)(uintptr_t)fn;
    pthread_mutex_unlock(&g_keepm);
    if (k == KEEPN) stop("more engine callbacks kept by the runtime than the pool holds", 0);
    return (uint64_t)(uintptr_t)keep_tab[k];
}

/* P/Invokes into the game's DLLs (docs/UNITY.md 4.4): the runtime's own dlopen fails on a Windows name and comes
   here; the handle is the w64 module, the symbol is the thunk made for that entry point */
typedef struct { char mod[128]; void *h; } dlh;
static void *dl_load(const char *name, int flags, char **err, void *ud) {
    if (err) *err = 0;
    if (!name) return 0;
    const char *b = strrchr(name, '/'); b = b ? b + 1 : name; { const char *c = strrchr(b, '\\'); if (c) b = c + 1; }
    if (!strcmp(b, "__Internal")) b = "UnityPlayer.dll";   /* on Windows the engine itself */
    void *h = w64_module(b);
    if (logging()) fprintf(stderr, "mono_bridge: dl_load %s -> %s\n", name, h ? "module" : "none");
    if (!h) return 0;
    dlh *d = calloc(1, sizeof *d); if (!d) return 0;
    snprintf(d->mod, sizeof d->mod, "%s", b); d->h = h; return d;
}
static void *dl_sym(void *handle, const char *name, char **err, void *ud) {
    if (err) *err = 0;
    dlh *d = handle; if (!d || !name) return 0;
    const void *t = w64_proc(d->h, name); char w[300];
    if (!t) { snprintf(w, sizeof w, "%sW", name); t = w64_proc(d->h, w); }   /* CharSet.Unicode / Auto: the W export */
    if (!t) { snprintf(w, sizeof w, "%sA", name); t = w64_proc(d->h, w); }
    if (!t) { if (logging()) fprintf(stderr, "mono_bridge: dl_sym %s!%s: no such export\n", d->mod, name); return 0; }
    const void *th = unity_pinvoke_bind(d->mod, name, t);
    if (!th) fprintf(stderr, "mono_bridge: P/Invoke %s!%s has no thunk (its signature was not in the build's census)\n", d->mod, name);
    return (void *)th;
}
static void *dl_close(void *handle, void *ud) { free(handle); return 0; }

/* the engine's printf for the runtime's messages: formatted here with the Mac va_list, handed over finished */
static const void *g_vpf;
static int vpf(const char *fmt, va_list ap) {
    char b[4096]; vsnprintf(b, sizeof b, fmt, ap);
    uint64_t slot[1] = {(uint64_t)(uintptr_t)b};   /* a Windows va_list: a pointer to 8-byte argument slots */
    return (int)eng(g_vpf, (uint64_t)(uintptr_t)"%s", (uint64_t)(uintptr_t)slot, 0, 0, 0, 0);
}
static int g_fallback_handle;
'''

TLS_C = r'''
/* ---- unitytls (docs/UNITY.md 4.2): the engine's TLS functions, which Mono.Unity's TLS provider calls through a table
   the engine installs. The provider calls each entry with the Mac convention and the engine's functions take the
   Windows one, so the runtime is given a table of Mac stand-ins (the prefix the provider reads: the invalid handle,
   the default protocol range, then 31 functions in the order of Mono.UnityTls/UnityTls.cs). Every argument is an
   integer, a pointer or an 8-byte structure (one register both ways), except the error state the first function
   returns (16 bytes: by hidden pointer on Windows) and the read/write callbacks structure the two context makers take
   (24 bytes: by address on Windows). The callbacks the provider passes are Mac functions (its [MonoPInvokeCallback]
   methods); the engine is handed fixed Windows-convention stand-ins instead, with a record of the Mac function and the
   provider's user data as their user data. */
typedef struct { uint32_t magic, code; uint64_t reserved; } tls_err;      /* unitytls_errorstate */
typedef struct { const void *read, *write; void *data; } tls_cbs;          /* unitytls_tlsctx_callbacks */
#define TLS_NFN 31
typedef struct { uint64_t invalid, range_default; const void *fn[TLS_NFN]; } tls_iface;
_Static_assert(sizeof(tls_iface) == 16 + 8 * TLS_NFN, "unitytls_interface_struct: the prefix Mono.Unity reads");
static const tls_iface *g_tls_eng; static tls_iface g_tls;
/* a call into the engine with the Windows convention, seven 64-bit arguments (a callee reads what it takes) */
static uint64_t eng7(const void *f, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t g, uint64_t h) {
    w64_thread_attach();
#if W64_LIFTED
    const uint64_t v[7] = {a, b, c, d, e, g, h}; return a64_call64((uint64_t)(uintptr_t)f, 7, v);
#else
    return ((WINAPI64 uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t))f)(a, b, c, d, e, g, h);
#endif
}
#define TE(k) g_tls_eng->fn[k]
/* one record per TLS context: the provider's Mac callbacks and their user data, found again by context */
typedef struct tls_rec { tls_cbs io; const void *cert, *trace, *verify; void *cert_ud, *trace_ud, *verify_ud; uint64_t ctx; struct tls_rec *next; } tls_rec;
static tls_rec *g_tls_recs; static pthread_mutex_t g_tls_m = PTHREAD_MUTEX_INITIALIZER;
static tls_rec *tls_find(uint64_t ctx) { pthread_mutex_lock(&g_tls_m); tls_rec *r = g_tls_recs; while (r && r->ctx != ctx) r = r->next; pthread_mutex_unlock(&g_tls_m); return r; }
static void tls_link(tls_rec *r) { pthread_mutex_lock(&g_tls_m); r->next = g_tls_recs; g_tls_recs = r; pthread_mutex_unlock(&g_tls_m); }
static void tls_unlink(uint64_t ctx) {
    pthread_mutex_lock(&g_tls_m); tls_rec **p = &g_tls_recs;
    while (*p && (*p)->ctx != ctx) p = &(*p)->next;
    tls_rec *r = *p; if (r) *p = r->next; pthread_mutex_unlock(&g_tls_m); free(r);
}
/* the engine calls these (Windows convention); each calls the provider's Mac function with the provider's user data */
static WINAPI64 uint64_t tls_w_read(void *u, uint8_t *b, uint64_t n, void *e) { tls_rec *r = u; return ((uint64_t (*)(void *, uint8_t *, uint64_t, void *))r->io.read)(r->io.data, b, n, e); }
static WINAPI64 uint64_t tls_w_write(void *u, uint8_t *b, uint64_t n, void *e) { tls_rec *r = u; return ((uint64_t (*)(void *, uint8_t *, uint64_t, void *))r->io.write)(r->io.data, b, n, e); }
static WINAPI64 uint32_t tls_w_ctx_verify(void *u, uint64_t chain, void *e) { tls_rec *r = u; return ((uint32_t (*)(void *, uint64_t, void *))r->verify)(r->verify_ud, chain, e); }
static WINAPI64 void tls_w_trace(void *u, void *ctx, const char *m, uint64_t n) { tls_rec *r = u; ((void (*)(void *, void *, const char *, uint64_t))r->trace)(r->trace_ud, ctx, m, n); }
static WINAPI64 void tls_w_cert(void *u, void *ctx, const char *cn, uint64_t cnl, void *ca, uint64_t cal, void *chain, void *key, void *e) {
    tls_rec *r = u; ((void (*)(void *, void *, const char *, uint64_t, void *, uint64_t, void *, void *, void *))r->cert)(r->cert_ud, ctx, cn, cnl, ca, cal, chain, key, e);
}
/* x509verify_default_ca / explicit_ca: the callback runs before the call returns, its record lives on the stack */
typedef struct { const void *fn; void *ud; } tls_sync;
static WINAPI64 uint32_t tls_w_verify(void *u, uint64_t cert, uint32_t result, void *e) { tls_sync *s = u; return ((uint32_t (*)(void *, uint64_t, uint32_t, void *))s->fn)(s->ud, cert, result, e); }

#define TLS_A(n) TLS_A##n
#define TLS_A1 uint64_t a
#define TLS_A2 uint64_t a, uint64_t b
#define TLS_A3 uint64_t a, uint64_t b, uint64_t c
#define TLS_A4 uint64_t a, uint64_t b, uint64_t c, uint64_t d
#define TLS_A5 uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e
#define TLS_P(n) TLS_P##n
#define TLS_P1 a, 0, 0, 0, 0, 0, 0
#define TLS_P2 a, b, 0, 0, 0, 0, 0
#define TLS_P3 a, b, c, 0, 0, 0, 0
#define TLS_P4 a, b, c, d, 0, 0, 0
#define TLS_P5 a, b, c, d, e, 0, 0
/* the entries whose arguments all pass in one register: forwarded as they are */
#define TLS_PLAIN(k, n) static uint64_t tls_##k(TLS_A(n)) { return eng7(TE(k), TLS_P(n)); }
TLS_PLAIN(1, 2) TLS_PLAIN(2, 2) TLS_PLAIN(3, 5) TLS_PLAIN(4, 5) TLS_PLAIN(5, 1) TLS_PLAIN(6, 4) TLS_PLAIN(7, 2) TLS_PLAIN(8, 3)
TLS_PLAIN(9, 1) TLS_PLAIN(10, 3) TLS_PLAIN(11, 4) TLS_PLAIN(12, 4) TLS_PLAIN(13, 1) TLS_PLAIN(18, 3) TLS_PLAIN(22, 4)
TLS_PLAIN(23, 2) TLS_PLAIN(24, 2) TLS_PLAIN(25, 2) TLS_PLAIN(26, 4) TLS_PLAIN(27, 4) TLS_PLAIN(28, 2) TLS_PLAIN(30, 3)
/* 0 errorstate_create: the 16-byte result comes back through a hidden first argument */
static tls_err tls_0(void) { tls_err r; memset(&r, 0, sizeof r); eng7(TE(0), (uint64_t)(uintptr_t)&r, 0, 0, 0, 0, 0, 0); return r; }
/* 14 x509verify_default_ca (chain, cn, cn length, callback, user data, error) */
static uint64_t tls_14(uint64_t chain, uint64_t cn, uint64_t cnl, uint64_t cb, uint64_t ud, uint64_t e) {
    tls_sync s = {(const void *)(uintptr_t)cb, (void *)(uintptr_t)ud};
    return eng7(TE(14), chain, cn, cnl, cb ? (uint64_t)(uintptr_t)tls_w_verify : 0, cb ? (uint64_t)(uintptr_t)&s : ud, e, 0);
}
/* 15 x509verify_explicit_ca (chain, trusted CAs, cn, cn length, callback, user data, error) */
static uint64_t tls_15(uint64_t chain, uint64_t ca, uint64_t cn, uint64_t cnl, uint64_t cb, uint64_t ud, uint64_t e) {
    tls_sync s = {(const void *)(uintptr_t)cb, (void *)(uintptr_t)ud};
    return eng7(TE(15), chain, ca, cn, cnl, cb ? (uint64_t)(uintptr_t)tls_w_verify : 0, cb ? (uint64_t)(uintptr_t)&s : ud, e);
}
/* the context makers: the callbacks go into the context's record; the engine gets the Windows stand-ins */
static uint64_t tls_make(int k, uint64_t range, tls_cbs cbs, uint64_t c, uint64_t d, uint64_t e) {
    tls_rec *r = calloc(1, sizeof *r); if (!r) return 0;
    r->io = cbs; tls_cbs w = {cbs.read ? (const void *)tls_w_read : 0, cbs.write ? (const void *)tls_w_write : 0, r};
    uint64_t ctx = eng7(TE(k), range, (uint64_t)(uintptr_t)&w, c, d, e, 0, 0);
    if (!ctx) { free(r); return 0; }
    r->ctx = ctx; tls_link(r); return ctx;
}
/* 16 create_server (range, callbacks, cert chain handle, key handle, error); 17 create_client (range, callbacks, cn, cn length, error) */
static uint64_t tls_16(uint64_t range, tls_cbs cbs, uint64_t chain, uint64_t key, uint64_t e) { return tls_make(16, range, cbs, chain, key, e); }
static uint64_t tls_17(uint64_t range, tls_cbs cbs, uint64_t cn, uint64_t cnl, uint64_t e) { return tls_make(17, range, cbs, cn, cnl, e); }
/* 19 certificate, 20 trace, 21 x509verify: (context, callback, user data, error), kept in the context's record */
static uint64_t tls_setcb(int k, uint64_t ctx, uint64_t cb, uint64_t ud, uint64_t e) {
    tls_rec *r = tls_find(ctx);
    if (!r || !cb) return eng7(TE(k), ctx, cb && !r ? 0 : cb, ud, e, 0, 0, 0);   /* no record: a context the provider did not make here */
    const void *w = 0;
    if (k == 19) { r->cert = (const void *)(uintptr_t)cb; r->cert_ud = (void *)(uintptr_t)ud; w = (const void *)tls_w_cert; }
    if (k == 20) { r->trace = (const void *)(uintptr_t)cb; r->trace_ud = (void *)(uintptr_t)ud; w = (const void *)tls_w_trace; }
    if (k == 21) { r->verify = (const void *)(uintptr_t)cb; r->verify_ud = (void *)(uintptr_t)ud; w = (const void *)tls_w_ctx_verify; }
    return eng7(TE(k), ctx, (uint64_t)(uintptr_t)w, (uint64_t)(uintptr_t)r, e, 0, 0, 0);
}
static uint64_t tls_19(uint64_t a, uint64_t b, uint64_t c, uint64_t d) { return tls_setcb(19, a, b, c, d); }
static uint64_t tls_20(uint64_t a, uint64_t b, uint64_t c, uint64_t d) { return tls_setcb(20, a, b, c, d); }
static uint64_t tls_21(uint64_t a, uint64_t b, uint64_t c, uint64_t d) { return tls_setcb(21, a, b, c, d); }
/* 29 tlsctx_free: the engine's context first, then its record */
static uint64_t tls_29(uint64_t ctx) { uint64_t r = eng7(TE(29), ctx, 0, 0, 0, 0, 0, 0); tls_unlink(ctx); return r; }
static const void *const tls_mac[TLS_NFN] = {(const void *)tls_0, (const void *)tls_1, (const void *)tls_2, (const void *)tls_3,
    (const void *)tls_4, (const void *)tls_5, (const void *)tls_6, (const void *)tls_7, (const void *)tls_8, (const void *)tls_9,
    (const void *)tls_10, (const void *)tls_11, (const void *)tls_12, (const void *)tls_13, (const void *)tls_14, (const void *)tls_15,
    (const void *)tls_16, (const void *)tls_17, (const void *)tls_18, (const void *)tls_19, (const void *)tls_20, (const void *)tls_21,
    (const void *)tls_22, (const void *)tls_23, (const void *)tls_24, (const void *)tls_25, (const void *)tls_26, (const void *)tls_27,
    (const void *)tls_28, (const void *)tls_29, (const void *)tls_30};
/* the table the runtime is given: the engine's constants, a Mac stand-in wherever the engine has a function */
static const tls_iface *tls_wrap(const void *engine_table) {
    g_tls_eng = engine_table; g_tls.invalid = g_tls_eng->invalid; g_tls.range_default = g_tls_eng->range_default;
    for (int k = 0; k < TLS_NFN; k++) g_tls.fn[k] = g_tls_eng->fn[k] ? tls_mac[k] : 0;
    return &g_tls;
}
'''

def bridge_c(names, legacy=False):
    out = [BRIDGE_HEAD, TLS_C] + ([LEGACY_C] if legacy else [])
    for nm in names:
        if not re.fullmatch(r'(unity_)?mono_[a-z0-9_]+', nm): continue   # the fork's unity_mono_* are asked for too
        body = [f'REAL({nm});']
        if legacy and nm in LEGACY:
            body = list(LEGACY[nm])
        elif nm == 'mono_add_internal_call':
            body += ['const char *n = (const char *)(uintptr_t)a0;',
                     'const void *t = n ? unity_icall_bind(n, (const void *)(uintptr_t)a1) : 0;',
                     '/* a name the scripts never declare (a module this game does not ship) is not registered */',
                     'if (!t) { if (logging()) fprintf(stderr, "mono_bridge: internal call %s not declared by the game, not registered\\n", n ? n : "?"); return 0; }',
                     'return f_(a0, (uint64_t)(uintptr_t)t, 0, 0, 0, 0, 0, 0);']
        elif nm == 'mono_jit_init_version':
            body += ['/* full AOT only: every method runs as machine code compiled before shipping. The legacy runtime (Mono 2.6)',
                     '   has no aot modes, only mono_jit_set_aot_only, and is built without its JIT (DISABLE_JIT) either way */',
                     'mfn m = (mfn)dlsym(rt_open(), "mono_jit_set_aot_mode");',
                     f'if (m) m({MONO_AOT_MODE_FULL}, 0, 0, 0, 0, 0, 0, 0);',
                     'else if ((m = (mfn)dlsym(rt_open(), "mono_jit_set_aot_only"))) m(1, 0, 0, 0, 0, 0, 0, 0);',
                     'else stop("the runtime cannot run ahead-of-time code only (no mono_jit_set_aot_mode, no mono_jit_set_aot_only)", 0);',
                     *([f'/* a legacy engine asks for the 2.0 runtime; MBE has only {LEGACY_RUNTIME_VERSION} (its scripts\' 2.0 references are remapped) */',
                        f'a1 = (uint64_t)(uintptr_t){cstr(LEGACY_RUNTIME_VERSION)};'] if legacy else []),
                     'uint64_t r = f_(P8_);',
                     'rt("mono_dl_fallback_register")((uint64_t)(uintptr_t)dl_load, (uint64_t)(uintptr_t)dl_sym, (uint64_t)(uintptr_t)dl_close, 0, 0, 0, 0, 0);',
                     '/* Marshal\'s function pointers between the scripts and Windows code (Mono patch 09, docs/UNITY.md 4.5) */',
                     'mfn fh = (mfn)dlsym(rt_open(), "mono_unity_set_ftnptr_hooks");',
                     'if (fh) fh((uint64_t)(uintptr_t)unity_ftnptr_to_native, (uint64_t)(uintptr_t)unity_ftnptr_from_native, 0, 0, 0, 0, 0, 0);',
                     'else fprintf(stderr, "mono_bridge: the runtime has no mono_unity_set_ftnptr_hooks (patch 09): pointers from Marshal keep the Mac convention\\n");',
                     'return r;']
        elif nm == 'mono_dl_fallback_register':
            body = ['return (uint64_t)(uintptr_t)&g_fallback_handle;   /* the bridge registered its own at init */']
        elif nm == 'mono_dl_fallback_unregister':
            body += ['if (a0 == (uint64_t)(uintptr_t)&g_fallback_handle) return 0;', 'return f_(P8_);']
        elif nm == 'mono_set_find_plugin_callback':
            body = ['if (logging()) fprintf(stderr, "mono_bridge: the engine\'s plug-in finder is not used (the dl fallback finds plug-ins)\\n");', 'return 0;']
        elif nm == 'mono_unity_set_vprintf_func':
            body += ['g_vpf = (const void *)(uintptr_t)a0;', 'return f_(a0 ? (uint64_t)(uintptr_t)vpf : 0, 0, 0, 0, 0, 0, 0, 0);']
        elif nm == 'mono_dllmap_insert':
            # (image, dll, func, target dll, target func): the engine maps Windows DLLs (kernel32.dll) to "__Internal",
            # which on Windows searches every module of the process and on the Mac only this binary's exports. The
            # mapping is dropped so the P/Invoke keeps its own DLL name and reaches DAISY's function through the
            # dl fallback, as Windows' search would have found the real one
            body += ['const char *td = (const char *)(uintptr_t)a3;',
                     'if (td && !strcmp(td, "__Internal")) { if (logging()) fprintf(stderr, "mono_bridge: dllmap %s -> __Internal dropped\\n", a1 ? (const char *)(uintptr_t)a1 : "?"); return 0; }',
                     'return f_(P8_);']
        elif nm in ('mono_unity_lock_dynamic_function_access_tables64', 'mono_unity_unlock_dynamic_function_access_tables64'):
            body = ['return 0;   /* the fork answers NULL off Windows: no dynamic function tables to walk */']
        elif nm == 'mono_unity_install_unitytls_interface':
            body += ['/* the runtime gets the Mac stand-ins (TLS_C); the engine\'s table stays the engine\'s */',
                     'return f_(a0 ? (uint64_t)(uintptr_t)tls_wrap((const void *)(uintptr_t)a0) : 0, 0, 0, 0, 0, 0, 0, 0);']
        else:
            for k in PATHS.get(nm, ()): body.append(f'a{k} = wpath(a{k});')
            if nm in MULTIPATH: body.append(f'a{MULTIPATH[nm]} = wpaths0(a{MULTIPATH[nm]});')
            for k in KEEP.get(nm, ()): body.append(f'a{k} = keep(a{k});')
            sync = SYNC.get(nm, ())   # each callback goes into a thread-local for the call; its Mac stand-in reads it
            if sync:
                for k in sync:
                    body.append(f'const void *s{k} = tl_{nm}_{k}; if (a{k}) {{ tl_{nm}_{k} = (const void *)(uintptr_t)a{k}; a{k} = (uint64_t)(uintptr_t)sy_{nm}_{k}; }}')
                body.append('uint64_t r = f_(P8_);')
                for k in sync: body.append(f'tl_{nm}_{k} = s{k};')
                body.append('return r;')
            else:
                body.append('return f_(P8_);')
        pre = ''
        for k in SYNC.get(nm, ()) if nm not in SPECIAL else ():
            pre += (f'static __thread const void *tl_{nm}_{k};\n'
                    f'static uint64_t sy_{nm}_{k}(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t g) {{ return eng(tl_{nm}_{k}, a, b, c, d, e, g); }}\n')
        note = ('legacy engine on MBE (LEGACY)' if legacy and nm in LEGACY else None) or SPECIAL.get(nm) or ('unsure argument positions; check-headers settles them' if nm in UNSURE else '')
        out.append(pre + (f'/* {note} */\n' if note else '') + f'W64(mono_bridge, {nm}, uint64_t, {A8}) {{\n    ' +
                   '\n    '.join(b.replace('P8_', P8) for b in body) + '\n}\n')
    return ''.join(out)

# ---------------------------------------------------------------------------------------------------------------
# Shapes (unity.py's census) and the thunks

def parse_shape(s):
    """'s12:ff~f3(i@[v(if)])' -> (ret item, [arg items]). Items: ('v',) ('i',) ('f',) ('d',) ('?',)
    ('s', size, classes, hfa or '') ('m', size) ('@', inner shape or None)"""
    p = [0]
    def item():
        c = s[p[0]]; p[0] += 1
        if c in 'vifd?': return (c,)
        if c in 'sm':
            m = re.match(r'\d+', s[p[0]:]); n = int(m.group()); p[0] += len(m.group())
            if c == 'm': return ('m', n)
            assert s[p[0]] == ':'; p[0] += 1; k = (n + 7) // 8; cls = s[p[0]:p[0] + k]; p[0] += k
            hfa = ''
            if p[0] < len(s) and s[p[0]] == '~':
                m = re.match(r'~([fd]\d)', s[p[0]:]); hfa = m.group(1); p[0] += len(m.group())
            return ('s', n, cls, hfa)
        if c == '@':
            assert s[p[0]] == '['; d, q = 1, p[0] + 1
            while d:
                d += {'[': 1, ']': -1}.get(s[q], 0); q += 1
            inner = s[p[0] + 1:q - 1]; p[0] = q
            return ('@', None if inner == '?' else parse_shape(inner))
        raise ValueError(f'shape {s!r}: {c!r} at {p[0] - 1}')
    if s == '?': return None
    ret = item(); assert s[p[0]] == '('; p[0] += 1; args = []
    while s[p[0]] != ')': args.append(item())
    if p[0] + 1 != len(s): raise ValueError(f'shape {s!r}: trailing text')
    return ret, args

def decidable(sh):
    if sh is None: return False
    ret, args = sh
    for it in [ret] + args:
        if it[0] == '?': return False
        if it[0] == 's' and 'f' in it[2] and it[1] % 4: return False
        if it[0] == '@':
            if it[1] is None or not decidable(it[1]) or any(a[0] == '@' for a in [it[1][0]] + it[1][1]): return False
    return True

def tname(it):
    if it[0] == 's': return f'S{it[1]}_{it[2]}' + (f'_{it[3]}' if it[3] else '')
    if it[0] == 'm': return f'M{it[1]}'
    return {'v': 'void', 'i': 'uint64_t', 'f': 'float', 'd': 'double', '@': 'uint64_t'}[it[0]]

def tdef(it):
    """the C type of a value type passed by value: built so the Mac convention of each arch classifies it as the real
    one: x86-64 System V by 8-byte class (float units in an f chunk, integer units in an i chunk); arm64 a homogeneous
    float/double aggregate when it is one, else integer units (it goes in x registers either way)"""
    n = it[1]; nm = tname(it)
    if it[0] == 'm': return f'typedef struct {{ uint8_t v[{n}]; }} {nm};\n'
    cls, hfa = it[2], it[3]
    if n % 4:
        x = a = f'uint8_t v[{n}];'
    else:
        units = []
        for c, k in enumerate(cls):
            w = min(8, n - 8 * c) // 4
            units += [('float' if k == 'f' else 'uint32_t')] * w
        x = ' '.join(f'{t} v{i};' for i, t in enumerate(units))
        a = (f'{"float" if hfa[0] == "f" else "double"} v[{hfa[1:]}];') if hfa else f'uint32_t v[{n // 4}];'
    return (f'#if W64_LIFTED\ntypedef struct {{ {a} }} {nm};\n#else\ntypedef struct {{ {x} }} {nm};\n#endif\n'
            f'_Static_assert(sizeof({nm}) == {n}, "{nm}: the size of the value type");\n')

def inreg(it):   # passed or returned in one Windows register by its bits: 1, 2, 4 or 8 bytes
    return it[0] in 'sm' and it[1] in (1, 2, 4, 8)

class Gen:
    def __init__(self):
        self.shapes = {}; self.types = {}; self.dshapes = {}

    def sid(self, s):
        if s not in self.shapes:
            self.shapes[s] = len(self.shapes); sh = parse_shape(s)
            for it in [sh[0]] + sh[1]:
                if it[0] in 'sm': self.types[tname(it)] = tdef(it)
                if it[0] == '@': self.did(it[1])
        return self.shapes[s]

    def did(self, sh):
        key = fmt_shape(sh)
        if key not in self.dshapes:
            self.dshapes[key] = len(self.dshapes)
            for it in [sh[0]] + sh[1]:
                if it[0] in 'sm': self.types[tname(it)] = tdef(it)
        return self.dshapes[key]

    def caller(self, s):
        """static inline R call_N(const void *f, args): the engine's (or a plug-in's) function called with the
        Windows convention"""
        i = self.shapes[s]; ret, args = parse_shape(s); R = tname(ret)
        ps = ', '.join(['const void *f'] + [f'{tname(a)} a{j}' for j, a in enumerate(args)])
        conv = {j: f'(uint64_t)dpool_{self.dshapes[fmt_shape(a[1])]}(a{j})' for j, a in enumerate(args) if a[0] == '@'}
        av = [conv.get(j, f'a{j}') for j in range(len(args))]
        x = f'static inline {R} call_{i}({ps}) {{ /* {s} */\n#if W64_LIFTED\n'
        hidden = ret[0] in 'sm' and not inreg(ret)
        x += f'    uint64_t v[{len(args) + 1}]; int k = 0; uint64_t t;\n'
        if hidden: x += f'    {R} r; v[k++] = (uint64_t)(uintptr_t)&r;\n'
        for j, a in enumerate(args):
            if a[0] in 'i@': x += f'    v[k++] = {av[j]};\n'
            elif a[0] == 'f': x += f'    t = 0; memcpy(&t, &a{j}, 4); v[k++] = t;\n'
            elif a[0] == 'd': x += f'    memcpy(&t, &a{j}, 8); v[k++] = t;\n'
            elif inreg(a): x += f'    t = 0; memcpy(&t, &a{j}, sizeof a{j}); v[k++] = t;\n'
            else: x += f'    v[k++] = (uint64_t)(uintptr_t)&a{j};   /* over 8 bytes: by address, as Windows passes it */\n'
        x += '    uint64_t x = a64_call64((uint64_t)(uintptr_t)f, k, v); (void)x; (void)t;\n'
        if ret[0] == 'v': pass
        elif ret[0] == 'i': x += '    return x;\n'
        elif ret[0] == 'f': x += '    double d = a64_fault_x0(); float r; memcpy(&r, &d, 4); return r;\n'
        elif ret[0] == 'd': x += '    return a64_fault_x0();\n'
        elif hidden: x += '    return r;\n'
        else: x += f'    {R} r; memcpy(&r, &x, sizeof r); return r;\n'
        types = ', '.join(tname(a) for a in args) or 'void'
        x += f'#else\n    {"" if R == "void" else "return "}((WINAPI64 {R} (*)({types}))f)({", ".join(av)});\n#endif\n}}\n'
        return x

    def dpool(self, key, n):
        """a fixed pool of Windows-convention entries for one delegate shape: native code calls one, it calls the
        runtime's wrapper (Mac convention) it was bound to"""
        i = self.dshapes[key]; ret, args = parse_shape(key); R = tname(ret)
        ps = ', '.join(f'{tname(a)} a{j}' for j, a in enumerate(args)) or 'void'
        types = ', '.join(tname(a) for a in args) or 'void'; av = ', '.join(f'a{j}' for j in range(len(args)))
        x = f'/* delegate {key} */\nstatic const void *g_dp{i}[{n}];\n'
        x += f'#define DP{i}(k) static WINAPI64 {R} dp{i}_##k({ps}) {{ {"" if R == "void" else "return "}(({R} (*)({types}))g_dp{i}[k])({av}); }}\n'
        x += ' '.join(f'DP{i}({k})' for k in range(n)) + '\n'
        x += f'static const void *const dp{i}_tab[{n}] = {{' + ', '.join(f'(const void *)dp{i}_{k}' for k in range(n)) + '};\n'
        x += (f'static uint64_t dpool_{i}(uint64_t mac) {{ return dpool_take(g_dp{i}, dp{i}_tab, {n}, mac, {cstr(key)}); }}\n')
        return x

    def rpool(self, s, n):
        """a fixed pool of Mac entries for one shape: the runtime calls one, it calls the Windows function it was bound
        to with the Windows convention (call_N)"""
        i = self.shapes[s]; ret, args = parse_shape(s); R = tname(ret)
        ps = ', '.join(f'{tname(a)} a{j}' for j, a in enumerate(args)) or 'void'
        av = ', '.join([f'g_rp{i}[k]'] + [f'a{j}' for j in range(len(args))])
        x = f'/* Windows function {s} */\nstatic const void *g_rp{i}[{n}];\n'
        x += f'#define RP{i}(k) static {R} rp{i}_##k({ps}) {{ {"" if R == "void" else "return "}call_{i}({av}); }}\n'
        x += ' '.join(f'RP{i}({k})' for k in range(n)) + '\n'
        x += f'static const void *const rp{i}_tab[{n}] = {{' + ', '.join(f'(const void *)rp{i}_{k}' for k in range(n)) + '};\n'
        x += f'static uint64_t rpool_{i}(uint64_t win) {{ return dpool_take(g_rp{i}, rp{i}_tab, {n}, win, {cstr(s)}); }}\n'
        return x

def fp_c(g, dok, pool):
    """Marshal.GetFunctionPointerForDelegate / GetDelegateForFunctionPointer in the scripts (the runtime's hooks, Mono
    patch 09): by delegate type name, the Windows-convention entry for a Mac wrapper and the Mac entry for a Windows
    function; a pointer the scripts made here goes back to the Mac function it was bound to"""
    ents = [f'{{{cstr(tn)}, dpool_{d}, rpool_{g.shapes[s]}}}' for tn, (d, s) in sorted(dok.items())]
    pools = [f'{{g_dp{i}, dp{i}_tab}}' for i in g.dshapes.values()]
    return ('static const struct { const char *name; uint64_t (*out)(uint64_t); uint64_t (*in)(uint64_t); } fp_tab[] = {\n    '
            + ',\n    '.join(ents or ['{0, 0, 0}']) + '\n};\n'
            + 'static const struct { const void **slots; const void *const *tab; } dp_all[] = {' + ', '.join(pools or ['{0, 0}']) + '};\n'
            + f'#define FP_POOL {pool}\n' + r'''
static int fp_find(const char *type) {   /* the runtime joins nested types with '+', the census with '/' */
    char k[512]; size_t j = 0; for (; type[j] && j < sizeof k - 1; j++) k[j] = type[j] == '+' ? '/' : type[j]; k[j] = 0;
    int lo = 0, hi = (int)(sizeof fp_tab / sizeof *fp_tab) - 1; if (!fp_tab[0].name) return -1;
    while (lo <= hi) { int m = (lo + hi) / 2, c = strcmp(fp_tab[m].name, k); if (!c) return m; if (c < 0) lo = m + 1; else hi = m - 1; }
    return -1;
}
/* GetFunctionPointerForDelegate: the runtime's wrapper (Mac convention) becomes a Windows-convention entry, because a
   pointer the scripts make goes to the engine or a plug-in. A framework type is not here and stays as it is. */
const void *unity_ftnptr_to_native(const char *type, const void *mac) {
    int i = type && mac ? fp_find(type) : -1; if (i < 0) return mac;
    return (const void *)(uintptr_t)fp_tab[i].out((uint64_t)(uintptr_t)mac);
}
/* GetDelegateForFunctionPointer: a Windows function (Windows convention) becomes a Mac entry the runtime can call */
const void *unity_ftnptr_from_native(const char *type, const void *fn) {
    if (!fn) return fn;
    for (size_t p = 0; p < sizeof dp_all / sizeof *dp_all; p++)
        for (int k = 0; dp_all[p].tab && k < FP_POOL; k++) if (dp_all[p].tab[k] == fn && dp_all[p].slots[k]) return dp_all[p].slots[k];
    int i = type ? fp_find(type) : -1; if (i < 0) return fn;
    return (const void *)(uintptr_t)fp_tab[i].in((uint64_t)(uintptr_t)fn);
}
''')

THUNK_HEAD = r'''/* generated by tools/unity_gen.py - do not edit. The scripts' native edges (docs/UNITY.md 4.3-4.5): a thunk per
   internal call and per P/Invoke, each calling the engine's or a plug-in's function with the Windows convention, and
   pools of Windows-convention entries for delegates handed to native code. */
#include "w64.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#if W64_LIFTED
double a64_fault_x0(void);   /* xmm0 of the last call into the program (w64/a64entry.h) */
#endif
static void unity_stop(const char *what, const char *name) { fprintf(stderr, "unity: %s %s\n", what, name); _exit(70); }
/* a Windows function's last error, where the runtime's P/Invoke wrapper reads it. With SetLastError the wrapper saves
   errno on the Mac (mono_marshal_set_last_error), while the Windows class library the game ships compares
   Marshal.GetLastWin32Error() with Win32 codes (corefx FileSystem.Windows: File.Exists, Directory, FileStream go to
   kernel32 through these thunks), and DAISY's functions set the thread block's LastError: it is copied into errno
   when each Windows function returns. */
static inline void pi_lasterr(void) { errno = (int)*(volatile uint32_t *)(w64_teb() + 0x68); }
static pthread_mutex_t g_dpm = PTHREAD_MUTEX_INITIALIZER;
static uint64_t dpool_take(const void **slots, const void *const *tab, int n, uint64_t mac, const char *shape) {
    if (!mac) return 0;
    pthread_mutex_lock(&g_dpm); int k = 0;
    for (; k < n && slots[k] && slots[k] != (const void *)(uintptr_t)mac; k++) ;
    if (k < n && !slots[k]) slots[k] = (const void *)(uintptr_t)mac;
    pthread_mutex_unlock(&g_dpm);
    if (k == n) unity_stop("more live callbacks to native code than the pool holds, shape", shape);
    return (uint64_t)(uintptr_t)tab[k];
}
'''

def fmt_shape(sh):
    def it(x):
        if x[0] == 's': return f's{x[1]}:{x[2]}' + (f'~{x[3]}' if x[3] else '')
        if x[0] == 'm': return f'm{x[1]}'
        if x[0] == '@': return '@[' + (fmt_shape(x[1]) if x[1] else '?') + ']'
        return x[0]
    return it(sh[0]) + '(' + ''.join(it(a) for a in sh[1]) + ')'

def pkey(module, entry):
    m = module.replace('\\', '/').rsplit('/', 1)[-1].lower()
    if m.endswith('.dll'): m = m[:-4]
    return m + '!' + entry

def thunks_c(icalls, pinvokes, pool=64, delegates=()):
    """icalls: [(name, shape)], pinvokes: [(module, entry, shape)], delegates: [(type name, Invoke shape)] (the scripts'
    own delegate types, for Marshal's function pointers). Returns (C text, report)."""
    g = Gen(); rep = {'icalls': 0, 'icalls_undecidable': [], 'icall_conflicts': [], 'pinvokes': 0, 'pinvokes_undecidable': [], 'pinvoke_conflicts': [],
                      'delegate_types': 0, 'delegate_types_undecidable': [], 'delegate_type_conflicts': []}
    ic = {}
    for n, s in icalls:
        if n in ic and ic[n] != s: rep['icall_conflicts'].append(n); continue
        ic[n] = s
    pi = {}
    for mod, e, s in pinvokes:
        k = pkey(mod, e)
        if k in pi and pi[k] != s: rep['pinvoke_conflicts'].append(k); continue
        pi[k] = s
    ok = lambda s: s != '?' and decidable(parse_shape(s))
    for s in list(ic.values()) + list(pi.values()):
        if ok(s): g.sid(s)
    # a delegate type of the scripts: a Windows-convention pool for the pointers they hand out, a Mac pool for the
    # Windows pointers they turn into delegates (its shape takes no delegate itself: those are left to the runtime)
    dl = {}
    for tn, s in delegates:
        if tn in dl and dl[tn] != s: rep['delegate_type_conflicts'].append(tn); continue
        dl[tn] = s
    for tn in [t for t in rep['delegate_type_conflicts'] if t in dl]: del dl[tn]
    dok = {}
    for tn, s in sorted(dl.items()):
        if ok(s) and '@' not in s: g.sid(s); dok[tn] = (g.did(parse_shape(s)), s)
        else: rep['delegate_types_undecidable'].append(tn)
    rep['delegate_types'] = len(dok)
    out = [THUNK_HEAD, ''.join(g.types.values())]
    for key, i in g.dshapes.items(): out.append(g.dpool(key, pool))
    for s in g.shapes: out.append(g.caller(s))
    rshapes = sorted({s for _, s in dok.values()}, key=lambda s: g.shapes[s])
    # Windows functions turned into delegates are as many as the engine or Burst hands out of one shape (Burst: one per
    # compiled function), far more than the scripts' own callbacks; the pool stops the game by name when it runs out,
    # so it is sized for that. These entries are Mac code (no arm64 thunk each), so the size costs little.
    for s in rshapes: out.append(g.rpool(s, RPOOL))
    out.append(fp_c(g, dok, pool))
    # one entry per name: the runtime calls it with the Mac convention, it calls the bound engine function
    for kind, tab, slot in (('ic', ic, 'g_ic'), ('pi', pi, 'g_pi')):
        names = sorted(tab); out.append(f'static const void *{slot}[{max(1, len(names))}];\n')
        for s, i in g.shapes.items():
            ret, args = parse_shape(s); R = tname(ret)
            ps = ', '.join(f'{tname(a)} a{j}' for j, a in enumerate(args)) or 'void'
            av = ', '.join([f'{slot}[n]'] + [f'a{j}' for j in range(len(args))])
            if kind == 'pi' and R == 'void': body = f'call_{i}({av}); pi_lasterr();'
            elif kind == 'pi': body = f'{R} r_ = call_{i}({av}); pi_lasterr(); return r_;'
            else: body = f'{"" if R == "void" else "return "}call_{i}({av});'
            out.append(f'#define {kind.upper()}{i}(n) static {R} {kind}_##n({ps}) {{ {body} }}\n')
        lines, ents = [], []
        for n, nm in enumerate(names):
            s = tab[nm]
            if ok(s): lines.append(f'{kind.upper()}{g.shapes[s]}({n})'); ents.append(f'{{{cstr(nm)}, (const void *){kind}_{n}}}')
            else:
                lines.append(f'static void {kind}_{n}(void) {{ unity_stop("{"internal call" if kind == "ic" else "P/Invoke"} with a signature the build could not read:", {cstr(nm)}); }}')
                ents.append(f'{{{cstr(nm)}, (const void *){kind}_{n}}}')
                rep['icalls_undecidable' if kind == 'ic' else 'pinvokes_undecidable'].append(nm)
        out.append('\n'.join(lines) + '\n')
        out.append(f'static const struct {{ const char *name; const void *thunk; }} {kind}_tab[] = {{\n    ' + ',\n    '.join(ents or ['{0, 0}']) + '\n};\n')
        rep['icalls' if kind == 'ic' else 'pinvokes'] = len(names)
    out.append(r'''
static int find(const char *const *names, size_t stride, int n, const char *key) {
    int lo = 0, hi = n - 1;
    while (lo <= hi) { int m = (lo + hi) / 2; const char *x = *(const char *const *)((const char *)names + stride * m);
        int c = strcmp(x, key); if (!c) return m; if (c < 0) lo = m + 1; else hi = m - 1; }
    return -1;
}
/* the bridge's mono_add_internal_call: the engine's function goes into its name's slot, the thunk is what the runtime
   registers; 0 for a name the scripts do not declare */
const void *unity_icall_bind(const char *name, const void *engine_fn) {
    int n = (int)(sizeof ic_tab / sizeof *ic_tab); if (!ic_tab[0].name) return 0;
    int i = find(&ic_tab[0].name, sizeof *ic_tab, n, name); if (i < 0) return 0;
    g_ic[i] = engine_fn; return ic_tab[i].thunk;
}
/* the bridge's dl fallback: module (any case, with or without .dll) and entry point -> the thunk, bound to target */
const void *unity_pinvoke_bind(const char *module, const char *entry, const void *target) {
    char k[400]; const char *m = strrchr(module, '/'); m = m ? m + 1 : module; { const char *c = strrchr(m, '\\'); if (c) m = c + 1; }
    size_t j = 0; for (; m[j] && j < 200; j++) k[j] = (char)(m[j] >= 'A' && m[j] <= 'Z' ? m[j] + 32 : m[j]);
    k[j] = 0;   /* ended before the comparison: without it ".dll" was compared with whatever the stack held, and a
                   module named with .dll (kernel32.dll, as the class library names it) missed its thunks at random */
    if (j > 4 && !strcmp(k + j - 4, ".dll")) j -= 4;
    snprintf(k + j, sizeof k - j, "!%s", entry);
    int n = (int)(sizeof pi_tab / sizeof *pi_tab); if (!pi_tab[0].name) return 0;
    int i = find(&pi_tab[0].name, sizeof *pi_tab, n, k); if (i < 0) return 0;
    g_pi[i] = target; return pi_tab[i].thunk;
}
''')
    rep['shapes'] = len(g.shapes); rep['delegate_shapes'] = len(g.dshapes)
    return ''.join(out), rep

def delegates_from_boundary(b):
    """(type name, Invoke shape) of the scripts' own delegate types; none unless a script calls Marshal's
    function-pointer methods (nothing else hands the runtime's pointers across)"""
    if not b.get('marshal_function_pointer_users'): return []
    return [(x[1], x[2]) for x in b.get('_delegates', [])]

def from_boundary(b):
    import unity
    fw = lambda a: bool(unity.FRAMEWORK.match(a))
    icalls = [(x[1], x[2]) for x in b['_icalls'] if not fw(x[0])]
    # every P/Invoke, the framework's too: a Windows game ships the Windows class library (its mscorlib calls kernel32
    # and BCrypt directly: SetThreadErrorMode, BCryptGenRandom), and those reach DAISY's natives through the same thunks.
    # Internal calls of the framework stay out: the runtime registers its own.
    pinv = [(x[2], x[3], x[4]) for x in b['_pinvokes']]
    return icalls, pinv

# ---------------------------------------------------------------------------------------------------------------
# check-headers: the fork's own prototypes against what the bridge assumes

PROTO = re.compile(r'MONO_API\b[^;{]*?\b(mono_[a-z0-9_]+)\s*\(([^;{]*?)\)\s*;', re.S)

def check_headers(src, names):
    protos = {}
    for root, _, fs in os.walk(src):
        for f in fs:
            if f.endswith('.h'):
                try: t = open(os.path.join(root, f), errors='replace').read()
                except OSError: continue
                t = re.sub(r'/\*.*?\*/', ' ', t, flags=re.S)
                for m in PROTO.finditer(t): protos.setdefault(m.group(1), (m.group(0), os.path.relpath(os.path.join(root, f), src)))
    bad, missing = [], []
    for n in names:
        if n not in protos: missing.append(n); continue
        decl = protos[n][0]; params = protos[n][0][protos[n][0].index('(') + 1:protos[n][0].rindex(')')]
        ps = [p.strip() for p in params.split(',') if p.strip() and p.strip() != 'void']
        head = decl[:decl.index(n)]
        why = []
        if len(ps) > NARGS: why.append(f'{len(ps)} arguments (the bridge forwards {NARGS})')
        for p in ps + [head]:
            if re.search(r'\b(float|double)\b', p) and '*' not in p: why.append(f'floating point: {p.strip()}')
            if '...' in p: why.append('variadic')
        if why: bad.append((n, protos[n][1], why))
    return protos, bad, missing

# ---------------------------------------------------------------------------------------------------------------

def gen_all(game, outdir, managed=None):
    import unity
    r = unity.detect(game)
    if r.get('route') != 'aot': raise SystemExit(f'unity_gen: not an ahead-of-time Unity game: {r.get("why")}')
    folder = r['folder']; engine = os.path.join(folder, r['engine'])
    names = unity.mono_names(engine)
    legacy = r.get('runtime') == 'mbe' and r.get('flavour') == 'legacy'
    # the assemblies the game runs with: unity_aot.sh's (a legacy game's carry the 4.x library's P/Invokes, not 2.0's)
    b = unity.boundary(managed or os.path.join(folder, r['managed']), engine)
    icalls, pinv = from_boundary(b)
    os.makedirs(outdir, exist_ok=True)
    for fn, text in (('mono_bridge.c', bridge_c(names, legacy=legacy)),):
        open(os.path.join(outdir, fn + '.tmp'), 'w').write(text); os.replace(os.path.join(outdir, fn + '.tmp'), os.path.join(outdir, fn))
    t, rep = thunks_c(icalls, pinv, delegates=delegates_from_boundary(b))
    open(os.path.join(outdir, 'mono_thunks.c.tmp'), 'w').write(t); os.replace(os.path.join(outdir, 'mono_thunks.c.tmp'), os.path.join(outdir, 'mono_thunks.c'))
    rep.update(functions=len(names), unity=r['version'], managed=r['managed'])
    json.dump(rep, open(os.path.join(outdir, 'unity_gen.json'), 'w'), indent=1)
    return rep

def selftest():
    ok = [0, 0]
    def arm(name, cond, got=''):
        ok[0 if cond else 1] += 1; print(('ok    ' if cond else 'FAIL  ') + name + ('' if cond else f'   (got {str(got)[:600]!r})'))
    for s in ('v(ii)', 's12:ff~f3(is16:ff~f4)', 'd(s16:ifm64)', 'i(@[v(if)]i)', 'i(@[s8:f~f2(i)])'):
        arm(f'shape {s} reads back unchanged', fmt_shape(parse_shape(s)) == s, fmt_shape(parse_shape(s)))
    arm('a struct with floats whose size is not a multiple of 4 is undecidable', not decidable(parse_shape('v(s6:f)')))
    arm('a delegate whose signature is unknown is undecidable', not decidable(parse_shape('v(@[?])')))
    # synthetic census: one of every shape kind, two names in conflict, one undecidable
    icalls = [('UnityEngine.A::Plain', 'v(ii)'), ('UnityEngine.A::Fl', 'f(if)'), ('UnityEngine.A::Dbl', 'd(d)'),
              ('UnityEngine.A::Vec', 's12:ff~f3(is16:ff~f4)'), ('UnityEngine.A::Mixed', 'd(s16:ifm64)'), ('UnityEngine.A::V2', 's8:f~f2(s8:f~f2)'),
              ('UnityEngine.A::Bytes', 's3:i(s3:i)'), ('UnityEngine.A::Ret16i', 's16:ii(i)'), ('UnityEngine.A::Many', 'i(iiiiiiiiiffd)'),
              ('UnityEngine.A::Bad', '?'), ('UnityEngine.A::Dup', 'v(i)'), ('UnityEngine.A::Dup', 'v(ii)')]
    pinv = [('Steam_API64.dll', 'SteamAPI_Init', 'i()'), ('lib_burst_generated', 'burst.initialize', 'v(@[i(i)])'),
            ('fmod', 'FMOD_System_SetCallback', 'i(i@[i(iiiii)]u)'.replace('u', 'i')), ('x', 'y', 'v(@[?])')]
    dels = [('Game.Native/Callback', 'i(ii)'), ('Game.Log', 'v(ii)'), ('Game.Nested', 'v(@[v()])'), ('Game.Dup', 'v()'), ('Game.Dup', 'i()'), ('Game.Unknown', '?')]
    t, rep = thunks_c(icalls, pinv, delegates=dels)
    arm('script delegate types: decidable ones get an entry, one taking a delegate or unreadable is named, a name with two shapes is dropped',
        rep['delegate_types'] == 2 and rep['delegate_types_undecidable'] == ['Game.Nested', 'Game.Unknown'] and rep['delegate_type_conflicts'] == ['Game.Dup'], rep)
    fp = re.findall(r'^    \{"([^"]+)", dpool_', t, re.M)
    arm('the delegate type table is sorted (it is searched by halves)', fp == sorted(fp) and len(fp) == 2, fp)
    arm('a name declared twice with different shapes is reported, not guessed', rep['icall_conflicts'] == ['UnityEngine.A::Dup'], rep['icall_conflicts'])
    arm('undecidable internal calls and P/Invokes get a stop-by-name entry', rep['icalls_undecidable'] == ['UnityEngine.A::Bad'] and rep['pinvokes_undecidable'] == ['x!y'], rep)
    arm('P/Invoke keys are module (lower case, no .dll) + entry point', '"steam_api64!SteamAPI_Init"' in t, '')
    names = ['mono_add_internal_call', 'mono_jit_init_version', 'mono_dl_fallback_register', 'mono_dl_fallback_unregister', 'mono_set_find_plugin_callback',
             'mono_unity_set_vprintf_func', 'mono_unity_install_unitytls_interface', 'mono_set_dirs', 'mono_set_assemblies_path_null_separated',
             'mono_stack_walk', 'mono_unity_domain_mempool_chunk_foreach', 'mono_trace_set_log_handler', 'mono_unity_liveness_allocate_struct',
             'mono_domain_get', 'mono_runtime_invoke', 'mono_image_open_from_data_with_name']
    eng = None
    for cand in sys.argv[2:]:
        if os.path.isfile(cand): eng = cand
    if eng: names = sorted(set(names) | set(names_from(eng)))
    b = bridge_c(names)
    nW = len(re.findall(r'^W64\(mono_bridge, ', b, re.M))
    arm(f'the bridge has one W64 entry per name ({len(names)})', nW == len(names), nW)
    arm('mono_jit_init_version sets full AOT (no interpreter) before init', b.index('m(3, 0') < b.index('uint64_t r = f_(a0', b.index('W64(mono_bridge, mono_jit_init_version')), '')
    arm('... and on the legacy runtime, which has only mono_jit_set_aot_only, sets that before init', b.index('mono_jit_set_aot_only"))) m(1, 0') < b.index('uint64_t r = f_(a0', b.index('W64(mono_bridge, mono_jit_init_version')), '')
    arm('mono_set_dirs translates both path arguments', 'a0 = wpath(a0);\n    a1 = wpath(a1);' in b[b.index('mono_set_dirs, '):], '')
    # a legacy engine (Unity 5.6) on MBE: the nine functions MBE lacks and the ones whose arguments changed
    lnames = sorted(set(names) | set(LEGACY) | {'mono_runtime_invoke'})
    lb = bridge_c(lnames, legacy=True)
    missing9 = ('mono_loader_error_prepare_exception', 'mono_loader_get_last_error', 'mono_set_commandline_arguments', 'mono_unity_liveness_calculation_begin',
                'mono_unity_liveness_calculation_end', 'mono_unity_liveness_start_gc_world', 'mono_unity_liveness_stop_gc_world', 'mono_unity_seh_handler',
                'mono_unity_set_unhandled_exception_handler')
    def entry(src, nm): i = src.index(f'W64(mono_bridge, {nm}, '); return src[i:src.index('\n}\n', i)]
    arm('legacy: none of the nine functions MBE lacks looks itself up in the runtime',
        all(f'REAL({n})' not in entry(lb, n) and f'rt("{n}")' not in entry(lb, n) for n in missing9), [n for n in missing9 if f'REAL({n})' in entry(lb, n)])
    arm('legacy: mono_jit_init_version asks MBE for its own runtime version, the 2.0 one never reaches it',
        'a1 = (uint64_t)(uintptr_t)"v4.0.30319";' in entry(lb, 'mono_jit_init_version') and 'v4.0.30319' not in entry(b, 'mono_jit_init_version'), '')
    arm('legacy: array lengths are cut to the 32 bits the engine passed', '(uint32_t)a2' in entry(lb, 'mono_array_new') and '(uint32_t)a1' in entry(lb, 'mono_array_new_specific'), '')
    arm('legacy: the liveness struct gets the engine callback wrapped and a Mac realloc as the fifth argument',
        'keep(a2), a3, (uint64_t)(uintptr_t)lv_realloc' in entry(lb, 'mono_unity_liveness_allocate_struct') and 'a4 = keep(a4)' not in entry(lb, 'mono_unity_liveness_allocate_struct'), '')
    arm('the MBE engine keeps its own five-argument liveness struct (no legacy adapter without legacy)', 'a4 = keep(a4);' in entry(b, 'mono_unity_liveness_allocate_struct'), '')
    # compile both, for both arches, and make the arm64 entry points the way daisy64.py does
    T = tempfile.mkdtemp(prefix='unity-gen-')
    try:
        open(f'{T}/mono_bridge.c', 'w').write(b); open(f'{T}/mono_thunks.c', 'w').write(t)
        open(f'{T}/mono_bridge_legacy.c', 'w').write(lb)
        inc = ['-I', H + '/w64']
        shutil.copy(H + '/runtime/arm64/x86cpu.h', f'{T}/x86cpu.h')
        for arch in ('x86_64', 'arm64'):
            for f in ('mono_bridge.c', 'mono_thunks.c', 'mono_bridge_legacy.c'):
                r = subprocess.run(['clang', '-fsyntax-only', '-arch', arch, '-Wno-everything', '-Werror=implicit-function-declaration', '-Werror=incompatible-pointer-types'] + inc + ['-I', T, f'{T}/{f}'], capture_output=True, text=True)
                arm(f'{f} compiles for {arch}', r.returncode == 0, (r.stderr or r.stdout)[:600])
        for f, want in (('mono_bridge.c', nW + len(re.findall(r'^static WINAPI64 ', TLS_C, re.M))), ('mono_thunks.c', None)):
            r = subprocess.run([sys.executable, '-I', '-B', H + '/tools/a64thunks.py', f'{T}/{f}', f'{T}/{f}.a64.c', '-I', T] + inc, capture_output=True, text=True)
            m = re.search(r': (\d+) thunks', r.stdout); n = int(m.group(1)) if m else -1
            if want is None: want = len(re.findall(r'static WINAPI64 ', t.split('#define DP')[0])) + sum(64 for _ in re.finditer(r'^#define DP\d+\(k\)', t, re.M))
            arm(f'a64thunks makes every arm64 entry of {f} ({want})', r.returncode == 0 and n == want, r.stdout + r.stderr)
            r = subprocess.run(['clang', '-fsyntax-only', '-arch', 'arm64', '-Wno-everything'] + inc + ['-I', T, f'{T}/{f}.a64.c'], capture_output=True, text=True)
            arm(f'{f} with its arm64 entries compiles', r.returncode == 0, (r.stderr or r.stdout)[:600])
    finally:
        shutil.rmtree(T, ignore_errors=True)
    print(f'unity_gen.py selftest: {ok[0]} ok, {ok[1]} failed')
    return ok[1] == 0

def main(a):
    if not a or a[0] in ('-h', '--help'): print(__doc__); return 0
    if a[0] == '--selftest': return 0 if selftest() else 1
    if a[0] == 'all' and len(a) in (3, 4):   # [<managed>: the assemblies unity_aot.sh made, when they differ from the game's]
        rep = gen_all(a[1], a[2], a[3] if len(a) == 4 else None)
        print(json.dumps({k: (v if not isinstance(v, list) else len(v)) for k, v in rep.items()}))
        return 0
    if a[0] == 'bridge' and len(a) == 3:
        open(a[2], 'w').write(bridge_c(names_from(a[1]))); return 0
    if a[0] == 'thunks' and len(a) == 3:
        b = json.load(open(a[1])); icalls, pinv = from_boundary(b)
        t, rep = thunks_c(icalls, pinv, delegates=delegates_from_boundary(b)); open(a[2], 'w').write(t)
        print(json.dumps({k: (v if not isinstance(v, list) else len(v)) for k, v in rep.items()})); return 0
    if a[0] == 'check-headers' and len(a) == 3:
        names = names_from(a[2]); protos, bad, missing = check_headers(a[1], names)
        print(f'{len(names)} functions, {len(names) - len(missing)} with a MONO_API prototype in the fork, {len(missing)} without')
        for n, f, why in bad: print(f'NOT FORWARDABLE {n} ({f}): {"; ".join(why)}')
        for n in missing: print(f'no prototype: {n}')
        for n in sorted(UNSURE & set(names)):
            if n in protos: print(f'check positions: {n}: {" ".join(protos[n][0].split())}')
        return 1 if bad else 0
    print(__doc__); return 1

if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
