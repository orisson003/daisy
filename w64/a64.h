/* The 64-bit runtime on arm64. w64.h includes this in place of its x86-64 calling macros.

   A 64-bit program runs as code lifted to arm64 (pe2mac/lift_a64.py): its registers live in a cpu_t, and a call from
   it to a function of ours lands in the dispatcher (w64/a64glue.c) with the arguments where the Windows x64
   convention puts them (rcx, rdx, r8, r9 or xmm0-3, then the stack). arm64 has no ms_abi, so every function the
   program can reach (each WINAPI64 definition: the W64() natives, COM methods, window procedures of ours) gets a thunk
   made at build time by tools/a64thunks.py, which reads the arguments by position and calls the C function with the
   arm64 convention. WINAPI64 is therefore empty here: these are ordinary C functions to the rest of the runtime.

   Calls the other way (our code calling the program's code) go through a64_call64 when they are written with
   WCALL/GCALL, or through a native entry point (a64_cb/a64_cbm, w64/a64entry.h) for a pointer that native code calls
   with the arm64 convention: typed callback parameters and A64_FN. Any other call into the program's code faults on
   the program's non-executable pages and the fault handler turns it into the same call, with floating point
   arguments placed by what the lifter read from the function. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#define GUEST64 1
#include "x86cpu.h"

#ifdef A64_GEN
#define WINAPI64 __a64__                         /* tools/a64thunks.py looks for the definitions this marks */
#else
#define WINAPI64
#endif

/* a thunk: the C function, the entry the dispatcher runs for it, its name (for messages) */
typedef struct { void *fn; void (*thunk)(cpu_t *); const char *name; } a64_thunk;
#define A64_REAL(x) (__builtin_classify_type(x) == 8)
#define A64_HIDDEN_RET(T) ((__builtin_classify_type(*(__typeof__(T) *)0) == 12 || __builtin_classify_type(*(__typeof__(T) *)0) == 13) && \
                           sizeof(T) != 1 && sizeof(T) != 2 && sizeof(T) != 4 && sizeof(T) != 8)
/* argument k of a Windows x64 call: rcx rdx r8 r9 (xmm0-3 for floating point), then the stack above the return
   address and 32 bytes of shadow space; a structure that is not 1, 2, 4 or 8 bytes is passed by its address */
static inline uint64_t a64_slot(cpu_t *c, int k) {
    static const int reg[4] = {1, 2, 8, 9};
    return k < 4 ? c->r[reg[k]] : *(uint64_t *)(uintptr_t)(c->r[4] + 8 + 8 * (uint64_t)k);
}
/* a native entry point that calls the program's function at p (p itself when it is not the program's) */
void *a64_cb(void *p);
void *a64_cbm(void *p, unsigned fp_mask);           /* bit k: the callback's argument k is floating point */
#define A64_CB_SIG 0x100u                            /* fp_mask unknown here: use what the lifter read from the function */
#define A64_FN(p) ((__typeof__(p))a64_cb((void *)(p)))  /* a stored pointer of the program, before our code calls it */
/* the Windows positions of a callback's first 8 arguments from arm64's registers: integer arguments come from x0-x7
   in order and floating point ones from d0-d7 in order, whatever their position */
static inline void a64_cb_args(unsigned fp_mask, const uint64_t *x, const uint64_t *d, uint64_t *out) {
    int xi = 0, di = 0;
    for (int k = 0; k < 8; k++) out[k] = (fp_mask >> k & 1) ? d[di++] : x[xi++];
}
static inline void a64_in(void *v, size_t n, int real, int k, cpu_t *c) {
    if (real && k < 4) { memcpy(v, &c->x[k], n); return; }
    uint64_t s = a64_slot(c, k);
    if (n == 1 || n == 2 || n == 4 || n == 8) memcpy(v, &s, n); else memcpy(v, (void *)(uintptr_t)s, n);
}
static inline void a64_out(const void *v, size_t n, int real, int hidden, cpu_t *c) {
    if (real) { memset(&c->x[0], 0, 16); memcpy(&c->x[0], v, n); return; }
    if (hidden) { memcpy((void *)(uintptr_t)c->r[1], v, n); c->r[0] = c->r[1]; return; }
    c->r[0] = 0; memcpy(&c->r[0], v, n);
}

/* variadic functions: the thunk points a64_va at the first variadic argument in the program's own stack (it writes
   rcx..r9 into the shadow space first, as a Windows variadic callee does), so a va_list is a plain pointer to 8-byte
   slots there, exactly the Windows layout */
extern __thread char *a64_va;
static inline char *a64_va_at(cpu_t *c, int k) {
    uint64_t *sh = (uint64_t *)(uintptr_t)(c->r[4] + 8);
    sh[0] = c->r[1]; sh[1] = c->r[2]; sh[2] = c->r[8]; sh[3] = c->r[9];
    return (char *)(sh + k);
}
#define __builtin_ms_va_list char *
#define __builtin_ms_va_start(a, last) ((a) = a64_va)
#define __builtin_ms_va_end(a) ((void)(a))
#define __builtin_ms_va_copy(d, s) ((d) = (s))
#define __builtin_ms_va_arg(a, T) (*(T *)(((a) += 8) - 8))

/* the Windows x64 frame of a call from native code into the program: arguments 4 and up on the stack above 32 bytes
   of shadow space, the return address (an end marker), arguments 0-3 in rcx/rdx/r8/r9 and in xmm0-3 alike (the callee
   reads whichever its type says). Below the current stack pointer, so a call made while the program runs (a window
   procedure from inside DispatchMessage) leaves the caller's frame alone. Returns the new rsp */
static inline uint64_t a64_frame(cpu_t *c, uint64_t fn, int n, const uint64_t *args, uint64_t marker) {
    uint64_t sp = ((c->r[4] - 256) & ~15ull) - 8 * (uint64_t)(n > 4 ? (n + 1) & ~1 : 4);
    for (int k = 4; k < n; k++) ST64(0, sp + 8 * k, args[k]);
    sp -= 8; ST64(0, sp, marker);
    static const int reg[4] = {1, 2, 8, 9};
    for (int k = 0; k < 4; k++) { c->r[reg[k]] = k < n ? args[k] : 0; memset(&c->x[k], 0, 16); if (k < n) c->x[k].q[0] = args[k]; }
    c->r[4] = sp; c->eip = fn;
    return sp;
}
/* calls into the program's code (or to a function of ours by its address: the dispatcher runs its thunk) */
uint64_t a64_call64(uint64_t fn, int n, const uint64_t *args);
cpu_t *a64_cpu(void);                            /* this thread's register file */
#define A64_A(x) (uint64_t)(uintptr_t)(x)
#define A64_N(...) A64_N_(__VA_ARGS__, 8, 7, 6, 5, 4, 3, 2, 1)
#define A64_N_(a, b, c, d, e, f, g, h, n, ...) n
#define A64_M1(a) A64_A(a)
#define A64_M2(a, ...) A64_A(a), A64_M1(__VA_ARGS__)
#define A64_M3(a, ...) A64_A(a), A64_M2(__VA_ARGS__)
#define A64_M4(a, ...) A64_A(a), A64_M3(__VA_ARGS__)
#define A64_M5(a, ...) A64_A(a), A64_M4(__VA_ARGS__)
#define A64_M6(a, ...) A64_A(a), A64_M5(__VA_ARGS__)
#define A64_M7(a, ...) A64_A(a), A64_M6(__VA_ARGS__)
#define A64_M8(a, ...) A64_A(a), A64_M7(__VA_ARGS__)
#define A64_CAT(a, b) A64_CAT_(a, b)
#define A64_CAT_(a, b) a##b
#define WCALL(p, h, m, wp, lp) ((int64_t)a64_call64(A64_A(p), 4, (const uint64_t[]){A64_A(h), (uint64_t)(m), (uint64_t)(wp), (uint64_t)(lp)}))
#define GCALL(type, f, n, ...) ((type)a64_call64(A64_A(f), (n), (const uint64_t[]){A64_CAT(A64_M, A64_N(__VA_ARGS__))(__VA_ARGS__)}))
