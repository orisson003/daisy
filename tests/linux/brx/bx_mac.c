/* the Mac side of tests/linux/brx/bx.h */
#include "bx.h"
long double bx_ldmul(long double a, double b) { return a * b; }
bx_vec3 bx_vadd(bx_vec3 a, bx_vec3 b) { bx_vec3 r = {a.x + b.x, a.y + b.y, a.z + b.z}; return r; }
bx_pair bx_swap(bx_pair p) { bx_pair r = {p.b, p.a}; return r; }
bx_dl bx_dlmix(bx_dl a, double k) { bx_dl r = {a.d * k, a.l + (long)k}; return r; }
bx_fi bx_fimix(bx_fi a, int k) { bx_fi r = {a.f * 2, a.i + k}; return r; }
bx_big bx_bigmake(long seed) { bx_big r; for (int k = 0; k < 5; k++) r.v[k] = seed * (k + 1); return r; }
long bx_bigsum(long k, bx_big b, double s) { long t = 0; for (int j = 0; j < 5; j++) t += b.v[j]; return t * k + (long)s; }
float bx_fmix(int a, float b, long c, double d) { return (float)(a + b + c + d); }
long bx_sum9(long a, long b, long c, long d, long e, long f, long g, long h, int i) { return a + b + c + d + e + f + g + h + 100 * i; }
