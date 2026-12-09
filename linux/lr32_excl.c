/* Exclusive access and FPSCR for a lifted 32-bit ARM program (linux/lr32_lift.h): the one copy the runtime
   (tools/elf2mac.py build_arm) and la32's selftest harness both build. */
#include "lr32_lift.h"
#include <fenv.h>

/* ldrex/strex: the monitor is this thread's (address, value); a store-exclusive succeeds when the word still holds
   what the load-exclusive read, by a compare-and-swap on it. That is what glibc's atomics need (they retry on 1). */
static _Thread_local uint32_t ex_addr = 1u, ex_bits;
static _Thread_local uint64_t ex_val;
uint32_t lr32_ldrex(uint8_t *M, uint32_t a, int bits) {
    uint32_t v = bits == 8 ? __atomic_load_n(M + a, __ATOMIC_SEQ_CST)
               : bits == 16 ? __atomic_load_n((uint16_t *)(M + a), __ATOMIC_SEQ_CST) : __atomic_load_n((uint32_t *)(M + a), __ATOMIC_SEQ_CST);
    ex_addr = a; ex_bits = (uint32_t)bits; ex_val = v;
    return v;
}
uint32_t lr32_strex(uint8_t *M, uint32_t a, uint32_t v, int bits) {
    if (ex_addr != a || ex_bits != (uint32_t)bits) return 1;
    ex_addr = 1u; int ok;
    if (bits == 8) { uint8_t o = (uint8_t)ex_val; ok = __atomic_compare_exchange_n(M + a, &o, (uint8_t)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }
    else if (bits == 16) { uint16_t o = (uint16_t)ex_val; ok = __atomic_compare_exchange_n((uint16_t *)(M + a), &o, (uint16_t)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }
    else { uint32_t o = (uint32_t)ex_val; ok = __atomic_compare_exchange_n((uint32_t *)(M + a), &o, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }
    return ok ? 0 : 1;
}
uint64_t lr32_ldrex64(uint8_t *M, uint32_t a) {
    uint64_t v = __atomic_load_n((uint64_t *)(M + a), __ATOMIC_SEQ_CST);
    ex_addr = a; ex_bits = 64; ex_val = v; return v;
}
uint32_t lr32_strex64(uint8_t *M, uint32_t a, uint64_t v) {
    if (ex_addr != a || ex_bits != 64) return 1;
    ex_addr = 1u; uint64_t o = ex_val;
    return __atomic_compare_exchange_n((uint64_t *)(M + a), &o, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1;
}
void lr32_clrex(void) { ex_addr = 1u; }

/* FPSCR's rounding mode (bits 23:22) onto the host's: what VCVTR and the arithmetic round with */
void lr32_fpscr(cpu_t *c) {
    static const int m[4] = {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO};
    fesetround(m[(c->fpscr >> 22) & 3u]);
}

