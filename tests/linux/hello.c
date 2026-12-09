/* A static x86-64 Linux program with no C library: only system calls. tools/elf2mac.py's first end-to-end case.
   Built here two ways (tests/linux/build.sh): fixed-address (ET_EXEC, -fno-pic: absolute addresses in its code and
   data) and static-pie (ET_DYN: R_X86_64_RELATIVE relocations). Each run prints the same lines on Linux and as a
   Mac program; the last line and the exit status (42) are what the check compares. */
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
static int has(const char *s, const char *w) {
    for (; *s; s++) { const char *a = s, *b = w; while (*b && *a == *b) a++, b++; if (!*b) return 1; }
    return 0;
}

/* a pointer table in data: moved by relocations (static-pie) or by the image scan (fixed-address) */
static const char *const names[] = {"zero", "one", "two", "three", "four"};
static volatile int sel[] = {3, 1, 4, 1, 5, 2, 6, 0};

/* enough cases for a jump table */
static __attribute__((noinline)) int pick(int k) {
    switch (k) {
    case 0: return 11; case 1: return 23; case 2: return 37; case 3: return 41;
    case 4: return 53; case 5: return 67; case 6: return 71; case 7: return 89;
    default: return -1;
    }
}

static u64 tls_block[4] = {0, 0x1234abcd, 0, 0};

void start_c(long *sp) {
    long argc = sp[0]; char **argv = (char **)(sp + 1); char **envp = argv + argc + 1;
    out("hello from Linux x86-64\n");
    out("argc "); num(argc); out(argc > 1 ? " argv1 " : ""); out(argc > 1 ? argv[1] : ""); out("\n");

    long s = 0;
    for (int k = 0; k < 8; k++) s += pick(sel[k]);
    out("names "); out(names[sel[0]]); out(" "); out(names[sel[2]]); out(" jump "); num(s); out("\n");

    /* brk grows, the new memory is usable */
    long b0 = sc(12, 0, 0, 0, 0, 0, 0), b1 = sc(12, b0 + 65536, 0, 0, 0, 0, 0);
    char *heap = (char *)b0; heap[0] = 'h'; heap[65535] = 'z';
    out("brk "); num(b1 - b0); out(heap[0] == 'h' && heap[65535] == 'z' ? " ok\n" : " BAD\n");

    /* anonymous mmap: MAP_PRIVATE|MAP_ANONYMOUS = 0x22 on Linux (0x1002 on macOS) */
    long m = sc(9, 0, 1 << 20, 3, 0x22, -1, 0);
    long *mp = (long *)m; mp[1000] = 77;
    out("mmap "); out(m > 0 && mp[1000] == 77 && mp[0] == 0 ? "ok" : "BAD"); out(" munmap "); num(sc(11, m, 1 << 20, 0, 0, 0, 0)); out("\n");

    /* the thread pointer: fs: reads through arch_prctl(ARCH_SET_FS) */
    sc(158, 0x1002, (long)tls_block, 0, 0, 0, 0);
    u64 v; __asm__ volatile("movq %%fs:8, %0" : "=r"(v));
    out("fs "); out(v == 0x1234abcd ? "ok\n" : "BAD\n");

    char u[6 * 65]; sc(63, (long)u, 0, 0, 0, 0, 0);
    out("uname "); out(u); out(" "); out(u + 4 * 65); out("\n");

    long ts[2] = {0, 0}; long r = sc(228, 1, (long)ts, 0, 0, 0, 0);
    out("clock "); out(r == 0 && (ts[0] > 0 || ts[1] > 0) ? "ok\n" : "BAD\n");

    /* SSE double arithmetic */
    volatile double h = 0; for (int k = 1; k <= 100; k++) h += 1.0 / k;
    out("harmonic100 x1000 "); num((long)(h * 1000)); out("\n");

    /* a file, through openat with Linux's AT_FDCWD (-100) and O_RDONLY */
    int fd = (int)sc(257, -100, (long)"/etc/hosts", 0, 0, 0, 0);
    char buf[16]; long n = fd >= 0 ? sc(0, fd, (long)buf, 16, 0, 0, 0) : -1;
    out("file "); out(fd >= 0 && n > 0 ? "ok" : "BAD"); out(" close "); num(sc(3, fd, 0, 0, 0, 0, 0)); out("\n");

    /* an error comes back as Linux's -errno: ENOENT = -2 */
    out("enoent "); num(sc(257, -100, (long)"/nonexistent/file", 0, 0, 0, 0)); out("\n");

    /* the XDG folders point into ~/Library on the Mac (on Linux the line reads "xdg unset" or "xdg linux") */
    const char *x = 0;
    for (char **e = envp; *e; e++) if (has(*e, "XDG_CONFIG_HOME=")) x = *e;
    out("xdg "); out(!x ? "unset" : has(x, "/Library/Application Support/") ? "library" : "linux"); out("\n");

    out("done\n");
    sc(231, 42, 0, 0, 0, 0, 0);
}

__asm__(".globl _start\n_start:\n  mov %rsp, %rdi\n  and $-16, %rsp\n  call start_c\n  hlt\n");
