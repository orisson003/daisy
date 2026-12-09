/* Entering the program's code from native code (arm64). Included once, by w64/a64glue.c, and by the test
   tests/arm64/cbcall.py, which runs it against lifted callbacks without the rest of the runtime.

   Native code calls a function pointer with the arm64 convention: integer arguments in x0-x7 and floating point ones
   in d0-d7, each class numbered on its own. The program's function wants the Windows x64 convention: argument k in
   rcx/rdx/r8/r9 or, when it is floating point, xmm0-3, then the stack, by position. So a native entry has to know
   which positions are floating point. Two sources say so:
     - the callback's C type, where the runtime knows it (tools/a64thunks.py writes the mask for every typed callback
       parameter, and A64_FN call sites are all integer types);
     - the lifter, which records for each function of the program which of its argument positions it reads as floating
       point (pe2mac/lift_a64.py arg_kinds: an xmm argument register read before it is written while its integer twin
       is not, or a stack argument loaded into an xmm register). This is what an entry uses when nothing else is known:
       the fault path, and a64_cbm(p, A64_CB_SIG).
   Two ways in:
     - a direct entry (a64_cbm): one of a fixed run of native entry points (a64_cbslots), each bound to one program
       address and one mask. Calling it saves x0-x7 and d0-d7, puts each into its Windows position (a64_cb_args), runs
       the program's function on the lifted register file, and returns rax in x0 and xmm0 in d0/s0. No signal.
     - the fallback: a native call straight to the program's address faults (the program's pages are not executable),
       and the fault handler moves the call to a64_fault_tramp, which does the same as a slot with the lift-time mask.
       This is for pointers the runtime calls without converting them first; it costs a signal per call.

   The including file provides, before including this:
     A64_CBN, a64_cbtgt[A64_CBN], a64_cbslots          the slot count, each slot's program address, the slots
     static int a64_prog(uint64_t a)                   whether a is in the program's code (a lifted image)
     static const a64_mod64 *a64_code_at(uint64_t a)   the lifted module holding a (its block map and signatures), or 0
     static uint64_t run(fn, n, args, marker)          one call into the program; rax back, xmm0 left in t_x0
     a64_end, t_x0                                     the end marker of a call from native code; the last xmm0 */
#include <signal.h>
#include <sys/ucontext.h>

/* the lift-time signature of the program's function at a: bit k set = argument k is floating point. 0 when the lifter
   saw no floating point argument, or a is not a function start it recorded */
static unsigned a64_sig_fp(uint64_t a) {
    const a64_mod64 *m = a64_code_at(a);
    if (!m || !m->sig || !m->nsig) return 0;
    uint32_t lo = 0, hi = m->nsig;
    while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (m->sig[mid].orig < a) lo = mid + 1; else hi = mid; }
    return lo < m->nsig && m->sig[lo].orig == a ? m->sig[lo].kinds & 0xffu : 0;
}

/* ---------------------------------------------------------------- the fallback: a fault on the program's address */
static __thread unsigned long t_fault_calls;          /* how many calls came in this way (the test reads it) */
uint64_t a64_fault_call(uint64_t fn, const uint64_t *x, const uint64_t *d) {
    uint64_t a[8]; a64_cb_args(a64_sig_fp(fn), x, d, a);
    t_fault_calls++;
    return run(fn, 8, a, a64_end);
}
double a64_fault_x0(void) { return t_x0.g[0]; }       /* d0 on return: a double result, or a float in its low half */
void a64_fault_tramp(void);
__asm__(".text\n.p2align 2\n.globl _a64_fault_tramp\n_a64_fault_tramp:\n"
        " stp x29, x30, [sp, #-16]!\n mov x29, sp\n sub sp, sp, #128\n"
        " stp x0, x1, [sp]\n stp x2, x3, [sp, #16]\n stp x4, x5, [sp, #32]\n stp x6, x7, [sp, #48]\n"
        " stp d0, d1, [sp, #64]\n stp d2, d3, [sp, #80]\n stp d4, d5, [sp, #96]\n stp d6, d7, [sp, #112]\n"
        " mov x0, x16\n mov x1, sp\n add x2, sp, #64\n bl _a64_fault_call\n str x0, [sp]\n bl _a64_fault_x0\n ldr x0, [sp]\n"
        " add sp, sp, #128\n ldp x29, x30, [sp], #16\n ret\n");
/* from the fault handler: a jump to the program's code from ours runs as a call from here, then returns where the jump
   would have (x30 still holds the native caller's return address). 1 when the fault was that */
static int a64_entry_fault(siginfo_t *si, ucontext_t *uc) {
    uint64_t pc = uc->uc_mcontext->__ss.__pc;
    if ((uint64_t)(uintptr_t)si->si_addr != pc || !a64_prog(pc)) return 0;
    uc->uc_mcontext->__ss.__x[16] = pc; uc->uc_mcontext->__ss.__pc = (uint64_t)(uintptr_t)a64_fault_tramp;
    return 1;
}

/* ---------------------------------------------------------------- direct entries
   A function pointer of the program that our code will call (a typed callback parameter, a pointer kept in a
   structure and called later) is swapped for one of these native entry points first, which loads the program's
   address and makes the same call the fault handler would, without the fault. A signal costs microseconds and qsort
   calls its comparator once per comparison. The slots are fixed code (no executable memory is made at run time) and
   are never reused: a program has few distinct callbacks. When they run out the pointer stays as it was and the call
   takes the fault path. */
__asm__(".text\n.p2align 2\n.globl _a64_cbslots\n_a64_cbslots:\n"
        ".set a64cbn, 0\n.rept 4096\n movz x16, #a64cbn\n b La64cb\n.set a64cbn, a64cbn + 1\n.endr\n"
        "La64cb:\n b _a64_slot_tramp\n");
_Static_assert(A64_CBN == 4096, "the slot run above is 4096 entries");
/* a slot's call: x0-x7 and d0-d7 as the native caller left them; the slot's mask (bit k set = argument k is floating
   point) puts each in its Windows position */
static uint8_t a64_cbmask[A64_CBN];
uint64_t a64_slot_call(uint64_t i, const uint64_t *x, const uint64_t *d) {
    uint64_t a[8]; a64_cb_args(a64_cbmask[i], x, d, a);
    return run(a64_cbtgt[i], 8, a, a64_end);
}
__asm__(".text\n.p2align 2\n_a64_slot_tramp:\n"
        " stp x29, x30, [sp, #-16]!\n mov x29, sp\n sub sp, sp, #128\n"
        " stp x0, x1, [sp]\n stp x2, x3, [sp, #16]\n stp x4, x5, [sp, #32]\n stp x6, x7, [sp, #48]\n"
        " stp d0, d1, [sp, #64]\n stp d2, d3, [sp, #80]\n stp d4, d5, [sp, #96]\n stp d6, d7, [sp, #112]\n"
        " mov x0, x16\n mov x1, sp\n add x2, sp, #64\n bl _a64_slot_call\n str x0, [sp]\n bl _a64_fault_x0\n ldr x0, [sp]\n"
        " add sp, sp, #128\n ldp x29, x30, [sp], #16\n ret\n");
void *a64_cb(void *p) { return a64_cbm(p, 0); }
/* the slot for (p, mask), made on first use. One address can have two slots when it is called as two types (a typed
   parameter with floating point arguments, and an integer A64_FN): each keeps its own mask */
void *a64_cbm(void *p, unsigned mask) {
    static uint64_t key[2 * A64_CBN]; static uint16_t val[2 * A64_CBN]; static uint32_t used; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    uint64_t a = (uint64_t)(uintptr_t)p;
    if (!a || !a64_prog(a)) return p;                     /* ours, or null */
    uint8_t m = (uint8_t)(mask & A64_CB_SIG ? a64_sig_fp(a) : mask);
    unsigned h = (unsigned)((a >> 2) ^ (a >> 15) ^ m) & (2 * A64_CBN - 1);
    for (unsigned k = h;; k = (k + 1) & (2 * A64_CBN - 1)) {
        uint64_t q = __atomic_load_n(&key[k], __ATOMIC_ACQUIRE);
        if (q == a && a64_cbmask[val[k]] == m) return (char *)a64_cbslots + 8 * val[k];
        if (!q) break;
    }
    pthread_mutex_lock(&mu);
    void *r = p;
    for (unsigned k = h;; k = (k + 1) & (2 * A64_CBN - 1)) {
        if (key[k] == a && a64_cbmask[val[k]] == m) { r = (char *)a64_cbslots + 8 * val[k]; break; }
        if (key[k]) continue;
        if (used < A64_CBN) {
            a64_cbtgt[used] = a; a64_cbmask[used] = m; val[k] = (uint16_t)used;
            __atomic_store_n(&key[k], a, __ATOMIC_RELEASE);  /* published after its slot is filled */
            r = (char *)a64_cbslots + 8 * used++;
        }
        break;
    }
    pthread_mutex_unlock(&mu);
    return r;
}
