/* A small riscv64 Linux program with no C library: what DAISY's riscv64 route must carry (tools/glift/rv64.py).
   Built with clang --target=riscv64-linux-gnu -march=rv64gc_zba_zbb_zbs_zicond -nostdlib -static
   (tests/linux-rv64/build.sh). Every check prints "ok <name>" or "BAD <name> <got> <want>"; the wanted values are
   the RISC-V specification's, worked out by hand (not read back from any implementation). The proof compares the
   output with rvprobe.expect and wants exit status 7. */
#include <stdarg.h>
#include <stdint.h>

static long sys3(long n, long a, long b, long c) {
    register long a7 __asm__("a7") = n, a0 __asm__("a0") = a, a1 __asm__("a1") = b, a2 __asm__("a2") = c;
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a7), "r"(a1), "r"(a2) : "memory");
    return a0;
}
static long sys4(long n, long a, long b, long c, long d) {
    register long a7 __asm__("a7") = n, a0 __asm__("a0") = a, a1 __asm__("a1") = b, a2 __asm__("a2") = c, a3 __asm__("a3") = d;
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a7), "r"(a1), "r"(a2), "r"(a3) : "memory");
    return a0;
}
static void out(const char *s) { long n = 0; while (s[n]) n++; sys3(64, 1, (long)s, n); }
static void hex(uint64_t v) { char b[19]; b[0] = '0'; b[1] = 'x'; for (int k = 0; k < 16; k++) b[2 + k] = "0123456789abcdef"[(v >> (60 - 4 * k)) & 15]; b[18] = 0; out(b); }
static int bad;
static void check(const char *what, uint64_t got, uint64_t want) {
    if (got == want) { out("ok "); out(what); out("\n"); return; }
    bad++; out("BAD "); out(what); out(" "); hex(got); out(" "); hex(want); out("\n");
}
#define R1(insn, a) ({ uint64_t r_; __asm__ volatile(insn " %0, %1" : "=r"(r_) : "r"((uint64_t)(a))); r_; })
#define R2(insn, a, b) ({ uint64_t r_; __asm__ volatile(insn " %0, %1, %2" : "=r"(r_) : "r"((uint64_t)(a)), "r"((uint64_t)(b))); r_; })
#define RI(insn, a, i) ({ uint64_t r_; __asm__ volatile(insn " %0, %1, " #i : "=r"(r_) : "r"((uint64_t)(a))); r_; })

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
static double fd(uint64_t b) { union { uint64_t u; double d; } x = {b}; return x.d; }
static uint64_t bd(double d) { union { double d; uint64_t u; } x = {d}; return x.u; }
static volatile int usr1;
static void on_usr1(int s) { usr1 += s; }
static volatile long counter;

void _start(void) {
    /* control flow, data pointers, calls */
    check("fib", fib(30), 832040);
    check("varargs", vsum(5, 1L, 2L, 3L, 4L, 5L), 15);
    check("table", table[0](7) + table[1](3) + table[2](5) + pick(2), 49 + 27 - 5 + 8);
    long s = 0; for (int k = 0; k < 9; k++) s += sw(k);
    check("switch", s, 11 + 22 + 33 + 44 + 55 + 66 + 77 + 88 - 1);
    check("crc32", crc32("123456789"), 0xcbf43926);
    /* M: division as RISC-V defines it (never a trap) */
    volatile long z = 0, m1 = -1, mn = INT64_MIN, x = 1234567;
    check("div-by-0", (uint64_t)R2("div", x, z), (uint64_t)-1);
    check("rem-by-0", (uint64_t)R2("rem", x, z), 1234567);
    check("divu-by-0", R2("divu", x, z), ~0ull);
    check("div-overflow", (uint64_t)R2("div", mn, m1), (uint64_t)INT64_MIN);
    check("rem-overflow", R2("rem", mn, m1), 0);
    check("divw-by-0", R2("divw", x, z), ~0ull);
    check("mulh", R2("mulh", -3L, 1L << 62), (uint64_t)-1);
    check("mulhu", R2("mulhu", ~0ull, ~0ull), 0xfffffffffffffffeull);
    check("mulhsu", R2("mulhsu", -1L, 2L), (uint64_t)-1);
    check("addw", R2("addw", 0x7fffffffL, 1L), 0xffffffff80000000ull);
    check("sraw", R2("sraw", 0x80000000L, 4L), 0xfffffffff8000000ull);
    /* Zba, Zbb, Zbs, Zicond */
    check("sh2add", R2("sh2add", 3, 4), 16);
    check("add.uw", R2("add.uw", 0xffffffff80000000ull, 1), 0x80000001);
    check("slli.uw", RI("slli.uw", 0xffffffff00000001ull, 4), 0x10);
    check("clz", R1("clz", 1), 63);
    check("ctzw", R1("ctzw", 0x100000000ull), 32);
    check("cpop", R1("cpop", 0xff00ff), 16);
    check("orc.b", R1("orc.b", 0x0001000000020000ull), 0x00ff000000ff0000ull);
    check("rev8", R1("rev8", 0x0102030405060708ull), 0x0807060504030201ull);
    check("rori", RI("rori", 1, 1), 0x8000000000000000ull);
    check("rolw", R2("rolw", 0x80000001ull, 1), 3);
    check("andn", R2("andn", 0xff, 0x0f), 0xf0);
    check("min", R2("min", -5L, 3L), (uint64_t)-5);
    check("maxu", R2("maxu", -5L, 3L), (uint64_t)-5);
    check("sext.b", R1("sext.b", 0x80), (uint64_t)-128);
    check("zext.h", R1("zext.h", 0x12345678), 0x5678);
    check("bset", R2("bset", 0, 69), 32);
    check("bext", R2("bext", 0x10, 4), 1);
    check("binvi", RI("binvi", 1, 0), 0);
    check("czero.eqz", R2("czero.eqz", 5, 0), 0);
    check("czero.nez", R2("czero.nez", 5, 0), 5);
    /* A: atomics and lr/sc */
    long old = __atomic_fetch_add(&counter, 5, __ATOMIC_SEQ_CST);
    long exp = 5; int okc = __atomic_compare_exchange_n(&counter, &exp, 9, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    long sw_ = __atomic_exchange_n(&counter, 2, __ATOMIC_SEQ_CST);
    check("atomics", (uint64_t)(old * 100 + okc * 10 + sw_ + counter), 0 + 10 + 9 + 2);
    int32_t w32 = 7; int32_t o32 = __atomic_fetch_or(&w32, 8, __ATOMIC_SEQ_CST);
    check("amoor.w", (uint64_t)(o32 * 100 + w32), 715);
    /* F and D: RISC-V's NaN, saturation and min/max rules */
    volatile double inf = fd(0x7ff0000000000000ull), nan = fd(0x7ff8000000000001ull), one = 1.0, pz = 0.0, mz = -0.0;
    check("canonical-nan", bd(inf + -inf), 0x7ff8000000000000ull);
    check("nan-payload-dropped", bd(nan * one), 0x7ff8000000000000ull);
    uint64_t r;
    __asm__ volatile("fcvt.w.d %0, %1, rtz" : "=r"(r) : "f"(nan)); check("fcvt.w.d-nan", r, 0x7fffffff);
    __asm__ volatile("fcvt.wu.d %0, %1, rtz" : "=r"(r) : "f"(-one)); check("fcvt.wu.d-neg", r, 0);
    __asm__ volatile("fcvt.l.d %0, %1, rtz" : "=r"(r) : "f"(inf)); check("fcvt.l.d-inf", r, 0x7fffffffffffffffull);
    __asm__ volatile("fcvt.w.d %0, %1, rup" : "=r"(r) : "f"(2.25)); check("fcvt-rup", r, 3);
    __asm__ volatile("fcvt.w.d %0, %1, rne" : "=r"(r) : "f"(2.5)); check("fcvt-rne-tie", r, 2);
    double d;
    __asm__ volatile("fmin.d %0, %1, %2" : "=f"(d) : "f"(pz), "f"(mz)); check("fmin-zero", bd(d), 0x8000000000000000ull);
    __asm__ volatile("fmax.d %0, %1, %2" : "=f"(d) : "f"(nan), "f"(one)); check("fmax-nan", bd(d), bd(1.0));
    __asm__ volatile("fclass.d %0, %1" : "=r"(r) : "f"(-inf)); check("fclass", r, 1);
    float f;
    __asm__ volatile("fmv.w.x %0, %1" : "=f"(f) : "r"(0x3f800000L));
    __asm__ volatile("fmv.x.d %0, %1" : "=r"(r) : "f"(f)); check("nan-box", r, 0xffffffff3f800000ull);
    __asm__ volatile("fmv.d.x %0, %1" : "=f"(f) : "r"(0x3f800000L));     /* not boxed: reads as the canonical NaN */
    __asm__ volatile("fadd.s %0, %1, %1" : "=f"(f) : "f"(f));
    __asm__ volatile("fmv.x.w %0, %1" : "=r"(r) : "f"(f)); check("unboxed-single", r, 0x7fc00000);
    __asm__ volatile("fsflags zero");
    volatile double q = one / pz; (void)q;
    __asm__ volatile("frflags %0" : "=r"(r)); check("fflags-dz", r & 8, 8);
    __asm__ volatile("fsrmi 1");                                          /* rtz */
    __asm__ volatile("fcvt.w.d %0, %1" : "=r"(r) : "f"(2.75)); check("frm-dyn", r, 2);
    __asm__ volatile("fsrmi 0");
    volatile double third = 1.0 / 3.0; check("double", bd(third * 3.0), bd(1.0));
    /* a signal to itself, delivered and returned from */
    uint64_t act[3] = {(uint64_t)(uintptr_t)on_usr1, 0, 0};
    sys4(134, 10, (long)act, 0, 8);                                       /* rt_sigaction(SIGUSR1) */
    sys3(129, sys3(172, 0, 0, 0), 10, 0);                                 /* kill(getpid(), SIGUSR1) */
    check("signal", usr1, 10);
    check("errno", (uint64_t)sys4(56, -100, (long)"/no/such/file/here", 0, 0), (uint64_t)-2);   /* openat: -ENOENT */
    /* a read-only 4 KB page (glibc's RELRO) beside data written in the same 16 KB host page: the data stays writable */
    static volatile char pg[32768] __attribute__((aligned(16384)));
    long pr = sys3(226, (long)pg, 4096, 1);                               /* mprotect(PROT_READ) */
    pg[8192] = 5;
    sys3(226, (long)pg, 4096, 3);
    check("relro-neighbour", (uint64_t)(pr * 10 + pg[8192]), 5);
    out(bad ? "probe: FAILED\n" : "probe: done\n");
    sys3(94, bad ? 1 : 7, 0, 0);                                          /* exit_group */
    for (;;) {}
}
