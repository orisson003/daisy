/* The register file of a lifted 32-bit ARM Linux program (tools/a32lift/la32.py, docs/LINUX.md 8d), and what the
   lifted code shares with the 32-bit Linux layer (linux/lx32.h, built with LX32_ARM).

   Memory is the i386 route's 4 GB guest window: guest address x is pe2_mem + x. r[15] holds the address the program
   goes on at when control is outside lifted code (a dispatch, a signal, a new thread), with bit 0 set for Thumb: the
   key la32 gives each block. The flags live one per word (0 or 1), as the lifted code keeps them in locals. */
#pragma once
#include <stdint.h>

typedef struct cpu_t {
    uint32_t r[16];
    uint32_t n, z, c, v;            /* NZCV */
    uint32_t q, ge;                 /* the sticky saturation flag, the four GE bits (ARMv6 SIMD) */
    uint32_t tp;                    /* TPIDRURO, the thread pointer: set_tls, mrc p15, 0, rN, c13, c0, 3 */
    uint32_t fpscr;
    uint32_t orig_r0;               /* r0 when the last svc started: a call SA_RESTART runs again gets it back */
    uint32_t depth;
    union { uint64_t d[32]; uint32_t s[64]; } vf;  /* d0-d31; s0-s31 are the halves of d0-d15 (s[2k] the low one) */
} cpu_t;

extern uint8_t *pe2_mem;
#define MUSTTAIL __attribute__((musttail))

/* a block of a lifted unit: its key and its function, sorted by key (la32 Lifter.emit) */
typedef struct { uint32_t key; void (*fn)(cpu_t *); } lr32_entry;
typedef struct { const lr32_entry *map; uint32_t count; } lr32_moddesc;

/* the pc and stack pointer the shared layer reads (linux/lx32_sig.c) */
#define LX32_PC(c) ((c)->r[15])
#define LX32_SP(c) ((c)->r[13])
