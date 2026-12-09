/* Calls from a lifted riscv64 or ppc64le Linux program into the Mac's own libraries (docs/LINUX.md 1b, 6): the same
   bridges as the x86-64 and arm64 routes (linux/lx_bridge.c, included below: the Mac libraries, callbacks, the
   GetProcAddress answers), with each machine's own calling convention on the Linux side. Built with LA_ISA_RV64 or
   LA_ISA_PPC64, in place of lx_bridge.c.

   The stub library (tools/elf2mac.py elf_so) has one stub per function: riscv64 `mv t0, a7; li a7, LX_BRIDGE_NR + id;
   ecall; ret` (the eighth integer argument is read from t0), ppc64le `lis/ori r0, LX_BRIDGE_NR + id; sc; blr` (r0 is no
   argument). linux/la_rt.c's la_svc sends it here before any system call handling, so the result is never taken for
   an error. The classes are tools/elf2mac.py c_api's for the machine:
     riscv64 (LP64D): integers a0-a7 then the caller's stack in 8-byte slots; float and double fa0-fa7 (a float is the
       low half of its NaN-boxed register), then integer registers and the stack; a structure of one or two float
       members (w1 w2 W1 W2) in fa registers, of three or four floats (E<size>:ii:f<n>;) as its bytes in two integer
       registers where the Mac wants an aggregate of floats, up to 16 bytes of anything else in one or two integer
       registers (p, pp), a larger one by reference; a larger result into the caller's buffer, whose pointer is the
       first argument (X).
     ppc64le (ELFv2): every argument takes doubleword slots of the parameter save area (sp + 32), the first eight of
       which are r3-r10; float and double in f1-f13 (in double format: a float is converted) and their slot skipped;
       a homogeneous floating-point aggregate (w1-w4, W1-W4) in consecutive FPRs, one member each, taking its size in
       slots; a result into the caller's buffer passes its pointer in r3 (X), a floating-point aggregate result
       comes back in f1-f4.
   A printf-like call (F.) is formatted by the program's own vsnprintf, with a va_list built over the registers and
   the stack the caller left (riscv64: a pointer to the integer argument words; ppc64le: a pointer into a copy of the
   parameter save area). Long double and the by-value forms the machines do not share with the Mac were refused at
   build time, by name. */
#if defined(LA_ISA_RV64)
#include "rv_cpu.h"
#elif defined(LA_ISA_PPC64)
#include "pp_cpu.h"
#else
#error "linux/lg_bridge.c is the riscv64 and ppc64le bridge: build it with LA_ISA_RV64 or LA_ISA_PPC64"
#endif
#include "lx_bridge.c"

typedef struct { double d[4]; } lg_hd4;
typedef struct { float f[4]; } lg_hf4;
typedef struct { uint64_t w[32]; } lg_big;
typedef struct { uint64_t a, b; } lg_two;
typedef struct __attribute__((aligned(16))) { uint64_t w[32]; } lg_ovf;   /* SysV variadic memory arguments, in order */
#define LG_GARGS uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, \
                 double, double, double, double, double, double, double, double, \
                 uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t
#define LG_CARGS x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7], d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], \
                 sw[0], sw[1], sw[2], sw[3], sw[4], sw[5], sw[6], sw[7]

/* ---------------------------------------------------------------- the Linux side's arguments */
#if defined(LA_ISA_RV64)
/* integer argument word k: a0-a6, a7 (the stub saved it in t0), then the caller's stack */
static uint64_t gword(la_cpu *c, int k) {
    if (k < 7) return c->x[10 + k];
    if (k == 7) return c->x[5];
    return *(const uint64_t *)(uintptr_t)(c->x[2] + 8 * (uint64_t)(k - 8));
}
/* a float argument's raw bits as the Mac side takes them (a float in the low 32 bits) */
static uint64_t gfloat(la_cpu *c, int k) { return c->f[10 + k]; }
#define NFPR 8
#else
static uint64_t gword(la_cpu *c, int k) {
    if (k < 8) return c->r[3 + k];
    return *(const uint64_t *)(uintptr_t)(c->r[1] + 32 + 8 * (uint64_t)k);
}
static uint64_t gfloat(la_cpu *c, int k) { return LA_FPRBITS(c, 1 + k); }
#define NFPR 13
#endif

/* the program's vsnprintf over the variadic arguments after nfix integer words (riscv64) or parameter save area slots
   (ppc64le); the va_list is a pointer on both */
static char *lg_format(la_cpu *c, uint64_t fmt, int nfix) {
    const lx_link *L = lx_img_desc.link;
    if (!L->vsnprintf_fn) return 0;
    static __thread uint64_t area[40] __attribute__((aligned(16))); static __thread char buf[4096];
    for (int k = 0; k < 40; k++) area[k] = gword(c, k);
    uint64_t a[4] = {(uint64_t)(uintptr_t)buf, sizeof buf, fmt, (uint64_t)(uintptr_t)&area[nfix]};
    la_guest_call(L->vsnprintf_fn, a, 4, 0, 0, 0);
    return buf;
}

static void set_fret(la_cpu *c, int k, uint64_t bits, int is_float) {
#if defined(LA_ISA_RV64)
    c->f[10 + k] = is_float ? (bits & 0xffffffffull) | 0xffffffff00000000ull : bits;   /* NaN-boxed */
#else
    if (is_float) { float v; uint32_t w = (uint32_t)bits; memcpy(&v, &w, 4); double dv = v; memcpy(&bits, &dv, 8); }
    LA_FPRBITS(c, 1 + k) = bits;                                       /* an FPR holds a float in double format */
#endif
}
static uint64_t arg_float(la_cpu *c, int k, int is_float) {
    uint64_t b = gfloat(c, k);
#if defined(LA_ISA_PPC64)
    if (is_float) { double dv; memcpy(&dv, &b, 8); float v = (float)dv; uint32_t w; memcpy(&w, &v, 4); return w; }
#endif
    (void)is_float;
    return b;
}

int64_t lg_bridge(la_cpu *c, uint32_t id) {
    const lx_link *L = lx_img_desc.link;
    if (!L || id >= L->nbridge) { fprintf(stderr, "linux: bridged call %u is not in this program\n", id); fflush(0); _exit(79); }
    const lx_bridge_fn *f = &L->bridge[id];
    const char *n = f->name;
    if (f->guest) {   /* the program's own C library function of the same meaning (elf2mac LIBC_SAME) */
#if defined(LA_ISA_RV64)
        c->x[17] = c->x[5];                                            /* a7 back, as the caller left it */
#endif
        return (int64_t)la_guest_redirect(c, f->guest);
    }
    if (!strcmp(n, "SDL_GL_GetProcAddress") || !strcmp(n, "glXGetProcAddress") || !strcmp(n, "glXGetProcAddressARB"))
        return (int64_t)proc_address((const char *)(uintptr_t)gword(c, 0), "gl");
    if (!strcmp(n, "eglGetProcAddress")) {
        const char *q = (const char *)(uintptr_t)gword(c, 0);
        return (int64_t)proc_address(q, q && !strncmp(q, "egl", 3) ? "egl" : "gl");
    }
    if (!strcmp(n, "vkGetInstanceProcAddr") || !strcmp(n, "vkGetDeviceProcAddr")) {
        const char *q = (const char *)(uintptr_t)gword(c, 1);
        void *gpa = host_sym("vulkan", n, 0);
        return gpa && ((void *(*)(uint64_t, const char *))gpa)(gword(c, 0), q) ? (int64_t)proc_address(q, "vulkan") : 0;
    }
    if (!strcmp(n, "SDL_Vulkan_GetVkGetInstanceProcAddr")) return (int64_t)proc_address("vkGetInstanceProcAddr", "vulkan");
    if (*f->why) { fprintf(stderr, "linux: %s is not carried to the Mac's %s (%s)\n", f->name, f->lib, f->why); fflush(0); _exit(79); }
    static void **fns; if (!fns) fns = calloc(L->nbridge, sizeof *fns);
    if (!fns[id]) {
        fns[id] = host_sym(f->lib, f->name, 0);
        if (!fns[id]) {
            int h = host_ix(f->lib);
            if (h >= 0 && hosts[h].missing && !open_host(f->lib, 0) && !strchr("fdwW", f->sig[0])) return hosts[h].missing;
            open_host(f->lib, 1);
            fprintf(stderr, "linux: the Mac's %s has no %s\n", f->lib, f->name); fflush(0); _exit(79);
        }
    }
    const char *s = f->sig; char rc = *s++; int rn = 0; unsigned xsize = 0;
    if (rc == 'w' || rc == 'W') rn = *s++ - '0';
    if (rc == 'X') { xsize = (unsigned)strtoul(s, (char **)&s, 10); if (*s == ';') s++; }
    xarg ra; if (rc == 'E') { s = xparse(s - 1, &ra); }   /* E<size>:ii:f<n>;: a result of floats in integer registers */
    uint64_t x[8] = {0}; double d[8] = {0}; int nx = 0, nd = 0;
    uint8_t stk[64] = {0}; unsigned so = 0;
    int gi = 0, fi = 0;                    /* the next integer word (riscv64) or save-area slot (ppc64le); the next FPR */
    uint64_t xbuf = 0;
    if (rc == 'X') xbuf = gword(c, gi++);  /* the caller's buffer for the result: the first argument on both */
    const char *fmt = 0; int fmt_gi = 0;
    for (; *s; s++) {
        if (*s == '.') break;
        if (*s == 'f' || *s == 'd' || *s == 'w' || *s == 'W') {
            int cnt = (*s == 'w' || *s == 'W') ? s[1] - '0' : 1, isf = *s == 'f' || *s == 'w';
            if (fi + cnt > NFPR) stop("passes floating-point arguments past the floating-point registers", f);
            if (nd + cnt > 8) stop("has more than 8 floating-point arguments", f);
#if defined(__x86_64__)
            if ((*s == 'w' || *s == 'W')) {
                /* the Mac (SysV x86-64): up to 16 bytes, two floats or one double per SSE register */
                unsigned m = isf ? 4 : 8, bytes = m * (unsigned)cnt;
                if (bytes > 16) stop("takes an aggregate of more than 16 bytes of floating point (memory on an Intel Mac)", f);
                uint8_t raw[16] = {0};
                for (int k = 0; k < cnt; k++) { uint64_t b = arg_float(c, fi + k, isf); memcpy(raw + m * k, &b, m); }
                for (unsigned o = 0; o < bytes; o += 8) memcpy(&d[nd++], raw + o, 8);
                fi += cnt;
#if defined(LA_ISA_PPC64)
                gi += (int)((bytes + 7) / 8);
#endif
                s++; continue;
            }
#endif
            for (int k = 0; k < cnt; k++) { uint64_t b = arg_float(c, fi++, isf); memcpy(&d[nd++], &b, 8); }
#if defined(LA_ISA_PPC64)
            gi += (*s == 'w' || *s == 'W') ? (int)(((isf ? 4 : 8) * cnt + 7) / 8) : 1;   /* the slots the FPRs stand for */
#endif
            if (*s == 'w' || *s == 'W') s++;
            continue;
        }
        if (*s == 'E') {
            /* the structure's bytes from the integer words the Linux side used; to the Mac as an aggregate of floats
               (Apple arm64: one member per register; SysV x86-64: two floats per SSE word) */
            xarg ea; const char *e = xparse(s, &ea);
            uint8_t raw[16] = {0}; int nw = (ea.size + 7) / 8;
            for (int k = 0; k < nw; k++) { uint64_t w = gword(c, gi++); memcpy(raw + 8 * k, &w, 8); }
            int cnt = ea.hn;
            if (nd + cnt > 8) stop("has more than 8 floating-point arguments", f);
#if defined(__aarch64__)
            int m = ea.hk == 'd' ? 8 : 4;
            for (int k = 0; k < cnt; k++) { uint64_t b = 0; memcpy(&b, raw + m * k, (size_t)m); memcpy(&d[nd++], &b, 8); }
#else
            for (int o = 0; o < 8 * nw; o += 8) memcpy(&d[nd++], raw + o, 8);
#endif
            s = e - 1; continue;
        }
        uint64_t v = gword(c, gi++); unsigned sz = 8;
        switch (*s) {
        case 'b': v = (uint8_t)v; sz = 1; break;
        case 'B': v = (uint64_t)(int64_t)(int8_t)v; sz = 1; break;
        case 'h': v = (uint16_t)v; sz = 2; break;
        case 'H': v = (uint64_t)(int64_t)(int16_t)v; sz = 2; break;
        case 'u': v = (uint32_t)v; sz = 4; break;
        case 'i': v = (uint64_t)(int64_t)(int32_t)v; sz = 4; break;
        case 'c': case 'C': v = host_callback(v, *s == 'C', f->name); break;
        case 'F': fmt = (const char *)(uintptr_t)v; fmt_gi = gi; break;
        }
        if (!strcmp(f->name, "SDL_OpenAudioDevice") && nx == 3) v = audio_spec(v, f->name);
        if (!strcmp(f->name, "SDL_OpenAudio") && nx == 1) v = audio_spec(v, f->name);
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
    if (fmt) {
        char cls[32]; int nc = format_classes(fmt, cls, 32);
        if (nc >= 0 && nx <= 4 && nd == 0 && !memchr(cls, 'L', (size_t)nc)) {
            /* every variadic argument is an integer word on both Linux sides (riscv64 passes variadic doubles in
               integer registers; ppc64le's sit in the parameter save area too): read them in order and call the Mac's
               variadic function with its own rule */
            uint64_t w[16] = {0}; int g = fmt_gi;
            if (nc > 16) stop("has more than 16 formatted arguments", f);
            for (int k = 0; k < nc; k++) w[k] = gword(c, g++);
#if defined(__aarch64__)
            typedef uint64_t (*u1)(uint64_t, ...); typedef uint64_t (*u2)(uint64_t, uint64_t, ...);
            typedef uint64_t (*u3)(uint64_t, uint64_t, uint64_t, ...); typedef uint64_t (*u4)(uint64_t, uint64_t, uint64_t, uint64_t, ...);
#define LGW w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15]
            switch (nx) {   /* Apple arm64: each variadic argument in an 8-byte stack slot, whatever its type */
            case 1: return (int64_t)((u1)p)(x[0], LGW);
            case 2: return (int64_t)((u2)p)(x[0], x[1], LGW);
            case 3: return (int64_t)((u3)p)(x[0], x[1], x[2], LGW);
            case 4: return (int64_t)((u4)p)(x[0], x[1], x[2], x[3], LGW);
            }
#else
            /* SysV x86-64: integers in the registers left after the fixed ones, doubles in xmm0-7, the rest in memory
               in order (one structure by value after six integer and eight double arguments, as lx_bridge.c does) */
            uint64_t gv[6] = {0}; double dv[8] = {0}; lg_ovf ov; memset(&ov, 0, sizeof ov); int ni = 0, nf = 0, no = 0;
            for (int k = 0; k < nc; k++) {
                if (no > 28) stop("has more formatted arguments than the bridge carries", f);
                if (cls[k] == 'i') { if (ni < 6 - nx) gv[ni++] = w[k]; else ov.w[no++] = w[k]; }
                else { double v; memcpy(&v, &w[k], 8); if (nf < 8) dv[nf++] = v; else ov.w[no++] = w[k]; }
            }
#define LGD dv[0], dv[1], dv[2], dv[3], dv[4], dv[5], dv[6], dv[7], ov
            switch (nx) {
            case 1: return (int64_t)((uint64_t (*)(uint64_t, ...))p)(x[0], gv[0], gv[1], gv[2], gv[3], gv[4], LGD);
            case 2: return (int64_t)((uint64_t (*)(uint64_t, uint64_t, ...))p)(x[0], x[1], gv[0], gv[1], gv[2], gv[3], LGD);
            case 3: return (int64_t)((uint64_t (*)(uint64_t, uint64_t, uint64_t, ...))p)(x[0], x[1], x[2], gv[0], gv[1], gv[2], LGD);
            case 4: return (int64_t)((uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, ...))p)(x[0], x[1], x[2], x[3], gv[0], gv[1], LGD);
            }
#endif
        }
        char *text = lg_format(c, (uint64_t)(uintptr_t)fmt, fmt_gi);
        if (!text) stop("has a format, and the program has no glibc vsnprintf to format it", f);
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
    switch (rc) {
    case 'f': case 'd': {
        double r = ((double (*)(LG_GARGS))p)(LG_CARGS); uint64_t b; memcpy(&b, &r, 8);
        set_fret(c, 0, b, rc == 'f');                      /* a float result is in the low 32 bits */
        return (int64_t)gword(c, 0);
    }
    case 'w': case 'W': {
        uint64_t m[4] = {0};
#if defined(__aarch64__)
        if (rc == 'W') { lg_hd4 r = ((lg_hd4 (*)(LG_GARGS))p)(LG_CARGS); for (int k = 0; k < rn; k++) memcpy(&m[k], &r.d[k], 8); }
        else { lg_hf4 r = ((lg_hf4 (*)(LG_GARGS))p)(LG_CARGS); for (int k = 0; k < rn; k++) memcpy(&m[k], &r.f[k], 4); }
#else
        if (rc == 'W' && rn > 2) { lg_hd4 r = ((lg_hd4 (*)(LG_GARGS))p)(LG_CARGS); for (int k = 0; k < rn; k++) memcpy(&m[k], &r.d[k], 8); }
        else {
            typedef struct { double a, b; } dd;
            dd r = ((dd (*)(LG_GARGS))p)(LG_CARGS); uint8_t raw[16]; memcpy(raw, &r.a, 8); memcpy(raw + 8, &r.b, 8);
            unsigned mm = rc == 'W' ? 8 : 4;
            for (int k = 0; k < rn; k++) memcpy(&m[k], raw + mm * k, mm);
        }
#endif
        for (int k = 0; k < rn; k++) set_fret(c, k, m[k], rc == 'w');
        return (int64_t)gword(c, 0);
    }
    case 'E': {
        /* an aggregate of floats from the Mac, its bytes back in a0/a1 (riscv64 returns three or four floats there) */
        uint8_t raw[16] = {0};
#if defined(__aarch64__)
        int m = ra.hk == 'd' ? 8 : 4;
        lg_hf4 r = ((lg_hf4 (*)(LG_GARGS))p)(LG_CARGS);
        for (int k = 0; k < ra.hn && k < 4; k++) memcpy(raw + m * k, &r.f[k], (size_t)m);
#else
        typedef struct { double a, b; } dd;
        dd r = ((dd (*)(LG_GARGS))p)(LG_CARGS); memcpy(raw, &r.a, 8); memcpy(raw + 8, &r.b, 8);
#endif
        uint64_t lo, hi; memcpy(&lo, raw, 8); memcpy(&hi, raw + 8, 8);
#if defined(LA_ISA_RV64)
        c->x[11] = hi;
#else
        c->r[4] = hi;
#endif
        return (int64_t)lo;
    }
    case 'X': {
        if (xsize > sizeof(lg_big)) stop("returns a structure over 256 bytes", f);
        lg_big r = ((lg_big (*)(LG_GARGS))p)(LG_CARGS);
        memcpy((void *)(uintptr_t)xbuf, &r, xsize);
        return (int64_t)xbuf;
    }
    case 'Q': {
        lg_two r = ((lg_two (*)(LG_GARGS))p)(LG_CARGS);
#if defined(LA_ISA_RV64)
        c->x[11] = r.b;
#else
        c->r[4] = r.b;
#endif
        return (int64_t)r.a;
    }
    default:
        return (int64_t)((gfn)p)(LG_CARGS);
    }
}
