/* tstate.h: a thread's state for a collector's stop, and the stop itself (runtime/k32_core.c SuspendThread; the design
   is written there). Included by k32_core.c after g_wl and wake(); `cc -DTSTATE_SELFTEST -x c runtime/tstate.h` builds
   its own selftest, which runs the handshake on real threads. */
#ifndef TSTATE_H
#define TSTATE_H
#ifdef TSTATE_SELFTEST
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
typedef struct pe2_ts pe2_ts;
static pthread_mutex_t g_wl = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_wc = PTHREAD_COND_INITIALIZER;
static void wake(void) { pthread_cond_broadcast(&g_wc); }
#endif
/* a thread's state for the collector's stop (SuspendThread below): guest = runs program code; poll = a stop is
   asked; hard = suspensions by the collector, how = 1 stopped by thread_suspend, 2 parked or in a native; port = its
   own send right to the thread; cpu = its lifted register file (arm64) */
struct pe2_ts { atomic_int guest; volatile uint32_t poll; int exited, hard, how; mach_port_t port; void *cpu; };
static pthread_mutex_t g_spm = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_spc = PTHREAD_COND_INITIALIZER;
static pthread_key_t g_tskey; static pthread_once_t g_tsonce = PTHREAD_ONCE_INIT;
static __thread pe2_ts *t_ts;
static void ts_gone(void *p) {
    pe2_ts *ts = p;
    pthread_mutex_lock(&g_wl); ts->exited = 1; atomic_store(&ts->guest, 0); mach_port_t pt = ts->port; ts->port = MACH_PORT_NULL;
    wake(); pthread_mutex_unlock(&g_wl);
    if (pt) mach_port_deallocate(mach_task_self(), pt);
    pthread_mutex_lock(&g_spm); pthread_cond_broadcast(&g_spc); pthread_mutex_unlock(&g_spm);
}
static void ts_key(void) { pthread_key_create(&g_tskey, ts_gone); }
static pe2_ts *ts_adopt(pe2_ts *ts) {
    if (!ts) ts = calloc(1, sizeof *ts);
    pthread_once(&g_tsonce, ts_key);
    pthread_mutex_lock(&g_wl); ts->port = mach_thread_self(); pthread_mutex_unlock(&g_wl);   /* a send right of its own */
    t_ts = ts; pthread_setspecific(g_tskey, ts);
    return ts;
}
pe2_ts *pe2_ts_self(void) { return t_ts ? t_ts : ts_adopt(0); }
volatile uint32_t *pe2_poll_word(void) { return &pe2_ts_self()->poll; }
void pe2_ts_cpu(void *cpu) { pe2_ts_self()->cpu = cpu; }
static int polled(const pe2_ts *ts) { return __atomic_load_n(&ts->poll, __ATOMIC_SEQ_CST) != 0; }
/* park until resumed, as a thread out of program code (guest 0: the stopper sees it as stopped) */
static void park(pe2_ts *ts) {
    pthread_mutex_lock(&g_spm);
    pthread_cond_broadcast(&g_spc);
    while (polled(ts)) pthread_cond_wait(&g_spc, &g_spm);
    pthread_mutex_unlock(&g_spm);
}
/* this thread goes back to program code (guest = g): it parks first while a stop is asked of it */
static void to_guest(pe2_ts *ts, int g) {
    for (;;) {
        atomic_store(&ts->guest, g);
        if (!g || !polled(ts)) return;
        atomic_store(&ts->guest, 0); park(ts);
    }
}
int pe2_native_enter(void) { pe2_ts *ts = t_ts; return ts ? atomic_exchange(&ts->guest, 0) : -1; }
void pe2_native_leave(int prev) { if (prev >= 0) to_guest(t_ts, prev); }
int pe2_guest_enter(void) { pe2_ts *ts = pe2_ts_self(); int prev = atomic_load(&ts->guest); to_guest(ts, 1); return prev; }
void pe2_guest_leave(int prev) { to_guest(t_ts, prev); }
/* a safepoint of lifted code (runtime/arm64/glue.c): its registers are already in its cpu_t */
void pe2_safepoint(void) { pe2_ts *ts = t_ts; if (ts && polled(ts)) { atomic_store(&ts->guest, 0); park(ts); to_guest(ts, 1); } }

/* stop another thread (g_wl held): ts->how = 1 stopped by thread_suspend in program code (x86-64), 2 parked or in a
   native. On arm64 this waits for the thread to reach a safepoint or a native; a thread that has not got there after
   5 s is named on stderr once, and waited for still (stopping it anywhere else would leave its registers inexact). */
static void stop(pe2_ts *ts) {
    __atomic_store_n(&ts->poll, 1, __ATOMIC_SEQ_CST);
#if defined(__x86_64__)
    if (atomic_load(&ts->guest) && ts->port && thread_suspend(ts->port) == KERN_SUCCESS) {
        if (atomic_load(&ts->guest)) { ts->how = 1; return; }
        thread_resume(ts->port);                   /* it had just gone into a native: it parks on its way back */
    }
#else
    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0); int said = 0;
    pthread_mutex_lock(&g_spm);
    while (atomic_load(&ts->guest) && !ts->exited) {
        struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl); dl.tv_nsec += 1000000;
        if (dl.tv_nsec >= 1000000000) { dl.tv_sec++; dl.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&g_spc, &g_spm, &dl);
        struct timespec t1; clock_gettime(CLOCK_MONOTONIC, &t1);
        if (!said && t1.tv_sec - t0.tv_sec >= 5) { said = 1; fprintf(stderr, "pe2: SuspendThread: thread port %u has not reached a safepoint in 5 s; still waiting\n", ts->port); }
    }
    pthread_mutex_unlock(&g_spm);
#endif
    ts->how = 2;
}
static void unstop(pe2_ts *ts) {
    __atomic_store_n(&ts->poll, 0, __ATOMIC_SEQ_CST);
#if defined(__x86_64__)
    if (ts->how == 1 && !ts->exited && ts->port) thread_resume(ts->port);
#endif
    ts->how = 0;
    pthread_mutex_lock(&g_spm); pthread_cond_broadcast(&g_spc); pthread_mutex_unlock(&g_spm);
}

#ifdef TSTATE_SELFTEST
/* the handshake on real threads: a "program" thread runs a loop with a safepoint at its back-edge (as lifted code
   does) and goes in and out of "natives"; the stopper is the collector */
static _Atomic uint64_t live;            /* the program thread's loop counter, as it runs */
static uint64_t file;                    /* the counter as stored at a safepoint (cpu_t's register file) */
static atomic_int mode, in_lock, quit;   /* mode 0: loop only; 1: also a native holding `heap` for 100 ms; 2: rapid natives */
static pthread_mutex_t heap = PTHREAD_MUTEX_INITIALIZER;
static pe2_ts *_Atomic prog;
static void *program(void *x) {
    (void)x; prog = pe2_ts_self(); int g = pe2_guest_enter(); uint64_t r = 0; unsigned k = 0;
    while (!quit) {
        r++; atomic_store_explicit(&live, r, memory_order_relaxed);
#if defined(__aarch64__)   /* lifted code polls at back-edges; x86-64's rewritten code does not (it is stopped where it is) */
        if (__builtin_expect(__atomic_load_n(&t_ts->poll, __ATOMIC_RELAXED), 0)) { file = r; pe2_safepoint(); }
#endif
        if (mode == 1 && ++k % 4096 == 0) {
            int p = pe2_native_enter(); pthread_mutex_lock(&heap); in_lock = 1; usleep(100000); in_lock = 0;
            pthread_mutex_unlock(&heap); pe2_native_leave(p); mode = 0;
        } else if (mode == 2 && ++k % 64 == 0) { int p = pe2_native_enter(); r += 0; pe2_native_leave(p); }
    }
    pe2_guest_leave(g);
    return 0;
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static int still(int ms) { uint64_t a = live; usleep(ms * 1000); return live == a; }
static int bad;
static void arm(const char *name, int ok, const char *got) { printf("%s%s%s%s\n", ok ? "ok    " : "FAIL  ", name, ok ? "" : "   ", ok ? "" : got); bad += !ok; }
static void stop_(pe2_ts *ts) { pthread_mutex_lock(&g_wl); ts->hard = 1; stop(ts); pthread_mutex_unlock(&g_wl); }
static void go_(pe2_ts *ts) { pthread_mutex_lock(&g_wl); ts->hard = 0; unstop(ts); pthread_mutex_unlock(&g_wl); }
int main(void) {
    alarm(30);                                       /* a hang is a failure, not a wait */
    char got[160]; pthread_t th; pthread_create(&th, 0, program, 0);
    while (!prog || live < 1000) usleep(1000);
    pe2_ts *ts = prog;
    stop_(ts); int st = still(50);
#if defined(__aarch64__)
    snprintf(got, sizeof got, "still %d, stored %llu, live %llu", st, (unsigned long long)file, (unsigned long long)live);
    arm("a thread in program code stops at its next safepoint: no progress while stopped, and its stored registers are its live ones", st && file == live, got);
#else
    snprintf(got, sizeof got, "still %d how %d", st, ts->how);
    arm("a thread in program code is stopped where it is (thread_suspend, x86-64): no progress while stopped", st && ts->how == 1, got);
#endif
    go_(ts); usleep(20000);
    arm("resumed, it runs again", !still(20), "");
    mode = 1; while (!in_lock) usleep(100);
    double t0 = now(); stop_(ts); double t1 = now();
    int took = pthread_mutex_trylock(&heap) == 0 ? 1 : (usleep(150000), pthread_mutex_lock(&heap) == 0);
    pthread_mutex_unlock(&heap); usleep(20000); st = still(50);
    snprintf(got, sizeof got, "stop took %.3f s, lock taken %d, still %d", t1 - t0, took, st);
    arm("a thread inside a native holding a lock (malloc's, the heap's) is not stopped there: the stop returns at once, the "
        "collector then takes that lock, and the thread parks on its way back to program code", t1 - t0 < 0.05 && took && st, got);
    go_(ts); usleep(20000);
    arm("resumed after parking, it runs again", !still(20), "");
    /* the control: stopping it anywhere, as before, leaves the lock held while it is stopped (the old hang) */
    mode = 1; while (!in_lock) usleep(100);
    mach_port_t pt = ts->port; thread_suspend(pt); usleep(200000);
    int held = pthread_mutex_trylock(&heap) != 0; if (!held) pthread_mutex_unlock(&heap);
    thread_resume(pt); while (mode == 1) usleep(1000);
    arm("control: stopped by thread_suspend inside that native instead, the lock stays held while it is stopped", held, "");
    mode = 2; int fails = 0;
    for (int i = 0; i < 300; i++) { stop_(ts); if (!still(1)) fails++; go_(ts); usleep(200); }
    snprintf(got, sizeof got, "%d of 300 stops saw it move", fails);
    arm("300 stops while it crosses in and out of natives every 64 iterations: every one holds it", fails == 0, got);
    quit = 1; pthread_join(th, 0);
    pthread_mutex_lock(&g_wl); int ex = ts->exited, np = ts->port == MACH_PORT_NULL; pthread_mutex_unlock(&g_wl);
    arm("a thread that ended is marked ended and has given back its own port right (SuspendThread then answers "
        "ERROR_ACCESS_DENIED, never a reused port)", ex && np, "");
    printf("tstate selftest: %s\n", bad ? "FAILED" : "all passed");
    return bad != 0;
}
#endif
#endif
