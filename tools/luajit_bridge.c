/* The LuaJIT bridge (tools/codegen.py, docs/CODEGEN.md): a Windows game's lua51.dll answered
   by the Mac build of LuaJIT 2.1 with its JIT compiled out (LUAJIT_DISABLE_JIT): Lua runs in LuaJIT's own interpreter,
   compiled native for the Mac. The game's calls arrive here with the Windows convention (a W64 native per export,
   registered under the DLL's own name by the generated part below); each goes to the Mac function of the same name.

   What crosses differently:
   - lua_CFunction: the game's C functions are its rewritten code. Each one the game hands over gets a Mac-callable
     stand-in from a fixed pool (4096); the stand-in runs the game's function inside a protected call, so a Lua error it
     raises through a bridged call (luaL_error, luaL_check*) lands back here: the call level into the game's code is
     put back, and the error goes on from a Mac frame. A function the Mac side hands back (lua_tocfunction) is the game's
     own again.
   - readers, writers, allocators, hooks: stand-ins of their own shapes (readers and writers for the one call).
   - printf-like formats (lua_pushfstring, luaL_error): read from the Windows variadic list here, by Lua's own
     conversions (%s %d %f %p %c %%).
   - lua_yield from a C function: the Mac yield happens in the stand-in, after the game's function returned.
   - the Mac LuaJIT's file, environment and library calls (io.open, dofile, require, os.getenv, package.loadlib) come
     back here (daisy_lj_*: the build renames them in LuaJIT's sources), so Windows paths and the game's own C modules
     (its other rewritten DLLs) work as they did. os.execute and io.popen stop by name.
   This file is copied into a game's build only when tools/daisy64.py takes the swap route; it is not part of w64/. */
#include "w64.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mach-o/dyld.h>

typedef __builtin_ms_va_list lj_mva;
#if W64_LIFTED
#define LJ_ARG(a, T) __builtin_ms_va_arg(a, T)       /* a64.h: the program's variadic words on its own stack */
#else
#define LJ_ARG(a, T) __builtin_va_arg(a, T)          /* x86-64: clang reads a Windows va_list with the plain builtin */
#endif
int w64_hpath(const char *w, char *o, int n);
const char *w64_pgetenv(const char *);
void *w64_module(const char *name);
void *w64_proc(void *h, const char *fn);

static __attribute__((noreturn)) void lj_stop(const char *why, const char *what) {
    fprintf(stderr, "w64: LuaJIT bridge: %s: %s\n", why, what ? what : "?"); fflush(0); _exit(79);
}
/* the Mac LuaJIT, from the app's Frameworks */
static void *lj_lib(void) {
    static void *h;
    if (h) return h;
    char exe[1024]; uint32_t n = sizeof exe;
    if (_NSGetExecutablePath(exe, &n)) lj_stop("cannot find the program's own path", "");
    char *s = strrchr(exe, '/'); if (s) *s = 0;
    char p[1200]; snprintf(p, sizeof p, "%s/../Frameworks/libluajit-daisy.dylib", exe);
    h = dlopen(p, RTLD_NOW | RTLD_LOCAL);
    if (!h) lj_stop("the Mac LuaJIT did not load", dlerror());
    return h;
}
static void *mac(const char *name) {
    void *f = dlsym(lj_lib(), name);
    if (!f) lj_stop("the Mac LuaJIT has no function of this name", name);
    return f;
}
/* the Mac function, looked up once per call site (a Lua game makes millions of these calls; dlsym each time cost a hash
   lookup per call) */
#define LJ_ONCE(name) ({ static void *f_; void *g_ = __atomic_load_n(&f_, __ATOMIC_RELAXED); \
                         if (!g_) { g_ = mac(name); __atomic_store_n(&f_, g_, __ATOMIC_RELAXED); } g_; })
#define M(ret, name, ...) ((ret (*)(__VA_ARGS__))LJ_ONCE(#name))
#define LJ_UPVALUE(i) (-10002 - (i))           /* lua_upvalueindex in Lua 5.1 / LuaJIT */
#define LJ_MULTRET (-1)

/* ---------------------------------------------------------------- calling the game's code */
#if W64_LIFTED
void *a64_level_mark(void);
void a64_level_restore(void *mark, const cpu_t *save);
#endif
typedef WINAPI64 int (*g_cfn)(void *);
typedef WINAPI64 const char *(*g_reader)(void *, void *, uint64_t *);
typedef WINAPI64 int (*g_writer)(void *, const void *, uint64_t, void *);
typedef WINAPI64 void *(*g_alloc)(void *, void *, uint64_t, uint64_t);
typedef WINAPI64 void (*g_hook)(void *, void *);

/* lua_CFunction: the pool of Mac stand-ins, found again by the game's pointer */
#define CF_N 4096
static const void *cf_guest[CF_N];
static int cf_used;
static pthread_mutex_t cf_mu = PTHREAD_MUTEX_INITIALIZER;
static __thread int t_yield = -1;               /* lua_yield asked for by the game's function: its result count */
static __thread int t_cfk = -1;                 /* the pool entry cf_run hands to the closure it calls */
static int cf_tramp(void *L) {
    int k = t_cfk; t_cfk = -1;                  /* read before anything can call another stand-in */
    if (k < 0) lj_stop("a C function stand-in ran without its entry", "cf_tramp");
    w64_thread_attach();
    return (int)GCALL(int, (g_cfn)cf_guest[k], 1, L);
}
/* the upvalues of the running C closure: an upvalue index past the last one reads as LUA_TNONE (-1) */
static int cf_nup(void *L) {
    int n = 0;
    while (n < 255 && M(int, lua_type, void *, int)(L, LJ_UPVALUE(n + 1)) != -1) n++;
    return n;
}
static int cf_run(int k, void *L) {
    /* the game's function under a protected call: an error it raises (through a bridged call) lands in this pcall.
       It runs as a closure with this stand-in's own upvalues, in order, so lua_upvalueindex(i) reads what the game
       put there (lua_pushcclosure with n, luaL_openlib with nup); what it writes to them (lua_replace on an upvalue
       index) is copied back afterwards, so the stand-in keeps it for the next call. */
#if W64_LIFTED
    void *mark = a64_level_mark(); cpu_t save = *a64_cpu();
#endif
    int nup = cf_nup(L);
    for (int i = 1; i <= nup; i++) M(void, lua_pushvalue, void *, int)(L, LJ_UPVALUE(i));
    M(void, lua_pushcclosure, void *, void *, int)(L, (void *)cf_tramp, nup);
    M(void, lua_pushvalue, void *, int)(L, -1);
    M(void, lua_insert, void *, int)(L, 1);    /* [closure kept] [arguments...] [closure] */
    M(void, lua_insert, void *, int)(L, 2);    /* [closure kept] [closure to call] [arguments...] */
    t_cfk = k;
    int st = M(int, lua_pcall, void *, int, int, int)(L, M(int, lua_gettop, void *)(L) - 2, LJ_MULTRET, 0);
    t_cfk = -1;
    for (int i = 1; i <= nup; i++) {
        if (!M(const char *, lua_getupvalue, void *, int, int)(L, 1, i)) break;
        M(void, lua_replace, void *, int)(L, LJ_UPVALUE(i));
    }
    M(void, lua_remove, void *, int)(L, 1);
    if (st) {
#if W64_LIFTED
        a64_level_restore(mark, &save);         /* the levels the error jumped over are gone */
#endif
        t_yield = -1;
        return M(int, lua_error, void *)(L);    /* the error goes on from here, a Mac frame */
    }
    int y = t_yield; t_yield = -1;
    if (y >= 0) return M(int, lua_yield, void *, int)(L, y);
    return M(int, lua_gettop, void *)(L);
}
#define CF(k) static int cf_##k(void *L) { return cf_run(0x##k, L); }
#define CF16(p) CF(p##0) CF(p##1) CF(p##2) CF(p##3) CF(p##4) CF(p##5) CF(p##6) CF(p##7) CF(p##8) CF(p##9) CF(p##a) CF(p##b) CF(p##c) CF(p##d) CF(p##e) CF(p##f)
#define CF256(p) CF16(p##0) CF16(p##1) CF16(p##2) CF16(p##3) CF16(p##4) CF16(p##5) CF16(p##6) CF16(p##7) CF16(p##8) CF16(p##9) CF16(p##a) CF16(p##b) CF16(p##c) CF16(p##d) CF16(p##e) CF16(p##f)
CF256(0) CF256(1) CF256(2) CF256(3) CF256(4) CF256(5) CF256(6) CF256(7) CF256(8) CF256(9) CF256(a) CF256(b) CF256(c) CF256(d) CF256(e) CF256(f)
#define CE(k) cf_##k,
#define CE16(p) CE(p##0) CE(p##1) CE(p##2) CE(p##3) CE(p##4) CE(p##5) CE(p##6) CE(p##7) CE(p##8) CE(p##9) CE(p##a) CE(p##b) CE(p##c) CE(p##d) CE(p##e) CE(p##f)
#define CE256(p) CE16(p##0) CE16(p##1) CE16(p##2) CE16(p##3) CE16(p##4) CE16(p##5) CE16(p##6) CE16(p##7) CE16(p##8) CE16(p##9) CE16(p##a) CE16(p##b) CE16(p##c) CE16(p##d) CE16(p##e) CE16(p##f)
typedef int (*m_cfn)(void *);
static const m_cfn cf_tab[CF_N] = {CE256(0) CE256(1) CE256(2) CE256(3) CE256(4) CE256(5) CE256(6) CE256(7) CE256(8) CE256(9) CE256(a) CE256(b) CE256(c) CE256(d) CE256(e) CE256(f)};
static void *cf_wrap(const void *g) {
    if (!g) return 0;
    pthread_mutex_lock(&cf_mu);
    int k = 0;
    for (; k < cf_used && cf_guest[k] != g; k++) ;
    if (k == cf_used) {
        if (cf_used == CF_N) { pthread_mutex_unlock(&cf_mu); lj_stop("more C functions handed to Lua than the bridge's pool holds", "4096"); }
        cf_guest[cf_used++] = g;
    }
    pthread_mutex_unlock(&cf_mu);
    return (void *)cf_tab[k];
}
static void *cf_unwrap(const void *m) {
    for (int k = 0; k < CF_N; k++) if ((const void *)cf_tab[k] == m) return (void *)cf_guest[k];
    return 0;   /* one of LuaJIT's own C functions: the game gets no pointer to call it with */
}

/* readers and writers: for the one call that takes them */
static __thread const void *t_reader, *t_writer;
static const char *rd_stand(void *L, void *d, uint64_t *sz) { return GCALL(const char *, (g_reader)t_reader, 3, L, d, sz); }
static int wr_stand(void *L, const void *p, uint64_t sz, void *ud) { return GCALL(int, (g_writer)t_writer, 4, L, p, sz, ud); }
/* allocators and hooks the Mac side keeps: small pools */
static const void *al_guest[8], *hk_guest[8];
static void *al_run(int k, void *ud, void *p, uint64_t o, uint64_t n) { return GCALL(void *, (g_alloc)al_guest[k], 4, ud, p, o, n); }
static void hk_run(int k, void *L, void *ar) { GCALL(int, (g_hook)hk_guest[k], 2, L, ar); }
#define AL(k) static void *al_##k(void *ud, void *p, uint64_t o, uint64_t n) { return al_run(k, ud, p, o, n); }
#define HK(k) static void hk_##k(void *L, void *ar) { hk_run(k, L, ar); }
AL(0) AL(1) AL(2) AL(3) AL(4) AL(5) AL(6) AL(7) HK(0) HK(1) HK(2) HK(3) HK(4) HK(5) HK(6) HK(7)
static void *const al_tab[8] = {al_0, al_1, al_2, al_3, al_4, al_5, al_6, al_7};
static void *const hk_tab[8] = {hk_0, hk_1, hk_2, hk_3, hk_4, hk_5, hk_6, hk_7};
static void *pool8(const void **guest, void *const *tab, const void *g, const char *what) {
    if (!g) return 0;
    for (int k = 0; k < 8; k++) if (guest[k] == g) return tab[k];
    for (int k = 0; k < 8; k++) if (!guest[k]) { guest[k] = g; return tab[k]; }
    lj_stop("more of these handed to Lua than the bridge holds", what);
}
static void *unpool8(const void **guest, void *const *tab, const void *m) {
    for (int k = 0; k < 8; k++) if (tab[k] == m) return (void *)guest[k];
    return 0;
}

/* ---------------------------------------------------------------- Lua's own formats, from a Windows variadic list */
static void lj_vfmt(char *o, size_t n, const char *f, lj_mva a) {
    size_t k = 0;
    #define PUT(s) do { const char *s_ = (s); while (*s_ && k + 1 < n) o[k++] = *s_++; } while (0)
    for (; f && *f && k + 1 < n; f++) {
        if (*f != '%') { o[k++] = *f; continue; }
        char t[64];
        switch (*++f) {
        case 's': { const char *s = LJ_ARG(a, const char *); PUT(s ? s : "(null)"); break; }
        case 'd': snprintf(t, sizeof t, "%d", LJ_ARG(a, int)); PUT(t); break;
        case 'c': t[0] = (char)LJ_ARG(a, int); t[1] = 0; PUT(t); break;
        case 'f': snprintf(t, sizeof t, "%.14g", LJ_ARG(a, double)); PUT(t); break;
        case 'p': snprintf(t, sizeof t, "%p", LJ_ARG(a, void *)); PUT(t); break;
        case '%': PUT("%"); break;
        case 0: f--; break;
        default: t[0] = '%'; t[1] = *f; t[2] = 0; PUT(t); break;   /* Lua keeps an unknown one as it is */
        }
    }
    o[k] = 0;
    #undef PUT
}

/* ---------------------------------------------------------------- the special functions */
static WINAPI64 void *w_lj_lua_newstate(const void *f, void *ud) { return M(void *, lua_newstate, void *, void *)(pool8(al_guest, al_tab, f, "allocators"), ud); }
static WINAPI64 void *w_lj_lua_atpanic(void *L, const void *f) {
    void *old = M(void *, lua_atpanic, void *, void *)(L, cf_wrap(f));
    return cf_unwrap(old);
}
static WINAPI64 void *w_lj_lua_tocfunction(void *L, int i) { return cf_unwrap(M(void *, lua_tocfunction, void *, int)(L, i)); }
static WINAPI64 void w_lj_lua_pushcclosure(void *L, const void *f, int n) { M(void, lua_pushcclosure, void *, void *, int)(L, cf_wrap(f), n); }
static WINAPI64 int w_lj_lua_cpcall(void *L, const void *f, void *ud) { return M(int, lua_cpcall, void *, void *, void *)(L, cf_wrap(f), ud); }
static WINAPI64 int w_lj_lua_load(void *L, const void *rd, void *dt, const char *name) {
    const void *o = t_reader; t_reader = rd;
    int r = M(int, lua_load, void *, void *, void *, const char *)(L, (void *)rd_stand, dt, name);
    t_reader = o; return r;
}
static WINAPI64 int w_lj_lua_loadx(void *L, const void *rd, void *dt, const char *name, const char *mode) {
    const void *o = t_reader; t_reader = rd;
    int r = M(int, lua_loadx, void *, void *, void *, const char *, const char *)(L, (void *)rd_stand, dt, name, mode);
    t_reader = o; return r;
}
static WINAPI64 int w_lj_lua_dump(void *L, const void *wr, void *dt) {
    const void *o = t_writer; t_writer = wr;
    int r = M(int, lua_dump, void *, void *, void *)(L, (void *)wr_stand, dt);
    t_writer = o; return r;
}
static WINAPI64 int w_lj_lua_yield(void *L, int n) { (void)L; t_yield = n; return n; }   /* the stand-in yields (cf_run) */
static WINAPI64 const char *w_lj_lua_pushvfstring(void *L, const char *f, lj_mva a) {
    char b[4096]; lj_vfmt(b, sizeof b, f, a);
    return M(const char *, lua_pushstring, void *, const char *)(L, b);
}
static WINAPI64 const char *w_lj_lua_pushfstring(void *L, const char *f, ...) {
    lj_mva a; __builtin_ms_va_start(a, f); char b[4096]; lj_vfmt(b, sizeof b, f, a); __builtin_ms_va_end(a);
    M(void, lua_pushstring, void *, const char *)(L, b);
    return M(const char *, lua_tolstring, void *, int, uint64_t *)(L, -1, 0);
}
static WINAPI64 int w_lj_luaL_error(void *L, const char *f, ...) {
    lj_mva a; __builtin_ms_va_start(a, f); char b[4096]; lj_vfmt(b, sizeof b, f, a); __builtin_ms_va_end(a);
    return M(int, luaL_error, void *, const char *, ...)(L, "%s", b);   /* raises: the game's stand-in catches it */
}
static void *g_mac_alloc;
static WINAPI64 void *w_lj_default_alloc(void *ud, void *p, uint64_t o, uint64_t n) { return ((void *(*)(void *, void *, uint64_t, uint64_t))g_mac_alloc)(ud, p, o, n); }
static WINAPI64 void *w_lj_lua_getallocf(void *L, void **ud) {
    void *f = M(void *, lua_getallocf, void *, void **)(L, ud);
    void *g = unpool8(al_guest, al_tab, f);
    if (g) return g;
    g_mac_alloc = f; return (void *)w_lj_default_alloc;   /* LuaJIT's own allocator, callable with the Windows convention */
}
static WINAPI64 void w_lj_lua_setallocf(void *L, const void *f, void *ud) { M(void, lua_setallocf, void *, void *, void *)(L, pool8(al_guest, al_tab, f, "allocators"), ud); }
static WINAPI64 int w_lj_lua_sethook(void *L, const void *f, int mask, int count) { return M(int, lua_sethook, void *, void *, int, int)(L, pool8(hk_guest, hk_tab, f, "hooks"), mask, count); }
static WINAPI64 void *w_lj_lua_gethook(void *L) { return unpool8(hk_guest, hk_tab, M(void *, lua_gethook, void *)(L)); }
/* luaL_Reg arrays: {name, function} until a null name; the functions become stand-ins for the call */
typedef struct { const char *name; void *fn; } lj_reg;
static lj_reg *reg_copy(const lj_reg *r) {
    int n = 0; while (r && r[n].name) n++;
    lj_reg *c = calloc((size_t)n + 1, sizeof *c);
    if (!c) lj_stop("no memory", "luaL_Reg");
    for (int k = 0; k < n; k++) { c[k].name = r[k].name; c[k].fn = cf_wrap(r[k].fn); }
    return c;
}
static WINAPI64 void w_lj_luaL_register(void *L, const char *lib, const lj_reg *r) { lj_reg *c = reg_copy(r); M(void, luaL_register, void *, const char *, const lj_reg *)(L, lib, c); free(c); }
static WINAPI64 void w_lj_luaL_openlib(void *L, const char *lib, const lj_reg *r, int nup) { lj_reg *c = reg_copy(r); M(void, luaL_openlib, void *, const char *, const lj_reg *, int)(L, lib, c, nup); free(c); }
static WINAPI64 void w_lj_luaL_setfuncs(void *L, const lj_reg *r, int nup) { lj_reg *c = reg_copy(r); M(void, luaL_setfuncs, void *, const lj_reg *, int)(L, c, nup); free(c); }
/* file names: the Mac LuaJIT opens them through daisy_lj_fopen below, which reads Windows paths */
static WINAPI64 int w_lj_luaL_loadfile(void *L, const char *f) { return M(int, luaL_loadfile, void *, const char *)(L, f); }
static WINAPI64 int w_lj_luaL_loadfilex(void *L, const char *f, const char *mode) { return M(int, luaL_loadfilex, void *, const char *, const char *)(L, f, mode); }
static WINAPI64 void w_lj_luaJIT_profile_start(void *L, const char *m, const void *cb, void *d) { (void)L; (void)m; (void)cb; (void)d; lj_stop("LuaJIT's profiler (its callback runs on a timer) is not carried", "luaJIT_profile_start"); }
static WINAPI64 void w_lj_luaJIT_profile_stop(void *L) { (void)L; }
static WINAPI64 const char *w_lj_luaJIT_profile_dumpstack(void *L, const char *f, int d, uint64_t *n) { return M(const char *, luaJIT_profile_dumpstack, void *, const char *, int, uint64_t *)(L, f, d, n); }

/* ---------------------------------------------------------------- the Mac LuaJIT's own calls (tools/codegen.py DAISY_LJ_H) */
static const char *lj_path(const char *p, char *b, int n) {
    if (!p) return p;
    int win = strchr(p, '\\') || (p[0] && p[1] == ':');
    if (!win) return p;
    return w64_hpath(p, b, n) ? b : p;
}
#define LJX __attribute__((used, visibility("default")))
LJX FILE *daisy_lj_fopen(const char *p, const char *m) { char b[1100]; return fopen(lj_path(p, b, sizeof b), m); }
LJX FILE *daisy_lj_freopen(const char *p, const char *m, FILE *f) { char b[1100]; return freopen(lj_path(p, b, sizeof b), m, f); }
LJX int daisy_lj_remove(const char *p) { char b[1100]; return remove(lj_path(p, b, sizeof b)); }
LJX int daisy_lj_rename(const char *a, const char *z) { char b[1100], c[1100]; return rename(lj_path(a, b, sizeof b), lj_path(z, c, sizeof c)); }
LJX char *daisy_lj_getenv(const char *n) { return (char *)w64_pgetenv(n); }   /* the program's environment, as Windows shows it */
LJX int daisy_lj_system(const char *cmd) {
    fprintf(stderr, "w64: LuaJIT: os.execute(\"%s\"): a Windows command from the game's Lua is not run\n", cmd ? cmd : "");
    return cmd ? -1 : 0;                                   /* os.execute() with no command: "no shell" */
}
LJX FILE *daisy_lj_popen(const char *cmd, const char *m) { (void)m; fprintf(stderr, "w64: LuaJIT: io.popen(\"%s\"): a Windows command from the game's Lua is not run\n", cmd ? cmd : ""); return 0; }
/* package.loadlib / require of a C module: the game's own DLL, rewritten with it; its luaopen_* is a stand-in */
static __thread char lj_dlerr[300];
LJX void *daisy_lj_dlopen(const char *p, int mode) {
    (void)mode;
    const char *b = p; for (const char *q = p; q && *q; q++) if (*q == '/' || *q == '\\') b = q + 1;
    void *h = p ? w64_module(b) : 0;
    if (!h) snprintf(lj_dlerr, sizeof lj_dlerr, "%s: not a library of this program (only its own rewritten DLLs load)", p ? p : "?");
    return h;
}
LJX void *daisy_lj_dlsym(void *h, const char *n) {
    void *g = w64_proc(h, n);
    if (!g) { snprintf(lj_dlerr, sizeof lj_dlerr, "%s: no such export", n); return 0; }
    return cf_wrap(g);
}
LJX int daisy_lj_dlclose(void *h) { (void)h; return 0; }
LJX char *daisy_lj_dlerror(void) { return lj_dlerr[0] ? lj_dlerr : 0; }
