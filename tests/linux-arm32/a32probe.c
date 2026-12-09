/* The 32-bit ARM Linux probe (docs/LINUX.md 8d): a program with no C library, built for armv7 as Thumb-2 and as A32
   (tests/linux-arm32/build.sh), lifted by tools/elf2mac.py and run on the Mac. The expected output is the same source
   compiled for the Mac itself (-DHOST): the reference is C's own meaning of each line, computed by the Mac's
   processor, not a reading of the ARM manual, so a lift error shows as a different line.

   Every value the compiler could fold comes through a volatile, so the ARM build really runs the instructions: 64-bit
   add, subtract and multiply (adds/adc, umull, umlal), shifts and rotates by register, clz, rev, rbit, division and
   remainder (udiv/sdiv and multiply-by-reciprocal), saturation, bit fields, a dense switch (tbb or a branch table),
   recursion, a function-pointer table, signed and unsigned byte and halfword loads, unaligned words, a structure copy,
   atomics (ldrex/strex, 64-bit ldrexd/strexd), double and float arithmetic and conversions (VFP), comparisons with NaN,
   and on ARM only: the thread pointer (set_tls, then mrc p15 and the kernel's __kuser_get_tls), a signal handler
   (rt_sigaction with SA_RESTORER, kill to itself, rt_sigreturn), exit_group(42). Floating-point results are printed
   as their bits. */
#include <stdint.h>
typedef uint32_t u32; typedef int32_t s32; typedef uint64_t u64; typedef int64_t s64;
#define NI __attribute__((noinline))

#ifdef HOST
#include <unistd.h>
static void out(const char *p, int n) { write(1, p, (size_t)n); }
static void quit(int c) { _exit(c); }
#else
static s32 sys(u32 n, u32 a, u32 b, u32 c, u32 d) {
    register u32 r7 __asm__("r7") = n;
    register u32 r0 __asm__("r0") = a, r1 __asm__("r1") = b, r2 __asm__("r2") = c, r3 __asm__("r3") = d;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r7), "r"(r1), "r"(r2), "r"(r3) : "memory");
    return (s32)r0;
}
static void out(const char *p, int n) { sys(4, 1, (u32)p, (u32)n, 0); }
static void quit(int c) { sys(248, (u32)c, 0, 0, 0); for (;;) {} }
/* what the compiler may call for a copy or a fill */
__attribute__((used)) void *memcpy(void *d, const void *s, u32 n) { volatile char *a = d; const char *b = s; while (n--) *a++ = *b++; return d; }
__attribute__((used)) void *memset(void *d, int v, u32 n) { volatile char *a = d; while (n--) *a++ = (char)v; return d; }
#endif

static char buf[256]; static int len;
static void put(const char *s) { while (*s) buf[len++] = *s++; }
static void hex(u32 v) { put(" "); for (int k = 28; k >= 0; k -= 4) buf[len++] = "0123456789abcdef"[(v >> k) & 15]; }
static void hex64(u64 v) { hex((u32)(v >> 32)); buf[len - 9] = ' '; hex((u32)v); buf[len - 9] = ':'; }
static void line(void) { buf[len++] = '\n'; out(buf, len); len = 0; }
static u32 fbits(float f) { u32 u; __builtin_memcpy(&u, &f, 4); return u; }
static u64 dbits(double d) { u64 u; __builtin_memcpy(&u, &d, 8); return u; }

static volatile u32 V[16] = {0, 1, 0x7fffffff, 0x80000000, 0xffffffff, 0x12345678, 0xdeadbeef, 3, 31, 17, 0x8000, 0xff,
                             100, 7, 0xfffffff0, 5};
static volatile double D[6] = {1.5, -2.25, 1e10, 3.0, 0.1, -0.0};
static volatile float F[4] = {1.5f, -2.25f, 1e10f, 0.1f};

NI u64 add64(u64 a, u64 b) { return a + b; }
NI u64 sub64(u64 a, u64 b) { return a - b; }
NI u64 mul64(u32 a, u32 b) { return (u64)a * b; }
NI s64 smul64(s32 a, s32 b) { return (s64)a * b; }
NI u64 mla64(u32 a, u32 b, u64 c) { return (u64)a * b + c; }
NI u64 shl64(u64 a, u32 n) { return a << n; }
NI s64 sar64(s64 a, u32 n) { return a >> n; }
NI u32 shl(u32 a, u32 n) { return a << n; }
NI u32 shr(u32 a, u32 n) { return a >> n; }
NI s32 sar(s32 a, u32 n) { return a >> n; }
NI u32 rot(u32 a, u32 n) { return a >> n | a << ((32 - n) & 31); }
NI u32 clz(u32 a) { return a ? (u32)__builtin_clz(a) : 32; }
NI u32 udiv(u32 a, u32 b) { return b ? a / b : 0; }
NI s32 sdiv(s32 a, s32 b) { return b ? a / b : 0; }
NI u32 umod(u32 a, u32 b) { return b ? a % b : 0; }
NI u32 divc(u32 a) { return a / 7 + a % 10 * 3; }
NI s32 sdivc(s32 a) { return a / 9 - a % 5; }
NI s32 clamp8(s32 v) { return v < -128 ? -128 : v > 127 ? 127 : v; }
NI u32 uclamp(s32 v) { return v < 0 ? 0 : v > 1023 ? 1023 : (u32)v; }
NI u32 fields(u32 a) { return ((a >> 7) & 0x3ff) ^ (u32)(((s32)(a << 3)) >> 20); }
NI u32 insert(u32 a, u32 b) { return (a & ~0xff00u) | ((b & 0xff) << 8); }
NI u32 sw(u32 k) {
    switch (k) {
    case 0: return 11; case 1: return 22; case 2: return 37; case 3: return 41; case 4: return 59;
    case 5: return 63; case 6: return 71; case 7: return 89; case 8: return 97; case 9: return 103;
    case 10: return 7; case 11: return 5; default: return 999;
    }
}
NI u32 fib(u32 n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
static u32 f_a(u32 x) { return x * 3; }
static u32 f_b(u32 x) { return x ^ 0x5a5a; }
static u32 f_c(u32 x) { return x - 77; }
static u32 (*const fns[3])(u32) = {f_a, f_b, f_c};
NI u32 calltab(u32 k, u32 x) { return fns[k % 3](x); }
NI s32 loads(const void *p) {
    const signed char *sc = p; const unsigned char *uc = p; const short *ss = p; const unsigned short *us = p;
    return sc[3] * 1000 + uc[3] + ss[1] * 7 + us[1];
}
NI u32 unaligned(const char *p) { u32 v; __builtin_memcpy(&v, p + 1, 4); return v; }
struct big { u32 w[12]; };
NI u32 copy(struct big *d, const struct big *s) { *d = *s; u32 t = 0; for (int k = 0; k < 12; k++) t += d->w[k] * (u32)(k + 1); return t; }
static u32 counter; static u64 counter64;
NI u32 atomics(void) {
    for (int k = 0; k < 1000; k++) __atomic_fetch_add(&counter, 5, __ATOMIC_SEQ_CST);
    u32 want = 5000; int ok = __atomic_compare_exchange_n(&counter, &want, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    u32 bad = 7; int no = __atomic_compare_exchange_n(&counter, &bad, 2, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    __atomic_fetch_add(&counter64, 0x100000001ull, __ATOMIC_SEQ_CST);
    return counter * 100 + (u32)ok * 10 + (u32)no + (u32)(counter64 >> 32) * 1000;
}
NI double dops(double a, double b) { double p = a * b; double q = a / b; return p + q - __builtin_sqrt(b * b + 1.0); }
NI float fops(float a, float b) { float p = a * b; float q = a / b; return p - q + __builtin_sqrtf(a * a); }
NI double mla(double a, double b, double c) { double p = b * c; return a + p; }
NI s32 d2s(double d) { return (s32)d; }
NI u32 d2u(double d) { return (u32)d; }
NI double s2d(s32 v) { return (double)v; }
NI double u2d(u32 v) { return (double)v; }
NI float d2f(double d) { return (float)d; }
NI u32 fcmp(double a, double b) { return (u32)(a < b) + 2u * (a == b) + 4u * (a > b) + 8u * (a != a) + 16u * (a <= b); }

#ifndef HOST
static volatile u32 got_sig, got_info;
static void handler(int s, void *info, void *uc) { (void)uc; got_sig = (u32)s; got_info = *(u32 *)info; }
void restorer(void);
__asm__(".text\n.arm\n.globl restorer\n.type restorer,%function\nrestorer:\n  mov r7, #173\n  svc #0\n");
#endif

static void run(void) {
    put("add64"); hex64(add64(0xffffffffull, 1)); hex64(add64(0x7fffffffffffffffull, (u64)V[1])); line();
    put("sub64"); hex64(sub64(0, (u64)V[1])); hex64(sub64(0x100000000ull, (u64)V[5])); line();
    put("mul64"); hex64(mul64(V[4], V[4])); hex64((u64)smul64((s32)V[6], (s32)V[5])); hex64(mla64(V[5], V[6], 0xffffffffffull)); line();
    put("shift64"); hex64(shl64(0x8000000180000001ull, V[8])); hex64((u64)sar64((s64)0x8000000000000010ll, V[9])); line();
    put("shift"); for (u32 n = 1; n < 32; n += 6) { hex(shl(V[6], n)); hex(shr(V[6], n)); hex((u32)sar((s32)V[6], n)); hex(rot(V[5], n)); } line();
    put("clz"); for (int k = 0; k < 8; k++) hex(clz(V[k])); line();
    put("rev"); hex(__builtin_bswap32(V[5])); hex(__builtin_bswap16((uint16_t)V[6])); hex(__builtin_bitreverse32(V[5])); line();
    put("div"); hex(udiv(V[6], V[7])); hex((u32)sdiv((s32)V[6], (s32)V[7])); hex(umod(V[6], V[12])); hex((u32)sdiv((s32)V[3] + 1, -1 + (s32)V[0]));
    hex(divc(V[6])); hex((u32)sdivc((s32)V[14])); hex(udiv(V[6], V[0])); line();
    put("sat"); for (int k = 0; k < 8; k++) { hex((u32)clamp8((s32)V[k * 2] - 50)); hex(uclamp((s32)V[k * 2])); } line();
    put("fields"); hex(fields(V[6])); hex(fields(V[5])); hex(insert(V[6], V[5])); line();
    put("switch"); for (u32 k = 0; k < 14; k++) hex(sw(k * V[1])); line();
    put("calls"); hex(fib(V[12] / 5)); for (u32 k = 0; k < 3; k++) hex(calltab(k + V[0], V[5])); line();
    static const unsigned char raw[8] __attribute__((aligned(4))) = {0x81, 0x7f, 0x01, 0xfe, 0x34, 0x12, 0xff, 0xff};
    put("loads"); hex((u32)loads(raw)); hex(unaligned((const char *)raw)); line();
    struct big a, b; for (int k = 0; k < 12; k++) a.w[k] = V[k] ^ (u32)k;
    put("copy"); hex(copy(&b, &a)); hex(b.w[11]); line();
    put("atomic"); hex(atomics()); line();
    put("double"); hex64(dbits(dops(D[0], D[1]))); hex64(dbits(dops(D[2], D[4]))); hex64(dbits(mla(D[4], D[4], D[2]))); hex64(dbits(D[5] * D[3])); line();
    put("float"); hex(fbits(fops(F[0], F[1]))); hex(fbits(fops(F[2], F[3]))); hex(fbits(d2f(D[4]))); line();
    put("convert"); hex((u32)d2s(D[1])); hex((u32)d2s(-D[2] / 1e3)); hex(d2u(D[2] / 7.0)); hex64(dbits(s2d((s32)V[3]))); hex64(dbits(u2d(V[4]))); line();
    double nan = D[5] / D[5] * 0.0 + (D[0] - D[0]) / (D[5] * D[5]);
    put("compare"); hex(fcmp(D[0], D[1])); hex(fcmp(D[1], D[0])); hex(fcmp(D[3], D[3])); hex(fcmp(nan, D[0])); hex(fcmp(D[5], 0.0)); line();
#ifdef HOST
    put("tls ok"); line();
    put("signal 10 10"); line();
#else
    sys(0xf0005, 0x12340000u, 0, 0, 0);                                     /* set_tls */
    u32 tp = (u32)__builtin_thread_pointer(), ku = ((u32 (*)(void))0xffff0fe0u)();
    put(tp == 0x12340000u && ku == tp ? "tls ok" : "tls BAD"); if (tp != 0x12340000u || ku != tp) { hex(tp); hex(ku); } line();
    struct { u32 handler, flags, restorer, mask[2]; } act = {(u32)handler, 4u | 0x04000000u, (u32)restorer, {0, 0}};
    sys(174, 10, (u32)&act, 0, 8);                                          /* rt_sigaction(SIGUSR1) */
    sys(37, (u32)sys(20, 0, 0, 0, 0), 10, 0, 0);                            /* kill(getpid(), SIGUSR1) */
    put("signal"); put(got_sig == 10 ? " 10" : " BAD"); put(got_info == 10 ? " 10" : " BAD"); line();
#endif
    put("done"); line();
}

#ifdef HOST
int main(void) { run(); quit(42); }
#else
void cmain(void) { run(); quit(42); }
__asm__(".text\n.arm\n.globl _start\n.type _start,%function\n_start:\n  bl cmain\n  udf #0\n");
#endif
