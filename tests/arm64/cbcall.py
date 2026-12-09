#!/usr/bin/env python3
"""cbcall.py: native code calling the program's callbacks with integer and floating point arguments (64-bit, arm64).

Three callbacks written as Windows x64 code (integer and double arguments in rcx/rdx/r8/r9 and xmm0-3, two more on
the stack) are lifted by pe2mac/lift_a64.py and linked with w64/a64entry.h, the runtime's way in from native code,
exactly as w64/a64glue.c includes it. Native arm64 functions (compiled on their own, so the calls follow the arm64
convention) then call each callback through:
  - a direct entry made with the callback's C type (the mask tools/a64thunks.py writes for a typed parameter),
  - a direct entry made with the lifter's reading of the function (a64_cbm(p, A64_CB_SIG)),
  - the fallback: a plain call to the program's address, which faults and is moved to the same call.
Each must give the value the arguments define; the direct entries must take no fault, and the fallback exactly one.
Controls: the integer-only mapping (the old behaviour) must come out wrong, and the lifter's argument table must
list what the code reads.
Run on an Apple silicon Mac with capstone:  cbcall.py <work dir>"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
R = os.path.dirname(os.path.dirname(HERE))
sys.dont_write_bytecode = True                   # no compiled copy of the tools left in the tree
sys.path.insert(0, R); sys.path.insert(0, HERE); sys.path.insert(0, os.path.join(R, 'tools'))
import capstone  # noqa: E402
from certify import macho_text  # noqa: E402
from a64thunks import fpmask, tokens  # noqa: E402
from pe2mac.lift_a64 import Lifter  # noqa: E402

BASE = 0x7300000000   # where the callbacks' code is mapped (readable, not executable: a direct call faults)

# Windows x64 callbacks, one per 64-byte slot
CALLBACKS = [
    # double f0(int a, double b, int c, double d) = a * b + c - d
    ('double ( * f ) ( int a , double b , int c , double d )',
     ['cvtsi2sd xmm0, ecx', 'mulsd xmm0, xmm1', 'cvtsi2sd xmm2, r8d', 'addsd xmm0, xmm2', 'subsd xmm0, xmm3', 'ret']),
    # int64_t f1(int64_t a, double b, int64_t c, double d) = a + c + (int64_t)(b * d)
    ('int64_t ( * f ) ( int64_t a , double b , int64_t c , double d )',
     ['lea rax, [rcx + r8]', 'mulsd xmm1, xmm3', 'cvttsd2si rdx, xmm1', 'add rax, rdx', 'ret']),
    # double f2(double a, int b, double c, int d, double e, int f) = a - b + c * d + e * f (e and f on the stack)
    ('double ( * f ) ( double a , int b , double c , int d , double e , int g )',
     ['cvtsi2sd xmm1, edx', 'subsd xmm0, xmm1', 'cvtsi2sd xmm3, r9d', 'mulsd xmm2, xmm3', 'addsd xmm0, xmm2',
      'movsd xmm1, qword ptr [rsp + 40]', 'cvtsi2sd xmm2, dword ptr [rsp + 48]', 'mulsd xmm1, xmm2', 'addsd xmm0, xmm1', 'ret']),
]

NATIVES = r'''
#include <stdint.h>
/* native callers, in a file of their own so each call is a real arm64 call through the pointer */
__attribute__((noinline)) double call0(double (*f)(int, double, int, double)) { return f(3, 2.5, 7, 0.25); }
__attribute__((noinline)) int64_t call1(int64_t (*f)(int64_t, double, int64_t, double)) { return f(100, 1.5, 20, 4.0); }
__attribute__((noinline)) double call2(double (*f)(double, int, double, int, double, int)) { return f(10.0, 3, 0.5, 4, 1.25, 8); }
'''

HARNESS = r'''
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>
#include "cb.h"
#include "a64.h"
#include "cases.h"
extern const a64_mod64 cb_mod;
double call0(double (*f)(int, double, int, double));
int64_t call1(int64_t (*f)(int64_t, double, int64_t, double));
double call2(double (*f)(double, int, double, int, double, int));

/* what w64/a64glue.c provides to w64/a64entry.h, cut down to one module, one thread and no exceptions */
#define A64_CBN 4096
uint64_t a64_cbtgt[A64_CBN];
void a64_cbslots(void);
static uint8_t a64_end[16];
static __thread xmm_t t_x0;
static cpu_t *g_cpu;
static int a64_prog(uint64_t a) { return a - CB_BASE < CB_SIZE; }
static const a64_mod64 *a64_code_at(uint64_t a) { return a64_prog(a) ? &cb_mod : 0; }
typedef void (*blk_t)(cpu_t *);
static blk_t block_at(uint64_t a) {
    uint32_t lo = 0, hi = cb_mod.count;
    while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (cb_mod.map[mid].orig < a) lo = mid + 1; else hi = mid; }
    return lo < cb_mod.count && cb_mod.map[lo].orig == a ? cb_mod.map[lo].fn : 0;
}
void a64_go(cpu_t *c) {
    for (;;) {
        blk_t f = block_at(c->eip);
        if (f) MUSTTAIL return f(c);
        if (c->eip == (uint64_t)(uintptr_t)a64_end) return;
        fprintf(stderr, "no code at %#llx\n", (unsigned long long)c->eip); exit(3);
    }
}
void a64_unimpl(cpu_t *c, greg_t a, const char *w) { fprintf(stderr, "not lifted at %#llx: %s\n", (unsigned long long)a, w); exit(4); }
void a64_trap(cpu_t *c, greg_t a, int k) { fprintf(stderr, "trap %d at %#llx\n", k, (unsigned long long)a); exit(5); }
void a64_cpuid(cpu_t *c) { a64_unimpl(c, 0, "cpuid"); }
uint64_t a64_rdtsc(void) { return 0; }
void a64_fx(cpu_t *c, int op) { a64_unimpl(c, 0, "x87"); }
static uint64_t run(uint64_t fn, int n, const uint64_t *args, const uint8_t *marker) {
    cpu_t *c = g_cpu; cpu_t save = *c;
    a64_frame(c, fn, n, args, (uint64_t)(uintptr_t)marker);   /* the frame a64glue.c's run builds */
    a64_go(c);
    uint64_t rax = c->r[0]; t_x0 = c->x[0];
    *c = save;
    return rax;
}
#include "a64entry.h"

static void on_fault(int s, siginfo_t *si, void *uc) {
    if (a64_entry_fault(si, uc)) return;
    static const char t[] = "a fault that is not a call into the program\n"; write(2, t, sizeof t - 1); _exit(6);
}
static int fails;
static void arm(const char *name, int ok, const char *got) { printf("%s %s: %s\n", ok ? "ok  " : "FAIL", name, got); fails += !ok; }
static char *fmt(const char *f, double v) { static char b[8][64]; static int k; char *p = b[k++ & 7]; snprintf(p, 64, f, v); return p; }

int main(void) {
    uint8_t *img = mmap((void *)CB_BASE, CB_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (img != (void *)CB_BASE) { printf("FAIL the callbacks' address %#llx is taken\n", (unsigned long long)CB_BASE); return 2; }
    memcpy(img, cb_code, sizeof cb_code);
    struct sigaction sa = {0}; sa.sa_sigaction = on_fault; sa.sa_flags = SA_SIGINFO | SA_NODEFER; sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0);
    if (posix_memalign((void **)&g_cpu, 64, sizeof *g_cpu)) return 2;
    memset(g_cpu, 0, sizeof *g_cpu); g_cpu->mxcsr = 0x1f80; g_cpu->fcw = 0x27f; for (int k = 0; k < 8; k++) g_cpu->ftag[k] = 1;
    uint8_t *stk = malloc(1 << 20); g_cpu->r[4] = (uint64_t)(uintptr_t)(stk + (1 << 20) - 64);
    const uint64_t F0 = CB_BASE, F1 = CB_BASE + 64, F2 = CB_BASE + 128;
    char b[160];

    /* the lifter's reading of each callback: the same masks as the C types */
    snprintf(b, sizeof b, "%#x %#x %#x (the types say %#x %#x %#x), %u listed", a64_sig_fp(F0), a64_sig_fp(F1), a64_sig_fp(F2),
             MASK0, MASK1, MASK2, cb_mod.nsig);
    arm("the lifter reads which arguments are floating point, stack ones too", a64_sig_fp(F0) == MASK0 && a64_sig_fp(F1) == MASK1 &&
        a64_sig_fp(F2) == MASK2, b);

    unsigned long f0 = t_fault_calls;
    void *e0 = a64_cbm((void *)(uintptr_t)F0, MASK0), *e1 = a64_cbm((void *)(uintptr_t)F1, MASK1), *e2 = a64_cbm((void *)(uintptr_t)F2, MASK2);
    double r0 = call0(e0); int64_t r1 = call1(e1); double r2 = call2(e2);
    arm("typed entry: double f(int 3, double 2.5, int 7, double 0.25) = 14.25", r0 == 14.25, fmt("%.17g", r0));
    snprintf(b, sizeof b, "%lld", (long long)r1);
    arm("typed entry: int64 f(int64 100, double 1.5, int64 20, double 4) = 126", r1 == 126, b);
    arm("typed entry: double f(10.0, 3, 0.5, 4, 1.25, 8) with two stack arguments = 19", r2 == 19.0, fmt("%.17g", r2));

    void *s0 = a64_cbm((void *)(uintptr_t)F0, A64_CB_SIG), *s2 = a64_cbm((void *)(uintptr_t)F2, A64_CB_SIG);
    double q0 = call0(s0), q2 = call2(s2);
    arm("entry from the lifter's reading: f0 = 14.25", q0 == 14.25, fmt("%.17g", q0));
    arm("entry from the lifter's reading: f2 = 19", q2 == 19.0, fmt("%.17g", q2));
    snprintf(b, sizeof b, "%lu faults", t_fault_calls - f0);
    arm("the direct entries took no fault", t_fault_calls == f0 && e0 != (void *)(uintptr_t)F0 && s2 != (void *)(uintptr_t)F2, b);

    unsigned long f1 = t_fault_calls;
    double p0 = call0((double (*)(int, double, int, double))(uintptr_t)F0);
    double p2 = call2((double (*)(double, int, double, int, double, int))(uintptr_t)F2);
    snprintf(b, sizeof b, "%.17g and %.17g, %lu faults", p0, p2, t_fault_calls - f1);
    arm("fallback: a plain call to the program's address faults once and gives 14.25 and 19", p0 == 14.25 && p2 == 19.0 && t_fault_calls - f1 == 2, b);

    void *z0 = a64_cbm((void *)(uintptr_t)F0, 0);
    double c0 = call0(z0);
    snprintf(b, sizeof b, "%.17g (a separate entry: %s)", c0, z0 != e0 ? "yes" : "no");
    arm("control: the integer-only entry of the same function comes out wrong", c0 != 14.25 && z0 != e0, b);
    printf(fails ? "FAIL %d\n" : "PASS\n", fails);
    return fails ? 1 : 0;
}
'''


def main():
    work = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else 'cbcall'); os.makedirs(work, exist_ok=True)
    src, obj = os.path.join(work, 'cb.s'), os.path.join(work, 'cb.o')
    with open(src, 'w') as f:
        f.write('.intel_syntax noprefix\n.text\n')
        for _, body in CALLBACKS:
            f.write('.p2align 6\n' + ''.join(t + '\n' for t in body))
    r = subprocess.run(['clang', '-target', 'x86_64-apple-macos11', '-c', src, '-o', obj], capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(r.stderr[-2000:])
    code = bytes(macho_text(obj)).ljust(64 * len(CALLBACKS), b'\xcc')

    class PE:
        base, img = BASE, code

    class RW:
        """what the lifter reads from a discovered module: each slot a function start, decoded up to its ret"""
        cs = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        pe, import_targets = PE, ()

        def __init__(self):
            self.cs.detail = True
            self.insns, self.entries = {}, set()
            for k in range(len(CALLBACKS)):
                a = 64 * k; self.entries.add(a)
                for i in self.cs.disasm(code[a:a + 64], BASE + a):
                    self.insns[i.address - BASE] = i
                    if i.mnemonic == 'ret':
                        break

    lf = Lifter(RW(), 64)
    out = os.path.join(work, 'lifted')
    files = lf.emit('cb', out)
    if lf.unimpl:
        raise SystemExit(f'not lifted: {dict(lf.unimpl)}')
    masks = [fpmask(tokens(t), 'f') for t, _ in CALLBACKS]
    with open(os.path.join(out, 'cases.h'), 'w') as f:
        f.write(f'#define CB_BASE {BASE:#x}ull\n#define CB_SIZE {max(0x4000, len(code)):#x}ull\n')
        f.write(''.join(f'#define MASK{k} {m:#x}u\n' for k, m in enumerate(masks)))
        f.write('static const uint8_t cb_code[] = {' + ', '.join(str(x) for x in code) + '};\n')
    open(os.path.join(work, 'harness.c'), 'w').write(HARNESS)
    open(os.path.join(work, 'natives.c'), 'w').write(NATIVES)
    exe = os.path.join(work, 'cbcall')
    cmd = ['clang', '-arch', 'arm64', '-O1', '-w', '-fno-strict-aliasing', '-I', out, '-I', os.path.join(R, 'w64'),
           '-I', os.path.join(R, 'runtime', 'arm64'), os.path.join(work, 'harness.c'), os.path.join(work, 'natives.c')] + \
          [p for p in files if p.endswith('.c')] + ['-o', exe]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
    if r.returncode:
        raise SystemExit(r.stderr[-3000:])
    r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    sys.stdout.write(r.stdout); sys.stderr.write(r.stderr[-2000:])
    if r.returncode and 'PASS' not in r.stdout and 'FAIL' not in r.stdout:
        print(f'FAIL the test program exited with {r.returncode}')
    return 0 if r.returncode == 0 else 1


if __name__ == '__main__':
    sys.exit(main())
