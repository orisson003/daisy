/* The Linux i386 layer: what a 32-bit x86 Linux program, lifted by tools/elf2mac.py (build32, the 32-bit lifter),
   runs on. See docs/LINUX.md section 8b.

   Memory is one 4 GB window reserved at start (x86cpu.h: guest address x is pe2_mem + x), read-write throughout:
   the image's modules sit at their placed addresses inside it, and the layer hands out the rest (brk, mmap, the
   stack). Every system call is int 0x80 with the i386 numbers (linux/lx32_sysnr.h) and the i386 structure layouts,
   answered with the macOS call of the same meaning (linux/lx32_sys.c). Threads and signals: linux/lx32_sig.c. */
#pragma once
#if defined(LX32_MIPS)
/* the same layer for a 32-bit MIPS (o32) program: its register file (lm32_cpu.h); a unit's block map is the glift
   entry table (linux/mp_cpu.h la_unit) */
#include "lm32_cpu.h"
typedef la_unit lx32_moddesc;
#elif defined(LX32_ARM)
/* the same layer for a 32-bit ARM program (docs/LINUX.md 8d): its register file and block maps (lr32_cpu.h) */
#include "lr32_cpu.h"
typedef lr32_moddesc lx32_moddesc;
#define LX32_RET(c) ((c)->r[0])
#else
#include "lx32_cpu.h"
#define LX32_PC(c) ((c)->eip)
#define LX32_SP(c) ((c)->r[ESP])
#define LX32_RET(c) ((c)->r[EAX])
#endif
#include <stdint.h>
#include <setjmp.h>
#include <pthread.h>

/* the block map of a lifted unit, as pe2mac/lift_a64.py emits it for 32-bit code (the layout of pe2.h's
   pe2_entry/pe2_moddesc, named apart so pe2.h's Windows macros stay out of the Linux layer) */
#if !defined(LX32_ARM) && !defined(LX32_MIPS)
typedef struct { uint32_t orig, pad; uint64_t neu; } lx32_entry;
typedef struct { uint32_t base, count; const lx32_entry *map, *fix; uint64_t nfix; const lx32_entry *ret; uint64_t nret; } lx32_moddesc;
#endif

typedef struct lx32_chunk { uint32_t at, size; const uint8_t *bytes; } lx32_chunk;    /* at: guest address */
/* a module of a glibc set: where it is placed, and for the libraries ld.so maps itself, the file's bytes */
typedef struct lx32_mod { const char *soname, *file; const uint8_t *bytes; uint32_t size, lo, hi; } lx32_mod;
typedef struct {
    uint32_t entry;                  /* the program's entry point (AT_ENTRY) */
    uint32_t start;                  /* the process's first instruction: ld.so's entry for a glibc set, else entry */
    uint32_t phdr, phnum, phent;     /* AT_PHDR/AT_PHNUM/AT_PHENT (phdr 0: none) */
    const char *name;                /* the program's name: its folders under ~/Library */
    uint32_t ldso_base;              /* AT_BASE: ld.so's load bias, 0 for a static program */
    uint32_t end;                    /* the end of the program's own span: brk starts here */
    uint32_t nchunk; const lx32_chunk *chunks;
    uint32_t nmap; const lx32_moddesc *const *maps;
    uint32_t nmod; const lx32_mod *mods;
} lx32_image;
extern const lx32_image lx32_img;

/* the window's layout (guest addresses): the image below LX32_TOP (tools/elf2mac.py I386_TOP), the main stack under
   LX32_STACK_TOP, runtime functions at LX32_STUB_BASE (never memory: a64_go runs them) */
#define LX32_TOP        0xf0000000u
#define LX32_STACK_TOP  0xfe000000u
#define LX32_STUB_BASE  0xffff0000u
enum { LX32_STUB_RT_SIGRETURN, LX32_STUB_SIGRETURN, LX32_NSTUB };
#define LX32_STUB(k) (LX32_STUB_BASE + 16u * (k))

/* guest <-> host */
#define G2H(a) ((void *)(pe2_mem + (uint32_t)(a)))
static inline uint32_t H2G(const void *p) { return (uint32_t)((const uint8_t *)p - pe2_mem); }

/* the window's address space (lx32_rt.c): what is in use, so mmap never hands out the image, the stack or the heap */
uint32_t lx32_map(uint32_t at, uint32_t len, int fixed, int noreplace);   /* 0: no room (or EEXIST for noreplace) */
void lx32_unmap(uint32_t at, uint32_t len);
int lx32_mapped(uint32_t at, uint32_t len);
void lx32_zero(uint32_t at, uint32_t len);                                  /* fresh zero pages where whole */
extern uint32_t lx32_brk_lo, lx32_brk_cur, lx32_brk_hi;
extern uint32_t lx32_stack_size;
extern char lx32_exe[1024];

/* ---------------------------------------------------------------- threads and signals (lx32_sig.c) */
typedef struct lx32_siginfo { int code, pid; uint32_t addr; int timerid, overrun; uint32_t value; } lx32_siginfo;   /* the last three: SI_TIMER */
typedef struct lx32_thread {
    cpu_t *c;
    jmp_buf base;                    /* lx32_run's dispatch point: a synchronous signal restarts from here */
    pthread_t pt;
    int tid;
    uint64_t mask;                   /* blocked, bit s-1 */
    uint64_t pending;                /* atomic */
    lx32_siginfo info[65];
    uint32_t ss_sp, ss_size; int ss_on;
    uint64_t waitset;                /* rt_sigtimedwait in progress: the signals it takes (atomic) */
    uint32_t clear_tid;              /* CLONE_CHILD_CLEARTID / set_tid_address */
    struct lx32_thread *next;
} lx32_thread;
extern __thread lx32_thread *lx32_self;
extern volatile int lx32_sig_flag;
lx32_thread *lx32_thread_main(cpu_t *c);
__attribute__((noreturn)) void lx32_run(lx32_thread *t);
void lx32_check(cpu_t *c);                                   /* at a64_go: deliver what is pending */
int lx32_deliver(cpu_t *c, lx32_thread *t, uint32_t eip);    /* 1: a frame was built (c->eip is the handler) */
int lx32_sigreturn(cpu_t *c, int rt);                        /* the two sigreturn calls: registers from the frame */
int64_t lx32_sig_call(uint32_t nr, const uint32_t *a, cpu_t *c, uint32_t next, int *moved);   /* the thread/signal calls */
int lx32_has_handler(int sig);
__attribute__((noreturn)) void lx32_sync_signal(cpu_t *c, int sig, const lx32_siginfo *si, uint32_t eip);
int lx32_errno(int mac_errno);
int lx32_restartable(uint32_t nr);                           /* a call SA_RESTART runs again after EINTR */
/* after a system call: deliver the first pending signal; eip is where the program goes on (next), at the int 0x80
   itself, which runs again (eax = nr) when the call was cut short and the handler asked for SA_RESTART */
int lx32_deliver_restart(cpu_t *c, lx32_thread *t, uint32_t next, uint32_t nr, int64_t r, uint32_t at);
int64_t lx32_futex(uint32_t uaddr, int op, uint32_t val, int64_t ns, uint32_t uaddr2, uint32_t val2, uint32_t val3);
