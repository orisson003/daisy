/* The register file of a lifted riscv64 Linux program (tools/glift/rv64.py writes the IR that reads and writes it at
   these offsets: OFF_X, OFF_PC, OFF_FRM, OFF_FFLAGS, OFF_F, OFF_RES, CPU_SIZE there; change both together). The
   runtime (linux/la_rt.c) is the arm64 route's, built with LA_ISA_RV64: the macros below name the registers it uses. */
#pragma once
#include <stdint.h>
#include <stddef.h>

typedef struct la_cpu {
    uint64_t x[32];          /*   0: x0 (never written) .. x31; ra x1, sp x2, gp x3, tp x4, a0-a7 x10-x17 */
    uint64_t pc;             /* 256: where la_go goes next */
    uint32_t frm;            /* 264: the dynamic rounding mode (fcsr bits 5-7) */
    uint32_t fflags;         /* 268: exception flags the program wrote (the host's own are or'ed in when read) */
    uint64_t f[32];          /* 272: f0-f31, a single NaN-boxed in the low half */
    uint64_t res_addr, res_val;  /* 528: the reservation lr made (address, value) */
    uint64_t pad[2];
} la_cpu;
_Static_assert(offsetof(la_cpu, pc) == 256 && offsetof(la_cpu, frm) == 264 && offsetof(la_cpu, fflags) == 268 &&
               offsetof(la_cpu, f) == 272 && offsetof(la_cpu, res_addr) == 528 && sizeof(la_cpu) == 560, "la_cpu layout (riscv64)");

#define LA_ISA_NAME "riscv64"
#define LA_SP(c) ((c)->x[2])
#define LA_TP(c) ((c)->x[4])
#define LA_LR(c) ((c)->x[1])
#define LA_A(c, k) ((c)->x[10 + (k)])
#define LA_SYSNR(c) ((c)->x[17])
#define LA_FARG(c, k) ((c)->f[10 + (k)])
#define LA_TP_BIAS 0                       /* glibc: tp is the end of the TCB (TLS_TCB_OFFSET 0) */
#define LA_DTV_BIAS 0x800                /* DTPREL's bias: __tls_get_addr adds it back */
#define LA_MINSIGSTKSZ 2048
#define LA_REDZONE 0

typedef struct la_entry { uint64_t addr; void (*fn)(la_cpu *c); } la_entry;
typedef void la_fn(la_cpu *c);
typedef struct la_unit { uint64_t lo, hi; const la_entry *entries; const uint64_t *n; } la_unit;
extern const la_unit la_units[];
extern const uint32_t la_nunits;
extern const uint64_t la_hwcap, la_hwcap2;
void la_go(la_cpu *c);
int la_svc(la_cpu *c, uint64_t next);
la_cpu *la_thread_cpu(void);
uint64_t la_guest_call(uint64_t fn, const uint64_t *args, int n, const uint64_t *fargs, int nf, uint64_t *fret);
uint64_t la_guest_redirect(la_cpu *c, uint64_t fn);
__attribute__((noreturn)) void la_trap(la_cpu *c, uint64_t pc, int sig);
__attribute__((noreturn)) void la_unlifted(la_cpu *c, uint64_t pc, const char *why);
__attribute__((noreturn)) void la_nocode(la_cpu *c, uint64_t pc);
uint64_t la_cntvct(void);
/* linux/rv_fp.c: the floating-point status the program reads and writes (fflags with the host's flags, frm into the
   host's rounding) */
uint32_t rv_fcsr_get(la_cpu *c);
void rv_fcsr_set(la_cpu *c, uint32_t v);
