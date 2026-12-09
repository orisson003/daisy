/* Start-up and dispatch for a lifted Linux x86-64 program (see linux/lx.h, docs/LINUX.md).

   main() maps the program's image at the address the lift moved it to, builds the stack a Linux kernel builds for a
   new process (argc, argv, envp, the auxiliary vector), and runs the lifted entry block. Control then stays in
   lifted code: blocks chain with guaranteed tail calls, indirect branches come back through a64_go, and the process
   ends with the program's own exit_group system call. */
#include "lx.h"
#include "lx_common.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>

char lx_exe[1024];
uint64_t lx_brk_lo, lx_brk_cur, lx_brk_hi;
uint64_t lx_stack_size = 8ull << 20;   /* Linux's default RLIMIT_STACK */

/* Linux's x86-64 auxiliary vector keys */
enum { AT_NULL = 0, AT_PHDR = 3, AT_PHENT = 4, AT_PHNUM = 5, AT_PAGESZ = 6, AT_BASE = 7, AT_FLAGS = 8, AT_ENTRY = 9,
       AT_UID = 11, AT_EUID = 12, AT_GID = 13, AT_EGID = 14, AT_PLATFORM = 15, AT_HWCAP = 16, AT_CLKTCK = 17,
       AT_SECURE = 23, AT_RANDOM = 25, AT_HWCAP2 = 26, AT_EXECFN = 31 };

/* ---------------------------------------------------------------- the dispatcher */
static __attribute__((noreturn)) void no_code(cpu_t *c, uint64_t a) {
    /* memory the program asked to be executable: run-time code, named with the library that jumped there */
    uint64_t ra = LD64(0, c->r[4]); const lx_mod *m = lx_mod_at(ra, 1); char why[600];
    if (lxc_code_explain(a, m ? (const void *)(uintptr_t)m->lo : (const void *)(uintptr_t)lx_img_desc.base, m ? m->hi - m->lo : lx_img_desc.size,
                         m ? m->soname : lx_img_desc.name, why, sizeof why)) { fprintf(stderr, "linux: %s\n", why); fflush(0); _exit(77); }
    fprintf(stderr, "linux: no lifted code at %#llx (rsp %#llx, return address %#llx)\n", (unsigned long long)a,
            (unsigned long long)c->r[4], (unsigned long long)LD64(0, c->r[4]));
    fflush(0); _exit(73);
}
static void stub(cpu_t *c, int k);
__thread int lx_resuming;
void a64_go(cpu_t *c) {
    /* a signal waiting for this thread is taken here, where every register is in cpu_t (docs/LINUX.md section 4) */
    if (__builtin_expect(lx_sig_flag, 0)) lx_check(c);
    /* each lifted unit's block map is sorted by guest address; a unit covers one span (the program with its package's
       libraries, or one kit library in its slot), so the first map whose span holds the address is the one */
    uint64_t a = c->eip; const a64_entry64 *m = 0; uint32_t lo = 0, cnt = 0;
    for (uint32_t u = 0; u < lx_img_desc.nmap; u++) {
        const a64_mod64 *d = lx_img_desc.maps[u];
        if (!d->count || a < d->map[0].orig || (a > d->map[d->count - 1].orig && a - d->map[d->count - 1].orig >= (1u << 20))) continue;
        m = d->map; cnt = d->count; lo = 0; uint32_t hi = cnt;
        while (lo < hi) { uint32_t k = (lo + hi) / 2; if (m[k].orig < a) lo = k + 1; else hi = k; }
        break;
    }
    if (m && lo < cnt && m[lo].orig == a) { lx_resuming = 0; MUSTTAIL return m[lo].fn(c); }
    /* a runtime function at a guest address (__tls_get_addr, the start-up steps): it does its work and returns */
    if (a - LX_STUB_BASE < 16ull * LX_NSTUB && !(a & 15)) { stub(c, (int)((a - LX_STUB_BASE) / 16)); MUSTTAIL return a64_go(c); }
    /* inside a block: a signal handler returned to the faulting instruction (or the one after it). The block that
       starts before it jumps there from its resume table, or stops the program if the address is not a resume point */
    if (m && lo && lx_resuming && a - m[lo - 1].orig < (1u << 20)) { lx_resuming = 0; LX_RESUME(c) = a; MUSTTAIL return m[lo - 1].fn(c); }
    lx_resuming = 0;
    no_code(c, a);
}

/* ---------------------------------------------------------------- what lifted code calls */
void a64_unimpl(cpu_t *c, greg_t a, const char *what) {
    fprintf(stderr, "linux: instruction not lifted at %#llx: %s\n", (unsigned long long)a, what);
    (void)c; fflush(0); _exit(74);
}
void a64_trap(cpu_t *c, greg_t a, int kind) {
    /* kind 0: int3/ud2/hlt (a program's own abort); 1: a branch to code discovery never reached; 2: a far branch;
       3: a divide error (#DE); 4: a resume (rt_sigreturn) at an instruction the block has no resume point for.
       0 and 3 are signals on Linux: with the program's handler installed they are delivered (registers synced) */
    if (kind == 0 || kind == 3) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)a; lx_siginfo si = {0, 0, a, 0, 0}; uint64_t rip = a; int s;
        if (kind == 3) { s = 8; si.code = 1; }                                    /* SIGFPE, FPE_INTDIV, #DE */
        else if (p[0] == 0xcc) { s = 5; si.code = 0x80; si.trapno = 3; rip = a + 1; si.addr = 0; }   /* SIGTRAP after int3 */
        else if (p[0] == 0x0f && p[1] == 0x0b) { s = 4; si.code = 2; si.trapno = 6; }              /* SIGILL, ILL_ILLOPN */
        else { s = 11; si.code = 0x80; si.trapno = 13; si.addr = 0; }                              /* hlt: #GP, SIGSEGV */
        if (lx_has_handler(s)) lx_sync_signal(c, s, &si, rip);
    }
    static const char *what[] = {"trap instruction", "branch to code that was not lifted", "far branch", "divide error",
                                 "signal handler returned inside lifted code where no resume point is"};
    fprintf(stderr, "linux: %s at %#llx\n", what[kind >= 0 && kind < 5 ? kind : 0], (unsigned long long)a);
    (void)c; fflush(0); _exit(kind == 0 ? 132 : kind == 3 ? 136 : 75);   /* 128 + SIGILL / SIGFPE, as a shell shows on Linux */
}
void a64_cpuid(cpu_t *c) {
    /* what the lifter implements, the same set the Windows 64-bit layer offers (w64/a64glue.c) minus AVX, which this
       first Linux slice leaves off: a glibc picks its SSE2 string functions. MMX (leaf 1 edx bit 23) is named although
       the 64-bit lifter stops at MMX instructions: it is part of x86-64 itself, and glibc's ld.so refuses every library
       marked for the x86-64 baseline (Debian's libc.so.6: "CPU ISA level is lower than required") on a CPU without it */
    uint32_t leaf = (uint32_t)c->r[0], a = 0, b = 0, cx = 0, d = 0;
    if (leaf == 0) { a = 7; b = 0x756e6547; d = 0x49656e69; cx = 0x6c65746e; }
    else if (leaf == 1) { a = 0x000306a9; b = 0x00010800; cx = 1u << 0 | 1u << 9 | 1u << 13 | 1u << 19 | 1u << 23;
                          d = 0x00008111 | 1u << 23 | 1u << 24 | 1u << 25 | 1u << 26; }
    else if (leaf == 0x80000000) a = 0x80000001;
    else if (leaf == 0x80000001) { cx = 1u << 5; d = 1u << 20 | 1u << 29; }
    c->r[0] = a; c->r[3] = b; c->r[1] = cx; c->r[2] = d;
}
uint64_t a64_rdtsc(void) { return mach_absolute_time(); }
void a64_fx(cpu_t *c, int op) { (void)op; a64_unimpl(c, c->eip, "x87 operation"); }

/* ---------------------------------------------------------------- XDG folders onto ~/Library */
/* Linux programs keep settings in $XDG_CONFIG_HOME (~/.config), data in $XDG_DATA_HOME (~/.local/share), caches in
   $XDG_CACHE_HOME. On the Mac they belong in the program's own folders under ~/Library. Set only when the user has not
   set them: someone who keeps a real ~/.config on purpose keeps it. */
static void xdg(const char *name) {
    const char *home = getenv("HOME"); char p[1200];
    if (!home || !*home) return;
    struct { const char *var, *fmt; } v[] = {
        {"XDG_CONFIG_HOME", "%s/Library/Application Support/%s/config"},
        {"XDG_DATA_HOME", "%s/Library/Application Support/%s/data"},
        {"XDG_STATE_HOME", "%s/Library/Application Support/%s/state"},
        {"XDG_CACHE_HOME", "%s/Library/Caches/%s"},
    };
    for (unsigned k = 0; k < sizeof v / sizeof *v; k++)
        if (!getenv(v[k].var)) { snprintf(p, sizeof p, v[k].fmt, home, name); setenv(v[k].var, p, 0); }
    if (!getenv("XDG_RUNTIME_DIR") && getenv("TMPDIR")) setenv("XDG_RUNTIME_DIR", getenv("TMPDIR"), 0);
    /* GTK and GLib on the Mac (each only when the user has not set it): the X11 backend (Wayland is an absent library),
       no accessibility bus (there is no AT-SPI daemon to reach), GTK's own input method (no ibus), settings in a key
       file under XDG_CONFIG_HOME (the dconf module talks to a daemon that is not there) */
    static const char *const gtk[][2] = {{"GDK_BACKEND", "x11"}, {"NO_AT_BRIDGE", "1"}, {"GTK_A11Y", "none"},
                                         {"GTK_IM_MODULE", "gtk-im-context-simple"}, {"GSETTINGS_BACKEND", "keyfile"}};
    /* Qt (5 and 6) the same way: the xcb platform plugin (Wayland is absent), no GL integration plugin (widgets draw
       into images; the GLX integration would ask the absent xcb-glx), no accessibility bus, no MIT-SHM (xcb-shm is an
       absent library) */
    static const char *const qt[][2] = {{"QT_QPA_PLATFORM", "xcb"}, {"QT_XCB_GL_INTEGRATION", "none"}, {"QT_ACCESSIBILITY", "0"},
                                        {"QT_X11_NO_MITSHM", "1"}};
    for (unsigned k = 0; k < sizeof qt / sizeof *qt; k++) setenv(qt[k][0], qt[k][1], 0);
    for (unsigned k = 0; k < sizeof gtk / sizeof *gtk; k++) setenv(gtk[k][0], gtk[k][1], 0);
}

/* ---------------------------------------------------------------- a program linked with libraries (lx_link) */
/* what ld.so does before the program's entry point, as a chain of guest calls with no host recursion: each step
   pushes the address of the next step (a stub) as the return address and enters a resolver or an init function;
   when it returns, a64_go reaches the stub and the chain goes on. Last, the registers the entry point expects. */
static uint64_t start_sp, start_argc, start_envp;
static uint32_t init_k, irel_k;
static void push(cpu_t *c, uint64_t v) { c->r[4] -= 8; *(uint64_t *)(uintptr_t)c->r[4] = v; }
static void start_step(cpu_t *c) {
    const lx_link *L = lx_img_desc.link;
    c->r[4] = start_sp;                       /* argc: 16-byte aligned, so rsp + 8 is aligned after the push */
    if (L && irel_k < L->nirel) { push(c, LX_STUB(LX_STUB_IREL_DONE)); c->r[7] = 0; c->eip = L->irel[irel_k][1]; return; }
    if (L && init_k < L->ninit) {
        c->r[7] = start_argc; c->r[6] = start_sp + 8; c->r[2] = start_envp;   /* (argc, argv, envp), as ld.so passes */
        push(c, LX_STUB(LX_STUB_INIT_NEXT)); c->eip = L->init[init_k++]; return;
    }
    c->r[2] = 0; c->eip = lx_img_desc.entry;  /* rdx: no fini function from a dynamic linker */
}
static void stub(cpu_t *c, int k) {
    const lx_link *L = lx_img_desc.link;
    switch (k) {
    case LX_STUB_TLS_GET_ADDR: {
        /* the static TLS model: every module's block sits at a fixed offset from this thread's tp (fs base) */
        const uint64_t *ti = (const uint64_t *)(uintptr_t)c->r[7];
        if (!L || ti[0] - 1 >= L->ntls) { fprintf(stderr, "linux: __tls_get_addr: no module %llu\n", (unsigned long long)ti[0]); _exit(77); }
        c->r[0] = c->fsbase + (uint64_t)L->tls[ti[0] - 1].tpoff + ti[1];
        c->eip = *(uint64_t *)(uintptr_t)c->r[4]; c->r[4] += 8;
        return;
    }
    case LX_STUB_IREL_DONE: *(uint64_t *)(uintptr_t)L->irel[irel_k][0] = c->r[0]; irel_k++; start_step(c); return;
    case LX_STUB_INIT_NEXT: start_step(c); return;
    case LX_STUB_HOST_RET: _longjmp(*lx_self->host_ret, 1);   /* a callback's guest function returned: back to the Mac caller */
    }
}

/* a Mac library calling a guest function (a callback the program registered): this thread's registers are the
   program's at the bridged call that registered or triggers it, so they are saved, the function runs below the
   caller's frame (past its red zone) with a stub as its return address, and everything comes back after */
/* ---------------------------------------------------------------- threads a Mac library made (SDL's audio and timer
   threads): the first callback on one gets a guest thread of its own - registers, a stack, and TLS. The TLS is
   glibc's: _dl_allocate_tls (ld.so's, lifted) is run on a zeroed provisional block (malloc's per-thread state reads as
   "none yet", so it makes its own), and the result gets the header pthread_create would give it (self pointers, the
   main thread's stack and pointer guards, which every frame of the program compares against). Its signals stay
   blocked: the layer delivers to the program's own threads. */
static cpu_t *main_cpu;
static lx_thread *foreign_thread(void) {
    lx_thread *t = calloc(1, sizeof *t);
    lx_cpu *lc = aligned_alloc(64, (sizeof(lx_cpu) + 63) & ~(size_t)63); memset(lc, 0, sizeof *lc);
    cpu_t *c = &lc->c;
    c->mxcsr = 0x1f80; c->fcw = 0x37f; for (int k = 0; k < 8; k++) c->ftag[k] = 1;
    c->fop = FOP(F_RAW, 2); c->fres = 0x202 & FL_ARITH;
    size_t ssz = 1 << 20;
    uint8_t *st = mmap(0, ssz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    uint8_t *prov = mmap(0, 256 << 10, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (st == MAP_FAILED || prov == MAP_FAILED) { perror("linux: a thread for a callback"); _exit(70); }
    c->r[4] = (uint64_t)(uintptr_t)st + ssz - 64;
    uint64_t *mtcb = main_cpu && main_cpu->fsbase ? (uint64_t *)(uintptr_t)main_cpu->fsbase : 0;
    uint64_t tp = (uint64_t)(uintptr_t)prov + (192 << 10);
    uint64_t *tcb = (uint64_t *)(uintptr_t)tp;
    tcb[0] = tp; tcb[2] = tp; if (mtcb) { tcb[5] = mtcb[5]; tcb[6] = mtcb[6]; }
    c->fsbase = tp;
    t->c = c; t->mask = ~0ull; t->tid = (int)(0x40000000 | (uintptr_t)t >> 4);
    lx_self = t;
    const lx_link *L = lx_img_desc.link;
    if (L && L->dl_allocate_tls_fn) {
        uint64_t z = 0, r = lx_guest_call(L->dl_allocate_tls_fn, &z, 1);
        if (r) {
            uint64_t *n = (uint64_t *)(uintptr_t)r;
            n[0] = r; n[2] = r; if (mtcb) { n[5] = mtcb[5]; n[6] = mtcb[6]; }
            c->fsbase = r;
        }
    }
    return t;
}

uint64_t lx_guest_call2(uint64_t fn, const uint64_t *args, int n, const uint64_t *fargs, int nf, uint64_t *fret) {
    lx_thread *t = lx_self;
    if (!t) t = foreign_thread();
    cpu_t *c = t->c; cpu_t save; memcpy(&save, c, sizeof save);
    static const int gpr[6] = {7, 6, 2, 1, 8, 9};               /* rdi rsi rdx rcx r8 r9 */
    for (int k = 0; k < n && k < 6; k++) c->r[gpr[k]] = args[k];
    for (int k = 0; k < nf && k < 8; k++) { c->x[k].q[0] = fargs[k]; c->x[k].q[1] = 0; }
    c->r[0] = (uint64_t)(nf < 8 ? nf : 8);                       /* al: vector registers used, for a variadic callee */
    c->r[4] = (c->r[4] - 256) & ~15ull;
    push(c, LX_STUB(LX_STUB_HOST_RET)); c->eip = fn;
    jmp_buf jb, *prev = t->host_ret; t->host_ret = &jb;
    if (!_setjmp(jb)) a64_go(c);
    t->host_ret = prev;
    uint64_t r = c->r[0];
    if (fret) *fret = c->x[0].q[0];
    memcpy(c, &save, sizeof save);
    return r;
}
uint64_t lx_guest_call(uint64_t fn, const uint64_t *args, int n) { return lx_guest_call2(fn, args, n, 0, 0, 0); }
/* A guest call with the registers as the program set them (a bridged stub was called; the call goes on to the program's
   own function of the same meaning): every argument register, al (vector registers used by a variadic call) and the
   stack arguments above the return address, copied below so the callee finds them where its caller put them. */
uint64_t lx_guest_redirect(uint64_t fn, uint64_t *fret) {
    lx_thread *t = lx_self;
    if (!t) t = foreign_thread();
    cpu_t *c = t->c; cpu_t save; memcpy(&save, c, sizeof save);
    enum { ARGS = 512 };                                         /* stack-argument area carried: 64 eight-byte arguments */
    uint64_t old = c->r[4], nsp = ((old - 1024 - ARGS) & ~15ull) - 8;   /* - 8: as if just called (16-byte frame + return) */
    memcpy((void *)(uintptr_t)(nsp + 8), (const void *)(uintptr_t)(old + 8), ARGS);
    c->r[4] = nsp + 8; push(c, LX_STUB(LX_STUB_HOST_RET)); c->eip = fn;
    jmp_buf jb, *prev = t->host_ret; t->host_ret = &jb;
    if (!_setjmp(jb)) a64_go(c);
    t->host_ret = prev;
    uint64_t r = c->r[0];
    if (fret) *fret = c->x[0].q[0];
    memcpy(c, &save, sizeof save);
    return r;
}
void *lx_guest_malloc(uint64_t n) {
    const lx_link *L = lx_img_desc.link;
    if (!L || !L->malloc_fn) return malloc(n);
    return (void *)(uintptr_t)lx_guest_call(L->malloc_fn, &n, 1);
}
/* the static TLS area and the thread control block glibc's code reads through fs: (variant II: blocks below tp) */
static uint64_t make_tls(const lx_link *L) {
    uint64_t al = 64; for (uint32_t k = 0; k < L->ntls; k++) if (L->tls[k].align > al) al = L->tls[k].align;
    uint64_t below = (L->tls_size + al - 1) & ~(al - 1);
    uint8_t *m = mmap(0, below + al + 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m == MAP_FAILED) { perror("linux: tls"); _exit(70); }
    uint64_t tp = (((uint64_t)(uintptr_t)m + below + al - 1) & ~(al - 1));
    for (uint32_t k = 0; k < L->ntls; k++)
        memcpy((void *)(uintptr_t)(tp + (uint64_t)L->tls[k].tpoff), (const void *)(uintptr_t)L->tls[k].init, L->tls[k].filesz);
    uint64_t *tcb = (uint64_t *)(uintptr_t)tp;
    tcb[0] = tp; tcb[2] = tp;                                    /* tcbhead_t: tcb, dtv, self */
    arc4random_buf(&tcb[5], 16);                                 /* fs:0x28 stack guard, fs:0x30 pointer guard */
    return tp;
}

/* ---------------------------------------------------------------- the process */
extern char **environ;
static uint64_t push_bytes(uint64_t *sp, const void *p, size_t n) { *sp -= n; memcpy((void *)(uintptr_t)*sp, p, n); return *sp; }

int main(int argc, char **argv) {
    const lx_image *d = &lx_img_desc;
    uint32_t n = sizeof lx_exe; if (_NSGetExecutablePath(lx_exe, &n)) lx_exe[0] = 0;
    xdg(d->name);

    /* the image, then the brk heap right after it (Linux puts brk past the end of .bss). A hint, never MAP_FIXED:
       a fixed mapping would silently replace whatever is there already, so a refusal is reported instead */
    uint64_t pg = (uint64_t)getpagesize(), isz = (d->size + pg - 1) & ~(pg - 1), heap = 1ull << 30;
    void *p = mmap((void *)(uintptr_t)d->base, isz + heap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p != (void *)(uintptr_t)d->base) {
        fprintf(stderr, "linux: cannot map the program at %#llx (got %p)\n", (unsigned long long)d->base, p);
        return 70;
    }
    for (uint32_t k = 0; k < d->nchunk; k++) memcpy((uint8_t *)p + d->chunks[k].off, d->chunks[k].bytes, d->chunks[k].size);
    lx_brk_lo = lx_brk_cur = d->base + isz; lx_brk_hi = lx_brk_lo + heap;

    /* the stack: strings at the top, then 16 random bytes, the auxiliary vector, envp, argv, argc (System V ABI 3.4.1) */
    uint8_t *st = mmap(0, lx_stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (st == MAP_FAILED) { perror("linux: stack"); return 70; }
    uint64_t sp = (uint64_t)(uintptr_t)st + lx_stack_size;
    int envc = 0; while (environ[envc]) envc++;
    uint64_t *av = calloc((size_t)argc + 1, 8), *ev = calloc((size_t)envc + 1, 8);
    for (int k = argc - 1; k >= 0; k--) av[k] = push_bytes(&sp, argv[k], strlen(argv[k]) + 1);
    for (int k = envc - 1; k >= 0; k--) ev[k] = push_bytes(&sp, environ[k], strlen(environ[k]) + 1);
    uint64_t plat = push_bytes(&sp, "x86_64", 7);
    uint8_t rnd[16]; arc4random_buf(rnd, sizeof rnd); uint64_t rp = push_bytes(&sp, rnd, 16);
    uint64_t aux[][2] = {
        {AT_PHDR, d->phdr}, {AT_PHENT, d->phent}, {AT_PHNUM, d->phnum}, {AT_PAGESZ, 4096},
        {AT_BASE, LX_GLIBC() ? d->link->ldso_base : 0}, {AT_FLAGS, 0},
        {AT_ENTRY, d->entry}, {AT_UID, getuid()}, {AT_EUID, geteuid()}, {AT_GID, getgid()}, {AT_EGID, getegid()},
        {AT_PLATFORM, plat}, {AT_HWCAP, 0x078bfbff}, {AT_CLKTCK, 100}, {AT_SECURE, 0}, {AT_RANDOM, rp},
        {AT_HWCAP2, 0}, {AT_EXECFN, av[0]}, {AT_NULL, 0}};
    size_t words = 1 + (size_t)argc + 1 + (size_t)envc + 1 + 2 * (sizeof aux / sizeof *aux);
    sp = (sp - 8 * words) & ~15ull;                 /* rsp is 16-byte aligned at the entry point, pointing at argc */
    uint64_t *w = (uint64_t *)(uintptr_t)sp;
    *w++ = (uint64_t)argc;
    for (int k = 0; k < argc; k++) *w++ = av[k];
    *w++ = 0;
    for (int k = 0; k < envc; k++) *w++ = ev[k];
    *w++ = 0;
    memcpy(w, aux, sizeof aux);

    lx_cpu *lc = aligned_alloc(64, (sizeof(lx_cpu) + 63) & ~(size_t)63); memset(lc, 0, sizeof *lc);
    cpu_t *c = &lc->c;
    c->r[4] = sp; c->r[2] = 0;                      /* rdx: a function for atexit, 0 = none (no dynamic linker ran) */
    c->mxcsr = 0x1f80; c->fcw = 0x37f;              /* Linux's initial x87 control word: 64-bit precision */
    for (int k = 0; k < 8; k++) c->ftag[k] = 1;
    c->fop = FOP(F_RAW, 2); c->fres = 0x202 & FL_ARITH;
    c->eip = d->entry;
    main_cpu = c;
    if (LX_GLIBC()) {
        /* a glibc set: ld.so starts the process as on Linux. The kernel would have mapped the program and ld.so (both
           are in the image); AT_BASE names ld.so, AT_PHDR/AT_ENTRY the program. No vDSO is offered (no
           AT_SYSINFO_EHDR): glibc then makes real system calls for the clocks. ld.so maps the libraries itself,
           through the layer's open/read/mmap (lx_sys.c), relocates everything, sets up TLS and runs the inits. */
        c->eip = d->link->ldso_entry;
    } else if (d->link) {
        /* libraries: TLS first (a resolver or constructor may use it), then IRELATIVE resolvers, then the inits */
        start_sp = sp; start_argc = (uint64_t)argc; start_envp = sp + 8 * ((uint64_t)argc + 2);
        if (d->link->ntls) c->fsbase = make_tls(d->link);
        c->eip = LX_STUB(LX_STUB_INIT_NEXT);
    }
    lx_run(lx_thread_main(c));
}
