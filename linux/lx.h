/* The Linux layer: what a Linux x86-64 program, lifted to arm64 by pe2mac/lift_a64.py (tools/elf2mac.py), runs on.

   The program's code is lifted ahead of time; its image (data, read-only data, the bytes of its code, which some
   programs read) is mapped at the base the lift chose, and every Linux system call the program makes lands in
   lx_syscall with the program's registers in a cpu_t. Numbers are Linux's, results are Linux's (a negative errno);
   the work is done with the macOS call of the same meaning. See docs/LINUX.md. */
#pragma once
#define GUEST64 1
#include "lx_cpu.h"
#include <stdint.h>
#include <setjmp.h>
#include <pthread.h>

/* the program's image as tools/elf2mac.py wrote it (lx_image.c, generated) */
typedef struct {
    uint64_t base, size, entry;      /* where it is mapped, its length, the entry point (all after the move) */
    uint64_t phdr;                   /* address of its program headers in the image (AT_PHDR), or 0 */
    uint32_t phnum, phent;
    const char *name;                /* the program's name: the per-program folders under ~/Library */
    const struct lx_link *link;      /* the libraries linked in at build time, or 0 for a static program */
    uint32_t nchunk; const struct lx_chunk *chunks;   /* the image's bytes, module by module */
    uint32_t nmap; const a64_mod64 *const *maps;      /* the lifted units' block maps (the program's, each kit library's) */
} lx_image;
typedef struct lx_chunk { uint64_t off, size; const uint8_t *bytes; } lx_chunk;   /* off: from base */
/* a function of a library the Mac's own answers (tools/elf2mac.py BRIDGES): its name, the argument classes (return
   first; linux/lx_bridge.c), why it cannot be carried ("" when it can), and which Mac library */
/* guest: when not 0, the program's own C library function with the same meaning (SDL_sscanf is sscanf): the call
   goes there with its registers and stack arguments as they are, which carries variadic and va_list calls */
typedef struct lx_bridge_fn { const char *name, *sig, *why, *lib; uint64_t stub, guest; } lx_bridge_fn;   /* stub: its guest address */
#define LX_BRIDGE_NR 0x4c580000ull

/* a program linked with its libraries at build time (tools/elf2mac.py link): what ld.so would do at start-up, done
   by the runtime from tables. Addresses are final (after the move). */
typedef struct lx_tlsmod { uint64_t init, filesz, memsz, align; int64_t tpoff; } lx_tlsmod;   /* tpoff: block - tp */
/* one module of the build set: where it is placed, and for a glibc set's libraries the file itself, which ld.so opens,
   reads and maps at run time (the layer answers with these bytes and this address, linux/lx_sys.c) */
typedef struct lx_mod { const char *soname, *file; const uint8_t *bytes; uint64_t size, lo, hi; } lx_mod;
typedef struct lx_link {
    uint32_t ninit; const uint64_t *init;     /* DT_PREINIT_ARRAY of the program, then each library's DT_INIT and
                                                 DT_INIT_ARRAY, dependencies first (the program's own: its libc's job) */
    uint32_t nirel; const uint64_t (*irel)[2];/* R_X86_64_IRELATIVE: {slot, resolver}, run before any init */
    uint32_t ntls; const lx_tlsmod *tls;      /* module k + 1 (DTPMOD64) has its block at tp + tls[k].tpoff */
    uint64_t tls_size;                        /* the static TLS area below tp, all modules */
    uint64_t ldso_base, ldso_entry;           /* a glibc set (docs/LINUX.md 2a): ld.so's load bias (AT_BASE) and the
                                                 process's first instruction; ldso_base 0: the runtime does the above */
    uint32_t nmod; const lx_mod *mods;        /* every module, program first */
    uint32_t nbridge; const lx_bridge_fn *bridge;   /* by id: the stub's system call number - LX_BRIDGE_NR */
    uint64_t vsnprintf_fn, dl_allocate_tls_fn;      /* the program's libc vsnprintf, ld.so's _dl_allocate_tls (0: none) */
    uint64_t malloc_fn;                             /* the program's malloc: memory it will free() itself (xcb replies) */
} lx_link;
/* the build-set module a placed address is in (0: none); and whether ld.so maps libraries itself */
const lx_mod *lx_mod_at(uint64_t a, uint64_t len);
#define LX_GLIBC() (lx_img_desc.link && lx_img_desc.link->ldso_base)
/* guest addresses that are runtime functions, not lifted code (a64_go calls them): __tls_get_addr, and the step that
   runs the next start-up function. Far from any image (images start at LX_BASE, 1 TB). */
#define LX_STUB_BASE 0xfff00000000ull
enum { LX_STUB_TLS_GET_ADDR, LX_STUB_INIT_NEXT, LX_STUB_IREL_DONE, LX_STUB_HOST_RET, LX_NSTUB };
#define LX_STUB(k) (LX_STUB_BASE + 16ull * (k))
extern const lx_image lx_img_desc;
/* a bridged call (linux/lx_bridge.c), and a call from the Mac side into lifted code (a callback): runs the guest
   function on this thread's registers and stack until it returns, then gives back rax */
int64_t lx_bridge(cpu_t *c, uint32_t id);
uint64_t lx_guest_call(uint64_t fn, const uint64_t *args, int n);
/* the same with floating-point arguments (xmm0-7 low 64 bits) and both results: rax, and xmm0's low 64 bits in *fret */
uint64_t lx_guest_call2(uint64_t fn, const uint64_t *args, int n, const uint64_t *fargs, int nf, uint64_t *fret);
/* the layer's own implementation of a bridged library (lx_audio.c: ALSA, PulseAudio), by function name */
void *lx_audio_sym(const char *lib, const char *name);
/* memory from the program's own malloc, for what a bridged call hands it to free() (xcb's replies and events); host
   malloc when the program has no glibc */
void *lx_guest_malloc(uint64_t n);

/* the system call instruction (lx_cpu.h): c->r[0] is the number, the arguments are rdi rsi rdx r10 r8 r9; next is
   the address after the instruction (Linux leaves it in rcx, and the flags in r11) */

/* one system call by its name (linux/lx_sysnr.h), for any Linux ABI: the x86-64 entry above and, later, the arm64
   one map their own numbers to the same names */
int64_t lx_sys(int id, const uint64_t *a, cpu_t *c);
int lx_quiet_enosys(int id);   /* ENOSYS on purpose: no "not in the layer" line (lx_sys.c) */

/* process facts the system calls answer with */
extern char lx_exe[1024];            /* the Mac program's own path: what /proc/self/exe names */
extern uint64_t lx_brk_lo, lx_brk_cur, lx_brk_hi;
extern uint64_t lx_stack_size;
int lx_errno(int mac_errno);         /* a macOS errno as the Linux number */

/* ---------------------------------------------------------------- threads and signals (linux/lx_sig.c) */
typedef struct lx_siginfo { int code, pid; uint64_t addr; int trapno, err; int timerid, overrun; uint64_t value; } lx_siginfo;   /* the last three: SI_TIMER */
typedef struct lx_thread {
    cpu_t *c;                        /* its registers (an lx_cpu) */
    jmp_buf base;                    /* lx_run's dispatch point: a fault delivered to a handler restarts from here with
                                        a fresh host stack (the faulting lifted frames are dropped, never piled up) */
    pthread_t pt;
    int tid, ss_on;
    uint64_t mask;                   /* Linux blocked set, bit s-1 */
    uint64_t pending;                /* atomic */
    lx_siginfo info[65];
    uint64_t ss_sp, ss_size;         /* sigaltstack */
    uint64_t clear_tid;              /* CLONE_CHILD_CLEARTID / set_tid_address: zeroed and woken at exit */
    uint64_t sys_next;               /* the address after the syscall being served (a clone child starts there) */
    jmp_buf *host_ret;               /* lx_guest_call in progress: where its guest function's return lands */
    uint64_t waitset;                /* rt_sigtimedwait in progress: the signals it takes (atomic) */
    struct lx_thread *next;
} lx_thread;
extern __thread lx_thread *lx_self;
extern volatile int lx_sig_flag;     /* some thread may have a deliverable signal: a64_go looks (lx_check) */
lx_thread *lx_thread_main(cpu_t *c);
__attribute__((noreturn)) void lx_run(lx_thread *t);
void lx_check(cpu_t *c);
int lx_deliver(cpu_t *c, lx_thread *t, uint64_t rip, int64_t restart_nr);
__attribute__((noreturn)) void lx_sync_signal(cpu_t *c, int sig, const lx_siginfo *si, uint64_t rip);
int lx_has_handler(int sig);
int64_t lx_sig_call(int id, const uint64_t *a, cpu_t *c);   /* the thread and signal system calls */
int lx_mac_sig(int s);
