/* Signals in a static x86-64 Linux program with no C library (tests/linux/build.sh): the handlers run as lifted code on
   a Linux signal frame and come back through rt_sigreturn.
   - SIGSEGV from a load through a bad pointer: the handler sees the faulting address and the exact rip, points rbx at
     good memory and returns; the load runs again and reads the good value (retry).
   - the same with a dead load (its value never read: a `mov` whose register is overwritten next, and a `test` whose
     flags nobody reads), as a guard-page probe does: it must still fault. The negative control runs the dead load with
     no handler and must die by SIGSEGV.
   - SIGFPE from a division by zero: the handler moves rip past the 2-byte div and sets rax (skip).
   - kill and tgkill to itself: taken before the system call returns; registers the handler clobbers (r8, r9, xmm0)
     are back after rt_sigreturn; the signal is blocked inside its own handler; SA_ONSTACK runs on the sigaltstack.
   - rt_sigprocmask: a blocked signal waits and is taken when unblocked.
   - alarm: an asynchronous SIGALRM from the Mac kernel, taken at a system call return.
   The last line and exit status 42 are what the check compares; any line with BAD fails it. */
typedef unsigned long u64;

static long sc(long n, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return r;
}
static u64 len(const char *s) { u64 n = 0; while (s[n]) n++; return n; }
static void out(const char *s) { sc(1, 1, (long)s, (long)len(s), 0, 0, 0); }
static void num(long v) {
    char b[24]; int k = 23; b[k] = 0; int neg = v < 0; u64 u = neg ? -(u64)v : (u64)v;
    do { b[--k] = (char)('0' + u % 10); u /= 10; } while (u);
    if (neg) b[--k] = '-';
    out(b + k);
}
static void check(int ok, const char *what) { out(ok ? "" : "BAD "); out(what); out("\n"); }

/* the kernel's sigaction (x86-64): handler, flags, restorer, mask */
struct ksa { void *handler; u64 flags; void *restorer; u64 mask; };
enum { SA_SIGINFO = 4, SA_RESTORER = 0x04000000, SA_ONSTACK = 0x08000000, SA_RESTART = 0x10000000 };
enum { SIGFPE = 8, SIGUSR1 = 10, SIGSEGV = 11, SIGUSR2 = 12, SIGALRM = 14 };
/* glibc's ucontext: mcontext gregs from byte 40, REG_RBX 11, REG_RAX 13, REG_RIP 16 */
#define GREG(uc, k) (((u64 *)((char *)(uc) + 40))[k])
enum { REG_R8 = 0, REG_R9 = 1, REG_RBX = 11, REG_RAX = 13, REG_RIP = 16 };
#define SI_CODE(si) (((int *)(si))[2])
#define SI_ADDR(si) (*(u64 *)((char *)(si) + 16))
#define SI_PID(si) (((int *)(si))[4])

void restorer(void);
__asm__(".text\n.globl restorer\n.type restorer,@function\nrestorer:\n  mov $15, %eax\n  syscall\n  hlt\n");
extern char fault_ip[], div_ip[], dead_ip[], probe_ip[];

static void on(int s, void *h, u64 flags) {
    struct ksa a = {h, flags | SA_SIGINFO | SA_RESTORER, restorer, 0};
    if (sc(13, s, (long)&a, 0, 8, 0, 0)) { out("BAD rt_sigaction "); num(s); out("\n"); }
}
static u64 blocked_now(void) { u64 m = 0; sc(14, 0, 0, (long)&m, 8, 0, 0); return m; }

static volatile int good = 1234;
static volatile long segvs, seen_addr, seen_rip, seen_code, usr1, usr1_pid, usr1_mask, usr2, usr2_code, usr2_onstack, alrm;
static char alt[16384];

static void segv(int s, void *si, void *uc) {
    segvs++; seen_addr = (long)SI_ADDR(si); seen_rip = (long)GREG(uc, REG_RIP); seen_code = SI_CODE(si);
    if (s == SIGSEGV) GREG(uc, REG_RBX) = (u64)&good;   /* fix the pointer; returning retries the load */
}
static void fpe(int s, void *si, void *uc) {
    if (s == SIGFPE && SI_CODE(si) == 1 && SI_ADDR(si) == (u64)div_ip) { GREG(uc, REG_RIP) += 2; GREG(uc, REG_RAX) = 7; }
}
static void user1(int s, void *si, void *uc) {
    (void)uc;
    __asm__ volatile("xor %%r8d, %%r8d\n xor %%r9d, %%r9d\n pxor %%xmm0, %%xmm0" ::: "r8", "r9", "xmm0");
    usr1++; usr1_pid = SI_PID(si); usr1_mask = (long)blocked_now(); (void)s;
}
static void user2(int s, void *si, void *uc) {
    char here; (void)s; (void)uc;
    usr2++; usr2_code = SI_CODE(si); usr2_onstack = &here >= alt && &here < alt + sizeof alt;
}
static void alarm_h(int s, void *si, void *uc) { (void)si; (void)uc; if (s == SIGALRM) alrm++; }

void _start_c(long *sp) {
    if (sp[0] > 1) {
        /* the negative control (build.sh runs it with an argument): no handler, so the same fault must end the
           process by SIGSEGV, as on Linux; a layer that swallowed faults would print the line below */
        /* the load's value is never read (eax is overwritten at once): a lifter that let the C compiler drop it would
           drop the fault too, and the line below would print */
        __asm__ volatile("mov $0xdead0000, %%ebx\n  mov (%%rbx), %%eax\n  xor %%eax, %%eax" : : : "rax", "rbx", "memory");
        out("BAD the dead load without a handler did not stop the program\n");
        sc(231, 1, 0, 0, 0, 0, 0);
    }
    long pid = sc(39, 0, 0, 0, 0, 0, 0), tid = sc(186, 0, 0, 0, 0, 0, 0);
    on(SIGSEGV, segv, 0); on(SIGFPE, fpe, 0); on(SIGUSR1, user1, SA_RESTART); on(SIGUSR2, user2, SA_ONSTACK); on(SIGALRM, alarm_h, 0);
    u64 ss[3] = {(u64)alt, 0, sizeof alt};
    check(sc(131, (long)ss, 0, 0, 0, 0, 0) == 0, "sigaltstack set");

    long v;
    __asm__ volatile("mov $0xdead0000, %%ebx\n.globl fault_ip\nfault_ip:\n  mov (%%rbx), %%eax\n  mov %%eax, %k0"
                     : "=r"(v) : : "rax", "rbx", "memory");
    out("segv: read "); num(v); out(", si_code "); num(seen_code); out(" (SEGV_MAPERR)\n");
    check(v == 1234 && seen_addr == 0xdead0000 && seen_rip == (long)fault_ip && seen_code == 1,
          "SIGSEGV handler saw the address and rip, fixed rbx, the load ran again");

    /* dead loads: the value of the first is overwritten at once, the flags of the second are never read; both must
       fault, and the handler's retry must then run them on good memory */
    long n0 = segvs;
    __asm__ volatile("mov $0xdead0000, %%ebx\n.globl dead_ip\ndead_ip:\n  mov (%%rbx), %%eax\n  xor %%eax, %%eax" : : : "rax", "rbx", "memory");
    check(segvs == n0 + 1 && seen_rip == (long)dead_ip && seen_addr == 0xdead0000, "a dead load faults (SIGSEGV at its rip)");
    __asm__ volatile("mov $0xdead0000, %%ebx\n.globl probe_ip\nprobe_ip:\n  testl %%eax, (%%rbx)" : : : "rbx", "cc", "memory");
    check(segvs == n0 + 2 && seen_rip == (long)probe_ip, "a probe whose flags are dead faults too");

    long q;
    __asm__ volatile("mov $10, %%eax\n  xor %%edx, %%edx\n  xor %%ecx, %%ecx\n.globl div_ip\ndiv_ip:\n  div %%ecx\n  mov %%rax, %0"
                     : "=r"(q) : : "rax", "rcx", "rdx");
    check(q == 7, "SIGFPE handler skipped the div and set rax");

    long o8, o9, ox;
    __asm__ volatile("mov $0x1111, %%r8\n  mov $0x2222, %%r9\n  movq %%r8, %%xmm0\n  mov $62, %%eax\n  syscall\n"
                     "  mov %%r8, %0\n  mov %%r9, %1\n  movq %%xmm0, %2"
                     : "=r"(o8), "=r"(o9), "=r"(ox) : "D"(pid), "S"((long)SIGUSR1) : "rax", "rcx", "rdx", "r11", "r8", "r9", "xmm0", "memory");
    check(usr1 == 1 && usr1_pid == pid, "kill to itself: the handler ran before kill returned (si_pid = the process)");
    check(o8 == 0x1111 && o9 == 0x2222 && ox == 0x1111, "r8, r9 and xmm0 the handler cleared are back after rt_sigreturn");
    check((usr1_mask >> (SIGUSR1 - 1)) & 1, "the signal is blocked inside its own handler");
    check(!((blocked_now() >> (SIGUSR1 - 1)) & 1), "and unblocked again after it");

    check(sc(234, pid, tid, SIGUSR2, 0, 0, 0) == 0 && usr2 == 1 && usr2_code == -6 && usr2_onstack, "tgkill to itself: SI_TKILL, on the sigaltstack");

    u64 m = 1ull << (SIGUSR1 - 1);
    sc(14, 0, (long)&m, 0, 8, 0, 0);                            /* block SIGUSR1 */
    sc(62, pid, SIGUSR1, 0, 0, 0, 0);
    check(usr1 == 1, "a blocked signal waits");
    sc(14, 1, (long)&m, 0, 8, 0, 0);                            /* unblock: taken as rt_sigprocmask returns */
    check(usr1 == 2, "and is taken when unblocked");

    sc(37, 1, 0, 0, 0, 0, 0);                                   /* alarm(1) */
    long ts[2] = {0, 20000000};
    for (int k = 0; k < 150 && !alrm; k++) sc(35, (long)ts, 0, 0, 0, 0, 0);   /* nanosleep 20 ms, at most 3 s */
    check(alrm == 1, "alarm: SIGALRM from the Mac kernel reached the handler");
    out("done\n");
    sc(231, 42, 0, 0, 0, 0, 0);
}
__asm__(".text\n.globl _start\n_start:\n  xor %ebp, %ebp\n  mov %rsp, %rdi\n  and $-16, %rsp\n  call _start_c\n  hlt\n");
