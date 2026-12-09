/* Threads in a static x86-64 Linux program with no C library (tests/linux/build.sh): what glibc's pthread_create
   and pthread_join come down to. Two threads, one made with clone and one with clone3 (glibc 2.34+ tries clone3
   first), each with its own stack and its own thread pointer (CLONE_SETTLS), each writing a line and adding to a
   shared counter with lock xadd; the main thread joins both through the CLONE_CHILD_CLEARTID futex. Then a fork
   whose child exits 7, read back through wait4. The last line and exit status 42 are what the check compares. */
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

enum { CLONE_VM = 0x100, CLONE_FS = 0x200, CLONE_FILES = 0x400, CLONE_SIGHAND = 0x800, CLONE_THREAD = 0x10000,
       CLONE_SYSVSEM = 0x40000, CLONE_SETTLS = 0x80000, CLONE_PARENT_SETTID = 0x100000, CLONE_CHILD_CLEARTID = 0x200000 };
#define TFLAGS (CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM | CLONE_SETTLS | \
                CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID)

/* the child starts after the syscall instruction with rax 0 on the new stack, where fn and arg were put; it calls
   fn(arg) and leaves with exit (60): only this thread ends */
long raw_clone(long flags, void *stack, int *ptid, int *ctid, void *tls);
long raw_clone3(void *args, long size);
__asm__(".text\n.globl raw_clone\nraw_clone:\n"
        "  mov %rcx, %r10\n  mov $56, %eax\n  syscall\n  test %rax, %rax\n  jnz 1f\n"
        "  pop %rax\n  pop %rdi\n  call *%rax\n  mov %eax, %edi\n  mov $60, %eax\n  syscall\n  hlt\n"
        "1: ret\n"
        ".globl raw_clone3\nraw_clone3:\n"
        "  mov $435, %eax\n  syscall\n  test %rax, %rax\n  jnz 2f\n"
        "  pop %rax\n  pop %rdi\n  call *%rax\n  mov %eax, %edi\n  mov $60, %eax\n  syscall\n  hlt\n"
        "2: ret\n");

static volatile long counter;
/* glibc points CLONE_PARENT_SETTID and CLONE_CHILD_CLEARTID at the same word (the thread's tid in its descriptor):
   set before clone returns, zeroed when the thread ends */
static int tids[2], main_tid;
/* each thread's TLS block: fs:0 points at itself (the x86-64 ABI's rule), fs:8 is that thread's own word */
static u64 tls[3][4];
static const char *const names[2] = {"A", "B"};

static long fs_word(int k) { long v; __asm__ volatile("mov %%fs:(%1), %0" : "=r"(v) : "r"((long)(8 * k))); return v; }

static int worker(void *arg) {
    long k = (long)arg;
    long me = sc(186, 0, 0, 0, 0, 0, 0);                      /* gettid */
    if (fs_word(0) != (long)tls[k + 1] || fs_word(1) != 100 + k) { out("BAD tls in thread "); out(names[k]); out("\n"); }
    if (me == sc(39, 0, 0, 0, 0, 0, 0)) out("BAD a thread has the process id\n");
    for (int i = 0; i < 100000; i++) __asm__ volatile("lock xaddq %0, %1" : "+r"((long){1}) , "+m"(counter) :: "memory");
    out("thread "); out(names[k]); out(" ran\n");
    return 0;
}

static void join(int *ctid) {
    /* pthread_join: wait until the kernel zeroes the CLEARTID word, sleeping on it with FUTEX_WAIT */
    for (;;) {
        int v = __atomic_load_n(ctid, __ATOMIC_SEQ_CST);
        if (!v) return;
        sc(202, (long)ctid, 0, v, 0, 0, 0);
    }
}

static void *mmap_stack(void) {
    long p = sc(9, 0, 1 << 16, 3, 0x22, -1, 0);               /* PROT_READ|WRITE, MAP_PRIVATE|ANONYMOUS */
    return (char *)p + (1 << 16);
}

void _start_c(long *sp) {
    (void)sp;
    for (int k = 0; k < 3; k++) { tls[k][0] = (u64)tls[k]; tls[k][1] = k ? 100 + (k - 1) : 7; }
    sc(158, 0x1002, (long)tls[0], 0, 0, 0, 0);                /* arch_prctl(ARCH_SET_FS): the main thread's block */
    int me = (int)sc(218, (long)&main_tid, 0, 0, 0, 0, 0);    /* set_tid_address: the main thread's id = pid */
    out(me == sc(39, 0, 0, 0, 0, 0, 0) ? "main tid is the pid\n" : "BAD main tid\n");

    /* thread A: clone */
    u64 *st = mmap_stack(); *--st = 0; *--st = (u64)worker;   /* popped in order: fn, then arg */
    st[1] = 0;
    long t1 = raw_clone(TFLAGS, st, &tids[0], &tids[0], tls[1]);
    /* thread B: clone3 with struct clone_args (flags, pidfd, child_tid, parent_tid, exit_signal, stack, size, tls) */
    u64 *st2 = mmap_stack(); st2[-1] = 1; st2[-2] = (u64)worker;
    u64 ca[11] = {TFLAGS, 0, (u64)&tids[1], (u64)&tids[1], 0, (u64)st2 - (1 << 16), (1 << 16) - 16, (u64)tls[2], 0, 0, 0};
    long t2 = raw_clone3(ca, sizeof ca);
    if (t1 <= 0 || t2 <= 0) { out("BAD clone "); num(t1); out(" "); num(t2); out("\n"); }
    int seen0 = __atomic_load_n(&tids[0], __ATOMIC_SEQ_CST), seen1 = __atomic_load_n(&tids[1], __ATOMIC_SEQ_CST);
    /* set before clone returned; a thread that already finished has zeroed its word */
    out((seen0 == t1 || seen0 == 0) && (seen1 == t2 || seen1 == 0) && t1 != t2 ? "parent tids set\n" : "BAD parent tids\n");
    join(&tids[0]); join(&tids[1]);
    out("joined, counter "); num(counter); out("\n");
    if (counter != 200000) out("BAD counter\n");
    if (fs_word(0) != (long)tls[0] || fs_word(1) != 7) out("BAD main tls changed\n");

    long pid = sc(57, 0, 0, 0, 0, 0, 0);                      /* fork */
    if (pid == 0) sc(231, 7, 0, 0, 0, 0, 0);                  /* the child: exit_group(7) */
    int status = 0;
    long w = sc(61, pid, (long)&status, 0, 0, 0, 0);          /* wait4 */
    out("child exited "); num((status >> 8) & 0xff); out("\n");
    if (w != pid || (status & 0x7f) != 0 || ((status >> 8) & 0xff) != 7) out("BAD wait4\n");
    out("done\n");
    sc(231, 42, 0, 0, 0, 0, 0);
}
__asm__(".text\n.globl _start\n_start:\n  xor %ebp, %ebp\n  mov %rsp, %rdi\n  and $-16, %rsp\n  call _start_c\n  hlt\n");
