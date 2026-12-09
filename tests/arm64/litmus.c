/* Memory-order litmus tests for the arm64 lifter (DAISY_A64_ORDER, docs/ARM64.md 2). Built as a 32-bit and a 64-bit
   Windows program (tests/arm64/build.sh), converted and run many times by tests/arm64/litmus.sh.

   x86 is TSO: stores become visible in program order, and no access passes an older load; the one reordering is a
   load passing an older store to another address (the store buffer). Every shared access below is a plain
   mov (volatile, no lock prefix): only the lifter's memory order policy keeps it in x86's order on arm64. The two
   threads meet at a barrier made of locked instructions before and after every round, so each round starts together.

   Each test prints how often it saw the outcome x86 forbids. Values are tagged with the round number, so nothing is
   reset between rounds (a reset would be one more store to order).
     MP       message passing: data then flag; a reader that sees this round's flag must see this round's data
     MP16     the same with the data written and read as one 16-byte SSE access (movdqa)
     LB       load buffering: each thread loads one location then stores the other; both loads seeing the other
              thread's store of this round is forbidden
     2+2W     each thread stores both locations in opposite order; ending with each location holding the value
              stored first by its thread is forbidden
     LOCK     a spinlock taken with xchg and released with a plain mov; a plain increment inside must never be lost
     MPSTACK  MP whose flag lives on the reader's stack (written through a pointer by the writer, read by the reader
              through esp/rsp): forbidden on x86, but DAISY_A64_ORDER=nostack does not order it (informational)
   Positive control (witness, allowed on x86 and expected to be seen): SB, store buffering. Each thread stores one
   location then loads the other; both loads missing the other's store shows the threads really overlap and the
   harness can see a reordering. It is not a failure in any policy. */
int printf(const char *, ...);
__declspec(dllimport) void *__stdcall CreateThread(void *, __SIZE_TYPE__, unsigned long (__stdcall *)(void *), void *, unsigned, unsigned *);
__declspec(dllimport) unsigned __stdcall WaitForSingleObject(void *, unsigned);
__declspec(dllimport) int __stdcall CloseHandle(void *);
__declspec(dllimport) void __stdcall ExitProcess(unsigned);

#ifndef ROUNDS
#define ROUNDS 200000
#endif
typedef long long v2 __attribute__((vector_size(16)));

/* the barrier: locked instructions only (lock xadd, xchg), so it needs no help from the order policy and its spin
   cannot be hoisted out of the loop by the compiler that builds the lifted code */
static volatile long bar_n, bar_gen;
static void barrier(void) {
    long g = __atomic_fetch_add(&bar_gen, 0, __ATOMIC_SEQ_CST);
    if (__atomic_fetch_add(&bar_n, 1, __ATOMIC_SEQ_CST) == 1) {
        __atomic_exchange_n(&bar_n, 0, __ATOMIC_SEQ_CST);
        __atomic_fetch_add(&bar_gen, 1, __ATOMIC_SEQ_CST);
    } else {
        while (__atomic_fetch_add(&bar_gen, 0, __ATOMIC_SEQ_CST) == g) { }
    }
}

/* shared locations, each on its own 64-byte line (a shared line would hide some reorderings) */
static struct { volatile long v; char pad[60]; } X, Y, DATA, FLAG, CNT, LCK;
static struct { volatile v2 v; char pad[48]; } __attribute__((aligned(64))) D16;
static volatile long *volatile stack_flag;   /* the reader's stack slot, published once before the rounds */
static volatile long r_lb[2], r_sb[2];
static long bad_mp, bad_mp16, bad_lb, bad_2w, bad_stack, wit_sb, wit_mp;
enum { T_MP, T_MP16, T_LB, T_2W, T_LOCK, T_SB, T_STACK, T_N };
static const char *const NAMES[T_N] = { "MP", "MP16", "LB", "2+2W", "LOCK", "SB", "MPSTACK" };

static void lock(void) { while (__atomic_exchange_n(&LCK.v, 1, __ATOMIC_SEQ_CST)) { } }   /* xchg: locked on x86 */
static void unlock(void) { LCK.v = 0; }                                                     /* plain mov release */

/* thread 1 of each test; thread 0 is run_tests below */
static void t1_round(int t, long i, volatile long *my_stack) {
    switch (t) {
    case T_MP: { long f = FLAG.v; long d = DATA.v; if (d < f) bad_mp++; if (f == i) wit_mp++; break; }
    case T_MP16: { long f = FLAG.v; v2 d = D16.v; if (d[0] < f || d[1] < f) bad_mp16++; break; }
    case T_LB: { long r = Y.v; X.v = i; r_lb[1] = r; break; }
    case T_2W: { Y.v = 2 * i + 1; X.v = 2 * i + 1; break; }
    case T_LOCK: { lock(); CNT.v = CNT.v + 1; unlock(); break; }
    case T_SB: { Y.v = i; r_sb[1] = X.v; break; }
    case T_STACK: { long f = *my_stack; long d = DATA.v; if (d < f) bad_stack++; break; }
    }
}

static void t0_round(int t, long i) {
    switch (t) {
    case T_MP: DATA.v = i; FLAG.v = i; break;
    case T_MP16: D16.v = (v2){ i, i }; FLAG.v = i; break;
    case T_LB: { long r = X.v; Y.v = i; r_lb[0] = r; break; }
    case T_2W: X.v = 2 * i; Y.v = 2 * i; break;
    case T_LOCK: lock(); CNT.v = CNT.v + 1; unlock(); break;
    case T_SB: X.v = i; r_sb[0] = Y.v; break;
    case T_STACK: DATA.v = i; *stack_flag = i; break;
    }
}

static unsigned long __stdcall thread1(void *arg) {
    volatile long mine = 0;   /* MPSTACK's flag: read here through the stack pointer */
    (void)arg;
    stack_flag = &mine;
    barrier();
    for (int t = 0; t < T_N; t++) {
        for (long i = 1; i <= ROUNDS; i++) {
            barrier();
            t1_round(t, i, &mine);
            barrier();
            barrier();   /* thread 0 checks the round between these two */
        }
    }
    return 0;
}

int main(void) {
    void *h = CreateThread(0, 0, thread1, 0, 0, 0);
    if (!h) { printf("litmus: CreateThread failed\n"); return 2; }
    barrier();
    long seen[T_N] = { 0 };
    for (int t = 0; t < T_N; t++) {
        DATA.v = FLAG.v = X.v = Y.v = CNT.v = 0; D16.v = (v2){ 0, 0 }; *stack_flag = 0;
        for (long i = 1; i <= ROUNDS; i++) {
            barrier();
            t0_round(t, i);
            barrier();
            if (t == T_LB && r_lb[0] == i && r_lb[1] == i) bad_lb++;
            if (t == T_2W && X.v == 2 * i && Y.v == 2 * i + 1) bad_2w++;
            if (t == T_SB && r_sb[0] < i && r_sb[1] < i) wit_sb++;
            barrier();
        }
        seen[t] = t == T_MP ? bad_mp : t == T_MP16 ? bad_mp16 : t == T_LB ? bad_lb : t == T_2W ? bad_2w :
                  t == T_LOCK ? 2L * ROUNDS - CNT.v : t == T_SB ? wit_sb : bad_stack;
    }
    WaitForSingleObject(h, 0xffffffffu);
    CloseHandle(h);
    int fail = 0;
    for (int t = 0; t < T_N; t++) {
        if (t == T_SB)
            printf("witness %-8s %ld of %d rounds (allowed on x86; nonzero shows the threads overlap)\n", NAMES[t], seen[t], ROUNDS);
        else if (t == T_STACK)
            printf("info    %-8s %ld of %d rounds forbidden (x86 forbids it; the nostack policy does not order it)\n", NAMES[t], seen[t], ROUNDS);
        else {
            printf("%s %-8s %ld of %d rounds forbidden\n", seen[t] ? "FAIL   " : "ok     ", NAMES[t], seen[t], ROUNDS);
            fail |= seen[t] != 0;
        }
    }
    printf("MP reader saw the same round's flag %ld times (concurrency witness)\n", wit_mp);
    printf("litmus: %s\n", fail ? "FAIL" : "PASS");
    return fail;
}

void mainCRTStartup(void) { ExitProcess((unsigned)main()); }
