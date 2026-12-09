/* What code lifted from an i386 Linux program shares with the i386 Linux layer (included by the lifter's generated
   header after x86cpu.h; tools/elf2mac.py Lifter32).

   The program's memory is the 32-bit guest window (x86cpu.h: guest address x is pe2_mem + x). Its thread pointer is
   %gs, which the lifter reads as c->fsbase (the 32-bit lifter's segment base slot); set_thread_area and clone's
   CLONE_SETTLS set it. */
#pragma once
#include "x86cpu.h"

/* the selector a program reads back from %gs after set_thread_area gave it GDT entry 12 (12 << 3 | RPL 3) */
#define LX32_GS_SEL 0x63u

/* int 0x80: the system call with the program's registers in c (eax the number, ebx ecx edx esi edi ebp the
   arguments); next is the address after the instruction. Nonzero when control moved (a signal frame was built, or
   sigreturn restored the registers): the lifted code then dispatches on c->eip instead of falling through. */
int lx32_int80(cpu_t *c, uint32_t next);
