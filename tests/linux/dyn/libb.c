/* libb.so for tests/linux/build.sh (the build-time linker): a library other libraries and the program depend on.
   Two versions of one function (b_func@LIBB_1 and the default b_func@@LIBB_2), a constructor that takes the next
   number in the start-up order, a TLS variable reached the general-dynamic way (__tls_get_addr), data and a pointer
   table (R_X86_64_RELATIVE). */
/* volatile: otherwise the compiler runs the constructor at compile time (its result is a constant) and drops it */
volatile int counter_b;
int next_order(void) { return ++counter_b; }
int b_init_seen;
__attribute__((constructor)) static void b_init(void) { b_init_seen = next_order(); }
int b_func_1(void) { return 1; }
int b_func_2(void) { return 2; }
__asm__(".symver b_func_1, b_func@LIBB_1");
__asm__(".symver b_func_2, b_func@@LIBB_2");
__thread int b_tls = 5;
int b_tls_get(void) { return b_tls; }
int *b_tls_addr(void) { return &b_tls; }
int b_data = 77;
const char *b_names[] = {"zero", "one"};
