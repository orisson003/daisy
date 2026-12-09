/* tests/linux-glift/dyn: a dynamically linked riscv64 or ppc64le Linux program with no C library, its own shared
   library (libdyn.so) and a bridged one (libdaisybr.so.1 of tests/linux-a64/dyn, answered by a Mac dylib: an
   aggregate of three floats, of two doubles, a result through the caller's buffer, a ninth argument on the stack and a
   variadic call). Each line is checked against dynprog.expect (the long double function of that header is not called:
   these routes refuse long double by name). */
#include "daisybr.h"
extern __thread long tcount;
extern long shared_counter, lib_inited;
long lib_add(long, long), pick(long), via_table(int, long);
__thread long mine = 1000;
static long sys3(long n, long a, long b, long c) {
#if defined(__riscv)
    register long a7 __asm__("a7") = n, a0 __asm__("a0") = a, a1 __asm__("a1") = b, a2 __asm__("a2") = c;
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a7), "r"(a1), "r"(a2) : "memory");
    return a0;
#else
    register long r0 __asm__("r0") = n, r3 __asm__("r3") = a, r4 __asm__("r4") = b, r5 __asm__("r5") = c;
    __asm__ volatile("sc" : "+r"(r3), "+r"(r0), "+r"(r4), "+r"(r5) : : "memory", "cr0", "r6", "r7", "r8", "r9", "r10", "r11", "r12", "ctr");
    return r3;
#endif
}
#if defined(__riscv)
#define NR_WRITE 64
#define NR_EXIT_GROUP 94
#else
#define NR_WRITE 4
#define NR_EXIT_GROUP 234
#endif
static void out(const char *s) { long n = 0; while (s[n]) n++; sys3(NR_WRITE, 1, (long)s, n); }
static void num(long v) {
    char b[24]; int k = 23; b[k] = 0; int neg = v < 0; unsigned long u = neg ? -(unsigned long)v : (unsigned long)v;
    do { b[--k] = '0' + u % 10; u /= 10; } while (u);
    if (neg) b[--k] = '-';
    out(b + k);
}
static void line(const char *what, long v) { out(what); out(" "); num(v); out("\n"); }
void _start(void) {
    line("lib_inited", lib_inited);
    line("shared_counter", shared_counter);
    line("lib_add", lib_add(3, 4));
    line("tcount", tcount);
    line("mine", mine);
    line("pick", pick(5));
    line("via_table", via_table(1, 6) + via_table(0, 6));
    br_vec3 a = {1.5f, 2.25f, -3.0f}, b = {0.5f, 0.75f, 10.0f}, v = br_vadd(a, b);
    line("vadd_x1000", (long)(v.x * 1000) + (long)(v.y * 100000) + (long)(v.z * 10000000));
    br_pair p = {1.25, -8.5}, q = br_swap(p);
    line("swap_x100", (long)(q.a * 100) * 10000 + (long)(q.b * 100));
    br_big g = br_bigmake(11);
    line("big", g.v[0] + g.v[1] * 100 + g.v[4] * 10000);
    line("sum9", br_sum9(1, 2, 3, 4, 5, 6, 7, 8, 9));
    char buf[96];
    int n = br_format(buf, sizeof buf, "%d|%s|%.2f|%ld|%c|%x", -42, "str", 3.14159, 123456789012L, 'Z', 255);
    out("format "); out(buf); out("\n");
    line("format_len", n);
    sys3(NR_EXIT_GROUP, 9, 0, 0);
    for (;;) {}
}
