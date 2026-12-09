/* tests/linux-glift/dyn: a riscv64 or ppc64le program that links libwayland-client (no C library). The package does
   not carry the library: the build gives it the absent stand-in (tools/elf2mac.py elf_so), whose functions answer 0
   and whose data is zero, so it prints "wl 0 0" and exits 9. */
struct wl_interface { const char *name; int version; int n[4]; void *p[2]; };
extern const struct wl_interface wl_registry_interface;
void *wl_display_connect(const char *);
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
void _start(void) {
    char m[] = "wl ? ?\n";
    m[3] = wl_display_connect(0) ? '1' : '0';
    m[5] = '0' + wl_registry_interface.version;
    sys3(NR_WRITE, 1, (long)m, 7);
    sys3(NR_EXIT_GROUP, 9, 0, 0);
    for (;;) {}
}
