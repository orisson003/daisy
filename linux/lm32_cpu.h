/* The register file of a lifted 32-bit MIPS (o32, mipsel) Linux program, and what the lifted code shares with the
   32-bit Linux layer (linux/lx32.h, built with LX32_MIPS).

   The lift is tools/glift/mips64.py's (MIPS32 release 2 is the 32-bit subset of MIPS64 release 2, and a 32-bit value
   in a 64-bit register is kept sign-extended, as a MIPS64 processor keeps it in 32-bit mode), in window mode: guest
   address x is pe2_mem + x (its low 32 bits). The registers are mips64el's (linux/mp_cpu.h, the offsets the IR uses),
   then what the 32-bit layer keeps per thread. */
#pragma once
#include "mp_cpu.h"

typedef struct cpu_t {
    la_cpu m;                        /* the lifted code's view: %cpu */
    uint32_t depth;
    uint32_t orig_v0;                /* the system call number when the last syscall started: SA_RESTART runs it again */
    uint64_t orig_a3;                /* a3 then (the kernel restores it with v0 on a restart) */
} cpu_t;

extern uint8_t *pe2_mem;
#define MUSTTAIL __attribute__((musttail))

/* the pc and stack pointer the shared layer reads and writes; lm32_rt.c sign-extends every register again when control
   comes back from the layer (lm32_norm), so a value it writes zero-extended is never seen by the program that way */
#define LX32_PC(c) ((c)->m.pc)
#define LX32_SP(c) ((c)->m.r[29])
#define LX32_RET(c) ((c)->m.r[2])
void lm32_norm(cpu_t *c);
/* signal numbers: the layer keeps i386's (generic) numbering inside; lm32_rt.c converts at the system call and the frame */
int lm32_sig_out(int generic);      /* generic -> MIPS */
int lm32_sig_in(int mips);          /* MIPS -> generic */
uint64_t lm32_set_out(uint64_t generic_mask);
uint64_t lm32_set_in(uint64_t mips_mask_low64);
