/* curl's Windows socketpair, step for step, through DAISY's Winsock (w64/net.c built with DAISY_MANAGED, so its
   functions are plain Mac calls). Unity 2021.3's engine carries curl 7.80; its resolver thread needs this pair and
   reports "getaddrinfo() thread failed to start" when it fails.
   Arms:
     curl 7.80 sequence (non-blocking accept right after connect, immediate read)  - every round must pass
     curl 8 sequence (exclusive-address option, select before accept, poll + read loop) - every round must pass
     an AF_UNIX path longer than 14 characters binds and reads back whole
     negative: the 7.80 sequence on the Mac's own calls must miss at least once (the race this exists for is real
     on this machine, so the first arm is measuring something)
   Build and run: tests/unity/sockpair_test.sh */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
void *w64_native_fn(const char *a, const char *b) { (void)a; (void)b; return 0; }
void w64_thread_attach(void) {}
int w64_wide(const uint16_t *w, char *o, int n) { (void)w; (void)o; (void)n; return 0; }
/* net.c reports overlapped completions through k32.c (w64_io_done) and drops a closed socket's port tie
   (w64_iocp_forget); this test makes no overlapped call */
int w64_io_done(uint64_t h, uint64_t *ov, uint32_t n, uint32_t st) { (void)h; (void)ov; (void)n; return st == 0; }
void w64_iocp_forget(uint64_t h) { (void)h; }
typedef struct { uint32_t n; uint64_t s[64]; } wset;
typedef struct { uint64_t fd; int16_t ev, rev; } wpoll;
uint64_t w_wsock32_socket(int, int, int); int w_wsock32_setsockopt(uint64_t, int, int, const void *, int);
int w_wsock32_bind(uint64_t, const void *, int); int w_wsock32_getsockname(uint64_t, void *, int *);
int w_wsock32_listen(uint64_t, int); int w_wsock32_connect(uint64_t, const void *, int);
int w_wsock32_ioctlsocket(uint64_t, uint32_t, uint32_t *); uint64_t w_wsock32_accept(uint64_t, void *, int *);
int w_wsock32_send(uint64_t, const void *, int, int); int w_wsock32_recv(uint64_t, void *, int, int);
int w_wsock32_WSAGetLastError(void); int w_wsock32_closesocket(uint64_t);
int w_wsock32_select(int, wset *, wset *, wset *, const int32_t *); int w_wsock32_WSAPoll(wpoll *, uint32_t, int);
#include <poll.h>
#include <time.h>
static long ms_since(struct timespec t0) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000; }
/* a listener with a connection from this program just made: curl's Curl_poll puts it in the read AND the error set
   (select) - mode 0 waits up to 10 s, mode 1 asks with 0 ms (Windows: ready as soon as connect returned), mode 2 is
   WSAPoll with the listener given twice. Returns the milliseconds it took, -1 when it did not read ready. */
static long listener_ready(int mode) {
    uint8_t a[16] = {2, 0, 0, 0, 127, 0, 0, 1}; int len = 16; long r = -1; struct timespec t0;
    uint64_t l = w_wsock32_socket(2, 1, 6); w_wsock32_bind(l, a, 16); w_wsock32_getsockname(l, a, &len); w_wsock32_listen(l, 1);
    uint64_t c = w_wsock32_socket(2, 1, 0); w_wsock32_connect(c, a, 16); clock_gettime(CLOCK_MONOTONIC, &t0);
    if (mode < 2) {
        wset rd = {1, {l}}, ex = {1, {l}}; int32_t tv[2] = {mode ? 0 : 10, 0};
        int q = w_wsock32_select(0, &rd, 0, &ex, tv); if (q >= 1 && rd.n == 1) r = ms_since(t0);
    } else {
        wpoll f[2] = {{l, 0x300, 0}, {l, 0x100, 0}}; int q = w_wsock32_WSAPoll(f, 2, 10000);
        if (q >= 1 && (f[0].rev & 0x100)) r = ms_since(t0);
    }
    w_wsock32_closesocket(c); w_wsock32_closesocket(l); return r; }
/* the Mac's own poll with the listener twice (POLLIN, POLLPRI): the cause, measured on this machine */
static int mac_poll_twice(void) {
    struct sockaddr_in a = {sizeof a, AF_INET, 0, {htonl(0x7f000001)}, {0}}; socklen_t l = sizeof a;
    int L = socket(AF_INET, SOCK_STREAM, 0); bind(L, (void *)&a, sizeof a); getsockname(L, (void *)&a, &l); listen(L, 1);
    int c = socket(AF_INET, SOCK_STREAM, 0); connect(c, (void *)&a, sizeof a); usleep(20000);
    struct pollfd p[2] = {{L, POLLIN, 0}, {L, POLLPRI, 0}}; int r = poll(p, 2, 300); close(c); close(L); return r; }
#define BAD (~0ull)
#define FIONBIO_W 0x8004667eu
static const char *g_why;
#define NEED(c, w) do { if (!(c)) { g_why = w; goto error; } } while (0)
static void sclose(uint64_t s) { if (s != BAD) w_wsock32_closesocket(s); }
/* curl 7.80 lib/socketpair.c, Windows branch */
static int sp780(uint64_t socks[2]) {
    uint8_t a[16] = {0}; int addrlen = 16, reuse = 1; uint32_t on = 1;
    uint64_t listener = w_wsock32_socket(2, 1, 6); if (listener == BAD) { g_why = "socket"; return -1; }
    a[0] = 2; a[4] = 127; a[7] = 1; socks[0] = socks[1] = BAD;
    NEED(w_wsock32_setsockopt(listener, 0xffff, 4, &reuse, 4) != -1, "SO_REUSEADDR");
    NEED(w_wsock32_bind(listener, a, 16) != -1, "bind");
    NEED(w_wsock32_getsockname(listener, a, &addrlen) != -1 && addrlen >= 16, "getsockname");
    NEED(w_wsock32_listen(listener, 1) != -1, "listen");
    socks[0] = w_wsock32_socket(2, 1, 0); NEED(socks[0] != BAD, "socket 2");
    NEED(w_wsock32_connect(socks[0], a, 16) != -1, "connect");
    NEED(w_wsock32_ioctlsocket(listener, FIONBIO_W, &on) >= 0, "FIONBIO");
    socks[1] = w_wsock32_accept(listener, 0, 0); NEED(socks[1] != BAD, "accept (WSAEWOULDBLOCK: the connection was still in flight)");
    { uint64_t now[2] = {(uint64_t)rand() << 32 | (uint64_t)rand(), (uint64_t)rand()}, check[2];
      w_wsock32_send(socks[0], now, sizeof now, 0);
      NEED(w_wsock32_recv(socks[1], check, sizeof check, 0) == (int)sizeof check && !memcmp(now, check, sizeof now), "read check (the bytes were still in flight)"); }
    sclose(listener); return 0;
error: sclose(listener); sclose(socks[0]); sclose(socks[1]); return -1; }
/* curl 8 lib/socketpair.c, Windows branch: exclusive-address option, Curl_poll (select on Windows) before accept,
   random check bytes read in a poll loop that retries on WSAEWOULDBLOCK, both ends made non-blocking */
static int sp8(uint64_t socks[2]) {
    uint8_t a[16] = {0}; int addrlen = 16, excl = 1; uint32_t on = 1;
    uint64_t listener = w_wsock32_socket(2, 1, 6); if (listener == BAD) { g_why = "socket"; return -1; }
    a[0] = 2; a[4] = 127; a[7] = 1; socks[0] = socks[1] = BAD;
    NEED(w_wsock32_setsockopt(listener, 0xffff, ~4, &excl, 4) != -1, "SO_EXCLUSIVEADDRUSE");
    NEED(w_wsock32_bind(listener, a, 16) != -1, "bind");
    NEED(w_wsock32_getsockname(listener, a, &addrlen) != -1 && addrlen >= 16, "getsockname");
    NEED(w_wsock32_listen(listener, 1) != -1, "listen");
    socks[0] = w_wsock32_socket(2, 1, 0); NEED(socks[0] != BAD, "socket 2");
    NEED(w_wsock32_connect(socks[0], a, 16) != -1, "connect");
    NEED(w_wsock32_ioctlsocket(listener, FIONBIO_W, &on) >= 0, "FIONBIO");
    { wset r = {1, {listener}}; int32_t tv[2] = {1, 0}; w_wsock32_select(0, &r, 0, 0, tv); }
    socks[1] = w_wsock32_accept(listener, 0, 0); NEED(socks[1] != BAD, "accept");
    { char rnd[9], check[9], *p = check; int s = 9; for (int i = 0; i < 9; i++) rnd[i] = (char)rand();
      w_wsock32_send(socks[0], rnd, 9, 0);
      for (int spins = 0; ; spins++) { wpoll f = {socks[1], 0x300, 0}; w_wsock32_WSAPoll(&f, 1, 1000);
          int nread = w_wsock32_recv(socks[1], p, s, 0);
          if (nread == -1) { NEED(w_wsock32_WSAGetLastError() == 10035 && spins < 60, "read loop"); continue; }
          s -= nread; if (s) { p += nread; continue; } NEED(!memcmp(rnd, check, 9), "check bytes differ"); break; } }
    NEED(w_wsock32_ioctlsocket(socks[0], FIONBIO_W, &on) >= 0 && w_wsock32_ioctlsocket(socks[1], FIONBIO_W, &on) >= 0, "FIONBIO pair");
    sclose(listener); return 0;
error: sclose(listener); sclose(socks[0]); sclose(socks[1]); return -1; }
/* the 7.80 sequence on the Mac's own calls: the negative arm */
static int sp780_mac(void) {
    struct sockaddr_in a = {sizeof a, AF_INET, 0, {htonl(0x7f000001)}, {0}}; socklen_t l = sizeof a; int one = 1, ok = 0;
    int L = socket(AF_INET, SOCK_STREAM, 6); setsockopt(L, SOL_SOCKET, SO_REUSEADDR, &one, 4);
    bind(L, (void *)&a, sizeof a); getsockname(L, (void *)&a, &l); listen(L, 1);
    int c = socket(AF_INET, SOCK_STREAM, 0); connect(c, (void *)&a, sizeof a); fcntl(L, F_SETFL, fcntl(L, F_GETFL) | O_NONBLOCK);
    int s = accept(L, 0, 0); if (s >= 0) { uint64_t w[2] = {1, 2}, r[2]; send(c, w, 16, 0); ok = recv(s, r, 16, 0) == 16; close(s); }
    close(L); close(c); return ok ? 0 : -1; }
int main(int argc, char **argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 300, failed = 0;
    struct { const char *name; int (*f)(uint64_t *); } arms[] = {{"curl 7.80 socketpair passes every round", sp780}, {"curl 8 socketpair passes every round", sp8}};
    for (unsigned k = 0; k < 2; k++) { int bad = 0; const char *why = 0;
        for (int i = 0; i < rounds; i++) { uint64_t sp[2]; g_why = 0; if (arms[k].f(sp)) { bad++; if (!why) why = g_why; } else { sclose(sp[0]); sclose(sp[1]); } }
        printf("%s %s: %d of %d failed%s%s\n", bad ? "FAIL" : "ok  ", arms[k].name, bad, rounds, why ? ", first at " : "", why ? why : ""); failed += bad != 0; }
    { /* AF_UNIX: Windows sockaddr_un is family (2 bytes) + path, as on the Mac after its length byte */
        char path[104]; snprintf(path, sizeof path, "%s/daisy-sp-%d.sock", getenv("TMPDIR") ? getenv("TMPDIR") : ".", (int)getpid()); unlink(path);
        uint8_t a[110] = {1, 0}; strncpy((char *)a + 2, path, 104); int n = 2 + (int)strlen(path) + 1, len = 110;
        uint64_t s = w_wsock32_socket(1, 1, 0); int b = w_wsock32_bind(s, a, n); uint8_t g[110] = {0}; int gs = b ? -1 : w_wsock32_getsockname(s, g, &len);
        int ok = s != BAD && !b && !gs && g[0] == 1 && !strcmp((char *)g + 2, path) && strlen(path) > 14;
        printf("%s an AF_UNIX path of %zu characters binds and reads back whole (bind %d wsa %d)\n", ok ? "ok  " : "FAIL", strlen(path), b, b ? w_wsock32_WSAGetLastError() : 0);
        failed += !ok; sclose(s); unlink(path); }
    { long t0 = listener_ready(0), t1 = listener_ready(1), t2 = listener_ready(2);
      printf("%s select on a listener in the read and error sets after a loopback connect: ready (%ld ms, 10 s allowed)\n", t0 >= 0 && t0 < 1000 ? "ok  " : "FAIL", t0); failed += !(t0 >= 0 && t0 < 1000);
      printf("%s ... and with 0 ms, as Windows answers right after connect (%ld ms)\n", t1 >= 0 ? "ok  " : "FAIL", t1); failed += t1 < 0;
      printf("%s WSAPoll with the listener given twice: ready (%ld ms)\n", t2 >= 0 && t2 < 1000 ? "ok  " : "FAIL", t2); failed += !(t2 >= 0 && t2 < 1000);
      int m = mac_poll_twice();
      printf("%s negative: the Mac's own poll with the listener twice (POLLIN, POLLPRI) misses it (%d, must be 0)\n", m == 0 ? "ok  " : "FAIL", m); failed += m != 0; }
    { int miss = 0; for (int i = 0; i < rounds; i++) miss += sp780_mac() != 0;
      printf("%s negative: the 7.80 sequence on the Mac's own calls misses %d of %d (must be > 0)\n", miss ? "ok  " : "FAIL", miss, rounds); failed += !miss; }
    printf("%d failed\n", failed); return failed != 0; }
