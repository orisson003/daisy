/* Threads, processes and signals for a lifted Linux i386 program (linux/lx32.h, docs/LINUX.md 8b).

   Threads: clone with CLONE_VM is a Mac thread running the same lifted code on its own registers (a copy of the
   caller's, eax 0, the stack and the TLS base clone names); without CLONE_VM it is fork(). The thread pointer is %gs:
   set_thread_area and CLONE_SETTLS set c->fsbase, which the lifted code adds to every gs: access.

   Signals are the program's, kept per thread (mask, pending, the handlers) and delivered where every register is in
   cpu_t: at a64_go (lx32_check) and on the way back from a system call. Delivery builds the i386 frame Linux builds
   (rt_sigframe for SA_SIGINFO, sigframe otherwise) on the program's stack or its sigaltstack, so the handler, its
   restorer (glibc's __restore_rt / __restore: sigreturn by int 0x80) and siglongjmp work as on Linux. The frame's
   fpstate pointer points at a copy of the whole x87/SSE state in this layer's own layout: sigreturn restores it, a
   program that parses it as struct _fpstate reads something else. A Mac signal reaches the program only once it has
   a handler for it; until then the Mac's default action is Linux's (terminate, or ignore for SIGCHLD and the like).

   Not delivered: a memory fault inside lifted code (SIGSEGV/SIGBUS) to the program's own handler. The 32-bit lifter
   keeps no precise register state at each access, so the frame could not say where the fault was; the process stops
   with the guest address named (exit 139). Traps (int3, ud2, a divide error) are delivered: the lifted code stores
   every register before it calls a64_trap. */
#include "lx32.h"
#include "lx32_sysnr.h"
#include "lx_common.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <os/os_sync_wait_on_address.h>
#ifdef LX32_ARM
#include "lr32_lift.h"
#endif
#ifdef LX32_MIPS
void lm32_start(cpu_t *c);
#endif

enum { LX_EINTR = 4, LX_ECHILD = 10, LX_EAGAIN = 11, LX_ENOMEM = 12, LX_EINVAL = 22, LX_ENOSYS = 38, LX_ESRCH = 3 };
enum { SA_NOCLDSTOP_L = 1, SA_SIGINFO_L = 4, SA_RESTORER_L = 0x04000000, SA_ONSTACK_L = 0x08000000,
       SA_RESTART_L = 0x10000000, SA_NODEFER_L = 0x40000000, SA_RESETHAND_L = 0x80000000u };
enum { CLONE_VM_L = 0x100, CLONE_VFORK_L = 0x4000, CLONE_SETTLS_L = 0x80000, CLONE_PARENT_SETTID_L = 0x100000,
       CLONE_CHILD_CLEARTID_L = 0x200000, CLONE_CHILD_SETTID_L = 0x1000000 };
#define BIT(s) (1ull << ((s) - 1))
#define UNBLOCKABLE (BIT(9) | BIT(19))           /* SIGKILL, SIGSTOP */

__thread lx32_thread *lx32_self;
volatile int lx32_sig_flag;
static lx32_thread *threads;
static pthread_mutex_t thr_mu = PTHREAD_MUTEX_INITIALIZER;
static int nthreads, next_tid = 1;
static struct { uint32_t handler, flags, restorer; uint64_t mask; } act[65];
static pthread_mutex_t act_mu = PTHREAD_MUTEX_INITIALIZER;

/* Linux signal numbers <-> macOS (0: none; the real-time signals 32-64 exist only inside the program) */
static const int l2m[32] = {0, SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGKILL, SIGUSR1, SIGSEGV,
                            SIGUSR2, SIGPIPE, SIGALRM, SIGTERM, 0, SIGCHLD, SIGCONT, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU,
                            SIGURG, SIGXCPU, SIGXFSZ, SIGVTALRM, SIGPROF, SIGWINCH, SIGIO, 0, SIGSYS};
static int m2l(int m) { for (int k = 1; k < 32; k++) if (l2m[k] == m) return k; return 0; }
static int ignored_by_default(int s) { return s == 17 || s == 18 || s == 23 || s == 28; }   /* CHLD CONT URG WINCH */

static inline void w32(uint8_t *o, uint32_t v) { memcpy(o, &v, 4); }
static inline uint32_t r32(const uint8_t *o) { uint32_t v; memcpy(&v, o, 4); return v; }

/* ---------------------------------------------------------------- threads */
static void link_thread(lx32_thread *t) {
    pthread_mutex_lock(&thr_mu); t->next = threads; threads = t; nthreads++; pthread_mutex_unlock(&thr_mu);
}
static int unlink_thread(lx32_thread *t) {   /* the threads left */
    pthread_mutex_lock(&thr_mu);
    for (lx32_thread **p = &threads; *p; p = &(*p)->next) if (*p == t) { *p = t->next; nthreads--; break; }
    int n = nthreads; pthread_mutex_unlock(&thr_mu); return n;
}
static lx32_thread *by_tid(int tid) {
    pthread_mutex_lock(&thr_mu); lx32_thread *t = threads; while (t && t->tid != tid) t = t->next; pthread_mutex_unlock(&thr_mu);
    return t;
}
static void fault(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    uint64_t a = (uint64_t)(uintptr_t)si->si_addr, w = (uint64_t)(uintptr_t)pe2_mem;
#ifdef LX32_MIPS
    /* the MIPS lift stores pc before every access (glift PRECISE): the fault names its instruction */
    if (a - w < 0x100000000ull && lx32_self && lx32_self->c) {
        fprintf(stderr, "linux: memory fault at guest address %#x (%s, pc %#x, ra %#x, sp %#x, a0-a3 %#x %#x %#x %#x); the program's "
                "own handler for it is not run here\n", (uint32_t)(a - w), sig == SIGBUS ? "SIGBUS" : "SIGSEGV", (uint32_t)LX32_PC(lx32_self->c),
                (uint32_t)lx32_self->c->m.r[31], (uint32_t)lx32_self->c->m.r[29], (uint32_t)lx32_self->c->m.r[4], (uint32_t)lx32_self->c->m.r[5],
                (uint32_t)lx32_self->c->m.r[6], (uint32_t)lx32_self->c->m.r[7]);
        extern __thread uint32_t lm32_trail[16], lm32_trail_n;
        fprintf(stderr, "linux: the last computed transfers, oldest first:");
        for (uint32_t k = lm32_trail_n > 16 ? lm32_trail_n - 16 : 0; k < lm32_trail_n; k++) fprintf(stderr, " %#x", lm32_trail[k & 15]);
        fprintf(stderr, "\n");
    }
    else
#endif
    if (a - w < 0x100000000ull)
        fprintf(stderr, "linux: memory fault at guest address %#x (%s); a 32-bit program's own handler for it is not run: the 32-bit "
                        "lifter keeps no precise state at each access (docs/LINUX.md 8b)\n", (uint32_t)(a - w), sig == SIGBUS ? "SIGBUS" : "SIGSEGV");
    else fprintf(stderr, "linux: memory fault at host address %#llx (%s), outside the program's window\n", (unsigned long long)a, sig == SIGBUS ? "SIGBUS" : "SIGSEGV");
    fflush(0); _exit(128 + (sig == SIGBUS ? 7 : 11));
}
/* a timer (linux/lx_common.c) fired: its signal for the process, or for one thread (SIGEV_THREAD_ID: glibc's
   SIGEV_THREAD timers wait for it in a helper thread), with the timer's id and value in the siginfo */
static void post(lx32_thread *t, int s, int code, int pid);
static lx32_thread *pick(int s);
static int64_t send_self(lx32_thread *t, int s);
static void recompute_flag(void);
static void timer_post(int s, int tid, int code, int timerid, int overrun, uint64_t value) {
    if (s < 1 || s > 64) return;
    lx32_thread *t = tid ? by_tid(tid) : pick(s);
    if (!t) return;
    if (!tid && act[s].handler == 0 && !ignored_by_default(s) && !(__atomic_load_n(&t->waitset, __ATOMIC_SEQ_CST) & BIT(s))) {
        send_self(t, s); return;                       /* no handler and nobody waiting: the default action */
    }
    if (act[s].handler == 1) return;
    post(t, s, code, getpid());
    t->info[s].timerid = timerid; t->info[s].overrun = overrun; t->info[s].value = (uint32_t)value;
}
static uint32_t self_tid32(void) { return lx32_self ? (uint32_t)lx32_self->tid : 0; }
lx32_thread *lx32_thread_main(cpu_t *c) {
    lxc_gettid = self_tid32;
    lxc_set_post(timer_post);
    lx32_thread *t = calloc(1, sizeof *t);
    if (!t) { fprintf(stderr, "linux: no memory\n"); _exit(70); }
    t->c = c; t->tid = getpid(); t->pt = pthread_self();
    lx32_self = t; link_thread(t);
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = fault; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0);
    return t;
}
void lx32_run(lx32_thread *t) {
    lx32_self = t;
    setjmp(t->base);              /* a synchronous signal comes back here with a fresh host stack */
#if defined(LX32_MIPS)
    lm32_start(t->c);
#elif defined(LX32_ARM)
    lr32_go(t->c);
#else
    a64_go(t->c);
#endif
    fprintf(stderr, "linux: lifted code returned to the runtime\n"); fflush(0); _exit(75);
}
static void *thread_start(void *p) {
    lx32_thread *t = p;
    sigset_t none; sigemptyset(&none); pthread_sigmask(SIG_SETMASK, &none, 0);
    lx32_run(t);
}
static void thread_exit(lx32_thread *t, int code) {
    if (t->clear_tid) {
        /* CLONE_CHILD_CLEARTID: the tid word is cleared and its waiters woken (pthread_join waits on it) */
        __atomic_store_n((uint32_t *)G2H(t->clear_tid), 0, __ATOMIC_SEQ_CST);
        lx32_futex(t->clear_tid, 1, 0x7fffffff, -1, 0, 0, 0);   /* (uaddr2 0, val2 0, val3 0) */
    }
    if (unlink_thread(t) == 0) { fflush(0); _exit(code & 0xff); }
    pthread_exit(0);
}
static int64_t do_clone(cpu_t *c, uint32_t fl, uint32_t stack, uint32_t ptid, uint32_t tls, uint32_t ctid, uint32_t next) {
    lx32_thread *me = lx32_self;
    if (!(fl & CLONE_VM_L) || (fl & CLONE_VFORK_L)) {
        /* a new process (fork, vfork): the Mac's fork; the child has only this thread, as on Linux */
        fflush(0);
        pid_t pid = fork();
        if (pid < 0) return -lx32_errno(errno);
        if (pid == 0) {
            threads = me; me->next = 0; nthreads = 1; me->tid = getpid();
            if (fl & CLONE_CHILD_SETTID_L) w32(G2H(ctid), (uint32_t)me->tid);
            if (fl & CLONE_CHILD_CLEARTID_L) me->clear_tid = ctid;
            if (stack) LX32_SP(c) = stack;
            return 0;
        }
        if (fl & CLONE_PARENT_SETTID_L) w32(G2H(ptid), (uint32_t)pid);
        return pid;
    }
    lx32_thread *t = calloc(1, sizeof *t);
    cpu_t *nc = aligned_alloc(64, (sizeof(cpu_t) + 63) & ~(size_t)63);
    if (!t || !nc) { free(t); free(nc); return -LX_ENOMEM; }
    memcpy(nc, c, sizeof *nc);
    LX32_RET(nc) = 0; LX32_PC(nc) = next; nc->depth = 0;
    if (stack) LX32_SP(nc) = stack;
#if defined(LX32_MIPS)
    if (fl & CLONE_SETTLS_L) nc->m.tp = tls;                                       /* MIPS: UserLocal itself */
    nc->m.r[7] = 0;                                                                /* a3: no error */
#elif defined(LX32_ARM)
    if (fl & CLONE_SETTLS_L) nc->tp = tls;                                         /* ARM: the thread pointer itself */
#else
    if (fl & CLONE_SETTLS_L) nc->fsbase = r32((const uint8_t *)G2H(tls) + 4);   /* struct user_desc: base_addr */
#endif
    t->c = nc; t->mask = me ? me->mask : 0;
    pthread_mutex_lock(&thr_mu); t->tid = 0x40000000 | next_tid++; pthread_mutex_unlock(&thr_mu);
    if (fl & CLONE_PARENT_SETTID_L) w32(G2H(ptid), (uint32_t)t->tid);
    if (fl & CLONE_CHILD_SETTID_L) w32(G2H(ctid), (uint32_t)t->tid);
    if (fl & CLONE_CHILD_CLEARTID_L) t->clear_tid = ctid;
    link_thread(t);
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 1u << 20);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int e = pthread_create(&t->pt, &at, thread_start, t);
    pthread_attr_destroy(&at);
    if (e) { unlink_thread(t); free(nc); free(t); return -LX_EAGAIN; }
    return t->tid;
}
/* a wait status: the same encoding, with a signal number in it the Linux one */
static uint32_t lx_status(int st) {
    if (WIFSIGNALED(st)) return (uint32_t)(m2l(WTERMSIG(st)) | (st & 0x80));
    if (WIFSTOPPED(st)) return (uint32_t)(m2l(WSTOPSIG(st)) << 8 | 0x7f);
    return (uint32_t)st;
}

/* ---------------------------------------------------------------- signals arriving from the Mac */
static void recompute_flag(void) {
    int any = 0;
    pthread_mutex_lock(&thr_mu);
    for (lx32_thread *t = threads; t; t = t->next) if (__atomic_load_n(&t->pending, __ATOMIC_SEQ_CST) & ~t->mask) any = 1;
    pthread_mutex_unlock(&thr_mu);
    lx32_sig_flag = any;
}
static void post(lx32_thread *t, int s, int code, int pid) {
    if (!t) return;
    t->info[s].code = code; t->info[s].pid = pid; t->info[s].addr = 0; t->info[s].timerid = t->info[s].overrun = 0; t->info[s].value = 0;
    __atomic_or_fetch(&t->pending, BIT(s), __ATOMIC_SEQ_CST);
    os_sync_wake_by_address_all(&t->pending, 8, OS_SYNC_WAKE_BY_ADDRESS_NONE);   /* rt_sigsuspend */
    if (!(t->mask & BIT(s))) lx32_sig_flag = 1;
}
/* a process-directed signal goes to a thread that does not block it (this one first), else the main thread */
static lx32_thread *pick(int s) {
    lx32_thread *me = lx32_self;
    for (lx32_thread *w = threads; w; w = w->next)   /* a thread waiting for it in rt_sigtimedwait takes it first */
        if (__atomic_load_n(&w->waitset, __ATOMIC_SEQ_CST) & BIT(s)) return w;
    if (me && !(me->mask & BIT(s))) return me;
    lx32_thread *t = threads, *last = 0;   /* (read without the lock: a signal handler must not take it) */
    for (; t; t = t->next) { if (!(t->mask & BIT(s))) return t; last = t; }
    return last;
}
static void host_sig(int ms, siginfo_t *si, void *uc) {
    (void)uc; int s = m2l(ms); if (!s) return;
    post(pick(s), s, si ? si->si_code : 0, si ? si->si_pid : 0);
}
static void host_action(int s) {   /* the Mac side of the program's action for s (act_mu held) */
    int m = s < 32 ? l2m[s] : 0;
    if (!m || m == SIGSEGV || m == SIGBUS || m == SIGKILL || m == SIGSTOP) return;
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    if (act[s].handler == 0) sa.sa_handler = SIG_DFL;
    else if (act[s].handler == 1) sa.sa_handler = SIG_IGN;
    else { sa.sa_sigaction = host_sig; sa.sa_flags = SA_SIGINFO | ((act[s].flags & SA_RESTART_L) ? SA_RESTART : 0); sigfillset(&sa.sa_mask); }
    sigaction(m, &sa, 0);
}
int lx32_has_handler(int s) { return s > 0 && s < 65 && act[s].handler > 1; }
/* a signal sent by the program to itself: a handler runs it; with none, the Linux default (ignore, or the Mac's own
   default action for the same signal: terminate, stop) */
static int64_t send_self(lx32_thread *t, int s) {
    if (!s) return 0;
    if (s < 1 || s > 64) return -LX_EINVAL;
    if (act[s].handler == 1 || (act[s].handler == 0 && ignored_by_default(s))) return 0;
    if (act[s].handler == 0) {
        int m = s < 32 ? l2m[s] : 0;
        fflush(0);
        if (m) { signal(m, SIG_DFL); kill(getpid(), m); return 0; }   /* SIGSTOP/SIGTSTP stop; the rest terminate */
        _exit(128 + s);
    }
    post(t, s, -6 /* SI_TKILL */, getpid());
    return 0;
}

/* ---------------------------------------------------------------- delivery */
#if defined(LX32_MIPS)
/* The MIPS o32 frames (arch/mips/kernel/signal.c, sizes measured from the o32 headers). Both start with 24 bytes of
   argument save space. sigframe (no SA_SIGINFO): the sigcontext at 24, the mask (16 bytes) at 616. rt_sigframe:
   siginfo at 24 (128: signo, code, errno), the ucontext at 152: flags, link, uc_stack (sp, size, flags), the sigcontext
   at 24 (sc_pc at 8, sc_regs[32] at 16, sc_fpregs[32] at 272 (FR=1), sc_fpc_csr at 532, sc_used_math at 540, sc_mdhi
   at 552, sc_mdlo at 560: 592 bytes), uc_sigmask at 616. The handler gets a0 = the signal (MIPS number), a1 = &info,
   a2 = &uc (the sigcontext without SA_SIGINFO), sp = the frame, ra = the return through sigreturn, t9 = pc = the
   handler. The layer numbers signals generically inside; the frame carries MIPS's. */
#define FRAME_RT (24u + 128u + 632u)
#define FRAME_L (24u + 592u + 16u)
static void put_sc(uint8_t *sc, const cpu_t *c, uint32_t pc) {
    memset(sc, 0, 592);
    uint64_t v = pc; memcpy(sc + 8, &v, 8);
    memcpy(sc + 16, c->m.r, 256); memcpy(sc + 272, c->m.f, 256);
    w32(sc + 532, (uint32_t)mp_fcsr((la_cpu *)&c->m, 0, 0)); w32(sc + 540, 1);
    memcpy(sc + 552, &c->m.hi, 8); memcpy(sc + 560, &c->m.lo, 8);
}
static void get_sc(const uint8_t *sc, cpu_t *c) {
    uint64_t pc; memcpy(&pc, sc + 8, 8); c->m.pc = (uint32_t)pc;
    memcpy(c->m.r, sc + 16, 256); c->m.r[0] = 0; memcpy(c->m.f, sc + 272, 256);
    mp_fcsr(&c->m, 1, r32(sc + 532));
    memcpy(&c->m.hi, sc + 552, 8); memcpy(&c->m.lo, sc + 560, 8);
}
#elif defined(LX32_ARM)
/* The ARM frames (arch/arm/kernel/signal.c). rt_sigframe: siginfo (128), then a sigframe: ucontext (744) and retcode (8).
   ucontext: uc_flags, uc_link, uc_stack (12), sigcontext at 20 (trap_no, error_code, oldmask, r0-r10, fp, ip, sp, lr, pc,
   cpsr, fault_address: 21 words), uc_sigmask at 104 (8 bytes and 120 unused), uc_regspace at 232: the VFP block (magic
   0x56465001, size 280, d0-d31, fpscr, fpexc, fpinst, fpinst2). The handler gets r0 = signal, r1 = &info, r2 = &uc
   (SA_SIGINFO), sp = the frame, lr = the restorer, pc = the handler (bit 0: Thumb). */
#define UC_SIZE 744u
#define FRAME_RT (128u + UC_SIZE + 8u)
#define FRAME_L (UC_SIZE + 8u)
static uint32_t cpsr_of(const cpu_t *c, uint32_t k) {
    return c->n << 31 | c->z << 30 | c->c << 29 | c->v << 28 | c->q << 27 | c->ge << 16 | (k & 1u) << 5 | 0x10u;   /* USR mode */
}
static void put_uc(uint8_t *uc, cpu_t *c, lx32_thread *t, int on, uint32_t k, uint64_t oldmask, uint32_t addr) {
    memset(uc, 0, UC_SIZE);
    w32(uc + 8, t->ss_sp); w32(uc + 12, t->ss_size ? (on ? 1u : 0u) : 2u); w32(uc + 16, t->ss_size);
    uint8_t *sc = uc + 20;
    w32(sc + 8, (uint32_t)oldmask);
    for (int r = 0; r < 15; r++) w32(sc + 12 + 4 * r, c->r[r]);
    w32(sc + 72, k & ~1u); w32(sc + 76, cpsr_of(c, k)); w32(sc + 80, addr);
    memcpy(uc + 104, &oldmask, 8);
    uint8_t *vf = uc + 232;
    w32(vf, 0x56465001u); w32(vf + 4, 280u); memcpy(vf + 8, c->vf.d, 256); w32(vf + 264, c->fpscr); w32(vf + 268, 0x40000000u);   /* FPEXC.EN */
}
static void get_uc(const uint8_t *uc, cpu_t *c, uint64_t *mask) {
    const uint8_t *sc = uc + 20;
    for (int r = 0; r < 15; r++) c->r[r] = r32(sc + 12 + 4 * r);
    uint32_t cpsr = r32(sc + 76);
    c->r[15] = r32(sc + 72) | ((cpsr >> 5) & 1u);
    c->n = cpsr >> 31; c->z = (cpsr >> 30) & 1u; c->c = (cpsr >> 29) & 1u; c->v = (cpsr >> 28) & 1u; c->q = (cpsr >> 27) & 1u;
    c->ge = (cpsr >> 16) & 15u;
    memcpy(mask, uc + 104, 8);
    const uint8_t *vf = uc + 232;
    if (r32(vf) == 0x56465001u) { memcpy(c->vf.d, vf + 8, 256); c->fpscr = r32(vf + 264); }
}
#else
static uint32_t eflags_of(cpu_t *c) { return f_all(c->fop, c->fres, c->fa, c->fb, c->fcf) | 0x202u | (c->df << 10) | c->idf; }
#define FRAME_RT 268u   /* pretcode, sig, pinfo, puc, siginfo (128), ucontext (116), retcode (8) */
#define FRAME_L 108u    /* pretcode, sig, sigcontext (88), extramask, retcode (8) */
static void put_sc(uint8_t *sc, cpu_t *c, uint32_t eip, uint32_t fp, uint64_t oldmask, uint32_t addr) {
    memset(sc, 0, 88);
    w32(sc + 0, LX32_GS_SEL); w32(sc + 8, 0x7b); w32(sc + 12, 0x7b);
    static const int order[8] = {EDI, ESI, EBP, ESP, EBX, EDX, ECX, EAX};
    for (int k = 0; k < 8; k++) w32(sc + 16 + 4 * k, c->r[order[k]]);
    w32(sc + 56, eip); w32(sc + 60, 0x73); w32(sc + 64, eflags_of(c)); w32(sc + 68, c->r[ESP]); w32(sc + 72, 0x7b);
    w32(sc + 76, fp); w32(sc + 80, (uint32_t)oldmask); w32(sc + 84, addr);
}
static void get_sc(const uint8_t *sc, cpu_t *c) {
    static const int order[8] = {EDI, ESI, EBP, ESP, EBX, EDX, ECX, EAX};
    for (int k = 0; k < 8; k++) c->r[order[k]] = r32(sc + 16 + 4 * k);
    c->eip = r32(sc + 56);
    uint32_t fl = r32(sc + 64);
    c->fop = FOP(F_RAW, 2); c->fres = fl & FL_ARITH; c->fa = c->fb = 0; c->df = (fl >> 10) & 1; c->idf = fl & (1u << 21);
    uint32_t fp = r32(sc + 76);
    if (fp >= 0x10000 && (uint64_t)fp + sizeof(cpu_t) <= 0x100000000ull) {
        /* the x87/SSE state saved at delivery (this layer's own layout, lx32_deliver) */
        const cpu_t *s = G2H(fp);
        memcpy(c->st, s->st, sizeof c->st); c->top = s->top; c->fcw = s->fcw; c->fsw = s->fsw;
        memcpy(c->ftag, s->ftag, sizeof c->ftag); c->mxcsr = s->mxcsr; memcpy(c->x, s->x, sizeof c->x);
        memcpy(c->mm, s->mm, sizeof c->mm); memcpy(c->yh, s->yh, sizeof c->yh);
    }
}
#endif
static int take(lx32_thread *t) {   /* the lowest pending signal this thread does not block, taken off pending */
    uint64_t p = __atomic_load_n(&t->pending, __ATOMIC_SEQ_CST) & ~t->mask;
    if (!p) return 0;
    int s = __builtin_ctzll(p) + 1;
    __atomic_and_fetch(&t->pending, ~BIT(s), __ATOMIC_SEQ_CST);
    return s;
}
static int frame(cpu_t *c, lx32_thread *t, int s, uint32_t eip, uint64_t oldmask) {
    pthread_mutex_lock(&act_mu);
    uint32_t h = act[s].handler, fl = act[s].flags, rest = act[s].restorer; uint64_t am = act[s].mask;
    if (h > 1 && (fl & SA_RESETHAND_L)) { act[s].handler = 0; act[s].flags &= ~SA_SIGINFO_L; host_action(s); }
    pthread_mutex_unlock(&act_mu);
    if (h == 1 || (h == 0 && ignored_by_default(s))) return 0;
    if (h == 0) { send_self(t, s); return 0; }    /* the default: terminate (or stop) as Linux would */
    uint32_t sp = LX32_SP(c);
    int on = t->ss_size && sp - t->ss_sp < t->ss_size;
    if ((fl & SA_ONSTACK_L) && t->ss_size && !on) sp = t->ss_sp + t->ss_size;
#if defined(LX32_MIPS)
    {
        int rt = (fl & SA_SIGINFO_L) != 0;
        uint32_t f = (sp - (rt ? FRAME_RT : FRAME_L)) & ~7u;
        if (f < 0x10000 || !lx32_mapped(f, rt ? FRAME_RT : FRAME_L)) {
            fprintf(stderr, "linux: no room for signal %d's frame on the stack at %#x\n", s, sp); fflush(0); _exit(128 + 11);
        }
        uint8_t *F = G2H(f), *sc = rt ? F + 152 + 24 : F + 24, *mk = rt ? F + 152 + 616 : F + 616;
        lx32_siginfo *si = &t->info[s];
        int ms = lm32_sig_out(s);
        if (rt) {
            uint8_t *I = F + 24;
            /* MIPS numbers SI_TIMER -3 and SI_MESGQ -4 (generic -2, -3) */
            int code = si->code == -2 ? -3 : si->code == -3 ? -4 : si->code;
            memset(I, 0, 128); w32(I, (uint32_t)ms); w32(I + 4, (uint32_t)code);
            if (s == 4 || s == 5 || s == 7 || s == 8 || s == 11) w32(I + 12, si->addr);
            else if (si->code == -2) { w32(I + 12, (uint32_t)si->timerid); w32(I + 16, (uint32_t)si->overrun); w32(I + 20, si->value); }
            else { w32(I + 12, (uint32_t)si->pid); w32(I + 16, getuid()); }
            uint8_t *uc = F + 152;
            memset(uc, 0, 24);
            w32(uc + 8, t->ss_sp); w32(uc + 12, t->ss_size); w32(uc + 16, t->ss_size ? (on ? 1u : 0u) : 2u);
        }
        put_sc(sc, c, eip);
        uint64_t mm = lm32_set_out(oldmask); memcpy(mk, &mm, 8); memset(mk + 8, 0, 8);
        c->m.r[4] = (uint32_t)ms; c->m.r[5] = rt ? f + 24 : 0; c->m.r[6] = (uint32_t)(sc - (rt ? 24 : 0) - pe2_mem);
        c->m.r[29] = f; c->m.r[31] = LX32_STUB(rt ? LX32_STUB_RT_SIGRETURN : LX32_STUB_SIGRETURN);
        c->m.r[25] = c->m.pc = h;
        (void)rest;
        lm32_norm(c);
    }
#elif defined(LX32_ARM)
    {
        int rt = (fl & SA_SIGINFO_L) != 0;
        uint32_t f = (sp - (rt ? FRAME_RT : FRAME_L)) & ~7u;
        if (f < 0x10000 || !lx32_mapped(f, rt ? FRAME_RT : FRAME_L)) {
            fprintf(stderr, "linux: no room for signal %d's frame on the stack at %#x\n", s, sp); fflush(0); _exit(128 + 11);
        }
        uint8_t *F = G2H(f), *uc = rt ? F + 128 : F;
        lx32_siginfo *si = &t->info[s];
        if (rt) {
            memset(F, 0, 128); w32(F, (uint32_t)s); w32(F + 8, (uint32_t)si->code);
            if (s == 4 || s == 5 || s == 7 || s == 8 || s == 11) w32(F + 12, si->addr);
            else if (si->code == -2) { w32(F + 12, (uint32_t)si->timerid); w32(F + 16, (uint32_t)si->overrun); w32(F + 20, si->value); }
            else { w32(F + 12, (uint32_t)si->pid); w32(F + 16, getuid()); }
        }
        put_uc(uc, c, t, on, eip, oldmask, si->addr);
        w32(uc + UC_SIZE, 0xe3a070adu); w32(uc + UC_SIZE + 4, 0xef000000u);   /* mov r7, #173; svc 0 (never run) */
        c->r[0] = (uint32_t)s; c->r[1] = rt ? f : 0; c->r[2] = rt ? f + 128 : 0;
        c->r[13] = f; c->r[14] = (fl & SA_RESTORER_L) ? rest : LX32_STUB(rt ? LX32_STUB_RT_SIGRETURN : LX32_STUB_SIGRETURN);
        c->r[15] = h;
    }
#else
    uint32_t blob = (sp - (uint32_t)sizeof(cpu_t)) & ~63u;
    memcpy(G2H(blob), c, sizeof(cpu_t));
    int rt = (fl & SA_SIGINFO_L) != 0;
    uint32_t f = ((blob - (rt ? FRAME_RT : FRAME_L)) & ~15u) - 4;   /* (f + 4) is 16-aligned, as after a call */
    if (f < 0x10000 || !lx32_mapped(f, rt ? FRAME_RT : FRAME_L)) {
        fprintf(stderr, "linux: no room for signal %d's frame on the stack at %#x\n", s, sp); fflush(0); _exit(128 + 11);
    }
    uint8_t *F = G2H(f);
    uint32_t ret = (fl & SA_RESTORER_L) ? rest : LX32_STUB(rt ? LX32_STUB_RT_SIGRETURN : LX32_STUB_SIGRETURN);
    w32(F, ret); w32(F + 4, (uint32_t)s);
    lx32_siginfo *si = &t->info[s];
    if (rt) {
        uint8_t *info = F + 16, *uc = F + 144;
        w32(F + 8, f + 16); w32(F + 12, f + 144);
        memset(info, 0, 128); w32(info, (uint32_t)s); w32(info + 8, (uint32_t)si->code);
        if (s == 4 || s == 5 || s == 7 || s == 8 || s == 11) w32(info + 12, si->addr);
        else if (si->code == -2) { w32(info + 12, (uint32_t)si->timerid); w32(info + 16, (uint32_t)si->overrun); w32(info + 20, si->value); }   /* SI_TIMER */
        else { w32(info + 12, (uint32_t)si->pid); w32(info + 16, getuid()); }
        memset(uc, 0, 116);
        w32(uc + 8, t->ss_sp); w32(uc + 12, t->ss_size ? (on ? 1u : 0u) : 2u); w32(uc + 16, t->ss_size);
        put_sc(uc + 20, c, eip, blob, oldmask, si->addr);
        memcpy(uc + 108, &oldmask, 8);
        static const uint8_t code[8] = {0xb8, 0xad, 0, 0, 0, 0xcd, 0x80, 0};   /* mov eax, 173; int 0x80 (never run) */
        memcpy(F + 260, code, 8);
        c->r[EAX] = (uint32_t)s; c->r[EDX] = f + 16; c->r[ECX] = f + 144;   /* regparm(3) as Linux also passes them */
    } else {
        put_sc(F + 8, c, eip, blob, oldmask, si->addr);
        w32(F + 96, (uint32_t)(oldmask >> 32));
        static const uint8_t code[8] = {0x58, 0xb8, 0x77, 0, 0, 0, 0xcd, 0x80};  /* pop eax; mov eax, 119; int 0x80 */
        memcpy(F + 100, code, 8);
        c->r[EAX] = (uint32_t)s; c->r[EDX] = 0; c->r[ECX] = 0;
    }
    c->r[ESP] = f; c->eip = h; c->df = 0;
#endif
    t->mask |= am | ((fl & SA_NODEFER_L) ? 0 : BIT(s));
    t->mask &= ~UNBLOCKABLE;
    return 1;
}
int lx32_deliver(cpu_t *c, lx32_thread *t, uint32_t eip) {
    for (;;) {
        int s = take(t);
        if (!s) { recompute_flag(); return 0; }
        if (frame(c, t, s, eip, t->mask)) { recompute_flag(); return 1; }
    }
}
int lx32_deliver_restart(cpu_t *c, lx32_thread *t, uint32_t next, uint32_t nr, int64_t r, uint32_t at) {
    uint64_t p = __atomic_load_n(&t->pending, __ATOMIC_SEQ_CST) & ~t->mask;
    if (!p) return 0;
    int s = __builtin_ctzll(p) + 1;
    uint32_t eip = next;
#if defined(LX32_MIPS)
    if (r == -LX_EINTR && lx32_restartable(nr) && act[s].handler > 1 && (act[s].flags & SA_RESTART_L)) {
        c->m.r[2] = c->orig_v0; c->m.r[7] = c->orig_a3; eip = at;            /* v0 the number again, a3 as it was */
    }
#elif defined(LX32_ARM)
    if (r == -LX_EINTR && lx32_restartable(nr) && act[s].handler > 1 && (act[s].flags & SA_RESTART_L)) { c->r[0] = c->orig_r0; eip = at; }
#else
    if (r == -LX_EINTR && lx32_restartable(nr) && act[s].handler > 1 && (act[s].flags & SA_RESTART_L)) { c->r[EAX] = nr; eip = at; }
#endif
    return lx32_deliver(c, t, eip);
}
void lx32_check(cpu_t *c) {
    lx32_thread *t = lx32_self;
    if (t && t->c == c) lx32_deliver(c, t, LX32_PC(c));
    else recompute_flag();
}
void lx32_sync_signal(cpu_t *c, int s, const lx32_siginfo *si, uint32_t eip) {
    lx32_thread *t = lx32_self;
    if (!t || t->c != c) { fprintf(stderr, "linux: signal %d outside a program thread\n", s); fflush(0); _exit(128 + s); }
    t->info[s] = *si;
    t->mask &= ~BIT(s);                                   /* a synchronous signal that is blocked kills, as on Linux */
    __atomic_or_fetch(&t->pending, BIT(s), __ATOMIC_SEQ_CST);
    if (!lx32_deliver(c, t, eip)) { fflush(0); _exit(128 + s); }
    longjmp(t->base, 1);
}
int lx32_sigreturn(cpu_t *c, int rt) {
    lx32_thread *t = lx32_self;
    uint32_t sp = LX32_SP(c); uint64_t mask;
#if defined(LX32_MIPS)
    {   /* the frame is at sp: the handler returned with its sp back */
        const uint8_t *F = G2H(sp), *mk = rt ? F + 152 + 616 : F + 616;
        get_sc(rt ? F + 152 + 24 : F + 24, c);
        uint64_t mm; memcpy(&mm, mk, 8); mask = lm32_set_in(mm);
        lm32_norm(c);
    }
#elif defined(LX32_ARM)
    get_uc(G2H(rt ? sp + 128 : sp), c, &mask);      /* the frame is at sp: the restorer runs with the handler's sp back */
#else
    if (rt) {
        const uint8_t *uc = G2H(sp - 4 + 144);
        get_sc(uc + 20, c); memcpy(&mask, uc + 108, 8);
    } else {
        const uint8_t *F = G2H(sp - 8);
        get_sc(F + 8, c); mask = (uint64_t)r32(F + 88) | (uint64_t)r32(F + 96) << 32;
    }
#endif
    if (t) { t->mask = mask & ~UNBLOCKABLE; recompute_flag(); }
    return 1;
}

/* ---------------------------------------------------------------- the calls */
static int64_t sigaction_(int s, uint32_t nw, uint32_t old, int rt) {
    if (s < 1 || s > 64 || ((s == 9 || s == 19) && nw)) return -LX_EINVAL;
    pthread_mutex_lock(&act_mu);
    if (old) {
        uint8_t *o = G2H(old);
        if (rt) { w32(o, act[s].handler); w32(o + 4, act[s].flags); w32(o + 8, act[s].restorer); memcpy(o + 12, &act[s].mask, 8); }
        else { w32(o, act[s].handler); w32(o + 4, (uint32_t)act[s].mask); w32(o + 8, act[s].flags); w32(o + 12, act[s].restorer); }
    }
    if (nw) {
        const uint8_t *n = G2H(nw);
        act[s].handler = r32(n);
        if (rt) { act[s].flags = r32(n + 4); act[s].restorer = r32(n + 8); memcpy(&act[s].mask, n + 12, 8); }
        else { act[s].mask = r32(n + 4); act[s].flags = r32(n + 8); act[s].restorer = r32(n + 12); }
        act[s].mask &= ~UNBLOCKABLE;
        host_action(s);
    }
    pthread_mutex_unlock(&act_mu);
    return 0;
}
static int64_t sigmask_(lx32_thread *t, uint32_t how, uint32_t set, uint32_t old, int wide) {
    uint64_t m = t->mask;
    if (old) { if (wide) memcpy(G2H(old), &m, 8); else w32(G2H(old), (uint32_t)m); }
    if (set) {
        uint64_t v = 0; if (wide) memcpy(&v, G2H(set), 8); else v = r32(G2H(set));
        if (how == 0) m |= v; else if (how == 1) m &= ~v; else if (how == 2) m = wide ? v : (m & ~0xffffffffull) | v; else return -LX_EINVAL;
        t->mask = m & ~UNBLOCKABLE;
        recompute_flag();
    }
    return 0;
}

int64_t lx32_sig_call(uint32_t nr, const uint32_t *a, cpu_t *c, uint32_t next, int *moved) {
    lx32_thread *t = lx32_self;
    switch (nr) {
    case LX32_exit: thread_exit(t, (int)a[0]); return 0;
    case LX32_fork: case LX32_vfork: return do_clone(c, 17, 0, 0, 0, 0, next);
    case LX32_clone: return do_clone(c, a[0], a[1], a[2], a[3], a[4], next);   /* i386 order: flags, stack, ptid, tls, ctid */
    case LX32_clone3: return -LX_ENOSYS;          /* glibc falls back to clone */
    case LX32_gettid: return t->tid;
    case LX32_set_tid_address: t->clear_tid = a[0]; return t->tid;
#if !defined(LX32_ARM) && !defined(LX32_MIPS)
    case LX32_set_thread_area: {
        /* struct user_desc: entry_number, base_addr, limit, flags. One TLS entry per thread: GDT 12 */
        uint8_t *u = G2H(a[0]);
        if (r32(u) == 0xffffffffu) w32(u, 12);
        c->fsbase = r32(u + 4);
        return 0;
    }
    case LX32_get_thread_area: {
        uint8_t *u = G2H(a[0]);
        w32(u, 12); w32(u + 4, c->fsbase); w32(u + 8, 0xfffff); w32(u + 12, 0x51);   /* seg_32bit, limit_in_pages, useable */
        return 0;
    }
#endif
    case LX32_waitpid: case LX32_wait4: {
        int st = 0; pid_t r = wait4((pid_t)(int32_t)a[0], &st, (int)(a[2] & 3), 0);
        if (r < 0) return -lx32_errno(errno);
        if (a[1] && r > 0) w32(G2H(a[1]), lx_status(st));
        if (nr == LX32_wait4 && a[3]) memset(G2H(a[3]), 0, 72);
        return r;
    }
    case LX32_kill: {
        pid_t p = (pid_t)(int32_t)a[0]; int s = (int)a[1];
        if (s < 0 || s > 64) return -LX_EINVAL;
        if (p == getpid() || p == 0) return send_self(pick(s ? s : 1), s);
        int m = s ? (s < 32 ? l2m[s] : 0) : 0;
        if (s && !m) return -LX_EINVAL;
        return kill(p, m) < 0 ? -lx32_errno(errno) : 0;
    }
    case LX32_tkill: case LX32_tgkill: {
        int tid = (int)(nr == LX32_tkill ? a[0] : a[1]), s = (int)(nr == LX32_tkill ? a[1] : a[2]);
        lx32_thread *to = by_tid(tid);
        if (!to) return -LX_ESRCH;
        if (s < 0 || s > 64) return -LX_EINVAL;
        return send_self(to, s);
    }
    case LX32_alarm: return alarm(a[0]);
    case LX32_pause: pause(); return -LX_EINTR;
    case LX32_rt_sigaction: return a[3] != 8 ? -LX_EINVAL : sigaction_((int)a[0], a[1], a[2], 1);
    case LX32_sigaction: return sigaction_((int)a[0], a[1], a[2], 0);
    case LX32_rt_sigprocmask: return sigmask_(t, a[0], a[1], a[2], 1);
    case LX32_sigprocmask: return sigmask_(t, a[0], a[1], a[2], 0);
    case LX32_rt_sigpending: { uint64_t p = __atomic_load_n(&t->pending, __ATOMIC_SEQ_CST) & t->mask; memcpy(G2H(a[0]), &p, 8); return 0; }
    case LX32_rt_sigtimedwait: case LX32_rt_sigtimedwait_time64: {
        /* the signals in set, which the program blocks: the first pending one is taken and its siginfo written, else
           the wait goes on until one arrives (post wakes it) or the timeout passes (-EAGAIN) */
        uint64_t set; memcpy(&set, G2H(a[0]), 8); set &= ~UNBLOCKABLE;
        int64_t ns = -1;
        if (a[2]) {
            const uint8_t *q = G2H(a[2]);
            if (nr == LX32_rt_sigtimedwait_time64) { int64_t v[2]; memcpy(v, q, 16); ns = v[0] * 1000000000ll + v[1]; }
            else ns = (int64_t)(int32_t)r32(q) * 1000000000ll + (int32_t)r32(q + 4);
        }
        struct timespec t0; clock_gettime(CLOCK_UPTIME_RAW, &t0);
        __atomic_store_n(&t->waitset, set, __ATOMIC_SEQ_CST);
        int s = 0;
        for (;;) {
            uint64_t p = __atomic_load_n(&t->pending, __ATOMIC_SEQ_CST) & set;
            if (p) { s = __builtin_ctzll(p) + 1; __atomic_and_fetch(&t->pending, ~BIT(s), __ATOMIC_SEQ_CST); break; }
            if (ns == 0) break;
            uint64_t left = 0;
            if (ns > 0) {
                struct timespec t1; clock_gettime(CLOCK_UPTIME_RAW, &t1);
                int64_t used = (int64_t)(t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec);
                if (used >= ns) break;
                left = (uint64_t)(ns - used);
            }
            uint64_t cur = __atomic_load_n(&t->pending, __ATOMIC_SEQ_CST);
            if (cur & set) continue;
            if (left) os_sync_wait_on_address_with_timeout(&t->pending, cur, 8, OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME, left);
            else os_sync_wait_on_address(&t->pending, cur, 8, OS_SYNC_WAIT_ON_ADDRESS_NONE);
            if (__atomic_load_n(&t->pending, __ATOMIC_SEQ_CST) & ~t->mask & ~set) break;   /* a handled signal: -EINTR after it */
        }
        __atomic_store_n(&t->waitset, 0, __ATOMIC_SEQ_CST);
        recompute_flag();
        if (!s) return (__atomic_load_n(&t->pending, __ATOMIC_SEQ_CST) & ~t->mask) ? -LX_EINTR : -LX_EAGAIN;
        if (a[1]) {
            uint8_t *o = G2H(a[1]); lx32_siginfo *si = &t->info[s]; memset(o, 0, 128);
            w32(o, (uint32_t)s); w32(o + 8, (uint32_t)si->code);
            if (si->code == -2) { w32(o + 12, (uint32_t)si->timerid); w32(o + 16, (uint32_t)si->overrun); w32(o + 20, si->value); }
            else { w32(o + 12, (uint32_t)si->pid); w32(o + 16, getuid()); }
        }
        return s;
    }
    case LX32_rt_sigsuspend: {
        /* the mask the handler returns to is the one before the call; the wait ends when a signal it lets through is
           pending, and the handler runs before the program sees -EINTR */
        uint64_t old = t->mask, nm; memcpy(&nm, G2H(a[0]), 8);
        t->mask = nm & ~UNBLOCKABLE;
        for (;;) {
            uint64_t p = __atomic_load_n(&t->pending, __ATOMIC_SEQ_CST);
            if (p & ~t->mask) break;
            os_sync_wait_on_address(&t->pending, p, 8, OS_SYNC_WAIT_ON_ADDRESS_NONE);
        }
        LX32_RET(c) = (uint32_t)-LX_EINTR;
        int s = take(t);
        t->mask = old;
        if (s && frame(c, t, s, next, old)) { recompute_flag(); *moved = 1; return 0; }
        recompute_flag();
        return -LX_EINTR;
    }
    case LX32_sigaltstack: {
        if (a[1]) { uint8_t *o = G2H(a[1]); int on = t->ss_size && LX32_SP(c) - t->ss_sp < t->ss_size;
                    w32(o, t->ss_sp); w32(o + 4, t->ss_size ? (on ? 1u : 0u) : 2u); w32(o + 8, t->ss_size); }
        if (a[0]) {
            const uint8_t *n = G2H(a[0]); uint32_t fl = r32(n + 4);
            if (t->ss_size && LX32_SP(c) - t->ss_sp < t->ss_size) return -1;   /* EPERM: on it now */
            if (fl & 2) { t->ss_sp = t->ss_size = 0; }
            else { if (r32(n + 8) < 2048) return -LX_ENOMEM; t->ss_sp = r32(n); t->ss_size = r32(n + 8); }
        }
        return 0;
    }
    case LX32_sigreturn: lx32_sigreturn(c, 0); *moved = 1; return 0;
    case LX32_rt_sigreturn: lx32_sigreturn(c, 1); *moved = 1; return 0;
    }
    (void)LX_ECHILD;
    return -LX_ENOSYS;
}
