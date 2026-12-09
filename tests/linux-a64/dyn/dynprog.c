/* tests/linux-a64/dyn: a dynamically linked arm64 Linux program with no C library, its own shared library
   (libdyn.so: TLS through a descriptor, an ifunc, an init, data through the GOT) and a bridged one (libdaisybr.so.1,
   answered by a Mac dylib: aggregates of floats, long double, a result through x8, a ninth argument on the stack and a
   variadic call). Each line is checked against dynprog.expect. */
#include "daisybr.h"
extern __thread long tcount;
extern long shared_counter, lib_inited;
long lib_add(long, long), pick(long), via_table(int, long);
__thread long mine = 1000;                    /* the program's own TLS block: first above the TCB (variant I) */
static long sys3(long n, long a, long b, long c) {
    register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}
static void out(const char *s) { long n = 0; while (s[n]) n++; sys3(64, 1, (long)s, n); }
static void num(long v) {
    char b[24]; int k = 23; b[k] = 0; int neg = v < 0; unsigned long u = neg ? -(unsigned long)v : (unsigned long)v;
    do { b[--k] = '0' + u % 10; u /= 10; } while (u);
    if (neg) b[--k] = '-';
    out(b + k);
}
static void hex(unsigned long v) { char b[17]; for (int k = 15; k >= 0; k--, v >>= 4) b[k] = "0123456789abcdef"[v & 15]; b[16] = 0; out(b); }
static void line(const char *what, long v) { out(what); out(" "); num(v); out("\n"); }
void _start_c(void) {
    line("lib_inited", lib_inited);
    line("shared_counter", shared_counter);
    line("lib_add", lib_add(3, 4));           /* tcount 5 + 3 = 8, + 4 */
    line("tcount", tcount);
    line("mine", mine);
    line("pick", pick(5));
    line("via_table", via_table(1, 6) + via_table(0, 6));
    long double ld = br_ldmul(2.5L, 4.0);
    unsigned long w[2]; __builtin_memcpy(w, &ld, 16);
    out("ldmul_hi "); hex(w[1]); out("\n");
    br_vec3 a = {1.5f, 2.25f, -3.0f}, b = {0.5f, 0.75f, 10.0f}, v = br_vadd(a, b);
    line("vadd_x1000", (long)(v.x * 1000) + (long)(v.y * 100000) + (long)(v.z * 10000000));
    br_pair p = {1.25, -8.5}, q = br_swap(p);
    line("swap_x100", (long)(q.a * 100) * 10000 + (long)(q.b * 100));
    br_big g = br_bigmake(11);
    line("big", g.v[0] + g.v[1] * 100 + g.v[4] * 10000);
    line("sum9", br_sum9(1, 2, 3, 4, 5, 6, 7, 8, 9));
    char buf[96];
    int n = br_format(buf, sizeof buf, "%d|%s|%.2f|%Lf|%ld|%c|%x", -42, "str", 3.14159, 1.5L, 123456789012L, 'Z', 255);
    out("format "); out(buf); out("\n");
    line("format_len", n);
    sys3(94, 9, 0, 0);
}
__asm__(".globl _start\n_start:\n\tbl _start_c\n\tbrk #0\n");
