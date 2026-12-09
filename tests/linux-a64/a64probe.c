/* A small arm64 Linux program with no C library: what DAISY's arm64 route must carry. Built with
   clang --target=aarch64-linux-gnu -nostdlib -static (tests/linux-a64/build.sh). Each line it prints is checked
   against the same program's expected output (tools/elf2mac.py --selftest, the a64 proof). */
#include <stdarg.h>
#include <stdint.h>

static long sys3(long n, long a, long b, long c) {
    register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}
static void out(const char *s) { long n = 0; while (s[n]) n++; sys3(64, 1, (long)s, n); }   /* write */
static void num(long v) {
    char b[24]; int k = 23; b[k] = 0; int neg = v < 0; unsigned long u = neg ? -(unsigned long)v : (unsigned long)v;
    do { b[--k] = '0' + u % 10; u /= 10; } while (u);
    if (neg) b[--k] = '-';
    out(b + k);
}
static void line(const char *what, long v) { out(what); out(" "); num(v); out("\n"); }

__attribute__((noinline)) static long fib(long n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
/* variadic: Linux AAPCS64 passes these in registers and its va_list is a five-field structure (Apple's is a pointer);
   the lifted program keeps Linux's own convention inside itself */
__attribute__((noinline)) static long vsum(int n, ...) {
    va_list ap; va_start(ap, n); long s = 0;
    for (int i = 0; i < n; i++) s += va_arg(ap, long);
    va_end(ap); return s;
}
__attribute__((noinline)) static double vdsum(int n, ...) {
    va_list ap; va_start(ap, n); double s = 0;
    for (int i = 0; i < n; i++) s += va_arg(ap, double);
    va_end(ap); return s;
}
static long sq(long x) { return x * x; }
static long cube(long x) { return x * x * x; }
static long neg(long x) { return -x; }
static long (*const table[])(long) = {sq, cube, neg};          /* pointers in data: they move with the image */
static long (*volatile pick)(long) = cube;
__attribute__((noinline)) static long sw(int k) {               /* a jump table */
    switch (k) { case 0: return 11; case 1: return 22; case 2: return 33; case 3: return 44; case 4: return 55;
                 case 5: return 66; case 6: return 77; default: return -1; }
}
static char text[] = "lifted";
__attribute__((noinline)) static long jt(int k, long v) {      /* a jump table of code addresses: an indirect br */
    switch (k) { case 0: return fib(v); case 1: return vsum(2, v, v); case 2: return sq(v) + 1; case 3: return cube(v) - 1;
                 case 4: return v * 7; case 5: return v ^ 0x55; case 6: return v << 3; case 7: return neg(v) * 3; default: return 0; }
}
__attribute__((noinline)) static long cgoto(int k) {         /* a table of label addresses: br to a computed target */
    static void *const t[] = {&&l0, &&l1, &&l2, &&l3};
    long r = 0; goto *t[k & 3];
    l0: r = 3; goto done; l1: r = 30; goto done; l2: r = 300; goto done; l3: r = 3000;
    done: return r + k;
}
static long sys4(long n, long a, long b, long c, long d) {
    register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}
static volatile long got_sig;
static void on_usr1(int s) { got_sig = s; }
struct ksa { void (*h)(int); unsigned long flags; void *restorer; unsigned long mask; };
static volatile long from_thread;
static void child(void) { from_thread = fib(15); }
static char child_stack[65536] __attribute__((aligned(16)));
static volatile int ctid = 1;
/* clone(CLONE_VM|FS|FILES|SIGHAND|THREAD|SYSVSEM|PARENT_SETTID|CHILD_CLEARTID): the child runs fn on its own stack and
   exits; the kernel (here the layer) zeroes ctid and wakes its futex when it is gone */
static long spawn(void (*fn)(void)) {
    register long x8 __asm__("x8") = 220, x0 __asm__("x0") = 0x350f00, x1 __asm__("x1") = (long)(child_stack + sizeof child_stack);
    register long x2 __asm__("x2") = (long)&ctid, x3 __asm__("x3") = 0, x4 __asm__("x4") = (long)&ctid, x9 __asm__("x9") = (long)fn;
    __asm__ volatile("svc #0\n\tcbnz x0, 1f\n\tblr x9\n\tmov x8, #93\n\tmov x0, #0\n\tsvc #0\n1:"
                     : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x9) : "memory", "x30");
    return x0;
}
volatile char sc = (char)200;

void _start_c(long *sp) {
    line("argc", sp[0]);
    line("fib20", fib(20));
    line("vsum", vsum(9, 1L, 2L, 3L, 4L, 5L, 6L, 7L, 8L, 9L));   /* past the eight registers: the stack */
    line("vdsum_x1000", (long)(vdsum(10, 0.5, 1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5, 9.5) * 1000));
    long t = 0; for (int i = 0; i < 3; i++) t += table[i](i + 2);
    line("table", t);
    line("pick", pick(3));
    long s = 0; for (int k = 0; k < 8; k++) s += sw(k);
    line("switch", s);
    line("char_unsigned", sc > 0);                               /* char is unsigned on Linux arm64 */
    long r18;
    __asm__ volatile("mov x18, #4660\n\tadd %0, x18, #1" : "=r"(r18) : : "x18");   /* x18 is the program's on Linux */
    line("x18", r18);
    uint64_t tp = 0x5a5a1000, back;
    __asm__ volatile("msr tpidr_el0, %1\n\tmrs %0, tpidr_el0" : "=r"(back) : "r"(tp));
    line("tp_ok", back == tp);
    double d = 1.0; for (int i = 0; i < 20; i++) d = d * 1.5 + 0.25;
    line("fp", (long)d);
    long j = 0; for (int k = 0; k < 9; k++) j += jt(k, 5);
    line("jumptable", j);
    long g = 0; for (int k = 0; k < 8; k++) g += cgoto(k);
    line("computed_goto", g);
    struct ksa sa = {on_usr1, 0, 0, 0};
    sys4(134, 10, (long)&sa, 0, 8);                               /* rt_sigaction(SIGUSR1) */
    sys3(129, sys3(172, 0, 0, 0), 10, 0);                         /* kill(getpid(), SIGUSR1) */
    line("signal", got_sig);
    long tid = spawn(child);
    for (int v; (v = ctid) != 0;) sys4(98, (long)&ctid, 0, v, 0);  /* futex wait until the child is gone: one read per wait */
    line("thread", (tid > 0) * from_thread);
    out(text); out("\n");
    sys3(94, 7, 0, 0);                                            /* exit_group(7) */
}
__asm__(".globl _start\n_start:\n\tmov x0, sp\n\tbl _start_c\n\tbrk #0\n");
