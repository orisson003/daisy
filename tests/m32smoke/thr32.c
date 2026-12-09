/* thr32: a 32-bit Windows console program for the smoke of the 32-bit runtime (tests/m32smoke/run.sh). It imports
   mono-2.0-bdwgc.dll (a stub built beside it), which is what turns on the runtime's real thread stop for a collector
   (runtime/k32_core.c SuspendThread), and then does what Boehm's collector does to every other thread: SuspendThread,
   GetThreadContext, ResumeThread. Each line is "ok <what>" or "FAIL <what>"; the last says how many failed.
   Exercises: CreateThread and the thread start callback, the stop handshake against a thread in a tight loop (arm64:
   a safepoint at the loop's back-edge) and against one crossing in and out of natives, GetThreadContext's esp and
   eip, SuspendThread on a thread that has ended (ERROR_ACCESS_DENIED), callbacks from a native (qsort's comparator,
   a vectored exception handler), and SEH: RaiseException caught by a vectored handler and by a frame handler on the
   fs:[0] chain. */
typedef unsigned int DWORD, UINT; typedef void *HANDLE; typedef __SIZE_TYPE__ size_t;
#define WINAPI __stdcall
#define IMP __declspec(dllimport)
int printf(const char *, ...);
void qsort(void *, size_t, size_t, int (*)(const void *, const void *));
IMP HANDLE WINAPI CreateThread(void *, size_t, DWORD (WINAPI *)(void *), void *, DWORD, DWORD *);
IMP DWORD WINAPI SuspendThread(HANDLE);
IMP DWORD WINAPI ResumeThread(HANDLE);
IMP int WINAPI GetThreadContext(HANDLE, void *);
IMP DWORD WINAPI GetLastError(void);
IMP void WINAPI Sleep(DWORD);
IMP DWORD WINAPI WaitForSingleObject(HANDLE, DWORD);
IMP int WINAPI CloseHandle(HANDLE);
IMP DWORD WINAPI GetTickCount(void);
IMP void WINAPI RaiseException(DWORD, DWORD, DWORD, const void *);
IMP void *WINAPI AddVectoredExceptionHandler(UINT, long (WINAPI *)(void *));
IMP void WINAPI ExitProcess(UINT);
IMP int mono_stub_present(void);                       /* the stub "Mono runtime" (stub_mono.c) */

static volatile unsigned live, quit, mode, stackmark;
static int fails;
static void check(int ok, const char *what) { printf("%s %s\n", ok ? "ok" : "FAIL", what); fails += !ok; }

static DWORD WINAPI worker(void *arg) {
    volatile unsigned here = 0; stackmark = (unsigned)(size_t)&here; (void)arg;
    unsigned x = 1;
    while (!quit) {
        x = x * 1103515245u + 12345u; live++;                   /* a tight loop: its back-edge is a safepoint */
        if (mode && (live & 63) == 0) x ^= GetTickCount();     /* in and out of a native */
    }
    return x & 1;
}
static int still(DWORD ms) { unsigned a = live; Sleep(ms); return live == a; }
static int cmp(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }
static volatile int veh_seen, frame_seen;
static long WINAPI veh(void *ptrs) {
    unsigned code = **(unsigned **)ptrs;
    if (code == 0xE0000001u) { veh_seen++; return -1; }       /* EXCEPTION_CONTINUE_EXECUTION */
    return 0;                                                  /* EXCEPTION_CONTINUE_SEARCH */
}
static int __cdecl frame_handler(unsigned *rec, void *frame, void *ctx, void *disp) {
    (void)frame; (void)ctx; (void)disp;
    if (rec[0] == 0xE0000002u) { frame_seen++; return 0; }    /* ExceptionContinueExecution */
    return 1;
}
static void raise_in_frame(void) {
    unsigned reg[2]; reg[1] = (unsigned)(size_t)frame_handler;
    __asm__ volatile("movl %%fs:0, %%eax; movl %%eax, (%0); movl %0, %%fs:0" :: "r"(reg) : "eax", "memory");
    RaiseException(0xE0000002u, 0, 0, 0);
    __asm__ volatile("movl (%0), %%eax; movl %%eax, %%fs:0" :: "r"(reg) : "eax", "memory");
}

void mainCRTStartup(void) {
    check(mono_stub_present() == 1, "the stub Mono runtime is loaded (the runtime's real thread stop is on)");
    HANDLE h = CreateThread(0, 0, worker, 0, 0, 0);
    while (live < 100000) Sleep(1);
    check(SuspendThread(h) == 0, "SuspendThread on a running thread returns its previous count, 0");
    check(still(50), "a thread in a tight loop makes no progress while suspended");
    unsigned ctx[179]; ctx[0] = 0x10007;
    int got = GetThreadContext(h, ctx);
    unsigned esp = ctx[0xc4 / 4], eip = ctx[0xb8 / 4];
    check(got && esp && esp <= stackmark + 4096 && stackmark - esp < (2u << 20), "GetThreadContext: esp is on the thread's own stack, at or below its frame");
    check(eip != 0, "GetThreadContext: eip is set");
    check(ResumeThread(h) == 1, "ResumeThread returns the previous count, 1");
    check(!still(50), "resumed, it runs again");
    mode = 1; int held = 0;
    for (int i = 0; i < 200; i++) { SuspendThread(h); held += still(2); ResumeThread(h); }
    check(held == 200, "200 suspensions while it crosses in and out of a native every 64 iterations: every one holds");
    quit = 1; WaitForSingleObject(h, 0xffffffff); Sleep(20);
    DWORD r = SuspendThread(h), e = GetLastError();
    check(r == 0xffffffffu && e == 5, "SuspendThread on a thread that has ended: -1 and ERROR_ACCESS_DENIED");
    CloseHandle(h);
    int v[8] = {5, 3, 8, 1, 7, 2, 6, 4}; qsort(v, 8, sizeof *v, cmp);
    int sorted = 1; for (int i = 0; i < 8; i++) sorted &= v[i] == i + 1;
    check(sorted, "qsort calls back into the program (a callback from a native)");
    AddVectoredExceptionHandler(1, veh);
    RaiseException(0xE0000001u, 0, 0, 0);
    check(veh_seen == 1, "RaiseException is caught by a vectored handler, and execution continues");
    raise_in_frame();
    check(frame_seen == 1, "RaiseException is caught by a frame handler on the fs:[0] chain, and execution continues");
    printf("thr32: %d failed\n", fails);
    ExitProcess(fails != 0);
}
