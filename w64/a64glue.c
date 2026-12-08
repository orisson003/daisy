/* The 64-bit runtime's machine layer on arm64: what seh.s, the gs: thunks and running the program's code in place do
   on x86-64. Built only for arm64 (tools/daisy64.py --arch arm64).

   - Each module's image is mapped at its own base address at start-up (arm64 programs are position independent, so
     the image cannot be linked there), and the program's code runs as the lifted blocks of that module.
   - a64_go is the dispatcher. An address is a lifted block, a function of ours (its thunk from tools/a64thunks.py
     runs and the dispatcher returns to the caller), a missing import, or the end of a call from here.
   - A call from here into the program (a64_call64) is a "level": it puts its arguments and an end marker on the
     program's stack below the current stack pointer and dispatches until a return reaches the marker. Each level
     keeps a host jump buffer, so an exception or longjmp can resume the program at any frame on the thread.
   - Calls into the program not written through WCALL/GCALL (thread starts, DllMain, TLS callbacks, atexit) jump to
     the program's pages, which are not executable: the fault handler turns the jump into the same level.
   - Exceptions: seh.c's dispatcher and unwinder (plain C over the Windows CONTEXT) are used as they are; the parts
     seh.s does in x86 assembly are done here on the register file. */
#include "w64.h"
#include <TargetConditionals.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#if TARGET_OS_IOS
#include <mach/vm_map.h>
#endif
#include <spawn.h>
extern char **environ;
/* A program that stops on something DAISY cannot run says so on screen, not only in its log: the converted app is
   usually started from Finder, where nobody reads stderr. osascript is started and left running, so the program can
   exit at once; W64_NOALERT=1 (the test farm) keeps the report to stderr. Safe to call from the fault handler: it
   formats into a stack buffer and calls posix_spawn, nothing that takes a lock the faulting code may hold. */
static void a64_alert(const char *what) {
    if (getenv("W64_NOALERT")) return;
#if TARGET_OS_IOS
    fprintf(stderr, "w64: alert: %s\n", what ? what : "");
#else
    char m[600]; size_t k = 0;
    for (const char *q = what; *q && k < 400; q++) m[k++] = (*q == '"' || *q == '\\' || *q == '\n') ? '\'' : *q;
    m[k] = 0;
    char sc[900]; snprintf(sc, sizeof sc, "display alert \"This program stopped\" message \"%s\\n\\nDAISY cannot run this part of the program yet. "
        "Please send NullMoth the program's name and this message.\" as critical", m);
    char *argv[] = {"/usr/bin/osascript", "-e", sc, 0}; pid_t pid; posix_spawn(&pid, argv[0], 0, 0, argv, environ);
#endif
}
const w64_mod *w64_mod_at(uint64_t a), *w64_mod_at_safe(uint64_t a);   /* w64/loader.c; the safe one checks every pointer first */

typedef struct { const w64_mod *m; const a64_mod64 *code; const uint8_t *img; } a64_reg;
extern const a64_reg app_a64[] __attribute__((weak));   /* tools/daisy64.py writes it into mods.c */
__thread char *a64_va;

/* ---------------------------------------------------------------- images */
int w64_map_images(char *err, size_t errcap) {
    if (!app_a64) return 0;
    for (const a64_reg *r = app_a64; r->m; r++) {
        uint64_t n = (r->m->size + 0x3fff) & ~0x3fffull;
#if TARGET_OS_IOS
        /* VM_FLAGS_FIXED without VM_FLAGS_OVERWRITE fails cleanly if anything already occupies the range. */
        vm_address_t dst = (vm_address_t)r->m->base;
        kern_return_t kr = vm_allocate(mach_task_self(), &dst, (vm_size_t)n, VM_FLAGS_FIXED);
        if (kr != KERN_SUCCESS || dst != (vm_address_t)r->m->base) {
            if (err && errcap) snprintf(err, errcap, "%s: address %#llx unavailable (%s)", r->m->name, (unsigned long long)r->m->base, mach_error_string(kr));
            return -1;
        }
        memcpy((void *)dst, r->img, r->m->size);
#else
        /* a hint, never MAP_FIXED: a fixed mapping would silently replace whatever is there already */
        void *p = mmap((void *)r->m->base, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p != (void *)r->m->base) {
            if (p != MAP_FAILED) munmap(p, n);
            if (err && errcap) snprintf(err, errcap, "%s: address %#llx unavailable (got %p)", r->m->name, (unsigned long long)r->m->base, p);
            return -1;
        }
        memcpy(p, r->img, r->m->size);
#endif
    }
    return 0;
}
#ifndef DAISY_EXTERNAL_W64_IMAGES
__attribute__((constructor(101))) static void map_images(void) {
    char err[256] = {0};
    if (w64_map_images(err, sizeof err) != 0) { fprintf(stderr, "w64: %s\n", err); _exit(1); }
}
#endif
static const a64_reg *reg_at(uint64_t a) {
    if (!app_a64) return 0;
    for (const a64_reg *r = app_a64; r->m; r++) if (a - r->m->base < r->m->size) return r;
    return 0;
}

/* ---------------------------------------------------------------- the dispatcher's tables */
typedef void (*blk_t)(cpu_t *);
#define A64_CBN 4096
__attribute__((visibility("hidden"))) uint64_t a64_cbtgt[A64_CBN];
void a64_cbslots(void);
static blk_t block_at(uint64_t a) {
    /* one of the callback entry points below, handed back to the program (the previous filter or handler a Set...
       function returns): it stands for the program's own function */
    if (a - (uint64_t)(uintptr_t)a64_cbslots < 8 * A64_CBN) a = a64_cbtgt[(a - (uint64_t)(uintptr_t)a64_cbslots) / 8];
    /* a small per-thread cache in front of the binary search: most transfers are returns to a few call sites */
    static __thread struct { uint64_t a; blk_t f; } cache[4096];
    unsigned h = (unsigned)((a >> 1) ^ (a >> 13)) & 4095;
    if (cache[h].a == a && cache[h].f) return cache[h].f;
    const a64_reg *r = reg_at(a); if (!r) return 0;
    const a64_entry64 *m = r->code->map; uint32_t lo = 0, hi = r->code->count;
    while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (m[mid].orig < a) lo = mid + 1; else hi = mid; }
    if (lo == r->code->count || m[lo].orig != a) return 0;
    cache[h].a = a; cache[h].f = m[lo].fn;
    return m[lo].fn;
}
static const a64_thunk *g_thk; static unsigned long g_nthk;
static int thk_cmp(const void *a, const void *b) { uintptr_t x = (uintptr_t)((const a64_thunk *)a)->fn, y = (uintptr_t)((const a64_thunk *)b)->fn; return x < y ? -1 : x > y; }
static void thk_init(void) {
    unsigned long n; const a64_thunk *t = (const void *)getsectiondata(&_mh_execute_header, "__DATA", "a64thk", &n);
    a64_thunk *s = malloc(n ? n : 1); if (n) memcpy(s, t, n); g_nthk = n / sizeof *t;
    qsort(s, g_nthk, sizeof *s, thk_cmp); g_thk = s;
}
static const a64_thunk *thunk_at(uint64_t a) {
    static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, thk_init);
    unsigned long lo = 0, hi = g_nthk;
    while (lo < hi) { unsigned long mid = (lo + hi) / 2; if ((uint64_t)(uintptr_t)g_thk[mid].fn < a) lo = mid + 1; else hi = mid; }
    return lo < g_nthk && (uint64_t)(uintptr_t)g_thk[lo].fn == a ? &g_thk[lo] : 0;
}

uint8_t w64_missing_tab[16 * 4096];              /* missing imports: addresses only, never run */
uint8_t w64_tramp_ret[16];                       /* the end marker of an exception handler call (seh.c reads it) */
static uint8_t a64_end[16], a64_fiber_end[16];   /* the end marker of any other call from here; a fiber's return */
uint64_t w64_missing(uint32_t i); void w64_tend(uint32_t);
__attribute__((noreturn)) void w64_raise(void *c, uint32_t code, uint32_t flags, uint32_t n, const uint64_t *p);
__attribute__((noreturn)) void w64_unwind_ex(void *c0, uint64_t target, uint64_t ip, void *r, uint64_t ret);

/* ---------------------------------------------------------------- threads */
typedef struct level { struct level *up; jmp_buf jb; uint64_t entry_rsp; } level;
static __thread cpu_t *t_cpu; static __thread level *t_lv; static __thread xmm_t t_x0;
cpu_t *a64_cpu(void) {
    if (t_cpu) return t_cpu;
    w64_thread_attach();
    cpu_t *c; if (posix_memalign((void **)&c, 64, sizeof *c)) abort(); memset(c, 0, sizeof *c);
    /* the program's own stack: Windows' default reserve is 1 MB; 8 MB on iOS, 64 MB on macOS */
#if TARGET_OS_IOS
    uint64_t n = 8ull << 20;
#else
    uint64_t n = 64ull << 20;
#endif
    uint8_t *s = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (s == MAP_FAILED) { fprintf(stderr, "w64: no memory for a thread stack\n"); _exit(1); }
    uint8_t *teb = w64_teb();
    *(uint64_t *)(teb + 0x08) = (uint64_t)(s + n); *(uint64_t *)(teb + 0x10) = (uint64_t)s;   /* stack base and limit */
    c->r[4] = (uint64_t)(s + n) - 64;
    c->fsbase = (uint64_t)teb; c->mxcsr = 0x1f80; c->fcw = 0x27f;
    for (int k = 0; k < 8; k++) c->ftag[k] = 1;
    t_cpu = c;
    return c;
}

void a64_go(cpu_t *c);
/* one level: a call from here into the program (or to a function of ours by its address) */
static uint64_t run(uint64_t fn, int n, const uint64_t *args, const uint8_t *marker) {
    cpu_t *c = a64_cpu(); cpu_t save = *c;
    uint64_t sp = ((c->r[4] - 256) & ~15ull) - 8 * (uint64_t)(n > 4 ? (n + 1) & ~1 : 4);
    for (int k = 4; k < n; k++) ST64(0, sp + 8 * k, args[k]);
    sp -= 8; ST64(0, sp, (uint64_t)(uintptr_t)marker);
    static const int reg[4] = {1, 2, 8, 9};
    for (int k = 0; k < 4; k++) { c->r[reg[k]] = k < n ? args[k] : 0; memset(&c->x[k], 0, 16); if (k < n) c->x[k].q[0] = args[k]; }
    c->r[4] = sp; c->eip = fn; c->depth++;
    level lv; lv.up = t_lv; lv.entry_rsp = sp; t_lv = &lv;
    _setjmp(lv.jb);                              /* (no signal mask: a system call per callback) a resume (exception, longjmp) into this level comes back here */
    a64_go(t_cpu);
    t_lv = lv.up;
    uint64_t rax = t_cpu->r[0]; t_x0 = t_cpu->x[0];
    *t_cpu = save;
    return rax;
}
uint64_t a64_call64(uint64_t fn, int n, const uint64_t *args) { return run(fn, n, args, a64_end); }
/* continue the program at the state in the register file, on whichever level holds that stack frame */
static __attribute__((noreturn)) void resume(cpu_t *c) {
    level *l = t_lv;
    while (l && c->r[4] >= l->entry_rsp) l = l->up;
    if (!l) { fprintf(stderr, "w64: resume at %#llx: no call level holds stack %#llx\n", (unsigned long long)c->eip, (unsigned long long)c->r[4]); _exit(71); }
    t_lv = l; _longjmp(l->jb, 1);
}

/* ---------------------------------------------------------------- the dispatcher */
static __attribute__((noreturn)) void no_code(cpu_t *c, uint64_t a) {
    fprintf(stderr, "w64: no code at %#llx (rsp %#llx, return address %#llx)\n", (unsigned long long)a, (unsigned long long)c->r[4], (unsigned long long)LD64(0, c->r[4]));
    fflush(0); _exit(73);
}
void a64_go(cpu_t *c) {
    for (;;) {
        uint64_t a = c->eip;
        blk_t f = block_at(a);
        if (f) MUSTTAIL return f(c);
        if (a == (uintptr_t)a64_end || a == (uintptr_t)w64_tramp_ret) return;
        const a64_thunk *t = thunk_at(a);
        if (t) {
            static int tr = -1; if (tr < 0) tr = getenv("W64_ITRACE") != 0;   /* debugging aid: every Windows call, its first arguments and result */
            if (tr) { uint64_t a1 = c->r[1], a2 = c->r[2]; t->thunk(c); fprintf(stderr, "w64: call %s(%#llx, %#llx) = %#llx from %#llx\n", t->name ? t->name : "?",
                (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)c->r[0], (unsigned long long)LD64(0, c->r[4])); }
            else t->thunk(c);
            c->eip = LD64(0, c->r[4]); c->r[4] += 8; continue; }
        if (a - (uintptr_t)w64_missing_tab < sizeof w64_missing_tab) {
            c->r[0] = w64_missing((uint32_t)((a - (uintptr_t)w64_missing_tab) / 16));
            c->eip = LD64(0, c->r[4]); c->r[4] += 8; continue;
        }
        if (a == (uintptr_t)a64_fiber_end) { w64_tend(0); pthread_exit(0); }
        no_code(c, a);
    }
}

/* ---------------------------------------------------------------- the Windows CONTEXT */
#define CTX_REG(x, k) (*(uint64_t *)((x) + 0x78 + 8 * (k)))
#define CTX_RIP(x) (*(uint64_t *)((x) + 0xf8))
static void to_ctx(const cpu_t *c, uint8_t *x, uint64_t rip, uint64_t rsp) {
    memset(x, 0, 0x4d0);
    *(uint32_t *)(x + 0x30) = 0x10000f; *(uint32_t *)(x + 0x34) = c->mxcsr;
    *(uint16_t *)(x + 0x38) = 0x33; *(uint16_t *)(x + 0x42) = 0x2b;
    *(uint32_t *)(x + 0x44) = f_all(c->fop, c->fres, c->fa, c->fb, c->fcf) | 0x202 | c->df << 10;
    for (int k = 0; k < 16; k++) CTX_REG(x, k) = c->r[k];
    CTX_REG(x, 4) = rsp; CTX_RIP(x) = rip;
    *(uint16_t *)(x + 0x100) = c->fcw; *(uint32_t *)(x + 0x100 + 24) = c->mxcsr;
    memcpy(x + 0x1a0, c->x, 256);
}
static void from_ctx(cpu_t *c, const uint8_t *x) {
    for (int k = 0; k < 16; k++) c->r[k] = CTX_REG(x, k);
    c->eip = CTX_RIP(x); c->mxcsr = *(const uint32_t *)(x + 0x34);
    uint32_t fl = *(const uint32_t *)(x + 0x44);
    c->fop = FOP(F_RAW, 2); c->fres = fl & FL_ARITH; c->fa = c->fb = 0; c->df = (fl >> 10) & 1;
    memcpy(c->x, x + 0x1a0, 256);
}
/* a function of ours called by the program, which needs the program's registers rather than its arguments */
#define RAW(nm) static void raw_##nm(cpu_t *c); void nm(void) { abort(); } \
    __attribute__((used, section("__DATA,a64thk"))) static const a64_thunk r_##nm = {(void *)nm, raw_##nm, #nm}; static void raw_##nm(cpu_t *c)
/* the caller's state after the call returns: what Windows' RtlCaptureContext and RaiseException record */
static void caller_ctx(cpu_t *c, uint8_t *x) { to_ctx(c, x, LD64(0, c->r[4]), c->r[4] + 8); }
RAW(w64_RtlCaptureContext) { caller_ctx(c, (uint8_t *)(uintptr_t)c->r[1]); }
RAW(w64_RaiseException) {
    uint8_t *x = aligned_alloc(16, 0x500); caller_ctx(c, x);
    w64_raise(x, (uint32_t)c->r[1], (uint32_t)c->r[2], (uint32_t)c->r[8], (const uint64_t *)(uintptr_t)c->r[9]);
}
RAW(w64_RtlUnwindEx) {
    uint8_t *x = aligned_alloc(16, 0x500); caller_ctx(c, x);
    w64_unwind_ex(x, c->r[1], c->r[2], (void *)(uintptr_t)c->r[8], c->r[9]);
}
void w64_restore(void *x) { cpu_t *c = a64_cpu(); from_ctx(c, x); resume(c); }
uint64_t w64_call_handler(uint64_t fn, const void *a, uint64_t b, void *cc, void *d, void *resume_ctx) {
    const uint64_t args[6] = {(uintptr_t)a, b, (uintptr_t)cc, (uintptr_t)d, 0, (uintptr_t)resume_ctx};
    return run(fn, 6, args, w64_tramp_ret);
}
/* the Windows x64 jump buffer: frame, rbx, rsp, rbp, rsi, rdi, r12-r15, rip, mxcsr, fpu control, xmm6-15 */
RAW(w64_setjmp) {
    uint8_t *b = (uint8_t *)(uintptr_t)c->r[1]; static const int k[] = {3, 4, 5, 6, 7, 12, 13, 14, 15};
    *(uint64_t *)b = c->r[2];
    for (int i = 0; i < 9; i++) *(uint64_t *)(b + 8 + 8 * i) = c->r[k[i]];
    *(uint64_t *)(b + 16) = c->r[4] + 8; *(uint64_t *)(b + 80) = LD64(0, c->r[4]);
    *(uint32_t *)(b + 88) = c->mxcsr; *(uint16_t *)(b + 92) = c->fcw;
    memcpy(b + 96, &c->x[6], 160);
    c->r[0] = 0;
}
RAW(w64_longjmp) {
    const uint8_t *b = (const uint8_t *)(uintptr_t)c->r[1]; static const int k[] = {3, 4, 5, 6, 7, 12, 13, 14, 15};
    uint32_t v = (uint32_t)c->r[2];
    for (int i = 0; i < 9; i++) c->r[k[i]] = *(const uint64_t *)(b + 8 + 8 * i);
    c->mxcsr = *(const uint32_t *)(b + 88); c->fcw = *(const uint16_t *)(b + 92);
    memcpy(&c->x[6], b + 96, 160);
    c->r[0] = v ? v : 1; c->eip = *(const uint64_t *)(b + 80);
    resume(c);
}

/* ---------------------------------------------------------------- what lifted code calls */
void a64_unimpl(cpu_t *c, greg_t a, const char *what) {
    /* the line goes out before anything that could fault: the module lookup once faulted here (sqlite3, pcmpistri) and the
       program hung in the fault handler instead of reporting */
    char b[600]; int n = snprintf(b, sizeof b, "w64: instruction not lifted at %#llx: %s\n", (unsigned long long)a, what);
    if (n > 0) write(2, b, n < (int)sizeof b ? (size_t)n : sizeof b - 1);
    const w64_mod *m = w64_mod_at_safe(a);
    n = snprintf(b, sizeof b, "an instruction DAISY cannot translate yet (%s, at %s+%#llx)", what, m ? m->name : "?", m ? (unsigned long long)(a - m->base) : (unsigned long long)a);
    if (n > 0) { write(2, "w64: ", 5); write(2, b, n < (int)sizeof b ? (size_t)n : sizeof b - 1); write(2, "\n", 1); }
    a64_alert(b);
    (void)c; fflush(0); _exit(74);
}
void a64_trap(cpu_t *c, greg_t a, int kind) {
    /* int3, ud2, a division fault: a Windows exception at that instruction, as the processor would raise it */
    static const uint32_t code[] = {0x80000003, 0xc000001d, 0xc000001d, 0xc0000094};
    uint32_t k = kind >= 0 && kind < 4 ? code[kind] : 0xc000001d;
    if (kind == 0 && LD8(0, a) == 0xcd && LD8(0, a + 1) == 0x29) {
        fprintf(stderr, "w64: the program stopped itself (fast fail %llu) at %#llx\n", (unsigned long long)c->r[1], (unsigned long long)a);
        /* the stack can end a few hundred bytes above rsp (a failure in startup code): read only mapped pages,
           or the scan itself faults and the report is lost */
        uint64_t s = c->r[4], e = (s & ~0xfffull) + 0x1000;
        {   /* msync says "mapped", not "readable": a guard page passes it. A pipe write fails with EFAULT instead of faulting */
            int pf[2]; char t;
            if (pipe(pf) == 0) { while (e - s < 0x8000 && write(pf[1], (void *)e, 1) == 1) { e += 0x1000; read(pf[0], &t, 1); } close(pf[0]); close(pf[1]); } }
        if (getenv("W64_EXC")) { /* a debugging aid: the raw stack goes to $W64_EXC_DUMP (rsp first) */
            fprintf(stderr, "w64:   rsp %#llx rbp %#llx, %llu stack bytes\n", (unsigned long long)s, (unsigned long long)c->r[5], (unsigned long long)(e - s));
            const char *dp = getenv("W64_EXC_DUMP"); FILE *df = dp ? fopen(dp, "wb") : 0;
            if (df) { fwrite(&s, 8, 1, df); fwrite((void *)s, 1, e - s, df); fclose(df); } }
        if (getenv("W64_EXC"))   /* the return addresses still on the stack, newest first */
            for (int i = 0, k = 0; i < (int)((e - s) / 8) && k < 24; i++) { uint64_t v = ((uint64_t *)c->r[4])[i]; const w64_mod *m = w64_mod_at(v);
                if (m) { fprintf(stderr, "w64:   [rsp+%#x] %s+%#llx\n", i * 8, m->name, (unsigned long long)(v - m->base)); k++; } }
        fflush(0); _exit(71); }
    if (kind == 0 && LD8(0, a) != 0xcc) k = 0xc000001d;
    if (kind == 1) { fprintf(stderr, "w64: a branch at %#llx leaves the program's code\n", (unsigned long long)a); fflush(0); _exit(72); }
    uint8_t *x = aligned_alloc(16, 0x500); to_ctx(c, x, a, c->r[4]);
    w64_raise(x, k, 0, 0, 0);
}
/* AVX, AVX2, FMA, BMI1 and BMI2 are offered only when every lifted image lifted every VEX instruction it holds: the
   lifter marks one that did not, and a program would take its AVX path into an instruction that traps */
static int a64_avx(void) {
    if (!app_a64) return 0;
    for (const a64_reg *r = app_a64; r->m; r++) if (r->code && r->code->novex) return 0;
    return 1;
}
void a64_cpuid(cpu_t *c) {
    /* what the lifter implements: SSE and SSE2 (with cmpxchg16b, popcnt and lzcnt, which it lifts too) */
    uint32_t leaf = (uint32_t)c->r[0], a = 0, b = 0, cx = 0, d = 0;
    int avx = a64_avx();
    if (leaf == 0) { a = avx ? 7 : 1; b = 0x756e6547; d = 0x49656e69; cx = 0x6c65746e; }
    /* edx: fpu tsc cx8 cmov fxsr sse sse2. NOT mmx (bit 23): the lifter has no MMX registers, and SDL2 picks its MMX
       blitters when the bit is set (NXEngine on arm64 stopped at the first emms) */
    /* ecx: sse3 (0), ssse3 (9), cx16 (13), sse4.1 (19), popcnt (23). Not sse4.2 (20): pcmpestri/pcmpistri are not lifted yet
       (crc32 and pcmpgtq are). tests/arm64/certify.py proves every one of these against x86 */
    else if (leaf == 1) { a = 0x000306a9; b = 0x00010800; cx = 1u << 0 | 1u << 9 | 1u << 13 | 1u << 19 | 1u << 23; d = 0x00008111 | 1u << 24 | 1u << 25 | 1u << 26;
        if (avx) cx |= 1u << 12 | 1u << 26 | 1u << 27 | 1u << 28; }   /* fma xsave osxsave avx (xgetbv answers 7) */
    else if (leaf == 7 && avx && (uint32_t)c->r[1] == 0) b = 1u << 3 | 1u << 5 | 1u << 8;   /* bmi1 avx2 bmi2 */
    else if (leaf == 0x80000000) a = 0x80000001;
    else if (leaf == 0x80000001) { cx = 1u << 5; d = 1u << 20 | 1u << 29; }
    c->r[0] = a; c->r[3] = b; c->r[1] = cx; c->r[2] = d;
}
uint64_t a64_rdtsc(void) { return mach_absolute_time(); }
void a64_fx(cpu_t *c, int op) { (void)op; a64_unimpl(c, c->eip, "x87 operation"); }

/* ---------------------------------------------------------------- fibers: a fiber is a saved register file */
void *a64_fiber_new(uint64_t top, uint64_t fn, uint64_t arg) {
    cpu_t *f; if (posix_memalign((void **)&f, 64, sizeof *f)) return 0;
    *f = *a64_cpu();
    uint64_t sp = (top - 0x40) & ~15ull;
    ST64(0, sp - 8, (uintptr_t)a64_fiber_end); ST64(0, sp - 16, fn);
    f->r[4] = sp - 16; f->r[1] = arg;            /* the switch "returns" into fn, whose own return ends the thread */
    return f;
}
/* called from SwitchToFiber's body: the dispatcher's return after it pops the new fiber's return address */
void a64_fiber_switch(void **save, void *to) {
    cpu_t *c = a64_cpu();
    if (!*save && posix_memalign(save, 64, sizeof *c)) abort();
    memcpy(*save, c, sizeof *c); memcpy(c, to, sizeof *c);
}

/* ---------------------------------------------------------------- calls into the program from typed pointers */
uint64_t a64_fault_call(uint64_t fn, const uint64_t *x) { return run(fn, 8, x, a64_end); }
double a64_fault_x0(void) { return t_x0.g[0]; }
void a64_fault_tramp(void);
__asm__(".text\n.p2align 2\n.globl _a64_fault_tramp\n_a64_fault_tramp:\n"
        " stp x29, x30, [sp, #-16]!\n mov x29, sp\n sub sp, sp, #64\n"
        " stp x0, x1, [sp]\n stp x2, x3, [sp, #16]\n stp x4, x5, [sp, #32]\n stp x6, x7, [sp, #48]\n"
        " mov x0, x16\n mov x1, sp\n bl _a64_fault_call\n str x0, [sp]\n bl _a64_fault_x0\n ldr x0, [sp]\n"
        " add sp, sp, #64\n ldp x29, x30, [sp], #16\n ret\n");
/* A function pointer of the program passed to one of our functions as a typed callback (qsort's comparator, a thread
   start, an enumeration callback): the thunk swaps it for one of these native entry points, which loads the program's
   address and makes the same call the fault handler would, without the fault. A signal costs microseconds and
   qsort calls its comparator once per comparison. The slots are fixed code (no executable memory is made at run
   time) and are never reused: a program has few distinct callbacks. When they run out the pointer stays as it was
   and the call takes the fault path. */
__asm__(".text\n.p2align 2\n.globl _a64_cbslots\n_a64_cbslots:\n"
        ".set a64cbn, 0\n.rept 4096\n movz x16, #a64cbn\n b La64cb\n.set a64cbn, a64cbn + 1\n.endr\n"
        "La64cb:\n b _a64_slot_tramp\n");
/* a slot's call: x0-x7 and d0-d7 as the native caller left them (arm64 numbers integer and floating point arguments
   separately); the callback's type (bit k set = argument k is floating point) puts each in its Windows position */
static uint8_t a64_cbmask[A64_CBN];
uint64_t a64_slot_call(uint64_t i, const uint64_t *x, const uint64_t *d) {
    uint64_t a[8]; a64_cb_args(a64_cbmask[i], x, d, a);
    return run(a64_cbtgt[i], 8, a, a64_end);
}
__asm__(".text\n.p2align 2\n_a64_slot_tramp:\n"
        " stp x29, x30, [sp, #-16]!\n mov x29, sp\n sub sp, sp, #128\n"
        " stp x0, x1, [sp]\n stp x2, x3, [sp, #16]\n stp x4, x5, [sp, #32]\n stp x6, x7, [sp, #48]\n"
        " stp d0, d1, [sp, #64]\n stp d2, d3, [sp, #80]\n stp d4, d5, [sp, #96]\n stp d6, d7, [sp, #112]\n"
        " mov x0, x16\n mov x1, sp\n add x2, sp, #64\n bl _a64_slot_call\n str x0, [sp]\n bl _a64_fault_x0\n ldr x0, [sp]\n"
        " add sp, sp, #128\n ldp x29, x30, [sp], #16\n ret\n");
void *a64_cb(void *p) { return a64_cbm(p, 0); }
void *a64_cbm(void *p, unsigned mask) {
    static uint64_t key[2 * A64_CBN]; static uint16_t val[2 * A64_CBN]; static uint32_t used; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    uint64_t a = (uint64_t)(uintptr_t)p;
    if (!a || !reg_at(a)) return p;                       /* ours, or null */
    unsigned h = (unsigned)((a >> 2) ^ (a >> 15)) & (2 * A64_CBN - 1);
    for (unsigned k = h;; k = (k + 1) & (2 * A64_CBN - 1)) {
        uint64_t q = __atomic_load_n(&key[k], __ATOMIC_ACQUIRE);
        if (q == a) return (char *)a64_cbslots + 8 * val[k];
        if (!q) break;
    }
    pthread_mutex_lock(&mu);
    void *r = p;
    for (unsigned k = h;; k = (k + 1) & (2 * A64_CBN - 1)) {
        if (key[k] == a) { r = (char *)a64_cbslots + 8 * val[k]; break; }
        if (key[k]) continue;
        if (used < A64_CBN) {
            a64_cbtgt[used] = a; a64_cbmask[used] = (uint8_t)mask; val[k] = (uint16_t)used;
            __atomic_store_n(&key[k], a, __ATOMIC_RELEASE);  /* published after its slot is filled */
            r = (char *)a64_cbslots + 8 * used++;
        }
        break;
    }
    pthread_mutex_unlock(&mu);
    return r;
}
/* a memory fault in lifted code: the lifter stored the registers and the instruction's address in cpu_t before the
   access (lift_a64.py, precise state), so this is the context Windows gives the handler for an access violation */
static __thread uint64_t t_av[2];
static __attribute__((noreturn)) void a64_fault_av(cpu_t *c) {
    uint64_t info[2] = {t_av[0], t_av[1]};
    a64_ulock_drop_mine();
    uint8_t *x = aligned_alloc(16, 0x500); to_ctx(c, x, c->eip, c->r[4]);
    w64_raise(x, 0xc0000005, 0, 2, info);
}
static int in_lifted(uint64_t pc) {
    static uint64_t lo, hi;
    extern void a64lift_begin(void) __attribute__((weak_import)), a64lift_end(void) __attribute__((weak_import));
    if (!hi && a64lift_begin && a64lift_end) { lo = (uint64_t)(uintptr_t)a64lift_begin; hi = (uint64_t)(uintptr_t)a64lift_end; }   /* the run tools/daisy64.py links */
    if (!hi) { unsigned long n = 0; uint8_t *t = getsectiondata(&_mh_execute_header, "__TEXT", "__a64lift", &n); lo = (uint64_t)(uintptr_t)t; hi = lo + n; }
    return pc >= lo && pc < hi;
}
static struct sigaction g_prev[32];
static void on_fault(int s, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_; uint64_t pc = uc->uc_mcontext->__ss.__pc;
    if ((uint64_t)(uintptr_t)si->si_addr == pc && reg_at(pc)) {
        /* a jump to the program's code from ours: run it as a call from here, then return where the jump would */
        uc->uc_mcontext->__ss.__x[16] = pc; uc->uc_mcontext->__ss.__pc = (uint64_t)(uintptr_t)a64_fault_tramp;
        return;
    }
    if (t_cpu && t_lv && in_lifted(pc)) {
        /* ESR's WnR bit (ISS bit 6) says a write; Windows' first parameter is 0 for a read, 1 for a write */
        t_av[0] = (uc->uc_mcontext->__es.__esr >> 6) & 1; t_av[1] = (uint64_t)(uintptr_t)si->si_addr;
        uc->uc_mcontext->__ss.__x[0] = (uint64_t)(uintptr_t)t_cpu; uc->uc_mcontext->__ss.__pc = (uint64_t)(uintptr_t)a64_fault_av;
        return;
    }
    /* a fault inside this handler (SA_NODEFER lets it re-enter) ends the program with what is known, never a loop:
       sqlite3 once spun here for good, with SIGSEGV blocked, re-faulting on a module lookup */
    static __thread int depth; if (depth++) { static const char t[] = "w64: a second fault while reporting a fault; stopping\n"; write(2, t, sizeof t - 1); _exit(139); }
    const w64_mod *m = t_cpu ? w64_mod_at_safe(t_cpu->eip) : 0;
    /* snprintf + write, never fprintf: the fault can land inside a stdio call that holds stderr's lock (NXEngine on
       arm64 faulted inside the unlifted-instruction report), and fprintf here then waits on it forever */
    char b[400]; int n = snprintf(b, sizeof b, "w64: fault (signal %d) at %#llx, address %p; the program was last dispatched at %#llx (%s+%#llx)\n", s,
            (unsigned long long)pc, si->si_addr, t_cpu ? (unsigned long long)t_cpu->eip : 0ull, m ? m->name : "?", m && t_cpu ? (unsigned long long)(t_cpu->eip - m->base) : 0ull);
    if (n > 0) write(2, b, n < (int)sizeof b ? (size_t)n : sizeof b - 1);
    n = snprintf(b, sizeof b, "it crashed (signal %d) in %s+%#llx", s, m ? m->name : "DAISY's runtime", m && t_cpu ? (unsigned long long)(t_cpu->eip - m->base) : (unsigned long long)pc);
    if (n > 0) a64_alert(b);
    depth = 0; sigaction(s, &g_prev[s], 0);
}
void w64_seh_thread(void) { stack_t ss = {malloc(65536), 65536, 0}; sigaltstack(&ss, 0); }
void w64_seh_init(void) {
    struct sigaction a = {0}; a.sa_sigaction = on_fault; a.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER; sigemptyset(&a.sa_mask);
    int s[] = {SIGSEGV, SIGBUS}; for (int i = 0; i < 2; i++) sigaction(s[i], &a, &g_prev[s[i]]);
}
