/* the Mac side of tests/linux-a64/dyn/daisybr.h: a dylib the bridge calls with the Mac's own conventions */
#include <stdarg.h>
#include <stdio.h>
#include "daisybr.h"
long double br_ldmul(long double a, double b) { return a * b; }
br_vec3 br_vadd(br_vec3 a, br_vec3 b) { br_vec3 r = {a.x + b.x, a.y + b.y, a.z + b.z}; return r; }
br_pair br_swap(br_pair p) { br_pair r = {p.b, p.a}; return r; }
br_big br_bigmake(long seed) { br_big r; for (int k = 0; k < 5; k++) r.v[k] = seed * (k + 1); return r; }
long br_sum9(long a, long b, long c, long d, long e, long f, long g, long h, int i) { return a + b + c + d + e + f + g + h + 100 * i; }
int br_format(char *out, int n, const char *fmt, ...) { va_list ap; va_start(ap, fmt); int r = vsnprintf(out, (size_t)n, fmt, ap); va_end(ap); return r; }
