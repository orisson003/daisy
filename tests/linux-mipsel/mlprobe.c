/* A small mipsel (o32) Linux program with no C library: what DAISY's mipsel route must carry (tools/glift/mips64.py in
   window mode, linux/lm32_rt.c on the 32-bit layer). Built with clang --target=mipsel-linux-gnu -march=mips32r2 -mfpxx
   -nostdlib -static (tests/linux-mipsel/build.sh). Every check prints "ok <name>" or "BAD <name> <got> <want>"; the
   wanted values are the MIPS32 release 2 specification's and the o32 ABI's, worked out by hand. The proof compares the
   output with mlprobe.expect and wants exit status 7. */
#include <stdarg.h>
#include <stdint.h>

static long sysc(long n, long a, long b, long c, long d, long *err) {
    register long v0 __asm__("$2") = n, a0 __asm__("$4") = a, a1 __asm__("$5") = b, a2 __asm__("$6") = c, a3 __asm__("$7") = d;
    __asm__ volatile("syscall" : "+r"(v0), "+r"(a3) : "r"(a0), "r"(a1), "r"(a2)
                     : "memory", "$1", "$3", "$8", "$9", "$10", "$11", "$12", "$13", "$14", "$15", "$24", "$25", "hi", "lo");
    if (err) *err = a3;
    return v0;
}
/* six arguments: the fifth and sixth on the stack at sp + 16 and sp + 20 (o32) */
static long sysc6(long n, long a, long b, long c, long d, long e, long f) {
    register long v0 __asm__("$2") = n, a0 __asm__("$4") = a, a1 __asm__("$5") = b, a2 __asm__("$6") = c, a3 __asm__("$7") = d;
    __asm__ volatile("addiu $sp, $sp, -32\n\tsw %6, 16($sp)\n\tsw %7, 20($sp)\n\tsyscall\n\taddiu $sp, $sp, 32"
                     : "+r"(v0), "+r"(a3) : "r"(a0), "r"(a1), "r"(a2), "r"(e), "r"(f)
                     : "memory", "$1", "$3", "$8", "$9", "$10", "$11", "$12", "$13", "$14", "$15", "$24", "$25", "hi", "lo");
    return a3 ? -v0 : v0;
}
void *memset(void *d, int c, unsigned n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }   /* what clang calls for = {0} */
static void out(const char *s) { long n = 0; while (s[n]) n++; sysc(4004, 1, (long)s, n, 0, 0); }
static void hex(uint32_t v) { char b[11]; b[0] = '0'; b[1] = 'x'; for (int k = 0; k < 8; k++) b[2 + k] = "0123456789abcdef"[(v >> (28 - 4 * k)) & 15]; b[10] = 0; out(b); }
static int bad;
static void check(const char *what, uint32_t got, uint32_t want) {
    if (got == want) { out("ok "); out(what); out("\n"); return; }
    bad++; out("BAD "); out(what); out(" "); hex(got); out(" "); hex(want); out("\n");
}
__attribute__((noinline)) static long fib(long n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
__attribute__((noinline)) static long vsum(int n, ...) {
    va_list ap; va_start(ap, n); long s = 0;
    for (int i = 0; i < n; i++) s += va_arg(ap, long);
    va_end(ap); return s;
}
__attribute__((noinline)) static double dsum(int n, ...) {
    va_list ap; va_start(ap, n); double s = 0;
    for (int i = 0; i < n; i++) s += va_arg(ap, double);
    va_end(ap); return s;
}
static long sq(long x) { return x * x; }
static long cube(long x) { return x * x * x; }
static long neg(long x) { return -x; }
static long (*const table[])(long) = {sq, cube, neg};
static long (*volatile pick)(long) = cube;
__attribute__((noinline)) static long sw(int k) {
    switch (k) { case 0: return 11; case 1: return 22; case 2: return 33; case 3: return 44; case 4: return 55;
                 case 5: return 66; case 6: return 77; case 7: return 88; default: return -1; }
}
static uint32_t crc32(const char *s) {
    uint32_t c = 0xffffffff;
    for (; *s; s++) { c ^= (uint8_t)*s; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320u & -(c & 1)); }
    return ~c;
}
static uint64_t bd(double d) { union { double d; uint64_t u; } x = {d}; return x.u; }
static volatile int usr1;
static void on_usr1(int s) { usr1 += s; }
static volatile int counter;
struct __attribute__((packed)) unal { char c; uint32_t w; uint64_t d; };

void __start(void) {
    check("fib", fib(25), 75025);
    check("varargs", vsum(5, 1L, 2L, 3L, 4L, 5L), 15);
    check("varargs-double", (uint32_t)dsum(3, 1.5, 2.25, 4.0), 7);
    check("table", table[0](7) + table[1](3) + table[2](5) + pick(2), 49 + 27 - 5 + 8);
    long s = 0; for (int k = 0; k < 9; k++) s += sw(k);
    check("switch", s, 11 + 22 + 33 + 44 + 55 + 66 + 77 + 88 - 1);
    check("crc32", crc32("123456789"), 0xcbf43926);
    uint32_t r, h, l;
    __asm__ volatile("multu %2, %3\n\tmfhi %0\n\tmflo %1" : "=r"(h), "=r"(l) : "r"(0xffffffffu), "r"(2u) : "hi", "lo");
    check("multu", h * 16 + (l == 0xfffffffeu), 17);
    __asm__ volatile("mult %2, %3\n\tmfhi %0\n\tmflo %1" : "=r"(h), "=r"(l) : "r"(-3), "r"(0x40000000) : "hi", "lo");
    check("mult", h ^ l, 0xffffffffu ^ 0x40000000u);
    __asm__ volatile("mtlo $0\n\tmthi $0\n\tmaddu %2, %3\n\tmfhi %0\n\tmflo %1" : "=r"(h), "=r"(l) : "r"(0x10000u), "r"(0x10000u) : "hi", "lo");
    check("maddu", h * 2 + l, 2);
    __asm__ volatile("ext %0, %1, 4, 8" : "=r"(r) : "r"(0x12345678u)); check("ext", r, 0x67);
    r = 0xffffffffu; __asm__ volatile("ins %0, %1, 8, 16" : "+r"(r) : "r"(0u)); check("ins", r, 0xff0000ffu);
    __asm__ volatile("wsbh %0, %1" : "=r"(r) : "r"(0x11223344u)); check("wsbh", r, 0x22114433);
    __asm__ volatile("rotr %0, %1, 4" : "=r"(r) : "r"(0x1u)); check("rotr", r, 0x10000000);
    __asm__ volatile("clz %0, %1" : "=r"(r) : "r"(1u)); check("clz", r, 31);
    __asm__ volatile("clo %0, %1" : "=r"(r) : "r"(0xf0000000u)); check("clo", r, 4);
    __asm__ volatile("seb %0, %1" : "=r"(r) : "r"(0x80u)); check("seb", r, 0xffffff80u);
    __asm__ volatile("seh %0, %1" : "=r"(r) : "r"(0x8000u)); check("seh", r, 0xffff8000u);
    __asm__ volatile("sltu %0, %1, %2" : "=r"(r) : "r"(0x7fffffffu), "r"(0x80000000u)); check("sltu-high", r, 1);
    /* the branch's delay slot runs before the branch lands; a likely branch's only when taken */
    __asm__ volatile(".set noreorder\n\tli %0, 1\n\tbeq $0, $0, 1f\n\taddiu %0, %0, 10\n\taddiu %0, %0, 100\n1:\n\t.set reorder" : "=&r"(r));
    check("delay-slot", r, 11);
    __asm__ volatile(".set noreorder\n\tli %0, 1\n\tbeql %0, $0, 1f\n\taddiu %0, %0, 10\n\taddiu %0, %0, 100\n1:\n\t.set reorder" : "=&r"(r));
    check("likely-not-taken", r, 101);
    static struct unal u = {1, 0xaabbccdd, 0x1122334455667788ull};
    volatile struct unal *up = &u;
    check("unaligned-load", up->w, 0xaabbccdd);
    up->w = 0x01020304; check("unaligned-store", up->w + up->c, 0x01020304 + 1);
    int old = __atomic_fetch_add(&counter, 5, __ATOMIC_SEQ_CST);
    int exp = 5; int okc = __atomic_compare_exchange_n(&counter, &exp, 9, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    int sw_ = __atomic_exchange_n(&counter, 2, __ATOMIC_SEQ_CST);
    check("ll-sc", (uint32_t)(old * 100 + okc * 10 + sw_ + counter), 0 + 10 + 9 + 2);
    /* the FPU (64-bit registers, FPXX code): the legacy NaN, an invalid conversion, unfused madd, FCC branches */
    volatile double one = 1.0, pz = 0.0, inf = 1.0 / pz;
    uint64_t nan = bd(inf - inf); check("default-nan", (uint32_t)(nan >> 32) ^ (uint32_t)nan, 0x7ff7ffffu ^ 0xffffffffu);
    float fr; __asm__ volatile("trunc.w.d %0, %1" : "=f"(fr) : "f"(-inf)); union { float f; uint32_t u; } fu = {fr};
    check("trunc-invalid", fu.u, 0x7fffffff);
    double dr; volatile double a = 1.0 + 0x1p-30, b = 1.0 - 0x1p-30, cc = -1.0;
    __asm__ volatile("madd.d %0, %1, %2, %3" : "=f"(dr) : "f"(cc), "f"(a), "f"(b)); check("madd-unfused", (uint32_t)(bd(dr) >> 32), 0);
    __asm__ volatile("c.lt.d %1, %2\n\tli %0, 0\n\tbc1f 1f\n\tnop\n\tli %0, 1\n1:" : "=&r"(r) : "f"(1.0), "f"(2.0)); check("c.lt-bc1t", r, 1);
    volatile double third = one / 3.0; check("double", (uint32_t)(bd(third * 3.0) >> 32), 0x3ff00000);
    /* the thread pointer: set_thread_area, read back with rdhwr $29 */
    sysc(4283, 0x12345678, 0, 0, 0, 0);
    __asm__ volatile(".set push\n\t.set mips32r2\n\trdhwr %0, $29\n\t.set pop" : "=r"(r)); check("rdhwr", r, 0x12345678);
    /* errors: v0 the MIPS errno, a3 set */
    long e = 0; long v = sysc(4288, -100, (long)"/no/such/file/here", 0, 0, &e);
    check("syscall-error", (uint32_t)(v * 10 + e), 21);
    e = 0; v = sysc(4194, 200, 0, 0, 16, &e);                            /* rt_sigaction(200): EINVAL 22 */
    check("errno-einval", (uint32_t)(v * 10 + e), 221);
    e = 0; v = sysc(4019, 99, 0, 0, 0, &e);                              /* lseek on no file: EBADF 9 */
    check("errno-ebadf", (uint32_t)(v * 10 + e), 91);
    /* pipe: both descriptors in v0 and v1 */
    { register long v0 __asm__("$2") = 4042; register long v1 __asm__("$3"); register long a3 __asm__("$7");
      __asm__ volatile("syscall" : "+r"(v0), "=r"(v1), "=r"(a3) : : "memory", "$1", "$4", "$5", "$6", "$8", "$9", "$10", "$11",
                       "$12", "$13", "$14", "$15", "$24", "$25", "hi", "lo");
      char x = 'q', y = 0;
      sysc(4004, v1, (long)&x, 1, 0, 0); sysc(4003, v0, (long)&y, 1, 0, 0);
      check("pipe-v0-v1", (uint32_t)(a3 * 1000 + (v1 > v0) * 100 + (y == 'q')), 101); }
    /* mmap2 with its fifth and sixth arguments on the stack */
    long p = sysc6(4210, 0, 65536, 3, 0x802, -1, 0);                     /* PROT_READ|WRITE, MAP_PRIVATE|MAP_ANONYMOUS (MIPS 0x800) */
    int okp = (uint32_t)p >= 0x10000 && (uint32_t)p < 0xfffff000u;       /* an address, not -errno (it may be above 2 GB) */
    if (okp) ((volatile char *)p)[65535] = 7;
    check("mmap2-stack-args", (uint32_t)(okp && ((volatile char *)p)[65535] == 7), 1);
    /* fstat64 of a pipe: o32's struct stat64 (st_mode at 24) */
    uint32_t st[26] = {0};
    sysc(4215, 0, (long)st, 0, 0, 0);
    check("fstat64-mode-at-24", st[6] != 0 && st[6] < 0x10000, 1);
    /* a signal to itself: SIGUSR1 is 16 on MIPS; o32 sigaction is {flags, handler, mask[4]} */
    uint32_t act[6] = {0, (uint32_t)(uintptr_t)on_usr1, 0, 0, 0, 0};
    sysc(4194, 16, (long)act, 0, 16, 0);                                 /* rt_sigaction(SIGUSR1) */
    sysc(4037, sysc(4020, 0, 0, 0, 0, 0), 16, 0, 0, 0);                  /* kill(getpid(), SIGUSR1) */
    check("signal", usr1, 16);
    uint32_t oact[6] = {1, 1, 1, 1, 1, 1};
    sysc(4194, 16, 0, (long)oact, 16, 0);
    check("sigaction-old", oact[1] == (uint32_t)(uintptr_t)on_usr1 && oact[0] == 0, 1);
    /* the signal mask: SIG_BLOCK is 1 on MIPS, and SIGUSR1's bit is 15 */
    uint32_t set[4] = {1u << 15, 0, 0, 0}, old4[4] = {9, 9, 9, 9};
    sysc(4195, 1, (long)set, 0, 16, 0);
    sysc(4195, 3, 0, (long)old4, 16, 0);
    check("sigmask-mips-bits", old4[0] == (1u << 15) && old4[2] == 0, 1);
    out(bad ? "probe: FAILED\n" : "probe: done\n");
    sysc(4246, bad ? 1 : 7, 0, 0, 0, 0);                                  /* exit_group */
    for (;;) {}
}
