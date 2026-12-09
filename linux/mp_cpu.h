/* The register file of a lifted mips64el (n64) Linux program (tools/glift/mips64.py writes the IR that reads and
   writes it at these offsets: OFF_R, OFF_PC, OFF_HI, OFF_LO, OFF_TP, OFF_FCSR, OFF_F, OFF_RES, CPU_SIZE there;
   change both together). The runtime (linux/la_rt.c) is the arm64 route's, built with LA_ISA_MIPS64. */
#pragma once
#include <stdint.h>
#include <stddef.h>

typedef struct la_cpu {
    uint64_t r[32];          /*   0: $0 (never written) .. $31; v0 $2, a0-a7 $4-$11, t9 $25, gp $28, sp $29, ra $31 */
    uint64_t pc;             /* 256 */
    uint64_t hi, lo;         /* 264, 272 */
    uint64_t tp;             /* 280: UserLocal (rdhwr $29), set by set_thread_area */
    uint32_t fcsr, fpad;     /* 288: the rounding mode and condition codes the program set (its flags: the host's) */
    uint64_t f[32];          /* 296: $f0-$f31, 64-bit (FR=1) */
    uint64_t res_addr, res_val, res_len;  /* 552: the reservation ll made */
} la_cpu;
_Static_assert(offsetof(la_cpu, pc) == 256 && offsetof(la_cpu, hi) == 264 && offsetof(la_cpu, lo) == 272 &&
               offsetof(la_cpu, tp) == 280 && offsetof(la_cpu, fcsr) == 288 && offsetof(la_cpu, f) == 296 &&
               offsetof(la_cpu, res_addr) == 552 && sizeof(la_cpu) == 576, "la_cpu layout (mips64el)");

#define LA_ISA_NAME "mips64"
#define LA_SP(c) ((c)->r[29])
#define LA_TP(c) ((c)->tp)
#define LA_LR(c) ((c)->r[31])
#define LA_A(c, k) ((c)->r[4 + (k)])
#define LA_SYSNR(c) ((c)->r[2])
#define LA_RET(c) ((c)->r[2])                 /* v0: a system call's result (a0 is still the first argument) */
#define LA_FARG(c, k) ((c)->f[12 + (k)])      /* n64: $f12-$f19 */
#define LA_TP_BIAS 0x7000                     /* glibc: the thread pointer is 0x7000 past the TCB's end, as on POWER */
#define LA_DTV_BIAS 0x8000
#define LA_MINSIGSTKSZ 2048
#define LA_REDZONE 0
/* MIPS numbers signals its own way (asm/signal.h) */
#define LA_SIGKILL 9
#define LA_SIGSTOP 23
#define LA_SIGCHLD 18
#define LA_SIGURG 21
#define LA_SIGWINCH 20
#define LA_SIGCONT 25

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
/* linux/mp_fp.c */
uint64_t mp_fcsr(la_cpu *c, int op, uint64_t v);
/* linux/mp_abi.c: what n64 numbers differently from the layer (generic Linux), both ways */
typedef struct { uint8_t buf[256]; uint64_t user; } mp_scratch;
void mp_in(int id, uint64_t *a, mp_scratch *s);
int64_t mp_out(int id, const uint64_t *a, int64_t r, mp_scratch *s);
int mp_errno(int64_t generic_negative);
