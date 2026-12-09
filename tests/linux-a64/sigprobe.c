/* tests/linux-a64/sigprobe.c: signals the way Go and C runtimes use them, in an arm64 Linux program with no C library
   (built by build.sh, checked by tools/elf2mac.py --selftest against sigprobe.expect):
   - a handler on the sigaltstack (SA_ONSTACK), and the refusals of sigaltstack
   - a SIGSEGV handler with a precise frame: si_addr and fault_address, pc on the faulting load, a register written just
     before it; the handler skips the load and sets x0, and the program goes on
   - a SIGTRAP handler for brk
   - a signal sent while the program spins in a loop with no call or system call: taken there
   - a blocking read cut short by a signal: restarted with SA_RESTART, -EINTR without */
#include <stdint.h>

static long sc(long n, long a, long b, long c, long d) {
    register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}
static void out(const char *s) { long n = 0; while (s[n]) n++; sc(64, 1, (long)s, n, 0); }
static void num(long v) {
    char b[24]; int k = 23; b[k] = 0; int neg = v < 0; unsigned long u = neg ? -(unsigned long)v : (unsigned long)v;
    do { b[--k] = '0' + u % 10; u /= 10; } while (u);
    if (neg) b[--k] = '-';
    out(b + k);
}
static void line(const char *what, long v) { out(what); out(" "); num(v); out("\n"); }

struct ksa { void *h; unsigned long flags; void *restorer; unsigned long mask; };
enum { SA_SIGINFO = 4, SA_ONSTACK = 0x08000000, SA_RESTART = 0x10000000 };
static void act(int s, void *h, unsigned long fl) { struct ksa a = {h, fl, 0, 0}; sc(134, s, (long)&a, 0, 8); }
static void sleep_ms(long ms) { long ts[2] = {ms / 1000, (ms % 1000) * 1000000}; sc(101, (long)ts, 0, 0, 0); }

/* the arm64 kernel ucontext: flags, link, stack (sp, flags, size) at 16, sigmask at 40, sigcontext at 176:
   fault_address, x0-x30, sp, pc, pstate */
#define UC_STACK_FLAGS(uc) (*(int *)((char *)(uc) + 24))
#define MC(uc) ((uint64_t *)((char *)(uc) + 176))
#define MC_FAULT(uc) MC(uc)[0]
#define MC_X(uc, n) MC(uc)[1 + (n)]
#define MC_PC(uc) MC(uc)[33]

static char alt[65536] __attribute__((aligned(16)));
static volatile long on_alt, alt_flag;
static void h_alt(int s, void *si, void *uc) {
    (void)s; (void)si; long sp; __asm__ volatile("mov %0, sp" : "=r"(sp));
    on_alt = sp >= (long)alt && sp < (long)alt + (long)sizeof alt; alt_flag = UC_STACK_FLAGS(uc);
}
extern char trap_insn[];
static volatile long segv_addr, segv_fault, segv_pc_ok, segv_x19;
static void h_segv(int s, void *si, void *uc) {
    (void)s;
    segv_addr = *(long *)((char *)si + 16); segv_fault = (long)MC_FAULT(uc);
    /* the faulting load by its own word (ldr x0, [x20]): naming it with a symbol would make it the start of a lifted
       region, where la_cpu is exact anyway, and the check could not see a missing flush */
    segv_pc_ok = *(const uint32_t *)MC_PC(uc) == 0xf9400280u; segv_x19 = (long)MC_X(uc, 19);
    MC_X(uc, 0) = 77; MC_PC(uc) += 4;                         /* skip the load, as if it had read 77 */
}
static volatile long trap_ok;
static void h_trap(int s, void *si, void *uc) { (void)s; (void)si; trap_ok = MC_PC(uc) == (uint64_t)trap_insn; MC_PC(uc) += 4; }
static volatile long got_usr2, got_usr1;
static void h_usr2(int s) { (void)s; got_usr2 = 1; }
static void h_usr1(int s) { (void)s; got_usr1++; }

static char stk[65536] __attribute__((aligned(16)));
static volatile int ctid = 1;
static long main_tid, mode;
static int pfd[2];
static void child(void) {
    sleep_ms(200);
    if (mode == 0) sc(131, sc(172, 0, 0, 0, 0), main_tid, 12, 0);    /* tgkill(main, SIGUSR2): only the spinning loop can take it */
    else {
        sc(131, sc(172, 0, 0, 0, 0), main_tid, 10, 0);               /* tgkill(main, SIGUSR1): the blocked read */
        sleep_ms(200);
        if (mode == 1) sc(64, pfd[1], (long)"z", 1, 0);
    }
}
static long spawn(void (*fn)(void)) {
    ctid = 1;
    register long x8 __asm__("x8") = 220, x0 __asm__("x0") = 0x350f00, x1 __asm__("x1") = (long)(stk + sizeof stk);
    register long x2 __asm__("x2") = (long)&ctid, x3 __asm__("x3") = 0, x4 __asm__("x4") = (long)&ctid, x9 __asm__("x9") = (long)fn;
    __asm__ volatile("svc #0\n\tcbnz x0, 1f\n\tblr x9\n\tmov x8, #93\n\tmov x0, #0\n\tsvc #0\n1:"
                     : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x9) : "memory", "x30");
    return x0;
}
static void join(void) { for (int v; (v = ctid) != 0;) sc(98, (long)&ctid, 0, v, 0); }   /* one read per wait */

void _start_c(long *sp) {
    if (sp[0] > 1) {                                                  /* any argument: a fault with no handler */
        out("fault_unhandled\n");
        __asm__ volatile("mov x20, #0x10\n\tldr x0, [x20]" ::: "x0", "x20", "memory");
    }
    /* sigaltstack: too small is refused, then a real one; the handler runs on it */
    long ss[3] = {(long)alt, 0, 1000};
    line("altstack_small", sc(132, (long)ss, 0, 0, 0));               /* -ENOMEM */
    ss[2] = sizeof alt;
    line("altstack_set", sc(132, (long)ss, 0, 0, 0));
    act(10, (void *)h_alt, SA_SIGINFO | SA_ONSTACK);
    sc(129, sc(172, 0, 0, 0, 0), 10, 0, 0);
    line("altstack_used", on_alt);
    line("altstack_onstack_flag", alt_flag & 1);           /* the interrupted code was not on it: 0, as Linux says */
    act(10, (void *)h_alt, SA_SIGINFO);                               /* without SA_ONSTACK: the normal stack */
    sc(129, sc(172, 0, 0, 0, 0), 10, 0, 0);
    line("altstack_not_asked", on_alt);

    /* a fault with a handler: precise frame, resumed past the load */
    act(11, (void *)h_segv, SA_SIGINFO);
    long r;
    __asm__ volatile("mov x19, #0x1234\n\tmov x20, #0x10\n\tldr x0, [x20]\n\tmov %0, x0"
                     : "=r"(r) : : "x0", "x19", "x20", "memory");
    line("segv_si_addr", segv_addr);
    line("segv_fault_address", segv_fault);
    line("segv_pc_is_the_load", segv_pc_ok);
    line("segv_x19", segv_x19);
    line("segv_resumed_x0", r);

    act(5, (void *)h_trap, SA_SIGINFO);
    __asm__ volatile(".globl trap_insn\ntrap_insn:\n\tbrk #0" ::: "memory");
    line("trap_handled", trap_ok);

    /* a loop with no call: the signal is taken in it */
    act(12, (void *)h_usr2, 0);
    main_tid = sc(178, 0, 0, 0, 0);
    mode = 0; spawn(child);
    long spins = 0;
    while (!got_usr2) spins++;
    join();
    line("loop_signal_taken", got_usr2);

    /* a blocking read cut short: SA_RESTART restarts it, without it the read gives -EINTR */
    sc(59, (long)pfd, 0, 0, 0);                                       /* pipe2 */
    act(10, (void *)h_usr1, SA_RESTART);
    mode = 1; spawn(child);
    char c = 0;
    long n = sc(63, pfd[0], (long)&c, 1, 0);
    join();
    line("restart_read", n == 1 && c == 'z');
    line("restart_handler", got_usr1);
    act(10, (void *)h_usr1, 0);
    mode = 2; spawn(child);
    n = sc(63, pfd[0], (long)&c, 1, 0);
    join();
    line("eintr_read", n);
    line("eintr_handler", got_usr1);
    sc(94, 3, 0, 0, 0);
}
__asm__(".globl _start\n_start:\n\tmov x0, sp\n\tbl _start_c\n\tbrk #0\n");
