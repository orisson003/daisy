/* fxsave/fxrstor and xsave/xrstor in a static x86-64 Linux program with no C library (tests/linux/build.sh). These save
   and restore the whole x87 + SSE (+ AVX) state; glibc's lazy-binding resolver (_dl_runtime_resolve_fxsave) runs one
   pair on every first call of a library function, and a context switch in a user-space thread library runs them too.
   - fxsave64 writes the 512-byte layout: fcw at 0, the abridged tag at 4 (one bit per register in use), mxcsr at 24,
     st(0) as an 80-bit value at 32 (1.5: exponent 0x3fff, mantissa 0xc000000000000000), xmm3 at 160 + 48
   - fxrstor64 brings xmm3, xmm9, mxcsr and the x87 stack back after the program wrote over them
   - xsave64 with edx:eax = 3 sets XSTATE_BV bits 0 and 1 in the header at 512; xrstor64 of a header with bit 1 clear
     puts the SSE registers to their initial state (zero), which is how the instruction is defined
   The last line and exit status 42 are what the check compares; any line with BAD fails it. */
typedef unsigned long u64;
typedef unsigned char u8;

static long sc(long n, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return r;
}
static u64 len(const char *s) { u64 n = 0; while (s[n]) n++; return n; }
static void out(const char *s) { sc(1, 1, (long)s, (long)len(s), 0, 0, 0); }
static void check(int ok, const char *what) { out(ok ? "" : "BAD "); out(what); out("\n"); }
static u64 q(const u8 *p) { u64 v = 0; for (int k = 7; k >= 0; k--) v = v << 8 | p[k]; return v; }

static u8 area[1024] __attribute__((aligned(64)));
static u8 area2[1024] __attribute__((aligned(64)));

void _start_c(long *sp) {
    (void)sp;
    static const u64 a3[2] = {0x1111222233334444ul, 0x5555666677778888ul}, a9[2] = {0x0123456789abcdeful, 0xfedcba9876543210ul};
    static const double one_half = 1.5;
    u64 r3[2], r9[2]; unsigned mx = 0;
    for (int k = 0; k < 1024; k++) area[k] = 0xee, area2[k] = 0;
    /* one value on the x87 stack, known xmm3/xmm9 and mxcsr (round toward zero: 0x7f80), then save */
    __asm__ volatile("fninit\n fldl %[h]\n movdqu %[a], %%xmm3\n movdqu %[b], %%xmm9\n"
                     "movl $0x7f80, -4(%%rsp)\n ldmxcsr -4(%%rsp)\n fxsave64 %[ar]"
                     : [ar] "=m"(area) : [h] "m"(one_half), [a] "m"(a3), [b] "m"(a9) : "xmm3", "xmm9", "memory");
    check((area[0] | area[1] << 8) == 0x37f, "fxsave: fcw 0x37f at 0");
    check(area[4] == 0x80, "fxsave: abridged tag 0x80 (one register in use, physical 7)");
    check((area[24] | area[25] << 8) == 0x7f80, "fxsave: mxcsr 0x7f80 at 24");
    check(q(area + 32) == 0xc000000000000000ul && (area[40] | area[41] << 8) == 0x3fff, "fxsave: st(0) = 1.5 as 80 bits at 32");
    check(q(area + 160 + 48) == a3[0] && q(area + 168 + 48) == a3[1], "fxsave: xmm3 at 208");
    check(q(area + 160 + 144) == a9[0], "fxsave: xmm9 at 304");
    /* clobber all of it, restore, read back */
    __asm__ volatile("pxor %%xmm3, %%xmm3\n pxor %%xmm9, %%xmm9\n movl $0x1f80, -4(%%rsp)\n ldmxcsr -4(%%rsp)\n fninit\n"
                     "fxrstor64 %[ar]\n movdqu %%xmm3, %[o3]\n movdqu %%xmm9, %[o9]\n stmxcsr -4(%%rsp)\n movl -4(%%rsp), %[mx]"
                     : [o3] "=m"(r3), [o9] "=m"(r9), [mx] "=r"(mx) : [ar] "m"(area) : "xmm3", "xmm9", "memory");
    double top = 0; __asm__ volatile("fstpl %0" : "=m"(top));
    check(r3[0] == a3[0] && r3[1] == a3[1], "fxrstor: xmm3 back");
    check(r9[0] == a9[0] && r9[1] == a9[1], "fxrstor: xmm9 back");
    check(mx == 0x7f80, "fxrstor: mxcsr back");
    check(top == 1.5, "fxrstor: st(0) = 1.5 back");
    __asm__ volatile("movl $0x1f80, -4(%%rsp)\n ldmxcsr -4(%%rsp)\n fninit" ::: "memory");
    /* xsave of x87 + SSE sets their XSTATE_BV bits; an xrstor of SSE whose bit is clear zeroes the registers */
    __asm__ volatile("movdqu %[a], %%xmm3\n mov $3, %%eax\n xor %%edx, %%edx\n xsave64 %[ar]"
                     : [ar] "=m"(area2) : [a] "m"(a3) : "rax", "rdx", "xmm3", "memory");
    check((q(area2 + 512) & 3) == 3, "xsave: XSTATE_BV has x87 and SSE");
    check(q(area2 + 160 + 48) == a3[0], "xsave: xmm3 at 208");
    area2[512] &= ~2;
    __asm__ volatile("mov $2, %%eax\n xor %%edx, %%edx\n xrstor64 %[ar]\n movdqu %%xmm3, %[o3]"
                     : [o3] "=m"(r3) : [ar] "m"(area2) : "rax", "rdx", "xmm3", "memory");
    check(r3[0] == 0 && r3[1] == 0, "xrstor: SSE not in XSTATE_BV -> xmm3 initialised to zero");
    __asm__ volatile("mov $3, %%eax\n xor %%edx, %%edx\n xsave64 %[ar]" : [ar] "=m"(area2) : : "rax", "rdx", "memory");
    __asm__ volatile("movdqu %[a], %%xmm3\n mov $2, %%eax\n xor %%edx, %%edx\n xsave64 %[ar]\n pxor %%xmm3, %%xmm3\n xrstor64 %[ar]\n movdqu %%xmm3, %[o3]"
                     : [o3] "=m"(r3), [ar] "+m"(area2) : [a] "m"(a3) : "rax", "rdx", "xmm3", "memory");
    check(r3[0] == a3[0] && r3[1] == a3[1], "xsave/xrstor: xmm3 round trip");
    out("done\n");
    sc(231, 42, 0, 0, 0, 0, 0);
}
__asm__(".text\n.globl _start\n_start:\n  xor %ebp, %ebp\n  mov %rsp, %rdi\n  and $-16, %rsp\n  call _start_c\n  hlt\n");
