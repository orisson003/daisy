/* A C program built for glibc (Debian's headers and crt files, clang -target x86_64-linux-gnu, or i386-linux-gnu for
   the i386 route: ~0ul is the largest unsigned long either way, so varargs stay in step) and run through ld.so
   lifted with libc (docs/LINUX.md 2a): printf with every common conversion, malloc/free of small and large blocks
   (brk and mmap), pthread_create/join with a mutex, thread-local storage in each thread, and the exit status.
   Prints BAD on a wrong value; the last line is "done" and the status 42 (tests/linux/build.sh checks all three). */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static long total;
static __thread long mine = 5;    /* each thread starts with its own copy of the initial value */

static void *work(void *arg) {
    long k = (long)arg, sum = 0;
    if (mine != 5) printf("BAD tls initial %ld in thread %ld\n", mine, k);
    mine = k;
    for (long n = 1; n <= 100000; n++) sum += n % 7;
    char *p = malloc(1000 + k);         /* malloc from a thread: its own arena */
    memset(p, (int)k, 1000 + k); sum += p[999]; free(p);
    pthread_mutex_lock(&mu); total += sum; pthread_mutex_unlock(&mu);
    return (void *)(mine * 10);
}

int main(int argc, char **argv) {
    printf("argc %d, %s\n", argc, argc > 1 ? argv[1] : "-");
    printf("%d %5.2f %x %s %c %lu %e|%-4s|\n", -42, 3.14159, 0xbeef, "str", 'z', ~0ul, 1e-300, "ab");
    char buf[64]; snprintf(buf, sizeof buf, "%08.3f", 2.5);
    if (strcmp(buf, "0002.500")) printf("BAD snprintf %s\n", buf);

    void *small[100];
    for (int k = 0; k < 100; k++) { small[k] = malloc(16 + k * 8); memset(small[k], k, 16 + k * 8); }
    for (int k = 0; k < 100; k += 2) free(small[k]);
    char *big = malloc(8 << 20);        /* past the mmap threshold: its own mapping */
    big[0] = 1; big[(8 << 20) - 1] = 2;
    if (((unsigned char *)small[51])[7] != 51) printf("BAD heap\n");
    free(big);
    for (int k = 1; k < 100; k += 2) free(small[k]);
    printf("malloc ok\n");

    pthread_t t[4]; void *ret[4];
    for (long k = 0; k < 4; k++)
        if (pthread_create(&t[k], 0, work, (void *)(k + 1))) printf("BAD pthread_create %ld\n", k);
    for (int k = 0; k < 4; k++) pthread_join(t[k], &ret[k]);
    for (long k = 0; k < 4; k++) if ((long)ret[k] != (k + 1) * 10) printf("BAD join value %ld\n", (long)ret[k]);
    if (total != 4 * 300000 + 1 + 2 + 3 + 4) printf("BAD total %ld\n", total);
    if (mine != 5) printf("BAD main thread tls %ld\n", mine);
    printf("threads ok, total %ld\n", total);
    printf("done\n");
    return 42;
}
