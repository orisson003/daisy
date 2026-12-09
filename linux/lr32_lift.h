/* What C lifted from 32-bit ARM code calls (tools/a32lift/la32.py). Every helper is the ARM Architecture Reference
   Manual's pseudocode for the same operation (Shift_C, AddWithCarry, the saturating and lane operations), written so
   clang folds the constant cases. */
#pragma once
#include "lr32_cpu.h"
#include <math.h>
#include <string.h>

void lr32_go(cpu_t *c);                                                    /* the dispatcher: c->r[15] is the key */
__attribute__((noreturn)) void lr32_unlifted(cpu_t *c, uint32_t at, const char *what);
void lr32_trap(cpu_t *c, uint32_t key, int sig);                           /* udf (SIGILL), bkpt (SIGTRAP) */
int lr32_svc(cpu_t *c);                                                    /* 1: control moved (c->r[15]) */
uint32_t lr32_ldrex(uint8_t *M, uint32_t a, int bits);
uint32_t lr32_strex(uint8_t *M, uint32_t a, uint32_t v, int bits);         /* 0: stored */
uint64_t lr32_ldrex64(uint8_t *M, uint32_t a);
uint32_t lr32_strex64(uint8_t *M, uint32_t a, uint64_t v);
void lr32_clrex(void);
void lr32_fpscr(cpu_t *c);                                                 /* after vmsr: the host's rounding mode */
extern volatile int lx32_sig_flag;

static inline uint32_t lr_ld32(const uint8_t *M, uint32_t a) { uint32_t v; memcpy(&v, M + a, 4); return v; }
static inline uint16_t lr_ld16(const uint8_t *M, uint32_t a) { uint16_t v; memcpy(&v, M + a, 2); return v; }
static inline uint64_t lr_ld64(const uint8_t *M, uint32_t a) {
    /* two words: a doubleword access needs only word alignment, and may cross the window's wrap */
    return (uint64_t)lr_ld32(M, a) | (uint64_t)lr_ld32(M, a + 4u) << 32;
}
static inline void lr_st32(uint8_t *M, uint32_t a, uint32_t v) { memcpy(M + a, &v, 4); }
static inline void lr_st16(uint8_t *M, uint32_t a, uint16_t v) { memcpy(M + a, &v, 2); }
static inline void lr_st64(uint8_t *M, uint32_t a, uint64_t v) { lr_st32(M, a, (uint32_t)v); lr_st32(M, a + 4u, (uint32_t)(v >> 32)); }

static inline uint32_t lr_ror(uint32_t v, uint32_t n) { n &= 31; return n ? (v >> n) | (v << (32 - n)) : v; }
/* Shift_C: t 0 lsl, 1 lsr, 2 asr, 3 ror, 4 rrx; n is the amount (an immediate's, or a register's bottom byte); *cy is
   C on entry and the shifter's carry out on return (unchanged for an amount of 0) */
static inline uint32_t lr_sh(uint32_t v, int t, uint32_t n, uint32_t *cy) {
    if (t == 4) { uint32_t r = (*cy << 31) | (v >> 1); *cy = v & 1u; return r; }
    if (n == 0) return v;
    switch (t) {
    case 0: if (n < 32) { *cy = (v >> (32 - n)) & 1u; return v << n; } *cy = n == 32 ? (v & 1u) : 0u; return 0;
    case 1: if (n < 32) { *cy = (v >> (n - 1)) & 1u; return v >> n; } *cy = n == 32 ? v >> 31 : 0u; return 0;
    case 2: if (n < 32) { *cy = (v >> (n - 1)) & 1u; return (uint32_t)((int32_t)v >> n); } *cy = v >> 31; return (v >> 31) ? 0xffffffffu : 0;
    default: { uint32_t r = lr_ror(v, n); *cy = r >> 31; return r; }
    }
}
/* AddWithCarry */
static inline uint32_t lr_awc(uint32_t a, uint32_t b, uint32_t cin, uint32_t *N, uint32_t *Z, uint32_t *C, uint32_t *V) {
    uint64_t u = (uint64_t)a + b + cin; uint32_t r = (uint32_t)u;
    int64_t s = (int64_t)(int32_t)a + (int32_t)b + (int32_t)cin;
    *N = r >> 31; *Z = r == 0; *C = (uint32_t)(u >> 32); *V = s != (int64_t)(int32_t)r;
    return r;
}
static inline uint32_t lr_rbit(uint32_t v) {
    v = (v >> 1 & 0x55555555u) | (v & 0x55555555u) << 1; v = (v >> 2 & 0x33333333u) | (v & 0x33333333u) << 2;
    v = (v >> 4 & 0x0f0f0f0fu) | (v & 0x0f0f0f0fu) << 4; return __builtin_bswap32(v);
}
static inline uint32_t lr_rev16(uint32_t v) { return (v >> 8 & 0x00ff00ffu) | (v & 0x00ff00ffu) << 8; }
static inline uint32_t lr_add16(uint32_t a, uint32_t b) { return ((a + b) & 0xffffu) | (((a >> 16) + (b >> 16)) & 0xffffu) << 16; }
static inline uint32_t lr_qadd(uint32_t a, uint32_t b, uint32_t *q) {
    int64_t s = (int64_t)(int32_t)a + (int32_t)b;
    if (s > 0x7fffffffll) { *q = 1; return 0x7fffffffu; } if (s < -0x80000000ll) { *q = 1; return 0x80000000u; } return (uint32_t)s;
}
static inline uint32_t lr_qsub(uint32_t a, uint32_t b, uint32_t *q) {
    int64_t s = (int64_t)(int32_t)a - (int32_t)b;
    if (s > 0x7fffffffll) { *q = 1; return 0x7fffffffu; } if (s < -0x80000000ll) { *q = 1; return 0x80000000u; } return (uint32_t)s;
}
/* byte and halfword lanes (ARMv6 SIMD): GE bit k for byte k, bits 1:0 / 3:2 for the halves */
#define LR_LANES8(name, expr, ge_expr) static inline uint32_t lr_##name(uint32_t a, uint32_t b, uint32_t *ge) { \
    uint32_t r = 0, g = 0; for (int k = 0; k < 4; k++) { uint32_t x = (a >> (8 * k)) & 0xffu, y = (b >> (8 * k)) & 0xffu; \
    int32_t sx = (int8_t)x, sy = (int8_t)y; (void)sx; (void)sy; int32_t v = (expr); if (ge_expr) g |= 1u << k; \
    r |= ((uint32_t)v & 0xffu) << (8 * k); } if (ge) *ge = g; return r; }
LR_LANES8(uadd8, (int32_t)(x + y), x + y >= 0x100)
LR_LANES8(usub8, (int32_t)(x - y), x >= y)
LR_LANES8(sadd8, sx + sy, sx + sy >= 0)
LR_LANES8(ssub8, sx - sy, sx - sy >= 0)
static inline uint32_t lr_uqadd8_(uint32_t x, uint32_t y) { return x + y > 0xff ? 0xff : x + y; }
static inline uint32_t lr_uqadd8(uint32_t a, uint32_t b, uint32_t *ge) {
    (void)ge; uint32_t r = 0; for (int k = 0; k < 4; k++) r |= lr_uqadd8_((a >> 8 * k) & 0xffu, (b >> 8 * k) & 0xffu) << 8 * k; return r;
}
static inline uint32_t lr_uqsub8(uint32_t a, uint32_t b, uint32_t *ge) {
    (void)ge; uint32_t r = 0;
    for (int k = 0; k < 4; k++) { uint32_t x = (a >> 8 * k) & 0xffu, y = (b >> 8 * k) & 0xffu; r |= (x > y ? x - y : 0) << 8 * k; }
    return r;
}
static inline uint32_t lr_uhadd8(uint32_t a, uint32_t b, uint32_t *ge) {
    (void)ge; uint32_t r = 0; for (int k = 0; k < 4; k++) r |= ((((a >> 8 * k) & 0xffu) + ((b >> 8 * k) & 0xffu)) >> 1) << 8 * k; return r;
}
#define LR_LANES16(name, expr, ge_expr) static inline uint32_t lr_##name(uint32_t a, uint32_t b, uint32_t *ge) { \
    uint32_t r = 0, g = 0; for (int k = 0; k < 2; k++) { uint32_t x = (a >> (16 * k)) & 0xffffu, y = (b >> (16 * k)) & 0xffffu; \
    int32_t sx = (int16_t)x, sy = (int16_t)y; (void)sx; (void)sy; int32_t v = (expr); if (ge_expr) g |= 3u << (2 * k); \
    r |= ((uint32_t)v & 0xffffu) << (16 * k); } if (ge) *ge = g; return r; }
LR_LANES16(uadd16, (int32_t)(x + y), x + y >= 0x10000)
LR_LANES16(usub16, (int32_t)(x - y), x >= y)
LR_LANES16(sadd16, sx + sy, sx + sy >= 0)
LR_LANES16(ssub16, sx - sy, sx - sy >= 0)
static inline uint32_t lr_sel(uint32_t n, uint32_t m, uint32_t ge) {
    uint32_t r = 0; for (int k = 0; k < 4; k++) r |= (((ge >> k) & 1u) ? n : m) & (0xffu << 8 * k); return r;
}
static inline uint32_t lr_usad8(uint32_t a, uint32_t b) {
    uint32_t s = 0; for (int k = 0; k < 4; k++) { int d = (int)((a >> 8 * k) & 0xffu) - (int)((b >> 8 * k) & 0xffu); s += (uint32_t)(d < 0 ? -d : d); }
    return s;
}

/* VFP: the s and d registers as numbers */
static inline float lr_gs(const cpu_t *c, int k) { float f; memcpy(&f, &c->vf.s[k], 4); return f; }
static inline double lr_gd(const cpu_t *c, int k) { double d; memcpy(&d, &c->vf.d[k], 8); return d; }
static inline void lr_ps(cpu_t *c, int k, float f) { memcpy(&c->vf.s[k], &f, 4); }
static inline void lr_pd(cpu_t *c, int k, double d) { memcpy(&c->vf.d[k], &d, 8); }
/* VCMP: FPSCR's NZCV (bits 31-28): less 1000, equal 0110, greater 0010, unordered 0011 */
static inline uint32_t lr_fcmp(double a, double b) {
    if (a != a || b != b) return 0x30000000u;
    return a < b ? 0x80000000u : a == b ? 0x60000000u : 0x20000000u;
}
static inline uint32_t lr32_round_mode(const cpu_t *c) { return (c->fpscr >> 22) & 3u; }   /* 0 nearest, 1 +inf, 2 -inf, 3 zero */
static inline double lr_round(double v, uint32_t mode) {
    switch (mode) { case 0: return rint(v); case 1: return ceil(v); case 2: return floor(v); default: return trunc(v); }
}
/* FPToFixed to 32 bits: rounded by mode, saturated, NaN gives 0 (a C cast is undefined there) */
static inline uint32_t lr_f2s(double v, uint32_t mode) {
    if (v != v) return 0; v = lr_round(v, mode);
    return v >= 2147483647.0 ? 0x7fffffffu : v <= -2147483648.0 ? 0x80000000u : (uint32_t)(int32_t)v;
}
static inline uint32_t lr_f2u(double v, uint32_t mode) {
    if (v != v) return 0; v = lr_round(v, mode);
    return v >= 4294967295.0 ? 0xffffffffu : v <= 0.0 ? 0u : (uint32_t)v;
}
