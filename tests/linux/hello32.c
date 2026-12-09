/* A static i386 Linux program with no C library: only int 0x80 system calls. The i386 route's first end-to-end case
   (tools/elf2mac.py build32, linux/lx32_*.c). Built two ways (tests/linux/build.sh): fixed-address (ET_EXEC at
   0x08048000-ish, absolute addresses in its code and data, an absolute jump table) and static-pie (ET_DYN with
   R_386_RELATIVE relocations it applies itself, a GOT-relative jump table). Each run prints the same lines on Linux
   and as a Mac program; the last line and the exit status (42) are what the check compares. */
typedef unsigned int u32;
typedef unsigned long long u64;

static long sc(long n, long a, long b, long c, long d, long e) {
    long r;
    /* ebx is the PIC register in a static-pie: saved around the call instead of named as an input */
    __asm__ volatile("push %%ebx\n mov %2, %%ebx\n int $0x80\n pop %%ebx"
                     : "=a"(r) : "a"(n), "r"(a), "c"(b), "d"(c), "S"(d), "D"(e) : "memory");
    return r;
}
/* six arguments: ebp is the sixth (mmap2's page offset). The numbers ride in memory addressed by eax, loaded last */
static long sc6(long n, long a, long b, long c, long d, long e, long f) {
    long v[3] = {n, a, f}, r;
    __asm__ volatile("push %%ebx\n push %%ebp\n mov 4(%%eax), %%ebx\n mov 8(%%eax), %%ebp\n mov 0(%%eax), %%eax\n int $0x80\n pop %%ebp\n pop %%ebx"
                     : "=a"(r) : "a"(v), "c"(b), "d"(c), "S"(d), "D"(e) : "memory");
    return r;
}
static u32 len(const char *s) { u32 n = 0; while (s[n]) n++; return n; }
static void out(const char *s) { sc(4, 1, (long)s, (long)len(s), 0, 0); }
static void num(long v) {
    char b[16]; int k = 15; b[k] = 0; int neg = v < 0; unsigned long u = neg ? -(unsigned long)v : (unsigned long)v;
    do { b[--k] = (char)('0' + u % 10); u /= 10; } while (u);
    if (neg) b[--k] = '-';
    out(b + k);
}
static int has(const char *s, const char *w) {
    for (; *s; s++) { const char *a = s, *b = w; while (*b && *a == *b) a++, b++; if (!*b) return 1; }
    return 0;
}

static const char *const names[] = {"zero", "one", "two", "three", "four"};
static volatile int sel[] = {3, 1, 4, 1, 5, 2, 6, 0};

/* enough cases for a jump table (absolute in the fixed-address build, GOT-relative in the static-pie one) */
static __attribute__((noinline)) int pick(int k) {
    switch (k) {
    case 0: return 11; case 1: return 23; case 2: return 37; case 3: return 41;
    case 4: return 53; case 5: return 67; case 6: return 71; case 7: return 89;
    default: return -1;
    }
}

static u32 tls_block[4] = {0, 0x1234abcd, 0, 0};

void start_c(long *sp) {
    long argc = sp[0]; char **argv = (char **)(sp + 1); char **envp = argv + argc + 1;
    out("hello from Linux i386\n");
    out("argc "); num(argc); out(argc > 1 ? " argv1 " : ""); out(argc > 1 ? argv[1] : ""); out("\n");

    long s = 0;
    for (int k = 0; k < 8; k++) s += pick(sel[k]);
    out("names "); out(names[sel[0]]); out(" "); out(names[sel[2]]); out(" jump "); num(s); out("\n");

    /* brk grows, the new memory is usable */
    long b0 = sc(45, 0, 0, 0, 0, 0), b1 = sc(45, b0 + 65536, 0, 0, 0, 0);
    char *heap = (char *)b0; heap[0] = 'h'; heap[65535] = 'z';
    out("brk "); num(b1 - b0); out(heap[0] == 'h' && heap[65535] == 'z' ? " ok\n" : " BAD\n");

    /* mmap2: MAP_PRIVATE|MAP_ANONYMOUS, below 4 GB as every i386 address is */
    long m = sc6(192, 0, 1 << 20, 3, 0x22, -1, 0);
    long *mp = (long *)m; mp[1000] = 77;
    out("mmap2 "); out(m > 0x10000 && mp[1000] == 77 && mp[0] == 0 ? "ok" : "BAD"); out(" munmap "); num(sc(91, m, 1 << 20, 0, 0, 0)); out("\n");

    /* the thread pointer: set_thread_area gives a GDT entry, %gs takes its selector, gs: reads through it */
    u32 ud[4] = {0xffffffffu, (u32)tls_block, 0xfffff, 0x51};
    long ta = sc(243, (long)ud, 0, 0, 0, 0);
    u32 sel_ = ud[0] * 8 + 3; __asm__ volatile("movw %w0, %%gs" :: "r"(sel_));
    u32 v; __asm__ volatile("movl %%gs:4, %0" : "=r"(v));
    u32 gsr; __asm__ volatile("movl %%gs, %0" : "=r"(gsr));
    out("gs "); out(ta == 0 && ud[0] != 0xffffffffu && v == 0x1234abcd && (gsr & 0xffff) == sel_ ? "ok\n" : "BAD\n");

    char u[6 * 65]; sc(122, (long)u, 0, 0, 0, 0);
    out("uname "); out(u); out(" "); out(u + 4 * 65); out("\n");

    /* clock_gettime64: a 64-bit timespec */
    u64 ts[2] = {0, 0}; long r = sc(403, 1, (long)ts, 0, 0, 0);
    out("clock64 "); out(r == 0 && (ts[0] > 0 || ts[1] > 0) ? "ok\n" : "BAD\n");

    /* x87 and SSE arithmetic (i386 code uses both) */
    volatile double h = 0; for (int k = 1; k <= 100; k++) h += 1.0 / k;
    out("harmonic100 x1000 "); num((long)(h * 1000)); out("\n");

    /* a file: openat with AT_FDCWD (-100), fstat64's size, _llseek to the end, read */
    int fd = (int)sc(295, -100, (long)"/etc/hosts", 0x8000, 0, 0);   /* O_LARGEFILE, as i386 glibc always sets */
    unsigned char st[96]; long fr = sc(197, fd, (long)st, 0, 0, 0);
    long long sz; __builtin_memcpy(&sz, st + 44, 8);
    long long pos = -1; long lr = sc(140, fd, 0, 0, (long)&pos, 2); long long end = pos;
    sc(140, fd, 0, 0, (long)&pos, 0);
    char buf[16]; long n = fd >= 0 ? sc(3, fd, (long)buf, 16, 0, 0) : -1;
    out("file "); out(fd >= 0 && fr == 0 && lr == 0 && end == sz && pos == 0 && sz > 0 && n > 0 ? "ok" : "BAD"); out(" close "); num(sc(6, fd, 0, 0, 0, 0)); out("\n");

    /* an error comes back as Linux's -errno: ENOENT = -2 */
    out("enoent "); num(sc(295, -100, (long)"/nonexistent/file", 0, 0, 0)); out("\n");

    const char *x = 0;
    for (char **e = envp; *e; e++) if (has(*e, "XDG_CONFIG_HOME=")) x = *e;
    out("xdg "); out(!x ? "unset" : has(x, "/Library/Application Support/") ? "library" : "linux"); out("\n");

    out("done\n");
    sc(252, 42, 0, 0, 0, 0);
}

__asm__(".globl _start\n_start:\n  mov %esp, %eax\n  and $-16, %esp\n  sub $12, %esp\n  push %eax\n  call start_c\n  hlt\n");
