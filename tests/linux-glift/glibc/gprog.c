/* tests/linux-glift/glibc: a riscv64 or ppc64le Linux program on Debian's glibc: printf, malloc, libm, two
   pthreads with thread-local storage and a mutex, and a library opened with dlopen. Built dynamic (ld.so and the kit
   at run time) and static (glibc linked in; GLIFT_STATIC: the library is linked in too and called directly, printing
   the same line); its output is gprog-<machine>.expect either way. */
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__riscv)
#define MACHINE "riscv64"
#elif defined(__powerpc64__)
#define MACHINE "ppc64le"
#elif defined(__mips__) && _MIPS_SIM == _ABI64
#define MACHINE "mips64el"
#elif defined(__mips__)
#define MACHINE "mipsel"
#else
#define MACHINE "this"
#endif

static __thread long tl = 100;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static long total;

static void *work(void *arg) {
    long k = (long)arg;
    for (int i = 0; i < 1000; i++) tl += k;
    pthread_mutex_lock(&mu); total += tl; pthread_mutex_unlock(&mu);
    return (void *)tl;
}

int main(int argc, char **argv) {
    printf("hello from " MACHINE " Linux, argc %d, %s\n", argc, strrchr(argv[0], '/') ? "path" : "name");
    char *b = malloc(1 << 20); memset(b, 'x', 1 << 20); b[100] = 0;
    printf("malloc %zu\n", strlen(b));
    free(b);
    printf("libm %.6f %.6f %.3f\n", sqrt(2.0), sin(1.0), pow(2.0, 0.5) * 1000);
    long double ld = 1.0L / 3.0L;
    printf("long double %.20Lf\n", ld);
    pthread_t t[2];
    for (long k = 0; k < 2; k++) pthread_create(&t[k], 0, work, (void *)(k + 1));
    long r[2];
    for (int k = 0; k < 2; k++) { void *v; pthread_join(t[k], &v); r[k] = (long)v; }
    printf("threads %ld %ld total %ld main tl %ld\n", r[0], r[1], total, tl);
#ifdef GLIFT_STATIC
    extern long plug_square(long); extern const char *plug_name(void);
    printf("dlopen %ld %s\n", plug_square(12), plug_name());
    return 5;
#endif
    void *h = dlopen("libgplug.so", RTLD_NOW);
    if (!h) { printf("dlopen failed: %s\n", dlerror()); return 3; }
    long (*f)(long) = (long (*)(long))dlsym(h, "plug_square");
    const char *(*nm)(void) = (const char *(*)(void))dlsym(h, "plug_name");
    printf("dlopen %ld %s\n", f ? f(12) : -1, nm ? nm() : "?");
    dlclose(h);
    return 5;
}
