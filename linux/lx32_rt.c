/* Start-up, memory and dispatch for a lifted Linux i386 program (linux/lx32.h, docs/LINUX.md 8b).

   main() reserves the 4 GB guest window, copies the image's modules to their placed addresses, builds the stack an
   i386 Linux kernel builds for a new process (argc, argv, envp, the auxiliary vector, all 32-bit words) and runs the
   first instruction: ld.so's entry for a glibc set, the program's own for a static program. Control then stays in
   lifted code: blocks chain with guaranteed tail calls, indirect branches come back through a64_go, and the process
   ends with the program's own exit_group. No vDSO is offered (no AT_SYSINFO), so glibc makes every system call with
   int 0x80 (its _dl_sysinfo_int80), which the lifted code hands to lx32_int80. */
#include "lx32.h"
#include "lx_common.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>

uint8_t *pe2_mem;
char lx32_exe[1024];
uint32_t lx32_brk_lo, lx32_brk_cur, lx32_brk_hi;
uint32_t lx32_stack_size = 8u << 20;   /* Linux's default RLIMIT_STACK */

enum { AT_NULL = 0, AT_PHDR = 3, AT_PHENT = 4, AT_PHNUM = 5, AT_PAGESZ = 6, AT_BASE = 7, AT_FLAGS = 8, AT_ENTRY = 9,
       AT_UID = 11, AT_EUID = 12, AT_GID = 13, AT_EGID = 14, AT_PLATFORM = 15, AT_HWCAP = 16, AT_CLKTCK = 17,
       AT_SECURE = 23, AT_RANDOM = 25, AT_HWCAP2 = 26, AT_EXECFN = 31 };
#if defined(LX32_MIPS)
/* a MIPS32 release 2 processor with an FPU in 64-bit mode: no AT_HWCAP bits (they name release 6 and MSA) */
#define LX32_HWCAP 0u
#define LX32_PLATFORM "mips"
#elif defined(LX32_ARM)
#include "lr32_lift.h"
/* AT_HWCAP for an ARM program (arch/arm/include/uapi/asm/hwcap.h): what tools/a32lift/la32.py carries. HALF THUMB
   FAST_MULT VFP EDSP TLS VFPv3 IDIVA IDIVT VFPD32. Not offered: NEON (la32 stops on Advanced SIMD; glibc then takes
   its VFP string functions), IWMMXT, CRUNCH, THUMBEE, VFPv4 (fused multiply-add is carried, but offering it would ask
   for nothing else glibc picks by it), LPAE, EVTSTRM. */
#define LX32_HWCAP (1u << 1 | 1u << 2 | 1u << 4 | 1u << 6 | 1u << 7 | 1u << 15 | 1u << 13 | 1u << 17 | 1u << 18 | 1u << 19)
#define LX32_PLATFORM "v7l"
#else
/* leaf 1 edx as a64_cpuid answers it: fpu tsc cx8 cmov mmx fxsr sse sse2 (AT_HWCAP on i386 is this word) */
#define LX32_HWCAP (1u << 0 | 1u << 4 | 1u << 8 | 1u << 15 | 1u << 23 | 1u << 24 | 1u << 25 | 1u << 26)
#define LX32_PLATFORM "i686"
#endif

static __attribute__((noreturn)) void die(const char *m) { fprintf(stderr, "linux: %s\n", m); fflush(0); _exit(70); }

/* ---------------------------------------------------------------- the window's address space */
/* The window is reserved read-write whole (zero-fill on demand: untouched pages cost nothing), so the layer's job is
   bookkeeping: which guest ranges are in use, so an mmap without an address never lands on the image, the stack or
   another mapping. Linux pages are 4 KB, the host's 16 KB on Apple silicon: placement is in host pages, so an unmap can
   give whole pages back; a range freed and handed out again is zeroed. Protection is not modelled (an mprotect changes
   nothing): a write to read-only data, or past a guard page, does not fault here. */
#define MAXR 8192
static struct { uint32_t lo, hi; } used[MAXR];   /* sorted, disjoint */
static int nused;
static pthread_mutex_t map_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t hpg;   /* the host page size */

static void claim(uint32_t lo, uint32_t hi) {       /* map_mu held */
    if (hi <= lo) return;
    int k = 0; while (k < nused && used[k].hi < lo) k++;
    int j = k; uint32_t a = lo, b = hi;
    while (j < nused && used[j].lo <= hi) { if (used[j].lo < a) a = used[j].lo; if (used[j].hi > b) b = used[j].hi; j++; }
    if (j == k && nused >= MAXR) die("too many separate mappings in the 32-bit window");
    memmove(&used[k + 1], &used[j], (size_t)(nused - j) * sizeof used[0]); nused -= j - k - 1;
    used[k].lo = a; used[k].hi = b;
}
static void release(uint32_t lo, uint32_t hi) {     /* map_mu held */
    for (int k = 0; k < nused; k++) {
        if (used[k].hi <= lo || used[k].lo >= hi) continue;
        if (used[k].lo < lo && used[k].hi > hi) {       /* split */
            if (nused >= MAXR) die("too many separate mappings in the 32-bit window");
            memmove(&used[k + 1], &used[k], (size_t)(nused - k) * sizeof used[0]); nused++;
            used[k].hi = lo; used[k + 1].lo = hi; return;
        }
        if (used[k].lo < lo) used[k].hi = lo;
        else if (used[k].hi > hi) used[k].lo = hi;
        else { memmove(&used[k], &used[k + 1], (size_t)(nused - k - 1) * sizeof used[0]); nused--; k--; }
    }
}
static int busy(uint32_t lo, uint32_t hi) {
    for (int k = 0; k < nused; k++) if (used[k].lo < hi && lo < used[k].hi) return 1;
    return 0;
}
int lx32_mapped(uint32_t at, uint32_t len) {
    pthread_mutex_lock(&map_mu); int r = busy(at, at + len); pthread_mutex_unlock(&map_mu); return r;
}
void lx32_zero(uint32_t at, uint32_t len) {
    uint64_t a = at, z = (uint64_t)at + len, ia = (a + hpg - 1) & ~(uint64_t)(hpg - 1), iz = z & ~(uint64_t)(hpg - 1);
    if (iz > ia) {
        if (mmap(pe2_mem + ia, iz - ia, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED)
            memset(pe2_mem + ia, 0, iz - ia);
        memset(pe2_mem + a, 0, ia - a); memset(pe2_mem + iz, 0, z - iz);
    } else memset(pe2_mem + a, 0, len);
}
/* at, len: what the program asked; fixed: at is required. Returns the guest address, or 0. The range is zeroed. */
uint32_t lx32_map(uint32_t at, uint32_t len, int fixed, int noreplace) {
    if (!len) return 0;
    uint64_t n = ((uint64_t)len + hpg - 1) & ~(uint64_t)(hpg - 1);
    pthread_mutex_lock(&map_mu);
    uint32_t r = 0;
    if (fixed) {
        if ((uint64_t)at + len <= LX32_TOP && at >= 0x10000 && !(noreplace && busy(at, at + len))) { claim(at, at + len); r = at; }
    } else {
        /* a hint is taken when free, else top-down below the image's ceiling, as Linux's i386 mmap does */
        if (at && !(at & (hpg - 1)) && (uint64_t)at + n <= LX32_TOP && !busy(at, (uint32_t)(at + n))) r = at;
        for (uint64_t hi = LX32_TOP; !r && hi >= n + 0x10000;) {
            uint64_t lo = hi - n; int hit = -1;
            for (int k = nused - 1; k >= 0; k--) if (used[k].lo < hi && lo < used[k].hi) { hit = k; break; }
            if (hit < 0) { r = (uint32_t)lo; break; }
            hi = used[hit].lo & ~(uint64_t)(hpg - 1);
        }
        if (r) claim(r, (uint32_t)(r + n));
    }
    pthread_mutex_unlock(&map_mu);
    if (r) lx32_zero(r, fixed ? len : (uint32_t)n);
    return r;
}
void lx32_unmap(uint32_t at, uint32_t len) {
    pthread_mutex_lock(&map_mu); release(at, (uint32_t)((uint64_t)at + len > 0xffffffffull ? 0xffffffffu : at + len)); pthread_mutex_unlock(&map_mu);
    /* whole host pages inside go back to the system (and read as zero if touched again) */
    uint64_t a = ((uint64_t)at + hpg - 1) & ~(uint64_t)(hpg - 1), z = ((uint64_t)at + len) & ~(uint64_t)(hpg - 1);
    if (z > a) mmap(pe2_mem + a, z - a, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
}

/* Before main: the window, 4 GB aligned (the low 32 bits of a host pointer into it are the guest address), clear of
   the shared cache and the first allocations: tried upward from 32 GB. The first 64 KB stay inaccessible so a null
   pointer faults. */
static void window_init(void) {
    hpg = (uint32_t)getpagesize();
    mach_port_t task = mach_task_self();
    for (uint64_t b = 0x800000000ull; b < 0x400000000000ull; b += 0x100000000ull) {
        mach_vm_address_t a = b;
        if (mach_vm_allocate(task, &a, 0x100000000ull, VM_FLAGS_FIXED) == KERN_SUCCESS) { pe2_mem = (uint8_t *)(uintptr_t)b; break; }
    }
    if (!pe2_mem) die("cannot reserve the 4 GB window a 32-bit program lives in");
    mprotect(pe2_mem, 0x10000, PROT_NONE);
    claim(0, 0x10000);
    claim(LX32_STUB_BASE, 0xffffffffu);
}

#if !defined(LX32_ARM) && !defined(LX32_MIPS)   /* the i386 lifter's runtime calls; ARM's are lr32_rt.c, MIPS's lm32_rt.c */
/* ---------------------------------------------------------------- the dispatcher */
static __attribute__((noreturn)) void no_code(cpu_t *c, uint32_t a) {
    uint32_t sp = c->r[ESP];
    {   /* memory the program asked to be executable: run-time code, named with the library that jumped there */
        uint32_t ra = sp >= 0x10000 ? *(uint32_t *)G2H(sp) : 0; const lx32_mod *m = 0; char why[600];
        for (uint32_t k = 0; k < lx32_img.nmod; k++) if (ra >= lx32_img.mods[k].lo && ra < lx32_img.mods[k].hi) m = &lx32_img.mods[k];
        if (lxc_code_explain(a, m ? G2H(m->lo) : G2H(lx32_img.chunks[0].at), m ? m->hi - m->lo : lx32_img.chunks[0].size,
                             m ? m->soname : lx32_img.name, why, sizeof why)) { fprintf(stderr, "linux: %s\n", why); fflush(0); _exit(77); }
    }
    fprintf(stderr, "linux: no lifted code at %#x (esp %#x, return address %#x)\n", a, sp, sp >= 0x10000 ? *(uint32_t *)G2H(sp) : 0);
    fflush(0); _exit(73);
}
void a64_go(cpu_t *c) {
    if (__builtin_expect(lx32_sig_flag, 0)) lx32_check(c);
    uint32_t a = c->eip;
    for (uint32_t u = 0; u < lx32_img.nmap; u++) {
        const lx32_moddesc *d = lx32_img.maps[u];
        if (!d->count || a < d->map[0].orig || a > d->map[d->count - 1].orig + (1u << 20)) continue;
        uint32_t lo = 0, hi = d->count;
        while (lo < hi) { uint32_t k = (lo + hi) / 2; if (d->map[k].orig < a) lo = k + 1; else hi = k; }
        if (lo < d->count && d->map[lo].orig == a) MUSTTAIL return ((void (*)(cpu_t *))(uintptr_t)d->map[lo].neu)(c);
    }
    if (a - LX32_STUB_BASE < 16u * LX32_NSTUB && !(a & 15)) {
        /* a handler returned to the frame's own return address (no SA_RESTORER): the sigreturn it would have made */
        int k = (int)((a - LX32_STUB_BASE) / 16);
        c->r[ESP] += k == LX32_STUB_RT_SIGRETURN ? 0 : 4;    /* sigreturn's frame is found 4 bytes further, as after __restore's pop */
        lx32_sigreturn(c, k == LX32_STUB_RT_SIGRETURN);
        MUSTTAIL return a64_go(c);
    }
    no_code(c, a);
}

/* ---------------------------------------------------------------- what lifted code calls */
void a64_unimpl(cpu_t *c, greg_t a, const char *what) {
    fprintf(stderr, "linux: instruction not lifted at %#x: %s\n", (uint32_t)a, what);
    (void)c; fflush(0); _exit(74);
}
void a64_trap(cpu_t *c, greg_t a, int kind) {
    /* kind 0: int3/ud2/hlt; 1: a branch to code discovery never reached; 2: a far branch; 3: a divide error (#DE).
       0 and 3 are signals on Linux: with the program's handler installed they are delivered (the registers are
       synced before the trap) */
    if (kind == 0 || kind == 3) {
        const uint8_t *p = G2H(a); lx32_siginfo si = {0, 0, (uint32_t)a}; uint32_t eip = (uint32_t)a; int s;
        if (kind == 3) { s = 8; si.code = 1; }                                   /* SIGFPE, FPE_INTDIV */
        else if (p[0] == 0xcc) { s = 5; si.code = 0x80; eip = (uint32_t)a + 1; si.addr = 0; }   /* SIGTRAP after int3 */
        else if (p[0] == 0x0f && p[1] == 0x0b) { s = 4; si.code = 2; }                         /* SIGILL, ILL_ILLOPN */
        else { s = 11; si.code = 0x80; si.addr = 0; }                                          /* hlt: #GP */
        if (lx32_has_handler(s)) lx32_sync_signal(c, s, &si, eip);
    }
    static const char *what[] = {"trap instruction", "branch to code that was not lifted", "far branch", "divide error"};
    fprintf(stderr, "linux: %s at %#x\n", what[kind >= 0 && kind < 4 ? kind : 0], (uint32_t)a);
    fflush(0); _exit(kind == 0 ? 132 : kind == 3 ? 136 : 75);
}
void a64_cpuid(cpu_t *c) {
    /* the instruction set the 32-bit lifter implements: up to SSE4.1 and POPCNT, no AVX; the same family/model as the
       x86-64 layer offers. glibc's i386 string functions choose their SSE2/SSSE3 variants from this. Leaf 7 answers all
       zeros: no RTM/HLE (glibc's lock elision would run xbegin/xend/xabort) and no PKU (rdpkru), which the lifter does
       not carry; if reached anyway they stop by name (a64_unimpl: "instruction not lifted at ...: xbegin"). */
    uint32_t leaf = c->r[EAX], a = 0, b = 0, cx = 0, d = 0;
    if (leaf == 0) { a = 7; b = 0x756e6547; d = 0x49656e69; cx = 0x6c65746e; }
    else if (leaf == 1) { a = 0x000306a9; b = 0x00010800; cx = 1u << 0 | 1u << 9 | 1u << 19 | 1u << 23; d = LX32_HWCAP; }
    else if (leaf == 0x80000000) a = 0x80000001;
    else if (leaf == 0x80000001) cx = 1u << 0;   /* lahf/sahf */
    c->r[EAX] = a; c->r[EBX] = b; c->r[ECX] = cx; c->r[EDX] = d;
}
uint64_t a64_rdtsc(void) { return mach_absolute_time(); }
void a64_fx(cpu_t *c, int op) { (void)op; a64_unimpl(c, c->eip, "x87 operation"); }
#endif

/* ---------------------------------------------------------------- XDG folders onto ~/Library (as linux/lx_rt.c) */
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
    /* GTK and GLib on the Mac, as linux/lx_rt.c sets them */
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

/* ---------------------------------------------------------------- the process */
extern char **environ;
static uint32_t push_bytes(uint32_t *sp, const void *p, size_t n) { *sp -= (uint32_t)n; memcpy(G2H(*sp), p, n); return *sp; }

int main(int argc, char **argv) {
    const lx32_image *d = &lx32_img;
    uint32_t n = sizeof lx32_exe; if (_NSGetExecutablePath(lx32_exe, &n)) lx32_exe[0] = 0;
    xdg(d->name);
    window_init();

    /* the image: every module at its placed address */
    for (uint32_t k = 0; k < d->nchunk; k++) {
        const lx32_chunk *ch = &d->chunks[k];
        if ((uint64_t)ch->at + ch->size > LX32_TOP) die("an image chunk is outside the window");
        memcpy(G2H(ch->at), ch->bytes, ch->size);
        claim(ch->at & ~(hpg - 1), (uint32_t)(((uint64_t)ch->at + ch->size + hpg - 1) & ~(uint64_t)(hpg - 1)));
    }
    /* brk: right after the program, up to 1 GB or the next thing placed (glibc's malloc moves to mmap when brk stops) */
    lx32_brk_lo = lx32_brk_cur = (d->end + hpg - 1) & ~(hpg - 1);
    uint64_t bh = (uint64_t)lx32_brk_lo + (1u << 30);
    for (int k = 0; k < nused; k++) if (used[k].lo >= lx32_brk_lo && used[k].lo < bh) { bh = used[k].lo; break; }
    if (bh > LX32_TOP) bh = LX32_TOP;
    lx32_brk_hi = (uint32_t)bh;
    claim(lx32_brk_lo, lx32_brk_hi);
    /* the stack */
    claim(LX32_STACK_TOP - lx32_stack_size, LX32_STACK_TOP);

    /* strings at the top, then 16 random bytes, the auxiliary vector, envp, argv, argc (i386 System V ABI) */
    uint32_t sp = LX32_STACK_TOP - 64;
    int envc = 0; while (environ[envc]) envc++;
    uint32_t *av = calloc((size_t)argc + 1, 4), *ev = calloc((size_t)envc + 1, 4);
    if (!av || !ev) die("no memory");
    for (int k = argc - 1; k >= 0; k--) av[k] = push_bytes(&sp, argv[k], strlen(argv[k]) + 1);
    for (int k = envc - 1; k >= 0; k--) ev[k] = push_bytes(&sp, environ[k], strlen(environ[k]) + 1);
    uint32_t plat = push_bytes(&sp, LX32_PLATFORM, sizeof LX32_PLATFORM);
    uint8_t rnd[16]; arc4random_buf(rnd, sizeof rnd); uint32_t rp = push_bytes(&sp, rnd, 16);
    uint32_t aux[][2] = {
        {AT_PHDR, d->phdr}, {AT_PHENT, d->phent}, {AT_PHNUM, d->phnum}, {AT_PAGESZ, 4096},
        {AT_BASE, d->ldso_base}, {AT_FLAGS, 0}, {AT_ENTRY, d->entry},
        {AT_UID, getuid()}, {AT_EUID, geteuid()}, {AT_GID, getgid()}, {AT_EGID, getegid()},
        {AT_PLATFORM, plat}, {AT_HWCAP, LX32_HWCAP}, {AT_CLKTCK, 100}, {AT_SECURE, 0}, {AT_RANDOM, rp},
        {AT_HWCAP2, 0}, {AT_EXECFN, av[0]}, {AT_NULL, 0}};
    size_t words = 1 + (size_t)argc + 1 + (size_t)envc + 1 + 2 * (sizeof aux / sizeof *aux);
    sp = (uint32_t)((sp - 4 * words) & ~15u);
    uint32_t *w = G2H(sp);
    *w++ = (uint32_t)argc;
    for (int k = 0; k < argc; k++) *w++ = av[k];
    *w++ = 0;
    for (int k = 0; k < envc; k++) *w++ = ev[k];
    *w++ = 0;
    memcpy(w, aux, sizeof aux);
    free(av); free(ev);

    cpu_t *c = aligned_alloc(64, (sizeof(cpu_t) + 63) & ~(size_t)63);
    if (!c) die("no memory");
    memset(c, 0, sizeof *c);
#if defined(LX32_MIPS)
    /* v0: an atexit function from a dynamic linker, 0 = none; t9 = pc = the entry (position-independent start-up code
       computes $gp from t9); FCSR 0 (round to nearest, no traps) */
    c->m.r[29] = sp; c->m.r[2] = 0; c->m.pc = c->m.r[25] = d->start;
    lx32_run(lx32_thread_main(c));
#elif defined(LX32_ARM)
    /* r0: an atexit function from a dynamic linker, 0 = none (ELF_PLAT_INIT); pc the entry, bit 0 = Thumb as e_entry
       says; the kernel user helpers' version word (five helpers) at the top of the vector page */
    c->r[13] = sp; c->r[0] = 0; c->r[15] = d->start;
    *(uint32_t *)G2H(0xffff0ffcu) = 5;
    lx32_run(lx32_thread_main(c));
#else
    c->r[ESP] = sp; c->r[EDX] = 0;                   /* edx: an atexit function from a dynamic linker, 0 = none */
    c->mxcsr = 0x1f80; c->fcw = 0x37f;               /* Linux's initial x87 control word: 64-bit precision */
    for (int k = 0; k < 8; k++) c->ftag[k] = 1;
    c->fop = FOP(F_RAW, 2); c->fres = 0x202 & FL_ARITH;
    c->eip = d->start;
    lx32_run(lx32_thread_main(c));
#endif
}
