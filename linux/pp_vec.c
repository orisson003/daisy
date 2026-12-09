/* The vector (AltiVec/VMX), VSX and floating-point status instructions of a lifted ppc64le program
   (tools/glift/ppc64.py calls pp_vx and pp_vmem with the operation's number from linux/pp_vec_ops.h).

   A VSR in la_cpu is the 128-bit value of the register, little-endian in memory: big-endian element i of n is at byte
   16 - (i + 1) * (16 / n). Every operation reads its sources into copies first (a target may be a source). Results
   follow the ISA 2.07 definitions; where the ISA leaves a part undefined (the low doubleword after a scalar VSX
   operation, the high word after xscvdpsxws) this file writes 0, and says so where it matters. Floating point runs on
   the host's units: the rounding mode is the program's (FPSCR[RN], set through pp_mtfsf), the sticky exception bits
   are the host's flags (read through pp_mffs). */
#include "pp_cpu.h"
#include "pp_vec_ops.h"
#include <fenv.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <mach/mach_time.h>

typedef struct { uint8_t b[16]; } V;
#define VR(n) ((V *)(void *)c->vsr[(n) & 63])
static inline uint8_t GB(const V *v, int i) { return v->b[15 - i]; }
static inline void SB(V *v, int i, uint64_t x) { v->b[15 - i] = (uint8_t)x; }
static inline uint16_t GH(const V *v, int i) { uint16_t x; memcpy(&x, v->b + 14 - 2 * i, 2); return x; }
static inline void SH(V *v, int i, uint64_t x) { uint16_t y = (uint16_t)x; memcpy(v->b + 14 - 2 * i, &y, 2); }
static inline uint32_t GW(const V *v, int i) { uint32_t x; memcpy(&x, v->b + 12 - 4 * i, 4); return x; }
static inline void SW(V *v, int i, uint64_t x) { uint32_t y = (uint32_t)x; memcpy(v->b + 12 - 4 * i, &y, 4); }
static inline uint64_t GD(const V *v, int i) { uint64_t x; memcpy(&x, v->b + 8 - 8 * i, 8); return x; }
static inline void SD(V *v, int i, uint64_t x) { memcpy(v->b + 8 - 8 * i, &x, 8); }
static inline float GF(const V *v, int i) { uint32_t x = GW(v, i); float f; memcpy(&f, &x, 4); return f; }
static inline void SF(V *v, int i, float f) { uint32_t x; memcpy(&x, &f, 4); SW(v, i, x); }
static inline double GDF(const V *v, int i) { uint64_t x = GD(v, i); double f; memcpy(&f, &x, 8); return f; }
static inline void SDF(V *v, int i, double f) { uint64_t x; memcpy(&x, &f, 8); SD(v, i, x); }
static inline unsigned __int128 G128(const V *v) { unsigned __int128 x; memcpy(&x, v->b, 16); return x; }
static inline void S128(V *v, unsigned __int128 x) { memcpy(v->b, &x, 16); }

static int64_t sats(la_cpu *c, int64_t v, int bits) {
    int64_t hi = (1ll << (bits - 1)) - 1, lo = -hi - 1;
    if (v > hi) { c->vscr |= 1; return hi; }
    if (v < lo) { c->vscr |= 1; return lo; }
    return v;
}
static uint64_t satu(la_cpu *c, int64_t v, int bits) {
    int64_t hi = (int64_t)((1ull << bits) - 1);
    if (v > hi) { c->vscr |= 1; return (uint64_t)hi; }
    if (v < 0) { c->vscr |= 1; return 0; }
    return (uint64_t)v;
}
/* float -> integer as POWER converts: saturated, NaN to the most negative (signed) or 0 (unsigned) */
static int64_t cvs(double d, int bits) {
    double hi = ldexp(1.0, bits - 1);
    int64_t lo = bits == 64 ? INT64_MIN : -(1ll << (bits - 1));
    if (isnan(d) || d < -hi) return lo;
    if (d >= hi) return (int64_t)((1ull << (bits - 1)) - 1);
    return (int64_t)d;
}
static uint64_t cvu(double d, int bits) {
    if (isnan(d) || d <= -1.0) return 0;
    if (d >= ldexp(1.0, bits)) return bits == 64 ? ~0ull : (1ull << bits) - 1;
    return d < 0 ? 0 : (uint64_t)d;
}
static double maxd(double a, double b, int mx) {
    if (isnan(a)) return a; if (isnan(b)) return b;
    if (a == 0 && b == 0) return mx ? (signbit(a) ? b : a) : (signbit(a) ? a : b);
    return mx ? (a > b ? a : b) : (a < b ? a : b);
}
static int cmpnib(double a, double b) { return isnan(a) || isnan(b) ? 1 : a < b ? 8 : a > b ? 4 : 2; }
#define MAP(n, set, expr) for (int i = 0; i < (n); i++) set(&R, i, (expr))
#define CMP(n, get, ty, op) do { int all = 1, none = 1; for (int i = 0; i < (n); i++) { int t_ = (ty)get(&A, i) op (ty)get(&B, i); \
        all &= t_; none &= !t_; set_all(&R, n, i, t_); } c->vtmp = (uint8_t)((all << 3) | (none << 1)); } while (0)
static void set_all(V *r, int n, int i, int on) {
    int w = 16 / n; memset(r->b + 16 - (i + 1) * w, on ? 0xff : 0, (size_t)w);
}
#define FCMP(n, get, op) do { int all = 1, none = 1; for (int i = 0; i < (n); i++) { int t_ = get(&A, i) op get(&B, i); \
        all &= t_; none &= !t_; set_all(&R, n, i, t_); } c->vtmp = (uint8_t)((all << 3) | (none << 1)); } while (0)

static __attribute__((noreturn)) void unknown(la_cpu *c, int op) {
    char why[96]; snprintf(why, sizeof why, "ppc64le %s has no semantics here", op >= 0 && op < PPV_COUNT ? ppv_names[op] : "?");
    la_unlifted(c, c->pc, why);
}

void pp_vx(la_cpu *c, int op, int t, int a, int b, int x) {
    V A = *VR(a), B = *VR(b), C = *VR(x), T = *VR(t), R;
    memset(&R, 0, sizeof R);
    unsigned __int128 qa = G128(&A), qb = G128(&B), qc = G128(&C);
    switch (op) {
    /* integer add and subtract, modular and saturating */
    case PPV_vaddubm: MAP(16, SB, GB(&A, i) + GB(&B, i)); break;
    case PPV_vadduhm: MAP(8, SH, GH(&A, i) + GH(&B, i)); break;
    case PPV_vadduwm: MAP(4, SW, (uint64_t)GW(&A, i) + GW(&B, i)); break;
    case PPV_vaddudm: MAP(2, SD, GD(&A, i) + GD(&B, i)); break;
    case PPV_vadduqm: S128(&R, qa + qb); break;
    case PPV_vsububm: MAP(16, SB, GB(&A, i) - GB(&B, i)); break;
    case PPV_vsubuhm: MAP(8, SH, GH(&A, i) - GH(&B, i)); break;
    case PPV_vsubuwm: MAP(4, SW, (uint64_t)GW(&A, i) - GW(&B, i)); break;
    case PPV_vsubudm: MAP(2, SD, GD(&A, i) - GD(&B, i)); break;
    case PPV_vsubuqm: S128(&R, qa - qb); break;
    case PPV_vaddubs: MAP(16, SB, satu(c, (int64_t)GB(&A, i) + GB(&B, i), 8)); break;
    case PPV_vadduhs: MAP(8, SH, satu(c, (int64_t)GH(&A, i) + GH(&B, i), 16)); break;
    case PPV_vadduws: MAP(4, SW, satu(c, (int64_t)GW(&A, i) + GW(&B, i), 32)); break;
    case PPV_vaddsbs: MAP(16, SB, sats(c, (int64_t)(int8_t)GB(&A, i) + (int8_t)GB(&B, i), 8)); break;
    case PPV_vaddshs: MAP(8, SH, sats(c, (int64_t)(int16_t)GH(&A, i) + (int16_t)GH(&B, i), 16)); break;
    case PPV_vaddsws: MAP(4, SW, sats(c, (int64_t)(int32_t)GW(&A, i) + (int32_t)GW(&B, i), 32)); break;
    case PPV_vsububs: MAP(16, SB, satu(c, (int64_t)GB(&A, i) - GB(&B, i), 8)); break;
    case PPV_vsubuhs: MAP(8, SH, satu(c, (int64_t)GH(&A, i) - GH(&B, i), 16)); break;
    case PPV_vsubuws: MAP(4, SW, satu(c, (int64_t)GW(&A, i) - GW(&B, i), 32)); break;
    case PPV_vsubsbs: MAP(16, SB, sats(c, (int64_t)(int8_t)GB(&A, i) - (int8_t)GB(&B, i), 8)); break;
    case PPV_vsubshs: MAP(8, SH, sats(c, (int64_t)(int16_t)GH(&A, i) - (int16_t)GH(&B, i), 16)); break;
    case PPV_vsubsws: MAP(4, SW, sats(c, (int64_t)(int32_t)GW(&A, i) - (int32_t)GW(&B, i), 32)); break;
    case PPV_vaddcuw: MAP(4, SW, ((uint64_t)GW(&A, i) + GW(&B, i)) >> 32); break;
    case PPV_vsubcuw: MAP(4, SW, GW(&A, i) >= GW(&B, i)); break;
    case PPV_vaddeuqm: S128(&R, qa + qb + (qc & 1)); break;
    case PPV_vaddecuq: { unsigned __int128 s = qa + qb; int cy = s < qa; unsigned __int128 s2 = s + (qc & 1); cy |= s2 < s; S128(&R, cy); break; }
    case PPV_vsubeuqm: S128(&R, qa + ~qb + (qc & 1)); break;
    case PPV_vsubecuq: { unsigned __int128 nb = ~qb, s = qa + nb; int cy = s < qa; unsigned __int128 s2 = s + (qc & 1); cy |= s2 < s; S128(&R, cy); break; }
    /* max, min, average */
    case PPV_vmaxub: MAP(16, SB, GB(&A, i) > GB(&B, i) ? GB(&A, i) : GB(&B, i)); break;
    case PPV_vmaxuh: MAP(8, SH, GH(&A, i) > GH(&B, i) ? GH(&A, i) : GH(&B, i)); break;
    case PPV_vmaxuw: MAP(4, SW, GW(&A, i) > GW(&B, i) ? GW(&A, i) : GW(&B, i)); break;
    case PPV_vmaxud: MAP(2, SD, GD(&A, i) > GD(&B, i) ? GD(&A, i) : GD(&B, i)); break;
    case PPV_vmaxsb: MAP(16, SB, (int8_t)GB(&A, i) > (int8_t)GB(&B, i) ? GB(&A, i) : GB(&B, i)); break;
    case PPV_vmaxsh: MAP(8, SH, (int16_t)GH(&A, i) > (int16_t)GH(&B, i) ? GH(&A, i) : GH(&B, i)); break;
    case PPV_vmaxsw: MAP(4, SW, (int32_t)GW(&A, i) > (int32_t)GW(&B, i) ? GW(&A, i) : GW(&B, i)); break;
    case PPV_vmaxsd: MAP(2, SD, (int64_t)GD(&A, i) > (int64_t)GD(&B, i) ? GD(&A, i) : GD(&B, i)); break;
    case PPV_vminub: MAP(16, SB, GB(&A, i) < GB(&B, i) ? GB(&A, i) : GB(&B, i)); break;
    case PPV_vminuh: MAP(8, SH, GH(&A, i) < GH(&B, i) ? GH(&A, i) : GH(&B, i)); break;
    case PPV_vminuw: MAP(4, SW, GW(&A, i) < GW(&B, i) ? GW(&A, i) : GW(&B, i)); break;
    case PPV_vminud: MAP(2, SD, GD(&A, i) < GD(&B, i) ? GD(&A, i) : GD(&B, i)); break;
    case PPV_vminsb: MAP(16, SB, (int8_t)GB(&A, i) < (int8_t)GB(&B, i) ? GB(&A, i) : GB(&B, i)); break;
    case PPV_vminsh: MAP(8, SH, (int16_t)GH(&A, i) < (int16_t)GH(&B, i) ? GH(&A, i) : GH(&B, i)); break;
    case PPV_vminsw: MAP(4, SW, (int32_t)GW(&A, i) < (int32_t)GW(&B, i) ? GW(&A, i) : GW(&B, i)); break;
    case PPV_vminsd: MAP(2, SD, (int64_t)GD(&A, i) < (int64_t)GD(&B, i) ? GD(&A, i) : GD(&B, i)); break;
    case PPV_vavgub: MAP(16, SB, ((uint64_t)GB(&A, i) + GB(&B, i) + 1) >> 1); break;
    case PPV_vavguh: MAP(8, SH, ((uint64_t)GH(&A, i) + GH(&B, i) + 1) >> 1); break;
    case PPV_vavguw: MAP(4, SW, ((uint64_t)GW(&A, i) + GW(&B, i) + 1) >> 1); break;
    case PPV_vavgsb: MAP(16, SB, ((int64_t)(int8_t)GB(&A, i) + (int8_t)GB(&B, i) + 1) >> 1); break;
    case PPV_vavgsh: MAP(8, SH, ((int64_t)(int16_t)GH(&A, i) + (int16_t)GH(&B, i) + 1) >> 1); break;
    case PPV_vavgsw: MAP(4, SW, ((int64_t)(int32_t)GW(&A, i) + (int32_t)GW(&B, i) + 1) >> 1); break;
    /* logic */
    case PPV_vand: case PPV_xxland: S128(&R, qa & qb); break;
    case PPV_vandc: case PPV_xxlandc: S128(&R, qa & ~qb); break;
    case PPV_vor: case PPV_xxlor: S128(&R, qa | qb); break;
    case PPV_vxor: case PPV_xxlxor: S128(&R, qa ^ qb); break;
    case PPV_vnor: case PPV_xxlnor: S128(&R, ~(qa | qb)); break;
    case PPV_vorc: case PPV_xxlorc: S128(&R, qa | ~qb); break;
    case PPV_vnand: case PPV_xxlnand: S128(&R, ~(qa & qb)); break;
    case PPV_veqv: case PPV_xxleqv: S128(&R, ~(qa ^ qb)); break;
    case PPV_vsel: case PPV_xxsel: S128(&R, (qa & ~qc) | (qb & qc)); break;
    /* shifts and rotates, by element and whole */
    case PPV_vslb: MAP(16, SB, GB(&A, i) << (GB(&B, i) & 7)); break;
    case PPV_vslh: MAP(8, SH, GH(&A, i) << (GH(&B, i) & 15)); break;
    case PPV_vslw: MAP(4, SW, (uint64_t)GW(&A, i) << (GW(&B, i) & 31)); break;
    case PPV_vsld: MAP(2, SD, GD(&A, i) << (GD(&B, i) & 63)); break;
    case PPV_vsrb: MAP(16, SB, GB(&A, i) >> (GB(&B, i) & 7)); break;
    case PPV_vsrh: MAP(8, SH, GH(&A, i) >> (GH(&B, i) & 15)); break;
    case PPV_vsrw: MAP(4, SW, GW(&A, i) >> (GW(&B, i) & 31)); break;
    case PPV_vsrd: MAP(2, SD, GD(&A, i) >> (GD(&B, i) & 63)); break;
    case PPV_vsrab: MAP(16, SB, (int8_t)GB(&A, i) >> (GB(&B, i) & 7)); break;
    case PPV_vsrah: MAP(8, SH, (int16_t)GH(&A, i) >> (GH(&B, i) & 15)); break;
    case PPV_vsraw: MAP(4, SW, (int32_t)GW(&A, i) >> (GW(&B, i) & 31)); break;
    case PPV_vsrad: MAP(2, SD, (int64_t)GD(&A, i) >> (GD(&B, i) & 63)); break;
    case PPV_vrlb: MAP(16, SB, (uint8_t)((GB(&A, i) << (GB(&B, i) & 7)) | (GB(&A, i) >> ((8 - (GB(&B, i) & 7)) & 7)))); break;
    case PPV_vrlh: MAP(8, SH, (uint16_t)((GH(&A, i) << (GH(&B, i) & 15)) | (GH(&A, i) >> ((16 - (GH(&B, i) & 15)) & 15)))); break;
    case PPV_vrlw: MAP(4, SW, (uint32_t)((GW(&A, i) << (GW(&B, i) & 31)) | (GW(&A, i) >> ((32 - (GW(&B, i) & 31)) & 31)))); break;
    case PPV_vrld: MAP(2, SD, (GD(&A, i) << (GD(&B, i) & 63)) | (GD(&A, i) >> ((64 - (GD(&B, i) & 63)) & 63))); break;
    case PPV_vsl: S128(&R, qa << (GB(&B, 15) & 7)); break;
    case PPV_vsr: S128(&R, qa >> (GB(&B, 15) & 7)); break;
    case PPV_vslo: { int n = (GB(&B, 15) >> 3) & 15; S128(&R, n ? qa << (8 * n) : qa); break; }
    case PPV_vsro: { int n = (GB(&B, 15) >> 3) & 15; S128(&R, n ? qa >> (8 * n) : qa); break; }
    case PPV_vsldoi: { uint8_t s[32]; for (int i = 0; i < 16; i++) { s[i] = GB(&A, i); s[16 + i] = GB(&B, i); }
                       MAP(16, SB, s[i + (x & 15)]); break; }
    case PPV_vperm: { uint8_t s[32]; for (int i = 0; i < 16; i++) { s[i] = GB(&A, i); s[16 + i] = GB(&B, i); }
                      MAP(16, SB, s[GB(&C, i) & 31]); break; }
    case PPV_vpermxor: MAP(16, SB, GB(&A, GB(&C, i) >> 4) ^ GB(&B, GB(&C, i) & 15)); break;
    /* splats */
    case PPV_vspltb: MAP(16, SB, GB(&B, x & 15)); break;
    case PPV_vsplth: MAP(8, SH, GH(&B, x & 7)); break;
    case PPV_vspltw: case PPV_xxspltw: MAP(4, SW, GW(&B, x & 3)); break;
    case PPV_vspltisb: MAP(16, SB, (uint64_t)(int64_t)x); break;
    case PPV_vspltish: MAP(8, SH, (uint64_t)(int64_t)x); break;
    case PPV_vspltisw: MAP(4, SW, (uint64_t)(int64_t)x); break;
    case PPV_xxspltib: MAP(16, SB, x & 0xff); break;
    /* merges */
    case PPV_vmrghb: for (int i = 0; i < 8; i++) { SB(&R, 2 * i, GB(&A, i)); SB(&R, 2 * i + 1, GB(&B, i)); } break;
    case PPV_vmrglb: for (int i = 0; i < 8; i++) { SB(&R, 2 * i, GB(&A, 8 + i)); SB(&R, 2 * i + 1, GB(&B, 8 + i)); } break;
    case PPV_vmrghh: for (int i = 0; i < 4; i++) { SH(&R, 2 * i, GH(&A, i)); SH(&R, 2 * i + 1, GH(&B, i)); } break;
    case PPV_vmrglh: for (int i = 0; i < 4; i++) { SH(&R, 2 * i, GH(&A, 4 + i)); SH(&R, 2 * i + 1, GH(&B, 4 + i)); } break;
    case PPV_vmrghw: case PPV_xxmrghw: for (int i = 0; i < 2; i++) { SW(&R, 2 * i, GW(&A, i)); SW(&R, 2 * i + 1, GW(&B, i)); } break;
    case PPV_vmrglw: case PPV_xxmrglw: for (int i = 0; i < 2; i++) { SW(&R, 2 * i, GW(&A, 2 + i)); SW(&R, 2 * i + 1, GW(&B, 2 + i)); } break;
    case PPV_vmrgew: SW(&R, 0, GW(&A, 0)); SW(&R, 1, GW(&B, 0)); SW(&R, 2, GW(&A, 2)); SW(&R, 3, GW(&B, 2)); break;
    case PPV_vmrgow: SW(&R, 0, GW(&A, 1)); SW(&R, 1, GW(&B, 1)); SW(&R, 2, GW(&A, 3)); SW(&R, 3, GW(&B, 3)); break;
    case PPV_xxpermdi: SD(&R, 0, (x & 2) ? GD(&A, 1) : GD(&A, 0)); SD(&R, 1, (x & 1) ? GD(&B, 1) : GD(&B, 0)); break;
    case PPV_xxsldwi: { uint32_t w[8]; for (int i = 0; i < 4; i++) { w[i] = GW(&A, i); w[4 + i] = GW(&B, i); }
                        MAP(4, SW, w[i + (x & 3)]); break; }
    /* packs and unpacks */
    case PPV_vpkuhum: for (int i = 0; i < 8; i++) { SB(&R, i, GH(&A, i)); SB(&R, 8 + i, GH(&B, i)); } break;
    case PPV_vpkuwum: for (int i = 0; i < 4; i++) { SH(&R, i, GW(&A, i)); SH(&R, 4 + i, GW(&B, i)); } break;
    case PPV_vpkudum: for (int i = 0; i < 2; i++) { SW(&R, i, GD(&A, i)); SW(&R, 2 + i, GD(&B, i)); } break;
    case PPV_vpkuhus: for (int i = 0; i < 8; i++) { SB(&R, i, satu(c, GH(&A, i), 8)); SB(&R, 8 + i, satu(c, GH(&B, i), 8)); } break;
    case PPV_vpkuwus: for (int i = 0; i < 4; i++) { SH(&R, i, satu(c, GW(&A, i), 16)); SH(&R, 4 + i, satu(c, GW(&B, i), 16)); } break;
    case PPV_vpkudus: for (int i = 0; i < 2; i++) {
        uint64_t p = GD(&A, i), q = GD(&B, i);
        SW(&R, i, p > 0xffffffffull ? (c->vscr |= 1, 0xffffffffull) : p); SW(&R, 2 + i, q > 0xffffffffull ? (c->vscr |= 1, 0xffffffffull) : q); } break;
    case PPV_vpkshus: for (int i = 0; i < 8; i++) { SB(&R, i, satu(c, (int16_t)GH(&A, i), 8)); SB(&R, 8 + i, satu(c, (int16_t)GH(&B, i), 8)); } break;
    case PPV_vpkswus: for (int i = 0; i < 4; i++) { SH(&R, i, satu(c, (int32_t)GW(&A, i), 16)); SH(&R, 4 + i, satu(c, (int32_t)GW(&B, i), 16)); } break;
    case PPV_vpksdus: for (int i = 0; i < 2; i++) { SW(&R, i, satu(c, (int64_t)GD(&A, i), 32)); SW(&R, 2 + i, satu(c, (int64_t)GD(&B, i), 32)); } break;
    case PPV_vpkshss: for (int i = 0; i < 8; i++) { SB(&R, i, sats(c, (int16_t)GH(&A, i), 8)); SB(&R, 8 + i, sats(c, (int16_t)GH(&B, i), 8)); } break;
    case PPV_vpkswss: for (int i = 0; i < 4; i++) { SH(&R, i, sats(c, (int32_t)GW(&A, i), 16)); SH(&R, 4 + i, sats(c, (int32_t)GW(&B, i), 16)); } break;
    case PPV_vpksdss: for (int i = 0; i < 2; i++) { SW(&R, i, sats(c, (int64_t)GD(&A, i), 32)); SW(&R, 2 + i, sats(c, (int64_t)GD(&B, i), 32)); } break;
    case PPV_vupkhsb: MAP(8, SH, (uint64_t)(int64_t)(int8_t)GB(&B, i)); break;
    case PPV_vupklsb: MAP(8, SH, (uint64_t)(int64_t)(int8_t)GB(&B, 8 + i)); break;
    case PPV_vupkhsh: MAP(4, SW, (uint64_t)(int64_t)(int16_t)GH(&B, i)); break;
    case PPV_vupklsh: MAP(4, SW, (uint64_t)(int64_t)(int16_t)GH(&B, 4 + i)); break;
    case PPV_vupkhsw: MAP(2, SD, (uint64_t)(int64_t)(int32_t)GW(&B, i)); break;
    case PPV_vupklsw: MAP(2, SD, (uint64_t)(int64_t)(int32_t)GW(&B, 2 + i)); break;
    /* counts and bit gathers */
    case PPV_vpopcntb: MAP(16, SB, __builtin_popcount(GB(&B, i))); break;
    case PPV_vpopcnth: MAP(8, SH, __builtin_popcount(GH(&B, i))); break;
    case PPV_vpopcntw: MAP(4, SW, __builtin_popcount(GW(&B, i))); break;
    case PPV_vpopcntd: MAP(2, SD, __builtin_popcountll(GD(&B, i))); break;
    case PPV_vclzb: MAP(16, SB, GB(&B, i) ? __builtin_clz(GB(&B, i)) - 24 : 8); break;
    case PPV_vclzh: MAP(8, SH, GH(&B, i) ? __builtin_clz(GH(&B, i)) - 16 : 16); break;
    case PPV_vclzw: MAP(4, SW, GW(&B, i) ? __builtin_clz(GW(&B, i)) : 32); break;
    case PPV_vclzd: MAP(2, SD, GD(&B, i) ? __builtin_clzll(GD(&B, i)) : 64); break;
    case PPV_vgbbd:
        for (int k = 0; k < 2; k++) for (int i = 0; i < 8; i++) {
            uint8_t o = 0;
            for (int j = 0; j < 8; j++) o |= (uint8_t)(((GB(&B, 8 * k + j) >> (7 - i)) & 1) << (7 - j));
            SB(&R, 8 * k + i, o);
        }
        break;
    case PPV_vbpermq: {
        uint64_t m = 0;
        /* ISA 3.0: the bit indices are VRB's bytes, the bits are VRA's (glibc's power8 strlen and strchr find the
           first matching byte this way; with the two swapped every index read as "not found") */
        for (int i = 0; i < 16; i++) { int ix = GB(&B, i); int bit = ix < 128 ? (GB(&A, ix >> 3) >> (7 - (ix & 7))) & 1 : 0; m |= (uint64_t)bit << (15 - i); }
        SD(&R, 0, m); break;
    }
    /* multiplies and sums */
    case PPV_vmuleub: MAP(8, SH, (uint64_t)GB(&A, 2 * i) * GB(&B, 2 * i)); break;
    case PPV_vmuloub: MAP(8, SH, (uint64_t)GB(&A, 2 * i + 1) * GB(&B, 2 * i + 1)); break;
    case PPV_vmulesb: MAP(8, SH, (uint64_t)((int64_t)(int8_t)GB(&A, 2 * i) * (int8_t)GB(&B, 2 * i))); break;
    case PPV_vmulosb: MAP(8, SH, (uint64_t)((int64_t)(int8_t)GB(&A, 2 * i + 1) * (int8_t)GB(&B, 2 * i + 1))); break;
    case PPV_vmuleuh: MAP(4, SW, (uint64_t)GH(&A, 2 * i) * GH(&B, 2 * i)); break;
    case PPV_vmulouh: MAP(4, SW, (uint64_t)GH(&A, 2 * i + 1) * GH(&B, 2 * i + 1)); break;
    case PPV_vmulesh: MAP(4, SW, (uint64_t)((int64_t)(int16_t)GH(&A, 2 * i) * (int16_t)GH(&B, 2 * i))); break;
    case PPV_vmulosh: MAP(4, SW, (uint64_t)((int64_t)(int16_t)GH(&A, 2 * i + 1) * (int16_t)GH(&B, 2 * i + 1))); break;
    case PPV_vmuleuw: MAP(2, SD, (uint64_t)GW(&A, 2 * i) * GW(&B, 2 * i)); break;
    case PPV_vmulouw: MAP(2, SD, (uint64_t)GW(&A, 2 * i + 1) * GW(&B, 2 * i + 1)); break;
    case PPV_vmulesw: MAP(2, SD, (uint64_t)((int64_t)(int32_t)GW(&A, 2 * i) * (int32_t)GW(&B, 2 * i))); break;
    case PPV_vmulosw: MAP(2, SD, (uint64_t)((int64_t)(int32_t)GW(&A, 2 * i + 1) * (int32_t)GW(&B, 2 * i + 1))); break;
    case PPV_vmuluwm: MAP(4, SW, (uint64_t)GW(&A, i) * GW(&B, i)); break;
    case PPV_vmladduhm: MAP(8, SH, (uint64_t)GH(&A, i) * GH(&B, i) + GH(&C, i)); break;
    case PPV_vmhaddshs: MAP(8, SH, sats(c, (((int64_t)(int16_t)GH(&A, i) * (int16_t)GH(&B, i)) >> 15) + (int16_t)GH(&C, i), 16)); break;
    case PPV_vmhraddshs: MAP(8, SH, sats(c, (((int64_t)(int16_t)GH(&A, i) * (int16_t)GH(&B, i) + 0x4000) >> 15) + (int16_t)GH(&C, i), 16)); break;
    case PPV_vmsumubm: for (int i = 0; i < 4; i++) { uint64_t s = GW(&C, i); for (int j = 0; j < 4; j++) s += (uint64_t)GB(&A, 4 * i + j) * GB(&B, 4 * i + j); SW(&R, i, s); } break;
    case PPV_vmsummbm: for (int i = 0; i < 4; i++) { int64_t s = (int32_t)GW(&C, i); for (int j = 0; j < 4; j++) s += (int64_t)(int8_t)GB(&A, 4 * i + j) * GB(&B, 4 * i + j); SW(&R, i, (uint64_t)s); } break;
    case PPV_vmsumuhm: case PPV_vmsumuhs:
        for (int i = 0; i < 4; i++) { int64_t s = GW(&C, i); for (int j = 0; j < 2; j++) s += (int64_t)GH(&A, 2 * i + j) * GH(&B, 2 * i + j);
            SW(&R, i, op == PPV_vmsumuhs ? satu(c, s, 32) : (uint64_t)s); }
        break;
    case PPV_vmsumshm: case PPV_vmsumshs:
        for (int i = 0; i < 4; i++) { int64_t s = (int32_t)GW(&C, i); for (int j = 0; j < 2; j++) s += (int64_t)(int16_t)GH(&A, 2 * i + j) * (int16_t)GH(&B, 2 * i + j);
            SW(&R, i, op == PPV_vmsumshs ? (uint64_t)sats(c, s, 32) : (uint64_t)s); }
        break;
    case PPV_vsum4ubs: for (int i = 0; i < 4; i++) { int64_t s = GW(&B, i); for (int j = 0; j < 4; j++) s += GB(&A, 4 * i + j); SW(&R, i, satu(c, s, 32)); } break;
    case PPV_vsum4sbs: for (int i = 0; i < 4; i++) { int64_t s = (int32_t)GW(&B, i); for (int j = 0; j < 4; j++) s += (int8_t)GB(&A, 4 * i + j); SW(&R, i, (uint64_t)sats(c, s, 32)); } break;
    case PPV_vsum4shs: for (int i = 0; i < 4; i++) { int64_t s = (int32_t)GW(&B, i) + (int16_t)GH(&A, 2 * i) + (int16_t)GH(&A, 2 * i + 1); SW(&R, i, (uint64_t)sats(c, s, 32)); } break;
    case PPV_vsum2sws: for (int k = 0; k < 2; k++) { int64_t s = (int64_t)(int32_t)GW(&B, 2 * k + 1) + (int32_t)GW(&A, 2 * k) + (int32_t)GW(&A, 2 * k + 1); SW(&R, 2 * k + 1, (uint64_t)sats(c, s, 32)); } break;
    case PPV_vsumsws: { int64_t s = (int32_t)GW(&B, 3); for (int j = 0; j < 4; j++) s += (int32_t)GW(&A, j); SW(&R, 3, (uint64_t)sats(c, s, 32)); break; }
    /* single-precision vector floating point (VMX) */
    case PPV_vaddfp: MAP(4, SF, GF(&A, i) + GF(&B, i)); break;
    case PPV_vsubfp: MAP(4, SF, GF(&A, i) - GF(&B, i)); break;
    case PPV_vmaddfp: MAP(4, SF, fmaf(GF(&A, i), GF(&C, i), GF(&B, i))); break;
    case PPV_vnmsubfp: MAP(4, SF, -fmaf(GF(&A, i), GF(&C, i), -GF(&B, i))); break;
    case PPV_vmaxfp: MAP(4, SF, (float)maxd(GF(&A, i), GF(&B, i), 1)); break;
    case PPV_vminfp: MAP(4, SF, (float)maxd(GF(&A, i), GF(&B, i), 0)); break;
    case PPV_vrefp: MAP(4, SF, 1.0f / GF(&B, i)); break;
    case PPV_vrsqrtefp: MAP(4, SF, 1.0f / sqrtf(GF(&B, i))); break;
    case PPV_vexptefp: MAP(4, SF, exp2f(GF(&B, i))); break;
    case PPV_vlogefp: MAP(4, SF, log2f(GF(&B, i))); break;
    case PPV_vrfin: MAP(4, SF, __builtin_roundevenf(GF(&B, i))); break;
    case PPV_vrfiz: MAP(4, SF, truncf(GF(&B, i))); break;
    case PPV_vrfip: MAP(4, SF, ceilf(GF(&B, i))); break;
    case PPV_vrfim: MAP(4, SF, floorf(GF(&B, i))); break;
    case PPV_vcfux: MAP(4, SF, ldexpf((float)GW(&B, i), -(a & 31))); break;
    case PPV_vcfsx: MAP(4, SF, ldexpf((float)(int32_t)GW(&B, i), -(a & 31))); break;
    case PPV_vctuxs: for (int i = 0; i < 4; i++) { double d = ldexp(GF(&B, i), a & 31); uint64_t v = cvu(d, 32); if (isnan(d) || d >= 4294967296.0 || d <= -1.0) c->vscr |= 1; SW(&R, i, v); } break;
    case PPV_vctsxs: for (int i = 0; i < 4; i++) { double d = ldexp(GF(&B, i), a & 31); int64_t v = isnan(d) ? 0 : cvs(d, 32); if (isnan(d) || d >= 2147483648.0 || d < -2147483648.0) c->vscr |= 1; SW(&R, i, (uint64_t)v); } break;
    case PPV_mfvscr: SW(&R, 3, c->vscr); break;
    case PPV_mtvscr: c->vscr = GW(&B, 3); return;
    /* compares: all ones or zeros per element; with Rc, CR6 = all true || 0 || none true || 0 (vtmp) */
    case PPV_vcmpequb: case PPV_vcmpequb_rc: CMP(16, GB, uint8_t, ==); break;
    case PPV_vcmpequh: case PPV_vcmpequh_rc: CMP(8, GH, uint16_t, ==); break;
    case PPV_vcmpequw: case PPV_vcmpequw_rc: CMP(4, GW, uint32_t, ==); break;
    case PPV_vcmpequd: case PPV_vcmpequd_rc: CMP(2, GD, uint64_t, ==); break;
    case PPV_vcmpgtub: case PPV_vcmpgtub_rc: CMP(16, GB, uint8_t, >); break;
    case PPV_vcmpgtuh: case PPV_vcmpgtuh_rc: CMP(8, GH, uint16_t, >); break;
    case PPV_vcmpgtuw: case PPV_vcmpgtuw_rc: CMP(4, GW, uint32_t, >); break;
    case PPV_vcmpgtud: case PPV_vcmpgtud_rc: CMP(2, GD, uint64_t, >); break;
    case PPV_vcmpgtsb: case PPV_vcmpgtsb_rc: CMP(16, GB, int8_t, >); break;
    case PPV_vcmpgtsh: case PPV_vcmpgtsh_rc: CMP(8, GH, int16_t, >); break;
    case PPV_vcmpgtsw: case PPV_vcmpgtsw_rc: CMP(4, GW, int32_t, >); break;
    case PPV_vcmpgtsd: case PPV_vcmpgtsd_rc: CMP(2, GD, int64_t, >); break;
    case PPV_vcmpeqfp: case PPV_vcmpeqfp_rc: FCMP(4, GF, ==); break;
    case PPV_vcmpgefp: case PPV_vcmpgefp_rc: FCMP(4, GF, >=); break;
    case PPV_vcmpgtfp: case PPV_vcmpgtfp_rc: FCMP(4, GF, >); break;
    case PPV_vcmpbfp: case PPV_vcmpbfp_rc: {
        int inb = 1;
        for (int i = 0; i < 4; i++) {
            float p = GF(&A, i), q = GF(&B, i);
            int le = p <= q, ge = p >= -q;
            SW(&R, i, ((uint32_t)!le << 31) | ((uint32_t)!ge << 30));
            inb &= le && ge;
        }
        c->vtmp = (uint8_t)(inb << 1); break;
    }
    /* VSX scalar double precision (doubleword 0; doubleword 1 left 0) */
#define XS2(e) do { double a_ = GDF(&A, 0), b_ = GDF(&B, 0); (void)a_; (void)b_; SDF(&R, 0, (e)); } while (0)
#define XSS(e) do { double a_ = GDF(&A, 0), b_ = GDF(&B, 0); (void)a_; (void)b_; SDF(&R, 0, (double)(float)(e)); } while (0)
    case PPV_xsadddp: XS2(a_ + b_); break;
    case PPV_xssubdp: XS2(a_ - b_); break;
    case PPV_xsmuldp: XS2(a_ * b_); break;
    case PPV_xsdivdp: XS2(a_ / b_); break;
    case PPV_xsaddsp: XSS(a_ + b_); break;
    case PPV_xssubsp: XSS(a_ - b_); break;
    case PPV_xsmulsp: XSS(a_ * b_); break;
    case PPV_xsdivsp: XSS(a_ / b_); break;
    case PPV_xssqrtdp: XS2(sqrt(b_)); break;
    case PPV_xssqrtsp: SDF(&R, 0, sqrtf((float)GDF(&B, 0))); break;
    case PPV_xsredp: XS2(1.0 / b_); break;
    case PPV_xsresp: XSS(1.0 / b_); break;
    case PPV_xsrsqrtedp: XS2(1.0 / sqrt(b_)); break;
    case PPV_xsrsqrtesp: XSS(1.0 / sqrt(b_)); break;
    case PPV_xsrsp: SDF(&R, 0, (double)(float)GDF(&B, 0)); break;
    case PPV_xsrdpi: XS2(round(b_)); break;
    case PPV_xsrdpic: XS2(rint(b_)); break;
    case PPV_xsrdpim: XS2(floor(b_)); break;
    case PPV_xsrdpip: XS2(ceil(b_)); break;
    case PPV_xsrdpiz: XS2(trunc(b_)); break;
    case PPV_xsmaxdp: XS2(maxd(a_, b_, 1)); break;
    case PPV_xsmindp: XS2(maxd(a_, b_, 0)); break;
    case PPV_xsabsdp: SD(&R, 0, GD(&B, 0) & ~(1ull << 63)); break;
    case PPV_xsnabsdp: SD(&R, 0, GD(&B, 0) | (1ull << 63)); break;
    case PPV_xsnegdp: SD(&R, 0, GD(&B, 0) ^ (1ull << 63)); break;
    case PPV_xscpsgndp: SD(&R, 0, (GD(&B, 0) & ~(1ull << 63)) | (GD(&A, 0) & (1ull << 63))); break;
    case PPV_xscmpudp: case PPV_xscmpodp: c->vtmp = (uint8_t)cmpnib(GDF(&A, 0), GDF(&B, 0)); return;
    /* the fused forms: a-type T = A * B + T, m-type T = A * T + B; msub subtracts the addend, nm negates the result */
#define XFMA(prod2, add, neg, sub, sp) do { double p_ = GDF(&A, 0), q_ = GDF(prod2, 0), r_ = GDF(add, 0); \
        double v_ = sp ? (double)fmaf((float)p_, (float)q_, sub ? -(float)r_ : (float)r_) : fma(p_, q_, sub ? -r_ : r_); \
        SDF(&R, 0, neg ? -v_ : v_); } while (0)
    case PPV_xsmaddadp: XFMA(&B, &T, 0, 0, 0); break;
    case PPV_xsmaddmdp: XFMA(&T, &B, 0, 0, 0); break;
    case PPV_xsmsubadp: XFMA(&B, &T, 0, 1, 0); break;
    case PPV_xsmsubmdp: XFMA(&T, &B, 0, 1, 0); break;
    case PPV_xsnmaddadp: XFMA(&B, &T, 1, 0, 0); break;
    case PPV_xsnmaddmdp: XFMA(&T, &B, 1, 0, 0); break;
    case PPV_xsnmsubadp: XFMA(&B, &T, 1, 1, 0); break;
    case PPV_xsnmsubmdp: XFMA(&T, &B, 1, 1, 0); break;
    case PPV_xsmaddasp: XFMA(&B, &T, 0, 0, 1); break;
    case PPV_xsmaddmsp: XFMA(&T, &B, 0, 0, 1); break;
    case PPV_xsmsubasp: XFMA(&B, &T, 0, 1, 1); break;
    case PPV_xsmsubmsp: XFMA(&T, &B, 0, 1, 1); break;
    case PPV_xsnmaddasp: XFMA(&B, &T, 1, 0, 1); break;
    case PPV_xsnmaddmsp: XFMA(&T, &B, 1, 0, 1); break;
    case PPV_xsnmsubasp: XFMA(&B, &T, 1, 1, 1); break;
    case PPV_xsnmsubmsp: XFMA(&T, &B, 1, 1, 1); break;
    /* scalar conversions */
    case PPV_xscvdpsp: case PPV_xscvdpspn: MAP(4, SF, (float)GDF(&B, 0)); break;   /* the single in every word */
    case PPV_xscvspdp: case PPV_xscvspdpn: SDF(&R, 0, (double)GF(&B, 0)); break;
    case PPV_xscvdpsxws: SD(&R, 0, (uint32_t)cvs(GDF(&B, 0), 32)); break;
    case PPV_xscvdpuxws: SD(&R, 0, (uint32_t)cvu(GDF(&B, 0), 32)); break;
    case PPV_xscvdpsxds: SD(&R, 0, (uint64_t)cvs(GDF(&B, 0), 64)); break;
    case PPV_xscvdpuxds: SD(&R, 0, cvu(GDF(&B, 0), 64)); break;
    case PPV_xscvsxddp: SDF(&R, 0, (double)(int64_t)GD(&B, 0)); break;
    case PPV_xscvuxddp: SDF(&R, 0, (double)GD(&B, 0)); break;
    case PPV_xscvsxdsp: SDF(&R, 0, (double)(float)(int64_t)GD(&B, 0)); break;
    case PPV_xscvuxdsp: SDF(&R, 0, (double)(float)GD(&B, 0)); break;
    /* VSX vector, double and single precision */
#define XV2(e) for (int i = 0; i < 2; i++) { double a_ = GDF(&A, i), b_ = GDF(&B, i), t_ = GDF(&T, i); (void)a_; (void)b_; (void)t_; SDF(&R, i, (e)); }
#define XV4(e) for (int i = 0; i < 4; i++) { float a_ = GF(&A, i), b_ = GF(&B, i), t_ = GF(&T, i); (void)a_; (void)b_; (void)t_; SF(&R, i, (e)); }
    case PPV_xvadddp: XV2(a_ + b_); break;
    case PPV_xvsubdp: XV2(a_ - b_); break;
    case PPV_xvmuldp: XV2(a_ * b_); break;
    case PPV_xvdivdp: XV2(a_ / b_); break;
    case PPV_xvsqrtdp: XV2(sqrt(b_)); break;
    case PPV_xvredp: XV2(1.0 / b_); break;
    case PPV_xvrsqrtedp: XV2(1.0 / sqrt(b_)); break;
    case PPV_xvmaxdp: XV2(maxd(a_, b_, 1)); break;
    case PPV_xvmindp: XV2(maxd(a_, b_, 0)); break;
    case PPV_xvmaddadp: XV2(fma(a_, b_, t_)); break;
    case PPV_xvmaddmdp: XV2(fma(a_, t_, b_)); break;
    case PPV_xvmsubadp: XV2(fma(a_, b_, -t_)); break;
    case PPV_xvmsubmdp: XV2(fma(a_, t_, -b_)); break;
    case PPV_xvnmaddadp: XV2(-fma(a_, b_, t_)); break;
    case PPV_xvnmaddmdp: XV2(-fma(a_, t_, b_)); break;
    case PPV_xvnmsubadp: XV2(-fma(a_, b_, -t_)); break;
    case PPV_xvnmsubmdp: XV2(-fma(a_, t_, -b_)); break;
    case PPV_xvrdpi: XV2(round(b_)); break;
    case PPV_xvrdpic: XV2(rint(b_)); break;
    case PPV_xvrdpim: XV2(floor(b_)); break;
    case PPV_xvrdpip: XV2(ceil(b_)); break;
    case PPV_xvrdpiz: XV2(trunc(b_)); break;
    case PPV_xvaddsp: XV4(a_ + b_); break;
    case PPV_xvsubsp: XV4(a_ - b_); break;
    case PPV_xvmulsp: XV4(a_ * b_); break;
    case PPV_xvdivsp: XV4(a_ / b_); break;
    case PPV_xvsqrtsp: XV4(sqrtf(b_)); break;
    case PPV_xvresp: XV4(1.0f / b_); break;
    case PPV_xvrsqrtesp: XV4(1.0f / sqrtf(b_)); break;
    case PPV_xvmaxsp: XV4((float)maxd(a_, b_, 1)); break;
    case PPV_xvminsp: XV4((float)maxd(a_, b_, 0)); break;
    case PPV_xvmaddasp: XV4(fmaf(a_, b_, t_)); break;
    case PPV_xvmaddmsp: XV4(fmaf(a_, t_, b_)); break;
    case PPV_xvmsubasp: XV4(fmaf(a_, b_, -t_)); break;
    case PPV_xvmsubmsp: XV4(fmaf(a_, t_, -b_)); break;
    case PPV_xvnmaddasp: XV4(-fmaf(a_, b_, t_)); break;
    case PPV_xvnmaddmsp: XV4(-fmaf(a_, t_, b_)); break;
    case PPV_xvnmsubasp: XV4(-fmaf(a_, b_, -t_)); break;
    case PPV_xvnmsubmsp: XV4(-fmaf(a_, t_, -b_)); break;
    case PPV_xvrspi: XV4(roundf(b_)); break;
    case PPV_xvrspic: XV4(rintf(b_)); break;
    case PPV_xvrspim: XV4(floorf(b_)); break;
    case PPV_xvrspip: XV4(ceilf(b_)); break;
    case PPV_xvrspiz: XV4(truncf(b_)); break;
    case PPV_xvabsdp: MAP(2, SD, GD(&B, i) & ~(1ull << 63)); break;
    case PPV_xvnabsdp: MAP(2, SD, GD(&B, i) | (1ull << 63)); break;
    case PPV_xvnegdp: MAP(2, SD, GD(&B, i) ^ (1ull << 63)); break;
    case PPV_xvcpsgndp: MAP(2, SD, (GD(&B, i) & ~(1ull << 63)) | (GD(&A, i) & (1ull << 63))); break;
    case PPV_xvabssp: MAP(4, SW, GW(&B, i) & 0x7fffffffu); break;
    case PPV_xvnabssp: MAP(4, SW, GW(&B, i) | 0x80000000u); break;
    case PPV_xvnegsp: MAP(4, SW, GW(&B, i) ^ 0x80000000u); break;
    case PPV_xvcpsgnsp: MAP(4, SW, (GW(&B, i) & 0x7fffffffu) | (GW(&A, i) & 0x80000000u)); break;
    case PPV_xvcmpeqdp: case PPV_xvcmpeqdp_rc: FCMP(2, GDF, ==); break;
    case PPV_xvcmpgtdp: case PPV_xvcmpgtdp_rc: FCMP(2, GDF, >); break;
    case PPV_xvcmpgedp: case PPV_xvcmpgedp_rc: FCMP(2, GDF, >=); break;
    case PPV_xvcmpeqsp: case PPV_xvcmpeqsp_rc: FCMP(4, GF, ==); break;
    case PPV_xvcmpgtsp: case PPV_xvcmpgtsp_rc: FCMP(4, GF, >); break;
    case PPV_xvcmpgesp: case PPV_xvcmpgesp_rc: FCMP(4, GF, >=); break;
    case PPV_xvcvdpsp: for (int i = 0; i < 2; i++) { SF(&R, 2 * i, (float)GDF(&B, i)); SF(&R, 2 * i + 1, (float)GDF(&B, i)); } break;
    case PPV_xvcvspdp: for (int i = 0; i < 2; i++) SDF(&R, i, (double)GF(&B, 2 * i)); break;
    case PPV_xvcvsxddp: MAP(2, SDF, (double)(int64_t)GD(&B, i)); break;
    case PPV_xvcvuxddp: MAP(2, SDF, (double)GD(&B, i)); break;
    case PPV_xvcvdpsxds: MAP(2, SD, (uint64_t)cvs(GDF(&B, i), 64)); break;
    case PPV_xvcvdpuxds: MAP(2, SD, cvu(GDF(&B, i), 64)); break;
    case PPV_xvcvsxwdp: MAP(2, SDF, (double)(int32_t)GW(&B, 2 * i)); break;
    case PPV_xvcvuxwdp: MAP(2, SDF, (double)GW(&B, 2 * i)); break;
    case PPV_xvcvdpsxws: for (int i = 0; i < 2; i++) { uint32_t v = (uint32_t)cvs(GDF(&B, i), 32); SW(&R, 2 * i, v); SW(&R, 2 * i + 1, v); } break;
    case PPV_xvcvdpuxws: for (int i = 0; i < 2; i++) { uint32_t v = (uint32_t)cvu(GDF(&B, i), 32); SW(&R, 2 * i, v); SW(&R, 2 * i + 1, v); } break;
    case PPV_xvcvsxwsp: MAP(4, SF, (float)(int32_t)GW(&B, i)); break;
    case PPV_xvcvuxwsp: MAP(4, SF, (float)GW(&B, i)); break;
    case PPV_xvcvspsxws: MAP(4, SW, (uint32_t)cvs(GF(&B, i), 32)); break;
    case PPV_xvcvspuxws: MAP(4, SW, (uint32_t)cvu(GF(&B, i), 32)); break;
    default: unknown(c, op);
    }
    *VR(t) = R;
}

/* the vector loads and stores, and lvsl/lvsr: ea is the effective address the lift computed */
void pp_vmem(la_cpu *c, int op, int t, uint64_t ea) {
    V *v = VR(t); uint8_t *m = (uint8_t *)(uintptr_t)ea;
    uint64_t d; uint32_t w; float f;
    switch (op) {
    case PPV_lvx: case PPV_lvxl: memcpy(v->b, (void *)(uintptr_t)(ea & ~15ull), 16); return;
    case PPV_stvx: case PPV_stvxl: memcpy((void *)(uintptr_t)(ea & ~15ull), v->b, 16); return;
    case PPV_lxvx: case PPV_lxv: memcpy(v->b, m, 16); return;
    case PPV_stxvx: case PPV_stxv: memcpy(m, v->b, 16); return;
    /* one element, in the slot its address names (little-endian element order) */
    case PPV_lvebx: v->b[ea & 15] = *m; return;
    case PPV_lvehx: memcpy(v->b + (ea & 14), (void *)(uintptr_t)(ea & ~1ull), 2); return;
    case PPV_lvewx: memcpy(v->b + (ea & 12), (void *)(uintptr_t)(ea & ~3ull), 4); return;
    case PPV_stvebx: *m = v->b[ea & 15]; return;
    case PPV_stvehx: memcpy((void *)(uintptr_t)(ea & ~1ull), v->b + (ea & 14), 2); return;
    case PPV_stvewx: memcpy((void *)(uintptr_t)(ea & ~3ull), v->b + (ea & 12), 4); return;
    case PPV_lvsl: for (int i = 0; i < 16; i++) SB(v, i, (ea & 15) + (uint64_t)i); return;
    case PPV_lvsr: for (int i = 0; i < 16; i++) SB(v, i, 16 - (ea & 15) + (uint64_t)i); return;
    /* lxvd2x and stxvd2x move doubleword 0 at ea and 1 at ea + 8, each little-endian */
    case PPV_lxvd2x: memcpy(&d, m, 8); SD(v, 0, d); memcpy(&d, m + 8, 8); SD(v, 1, d); return;
    case PPV_stxvd2x: d = GD(v, 0); memcpy(m, &d, 8); d = GD(v, 1); memcpy(m + 8, &d, 8); return;
    case PPV_lxvw4x: for (int i = 0; i < 4; i++) { memcpy(&w, m + 4 * i, 4); SW(v, i, w); } return;
    case PPV_stxvw4x: for (int i = 0; i < 4; i++) { w = GW(v, i); memcpy(m + 4 * i, &w, 4); } return;
    case PPV_lxvdsx: memcpy(&d, m, 8); SD(v, 0, d); SD(v, 1, d); return;
    case PPV_lxsdx: case PPV_lxsd: memcpy(&d, m, 8); SD(v, 0, d); SD(v, 1, 0); return;
    case PPV_stxsdx: case PPV_stxsd: d = GD(v, 0); memcpy(m, &d, 8); return;
    case PPV_lxsspx: case PPV_lxssp: memcpy(&f, m, 4); SDF(v, 0, (double)f); SD(v, 1, 0); return;
    case PPV_stxsspx: case PPV_stxssp: f = (float)GDF(v, 0); memcpy(m, &f, 4); return;
    case PPV_lxsiwax: memcpy(&w, m, 4); SD(v, 0, (uint64_t)(int64_t)(int32_t)w); SD(v, 1, 0); return;
    case PPV_lxsiwzx: memcpy(&w, m, 4); SD(v, 0, w); SD(v, 1, 0); return;
    case PPV_stxsiwx: w = (uint32_t)GD(v, 0); memcpy(m, &w, 4); return;
    default: unknown(c, op);
    }
}

/* ---------------------------------------------------------------- FPSCR */
/* FPSCR's sticky exception bits are the host's flags: FX 0x80000000, VX 0x20000000 (with VXSOFT 0x400), OX
   0x10000000, UX 0x08000000, ZX 0x04000000, XX 0x02000000; RN (the low two bits) is the host's rounding mode */
enum { FP_FX = 0x80000000u, FP_VX = 0x20000000u, FP_OX = 0x10000000u, FP_UX = 0x08000000u, FP_ZX = 0x04000000u,
       FP_XX = 0x02000000u, FP_VXSOFT = 0x400u };
static uint32_t host_bits(void) {
    int e = fetestexcept(FE_ALL_EXCEPT); uint32_t v = 0;
    if (e & FE_INVALID) v |= FP_VX | FP_VXSOFT;
    if (e & FE_OVERFLOW) v |= FP_OX;
    if (e & FE_UNDERFLOW) v |= FP_UX;
    if (e & FE_DIVBYZERO) v |= FP_ZX;
    if (e & FE_INEXACT) v |= FP_XX;
    return v ? v | FP_FX : 0;
}
uint64_t pp_mffs(la_cpu *c) { return (uint64_t)(c->fpscr | host_bits()); }
void pp_mtfsf(la_cpu *c, uint32_t mask, uint64_t v) {
    uint32_t cur = c->fpscr | host_bits(), nv = cur;
    for (int i = 0; i < 8; i++) if (mask & (0x80u >> i)) { uint32_t m = 0xfu << (28 - 4 * i); nv = (nv & ~m) | ((uint32_t)v & m); }
    c->fpscr = nv;
    /* the host's flags from the new sticky bits; the rounding mode from RN */
    fexcept_t fl = 0; int e = 0;
    if (nv & FP_VX) e |= FE_INVALID; if (nv & FP_OX) e |= FE_OVERFLOW; if (nv & FP_UX) e |= FE_UNDERFLOW;
    if (nv & FP_ZX) e |= FE_DIVBYZERO; if (nv & FP_XX) e |= FE_INEXACT;
    feclearexcept(FE_ALL_EXCEPT);
    if (e) { fegetexceptflag(&fl, FE_ALL_EXCEPT); fl |= (fexcept_t)e; fesetexceptflag(&fl, e); }
    static const int rn[4] = {FE_TONEAREST, FE_TOWARDZERO, FE_UPWARD, FE_DOWNWARD};
    fesetround(rn[nv & 3]);
}
/* the time base at 512 MHz (POWER8 and later), from the host clock */
uint64_t pp_timebase(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    unsigned __int128 ns = (unsigned __int128)mach_absolute_time() * tb.numer / tb.denom;
    return (uint64_t)(ns * 512 / 1000);
}
/* bpermd: eight bit indexes (the bytes of rs, big-endian order) into rb; out of range gives 0 */
uint64_t pp_bpermd(uint64_t rs, uint64_t rb) {
    uint64_t r = 0;
    for (int i = 0; i < 8; i++) {
        unsigned ix = (unsigned)(rs >> (56 - 8 * i)) & 0xff;
        uint64_t bit = ix < 64 ? (rb >> (63 - ix)) & 1 : 0;
        r |= bit << (7 - i);
    }
    return r;
}
