/* A dynamic 32-bit ARM (armhf) glibc program with no development files: its own _start hands main to __libc_start_main,
   and it links straight against Debian's armhf libc.so.6 and libm.so.6 (the userland kit). The same program as
   tests/linux/dyn32/prog.c (i386), so the same want.txt. libc (printf, malloc, strings),
   libm (sqrt, sin, pow, exp), and pthreads (create, join, a mutex, thread-local storage). Its output is fixed:
   tests/linux/dyn32/want.txt is what Linux prints; exit status 42. */
typedef unsigned int size_t;
typedef unsigned long pthread_t;
typedef union { char s[24]; long a; } pthread_mutex_t;
int printf(const char *, ...);
int snprintf(char *, size_t, const char *, ...);
int strcmp(const char *, const char *);
void *malloc(size_t);
void free(void *);
void *memset(void *, int, size_t);
double sqrt(double), sin(double), pow(double, double), exp(double);
int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);
int pthread_mutex_lock(pthread_mutex_t *);
int pthread_mutex_unlock(pthread_mutex_t *);
int __libc_start_main(int (*)(int, char **, char **), int, char **, void (*)(void), void (*)(void), void (*)(void), void *);

static pthread_mutex_t mu;
static long total;
static __thread long mine = 5;

static void *work(void *arg) {
    long k = (long)arg, sum = 0;
    if (mine != 5) printf("BAD tls %ld\n", mine);
    mine = k;
    for (long n = 1; n <= 100000; n++) sum += n % 7;
    char *p = malloc(1000 + k); memset(p, (int)k, 1000 + k); sum += p[999]; free(p);
    pthread_mutex_lock(&mu); total += sum; pthread_mutex_unlock(&mu);
    return (void *)(mine * 10);
}

int main(int argc, char **argv) {
    printf("argc %d %s\n", argc, argc > 1 ? argv[1] : "-");
    printf("%d %5.2f %x %s %c %lu|%-4s|\n", -42, 3.14159, 0xbeef, "str", 'z', ~0ul, "ab");
    char buf[32]; snprintf(buf, sizeof buf, "%08.3f", 2.5);
    printf("snprintf %s\n", strcmp(buf, "0002.500") ? "BAD" : "ok");
    volatile double two = 2.0, one = 1.0, ten = 10.0;
    printf("libm %.6f %.6f %.1f %.6f\n", sqrt(two), sin(one), pow(two, ten), exp(one));
    char *big = malloc(8 << 20); big[0] = 1; big[(8 << 20) - 1] = 2;
    printf("malloc %s\n", big[0] + big[(8 << 20) - 1] == 3 ? "ok" : "BAD"); free(big);
    pthread_t t[4]; void *ret[4];
    for (long k = 0; k < 4; k++) if (pthread_create(&t[k], 0, work, (void *)(k + 1))) printf("BAD create\n");
    for (int k = 0; k < 4; k++) pthread_join(t[k], &ret[k]);
    for (long k = 0; k < 4; k++) if ((long)ret[k] != (k + 1) * 10) printf("BAD join %ld\n", (long)ret[k]);
    printf("threads total %ld main tls %ld\n", total, mine);
    printf("done\n");
    return 42;
}

/* the entry (as glibc's sysdeps/arm/start.S): r0 an atexit function from ld.so, argc and argv on the stack;
   __libc_start_main(main, argc, argv, init, fini, rtld_fini, stack_end) with the last three on the stack */
__asm__(".text\n.arm\n.globl _start\n.type _start,%function\n_start:\n  mov fp, #0\n  mov lr, #0\n  mov r5, r0\n  ldr r1, [sp]\n"
        "  add r2, sp, #4\n  mov r4, sp\n  bic sp, sp, #7\n  sub sp, sp, #16\n  mov r3, #0\n  str r3, [sp]\n  str r5, [sp, #4]\n"
        "  str r4, [sp, #8]\n  movw r0, #:lower16:main\n  movt r0, #:upper16:main\n  bl __libc_start_main\n  udf #0\n");
