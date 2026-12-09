/* the package's own library of tests/linux-a64/dyn (no C library): what the build-time linker relocates for arm64 */
__thread long tcount = 5;                     /* its own TLS, read through a TLS descriptor (R_AARCH64_TLSDESC) */
long shared_counter = 7;                      /* data the program reads through its GOT (GLOB_DAT) */
long lib_inited;
static void init(void) { lib_inited = 42; }
__attribute__((section(".init_array"), used)) static void (*const init_p)(void) = init;
long lib_add(long a, long b) { tcount += a; return tcount + b; }
static long twice(long x) { return 2 * x; }
static long thrice(long x) { return 3 * x; }
/* an ifunc (R_AARCH64_IRELATIVE): the resolver gets AT_HWCAP | _IFUNC_ARG_HWCAP and picks by AES (bit 3) */
static long (*resolve(unsigned long hwcap))(long) { return (hwcap & 8) ? thrice : twice; }
long pick(long) __attribute__((ifunc("resolve")));
static long (*const table[])(long) = {twice, thrice};   /* pointers in data: RELATIVE */
long via_table(int k, long x) { return table[k & 1](x); }
