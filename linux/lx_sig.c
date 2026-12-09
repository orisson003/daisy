/* Threads and signals for a lifted Linux x86-64 program (docs/LINUX.md section 4).

   Threads: clone(CLONE_VM|CLONE_THREAD|...) becomes a Mac pthread with its own register file (an lx_cpu copied from
   the parent's, rax 0, rsp the new stack, the new fs base), entering the lifted code at the instruction after the
   syscall (tools/elf2mac.py makes that address a block). At exit the CLONE_CHILD_CLEARTID word is zeroed and its futex
   woken: that is how pthread_join and Go learn a thread has ended.

   Signals: the program's handlers run as lifted code, on a Linux x86-64 signal frame (rt_sigframe: the return address
   = sa_restorer, a ucontext whose mcontext holds the registers, a siginfo, the FXSAVE area) built on the guest stack or
   its sigaltstack. Its restorer makes the rt_sigreturn system call, which loads the registers back from the frame.
   - synchronous: a memory fault in lifted code arrives as a Mac SIGSEGV/SIGBUS; the lifter's precise mode stored the
     registers and the instruction's address in cpu_t before the access, so the frame holds the exact state. A
     division by zero and int3/ud2/hlt arrive through a64_trap with the registers synced.
   - asynchronous (kill, tgkill, alarm, a Mac signal from outside): marked pending on a thread and taken at the next
     system call return or the next a64_go (an indirect branch), where every register is in cpu_t. Mid-block the
     registers live in host locals, so a signal cannot be taken there.
   Numbers are Linux's inside the program; only signals with a macOS twin ever reach the Mac kernel. */
#include "lx.h"
#include "lx_common.h"
#include <libproc.h>
#include <os/os_sync_wait_on_address.h>
#include "lx_sysnr.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <os/os_sync_wait_on_address.h>

__thread lx_thread *lx_self;
volatile int lx_sig_flag;
static pthread_mutex_t thr_mu = PTHREAD_MUTEX_INITIALIZER;
static lx_thread *threads, *main_thread;
static int live = 1, tid_next;

/* the kernel's struct sigaction for rt_sigaction on x86-64: handler, flags, restorer, mask (8-byte sigset) */
typedef struct { uint64_t handler, flags, restorer, mask; } lx_sigact;
static lx_sigact acts[65];
enum { L_SA_SIGINFO = 4, L_SA_RESTORER = 0x04000000, L_SA_ONSTACK = 0x08000000, L_SA_RESTART = 0x10000000,
       L_SA_NODEFER = 0x40000000 };
#define L_SA_RESETHAND 0x80000000ull
#define BIT(s) (1ull << ((s) - 1))
#define UNBLOCKABLE (BIT(9) | BIT(19))   /* SIGKILL, SIGSTOP */
enum { L_SIGILL = 4, L_SIGTRAP = 5, L_SIGBUS = 7, L_SIGFPE = 8, L_SIGSEGV = 11, L_SIGCHLD = 17, L_SIGCONT = 18,
       L_SIGURG = 23, L_SIGWINCH = 28 };
enum { L_SI_USER = 0, L_SI_KERNEL = 0x80, L_SI_TKILL = -6 };
enum { L_EPERM = 1, L_ESRCH = 3, L_EINTR = 4, L_EAGAIN = 11, L_ENOMEM = 12, L_EFAULT = 14, L_EINVAL = 22, L_ENOSYS = 38 };

/* ---------------------------------------------------------------- numbers */
/* Linux 1-31 -> macOS. 1-6, 8, 9, 11, 13-15, 21, 22, 24-28 are the same; SIGSTKFLT (16), SIGPWR (30) and the
   real-time signals 32-64 have no macOS twin: they exist only inside the program (glibc uses 32 and 33 itself). */
static const int l2m[32] = {0, SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGKILL, SIGUSR1,
                            SIGSEGV, SIGUSR2, SIGPIPE, SIGALRM, SIGTERM, 0, SIGCHLD, SIGCONT, SIGSTOP, SIGTSTP, SIGTTIN,
                            SIGTTOU, SIGURG, SIGXCPU, SIGXFSZ, SIGVTALRM, SIGPROF, SIGWINCH, SIGIO, 0, SIGSYS};
int lx_mac_sig(int s) { return s > 0 && s < 32 ? l2m[s] : 0; }
static int linux_sig(int m) { for (int k = 1; k < 32; k++) if (l2m[k] == m) return k; return 0; }
/* a Mac signal no Linux signal maps to: sent to a thread to break it out of a blocking call when a signal is queued
   for it (the call returns EINTR, then the signal is taken at the system call's return) */
#define CARRIER SIGINFO

/* ---------------------------------------------------------------- threads */
static void host_altstack(void) {
    /* the Mac fault handler runs here: a fault caused by an overflowing host stack still has room to report */
    stack_t ss = {malloc(65536), 65536, 0};
    if (ss.ss_sp) sigaltstack(&ss, 0);
}
static void on_carrier(int s) { (void)s; }

/* a timer (linux/lx_common.c) fired: its signal for the process or one thread (SIGEV_THREAD_ID: glibc's SIGEV_THREAD
   timers wait for it in a helper thread), with the timer's id and value; a thread in rt_sigtimedwait for it takes it */
static lx_thread *find_tid(int tid);
static void timer_post(int s, int tid, int code, int timerid, int overrun, uint64_t value) {
    if (s < 1 || s > 64) return;
    lx_thread *t = 0;
    if (tid) t = find_tid(tid);
    else {
        pthread_mutex_lock(&thr_mu);
        for (lx_thread *w = threads; w && !t; w = w->next) if (__atomic_load_n(&w->waitset, __ATOMIC_SEQ_CST) & BIT(s)) t = w;
        for (lx_thread *w = threads; w && !t; w = w->next) if (!(w->mask & BIT(s))) t = w;
        pthread_mutex_unlock(&thr_mu);
        if (!t) t = main_thread;
    }
    if (!t) return;
    t->info[s] = (lx_siginfo){code, getpid(), 0, 0, 0, timerid, overrun, value};
    __atomic_or_fetch(&t->pending, BIT(s), __ATOMIC_SEQ_CST);
    os_sync_wake_by_address_all(&t->pending, 8, OS_SYNC_WAKE_BY_ADDRESS_NONE);
    __atomic_store_n(&lx_sig_flag, 1, __ATOMIC_SEQ_CST);
    if (t != lx_self && t->pt) pthread_kill(t->pt, CARRIER);
}
static uint32_t self_tid(void) { return lx_self ? (uint32_t)lx_self->tid : 0; }
lx_thread *lx_thread_main(cpu_t *c) {
    lxc_set_post(timer_post); lxc_gettid = self_tid;
    lx_thread *t = calloc(1, sizeof *t);
    t->c = c; t->tid = getpid(); t->pt = pthread_self();
    tid_next = t->tid; threads = main_thread = lx_self = t;
    host_altstack();
    struct sigaction a = {0}; a.sa_handler = on_carrier; sigemptyset(&a.sa_mask);   /* no SA_RESTART: EINTR is the point */
    sigaction(CARRIER, &a, 0);
    return t;
}

__attribute__((noreturn)) void lx_run(lx_thread *t) {
    lx_thread *volatile tv = t;
    lx_self = t;
    _setjmp(t->base);   /* (no signal mask: the Mac handler that redirected here has returned and restored it) */
    a64_go(tv->c);
    fprintf(stderr, "linux: the program returned from lifted code\n");
    _exit(76);
}

static void *thread_main(void *p) {
    lx_thread *t = p;
    lx_self = t;
    host_altstack();
    lx_run(t);
}

static void unlink_thread(lx_thread *t) {
    pthread_mutex_lock(&thr_mu);
    for (lx_thread **pp = &threads; *pp; pp = &(*pp)->next) if (*pp == t) { *pp = t->next; break; }
    pthread_mutex_unlock(&thr_mu);
}

__attribute__((noreturn)) static void exit_thread(int code) {
    lx_thread *t = lx_self;
    if (t->clear_tid) {
        /* pthread_join waits on this word with FUTEX_WAIT until it reads 0 */
        __atomic_store_n((uint32_t *)(uintptr_t)t->clear_tid, 0, __ATOMIC_SEQ_CST);
        os_sync_wake_by_address_all((void *)(uintptr_t)t->clear_tid, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
    }
    pthread_mutex_lock(&thr_mu); int left = --live; pthread_mutex_unlock(&thr_mu);
    if (!left) { fflush(0); _exit(code & 0xff); }   /* the last thread out ends the process with its status */
    if (t != main_thread) unlink_thread(t);          /* the leader stays listed: its tid is the process id */
    pthread_exit(0);
}

enum { CLONE_VM_ = 0x100, CLONE_VFORK_ = 0x4000, CLONE_THREAD_ = 0x10000, CLONE_SETTLS_ = 0x80000,
       CLONE_PARENT_SETTID_ = 0x100000, CLONE_CHILD_CLEARTID_ = 0x200000, CLONE_CHILD_SETTID_ = 0x1000000 };

static int64_t do_clone(cpu_t *c, uint64_t fl, uint64_t sp, uint64_t ptid, uint64_t ctid, uint64_t tls) {
    lx_thread *me = lx_self;
    if (!(fl & CLONE_VM_) || ((fl & CLONE_VFORK_) && !(fl & CLONE_THREAD_))) {
        /* a new process (fork, vfork, posix_spawn's clone): the Mac fork copies the image and the lifted code with
           it. Only the calling thread exists in the child, as on Linux. A vfork child runs as a fork child: glibc's
           posix_spawn (system, popen) is clone(CLONE_VM | CLONE_VFORK) on a stack of its own, which went down the
           thread path before, and the child's execve then replaced the whole program */
        if (sp && !(fl & CLONE_VFORK_)) return -L_EINVAL;   /* a new stack without shared memory: nothing uses it */
        fflush(0);
        pid_t pid = fork();
        if (pid < 0) return -lx_errno(errno);
        if (pid == 0) {
            me->tid = getpid(); threads = main_thread = me; me->next = 0; live = 1;
            if (fl & CLONE_CHILD_SETTID_) *(int32_t *)(uintptr_t)ctid = me->tid;
            if (fl & CLONE_CHILD_CLEARTID_) me->clear_tid = ctid;
            if (sp) c->r[4] = sp;
            return 0;
        }
        if (fl & CLONE_PARENT_SETTID_) *(int32_t *)(uintptr_t)ptid = pid;
        return pid;
    }
    if (!(fl & CLONE_THREAD_)) return -L_EINVAL;   /* shared memory but its own process: no Mac equivalent */
    lx_cpu *nc = aligned_alloc(64, (sizeof(lx_cpu) + 63) & ~(size_t)63);
    lx_thread *t = calloc(1, sizeof *t);
    if (!nc || !t) { free(nc); free(t); return -L_EAGAIN; }
    memset(nc, 0, sizeof *nc); memcpy(&nc->c, c, sizeof(cpu_t));
    cpu_t *k = &nc->c;
    k->r[0] = 0; if (sp) k->r[4] = sp;
    if (fl & CLONE_SETTLS_) k->fsbase = tls;
    k->eip = me->sys_next; k->r[1] = k->eip; k->r[11] = 0x246;   /* rcx and r11 as the syscall instruction leaves them */
    t->c = k; t->mask = me->mask;
    t->tid = __atomic_add_fetch(&tid_next, 1, __ATOMIC_SEQ_CST);
    if (fl & CLONE_CHILD_CLEARTID_) t->clear_tid = ctid;
    if (fl & CLONE_PARENT_SETTID_) *(int32_t *)(uintptr_t)ptid = t->tid;
    if (fl & CLONE_CHILD_SETTID_) *(int32_t *)(uintptr_t)ctid = t->tid;
    pthread_mutex_lock(&thr_mu); t->next = threads; threads = t; live++; pthread_mutex_unlock(&thr_mu);
    pthread_attr_t at; pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 4u << 20);   /* the host stack: runtime calls only (the program's stack is sp) */
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int e = pthread_create(&t->pt, &at, thread_main, t);
    pthread_attr_destroy(&at);
    if (e) {
        unlink_thread(t); pthread_mutex_lock(&thr_mu); live--; pthread_mutex_unlock(&thr_mu);
        free(t); free(nc); return -L_EAGAIN;
    }
    return t->tid;
}

static lx_thread *find_tid(int tid) {
    pthread_mutex_lock(&thr_mu);
    lx_thread *t = threads; while (t && t->tid != tid) t = t->next;
    pthread_mutex_unlock(&thr_mu);
    return t;
}

/* ---------------------------------------------------------------- pending signals */
static void reflag(void) {
    /* cleared first, then set again if any thread still has one it can take: a producer that marks a thread after
       the scan also sets the flag after it, so nothing is lost */
    __atomic_store_n(&lx_sig_flag, 0, __ATOMIC_SEQ_CST);
    pthread_mutex_lock(&thr_mu);
    for (lx_thread *t = threads; t; t = t->next)
        if (__atomic_load_n(&t->pending, __ATOMIC_SEQ_CST) & ~t->mask) { __atomic_store_n(&lx_sig_flag, 1, __ATOMIC_SEQ_CST); break; }
    pthread_mutex_unlock(&thr_mu);
}
static void queue(lx_thread *t, int s, int code, int pid, uint64_t addr) {
    t->info[s] = (lx_siginfo){code, pid, addr, 0, 0};
    __atomic_or_fetch(&t->pending, BIT(s), __ATOMIC_SEQ_CST);
    os_sync_wake_by_address_all(&t->pending, 8, OS_SYNC_WAKE_BY_ADDRESS_NONE);   /* rt_sigtimedwait */
    __atomic_store_n(&lx_sig_flag, 1, __ATOMIC_SEQ_CST);
    if (t != lx_self && t->pt) pthread_kill(t->pt, CARRIER);
}

/* a Mac signal from outside (or alarm's SIGALRM) for which the program has a handler */
static void on_async(int m, siginfo_t *si, void *uc) {
    (void)uc;
    int s = linux_sig(m); lx_thread *t = lx_self ? lx_self : main_thread;
    if (!s || !t) return;
    t->info[s] = (lx_siginfo){si && si->si_code == SI_USER ? L_SI_USER : L_SI_KERNEL, si ? si->si_pid : 0, 0, 0, 0};
    __atomic_or_fetch(&t->pending, BIT(s), __ATOMIC_SEQ_CST);
    os_sync_wake_by_address_all(&t->pending, 8, OS_SYNC_WAKE_BY_ADDRESS_NONE);   /* rt_sigtimedwait */
    __atomic_store_n(&lx_sig_flag, 1, __ATOMIC_SEQ_CST);
}

/* ---------------------------------------------------------------- the frame */
static inline void w64(uint8_t *o, uint64_t v) { memcpy(o, &v, 8); }
static inline void w32(uint8_t *o, uint32_t v) { memcpy(o, &v, 4); }
static inline void w16(uint8_t *o, uint16_t v) { memcpy(o, &v, 2); }
static inline uint64_t r64(const uint8_t *o) { uint64_t v; memcpy(&v, o, 8); return v; }
static inline uint32_t r32(const uint8_t *o) { uint32_t v; memcpy(&v, o, 4); return v; }
static inline uint16_t r16(const uint8_t *o) { uint16_t v; memcpy(&v, o, 2); return v; }

/* x87 registers: cpu_t keeps doubles, FXSAVE holds 80-bit extended values */
static void put80(uint8_t *o, double v) {
    uint64_t b; memcpy(&b, &v, 8);
    uint64_t f = b & ((1ull << 52) - 1), m; int e = (int)((b >> 52) & 0x7ff), E;
    if (!e && !f) { m = 0; E = 0; }
    else if (e == 0x7ff) { m = 1ull << 63 | f << 11; E = 0x7fff; }
    else if (!e) { int z = __builtin_clzll(f); m = f << z; E = 63 - z - 1074 + 16383; }   /* a subnormal double */
    else { m = 1ull << 63 | f << 11; E = e - 1023 + 16383; }
    w64(o, m); w16(o + 8, (uint16_t)((b >> 63) << 15 | (uint64_t)E));
}
static double get80(const uint8_t *o) {
    uint64_t m = r64(o); uint16_t se = r16(o + 8); int E = se & 0x7fff; double v;
    if (E == 0x7fff) v = (m << 1) ? __builtin_nan("") : __builtin_inf();
    else v = __builtin_ldexp((double)m, E - 16383 - 63);
    return (se >> 15) ? -v : v;
}
/* the FXSAVE image (512 bytes) Linux points mcontext.fpstate at */
static void fxsave(const cpu_t *c, uint8_t *x) {
    memset(x, 0, 512);
    w16(x, c->fcw); w16(x + 2, (uint16_t)((c->fsw & ~0x3800u) | (c->top & 7) << 11));
    uint8_t tw = 0; for (int k = 0; k < 8; k++) tw |= (uint8_t)(!c->ftag[k] << k);
    x[4] = tw; w32(x + 24, c->mxcsr); w32(x + 28, 0xffff);
    for (int i = 0; i < 8; i++) put80(x + 32 + 16 * i, c->st[(c->top + i) & 7]);
    memcpy(x + 160, c->x, 256);
}
static void fxrstor(cpu_t *c, const uint8_t *x) {
    c->fcw = r16(x); uint16_t sw = r16(x + 2); c->top = (sw >> 11) & 7; c->fsw = sw & ~0x3800u;
    for (int k = 0; k < 8; k++) c->ftag[k] = !((x[4] >> k) & 1);
    c->mxcsr = r32(x + 24);
    for (int i = 0; i < 8; i++) c->st[(c->top + i) & 7] = get80(x + 32 + 16 * i);
    memcpy(c->x, x + 160, 256);
}

/* mcontext gregs order (REG_R8 .. REG_CR2) as cpu_t indices: r8-r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp */
static const int greg_of[16] = {8, 9, 10, 11, 12, 13, 14, 15, 7, 6, 5, 3, 2, 0, 1, 4};
enum { UC_STACK = 16, UC_MCONTEXT = 40, UC_SIGMASK = 296, UC_SIZE = 304, SI_SIZE = 128, FRAME = 8 + UC_SIZE + SI_SIZE };

static void default_action(int s) {
    if (s == L_SIGCHLD || s == L_SIGCONT || s == L_SIGURG || s == L_SIGWINCH) return;   /* ignored by default */
    fflush(0);
    int m = lx_mac_sig(s);
    if (m) {
        /* the Mac signal itself, with its default: the parent sees the same "killed by" status a Linux parent would */
        signal(m, SIG_DFL); sigset_t u; sigemptyset(&u); sigaddset(&u, m); pthread_sigmask(SIG_UNBLOCK, &u, 0);
        kill(getpid(), m);
    }
    _exit(128 + s);
}

static void build_frame(cpu_t *c, lx_thread *t, int s, lx_sigact *a, uint64_t rip, const lx_siginfo *si) {
    uint64_t sp = c->r[4];
    int on = t->ss_size && sp - t->ss_sp < t->ss_size;
    if ((a->flags & L_SA_ONSTACK) && t->ss_size && !on) sp = t->ss_sp + t->ss_size;
    else sp -= 128;                                  /* the red zone below rsp belongs to the interrupted function */
    sp = (sp - 512) & ~63ull; uint8_t *fx = (uint8_t *)(uintptr_t)sp; fxsave(c, fx);
    sp = ((sp - FRAME) & ~15ull) - 8;                /* rsp + 8 16-byte aligned at the handler, as after a call */
    uint8_t *f = (uint8_t *)(uintptr_t)sp, *uc = f + 8, *mc = uc + UC_MCONTEXT, *inf = uc + UC_SIZE;
    memset(f, 0, FRAME);
    w64(f, a->restorer);
    w64(uc + UC_STACK, t->ss_sp); w32(uc + UC_STACK + 8, t->ss_size ? (on ? 1u : 0u) : 2u); w64(uc + UC_STACK + 16, t->ss_size);
    for (int k = 0; k < 16; k++) w64(mc + 8 * k, c->r[greg_of[k]]);
    w64(mc + 8 * 16, rip);
    w64(mc + 8 * 17, (f_all(c->fop, c->fres, c->fa, c->fb, c->fcf) & FL_ARITH) | 0x202 | (uint64_t)c->df << 10 | c->idf);
    w64(mc + 8 * 18, 0x33);                          /* cs = user code segment, gs = fs = 0, ss in __pad0 left 0 */
    w64(mc + 8 * 19, (uint64_t)si->err); w64(mc + 8 * 20, (uint64_t)si->trapno); w64(mc + 8 * 21, t->mask & 0xffffffff);
    w64(mc + 8 * 22, si->addr); w64(mc + 8 * 23, (uint64_t)(uintptr_t)fx);
    w64(uc + UC_SIGMASK, t->mask);
    w32(inf, (uint32_t)s); w32(inf + 8, (uint32_t)si->code);
    if (s == L_SIGSEGV || s == L_SIGBUS || s == L_SIGFPE || s == L_SIGILL || s == L_SIGTRAP) w64(inf + 16, si->addr);
    else if (si->code == -2) { w32(inf + 16, (uint32_t)si->timerid); w32(inf + 20, (uint32_t)si->overrun); w64(inf + 24, si->value); }   /* SI_TIMER */
    else { w32(inf + 16, (uint32_t)si->pid); w32(inf + 20, (uint32_t)getuid()); }
    t->mask = (t->mask | a->mask | ((a->flags & L_SA_NODEFER) ? 0 : BIT(s))) & ~UNBLOCKABLE;
    uint64_t handler = a->handler;
    if (a->flags & L_SA_RESETHAND) { a->handler = 0; if (lx_mac_sig(s) && s != L_SIGSEGV) signal(lx_mac_sig(s), SIG_DFL); }
    c->r[4] = sp; c->r[7] = (uint64_t)s; c->r[6] = (uint64_t)(uintptr_t)inf; c->r[2] = (uint64_t)(uintptr_t)uc;
    c->r[0] = 0; c->eip = handler; c->df = 0;
}

/* take one deliverable signal on thread t, interrupted at rip with c's registers. restart_nr >= 0: the interrupted
   system call (that number) returned EINTR and goes again after a SA_RESTART handler. 1 = a frame was built. */
int lx_deliver(cpu_t *c, lx_thread *t, uint64_t rip, int64_t restart_nr) {
    for (;;) {
        uint64_t p = __atomic_load_n(&t->pending, __ATOMIC_SEQ_CST) & ~t->mask;
        if (!p) return 0;
        int s = __builtin_ctzll(p) + 1;
        __atomic_and_fetch(&t->pending, ~BIT(s), __ATOMIC_SEQ_CST);
        lx_sigact *a = &acts[s];
        if (a->handler == 1) continue;                    /* SIG_IGN */
        if (a->handler == 0) { default_action(s); continue; }
        if (!(a->flags & L_SA_RESTORER)) {
            fprintf(stderr, "linux: signal %d has a handler but no sa_restorer; x86-64 Linux cannot return from it either\n", s);
            default_action(s); continue;
        }
        if (restart_nr >= 0 && (a->flags & L_SA_RESTART)) { c->r[0] = (uint64_t)restart_nr; rip -= 2; }   /* re-run the syscall */
        build_frame(c, t, s, a, rip, &t->info[s]);
        return 1;
    }
}

void lx_check(cpu_t *c) {
    lx_thread *t = lx_self;
    if (t) lx_deliver(c, t, c->eip, -1);
    reflag();
}

int lx_has_handler(int s) { return s > 0 && s < 65 && acts[s].handler > 1; }

/* a synchronous signal (fault, division by zero, trap) at rip: delivered now even if blocked, as Linux forces it;
   with no handler (or blocked, or ignored) the default action ends the process */
__attribute__((noreturn)) void lx_sync_signal(cpu_t *c, int s, const lx_siginfo *si, uint64_t rip) {
    lx_thread *t = lx_self;
    lx_sigact *a = &acts[s];
    if (!t || a->handler <= 1 || (t->mask & BIT(s)) || !(a->flags & L_SA_RESTORER)) { a->handler = 0; default_action(s); _exit(128 + s); }
    t->info[s] = *si;
    build_frame(c, t, s, a, rip, si);
    _longjmp(t->base, 1);
}

/* ---------------------------------------------------------------- the Mac fault handler */
static int in_lifted(uint64_t pc) {
    /* tools/elf2mac.py links the lifted code between these two markers */
    extern void lx_lift_begin(void), lx_lift_end(void);
    return pc >= (uint64_t)(uintptr_t)lx_lift_begin && pc < (uint64_t)(uintptr_t)lx_lift_end;
}
static __thread lx_siginfo fault_si;
static __attribute__((noreturn)) void fault_enter(cpu_t *c) { lx_siginfo si = fault_si; lx_sync_signal(c, L_SIGSEGV, &si, c->eip); }
static void on_fault(int m, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_;
#ifdef __x86_64__
    uint64_t pc = uc->uc_mcontext->__ss.__rip;
#else
    uint64_t pc = uc->uc_mcontext->__ss.__pc;
#endif
    lx_thread *t = lx_self;
    if (t && in_lifted(pc) && lx_has_handler(L_SIGSEGV)) {
        /* Linux reports a fault on a mapped page it may not touch as SIGSEGV (SEGV_ACCERR); macOS says SIGBUS */
#ifdef __x86_64__
        int wr = (int)((uc->uc_mcontext->__es.__err >> 1) & 1);   /* page-fault error code bit 1: a write */
#else
        int wr = (int)((uc->uc_mcontext->__es.__esr >> 6) & 1);   /* ESR WnR: a write */
#endif
        uint64_t ad = (uint64_t)(uintptr_t)si->si_addr;
        /* the low 4 GB are the Mac's page-zero region (mapped, no access, so SEGV_ACCERR on the Mac); for a Linux
           program nothing is ever mapped there, which Linux reports as SEGV_MAPERR */
        int code = ad < (1ull << 32) ? 1 : (m == SIGBUS || si->si_code == SEGV_ACCERR) ? 2 : 1;
        fault_si = (lx_siginfo){code, 0, ad, 14, 4 | (wr << 1)};
#ifdef __x86_64__
        /* entered as if called: below the interrupted code's red zone, 16-byte aligned less the return address slot
           (fault_enter never returns, so nothing is pushed) */
        uc->uc_mcontext->__ss.__rdi = (uint64_t)(uintptr_t)t->c;
        uc->uc_mcontext->__ss.__rsp = ((uc->uc_mcontext->__ss.__rsp - 256) & ~15ull) - 8;
        uc->uc_mcontext->__ss.__rip = (uint64_t)(uintptr_t)fault_enter;   /* leave the handler, then build the frame */
#else
        uc->uc_mcontext->__ss.__x[0] = (uint64_t)(uintptr_t)t->c;
        uc->uc_mcontext->__ss.__pc = (uint64_t)(uintptr_t)fault_enter;   /* leave the handler, then build the frame */
#endif
        return;
    }
    /* not the program's, or it has no handler: said in one line, then the Mac default (a crash report, which names the
       lifted function), as before signals existed */
    {
        char ln[200];
        int n = snprintf(ln, sizeof ln, "linux: %s at address %#llx (host pc %#llx%s)\n", m == SIGBUS ? "bus error" : "segmentation fault",
                         (unsigned long long)(uintptr_t)si->si_addr, (unsigned long long)pc, in_lifted(pc) ? ", lifted code" : "");
        if (n > 0) (void)!write(2, ln, (size_t)(n < (int)sizeof ln ? n : (int)sizeof ln - 1));   /* write: async-signal-safe */
    }
    signal(m, SIG_DFL);
}

/* ---------------------------------------------------------------- the system calls */
static void host_handler(int s) {
    int m = lx_mac_sig(s);
    if (!m || m == SIGKILL || m == SIGSTOP) return;
    struct sigaction h = {0}; sigemptyset(&h.sa_mask);
    if (acts[s].handler == 1) h.sa_handler = SIG_IGN;
    else if (acts[s].handler == 0) h.sa_handler = SIG_DFL;
    else if (s == L_SIGSEGV || s == L_SIGBUS) {
        h.sa_sigaction = on_fault; h.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
        sigaction(SIGSEGV, &h, 0); sigaction(SIGBUS, &h, 0); return;
    }
    else if (s == L_SIGFPE || s == L_SIGILL || s == L_SIGTRAP) return;   /* from lifted code these come by a64_trap */
    else { h.sa_sigaction = on_async; h.sa_flags = SA_SIGINFO | SA_ONSTACK; }   /* no SA_RESTART: see lx_deliver */
    if (s == L_SIGSEGV || s == L_SIGBUS) { sigaction(SIGSEGV, &h, 0); sigaction(SIGBUS, &h, 0); }
    else sigaction(m, &h, 0);
}

static int64_t sig_kill(int pid, int s, int tid) {
    if (s < 0 || s > 64) return -L_EINVAL;
    if (pid == getpid() || pid == 0) {
        lx_thread *t = tid ? find_tid(tid) : lx_self;
        if (!tid && s) {   /* a thread waiting for it in rt_sigtimedwait takes a process-directed signal first */
            pthread_mutex_lock(&thr_mu);
            for (lx_thread *w = threads; w; w = w->next) if (__atomic_load_n(&w->waitset, __ATOMIC_SEQ_CST) & BIT(s)) { t = w; break; }
            pthread_mutex_unlock(&thr_mu);
        }
        if (!t) return -L_ESRCH;
        if (s) queue(t, s, tid ? L_SI_TKILL : L_SI_USER, getpid(), 0);
        if (pid == 0 && !tid && s) {
            /* kill(0, sig): the whole process group - this process through its own queue (above), every other member
               by the Mac's kill (a child converted by DAISY takes it through its own layer) */
            int m = lx_mac_sig(s), ps[1024];
            int nb = m ? proc_listpids(PROC_PGRP_ONLY, (uint32_t)getpgrp(), ps, sizeof ps) : 0;
            for (int k = 0; k < nb / (int)sizeof(int); k++) if (ps[k] > 0 && ps[k] != getpid()) kill(ps[k], m);
        }
        return 0;
    }
    if (tid && tid != pid) return -L_ESRCH;          /* a thread of another process: not reachable from here */
    int m = s ? lx_mac_sig(s) : 0;
    if (s && !m) return -L_EINVAL;                   /* a real-time signal to another process */
    return kill(pid, m) < 0 ? -lx_errno(errno) : 0;
}

int64_t lx_sig_call(int id, const uint64_t *a, cpu_t *c) {
    lx_thread *t = lx_self;
    switch (id) {
    case LX_rt_sigaction: {
        int s = (int)a[0];
        if (s < 1 || s > 64 || ((s == 9 || s == 19) && a[1])) return -L_EINVAL;
        if (a[2]) memcpy((void *)(uintptr_t)a[2], &acts[s], sizeof acts[s]);
        if (a[1]) { memcpy(&acts[s], (const void *)(uintptr_t)a[1], sizeof acts[s]); acts[s].mask &= ~UNBLOCKABLE; host_handler(s); }
        return 0;
    }
    case LX_rt_sigprocmask: {
        uint64_t old = t->mask;
        if (a[1]) {
            uint64_t set = *(const uint64_t *)(uintptr_t)a[1];
            if (a[0] == 0) t->mask |= set; else if (a[0] == 1) t->mask &= ~set; else if (a[0] == 2) t->mask = set; else return -L_EINVAL;
            t->mask &= ~UNBLOCKABLE;
            reflag();
        }
        if (a[2]) memcpy((void *)(uintptr_t)a[2], &old, 8);
        return 0;
    }
    case LX_sigaltstack: {
        uint64_t sp = c->r[4]; int on = t->ss_size && sp - t->ss_sp < t->ss_size;
        if (a[1]) {
            uint8_t *o = (uint8_t *)(uintptr_t)a[1];
            w64(o, t->ss_sp); w32(o + 8, t->ss_size ? (on ? 1u : 0u) : 2u); w32(o + 12, 0); w64(o + 16, t->ss_size);
        }
        if (a[0]) {
            const uint8_t *n = (const uint8_t *)(uintptr_t)a[0];
            if (on) return -L_EPERM;
            if (r32(n + 8) & 2) { t->ss_sp = t->ss_size = 0; return 0; }   /* SS_DISABLE */
            if (r64(n + 16) < 2048) return -L_ENOMEM;                         /* MINSIGSTKSZ */
            t->ss_sp = r64(n); t->ss_size = r64(n + 16);
        }
        return 0;
    }
    case LX_rt_sigreturn: {
        /* the handler's ret popped the restorer address, so rsp is the ucontext (the kernel reads frame = rsp - 8) */
        const uint8_t *uc = (const uint8_t *)(uintptr_t)c->r[4], *mc = uc + UC_MCONTEXT;
        for (int k = 0; k < 16; k++) c->r[greg_of[k]] = r64(mc + 8 * k);
        c->eip = r64(mc + 8 * 16);
        uint64_t fl = r64(mc + 8 * 17);
        c->fop = FOP(F_RAW, 2); c->fres = fl & FL_ARITH; c->fa = c->fb = 0; c->fcf = 0; c->df = (fl >> 10) & 1; c->idf = fl & 0x200000;
        uint64_t fx = r64(mc + 8 * 23); if (fx) fxrstor(c, (const uint8_t *)(uintptr_t)fx);
        t->mask = r64(uc + UC_SIGMASK) & ~UNBLOCKABLE;
        reflag();
        return 0;
    }
    case LX_kill: return sig_kill((int)a[0], (int)a[1], 0);
    case LX_tgkill: return sig_kill((int)a[0], (int)a[2], (int)a[1]);
    case LX_alarm: return alarm((unsigned)a[0]);
    case LX_pause: if (!(__atomic_load_n(&t->pending, __ATOMIC_SEQ_CST) & ~t->mask)) pause(); return -L_EINTR;
    case LX_rt_sigtimedwait: {
        /* the signals in set (blocked by the program): the first pending one is taken and its siginfo written, else
           the wait goes on until one arrives or the timeout passes (-EAGAIN); a handled signal ends it with -EINTR */
        uint64_t set = *(const uint64_t *)(uintptr_t)a[0] & ~UNBLOCKABLE;
        int64_t ns = -1;
        if (a[2]) { const int64_t *q = (const int64_t *)(uintptr_t)a[2]; ns = q[0] * 1000000000ll + q[1]; }
        struct timespec t0; clock_gettime(CLOCK_UPTIME_RAW, &t0);
        __atomic_store_n(&t->waitset, set, __ATOMIC_SEQ_CST);
        int s = 0;
        for (;;) {
            uint64_t p = __atomic_load_n(&t->pending, __ATOMIC_SEQ_CST);
            if (p & set) { s = __builtin_ctzll(p & set) + 1; __atomic_and_fetch(&t->pending, ~BIT(s), __ATOMIC_SEQ_CST); break; }
            if (p & ~t->mask) break;
            uint64_t left = 0;
            if (ns >= 0) {
                struct timespec t1; clock_gettime(CLOCK_UPTIME_RAW, &t1);
                int64_t used = (int64_t)(t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec);
                if (used >= ns) break;
                left = (uint64_t)(ns - used);
            }
            if (left) os_sync_wait_on_address_with_timeout(&t->pending, p, 8, OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME, left);
            else os_sync_wait_on_address(&t->pending, p, 8, OS_SYNC_WAIT_ON_ADDRESS_NONE);
        }
        __atomic_store_n(&t->waitset, 0, __ATOMIC_SEQ_CST);
        reflag();
        if (!s) return (__atomic_load_n(&t->pending, __ATOMIC_SEQ_CST) & ~t->mask) ? -L_EINTR : -L_EAGAIN;
        if (a[1]) {
            uint8_t *o = (uint8_t *)(uintptr_t)a[1]; const lx_siginfo *si = &t->info[s]; memset(o, 0, 128);
            w32(o, (uint32_t)s); w32(o + 8, (uint32_t)si->code);
            if (si->code == -2) { w32(o + 16, (uint32_t)si->timerid); w32(o + 20, (uint32_t)si->overrun); w64(o + 24, si->value); }
            else { w32(o + 16, (uint32_t)si->pid); w32(o + 20, (uint32_t)getuid()); }
        }
        return s;
    }
    case LX_clone: return do_clone(c, a[0], a[1], a[2], a[3], a[4]);
    case LX_clone3: {
        /* struct clone_args: flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls */
        const uint64_t *ca = (const uint64_t *)(uintptr_t)a[0];
        if (a[1] < 64) return -L_EINVAL;
        return do_clone(c, ca[0] | (ca[4] & 0xff), ca[5] ? ca[5] + ca[6] : 0, ca[3], ca[2], ca[7]);
    }
    case LX_fork: case LX_vfork: return do_clone(c, 17, 0, 0, 0, 0);   /* SIGCHLD at exit, nothing shared */
    case LX_wait4: {
        int st = 0; struct rusage ru;
        pid_t r = wait4((pid_t)a[0], a[1] ? &st : 0, (int)(a[2] & 3), a[3] ? &ru : 0);   /* WNOHANG, WUNTRACED: same bits */
        if (r < 0) return -lx_errno(errno);
        if (a[1]) {
            /* the classic encoding is the same; only the signal numbers differ: a killing one's (low 7 bits), and a
               stopping one's (bits 8-15, under 0x7f) */
            if (WIFSIGNALED(st)) st = (st & ~0x7f) | (linux_sig(WTERMSIG(st)) & 0x7f);
            else if (WIFSTOPPED(st)) st = (linux_sig(WSTOPSIG(st)) << 8) | 0x7f;
            *(int32_t *)(uintptr_t)a[1] = st;
        }
        if (a[3]) lxc_put_rusage64((void *)(uintptr_t)a[3], &ru);   /* (ru_maxrss in KB, as Linux gives it) */
        return r;
    }
    case LX_exit: exit_thread((int)a[0]);
    case LX_gettid: return t->tid;
    case LX_set_tid_address: t->clear_tid = a[0]; return t->tid;
    default: return -L_ENOSYS;
    }
}
