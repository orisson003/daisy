/* What a lifted 32-bit ARM Linux program (tools/a32lift/la32.py, docs/LINUX.md 8d) calls beyond its own code: the
   dispatcher, the system call, the kernel's user helpers, exclusive access and traps. The rest of the process (the
   4 GB window, start-up, the system calls themselves, threads and signals) is the shared 32-bit Linux layer
   (linux/lx32_rt.c, lx32_sys.c, lx32_sig.c, lx_common.c), built with LX32_ARM.

   A system call is svc #0 with the EABI number in r7 and up to six arguments in r0-r5. The number is turned into the
   layer's own (i386) number by name (lr32_ids, generated from tools/elf2mac.py ARM_SYSCALLS), and the few calls whose
   arguments the EABI lays out differently are reshaped first: a 64-bit argument starts at an even register, so
   pread64, pwrite64, truncate64 and ftruncate64 carry a padding word i386 does not; arm_fadvise64_64 puts the advice
   second; accept, send and recv exist only on ARM (they are accept4, sendto and recvfrom with zeros). The ARM-only
   calls (set_tls, cacheflush, get_tls) are answered here. */
#include "lx32.h"
#include "lx32_sysnr.h"
#include "lr32_sysnr.h"
#include "lr32_lift.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { LX_ENOSYS = 38, LX_EINVAL = 22 };

/* ---------------------------------------------------------------- the dispatcher */
static __attribute__((noreturn)) void no_code(cpu_t *c, uint32_t k) {
    fprintf(stderr, "linux: no lifted code at %#x (%s; lr %#x, sp %#x)\n", k & ~1u, k & 1 ? "Thumb" : "ARM", c->r[14], c->r[13]);
    fflush(0); _exit(73);
}

/* the kernel's user helpers (Documentation/arm/kernel_user_helpers.rst), at fixed addresses in the vector page: a
   program calls them with blx and they return to lr. Each is what the kernel's own code does, here in C. */
static int kuser(cpu_t *c, uint32_t k) {
    switch (k) {
    case 0xffff0fe0u: c->r[0] = c->tp; break;                                     /* __kuser_get_tls */
    case 0xffff0fa0u: __atomic_thread_fence(__ATOMIC_SEQ_CST); break;             /* __kuser_memory_barrier */
    case 0xffff0fc0u: {                                                           /* __kuser_cmpxchg: r0 old, r1 new, r2 ptr */
        uint32_t old = c->r[0];
        int ok = __atomic_compare_exchange_n((uint32_t *)G2H(c->r[2]), &old, c->r[1], 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        c->r[0] = ok ? 0 : 1; c->c = (uint32_t)ok; c->z = (uint32_t)ok; break;
    }
    case 0xffff0f60u: {                                                           /* __kuser_cmpxchg64: r0 &old, r1 &new, r2 ptr */
        uint64_t old, nw; memcpy(&old, G2H(c->r[0]), 8); memcpy(&nw, G2H(c->r[1]), 8);
        int ok = __atomic_compare_exchange_n((uint64_t *)G2H(c->r[2]), &old, nw, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        c->r[0] = ok ? 0 : 1; c->c = (uint32_t)ok; c->z = (uint32_t)ok; break;
    }
    default: return 0;
    }
    c->r[15] = c->r[14];
    return 1;
}

void lr32_go(cpu_t *c) {
    if (__builtin_expect(lx32_sig_flag, 0)) lx32_check(c);
    for (;;) {
        uint32_t k = c->r[15];
        if (__builtin_expect(k >= LX32_STUB_BASE, 0)) {
            uint32_t a = k & ~1u;
            if (kuser(c, a)) continue;
            if (a - LX32_STUB_BASE < 16u * LX32_NSTUB && !(a & 15)) {
                /* a handler returned to the frame's own return address (no SA_RESTORER): the sigreturn it would make */
                lx32_sigreturn(c, (a - LX32_STUB_BASE) / 16 == LX32_STUB_RT_SIGRETURN);
                continue;
            }
            no_code(c, k);
        }
        for (uint32_t u = 0; u < lx32_img.nmap; u++) {
            const lr32_moddesc *d = lx32_img.maps[u];
            if (!d->count || k < d->map[0].key || k > d->map[d->count - 1].key) continue;
            uint32_t lo = 0, hi = d->count;
            while (lo < hi) { uint32_t m = (lo + hi) / 2; if (d->map[m].key < k) lo = m + 1; else hi = m; }
            if (lo < d->count && d->map[lo].key == k) MUSTTAIL return d->map[lo].fn(c);
        }
        no_code(c, k);
    }
}

void lr32_unlifted(cpu_t *c, uint32_t at, const char *what) {
    (void)c;
    fprintf(stderr, "linux: instruction not lifted at %#x: %s\n", at, what);
    fflush(0); _exit(74);
}

void lr32_trap(cpu_t *c, uint32_t k, int sig) {
    /* udf: SIGILL (ILL_ILLOPC), bkpt: SIGTRAP (TRAP_BRKPT), at the instruction, as Linux delivers them */
    lx32_siginfo si = {1, 0, k & ~1u, 0, 0, 0};   /* ILL_ILLOPC, TRAP_BRKPT */
    if (lx32_has_handler(sig)) lx32_sync_signal(c, sig, &si, k);
    fprintf(stderr, "linux: %s at %#x\n", sig == 4 ? "undefined instruction" : "breakpoint", k & ~1u);
    fflush(0); _exit(128 + sig);
}

/* ---------------------------------------------------------------- the system call */
int64_t lx32_sys_call(uint32_t nr, const uint32_t *a, cpu_t *c);     /* linux/lx32_sys.c */

static int64_t arm_private(cpu_t *c, uint32_t nr) {
    switch (nr) {
    case 0xf0002: return 0;                                   /* cacheflush: nothing is cached apart from the lift */
    case 0xf0005: c->tp = c->r[0]; return 0;                  /* set_tls */
    case 0xf0006: return c->tp;                               /* get_tls */
    case 0xf0001: lr32_trap(c, c->r[15], 5); return 0;        /* breakpoint */
    default: return -LX_ENOSYS;
    }
}

int lr32_svc(cpu_t *c) {
    uint32_t nr = c->r[7], next = c->r[15];
    uint32_t a[6] = {c->r[0], c->r[1], c->r[2], c->r[3], c->r[4], c->r[5]};
    c->orig_r0 = c->r[0];
    uint32_t n32 = 0; int64_t r; int moved = 0;
    if (nr >= 0xf0000u) r = arm_private(c, nr);
    else {
        n32 = nr < LR32_COUNT ? (uint32_t)lr32_ids[nr] : 0;
        switch (nr) {
        case LR32_pread64: case LR32_pwrite64:                /* fd, buf, count, pad, lo, hi */
            a[3] = a[4]; a[4] = a[5]; break;
        case LR32_truncate64: case LR32_ftruncate64:          /* x, pad, lo, hi */
            a[1] = a[2]; a[2] = a[3]; break;
        case LR32_arm_fadvise64_64: {                         /* fd, advice, off lo, hi, len lo, hi */
            uint32_t adv = a[1]; a[1] = a[2]; a[2] = a[3]; a[3] = a[4]; a[4] = a[5]; a[5] = adv; break;
        }
        case LR32_accept: a[3] = 0; break;                    /* accept4 with no flags */
        case LR32_send: case LR32_recv: a[4] = a[5] = 0; break;   /* sendto / recvfrom with no address */
        }
        if (!n32) r = -LX_ENOSYS;
        else {
            r = lx32_sig_call(n32, a, c, next, &moved);
            if (moved) return 1;                              /* sigreturn restored every register, or a handler was entered */
            if (r == -LX_ENOSYS) r = lx32_sys_call(n32, a, c);
        }
    }
    if (r == -LX_ENOSYS && nr != LR32_rseq && nr != LR32_clone3 && nr != LR32_get_robust_list && nr != LR32_membarrier) {
        static uint8_t told[LR32_COUNT + 1];
        uint32_t k = nr < LR32_COUNT ? nr : LR32_COUNT;
        if (!told[k]) {
            told[k] = 1;
            fprintf(stderr, "linux: ARM system call %s (%u) is not in the Linux layer yet\n", nr < LR32_COUNT && lr32_names[nr] ? lr32_names[nr] : "?", nr);
        }
    }
    c->r[0] = (uint32_t)r;
    /* a signal for this thread is taken now, before the program sees the result; a call it cut short with SA_RESTART
       runs again from its svc (2 bytes back in Thumb, 4 in ARM) with r0 as it was */
    lx32_thread *t = lx32_self;
    if (t && (__atomic_load_n(&t->pending, __ATOMIC_SEQ_CST) & ~t->mask))
        return lx32_deliver_restart(c, t, next, n32, r, next - ((next & 1) ? 2u : 4u));
    return 0;
}
