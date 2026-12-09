/* What the three Linux layers share (x86-64 linux/lx_sys.c, arm64 linux/la_rt.c through lx_sys.c, i386
   linux/lx32_sys.c): the parts of a system call that do not depend on the guest's register width or memory model.
   Every function here takes host pointers and plain values; the caller has already turned guest addresses into host
   ones and picked the guest's own structure layout where the layouts differ (a 32-bit msghdr, a 32-bit timeval).
   Results are Linux's: a value, or a negative Linux errno. linux/lx_common.c; its selftest: cc -DLXC_SELFTEST. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <termios.h>
#include <time.h>

int lxc_errno(int mac_errno);

/* ---------------------------------------------------------------- futex */
/* ns: the timeout in nanoseconds, -1 for none; relative for FUTEX_WAIT, absolute for FUTEX_WAIT_BITSET (CLOCK_REALTIME
   with FUTEX_CLOCK_REALTIME, else Linux's CLOCK_MONOTONIC: the Mac's CLOCK_UPTIME_RAW, as every layer maps it). ua2/val2/val3: REQUEUE, CMP_REQUEUE and WAKE_OP */
int64_t lxc_futex(uint32_t *ua, int op, uint32_t val, int64_t ns, uint32_t *ua2, uint32_t val2, uint32_t val3);
extern uint32_t (*lxc_gettid)(void);   /* the calling thread's Linux tid (PI futexes): each layer sets it */
/* FUTEX_WAKE_OP's encoded operation applied to old: *nw is the new word, the result says whether to wake uaddr2.
   oparg and cmparg are 12-bit signed fields (the kernel sign-extends them) */
int lxc_wake_op(uint32_t encoded, uint32_t old, uint32_t *nw);

/* ---------------------------------------------------------------- terminals */
/* struct termios as the Linux kernel has it (TCGETS/TCSETS; the same on x86-64, arm64 and i386): four 32-bit flag
   words, c_line, c_cc[19] - 36 bytes. Every flag, the speed in CBAUD, and every control character are converted */
#define LXC_TERMIOS_SIZE 36
void lxc_termios_to_linux(const struct termios *t, uint8_t out[LXC_TERMIOS_SIZE]);
void lxc_termios_from_linux(const uint8_t in[LXC_TERMIOS_SIZE], struct termios *t);
/* the terminal ioctls (TCGETS, TCSETS/W/F, TCSBRK, TCFLSH, TCXONC, TIOCGWINSZ, TIOCSWINSZ, TIOCGPGRP, TIOCSPGRP,
   TIOCSCTTY, TIOCNOTTY, TIOCOUTQ, FIONREAD, FIONBIO, TIOCINQ): *handled 0 when req is not one of them */
int64_t lxc_tty_ioctl(int fd, uint32_t req, void *arg, int *handled);

/* ---------------------------------------------------------------- sockets */
/* Linux's sockaddr (a 16-bit family) <-> the Mac's (length, 8-bit family): AF_UNIX (108-byte path, abstract names
   refused), AF_INET, AF_INET6 */
int lxc_sa_in(const void *lsa, uint32_t llen, struct sockaddr_storage *ss, socklen_t *len);
uint32_t lxc_sa_out(const struct sockaddr *sa, socklen_t len, void *lsa, uint32_t cap);
int lxc_msg_flags(int lflags);                  /* MSG_* Linux -> Mac (MSG_NOSIGNAL: SO_NOSIGPIPE, set on the socket) */
int lxc_msg_flags_out(int mflags);              /* Mac -> Linux (recvmsg's msg_flags) */
int64_t lxc_socket(int dom, int type, int proto);
int64_t lxc_socketpair(int dom, int type, int proto, int sv[2]);
int64_t lxc_bind(int fd, const void *lsa, uint32_t len);
int64_t lxc_connect(int fd, const void *lsa, uint32_t len);
int64_t lxc_listen(int fd, int backlog);
/* lenp: the program's socklen_t, read and written */
int64_t lxc_accept4(int fd, void *lsa, uint32_t *lenp, int lflags);
int64_t lxc_getname(int fd, int peer, void *lsa, uint32_t *lenp);
int64_t lxc_sendto(int fd, const void *buf, size_t n, int lflags, const void *lsa, uint32_t alen);
int64_t lxc_recvfrom(int fd, void *buf, size_t n, int lflags, void *lsa, uint32_t *lenp);
int64_t lxc_shutdown(int fd, int how);
/* a message: the caller converted the iovecs; ctl is the program's control buffer, whose cmsghdr carries a cmsg_len of
   cmsg_w bytes (8 on 64-bit Linux, 4 on i386) and aligns to cmsg_w */
typedef struct { void *name; uint32_t namelen; struct iovec *iov; int iovlen; uint8_t *ctl; uint32_t ctllen; int cmsg_w; int flags; } lxc_msg;
int64_t lxc_sendmsg(int fd, lxc_msg *m, int lflags);
int64_t lxc_recvmsg(int fd, lxc_msg *m, int lflags);
/* tv32: SO_RCVTIMEO/SO_SNDTIMEO carry the i386 timeval (two 32-bit words) */
int64_t lxc_setsockopt(int fd, int level, int opt, const void *val, uint32_t len, int tv32);
int64_t lxc_getsockopt(int fd, int level, int opt, void *val, uint32_t *lenp, int tv32);

/* ---------------------------------------------------------------- running another program */
/* execve from a converted program. The target is, in order: a program of the same package converted with this one
   (Contents/Resources/lxexec.map, written by app/convert.sh: "<path in the package>\t<file in Contents/MacOS>"); a
   Linux program that was not converted - refused with ENOEXEC and named, never run as Linux code; the Mac's own
   program at that path (/bin/sh, /usr/bin/env, ...) or its Mac twin (xdg-open: open). self: the running Mac program's
   path (Contents/MacOS/<name>). On success it does not return. */
int64_t lxc_execve(const char *path, char *const argv[], char *const envp[], const char *self);
/* the decision alone: the Mac file to run in out, or a negative Linux errno */
int lxc_exec_target(const char *path, const char *self, char *out, size_t n);
const char *lxc_pkg_path(const char *p, const char *self, char *buf, size_t n);
/* X replies made when the request is (linux/lx_x11.c's XCB), kept by cookie in a ring of LXC_REPLY_RING host buffers
   until the program asks: take copies one into memory from alloc (the program's malloc: it frees the reply itself) and
   frees the host buffer; a reply never asked for is freed when its slot is reused, or by drop (xcb_discard_reply) */
#define LXC_REPLY_RING 1024   /* replies outstanding at once (Qt interns ~120 atoms before it collects) */
void *lxc_reply_new(size_t n);                                /* zeroed, n bytes (32 at least) */
void lxc_reply_keep(unsigned cookie, void *r);
void *lxc_reply_take(unsigned cookie, void *(*alloc)(uint64_t));   /* 0: no reply under that cookie */
void lxc_reply_drop(unsigned cookie);
int lxc_reply_live(void);                                     /* host buffers held (the selftest's count) */
int lxc_is_reservation(uint64_t len, uint64_t flags, uint64_t prot, uint64_t span);   /* ld.so's reservation for the library it opened */   /* a package path the Mac lacks -> the app's copy */

/* ---------------------------------------------------------------- timers */
/* how a layer marks a signal for the program: tid 0 = the process; code SI_TIMER (-2) with the timer's id, overrun
   and value (si_value) */
typedef void (*lxc_post_fn)(int sig, int tid, int code, int timerid, int overrun, uint64_t value);
void lxc_set_post(lxc_post_fn f);
/* notify: SIGEV_SIGNAL 0, SIGEV_NONE 1, SIGEV_THREAD_ID 4 (glibc's SIGEV_THREAD is built on it) */
int64_t lxc_timer_create(int clock, int notify, int sig, int tid, uint64_t value);
int64_t lxc_timer_settime(int id, int flags, const struct timespec *val, const struct timespec *ival, struct timespec *oval, struct timespec *oival);
int64_t lxc_timer_gettime(int id, struct timespec *val, struct timespec *ival);
int64_t lxc_timer_getoverrun(int id);
int64_t lxc_timer_delete(int id);
/* timerfd: a descriptor that reads as an 8-byte expiration count and polls readable when one is due */
int64_t lxc_timerfd_create(int clock, int lflags);
int lxc_is_timerfd(int fd);
int64_t lxc_timerfd_settime(int fd, int flags, const struct timespec *val, const struct timespec *ival, struct timespec *oval, struct timespec *oival);
int64_t lxc_timerfd_gettime(int fd, struct timespec *val, struct timespec *ival);
int64_t lxc_timerfd_read(int fd, void *buf, size_t n);
void lxc_timerfd_close(int fd);
/* eventfd: an 8-byte counter. Writes add to it, a read takes it (EFD_SEMAPHORE: one) and blocks or EAGAINs at zero;
   it polls readable while above zero: a pipe holds one byte then (GLib's GWakeup waits on it with poll) */
int64_t lxc_eventfd_create(uint64_t initval, int lflags);
int lxc_is_eventfd(int fd);
int64_t lxc_eventfd_read(int fd, void *buf, size_t n);
int64_t lxc_eventfd_write(int fd, const void *buf, size_t n);
void lxc_eventfd_close(int fd);
/* epoll on kqueue: interests by descriptor; collect takes at most max events (each merged per descriptor) and gives
   each one's events and the program's data; the layer writes its own struct epoll_event. forget: on close */
int64_t lxc_epoll_ctl(int ep, int op, int fd, uint32_t ev, uint64_t data);
int64_t lxc_epoll_collect(int ep, int max, const struct timespec *ts, uint32_t *evs, uint64_t *data);
void lxc_epoll_forget(int fd);
struct rusage;
void lxc_put_rusage64(void *out, const struct rusage *ru);   /* 64-bit Linux struct rusage (ru_maxrss in KB) */

/* ---------------------------------------------------------------- run-time code (docs/CODEGEN.md, tools/codegen.py) */
/* memory the program asked to be executable outside its libraries (mmap/mprotect with PROT_EXEC): noted here (the
   layers never make it executable), and named when the program jumps into it: the generator, read from the bytes of
   the library that jumped there */
void lxc_code_note(uint64_t a, uint64_t n, const char *how);
/* 1 when a is in noted memory: out says what made it and which generator (lib: the jumping library's bytes) */
int lxc_code_explain(uint64_t a, const void *lib, size_t lib_len, const char *lib_name, char *out, size_t cap);
/* the generator a library's bytes name (tools/codegen.py GENERATORS), or 0; *fallback: it has an interpreter */
const char *lxc_generator(const void *p, size_t n, int *fallback);
