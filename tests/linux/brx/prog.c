/* tests/linux/brx: an x86-64 Linux program with no C library calling a bridged library (bx.h) answered by a Mac dylib:
   floats and doubles, aggregates of floats, a double+long and a float+int structure, a 40-byte structure as argument
   and result, long double in and out, a ninth argument on the stack. Each line is checked against prog.expect. */
#include "bx.h"
static long sys3(long n, long a, long b, long c) {
    long r; __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory"); return r;
}
static void out(const char *s) { long n = 0; while (s[n]) n++; sys3(1, 1, (long)s, n); }
static void num(long v) {
    char b[24]; int k = 23; b[k] = 0; int neg = v < 0; unsigned long u = neg ? -(unsigned long)v : (unsigned long)v;
    do { b[--k] = '0' + u % 10; u /= 10; } while (u);
    if (neg) b[--k] = '-';
    out(b + k);
}
static void line(const char *what, long v) { out(what); out(" "); num(v); out("\n"); }
void _start_c(void) {
    long double ld = bx_ldmul(2.5L, 4.0);
    line("ldmul_x1000", (long)(double)(ld * 1000));
    bx_vec3 a = {1.5f, 2.25f, -3.0f}, b = {0.5f, 0.75f, 10.0f}, v = bx_vadd(a, b);
    line("vadd", (long)(v.x * 1000) + (long)(v.y * 100000) + (long)(v.z * 10000000));
    bx_pair p = {1.25, -8.5}, q = bx_swap(p);
    line("swap", (long)(q.a * 100) * 10000 + (long)(q.b * 100));
    bx_dl dl = {1.5, 40}, r = bx_dlmix(dl, 2.0);
    line("dlmix", (long)(r.d * 10) * 1000 + r.l);
    bx_fi fi = {0.25f, 7}, s = bx_fimix(fi, 5);
    line("fimix", (long)(s.f * 100) * 1000 + s.i);
    bx_big g = bx_bigmake(11);
    line("bigmake", g.v[0] + g.v[1] * 100 + g.v[4] * 10000);
    line("bigsum", bx_bigsum(3, g, 0.5 + 7));
    line("fmix_x10", (long)(bx_fmix(1, 0.5f, 3, 0.25) * 10));
    line("sum9", bx_sum9(1, 2, 3, 4, 5, 6, 7, 8, 9));
    sys3(231, 9, 0, 0);
}
__asm__(".globl _start\n_start:\n\tand $-16, %rsp\n\tcall _start_c\n\tud2\n");
