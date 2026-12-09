/* The register file of a lifted arm64 Linux program (tools/a64lift/la64.py writes the IR that reads and writes it at
   these offsets: OFF_X, OFF_SP, OFF_PC, OFF_NZCV, OFF_TP, OFF_V, CPU_SIZE there; change both together). */
#pragma once
#include <stdint.h>
#include <stddef.h>

typedef struct la_cpu {
    uint64_t x[31];          /*   0: x0-x30 */
    uint64_t sp;             /* 248 */
    uint64_t pc;             /* 256: where la_go goes next */
    uint8_t nzcv[4];         /* 264: N, Z, C, V, one byte each (0 or 1) */
    uint32_t pad0;
    uint64_t tp;             /* 272: tpidr_el0, the thread pointer */
    uint64_t pad1;
    uint8_t v[32][16];       /* 288: v0-v31, 128 bits each */
} la_cpu;
_Static_assert(offsetof(la_cpu, sp) == 248 && offsetof(la_cpu, pc) == 256 && offsetof(la_cpu, nzcv) == 264 &&
               offsetof(la_cpu, tp) == 272 && offsetof(la_cpu, v) == 288 && sizeof(la_cpu) == 800, "la_cpu layout");

/* the names linux/la_rt.c uses for this machine's registers (linux/rv_cpu.h and pp_cpu.h give the same names
   theirs: the runtime is one file for the three lifted routes) */
#define LA_ISA_A64 1
#define LA_ISA_NAME "aarch64"
#define LA_SP(c) ((c)->sp)
#define LA_TP(c) ((c)->tp)
#define LA_LR(c) ((c)->x[30])
#define LA_A(c, k) ((c)->x[k])
#define LA_SYSNR(c) ((c)->x[8])
#define LA_TP_BIAS 0
#define LA_DTV_BIAS 0                /* DTPREL's bias: __tls_get_addr adds it back */
#define LA_MINSIGSTKSZ 5120
#define LA_REDZONE 0

/* one lifted region (a function of la<k>.ll): enters at c->pc, leaves by a guaranteed tail call */
typedef void la_fn(la_cpu *c);
typedef struct la_entry { uint64_t addr; la_fn *fn; } la_entry;
/* a lifted unit (the program, or one kit library in its slot, lifted and cached on its own): its address span and
   its entry table, sorted by address (la_tab.ll of the unit, generated) */
typedef struct la_unit { uint64_t lo, hi; const la_entry *entries; const uint64_t *n; } la_unit;
extern const la_unit la_units[];          /* la_image.c, generated */
extern const uint32_t la_nunits;
/* the hardware capabilities the program is told it has (AT_HWCAP, AT_HWCAP2): what the lift carries on both slices
   (tools/a64lift/la64.py HWCAP, generated into la_image.c) */
extern const uint64_t la_hwcap, la_hwcap2;

void la_go(la_cpu *c);                                    /* run from c->pc */
int la_svc(la_cpu *c, uint64_t next);                     /* svc #0; nonzero: control moved, la_go goes on */
int64_t la_bridge(la_cpu *c, uint32_t id);                /* a bridged library's stub (linux/lx_bridge.c) */
la_cpu *la_thread_cpu(void);                              /* this thread's registers (a host thread gets its own) */
/* run a guest function on this thread's registers until it returns: integer arguments in x0.., floating-point ones
   (their bits) in v0..; x0 back, and v0's low 64 bits in *fret */
uint64_t la_guest_call(uint64_t fn, const uint64_t *args, int n, const uint64_t *fargs, int nf, uint64_t *fret);
/* the same with the registers and stack as they are (a bridged stub's caller set them): x0 back, all of v0 in fret */
uint64_t la_guest_redirect(la_cpu *c, uint64_t fn);
__attribute__((noreturn)) void la_trap(la_cpu *c, uint64_t pc, int sig);
__attribute__((noreturn)) void la_unlifted(la_cpu *c, uint64_t pc, const char *why);
__attribute__((noreturn)) void la_nocode(la_cpu *c, uint64_t pc);
uint64_t la_cntvct(void);
