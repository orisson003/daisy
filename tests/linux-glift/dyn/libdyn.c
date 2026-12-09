/* the package's own library of tests/linux-glift/dyn (no C library): what the build-time linker relocates for riscv64
   and ppc64le - TLS through __tls_get_addr (each psABI's DTPREL bias), data through the GOT, an init, an ifunc, a
   pointer table in data */
__thread long tcount = 5;
long shared_counter = 7;
long lib_inited;
static void init(void) { lib_inited = 42; }
__attribute__((section(".init_array"), used)) static void (*const init_p)(void) = init;
long lib_add(long a, long b) { tcount += a; return tcount + b; }
static long twice(long x) { return 2 * x; }
static long thrice(long x) { return 3 * x; }
/* an ifunc (IRELATIVE): the resolver gets AT_HWCAP, which is never 0 on these routes */
static long (*resolve(unsigned long hwcap))(long) { return hwcap ? thrice : twice; }
long pick(long) __attribute__((ifunc("resolve")));
static long (*const table[])(long) = {twice, thrice};
long via_table(int k, long x) { return table[k & 1](x); }
