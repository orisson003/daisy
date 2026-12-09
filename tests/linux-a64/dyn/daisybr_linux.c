/* only for linking the Linux program (tests/linux-a64/dyn/build.sh): DAISY replaces this library with its bridge stub */
#include "daisybr.h"
long double br_ldmul(long double a, double b) { (void)a; (void)b; return 0; }
br_vec3 br_vadd(br_vec3 a, br_vec3 b) { (void)b; return a; }
br_pair br_swap(br_pair p) { return p; }
br_big br_bigmake(long seed) { br_big r = {{seed}}; return r; }
long br_sum9(long a, long b, long c, long d, long e, long f, long g, long h, int i) { return a + b + c + d + e + f + g + h + i; }
int br_format(char *out, int n, const char *fmt, ...) { (void)out; (void)n; (void)fmt; return 0; }
