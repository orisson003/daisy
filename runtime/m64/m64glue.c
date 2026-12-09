/* m64: the machine layer for a lifted 64-bit Intel Mac program on Apple silicon (runtime/m64/m64.h).

   - Each thread that runs program code has a register file (cpu_t) and a program stack of its own (8 MB, as a Mac
     thread's main stack). The program's code is the lifted blocks; a64_go dispatches every indirect branch, return and
     call to an address that is not a block start.
   - An address that is a host function: the program called one of the Mac's libraries (through its import slot, a
     function pointer it was handed, a block's invoke). A typed adapter runs when the loader knew the function
     (m64_native_add); otherwise the untyped call, which is exact for scalar arguments (both conventions number
     integer and floating-point arguments separately).
   - A call from here into the program (m64_call) is a "level": its arguments and an end marker go on the program's
     stack below the current stack pointer, and the dispatcher runs until a return reaches the marker. Each level
     keeps a host jump buffer, so longjmp can resume the program at any frame on the thread.
   - The Mac calling a program address: through a pool entry (m64_callback, for function pointers the adapters
     recognise) or by jumping there, which faults (the pages are not executable) and the fault handler moves it into
     the same entry. */
#include "m64.h"
#include <mach-o/getsect.h>
#include <errno.h>
#include <sys/sysctl.h>
#include <dlfcn.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <mach/mach_time.h>

int m64_trace;
void m64_die(const char *fmt, ...) {
    char b[700]; va_list ap; va_start(ap, fmt); int n = vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    if (n > 0) { write(2, "m64: ", 5); write(2, b, n < (int)sizeof b ? (size_t)n : sizeof b - 1); write(2, "\n", 1); }
    _exit(70);
}
int m64_in_image(uint64_t a) { return m64_image_of(a) != 0; }

/* ---------------------------------------------------------------- the block map */
typedef void (*blk_t)(cpu_t *);
static blk_t block_at(uint64_t a) {
    const m64_image *I = m64_image_of(a);
    const a64_mod64 *m = I ? I->code : 0;
    if (!m || !m->count || a < m->map[0].orig) return 0;
    uint32_t lo = 0, hi = m->count;
    while (lo < hi) { uint32_t k = (lo + hi) / 2; if (m->map[k].orig < a) lo = k + 1; else hi = k; }
    return lo < m->count && m->map[lo].orig == a ? m->map[lo].fn : 0;
}

/* ---------------------------------------------------------------- host functions the program calls */
typedef struct { uint64_t k; int32_t sig; m64_raw raw; } nat;
static nat *g_nat; static uint64_t g_natcap, g_natn;
static pthread_rwlock_t g_natl = PTHREAD_RWLOCK_INITIALIZER;
static uint64_t nh(uint64_t k) { k ^= k >> 33; k *= 0xff51afd7ed558ccdULL; k ^= k >> 33; return k; }
static void nat_put(uint64_t k, int32_t sig, m64_raw raw) {
    if (!k) return;
    pthread_rwlock_wrlock(&g_natl);
    if ((g_natn + 1) * 2 > g_natcap) {
        nat *o = g_nat; uint64_t oc = g_natcap; g_natcap = oc ? oc * 2 : 4096; g_nat = calloc(g_natcap, sizeof *g_nat); g_natn = 0;
        for (uint64_t i = 0; i < oc; i++) if (o[i].k) { uint64_t j = nh(o[i].k) & (g_natcap - 1); while (g_nat[j].k) j = (j + 1) & (g_natcap - 1); g_nat[j] = o[i]; g_natn++; }
        free(o);
    }
    uint64_t j = nh(k) & (g_natcap - 1);
    while (g_nat[j].k && g_nat[j].k != k) j = (j + 1) & (g_natcap - 1);
    if (!g_nat[j].k) g_natn++;
    /* a raw handler (setjmp, the message senders) wins over a typed one for the same address */
    if (g_nat[j].k == k && g_nat[j].raw && !raw) { pthread_rwlock_unlock(&g_natl); return; }
    g_nat[j].k = k; g_nat[j].sig = sig; g_nat[j].raw = raw;
    pthread_rwlock_unlock(&g_natl);
}
static int nat_get(uint64_t k, nat *out) {
    int r = 0;
    pthread_rwlock_rdlock(&g_natl);
    if (g_natcap) { uint64_t j = nh(k) & (g_natcap - 1); while (g_nat[j].k) { if (g_nat[j].k == k) { *out = g_nat[j]; r = 1; break; } j = (j + 1) & (g_natcap - 1); } }
    pthread_rwlock_unlock(&g_natl);
    return r;
}
void m64_native_add(uint64_t f, int32_t sig) { nat_put(f, sig, 0); }
/* a typed entry for a host function found at run time (dlsym), unless it is already known (an import's, a raw one) */
void m64_native_typed(uint64_t f, int32_t sig) { nat n; if (!nat_get(f, &n)) nat_put(f, sig, 0); }
void m64_raw_add(uint64_t f, m64_raw raw) { nat_put(f, -1, raw); }
/* a raw handler by the name the program imports: the host function's address when the Mac has the name, else an
   address of ours that stands for it (objc_msgSend_stret and objc_msgSend_fpret exist on x86-64 only) */
static struct { const char *n; uint64_t k; } g_rawn[128]; static int g_nrawn; static uint8_t g_rawkeys[128];
static uint64_t raw_reg(const char *name, m64_raw raw, int own) {
    void *f = own ? 0 : dlsym(RTLD_DEFAULT, name);
    if (g_nrawn >= 128) m64_die("more raw handlers than the table holds (%s)", name);
    uint64_t k = f ? (uint64_t)(uintptr_t)f : (uint64_t)(uintptr_t)&g_rawkeys[g_nrawn];
    g_rawn[g_nrawn].n = name; g_rawn[g_nrawn].k = k; g_nrawn++;
    m64_raw_add(k, raw);
    return k;
}
uint64_t m64_raw_name(const char *name, m64_raw raw) { return raw_reg(name, raw, 0); }
/* a handler for an imported NAME only, keyed apart from the Mac function of that name: the 32-bit-inode stat is the
   program's plain "stat", while stat$INODE64 (and a pointer the program got to the Mac's stat) stays the Mac's */
uint64_t m64_raw_name_only(const char *name, m64_raw raw) { return raw_reg(name, raw, 1); }
uint64_t m64_raw_key(const char *name) { for (int i = 0; i < g_nrawn; i++) if (!strcmp(g_rawn[i].n, name)) return g_rawn[i].k; return 0; }

/* ---------------------------------------------------------------- threads and levels */
typedef struct level { struct level *up; jmp_buf jb; uint64_t entry_rsp; } level;
static __thread cpu_t *t_cpu; static __thread level *t_lv;
static uint8_t m64_end[16] __attribute__((aligned(16)));   /* the return address of a call from here: never code */
uint64_t m64_end_marker(void) { return (uint64_t)(uintptr_t)m64_end; }
/* a signal for this thread waits here until the program's registers are all in cpu_t (m64_sig_deliver) */
static __thread volatile uint32_t t_sigflag;
static volatile uint32_t *g_first_flag;           /* the first program thread's flag: a signal for no thread of the program's goes there */
static void sig_deliver(cpu_t *c);
static uint64_t tsd_base(void) { uint64_t v; __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(v)); return v & ~7ull; }
cpu_t *m64_cpu(void) {
    if (t_cpu) return t_cpu;
    cpu_t *c; if (posix_memalign((void **)&c, 64, sizeof *c)) abort();
    memset(c, 0, sizeof *c);
    uint64_t n = 8ull << 20; uint8_t *s = mmap(0, n + 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (s == MAP_FAILED) m64_die("no memory for a thread's program stack");
    mprotect(s, 0x4000, PROT_NONE);              /* a guard page under it: an overflow faults */
    /* below the top by more than any call reads above its stack pointer: the untyped call takes the program's next ten
       stack words whether the callee has them or not (88 bytes above sp), and with 64 bytes left an initializer's
       first call to the Mac read past the stack's mapping and faulted before main (Transmission) */
    c->r[4] = (uint64_t)(uintptr_t)(s + 0x4000 + n) - 1024;
    /* %gs: the Mac's thread-specific data on x86-64; the same slots (pthread_self, errno, ...) are this thread's */
    c->fsbase = tsd_base();
    c->mxcsr = 0x1f80; c->fcw = 0x37f;
    for (int k = 0; k < 8; k++) c->ftag[k] = 1;
    c->poll = &t_sigflag;                        /* lifted loops poll it at their back-edges (a64_safepoint) */
    if (!g_first_flag) g_first_flag = &t_sigflag;
    t_cpu = c;
    return c;
}

static __attribute__((noreturn)) void resume(cpu_t *c);
void m64_resume(cpu_t *c) { resume(c); }
static __attribute__((noreturn)) void resume(cpu_t *c) {
    level *l = t_lv;
    while (l && c->r[4] > l->entry_rsp) l = l->up;   /* a frame at the level's own entry (it returns to the end marker) is in it */
    if (!l) m64_die("resume at %#llx: no call level holds stack %#llx", (unsigned long long)c->eip, (unsigned long long)c->r[4]);
    t_lv = l; _longjmp(l->jb, 1);
}

/* a level left by an exception (the program had no handler for it below this call): the register file and the level
   chain are put back, as a return would (the cleanup runs during the Mac's unwind; this file is built with
   -fexceptions) */
typedef struct { cpu_t *c; cpu_t *save; level *up; int done; } callguard;
static void callguard_end(callguard *g) { if (!g->done) { t_lv = g->up; *g->c = *g->save; } }
/* st(0) as the call left it: a long double result is there, and the caller's x87 file is put back below */
__thread double m64_call_st0;
/* the xmm registers' upper halves: in, for a callback's 16-byte vectors (set just before the call, read once); out,
   xmm0's and xmm1's, for a vector result */
__thread const uint64_t *m64_call_fahi; __thread uint64_t m64_call_xhi[2];
uint64_t m64_call(uint64_t fn, int ni, const uint64_t *ia, int nf, const uint64_t *fa, int ns, const uint64_t *sa,
                  uint64_t *x0, uint64_t *x1, uint64_t *rdx) {
    cpu_t *c = m64_cpu(); cpu_t save = *c;
    callguard cg __attribute__((cleanup(callguard_end))) = {c, &save, t_lv, 0};
    /* below the caller's frame and its red zone (128 bytes the SysV ABI lets a leaf function use under rsp) */
    uint64_t sp = (c->depth ? c->r[4] - 256 : c->r[4]) & ~15ull;
    int nstk = (ni > 6 ? ni - 6 : 0) + (ns > 0 ? ns : 0);
    sp -= 8ull * (uint64_t)nstk; sp &= ~15ull;
    for (int k = 6; k < ni; k++) ST64(0, sp + 8ull * (uint64_t)(k - 6), ia[k]);
    for (int k = 0; k < ns; k++) ST64(0, sp + 8ull * (uint64_t)((ni > 6 ? ni - 6 : 0) + k), sa[k]);
    static const int gpr[6] = {7, 6, 2, 1, 8, 9};
    for (int k = 0; k < 6; k++) c->r[gpr[k]] = k < ni ? ia[k] : 0;
    const uint64_t *hi = m64_call_fahi; m64_call_fahi = 0;
    for (int k = 0; k < 8; k++) { c->x[k].q[0] = k < nf ? fa[k] : 0; c->x[k].q[1] = hi && k < nf ? hi[k] : 0; }
    c->r[0] = (uint64_t)(nf < 8 ? nf : 8);       /* al: the vector registers a variadic callee reads */
    sp -= 8; ST64(0, sp, (uint64_t)(uintptr_t)m64_end);
    c->r[4] = sp; c->eip = fn; c->df = 0; c->depth++;
    level lv; lv.up = t_lv; lv.entry_rsp = sp; t_lv = &lv;
    _setjmp(lv.jb);                              /* a longjmp into this level comes back here and runs on */
    a64_go(t_cpu);
    t_lv = lv.up;
    c = t_cpu;
    uint64_t r = c->r[0];
    if (x0) *x0 = c->x[0].q[0];
    if (x1) *x1 = c->x[1].q[0];
    if (rdx) *rdx = c->r[2];
    uint32_t mx = c->mxcsr; uint16_t cw = c->fcw;
    m64_call_st0 = c->ftag[c->top] ? 0.0 : c->st[c->top];
    m64_call_xhi[0] = c->x[0].q[1]; m64_call_xhi[1] = c->x[1].q[1];
    *c = save; c->mxcsr = mx; c->fcw = cw;
    cg.done = 1;
    return r;
}

/* ---------------------------------------------------------------- the untyped call (asm) */
/* m64_gcall(fn, x[9], d[8], stk[8], out[4]): x0-x8 and d0-d7 loaded (x8: where a result returned in memory goes),
   eight stack words, the call; x0 x1 d0 d1 back */
void m64_gcall(void *fn, const uint64_t *x, const uint64_t *d, const uint64_t *stk, uint64_t *out);
/* with call frame information: an exception the callee throws unwinds through it to the guard (m64exc.mm) */
__asm__(".text\n.p2align 2\n.globl _m64_gcall\n_m64_gcall:\n .cfi_startproc\n"
        " stp x29, x30, [sp, #-32]!\n mov x29, sp\n str x19, [sp, #16]\n"
        " .cfi_def_cfa w29, 32\n .cfi_offset w19, -16\n .cfi_offset w30, -24\n .cfi_offset w29, -32\n"
        " mov x19, x4\n mov x16, x0\n mov x17, x1\n"
        " sub sp, sp, #64\n"
        " ldp x9, x10, [x3]\n stp x9, x10, [sp]\n ldp x9, x10, [x3, #16]\n stp x9, x10, [sp, #16]\n"
        " ldp x9, x10, [x3, #32]\n stp x9, x10, [sp, #32]\n ldp x9, x10, [x3, #48]\n stp x9, x10, [sp, #48]\n"
        " ldp d0, d1, [x2]\n ldp d2, d3, [x2, #16]\n ldp d4, d5, [x2, #32]\n ldp d6, d7, [x2, #48]\n"
        " ldp x0, x1, [x17]\n ldp x2, x3, [x17, #16]\n ldp x4, x5, [x17, #32]\n ldp x6, x7, [x17, #48]\n ldr x8, [x17, #64]\n"
        " blr x16\n"
        " stp x0, x1, [x19]\n stp d0, d1, [x19, #16]\n"
        " add sp, sp, #64\n ldr x19, [sp, #16]\n ldp x29, x30, [sp], #32\n ret\n .cfi_endproc\n");
void m64_call_generic(cpu_t *c, void *fn) {
    uint64_t x[9] = {0}, d[8], s[8], out[4];
    static const int gpr[6] = {7, 6, 2, 1, 8, 9};
    for (int k = 0; k < 6; k++) x[k] = c->r[gpr[k]];
    uint64_t sp = c->r[4] + 8;                   /* above the return address: the stack arguments */
    x[6] = LD64(0, sp); x[7] = LD64(0, sp + 8);
    for (int k = 0; k < 8; k++) { s[k] = LD64(0, sp + 16 + 8ull * (uint64_t)k); d[k] = c->x[k].q[0]; }
    m64_gcall(fn, x, d, s, out);
    c->r[0] = out[0]; c->r[2] = out[1];
    c->x[0].q[0] = out[2]; c->x[0].q[1] = 0; c->x[1].q[0] = out[3]; c->x[1].q[1] = 0;
}
/* a function returning in memory (std::to_string's std::string): x86-64 passes the result's address as the first
   argument (rdi) and the arguments from rsi on, arm64 passes it in x8 and the arguments from x0; rax answers the
   address, as SysV requires */
void m64_call_generic_sret(cpu_t *c, void *fn) {
    uint64_t x[9] = {0}, d[8], s[8], out[4];
    static const int gpr[5] = {6, 2, 1, 8, 9};
    for (int k = 0; k < 5; k++) x[k] = c->r[gpr[k]];
    x[8] = c->r[7];
    uint64_t sp = c->r[4] + 8;
    x[5] = LD64(0, sp); x[6] = LD64(0, sp + 8); x[7] = LD64(0, sp + 16);
    for (int k = 0; k < 8; k++) { s[k] = LD64(0, sp + 24 + 8ull * (uint64_t)k); d[k] = c->x[k].q[0]; }
    m64_gcall(fn, x, d, s, out);
    c->r[0] = x[8];
    c->x[0].q[0] = out[2]; c->x[0].q[1] = 0; c->x[1].q[0] = out[3]; c->x[1].q[1] = 0;
}

/* ---------------------------------------------------------------- the dispatcher */
static __attribute__((noreturn)) void no_code(cpu_t *c, uint64_t a) {
    m64_die("no lifted code at %#llx (in the program's image; stack %#llx, return address %#llx)", (unsigned long long)a,
            (unsigned long long)c->r[4], (unsigned long long)LD64(0, c->r[4]));
}
/* ---------------------------------------------------------------- code a program makes while it runs (a JIT) */
/* A program that generates x86-64 code while it runs asks for executable memory (mmap or mprotect with PROT_EXEC,
   MAP_JIT). Running that code would need it translated while the program runs, which DAISY does not do: the request
   is refused as a Mac with the hardened runtime and no JIT entitlement refuses it (EACCES), and a JIT with an
   interpreter or a fallback (most have one: V8's jitless mode, LuaJIT's interpreter, Mono's, emulators') takes it,
   in its own lifted code. The memory it asked for is remembered: a jump into it later (a JIT that ignores the answer)
   stops the program by name instead of running x86-64 bytes as arm64. */
#include <sys/mman.h>
static struct { uint64_t lo, hi; } g_jit[1024]; static int g_njit; static pthread_mutex_t g_jitm = PTHREAD_MUTEX_INITIALIZER;
static void jit_note(uint64_t a, uint64_t n) {
    pthread_mutex_lock(&g_jitm);
    if (g_njit < 1024) { g_jit[g_njit].lo = a; g_jit[g_njit].hi = a + n; g_njit++; }
    pthread_mutex_unlock(&g_jitm);
    static int said; if (!said++) fprintf(stderr, "m64: the program asked for executable memory (code it would generate while running): refused, as a Mac without the JIT entitlement refuses it\n");
}
static int jit_region(uint64_t a) { for (int i = 0; i < g_njit; i++) if (a - g_jit[i].lo < g_jit[i].hi - g_jit[i].lo) return 1; return 0; }
static void raw_mmap(cpu_t *c, uint64_t fn) {
    (void)fn;
    int prot = (int)c->r[2], fl = (int)c->r[1];
    if ((prot & PROT_EXEC) || (fl & MAP_JIT)) {
        /* refused whole (EACCES, MAP_FAILED), as the hardened runtime refuses it: the JIT's own check takes its fallback
           there, where memory handed out without the execute bit would only fail later, at the first jump into it */
        static int said; if (!said++) jit_note(0, 0);
        errno = EACCES; c->r[0] = (uint64_t)(intptr_t)MAP_FAILED;
    } else c->r[0] = (uint64_t)(uintptr_t)mmap((void *)(uintptr_t)c->r[7], (size_t)c->r[6], prot, fl, (int)c->r[8], (off_t)c->r[9]);
    c->eip = LD64(0, c->r[4]); c->r[4] += 8;
}
static void raw_mprotect(cpu_t *c, uint64_t fn) {
    (void)fn;
    int prot = (int)c->r[2];
    if (prot & PROT_EXEC) { jit_note(c->r[7], c->r[6]); errno = EACCES; c->r[0] = (uint64_t)-1; }
    else c->r[0] = (uint64_t)(int64_t)mprotect((void *)(uintptr_t)c->r[7], (size_t)c->r[6], prot);
    c->eip = LD64(0, c->r[4]); c->r[4] += 8;
}
void m64_jit_init(void) { m64_raw_name("mmap", raw_mmap); m64_raw_name("mprotect", raw_mprotect); }

/* one call from the program to a host function (its return address on top of the program's stack) */
static void native(cpu_t *c, uint64_t a) {
    nat n;
    int known = nat_get(a, &n);
    if (!known && g_njit && jit_region(a))
        m64_die("the program jumped to %#llx, into memory it asked to make executable: code it generated while running (a JIT). "
                "DAISY rewrites a program before it runs and does not translate code while it runs; this program's JIT has no "
                "fallback DAISY could take (called from %#llx)", (unsigned long long)a, (unsigned long long)LD64(0, c->r[4]));
    if (known && n.raw) { n.raw(c, a); return; }   /* a raw handler sets eip itself */
    if (known && n.sig == M64_SIG_SRET) {
        if (m64_trace) { Dl_info di; fprintf(stderr, "m64: call (result in memory) %s from %#llx\n", dladdr((void *)(uintptr_t)a, &di) && di.dli_sname ? di.dli_sname : "?",
                                             (unsigned long long)LD64(0, c->r[4])); }
        m64_call_generic_sret(c, (void *)(uintptr_t)a);
    } else
    if (known && n.sig >= 0 && (uint32_t)n.sig < m64_prog.nsig) {
        const m64_sig *s = &m64_prog.sigs[n.sig];
        if (m64_trace) fprintf(stderr, "m64: call %s from %#llx\n", s->name, (unsigned long long)LD64(0, c->r[4]));
        m64_call_host(c, (void *)(uintptr_t)a, s->enc, s->n, s->variadic, s->fmt, s->fmtkind, s->cb);
    } else {
        if (m64_trace) { Dl_info di; fprintf(stderr, "m64: untyped call %s from %#llx\n", dladdr((void *)(uintptr_t)a, &di) && di.dli_sname ? di.dli_sname : "?",
                                             (unsigned long long)LD64(0, c->r[4])); }
        m64_call_generic(c, (void *)(uintptr_t)a);
    }
    c->eip = LD64(0, c->r[4]); c->r[4] += 8;
}
void a64_go(cpu_t *c) {
    for (;;) {
        if (__builtin_expect(t_sigflag, 0)) sig_deliver(c);
        uint64_t a = c->eip;
        blk_t f = block_at(a);
        if (f) MUSTTAIL return f(c);
        if (a == (uint64_t)(uintptr_t)m64_end) return;
        if (m64_in_image(a)) no_code(c, a);
        if (!a) m64_die("a call to address 0 (return address %#llx: a null function pointer, or an import the Mac does not have)",
                        (unsigned long long)LD64(0, c->r[4]));
        uint64_t g = m64_guest_of(a);                /* an entry handed back to the program: its own function */
        if (g != a) { c->eip = g; continue; }
        /* an exception from the Mac's code (or the program's own @throw, which goes through it) is carried through
           the program's frames from this call site (m64exc.mm) */
        if (m64_guard(native, c, a)) m64_throw(c);
    }
}

/* ---------------------------------------------------------------- the machine queries lifted code makes */
void a64_safepoint(cpu_t *c) { if (t_sigflag) sig_deliver(c); }
void a64_unimpl(cpu_t *c, greg_t addr, const char *what) {
    (void)c; m64_die("an instruction DAISY does not lift yet at %#llx: %s", (unsigned long long)addr, what);
}
void a64_trap(cpu_t *c, greg_t addr, int kind) {
    (void)c;
    /* __builtin_trap (ud2) and int3: the program stopped itself, as it would on an Intel Mac (SIGILL / SIGTRAP) */
    fprintf(stderr, "m64: the program stopped itself (%s) at %#llx\n", kind == 0 ? "int3" : "ud2", (unsigned long long)addr);
    fflush(0); signal(kind == 0 ? SIGTRAP : SIGILL, SIG_DFL); raise(kind == 0 ? SIGTRAP : SIGILL); _exit(134);
}
/* AVX, AVX2, FMA, BMI1 and BMI2 are offered only when every image of the program lifted every VEX instruction it
   holds (the lifter marks an image that did not: a64_mod64.novex), as the 64-bit Windows route does (w64/a64glue.c):
   a program would otherwise take its AVX path into an instruction that stops it */
int m64_avx(void) {
    static int v = -1;
    if (v < 0) {
        int ok = 1;
        for (uint32_t i = 0; i < m64_prog.nimage; i++) { const a64_mod64 *m = m64_prog.images[i]->code; if (m && m->novex) ok = 0; }
        v = ok && !getenv("M64_NO_AVX");
    }
    return v;
}
void a64_cpuid(cpu_t *c) {
    /* what the lifter implements: SSE to SSE4.2 with cmpxchg16b and popcnt; AVX and its companions when m64_avx() */
    uint32_t leaf = (uint32_t)c->r[0], a = 0, b = 0, cx = 0, d = 0;
    int avx = m64_avx();
    if (leaf == 0) { a = avx ? 7 : 1; b = 0x756e6547; d = 0x49656e69; cx = 0x6c65746e; }
    else if (leaf == 1) { a = 0x000306a9; b = 0x00010800; cx = 1u << 0 | 1u << 9 | 1u << 13 | 1u << 19 | 1u << 20 | 1u << 23; d = 0x00008111 | 1u << 24 | 1u << 25 | 1u << 26;
        if (avx) cx |= 1u << 12 | 1u << 26 | 1u << 27 | 1u << 28; }   /* fma xsave osxsave avx (xgetbv answers 7) */
    else if (leaf == 7 && avx && (uint32_t)c->r[1] == 0) b = 1u << 3 | 1u << 5 | 1u << 8;   /* bmi1 avx2 bmi2 */
    else if (leaf == 0x80000000) a = 0x80000001;
    else if (leaf == 0x80000001) { cx = 1u << 5; d = 1u << 20 | 1u << 29; }
    c->r[0] = a; c->r[3] = b; c->r[1] = cx; c->r[2] = d;
}

/* An Intel Mac program also learns its processor from sysctl (hw.optional.avx2_0 and kin, which Apple's own x86-64
   libraries read) and from compiler-rt's __cpu_model (__builtin_cpu_supports). On Apple silicon neither has the x86
   names, so both are answered here from what a64_cpuid offers: one answer, whichever way the program asks */
static int x86_feature(const char *n, int *v) {
    int avx = m64_avx();
    static const char *const base[] = {"mmx", "sse", "sse2", "sse3", "supplementalsse3", "sse4_1", "sse4_2", "x86_64", "popcnt", "cx16", 0};
    static const char *const vex[] = {"avx1_0", "avx2_0", "fma", "bmi1", "bmi2", 0};
    static const char *const none[] = {"aes", "rdrand", "f16c", "enfstrg", "avx512f", "avx512cd", "avx512dq", "avx512bw", "avx512vl", "avx512ifma", "avx512vbmi", "sgx", "adx", "mpx", "rtm", "hle", 0};
    for (int i = 0; base[i]; i++) if (!strcmp(n, base[i])) { *v = 1; return 1; }
    for (int i = 0; vex[i]; i++) if (!strcmp(n, vex[i])) { *v = avx; return 1; }
    for (int i = 0; none[i]; i++) if (!strcmp(n, none[i])) { *v = 0; return 1; }
    return 0;
}
static void raw_sysctlbyname(cpu_t *c, uint64_t fn) {
    (void)fn;
    const char *n = (const char *)(uintptr_t)c->r[7]; void *old = (void *)(uintptr_t)c->r[6]; size_t *oldlen = (size_t *)(uintptr_t)c->r[2];
    int v;
    if (n && !strncmp(n, "hw.optional.", 12) && x86_feature(n + 12, &v)) {
        if (old && oldlen && *oldlen >= sizeof(int)) memcpy(old, &v, sizeof v);
        if (oldlen) *oldlen = sizeof(int);
        c->r[0] = 0;
    } else c->r[0] = (uint64_t)(int64_t)sysctlbyname(n, old, oldlen, (void *)(uintptr_t)c->r[1], (size_t)c->r[8]);
    c->eip = LD64(0, c->r[4]); c->r[4] += 8;
}
/* compiler-rt's x86 processor model (its layout: vendor, type, subtype, features[1]) and __cpu_features2; the
   features are compiler-rt's bit numbers (FEATURE_CMOV 0 ... FEATURE_AVX2 10, FEATURE_BMI 15, FEATURE_BMI2 16, FMA 12) */
uint32_t m64_cpu_model[4];   /* vendor, type, subtype, features[0] */
uint32_t m64_cpu_features2[3];
static void raw_cpu_init(cpu_t *c, uint64_t fn) { (void)fn; c->r[0] = 0; c->eip = LD64(0, c->r[4]); c->r[4] += 8; }
void m64_cpu_init(void) {
    m64_cpu_model[0] = 1;   /* VENDOR_INTEL */
    uint32_t f = 1u << 0 | 1u << 2 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 6 | 1u << 7 | 1u << 8 | 1u << 1;   /* cmov popcnt sse sse2 sse3 ssse3 sse4.1 sse4.2 mmx */
    if (m64_avx()) f |= 1u << 9 | 1u << 10 | 1u << 12 | 1u << 15 | 1u << 16;   /* avx avx2 fma bmi bmi2 */
    m64_cpu_model[3] = f;
    m64_raw_name("sysctlbyname", raw_sysctlbyname);
    m64_raw_name("__cpu_indicator_init", raw_cpu_init);
}
uint64_t a64_rdtsc(void) { return mach_absolute_time(); }
void a64_fx(cpu_t *c, int op) { (void)op; a64_unimpl(c, c->eip, "x87 operation"); }

/* ---------------------------------------------------------------- setjmp and longjmp, on the program's registers */
/* The program's jmp_buf is x86-64's (148 bytes; sigjmp_buf 152): rbx rbp rsp r12 r13 r14 r15 rip, mxcsr and the x87
   control word, then the level the setjmp ran on. Only this file reads it. */
static void raw_setjmp(cpu_t *c, uint64_t fn) {
    (void)fn;
    uint64_t b = c->r[7], ret = LD64(0, c->r[4]);
    static const int k[] = {3, 5, -1, 12, 13, 14, 15};
    for (int i = 0; i < 7; i++) ST64(0, b + 8ull * (uint64_t)i, k[i] < 0 ? c->r[4] + 8 : c->r[k[i]]);
    ST64(0, b + 56, ret); ST64(0, b + 64, (uint64_t)c->mxcsr | (uint64_t)c->fcw << 32);
    c->r[0] = 0; c->eip = ret; c->r[4] += 8;
}
static void raw_longjmp(cpu_t *c, uint64_t fn) {
    (void)fn;
    uint64_t b = c->r[7]; int v = (int)c->r[6];
    static const int k[] = {3, 5, 4, 12, 13, 14, 15};
    for (int i = 0; i < 7; i++) c->r[k[i]] = LD64(0, b + 8ull * (uint64_t)i);
    c->eip = LD64(0, b + 56); uint64_t m = LD64(0, b + 64); c->mxcsr = (uint32_t)m; c->fcw = (uint16_t)(m >> 32);
    c->r[0] = (uint64_t)(uint32_t)(v ? v : 1);
    resume(c);
}
void m64_jmp_init(void) {
    const char *sj[] = {"setjmp", "_setjmp", "sigsetjmp"}, *lj[] = {"longjmp", "_longjmp", "siglongjmp"};
    for (int i = 0; i < 3; i++) { m64_raw_name(sj[i], raw_setjmp); m64_raw_name(lj[i], raw_longjmp); }
}

/* ---------------------------------------------------------------- entries from the Mac into the program */
/* the saved registers of an entry: x0-x7, d0-d7, x8; the caller's stack arguments at hstk */
void m64_entry_c(uint64_t target, uint64_t *save, const uint64_t *hstk) {
    uint64_t sa[10] = {save[6], save[7]};
    for (int k = 0; k < 8; k++) sa[2 + k] = hstk[k];
    uint64_t x0 = 0, x1 = 0, rdx = 0;
    uint64_t r = m64_call(target, 6, save, 8, save + 8, 10, sa, &x0, &x1, &rdx);
    save[0] = r; save[1] = rdx; save[8] = x0; save[9] = x1;
}
void m64_entry_tramp(void);
__asm__(".text\n.p2align 2\n.globl _m64_entry_tramp\n_m64_entry_tramp:\n .cfi_startproc\n"
        " stp x29, x30, [sp, #-16]!\n mov x29, sp\n .cfi_def_cfa w29, 16\n .cfi_offset w30, -8\n .cfi_offset w29, -16\n sub sp, sp, #144\n"
        " stp x0, x1, [sp]\n stp x2, x3, [sp, #16]\n stp x4, x5, [sp, #32]\n stp x6, x7, [sp, #48]\n"
        " stp d0, d1, [sp, #64]\n stp d2, d3, [sp, #80]\n stp d4, d5, [sp, #96]\n stp d6, d7, [sp, #112]\n str x8, [sp, #128]\n"
        " mov x0, x16\n mov x1, sp\n add x2, x29, #16\n bl _m64_entry_c\n"
        " ldp x0, x1, [sp]\n ldp d0, d1, [sp, #64]\n"
        " add sp, sp, #144\n ldp x29, x30, [sp], #16\n ret\n .cfi_endproc\n");

/* the pool: entry k loads its program function from g_cbt[k] and goes through the same entry */
#define NCB 4096
uint64_t g_cbt[NCB]; static int g_ncb; static pthread_mutex_t g_cbm = PTHREAD_MUTEX_INITIALIZER;
void m64_cbslots(void);
__asm__(".text\n.p2align 3\n.globl _m64_cbslots\n_m64_cbslots:\n"
        " .set k, 0\n .rept 4096\n movz x16, #k\n b Lm64_cbc\n .set k, k + 1\n .endr\n"
        "Lm64_cbc:\n adrp x17, _g_cbt@PAGE\n add x17, x17, _g_cbt@PAGEOFF\n ldr x16, [x17, x16, lsl #3]\n b _m64_entry_tramp\n");
uint64_t m64_callback(uint64_t g) {
    if (!g || !m64_in_image(g)) return g;        /* already a host function (or null) */
    pthread_mutex_lock(&g_cbm);
    int k = 0; while (k < g_ncb && g_cbt[k] != g) k++;
    if (k == g_ncb) { if (g_ncb == NCB) { pthread_mutex_unlock(&g_cbm); return g; }   /* the fault path then carries it */
                      g_cbt[g_ncb++] = g; }
    pthread_mutex_unlock(&g_cbm);
    return (uint64_t)(uintptr_t)m64_cbslots + 8ull * (uint64_t)k;
}
uint64_t m64_guest_of(uint64_t a) {
    uint64_t s = (uint64_t)(uintptr_t)m64_cbslots;
    if (a >= s && a < s + 8ull * NCB && !(a & 7)) { uint64_t g = g_cbt[(a - s) / 8]; if (g) return g; }
    uint64_t t = m64_typed_guest(a);              /* a typed entry (a method, a typed callback, a block's invoke) */
    return t ? t : a;
}

/* ---------------------------------------------------------------- faults */
static struct sigaction g_prev[32];
#define NSIGS 32
static uint64_t g_gh[NSIGS]; static __thread int t_fsig; static __thread siginfo_t t_finfo;
static void fault_to_program(cpu_t *c);
int m64_library;   /* this runtime is inside a library some other program loads (build_m64 --library) */
static uint64_t g_text_lo, g_text_n;   /* this library's own code: a fault elsewhere belongs to the host */
static void on_fault(int s, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_; uint64_t pc = uc->uc_mcontext->__ss.__pc;
    /* a jump to the program's code from ours (its pages are not executable): the same entry as a pool callback,
       x30 still holds the caller's return address */
    if ((uint64_t)(uintptr_t)si->si_addr == pc && m64_in_image(pc)) {
        uc->uc_mcontext->__ss.__x[16] = pc; uc->uc_mcontext->__ss.__pc = (uint64_t)(uintptr_t)m64_entry_tramp;
        return;
    }
    /* a fault in lifted code (its registers are in cpu_t: the lifter stores them before each memory access) and a
       handler of the program's for it: that handler runs once the signal frame is left */
    if (t_cpu && t_lv && g_gh[s] && s > 0 && s < NSIGS) {
        t_fsig = s; t_finfo = *si;
        uc->uc_mcontext->__ss.__x[0] = (uint64_t)(uintptr_t)t_cpu; uc->uc_mcontext->__ss.__pc = (uint64_t)(uintptr_t)fault_to_program;
        return;
    }
    /* a fault that is not ours in a process whose own code handles faults (a library rewritten into Electron or a
       Java VM: V8 and HotSpot take SIGSEGV for their own checks): the handler that was there before is called */
    if (m64_library && (pc - g_text_lo >= g_text_n)) {
        struct sigaction *pv = &g_prev[s];
        if (pv->sa_flags & SA_SIGINFO) { if (pv->sa_sigaction) { pv->sa_sigaction(s, si, uc_); return; } }
        else if (pv->sa_handler != SIG_DFL && pv->sa_handler != SIG_IGN) { pv->sa_handler(s); return; }
    }
    static __thread int depth; if (depth++) { static const char t[] = "m64: a second fault while reporting a fault\n"; write(2, t, sizeof t - 1); _exit(139); }
    char b[300]; int n = snprintf(b, sizeof b, "m64: fault (signal %d) at %#llx, address %p; the program was last at %#llx\n", s,
                                  (unsigned long long)pc, si->si_addr, t_cpu ? (unsigned long long)t_cpu->eip : 0ull);
    if (n > 0) write(2, b, n < (int)sizeof b ? (size_t)n : sizeof b - 1);
    depth = 0; sigaction(s, &g_prev[s], 0);
}
void m64_fault_init(void) {
    Dl_info di;
    if (dladdr((void *)m64_fault_init, &di) && di.dli_fbase) {
        unsigned long n = 0; uint8_t *t = getsegmentdata((const struct mach_header_64 *)di.dli_fbase, "__TEXT", &n);
        g_text_lo = (uint64_t)(uintptr_t)t; g_text_n = n;
    }
    stack_t ss = {malloc(65536), 65536, 0}; sigaltstack(&ss, 0);
    struct sigaction a = {0}; a.sa_sigaction = on_fault; a.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER; sigemptyset(&a.sa_mask);
    int s[] = {SIGSEGV, SIGBUS}; for (int i = 0; i < 2; i++) sigaction(s[i], &a, &g_prev[s[i]]);
}

/* ---------------------------------------------------------------- signals for the program's handlers */
/* signal() and sigaction() with a handler of the program's: the Mac gets this file's handler, which notes the signal
   for the thread and returns; the program's handler runs at the thread's next dispatch or loop back-edge, when every
   register is in cpu_t, with an x86-64 siginfo and ucontext built on the program's stack (its mcontext holds the
   registers; a handler that changes them, rip included, is obeyed). A signal on a thread that is not running the
   program's code (a thread of the Mac's) is passed to the program's first thread, the same way. SIG_DFL and SIG_IGN go to the Mac as they are. Our own SIGSEGV/SIGBUS
   handler stays: a handler of the program's for them is called for a fault in its code. */
static uint32_t g_gmask[NSIGS]; static int g_gflags[NSIGS];
static __thread uint8_t t_pend[NSIGS]; static __thread siginfo_t t_pinfo[NSIGS];
/* a signal that came to a thread not running the program's code (a thread of the Mac's): it is the program's thread's
   to run, at its next safe point, as every other; run where it landed it ran in signal context, with this thread's
   own cpu_t made there (malloc in a signal handler) and the program's code under a Mac thread's interrupted frame */
static volatile uint8_t g_pend[NSIGS]; static siginfo_t g_pinfo[NSIGS];
static void run_handler(cpu_t *c, int s, const siginfo_t *si);
static void sig_host(int s, siginfo_t *si, void *uc) {
    (void)uc;
    if (s <= 0 || s >= NSIGS || !g_gh[s]) return;
    if (t_cpu && t_cpu->depth) { t_pinfo[s] = *si; t_pend[s] = 1; t_sigflag = 1; return; }
    g_pinfo[s] = *si; __atomic_store_n(&g_pend[s], 1, __ATOMIC_RELEASE);
    volatile uint32_t *f = g_first_flag; if (f) *f = 1;
}
/* x86-64 Darwin: ucontext64 (56 bytes) -> mcontext64 {exception state 16, thread state 168, float state 524} */
static void run_handler(cpu_t *c, int s, const siginfo_t *si) {
    uint64_t old = c->r[4];
    uint64_t sp = (old - 128 - 1024) & ~15ull;
    uint64_t uc = sp, mc = sp + 64, sip = sp + 64 + 712;
    memset((void *)(uintptr_t)sp, 0, 64 + 712 + 128);
    ST64(0, uc + 40, 712); ST64(0, uc + 48, mc);
    ST64(0, mc + 8, (uint64_t)(uintptr_t)si->si_addr);
    static const int order[21] = {0, 3, 1, 2, 7, 6, 5, 4, 8, 9, 10, 11, 12, 13, 14, 15, -1, -2, -3, -3, -3};
    uint64_t ss = mc + 16;
    for (int k = 0; k < 16; k++) ST64(0, ss + 8ull * (uint64_t)k, c->r[order[k]]);
    ST64(0, ss + 128, c->eip); ST64(0, ss + 136, 0x202);
    uint64_t fs = mc + 16 + 168;
    ST16(0, fs + 8, c->fcw); ST32(0, fs + 32, c->mxcsr);
    for (int k = 0; k < 16; k++) memcpy((void *)(uintptr_t)(fs + 168 + 16ull * (uint64_t)k), &c->x[k], 16);
    memcpy((void *)(uintptr_t)sip, si, sizeof *si);
    uint64_t a[3] = {(uint64_t)s, sip, uc};
    c->r[4] = sp;
    m64_call(g_gh[s], 3, a, 0, 0, 0, 0, 0, 0, 0);
    /* what the handler left in the mcontext is where the program goes on */
    for (int k = 0; k < 16; k++) c->r[order[k]] = LD64(0, ss + 8ull * (uint64_t)k);
    c->eip = LD64(0, ss + 128);
    for (int k = 0; k < 16; k++) memcpy(&c->x[k], (void *)(uintptr_t)(fs + 168 + 16ull * (uint64_t)k), 16);
    c->mxcsr = LD32(0, fs + 32);
}
static void sig_deliver(cpu_t *c) {
    t_sigflag = 0;
    for (int s = 1; s < NSIGS; s++) if (t_pend[s]) { t_pend[s] = 0; if (g_gh[s]) run_handler(c, s, &t_pinfo[s]); }
    for (int s = 1; s < NSIGS; s++)
        if (__atomic_exchange_n(&g_pend[s], 0, __ATOMIC_ACQ_REL)) { siginfo_t i = g_pinfo[s]; if (g_gh[s]) run_handler(c, s, &i); }
}
/* sigaction(sig, act, oact): the user structure is the same on both: handler, mask, flags */
static void raw_sigaction(cpu_t *c, uint64_t fn) {
    (void)fn;
    int s = (int)c->r[7]; uint64_t act = c->r[6], oact = c->r[2]; int r = 0;
    if (s <= 0 || s >= NSIGS) { r = sigaction(s, (void *)(uintptr_t)act, (void *)(uintptr_t)oact); }
    else {
        if (oact) {
            if (g_gh[s]) { ST64(0, oact, g_gh[s]); ST32(0, oact + 8, g_gmask[s]); ST32(0, oact + 12, (uint32_t)g_gflags[s]); }
            else { struct sigaction o; sigaction(s, 0, &o); memcpy((void *)(uintptr_t)oact, &o, sizeof o); }
        }
        if (act) {
            uint64_t h = LD64(0, act); uint32_t m = LD32(0, act + 8); int fl = (int)LD32(0, act + 12);
            int ours = s == SIGSEGV || s == SIGBUS;   /* the fault handler stays: it calls the program's */
            if (h <= 1) { g_gh[s] = 0; if (!ours) r = sigaction(s, (void *)(uintptr_t)act, 0); }
            else {
                g_gh[s] = h; g_gmask[s] = m; g_gflags[s] = fl;
                if (!ours) { struct sigaction a = {0}; a.sa_sigaction = sig_host; a.sa_mask = m; a.sa_flags = (fl | SA_SIGINFO) & ~SA_RESETHAND;
                             r = sigaction(s, &a, 0); }
            }
        }
    }
    c->r[0] = (uint64_t)(int64_t)r;
    c->eip = LD64(0, c->r[4]); c->r[4] += 8;
}
/* signal(sig, handler): BSD semantics (restartable), the old handler back */
static void raw_signal(cpu_t *c, uint64_t fn) {
    (void)fn;
    int s = (int)c->r[7]; uint64_t h = c->r[6], old = 0;
    if (s > 0 && s < NSIGS) {
        old = g_gh[s];
        if (!old) { struct sigaction o; sigaction(s, 0, &o); old = (uint64_t)(uintptr_t)o.sa_handler; }
        uint8_t act[16]; memcpy(act, &h, 8); uint32_t m = 0; int fl = SA_RESTART; memcpy(act + 8, &m, 4); memcpy(act + 12, &fl, 4);
        c->r[7] = (uint64_t)s; c->r[6] = (uint64_t)(uintptr_t)act; c->r[2] = 0;
        uint64_t ret = LD64(0, c->r[4]);
        raw_sigaction(c, 0);
        c->r[0] = (int64_t)c->r[0] < 0 ? (uint64_t)-1 : old;
        (void)ret;
    } else { c->r[0] = (uint64_t)-1; c->eip = LD64(0, c->r[4]); c->r[4] += 8; }
}
void m64_sig_init(void) { m64_raw_name("sigaction", raw_sigaction); m64_raw_name("signal", raw_signal); }
/* a fault in the program's code with a SIGSEGV/SIGBUS handler of its own: run there, outside the signal frame */
static void fault_to_program(cpu_t *c) {
    run_handler(c, t_fsig, &t_finfo);
    resume(c);   /* at the mcontext's rip: the handler's choice (the same instruction again unless it changed it) */
}
