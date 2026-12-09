/* A dynamic x86-64 Linux program (PIE, PT_INTERP, DT_NEEDED liba.so libb.so) with no C library, for the build-time
   linker (tools/elf2mac.py Link, tests/linux/build.sh). What ld.so would have done must already be true when _start
   runs: symbols bound by name and version, the start-up functions run in order (this program's preinit array, then
   libb's constructor, then liba's), IRELATIVE resolved, every module's TLS block in place. */
typedef unsigned long u64;
static long sc(long n, long a, long b, long c) {
    long r; __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory"); return r;
}
static u64 len(const char *s) { u64 n = 0; while (s[n]) n++; return n; }
static void out(const char *s) { sc(1, 1, (long)s, (long)len(s)); }
static void num(long v) {
    char b[24]; int k = 23; b[k] = 0; int neg = v < 0; u64 u = neg ? -(u64)v : (u64)v;
    do { b[--k] = (char)('0' + u % 10); u /= 10; } while (u);
    if (neg) b[--k] = '-';
    out(b + k);
}
static void check(int ok, const char *what) { out(ok ? "" : "BAD "); out(what); out("\n"); }

extern int a_v1(void), a_v2(void), a_b_tls_ie(void), a_tls_inc(void), a_ifunc(void), b_tls_get(void), *b_tls_addr(void), next_order(void);
extern int a_init_seen, b_init_seen, b_data;
extern int (*a_fp)(void);
extern const char *b_names[];
__thread int e_tls = 3;
static int pre_seen;
static void pre(void) { pre_seen = next_order(); }
__attribute__((section(".preinit_array"), used)) static void (*const preinit[])(void) = {pre};

void _start_c(void) {
    out("order: preinit "); num(pre_seen); out(", libb "); num(b_init_seen); out(", liba "); num(a_init_seen); out("\n");
    check(pre_seen == 1 && b_init_seen == 2 && a_init_seen == 3, "start-up order: the program's preinit, then libb, then liba (which needs libb)");
    check(a_v1() == 1 && a_v2() == 2, "b_func@LIBB_1 and b_func@@LIBB_2 bound by version");
    check(a_fp() == 2, "a data pointer in liba to b_func, bound by name");
    check(a_ifunc() == 20, "an ifunc's resolver ran at start-up");
    check(e_tls == 3, "the program's own TLS (local-exec, fs-relative)");
    check(b_tls_get() == 5 && *b_tls_addr() == 5, "libb's TLS through __tls_get_addr");
    *b_tls_addr() = 6;
    check(a_b_tls_ie() == 6, "liba reads the same libb TLS word the initial-exec way");
    check(a_tls_inc() == 10 && a_tls_inc() == 11, "liba's own TLS block");
    check(b_data == 77 && b_names[1][0] == 'o' && b_names[1][1] == 'n', "libb's data and its relocated pointer table");
    out("done\n");
    sc(231, 42, 0, 0);
}
__asm__(".text\n.globl _start\n_start:\n  xor %ebp, %ebp\n  and $-16, %rsp\n  call _start_c\n  hlt\n");
