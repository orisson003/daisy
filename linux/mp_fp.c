/* The FPU control and status register and the unaligned loads and stores of a lifted mips64el program
   (tools/glift/mips64.py calls these).

   FCSR: RM (bits 0-1: nearest, zero, +inf, -inf), the flags (bits 2-6: inexact, underflow, overflow, divide by zero,
   invalid), the enables (7-11, kept as written), the cause (12-17), FCC0 (bit 23) and FCC1-7 (bits 25-31), FS (24).
   The lifted code runs on the host's FPU, so the flags are the host's: a read ors them in, a write sets them; the
   rounding mode goes to the host's. */
#include "mp_cpu.h"
#include <fenv.h>
#include <string.h>

static uint32_t host_flags(void) {
    int e = fetestexcept(FE_ALL_EXCEPT);
    return (e & FE_INEXACT ? 1u << 2 : 0) | (e & FE_UNDERFLOW ? 1u << 3 : 0) | (e & FE_OVERFLOW ? 1u << 4 : 0) |
           (e & FE_DIVBYZERO ? 1u << 5 : 0) | (e & FE_INVALID ? 1u << 6 : 0);
}
/* op 0: read; 1: write (ctc1 $31); 2 + bit: set condition-code bit `bit` to v (c.cond.fmt) */
uint64_t mp_fcsr(la_cpu *c, int op, uint64_t v) {
    if (op == 0) return c->fcsr | host_flags();
    if (op == 1) {
        c->fcsr = (uint32_t)v & ~0x7cu;                      /* the flags live in the host */
        feclearexcept(FE_ALL_EXCEPT);
        int e = 0;
        if (v & (1u << 2)) e |= FE_INEXACT; if (v & (1u << 3)) e |= FE_UNDERFLOW; if (v & (1u << 4)) e |= FE_OVERFLOW;
        if (v & (1u << 5)) e |= FE_DIVBYZERO; if (v & (1u << 6)) e |= FE_INVALID;
        if (e) { fexcept_t fl = 0; fegetexceptflag(&fl, FE_ALL_EXCEPT); fl |= (fexcept_t)e; fesetexceptflag(&fl, e); }
        static const int rm[4] = {FE_TONEAREST, FE_TOWARDZERO, FE_UPWARD, FE_DOWNWARD};
        fesetround(rm[v & 3]);
        return 0;
    }
    int bit = op - 2;
    c->fcsr = (c->fcsr & ~(1u << bit)) | ((uint32_t)(v & 1) << bit);
    return 0;
}

/* lwl, lwr, ldl, ldr (0-3: the merged register back) and swl, swr, sdl, sdr (4-7), little-endian: the left forms take
   the bytes from the aligned unit's start up to ea (the value's high end), the right forms from ea to the unit's end
   (its low end) */
uint64_t mp_unaligned(int code, uint64_t ea, uint64_t rt) {
    int dw = code == 2 || code == 3 || code == 6 || code == 7, n = dw ? 8 : 4;
    uint64_t base = ea & ~(uint64_t)(n - 1); int b = (int)(ea & (uint64_t)(n - 1));
#ifdef LX32_MIPS
    extern uint8_t *pe2_mem;
    uint8_t *m = pe2_mem + (uint32_t)base;                  /* o32: an offset in the 32-bit window */
#else
    uint8_t *m = (uint8_t *)(uintptr_t)base;
#endif
    uint8_t reg[8]; memcpy(reg, &rt, 8);
    int left = code == 0 || code == 2 || code == 4 || code == 6;
    if (code < 4) {
        uint8_t v[8]; memcpy(v, reg, 8);
        if (left) for (int k = 0; k <= b; k++) v[n - 1 - b + k] = m[k];      /* memory 0..b -> the register's top b+1 bytes */
        else for (int k = b; k < n; k++) v[k - b] = m[k];                    /* memory b..n-1 -> the register's low bytes */
        uint64_t r; memcpy(&r, v, 8);
        if (!dw) {
            uint32_t w = (uint32_t)r;
            if (left || b == 0) r = (uint64_t)(int64_t)(int32_t)w;         /* lwl, and lwr of a whole word, sign-extend */
            else r = (rt & ~0xffffffffull) | w;
        }
        return r;
    }
    if (left) for (int k = 0; k <= b; k++) m[k] = reg[n - 1 - b + k];
    else for (int k = b; k < n; k++) m[k] = reg[k - b];
    return 0;
}
