/* A library the bridge answers with the Mac's own (tests/linux-a64/dyn): one function per AAPCS64 difference the
   bridge carries between Linux arm64 and the Mac. */
typedef struct { float x, y, z; } br_vec3;          /* a floating-point aggregate of three floats: s0-s2 */
typedef struct { double a, b; } br_pair;             /* of two doubles: d0-d1 */
typedef struct { long v[5]; } br_big;                /* 40 bytes: returned through x8 */
extern long double br_ldmul(long double a, double b);    /* binary128 on Linux, a double on the Mac */
extern br_vec3 br_vadd(br_vec3 a, br_vec3 b);
extern br_pair br_swap(br_pair p);
extern br_big br_bigmake(long seed);
extern long br_sum9(long a, long b, long c, long d, long e, long f, long g, long h, int i);   /* the ninth on the stack */
extern int br_format(char *out, int n, const char *fmt, ...);   /* variadic: registers on Linux, the stack on the Mac */
