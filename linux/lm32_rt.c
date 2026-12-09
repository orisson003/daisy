/* What a lifted 32-bit MIPS (o32, mipsel) Linux program (tools/glift/mips64.py in window mode, docs/LINUX.md 1c)
   calls beyond its own code: the dispatcher, the system call, traps, and the conversions between what o32 numbers its
   own way and the shared 32-bit Linux layer (linux/lx32_rt.c, lx32_sys.c, lx32_sig.c, lx_common.c, built with
   LX32_MIPS), which reads i386's numbers and structures.

   A system call is syscall with the o32 number (4000 + n) in v0, the arguments in a0-a3 and the fifth to eighth on
   the stack at sp + 16; the result comes back in v0 with a3 the error flag (v0 then the MIPS errno). The number is
   turned into the layer's own (i386) number by name (lm32_ids, generated from tools/elf2mac.py MIPS_O32_SYSCALLS);
   the calls whose arguments o32 lays out differently are reshaped, and what MIPS numbers differently (open, mmap and
   socket flags, socket options, resource numbers, terminal ioctls and termios, fcntl commands, errno, signal numbers
   and signal sets) is converted both ways (linux/mp_conv.h, shared with the n64 route). Structures that differ in
   layout (stat64, statfs64, flock, sigaction, stack_t, siginfo) are built in a scratch page of the window and copied
   into the program's. */
#include "lx32.h"
#include "lx32_sysnr.h"
#include "lm32_sysnr.h"
#include "mp_conv.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mach/mach_time.h>

enum { LX_ENOSYS = 38, LX_EINVAL = 22, LX_EFAULT = 14, LX_ENOMEM = 12 };
static inline void w32(uint8_t *o, uint32_t v) { memcpy(o, &v, 4); }
static inline uint32_t r32(const uint8_t *o) { uint32_t v; memcpy(&v, o, 4); return v; }
static inline uint64_t sx32(uint64_t v) { return (uint64_t)(int64_t)(int32_t)(uint32_t)v; }

/* ---------------------------------------------------------------- signal numbers (asm/signal.h of both) */
/* MIPS -> generic. EMT (7, MIPS only) is paired with STKFLT (16, generic only) so the mapping is one to one */
static const uint8_t m2g[32] = {0, 1, 2, 3, 4, 5, 6, 16, 8, 9, 7, 11, 31, 13, 14, 15, 10, 12, 17, 30, 28, 23, 29, 19, 20, 18,
                                21, 22, 26, 27, 24, 25};
static const uint8_t g2m[32] = {0, 1, 2, 3, 4, 5, 6, 10, 8, 9, 16, 11, 17, 13, 14, 15, 7, 18, 25, 23, 24, 26, 27, 21, 30, 31,
                                28, 29, 20, 22, 19, 12};
int lm32_sig_in(int m) { return m > 0 && m < 32 ? m2g[m] : m; }
int lm32_sig_out(int g) { return g > 0 && g < 32 ? g2m[g] : g; }
uint64_t lm32_set_in(uint64_t m) {
    uint64_t g = m & ~0x7fffffffull;                         /* 32 and up (the real-time signals) are the same */
    for (int s = 1; s < 32; s++) if (m >> (s - 1) & 1) g |= 1ull << (m2g[s] - 1);
    return g;
}
uint64_t lm32_set_out(uint64_t g) {
    uint64_t m = g & ~0x7fffffffull;
    for (int s = 1; s < 32; s++) if (g >> (s - 1) & 1) m |= 1ull << (g2m[s] - 1);
    return m;
}

/* the program's registers hold 32-bit values sign-extended (MIPS64 in 32-bit mode, which the lift is): what the layer
   wrote back (zero-extended) is made so again before the program runs */
void lm32_norm(cpu_t *c) {
    for (int k = 1; k < 32; k++) c->m.r[k] = sx32(c->m.r[k]);
    c->m.r[0] = 0; c->m.hi = sx32(c->m.hi); c->m.lo = sx32(c->m.lo); c->m.pc = (uint32_t)c->m.pc;
}

/* ---------------------------------------------------------------- the dispatcher */
static __attribute__((noreturn)) void no_code(cpu_t *c, uint32_t k) {
    fprintf(stderr, "linux: no lifted code at %#x (a computed jump or call the lift did not find: ra %#x, sp %#x)\n",
            k, (uint32_t)c->m.r[31], (uint32_t)c->m.r[29]);
    fflush(0); _exit(73);
}
/* the last computed transfers of this thread (jalr through the GOT, jr $ra, signal returns), for a fault's report: MIPS
   code has no frame chain to walk, and the computed transfers are its calls into other functions */
__thread uint32_t lm32_trail[16], lm32_trail_n;
void la_go(la_cpu *lc) {
    cpu_t *c = (cpu_t *)lc;
    lm32_trail[lm32_trail_n++ & 15] = (uint32_t)lc->pc;
    if (__builtin_expect(lx32_sig_flag, 0)) { lx32_check(c); lm32_norm(c); }
    for (;;) {
        uint32_t k = (uint32_t)lc->pc;
        if (__builtin_expect(k >= LX32_STUB_BASE, 0)) {
            if (k - LX32_STUB_BASE < 16u * LX32_NSTUB && !(k & 15)) {
                /* a handler returned to the frame's return address: the sigreturn it makes */
                lx32_sigreturn(c, (k - LX32_STUB_BASE) / 16 == LX32_STUB_RT_SIGRETURN);
                continue;
            }
            no_code(c, k);
        }
        lc->pc = k;
        for (uint32_t u = 0; u < lx32_img.nmap; u++) {
            const la_unit *U = lx32_img.maps[u];
            if (k < U->lo || k >= U->hi) continue;
            uint64_t lo = 0, hi = *U->n;
            while (lo < hi) { uint64_t m = (lo + hi) / 2; if (U->entries[m].addr < k) lo = m + 1; else hi = m; }
            if (lo < *U->n && U->entries[lo].addr == k) MUSTTAIL return U->entries[lo].fn(lc);
        }
        no_code(c, k);
    }
}
void lm32_start(cpu_t *c) { lm32_norm(c); la_go(&c->m); }
void la_nocode(la_cpu *lc, uint64_t pc) { no_code((cpu_t *)lc, (uint32_t)pc); }
void la_unlifted(la_cpu *lc, uint64_t pc, const char *why) {
    (void)lc;
    fprintf(stderr, "linux: instruction at %#x was not lifted: %s\n", (uint32_t)pc, why);
    fflush(0); _exit(74);
}
void la_trap(la_cpu *lc, uint64_t pc, int sig) {
    /* break, the conditional traps and the trapping adds: SIGTRAP, SIGFPE or SIGILL (the same numbers in both
       numberings), at the instruction */
    cpu_t *c = (cpu_t *)lc;
    lx32_siginfo si = {1, 0, (uint32_t)pc, 0, 0, 0};
    if (lx32_has_handler(sig)) lx32_sync_signal(c, sig, &si, (uint32_t)pc);
    fprintf(stderr, "linux: %s at %#x\n", sig == 8 ? "floating-point exception (trap)" : sig == 4 ? "illegal instruction" : "trap",
            (uint32_t)pc);
    fflush(0); _exit(128 + sig);
}
uint64_t la_cntvct(void) { return mach_absolute_time(); }

/* ---------------------------------------------------------------- conversions */
/* a page of the window per thread for the structures the layer reads or writes in i386's layout */
static __thread uint32_t scr_g;
static uint8_t *scratch(uint32_t *g) {
    if (!scr_g) scr_g = lx32_map(0, 8192, 0, 0);
    *g = scr_g;
    return scr_g ? G2H(scr_g) : 0;
}
/* sigaction flags: MIPS SIGINFO 8, NOCLDWAIT 0x10000; i386 SIGINFO 4, NOCLDWAIT 2 (the rest are equal) */
static uint32_t sa_in(uint32_t f) { return (f & ~0x10008u) | ((f & 8) ? 4 : 0) | ((f & 0x10000) ? 2 : 0); }
static uint32_t sa_out(uint32_t f) { return (f & ~0x04000006u) | ((f & 4) ? 8 : 0) | ((f & 2) ? 0x10000 : 0); }
/* a wait status: the signal that stopped or ended the child */
static uint32_t wstatus_out(uint32_t st) {
    if ((st & 0xff) == 0x7f) return (st & ~0xff00u) | (uint32_t)lm32_sig_out((st >> 8) & 0xff) << 8;
    if (st & 0x7f) return (st & ~0x7fu) | (uint32_t)lm32_sig_out(st & 0x7f);
    return st;
}
/* siginfo: generic (signo, errno, code) -> MIPS (signo, code, errno), signal numbers in it MIPS's */
static void siginfo_out(uint8_t *p) {
    uint32_t s = r32(p), e = r32(p + 4), code = r32(p + 8);
    w32(p, (uint32_t)lm32_sig_out((int)s)); w32(p + 4, (int32_t)code == -2 ? (uint32_t)-3 : (int32_t)code == -3 ? (uint32_t)-4 : code);
    w32(p + 8, e);
    if (s == 17 && (code == 2 || code == 3 || code == 5)) w32(p + 20, (uint32_t)lm32_sig_out((int)r32(p + 20)));   /* CLD_KILLED, DUMPED, STOPPED */
}
static void set_in(uint32_t from, uint8_t *to) {   /* a 16-byte MIPS sigset -> the layer's 8 bytes */
    uint64_t m; memcpy(&m, G2H(from), 8); m = lm32_set_in(m); memcpy(to, &m, 8);
}
static void set_out(const uint8_t *from, uint32_t to) {
    uint64_t g; memcpy(&g, from, 8); g = lm32_set_out(g); memcpy(G2H(to), &g, 8); memset(G2H(to + 8), 0, 8);
}
/* struct stat64: i386 (96 bytes, packed: dev 0, mode 16, nlink 20, uid 24, gid 28, rdev 32, size 44, blksize 52,
   blocks 56, times at 64, ino 88) -> o32 (104 bytes: 32-bit dev and rdev, ino 16, mode 24, nlink 28, uid 32, gid 36,
   rdev 40, size 56, times at 64, blksize 88, blocks 96) */
static void stat64_out(const uint8_t *g, uint8_t *m) {
    uint8_t o[104]; memset(o, 0, 104);
    memcpy(o + 0, g + 0, 4); memcpy(o + 16, g + 88, 8); memcpy(o + 24, g + 16, 16); memcpy(o + 40, g + 32, 4);
    memcpy(o + 56, g + 44, 8); memcpy(o + 64, g + 64, 24); memcpy(o + 88, g + 52, 4); memcpy(o + 96, g + 56, 8);
    memcpy(m, o, 104);
}
/* struct statfs64: i386 (84 bytes: type, bsize, blocks, bfree, bavail, files, ffree, fsid, namelen, frsize, flags) ->
   o32 (96: type, bsize, frsize, pad, blocks, bfree, files, ffree, bavail, fsid, namelen, flags) */
static void statfs64_out(const uint8_t *g, uint8_t *m) {
    uint8_t o[96]; memset(o, 0, 96);
    memcpy(o, g, 8); memcpy(o + 8, g + 60, 4); memcpy(o + 16, g + 8, 16); memcpy(o + 32, g + 32, 16); memcpy(o + 48, g + 24, 8);
    memcpy(o + 56, g + 48, 8); memcpy(o + 64, g + 56, 4); memcpy(o + 68, g + 64, 4);
    memcpy(m, o, 96);
}
/* struct flock64: o32 (32 bytes: type, whence, start at 8, len 16, pid 24) <-> i386 (24, packed: start 4, len 12,
   pid 20); struct flock (32-bit offsets): o32 (type, whence, start 4, len 8, sysid 12, pid 16) <-> i386 (pid 12) */
static void flock_in(const uint8_t *m, uint8_t *g, int big) {
    memset(g, 0, 24); memcpy(g, m, 4);
    if (big) { memcpy(g + 4, m + 8, 16); memcpy(g + 20, m + 24, 4); } else { memcpy(g + 4, m + 4, 8); memcpy(g + 12, m + 16, 4); }
}
static void flock_out(const uint8_t *g, uint8_t *m, int big) {
    memcpy(m, g, 4);
    if (big) { memcpy(m + 8, g + 4, 16); memcpy(m + 24, g + 20, 4); } else { memcpy(m + 4, g + 4, 8); memcpy(m + 16, g + 12, 4); }
}
/* poll: MIPS POLLWRNORM is POLLOUT (4) and POLLWRBAND 0x100; generic 0x100 and 0x200 */
static void poll_in(uint32_t fds, uint32_t n) {
    for (uint32_t k = 0; k < n && k < 65536; k++) {
        uint8_t *p = G2H(fds + 8 * k); uint16_t e; memcpy(&e, p + 4, 2);
        if (e & 0x100) e = (uint16_t)((e & ~0x100) | 0x200);
        memcpy(p + 4, &e, 2);
    }
}
static void poll_out(uint32_t fds, uint32_t n) {
    for (uint32_t k = 0; k < n && k < 65536; k++) {
        uint8_t *p = G2H(fds + 8 * k); uint16_t e, r; memcpy(&e, p + 4, 2); memcpy(&r, p + 6, 2);
        if (e & 0x200) e = (uint16_t)((e & ~0x200) | 0x100);
        r = (uint16_t)((r & ~0x300) | ((r & 0x100) ? 4 : 0) | ((r & 0x200) ? 0x100 : 0));
        memcpy(p + 4, &e, 2); memcpy(p + 6, &r, 2);
    }
}

typedef struct { uint32_t user, user2, g; int kind; } conv;
enum { K_NONE, K_STAT, K_STATFS, K_TCGETS, K_FLOCK, K_FLOCK64, K_SIGACT, K_SIGMASK, K_SIGALT, K_SIGWAIT, K_WAIT, K_WAITID,
       K_POLL, K_PDEATH };

/* before the layer: o is the o32 number less 4000, a the arguments (i386 order already) */
static int conv_in(uint32_t o, uint32_t *a, conv *v) {
    uint32_t g; uint8_t *S;
    v->kind = K_NONE; v->user = v->user2 = 0;
    switch (o) {
    case LM32_open: a[1] = (uint32_t)oflags_in(a[1]); break;
    case LM32_openat: a[2] = (uint32_t)oflags_in(a[2]); break;
    case LM32_fcntl: case LM32_fcntl64: {
        a[1] = (uint32_t)fcntl_cmd_in(a[1]);
        if (a[1] == 4) a[2] = (uint32_t)oflags_in(a[2]);
        int big = a[1] >= 12 && a[1] <= 14;
        if ((big || (a[1] >= 5 && a[1] <= 7)) && a[2]) {
            if (!(S = scratch(&g))) return -LX_ENOMEM;
            flock_in(G2H(a[2]), S, big); v->user = a[2]; v->g = g; v->kind = big ? K_FLOCK64 : K_FLOCK; a[2] = g;
        }
        break;
    }
    case LM32_mmap2: a[3] = (uint32_t)mmap_in(a[3]); break;
    case LM32_mmap:
        if (a[5] & 4095) return -LX_EINVAL;
        a[3] = (uint32_t)mmap_in(a[3]); a[5] >>= 12; break;
    case LM32_pipe2: case LM32_eventfd2: case LM32_timerfd_create: case LM32_epoll_create1: a[1] = (uint32_t)nb_in(a[1]); break;
    case LM32_dup3: a[2] = (uint32_t)nb_in(a[2]); break;
    case LM32_accept4: a[3] = (uint32_t)nb_in(a[3]); break;
    case LM32_socket: case LM32_socketpair: a[1] = (uint32_t)sock_type_in(a[1]); break;
    case LM32_setsockopt: case LM32_getsockopt:
        if (a[1] == 0xffff) { a[1] = 1; a[2] = (uint32_t)sockopt_in((int)a[2]); }
        break;
    case LM32_getrlimit: a[0] = (uint32_t)rlimit_in(a[0]); break;
    case LM32_prlimit64: a[1] = (uint32_t)rlimit_in(a[1]); break;
    case LM32_ioctl: {
        uint32_t q = a[1];
        a[1] = ioctl_in(q);
        if ((q == 0x540e || q == 0x540f || q == 0x5410 || q == 0x540d) && a[2]) {
            if (!(S = scratch(&g))) return -LX_ENOMEM;
            if (q != 0x540d) termios_in(G2H(a[2]), S); else { v->user = a[2]; v->kind = K_TCGETS; }
            v->g = g; a[2] = g;
        }
        break;
    }
    case LM32_stat64: case LM32_lstat64: case LM32_fstat64: case LM32_fstatat64: {
        int k = o == LM32_fstatat64 ? 2 : 1;
        if (!a[k]) break;
        if (!(S = scratch(&g))) return -LX_ENOMEM;
        v->user = a[k]; v->g = g; v->kind = K_STAT; a[k] = g;
        break;
    }
    case LM32_statfs64: case LM32_fstatfs64:
        if (!a[2]) break;
        if (!(S = scratch(&g))) return -LX_ENOMEM;
        v->user = a[2]; v->g = g; v->kind = K_STATFS; a[1] = 84; a[2] = g;
        break;
    case LM32_kill: case LM32_tkill: a[1] = (uint32_t)lm32_sig_in((int)a[1]); break;
    case LM32_tgkill: a[2] = (uint32_t)lm32_sig_in((int)a[2]); break;
    case LM32_clone: a[0] = (a[0] & ~0xffu) | (uint32_t)lm32_sig_in((int)(a[0] & 0xff)); break;
    case LM32_prctl:
        if (a[0] == 1) a[1] = (uint32_t)lm32_sig_in((int)a[1]);                     /* PR_SET_PDEATHSIG */
        else if (a[0] == 2) { v->user = a[1]; v->kind = K_PDEATH; }                 /* PR_GET_PDEATHSIG */
        break;
    case LM32_rt_sigaction: {
        /* o32 {flags, handler, mask[16]} -> the layer's {handler, flags, restorer, mask[8]} */
        if (a[0] < 1 || a[0] > 64) return -LX_EINVAL;
        a[0] = (uint32_t)lm32_sig_in((int)a[0]); a[3] = 8;
        if (!(S = scratch(&g))) return -LX_ENOMEM;
        if (a[1]) {
            const uint8_t *n = G2H(a[1]);
            w32(S, r32(n + 4)); w32(S + 4, sa_in(r32(n))); w32(S + 8, 0); set_in(a[1] + 8, S + 12);
            a[1] = g;
        }
        if (a[2]) { v->user = a[2]; v->g = g + 64; v->kind = K_SIGACT; a[2] = g + 64; }
        break;
    }
    case LM32_rt_sigprocmask:
        if (a[0] < 1 || a[0] > 3) return -LX_EINVAL;
        a[0] -= 1;                                           /* SIG_BLOCK 1, UNBLOCK 2, SETMASK 3 -> 0, 1, 2 */
        /* fall through */
    case LM32_rt_sigpending: case LM32_rt_sigsuspend: {
        int si = o == LM32_rt_sigprocmask ? 1 : 0, so = o == LM32_rt_sigprocmask ? 2 : o == LM32_rt_sigpending ? 0 : -1;
        if (!(S = scratch(&g))) return -LX_ENOMEM;
        if (o != LM32_rt_sigpending && a[si]) { set_in(a[si], S); a[si] = g; }
        if (so >= 0 && a[so]) { v->user = a[so]; v->g = g + 64; v->kind = K_SIGMASK; a[so] = g + 64; }
        a[o == LM32_rt_sigprocmask ? 3 : 1] = 8;
        break;
    }
    case LM32_rt_sigtimedwait: case LM32_rt_sigtimedwait_time64:
        if (!(S = scratch(&g))) return -LX_ENOMEM;
        if (a[0]) { set_in(a[0], S); a[0] = g; }
        if (a[1]) { v->user = a[1]; v->g = g + 64; v->kind = K_SIGWAIT; a[1] = g + 64; }
        a[3] = 8;
        break;
    case LM32_ppoll: case LM32_ppoll_time64:
        if (a[3]) { if (!(S = scratch(&g))) return -LX_ENOMEM; set_in(a[3], S); a[3] = g; a[4] = 8; }
        /* fall through */
    case LM32_poll:
        if (a[0]) { poll_in(a[0], a[1]); v->user = a[0]; v->user2 = a[1]; v->kind = K_POLL; }
        break;
    case LM32_pselect6: case LM32_pselect6_time64:
        if (a[5]) {   /* {const sigset_t *, size_t} */
            if (!(S = scratch(&g))) return -LX_ENOMEM;
            uint32_t sp = r32(G2H(a[5]));
            if (sp) set_in(sp, S + 16);
            w32(S, sp ? g + 16 : 0); w32(S + 4, 8); a[5] = g;
        }
        break;
    case LM32_sigaltstack:
        /* o32 stack_t {sp, size, flags} <-> i386 {sp, flags, size} */
        if (!(S = scratch(&g))) return -LX_ENOMEM;
        if (a[0]) { const uint8_t *n = G2H(a[0]); w32(S, r32(n)); w32(S + 4, r32(n + 8)); w32(S + 8, r32(n + 4)); a[0] = g; }
        if (a[1]) { v->user = a[1]; v->g = g + 64; v->kind = K_SIGALT; a[1] = g + 64; }
        break;
    case LM32_wait4: case LM32_waitpid: {
        int k = 1;
        if (a[k]) { v->user = a[k]; v->kind = K_WAIT; }
        break;
    }
    case LM32_waitid: if (a[2]) { v->user = a[2]; v->kind = K_WAITID; } break;
    case LM32_timer_create:
        if (a[1]) {   /* struct sigevent: value, signo, notify */
            if (!(S = scratch(&g))) return -LX_ENOMEM;
            memcpy(S, G2H(a[1]), 64); w32(S + 4, (uint32_t)lm32_sig_in((int)r32(S + 4))); a[1] = g;
        }
        break;
    }
    return 0;
}

static int64_t conv_out(uint32_t o, const uint32_t *a, int64_t r, const conv *v) {
    if (v->kind == K_POLL) poll_out(v->user, v->user2);
    if (r < 0 && r > -4096) return r;
    switch (v->kind) {
    case K_STAT: stat64_out(G2H(v->g), G2H(v->user)); break;
    case K_STATFS: statfs64_out(G2H(v->g), G2H(v->user)); break;
    case K_TCGETS: termios_out(G2H(v->g), G2H(v->user)); break;
    case K_FLOCK: case K_FLOCK64: flock_out(G2H(v->g), G2H(v->user), v->kind == K_FLOCK64); break;
    case K_SIGACT: {
        const uint8_t *S = G2H(v->g); uint8_t *m = G2H(v->user);
        w32(m, sa_out(r32(S + 4))); w32(m + 4, r32(S)); set_out(S + 12, v->user + 8);
        break;
    }
    case K_SIGMASK: set_out(G2H(v->g), v->user); break;
    case K_SIGALT: { const uint8_t *S = G2H(v->g); uint8_t *m = G2H(v->user); w32(m, r32(S)); w32(m + 4, r32(S + 8)); w32(m + 8, r32(S + 4)); break; }
    case K_SIGWAIT: memcpy(G2H(v->user), G2H(v->g), 128); siginfo_out(G2H(v->user)); break;
    case K_WAIT: if (r > 0) w32(G2H(v->user), wstatus_out(r32(G2H(v->user)))); break;
    case K_WAITID: siginfo_out(G2H(v->user)); break;
    case K_PDEATH: if (v->user) w32(G2H(v->user), (uint32_t)lm32_sig_out((int)r32(G2H(v->user)))); break;
    }
    if (o == LM32_rt_sigtimedwait || o == LM32_rt_sigtimedwait_time64) r = lm32_sig_out((int)r);
    if ((o == LM32_fcntl || o == LM32_fcntl64) && a[1] == 3) r = (int64_t)(uint32_t)oflags_out((uint64_t)r);
    if (o == LM32_getsockopt && a[1] == 1 && a[2] == 3 && a[3]) {   /* SO_TYPE: the socket type back */
        uint8_t *p = G2H(a[3]); uint32_t t = r32(p); if (t == 1) w32(p, 2); else if (t == 2) w32(p, 1);
    }
    return r;
}

/* ---------------------------------------------------------------- the system call */
int64_t lx32_sys_call(uint32_t nr, const uint32_t *a, cpu_t *c);     /* linux/lx32_sys.c */

int la_svc(la_cpu *lc, uint64_t next) {
    cpu_t *c = (cpu_t *)lc;
    uint32_t nr = (uint32_t)lc->r[2], o = nr - 4000u;
    c->orig_v0 = nr; c->orig_a3 = lc->r[7];
    lc->pc = (uint32_t)next;
    uint32_t a[8], sp = (uint32_t)lc->r[29];
    for (int k = 0; k < 4; k++) a[k] = (uint32_t)lc->r[4 + k];
    for (int k = 0; k < 4; k++) a[4 + k] = lx32_mapped(sp + 16 + 4 * k, 4) ? r32(G2H(sp + 16 + 4 * k)) : 0;
    uint32_t n32 = o < LM32_COUNT ? (uint32_t)lm32_ids[o] : 0;
    int64_t r; int moved = 0, pipe_ = 0; uint32_t v1 = 0, keep[2] = {0, 0};
    conv cv = {0, 0, 0, K_NONE};
    if (o == LM32_set_thread_area) { lc->tp = a[0]; r = 0; goto done; }       /* UserLocal: rdhwr $29 */
    if (o == 147) { r = 0; goto done; }                                        /* cacheflush: nothing is cached but the lift */
    if (o >= LM32_COUNT || !n32) { r = -LX_ENOSYS; goto done; }
    switch (o) {
    case LM32_pread64: case LM32_pwrite64: a[3] = a[4]; a[4] = a[5]; break;   /* fd, buf, count, pad, lo, hi */
    case LM32_truncate64: case LM32_ftruncate64: a[1] = a[2]; a[2] = a[3]; break;   /* x, pad, lo, hi */
    case LM32_fadvise64:                                                       /* fd, pad, off (2), len (2), advice */
        a[1] = a[2]; a[2] = a[3]; a[3] = a[4]; a[4] = a[5]; a[5] = a[6]; break;
    case LM32_accept: a[3] = 0; break;                                         /* accept4 with no flags */
    case LM32_send: case LM32_recv: a[4] = a[5] = 0; break;                   /* sendto / recvfrom with no address */
    case LM32_pipe:                                                            /* both descriptors come back in v0, v1 */
        if (!lx32_mapped(sp - 8, 8)) { r = -LX_EFAULT; goto done; }
        memcpy(keep, G2H(sp - 8), 8); a[0] = sp - 8; a[1] = 0; n32 = LX32_pipe2; pipe_ = 1; break;
    }
    r = conv_in(o, a, &cv);
    if (r) goto done;
    r = lx32_sig_call(n32, a, c, next, &moved);
    if (moved) { lm32_norm(c); return 1; }                 /* sigreturn restored every register, or a handler was entered */
    if (r == -LX_ENOSYS) r = lx32_sys_call(n32, a, c);
    r = conv_out(o, a, r, &cv);
    if (pipe_) {
        if (r == 0) { r = r32(G2H(sp - 8)); v1 = r32(G2H(sp - 4)); }
        memcpy(G2H(sp - 8), keep, 8);
    }
done:
    if (r == -LX_ENOSYS && o != LM32_rseq && o != LM32_clone3 && o != LM32_get_robust_list && o != LM32_membarrier) {
        static uint8_t told[LM32_COUNT + 1];
        uint32_t k = o < LM32_COUNT ? o : LM32_COUNT;
        if (!told[k]) {
            told[k] = 1;
            fprintf(stderr, "linux: MIPS system call %s (%u) is not in the Linux layer yet\n", o < LM32_COUNT && lm32_names[o] ? lm32_names[o] : "?", nr);
        }
    }
    if (r < 0 && r > -4096) { int64_t e = -r; lc->r[2] = (uint64_t)(e < 134 ? gen2mips[e] : e); lc->r[7] = 1; }   /* the MIPS errno */
    else { lc->r[2] = sx32((uint64_t)r); lc->r[7] = 0; if (pipe_) lc->r[3] = sx32(v1); }
    /* a signal for this thread is taken now, before the program sees the result; a call it cut short with SA_RESTART
       runs again from its syscall (4 bytes back) with v0 the number and a3 as they were */
    lx32_thread *t = lx32_self;
    if (t && (__atomic_load_n(&t->pending, __ATOMIC_SEQ_CST) & ~t->mask)) {
        int mv = lx32_deliver_restart(c, t, (uint32_t)next, n32, r, (uint32_t)next - 4u);
        lm32_norm(c);
        return mv;
    }
    return 0;
}
