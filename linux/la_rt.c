/* The runtime of a lifted arm64 Linux program (tools/a64lift/la64.py, docs/LINUX.md 1).

   main() maps the program's image at the address the lift moved it to, builds the stack an arm64 Linux kernel builds
   for a new process (argc, argv, envp, the auxiliary vector), and starts the program at its entry point with la_go.
   Lifted regions chain with guaranteed tail calls and come back through la_go for every computed transfer, so the
   host stack stays flat whatever the guest does with its own. The system call instruction lands in la_svc: the
   arm64 numbering is mapped onto the Linux layer's names (linux/lx_sysnr.h) and served by lx_sys (linux/lx_sys.c),
   the same code the x86-64 route uses, with lx_abi_a64 set for the structures whose layout differs. Threads, signals
   and process calls are here, on the arm64 register file.

   A dynamically linked program comes two ways (tools/elf2mac.py Link). With glibc, ld.so is lifted with the rest and
   does what it does on Linux (relocations, TLS variant I, TLS descriptors, IRELATIVE, the inits, dlopen): the process
   starts at ld.so's entry with AT_BASE, and lx_sys.c's vcall answers its open/read/mmap of the build set's files.
   Without glibc the build-time linker relocated everything, and this file does the rest before the entry point: the
   static TLS area (variant I: a 16-byte TCB at tp, each module's block above it), the IRELATIVE resolvers, the inits.
   Calls into the Mac's libraries arrive as svc with x8 = LX_BRIDGE_NR + id (la_bridge, linux/lx_bridge.c).

   Signals reach the program's handlers precisely. A memory fault (SIGSEGV, SIGBUS), an illegal instruction or a
   breakpoint inside lifted code is delivered with the arm64 frame Linux builds: the lift stores every register written
   since the last fault point and the instruction's own pc into la_cpu before each load, store or atomic
   (tools/a64lift/la64.py flush), so la_cpu is the program's state at the faulting instruction; the host's fault
   handler leaves the lifted frames (siglongjmp to the thread's la_run) and the handler runs with fault_address, si_addr
   and the registers in its ucontext. Every such instruction and the one after it are entry points, so a handler that
   retries, skips or longjmps resumes there. Asynchronous signals are taken at the next jump between regions, at every
   loop back-edge (a check of lx_sig_flag), and on the way back from a system call; a system call blocked in the Mac's
   kernel is interrupted (a thread a signal is posted to is woken with SIGINFO, the Mac signals the program handles
   are installed without SA_RESTART) and, when the handler asked for SA_RESTART, runs again from its svc. Handlers run
   on the thread's sigaltstack when SA_ONSTACK asks for it.

   The riscv64 and ppc64le routes (tools/glift) run on this same file, built with LA_ISA_RV64 or LA_ISA_PPC64: their
   register files (linux/rv_cpu.h, pp_cpu.h) name the registers used here through the same macros (LA_SP, LA_TP,
   LA_LR, LA_A, LA_SYSNR), and what differs is in #if blocks: the system call numbers (riscv64 uses the generic table
   with arm64; ppc64 its own, and answers errors in r3 with CR0.SO), the struct sigaction (riscv64 has no restorer),
   the signal frame each kernel builds, the auxiliary vector, and the thread pointer's place (r13 on ppc64 is 0x7000
   past the TCB, as glibc expects). */
#include "lx_common.h"
#include <os/os_sync_wait_on_address.h>
#include "lx.h"
#include "lx_sysnr.h"
#if defined(LA_ISA_RV64)
#include "rv_cpu.h"
#elif defined(LA_ISA_PPC64)
#include "pp_cpu.h"
#elif defined(LA_ISA_MIPS64)
#include "mp_cpu.h"
#else
#include "la_cpu.h"
#endif
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <poll.h>
#include <setjmp.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
#include <os/os_sync_wait_on_address.h>

extern char **environ;
extern int lx_abi_a64, lx_abi_rv, lx_abi_ppc, lx_abi_mips;
/* the register a function and a system call return in (MIPS: v0, the first argument being a0), and the signal numbers
   this file names (MIPS numbers them its own way: linux/mp_cpu.h) */
#ifndef LA_RET
#define LA_RET(c) LA_A(c, 0)
#endif
#ifndef LA_SIGKILL
#define LA_SIGKILL 9
#define LA_SIGSTOP 19
#define LA_SIGCHLD 17
#define LA_SIGURG 23
#define LA_SIGWINCH 28
#define LA_SIGCONT 18
#endif
char lx_exe[1024];
uint64_t lx_brk_lo, lx_brk_cur, lx_brk_hi;
uint64_t lx_stack_size = 8ull << 20;
__thread lx_thread *lx_self;
volatile int lx_sig_flag;

#if defined(LA_ISA_A64)
/* the thread-local state the vendored semantics keep beside the registers (tools/a64lift/a64sem.py PRELUDE): the
   exclusive monitor, FPCR, the SME save pointer, and slots it declares for programs this route never lifts */
__thread uint64_t __arm_sp, __arm_excl_addr, __arm_excl_lo, __arm_excl_hi, __arm_tpidr2, __arm_svcr, __arm_sprr, __arm_fpcr;
/* the larger NEON operations (SHA, FMLAL, BFDOT, FCVTXN, FADDP on halves) are C: linux/la_neon.c, vendored with the
   semantics */
__thread uint64_t __arm_xr[96] __attribute__((aligned(16)));
__thread uint8_t __arm2x86_native_hint, __arm2x86_async_carry;
__thread uint8_t __arm2x86_rf[208] __attribute__((aligned(16)));
__thread uint8_t __arm2x86_amx_x[512], __arm2x86_amx_y[512], __arm2x86_amx_z[4096];
uint64_t __arm_tsd_off;
void *__arm2x86_lookup(uint64_t a) { fprintf(stderr, "linux: a native call to %#llx from lifted arm64 code\n", (unsigned long long)a); _exit(70); }
void __arm2x86_unimplemented(uint64_t a) { la_unlifted(0, a, "the semantics marked this instruction unimplemented"); }
void __arm2x86_trap(uint64_t a) { la_trap(0, a, 5); }
void __arm2x86_nofeature(uint64_t a, uint64_t f) { (void)f; la_unlifted(0, a, "an instruction this processor family does not have"); }
#endif

/* lx_sys.c's x86-64 entry (lx_syscall) and its X11 poll need these. A static arm64 program links neither the X11
   layer nor the bridges, so these stand in (weak: a dynamic one links the real ones); an arm64 program never reaches
   lx_syscall, it enters by la_svc */
__attribute__((weak)) int lx_x11_fd(void) { return -1; }
__attribute__((weak)) int lx_x11_poll(struct pollfd *fds, int n, int timeout) { (void)fds; (void)n; (void)timeout; return -1; }
__attribute__((weak)) int64_t lx_bridge(cpu_t *c, uint32_t id) { (void)c; fprintf(stderr, "linux: bridge %u from an arm64 program\n", id); _exit(70); }
__attribute__((weak)) int64_t la_bridge(la_cpu *c, uint32_t id) { (void)c; fprintf(stderr, "linux: bridge %u: this program has no bridged libraries\n", id); _exit(70); }
int lx_deliver(cpu_t *c, lx_thread *t, uint64_t rip, int64_t nr) { (void)c; (void)t; (void)rip; (void)nr; _exit(70); }
__thread int lx_resuming;   /* (lx_syscall's rt_sigreturn: x86-64 only) */

/* ---------------------------------------------------------------- dispatch */
static __thread la_cpu *la_cur;     /* this thread's registers (a fault report reads pc from here) */
static void sig_check(la_cpu *c);
#define LA_SIGRET 0xfff00000100ull  /* the return address a signal handler gets (Linux: the vDSO trampoline) */
static void sig_return(la_cpu *c);
static la_cpu *main_cpu;           /* the first thread's registers */
static __thread jmp_buf *host_ret;  /* a guest call in progress (la_guest_call): where its function's return lands */
static uint64_t tls_tp(void);
/* guest addresses that are the runtime's, not lifted code (LX_STUB, linux/lx.h; tools/elf2mac.py LX_STUB_TLSDESC) */
enum { STUB_TLSDESC = 4 };
static void stub(la_cpu *c, int k) {
    switch (k) {
    case LX_STUB_TLS_GET_ADDR: {      /* __tls_get_addr(&{module, offset}): every block is static, at tp + tpoff */
        const uint64_t *ti = (const uint64_t *)(uintptr_t)LA_A(c, 0);
        const lx_link *L = lx_img_desc.link;
        if (!L || ti[0] < 1 || ti[0] > L->ntls) { fprintf(stderr, "linux: __tls_get_addr for module %llu\n", (unsigned long long)ti[0]); _exit(70); }
        /* DTPREL is biased by LA_DTV_BIAS on riscv64 (0x800) and ppc64 (0x8000): the address adds it back */
        LA_RET(c) = LA_TP(c) + (uint64_t)L->tls[ti[0] - 1].tpoff + ti[1] + LA_DTV_BIAS; c->pc = LA_LR(c); return;
    }
    case STUB_TLSDESC:                /* a static TLS descriptor's resolver: the offset from tp is its argument */
        LA_A(c, 0) = *(const uint64_t *)(uintptr_t)(LA_A(c, 0) + 8); c->pc = LA_LR(c); return;
    case LX_STUB_HOST_RET:
        if (host_ret) longjmp(*host_ret, 1);
        fprintf(stderr, "linux: a guest function returned to the host with no call waiting\n"); _exit(70);
    default:
        fprintf(stderr, "linux: runtime address %#llx\n", (unsigned long long)c->pc); _exit(70);
    }
}

void la_go(la_cpu *c) {
    if (__builtin_expect(lx_sig_flag, 0)) sig_check(c);
    uint64_t a = c->pc;
    if (__builtin_expect(a >= LX_STUB_BASE, 0)) {
        if (a == LA_SIGRET) sig_return(c);
        else if (a - LX_STUB_BASE < 16ull * 8 && !(a & 15)) stub(c, (int)((a - LX_STUB_BASE) / 16));
        a = c->pc;
    }
    for (uint32_t u = 0; u < la_nunits; u++) {
        const la_unit *U = &la_units[u];
        if (a < U->lo || a >= U->hi) continue;
        uint64_t lo = 0, hi = *U->n;
        while (lo < hi) { uint64_t m = (lo + hi) / 2; if (U->entries[m].addr < a) lo = m + 1; else hi = m; }
        if (lo >= *U->n || U->entries[lo].addr != a) break;
        __attribute__((musttail)) return U->entries[lo].fn(c);
    }
    la_nocode(c, a);
}

static __attribute__((noreturn)) void die(int code) { fflush(0); _exit(code); }
void la_nocode(la_cpu *c, uint64_t pc) {
    if (c) {   /* memory the program asked to be executable: run-time code, named with the library that jumped there (x30) */
        const lx_mod *m = lx_mod_at(LA_LR(c), 1); char why[600];
        if (lxc_code_explain(pc, m ? (const void *)(uintptr_t)m->lo : (const void *)(uintptr_t)lx_img_desc.base, m ? m->hi - m->lo : lx_img_desc.size,
                             m ? m->soname : lx_img_desc.name, why, sizeof why)) { fprintf(stderr, "linux: %s\n", why); die(77); }
    }
    fprintf(stderr, "linux: no lifted code at %#llx (a computed jump or call the lift did not find: link register %#llx)\n",
            (unsigned long long)pc, c ? (unsigned long long)LA_LR(c) : 0ull);
    die(70);
}
void la_unlifted(la_cpu *c, uint64_t pc, const char *why) {
    (void)c;
    fprintf(stderr, "linux: instruction at %#llx was not lifted: %s\n", (unsigned long long)pc, why);
    die(70);
}
static void trap_to_handler(la_cpu *c, uint64_t pc, int sig);
void la_trap(la_cpu *c, uint64_t pc, int sig) {
    /* udf (SIGILL, ILL_ILLOPC) and brk (SIGTRAP, TRAP_BRKPT) to the program's handler: la_cpu holds its registers (the
       lift stored them before the call) and pc names the instruction */
    trap_to_handler(c, pc, sig);
    fprintf(stderr, "linux: %s at %#llx\n", sig == 4 ? "illegal instruction (SIGILL)" : "breakpoint (SIGTRAP)", (unsigned long long)pc);
    die(128 + (sig == 4 ? SIGILL : SIGTRAP));
}
#if defined(LA_ISA_A64)
/* FPCR written by the program (msr fpcr): the host's own floating-point control takes the same rounding mode and
   flush-to-zero, so the host instructions the lifted code runs round as the program asked. arm64: FPCR itself (RMode,
   FZ, DN, AHP, FZ16); x86-64: MXCSR's rounding control and FTZ/DAZ */
void __arm2x86_set_fpcr(uint64_t v) {
#if defined(__aarch64__)
    uint64_t keep = (1ull << 26) | (1ull << 25) | (1ull << 24) | (3ull << 22) | (1ull << 19);
    __asm__ volatile("msr fpcr, %0" : : "r"(v & keep));
#else
    static const unsigned rc[4] = {0x0000u, 0x4000u, 0x2000u, 0x6000u};
    unsigned m; __asm__ volatile("stmxcsr %0" : "=m"(m));
    m &= ~(0x8040u | 0x6000u);
    if (v & (1ull << 24)) m |= 0x8040u;
    m |= rc[(v >> 22) & 3];
    __asm__ volatile("ldmxcsr %0" : : "m"(m));
#endif
}
uint64_t __arm2x86_cntpct(void) { return la_cntvct(); }
/* FPSR's cumulative exception flags (IOC 0, DZC 1, OFC 2, UFC 3, IXC 4, IDC 7) and QC (27): the host's own. x86-64:
   MXCSR's IE ZE OE UE PE DE; QC (saturation) lives in a thread-local word there */
static __thread uint64_t fpsr_qc __attribute__((unused));
uint64_t la_get_fpsr(void) {
#if defined(__aarch64__)
    uint64_t v; __asm__ volatile("mrs %0, fpsr" : "=r"(v)); return v;
#else
    unsigned m; __asm__ volatile("stmxcsr %0" : "=m"(m));
    return (m & 1) | (m >> 2 & 1) << 1 | (m >> 3 & 1) << 2 | (m >> 4 & 1) << 3 | (m >> 5 & 1) << 4 | (m >> 1 & 1) << 7 | fpsr_qc;
#endif
}
void la_set_fpsr(uint64_t v) {
#if defined(__aarch64__)
    __asm__ volatile("msr fpsr, %0" : : "r"(v));
#else
    unsigned m; __asm__ volatile("stmxcsr %0" : "=m"(m));
    m = (m & ~0x3fu) | (unsigned)((v & 1) | (v >> 1 & 1) << 2 | (v >> 2 & 1) << 3 | (v >> 3 & 1) << 4 | (v >> 4 & 1) << 5 | (v >> 7 & 1) << 1);
    __asm__ volatile("ldmxcsr %0" : : "m"(m));
    fpsr_qc = v & (1ull << 27);
#endif
}
uint64_t la_rndr(void) { uint64_t v; arc4random_buf(&v, sizeof v); return v; }   /* FEAT_RNG's rndr/rndrrs */
#endif
uint64_t la_cntvct(void) {
    /* the generic timer at 24 MHz (cntfrq_el0 says so): mach ticks are 24 MHz on Apple silicon, nanoseconds on Intel */
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    uint64_t t = mach_absolute_time();
    if (tb.numer == 125 && tb.denom == 3) return t;
    return (uint64_t)((__uint128_t)t * tb.numer / tb.denom * 24 / 1000);
}

/* ---------------------------------------------------------------- threads */
static int64_t tid_next;
static __thread int64_t my_tid;
static __thread uint64_t clear_tid;
static int64_t gettid_(void) { if (!my_tid) my_tid = getpid(); return my_tid; }
static cpu_t dummy_cpu;              /* lx_sys's x86-64 register argument: no arm64 call it serves reads it */

/* Signals are kept two ways, as Linux keeps them: process-directed ones (kill, a Mac signal) in `pending`, any thread
   that does not block one takes it; thread-directed ones (tgkill, tkill) in the target thread's own tpending. glibc
   needs the second: pthread_cancel and setuid/setgid in a threaded program (SIGCANCEL, SIGSETXID) tgkill one thread
   each, and their handlers act only on si_code SI_TKILL from this pid (glibc's sigcancel_handler and
   sighandler_setxid return at once otherwise; setxid then waits forever for the threads to answer). */
static __thread uint64_t tpending;          /* atomic: this thread's own */
static __thread int32_t tcode[65];          /* the si_code each of them came with */
static int32_t pcode[65], ppid_[65];         /* the same for process-directed ones (and the sender's pid) */
static __thread int32_t ttmr[65]; static __thread uint64_t tval[65];   /* SI_TIMER: the timer's id and value */
static int32_t ptmr[65]; static uint64_t pval[65];
static uint32_t sigseq;                      /* moves on every signal marked: rt_sigtimedwait waits on it */
static void kick(void) { __atomic_add_fetch(&sigseq, 1, __ATOMIC_SEQ_CST); os_sync_wake_by_address_all(&sigseq, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE); }
static __thread uint64_t blocked;
#define LA_MAXTHR 1024
static struct { int64_t tid; uint64_t *pend; int32_t *code; int32_t *tmr; uint64_t *val; pthread_t pt; } thr[LA_MAXTHR];
static pthread_mutex_t thr_mu = PTHREAD_MUTEX_INITIALIZER;
static int thr_top;                          /* slots in use are below this (a blocked signal keeps la_go looking) */
static void reg_thread(int64_t tid) {
    pthread_mutex_lock(&thr_mu);
    for (int k = 0; k < LA_MAXTHR; k++) if (!thr[k].tid) { thr[k].tid = tid; thr[k].pend = &tpending; thr[k].code = tcode; thr[k].tmr = ttmr; thr[k].val = tval; thr[k].pt = pthread_self(); if (k >= thr_top) thr_top = k + 1; break; }
    pthread_mutex_unlock(&thr_mu);
}
static void unreg_thread(void) {
    pthread_mutex_lock(&thr_mu);
    for (int k = 0; k < LA_MAXTHR; k++) if (thr[k].pend == &tpending) { thr[k].tid = 0; thr[k].pend = 0; thr[k].code = 0; }
    pthread_mutex_unlock(&thr_mu);
}
/* a signal was posted: wake the thread(s) that may take it out of a blocking call in the Mac's kernel (SIGINFO, a Mac
   signal no Linux one maps to, handled by doing nothing and without SA_RESTART: the call returns EINTR, la_svc then
   delivers). tid 0: every thread (a process-directed signal) */
static void poke(int64_t tid) {
    pthread_mutex_lock(&thr_mu);
    for (int k = 0; k < thr_top; k++)
        if (thr[k].tid && (!tid || thr[k].tid == tid) && !pthread_equal(thr[k].pt, pthread_self())) pthread_kill(thr[k].pt, SIGINFO);
    pthread_mutex_unlock(&thr_mu);
}
static void poked(int m) { (void)m; }
static int any_thread_pending(void) {
    int r = 0;
    pthread_mutex_lock(&thr_mu);
    for (int k = 0; k < thr_top && !r; k++) if (thr[k].pend && __atomic_load_n(thr[k].pend, __ATOMIC_SEQ_CST)) r = 1;
    pthread_mutex_unlock(&thr_mu);
    return r;
}

/* the thread's dispatch point: a synchronous signal (a fault in lifted code, a trap) comes back here with a fresh host
   stack and the signal's frame built on the guest's; then the handler runs */
static __thread sigjmp_buf run_jb;
static __thread int run_set, in_layer;
static __thread struct { int sig, code; uint64_t addr; } sync_si;
static void sync_deliver(la_cpu *c);
static __attribute__((noreturn)) void la_run(la_cpu *c) {
    run_set = 1;
    if (sigsetjmp(run_jb, 1)) sync_deliver(la_cur);
    la_go(c);
    fprintf(stderr, "linux: lifted code returned to the runtime\n"); _exit(75);
}
static __thread uint64_t ss_sp, ss_size;   /* sigaltstack (a new thread starts with none, as on Linux) */
static __thread int ss_flags;
struct boot { la_cpu *c; int64_t tid; uint64_t clear, mask; };
static void *thread_boot(void *p) {
    struct boot *b = p;
    my_tid = b->tid; clear_tid = b->clear; blocked = b->mask; la_cpu *c = b->c; free(b);
    reg_thread(my_tid);
    la_cur = c;
    la_run(c);   /* returns only by thread_exit */
}
static void futex_wake(uint64_t addr) {
    uint64_t a[6] = {addr, 1 /* FUTEX_WAKE */, 0x7fffffff, 0, 0, 0};
    lx_sys(LX_futex, a, &dummy_cpu);
}
static __attribute__((noreturn)) void thread_exit(void) {
    if (clear_tid) { *(volatile uint32_t *)(uintptr_t)clear_tid = 0; futex_wake(clear_tid); }
    unreg_thread();
    pthread_exit(0);
}
enum { CL_VM = 0x100, CL_VFORK = 0x4000, CL_THREAD = 0x10000, CL_SETTLS = 0x80000, CL_PARENT_SETTID = 0x100000,
       CL_CHILD_CLEARTID = 0x200000, CL_CHILD_SETTID = 0x1000000 };
static int64_t do_clone(la_cpu *c, uint64_t next, uint64_t flags, uint64_t sp, uint64_t ptid, uint64_t tls, uint64_t ctid) {
    if (!(flags & CL_VM) || ((flags & CL_VFORK) && !(flags & CL_THREAD))) {
        /* a new process: fork, the child goes on from the same instruction with 0. A vfork (arm64 has no vfork call:
           glibc's vfork and posix_spawn are clone(CLONE_VM | CLONE_VFORK)) runs as a fork child on the stack it names.
           glibc's _Fork asks for CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID on its own tid word: without them the child
           kept the parent's tid there (owner checks of its mutexes, raise) */
        fflush(0);
        pid_t p = fork();
        if (p < 0) return -lx_errno(errno);
        if (p == 0) {
            my_tid = 0; clear_tid = 0;
            /* the child has only this thread, as on Linux (and the lock another thread may have held is new) */
            pthread_mutex_init(&thr_mu, 0); memset(thr, 0, sizeof thr); thr_top = 0; reg_thread(getpid());
            if (flags & CL_CHILD_SETTID) *(uint32_t *)(uintptr_t)ctid = (uint32_t)getpid();
            if (flags & CL_CHILD_CLEARTID) clear_tid = ctid;
            if (sp) LA_SP(c) = sp;
            return 0;
        }
        if (flags & CL_PARENT_SETTID) *(uint32_t *)(uintptr_t)ptid = (uint32_t)p;
        return p;
    }
    if (!(flags & CL_THREAD)) return -38;   /* shared memory without a shared thread group: not in the layer */
    la_cpu *n = aligned_alloc(64, (sizeof(la_cpu) + 63) & ~(size_t)63); memcpy(n, c, sizeof *n);
    LA_RET(n) = 0; n->pc = next; if (sp) LA_SP(n) = sp;
#if defined(LA_ISA_MIPS64)
    n->r[7] = 0;                            /* a3: no error */
#endif
#if defined(LA_ISA_PPC64)
    n->cr[0] &= ~1;                         /* a system call's success: CR0.SO clear */
#endif
    if (flags & CL_SETTLS) LA_TP(n) = tls;
    int64_t tid = __atomic_add_fetch(&tid_next, 1, __ATOMIC_SEQ_CST) + getpid() + 1000;
    if (flags & CL_PARENT_SETTID) *(uint32_t *)(uintptr_t)ptid = (uint32_t)tid;
    if (flags & CL_CHILD_SETTID) *(uint32_t *)(uintptr_t)ctid = (uint32_t)tid;
    struct boot *b = malloc(sizeof *b);
    b->c = n; b->tid = tid; b->clear = (flags & CL_CHILD_CLEARTID) ? ctid : 0; b->mask = blocked;   /* the mask is inherited */
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 1u << 20);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t pt;
    if (pthread_create(&pt, &at, thread_boot, b)) { free(b); free(n); return -11; }
    return tid;
}

/* ---------------------------------------------------------------- signals */
/* the kernel's struct sigaction on arm64: handler, flags, restorer, mask (rt_sigaction with an 8-byte sigset) */
typedef struct { uint64_t handler, flags, restorer, mask; } la_sigact;
static la_sigact acts[65];
static uint64_t pending;   /* process-wide, atomic: arrived and not yet delivered */
enum { SA_SIGINFO_ = 4, SA_NODEFER_ = 0x40000000 };
#define SA_RESETHAND_ 0x80000000ull
#if defined(LA_ISA_MIPS64)
/* MIPS: HUP INT QUIT ILL TRAP ABRT EMT FPE KILL BUS SEGV SYS PIPE ALRM TERM USR1 USR2 CHLD PWR WINCH URG IO STOP TSTP
   CONT TTIN TTOU VTALRM PROF XCPU XFSZ (asm/signal.h); EMT and PWR have no Mac twin that means them */
static const int l2m[32] = {0, SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGEMT, SIGFPE, SIGKILL, SIGBUS, SIGSEGV,
                            SIGSYS, SIGPIPE, SIGALRM, SIGTERM, SIGUSR1, SIGUSR2, SIGCHLD, 0, SIGWINCH, SIGURG, SIGIO, SIGSTOP,
                            SIGTSTP, SIGCONT, SIGTTIN, SIGTTOU, SIGVTALRM, SIGPROF, SIGXCPU, SIGXFSZ};
#else
static const int l2m[32] = {0, SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGKILL, SIGUSR1,
                            SIGSEGV, SIGUSR2, SIGPIPE, SIGALRM, SIGTERM, 0, SIGCHLD, SIGCONT, SIGSTOP, SIGTSTP, SIGTTIN,
                            SIGTTOU, SIGURG, SIGXCPU, SIGXFSZ, SIGVTALRM, SIGPROF, SIGWINCH, SIGIO, 0, SIGSYS};
#endif
int lx_mac_sig(int s) { return s > 0 && s < 32 ? l2m[s] : 0; }
static int linux_sig(int m) { for (int k = 1; k < 32; k++) if (l2m[k] == m) return k; return 0; }

static void host_signal(int m) {
    /* an asynchronous signal for a handler the program installed: delivered at the next region boundary (la_go) */
    int s = linux_sig(m);
    if (s) { pcode[s] = 0; ppid_[s] = 0; __atomic_or_fetch(&pending, 1ull << (s - 1), __ATOMIC_SEQ_CST); lx_sig_flag = 1; kick(); }
}
static void set_host(int m, uint64_t h) {
    /* the Mac side of the program's action: its handler interrupts a blocking call (no SA_RESTART: la_svc restarts it
       when the program's own action asks), and runs with every Mac signal blocked (it only marks the signal pending) */
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    if (h == 1) sa.sa_handler = SIG_IGN; else if (h == 0) sa.sa_handler = SIG_DFL; else { sa.sa_handler = host_signal; sigfillset(&sa.sa_mask); }
    sigaction(m, &sa, 0);
}
/* a fault inside lifted code: la_cpu holds the program's registers at the faulting instruction (la64 flush), so its
   handler gets them. Anywhere else (the layer's own code, a guest call from a Mac thread), or with no handler, or
   blocked (Linux kills then too): stop, naming it */
static void host_fault(int m, siginfo_t *si, void *uc) {
    (void)uc;
    la_cpu *c = la_cur; int s = linux_sig(m);
    if (c && run_set && !in_layer && !host_ret && s && acts[s].handler > 1 && !(blocked & (1ull << (s - 1)))) {
        sync_si.sig = s; sync_si.code = si->si_code; sync_si.addr = (uint64_t)(uintptr_t)si->si_addr;
        siglongjmp(run_jb, 1);
    }
    fprintf(stderr, "linux: %s at address %p (pc %#llx)%s\n",
            m == SIGSEGV ? "segmentation fault" : m == SIGBUS ? "bus error" : "floating-point exception",
            si->si_addr, c ? (unsigned long long)c->pc : 0ull,
            in_layer ? " inside the Linux layer (a system call's argument pointed at no memory)" : "");
    die(128 + m);
}

#if defined(LA_ISA_A64)
/* rt_sigframe on the guest stack: siginfo (128 bytes), then the ucontext: flags, link, stack (24), sigmask (8 + 120),
   the sigcontext at 176 (fault_address, x0-x30, sp, pc, pstate, then 4096 bytes of records: fpsimd_context) */
enum { UC_SIGMASK = 40, UC_MCTX = 176, MC_REGS = 8, MC_SP = 256, MC_PC = 264, MC_PSTATE = 272, MC_RES = 288,
       UC_SIZE = MC_RES + 4096 + UC_MCTX, FPSIMD_MAGIC = 0x46508001, FPSIMD_SIZE = 528 };
enum { SA_ONSTACK_ = 0x08000000, SA_RESTART_ = 0x10000000, SS_ONSTACK_ = 1, SS_DISABLE_ = 2, UC_STACK = 16 };
static int on_altstack(uint64_t sp) { return ss_size && sp - ss_sp < ss_size; }
#endif
/* stack_t as the program reads it: sp, flags, size; MIPS: sp, size, flags */
#if defined(LA_ISA_MIPS64)
#define STACK_T_ORDER(st) do { uint64_t t_ = (st)[1]; (st)[1] = (st)[2]; (st)[2] = t_; } while (0)
#else
#define STACK_T_ORDER(st) (void)0
#endif
__attribute__((unused)) static void siginfo_fill(uint8_t *f, int s, int code, int pid, int fault, uint64_t addr, int tmr, uint64_t val) {
    int32_t si[4] = {s, 0, code, 0}; memcpy(f, si, 16);              /* signo, errno, code */
    if (fault) memcpy(f + 16, &addr, 8);                              /* si_addr */
    else if (code == -2) { int32_t tv[2] = {tmr, 0}; memcpy(f + 16, tv, 8); memcpy(f + 24, &val, 8); }   /* SI_TIMER */
    else { int32_t pu[2] = {pid, pid ? (int32_t)getuid() : 0}; memcpy(f + 16, pu, 8); }   /* si_pid, si_uid */
}
#if defined(LA_ISA_RV64)
/* rt_sigframe on riscv64: siginfo (128), then the ucontext (960): flags, link, stack (24), sigmask (8 + 120), the
   sigcontext at 176: pc, x1-x31 (256), then f0-f31 and fcsr (the D state, 264) */
enum { RV_UC = 128, RV_UC_SIZE = 960, RV_MC = 176, RV_FP = 256 };
enum { SA_ONSTACK_ = 0x08000000, SA_RESTART_ = 0x10000000, SS_ONSTACK_ = 1, SS_DISABLE_ = 2, UC_STACK = 16, UC_SIGMASK = 40 };
static int on_altstack(uint64_t sp) { return ss_size && sp - ss_sp < ss_size; }
static void deliver(la_cpu *c, int s, int code, int pid, int fault, uint64_t addr, int tmr, uint64_t val) {
    la_sigact *a = &acts[s];
    uint64_t top = LA_SP(c);
    if ((a->flags & SA_ONSTACK_) && ss_size && !on_altstack(LA_SP(c))) top = ss_sp + ss_size;
    uint64_t sp = (top - RV_UC - RV_UC_SIZE) & ~15ull;
    uint8_t *f = (uint8_t *)(uintptr_t)sp, *uc = f + RV_UC, *mc = uc + RV_MC;
    memset(f, 0, RV_UC + RV_UC_SIZE);
    siginfo_fill(f, s, code, pid, fault, addr, tmr, val);
    uint64_t st[3] = {ss_sp, (uint64_t)(ss_size ? (on_altstack(LA_SP(c)) ? SS_ONSTACK_ : 0) : SS_DISABLE_), ss_size};
    memcpy(uc + UC_STACK, st, 24); memcpy(uc + UC_SIGMASK, &blocked, 8);
    memcpy(mc, &c->pc, 8); memcpy(mc + 8, &c->x[1], 31 * 8);
    memcpy(mc + RV_FP, c->f, 256); uint32_t fc = rv_fcsr_get(c); memcpy(mc + RV_FP + 256, &fc, 4);
    blocked |= a->mask | ((a->flags & SA_NODEFER_) ? 0 : 1ull << (s - 1));
    uint64_t h = a->handler;
    if (a->flags & SA_RESETHAND_) a->handler = 0;
    LA_A(c, 0) = (uint64_t)s; LA_A(c, 1) = (uint64_t)(uintptr_t)f; LA_A(c, 2) = (uint64_t)(uintptr_t)uc;
    LA_SP(c) = sp; LA_LR(c) = LA_SIGRET; c->pc = h;
}
static void sig_return(la_cpu *c) {
    uint8_t *uc = (uint8_t *)(uintptr_t)LA_SP(c) + RV_UC, *mc = uc + RV_MC;
    memcpy(&c->pc, mc, 8); memcpy(&c->x[1], mc + 8, 31 * 8);
    memcpy(c->f, mc + RV_FP, 256); uint32_t fc; memcpy(&fc, mc + RV_FP + 256, 4); rv_fcsr_set(c, fc);
    memcpy(&blocked, uc + UC_SIGMASK, 8);
    lx_sig_flag = 1;
}
#elif defined(LA_ISA_MIPS64)
/* rt_sigframe on mips64 n64: 24 bytes (argument save space), siginfo (128: signo, code, errno), the ucontext (656):
   flags, link, stack (sp, size, flags), the sigcontext at 40 (regs[32], fpregs[32], mdhi at 512, mdlo at 544, pc at
   576, fpc_csr at 584, used_math at 588), the sigmask (16 bytes) at 640. The handler gets a0 = signal, a1 = siginfo,
   a2 = ucontext, t9 = its own address, ra = the return through rt_sigreturn. */
enum { MP_INFO = 24, MP_UC = 152, MP_UC_SIZE = 656, MP_MC = 40, MP_MASK = 640 };
enum { SA_ONSTACK_ = 0x08000000, SA_RESTART_ = 0x10000000, SS_ONSTACK_ = 1, SS_DISABLE_ = 2, UC_STACK = 16, UC_SIGMASK = MP_MASK };
static int on_altstack(uint64_t sp) { return ss_size && sp - ss_sp < ss_size; }
static void deliver(la_cpu *c, int s, int code, int pid, int fault, uint64_t addr, int tmr, uint64_t val) {
    la_sigact *a = &acts[s];
    uint64_t top = LA_SP(c);
    if ((a->flags & SA_ONSTACK_) && ss_size && !on_altstack(top)) top = ss_sp + ss_size;
    uint64_t sp = (top - MP_UC - MP_UC_SIZE) & ~15ull;
    uint8_t *f = (uint8_t *)(uintptr_t)sp, *info = f + MP_INFO, *uc = f + MP_UC, *mc = uc + MP_MC;
    memset(f, 0, MP_UC + MP_UC_SIZE);
    siginfo_fill(info, s, code, pid, fault, addr, tmr, val);
    { int32_t e_ = 0, c_; memcpy(&c_, info + 8, 4); memcpy(info + 4, &c_, 4); memcpy(info + 8, &e_, 4); }   /* MIPS: code before errno */
    uint64_t st[3] = {ss_sp, ss_size, (uint64_t)(ss_size ? (on_altstack(LA_SP(c)) ? SS_ONSTACK_ : 0) : SS_DISABLE_)};
    memcpy(uc + UC_STACK, st, 24); memcpy(uc + MP_MASK, &blocked, 8);
    memcpy(mc, c->r, 256); memcpy(mc + 256, c->f, 256); memcpy(mc + 512, &c->hi, 8); memcpy(mc + 544, &c->lo, 8);
    memcpy(mc + 576, &c->pc, 8); uint32_t fc = (uint32_t)mp_fcsr(c, 0, 0), one = 1; memcpy(mc + 584, &fc, 4); memcpy(mc + 588, &one, 4);
    blocked |= a->mask | ((a->flags & SA_NODEFER_) ? 0 : 1ull << (s - 1));
    uint64_t h = a->handler;
    if (a->flags & SA_RESETHAND_) a->handler = 0;
    LA_A(c, 0) = (uint64_t)s; LA_A(c, 1) = (uint64_t)(uintptr_t)info; LA_A(c, 2) = (uint64_t)(uintptr_t)uc;
    LA_SP(c) = sp; c->r[25] = h; LA_LR(c) = LA_SIGRET; c->pc = h;
}
static void sig_return(la_cpu *c) {
    uint8_t *uc = (uint8_t *)(uintptr_t)LA_SP(c) + MP_UC, *mc = uc + MP_MC;
    memcpy(c->r, mc, 256); c->r[0] = 0; memcpy(c->f, mc + 256, 256); memcpy(&c->hi, mc + 512, 8); memcpy(&c->lo, mc + 544, 8);
    memcpy(&c->pc, mc + 576, 8); uint32_t fc; memcpy(&fc, mc + 584, 4); mp_fcsr(c, 1, fc);
    memcpy(&blocked, uc + MP_MASK, 8);
    lx_sig_flag = 1;
}
#elif defined(LA_ISA_PPC64)
/* rt_sigframe on ppc64: the handler's sp is 128 below the frame (the ABI's minimum frame, its back chain the old
   sp), the frame below a 512-byte gap (the interrupted code's red zone); the ucontext (1696): flags, link, stack (24),
   sigmask (8 + 120), the sigcontext at 168: signal, handler, oldmask, regs (pointer to gp_regs), gp_regs[48] (r0-r31,
   nip, msr, orig_r3, ctr, lnk, xer, ccr), fp_regs[33] (FPRs, fpscr), v_regs (pointer, 16-aligned into vmx_reserve:
   VR0-31, vscr, vrsave, then the low doublewords of VSR0-31). siginfo follows the ucontext. */
enum { PP_UC_SIZE = 1696, PP_MC = 168, PP_GP = 64, PP_FP = 448, PP_VP = 712, PP_VMX = 720, PP_FRAME = 128 };
enum { SA_ONSTACK_ = 0x08000000, SA_RESTART_ = 0x10000000, SS_ONSTACK_ = 1, SS_DISABLE_ = 2, UC_STACK = 16, UC_SIGMASK = 40 };
#define PP_MSR (0x8000000000000000ull | 0x2000000ull | 0x800000ull | 0x2000ull | 0x1ull)   /* SF, VEC, VSX, FP, LE */
static int on_altstack(uint64_t sp) { return ss_size && sp - ss_sp < ss_size; }
static uint64_t pp_xer(la_cpu *c) { return ((uint64_t)c->so << 31) | ((uint64_t)c->ov << 30) | ((uint64_t)c->ca << 29); }
static uint64_t pp_ccr(la_cpu *c) { uint64_t v = 0; for (int k = 0; k < 8; k++) v |= (uint64_t)(c->cr[k] & 15) << (28 - 4 * k); return v; }
static void deliver(la_cpu *c, int s, int code, int pid, int fault, uint64_t addr, int tmr, uint64_t val) {
    la_sigact *a = &acts[s];
    uint64_t old = LA_SP(c), top = old - LA_REDZONE;
    if ((a->flags & SA_ONSTACK_) && ss_size && !on_altstack(old)) top = ss_sp + ss_size;
    uint64_t base = (top - PP_UC_SIZE - 128) & ~15ull, sp = base - PP_FRAME;
    uint8_t *uc = (uint8_t *)(uintptr_t)base, *info = uc + PP_UC_SIZE, *mc = uc + PP_MC;
    memset((void *)(uintptr_t)sp, 0, PP_FRAME + PP_UC_SIZE + 128);
    memcpy((void *)(uintptr_t)sp, &old, 8);                           /* the back chain */
    siginfo_fill(info, s, code, pid, fault, addr, tmr, val);
    uint64_t st[3] = {ss_sp, (uint64_t)(ss_size ? (on_altstack(old) ? SS_ONSTACK_ : 0) : SS_DISABLE_), ss_size};
    memcpy(uc + UC_STACK, st, 24); memcpy(uc + UC_SIGMASK, &blocked, 8);
    int32_t sg = s; memcpy(mc + 32, &sg, 4); memcpy(mc + 40, &a->handler, 8); memcpy(mc + 48, &blocked, 8);
    uint64_t gp = (uint64_t)(uintptr_t)(mc + PP_GP); memcpy(mc + 56, &gp, 8);
    uint64_t *g = (uint64_t *)(void *)(mc + PP_GP);
    memcpy(g, c->r, 32 * 8);
    g[32] = c->pc; g[33] = PP_MSR; g[34] = c->r[3]; g[35] = c->ctr; g[36] = c->lr; g[37] = pp_xer(c); g[38] = pp_ccr(c);
    if (fault) g[41] = addr;                                          /* dar */
    uint64_t *fp = (uint64_t *)(void *)(mc + PP_FP);
    for (int k = 0; k < 32; k++) fp[k] = LA_FPRBITS(c, k);
    fp[32] = pp_mffs(c);
    uint8_t *vr = (uint8_t *)(uintptr_t)(((uint64_t)(uintptr_t)(mc + PP_VMX) + 15) & ~15ull);
    uint64_t vp = (uint64_t)(uintptr_t)vr; memcpy(mc + PP_VP, &vp, 8);
    memcpy(vr, c->vsr[32], 512); memcpy(vr + 512, &c->vscr, 4); memcpy(vr + 528, &c->vrsave, 4);
    for (int k = 0; k < 32; k++) memcpy(vr + 544 + 8 * k, c->vsr[k], 8);   /* VSR0-31 doubleword 1 */
    blocked |= a->mask | ((a->flags & SA_NODEFER_) ? 0 : 1ull << (s - 1));
    uint64_t h = a->handler;
    if (a->flags & SA_RESETHAND_) a->handler = 0;
    LA_A(c, 0) = (uint64_t)s; LA_A(c, 1) = (uint64_t)(uintptr_t)info; LA_A(c, 2) = (uint64_t)(uintptr_t)uc; LA_A(c, 3) = base;
    LA_SP(c) = sp; c->r[12] = h; LA_LR(c) = LA_SIGRET; c->pc = h;
}
static void sig_return(la_cpu *c) {
    uint8_t *uc = (uint8_t *)(uintptr_t)LA_SP(c) + PP_FRAME, *mc = uc + PP_MC;
    const uint64_t *g = (const uint64_t *)(const void *)(mc + PP_GP);
    memcpy(c->r, g, 32 * 8);
    c->pc = g[32]; c->ctr = g[35]; c->lr = g[36];
    c->so = (g[37] >> 31) & 1; c->ov = (g[37] >> 30) & 1; c->ca = (g[37] >> 29) & 1;
    for (int k = 0; k < 8; k++) c->cr[k] = (g[38] >> (28 - 4 * k)) & 15;
    const uint64_t *fp = (const uint64_t *)(const void *)(mc + PP_FP);
    for (int k = 0; k < 32; k++) LA_FPRBITS(c, k) = fp[k];
    pp_mtfsf(c, 0xff, fp[32]);
    uint64_t vp; memcpy(&vp, mc + PP_VP, 8);
    if (vp) {
        const uint8_t *vr = (const uint8_t *)(uintptr_t)vp;
        memcpy(c->vsr[32], vr, 512); memcpy(&c->vscr, vr + 512, 4); memcpy(&c->vrsave, vr + 528, 4);
        for (int k = 0; k < 32; k++) memcpy(c->vsr[k], vr + 544 + 8 * k, 8);
    }
    memcpy(&blocked, uc + UC_SIGMASK, 8);
    lx_sig_flag = 1;
}
#else
static void deliver(la_cpu *c, int s, int code, int pid, int fault, uint64_t addr, int tmr, uint64_t val) {
    la_sigact *a = &acts[s];
    uint64_t top = c->sp;
    if ((a->flags & SA_ONSTACK_) && ss_size && !on_altstack(c->sp)) top = ss_sp + ss_size;   /* the sigaltstack */
    uint64_t sp = (top - 128 - UC_SIZE) & ~15ull;
    uint8_t *f = (uint8_t *)(uintptr_t)sp, *uc = f + 128, *mc = uc + UC_MCTX;
    memset(f, 0, 128 + UC_SIZE);
    int32_t si[4] = {s, 0, code, 0}; memcpy(f, si, 16);              /* signo, errno, code */
    if (fault) memcpy(f + 16, &addr, 8);                              /* si_addr */
    else if (code == -2) { int32_t tv[2] = {tmr, 0}; memcpy(f + 16, tv, 8); memcpy(f + 24, &val, 8); }   /* SI_TIMER: si_tid, si_overrun, si_value */
    else { int32_t pu[2] = {pid, pid ? (int32_t)getuid() : 0}; memcpy(f + 16, pu, 8); }   /* si_pid, si_uid */
    uint64_t st[3] = {ss_sp, (uint64_t)(ss_size ? (on_altstack(c->sp) ? SS_ONSTACK_ : 0) : SS_DISABLE_), ss_size};
    memcpy(uc + UC_STACK, st, 24);
    memcpy(mc, &addr, 8);                                             /* fault_address */
    memcpy(uc + UC_SIGMASK, &blocked, 8);
    memcpy(mc + MC_REGS, c->x, 31 * 8); memcpy(mc + MC_SP, &c->sp, 8); memcpy(mc + MC_PC, &c->pc, 8);
    uint64_t ps = ((uint64_t)c->nzcv[0] << 31) | ((uint64_t)c->nzcv[1] << 30) | ((uint64_t)c->nzcv[2] << 29) | ((uint64_t)c->nzcv[3] << 28);
    memcpy(mc + MC_PSTATE, &ps, 8);
    uint32_t hd[2] = {FPSIMD_MAGIC, FPSIMD_SIZE}; memcpy(mc + MC_RES, hd, 8);
    memcpy(mc + MC_RES + 16, c->v, 512);
    blocked |= a->mask | ((a->flags & SA_NODEFER_) ? 0 : 1ull << (s - 1));
    uint64_t h = a->handler;
    if (a->flags & SA_RESETHAND_) a->handler = 0;
    c->x[0] = (uint64_t)s; c->x[1] = (uint64_t)(uintptr_t)f; c->x[2] = (uint64_t)(uintptr_t)uc;
    c->x[29] = sp; c->sp = sp; c->x[30] = LA_SIGRET; c->pc = h;
}
static void sig_return(la_cpu *c) {
    uint8_t *uc = (uint8_t *)(uintptr_t)c->sp + 128, *mc = uc + UC_MCTX;
    memcpy(c->x, mc + MC_REGS, 31 * 8); memcpy(&c->sp, mc + MC_SP, 8); memcpy(&c->pc, mc + MC_PC, 8);
    uint64_t ps; memcpy(&ps, mc + MC_PSTATE, 8);
    for (int k = 0; k < 4; k++) c->nzcv[k] = (ps >> (31 - k)) & 1;
    uint32_t hd[2]; memcpy(hd, mc + MC_RES, 8);
    if (hd[0] == FPSIMD_MAGIC) memcpy(c->v, mc + MC_RES + 16, 512);
    memcpy(&blocked, uc + UC_SIGMASK, 8);
    lx_sig_flag = 1;   /* one the return unblocked may be waiting */
}
#endif
static void sig_check(la_cpu *c) {
    uint64_t pp = __atomic_load_n(&pending, __ATOMIC_SEQ_CST), tp_ = __atomic_load_n(&tpending, __ATOMIC_SEQ_CST);
    uint64_t p = (pp | tp_) & ~blocked;
    if (!p) { if (!pp && !any_thread_pending()) lx_sig_flag = 0; return; }   /* another thread's may still wait */
    int s = __builtin_ctzll(p) + 1, code, pid, tmr; uint64_t val;
    if (tp_ & (1ull << (s - 1))) { __atomic_and_fetch(&tpending, ~(1ull << (s - 1)), __ATOMIC_SEQ_CST); code = tcode[s]; pid = getpid(); tmr = ttmr[s]; val = tval[s]; }
    else { __atomic_and_fetch(&pending, ~(1ull << (s - 1)), __ATOMIC_SEQ_CST); code = pcode[s]; pid = ppid_[s]; tmr = ptmr[s]; val = pval[s]; }
    uint64_t h = acts[s].handler;
    if (h == 1) return;                                   /* SIG_IGN */
    if (h == 0) {                                         /* SIG_DFL: what the Mac does by default with it */
        int m = lx_mac_sig(s);
        if (s == LA_SIGCHLD || s == LA_SIGURG || s == LA_SIGWINCH || s == LA_SIGCONT || !m) return;   /* ignored by default */
        signal(m, SIG_DFL); kill(getpid(), m); die(128 + m);
    }
    deliver(c, s, code, pid, 0, 0, tmr, val);
}
/* a synchronous signal (sync_si) taken in la_run: its frame from la_cpu as the faulting instruction left it */
static void sync_deliver(la_cpu *c) {
    deliver(c, sync_si.sig, sync_si.code, 0, 1, sync_si.addr, 0, 0);
}
static void trap_to_handler(la_cpu *c, uint64_t pc, int sig) {
    if (c && run_set && !host_ret && acts[sig].handler > 1 && !(blocked & (1ull << (sig - 1)))) {
        sync_si.sig = sig; sync_si.code = 1; sync_si.addr = pc; c->pc = pc;
        siglongjmp(run_jb, 1);
    }
}
static int64_t sig_send(int64_t pid, int s) {
    if (s < 0 || s > 64) return -22;
    if (pid == getpid() || pid == 0 || pid == -getpid() || s >= 32 || !lx_mac_sig(s)) {
        if (s) { pcode[s] = 0 /* SI_USER */; ppid_[s] = getpid(); __atomic_or_fetch(&pending, 1ull << (s - 1), __ATOMIC_SEQ_CST); lx_sig_flag = 1; poke(0); kick(); }
        return 0;
    }
    return kill((pid_t)pid, lx_mac_sig(s)) < 0 ? -lx_errno(errno) : 0;
}
/* tgkill/tkill: to one thread of this process, SI_TKILL (-6) */
static int64_t send_tid(int64_t tid, int s) {
    if (s < 0 || s > 64) return -22;
    uint64_t *pend = 0; int32_t *code = 0;
    pthread_mutex_lock(&thr_mu);
    for (int k = 0; k < thr_top; k++) if (thr[k].tid == tid && thr[k].pend) { pend = thr[k].pend; code = thr[k].code; break; }
    pthread_mutex_unlock(&thr_mu);
    if (!pend) return -3;                                 /* ESRCH */
    if (!s) return 0;
    code[s] = -6;
    __atomic_or_fetch(pend, 1ull << (s - 1), __ATOMIC_SEQ_CST); lx_sig_flag = 1;
    poke(tid); kick();
    return 0;
}
/* a timer (linux/lx_common.c) fired: for the process, or one thread (SIGEV_THREAD_ID), SI_TIMER with its id and value */
static void timer_post(int s, int tid, int code, int timerid, int overrun, uint64_t value) {
    (void)overrun;
    if (s < 1 || s > 64 || acts[s].handler == 1) return;
    if (tid) {
        pthread_mutex_lock(&thr_mu);
        for (int k = 0; k < thr_top; k++) if (thr[k].tid == tid && thr[k].pend) {
            thr[k].code[s] = code; thr[k].tmr[s] = timerid; thr[k].val[s] = value;
            __atomic_or_fetch(thr[k].pend, 1ull << (s - 1), __ATOMIC_SEQ_CST); break;
        }
        pthread_mutex_unlock(&thr_mu);
    } else { pcode[s] = code; ppid_[s] = getpid(); ptmr[s] = timerid; pval[s] = value; __atomic_or_fetch(&pending, 1ull << (s - 1), __ATOMIC_SEQ_CST); }
    lx_sig_flag = 1; kick();
    poke(tid);   /* out of a blocking call, as a posted signal is (thr_mu is not held here) */
}

/* the thread, signal and process calls lx_sys hands back (the same names as linux/lx_sig.c serves for x86-64) */
int64_t lx_sig_call(int id, const uint64_t *a, cpu_t *unused) {
    (void)unused;
    la_cpu *c = la_cur;
    switch (id) {
    case LX_exit: thread_exit();
    case LX_gettid: return gettid_();
    case LX_set_tid_address: clear_tid = a[0]; return gettid_();
    case LX_clone: return do_clone(c, c->pc, a[0], a[1], a[2], a[3], a[4]);   /* arm64: flags, stack, ptid, tls, ctid */
    case LX_clone3: {
        const uint64_t *ca = (const uint64_t *)(uintptr_t)a[0];   /* struct clone_args */
        uint64_t sp = ca[5] ? ca[5] + ca[6] : 0;
        return do_clone(c, c->pc, ca[0], sp, ca[3], ca[7], ca[2]);
    }
    case LX_fork: case LX_vfork: return do_clone(c, c->pc, 0, 0, 0, 0, 0);
    case LX_wait4: {
        int st = 0; pid_t r = wait4((pid_t)a[0], a[1] ? &st : 0, (int)a[2] & 3, 0);
        if (r < 0) return -lx_errno(errno);
        if (a[1]) {
            /* the encoding is the same; a signal number in it is the Mac's */
            if (WIFSIGNALED(st)) st = (st & ~0x7f) | (linux_sig(WTERMSIG(st)) & 0x7f);
            memcpy((void *)(uintptr_t)a[1], &st, 4);
        }
        return r;
    }
    case LX_rt_sigaction: {
        int s = (int)a[0];
        if (s < 1 || s > 64 || s == LA_SIGKILL || s == LA_SIGSTOP) return -22;
#if defined(LA_ISA_MIPS64)
        /* MIPS: flags (32 bits, then 4 bytes), handler, mask (16 bytes) */
        if (a[2]) { uint8_t o[32] = {0}; uint32_t fl = (uint32_t)acts[s].flags; memcpy(o, &fl, 4); memcpy(o + 8, &acts[s].handler, 8);
                    memcpy(o + 16, &acts[s].mask, 8); memcpy((void *)(uintptr_t)a[2], o, 32); }
        if (a[1]) {
            const uint8_t *n_ = (const uint8_t *)(uintptr_t)a[1]; uint32_t fl;
            memcpy(&fl, n_, 4); acts[s].flags = fl; memcpy(&acts[s].handler, n_ + 8, 8); memcpy(&acts[s].mask, n_ + 16, 8); acts[s].restorer = 0;
#elif defined(LA_ISA_RV64)
        /* riscv64's struct sigaction has no restorer: handler, flags, mask */
        if (a[2]) { uint64_t o[3] = {acts[s].handler, acts[s].flags, acts[s].mask}; memcpy((void *)(uintptr_t)a[2], o, 24); }
        if (a[1]) {
            uint64_t n_[3]; memcpy(n_, (const void *)(uintptr_t)a[1], 24);
            acts[s].handler = n_[0]; acts[s].flags = n_[1]; acts[s].restorer = 0; acts[s].mask = n_[2];
#else
        if (a[2]) memcpy((void *)(uintptr_t)a[2], &acts[s], sizeof acts[s]);
        if (a[1]) {
            memcpy(&acts[s], (const void *)(uintptr_t)a[1], sizeof acts[s]);
#endif
            int m = lx_mac_sig(s);
            if (m && m != SIGSEGV && m != SIGBUS && m != SIGFPE && m != SIGILL && m != SIGTRAP) set_host(m, acts[s].handler);
        }
        return 0;
    }
    case LX_rt_sigprocmask: {
        uint64_t old = blocked;
        if (a[1]) {
            uint64_t m = *(const uint64_t *)(uintptr_t)a[1] & ~((1ull << (LA_SIGKILL - 1)) | (1ull << (LA_SIGSTOP - 1)));
            if (a[0] == 0) blocked |= m; else if (a[0] == 1) blocked &= ~m; else if (a[0] == 2) blocked = m; else return -22;
        }
        if (a[2]) { memcpy((void *)(uintptr_t)a[2], &old, 8); if (a[3] == 16) memset((void *)(uintptr_t)(a[2] + 8), 0, 8); }   /* MIPS: 128 signals */
        if (__atomic_load_n(&pending, __ATOMIC_SEQ_CST) & ~blocked) lx_sig_flag = 1;
        return 0;
    }
    case LX_sigaltstack: {
        /* stack_t on all three: ss_sp, ss_flags (int), ss_size; MINSIGSTKSZ is 5120 on arm64, 2048 on riscv64, 8192 on
           ppc64 */
        int on = on_altstack(LA_SP(c));
        if (a[0]) {
            const uint8_t *n = (const uint8_t *)(uintptr_t)a[0]; uint64_t nsp, nsz; int32_t fl;
#if defined(LA_ISA_MIPS64)
            memcpy(&nsp, n, 8); memcpy(&nsz, n + 8, 8); memcpy(&fl, n + 16, 4);   /* MIPS: sp, size, flags */
#else
            memcpy(&nsp, n, 8); memcpy(&fl, n + 8, 4); memcpy(&nsz, n + 16, 8);
#endif
            if (on) return -1;                                            /* EPERM: running on it */
            if (fl & ~(SS_DISABLE_ | (int32_t)0x80000000)) return -22;   /* only SS_DISABLE and SS_AUTODISARM */
            if (a[1]) { uint64_t st[3] = {ss_sp, (uint64_t)(ss_size ? 0 : SS_DISABLE_), ss_size}; STACK_T_ORDER(st); memcpy((void *)(uintptr_t)a[1], st, 24); }
            if (fl & SS_DISABLE_) { ss_sp = ss_size = 0; ss_flags = 0; return 0; }
            if (nsz < LA_MINSIGSTKSZ) return -12;                         /* ENOMEM */
            ss_sp = nsp; ss_size = nsz; ss_flags = fl; return 0;
        }
        if (a[1]) { uint64_t st[3] = {ss_sp, (uint64_t)(ss_size ? (on ? SS_ONSTACK_ : 0) : SS_DISABLE_), ss_size}; STACK_T_ORDER(st); memcpy((void *)(uintptr_t)a[1], st, 24); }
        return 0;
    }
    case LX_rt_sigreturn: sig_return(c); return 0;
    case LX_kill: return sig_send((int64_t)a[0], (int)a[1]);
    case LX_tgkill: return (int64_t)a[0] != getpid() ? -3 : send_tid((int64_t)a[1], (int)a[2]);
    case LX_alarm: return alarm((unsigned)a[0]);
    case LX_pause: pause(); return -4;
    case LX_rt_sigtimedwait: {
        /* the signals in set (which the program blocks): the first pending one, the thread's own or the process's, is
           taken and its siginfo written; else the wait goes on until one is marked (sigseq moves) or the timeout passes */
        uint64_t set = *(const uint64_t *)(uintptr_t)a[0] & ~((1ull << (LA_SIGKILL - 1)) | (1ull << (LA_SIGSTOP - 1)));
        int64_t ns = -1;
        if (a[2]) { const int64_t *q = (const int64_t *)(uintptr_t)a[2]; ns = q[0] * 1000000000ll + q[1]; }
        struct timespec t0; clock_gettime(CLOCK_UPTIME_RAW, &t0);
        for (;;) {
            uint32_t seq = __atomic_load_n(&sigseq, __ATOMIC_SEQ_CST);
            uint64_t tp_ = __atomic_load_n(&tpending, __ATOMIC_SEQ_CST), pp = __atomic_load_n(&pending, __ATOMIC_SEQ_CST);
            uint64_t p = (tp_ | pp) & set;
            if (p) {
                int s = __builtin_ctzll(p) + 1, code, pid, tmr; uint64_t val; uint64_t b = 1ull << (s - 1);
                if (tp_ & b) { if (!(__atomic_fetch_and(&tpending, ~b, __ATOMIC_SEQ_CST) & b)) continue; code = tcode[s]; pid = getpid(); tmr = ttmr[s]; val = tval[s]; }
                else { if (!(__atomic_fetch_and(&pending, ~b, __ATOMIC_SEQ_CST) & b)) continue; code = pcode[s]; pid = ppid_[s]; tmr = ptmr[s]; val = pval[s]; }
                if (a[1]) {
                    uint8_t *o = (uint8_t *)(uintptr_t)a[1]; memset(o, 0, 128);
#if defined(LA_ISA_MIPS64)
                    int32_t h3[3] = {s, code, 0}; memcpy(o, h3, 12);       /* MIPS: signo, code, errno */
#else
                    int32_t h3[3] = {s, 0, code}; memcpy(o, h3, 12);
#endif
                    if (code == -2) { int32_t tv[2] = {tmr, 0}; memcpy(o + 16, tv, 8); memcpy(o + 24, &val, 8); }
                    else { int32_t pu[2] = {pid, (int32_t)getuid()}; memcpy(o + 16, pu, 8); }
                }
                return s;
            }
            if ((tp_ | pp) & ~blocked) return -4;          /* a handled signal: it runs, the call answers EINTR */
            uint64_t left = 0;
            if (ns >= 0) {
                struct timespec t1; clock_gettime(CLOCK_UPTIME_RAW, &t1);
                int64_t used = (int64_t)(t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec);
                if (used >= ns) return -11;                /* EAGAIN */
                left = (uint64_t)(ns - used);
            }
            if (left) os_sync_wait_on_address_with_timeout(&sigseq, seq, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME, left);
            else os_sync_wait_on_address(&sigseq, seq, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE);
        }
    }
    default: return -38;
    }
}

/* ---------------------------------------------------------------- svc #0 */
/* the calls Linux restarts after an SA_RESTART handler (as linux/lx_sys.c lists them for x86-64) */
static int restartable(int id) {
    switch (id) {
    case LX_read: case LX_write: case LX_readv: case LX_writev: case LX_pread64: case LX_pwrite64: case LX_openat:
    case LX_wait4: case LX_futex: case LX_ioctl: case LX_fcntl: return 1;
    default: return 0;
    }
}
#if defined(LA_ISA_RV64)
/* riscv_hwprobe(pairs, count, cpusetsize, cpus, flags): the keys a program asks about, answered from what the lift
   carries (tools/glift/rv64.py RV_HWPROBE_EXT); an unknown key reads back as -1, as the kernel answers */
extern const uint64_t rv_hwprobe_ext;
static int64_t rv_hwprobe(uint64_t pairs, uint64_t n) {
    uint64_t *p = (uint64_t *)(uintptr_t)pairs;
    for (uint64_t k = 0; k < n; k++) {
        int64_t key = (int64_t)p[2 * k]; uint64_t v = 0;
        switch (key) {
        case 0: case 1: case 2: v = 0; break;                      /* mvendorid, marchid, mimpid */
        case 3: v = 1; break;                                      /* BASE_BEHAVIOR: IMA */
        case 4: v = rv_hwprobe_ext; break;                         /* IMA_EXT_0 */
        case 5: case 9: v = 3; break;                              /* misaligned scalar access: fast */
        case 6: v = 0; break;                                      /* no Zicboz */
        case 7: v = 0x3fffffffffull; break;                        /* highest user address (Sv39) */
        case 8: v = 24000000; break;                               /* the time CSR's frequency */
        default: p[2 * k] = (uint64_t)-1; continue;
        }
        p[2 * k + 1] = v;
    }
    return 0;
}
#endif
#if defined(LA_ISA_RV64) || defined(LA_ISA_PPC64)
/* linux/lg_bridge.c, linked with a program that has libraries; a static program has no bridged library, and this
   stands in (weak) for the number nothing can reach */
__attribute__((weak)) int64_t lg_bridge(la_cpu *c, uint32_t id) {
    (void)c; fprintf(stderr, "linux: bridged call %u in a program without bridged libraries\n", id); fflush(0); _exit(79);
}
#endif
static uint32_t la_tid(void) { return (uint32_t)gettid_(); }
int la_svc(la_cpu *c, uint64_t next) {
    lxc_gettid = la_tid;
    uint64_t nr = LA_SYSNR(c);
#if defined(LA_ISA_RV64) || defined(LA_ISA_PPC64)
    if (nr - LX_BRIDGE_NR < 0x10000) {
        /* a bridged library's stub: the Mac's own function, its result as it is (never an errno) */
        la_cur = c; c->pc = next;
        in_layer = 1; int64_t r = lg_bridge(c, (uint32_t)(nr - LX_BRIDGE_NR)); in_layer = 0;
        LA_A(c, 0) = (uint64_t)r;
        return 0;
    }
#endif
#if defined(LA_ISA_A64)
    if (nr - LX_BRIDGE_NR < 0x10000) {
        /* a bridged library's stub (mov x16, x8; mov x8, LX_BRIDGE_NR + id; svc #0; ret): the Mac's own function */
        la_cur = c; c->pc = next;
        in_layer = 1; c->x[0] = (uint64_t)la_bridge(c, (uint32_t)(nr - LX_BRIDGE_NR)); in_layer = 0;
        return 0;
    }
#endif
#if defined(LA_ISA_PPC64)
    int id = nr < LX_PPC_COUNT ? lx_ppc_ids[nr] : -1;
#elif defined(LA_ISA_MIPS64)
    int id = nr - 5000 < LX_MIPS_COUNT ? lx_mips_ids[nr - 5000] : -1;   /* n64 numbers start at 5000 */
#else
    int id = nr < LX_A64_COUNT ? lx_a64_ids[nr] : -1;
#endif
    la_cur = c; c->pc = next;
    if (id == LX_rt_sigreturn) { sig_return(c); return 1; }
    uint64_t x0 = LA_A(c, 0);
    in_layer = 1;
#if defined(LA_ISA_A64)
    const uint64_t *args = c->x;
#else
    uint64_t args[6] = {LA_A(c, 0), LA_A(c, 1), LA_A(c, 2), LA_A(c, 3), LA_A(c, 4), LA_A(c, 5)};
#endif
    int64_t r;
#if defined(LA_ISA_MIPS64)
    uint64_t a3 = c->r[7];
    mp_scratch scr;
    if (nr == 5242) { c->tp = args[0]; r = 0; }                       /* set_thread_area: the thread pointer */
    else if (nr == 5197) r = 0;                                       /* cacheflush: the code never changes */
    else { if (id >= 0) mp_in(id, args, &scr); r = id >= 0 ? lx_sys(id, args, &dummy_cpu) : -38; if (id >= 0) r = mp_out(id, args, r, &scr); }
    if (0)
#elif defined(LA_ISA_RV64)
    if (nr == 258) r = rv_hwprobe(args[0], args[1]);
    else if (nr == 259) r = 0;                                        /* riscv_flush_icache: the code never changes */
    else
#endif
    r = id >= 0 ? lx_sys(id, args, &dummy_cpu) : -38;
    in_layer = 0;
    if (r == -4 && restartable(id)) {
        /* cut short by a signal: with SA_RESTART on the one about to be delivered, the call runs again from its svc
           with its first argument back (the handler's return lands there: sig_return restores pc and x0) */
        uint64_t p = (__atomic_load_n(&pending, __ATOMIC_SEQ_CST) | __atomic_load_n(&tpending, __ATOMIC_SEQ_CST)) & ~blocked;
        if (p && acts[__builtin_ctzll(p) + 1].handler > 1 && (acts[__builtin_ctzll(p) + 1].flags & SA_RESTART_)) {
#if defined(LA_ISA_MIPS64)
            c->r[2] = nr; c->r[7] = a3; c->pc = next - 4; return 1;  /* MIPS: v0 the number again, a3 as it was */
#else
            LA_A(c, 0) = x0; c->pc = next - 4; return 1;
#endif
        }
    }
    if (r == -38 && !lx_quiet_enosys(id)) {
        static uint8_t told[1024];
        if (nr < 1024 && !told[nr]) {
            told[nr] = 1;
            fprintf(stderr, "linux: system call %s (%s %llu) is not in the Linux layer yet\n", id >= 0 ? lx_names[id] : "?", LA_ISA_NAME, (unsigned long long)nr);
        }
    }
#if defined(LA_ISA_MIPS64)
    /* MIPS answers in v0 with a3 the error flag: an error is its positive MIPS errno */
    if (r < 0 && r > -4096) { c->r[2] = (uint64_t)mp_errno(r); c->r[7] = 1; } else { c->r[2] = (uint64_t)r; c->r[7] = 0; }
    (void)x0;
#elif defined(LA_ISA_PPC64)
    /* ppc64 answers an error as a positive errno with CR0.SO set */
    if (r < 0 && r > -4096) { LA_A(c, 0) = (uint64_t)-r; c->cr[0] |= 1; } else { LA_A(c, 0) = (uint64_t)r; c->cr[0] &= ~1; }
#else
    LA_A(c, 0) = (uint64_t)r;
#endif
    if (lx_sig_flag && ((__atomic_load_n(&pending, __ATOMIC_SEQ_CST) | __atomic_load_n(&tpending, __ATOMIC_SEQ_CST)) & ~blocked)) return 1;   /* la_go delivers it */
    return 0;
}

/* ---------------------------------------------------------------- the process */
static uint64_t push_bytes(uint64_t *sp, const void *p, size_t n) { *sp -= n; memcpy((void *)(uintptr_t)*sp, p, n); return *sp; }
enum { AT_NULL_ = 0, AT_PHDR_ = 3, AT_PHENT_ = 4, AT_PHNUM_ = 5, AT_PAGESZ_ = 6, AT_BASE_ = 7, AT_FLAGS_ = 8, AT_ENTRY_ = 9,
       AT_UID_ = 11, AT_EUID_ = 12, AT_GID_ = 13, AT_EGID_ = 14, AT_PLATFORM_ = 15, AT_HWCAP_ = 16, AT_CLKTCK_ = 17,
       AT_SECURE_ = 23, AT_RANDOM_ = 25, AT_HWCAP2_ = 26, AT_EXECFN_ = 31 };

int main(int argc, char **argv) {
    const lx_image *d = &lx_img_desc;
#if defined(LA_ISA_MIPS64)
    lx_abi_mips = 1;
#elif defined(LA_ISA_RV64)
    lx_abi_rv = 1;
#elif defined(LA_ISA_PPC64)
    lx_abi_ppc = 1;
#else
    lx_abi_a64 = 1;
#endif
    uint32_t n = sizeof lx_exe; if (_NSGetExecutablePath(lx_exe, &n)) lx_exe[0] = 0;
    uint64_t pg = (uint64_t)getpagesize(), isz = (d->size + pg - 1) & ~(pg - 1), heap = 1ull << 30;
    void *p = mmap((void *)(uintptr_t)d->base, isz + heap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p != (void *)(uintptr_t)d->base) {
        fprintf(stderr, "linux: cannot map the program at %#llx (got %p)\n", (unsigned long long)d->base, p);
        return 70;
    }
    for (uint32_t k = 0; k < d->nchunk; k++) memcpy((uint8_t *)p + d->chunks[k].off, d->chunks[k].bytes, d->chunks[k].size);
    lx_brk_lo = lx_brk_cur = d->base + isz; lx_brk_hi = lx_brk_lo + heap;

    uint8_t *st = mmap(0, lx_stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (st == MAP_FAILED) { perror("linux: stack"); return 70; }
    uint64_t sp = (uint64_t)(uintptr_t)st + lx_stack_size;
    int envc = 0; while (environ[envc]) envc++;
    uint64_t *av = calloc((size_t)argc + 1, 8), *ev = calloc((size_t)envc + 1, 8);
    for (int k = argc - 1; k >= 0; k--) av[k] = push_bytes(&sp, argv[k], strlen(argv[k]) + 1);
    for (int k = envc - 1; k >= 0; k--) ev[k] = push_bytes(&sp, environ[k], strlen(environ[k]) + 1);
#if defined(LA_ISA_PPC64)
    uint64_t plat = push_bytes(&sp, "power8", 7);
#else
    uint64_t plat = push_bytes(&sp, LA_ISA_NAME, sizeof LA_ISA_NAME);
#endif
    uint8_t rnd[16]; arc4random_buf(rnd, sizeof rnd); uint64_t rp = push_bytes(&sp, rnd, 16);
    uint64_t aux[][2] = {
        {AT_PHDR_, d->phdr}, {AT_PHENT_, d->phent}, {AT_PHNUM_, d->phnum}, {AT_PAGESZ_, 4096},
        {AT_BASE_, LX_GLIBC() ? d->link->ldso_base : 0}, {AT_FLAGS_, 0},
        {AT_ENTRY_, d->entry}, {AT_UID_, getuid()}, {AT_EUID_, geteuid()}, {AT_GID_, getgid()}, {AT_EGID_, getegid()},
        {AT_PLATFORM_, plat}, {AT_HWCAP_, la_hwcap}, {AT_CLKTCK_, 100}, {AT_SECURE_, 0}, {AT_RANDOM_, rp},
        {AT_HWCAP2_, la_hwcap2}, {AT_EXECFN_, av[0]},
#if defined(LA_ISA_PPC64)
        /* the cache geometry glibc's memset reads (dcbz zeroes AT_DCACHEBSIZE bytes), and AT_BASE_PLATFORM */
        {19, 128}, {20, 128}, {21, 0}, {24, plat},
#endif
        {AT_NULL_, 0}};
    size_t words = 1 + (size_t)argc + 1 + (size_t)envc + 1 + 2 * (sizeof aux / sizeof *aux);
    sp = (sp - 8 * words) & ~15ull;                 /* sp is 16-byte aligned at the entry point, pointing at argc */
    uint64_t *w = (uint64_t *)(uintptr_t)sp;
    *w++ = (uint64_t)argc;
    for (int k = 0; k < argc; k++) *w++ = av[k];
    *w++ = 0;
    for (int k = 0; k < envc; k++) *w++ = ev[k];
    *w++ = 0;
    memcpy(w, aux, sizeof aux);

    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = host_fault; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0); sigaction(SIGFPE, &sa, 0);
    struct sigaction pk; memset(&pk, 0, sizeof pk); pk.sa_handler = poked; sigaction(SIGINFO, &pk, 0);   /* no SA_RESTART */
    la_cpu *c = aligned_alloc(64, (sizeof(la_cpu) + 63) & ~(size_t)63); memset(c, 0, sizeof *c);
    LA_SP(c) = sp; c->pc = d->entry; my_tid = getpid(); la_cur = c; main_cpu = c; reg_thread(my_tid);
#if defined(LA_ISA_PPC64)
    c->vscr = 0x10000;                     /* VSCR[NJ], as Linux starts a thread */
#endif
    lxc_set_post(timer_post);
    if (LX_GLIBC()) {
        /* a glibc set: ld.so starts the process as on Linux (AT_BASE names it, AT_PHDR/AT_ENTRY the program); it maps
           the libraries through the layer, relocates, lays out TLS and runs the inits itself */
        c->pc = d->link->ldso_entry;
    } else if (d->link) {
        /* linked at build time without glibc: TLS first (a resolver or constructor may use it), then the IRELATIVE
           resolvers (x0 = AT_HWCAP | _IFUNC_ARG_HWCAP, x1 = the __ifunc_arg_t), then the inits, then the entry */
        const lx_link *L = d->link;
        LA_TP(c) = tls_tp();
        static uint64_t ifarg[3]; ifarg[0] = 24; ifarg[1] = la_hwcap; ifarg[2] = la_hwcap2;
        for (uint32_t k = 0; k < L->nirel; k++) {
#if defined(LA_ISA_A64)
            uint64_t a[2] = {la_hwcap | (1ull << 62), (uint64_t)(uintptr_t)ifarg};
#else
            uint64_t a[2] = {la_hwcap, la_hwcap2};          /* riscv64 and ppc64: the resolver is told AT_HWCAP (and HWCAP2) */
#endif
            *(uint64_t *)(uintptr_t)L->irel[k][0] = la_guest_call(L->irel[k][1], a, 2, 0, 0, 0);
        }
        for (uint32_t k = 0; k < L->ninit; k++) {
            uint64_t a[3] = {(uint64_t)argc, *(uint64_t *)(uintptr_t)(sp + 0) ? sp + 8 : 0, sp + 8 * ((uint64_t)argc + 2)};
            la_guest_call(L->init[k], a, 3, 0, 0, 0);
        }
        LA_SP(c) = sp; c->pc = d->entry; LA_A(c, 0) = 0;
    }
#if defined(LA_ISA_PPC64)
    c->r[12] = c->pc;                      /* ELFv2: a global entry point computes its TOC from r12 */
#elif defined(LA_ISA_MIPS64)
    c->r[25] = c->pc;                      /* t9: position-independent code computes $gp from its own address */
#endif
    la_run(c);
}

/* the static TLS area of a program linked without glibc (variant I): the 16-byte TCB at tp (dtv pointer, then a
   reserved word), each module's block at tp + tpoff with its initial image, the rest zero */
static uint64_t tls_tp(void) {
    const lx_link *L = lx_img_desc.link;
    uint64_t al = 16; int64_t lo = 0, hi = (int64_t)L->tls_size;
    /* a block may sit below tp (ppc64: 0x7000 below it, past the TCB's end): the area spans every block, with 4 KB
       spare under the lowest for the TCB a C library keeps there */
    for (uint32_t k = 0; k < L->ntls; k++) {
        if (L->tls[k].align > al) al = L->tls[k].align;
        if (L->tls[k].tpoff < lo) lo = L->tls[k].tpoff;
        if (L->tls[k].tpoff + (int64_t)L->tls[k].memsz > hi) hi = L->tls[k].tpoff + (int64_t)L->tls[k].memsz;
    }
    uint8_t *m = calloc(1, (uint64_t)(hi - lo) + 4096 + 2 * al);
    uint64_t tp = ((uint64_t)(uintptr_t)m + 4096 + (uint64_t)-lo + al - 1) & ~(al - 1);
    for (uint32_t k = 0; k < L->ntls; k++)
        memcpy((void *)(uintptr_t)(tp + (uint64_t)L->tls[k].tpoff), (const void *)(uintptr_t)L->tls[k].init, L->tls[k].filesz);
    return tp;
}

/* ---------------------------------------------------------------- calls from the host into the program */
/* a host thread (one a Mac library made: an audio callback's) that calls into the program gets its own registers, a
   guest stack and, for glibc, TLS from ld.so's _dl_allocate_tls, run on a zeroed provisional block (malloc's per-thread
   state then reads as "none yet"); the result is the TCB, which on arm64 is the thread pointer itself */
la_cpu *la_thread_cpu(void) {
    if (la_cur) return la_cur;
    la_cpu *c = aligned_alloc(64, (sizeof(la_cpu) + 63) & ~(size_t)63); memset(c, 0, sizeof *c);
    size_t ssz = 1 << 20;
    uint8_t *st = mmap(0, ssz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    uint8_t *prov = mmap(0, 256 << 10, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (st == MAP_FAILED || prov == MAP_FAILED) { perror("linux: a thread for a callback"); _exit(70); }
    LA_SP(c) = (uint64_t)(uintptr_t)st + ssz - 64;
    LA_TP(c) = (uint64_t)(uintptr_t)prov + (128 << 10) + LA_TP_BIAS;
    my_tid = 0x40000000 | (int64_t)((uintptr_t)c >> 6 & 0xffffff);
    blocked = ~0ull;    /* the layer delivers signals to the program's own threads */
    la_cur = c;
    const lx_link *L = lx_img_desc.link;
    if (L && L->dl_allocate_tls_fn) {
        uint64_t z = 0, r = la_guest_call(L->dl_allocate_tls_fn, &z, 1, 0, 0, 0);
        if (r) LA_TP(c) = r + LA_TP_BIAS;
    } else if (L && L->ntls && !LX_GLIBC()) LA_TP(c) = tls_tp();
    return c;
}
uint64_t la_guest_call(uint64_t fn, const uint64_t *args, int n, const uint64_t *fargs, int nf, uint64_t *fret) {
    la_cpu *c = la_thread_cpu(), save; memcpy(&save, c, sizeof save);
    for (int k = 0; k < n && k < 8; k++) LA_A(c, k) = args[k];
#if defined(LA_ISA_RV64) || defined(LA_ISA_MIPS64)
    for (int k = 0; k < nf && k < 8; k++) LA_FARG(c, k) = fargs[k];
    LA_SP(c) = (LA_SP(c) - 256) & ~15ull;
#if defined(LA_ISA_MIPS64)
    c->r[25] = fn;
#endif
#elif defined(LA_ISA_PPC64)
    for (int k = 0; k < nf && k < 13; k++) LA_FPRBITS(c, 1 + k) = fargs[k];
    /* ELFv2: the caller's frame (back chain, the callee's LR and TOC save slots, a parameter save area) and r12 */
    uint64_t osp = LA_SP(c); LA_SP(c) = (osp - 512) & ~15ull; memcpy((void *)(uintptr_t)LA_SP(c), &osp, 8);
    c->r[12] = fn;
#else
    for (int k = 0; k < nf && k < 8; k++) { memset(c->v[k], 0, 16); memcpy(c->v[k], &fargs[k], 8); }
    c->sp = (c->sp - 256) & ~15ull;
#endif
    LA_LR(c) = LX_STUB(LX_STUB_HOST_RET); c->pc = fn;
    jmp_buf jb, *prev = host_ret; host_ret = &jb;
    if (!_setjmp(jb)) la_go(c);
    host_ret = prev;
    uint64_t r = LA_RET(c);
#if defined(LA_ISA_RV64)
    if (fret) *fret = LA_FARG(c, 0);
#elif defined(LA_ISA_MIPS64)
    if (fret) *fret = c->f[0];                                       /* n64 returns floating point in $f0 */
#elif defined(LA_ISA_PPC64)
    if (fret) *fret = LA_FPRBITS(c, 1);
#else
    if (fret) memcpy(fret, c->v[0], 8);
#endif
    memcpy(c, &save, sizeof save);
    return r;
}
uint64_t la_guest_redirect(la_cpu *c, uint64_t fn) {
    /* the stub's caller left every argument where the callee wants it; only the return comes back here */
    uint64_t lr = LA_LR(c), pc = c->pc;
    LA_LR(c) = LX_STUB(LX_STUB_HOST_RET); c->pc = fn;
#if defined(LA_ISA_PPC64)
    c->r[12] = fn;
#elif defined(LA_ISA_MIPS64)
    c->r[25] = fn;
#endif
    jmp_buf jb, *prev = host_ret; host_ret = &jb;
    if (!_setjmp(jb)) la_go(c);
    host_ret = prev;
    LA_LR(c) = lr; c->pc = pc;
    return LA_RET(c);
}
/* the x86-64 layer's names for the same (lx_bridge.c's callback trampolines and the X11 layer call these) */
uint64_t lx_guest_call2(uint64_t fn, const uint64_t *args, int n, const uint64_t *fargs, int nf, uint64_t *fret) {
    return la_guest_call(fn, args, n, fargs, nf, fret);
}
uint64_t lx_guest_call(uint64_t fn, const uint64_t *args, int n) { return la_guest_call(fn, args, n, 0, 0, 0); }
__attribute__((weak)) uint64_t lx_guest_redirect(uint64_t fn, uint64_t *fret) { (void)fn; (void)fret; _exit(70); }   /* x86-64 only */
void *lx_guest_malloc(uint64_t n) {
    const lx_link *L = lx_img_desc.link;
    if (!L || !L->malloc_fn) return malloc(n);
    return (void *)(uintptr_t)lx_guest_call(L->malloc_fn, &n, 1);
}
