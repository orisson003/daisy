/* The register file of a lifted ppc64le Linux program (tools/glift/ppc64.py writes the IR that reads and writes it at
   these offsets: OFF_R, OFF_PC, OFF_LR, OFF_CTR, OFF_CR, OFF_SO, OFF_OV, OFF_CA, OFF_FPSCR, OFF_VSCR, OFF_VRSAVE,
   OFF_RES, OFF_VSR, CPU_SIZE there; change both together). The runtime (linux/la_rt.c) is the arm64 route's, built
   with LA_ISA_PPC64. A VSR is the 128-bit register value (big-endian element 0 is its top) stored little-endian:
   bytes 8-15 are doubleword 0, the FPR for VSR0-31. */
#pragma once
#include <stdint.h>
#include <stddef.h>

typedef struct la_cpu {
    uint64_t r[32];          /*   0: r0-r31; r1 the stack, r2 the TOC, r13 the thread pointer */
    uint64_t pc;             /* 256 */
    uint64_t lr, ctr;        /* 264, 272 */
    uint8_t cr[8];           /* 280: CR0-CR7, four bits each (LT 8, GT 4, EQ 2, SO 1) */
    uint8_t so, ov, ca;      /* 288: XER */
    uint8_t pad0[5];
    uint32_t fpscr, vscr, vrsave;  /* 296, 300, 304 */
    uint8_t pad1[3], vtmp;   /* 308; 311: a vector compare's CR field, handed from linux/pp_vec.c to the lift */
    uint64_t res_addr, res_val, res_len;  /* 312: the reservation larx made */
    uint64_t pad2[2];
    uint8_t vsr[64][16];     /* 352: VSR0-63 (VR n is VSR 32+n) */
} la_cpu;
_Static_assert(offsetof(la_cpu, pc) == 256 && offsetof(la_cpu, lr) == 264 && offsetof(la_cpu, ctr) == 272 &&
               offsetof(la_cpu, cr) == 280 && offsetof(la_cpu, so) == 288 && offsetof(la_cpu, ca) == 290 &&
               offsetof(la_cpu, fpscr) == 296 && offsetof(la_cpu, vscr) == 300 && offsetof(la_cpu, vrsave) == 304 &&
               offsetof(la_cpu, vtmp) == 311 && offsetof(la_cpu, res_addr) == 312 && offsetof(la_cpu, vsr) == 352 &&
               sizeof(la_cpu) == 1376, "la_cpu layout (ppc64le)");

#define LA_ISA_NAME "ppc64le"
#define LA_SP(c) ((c)->r[1])
#define LA_TP(c) ((c)->r[13])
#define LA_LR(c) ((c)->lr)
#define LA_A(c, k) ((c)->r[3 + (k)])
#define LA_SYSNR(c) ((c)->r[0])
#define LA_FPR(c, n) (*(double *)(void *)&(c)->vsr[n][8])
#define LA_FPRBITS(c, n) (*(uint64_t *)(void *)&(c)->vsr[n][8])
#define LA_TP_BIAS 0x7000                  /* glibc: r13 is the TCB's end plus 0x7000 (TLS_TCB_OFFSET) */
#define LA_DTV_BIAS 0x8000                /* DTPREL's bias: __tls_get_addr adds it back */
#define LA_MINSIGSTKSZ 8192
#define LA_REDZONE 512                     /* the kernel's gap below the stack pointer (the ABI's 288-byte red zone) */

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
/* linux/pp_vec.c */
uint64_t pp_mffs(la_cpu *c);
void pp_mtfsf(la_cpu *c, uint32_t mask, uint64_t v);
