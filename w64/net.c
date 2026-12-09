/* Winsock on the Mac's own sockets. A socket handle is the descriptor + 0x100, as for files. */
#include "w64.h"
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/uio.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/un.h>
#include <netdb.h>
#include <poll.h>
#include <fcntl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <pthread.h>
void *w64_native_fn(const char *, const char *); int w64_wide(const uint16_t *, char *, int);
static __thread int g_e;
/* W64_NTRACE=1: every Winsock failure on stderr (the program's log), with the Mac errno and the caller */
static int mape_(int e);
static int mape(int e) { static int on = -1; if (on < 0) on = getenv("W64_NTRACE") != 0;
    if (on) { fprintf(stderr, "w64: winsock error: errno %d (%s) from %p\n", e, strerror(e), __builtin_return_address(0)); fflush(stderr); }
    return mape_(e); }
static int mape_(int e) { static const int t[][2] = {{EWOULDBLOCK, 10035}, {EINPROGRESS, 10035}, {EINTR, 10004}, {EBADF, 10038}, {EACCES, 10013}, {EFAULT, 10014}, {EINVAL, 10022}, {EMFILE, 10024}, {EALREADY, 10037}, {ENOTSOCK, 10038}, {EDESTADDRREQ, 10039}, {EMSGSIZE, 10040}, {EPROTOTYPE, 10041}, {ENOPROTOOPT, 10042}, {EPROTONOSUPPORT, 10043}, {EOPNOTSUPP, 10045}, {EAFNOSUPPORT, 10047}, {EADDRINUSE, 10048}, {EADDRNOTAVAIL, 10049}, {ENETDOWN, 10050}, {ENETUNREACH, 10051}, {ECONNABORTED, 10053}, {ECONNRESET, 10054}, {EPIPE, 10054}, {ENOBUFS, 10055}, {EISCONN, 10056}, {ENOTCONN, 10057}, {ETIMEDOUT, 10060}, {ECONNREFUSED, 10061}, {EHOSTUNREACH, 10065}}; for (unsigned i = 0; i < sizeof t / sizeof *t; i++) if (t[i][0] == e) return t[i][1]; return 10022; }
static int rc(int r) { if (r < 0) g_e = mape(errno); return r; }
/* W64_NTRACE=2: also every successful call of the socket-pair path (curl's resolver wake-up: socket, bind, listen,
   connect, accept, send, recv, ioctlsocket, close) with its result and the first bytes moved, so a run shows whether
   the pair completed and with what data, or where it stopped */
static int nt2(void) { static int v = -1; if (v < 0) { const char *e = getenv("W64_NTRACE"); v = e ? atoi(e) : 0; } return v >= 2; }
static void nt_bytes(const char *what, uint64_t s, const void *p, int r) {
    if (!nt2()) return; char h[3 * 16 + 1] = {0}; for (int i = 0; i < r && i < 16; i++) snprintf(h + 3 * i, 4, "%02x ", ((const uint8_t *)p)[i]);
    fprintf(stderr, "w64: %s(%#llx) = %d [%s]\n", what, (unsigned long long)s, r, h); fflush(stderr); }
#define NT(...) do { if (nt2()) { fprintf(stderr, "w64: " __VA_ARGS__); fflush(stderr); } } while (0)
#define FD(s) ((int)(s) - 0x100)
static int toM(const uint8_t *w, int n, struct sockaddr_storage *o) { memset(o, 0, sizeof *o); if (!w || n < 2 || n > 128) return 0; uint16_t f; memcpy(&f, w, 2); memcpy((uint8_t *)o + 2, w + 2, n - 2); o->ss_family = f == 23 ? AF_INET6 : f; int l = f == 23 ? 28 : f == AF_UNIX ? (n < (int)sizeof(struct sockaddr_un) ? n : (int)sizeof(struct sockaddr_un)) : 16; o->ss_len = l; return l; }
static void toW(const struct sockaddr_storage *m, socklen_t l, uint8_t *w, int *n) { if (!w || !n) return; uint16_t f = m->ss_family == AF_INET6 ? 23 : m->ss_family; int k = l; if (k > *n) k = *n; if (k > 2) memcpy(w + 2, (uint8_t *)m + 2, k - 2); if (k >= 2) memcpy(w, &f, 2); *n = l; }
/* events on sockets: one watcher looks at every socket a program asked about */
#define NS 1024   /* sockets a program may watch with WSAEventSelect/WSAAsyncSelect at once; one more is WSAENOBUFS */
static struct { int fd; uint64_t ev; uint32_t want, armed, got; int conn, lis; uint64_t hw; uint32_t msg; } g_s[NS]; static pthread_mutex_t g_m = PTHREAD_MUTEX_INITIALIZER;
static int slot(int fd, int mk) { int f = -1; for (int i = 0; i < NS; i++) { if (g_s[i].fd == fd + 1) return i; if (!g_s[i].fd && f < 0) f = i; } if (mk && f >= 0) { memset(&g_s[f], 0, sizeof g_s[f]); g_s[f].fd = fd + 1; return f; } return -1; }
static void *watch(void *x) { w64_thread_attach(); WINAPI64 int (*set)(uint64_t) = w64_native_fn("KERNEL32.dll", "SetEvent");
    WINAPI64 int (*post)(uint64_t, uint32_t, uint64_t, int64_t) = w64_native_fn("user32.dll", "PostMessageW");
    struct { uint64_t hw, s; uint32_t msg; int64_t lp; } pq[64]; int np = 0;
    for (;;) { struct pollfd p[NS]; int ix[NS], n = 0; pthread_mutex_lock(&g_m); for (int i = 0; i < NS; i++) if (g_s[i].fd && (g_s[i].ev || g_s[i].hw) && g_s[i].armed) { p[n].fd = g_s[i].fd - 1; p[n].events = (g_s[i].armed & 0x29 ? POLLIN : 0) | (g_s[i].armed & 0x12 ? POLLOUT : 0); p[n].revents = 0; ix[n++] = i; } pthread_mutex_unlock(&g_m);
        if (!n) { usleep(2000); continue; } poll(p, n, 10);
        pthread_mutex_lock(&g_m); for (int k = 0; k < n; k++) { int i = ix[k]; if (g_s[i].fd != p[k].fd + 1) continue; uint32_t g = 0; if (p[k].revents & (POLLIN | POLLHUP)) g |= 0x29; if (p[k].revents & POLLOUT) g |= g_s[i].conn ? 0x12 : 2; if (p[k].revents & (POLLERR | POLLHUP)) g |= g_s[i].conn ? 0x10 : 0x20;
            if (g & 0x20 && !(p[k].revents & (POLLHUP | POLLERR))) { char c; if (g_s[i].lis || recv(p[k].fd, &c, 1, MSG_PEEK | MSG_DONTWAIT) != 0) g &= ~0x20; } if (!g_s[i].lis) g &= ~8; else g &= ~1; g &= g_s[i].armed; if (g) { g_s[i].got |= g; g_s[i].armed &= ~g; if (g & 0x10) g_s[i].conn = 0;
                if (g_s[i].hw && np < 64) { int x = 0; socklen_t xl = 4; if (g & 0x30) getsockopt(p[k].fd, SOL_SOCKET, SO_ERROR, &x, &xl);
                    for (uint32_t b = 1; b <= 0x20; b <<= 1) if (g & b && np < 64) { pq[np].hw = g_s[i].hw; pq[np].msg = g_s[i].msg; pq[np].s = (uint64_t)p[k].fd + 0x100; pq[np++].lp = b | (b & 0x30 && x ? (uint32_t)mape(x) << 16 : 0); } }
                else if (g_s[i].ev) { NT("event for socket %#x: %#x, signalled\n", p[k].fd + 0x100, g); set(g_s[i].ev); } } } pthread_mutex_unlock(&g_m);
        /* WSAAsyncSelect: one message per event, posted outside the lock (the window's thread may be in a socket call) */
        for (int q = 0; q < np; q++) post(pq[q].hw, pq[q].msg, pq[q].s, pq[q].lp); np = 0; }
    return 0; }
/* Windows finishes a loopback TCP connection, and delivers loopback data, before connect and send return. curl 7.80
   (Unity 2021.3's engine) relies on both for the wake-up pair of its resolver thread: it accepts on a non-blocking
   listener right after connect and reads its check bytes at once, and a miss is reported as "getaddrinfo() thread
   failed to start". The Mac completes both a moment later (measured: an immediate accept fails 178 times in 200, an
   immediate read 499 in 500). Sockets of this program connected over loopback are kept here, so a non-blocking accept
   or read that would fail while the other end, in this same program, is still in flight waits for it, bounded at
   one second. Nothing waits when the other end is another program or nothing is on its way. */
typedef struct { int fd; struct sockaddr_storage me, peer; } lpair;
static lpair g_lb[64];
static int isloop(const struct sockaddr_storage *a) { if (a->ss_family == AF_INET) return ntohl(((const struct sockaddr_in *)a)->sin_addr.s_addr) >> 24 == 127;
    if (a->ss_family == AF_INET6) { const struct in6_addr *i = &((const struct sockaddr_in6 *)a)->sin6_addr; return IN6_IS_ADDR_LOOPBACK(i) || (IN6_IS_ADDR_V4MAPPED(i) && i->s6_addr[12] == 127); } return 0; }
/* same address; w = a may be the wildcard address (a listener bound to any) */
static int same(const struct sockaddr_storage *a, const struct sockaddr_storage *b, int w) { if (a->ss_family != b->ss_family) return 0;
    if (a->ss_family == AF_INET) { const struct sockaddr_in *x = (const void *)a, *y = (const void *)b; return x->sin_port == y->sin_port && (x->sin_addr.s_addr == y->sin_addr.s_addr || (w && !x->sin_addr.s_addr)); }
    if (a->ss_family == AF_INET6) { const struct sockaddr_in6 *x = (const void *)a, *y = (const void *)b; return x->sin6_port == y->sin6_port && (!memcmp(&x->sin6_addr, &y->sin6_addr, 16) || (w && IN6_IS_ADDR_UNSPECIFIED(&x->sin6_addr))); }
    return 0; }
static void lb_add(int fd) { struct sockaddr_storage me, peer; socklen_t l1 = sizeof me, l2 = sizeof peer;
    if (getsockname(fd, (void *)&me, &l1) || getpeername(fd, (void *)&peer, &l2) || !isloop(&peer)) return;
    /* the socket's own slot first (a number reused after a close that did not pass closesocket keeps no stale twin
       that lb_far would match first), else the first free one */
    pthread_mutex_lock(&g_m); int k = -1; for (int i = 0; i < 64; i++) if (g_lb[i].fd == fd + 1) { k = i; break; }
    if (k < 0) for (int i = 0; i < 64; i++) if (!g_lb[i].fd) { k = i; break; }
    if (k >= 0) { g_lb[k].fd = fd + 1; g_lb[k].me = me; g_lb[k].peer = peer; } pthread_mutex_unlock(&g_m); }
static void lb_del(int fd) { pthread_mutex_lock(&g_m); for (int i = 0; i < 64; i++) if (g_lb[i].fd == fd + 1) g_lb[i].fd = 0; pthread_mutex_unlock(&g_m); }
/* the far end of entry i, when it is a socket of this program; -1 when not */
static int lb_far(int i) { for (int j = 0; j < 64; j++) if (j != i && g_lb[j].fd && same(&g_lb[j].me, &g_lb[i].peer, 0) && same(&g_lb[j].peer, &g_lb[i].me, 0)) return j; return -1; }
/* 1: fd's other end is a socket of this program with bytes it has sent and the network has not yet handed over */
static int lb_inflight_read(int fd) { int r = 0; pthread_mutex_lock(&g_m); for (int i = 0; i < 64; i++) if (g_lb[i].fd == fd + 1) { int j = lb_far(i); if (j >= 0) { int n = 0; socklen_t k = sizeof n; if (!getsockopt(g_lb[j].fd - 1, SOL_SOCKET, SO_NWRITE, &n, &k) && n > 0) r = 1; } break; }
    pthread_mutex_unlock(&g_m); return r; }
/* 1: a socket of this program connected to the listener and its accepted end does not exist yet */
static int lb_inflight_accept(int fd) { struct sockaddr_storage la; socklen_t l = sizeof la; if (getsockname(fd, (void *)&la, &l)) return 0; int r = 0;
    pthread_mutex_lock(&g_m); for (int i = 0; i < 64 && !r; i++) if (g_lb[i].fd && same(&la, &g_lb[i].peer, 1) && lb_far(i) < 0) r = 1; pthread_mutex_unlock(&g_m); return r; }
static void lb_wait(int fd) { struct pollfd p = {fd, POLLIN, 0}; int r; do r = poll(&p, 1, 1000); while (r < 0 && errno == EINTR); }
/* an accepted socket has its listener's WSAEventSelect or WSAAsyncSelect events (same event or window and message),
   as on Windows, and is non-blocking like it: a server selecting FD_READ on the listener got no events for its
   connections */
static void inherit(int lfd, int fd) { pthread_mutex_lock(&g_m); int i = slot(lfd, 0); if (i >= 0 && (g_s[i].ev || g_s[i].hw)) { int j = slot(fd, 1);
        if (j >= 0) { g_s[j].ev = g_s[i].ev; g_s[j].hw = g_s[i].hw; g_s[j].msg = g_s[i].msg; g_s[j].want = g_s[i].want; g_s[j].armed = g_s[i].want & ~0x18u; g_s[j].got = 0; g_s[j].conn = 0; g_s[j].lis = 0; }
        pthread_mutex_unlock(&g_m); int f = fcntl(fd, F_GETFL); fcntl(fd, F_SETFL, f | O_NONBLOCK); return; } pthread_mutex_unlock(&g_m); }
static void rearm(int fd, uint32_t b) { pthread_mutex_lock(&g_m); int i = slot(fd, 0); if (i >= 0) g_s[i].armed |= b & g_s[i].want; pthread_mutex_unlock(&g_m); }
#define WS(n, r, ...) W64(wsock32, n, r, __VA_ARGS__)
static void *ext_fn(const void *guid, uint32_t len);   /* the extension functions WSAIoctl hands out (end of file) */
WS(WSAStartup, uint32_t, uint16_t v, uint8_t *d) { memset(d, 0, 408); memcpy(d, &v, 2); memcpy(d + 2, &v, 2); return 0; }
WS(WSACleanup, int, void) { return 0; }
WS(WSAGetLastError, int, void) { return g_e; }
WS(WSASetLastError, void, int e) { g_e = e; }
WS(WSACancelBlockingCall, int, void) { return 0; }
/* an app built for single player only (its anti-cheat is left out) reaches nothing but this machine */
__attribute__((weak)) int w64_offline;
static int away(const uint8_t *a) { if (!w64_offline || !a) return 0; uint16_t f = *(const uint16_t *)a; if (f == 2) return a[4] != 127; if (f == 23) { static const uint8_t l[16] = {[15] = 1}; return memcmp(a + 8, l, 16) != 0; } return 1; }
WS(socket, uint64_t, int a, int t, int p) { int s = socket(a == 23 ? AF_INET6 : a, t, p); if (s < 0) { g_e = mape(errno); return ~0ull; } int one = 1; setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, 4); NT("socket(%d, %d, %d) = %#x\n", a, t, p, s + 0x100); return s + 0x100; }
WS(WSASocketW, uint64_t, int a, int t, int p, void *i, uint32_t g, uint32_t f) { return w_wsock32_socket(a, t, p); }
WS(WSASocketA, uint64_t, int a, int t, int p, void *i, uint32_t g, uint32_t f) { return w_wsock32_socket(a, t, p); }
void w64_iocp_forget(uint64_t h); int w64_net_cancel(uint64_t h, void *ov);
WS(closesocket, int, uint64_t s) { w64_net_cancel(s, 0); w64_iocp_forget(s); lb_del(FD(s)); pthread_mutex_lock(&g_m); int i = slot(FD(s), 0); if (i >= 0) g_s[i].fd = 0; pthread_mutex_unlock(&g_m); return rc(close(FD(s))); }
WS(bind, int, uint64_t s, const uint8_t *a, int n) { struct sockaddr_storage m; int l = toM(a, n, &m); return rc(bind(FD(s), (void *)&m, l)); }
WS(connect, int, uint64_t s, const uint8_t *a, int n) { if (away(a)) { g_e = 10050; return -1; } struct sockaddr_storage m; int l = toM(a, n, &m); int r = connect(FD(s), (void *)&m, l); if (!r) lb_add(FD(s)); NT("connect(%#llx) = %d\n", (unsigned long long)s, r); if (r < 0) { g_e = mape(errno); pthread_mutex_lock(&g_m); int i = slot(FD(s), 1); if (i >= 0) { g_s[i].conn = 1; g_s[i].armed |= g_s[i].want & 0x10; } pthread_mutex_unlock(&g_m); } return r; }
WS(listen, int, uint64_t s, int n) { pthread_mutex_lock(&g_m); int i = slot(FD(s), 1); if (i >= 0) g_s[i].lis = 1; pthread_mutex_unlock(&g_m); return rc(listen(FD(s), n)); }
WS(accept, uint64_t, uint64_t s, uint8_t *a, int *n) { struct sockaddr_storage m; socklen_t l = sizeof m; int r = accept(FD(s), (void *)&m, &l); int e = errno; if (r < 0 && e == EWOULDBLOCK && lb_inflight_accept(FD(s))) { lb_wait(FD(s)); l = sizeof m; r = accept(FD(s), (void *)&m, &l); e = errno; } rearm(FD(s), 8); if (r < 0) { g_e = mape(e); return ~0ull; } lb_add(r); int one = 1; setsockopt(r, SOL_SOCKET, SO_NOSIGPIPE, &one, 4); toW(&m, l, a, n); inherit(FD(s), r); NT("accept(%#llx) = %#x\n", (unsigned long long)s, r + 0x100); return r + 0x100; }
static int fl(int f) { return f & 7 & 0xf; }   /* OOB, PEEK, DONTROUTE have the same values */
WS(send, int, uint64_t s, const void *p, int n, int f) { int r = rc((int)send(FD(s), p, n, fl(f))); if (r < 0) rearm(FD(s), 2); nt_bytes("send", s, p, r); return r; }
/* receiving into one or more buffers (recvmsg): a datagram larger than them is WSAEMSGSIZE with the buffers filled,
   as on Windows (the Mac drops the rest and says nothing); WSARecv used only its first buffer */
typedef struct { uint32_t len; void *p; } wbuf;
static int dgram(int fd) { int ty = 0; socklen_t l = 4; return !getsockopt(fd, SOL_SOCKET, SO_TYPE, &ty, &l) && ty == SOCK_DGRAM; }
static int rcv(uint64_t s, wbuf *b, uint32_t n, uint32_t *f, uint8_t *a, int *an, int dontwait) {
    struct iovec iv[64]; if (n > 64) n = 64; for (uint32_t i = 0; i < n; i++) { iv[i].iov_base = b[i].p; iv[i].iov_len = b[i].len; }
    struct sockaddr_storage m; struct msghdr h = {0}; h.msg_iov = iv; h.msg_iovlen = (int)n; if (a && an) { h.msg_name = &m; h.msg_namelen = sizeof m; }
    int wf = f ? (int)*f : 0, mf = fl(wf) | (wf & 8 ? MSG_WAITALL : 0) | (dontwait ? MSG_DONTWAIT : 0);
    ssize_t r = recvmsg(FD(s), &h, mf); if (r < 0 && errno == EWOULDBLOCK && !dontwait && lb_inflight_read(FD(s))) { lb_wait(FD(s)); r = recvmsg(FD(s), &h, mf); }
    if (r < 0) { if (!dontwait || errno != EWOULDBLOCK) { rc(-1); rearm(FD(s), 0x21); } return -1; }
    rearm(FD(s), 0x21); if (a && an) toW(&m, h.msg_namelen, a, an); if (f) *f = 0;
    if ((h.msg_flags & MSG_TRUNC) && dgram(FD(s))) { if (f) *f = 0x8000; g_e = 10040; return -2; }   /* MSG_PARTIAL, WSAEMSGSIZE */
    return (int)r; }
WS(recv, int, uint64_t s, void *p, int n, int f) { wbuf b = {(uint32_t)n, p}; uint32_t ff = (uint32_t)f; int r = rcv(s, &b, 1, &ff, 0, 0, 0); nt_bytes("recv", s, p, r); return r < 0 ? -1 : r; }
WS(sendto, int, uint64_t s, const void *p, int n, int f, const uint8_t *a, int an) { if (away(a)) { g_e = 10050; return -1; } struct sockaddr_storage m; int l = a ? toM(a, an, &m) : 0; return rc((int)sendto(FD(s), p, n, fl(f), l ? (void *)&m : 0, l)); }
WS(recvfrom, int, uint64_t s, void *p, int n, int f, uint8_t *a, int *an) { wbuf b = {(uint32_t)n, p}; uint32_t ff = (uint32_t)f; int r = rcv(s, &b, 1, &ff, a, an, 0); return r < 0 ? -1 : r; }
static int ov_send(uint64_t s, wbuf *b, uint32_t n, uint32_t *out, uint32_t f, const uint8_t *a, int an, uint64_t *ov, void *cr);
static int ov_recv(uint64_t s, wbuf *b, uint32_t n, uint32_t *out, uint32_t *f, uint8_t *a, int *an, uint64_t *ov, void *cr);
WS(WSASend, int, uint64_t s, wbuf *b, uint32_t n, uint32_t *out, uint32_t f, void *ov, void *cr) { if (ov) return ov_send(s, b, n, out, f, 0, 0, ov, cr); uint32_t t = 0; for (uint32_t i = 0; i < n; i++) { int r = w_wsock32_send(s, b[i].p, b[i].len, f); if (r < 0) { if (t) break; return -1; } t += r; if ((uint32_t)r < b[i].len) break; } if (out) *out = t; return 0; }
WS(WSARecv, int, uint64_t s, wbuf *b, uint32_t n, uint32_t *out, uint32_t *f, void *ov, void *cr) { if (ov) return ov_recv(s, b, n, out, f, 0, 0, ov, cr); int r = rcv(s, b, n, f, 0, 0, 0); if (r < 0) return -1; if (out) *out = (uint32_t)r; return 0; }
WS(WSASendTo, int, uint64_t s, wbuf *b, uint32_t n, uint32_t *out, uint32_t f, const uint8_t *a, int an, void *ov, void *cr) { if (away(a)) { g_e = 10050; return -1; } if (ov) return ov_send(s, b, n, out, f, a, an, ov, cr); uint64_t t = 0; for (uint32_t i = 0; i < n; i++) t += b[i].len; if (t > 65535) { g_e = 10040; return -1; } uint8_t *q = malloc(t + 1); if (!q) { g_e = 10055; return -1; } uint32_t k = 0; for (uint32_t i = 0; i < n; i++) { memcpy(q + k, b[i].p, b[i].len); k += b[i].len; } int r = w_wsock32_sendto(s, q, t, f, a, an); free(q); if (r < 0) return -1; if (out) *out = r; return 0; }
WS(WSARecvFrom, int, uint64_t s, wbuf *b, uint32_t n, uint32_t *out, uint32_t *f, uint8_t *a, int *an, void *ov, void *cr) { if (ov) return ov_recv(s, b, n, out, f, a, an, ov, cr); int r = rcv(s, b, n, f, a, an, 0); if (r < 0) return -1; if (out) *out = (uint32_t)r; return 0; }
WS(shutdown, int, uint64_t s, int h) { return rc(shutdown(FD(s), h)); }
WS(ioctlsocket, int, uint64_t s, uint32_t c, uint32_t *v) { if (c == 0x8004667e) { int f = fcntl(FD(s), F_GETFL); int r = rc(fcntl(FD(s), F_SETFL, *v ? f | O_NONBLOCK : f & ~O_NONBLOCK)); NT("ioctlsocket(%#llx, FIONBIO, %u) = %d\n", (unsigned long long)s, *v, r); return r; } if (c == 0x4004667f) { int n; int r = rc(ioctl(FD(s), FIONREAD, &n)); *v = n; return r; } g_e = 10022; return -1; }
WS(WSAIoctl, int, uint64_t s, uint32_t c, void *in, uint32_t il, void *out, uint32_t ol, uint32_t *ret, void *ov, void *cr) { if (c == 0x8004667e || c == 0x4004667f) return w_wsock32_ioctlsocket(s, c, in ? in : out); if (c == 0x9800000c) return 0;
    if (c == 0x98000004) { if (!in || il < 12) { g_e = 10014; return -1; } uint32_t k[3]; memcpy(k, in, 12); int on = k[0] != 0, t = (int)(k[1] / 1000), iv = (int)(k[2] / 1000); if (t < 1) t = 1; if (iv < 1) iv = 1;   /* tcp_keepalive: on, time and interval in ms */
        if (rc(setsockopt(FD(s), SOL_SOCKET, SO_KEEPALIVE, &on, 4)) < 0) return -1; if (on) { setsockopt(FD(s), IPPROTO_TCP, TCP_KEEPALIVE, &t, 4); setsockopt(FD(s), IPPROTO_TCP, TCP_KEEPINTVL, &iv, 4); } if (ret) *ret = 0; return 0; }
    if (c == 0xC8000006) { void *f = ext_fn(in, il); if (!f || !out || ol < 8) { g_e = f ? 10014 : 10022; return -1; } memcpy(out, &f, 8); if (ret) *ret = 8; return 0; }   /* SIO_GET_EXTENSION_FUNCTION_POINTER */
    g_e = 10045; return -1; }
WS(setsockopt, int, uint64_t s, int l, int o, const void *v, int n) { int x = 0; if (v && n >= 4) memcpy(&x, v, 4); else if (v && n) x = *(uint8_t *)v;
    if (l == 0xffff) { if (o == 0x1005 || o == 0x1006) { struct timeval t = {x / 1000, x % 1000 * 1000}; return rc(setsockopt(FD(s), SOL_SOCKET, o, &t, sizeof t)); } if (o == 0x80) { if (!v || n < 4) { g_e = 10014; return -1; } struct linger g = {((uint16_t *)v)[0], ((uint16_t *)v)[1]}; return rc(setsockopt(FD(s), SOL_SOCKET, SO_LINGER_SEC, &g, sizeof g)); }   /* Windows' linger time is seconds; the Mac's SO_LINGER counts clock ticks */
        if (o == 4 && x) { int ty = 0; socklen_t tl = 4; if (!getsockopt(FD(s), SOL_SOCKET, SO_TYPE, &ty, &tl) && ty == SOCK_DGRAM) setsockopt(FD(s), SOL_SOCKET, SO_REUSEPORT, &x, 4); }   /* several programs on one multicast port */ if (o == ~4 || o == 0x3000 + 5 || o == 0x3006 || o == 0x700b || o == 0x7010 || o == ~0x80) return 0; return rc(setsockopt(FD(s), SOL_SOCKET, o, &x, 4)); }
    if (l == 6) { if (o == 3) o = 0x10; else if (o == 17) o = 0x101; else if (o == 16) o = 0x102; return rc(setsockopt(FD(s), 6, o, &x, 4)); }
    return rc(setsockopt(FD(s), l, o, v, n)); }
WS(getsockopt, int, uint64_t s, int l, int o, void *v, int *n) { if (l == 0xffff && o == 0x80) { if (!v || !n || *n < 4) { g_e = 10014; return -1; } struct linger g = {0}; socklen_t k = sizeof g; int r = rc(getsockopt(FD(s), SOL_SOCKET, SO_LINGER_SEC, &g, &k)); uint16_t w[2] = {(uint16_t)(g.l_onoff != 0), (uint16_t)g.l_linger}; memcpy(v, w, 4); *n = 4; return r; } if (l == 0xffff && (o == 0x1005 || o == 0x1006)) { struct timeval t; socklen_t k = sizeof t; int r = rc(getsockopt(FD(s), l, o, &t, &k)); int ms = (int)(t.tv_sec * 1000 + t.tv_usec / 1000); memcpy(v, &ms, 4); *n = 4; return r; } int x = 0; socklen_t k = 4; int r = rc(getsockopt(FD(s), l, o, &x, &k)); if (l == 0xffff && o == 0x1007 && x) x = mape(x); if (*n >= 4) { memcpy(v, &x, 4); *n = 4; } else if (*n) { *(uint8_t *)v = x; *n = 1; } return r; }
WS(getsockname, int, uint64_t s, uint8_t *a, int *n) { struct sockaddr_storage m; socklen_t l = sizeof m; int r = rc(getsockname(FD(s), (void *)&m, &l)); if (!r) toW(&m, l, a, n); return r; }
WS(getpeername, int, uint64_t s, uint8_t *a, int *n) { struct sockaddr_storage m; socklen_t l = sizeof m; int r = rc(getpeername(FD(s), (void *)&m, &l)); if (!r) toW(&m, l, a, n); return r; }
typedef struct { uint32_t n; uint64_t s[64]; } wset;
static int pl(struct pollfd *p, int n, int ms) { int r; do r = poll(p, n, ms); while (r < 0 && errno == EINTR); return r; }
/* select and WSAPoll on the Mac's poll, with one pollfd per socket. The Mac's poll is built on kqueue and keys each
   entry by descriptor and filter: the same socket given twice (curl puts a socket in both the read and the error set)
   made the second entry replace the first, so a listening socket with a connection waiting never read as ready and
   curl's resolver wake-up pair waited out its whole timeout (measured: POLLIN alone 1, POLLIN and POLLPRI as two
   entries 0, one entry with both 1). A socket of this program read while the other end, in this program, is still on
   its way (lb_*, as accept and recv) is waited for first: on Windows it is ready as soon as connect or send returned. */
static int pmerge(struct pollfd *p, int *n, int cap, int fd, short ev) {
    for (int k = 0; k < *n; k++) if (p[k].fd == fd) { p[k].events |= ev; return k; }
    if (*n >= cap) return -1;
    p[*n].fd = fd; p[*n].events = ev; p[*n].revents = 0; return (*n)++;
}
static void pin_flight(int fd) { if (fd >= 0 && (lb_inflight_accept(fd) || lb_inflight_read(fd))) lb_wait(fd); }
/* fd_set is a count and an array as long as the program's FD_SETSIZE (64 unless it defines it larger): every one counts */
WS(select, int, int nf, wset *r, wset *w, wset *e, const int32_t *tv) {
    wset *S[3] = {r, w, e}; static const short want[3] = {POLLIN, POLLOUT, POLLPRI}; uint32_t tot = 0; for (int j = 0; j < 3; j++) if (S[j]) { if (S[j]->n > 65536) { g_e = 10022; return -1; } tot += S[j]->n; }
    if (!tot && !tv) { g_e = 10022; return -1; }
    struct pollfd *p = calloc(tot + 1, sizeof *p); int *at[3] = {0}; for (int j = 0; j < 3; j++) at[j] = calloc((S[j] ? S[j]->n : 0) + 1, sizeof(int)); int n = 0;
    if (!p || !at[0] || !at[1] || !at[2]) { free(p); for (int j = 0; j < 3; j++) free(at[j]); g_e = 10055; return -1; }
    for (int j = 0; j < 3; j++) for (uint32_t i = 0; S[j] && i < S[j]->n; i++) at[j][i] = pmerge(p, &n, (int)tot, FD(S[j]->s[i]), want[j]);
    for (uint32_t i = 0; r && i < r->n; i++) pin_flight(FD(r->s[i]));
    int ms_ = tv ? tv[0] * 1000 + (tv[1] + 999) / 1000 : -1;
    if (nt2()) { char b[256]; int k2 = 0; for (int i = 0; i < n && k2 < 200; i++) k2 += snprintf(b + k2, sizeof b - k2, " %#x%s%s%s", p[i].fd + 0x100, p[i].events & POLLIN ? "r" : "", p[i].events & POLLOUT ? "w" : "", p[i].events & POLLPRI ? "e" : ""); b[k2] = 0; NT("select(%d sockets:%s, %d ms) ...\n", n, b, ms_); }
    int q = pl(p, n, ms_); if (q < 0) { free(p); for (int j = 0; j < 3; j++) free(at[j]); return rc(-1); }
    for (int k = 0; k < n; k++) if (p[k].revents & POLLNVAL) { free(p); for (int j = 0; j < 3; j++) free(at[j]); g_e = 10038; return -1; }
    if (nt2()) { char b[256]; int k2 = 0; for (int i = 0; i < n && k2 < 200; i++) if (p[i].revents) k2 += snprintf(b + k2, sizeof b - k2, " %#x:%#x", p[i].fd + 0x100, p[i].revents); b[k2] = 0; NT("select = %d ready:%s\n", q, b); }
    q = 0;
    for (int j = 0; j < 3; j++) if (S[j]) { uint32_t c = S[j]->n, o = 0;
        for (uint32_t i = 0; i < c; i++) { int k = at[j][i]; if (k < 0) continue; int f = p[k].revents;
            if (j == 0 ? f & (POLLIN | POLLHUP) : j == 1 ? (f & POLLOUT) && !(f & POLLERR) : f & (POLLERR | POLLPRI)) S[j]->s[o++] = S[j]->s[i]; }
        S[j]->n = o; q += o; }
    free(p); for (int j = 0; j < 3; j++) free(at[j]); return q; }
WS(__WSAFDIsSet, int, uint64_t s, wset *w) { for (uint32_t i = 0; w && i < w->n; i++) if (w->s[i] == s) return 1; return 0; }
typedef struct { uint64_t fd; int16_t ev, rev; } wpoll;
WS(WSAPoll, int, wpoll *f, uint32_t n, int ms) { struct pollfd p[512]; int np = 0, at[512]; if (n > 512) { g_e = 10022; return -1; }
    for (uint32_t i = 0; i < n; i++) at[i] = f[i].fd == ~0ull ? -1 : pmerge(p, &np, 512, FD(f[i].fd), (short)((f[i].ev & 0x300 ? POLLIN : 0) | (f[i].ev & 0x10 ? POLLOUT : 0)));
    for (uint32_t i = 0; i < n; i++) if (at[i] >= 0 && (f[i].ev & 0x300)) pin_flight(FD(f[i].fd));
    if (nt2()) { char b[256]; int k2 = 0; for (uint32_t i = 0; i < n && k2 < 200; i++) k2 += snprintf(b + k2, sizeof b - k2, " %#llx:%#x", (unsigned long long)f[i].fd, f[i].ev & 0xffff); b[k2] = 0; NT("WSAPoll(%u:%s, %d ms) ...\n", n, b, ms); }
    int r = pl(p, np, ms); if (r < 0) return rc(-1); r = 0;
    for (uint32_t i = 0; i < n; i++) { int k = at[i]; short v = k < 0 ? 0 : p[k].revents;
        f[i].rev = (v & POLLIN ? 0x100 & f[i].ev : 0) | (v & POLLOUT ? 0x10 & f[i].ev : 0) | (v & POLLERR ? 1 : 0) | (v & POLLHUP ? 2 : 0) | (v & POLLNVAL ? 4 : 0); r += f[i].rev != 0; }
    NT("WSAPoll = %d\n", r); return r; }
static uint64_t K1(const char *n, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e) { return ((WINAPI64 uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t))w64_native_fn("KERNEL32.dll", n))(a, b, c, d, e); }
WS(WSACreateEvent, uint64_t, void) { return K1("CreateEventW", 0, 1, 0, 0, 0); }
WS(WSACloseEvent, int, uint64_t e) { return (int)K1("CloseHandle", e, 0, 0, 0, 0); }
WS(WSASetEvent, int, uint64_t e) { return (int)K1("SetEvent", e, 0, 0, 0, 0); }
WS(WSAResetEvent, int, uint64_t e) { return (int)K1("ResetEvent", e, 0, 0, 0, 0); }
WS(WSAWaitForMultipleEvents, uint32_t, uint32_t n, void *h, int all, uint32_t ms, int al) { uint64_t t0 = nt2() ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0; uint32_t r = (uint32_t)K1("WaitForMultipleObjects", n, (uint64_t)h, all, ms, 0);
    NT("WSAWaitForMultipleEvents(%u events, %u ms) = %#x after %llu ms\n", n, ms, r, (unsigned long long)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000000)); return r; }
WS(WSAEventSelect, int, uint64_t s, uint64_t ev, uint32_t mask) { static int on; pthread_mutex_lock(&g_m); if (!on) { on = 1; pthread_t t; pthread_create(&t, 0, watch, 0); } int i = slot(FD(s), 1); if (i >= 0) { g_s[i].ev = mask ? ev : 0; g_s[i].want = mask; g_s[i].armed = mask & ~(g_s[i].conn ? 0 : 0x10); g_s[i].got = 0; } pthread_mutex_unlock(&g_m); if (i < 0) { g_e = 10055; return -1; } int f = fcntl(FD(s), F_GETFL); fcntl(FD(s), F_SETFL, f | O_NONBLOCK); NT("WSAEventSelect(%#llx, %#llx, %#x) = %d\n", (unsigned long long)s, (unsigned long long)ev, mask, 0); return 0; }
/* Qt's socket notifiers (and older programs): the same watcher, a window message for each event instead of an event
   object. The socket becomes non-blocking, as on Windows. */
WS(WSAAsyncSelect, int, uint64_t s, uint64_t hw, uint32_t msg, int32_t mask) { static int on; pthread_mutex_lock(&g_m); if (!on) { on = 1; pthread_t t; pthread_create(&t, 0, watch, 0); }
    int i = slot(FD(s), 1); if (i >= 0) { g_s[i].ev = 0; g_s[i].hw = mask ? hw : 0; g_s[i].msg = msg; g_s[i].want = (uint32_t)mask; g_s[i].armed = (uint32_t)mask & ~(g_s[i].conn ? 0 : 0x10); g_s[i].got = 0; } pthread_mutex_unlock(&g_m);
    if (i < 0) { g_e = 10055; return -1; } int f = fcntl(FD(s), F_GETFL); fcntl(FD(s), F_SETFL, f | O_NONBLOCK); return 0; }
WS(WSAConnect, int, uint64_t s, const uint8_t *a, int n, void *cd, void *ce, void *sq, void *gq) { return w_wsock32_connect(s, a, n); }
WS(WSANtohl, int, uint64_t s, uint32_t v, uint32_t *o) { if (!o) { g_e = 10014; return -1; } *o = ntohl(v); return 0; }
WS(WSANtohs, int, uint64_t s, uint16_t v, uint16_t *o) { if (!o) { g_e = 10014; return -1; } *o = ntohs(v); return 0; }
WS(WSAHtonl, int, uint64_t s, uint32_t v, uint32_t *o) { if (!o) { g_e = 10014; return -1; } *o = htonl(v); return 0; }
WS(WSAHtons, int, uint64_t s, uint16_t v, uint16_t *o) { if (!o) { g_e = 10014; return -1; } *o = htons(v); return 0; }
WS(WSAEnumNetworkEvents, int, uint64_t s, uint64_t ev, uint32_t *o) { memset(o, 0, 44); pthread_mutex_lock(&g_m); int i = slot(FD(s), 0); if (i >= 0) { o[0] = g_s[i].got; g_s[i].got = 0; if (o[0] & 0x30) { int x = 0; socklen_t k = 4; getsockopt(FD(s), SOL_SOCKET, SO_ERROR, &x, &k); if (x && (o[0] & 0x10)) o[1 + 4] = mape_(x); if (o[0] & 0x20) o[1 + 5] = x ? mape_(x) : 0; } } pthread_mutex_unlock(&g_m); if (ev) K1("ResetEvent", ev, 0, 0, 0, 0); return 0; }
WS(htons, uint16_t, uint16_t v) { return __builtin_bswap16(v); }
WS(ntohs, uint16_t, uint16_t v) { return __builtin_bswap16(v); }
WS(htonl, uint32_t, uint32_t v) { return __builtin_bswap32(v); }
WS(ntohl, uint32_t, uint32_t v) { return __builtin_bswap32(v); }
WS(inet_addr, uint32_t, const char *s) { return inet_addr(s); }
WS(inet_ntoa, char *, uint32_t a) { struct in_addr i = {a}; return inet_ntoa(i); }
WS(inet_pton, int, int f, const char *s, void *o) { return inet_pton(f == 23 ? AF_INET6 : f, s, o); }
WS(inet_ntop, const char *, int f, const void *a, char *o, uint64_t n) { return inet_ntop(f == 23 ? AF_INET6 : f, a, o, (socklen_t)n); }
/* the fixed name GetComputerName gives, never the Mac's own: games log it and send it to servers */
WS(gethostname, int, char *o, int n) { if (!o || n < 4) { g_e = 10014; return -1; } strcpy(o, "MAC"); return 0; }
typedef struct { char *name, **al; int16_t ty, len; char **ad; } whost;
static whost *hst(struct hostent *h) { static __thread whost w; if (!h) { g_e = 11001; return 0; } w.name = h->h_name; w.al = h->h_aliases; w.ty = h->h_addrtype == AF_INET6 ? 23 : h->h_addrtype; w.len = h->h_length; w.ad = h->h_addr_list; return &w; }
WS(gethostbyname, whost *, const char *n) { if (w64_offline && n && strcmp(n, "localhost")) { g_e = 11001; return 0; } return hst(gethostbyname(n)); }
/* protocols by name and number (the three every program asks for, plus IP and IPv6 themselves) */
typedef struct { char *name, **al; int16_t proto; } wproto;
static wproto *proto_of(const char *n, int num) {
    static const struct { const char *n; int p; } t[] = {{"ip", 0}, {"icmp", 1}, {"tcp", 6}, {"udp", 17}, {"ipv6", 41}, {"icmpv6", 58}};
    static __thread wproto w; static char *none[1];
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) if (n ? !strcasecmp(n, t[i].n) : num == t[i].p) { w.name = (char *)t[i].n; w.al = none; w.proto = (int16_t)t[i].p; return &w; }
    g_e = 11001; return 0; }
WS(getprotobyname, wproto *, const char *n) { return n ? proto_of(n, 0) : (g_e = 10014, (wproto *)0); }
WS(getprotobynumber, wproto *, int n) { return proto_of(0, n); }
WS(WSASendDisconnect, int, uint64_t s, void *data) { return rc(shutdown(FD(s), SHUT_WR)); }
/* WSAAsyncGetHostByName: resolved now; the answer is laid out in the caller's buffer as a Windows hostent (its pointers
   into the same buffer) and the window gets its message with the request's handle, error in the high word */
static uint64_t g_async = 1;
WS(WSAAsyncGetHostByName, uint64_t, uint64_t hwnd, uint32_t msg, const char *n, char *buf, int len) {
    whost *h = (w64_offline && n && strcmp(n, "localhost")) ? 0 : hst(n ? gethostbyname(n) : 0);
    int err = 0;
    if (!h) err = 11001;
    else {
        int na = 0; while (h->ad[na]) na++;
        size_t nl = strlen(h->name) + 1, need = sizeof(whost) + sizeof(char *) + (size_t)(na + 1) * sizeof(char *) + (size_t)na * (size_t)h->len + nl;
        if (!buf || (size_t)len < need) err = 10055;   /* WSAENOBUFS */
        else {
            whost *o = (whost *)buf; char **al = (char **)(buf + sizeof(whost)), **ad = al + 1; char *p = (char *)(ad + na + 1);
            *al = 0; for (int i = 0; i < na; i++) { memcpy(p, h->ad[i], (size_t)h->len); ad[i] = p; p += h->len; } ad[na] = 0;
            memcpy(p, h->name, nl); o->name = p; o->al = al; o->ty = h->ty; o->len = h->len; o->ad = ad; } }
    uint64_t id = __atomic_fetch_add(&g_async, 1, __ATOMIC_RELAXED);
    WINAPI64 int (*post)(uint64_t, uint32_t, uint64_t, int64_t) = w64_native_fn("user32.dll", "PostMessageW");
    if (post) post(hwnd, msg, id, (int64_t)((uint32_t)err << 16)); else { g_e = 10022; return 0; }
    return id; }
WS(WSACancelAsyncRequest, int, uint64_t id) { g_e = 10037; return -1; }   /* WSAEALREADY: every request is answered at once */
WS(gethostbyaddr, whost *, const void *a, int n, int t) { if (w64_offline) { g_e = 11001; return 0; } return hst(gethostbyaddr(a, n, t == 23 ? AF_INET6 : t)); }
typedef struct wai { int fl, fam, ty, pr; uint64_t len; char *cn; uint8_t *ad; struct wai *next; } wai;
static int eai(int r) { return !r ? 0 : r == EAI_AGAIN ? 11002 : r == EAI_FAMILY ? 10047 : r == EAI_SERVICE ? 10109 : r == EAI_BADFLAGS ? 10022 : 11001; }
static int gai(const char *n, const char *s, const wai *h, wai **o);
/* W64_NTRACE=2: each lookup with its host, service, family, result and time (curl's resolver thread: a lookup that
   never returns and a wake-up that never arrives both end as "Resolving timed out") */
WS(getaddrinfo, int, const char *n, const char *s, const wai *h, wai **o) {
    uint64_t t0 = nt2() ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    NT("getaddrinfo(%s, %s, family %d) ...\n", n ? n : "(null)", s ? s : "(null)", h ? h->fam : -1);
    int r = gai(n, s, h, o);
    NT("getaddrinfo(%s) = %d after %llu ms\n", n ? n : "(null)", r, (unsigned long long)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000000));
    return r; }
static int gai(const char *n, const char *s, const wai *h, wai **o) { if (w64_offline && n && strcmp(n, "localhost")) { struct in_addr i4; struct in6_addr i6; if (!(inet_pton(AF_INET, n, &i4) == 1 && (ntohl(i4.s_addr) >> 24) == 127) && !(inet_pton(AF_INET6, n, &i6) == 1 && IN6_IS_ADDR_LOOPBACK(&i6))) return 11001; } struct addrinfo q = {0}, *r = 0; if (h) { q.ai_flags = h->fl & 7; q.ai_family = h->fam == 23 ? AF_INET6 : h->fam; q.ai_socktype = h->ty; q.ai_protocol = h->pr; } *o = 0; int e = getaddrinfo(n, s, h ? &q : 0, &r); if (e) return g_e = eai(e); wai **t = o; for (struct addrinfo *a = r; a; a = a->ai_next) { if (a->ai_family != AF_INET && a->ai_family != AF_INET6) continue; wai *w = calloc(1, sizeof *w + 128); w->fam = a->ai_family == AF_INET6 ? 23 : 2; w->ty = a->ai_socktype; w->pr = a->ai_protocol; w->ad = (uint8_t *)(w + 1); int k = 128; toW((void *)a->ai_addr, a->ai_addrlen, w->ad, &k); w->len = k; if (a->ai_canonname) w->cn = strdup(a->ai_canonname); *t = w; t = &w->next; } freeaddrinfo(r); return 0; }
WS(freeaddrinfo, void, wai *a) { while (a) { wai *n = a->next; free(a->cn); free(a); a = n; } }
WS(getnameinfo, int, const uint8_t *a, int n, char *h, uint32_t hn, char *s, uint32_t sn, int f) { if (w64_offline && away(a)) f |= 2; struct sockaddr_storage m; int l = toM(a, n, &m); int g = (f & 1 ? NI_NOFQDN : 0) | (f & 2 ? NI_NUMERICHOST : 0) | (f & 4 ? NI_NAMEREQD : 0) | (f & 8 ? NI_NUMERICSERV : 0) | (f & 16 ? NI_DGRAM : 0); return eai(getnameinfo((void *)&m, l, h, hn, s, sn, g)); }
typedef struct { char *n, **al, *pr; int16_t port; } wserv;   /* 64-bit order: name, aliases, proto, port */
WS(getservbyname, void *, const char *n, const char *p) { struct servent *s = getservbyname(n, p); static __thread wserv w; if (!s) { g_e = 11004; return 0; } w.n = s->s_name; w.al = s->s_aliases; w.pr = s->s_proto; w.port = s->s_port; return &w; }
W64(iphlpapi, if_nametoindex, uint32_t, const char *n) { return if_nametoindex(n); }

/* the old numbered names */
const char *w64_ws_ord(int n) { static const struct { int n; const char *s; } t[] = {{1, "accept"}, {2, "bind"}, {3, "closesocket"}, {4, "connect"}, {5, "getpeername"}, {6, "getsockname"}, {7, "getsockopt"}, {8, "htonl"}, {9, "htons"}, {10, "ioctlsocket"}, {11, "inet_addr"}, {12, "inet_ntoa"}, {13, "listen"}, {14, "ntohl"}, {15, "ntohs"}, {16, "recv"}, {17, "recvfrom"}, {18, "select"}, {19, "send"}, {20, "sendto"}, {21, "setsockopt"}, {22, "shutdown"}, {23, "socket"}, {51, "gethostbyaddr"}, {101, "WSAAsyncSelect"}, {52, "gethostbyname"}, {53, "getprotobyname"}, {54, "getprotobynumber"}, {103, "WSAAsyncGetHostByName"}, {108, "WSACancelAsyncRequest"}, {55, "getservbyname"}, {57, "gethostname"}, {111, "WSAGetLastError"}, {112, "WSASetLastError"}, {113, "WSACancelBlockingCall"}, {115, "WSAStartup"}, {116, "WSACleanup"}, {151, "__WSAFDIsSet"}}; for (unsigned i = 0; i < sizeof t / sizeof *t; i++) if (t[i].n == n) return t[i].s; return 0; }
const char *w64_ole_ord(int n) { switch (n) { case 2: return "SysAllocString"; case 4: return "SysAllocStringLen"; case 6: return "SysFreeString"; case 7: return "SysStringLen"; case 8: return "VariantInit"; case 9: return "VariantClear"; case 10: return "VariantCopy"; case 149: return "SysStringByteLen"; case 150: return "SysAllocStringByteLen"; case 3: return "SysReAllocString"; case 5: return "SysReAllocStringLen"; case 11: return "VariantCopyInd"; case 12: return "VariantChangeType"; case 15: return "SafeArrayCreate"; case 16: return "SafeArrayDestroy"; case 17: return "SafeArrayGetDim"; case 18: return "SafeArrayGetElemsize"; case 19: return "SafeArrayGetUBound"; case 20: return "SafeArrayGetLBound"; case 21: return "SafeArrayLock"; case 22: return "SafeArrayUnlock"; case 23: return "SafeArrayAccessData"; case 24: return "SafeArrayUnaccessData"; case 25: return "SafeArrayGetElement"; case 26: return "SafeArrayPutElement"; case 40: return "SafeArrayRedim"; case 94: return "VarDateFromStr"; case 148: return "SafeArrayPtrOfIndex"; case 161: return "LoadTypeLib"; case 162: return "LoadRegTypeLib"; case 163: return "RegisterTypeLib"; case 184: return "SystemTimeToVariantTime"; case 185: return "VariantTimeToSystemTime"; case 186: return "UnRegisterTypeLib"; case 200: return "GetErrorInfo"; case 201: return "SetErrorInfo"; case 202: return "CreateErrorInfo"; case 277: return "VarUI4FromStr"; } return 0; }   /* numbers from the Windows oleaut32 export table */

/* ---- overlapped sockets: WSASend/WSARecv(From)/WSASendTo with an OVERLAPPED, AcceptEx, ConnectEx, DisconnectEx.
   An operation is tried at once without blocking; what cannot finish yet waits on one thread (poll over every pending
   operation, woken through a pipe when one is added), which finishes it and reports it the Windows way
   (w64_io_done in k32.c: the OVERLAPPED's Internal and InternalHigh, its event, the socket's completion port). The
   socket's own blocking mode is left as the program set it. A completion routine (lpCompletionRoutine) is called on
   that thread when the operation ends, not in an alertable wait of the thread that asked: there is no APC queue. */
int w64_io_done(uint64_t h, uint64_t *ov, uint32_t n, uint32_t status);
enum { OP_RECV, OP_SEND, OP_ACCEPT, OP_CONNECT };
typedef struct ioop { struct ioop *next; int kind; uint64_t s; uint64_t *ov; void *cr; wbuf b[16]; uint32_t nb, flags, done; uint32_t *rflags;
    uint8_t *from; int *fromlen; struct sockaddr_storage to; int tolen; uint64_t acc; uint8_t *abuf; uint32_t rx, la, ra; int dgram, now; } ioop;
static ioop *g_ops; static pthread_mutex_t g_opm = PTHREAD_MUTEX_INITIALIZER; static int g_opw[2] = {-1, -1};
/* an operation that fails on the first try is the call's own error: no event, no completion (as on Windows) */
static void finish(ioop *o, uint32_t n, uint32_t st) {
    if (o->now && st) { o->ov[1] = n; __atomic_store_n(&o->ov[0], (uint64_t)st, __ATOMIC_RELEASE); free(o); return; }
    w64_io_done(o->s, o->ov, n, st);
    if (o->cr) ((WINAPI64 void (*)(uint32_t, uint32_t, void *, uint32_t))A64_FN(o->cr))(st, n, o->ov, o->rflags ? *o->rflags : 0);
    free(o); }
static int wsa_of(int e) { return mape_(e); }
/* one step of an operation; 1 = finished (reported), 0 = not yet */
static int step(ioop *o) {
    int fd = FD(o->s);
    switch (o->kind) {
    case OP_RECV: { uint32_t f = o->flags; int r = rcv(o->s, o->b, o->nb, &f, o->from, o->fromlen, 1);
        if (r == -1 && errno == EWOULDBLOCK) return 0;
        if (o->rflags) *o->rflags = f; if (r == -2) { finish(o, 0, 10040); return 1; } if (r < 0) { finish(o, 0, (uint32_t)wsa_of(errno)); return 1; } finish(o, (uint32_t)r, 0); return 1; }
    case OP_SEND: for (;;) { struct iovec iv[16]; int k = 0; uint32_t skip = o->done;
            for (uint32_t i = 0; i < o->nb; i++) { if (skip >= o->b[i].len) { skip -= o->b[i].len; continue; } iv[k].iov_base = (char *)o->b[i].p + skip; iv[k++].iov_len = o->b[i].len - skip; skip = 0; }
            if (!k) { finish(o, o->done, 0); return 1; }
            struct msghdr h = {0}; h.msg_iov = iv; h.msg_iovlen = k; if (o->tolen) { h.msg_name = &o->to; h.msg_namelen = (socklen_t)o->tolen; }
            ssize_t r = sendmsg(fd, &h, fl((int)o->flags) | MSG_DONTWAIT);
            if (r < 0) { if (errno == EWOULDBLOCK) return 0; if (errno == EINTR) continue; finish(o, o->done, (uint32_t)wsa_of(errno)); return 1; }
            o->done += (uint32_t)r; if (o->dgram) { finish(o, o->done, 0); return 1; } }
    case OP_ACCEPT: {
        if (!o->done) { int f = fcntl(fd, F_GETFL); fcntl(fd, F_SETFL, f | O_NONBLOCK); struct sockaddr_storage m; socklen_t l = sizeof m; int c = accept(fd, (void *)&m, &l); int e = errno; fcntl(fd, F_SETFL, f);
            if (c < 0) { if (e == EWOULDBLOCK || e == EINTR) return 0; finish(o, 0, (uint32_t)wsa_of(e)); return 1; }
            int one = 1; setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, 4); lb_add(c);
            if (dup2(c, FD(o->acc)) < 0) { int e2 = errno; close(c); finish(o, 0, (uint32_t)wsa_of(e2)); return 1; } close(c);
            /* the addresses, in the program's buffer after the first data: GetAcceptExSockaddrs reads them back */
            struct sockaddr_storage me; socklen_t ml = sizeof me; getsockname(FD(o->acc), (void *)&me, &ml);
            int k1 = (int)o->la, k2 = (int)o->ra; if (o->abuf) { memset(o->abuf + o->rx, 0, o->la + o->ra); toW(&me, ml, o->abuf + o->rx, &k1); toW(&m, l, o->abuf + o->rx + o->la, &k2); }
            o->done = 1; if (!o->rx) { finish(o, 0, 0); return 1; } }
        ssize_t r = recv(FD(o->acc), o->abuf, o->rx, MSG_DONTWAIT);   /* AcceptEx with a receive buffer finishes with the first data */
        if (r < 0) { if (errno == EWOULDBLOCK || errno == EINTR) return 0; finish(o, 0, (uint32_t)wsa_of(errno)); return 1; }
        finish(o, (uint32_t)r, 0); return 1; }
    case OP_CONNECT: { struct pollfd q = {fd, POLLOUT, 0}; if (poll(&q, 1, 0) <= 0) return 0;
        int x = 0; socklen_t xl = 4; getsockopt(fd, SOL_SOCKET, SO_ERROR, &x, &xl); if (x) { finish(o, 0, (uint32_t)wsa_of(x)); return 1; }
        lb_add(fd); uint32_t sent = 0; if (o->nb && o->b[0].len) { ssize_t r = send(fd, o->b[0].p, o->b[0].len, MSG_DONTWAIT); if (r > 0) sent = (uint32_t)r; }
        finish(o, sent, 0); return 1; }
    }
    return 1; }
static void *iothread(void *x) { (void)x; w64_thread_attach();
    for (;;) { pthread_mutex_lock(&g_opm); int n = 0; for (ioop *o = g_ops; o; o = o->next) n++;
        struct pollfd *p = calloc((size_t)n + 1, sizeof *p); ioop **ix = calloc((size_t)n + 1, sizeof *ix); int k = 1;
        if (!p || !ix) { pthread_mutex_unlock(&g_opm); free(p); free(ix); usleep(10000); continue; }
        p[0].fd = g_opw[0]; p[0].events = POLLIN;
        for (ioop *o = g_ops; o; o = o->next) { p[k].fd = FD(o->kind == OP_ACCEPT && o->done ? o->acc : o->s); p[k].events = o->kind == OP_SEND || o->kind == OP_CONNECT ? POLLOUT : POLLIN; ix[k++] = o; }
        pthread_mutex_unlock(&g_opm);
        poll(p, (nfds_t)k, 1000);
        if (p[0].revents & POLLIN) { char c[64]; while (read(g_opw[0], c, sizeof c) > 0) {} }
        for (int i = 1; i < k; i++) if (p[i].revents) {
            pthread_mutex_lock(&g_opm); ioop **q = &g_ops; while (*q && *q != ix[i]) q = &(*q)->next; if (!*q) { pthread_mutex_unlock(&g_opm); continue; }   /* cancelled meanwhile */
            *q = ix[i]->next; pthread_mutex_unlock(&g_opm);
            if (!step(ix[i])) { pthread_mutex_lock(&g_opm); ix[i]->next = g_ops; g_ops = ix[i]; pthread_mutex_unlock(&g_opm); } }
        free(p); free(ix); } return 0; }
/* tried at once; pending: queued for the thread, IO_PENDING */
static int start(ioop *o, uint32_t *out) {
    o->ov[1] = 0; __atomic_store_n(&o->ov[0], 0x103, __ATOMIC_RELEASE);
    uint64_t *ov = o->ov; o->now = 1; if (step(o)) { if (ov[0]) { g_e = (int)ov[0]; return -1; } if (out) *out = (uint32_t)ov[1]; return 0; }
    o->now = 0; pthread_mutex_lock(&g_opm); static int on; if (!on) { if (pipe(g_opw) == 0) { fcntl(g_opw[0], F_SETFL, O_NONBLOCK); fcntl(g_opw[1], F_SETFL, O_NONBLOCK); pthread_t t; pthread_create(&t, 0, iothread, 0); on = 1; } }
    if (!on) { pthread_mutex_unlock(&g_opm); free(o); ov[0] = 8; g_e = 10055; return -1; }
    o->next = g_ops; g_ops = o; pthread_mutex_unlock(&g_opm); char c = 1; (void)!write(g_opw[1], &c, 1);
    g_e = 997; return -1; }   /* WSA_IO_PENDING */
static ioop *mkop(int kind, uint64_t s, uint64_t *ov, void *cr, wbuf *b, uint32_t n, uint32_t f) {
    ioop *o = calloc(1, sizeof *o); if (!o) return 0; o->kind = kind; o->s = s; o->ov = ov; o->cr = cr; o->flags = f; o->nb = n > 16 ? 16 : n; for (uint32_t i = 0; i < o->nb; i++) o->b[i] = b[i]; o->dgram = dgram(FD(s)); return o; }
static int ov_send(uint64_t s, wbuf *b, uint32_t n, uint32_t *out, uint32_t f, const uint8_t *a, int an, uint64_t *ov, void *cr) {
    ioop *o = mkop(OP_SEND, s, ov, cr, b, n, f); if (!o) { g_e = 10055; return -1; } if (a) { o->tolen = toM(a, an, &o->to); if (!o->tolen) { free(o); g_e = 10014; return -1; } } return start(o, out); }
static int ov_recv(uint64_t s, wbuf *b, uint32_t n, uint32_t *out, uint32_t *f, uint8_t *a, int *an, uint64_t *ov, void *cr) {
    ioop *o = mkop(OP_RECV, s, ov, cr, b, n, f ? *f : 0); if (!o) { g_e = 10055; return -1; } o->rflags = f; o->from = a; o->fromlen = an; return start(o, out); }
/* the pending operations of socket h (all, or only the one on ov) end with WSA_OPERATION_ABORTED (995); 1 if any */
int w64_net_cancel(uint64_t h, void *ov) { ioop *gone = 0; pthread_mutex_lock(&g_opm); ioop **q = &g_ops;
    while (*q) { ioop *o = *q; if ((o->s == h || (o->kind == OP_ACCEPT && o->acc == h)) && (!ov || o->ov == ov)) { *q = o->next; o->next = gone; gone = o; } else q = &o->next; }
    pthread_mutex_unlock(&g_opm); int any = gone != 0; while (gone) { ioop *n = gone->next; finish(gone, 0, 995); gone = n; } return any; }
WS(WSAGetOverlappedResult, int, uint64_t s, uint64_t *ov, uint32_t *n, int wait, uint32_t *f) {
    if (!ov) { g_e = 10014; return 0; } while (wait && __atomic_load_n(&ov[0], __ATOMIC_ACQUIRE) == 0x103) usleep(1000);
    if (n) *n = (uint32_t)ov[1]; if (f) *f = 0; uint64_t st = ov[0]; if (st == 0x103) { g_e = 996; return 0; } if (st) { g_e = (int)st; return 0; } return 1; }
#define MSW(n, r, ...) W64(mswsock, n, r, __VA_ARGS__)
MSW(AcceptEx, int, uint64_t ls, uint64_t as, void *buf, uint32_t rx, uint32_t la, uint32_t ra, uint32_t *got, uint64_t *ov) {
    if (!ov) { g_e = 10014; return 0; } ioop *o = mkop(OP_ACCEPT, ls, ov, 0, 0, 0, 0); if (!o) { g_e = 10055; return 0; }
    o->acc = as; o->abuf = buf; o->rx = rx; o->la = la; o->ra = ra; return start(o, got) == 0; }
MSW(GetAcceptExSockaddrs, void, uint8_t *buf, uint32_t rx, uint32_t la, uint32_t ra, uint8_t **lp, int *ll, uint8_t **rp, int *rl) {
    uint8_t *l = buf + rx, *r = buf + rx + la; uint16_t f; memcpy(&f, l, 2); if (lp) *lp = l; if (ll) *ll = f == 23 ? 28 : 16; memcpy(&f, r, 2); if (rp) *rp = r; if (rl) *rl = f == 23 ? 28 : 16; }
MSW(ConnectEx, int, uint64_t s, const uint8_t *a, int an, void *sb, uint32_t sl, uint32_t *sent, uint64_t *ov) {
    if (!ov) { g_e = 10014; return 0; } if (away(a)) { g_e = 10050; return 0; } struct sockaddr_storage m; int l = toM(a, an, &m); if (!l) { g_e = 10014; return 0; }
    int fd = FD(s), f = fcntl(fd, F_GETFL); fcntl(fd, F_SETFL, f | O_NONBLOCK); int r = connect(fd, (void *)&m, (socklen_t)l); int e = errno; fcntl(fd, F_SETFL, f);
    if (r < 0 && e != EINPROGRESS) { g_e = mape(e); return 0; }
    wbuf b = {sl, sb}; ioop *o = mkop(OP_CONNECT, s, ov, 0, &b, sb && sl ? 1 : 0, 0); if (!o) { g_e = 10055; return 0; } return start(o, sent) == 0; }
/* TF_REUSE_SOCKET (2): the handle gets a fresh socket of the same kind, so AcceptEx or ConnectEx can use it again */
MSW(DisconnectEx, int, uint64_t s, uint64_t *ov, uint32_t f, uint32_t z) { int fd = FD(s); shutdown(fd, SHUT_RDWR);
    if (f & 2) { int dom = AF_INET, ty = SOCK_STREAM; socklen_t l = 4; struct sockaddr_storage me; socklen_t ml = sizeof me; if (!getsockname(fd, (void *)&me, &ml)) dom = me.ss_family; getsockopt(fd, SOL_SOCKET, SO_TYPE, &ty, &l);
        int n = socket(dom, ty, 0); if (n >= 0) { int one = 1; setsockopt(n, SOL_SOCKET, SO_NOSIGPIPE, &one, 4); lb_del(fd); dup2(n, fd); close(n); } }
    if (ov) { ov[1] = 0; return w64_io_done(s, ov, 0, 0); } return 1; }
static void *ext_fn(const void *g, uint32_t len) {
    static const uint8_t acc[16] = {0xf1,0x7d,0x36,0xb5,0xac,0xcb,0xcf,0x11,0x95,0xca,0x00,0x80,0x5f,0x48,0xa1,0x92}, addrs[16] = {0xf2,0x7d,0x36,0xb5,0xac,0xcb,0xcf,0x11,0x95,0xca,0x00,0x80,0x5f,0x48,0xa1,0x92},
        con[16] = {0xb9,0x07,0xa2,0x25,0xf3,0xdd,0x60,0x46,0x8e,0xe9,0x76,0xe5,0x8c,0x74,0x06,0x3e}, dis[16] = {0x11,0x2e,0xda,0x7f,0x30,0x86,0x6f,0x43,0xa0,0x31,0xf5,0x36,0xa6,0xee,0xc1,0x57};
    if (!g || len < 16) return 0;
    if (!memcmp(g, acc, 16)) return (void *)w_mswsock_AcceptEx; if (!memcmp(g, addrs, 16)) return (void *)w_mswsock_GetAcceptExSockaddrs;
    if (!memcmp(g, con, 16)) return (void *)w_mswsock_ConnectEx; if (!memcmp(g, dis, 16)) return (void *)w_mswsock_DisconnectEx; return 0; }
/* ---- the network adapters (GetAdaptersAddresses, GetAdaptersInfo) from the Mac's interfaces (getifaddrs): names,
   indexes, addresses with their prefix lengths, MTU, up or down. A program that lists them to pick its address or show
   a choice found none (ERROR_NO_DATA). Each adapter's hardware address is a made-up local one (02:00:00:00:00:<n>):
   the Mac's own is a lasting identifier of the machine, which DAISY never hands a program (as with the computer name). */
#include <ifaddrs.h>
#include <net/if_dl.h>
#include <net/if_types.h>
typedef struct { char name[IFNAMSIZ]; uint32_t idx, mtu, up, loop, ty; int n4, n6; } adp;
static int adapters(adp *a, int cap, struct ifaddrs *l) { int n = 0;
    for (struct ifaddrs *i = l; i; i = i->ifa_next) { if (!i->ifa_name) continue; int k = 0; while (k < n && strcmp(a[k].name, i->ifa_name)) k++;
        if (k == n) { if (n == cap) continue; memset(&a[n], 0, sizeof a[n]); snprintf(a[n].name, IFNAMSIZ, "%s", i->ifa_name); a[n].idx = if_nametoindex(i->ifa_name); a[n].up = (i->ifa_flags & IFF_UP) && (i->ifa_flags & IFF_RUNNING); a[n].loop = (i->ifa_flags & IFF_LOOPBACK) != 0; a[n].ty = a[n].loop ? 24 : !strncmp(i->ifa_name, "en", 2) ? 6 : 1; a[n].mtu = 1500; n++; }
        if (i->ifa_addr && i->ifa_addr->sa_family == AF_LINK && i->ifa_data) a[k].mtu = ((struct if_data *)i->ifa_data)->ifi_mtu;
        if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET) a[k].n4++; if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET6) a[k].n6++; }
    return n; }
static int prefix(const struct sockaddr *m) { if (!m) return 0; const uint8_t *b; int len; if (m->sa_family == AF_INET) { b = (const uint8_t *)&((const struct sockaddr_in *)m)->sin_addr; len = 4; } else if (m->sa_family == AF_INET6) { b = ((const struct sockaddr_in6 *)m)->sin6_addr.s6_addr; len = 16; } else return 0; int p = 0; for (int i = 0; i < len; i++) for (int j = 7; j >= 0 && (b[i] >> j & 1); j--) p++; return p; }
static void wname(uint8_t **at, const char *s, uint16_t **o) { int k = (int)strlen(s); uint16_t *w = (uint16_t *)*at; for (int i = 0; i < k; i++) w[i] = (uint8_t)s[i]; w[k] = 0; *o = w; *at += ((size_t)(k + 1) * 2 + 7) & ~7ull; }
W64(iphlpapi, GetAdaptersAddresses, uint32_t, uint32_t fam, uint32_t flags, void *res, uint8_t *out, uint32_t *size) {
    if (!size) return 87; struct ifaddrs *l; if (getifaddrs(&l)) return 8; adp a[64]; int n = adapters(a, 64, l);
    int want4 = fam == 0 || fam == 2, want6 = fam == 0 || fam == 23, skipu = flags & 1;
    size_t need = 0; int cnt = 0;
    for (int k = 0; k < n; k++) { if ((!want4 || !a[k].n4) && (!want6 || !a[k].n6) && !a[k].loop) continue; cnt++; need += 448 + 64 + ((strlen(a[k].name) + 1) * 2 + 7) * 3 + 8; if (!skipu) need += (size_t)((want4 ? a[k].n4 : 0) + (want6 ? a[k].n6 : 0)) * (64 + 32); }
    if (!cnt) { freeifaddrs(l); return 232; }
    if (!out || *size < need) { *size = (uint32_t)need; freeifaddrs(l); return 111; }
    memset(out, 0, need); uint8_t *at = out; uint8_t *prev = 0; int ord = 0;
    for (int k = 0; k < n; k++) { if ((!want4 || !a[k].n4) && (!want6 || !a[k].n6) && !a[k].loop) continue;
        uint8_t *e = at; at += 448; uint32_t v32 = 448; memcpy(e, &v32, 4); memcpy(e + 4, &a[k].idx, 4); if (prev) memcpy(prev + 8, &e, 8); prev = e;
        char *an = (char *)at; size_t nl = strlen(a[k].name) + 1; memcpy(an, a[k].name, nl); at += (nl + 7) & ~7ull; memcpy(e + 16, &an, 8);
        uint16_t *w; wname(&at, "", &w); memcpy(e + 56, &w, 8); wname(&at, a[k].name, &w); memcpy(e + 64, &w, 8); wname(&at, a[k].name, &w); memcpy(e + 72, &w, 8);
        if (!a[k].loop) { uint8_t mac[6] = {2, 0, 0, 0, 0, (uint8_t)++ord}; memcpy(e + 80, mac, 6); v32 = 6; memcpy(e + 88, &v32, 4); }
        v32 = (a[k].n4 ? 0x80 : 0) | (a[k].n6 ? 0x100 : 0); memcpy(e + 92, &v32, 4); memcpy(e + 96, &a[k].mtu, 4); memcpy(e + 100, &a[k].ty, 4); v32 = a[k].up ? 1 : 2; memcpy(e + 104, &v32, 4); memcpy(e + 108, &a[k].idx, 4);
        uint64_t sp = a[k].loop ? 1000000000ull : 1000000000ull; memcpy(e + 184, &sp, 8); memcpy(e + 192, &sp, 8);
        if (skipu) continue; uint8_t *up = 0;
        for (struct ifaddrs *i = l; i; i = i->ifa_next) { if (!i->ifa_addr || strcmp(i->ifa_name, a[k].name)) continue; int f = i->ifa_addr->sa_family; if (!((f == AF_INET && want4) || (f == AF_INET6 && want6))) continue;
            uint8_t *u = at; at += 64; uint8_t *sa = at; at += 32; int sl = f == AF_INET ? 16 : 28; int sl2 = 32; toW((const struct sockaddr_storage *)i->ifa_addr, i->ifa_addr->sa_len, sa, &sl2);
            v32 = 64; memcpy(u, &v32, 4); memcpy(u + 16, &sa, 8); memcpy(u + 24, &sl, 4); v32 = 4; memcpy(u + 32, &v32, 4); memcpy(u + 36, &v32, 4); v32 = 4; memcpy(u + 40, &v32, 4); v32 = ~0u; memcpy(u + 44, &v32, 4); memcpy(u + 48, &v32, 4); memcpy(u + 52, &v32, 4); u[56] = (uint8_t)prefix(i->ifa_netmask);
            if (up) memcpy(up + 8, &u, 8); else memcpy(e + 24, &u, 8); up = u; } }
    freeifaddrs(l); return 0; }
W64(iphlpapi, GetAdaptersInfo, uint32_t, uint8_t *out, uint32_t *size) {   /* IPv4 adapters, loopback left out as Windows does */
    if (!size) return 87; struct ifaddrs *l; if (getifaddrs(&l)) return 8; adp a[64]; int n = adapters(a, 64, l), cnt = 0;
    for (int k = 0; k < n; k++) if (!a[k].loop && a[k].n4) cnt++;
    if (!cnt) { freeifaddrs(l); return 232; }
    uint32_t need = (uint32_t)cnt * 704; if (!out || *size < need) { *size = need; freeifaddrs(l); return 111; }
    memset(out, 0, need); uint8_t *prev = 0; int ord = 0, j = 0;
    for (int k = 0; k < n; k++) { if (a[k].loop || !a[k].n4) continue; uint8_t *e = out + 704 * (size_t)j++; if (prev) memcpy(prev, &e, 8); prev = e;
        memcpy(e + 8, &a[k].idx, 4); snprintf((char *)e + 12, 260, "%s", a[k].name); snprintf((char *)e + 272, 132, "%s", a[k].name);
        uint32_t v = 6; memcpy(e + 404, &v, 4); uint8_t mac[6] = {2, 0, 0, 0, 0, (uint8_t)++ord}; memcpy(e + 408, mac, 6); memcpy(e + 416, &a[k].idx, 4); memcpy(e + 420, &a[k].ty, 4);
        uint8_t *ip = e + 440; for (struct ifaddrs *i = l; i; i = i->ifa_next) if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && !strcmp(i->ifa_name, a[k].name)) {
            inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, (char *)ip + 8, 16); if (i->ifa_netmask) inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_netmask)->sin_addr, (char *)ip + 24, 16); break; }
        memcpy(e + 432, &ip, 8); strcpy((char *)e + 488 + 8, "0.0.0.0"); strcpy((char *)e + 488 + 24, "0.0.0.0"); }
    freeifaddrs(l); return 0; }
