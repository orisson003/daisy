/* A small mips64el (n64) Linux program with no C library: what DAISY's mips64el route must carry
   (tools/glift/mips64.py). Built with clang --target=mips64el-linux-gnuabi64 -march=mips64r2 -nostdlib -static
   (tests/linux-mips64/build.sh). Every check prints "ok <name>" or "BAD <name> <got> <want>"; the wanted values are
   the MIPS64 release 2 specification's, worked out by hand. The proof compares the output with mpprobe.expect and
   wants exit status 7. */
#include <stdarg.h>
#include <stdint.h>

static long sysc(long n, long a, long b, long c, long d, long *err) {
    register long v0 __asm__("$2") = n, a0 __asm__("$4") = a, a1 __asm__("$5") = b, a2 __asm__("$6") = c, a3 __asm__("$7") = d;
    __asm__ volatile("syscall" : "+r"(v0), "+r"(a3) : "r"(a0), "r"(a1), "r"(a2)
                     : "memory", "$1", "$3", "$8", "$9", "$10", "$11", "$12", "$13", "$14", "$15", "$24", "$25", "hi", "lo");
    if (err) *err = a3;
    return v0;
}
static void out(const char *s) { long n = 0; while (s[n]) n++; sysc(5001, 1, (long)s, n, 0, 0); }
static void hex(uint64_t v) { char b[19]; b[0] = '0'; b[1] = 'x'; for (int k = 0; k < 16; k++) b[2 + k] = "0123456789abcdef"[(v >> (60 - 4 * k)) & 15]; b[18] = 0; out(b); }
static int bad;
static void check(const char *what, uint64_t got, uint64_t want) {
    if (got == want) { out("ok "); out(what); out("\n"); return; }
    bad++; out("BAD "); out(what); out(" "); hex(got); out(" "); hex(want); out("\n");
}
__attribute__((noinline)) static long fib(long n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
__attribute__((noinline)) static long vsum(int n, ...) {
    va_list ap; va_start(ap, n); long s = 0;
    for (int i = 0; i < n; i++) s += va_arg(ap, long);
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
static volatile long counter;
struct __attribute__((packed)) unal { char c; uint32_t w; uint64_t d; };

void __start(void) {
    check("fib", fib(30), 832040);
    check("varargs", vsum(5, 1L, 2L, 3L, 4L, 5L), 15);
    check("table", table[0](7) + table[1](3) + table[2](5) + pick(2), 49 + 27 - 5 + 8);
    long s = 0; for (int k = 0; k < 9; k++) s += sw(k);
    check("switch", s, 11 + 22 + 33 + 44 + 55 + 66 + 77 + 88 - 1);
    check("crc32", crc32("123456789"), 0xcbf43926);
    uint64_t r, h, l;
    /* HI/LO, 32-bit results sign-extended, release 2's bit fields and byte swaps */
    __asm__ volatile("dmultu %2, %3\n\tmfhi %0\n\tmflo %1" : "=r"(h), "=r"(l) : "r"(~0ull), "r"(2ull) : "hi", "lo");
    check("dmultu", h * 16 + (l == ~0ull - 1), 17);
    __asm__ volatile("mult %2, %3\n\tmfhi %0\n\tmflo %1" : "=r"(h), "=r"(l) : "r"(-3L), "r"(0x40000000L) : "hi", "lo");
    check("mult", h ^ l, (uint64_t)-1 ^ (uint64_t)(int64_t)(int32_t)0x40000000 ^ 0);
    __asm__ volatile("addu %0, %1, %2" : "=r"(r) : "r"(0x7fffffffL), "r"(1L)); check("addu-sext", r, 0xffffffff80000000ull);
    __asm__ volatile("dext %0, %1, 4, 8" : "=r"(r) : "r"(0x12345678ull)); check("dext", r, 0x67);
    r = 0xffffffffffffffffull; __asm__ volatile("dins %0, %1, 8, 16" : "+r"(r) : "r"(0ull)); check("dins", r, 0xffffffffff0000ffull);
    __asm__ volatile("ext %0, %1, 28, 4" : "=r"(r) : "r"(0xf0000000ull)); check("ext", r, 0xf);
    __asm__ volatile("wsbh %0, %1" : "=r"(r) : "r"(0x11223344ull)); check("wsbh", r, 0x22114433);
    __asm__ volatile("dsbh %0, %1\n\tdshd %0, %0" : "=r"(r) : "r"(0x0102030405060708ull)); check("dsbh-dshd", r, 0x0807060504030201ull);
    __asm__ volatile("rotr %0, %1, 4" : "=r"(r) : "r"(0x1ull)); check("rotr", r, 0x10000000);
    __asm__ volatile("drotr32 %0, %1, 0" : "=r"(r) : "r"(0x1ull)); check("drotr32", r, 0x100000000ull);
    __asm__ volatile("dclz %0, %1" : "=r"(r) : "r"(1ull)); check("dclz", r, 63);
    __asm__ volatile("clo %0, %1" : "=r"(r) : "r"(0xf0000000ull)); check("clo", r, 4);
    __asm__ volatile("seb %0, %1" : "=r"(r) : "r"(0x80ull)); check("seb", r, (uint64_t)-128);
    /* the branch's delay slot runs before the branch lands, taken or not; a likely branch's only when taken */
    __asm__ volatile(".set noreorder\n\tli %0, 1\n\tbeq $0, $0, 1f\n\taddiu %0, %0, 10\n\taddiu %0, %0, 100\n1:\n\t.set reorder" : "=&r"(r));
    check("delay-slot", r, 11);
    __asm__ volatile(".set noreorder\n\tli %0, 1\n\tbeql %0, $0, 1f\n\taddiu %0, %0, 10\n\taddiu %0, %0, 100\n1:\n\t.set reorder" : "=&r"(r));
    check("likely-not-taken", r, 101);
    /* unaligned words through lwl/lwr and the stores */
    static struct unal u = {1, 0xaabbccdd, 0x1122334455667788ull};
    volatile struct unal *up = &u;
    check("unaligned-load", up->w ^ up->d, 0xaabbccdd ^ 0x1122334455667788ull);
    up->w = 0x01020304; up->d = 0x0a0b0c0d0e0f1011ull;
    check("unaligned-store", up->w + up->d + up->c, 0x01020304 + 0x0a0b0c0d0e0f1011ull + 1);
    /* ll/sc and lld/scd */
    long old = __atomic_fetch_add(&counter, 5, __ATOMIC_SEQ_CST);
    long exp = 5; int okc = __atomic_compare_exchange_n(&counter, &exp, 9, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    long sw_ = __atomic_exchange_n(&counter, 2, __ATOMIC_SEQ_CST);
    check("atomics", (uint64_t)(old * 100 + okc * 10 + sw_ + counter), 0 + 10 + 9 + 2);
    int32_t w32 = 7; int32_t o32 = __atomic_fetch_or(&w32, 8, __ATOMIC_SEQ_CST); check("ll-sc.w", (uint64_t)(o32 * 100 + w32), 715);
    /* the FPU: legacy NaN, invalid conversion, unfused madd, a compare into FCC and bc1t */
    volatile double one = 1.0, pz = 0.0, inf = 1.0 / pz;
    check("default-nan", bd(inf - inf), 0x7ff7ffffffffffffull);
    double fr; __asm__ volatile("trunc.w.d %0, %1" : "=f"(fr) : "f"(-inf)); check("trunc-invalid", bd(fr) & 0xffffffff, 0x7fffffff);
    __asm__ volatile("trunc.l.d %0, %1" : "=f"(fr) : "f"(-2.75)); check("trunc.l", bd(fr), (uint64_t)-2);
    volatile double a = 1.0 + 0x1p-30, b = 1.0 - 0x1p-30, cc = -1.0;
    __asm__ volatile("madd.d %0, %1, %2, %3" : "=f"(fr) : "f"(cc), "f"(a), "f"(b)); check("madd-unfused", bd(fr), bd(0.0));
    __asm__ volatile("c.lt.d %1, %2\n\tli %0, 0\n\tbc1f 1f\n\tnop\n\tli %0, 1\n1:" : "=&r"(r) : "f"(1.0), "f"(2.0)); check("c.lt-bc1t", r, 1);
    __asm__ volatile("c.un.d %1, %2\n\tli %0, 0\n\tbc1t 1f\n\tnop\n\tli %0, 1\n1:" : "=&r"(r) : "f"(1.0), "f"(2.0)); check("c.un-bc1f", r, 1);
    volatile double third = one / 3.0; check("double", bd(third * 3.0), bd(1.0));
    /* the thread pointer: set_thread_area, read back with rdhwr $29 */
    sysc(5242, 0x12345678, 0, 0, 0, 0);
    __asm__ volatile(".set push\n\t.set mips32r2\n\trdhwr %0, $29\n\t.set pop" : "=r"(r)); check("rdhwr", r, 0x12345678);
    /* a system call's error: v0 the MIPS errno, a3 set */
    long e = 0; long v = sysc(5247, -100, (long)"/no/such/file/here", 0, 0, &e);
    check("syscall-error", (uint64_t)(v * 10 + e), 21);
    e = 0; v = sysc(5013, 99, 0, 0, 16, &e);                             /* rt_sigaction(99): EINVAL 22 */
    check("errno-einval", (uint64_t)(v * 10 + e), 221);
    /* a signal to itself: SIGUSR1 is 16 on MIPS */
    uint64_t act[4] = {0, (uint64_t)(uintptr_t)on_usr1, 0, 0};
    sysc(5013, 16, (long)act, 0, 16, 0);                                  /* rt_sigaction(SIGUSR1) */
    sysc(5060, sysc(5038, 0, 0, 0, 0, 0), 16, 0, 0, 0);                   /* kill(getpid(), SIGUSR1) */
    check("signal", usr1, 16);
    out(bad ? "probe: FAILED\n" : "probe: done\n");
    sysc(5205, bad ? 1 : 7, 0, 0, 0, 0);                                  /* exit_group */
    for (;;) {}
}
