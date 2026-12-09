/* A library the bridge answers with the Mac's own, for an x86-64 Linux program (tests/linux/brx): one function per
   SysV case the bridge carries to the Mac's ABI. */
typedef struct { float x, y, z; } bx_vec3;          /* two SSE eightbytes; three floats on Apple arm64 */
typedef struct { double a, b; } bx_pair;             /* two SSE eightbytes */
typedef struct { double d; long l; } bx_dl;          /* SSE then INTEGER */
typedef struct { float f; int i; } bx_fi;            /* one eightbyte, mixed: INTEGER */
typedef struct { long v[5]; } bx_big;                /* 40 bytes: memory */
extern long double bx_ldmul(long double a, double b);
extern bx_vec3 bx_vadd(bx_vec3 a, bx_vec3 b);
extern bx_pair bx_swap(bx_pair p);
extern bx_dl bx_dlmix(bx_dl a, double k);
extern bx_fi bx_fimix(bx_fi a, int k);
extern bx_big bx_bigmake(long seed);
extern long bx_bigsum(long k, bx_big b, double s);
extern float bx_fmix(int a, float b, long c, double d);
extern long bx_sum9(long a, long b, long c, long d, long e, long f, long g, long h, int i);
