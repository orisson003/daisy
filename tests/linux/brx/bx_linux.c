/* only for linking the Linux program: DAISY replaces this library with its bridge stub */
#include "bx.h"
long double bx_ldmul(long double a, double b) { (void)b; return a; }
bx_vec3 bx_vadd(bx_vec3 a, bx_vec3 b) { (void)b; return a; }
bx_pair bx_swap(bx_pair p) { return p; }
bx_dl bx_dlmix(bx_dl a, double k) { (void)k; return a; }
bx_fi bx_fimix(bx_fi a, int k) { (void)k; return a; }
bx_big bx_bigmake(long seed) { bx_big r = {{seed}}; return r; }
long bx_bigsum(long k, bx_big b, double s) { (void)b; (void)s; return k; }
float bx_fmix(int a, float b, long c, double d) { (void)b; (void)c; (void)d; return (float)a; }
long bx_sum9(long a, long b, long c, long d, long e, long f, long g, long h, int i) { return a + b + c + d + e + f + g + h + i; }
