/* liba.so for tests/linux/build.sh: needs libb.so. Calls both versions of b_func (the old one by an explicit
   b_func@LIBB_1 reference), reads libb's TLS variable the initial-exec way (R_X86_64_TPOFF64), has its own TLS
   variable, an ifunc whose resolver must run at start-up, a constructor that must run after libb's, and a data
   pointer to a function in libb (bound by name). */
extern int b_func(void);
extern int b_func_v1(void);
__asm__(".symver b_func_v1, b_func@LIBB_1");
extern int next_order(void);
extern __thread int b_tls __attribute__((tls_model("initial-exec")));
int a_init_seen;
__attribute__((constructor)) static void a_init(void) { a_init_seen = next_order(); }
int a_v1(void) { return b_func_v1(); }
int a_v2(void) { return b_func(); }
int a_b_tls_ie(void) { return b_tls; }
__thread int a_tls = 9;
int a_tls_inc(void) { return ++a_tls; }
static int impl1(void) { return 10; }
static int impl2(void) { return 20; }
static int (*resolve_a(void))(void) { return impl1 == impl2 ? impl1 : impl2; }
int a_ifunc(void) __attribute__((ifunc("resolve_a")));
int (*a_fp)(void) = b_func;
