/* A small ppc64le Linux program with no C library: what DAISY's ppc64le route must carry (tools/glift/ppc64.py).
   Built with clang --target=powerpc64le-linux-gnu -mcpu=power8 -maltivec -mvsx -nostdlib -static
   (tests/linux-ppc64/build.sh). Every check prints "ok <name>" or "BAD <name> <got> <want>"; the wanted values are
   the Power ISA's, worked out by hand. The proof compares the output with ppprobe.expect and wants exit status 7. */
#include <altivec.h>
#include <stdarg.h>
#include <stdint.h>

static long sysc(long n, long a, long b, long c, long d, int *so) {
    register long r0 __asm__("r0") = n, r3 __asm__("r3") = a, r4 __asm__("r4") = b, r5 __asm__("r5") = c, r6 __asm__("r6") = d;
    long cr;
    __asm__ volatile("sc\n\tmfcr %1" : "+r"(r3), "=r"(cr), "+r"(r0), "+r"(r4), "+r"(r5), "+r"(r6) : :
                     "memory", "cr0", "r7", "r8", "r9", "r10", "r11", "r12", "ctr");
    if (so) *so = (int)((cr >> 28) & 1);
    return r3;
}
static void out(const char *s) { long n = 0; while (s[n]) n++; sysc(4, 1, (long)s, n, 0, 0); }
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

void _start(void) {
    check("fib", fib(30), 832040);
    check("varargs", vsum(5, 1L, 2L, 3L, 4L, 5L), 15);
    check("table", table[0](7) + table[1](3) + table[2](5) + pick(2), 49 + 27 - 5 + 8);
    long s = 0; for (int k = 0; k < 9; k++) s += sw(k);
    check("switch", s, 11 + 22 + 33 + 44 + 55 + 66 + 77 + 88 - 1);
    check("crc32", crc32("123456789"), 0xcbf43926);
    uint64_t r, hi, lo;
    /* carries: a 128-bit add and subtract with addc/adde and subfc/subfe */
    __asm__ volatile("addc %0, %2, %3\n\tadde %1, %4, %5" : "=&r"(lo), "=r"(hi) : "r"(~0ull), "r"(1ull), "r"(0ull), "r"(0ull) : "xer");
    check("addc-adde", hi * 16 + lo, 16);
    __asm__ volatile("subfc %0, %2, %3\n\tsubfe %1, %4, %5" : "=&r"(lo), "=r"(hi) : "r"(1ull), "r"(0ull), "r"(0ull), "r"(1ull) : "xer");
    check("subfc-subfe", hi * 16 + (lo == ~0ull), 1);                         /* 1:0 - 0:1 = 0:ffff... */
    __asm__ volatile("srawi %0, %1, 4\n\taddze %0, %0" : "=r"(r) : "r"(-17L) : "xer"); check("srawi-ca", r, (uint64_t)-1);
    /* rotates and masks */
    __asm__ volatile("rlwinm %0, %1, 8, 0, 31" : "=r"(r) : "r"(0x12345678ull)); check("rlwinm", r, 0x34567812);
    __asm__ volatile("rlwinm %0, %1, 0, 28, 3" : "=r"(r) : "r"(0xffffffffffffffffull)); check("rlwinm-wrap", r, 0xfffffffff000000full);
    __asm__ volatile("rldicl %0, %1, 4, 0" : "=r"(r) : "r"(0xf000000000000001ull)); check("rldicl", r, 0x000000000000001full);
    r = 0xffffffffffffffffull;
    __asm__ volatile("rldimi %0, %1, 8, 48" : "+r"(r) : "r"(0x00ull)); check("rldimi", r, 0xffffffffffff00ffull);
    __asm__ volatile("sld %0, %1, %2" : "=r"(r) : "r"(1ull), "r"(64ull)); check("sld-64", r, 0);
    __asm__ volatile("srad %0, %1, %2" : "=r"(r) : "r"(-8L), "r"(2ull)); check("srad", r, (uint64_t)-2);
    __asm__ volatile("cntlzd %0, %1" : "=r"(r) : "r"(1ull)); check("cntlzd", r, 63);
    __asm__ volatile("cntlzw %0, %1" : "=r"(r) : "r"(0ull)); check("cntlzw-0", r, 32);
    __asm__ volatile("popcntd %0, %1" : "=r"(r) : "r"(0xff00ff00ull)); check("popcntd", r, 16);
    __asm__ volatile("popcntb %0, %1" : "=r"(r) : "r"(0x0301ull)); check("popcntb", r, 0x0201);
    __asm__ volatile("cmpb %0, %1, %2" : "=r"(r) : "r"(0x1122334455667788ull), "r"(0x1100334400667700ull)); check("cmpb", r, 0xff00ffff00ffff00ull);
    __asm__ volatile("bpermd %0, %1, %2" : "=r"(r) : "r"(0x00013f3e40ffff07ull), "r"(0x8000000000000001ull)); check("bpermd", r, 0xa0);
    __asm__ volatile("mulhd %0, %1, %2" : "=r"(r) : "r"(-3L), "r"(1L << 62)); check("mulhd", r, (uint64_t)-1);
    __asm__ volatile("mulhdu %0, %1, %2" : "=r"(r) : "r"(~0ull), "r"(~0ull)); check("mulhdu", r, 0xfffffffffffffffeull);
    __asm__ volatile("divwu %0, %1, %2" : "=r"(r) : "r"(0xffffffff00000064ull), "r"(7ull)); check("divwu", r, 14);
    /* the condition register: compare, isel, mfcr, a CR logical */
    __asm__ volatile("cmpdi 3, %1, -1\n\tmfcr %0" : "=r"(r) : "r"(-5L) : "cr3"); check("cmpdi-cr3", (r >> 16) & 15, 8);
    __asm__ volatile("cmpld 1, %2, %3\n\tisel %0, %1, %3, 5" : "=r"(r) : "b"(77ull), "r"(9ull), "r"(3ull) : "cr1"); check("isel", r, 77);
    __asm__ volatile("crset 6\n\tcrxor 6, 6, 6\n\tmfcr %0" : "=r"(r) : : "cr1"); check("crxor", (r >> 25) & 1, 0);
    /* atomics through larx/stcx. */
    long old = __atomic_fetch_add(&counter, 5, __ATOMIC_SEQ_CST);
    long exp = 5; int okc = __atomic_compare_exchange_n(&counter, &exp, 9, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    long sw_ = __atomic_exchange_n(&counter, 2, __ATOMIC_SEQ_CST);
    check("atomics", (uint64_t)(old * 100 + okc * 10 + sw_ + counter), 0 + 10 + 9 + 2);
    uint8_t b8 = 3; uint8_t o8 = __atomic_fetch_add(&b8, 1, __ATOMIC_SEQ_CST); check("lbarx", o8 * 10u + b8, 34);
    /* floating point */
    volatile double one = 1.0, pz = 0.0, nan = pz / pz;
    double fr;
    __asm__ volatile("fctiwz %0, %1" : "=d"(fr) : "d"(nan)); check("fctiwz-nan", bd(fr) & 0xffffffffull, 0x80000000ull);
    __asm__ volatile("fctidz %0, %1" : "=d"(fr) : "d"(-1e300)); check("fctidz-sat", bd(fr), 0x8000000000000000ull);
    __asm__ volatile("fsel %0, %1, %2, %3" : "=d"(fr) : "d"(-0.0), "d"(2.0), "d"(3.0)); check("fsel", bd(fr), bd(2.0));
    __asm__ volatile("frsp %0, %1" : "=d"(fr) : "d"(1.0 / 3.0)); check("frsp", bd(fr), bd((double)(float)(1.0 / 3.0)));
    __asm__ volatile("fcfid %0, %1" : "=d"(fr) : "d"(4.94065645841246544e-323)); check("fcfid", bd(fr), bd(10.0));
    volatile double third = one / 3.0; check("double", bd(third * 3.0), bd(1.0));
    __asm__ volatile("fcmpu 7, %1, %2\n\tmfcr %0" : "=r"(r) : "d"(nan), "d"(one) : "cr7"); check("fcmpu-unordered", r & 15, 1);
    /* AltiVec and VSX */
    static const int32_t va[4] __attribute__((aligned(16))) = {1, 2, 3, 4}, vb[4] __attribute__((aligned(16))) = {10, 20, 30, 40};
    int32_t vo[4] __attribute__((aligned(16)));
    vector signed int x = vec_ld(0, va), y = vec_ld(0, vb);
    vec_st(vec_add(x, y), 0, vo); check("vec-add", (uint64_t)(vo[0] * 1000 + vo[3]), 11044);
    vector unsigned char pm = {12, 13, 14, 15, 0, 1, 2, 3, 28, 29, 30, 31, 16, 17, 18, 19};
    vec_st(vec_perm(x, y, pm), 0, vo); check("vec-perm", (uint64_t)((uint32_t)vo[0] * 100u + (uint32_t)vo[2]), 440);
    vector unsigned char e1 = vec_splats((unsigned char)7), e2 = vec_splats((unsigned char)7);
    check("vec-all-eq", vec_all_eq(e1, e2), 1);
    e2 = vec_insert((unsigned char)8, e2, 5);
    check("vec-any-ne", vec_any_ne(e1, e2), 1);
    static const double da[2] = {1.5, 2.25}, db[2] = {0.5, 0.75};
    vector double dx = vec_xl(0, da), dy = vec_xl(0, db), dz = vec_add(dx, dy);
    double dr[2]; vec_xst(dz, 0, dr); check("vsx-add", bd(dr[0]) ^ bd(dr[1]), bd(2.0) ^ bd(3.0));
    check("vsx-order", bd(dr[1]), bd(3.0));
    vector signed int sp = vec_splats(-3); vec_st(sp, 0, vo); check("vec-splat", (uint64_t)(int64_t)vo[2], (uint64_t)-3);
    /* vbpermq, as glibc's power8 string functions find a byte: the indices are VRB's bytes (each byte's top bit,
       from lvsl shifted by 3), the bits VRA's; memory byte 5 (BE element 10 in little-endian) set gives bit 5 */
    static unsigned char pb[16] __attribute__((aligned(16))); pb[5] = 0xff;
    uint64_t pbm;
    __asm__ volatile("li 9, 0\n\tvspltisb 10, 3\n\tlvsl 11, 0, 9\n\tvslb 10, 11, 10\n\tlvx 6, 0, %1\n\tvbpermq 6, 6, 10\n\tmfvsrd %0, 38"
                     : "=r"(pbm) : "r"(pb) : "r9", "v6", "v10", "v11", "memory");
    check("vbpermq", pbm, 0x20);
    /* the time base moves */
    uint64_t t0, t1; __asm__ volatile("mftb %0" : "=r"(t0)); for (volatile int k = 0; k < 100000; k++) {} __asm__ volatile("mftb %0" : "=r"(t1));
    check("timebase", t1 > t0, 1);
    /* a system call's error: r3 = errno, CR0.SO set */
    int so = 0; long e = sysc(286, -100, (long)"/no/such/file/here", 0, 0, &so);       /* openat */
    check("sc-error", (uint64_t)(e * 10 + so), 21);
    /* a signal to itself */
    uint64_t act[4] = {(uint64_t)(uintptr_t)on_usr1, 0, 0, 0};
    sysc(173, 10, (long)act, 0, 8, 0);                                    /* rt_sigaction(SIGUSR1) */
    sysc(37, sysc(20, 0, 0, 0, 0, 0), 10, 0, 0, 0);                       /* kill(getpid(), SIGUSR1) */
    check("signal", usr1, 10);
    out(bad ? "probe: FAILED\n" : "probe: done\n");
    sysc(234, bad ? 1 : 7, 0, 0, 0, 0);                                   /* exit_group */
    for (;;) {}
}
