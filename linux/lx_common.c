/* The parts of the Linux layers' system calls that do not depend on the guest's width (linux/lx_common.h). Built into
   every converted Linux program (x86-64, arm64, i386). Its own selftest: cc -DLXC_SELFTEST lx_common.c && ./a.out
   (tools/elf2mac.py runs it). */
#include "lx_common.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dispatch/dispatch.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/event.h>
#include <sys/resource.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <os/os_sync_wait_on_address.h>

enum { L_EPERM = 1, L_ENOENT = 2, L_EBADF = 9, L_EAGAIN = 11, L_ENOMEM = 12, L_EFAULT = 14, L_EINVAL = 22,
       L_ENOTTY = 25, L_ENOSYS = 38, L_ENOEXEC = 8, L_ENOPROTOOPT = 92, L_EAFNOSUPPORT = 97, L_ETIMEDOUT = 110,
       L_ECONNREFUSED = 111 };

/* ---------------------------------------------------------------- errno (the table linux/lx_sys.c keeps) */
int lxc_errno(int e) {
    /* 1-34 are the old Unix numbers, equal on both systems - except 11: macOS's EDEADLK (Linux 35), where Linux has
       EAGAIN (macOS 35, below) */
    if (e == EDEADLK) return 35;
    if (e > 0 && e <= 34) return e;
    switch (e) {
    case EAGAIN: return 11; case EINPROGRESS: return 115; case EALREADY: return 114; case ENOTSOCK: return 88;
    case EDESTADDRREQ: return 89; case EMSGSIZE: return 90; case EPROTOTYPE: return 91; case ENOPROTOOPT: return 92;
    case EPROTONOSUPPORT: return 93; case ESOCKTNOSUPPORT: return 94; case ENOTSUP: return 95; case EPFNOSUPPORT: return 96;
    case EAFNOSUPPORT: return 97; case EADDRINUSE: return 98; case EADDRNOTAVAIL: return 99; case ENETDOWN: return 100;
    case ENETUNREACH: return 101; case ENETRESET: return 102; case ECONNABORTED: return 103; case ECONNRESET: return 104;
    case ENOBUFS: return 105; case EISCONN: return 106; case ENOTCONN: return 107; case ESHUTDOWN: return 108;
    case ETOOMANYREFS: return 109; case ETIMEDOUT: return 110; case ECONNREFUSED: return 111; case ELOOP: return 40;
    case ENAMETOOLONG: return 36; case EHOSTDOWN: return 112; case EHOSTUNREACH: return 113; case ENOTEMPTY: return 39;
    case EUSERS: return 87; case EDQUOT: return 122; case ESTALE: return 116; case ENOLCK: return 37; case ENOSYS: return 38;
    case EOVERFLOW: return 75; case ECANCELED: return 125; case EIDRM: return 43; case ENOMSG: return 42;
    case EILSEQ: return 84; case EBADMSG: return 74; case ENODATA: return 61; case EPROTO: return 71;
    case EOPNOTSUPP: return 95; case EPROCLIM: return 11; case EFTYPE: return 22;
    case ETIME: return 62; case EOWNERDEAD: return 130; case ENOTRECOVERABLE: return 131; case ENOATTR: return 61;
    case ENOLINK: return 67; case EMULTIHOP: return 72; case ENOSR: return 63; case ENOSTR: return 60;
    default: return 22;
    }
}
#define RET(x) do { int64_t r_ = (int64_t)(x); return r_ < 0 ? -(int64_t)lxc_errno(errno) : r_; } while (0)
static inline void w32(void *o, uint32_t v) { memcpy(o, &v, 4); }
static inline uint32_t r32(const void *o) { uint32_t v; memcpy(&v, o, 4); return v; }
static inline void w16(void *o, uint16_t v) { memcpy(o, &v, 2); }
static inline uint16_t r16(const void *o) { uint16_t v; memcpy(&v, o, 2); return v; }

/* ---------------------------------------------------------------- futex */
int lxc_wake_op(uint32_t enc, uint32_t old, uint32_t *nw) {
    int op = (int)(enc >> 28) & 7, cmp = (int)(enc >> 24) & 15;
    int32_t arg = (int32_t)(enc << 8) >> 20, carg = (int32_t)(enc << 20) >> 20;   /* bits 12-23 and 0-11, signed */
    if (enc >> 31) arg = (arg >= 0 && arg < 32) ? (int32_t)(1u << arg) : 0;         /* FUTEX_OP_OPARG_SHIFT */
    uint32_t a = (uint32_t)arg;
    switch (op) {
    case 0: *nw = a; break; case 1: *nw = old + a; break; case 2: *nw = old | a; break;
    case 3: *nw = old & ~a; break; case 4: *nw = old ^ a; break; default: *nw = old; return -1;
    }
    int32_t o = (int32_t)old;
    switch (cmp) {
    case 0: return o == carg; case 1: return o != carg; case 2: return o < carg;
    case 3: return o <= carg; case 4: return o > carg; case 5: return o >= carg; default: return -1;
    }
}
/* a futex without FUTEX_PRIVATE_FLAG may be in memory shared with another process (a MAP_SHARED mapping across fork):
   those wait and wake as shared addresses, so a waiter in the other process is reached; if the kernel refuses the
   shared form for this memory, the private one is used */
static int wait_on(uint32_t *ua, uint32_t val, int shared, int64_t ns) {
    for (int sh = shared; ; sh = 0) {
        uint32_t fl = sh ? OS_SYNC_WAIT_ON_ADDRESS_SHARED : OS_SYNC_WAIT_ON_ADDRESS_NONE;
        int r = ns >= 0 ? os_sync_wait_on_address_with_timeout(ua, val, 4, fl, OS_CLOCK_MACH_ABSOLUTE_TIME, (uint64_t)ns)
                        : os_sync_wait_on_address(ua, val, 4, fl);
        if (r < 0 && errno == EINVAL && sh) continue;
        return r;
    }
}
static int64_t wake(uint32_t *ua, int64_t n, int shared) {
    int64_t k = 0;
    while (k < n) {
        int r = os_sync_wake_by_address_any(ua, 4, shared ? OS_SYNC_WAKE_BY_ADDRESS_SHARED : OS_SYNC_WAKE_BY_ADDRESS_NONE);
        if (r < 0 && errno == EINVAL && shared) { shared = 0; continue; }
        if (r != 0) break;
        k++;
    }
    return k;
}
uint32_t (*lxc_gettid)(void);   /* the caller's Linux thread id, for the PI futexes (set by each layer) */
/* absolute deadline (ns on clock clk) -> nanoseconds from now, 0 when passed */
static int64_t until(int64_t abs_ns, clockid_t clk) {
    struct timespec now; clock_gettime(clk, &now);
    int64_t t = (int64_t)now.tv_sec * 1000000000ll + now.tv_nsec;
    return abs_ns > t ? abs_ns - t : 0;
}
int64_t lxc_futex(uint32_t *ua, int op, uint32_t val, int64_t ns, uint32_t *ua2, uint32_t val2, uint32_t val3) {
    int cmd = op & 127, shared = !(op & 128);   /* FUTEX_PRIVATE_FLAG (128); FUTEX_CLOCK_REALTIME (256) */
    switch (cmd) {
    case 0: case 9: {     /* WAIT (relative), WAIT_BITSET (absolute) */
        if (__atomic_load_n(ua, __ATOMIC_SEQ_CST) != val) return -L_EAGAIN;
        if (ns >= 0) {
            /* Linux's CLOCK_MONOTONIC is the Mac's CLOCK_UPTIME_RAW in every layer (both stop in sleep) */
            if (cmd == 9) ns = until(ns, (op & 256) ? CLOCK_REALTIME : CLOCK_UPTIME_RAW);
            if (!ns) return -L_ETIMEDOUT;   /* a zero timeout: the value matched, so it times out at once (not "forever") */
        }
        int r = wait_on(ua, val, shared, ns);
        if (r < 0) return errno == ETIMEDOUT ? -L_ETIMEDOUT : errno == EINTR ? -4 : 0;
        return 0;
    }
    case 1: case 10: return wake(ua, val, shared);                          /* WAKE, WAKE_BITSET */
    case 3: case 4: {     /* REQUEUE, CMP_REQUEUE: val woken; up to val2 more are "moved" - woken here instead (a waiter
                             rechecks its condition, so waking is always allowed), never all of them */
        if (cmd == 4 && __atomic_load_n(ua, __ATOMIC_SEQ_CST) != val3) return -L_EAGAIN;
        int64_t k = wake(ua, val, shared);
        if (ua2 && val2) k += wake(ua, val2, shared);
        return k;
    }
    case 5: {             /* WAKE_OP */
        if (!ua2) return -L_EFAULT;
        uint32_t old = __atomic_load_n(ua2, __ATOMIC_SEQ_CST), nw; int yes;
        do { yes = lxc_wake_op(val3, old, &nw); if (yes < 0) return -L_ENOSYS; }
        while (!__atomic_compare_exchange_n(ua2, &old, nw, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
        int64_t k = wake(ua, val, shared);
        if (yes) k += wake(ua2, val2, shared);
        return k;
    }
    case 6: case 8: case 13: {   /* LOCK_PI, TRYLOCK_PI, LOCK_PI2: the word is the owner's tid, FUTEX_WAITERS (bit 31) set
                                    while others wait. No priority inheritance (macOS has none to give); the lock itself is
                                    exact. The timeout (LOCK_PI: CLOCK_REALTIME, LOCK_PI2: MONOTONIC unless the flag) is
                                    absolute */
        uint32_t me = lxc_gettid ? lxc_gettid() : 0;
        if (!me) return -L_ENOSYS;
        for (;;) {
            uint32_t v = __atomic_load_n(ua, __ATOMIC_SEQ_CST);
            if ((v & 0x3fffffff) == 0) {
                /* free: taken with FUTEX_WAITERS set (unless TRYLOCK), since this layer cannot tell whether others still
                   sleep here - the owner's unlock then comes to UNLOCK_PI, which wakes the next, instead of glibc's fast
                   path clearing the word over sleepers. A dead owner's OWNER_DIED bit is kept, as the kernel keeps it */
                uint32_t nv = (v & 0x40000000) | me | (cmd == 8 ? (v & 0x80000000) : 0x80000000);
                if (__atomic_compare_exchange_n(ua, &v, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 0;
                continue;
            }
            if ((v & 0x3fffffff) == me) return -35;                            /* EDEADLK: the caller holds it */
            if (cmd == 8) return -L_EAGAIN;                                     /* TRYLOCK */
            if (!(v & 0x80000000) && !__atomic_compare_exchange_n(ua, &v, v | 0x80000000, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) continue;
            int64_t left = -1;
            if (ns >= 0) { left = until(ns, cmd == 13 && !(op & 256) ? CLOCK_UPTIME_RAW : CLOCK_REALTIME); if (!left) return -L_ETIMEDOUT; }
            int r = wait_on(ua, v | 0x80000000, shared, left);
            if (r < 0 && errno == ETIMEDOUT) return -L_ETIMEDOUT;
        }
    }
    case 7: {             /* UNLOCK_PI: the owner gives it up; one waiter is woken to take it (and sets WAITERS again, so
                             the next unlock comes here too while anyone may still wait) */
        uint32_t me = lxc_gettid ? lxc_gettid() : 0, v = __atomic_load_n(ua, __ATOMIC_SEQ_CST);
        if (!me) return -L_ENOSYS;
        if ((v & 0x3fffffff) != me) return -L_EPERM;
        __atomic_store_n(ua, 0, __ATOMIC_SEQ_CST);
        if (v & 0x80000000) wake(ua, 1, shared);
        return 0;
    }
    default: return -L_ENOSYS;
    }
}

/* ---------------------------------------------------------------- terminals */
typedef struct { uint32_t l; tcflag_t m; } bitmap;
static const bitmap IFL[] = {{1, IGNBRK}, {2, BRKINT}, {4, IGNPAR}, {010, PARMRK}, {020, INPCK}, {040, ISTRIP}, {0100, INLCR},
    {0200, IGNCR}, {0400, ICRNL}, {02000, IXON}, {04000, IXANY}, {010000, IXOFF}, {020000, IMAXBEL}, {040000, IUTF8}};
static const bitmap OFL[] = {{1, OPOST}, {4, ONLCR}, {010, OCRNL}, {020, ONOCR}, {040, ONLRET}, {0100, OFILL}, {0200, OFDEL},
    {014000, OXTABS}};   /* TAB3 (XTABS): expand tabs */
static const bitmap CFL[] = {{0100, CSTOPB}, {0200, CREAD}, {0400, PARENB}, {01000, PARODD}, {02000, HUPCL}, {04000, CLOCAL},
    {020000000000u, CRTSCTS}};
static const bitmap LFL[] = {{1, ISIG}, {2, ICANON}, {010, ECHO}, {020, ECHOE}, {040, ECHOK}, {0100, ECHONL}, {0200, NOFLSH},
    {0400, TOSTOP}, {01000, ECHOCTL}, {02000, ECHOPRT}, {04000, ECHOKE}, {010000, FLUSHO}, {040000, PENDIN}, {0100000, IEXTEN},
    {0200000, EXTPROC}};
#define N(a) (sizeof a / sizeof *a)
static uint32_t to_l(tcflag_t m, const bitmap *t, size_t n) {
    uint32_t r = 0; for (size_t k = 0; k < n; k++) if ((m & t[k].m) == t[k].m) r |= t[k].l; return r;
}
static tcflag_t to_m(uint32_t l, const bitmap *t, size_t n) {
    tcflag_t r = 0; for (size_t k = 0; k < n; k++) if ((l & t[k].l) == t[k].l) r |= t[k].m; return r;
}
/* c_cc: Linux index -> the Mac's (-1: none) */
static const int CC[17] = {VINTR, VQUIT, VERASE, VKILL, VEOF, VTIME, VMIN, -1 /* VSWTC */, VSTART, VSTOP, VSUSP, VEOL,
                           VREPRINT, VDISCARD, VWERASE, VLNEXT, VEOL2};
/* CBAUD codes <-> bits per second */
static const struct { uint32_t code; speed_t bps; } SPD[] = {{0, 0}, {1, 50}, {2, 75}, {3, 110}, {4, 134}, {5, 150}, {6, 200},
    {7, 300}, {010, 600}, {011, 1200}, {012, 1800}, {013, 2400}, {014, 4800}, {015, 9600}, {016, 19200}, {017, 38400},
    {010001, 57600}, {010002, 115200}, {010003, 230400}, {010004, 460800}, {010007, 921600}};
void lxc_termios_to_linux(const struct termios *t, uint8_t o[LXC_TERMIOS_SIZE]) {
    memset(o, 0, LXC_TERMIOS_SIZE);
    uint32_t cf = to_l(t->c_cflag, CFL, N(CFL));
    switch (t->c_cflag & CSIZE) { case CS6: cf |= 020; break; case CS7: cf |= 040; break; case CS8: cf |= 060; break; default: break; }
    speed_t sp = cfgetospeed(t);
    for (size_t k = 0; k < N(SPD); k++) if (SPD[k].bps == sp) { cf |= SPD[k].code; break; }
    w32(o, to_l(t->c_iflag, IFL, N(IFL))); w32(o + 4, to_l(t->c_oflag, OFL, N(OFL))); w32(o + 8, cf);
    w32(o + 12, to_l(t->c_lflag, LFL, N(LFL)));
    for (int k = 0; k < 17; k++)
        if (CC[k] >= 0) { cc_t v = t->c_cc[CC[k]]; o[17 + k] = (k == 5 || k == 6) ? v : (v == _POSIX_VDISABLE ? 0 : v); }   /* VTIME, VMIN: counts */
}
void lxc_termios_from_linux(const uint8_t in[LXC_TERMIOS_SIZE], struct termios *t) {
    uint32_t cf = r32(in + 8);
    t->c_iflag = to_m(r32(in), IFL, N(IFL));
    t->c_oflag = to_m(r32(in + 4), OFL, N(OFL));
    t->c_cflag = to_m(cf, CFL, N(CFL)) | ((cf & 060) == 020 ? CS6 : (cf & 060) == 040 ? CS7 : (cf & 060) == 060 ? CS8 : CS5);
    t->c_lflag = to_m(r32(in + 12), LFL, N(LFL));
    for (int k = 0; k < 17; k++)
        if (CC[k] >= 0) { uint8_t v = in[17 + k]; t->c_cc[CC[k]] = (k == 5 || k == 6) ? v : (v ? v : _POSIX_VDISABLE); }
    for (size_t k = 0; k < N(SPD); k++) if (SPD[k].code == (cf & 010017)) { cfsetispeed(t, SPD[k].bps); cfsetospeed(t, SPD[k].bps); break; }
}
int64_t lxc_tty_ioctl(int fd, uint32_t req, void *arg, int *handled) {
    *handled = 1;
    struct termios t;
    switch (req) {
    case 0x5401:                                         /* TCGETS */
        if (tcgetattr(fd, &t) < 0) return -L_ENOTTY;
        lxc_termios_to_linux(&t, arg); return 0;
    case 0x5402: case 0x5403: case 0x5404:               /* TCSETS, TCSETSW, TCSETSF */
        if (tcgetattr(fd, &t) < 0) return -L_ENOTTY;
        lxc_termios_from_linux(arg, &t);
        RET(tcsetattr(fd, req == 0x5402 ? TCSANOW : req == 0x5403 ? TCSADRAIN : TCSAFLUSH, &t));
    case 0x5409: RET((uintptr_t)arg ? tcdrain(fd) : tcsendbreak(fd, 0));   /* TCSBRK: arg 0 sends a break */
    case 0x540A: {                                       /* TCXONC: TCOOFF 0, TCOON 1, TCIOFF 2, TCION 3 */
        static const int a[4] = {TCOOFF, TCOON, TCIOFF, TCION};
        uintptr_t k = (uintptr_t)arg; if (k > 3) return -L_EINVAL; RET(tcflow(fd, a[k]));
    }
    case 0x540B: {                                       /* TCFLSH: TCIFLUSH 0, TCOFLUSH 1, TCIOFLUSH 2 */
        static const int a[3] = {TCIFLUSH, TCOFLUSH, TCIOFLUSH};
        uintptr_t k = (uintptr_t)arg; if (k > 2) return -L_EINVAL; RET(tcflush(fd, a[k]));
    }
    case 0x540E: RET(ioctl(fd, TIOCSCTTY, 0));
    case 0x540F: { pid_t g = tcgetpgrp(fd); if (g < 0) return -lxc_errno(errno); w32(arg, (uint32_t)g); return 0; }   /* TIOCGPGRP */
    case 0x5410: RET(tcsetpgrp(fd, (pid_t)r32(arg)));                                                                 /* TIOCSPGRP */
    case 0x5411: RET(ioctl(fd, TIOCOUTQ, arg));
    case 0x5413: RET(ioctl(fd, TIOCGWINSZ, arg));        /* struct winsize is the same */
    case 0x5414: RET(ioctl(fd, TIOCSWINSZ, arg));
    case 0x541B: RET(ioctl(fd, FIONREAD, arg));          /* FIONREAD, TIOCINQ */
    case 0x5421: RET(ioctl(fd, FIONBIO, arg));
    case 0x5422: RET(ioctl(fd, TIOCNOTTY, 0));
    default: *handled = 0; return -L_ENOTTY;
    }
}

/* ---------------------------------------------------------------- sockets */
int lxc_sa_in(const void *lsa, uint32_t llen, struct sockaddr_storage *ss, socklen_t *len) {
    memset(ss, 0, sizeof *ss);
    if (!lsa || llen < 2) return -L_EINVAL;
    uint16_t fam = r16(lsa);
    const uint8_t *b = lsa;
    if (fam == 1) {                                      /* AF_UNIX: a 108-byte path after the family */
        struct sockaddr_un *u = (struct sockaddr_un *)ss;
        size_t n = llen > 2 ? llen - 2 : 0;
        if (n && b[2] == 0) return -L_ECONNREFUSED;      /* an abstract name: none exist on the Mac */
        if (n > 108) n = 108;
        size_t l = strnlen((const char *)b + 2, n);
        if (l >= sizeof u->sun_path) return -36;         /* ENAMETOOLONG: the Mac's path holds 104 */
        u->sun_family = AF_UNIX; memcpy(u->sun_path, b + 2, l); u->sun_len = (uint8_t)(offsetof(struct sockaddr_un, sun_path) + l + 1);
        *len = u->sun_len; return 0;
    }
    if (fam == 2) {                                      /* AF_INET: port and address as they are */
        if (llen < 16) return -L_EINVAL;
        struct sockaddr_in *i = (struct sockaddr_in *)ss;
        i->sin_len = sizeof *i; i->sin_family = AF_INET; memcpy(&i->sin_port, b + 2, 2); memcpy(&i->sin_addr, b + 4, 4);
        *len = sizeof *i; return 0;
    }
    if (fam == 10) {                                     /* AF_INET6 (Linux 10, the Mac 30) */
        if (llen < 24) return -L_EINVAL;
        struct sockaddr_in6 *i = (struct sockaddr_in6 *)ss;
        i->sin6_len = sizeof *i; i->sin6_family = AF_INET6; memcpy(&i->sin6_port, b + 2, 2); memcpy(&i->sin6_flowinfo, b + 4, 4);
        memcpy(&i->sin6_addr, b + 8, 16); if (llen >= 28) memcpy(&i->sin6_scope_id, b + 24, 4);
        *len = sizeof *i; return 0;
    }
    return -L_EAFNOSUPPORT;
}
uint32_t lxc_sa_out(const struct sockaddr *sa, socklen_t len, void *lsa, uint32_t cap) {
    uint8_t o[128] = {0}; uint32_t n = 0;
    if (sa->sa_family == AF_UNIX) {
        const struct sockaddr_un *u = (const struct sockaddr_un *)sa;
        size_t l = len > offsetof(struct sockaddr_un, sun_path) ? strnlen(u->sun_path, len - offsetof(struct sockaddr_un, sun_path)) : 0;
        w16(o, 1); memcpy(o + 2, u->sun_path, l); n = (uint32_t)(2 + (l ? l + 1 : 0));   /* unnamed: just the family */
    } else if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *i = (const struct sockaddr_in *)sa;
        w16(o, 2); memcpy(o + 2, &i->sin_port, 2); memcpy(o + 4, &i->sin_addr, 4); n = 16;
    } else if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6 *i = (const struct sockaddr_in6 *)sa;
        w16(o, 10); memcpy(o + 2, &i->sin6_port, 2); memcpy(o + 4, &i->sin6_flowinfo, 4); memcpy(o + 8, &i->sin6_addr, 16);
        memcpy(o + 24, &i->sin6_scope_id, 4); n = 28;
    } else { w16(o, 0); n = 2; }
    if (lsa) memcpy(lsa, o, n < cap ? n : cap);
    return n;
}
static const struct { int l, m; } MSGF[] = {{1, MSG_OOB}, {2, MSG_PEEK}, {4, MSG_DONTROUTE}, {8, MSG_CTRUNC}, {0x20, MSG_TRUNC},
    {0x40, MSG_DONTWAIT}, {0x80, MSG_EOR}, {0x100, MSG_WAITALL}};
int lxc_msg_flags(int l) { int m = 0; for (size_t k = 0; k < N(MSGF); k++) if (l & MSGF[k].l) m |= MSGF[k].m; return m; }
int lxc_msg_flags_out(int m) { int l = 0; for (size_t k = 0; k < N(MSGF); k++) if (m & MSGF[k].m) l |= MSGF[k].l; return l; }
static int nosig(int fd, int lflags) {   /* MSG_NOSIGNAL: the Mac has the socket option instead */
    if (lflags & 0x4000) { int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }
    return lxc_msg_flags(lflags);
}
static int sock_fl(int fd, int lflags) {  /* SOCK_NONBLOCK, SOCK_CLOEXEC (and accept4's flags: the same bits) */
    if (lflags & 0x800) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    if (lflags & 0x80000) fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}
static int domain(int d) { return d == 1 ? AF_UNIX : d == 2 ? AF_INET : d == 10 ? AF_INET6 : -1; }
int64_t lxc_socket(int dom, int type, int proto) {
    int d = domain(dom); if (d < 0) return -L_EAFNOSUPPORT;
    int fd = socket(d, type & 0xf, proto); if (fd < 0) return -lxc_errno(errno);
    return sock_fl(fd, type);
}
int64_t lxc_socketpair(int dom, int type, int proto, int sv[2]) {
    int d = domain(dom); if (d < 0) return -L_EAFNOSUPPORT;
    if (socketpair(d, type & 0xf, proto, sv) < 0) return -lxc_errno(errno);
    sock_fl(sv[0], type); sock_fl(sv[1], type); return 0;
}
int64_t lxc_bind(int fd, const void *lsa, uint32_t len) {
    struct sockaddr_storage ss; socklen_t n; int e = lxc_sa_in(lsa, len, &ss, &n);
    if (e) return e == -L_ECONNREFUSED ? -99 : e;     /* EADDRNOTAVAIL for an abstract name */
    RET(bind(fd, (struct sockaddr *)&ss, n));
}
int64_t lxc_connect(int fd, const void *lsa, uint32_t len) {
    struct sockaddr_storage ss; socklen_t n; int e = lxc_sa_in(lsa, len, &ss, &n); if (e) return e;
    RET(connect(fd, (struct sockaddr *)&ss, n));
}
int64_t lxc_listen(int fd, int backlog) { RET(listen(fd, backlog)); }
static void put_name(const struct sockaddr_storage *ss, socklen_t n, void *lsa, uint32_t *lenp) {
    if (!lsa || !lenp) return;
    *lenp = lxc_sa_out((const struct sockaddr *)ss, n, lsa, *lenp);
}
int64_t lxc_accept4(int fd, void *lsa, uint32_t *lenp, int lflags) {
    struct sockaddr_storage ss; socklen_t n = sizeof ss;
    int r = accept(fd, (struct sockaddr *)&ss, &n); if (r < 0) return -lxc_errno(errno);
    put_name(&ss, n, lsa, lenp); return sock_fl(r, lflags);
}
int64_t lxc_getname(int fd, int peer, void *lsa, uint32_t *lenp) {
    struct sockaddr_storage ss; socklen_t n = sizeof ss;
    if ((peer ? getpeername(fd, (struct sockaddr *)&ss, &n) : getsockname(fd, (struct sockaddr *)&ss, &n)) < 0) return -lxc_errno(errno);
    put_name(&ss, n, lsa, lenp); return 0;
}
int64_t lxc_sendto(int fd, const void *buf, size_t n, int lflags, const void *lsa, uint32_t alen) {
    int m = nosig(fd, lflags);
    if (!lsa) RET(sendto(fd, buf, n, m, 0, 0));
    struct sockaddr_storage ss; socklen_t sl; int e = lxc_sa_in(lsa, alen, &ss, &sl); if (e) return e;
    RET(sendto(fd, buf, n, m, (struct sockaddr *)&ss, sl));
}
int64_t lxc_recvfrom(int fd, void *buf, size_t n, int lflags, void *lsa, uint32_t *lenp) {
    struct sockaddr_storage ss; socklen_t sl = sizeof ss;
    ssize_t r = recvfrom(fd, buf, n, lxc_msg_flags(lflags), lsa ? (struct sockaddr *)&ss : 0, lsa ? &sl : 0);
    if (r < 0) return -lxc_errno(errno);
    if (lsa && sl) put_name(&ss, sl, lsa, lenp); else if (lenp) *lenp = 0;
    return r;
}
int64_t lxc_shutdown(int fd, int how) { RET(shutdown(fd, how)); }   /* SHUT_RD/WR/RDWR: 0, 1, 2 on both */
/* control messages: SOL_SOCKET (Linux 1, the Mac 0xffff) SCM_RIGHTS; others travel unconverted with their level */
#define CA(n, w) (((n) + (w) - 1) & ~(size_t)((w) - 1))
int64_t lxc_sendmsg(int fd, lxc_msg *m, int lflags) {
    struct msghdr h; memset(&h, 0, sizeof h);
    struct sockaddr_storage ss; socklen_t sl = 0;
    if (m->name && m->namelen) { int e = lxc_sa_in(m->name, m->namelen, &ss, &sl); if (e) return e; h.msg_name = &ss; h.msg_namelen = sl; }
    h.msg_iov = m->iov; h.msg_iovlen = m->iovlen;
    uint8_t cb[1024]; size_t co = 0;
    for (size_t o = 0; m->ctl && o + (size_t)m->cmsg_w + 8 <= m->ctllen;) {
        uint64_t len = m->cmsg_w == 8 ? ((uint64_t)r32(m->ctl + o + 4) << 32 | r32(m->ctl + o)) : r32(m->ctl + o);
        int lv = (int)r32(m->ctl + o + m->cmsg_w), ty = (int)r32(m->ctl + o + m->cmsg_w + 4);
        size_t hl = CA((size_t)m->cmsg_w + 8, m->cmsg_w);
        if (len < hl || o + len > m->ctllen) return -L_EINVAL;
        size_t dl = len - hl;
        if (co + CMSG_SPACE(dl) > sizeof cb) return -105;   /* ENOBUFS */
        struct cmsghdr *c = (struct cmsghdr *)(cb + co);
        c->cmsg_len = (socklen_t)CMSG_LEN(dl); c->cmsg_level = lv == 1 ? SOL_SOCKET : lv; c->cmsg_type = ty;
        if (lv == 1 && ty != 1) return -L_EINVAL;           /* SCM_CREDENTIALS and the like: no Mac twin */
        memcpy(CMSG_DATA(c), m->ctl + o + hl, dl); co += CMSG_SPACE(dl);
        o += CA(len, m->cmsg_w);
    }
    if (co) { h.msg_control = cb; h.msg_controllen = (socklen_t)co; }
    RET(sendmsg(fd, &h, nosig(fd, lflags)));
}
int64_t lxc_recvmsg(int fd, lxc_msg *m, int lflags) {
    struct msghdr h; memset(&h, 0, sizeof h);
    struct sockaddr_storage ss; uint8_t cb[1024];
    if (m->name) { h.msg_name = &ss; h.msg_namelen = sizeof ss; }
    h.msg_iov = m->iov; h.msg_iovlen = m->iovlen;
    if (m->ctl && m->ctllen) { h.msg_control = cb; h.msg_controllen = sizeof cb; }
    ssize_t r = recvmsg(fd, &h, lxc_msg_flags(lflags));
    if (r < 0) return -lxc_errno(errno);
    if (m->name) m->namelen = h.msg_namelen ? lxc_sa_out((struct sockaddr *)&ss, h.msg_namelen, m->name, m->namelen) : 0;
    size_t o = 0; int fl = lxc_msg_flags_out(h.msg_flags);
    for (struct cmsghdr *c = h.msg_controllen ? CMSG_FIRSTHDR(&h) : 0; c; c = CMSG_NXTHDR(&h, c)) {
        size_t dl = c->cmsg_len - CMSG_LEN(0), hl = CA((size_t)m->cmsg_w + 8, m->cmsg_w), len = hl + dl;
        if (o + len > m->ctllen) { fl |= 8; break; }        /* MSG_CTRUNC */
        if (m->cmsg_w == 8) { uint64_t l64 = len; memcpy(m->ctl + o, &l64, 8); } else w32(m->ctl + o, (uint32_t)len);
        w32(m->ctl + o + m->cmsg_w, c->cmsg_level == SOL_SOCKET ? 1u : (uint32_t)c->cmsg_level); w32(m->ctl + o + m->cmsg_w + 4, (uint32_t)c->cmsg_type);
        memcpy(m->ctl + o + hl, CMSG_DATA(c), dl);
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && (lflags & 0x40000000))   /* MSG_CMSG_CLOEXEC */
            for (size_t k = 0; k + 4 <= dl; k += 4) fcntl((int)r32(CMSG_DATA(c) + k), F_SETFD, FD_CLOEXEC);
        o += CA(len, m->cmsg_w);
    }
    m->ctllen = (uint32_t)o; m->flags = fl;
    return r;
}
/* (Linux level, option) -> the Mac's; 0 when there is none */
static int sockopt(int level, int opt, int *ml, int *mo) {
    static const int so[][2] = {{1, SO_DEBUG}, {2, SO_REUSEADDR}, {3, SO_TYPE}, {4, SO_ERROR}, {5, SO_DONTROUTE}, {6, SO_BROADCAST},
        {7, SO_SNDBUF}, {8, SO_RCVBUF}, {9, SO_KEEPALIVE}, {10, SO_OOBINLINE}, {13, SO_LINGER}, {15, SO_REUSEPORT},
        {18, SO_RCVLOWAT}, {19, SO_SNDLOWAT}, {20, SO_RCVTIMEO}, {21, SO_SNDTIMEO}, {30, SO_ACCEPTCONN}};
    static const int tcp[][2] = {{1, TCP_NODELAY}, {4, TCP_KEEPALIVE}, {5, TCP_KEEPINTVL}, {6, TCP_KEEPCNT}};
    static const int ip[][2] = {{1, IP_TOS}, {2, IP_TTL}, {32, IP_MULTICAST_IF}, {33, IP_MULTICAST_TTL}, {34, IP_MULTICAST_LOOP},
        {35, IP_ADD_MEMBERSHIP}, {36, IP_DROP_MEMBERSHIP}};
    static const int ip6[][2] = {{26, IPV6_V6ONLY}, {16, IPV6_UNICAST_HOPS}, {17, IPV6_MULTICAST_IF}, {18, IPV6_MULTICAST_HOPS},
        {19, IPV6_MULTICAST_LOOP}, {20, IPV6_JOIN_GROUP}, {21, IPV6_LEAVE_GROUP}};
    const int (*t)[2] = 0; size_t n = 0;
    if (level == 1) { t = so; n = N(so); *ml = SOL_SOCKET; }
    else if (level == IPPROTO_TCP) { t = tcp; n = N(tcp); *ml = IPPROTO_TCP; }
    else if (level == IPPROTO_IP) { t = ip; n = N(ip); *ml = IPPROTO_IP; }
    else if (level == 41) { t = ip6; n = N(ip6); *ml = IPPROTO_IPV6; }
    for (size_t k = 0; k < n; k++) if (t[k][0] == opt) { *mo = t[k][1]; return 1; }
    return 0;
}
int64_t lxc_setsockopt(int fd, int level, int opt, const void *val, uint32_t len, int tv32) {
    int ml, mo;
    if (!sockopt(level, opt, &ml, &mo)) return -L_ENOPROTOOPT;
    if (ml == SOL_SOCKET && (mo == SO_RCVTIMEO || mo == SO_SNDTIMEO)) {
        struct timeval tv;
        if (tv32) { if (len < 8) return -L_EINVAL; tv.tv_sec = (int32_t)r32(val); tv.tv_usec = (int32_t)r32((const uint8_t *)val + 4); }
        else { if (len < 16) return -L_EINVAL; int64_t v[2]; memcpy(v, val, 16); tv.tv_sec = v[0]; tv.tv_usec = (int)v[1]; }
        RET(setsockopt(fd, ml, mo, &tv, sizeof tv));
    }
    if (ml == IPPROTO_IP && (mo == IP_ADD_MEMBERSHIP || mo == IP_DROP_MEMBERSHIP) && len > 8) len = 8;   /* ip_mreqn: its ip_mreq */
    RET(setsockopt(fd, ml, mo, val, len));
}
int64_t lxc_getsockopt(int fd, int level, int opt, void *val, uint32_t *lenp, int tv32) {
    if (level == 1 && opt == 17) {                         /* SO_PEERCRED: {pid, uid, gid} */
        uid_t u; gid_t g; pid_t p = 0; socklen_t pl = sizeof p;
        if (getpeereid(fd, &u, &g) < 0) return -lxc_errno(errno);
        getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &p, &pl);
        if (*lenp < 12) return -L_EINVAL;
        w32(val, (uint32_t)p); w32((uint8_t *)val + 4, u); w32((uint8_t *)val + 8, g); *lenp = 12; return 0;
    }
    if (level == 1 && (opt == 38 || opt == 39)) {          /* SO_PROTOCOL, SO_DOMAIN */
        struct sockaddr_storage ss; socklen_t n = sizeof ss; int v = 0;
        if (opt == 39) { if (getsockname(fd, (struct sockaddr *)&ss, &n) < 0) return -lxc_errno(errno);
                         v = ss.ss_family == AF_INET6 ? 10 : ss.ss_family; }
        if (*lenp < 4) return -L_EINVAL;
        w32(val, (uint32_t)v); *lenp = 4; return 0;
    }
    int ml, mo;
    if (!sockopt(level, opt, &ml, &mo)) return -L_ENOPROTOOPT;
    if (ml == SOL_SOCKET && (mo == SO_RCVTIMEO || mo == SO_SNDTIMEO)) {
        struct timeval tv; socklen_t n = sizeof tv;
        if (getsockopt(fd, ml, mo, &tv, &n) < 0) return -lxc_errno(errno);
        if (tv32) { if (*lenp < 8) return -L_EINVAL; w32(val, (uint32_t)tv.tv_sec); w32((uint8_t *)val + 4, (uint32_t)tv.tv_usec); *lenp = 8; }
        else { if (*lenp < 16) return -L_EINVAL; int64_t v[2] = {tv.tv_sec, tv.tv_usec}; memcpy(val, v, 16); *lenp = 16; }
        return 0;
    }
    socklen_t n = *lenp;
    if (getsockopt(fd, ml, mo, val, &n) < 0) return -lxc_errno(errno);
    if (ml == SOL_SOCKET && mo == SO_ERROR && n >= 4) w32(val, (uint32_t)lxc_errno((int)r32(val)) * (r32(val) != 0));
    if (ml == SOL_SOCKET && mo == SO_TYPE && n >= 4) { /* the same numbers */ }
    *lenp = n; return 0;
}

/* ---------------------------------------------------------------- running another program */
static int is_elf(const char *p) {
    int fd = open(p, O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
    uint8_t h[4] = {0}; ssize_t n = read(fd, h, 4); close(fd);
    return n == 4 && !memcmp(h, "\x7f" "ELF", 4);
}
static int runnable_here(const char *p) {     /* a Mach-O program or a #! script: the Mac runs it as it is */
    int fd = open(p, O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
    uint8_t h[4] = {0}; ssize_t n = read(fd, h, 4); close(fd);
    if (n < 2) return 0;
    uint32_t m = n == 4 ? r32(h) : 0;
    return (h[0] == '#' && h[1] == '!') || m == 0xfeedfacf || m == 0xcafebabe || m == 0xbebafeca || m == 0xfeedface;
}
/* the app's folders from its own program: Contents/MacOS/<name> -> Contents */
static int contents_of(const char *self, char *out, size_t n) {
    if (!self || !*self) return 0;
    char tmp[PATH_MAX]; snprintf(tmp, sizeof tmp, "%s", self);
    char *s = strrchr(tmp, '/'); if (!s) return 0; *s = 0;                          /* .../Contents/MacOS */
    s = strrchr(tmp, '/'); if (!s || strcmp(s, "/MacOS")) return 0; *s = 0;         /* .../Contents */
    snprintf(out, n, "%s", tmp); return 1;
}
/* the package's own files (Contents/Resources/root, its "/"): an absolute Linux path that does not exist on the Mac but
   does in the package is the package's (/usr/share/games/<x>, /usr/share/locale/.../<x>.mo, /usr/share/fonts, /opt/<x>,
   /etc/<x>.conf); every path the Mac has is the Mac's own (its /etc/hosts, /tmp, the user's home). Read side: the
   program's writes go where it names them (its home folders). LX_PKG_ROOT names the folder instead (the selftest). */
/* an anonymous map ld.so makes right after it opened a build-set library: its reservation for that library (answered
   with the library's placed span) only when it is not fixed, PROT_NONE (_dl_map_segment reserves so; ld.so's own minimal
   malloc maps read-write) and about the span's length (within 64 KB below it: the span is rounded to 64 KB pages, ld.so's
   length to 4 KB; at most 64 MB above it: an alignment gap). Shared by the 64-bit and 32-bit layers. */
/* the XCB reply ring (lx_common.h): each buffer carries its size in front of it */
static struct { void *r; unsigned ck; } xr[LXC_REPLY_RING];
static pthread_mutex_t xr_mu = PTHREAD_MUTEX_INITIALIZER; static int xr_live;
void *lxc_reply_new(size_t n) {
    if (n < 32) n = 32;
    size_t *b = calloc(1, n + 16); if (!b) return 0;
    b[0] = n; pthread_mutex_lock(&xr_mu); xr_live++; pthread_mutex_unlock(&xr_mu);
    return (char *)b + 16;
}
static void xr_free(void *r) { if (r) { free((char *)r - 16); xr_live--; } }   /* under xr_mu */
void lxc_reply_keep(unsigned ck, void *r) {
    pthread_mutex_lock(&xr_mu);
    unsigned k = ck % LXC_REPLY_RING; xr_free(xr[k].r);         /* the reply this slot held was never asked for */
    xr[k].r = r; xr[k].ck = ck;
    pthread_mutex_unlock(&xr_mu);
}
static void *xr_unhook(unsigned ck) {                          /* under xr_mu */
    unsigned k = ck % LXC_REPLY_RING;
    if (xr[k].ck != ck || !xr[k].r) return 0;
    void *r = xr[k].r; xr[k].r = 0; return r;
}
void *lxc_reply_take(unsigned ck, void *(*alloc)(uint64_t)) {
    pthread_mutex_lock(&xr_mu); void *r = xr_unhook(ck); pthread_mutex_unlock(&xr_mu);
    if (!r) return 0;
    size_t n = *(size_t *)((char *)r - 16); void *g = alloc(n);
    if (g) memcpy(g, r, n);
    pthread_mutex_lock(&xr_mu); xr_free(r); pthread_mutex_unlock(&xr_mu);
    return g;
}
void lxc_reply_drop(unsigned ck) { pthread_mutex_lock(&xr_mu); xr_free(xr_unhook(ck)); pthread_mutex_unlock(&xr_mu); }
int lxc_reply_live(void) { pthread_mutex_lock(&xr_mu); int n = xr_live; pthread_mutex_unlock(&xr_mu); return n; }
int lxc_is_reservation(uint64_t len, uint64_t flags, uint64_t prot, uint64_t span) {
    return !(flags & 0x10) && (flags & 0x20) && prot == 0 && len + 0x10000 >= span && len <= span + (64ull << 20);
}
const char *lxc_pkg_path(const char *p, const char *self, char *buf, size_t n) {
    static char root[PATH_MAX + 32]; static int state;          /* 0 not looked yet, 1 a package root, -1 none */
    if (!p || p[0] != '/' || !buf || n < 2) return p;
    if (!state) {
        char ct[PATH_MAX]; struct stat st; const char *e = getenv("LX_PKG_ROOT");
        if (e && *e) snprintf(root, sizeof root, "%s", e);
        else if (contents_of(self, ct, sizeof ct)) snprintf(root, sizeof root, "%s/Resources/root", ct);
        else root[0] = 0;
        state = root[0] && stat(root, &st) == 0 && S_ISDIR(st.st_mode) ? 1 : -1;
    }
    if (state < 0) return p;
    struct stat st;
    if (lstat(p, &st) == 0) return p;                           /* the Mac has it: the Mac's */
    if ((size_t)snprintf(buf, n, "%s%s", root, p) >= n) return p;
    return lstat(buf, &st) == 0 ? buf : p;
}
int lxc_exec_target(const char *path, const char *self, char *out, size_t n) {
    if (!path || !*path) return -L_ENOENT;
    char ct[PATH_MAX], key[PATH_MAX], root[PATH_MAX + 32];
    int app = contents_of(self, ct, sizeof ct);
    /* the path inside the package: absolute Linux paths name it from its "/", and a host path inside the app's copy
       of the package (a program that changed into its own folder) does too */
    key[0] = 0;
    if (app) {
        snprintf(root, sizeof root, "%s/Resources/root", ct);
        char rp[PATH_MAX];
        if (path[0] != '/' && realpath(path, rp)) path = rp;
        size_t rl = strlen(root);
        if (!strncmp(path, root, rl) && path[rl] == '/') snprintf(key, sizeof key, "%s", path + rl + 1);
        else if (path[0] == '/') snprintf(key, sizeof key, "%s", path + 1);
        char mp[PATH_MAX + 32]; snprintf(mp, sizeof mp, "%s/Resources/lxexec.map", ct);
        FILE *f = fopen(mp, "r");
        if (f && key[0]) {
            char ln[2 * PATH_MAX];
            while (fgets(ln, sizeof ln, f)) {
                char *tab = strchr(ln, '\t'); if (!tab) continue;
                *tab = 0; char *v = tab + 1; v[strcspn(v, "\r\n")] = 0;
                if (!strcmp(ln, key) && !strchr(v, '/') && *v) { fclose(f); snprintf(out, n, "%s/MacOS/%s", ct, v); return 0; }
            }
        }
        if (f) fclose(f);
        /* a Linux program of the package that was not converted with this one: named, never run as Linux code */
        char pp[PATH_MAX + 64]; snprintf(pp, sizeof pp, "%s/%s", root, key);
        if (key[0] && is_elf(pp)) return -L_ENOEXEC;
    }
    if (is_elf(path)) return -L_ENOEXEC;
    /* the Mac's own program: the same path, or its Mac twin */
    static const char *const twin[][2] = {{"/usr/bin/xdg-open", "/usr/bin/open"}, {"/usr/bin/sensible-browser", "/usr/bin/open"},
        {"/usr/bin/x-www-browser", "/usr/bin/open"}, {"/usr/bin/gio", "/usr/bin/open"}, {"/bin/bash", "/bin/bash"}, {"/usr/bin/bash", "/bin/bash"},
        {"/usr/bin/sh", "/bin/sh"}, {"/bin/dash", "/bin/sh"}, {"/usr/bin/dash", "/bin/sh"}};
    for (size_t k = 0; k < N(twin); k++) if (!strcmp(path, twin[k][0]) && runnable_here(twin[k][1])) { snprintf(out, n, "%s", twin[k][1]); return 0; }
    if (runnable_here(path)) { snprintf(out, n, "%s", path); return 0; }
    struct stat st;
    if (stat(path, &st) == 0) return S_ISDIR(st.st_mode) ? -13 : -L_ENOEXEC;
    return -L_ENOENT;
}
int64_t lxc_execve(const char *path, char *const argv[], char *const envp[], const char *self) {
    char to[PATH_MAX];
    int r = lxc_exec_target(path, self, to, sizeof to);
    if (r == -L_ENOEXEC)
        fprintf(stderr, "linux: %s is a Linux program that was not converted with this one; it is not run (convert it too)\n", path);
    if (r) return r;
    fflush(0);
    execve(to, argv, envp);
    return -lxc_errno(errno);
}

/* ---------------------------------------------------------------- timers */
static lxc_post_fn post_fn;
void lxc_set_post(lxc_post_fn f) { post_fn = f; }
#define MAXT 256
typedef struct {
    int used, notify, sig, tid, fd, wfd, nonblock;
    uint64_t value, count;            /* count: expirations not yet read (timerfd) */
    int64_t next_ns, ival_ns;         /* the next expiry (CLOCK_MONOTONIC ns), 0: disarmed */
    int clock;
    dispatch_source_t src;
} lxtimer;
static lxtimer tm[MAXT];
static pthread_mutex_t tm_mu = PTHREAD_MUTEX_INITIALIZER;
static int fdmap[1024];               /* a timerfd's descriptor -> its slot + 1 */
static int64_t mono(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000ll + t.tv_nsec; }
static int64_t now_on(int clock) {   /* a Linux clock id as the layers map it (REALTIME; BOOTTIME; MONOTONIC = UPTIME_RAW) */
    struct timespec t; clock_gettime(clock == 0 || clock == 5 || clock == 8 ? CLOCK_REALTIME : clock == 7 || clock == 9 ? CLOCK_MONOTONIC : CLOCK_UPTIME_RAW, &t);
    return (int64_t)t.tv_sec * 1000000000ll + t.tv_nsec;
}
static int64_t ns_of(const struct timespec *t) { return t ? (int64_t)t->tv_sec * 1000000000ll + t->tv_nsec : 0; }
static void ts_of(int64_t ns, struct timespec *t) { if (t) { t->tv_sec = ns / 1000000000; t->tv_nsec = ns % 1000000000; } }
static void fire(void *ctx) {
    int k = (int)(intptr_t)ctx;
    pthread_mutex_lock(&tm_mu);
    lxtimer *t = &tm[k];
    if (!t->used || !t->next_ns) { pthread_mutex_unlock(&tm_mu); return; }
    t->next_ns = t->ival_ns ? mono() + t->ival_ns : 0;
    if (!t->ival_ns && t->src) dispatch_source_set_timer(t->src, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
    int fd = t->wfd; uint64_t c = ++t->count;
    int notify = t->notify, sig = t->sig, tid = t->tid; uint64_t v = t->value;
    pthread_mutex_unlock(&tm_mu);
    if (fd >= 0) { if (c == 1) { char b = 1; (void)!write(fd, &b, 1); } return; }   /* timerfd: readable while counted */
    if (notify != 1 && post_fn) post_fn(sig, notify == 4 ? tid : 0, -2 /* SI_TIMER */, k + 1, 0, v);
}
static int new_slot(void) {
    for (int k = 0; k < MAXT; k++) if (!tm[k].used) { memset(&tm[k], 0, sizeof tm[k]); tm[k].used = 1; tm[k].fd = tm[k].wfd = -1; return k; }
    return -1;
}
static int64_t arm(lxtimer *t, int k, int flags, const struct timespec *val, const struct timespec *ival, struct timespec *oval, struct timespec *oival) {
    if (oval || oival) { ts_of(t->next_ns ? (t->next_ns > mono() ? t->next_ns - mono() : 1) : 0, oval); ts_of(t->ival_ns, oival); }
    int64_t v = ns_of(val), iv = ns_of(ival);
    if (v < 0 || iv < 0 || (val && val->tv_nsec >= 1000000000) || (ival && ival->tv_nsec >= 1000000000)) return -L_EINVAL;
    if (v && (flags & 1)) { v -= now_on(t->clock); if (v <= 0) v = 1; }   /* TIMER_ABSTIME / TFD_TIMER_ABSTIME */
    if (!t->src) {
        t->src = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
        dispatch_set_context(t->src, (void *)(intptr_t)k); dispatch_source_set_event_handler_f(t->src, fire);
        dispatch_resume(t->src);
    }
    t->ival_ns = v ? iv : 0; t->next_ns = v ? mono() + v : 0;
    dispatch_source_set_timer(t->src, v ? dispatch_time(DISPATCH_TIME_NOW, v) : DISPATCH_TIME_FOREVER,
                              t->ival_ns ? (uint64_t)t->ival_ns : DISPATCH_TIME_FOREVER, 0);
    return 0;
}
int64_t lxc_timer_create(int clock, int notify, int sig, int tid, uint64_t value) {
    if (notify != 0 && notify != 1 && notify != 4) return -L_EINVAL;
    if (notify != 1 && (sig < 1 || sig > 64)) return -L_EINVAL;
    pthread_mutex_lock(&tm_mu); int k = new_slot();
    if (k >= 0) { tm[k].clock = clock; tm[k].notify = notify; tm[k].sig = sig; tm[k].tid = tid; tm[k].value = value; }
    pthread_mutex_unlock(&tm_mu);
    return k < 0 ? -L_EAGAIN : k;    /* the timer id the program keeps */
}
static lxtimer *timer_of(int id) { return id >= 0 && id < MAXT && tm[id].used && tm[id].fd < 0 ? &tm[id] : 0; }
int64_t lxc_timer_settime(int id, int flags, const struct timespec *val, const struct timespec *ival, struct timespec *oval, struct timespec *oival) {
    pthread_mutex_lock(&tm_mu); lxtimer *t = timer_of(id); int64_t r = t ? arm(t, id, flags, val, ival, oval, oival) : -L_EINVAL;
    pthread_mutex_unlock(&tm_mu); return r;
}
int64_t lxc_timer_gettime(int id, struct timespec *val, struct timespec *ival) {
    pthread_mutex_lock(&tm_mu); lxtimer *t = timer_of(id);
    if (t) { int64_t m = mono(); ts_of(t->next_ns ? (t->next_ns > m ? t->next_ns - m : 1) : 0, val); ts_of(t->ival_ns, ival); }
    pthread_mutex_unlock(&tm_mu); return t ? 0 : -L_EINVAL;
}
int64_t lxc_timer_getoverrun(int id) { return timer_of(id) ? 0 : -L_EINVAL; }
static void drop(lxtimer *t) {
    if (t->src) { dispatch_source_cancel(t->src); dispatch_release(t->src); }
    if (t->wfd >= 0) close(t->wfd);
    memset(t, 0, sizeof *t); t->fd = t->wfd = -1;
}
int64_t lxc_timer_delete(int id) {
    pthread_mutex_lock(&tm_mu); lxtimer *t = timer_of(id); if (t) drop(t); pthread_mutex_unlock(&tm_mu);
    return t ? 0 : -L_EINVAL;
}
int64_t lxc_timerfd_create(int clock, int lflags) {
    int p[2]; if (pipe(p) < 0) return -lxc_errno(errno);
    if (p[0] >= 1024) { close(p[0]); close(p[1]); return -24; }
    fcntl(p[1], F_SETFL, fcntl(p[1], F_GETFL) | O_NONBLOCK); fcntl(p[1], F_SETFD, FD_CLOEXEC);
    if (lflags & 0x80000) fcntl(p[0], F_SETFD, FD_CLOEXEC);          /* TFD_CLOEXEC */
    pthread_mutex_lock(&tm_mu); int k = new_slot();
    if (k >= 0) { tm[k].clock = clock; tm[k].fd = p[0]; tm[k].wfd = p[1]; tm[k].nonblock = (lflags & 0x800) != 0; fdmap[p[0]] = k + 1; }
    pthread_mutex_unlock(&tm_mu);
    if (k < 0) { close(p[0]); close(p[1]); return -L_EAGAIN; }
    if (lflags & 0x800) fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL) | O_NONBLOCK);   /* TFD_NONBLOCK */
    return p[0];
}
int lxc_is_timerfd(int fd) { return fd >= 0 && fd < 1024 && fdmap[fd]; }
int64_t lxc_timerfd_settime(int fd, int flags, const struct timespec *val, const struct timespec *ival, struct timespec *oval, struct timespec *oival) {
    if (!lxc_is_timerfd(fd)) return -L_EINVAL;
    pthread_mutex_lock(&tm_mu); int k = fdmap[fd] - 1; int64_t r = arm(&tm[k], k, flags, val, ival, oval, oival);
    pthread_mutex_unlock(&tm_mu); return r;
}
int64_t lxc_timerfd_gettime(int fd, struct timespec *val, struct timespec *ival) {
    if (!lxc_is_timerfd(fd)) return -L_EINVAL;
    pthread_mutex_lock(&tm_mu); lxtimer *t = &tm[fdmap[fd] - 1]; int64_t m = mono();
    ts_of(t->next_ns ? (t->next_ns > m ? t->next_ns - m : 1) : 0, val); ts_of(t->ival_ns, ival);
    pthread_mutex_unlock(&tm_mu); return 0;
}
int64_t lxc_timerfd_read(int fd, void *buf, size_t n) {
    if (n < 8) return -L_EINVAL;
    for (;;) {
        pthread_mutex_lock(&tm_mu); int k = fdmap[fd] - 1; uint64_t c = tm[k].count; tm[k].count = 0;
        if (c) { char d[64]; int fl = fcntl(fd, F_GETFL); fcntl(fd, F_SETFL, fl | O_NONBLOCK); while (read(fd, d, sizeof d) > 0) {} fcntl(fd, F_SETFL, fl); }
        pthread_mutex_unlock(&tm_mu);
        if (c) { memcpy(buf, &c, 8); return 8; }
        /* none yet: a blocking descriptor waits for the pipe's byte (the timer writes one when its count leaves 0) */
        char b; ssize_t r = read(fd, &b, 1);
        if (r < 0) return -lxc_errno(errno);
    }
}
void lxc_timerfd_close(int fd) {
    if (!lxc_is_timerfd(fd)) return;
    pthread_mutex_lock(&tm_mu); int k = fdmap[fd] - 1; fdmap[fd] = 0; drop(&tm[k]); pthread_mutex_unlock(&tm_mu);   /* the write end; the program closes its own */
}

/* ---------------------------------------------------------------- eventfd (lx_common.h) */
typedef struct { int fd, wfd, nonblock, sem; uint64_t count; } lxefd;
static lxefd ef[128]; static unsigned char efmap[1024];   /* fd -> slot + 1 */
static pthread_mutex_t ef_mu = PTHREAD_MUTEX_INITIALIZER;
int64_t lxc_eventfd_create(uint64_t init, int lflags) {
    int p[2]; if (pipe(p) < 0) return -lxc_errno(errno);
    if (p[0] >= 1024) { close(p[0]); close(p[1]); return -24; }
    /* both ends non-blocking underneath: a blocking read waits in poll, so the counter's lock is never held asleep */
    for (int k = 0; k < 2; k++) fcntl(p[k], F_SETFL, fcntl(p[k], F_GETFL) | O_NONBLOCK);
    fcntl(p[1], F_SETFD, FD_CLOEXEC);
    if (lflags & 0x80000) fcntl(p[0], F_SETFD, FD_CLOEXEC);                     /* EFD_CLOEXEC */
    pthread_mutex_lock(&ef_mu); int k = 0; while (k < 128 && ef[k].fd) k++;
    if (k < 128) { ef[k] = (lxefd){p[0], p[1], (lflags & 0x800) != 0, (lflags & 1) != 0, init}; efmap[p[0]] = (unsigned char)(k + 1); }
    pthread_mutex_unlock(&ef_mu);
    if (k == 128) { close(p[0]); close(p[1]); return -24; }
    if (init) (void)!write(p[1], "e", 1);
    return p[0];
}
int lxc_is_eventfd(int fd) { return fd >= 0 && fd < 1024 && efmap[fd]; }
int64_t lxc_eventfd_read(int fd, void *buf, size_t n) {
    if (n < 8) return -L_EINVAL;
    for (;;) {
        pthread_mutex_lock(&ef_mu);
        if (!efmap[fd]) { pthread_mutex_unlock(&ef_mu); return -L_EBADF; }
        lxefd *e = &ef[efmap[fd] - 1];
        if (e->count) {
            uint64_t v = e->sem ? 1 : e->count; e->count -= v;
            if (!e->count) { char b[16]; while (read(fd, b, sizeof b) > 0) {} }   /* empty: no longer readable */
            pthread_mutex_unlock(&ef_mu); memcpy(buf, &v, 8); return 8;
        }
        int nb = e->nonblock; pthread_mutex_unlock(&ef_mu);
        if (nb) return -L_EAGAIN;
        struct pollfd pf = {fd, POLLIN, 0}; if (poll(&pf, 1, -1) < 0 && errno != EINTR) return -lxc_errno(errno);
    }
}
int64_t lxc_eventfd_write(int fd, const void *buf, size_t n) {
    if (n < 8) return -L_EINVAL;
    uint64_t v; memcpy(&v, buf, 8);
    if (v == UINT64_MAX) return -L_EINVAL;
    pthread_mutex_lock(&ef_mu);
    if (!efmap[fd]) { pthread_mutex_unlock(&ef_mu); return -L_EBADF; }
    lxefd *e = &ef[efmap[fd] - 1];
    if (v > UINT64_MAX - 1 - e->count) { pthread_mutex_unlock(&ef_mu); return -L_EAGAIN; }   /* would pass the limit */
    int was = e->count != 0; e->count += v;
    if (!was && e->count) (void)!write(e->wfd, "e", 1);
    pthread_mutex_unlock(&ef_mu);
    return 8;
}
void lxc_eventfd_close(int fd) {
    if (!lxc_is_eventfd(fd)) return;
    pthread_mutex_lock(&ef_mu); lxefd *e = &ef[efmap[fd] - 1]; efmap[fd] = 0; close(e->wfd); memset(e, 0, sizeof *e); pthread_mutex_unlock(&ef_mu);
}

/* ---------------------------------------------------------------- struct rusage, 64-bit Linux */
/* two timevals of 8-byte seconds and 8-byte microseconds (macOS's tv_usec is 4 bytes with padding after it), then 14
   longs in the same order; ru_maxrss is kilobytes on Linux, bytes on macOS */
void lxc_put_rusage64(void *out, const struct rusage *ru) {
    uint8_t *o = out; int64_t v[4] = {ru->ru_utime.tv_sec, ru->ru_utime.tv_usec, ru->ru_stime.tv_sec, ru->ru_stime.tv_usec};
    memcpy(o, v, 32);
    long l[14]; memcpy(l, &ru->ru_maxrss, sizeof l); l[0] /= 1024;
    memcpy(o + 32, l, sizeof l);
}

/* ---------------------------------------------------------------- epoll on kqueue (lx_common.h) */
/* An epoll descriptor is a kqueue. epoll_ctl's interests are kept here (descriptor, events, the program's 64-bit data)
   and become EVFILT_READ / EVFILT_WRITE filters: EPOLLET is EV_CLEAR, EPOLLONESHOT is EV_DISPATCH (off after one
   report until EPOLL_CTL_MOD). A wait takes at most max kernel events, so every event taken is reported (an
   edge-triggered one not reported would be lost); each descriptor's filters merge into one event. A descriptor closed
   is dropped from every set. The layers write struct epoll_event in their own layout. */
typedef struct { int ep, fd; uint32_t ev; uint64_t data; } epent;
static epent *eps; static int neps, caps;
static pthread_mutex_t ep_mu = PTHREAD_MUTEX_INITIALIZER;
static epent *ep_find(int ep, int fd) { for (int k = 0; k < neps; k++) if (eps[k].ep == ep && eps[k].fd == fd) return &eps[k]; return 0; }
void lxc_epoll_forget(int fd) {
    pthread_mutex_lock(&ep_mu);
    for (int k = 0; k < neps; ) if (eps[k].fd == fd || eps[k].ep == fd) eps[k] = eps[--neps]; else k++;
    pthread_mutex_unlock(&ep_mu);
}
static int ep_apply(int ep, int fd, uint32_t ev, int del) {
    unsigned short fl = (ev & (1u << 31) ? EV_CLEAR : 0) | (ev & (1u << 30) ? EV_DISPATCH : 0);
    int want[2] = {!del && (ev & 0x2003) != 0, !del && (ev & 4) != 0}, bad = 0;   /* IN|PRI|RDHUP -> read, OUT -> write */
    for (int k = 0; k < 2; k++) {
        struct kevent ch; EV_SET(&ch, fd, k ? EVFILT_WRITE : EVFILT_READ, want[k] ? EV_ADD | EV_ENABLE | fl : EV_DELETE, 0, 0, (void *)(intptr_t)fd);
        if (kevent(ep, &ch, 1, 0, 0, 0) < 0 && want[k]) bad = errno;            /* a delete of a filter never added: fine */
    }
    return bad;
}
int64_t lxc_epoll_ctl(int ep, int op, int fd, uint32_t ev, uint64_t data) {
    pthread_mutex_lock(&ep_mu);
    epent *x = ep_find(ep, fd); int64_t r = 0;
    if (op == 1) {                                              /* EPOLL_CTL_ADD */
        if (x) r = -17;                                         /* EEXIST */
        else {
            if (neps == caps) { caps = caps ? caps * 2 : 64; eps = realloc(eps, sizeof *eps * (size_t)caps); }
            int b = ep_apply(ep, fd, ev, 0);
            if (b) { ep_apply(ep, fd, 0, 1); r = -lxc_errno(b); } else eps[neps++] = (epent){ep, fd, ev, data};
        }
    } else if (op == 3) {                                       /* EPOLL_CTL_MOD */
        if (!x) r = -L_ENOENT;
        else { ep_apply(ep, fd, 0, 1); int b = ep_apply(ep, fd, ev, 0); if (b) r = -lxc_errno(b); else { x->ev = ev; x->data = data; } }
    } else if (op == 2) {                                       /* EPOLL_CTL_DEL */
        if (!x) r = -L_ENOENT; else { ep_apply(ep, fd, 0, 1); *x = eps[--neps]; }
    } else r = -L_EINVAL;
    pthread_mutex_unlock(&ep_mu);
    return r;
}
int64_t lxc_epoll_collect(int ep, int max, const struct timespec *ts, uint32_t *evs, uint64_t *data) {
    struct kevent kv[128]; if (max > 128) max = 128;
    int got = kevent(ep, 0, 0, kv, max, ts);
    if (got < 0) return -lxc_errno(errno);
    int m = 0, fds[128];
    for (int k = 0; k < got; k++) {
        int fd = (int)kv[k].ident; uint32_t e = 0;
        if (kv[k].flags & EV_ERROR) e |= 8;                                                   /* EPOLLERR */
        else if (kv[k].filter == EVFILT_READ) e |= 1 | ((kv[k].flags & EV_EOF) ? 0x10 | 0x2000 : 0);   /* IN, HUP, RDHUP */
        else if (kv[k].filter == EVFILT_WRITE) e |= 4 | ((kv[k].flags & EV_EOF) ? 0x10 : 0);
        int j = 0; while (j < m && fds[j] != fd) j++;
        if (j == m) { fds[m] = fd; evs[m++] = 0; }
        evs[j] |= e;
    }
    pthread_mutex_lock(&ep_mu);
    for (int k = 0; k < m; k++) {
        epent *x = ep_find(ep, fds[k]);
        data[k] = x ? x->data : 0; if (x) evs[k] &= x->ev | 0x18;   /* what it asked for, and ERR/HUP always */
    }
    pthread_mutex_unlock(&ep_mu);
    return m;
}

/* ---------------------------------------------------------------- run-time code */
static const struct { const char *name; const char *pat[3]; int fallback; } GEN[] = {
    {"LuaJIT", {"LuaJIT 2."}, 1},
    {"PCRE2 JIT", {"pcre2_jit_compile", "PCRE2 JIT"}, 1},
    {"SLJIT", {"SLJIT", "sljit_generate_code"}, 1},
    {"V8 (Chromium, Node.js)", {"v8::internal", "V8 is running", "--jitless"}, 0},
    {"Chromium Embedded Framework", {"cef_initialize", "libcef"}, 0},
    {"SpiderMonkey", {"js::jit::", "SpiderMonkey"}, 0},
    {"JavaScriptCore", {"JavaScriptCore"}, 0},
    {"asmjit", {"asmjit::", "AsmJit"}, 0},
    {"Xbyak", {"xbyak", "Xbyak"}, 0},
    {"LLVM", {"LLVM ERROR", "llvm::"}, 0},
    {"Mono JIT", {"mono_jit_init", "Mono JIT compiler"}, 0},
    {"CoreCLR JIT", {"clrjit.dll", "coreclr_initialize"}, 0},
    {"Java HotSpot", {"Java HotSpot", "JVM_CreateJavaVM"}, 0},
    {"emulator dynarec", {"dynarec", "Dynarec", "recompiler"}, 0},
    {"function hooking (MinHook, Detours)", {"MH_CreateHook", "DetourAttach", "DetourTransactionBegin"}, 1},
};
const char *lxc_generator(const void *p, size_t n, int *fallback) {
    for (size_t k = 0; p && k < N(GEN); k++)
        for (int j = 0; j < 3 && GEN[k].pat[j]; j++)
            if (memmem(p, n, GEN[k].pat[j], strlen(GEN[k].pat[j]))) { if (fallback) *fallback = GEN[k].fallback; return GEN[k].name; }
    return 0;
}
static struct { uint64_t a, n; const char *how; } code_seen[256];
static int ncode;
static pthread_mutex_t code_mu = PTHREAD_MUTEX_INITIALIZER;
void lxc_code_note(uint64_t a, uint64_t n, const char *how) {
    pthread_mutex_lock(&code_mu);
    int k = 0; for (; k < ncode && !(code_seen[k].a == a && code_seen[k].n == n); k++) ;
    if (k == ncode && ncode < 256) ncode++;
    if (k < 256) { code_seen[k].a = a; code_seen[k].n = n; code_seen[k].how = how; }
    pthread_mutex_unlock(&code_mu);
}
int lxc_code_explain(uint64_t a, const void *lib, size_t lib_len, const char *lib_name, char *out, size_t cap) {
    const char *how = 0;
    pthread_mutex_lock(&code_mu);
    for (int k = 0; k < ncode; k++) if (a - code_seen[k].a < code_seen[k].n) how = code_seen[k].how;
    pthread_mutex_unlock(&code_mu);
    if (!how) return 0;
    const char *g = lxc_generator(lib, lib_len, 0);
    snprintf(out, cap, "%s made machine code while it runs and jumped into it (%s, memory it asked to be executable with %s). "
             "DAISY runs only code it rewrote ahead of time, and this generator has no route yet (docs/CODEGEN.md)",
             lib_name && *lib_name ? lib_name : "the program", g ? g : "a generator DAISY does not name", how);
    return 1;
}

/* ================================================================ selftest (cc -DLXC_SELFTEST lx_common.c) */
#ifdef LXC_SELFTEST
static int fails;
static void arm_(const char *name, int ok) { printf("%s  %s\n", ok ? "ok   " : "FAIL ", name); if (!ok) fails++; }
static volatile int posted_sig, posted_code; static volatile uint64_t posted_value;
static void on_post(int sig, int tid, int code, int id, int ov, uint64_t v) { (void)tid; (void)id; (void)ov; posted_value = v; posted_code = code; posted_sig = sig; }
int main(int argc, char **argv) {
    (void)argc;
    uint32_t nw;
    /* FUTEX_OP(op, oparg, cmp, cmparg) = op << 28 | cmp << 24 | (oparg & 0xfff) << 12 | (cmparg & 0xfff) */
    uint32_t e = 1u << 28 | 2u << 24 | (0xfffu << 12) | 0x001;   /* ADD -1; wake if old < 1 */
    int y = lxc_wake_op(e, 5, &nw);
    arm_("futex WAKE_OP sign-extends oparg: ADD with oparg 0xfff subtracts one (5 -> 4)", nw == 4 && y == 0);
    e = 0u << 28 | 2u << 24 | (3u << 12) | 0xfff;                   /* SET 3; wake if old < -1 */
    y = lxc_wake_op(e, (uint32_t)-5, &nw);
    arm_("futex WAKE_OP sign-extends cmparg: -5 < -1 wakes (a zero-extended 4095 would say the same of 5, so the next arm)", y == 1 && nw == 3);
    y = lxc_wake_op(e, 5, &nw);
    arm_("futex WAKE_OP: 5 < -1 does not wake (negative control: zero extension would wake)", y == 0);
    e = (0x8u | 2u) << 28 | (4u << 12);                             /* OPARG_SHIFT, OR 1 << 4 */
    y = lxc_wake_op(e, 1, &nw);
    arm_("futex WAKE_OP with OPARG_SHIFT ORs in 1 << oparg", nw == 0x11);
    arm_("futex WAKE_OP refuses an unknown operation", lxc_wake_op(6u << 28, 0, &nw) < 0);

    struct termios t; memset(&t, 0, sizeof t);
    t.c_iflag = ICRNL | IXON | IUTF8; t.c_oflag = OPOST | ONLCR; t.c_cflag = CS8 | CREAD | CLOCAL; t.c_lflag = ISIG | ICANON | ECHO | ECHOE | IEXTEN;
    t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0; t.c_cc[VINTR] = 3; t.c_cc[VEOF] = 4; t.c_cc[VSTATUS] = 20; t.c_cc[VWERASE] = _POSIX_VDISABLE;
    cfsetispeed(&t, 115200); cfsetospeed(&t, 115200);
    uint8_t lx[36]; lxc_termios_to_linux(&t, lx);
    arm_("termios to Linux: iflag ICRNL|IXON|IUTF8 = 0442400 octal, oflag OPOST|ONLCR = 5", r32(lx) == (0400 | 02000 | 040000) && r32(lx + 4) == 5);
    arm_("termios to Linux: cflag CS8|CREAD|CLOCAL with B115200 in CBAUD (010002)", r32(lx + 8) == (060 | 0200 | 04000 | 010002));
    arm_("termios to Linux: lflag ISIG|ICANON|ECHO|ECHOE|IEXTEN = 0100033", r32(lx + 12) == (1 | 2 | 010 | 020 | 0100000));
    arm_("termios to Linux: c_cc by Linux index (VINTR 0 = 3, VEOF 4 = 4, VMIN 6 = 1, VTIME 5 = 0), a disabled one is 0", lx[17] == 3 && lx[21] == 4 && lx[23] == 1 && lx[22] == 0 && lx[17 + 14] == 0);
    struct termios b; memset(&b, 0, sizeof b); lxc_termios_from_linux(lx, &b);
    arm_("termios round trip: every flag word, VMIN/VTIME and the speed come back", b.c_iflag == t.c_iflag && b.c_oflag == t.c_oflag &&
         (b.c_cflag & (CSIZE | CREAD | CLOCAL)) == (t.c_cflag & (CSIZE | CREAD | CLOCAL)) && b.c_lflag == t.c_lflag &&
         b.c_cc[VMIN] == 1 && b.c_cc[VTIME] == 0 && b.c_cc[VINTR] == 3 && cfgetospeed(&b) == 115200 && b.c_cc[VWERASE] == _POSIX_VDISABLE);
    uint8_t raw[36]; memcpy(raw, lx, 36); w32(raw + 12, 0); raw[23] = 0; raw[22] = 5;   /* raw mode: no ICANON/ECHO, VMIN 0, VTIME 5 */
    lxc_termios_from_linux(raw, &b);
    arm_("termios from Linux: raw mode clears ICANON and ECHO, VMIN 0 and VTIME 5 land in the Mac's slots", !(b.c_lflag & (ICANON | ECHO)) && b.c_cc[VMIN] == 0 && b.c_cc[VTIME] == 5);
    int h; uint8_t z[36];
    arm_("TCGETS on a file that is not a terminal answers -ENOTTY", lxc_tty_ioctl(open("/dev/null", O_RDONLY), 0x5401, z, &h) == -L_ENOTTY && h);
    lxc_tty_ioctl(0, 0x1234, z, &h);
    arm_("an ioctl that is not a terminal one is left to the caller", !h);

    struct sockaddr_storage ss; socklen_t sl; uint8_t l4[16] = {2, 0, 0x1f, 0x90, 127, 0, 0, 1};
    arm_("sockaddr_in from Linux: family 2 at 16 bits, port and address kept", lxc_sa_in(l4, 16, &ss, &sl) == 0 && ss.ss_family == AF_INET &&
         ((struct sockaddr_in *)&ss)->sin_port == htons(8080) && sl == sizeof(struct sockaddr_in));
    uint8_t l6[28] = {10, 0}; l6[2] = 0; l6[3] = 80; l6[23] = 1;
    arm_("sockaddr_in6 from Linux: family 10 is the Mac's AF_INET6 (30)", lxc_sa_in(l6, 28, &ss, &sl) == 0 && ss.ss_family == AF_INET6 && ((struct sockaddr_in6 *)&ss)->sin6_addr.s6_addr[15] == 1);
    uint8_t lu[110] = {1, 0}; memcpy(lu + 2, "/tmp/x.sock", 12);
    arm_("sockaddr_un from Linux: the path after a 16-bit family", lxc_sa_in(lu, 14, &ss, &sl) == 0 && !strcmp(((struct sockaddr_un *)&ss)->sun_path, "/tmp/x.sock"));
    uint8_t la[8] = {1, 0, 0, 'X', '1'};
    arm_("an abstract AF_UNIX name is refused (connection refused), never taken for a path", lxc_sa_in(la, 5, &ss, &sl) == -L_ECONNREFUSED);
    uint8_t bad[16] = {17, 0};
    arm_("an address family the Mac has no twin for is refused (EAFNOSUPPORT)", lxc_sa_in(bad, 16, &ss, &sl) == -L_EAFNOSUPPORT);
    struct sockaddr_in6 m6; memset(&m6, 0, sizeof m6); m6.sin6_len = sizeof m6; m6.sin6_family = AF_INET6; m6.sin6_port = htons(443);
    uint8_t o6[28]; uint32_t ol = lxc_sa_out((struct sockaddr *)&m6, sizeof m6, o6, 28);
    arm_("sockaddr_in6 to Linux: 28 bytes, family 10", ol == 28 && r16(o6) == 10 && o6[2] == 1 && o6[3] == 0xbb);
    arm_("MSG flags both ways: DONTWAIT 0x40 is the Mac's 0x80, WAITALL 0x100 is 0x40, TRUNC back to 0x20",
         lxc_msg_flags(0x40 | 0x100) == (MSG_DONTWAIT | MSG_WAITALL) && lxc_msg_flags_out(MSG_TRUNC) == 0x20);
    int sv[2];
    arm_("socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK) makes a pair with both flags", lxc_socketpair(1, 1 | 0x80000 | 0x800, 0, sv) == 0 &&
         (fcntl(sv[0], F_GETFD) & FD_CLOEXEC) && (fcntl(sv[1], F_GETFL) & O_NONBLOCK));
    /* a descriptor through SCM_RIGHTS, in Linux's 64-bit cmsghdr (an 8-byte cmsg_len) */
    int pf[2]; (void)!pipe(pf);
    uint8_t ctl[24] = {0}; uint64_t cl = 20; memcpy(ctl, &cl, 8); w32(ctl + 8, 1); w32(ctl + 12, 1); w32(ctl + 16, (uint32_t)pf[1]);
    char byte = 'q'; struct iovec iv = {&byte, 1};
    lxc_msg sm = {0, 0, &iv, 1, ctl, 24, 8, 0};
    int64_t sr = lxc_sendmsg(sv[0], &sm, 0x4000);
    char got = 0; struct iovec ri = {&got, 1}; uint8_t rctl[64] = {0};
    lxc_msg rm = {0, 0, &ri, 1, rctl, 64, 8, 0};
    int64_t rr = lxc_recvmsg(sv[1], &rm, 0x40000000);
    uint64_t rl; memcpy(&rl, rctl, 8); int nfd = (int)r32(rctl + 16);
    arm_("sendmsg/recvmsg carry a descriptor in Linux's SCM_RIGHTS layout (64-bit cmsg_len, level 1), MSG_CMSG_CLOEXEC sets it on the new one",
         sr == 1 && rr == 1 && got == 'q' && rl == 20 && r32(rctl + 8) == 1 && r32(rctl + 12) == 1 && nfd > 2 && nfd != pf[1] && (fcntl(nfd, F_GETFD) & FD_CLOEXEC));
    uint8_t c32[16] = {0}; w32(c32, 16); w32(c32 + 4, 1); w32(c32 + 8, 2);   /* SCM_CREDENTIALS, i386 layout */
    lxc_msg bm = {0, 0, &iv, 1, c32, 16, 4, 0};
    arm_("SCM_CREDENTIALS (no Mac twin) is refused, not sent as something else", lxc_sendmsg(sv[0], &bm, 0) == -L_EINVAL);
    uint8_t tv32[8]; w32(tv32, 2); w32(tv32 + 4, 500000);
    arm_("SO_RCVTIMEO from an i386 timeval (two 32-bit words) is set and read back", lxc_setsockopt(sv[0], 1, 20, tv32, 8, 1) == 0 &&
         ({ uint8_t o[8]; uint32_t n = 8; lxc_getsockopt(sv[0], 1, 20, o, &n, 1) == 0 && r32(o) == 2 && r32(o + 4) == 500000; }));
    uint8_t one[4]; w32(one, 1);
    arm_("SO_REUSEADDR (Linux 2) is the Mac's SO_REUSEADDR (4)", ({ int s = (int)lxc_socket(2, 1, 0); int ok = lxc_setsockopt(s, 1, 2, one, 4, 0) == 0;
         int v = 0; socklen_t n = sizeof v; getsockopt(s, SOL_SOCKET, SO_REUSEADDR, &v, &n); close(s); ok && v; }));
    arm_("an option the layer does not know answers ENOPROTOOPT", lxc_setsockopt(sv[0], 1, 999, one, 4, 0) == -L_ENOPROTOOPT);
    uint8_t cred[12]; uint32_t cn = 12;
    arm_("SO_PEERCRED gives the peer's {pid, uid, gid}", lxc_getsockopt(sv[0], 1, 17, cred, &cn, 0) == 0 && cn == 12 && r32(cred) == (uint32_t)getpid() && r32(cred + 4) == getuid());

    /* exec: a fake app around a scratch folder */
    char d[PATH_MAX]; snprintf(d, sizeof d, "%s/lxc-selftest-%d", getenv("TMPDIR") ? getenv("TMPDIR") : ".", getpid());
    char p[PATH_MAX + 128], self[PATH_MAX + 64], out[PATH_MAX];
    snprintf(p, sizeof p, "mkdir -p '%s/A.app/Contents/MacOS' '%s/A.app/Contents/Resources/root/usr/bin'", d, d); (void)!system(p);
    snprintf(self, sizeof self, "%s/A.app/Contents/MacOS/prog", d);
    FILE *f; snprintf(p, sizeof p, "%s/A.app/Contents/Resources/root/usr/bin/helper", d); f = fopen(p, "w"); fputs("\x7f" "ELF....", f); fclose(f);
    snprintf(p, sizeof p, "%s/A.app/Contents/Resources/root/usr/bin/other", d); f = fopen(p, "w"); fputs("\x7f" "ELF....", f); fclose(f);
    snprintf(p, sizeof p, "%s/A.app/Contents/MacOS/helper", d); f = fopen(p, "w"); fputs("#!/bin/sh\n", f); fclose(f);
    snprintf(p, sizeof p, "%s/A.app/Contents/Resources/lxexec.map", d); f = fopen(p, "w"); fputs("usr/bin/helper\thelper\n", f); fclose(f);
    char want[PATH_MAX + 64]; snprintf(want, sizeof want, "%s/A.app/Contents/MacOS/helper", d);
    arm_("exec: a program of the package converted with this one runs as its converted twin", lxc_exec_target("/usr/bin/helper", self, out, sizeof out) == 0 && !strcmp(out, want));
    snprintf(p, sizeof p, "%s/A.app/Contents/Resources/root/usr/bin/helper", d);
    arm_("exec: the same program named by its path inside the app's copy of the package", lxc_exec_target(p, self, out, sizeof out) == 0 && !strcmp(out, want));
    arm_("exec: a Linux program of the package that was not converted is refused (ENOEXEC), never run", lxc_exec_target("/usr/bin/other", self, out, sizeof out) == -L_ENOEXEC);
    arm_("exec: /bin/sh is the Mac's own shell", lxc_exec_target("/bin/sh", self, out, sizeof out) == 0 && !strcmp(out, "/bin/sh"));
    arm_("exec: xdg-open is the Mac's open", lxc_exec_target("/usr/bin/xdg-open", self, out, sizeof out) == 0 && !strcmp(out, "/usr/bin/open"));
    arm_("exec: a path that does not exist answers ENOENT", lxc_exec_target("/no/such/program", self, out, sizeof out) == -L_ENOENT);
    snprintf(p, sizeof p, "rm -rf '%s'", d); (void)!system(p);

    /* ld.so's reservation for a library it opened, against its own allocations (Blob Wars: libwebpdemux, 28 KB) */
    arm_("map: an 8 KB read-write anonymous map after opening a 28 KB library is ld.so's malloc, not the library's reservation",
         !lxc_is_reservation(0x2000, 0x22, 3, 0x7000));
    arm_("map: a PROT_NONE anonymous map of about the span is the reservation (a 64 KB-aligned library: span + 60 KB)",
         lxc_is_reservation(0x7000 + 0xf000, 0x22, 0, 0x7000) && lxc_is_reservation(0x2f250, 0x822, 0, 0x20000));
    arm_("map: a fixed map, or one far larger than the span, is not the reservation",
         !lxc_is_reservation(0x7000, 0x32, 0, 0x7000) && !lxc_is_reservation(0x7000 + (65ull << 20), 0x22, 0, 0x7000));

    /* the package path map: a path the Mac lacks but the package has is the package's copy */
    {
        char pr[PATH_MAX], pf[PATH_MAX + 64], pb[PATH_MAX + 64];
        snprintf(pr, sizeof pr, "%s/pkgroot", getenv("TMPDIR") ? getenv("TMPDIR") : ".");
        snprintf(pf, sizeof pf, "mkdir -p '%s/usr/share/games/daisytest' '%s/etc' && printf x > '%s/usr/share/games/daisytest/data.pak' && printf y > '%s/etc/hosts'",
                 pr, pr, pr, pr); (void)!system(pf);
        setenv("LX_PKG_ROOT", pr, 1);
        snprintf(pf, sizeof pf, "%s/usr/share/games/daisytest/data.pak", pr);
        const char *m = lxc_pkg_path("/usr/share/games/daisytest/data.pak", "", pb, sizeof pb);
        arm_("paths: a file the Mac lacks and the package has is the package's copy", !strcmp(m, pf));
        arm_("paths: a path the Mac has stays the Mac's (/etc/hosts, though the package has one too)", !strcmp(lxc_pkg_path("/etc/hosts", "", pb, sizeof pb), "/etc/hosts"));
        arm_("paths: a path neither has, and a relative path, are passed as they are",
             !strcmp(lxc_pkg_path("/usr/share/games/daisytest/none", "", pb, sizeof pb), "/usr/share/games/daisytest/none")
             && !strcmp(lxc_pkg_path("usr/share/games/daisytest/data.pak", "", pb, sizeof pb), "usr/share/games/daisytest/data.pak"));
        unsetenv("LX_PKG_ROOT");
        snprintf(pf, sizeof pf, "rm -rf '%s'", pr); (void)!system(pf);
    }

    /* timers */
    lxc_set_post(on_post);
    int id = (int)lxc_timer_create(1, 0, 14, 0, 0xabcdef);
    struct timespec v = {0, 20000000}, iv0 = {0, 0};
    lxc_timer_settime(id, 0, &v, &iv0, 0, 0);
    for (int k = 0; k < 200 && !posted_sig; k++) usleep(2000);
    arm_("timer_create + timer_settime: SIGALRM-numbered 14 posted with SI_TIMER and the program's sigval", posted_sig == 14 && posted_code == -2 && posted_value == 0xabcdef);
    arm_("timer_delete of a timer that does not exist answers EINVAL", lxc_timer_delete(id) == 0 && lxc_timer_delete(id) == -L_EINVAL);
    int tf = (int)lxc_timerfd_create(1, 0x800);
    uint64_t cnt = 0;
    arm_("a nonblocking timerfd with nothing due reads EAGAIN", lxc_timerfd_read(tf, &cnt, 8) == -L_EAGAIN);
    struct timespec tv = {0, 5000000}, ti = {0, 5000000};
    lxc_timerfd_settime(tf, 0, &tv, &ti, 0, 0);
    usleep(40000);
    int64_t rd = lxc_timerfd_read(tf, &cnt, 8);
    arm_("a periodic timerfd reads its expiration count as 8 bytes (several after 40 ms at 5 ms)", rd == 8 && cnt >= 2);
    struct timespec gv, gi; lxc_timerfd_gettime(tf, &gv, &gi);
    arm_("timerfd_gettime gives the interval back", gi.tv_nsec == 5000000);
    lxc_timerfd_close(tf); close(tf);
    arm_("a closed timerfd is no longer one", !lxc_is_timerfd(tf));
    /* run-time code */
    int fb = -1; const char *jit = "....LuaJIT 2.1.1700000000....", *v8 = "xx v8::internal::Isolate xx";
    arm_("the generator table names LuaJIT (it falls back to its interpreter) and V8 (it does not)",
         !strcmp(lxc_generator(jit, strlen(jit), &fb), "LuaJIT") && fb == 1 && !strcmp(lxc_generator(v8, strlen(v8), &fb), "V8 (Chromium, Node.js)") && fb == 0);
    arm_("bytes that name no generator name none (negative control)", lxc_generator("plain library", 13, &fb) == 0);
    lxc_code_note(0x7000000000ull, 0x10000, "mprotect PROT_EXEC");
    char why[400];
    arm_("a jump into memory the program made executable is explained: the library, its generator, how it asked",
         lxc_code_explain(0x7000000100ull, v8, strlen(v8), "libnode.so.72", why, sizeof why) && strstr(why, "libnode.so.72") && strstr(why, "V8") && strstr(why, "mprotect PROT_EXEC"));
    arm_("a jump anywhere else is not taken for run-time code (negative control)", !lxc_code_explain(0x7000010000ull, v8, strlen(v8), "x", why, sizeof why));
    {   /* eventfd: a counter that reads back what was written, EAGAIN at zero, readable only above zero */
        int64_t e = lxc_eventfd_create(0, 0x800); uint64_t v = 0, two = 2, three = 3;
        int64_t r0 = lxc_eventfd_read((int)e, &v, 8);
        lxc_eventfd_write((int)e, &two, 8); lxc_eventfd_write((int)e, &three, 8);
        struct pollfd pf = {(int)e, POLLIN, 0}; int p1 = poll(&pf, 1, 0);
        int64_t r1 = lxc_eventfd_read((int)e, &v, 8); pf.revents = 0; int p2 = poll(&pf, 1, 0);
        arm_("eventfd: EAGAIN at zero, writes of 2 and 3 poll readable and read back as 5, then it no longer polls readable",
             e >= 0 && r0 == -L_EAGAIN && p1 == 1 && r1 == 8 && v == 5 && p2 == 0);
        lxc_eventfd_close((int)e); close((int)e);
        int64_t s = lxc_eventfd_create(2, 0x800 | 1); uint64_t a1 = 0, a2 = 0, a3 = 0;
        lxc_eventfd_read((int)s, &a1, 8); lxc_eventfd_read((int)s, &a2, 8);
        arm_("eventfd EFD_SEMAPHORE: a count of 2 reads as 1, 1, then EAGAIN", a1 == 1 && a2 == 1 && lxc_eventfd_read((int)s, &a3, 8) == -L_EAGAIN);
        lxc_eventfd_close((int)s); close((int)s);
    }
    {   /* the XCB reply ring */
        unsigned *a = lxc_reply_new(8); a[0] = 0xabc; lxc_reply_keep(5, a);
        unsigned *g = lxc_reply_take(5, (void *(*)(uint64_t))malloc);
        arm_("an X reply is handed over as a copy in the program's memory (32 bytes at least) and the host buffer is freed",
             g && g[0] == 0xabc && lxc_reply_live() == 0 && !lxc_reply_take(5, (void *(*)(uint64_t))malloc));
        free(g);
        for (unsigned k = 0; k < 10 * LXC_REPLY_RING; k++) lxc_reply_keep(1000 + k, lxc_reply_new(64));
        arm_("ten rings' worth of replies never asked for hold at most one ring of buffers: a reused slot frees what it held", lxc_reply_live() == LXC_REPLY_RING);
        arm_("an overwritten cookie answers nothing (its reply was freed, not handed out)", !lxc_reply_take(1000, (void *(*)(uint64_t))malloc));
        lxc_reply_drop(1000 + 10 * LXC_REPLY_RING - 1);
        arm_("xcb_discard_reply frees the reply at once", lxc_reply_live() == LXC_REPLY_RING - 1);
    }
    (void)argv;
    printf("%s: %d failed\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
#endif

/* DAISY_LX_ALIVE=<seconds> (the regression run sets it, tests/regress13/sidecars.list): after that long, one line on
   stderr says the program is still running and how many windows it has on screen ("lx: ALIVE after 15 s, 1 window on
   screen"), so a run can tell a game that opened its window from one that sat without one. Off unless set. The
   window list is read through CoreGraphics and CoreFoundation opened at run time (nothing more is linked); owner and layer need no
   permission. */
#include <dlfcn.h>
#include <stdint.h>
#include <CoreFoundation/CoreFoundation.h>
static void *lx_alive_th(void *a) {
    int s = (int)(intptr_t)a; sleep((unsigned)s); int n = -1;
    void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_LAZY), *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY);
    CFArrayRef (*list)(uint32_t, uint32_t) = cg ? (CFArrayRef (*)(uint32_t, uint32_t))dlsym(cg, "CGWindowListCopyWindowInfo") : 0;
    CFStringRef *kpid = cg ? (CFStringRef *)dlsym(cg, "kCGWindowOwnerPID") : 0, *klayer = cg ? (CFStringRef *)dlsym(cg, "kCGWindowLayer") : 0;
    CFIndex (*count)(CFArrayRef) = cf ? (CFIndex (*)(CFArrayRef))dlsym(cf, "CFArrayGetCount") : 0;
    const void *(*at)(CFArrayRef, CFIndex) = cf ? (const void *(*)(CFArrayRef, CFIndex))dlsym(cf, "CFArrayGetValueAtIndex") : 0;
    const void *(*get)(CFDictionaryRef, const void *) = cf ? (const void *(*)(CFDictionaryRef, const void *))dlsym(cf, "CFDictionaryGetValue") : 0;
    Boolean (*num)(CFNumberRef, CFNumberType, void *) = cf ? (Boolean (*)(CFNumberRef, CFNumberType, void *))dlsym(cf, "CFNumberGetValue") : 0;
    void (*rel)(CFTypeRef) = cf ? (void (*)(CFTypeRef))dlsym(cf, "CFRelease") : 0;
    if (list && kpid && klayer && count && at && get && num && rel) {
        CFArrayRef l = list(1 | 16, 0);   /* kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID */
        if (l) { n = 0; int me = (int)getpid();
            for (CFIndex i = 0; i < count(l); i++) { CFDictionaryRef d = (CFDictionaryRef)at(l, i); int pid = 0, layer = 1;
                CFNumberRef p = (CFNumberRef)get(d, *kpid), y = (CFNumberRef)get(d, *klayer);
                if (p) num(p, kCFNumberIntType, &pid); if (y) num(y, kCFNumberIntType, &layer);
                if (pid == me && layer == 0) n++; }   /* layer 0: a normal window (the menu bar and status items are other layers) */
            rel(l); } }
    if (n < 0) fprintf(stderr, "lx: ALIVE after %d s, windows on screen unknown (no window list)\n", s);
    else fprintf(stderr, "lx: ALIVE after %d s, %d window%s on screen\n", s, n, n == 1 ? "" : "s");
    fflush(stderr); return 0; }
__attribute__((constructor)) static void lx_alive(void) {
    const char *e = getenv("DAISY_LX_ALIVE"); int s = e ? atoi(e) : 0; if (s <= 0 || s > 3600) return;
    pthread_t t; if (!pthread_create(&t, 0, lx_alive_th, (void *)(intptr_t)s)) pthread_detach(t); }
