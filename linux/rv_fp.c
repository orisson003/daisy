/* The floating-point status and the counters of a lifted riscv64 program (tools/glift/rv64.py calls these).

   fcsr is frm (the dynamic rounding mode, bits 5-7) and fflags (NV 16, DZ 8, OF 4, UF 2, NX 1). The lifted code runs on
   the host's floating-point unit, so the flags it raises are the host's: reading fflags ors the host's flags into the
   ones the program wrote, writing them clears the host's; writing frm sets the host's rounding mode. An instruction
   with a static rounding mode (not the dynamic one) computes here with the host's mode set to it for that one
   operation. RMM (round to nearest, ties away) has no host mode: it rounds to nearest, ties to even, which differs only
   on an exact tie. */
#include "rv_cpu.h"
#include <fenv.h>
#include <math.h>

static uint32_t host_flags(void) {
    int e = fetestexcept(FE_ALL_EXCEPT);
    return (e & FE_INVALID ? 16u : 0) | (e & FE_DIVBYZERO ? 8u : 0) | (e & FE_OVERFLOW ? 4u : 0) | (e & FE_UNDERFLOW ? 2u : 0) |
           (e & FE_INEXACT ? 1u : 0);
}
static const int rm2fe[8] = {FE_TONEAREST, FE_TOWARDZERO, FE_DOWNWARD, FE_UPWARD, FE_TONEAREST, FE_TONEAREST, FE_TONEAREST, FE_TONEAREST};

uint32_t rv_fcsr_get(la_cpu *c) { return ((c->frm & 7) << 5) | ((c->fflags | host_flags()) & 31); }
void rv_fcsr_set(la_cpu *c, uint32_t v) {
    c->frm = (v >> 5) & 7; c->fflags = v & 31;
    feclearexcept(FE_ALL_EXCEPT);
    fesetround(rm2fe[c->frm]);
}

/* csrrw/csrrs/csrrc (op 1, 2, 3; 0: read only) on fflags (1), frm (2), fcsr (3) and the counters (cycle 0xc00, time
   0xc01, instret 0xc02: one clock, la_cntvct's 24 MHz, the frequency riscv_hwprobe reports); the old value back */
uint64_t rv_csr(la_cpu *c, uint32_t csr, uint32_t op, uint64_t val) {
    uint64_t old;
    switch (csr) {
    case 1: old = rv_fcsr_get(c) & 31; break;
    case 2: old = c->frm & 7; break;
    case 3: old = rv_fcsr_get(c); break;
    default: return la_cntvct();
    }
    if (!op) return old;
    uint64_t nv = op == 1 ? val : op == 2 ? (old | val) : (old & ~val);
    if (csr == 1) rv_fcsr_set(c, (c->frm << 5) | (uint32_t)(nv & 31));
    else if (csr == 2) rv_fcsr_set(c, ((uint32_t)(nv & 7) << 5) | (rv_fcsr_get(c) & 31));
    else rv_fcsr_set(c, (uint32_t)(nv & 0xff));
    return old;
}

/* op: 0 add, 1 sub, 2 mul, 3 div, 4 sqrt (of a), 5 fused a * b + c, 6 a rounded to single precision (as a double) */
static double fop_d(int op, double a, double b, double c) {
    volatile double r;
    switch (op) {
    case 0: r = a + b; break;
    case 1: r = a - b; break;
    case 2: r = a * b; break;
    case 3: r = a / b; break;
    case 4: r = sqrt(a); break;
    case 5: r = fma(a, b, c); break;
    default: r = (double)(volatile float)(float)a; break;
    }
    return r;
}
double rv_fop_d(int op, int rm, double a, double b, double c) {
    int save = fegetround(); fesetround(rm2fe[rm & 7]);
    double r = fop_d(op, a, b, c);
    fesetround(save);
    return r;
}
float rv_fop_s(int op, int rm, float a, float b, float c) {
    int save = fegetround(); fesetround(rm2fe[rm & 7]);
    volatile float r;
    switch (op) {
    case 0: r = a + b; break;
    case 1: r = a - b; break;
    case 2: r = a * b; break;
    case 3: r = a / b; break;
    case 4: r = sqrtf(a); break;
    default: r = fmaf(a, b, c); break;
    }
    fesetround(save);
    return r;
}
/* integer -> float with a static rounding mode (sg: signed) */
double rv_cvt_d(int sg, int rm, int64_t v) {
    int save = fegetround(); fesetround(rm2fe[rm & 7]);
    volatile double r = sg ? (double)v : (double)(uint64_t)v;
    fesetround(save); return r;
}
float rv_cvt_s(int sg, int rm, int64_t v) {
    int save = fegetround(); fesetround(rm2fe[rm & 7]);
    volatile float r = sg ? (float)v : (float)(uint64_t)v;
    fesetround(save); return r;
}
/* fclass: one bit of ten (-inf, -normal, -subnormal, -0, +0, +subnormal, +normal, +inf, signaling NaN, quiet NaN) */
uint64_t rv_fclass(uint64_t bits, int d) {
    int neg = d ? (int)(bits >> 63) : (int)((bits >> 31) & 1);
    uint64_t exp = d ? (bits >> 52) & 0x7ff : (bits >> 23) & 0xff, emax = d ? 0x7ff : 0xff;
    uint64_t man = d ? bits & ((1ull << 52) - 1) : bits & ((1u << 23) - 1), qbit = d ? 1ull << 51 : 1u << 22;
    if (exp == emax) {
        if (!man) return neg ? 1u << 0 : 1u << 7;
        return (man & qbit) ? 1u << 9 : 1u << 8;
    }
    if (!exp) {
        if (!man) return neg ? 1u << 3 : 1u << 4;
        return neg ? 1u << 2 : 1u << 5;
    }
    return neg ? 1u << 1 : 1u << 6;
}
