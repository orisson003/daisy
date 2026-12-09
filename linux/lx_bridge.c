/* Calls from a lifted Linux program into the Mac's own libraries (docs/LINUX.md section 6).

   A bridged library (tools/elf2mac.py BRIDGES: libSDL2-2.0.so.0, libGL.so.1, libEGL.so.1, libvulkan.so.1,
   libasound.so.2, libpulse-simple.so.0, libpulse.so.0) is a generated stub of the same soname: ld.so loads it like
   any library, the program binds to it, and each of its functions is `mov eax, LX_BRIDGE_NR + id; syscall; ret`.
   lx_syscall sends that here with every register in cpu_t. The function's argument classes (read from the C headers at
   build time) say where each SysV x86-64 argument is and how it becomes an Apple arm64 one:
     integers and pointers: rdi rsi rdx rcx r8 r9, then the stack above the return address -> x0..x7, and past the
       eighth onto the Mac's stack packed at each one's natural size and alignment (Apple's rule, not 8-byte slots)
     float and double: xmm0..xmm7 -> v0..v7; a float rides in the low 32 bits either way
     narrow integers (B b H h i u) are extended: SysV leaves their upper bits undefined, Apple's ABI wants them extended
     callbacks (c, C for a floating-point result): a guest function pointer becomes a host trampoline that runs it
       through lx_guest_call2, integer and floating-point arguments both carried
     a printf-like format and its ... (F.): formatted here by the program's own vsnprintf from the registers and stack
       the caller left, then passed to the Mac function as "%s" and the text
   Pointers need no conversion: the program's memory is this process's memory at the same addresses. The C structures
   these libraries share have the same layout in both 64-bit ABIs. The GetProcAddress calls (SDL_GL_GetProcAddress,
   glXGetProcAddress, eglGetProcAddress, vkGetInstanceProcAddr, vkGetDeviceProcAddr) answer with the stub of the name
   asked for, so the pointer the program gets is one it can call. What cannot be carried was named at build time and
   stops the program by name if called. */
#include "lx.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef uint64_t (*gfn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                        double, double, double, double, double, double, double, double,
                        uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef double (*ffn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                      double, double, double, double, double, double, double, double,
                      uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

/* ---------------------------------------------------------------- the Mac library behind each bridge */
/* $<env> (a file), beside the program, the app's Frameworks folder, the FNA kit ($DAISY_FNALIBS/osx,
   tools/fnalibs.sh), Homebrew, /usr/local; an absolute name is tried as it is. "self": the layer's own (lx_audio.c).
   missing: what a function returning an integer answers when the Mac has no such library (0: stop the program) */
static const struct { const char *lib, *env, *files[3]; int64_t missing; } hosts[] = {
    {"sdl2", "DAISY_SDL2", {"libSDL2-2.0.0.dylib", "libSDL2.dylib", 0}, 0},
    {"gl", "DAISY_GL", {"/System/Library/Frameworks/OpenGL.framework/OpenGL", 0, 0}, 0},
    /* MoltenVK itself, first: through the Vulkan loader it is a portability driver the loader lists only to programs
       that ask for portability enumeration, which a Linux program never does (vkCreateInstance answered -9) */
    {"vulkan", "DAISY_VULKAN", {"libMoltenVK.dylib", "libvulkan.1.dylib", 0}, -3},   /* VK_ERROR_INITIALIZATION_FAILED */
    {"egl", "DAISY_EGL", {"libEGL.dylib", 0, 0}, 0},
    {"alsa", "", {"self", 0, 0}, 0},
    {"pulse", "", {"self", 0, 0}, 0},
    {"x11", "", {"self", 0, 0}, 0},     /* lx_x11.c: Xlib on AppKit */
    {"xext", "", {"self", 0, 0}, 0},
    {"absent", "", {"self", 0, 0}, 0},  /* RENDER, XInput2, RandR: every function answers 0 */
    {"xcb", "", {"self", 0, 0}, 0},
    {"daisytest", "DAISY_TESTLIB", {0, 0, 0}, 0},   /* tests/linux-a64/dyn: a dylib named by the variable only */
};
#define SELF ((void *)1)
static int host_ix(const char *lib) {
    for (unsigned k = 0; k < sizeof hosts / sizeof *hosts; k++) if (!strcmp(hosts[k].lib, lib)) return (int)k;
    return -1;
}
static void *open_host(const char *lib, int must) {
    static void *done[16]; static char tried[16];
    int k = host_ix(lib);
    if (k < 0) { fprintf(stderr, "linux: no Mac library is named for %s\n", lib); fflush(0); _exit(79); }
    if (!tried[k]) {
        tried[k] = 1;
        char dir[1024], p[2048]; void *h = 0;
        snprintf(dir, sizeof dir, "%s", lx_exe); char *sl = strrchr(dir, '/'); if (sl) *sl = 0;
        const char *e = *hosts[k].env ? getenv(hosts[k].env) : 0;
        if (e && *e) h = dlopen(e, RTLD_NOW | RTLD_LOCAL);
        for (int f = 0; !h && hosts[k].files[f]; f++) {
            const char *fn = hosts[k].files[f];
            if (!strcmp(fn, "self")) { h = SELF; break; }
            if (*fn == '/') { h = dlopen(fn, RTLD_NOW | RTLD_LOCAL); continue; }
            const char *fl = getenv("DAISY_FNALIBS");
            /* DAISY's cache of the pinned Mac libraries (tools/elf2mac.py MAC_LIBS: the same SDL2 and MoltenVK the app
               ships), for a program built outside DAISY.app */
            char ml[1024]; const char *mle = getenv("DAISY_MAC_LIBS"), *home = getenv("HOME");
            if (mle && *mle) snprintf(ml, sizeof ml, "%s", mle); else snprintf(ml, sizeof ml, "%s/Library/Caches/DAISY/mac-libs", home ? home : "");
            const char *fmt[] = {"%s/%s", "%s/../Frameworks/%s", "%s/osx/%s", "%s/%s", "%s/%s", "%s/%s"};
            const char *base[] = {dir, dir, fl, ml, "/opt/homebrew/lib", "/usr/local/lib"};
            for (unsigned w = 0; !h && w < 6; w++) if (base[w]) { snprintf(p, sizeof p, fmt[w], base[w], fn); h = dlopen(p, RTLD_NOW | RTLD_LOCAL); }
        }
        done[k] = h;
    }
    if (!done[k] && must) {
        fprintf(stderr, "linux: the Mac's %s library was not found (beside the program, $DAISY_FNALIBS/osx, DAISY's mac-libs cache, /opt/homebrew/lib%s%s)\n",
                lib, *hosts[k].env ? ", $" : "", hosts[k].env);
        fflush(0); _exit(79);
    }
    return done[k];
}
void *lx_x11_sym(const char *lib, const char *name);
void *lx_gl_override(const char *name);
static void *host_sym(const char *lib, const char *name, int must) {
    if (!strcmp(lib, "gl")) {
        /* libGL.so.1's glX functions are the X11 layer's GLX; a few GL entry points are the layer's own (framebuffer
           0 is the GLX drawable's framebuffer object) */
        if (!strncmp(name, "glX", 3)) return lx_x11_sym("glx", name);
        void *o = lx_gl_override(name); if (o) return o;
    }
    void *h = open_host(lib, must);
    if (!h) return 0;
    if (h != SELF) return dlsym(h, name);
    return !strcmp(lib, "alsa") || !strcmp(lib, "pulse") ? lx_audio_sym(lib, name) : lx_x11_sym(lib, name);
}
/* a bridged function's guest address (the X11 layer fills XImage's function pointers with these) */
uint64_t lx_bridge_stub(const char *name);

/* ---------------------------------------------------------------- callbacks */
/* fixed pools of host functions, each bound to one guest function pointer the first time it is passed. Each takes six
   integer and eight floating-point arguments: on arm64 the two kinds sit in their own registers whatever their order,
   so this one shape receives any callback's arguments, which go to the guest function in rdi.. and xmm0... One pool
   returns rax (an integer callback), the other xmm0 (a float or double one). */
#define NTRAMP 64
typedef struct { uint64_t target[NTRAMP]; int n; } pool;
static pool pools[2];
static uint64_t tramp(int fp, int k, const uint64_t *a, const double *d) {
    uint64_t fa[8], fr = 0; memcpy(fa, d, sizeof fa);
    uint64_t r = lx_guest_call2(pools[fp].target[k], a, 6, fa, 8, &fr);
    return fp ? fr : r;
}
#define TA uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, double d0, double d1, double d2, \
           double d3, double d4, double d5, double d6, double d7
#define TB uint64_t a[6] = {a0, a1, a2, a3, a4, a5}; double d[8] = {d0, d1, d2, d3, d4, d5, d6, d7};
#define T1(k) static uint64_t tri##k(TA) { TB return tramp(0, k, a, d); } \
              static double trf##k(TA) { TB uint64_t r = tramp(1, k, a, d); double v; memcpy(&v, &r, 8); return v; }
#define T8(k) T1(k##0) T1(k##1) T1(k##2) T1(k##3) T1(k##4) T1(k##5) T1(k##6) T1(k##7)
T8(0) T8(1) T8(2) T8(3) T8(4) T8(5) T8(6) T8(7)
#define PI(k) tri##k##0, tri##k##1, tri##k##2, tri##k##3, tri##k##4, tri##k##5, tri##k##6, tri##k##7,
#define PF(k) trf##k##0, trf##k##1, trf##k##2, trf##k##3, trf##k##4, trf##k##5, trf##k##6, trf##k##7,
static uint64_t (*const tri[NTRAMP])(TA) = {PI(0) PI(1) PI(2) PI(3) PI(4) PI(5) PI(6) PI(7)};
static double (*const trf[NTRAMP])(TA) = {PF(0) PF(1) PF(2) PF(3) PF(4) PF(5) PF(6) PF(7)};
static pthread_mutex_t tr_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t host_callback(uint64_t g, int fp, const char *fn) {
    if (!g) return 0;
    pool *P = &pools[fp]; uint64_t r = 0;
    pthread_mutex_lock(&tr_mu);
    for (int k = 0; k < P->n && !r; k++) if (P->target[k] == g) r = fp ? (uint64_t)(uintptr_t)trf[k] : (uint64_t)(uintptr_t)tri[k];
    if (!r) {
        if (P->n == NTRAMP) { fprintf(stderr, "linux: %s: more than %d callbacks\n", fn, NTRAMP); fflush(0); _exit(79); }
        P->target[P->n] = g;
        r = fp ? (uint64_t)(uintptr_t)trf[P->n] : (uint64_t)(uintptr_t)tri[P->n];
        P->n++;
    }
    pthread_mutex_unlock(&tr_mu);
    return r;
}

/* ---------------------------------------------------------------- names handed out at run time */
static const lx_bridge_fn *by_name(const char *name) {
    const lx_link *L = lx_img_desc.link;
    if (!name) return 0;
    for (uint32_t k = 0; k < L->nbridge; k++) if (!strcmp(L->bridge[k].name, name)) return &L->bridge[k];
    return 0;
}
uint64_t lx_bridge_stub(const char *name) { const lx_bridge_fn *f = by_name(name); return f ? f->stub : 0; }
/* GetProcAddress: the stub of the name, when the Mac's library has the function (a program tests for NULL to learn
   whether an extension is there); 0 otherwise */
static uint64_t proc_address(const char *name, const char *want_lib) {
    const lx_bridge_fn *f = by_name(name);
    if (!f || !f->stub || *f->why || (want_lib && strcmp(f->lib, want_lib))) return 0;
    return host_sym(f->lib, f->name, 0) ? f->stub : 0;
}
uint64_t lx_guest_redirect(uint64_t fn, uint64_t *fret);
static int special(const lx_bridge_fn *f, cpu_t *c, int64_t *r) {
    const char *n = f->name;
    if (f->guest) {   /* the program's own C library function of the same meaning (elf2mac LIBC_SAME) */
        uint64_t fr = 0; *r = (int64_t)lx_guest_redirect(f->guest, &fr);
        if (f->sig[0] == 'f' || f->sig[0] == 'd') c->x[0].q[0] = fr;   /* a floating-point result (SDL_atof, SDL_strtod) */
        return 1;
    }
    if (!strcmp(n, "SDL_GL_GetProcAddress") || !strcmp(n, "glXGetProcAddress") || !strcmp(n, "glXGetProcAddressARB")) {
        *r = (int64_t)proc_address((const char *)(uintptr_t)c->r[7], "gl"); return 1;
    }
    if (!strcmp(n, "eglGetProcAddress")) {
        const char *q = (const char *)(uintptr_t)c->r[7];
        *r = (int64_t)proc_address(q, q && !strncmp(q, "egl", 3) ? "egl" : "gl"); return 1;
    }
    if (!strcmp(n, "vkGetInstanceProcAddr") || !strcmp(n, "vkGetDeviceProcAddr")) {
        const char *q = (const char *)(uintptr_t)c->r[6];
        void *gpa = host_sym("vulkan", n, 0);
        /* the Mac's loader decides whether the instance or device has it; the program gets the stub, which calls the
           Mac's exported function of that name */
        *r = gpa && ((void *(*)(uint64_t, const char *))gpa)(c->r[7], q) ? (int64_t)proc_address(q, "vulkan") : 0;
        return 1;
    }
    if (!strcmp(n, "SDL_Vulkan_GetVkGetInstanceProcAddr")) { *r = (int64_t)proc_address("vkGetInstanceProcAddr", "vulkan"); return 1; }
    return 0;
}

/* SDL_AudioSpec carries its callback inside the structure (offset 16, userdata at 24): the desired spec is copied
   with the callback swapped for a host trampoline (the audio thread is SDL's; lx_rt.c gives it a guest thread) */
typedef struct { uint8_t b[32]; } audiospec;
static audiospec spec_copy[4]; static int nspec;
static uint64_t audio_spec(uint64_t g, const char *fn) {
    if (!g) return 0;
    audiospec *s = &spec_copy[nspec++ & 3]; memcpy(s, (const void *)(uintptr_t)g, sizeof *s);
    uint64_t cb; memcpy(&cb, s->b + 16, 8); cb = host_callback(cb, 0, fn); memcpy(s->b + 16, &cb, 8);
    return (uint64_t)(uintptr_t)s;
}

/* ---------------------------------------------------------------- printf-like calls */
/* the guest's va_list (SysV x86-64: gp_offset, fp_offset, overflow area, register save area) built from the
   registers and stack the caller left, past the fixed arguments; the program's own vsnprintf formats it, so every
   conversion means what it means on Linux (%ld, %Lf, glibc's own extensions) */
static char *guest_format(cpu_t *c, uint64_t fmt, int ngp, int nfp) {
    const lx_link *L = lx_img_desc.link;
    if (!L->vsnprintf_fn) return 0;
    static __thread uint8_t save[176]; static __thread uint64_t va[3]; static __thread char buf[4096];
    static const int gpr[6] = {7, 6, 2, 1, 8, 9};
    for (int k = 0; k < 6; k++) memcpy(save + 8 * k, &c->r[gpr[k]], 8);
    for (int k = 0; k < 8; k++) memcpy(save + 48 + 16 * k, &c->x[k], 16);
    va[0] = (uint64_t)(8 * ngp) | (uint64_t)(48 + 16 * nfp) << 32;
    va[1] = c->r[4] + 8 + 8 * (uint64_t)(ngp > 6 ? ngp - 6 : 0);   /* above the return address and fixed stack args */
    va[2] = (uint64_t)(uintptr_t)save;
    uint64_t a[4] = {(uint64_t)(uintptr_t)buf, sizeof buf, fmt, (uint64_t)(uintptr_t)va};
    lx_guest_call(L->vsnprintf_fn, a, 4);
    return buf;
}

/* ---------------------------------------------------------------- the call */
static __attribute__((noreturn)) void stop(const char *what, const lx_bridge_fn *f) {
    fprintf(stderr, "linux: %s %s\n", f->name, what); fflush(0); _exit(79);
}
/* one argument or result of a bridged call (tools/elf2mac.py c_api classes): k the class letter; E/M: its size, SysV
   classes per eightbyte (i, s), alignment, and the Mac arm64 aggregate (hk f/d, hn members); b: its bytes */
typedef struct { char k, hk; int size, align, hn; char cls[3]; uint8_t b[256]; } xarg;
static const char *xparse(const char *s, xarg *a) {
    a->k = *s++; a->size = 8; a->align = 8; a->hn = 0; a->hk = 0; a->cls[0] = a->cls[1] = 'i'; a->cls[2] = 0;
    if (a->k == 'E') {                                  /* E<size>:<classes>:<aggregate>; */
        a->size = (int)strtol(s, (char **)&s, 10); if (*s == ':') s++;
        int k = 0; while (*s && *s != ':' && *s != ';') { if (k < 2) a->cls[k] = *s; k++; s++; }
        if (*s == ':') s++;
        if (*s == 'f' || *s == 'd') { a->hk = *s++; a->hn = (int)strtol(s, (char **)&s, 10); }
        if (*s == ';') s++;
    } else if (a->k == 'M') {                           /* M<size>,<align>; */
        a->size = (int)strtol(s, (char **)&s, 10); if (*s == ',') s++;
        a->align = (int)strtol(s, (char **)&s, 10); if (*s == ';') s++;
    }
    return s;
}
typedef struct { uint64_t w[32]; } xbig;
typedef struct { uint64_t a, b; } xtwo;
typedef struct { double d[4]; } xhd4;
typedef struct { float f[4]; } xhf4;
typedef struct { uint64_t a, b; } xii;
typedef struct { uint64_t a; double b; } xid;
typedef struct { double a; uint64_t b; } xdi;
typedef struct { double a, b; } xdd;
#define XGARGS uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, \
               double, double, double, double, double, double, double, double, \
               uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t
#define XCARGS x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7], d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], \
               sw[0], sw[1], sw[2], sw[3], sw[4], sw[5], sw[6], sw[7]

int64_t lx_bridge(cpu_t *c, uint32_t id) {
    const lx_link *L = lx_img_desc.link;
    if (!L || id >= L->nbridge) { fprintf(stderr, "linux: bridged call %u is not in this program\n", id); fflush(0); _exit(79); }
    const lx_bridge_fn *f = &L->bridge[id];
    int64_t sr;
    if (special(f, c, &sr)) return sr;
    if (*f->why) { fprintf(stderr, "linux: %s is not carried to the Mac's %s (%s)\n", f->name, f->lib, f->why); fflush(0); _exit(79); }
    static void **fns; if (!fns) fns = calloc(L->nbridge, sizeof *fns);
    if (!fns[id]) {
        fns[id] = host_sym(f->lib, f->name, 0);
        if (!fns[id]) {
            int h = host_ix(f->lib);
            if (h >= 0 && hosts[h].missing && !open_host(f->lib, 0) && f->sig[0] != 'f' && f->sig[0] != 'd') return hosts[h].missing;
            open_host(f->lib, 1);
            fprintf(stderr, "linux: the Mac's %s has no %s\n", f->lib, f->name); fflush(0); _exit(79);
        }
    }
    void *p = fns[id];
    /* the result's class: one letter, or E<size>:<classes>:<host aggregate>; / M<size>,<align>; (tools/elf2mac.py c_api) */
    const char *s = f->sig; xarg ret = {0}; s = xparse(s, &ret);
    /* 1. the arguments as the Linux program passed them (SysV): rdi rsi rdx rcx r8 r9, xmm0-7, then the stack above
       the return address in argument order; a result in memory takes rdi first (its buffer) */
    static const int gpr[6] = {7, 6, 2, 1, 8, 9};               /* rdi rsi rdx rcx r8 r9 */
    int gi = 0, si = 0; uint64_t gsp = c->r[4] + 8, gret = 0;
#define GNEXT() (gi < 6 ? c->r[gpr[gi++]] : (gsp += 8, *(const uint64_t *)(uintptr_t)(gsp - 8)))
    if (ret.k == 'M') gret = GNEXT();
    xarg av[24]; int na = 0; const char *fmt = 0; int fgi = 0, fsi = 0;
    while (*s && *s != '.') {
        if (na >= 24) stop("has more arguments than the bridge carries", f);
        xarg *a = &av[na++]; s = xparse(s, a);
        switch (a->k) {
        case 'f': case 'd':
            if (si < 8) memcpy(a->b, &c->x[si++].q[0], 8); else { memcpy(a->b, (const void *)(uintptr_t)gsp, 8); gsp += 8; }
            break;
        case 'L': {   /* x87 extended, in memory: 16-byte aligned 16-byte slot; the program's x87 values are doubles */
            gsp = (gsp + 15) & ~15ull; double v = f80_load((const uint8_t *)(uintptr_t)gsp); gsp += 16; memcpy(a->b, &v, 8);
            break;
        }
        case 'E': {
            int n8 = (a->size + 7) / 8, ci = 0, cs = 0;
            for (int k = 0; k < n8; k++) { if (a->cls[k] == 'i') ci++; else cs++; }
            if (gi + ci <= 6 && si + cs <= 8)
                for (int k = 0; k < n8; k++) { uint64_t w = a->cls[k] == 'i' ? GNEXT() : c->x[si++].q[0]; memcpy(a->b + 8 * k, &w, 8); }
            else { memcpy(a->b, (const void *)(uintptr_t)gsp, (size_t)a->size); gsp += (uint64_t)n8 * 8; }   /* the whole of it on the stack */
            break;
        }
        case 'M':
            if (a->align > 8) gsp = (gsp + 15) & ~15ull;
            if (a->size > (int)sizeof a->b) stop("passes a structure over 256 bytes by value", f);
            memcpy(a->b, (const void *)(uintptr_t)gsp, (size_t)a->size); gsp += ((uint64_t)a->size + 7) & ~7ull;
            break;
        default: {
            uint64_t v = GNEXT();
            switch (a->k) {
            case 'b': v = (uint8_t)v; break;
            case 'B': v = (uint64_t)(int64_t)(int8_t)v; break;
            case 'h': v = (uint16_t)v; break;
            case 'H': v = (uint64_t)(int64_t)(int16_t)v; break;
            case 'u': v = (uint32_t)v; break;
            case 'i': v = (uint64_t)(int64_t)(int32_t)v; break;
            case 'c': case 'C': v = host_callback(v, a->k == 'C', f->name); break;
            case 'F': fmt = (const char *)(uintptr_t)v; fgi = gi; fsi = si; break;
            }
            if (!strcmp(f->name, "SDL_OpenAudioDevice") && na == 3) v = audio_spec(v, f->name);
            if (!strcmp(f->name, "SDL_OpenAudio") && na == 1) v = audio_spec(v, f->name);
            memcpy(a->b, &v, 8);
        }
        }
    }
    if (fmt) {
        /* a variadic Mac function: the format and what follows are formatted here by the program's own vsnprintf and
           handed over as "%s" and the text, through a variadic prototype with the fixed arguments it had */
        char *text = guest_format(c, (uint64_t)(uintptr_t)fmt, fgi, fsi);
        if (!text) stop("needs the program's vsnprintf (a glibc program) to be formatted", f);
        uint64_t x[4] = {0}; int nx = 0;
        for (int k = 0; k < na && nx < 4; k++) {
            if (av[k].k == 'F') { x[nx++] = (uint64_t)(uintptr_t)"%s"; break; }
            if (strchr("fdLEM", av[k].k)) stop("has floating-point or structure arguments before its format", f);
            memcpy(&x[nx++], av[k].b, 8);
        }
        typedef uint64_t (*v1)(uint64_t, ...); typedef uint64_t (*v2)(uint64_t, uint64_t, ...);
        typedef uint64_t (*v3)(uint64_t, uint64_t, uint64_t, ...); typedef uint64_t (*v4)(uint64_t, uint64_t, uint64_t, uint64_t, ...);
        switch (nx) {
        case 1: return (int64_t)((v1)p)(x[0], text);
        case 2: return (int64_t)((v2)p)(x[0], x[1], text);
        case 3: return (int64_t)((v3)p)(x[0], x[1], x[2], text);
        case 4: return (int64_t)((v4)p)(x[0], x[1], x[2], x[3], text);
        default: stop("has more fixed arguments before its format than the bridge carries", f);
        }
    }
    /* 2. the same values where the Mac's ABI wants them */
    uint64_t x[8] = {0}, sw[8] = {0}; double d[8] = {0};
    static __thread uint8_t copies[8][256]; int ncopy = 0;
#if defined(__aarch64__)
    /* Apple arm64: x0-x7, v0-v7, then the stack packed at natural size and alignment; an aggregate of floats in v
       registers one member each, other aggregates up to 16 bytes in one or two x registers, larger ones by reference */
    int nx = 0, nd = 0; uint8_t stk[64] = {0}; unsigned so = 0;
#define PUSH(src, sz, al) do { so = (so + (al) - 1) & ~((unsigned)(al) - 1); if (so + (sz) > sizeof stk) stop("has more stack arguments than the bridge carries", f); memcpy(stk + so, (src), (sz)); so += (sz); } while (0)
    for (int k = 0; k < na; k++) {
        xarg *a = &av[k];
        switch (a->k) {
        case 'f': if (nd < 8) memcpy(&d[nd++], a->b, 8); else PUSH(a->b, 4, 4); break;
        case 'd': case 'L': if (nd < 8) memcpy(&d[nd++], a->b, 8); else PUSH(a->b, 8, 8); break;
        case 'E':
            if (a->hn) {
                if (nd + a->hn > 8) { nd = 8; PUSH(a->b, (unsigned)a->size, a->hk == 'f' ? 4 : 8); break; }
                for (int m = 0; m < a->hn; m++) { uint64_t w = 0; memcpy(&w, a->b + m * (a->hk == 'f' ? 4 : 8), a->hk == 'f' ? 4 : 8); memcpy(&d[nd++], &w, 8); }
            } else {
                int n8 = (a->size + 7) / 8;
                if (nx + n8 > 8) { nx = 8; PUSH(a->b, (unsigned)n8 * 8, 8); break; }
                for (int m = 0; m < n8; m++) memcpy(&x[nx++], a->b + 8 * m, 8);
            }
            break;
        case 'M': {
            if (ncopy >= 8) stop("passes more than 8 large structures", f);
            memcpy(copies[ncopy], a->b, (size_t)a->size); uint64_t v = (uint64_t)(uintptr_t)copies[ncopy++];
            if (nx < 8) x[nx++] = v; else PUSH(&v, 8, 8);
            break;
        }
        default: {
            unsigned sz = strchr("bB", a->k) ? 1 : strchr("hH", a->k) ? 2 : strchr("ui", a->k) ? 4 : 8;
            if (nx < 8) memcpy(&x[nx++], a->b, 8); else PUSH(a->b, sz, sz);
        }
        }
    }
    memcpy(sw, stk, sizeof sw);
#else
    /* SysV x86-64 on the Mac too: six general registers, eight SSE ones, then 8-byte stack words in argument order (the
       prototype's x[6], x[7] and sw[] are the first ten of them); a long double is native here */
    uint64_t G[6] = {0}, W[10] = {0}; int ng = 0, ns = 0, nw = 0;
#define WPUT(src, n8) do { if (nw + (n8) > 10) stop("has more stack arguments than the bridge carries", f); memcpy(&W[nw], (src), 8 * (size_t)(n8)); nw += (n8); } while (0)
    for (int k = 0; k < na; k++) {
        xarg *a = &av[k];
        switch (a->k) {
        case 'f': case 'd': if (ns < 8) memcpy(&d[ns++], a->b, 8); else WPUT(a->b, 1); break;
        case 'L': { double v; memcpy(&v, a->b, 8); long double l = v; uint8_t t[16] = {0}; memcpy(t, &l, 10); if (nw & 1) nw++; WPUT(t, 2); break; }
        case 'E': {
            int n8 = (a->size + 7) / 8, ci = 0, cs = 0;
            for (int m = 0; m < n8; m++) { if (a->cls[m] == 'i') ci++; else cs++; }
            if (ng + ci <= 6 && ns + cs <= 8) for (int m = 0; m < n8; m++) { if (a->cls[m] == 'i') memcpy(&G[ng++], a->b + 8 * m, 8); else memcpy(&d[ns++], a->b + 8 * m, 8); }
            else WPUT(a->b, n8);
            break;
        }
        case 'M': if (a->align > 8 && (nw & 1)) nw++; WPUT(a->b, (a->size + 7) / 8); break;
        default: if (ng < 6) memcpy(&G[ng++], a->b, 8); else WPUT(a->b, 1);
        }
    }
    memcpy(x, G, sizeof G); x[6] = W[0]; x[7] = W[1]; memcpy(sw, W + 2, sizeof sw);
#endif
    /* 3. the call, and the result where the Linux program reads it: rax (and rdx), xmm0 (and xmm1), st(0), or its
       buffer (rax then names it) */
    switch (ret.k) {
    case 'f': case 'd': {
        double r = ((ffn)p)(x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7], d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7],
                            sw[0], sw[1], sw[2], sw[3], sw[4], sw[5], sw[6], sw[7]);
        memcpy(&c->x[0].q[0], &r, 8); c->x[0].q[1] = 0;      /* a float result is in the low 32 bits, as in s0 */
        return (int64_t)c->r[0];
    }
    case 'L': {
        long double r = ((long double (*)(XGARGS))p)(XCARGS);
        fpush(c, (double)r); return (int64_t)c->r[0];
    }
    case 'M': {
        if (ret.size > (int)sizeof(xbig)) stop("returns a structure over 256 bytes", f);
        xbig r = ((xbig (*)(XGARGS))p)(XCARGS);
        memcpy((void *)(uintptr_t)gret, &r, (size_t)ret.size);
        return (int64_t)gret;
    }
    case 'E': {
        uint8_t raw[16] = {0};
#if defined(__aarch64__)
        if (ret.hn && ret.hk == 'd') { xhd4 r = ((xhd4 (*)(XGARGS))p)(XCARGS); memcpy(raw, &r, (size_t)ret.size); }
        else if (ret.hn) { xhf4 r = ((xhf4 (*)(XGARGS))p)(XCARGS); memcpy(raw, &r, (size_t)ret.size); }
        else { xtwo r = ((xtwo (*)(XGARGS))p)(XCARGS); memcpy(raw, &r, (size_t)ret.size); }
#else
        /* the same classes on the Mac: a structure of the right two kinds puts each eightbyte where SysV returns it */
        const char *cl = ret.cls;
        if (ret.size <= 8) {
            if (cl[0] == 'i') { uint64_t r = ((gfn)p)(XCARGS); memcpy(raw, &r, 8); }
            else { double r = ((ffn)p)(XCARGS); memcpy(raw, &r, 8); }
        } else if (cl[0] == 'i' && cl[1] == 'i') { xii r = ((xii (*)(XGARGS))p)(XCARGS); memcpy(raw, &r, 16); }
        else if (cl[0] == 'i') { xid r = ((xid (*)(XGARGS))p)(XCARGS); memcpy(raw, &r, 16); }
        else if (cl[1] == 'i') { xdi r = ((xdi (*)(XGARGS))p)(XCARGS); memcpy(raw, &r, 16); }
        else { xdd r = ((xdd (*)(XGARGS))p)(XCARGS); memcpy(raw, &r, 16); }
#endif
        /* the Linux side: INTEGER eightbytes in rax then rdx, SSE ones in xmm0 then xmm1 */
        int ri = 0, rs = 0; static const int rr[2] = {0, 2};
        for (int k = 0; k < (ret.size + 7) / 8; k++) {
            uint64_t w; memcpy(&w, raw + 8 * k, 8);
            if (ret.cls[k] == 'i') c->r[rr[ri++]] = w; else { c->x[rs].q[0] = w; c->x[rs].q[1] = 0; rs++; }
        }
        return (int64_t)c->r[0];
    }
    case 'Q': {
        /* a 16-byte structure of integers (xcb's iterators): x0:x1 on the Mac, rax:rdx for the program */
        xtwo r = ((xtwo (*)(XGARGS))p)(XCARGS);
        c->r[2] = r.b;
        return (int64_t)r.a;
    }
    default:
        return (int64_t)((gfn)p)(XCARGS);
    }
}

/* ================================================================ arm64 programs (linux/la_rt.c, docs/LINUX.md 6)
   The same bridged libraries for a lifted arm64 Linux program: its stub is `mov x16, x8; mov x8, LX_BRIDGE_NR + id;
   svc #0; ret`, and the arguments are where Linux's AAPCS64 puts them. The Mac function is called with the host's
   rules, which differ from Linux's in four places this carries:
     integers past x7: Linux gives every stack argument an 8-byte slot; Apple arm64 packs them at their natural size
       and alignment (an Intel Mac: 8-byte slots again)
     variadic arguments: Linux passes them like fixed ones (x and v registers first); Apple arm64 puts every one on the
       stack in an 8-byte slot. A printf-like call (F.) is read by its format: each conversion says which register file
       (or Linux stack slot) holds it, and the Mac function gets the same values in Apple's places. A format with a
       conversion only glibc has (%m) is formatted by the program's own vsnprintf instead
     long double (L): binary128 in a q register on Linux, a double on Apple arm64 (an 80-bit x87 value on Intel)
     floating-point aggregates (wN/WN: N floats/doubles) ride one member per v register on both arm64 sides; a result
       over 16 bytes (X<size>;) goes to the caller's buffer, whose address Linux passes in x8 (the stub kept it in x16)
   Structures over 16 bytes as arguments go by reference on both sides (a pointer: no conversion). */
#include <math.h>
/* the conversions of a printf format, in order: 'i' an integer or pointer, 'd' a double, 'L' a long double; 0 when the
   format has one the Mac's printf would read differently (glibc's %m, wide or unknown conversions) */
static int format_classes(const char *f, char *cls, int max) {
    int n = 0;
    for (; *f; f++) {
        if (*f != '%') continue;
        f++;
        if (*f == '%') continue;
        while (*f && strchr("-+ #0'", *f)) f++;
        if (*f == '*') { if (n >= max) return -1; cls[n++] = 'i'; f++; } else while (*f >= '0' && *f <= '9') f++;
        if (*f == '.') { f++; if (*f == '*') { if (n >= max) return -1; cls[n++] = 'i'; f++; } else while (*f >= '0' && *f <= '9') f++; }
        int ld = 0;
        while (*f && strchr("hlLqjzt", *f)) { if (*f == 'L') ld = 1; f++; }
        if (!*f || n >= max) return -1;
        if (strchr("diouxXcspn", *f)) cls[n++] = 'i';
        else if (strchr("eEfFgGaA", *f)) cls[n++] = ld ? 'L' : 'd';
        else return -1;
    }
    return n;
}

#if !defined(LA_ISA_RV64) && !defined(LA_ISA_PPC64)
#include "la_cpu.h"
/* an x86-64 program links this file without linux/la_rt.c: these stand in (weak), never reached, as la_bridge is only
   called from la_rt.c's la_svc (an x86-64 link of every Linux program failed on them without these) */
__attribute__((weak)) uint64_t la_guest_call(uint64_t fn, const uint64_t *args, int n, const uint64_t *fargs, int nf, uint64_t *fret) {
    (void)fn; (void)args; (void)n; (void)fargs; (void)nf; (void)fret; fprintf(stderr, "linux: an arm64 guest call in an x86-64 program\n"); _exit(79);
}
__attribute__((weak)) uint64_t la_guest_redirect(la_cpu *c, uint64_t fn) { (void)c; (void)fn; fprintf(stderr, "linux: an arm64 guest call in an x86-64 program\n"); _exit(79); }

/* binary128 (Linux arm64 long double) <-> the host's long double (a double on Apple arm64, x87 extended on Intel) */
static long double q2ld(const uint8_t q[16]) {
    uint64_t lo, hi; memcpy(&lo, q, 8); memcpy(&hi, q + 8, 8);
    int sg = (int)(hi >> 63), e = (int)(hi >> 48 & 0x7fff);
    uint64_t mh = hi & 0xffffffffffffull;
    long double v;
    if (e == 0x7fff) v = (mh | lo) ? NAN : INFINITY;
    else {
        /* the top 64 bits of the 113-bit significand (the hidden bit first), scaled */
        uint64_t s64 = (e ? 1ull << 63 : 0) | mh << 15 | lo >> 49;
        v = ldexpl((long double)s64, (e ? e : 1) - 16383 - 63);
    }
    return sg ? -v : v;
}
static void ld2q(long double v, uint8_t q[16]) {
    uint64_t lo = 0, hi = 0;
    if (signbit(v)) { hi = 1ull << 63; v = -v; }
    if (isnan(v)) hi |= 0x7fff800000000000ull;
    else if (isinf(v)) hi |= 0x7fff000000000000ull;
    else if (v != 0) {
        int e; long double m = frexpl(v, &e);                 /* v = m * 2^e, 0.5 <= m < 1 */
        uint64_t s64 = (uint64_t)ldexpl(m, 64);               /* the significand, hidden bit at bit 63 */
        int be = e - 1 + 16383;
        if (be > 0) { hi |= (uint64_t)be << 48 | (s64 << 1 >> 16); lo = s64 << 49; }
        else { int sh = 1 - be; s64 = sh < 64 ? s64 >> sh : 0; hi |= s64 >> 15; lo = s64 << 49; }   /* subnormal */
    }
    memcpy(q, &lo, 8); memcpy(q + 8, &hi, 8);
}

/* the guest's va_list (Linux AAPCS64: __stack, __gr_top, __vr_top, __gr_offs, __vr_offs) over the registers and stack
   the caller left, past ngp integer and nfp floating-point fixed arguments; the program's own vsnprintf formats it */
static char *guest_format_a64(la_cpu *c, uint64_t fmt, int ngp, int nfp) {
    const lx_link *L = lx_img_desc.link;
    if (!L->vsnprintf_fn) return 0;
    static __thread uint8_t gr[64], vr[128]; static __thread uint64_t va[4]; static __thread char buf[4096];
    memcpy(gr, c->x, 64); memcpy(vr, c->v, 128);
    va[0] = c->sp;                                            /* the stub has no frame: the caller's stack arguments */
    va[1] = (uint64_t)(uintptr_t)(gr + 64); va[2] = (uint64_t)(uintptr_t)(vr + 128);
    int32_t offs[2] = {-(64 - 8 * (ngp < 8 ? ngp : 8)), -(128 - 16 * (nfp < 8 ? nfp : 8))}; memcpy(&va[3], offs, 8);
    uint64_t a[4] = {(uint64_t)(uintptr_t)buf, sizeof buf, fmt, (uint64_t)(uintptr_t)va};   /* va_list by reference */
    la_guest_call(L->vsnprintf_fn, a, 4, 0, 0, 0);
    return buf;
}

typedef struct { double d[4]; } hd4;
typedef struct { float f[4]; } hf4;
typedef struct { uint64_t w[32]; } big256;
typedef struct __attribute__((aligned(16))) { uint64_t w[32]; } ovf;   /* SysV variadic memory arguments, in order */
typedef struct { uint64_t a, b; } two;
#define GARGS uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, \
              double, double, double, double, double, double, double, double, \
              uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t
#define CARGS x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7], d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], \
              sw[0], sw[1], sw[2], sw[3], sw[4], sw[5], sw[6], sw[7]

int64_t la_bridge(la_cpu *c, uint32_t id) {
    const lx_link *L = lx_img_desc.link;
    if (!L || id >= L->nbridge) { fprintf(stderr, "linux: bridged call %u is not in this program\n", id); fflush(0); _exit(79); }
    const lx_bridge_fn *f = &L->bridge[id];
    const char *n = f->name;
    if (f->guest) {   /* the program's own C library function of the same meaning (elf2mac LIBC_SAME) */
        return (int64_t)la_guest_redirect(c, f->guest);
    }
    if (!strcmp(n, "SDL_GL_GetProcAddress") || !strcmp(n, "glXGetProcAddress") || !strcmp(n, "glXGetProcAddressARB"))
        return (int64_t)proc_address((const char *)(uintptr_t)c->x[0], "gl");
    if (!strcmp(n, "eglGetProcAddress")) {
        const char *q = (const char *)(uintptr_t)c->x[0];
        return (int64_t)proc_address(q, q && !strncmp(q, "egl", 3) ? "egl" : "gl");
    }
    if (!strcmp(n, "vkGetInstanceProcAddr") || !strcmp(n, "vkGetDeviceProcAddr")) {
        const char *q = (const char *)(uintptr_t)c->x[1];
        void *gpa = host_sym("vulkan", n, 0);
        return gpa && ((void *(*)(uint64_t, const char *))gpa)(c->x[0], q) ? (int64_t)proc_address(q, "vulkan") : 0;
    }
    if (!strcmp(n, "SDL_Vulkan_GetVkGetInstanceProcAddr")) return (int64_t)proc_address("vkGetInstanceProcAddr", "vulkan");
    if (*f->why) { fprintf(stderr, "linux: %s is not carried to the Mac's %s (%s)\n", f->name, f->lib, f->why); fflush(0); _exit(79); }
    static void **fns; if (!fns) fns = calloc(L->nbridge, sizeof *fns);
    if (!fns[id]) {
        fns[id] = host_sym(f->lib, f->name, 0);
        if (!fns[id]) {
            int h = host_ix(f->lib);
            if (h >= 0 && hosts[h].missing && !open_host(f->lib, 0) && !strchr("fdLwW", f->sig[0])) return hosts[h].missing;
            open_host(f->lib, 1);
            fprintf(stderr, "linux: the Mac's %s has no %s\n", f->lib, f->name); fflush(0); _exit(79);
        }
    }
    /* the result class: one letter, or wN/WN (an aggregate of N floats/doubles), or X<size>; (memory) */
    const char *s = f->sig; char rc = *s++; int rn = 0; unsigned xsize = 0;
    if (rc == 'w' || rc == 'W') rn = *s++ - '0';
    if (rc == 'X') { xsize = (unsigned)strtoul(s, (char **)&s, 10); if (*s == ';') s++; }
    uint64_t x[8] = {0}; double d[8] = {0}; int ngr = 0, nvr = 0, nx = 0, nd = 0;
    uint8_t stk[64] = {0}; unsigned so = 0; uint64_t gsp = c->sp;   /* the caller's stack arguments (Linux: 8-byte slots) */
    long double ldv[4] = {0}; int nld = 0;
    const char *fmt = 0; int fmt_ngr = 0, fmt_nvr = 0, nfix = 0;
#define NEXT_G() (ngr < 8 ? c->x[ngr++] : (gsp += 8, *(const uint64_t *)(uintptr_t)(gsp - 8)))
    for (; *s; s++) {
        if (*s == '.') break;
        if (*s == 'f' || *s == 'd' || *s == 'L' || *s == 'w' || *s == 'W') {
            int cnt = (*s == 'w' || *s == 'W') ? s[1] - '0' : 1;
            if (nvr + cnt > 8) stop("passes floating-point arguments on the stack (more than eight v registers)", f);
#if defined(__x86_64__)
            if (*s == 'w' || *s == 'W') {
                /* SysV x86-64: an aggregate up to 16 bytes is one or two SSE words (two floats, or one double, each) */
                unsigned m = *s == 'w' ? 4 : 8, bytes = m * (unsigned)cnt;
                if (bytes > 16) stop("takes an aggregate of more than 16 bytes of floating point (memory on an Intel Mac)", f);
                uint8_t raw[16] = {0};
                for (int k = 0; k < cnt; k++) memcpy(raw + m * k, c->v[nvr + k], m);
                for (unsigned o = 0; o < bytes; o += 8) { if (nd >= 8) stop("has more than 8 floating-point arguments", f); memcpy(&d[nd++], raw + o, 8); }
                nvr += cnt; s++; nfix++; continue;
            }
#endif
            for (int k = 0; k < cnt; k++) {
                if (nd >= 8) stop("has more than 8 floating-point arguments", f);
                if (*s == 'L') {
#if defined(__aarch64__)
                    double v = (double)q2ld(c->v[nvr]); memcpy(&d[nd], &v, 8); nd++;
#else
                    /* SysV x86-64 passes a long double in memory: it goes after the register arguments (ldv) */
                    if (nld >= 4) stop("has more than 4 long double arguments", f);
                    ldv[nld++] = q2ld(c->v[nvr]);
#endif
                } else { memcpy(&d[nd], c->v[nvr], 8); nd++; }   /* a float rides in the low 32 bits, as in s0 */
                nvr++;
            }
            if (*s == 'w' || *s == 'W') s++;
            nfix++;
            continue;
        }
        uint64_t v = NEXT_G(); unsigned sz = 8;
        switch (*s) {
        case 'b': v = (uint8_t)v; sz = 1; break;
        case 'B': v = (uint64_t)(int64_t)(int8_t)v; sz = 1; break;
        case 'h': v = (uint16_t)v; sz = 2; break;
        case 'H': v = (uint64_t)(int64_t)(int16_t)v; sz = 2; break;
        case 'u': v = (uint32_t)v; sz = 4; break;
        case 'i': v = (uint64_t)(int64_t)(int32_t)v; sz = 4; break;
        case 'c': case 'C': v = host_callback(v, *s == 'C', f->name); break;
        case 'F': fmt = (const char *)(uintptr_t)v; fmt_ngr = ngr; fmt_nvr = nvr; break;
        }
        if (!strcmp(f->name, "SDL_OpenAudioDevice") && ngr == 3) v = audio_spec(v, f->name);
        if (!strcmp(f->name, "SDL_OpenAudio") && ngr == 1) v = audio_spec(v, f->name);
        nfix++;
        if (nx < 8) { x[nx++] = v; continue; }
#if defined(__aarch64__)
        so = (so + sz - 1) & ~(sz - 1);                     /* Apple arm64: packed at its natural size */
#else
        sz = 8;                                             /* SysV x86-64: an 8-byte slot each */
#endif
        if (so + sz > sizeof stk) stop("has more integer arguments than the bridge carries", f);
        memcpy(stk + so, &v, sz); so += sz;
    }
    uint64_t sw[8]; memcpy(sw, stk, sizeof sw);
    void *p = fns[id];
#if defined(__x86_64__)
    if (nld) {
        /* long double arguments: SysV puts them in memory after the stack words of the integer arguments past the
           sixth; carried when there are none of those */
        if (nx > 6) stop("takes long double and more than six integer arguments (not carried on an Intel Mac)", f);
        typedef uint64_t (*lfi)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, double, double, double, double, double, double, double, double, long double, long double, long double, long double);
        typedef long double (*lfl)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, double, double, double, double, double, double, double, double, long double, long double, long double, long double);
        typedef double (*lfd)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, double, double, double, double, double, double, double, double, long double, long double, long double, long double);
#define LARGS x[0], x[1], x[2], x[3], x[4], x[5], d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], ldv[0], ldv[1], ldv[2], ldv[3]
        if (rc == 'L') { long double r = ((lfl)p)(LARGS); ld2q(r, c->v[0]); return (int64_t)c->x[0]; }
        if (rc == 'f' || rc == 'd') { double r = ((lfd)p)(LARGS); memset(c->v[0], 0, 16); memcpy(c->v[0], &r, 8); return (int64_t)c->x[0]; }
        if (strchr("wWXQ", rc)) stop("takes long double and returns a structure (not carried on an Intel Mac)", f);
        return (int64_t)((lfi)p)(LARGS);
    }
#endif
    if (fmt) {
        char cls[32]; int nc = format_classes(fmt, cls, 32);
#if defined(__aarch64__)
        if (nc >= 0 && nx <= 4 && nd == 0) {
            /* Apple's variadic rule: every variadic argument on the stack in an 8-byte slot, read from where Linux put
               it (the next x or v register, then the caller's stack; a long double as a double) */
            uint64_t w[16] = {0}; int gi = fmt_ngr, vi = fmt_nvr;
            for (int k = 0; k < nc; k++) {
                if (k >= 16) stop("has more than 16 formatted arguments", f);
                if (cls[k] == 'i') w[k] = gi < 8 ? c->x[gi++] : (gsp += 8, *(const uint64_t *)(uintptr_t)(gsp - 8));
                else if (cls[k] == 'd') { if (vi < 8) memcpy(&w[k], c->v[vi++], 8); else { memcpy(&w[k], (const void *)(uintptr_t)gsp, 8); gsp += 8; } }
                else {
                    uint8_t q[16];
                    if (vi < 8) memcpy(q, c->v[vi++], 16); else { gsp = (gsp + 15) & ~15ull; memcpy(q, (const void *)(uintptr_t)gsp, 16); gsp += 16; }
                    double dv = (double)q2ld(q); memcpy(&w[k], &dv, 8);
                }
            }
            typedef uint64_t (*v1)(uint64_t, ...); typedef uint64_t (*v2)(uint64_t, uint64_t, ...);
            typedef uint64_t (*v3)(uint64_t, uint64_t, uint64_t, ...); typedef uint64_t (*v4)(uint64_t, uint64_t, uint64_t, uint64_t, ...);
#define W16 w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15]
            switch (nx) {
            case 1: return (int64_t)((v1)p)(x[0], W16);
            case 2: return (int64_t)((v2)p)(x[0], x[1], W16);
            case 3: return (int64_t)((v3)p)(x[0], x[1], x[2], W16);
            case 4: return (int64_t)((v4)p)(x[0], x[1], x[2], x[3], W16);
            }
        }
#endif
#if defined(__x86_64__)
        if (nc >= 0 && nx <= 4 && nd == 0) {
            /* SysV x86-64's variadic rule: integers in the general registers left after the fixed ones, doubles in
               xmm0-7, and what does not fit, with every long double, in memory in argument order (8-byte words, a
               long double 16-byte aligned). The memory part is one structure passed by value after exactly six
               integer and eight double arguments, so it lands where the callee's va_arg reads its overflow area */
            uint64_t gi[6] = {0}; double dv[8] = {0}; ovf ov; memset(&ov, 0, sizeof ov);
            int ni = 0, nf = 0, no = 0, gj = fmt_ngr, vj = fmt_nvr;
            for (int k = 0; k < nc; k++) {
                if (no > 28) stop("has more formatted arguments than the bridge carries", f);
                if (cls[k] == 'i') {
                    uint64_t v = gj < 8 ? c->x[gj++] : (gsp += 8, *(const uint64_t *)(uintptr_t)(gsp - 8));
                    if (ni < 6 - nx) gi[ni++] = v; else ov.w[no++] = v;
                } else if (cls[k] == 'd') {
                    double v; if (vj < 8) memcpy(&v, c->v[vj++], 8); else { memcpy(&v, (const void *)(uintptr_t)gsp, 8); gsp += 8; }
                    if (nf < 8) dv[nf++] = v; else memcpy(&ov.w[no++], &v, 8);
                } else {
                    uint8_t q[16];
                    if (vj < 8) memcpy(q, c->v[vj++], 16); else { gsp = (gsp + 15) & ~15ull; memcpy(q, (const void *)(uintptr_t)gsp, 16); gsp += 16; }
                    long double v = q2ld(q); no = (no + 1) & ~1; memcpy(&ov.w[no], &v, sizeof v); no += 2;
                }
            }
#define DV dv[0], dv[1], dv[2], dv[3], dv[4], dv[5], dv[6], dv[7], ov
            switch (nx) {
            case 1: return (int64_t)((uint64_t (*)(uint64_t, ...))p)(x[0], gi[0], gi[1], gi[2], gi[3], gi[4], DV);
            case 2: return (int64_t)((uint64_t (*)(uint64_t, uint64_t, ...))p)(x[0], x[1], gi[0], gi[1], gi[2], gi[3], DV);
            case 3: return (int64_t)((uint64_t (*)(uint64_t, uint64_t, uint64_t, ...))p)(x[0], x[1], x[2], gi[0], gi[1], gi[2], DV);
            case 4: return (int64_t)((uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, ...))p)(x[0], x[1], x[2], x[3], gi[0], gi[1], DV);
            }
        }
#endif
        /* the program's own vsnprintf formats it (glibc's conversions mean what they mean on Linux); the Mac function
           gets "%s" and the text through its variadic prototype */
        char *text = guest_format_a64(c, (uint64_t)(uintptr_t)fmt, fmt_ngr, fmt_nvr);
        if (!text) stop(nc < 0 ? "has a format with a conversion only glibc has, and the program has no glibc vsnprintf"
                               : "has a format this Mac passes in registers, and the program has no glibc vsnprintf", f);
        for (int k = 0; k < nx; k++) if (x[k] == (uint64_t)(uintptr_t)fmt) x[k] = (uint64_t)(uintptr_t)"%s";
        typedef uint64_t (*v1)(uint64_t, ...); typedef uint64_t (*v2)(uint64_t, uint64_t, ...);
        typedef uint64_t (*v3)(uint64_t, uint64_t, uint64_t, ...); typedef uint64_t (*v4)(uint64_t, uint64_t, uint64_t, uint64_t, ...);
        switch (nx) {
        case 1: return (int64_t)((v1)p)(x[0], text);
        case 2: return (int64_t)((v2)p)(x[0], x[1], text);
        case 3: return (int64_t)((v3)p)(x[0], x[1], x[2], text);
        case 4: return (int64_t)((v4)p)(x[0], x[1], x[2], x[3], text);
        default: stop("has more fixed arguments before its format than the bridge carries", f);
        }
    }
    (void)nfix;
    switch (rc) {
    case 'f': case 'd': {
        double r = ((double (*)(GARGS))p)(CARGS);
        memset(c->v[0], 0, 16); memcpy(c->v[0], &r, 8);       /* a float result is in the low 32 bits, as in s0 */
        return (int64_t)c->x[0];
    }
    case 'L': {
        long double r = ((long double (*)(GARGS))p)(CARGS);
        ld2q(r, c->v[0]); return (int64_t)c->x[0];
    }
    case 'w': case 'W': {
#if defined(__aarch64__)
        /* Apple arm64 returns the aggregate one member per v register, as Linux's caller reads it */
        if (rc == 'W') { hd4 r = ((hd4 (*)(GARGS))p)(CARGS); for (int k = 0; k < rn; k++) { memset(c->v[k], 0, 16); memcpy(c->v[k], &r.d[k], 8); } }
        else { hf4 r = ((hf4 (*)(GARGS))p)(CARGS); for (int k = 0; k < rn; k++) { memset(c->v[k], 0, 16); memcpy(c->v[k], &r.f[k], 4); } }
#else
        /* SysV x86-64: up to 16 bytes in xmm0/xmm1, two floats or one double per register; over 16 bytes in memory */
        if (rc == 'W' && rn > 2) { hd4 r = ((hd4 (*)(GARGS))p)(CARGS); for (int k = 0; k < rn; k++) { memset(c->v[k], 0, 16); memcpy(c->v[k], &r.d[k], 8); } }
        else {
            typedef struct { double a, b; } dd;
            dd r = ((dd (*)(GARGS))p)(CARGS); uint8_t raw[16]; memcpy(raw, &r.a, 8); memcpy(raw + 8, &r.b, 8);
            unsigned m = rc == 'W' ? 8 : 4;
            for (int k = 0; k < rn; k++) { memset(c->v[k], 0, 16); memcpy(c->v[k], raw + m * k, m); }
        }
#endif
        return (int64_t)c->x[0];
    }
    case 'X': {
        /* the result goes to the caller's buffer (Linux x8, kept in x16 by the stub) */
        if (xsize > sizeof(big256)) stop("returns a structure over 256 bytes", f);
        big256 r = ((big256 (*)(GARGS))p)(CARGS);
        memcpy((void *)(uintptr_t)c->x[16], &r, xsize);
        return (int64_t)c->x[16];
    }
    case 'Q': {
        two r = ((two (*)(GARGS))p)(CARGS);
        c->x[1] = r.b; return (int64_t)r.a;
    }
    default:
        return (int64_t)((gfn)p)(CARGS);
    }
}
#endif   /* the arm64 guest; riscv64 and ppc64le: linux/lg_bridge.c */
