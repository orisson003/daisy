/* What lifted code and the Linux layer share beyond cpu_t (included by the lifter's lxa.h and by lx.h).

   lx_cpu is cpu_t with one more word: the guest address a signal handler's return (rt_sigreturn) resumes at when it
   is inside a lifted block. a64_go hands such an address to the block that holds it, and the block's resume table
   (tools/elf2mac.py LinuxLifter.block) jumps to the instruction: every instruction that can fault, every division,
   and the instruction after each, so both "retry the access" and "skip the instruction" work. */
#pragma once
#include "x86cpu.h"
typedef struct lx_cpu { cpu_t c; uint64_t resume; } lx_cpu;
#define LX_RESUME(c) (((lx_cpu *)(c))->resume)
/* set by rt_sigreturn: the next dispatch may land inside a block (a fault's retry or skip). Any other dispatch to an
   address inside a block is a jump to code discovery never made a block (a jump table entry it missed), and is named
   as that, not as a signal return */
extern __thread int lx_resuming;
/* the syscall instruction; nonzero when control moved (a signal frame was built, or rt_sigreturn restored the
   registers): the lifted code then dispatches on c->eip instead of falling through */
int lx_syscall(cpu_t *c, uint64_t next);
