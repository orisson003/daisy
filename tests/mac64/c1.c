/* tests/mac64 c1: plain C across the convention boundary. Every line it prints must match the same source built for
   arm64 natively (run.sh diffs them). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>

typedef struct { double x, y; } pt;              /* two SSE eightbytes; an arm64 HFA */
typedef struct { double x, y, w, h; } rect;      /* SysV memory; arm64 HFA of four */
typedef struct { int a; float b; } mix;          /* one INTEGER eightbyte (int and float together) */
typedef struct { char s[24]; long n; } big;      /* memory both ways */

static int cmp(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }
static __thread int tlocal = 7;
static int counter;
static void *worker(void *arg) { tlocal += (int)(long)arg; __atomic_add_fetch(&counter, tlocal, __ATOMIC_SEQ_CST); return (void *)(long)tlocal; }
static jmp_buf jb;
static void deep(int n) { if (!n) longjmp(jb, 42); deep(n - 1); }
static void vlog(const char *f, ...) { char b[256]; va_list ap; va_start(ap, f); vsnprintf(b, sizeof b, f, ap); va_end(ap); printf("vlog: %s\n", b); }
static volatile sig_atomic_t got;
static void onsig(int s) { got = s; }
static volatile sig_atomic_t alrm;
static void onalrm(int s) { alrm = s == SIGALRM; }
static void bye(void) { printf("atexit handler ran\n"); }

int main(int argc, char **argv) {
    printf("hello %s %d %ld %lld %u %x %c %5.2f %e %g %s|\n", "x86", -3, 123456789012L, -5LL, 7u, 255, 'Z', 3.14159, 2.5e-10, 1.0 / 3, argc > 0 ? "args" : "none");
    printf("doubles %f %f %f %f %f %f %f %f %f %f\n", 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0);
    printf("mixed %d %f %d %f %s %f %d %ld %f %d\n", 1, 1.5, 2, 2.5, "three", 3.5, 4, 5L, 5.5, 6);
    char buf[128]; snprintf(buf, sizeof buf, "%08.3f|%-6s|%+d|%%|%p", 2.71828, "ab", 9, (void *)0); printf("snprintf: %s\n", buf);
    int v[] = {5, 3, 9, 1, 7}; qsort(v, 5, sizeof *v, cmp); printf("qsort: %d %d %d %d %d\n", v[0], v[1], v[2], v[3], v[4]);
    printf("math: %.6f %.6f %.6f %.6f\n", sin(1.0), pow(2.0, 0.5), atan2(1.0, 2.0), ldexp(3.0, 4));
    printf("strings: %zu %s %d\n", strlen("hello"), strstr("haystack", "st"), strcmp("a", "b") < 0);
    long sum = 0; char *p = malloc(1 << 20); memset(p, 1, 1 << 20); for (int i = 0; i < 1 << 20; i++) sum += p[i]; free(p);
    printf("malloc: %ld\n", sum);
    pthread_t t[4]; for (long i = 0; i < 4; i++) pthread_create(&t[i], 0, worker, (void *)(i + 1));
    long r = 0; for (int i = 0; i < 4; i++) { void *x; pthread_join(t[i], &x); r += (long)x; }
    printf("threads: %ld %d main tlocal %d\n", r, counter, tlocal);
    int j = setjmp(jb); if (!j) deep(10); printf("longjmp: %d\n", j);
    vlog("%s=%d %.2f", "k", 5, 0.25);
    signal(SIGUSR1, onsig); raise(SIGUSR1); printf("signal: %d\n", (int)got);
    /* a signal that arrives while the program loops (batch 2: delivered at the loop's back-edge) */
    { struct sigaction sa = {0}; sa.sa_handler = onalrm; sigaction(SIGALRM, &sa, 0);
      struct itimerval it = {{0, 0}, {0, 20000}}; setitimer(ITIMER_REAL, &it, 0);
      volatile unsigned long spins = 0; while (!alrm) spins++;
      printf("alarm delivered in a loop: %d\n", (int)alrm); }
    atexit(bye);
    char path[1024]; const char *td = getenv("TMPDIR"); snprintf(path, sizeof path, "%s/m64c1.XXXXXX", td && *td ? td : ".");
    int fd = mkstemp(path); write(fd, "abc", 3); close(fd);
    fd = open(path, O_RDONLY); char rb[4] = {0}; read(fd, rb, 3); close(fd); unlink(path);
    printf("file: %s\n", rb);
    struct stat st; printf("stat: %d\n", stat("/", &st) == 0 && S_ISDIR(st.st_mode));
    char *e = getenv("HOME"); printf("env: %d\n", e != 0);
    return 3;
}
