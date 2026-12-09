/* Windows x64 exceptions: frames are walked with each module's own .pdata, handlers are the program's own. */
#include "w64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/ucontext.h>
typedef struct { uint8_t b[0x4d0]; } __attribute__((aligned(16))) ctx_t;
#define C64(c, o) (*(uint64_t *)((c)->b + (o)))
#define REG(c, n) C64(c, 0x78 + 8 * (n))
#define RSP(c) C64(c, 0x98)
#define RIP(c) C64(c, 0xf8)
#define XMM(c, n) ((c)->b + 0x1a0 + 16 * (n))
typedef struct rec { uint32_t code, flags; struct rec *next; uint64_t addr; uint32_t n, pad; uint64_t info[15]; } rec_t;
typedef struct { uint32_t b, e, u; } rtf;
typedef struct { uint64_t pc, base; const rtf *fe; uint64_t frame, target_ip; ctx_t *ctx; uint64_t handler; void *data, *hist; uint32_t scope, fill; } disp_t;
extern uint8_t w64_tramp_ret[]; void w64_restore(ctx_t *) __attribute__((noreturn));
uint64_t w64_call_handler(uint64_t fn, const void *a, uint64_t b, void *c, void *d, ctx_t *resume);
void w64_fault_entry(void);
const w64_mod *w64_mod_at(uint64_t a);

static pthread_rwlock_t g_ftl = PTHREAD_RWLOCK_INITIALIZER;   /* guards g_ft, g_dyn and g_veh: programs change them from any thread */
static struct { const void *t; uint32_t n; uint64_t base; } g_ft[64]; static int g_nft;   /* tables a program registers itself */
static struct { uint64_t lo, hi, base; WINAPI64 const rtf *(*f)(uint64_t, void *); void *ctx; const rtf *t; uint32_t n; } g_dyn[256]; static int g_ndyn; static pthread_mutex_t g_dynm = PTHREAD_MUTEX_INITIALIZER;
/* called with g_ftl read-locked; a callback runs unlocked, since it may register tables itself */
static const rtf *dyn(uint64_t pc, uint64_t *base) { for (int i = 0; i < g_ndyn; i++) if (pc >= g_dyn[i].lo && pc < g_dyn[i].hi) { *base = g_dyn[i].base; if (g_dyn[i].f) { WINAPI64 const rtf *(*f)(uint64_t, void *) = g_dyn[i].f; void *c = g_dyn[i].ctx; pthread_rwlock_unlock(&g_ftl); const rtf *r = f(pc, c); pthread_rwlock_rdlock(&g_ftl); return r; } for (uint32_t k = 0; k < g_dyn[i].n; k++) if (pc - *base >= g_dyn[i].t[k].b && pc - *base < g_dyn[i].t[k].e) return &g_dyn[i].t[k]; } return 0; }
static int dynadd(uint64_t lo, uint64_t hi, void *f, void *ctx, const void *t, uint32_t n) { pthread_rwlock_wrlock(&g_ftl); int i = 0; while (i < g_ndyn && g_dyn[i].hi) i++; if (i < 256) { g_dyn[i].base = lo; g_dyn[i].f = f; g_dyn[i].ctx = ctx; g_dyn[i].t = t; g_dyn[i].n = n; g_dyn[i].lo = lo; g_dyn[i].hi = hi; if (i == g_ndyn) g_ndyn++; } pthread_rwlock_unlock(&g_ftl); return i; }
W64(KERNEL32, RtlInstallFunctionTableCallback, uint8_t, uint64_t id, uint64_t base, uint32_t len, void *f, void *ctx, void *dll) { return dynadd(base, base + len, f, ctx, 0, 0) < 256; }
W64(KERNEL32, RtlAddGrowableFunctionTable, uint32_t, void **h, const void *t, uint32_t n, uint32_t mx, uint64_t lo, uint64_t hi) { int i = dynadd(lo, hi, 0, 0, t, n); *h = (void *)(uint64_t)(i + 1); return i < 256 ? 0 : 0xc0000017u; }
W64(KERNEL32, RtlGrowFunctionTable, void, uint64_t h, uint32_t n) { pthread_rwlock_wrlock(&g_ftl); if (h && h <= 256) g_dyn[h - 1].n = n; pthread_rwlock_unlock(&g_ftl); }
W64(KERNEL32, RtlDeleteGrowableFunctionTable, void, uint64_t h) { pthread_rwlock_wrlock(&g_ftl); if (h && h <= 256) g_dyn[h - 1].hi = 0; pthread_rwlock_unlock(&g_ftl); }
static struct { uint64_t f; } g_veh[16]; static int g_nveh;
W64(KERNEL32, AddVectoredExceptionHandler, void *, uint32_t first, uint64_t f) { pthread_rwlock_wrlock(&g_ftl); if (g_nveh == 16) { pthread_rwlock_unlock(&g_ftl); return 0; } if (first) { memmove(g_veh + 1, g_veh, sizeof *g_veh * g_nveh); g_veh[0].f = f; } else g_veh[g_nveh].f = f; g_nveh++; pthread_rwlock_unlock(&g_ftl); return (void *)f; }
W64(KERNEL32, RemoveVectoredExceptionHandler, uint32_t, uint64_t f) { int r = 0; pthread_rwlock_wrlock(&g_ftl); for (int i = 0; i < g_nveh; i++) if (g_veh[i].f == f) { memmove(g_veh + i, g_veh + i + 1, sizeof *g_veh * (--g_nveh - i)); r = 1; break; } pthread_rwlock_unlock(&g_ftl); return r; }
static const rtf *lookup(uint64_t pc, uint64_t *base) {
    pthread_rwlock_rdlock(&g_ftl);
    if (g_ndyn) { const rtf *d = dyn(pc, base); if (d) { pthread_rwlock_unlock(&g_ftl); return d; } }
    for (int i = 0; i < g_nft; i++) for (uint32_t k = 0; k < g_ft[i].n; k++) { const rtf *f = (const rtf *)g_ft[i].t + k; if (pc - g_ft[i].base >= ((uint32_t *)f)[0] && pc - g_ft[i].base < ((uint32_t *)f)[1]) { *base = g_ft[i].base; pthread_rwlock_unlock(&g_ftl); return f; } }
    pthread_rwlock_unlock(&g_ftl);
    const w64_mod *m = w64_mod_at(pc); if (!m) { *base = 0; return 0; }
    *base = m->base; uint32_t r = pc - m->base;
    const uint32_t *nt = (void *)(m->base + *(uint32_t *)(m->base + 0x3c)), rva = nt[(24 + 112 + 24) / 4], n = nt[(24 + 112 + 28) / 4] / 12;
    const rtf *t = (void *)(m->base + rva); uint32_t lo = 0, hi = rva ? n : 0;
    while (lo < hi) { uint32_t k = (lo + hi) / 2; if (r < t[k].b) hi = k; else if (r >= t[k].e) lo = k + 1; else {
        const rtf *f = &t[k]; if (f->u & 1) f = (void *)(m->base + (f->u & ~1u)); return f; } }
    return 0;
}
/* Undo one function's prologue in *c. Returns its handler when it wants one of `want`; establisher frame in *frame. */
static uint64_t vunwind(uint32_t want, uint64_t base, uint64_t pc, const rtf *f, ctx_t *c, void **data, uint64_t *frame) {
    uint64_t handler = 0; const rtf *top = f; int first = 1; *frame = RSP(c);
    for (;;) {
        const uint8_t *u = (void *)(base + f->u); uint32_t ver_fl = u[0], fl = ver_fl >> 3, prolog = u[1], n = u[2], fr = u[3] & 15, fo = (u[3] >> 4) * 16;
        uint32_t off = first ? (uint32_t)(pc - base - f->b) : 0xffffffff; const uint16_t *k = (void *)(u + 4);
        int in_prolog = first && off < prolog; uint64_t fbase = RSP(c);
        if (fr) { int set = !in_prolog; for (uint32_t i = 0; i < n && !set; i++) if (((k[i] >> 8) & 15) == 3 && off >= (k[i] & 255)) set = 1;
            if (set) fbase = REG(c, fr) - fo; }
        if (first) *frame = fbase;
        for (uint32_t i = 0; i < n;) {
            uint32_t co = k[i] & 255, op = (k[i] >> 8) & 15, in = k[i] >> 12, slots = 1;
            uint32_t s1 = i + 1 < n ? k[i + 1] : 0, s2 = i + 2 < n ? (uint32_t)k[i + 2] << 16 | s1 : 0;
            if (op == 1) slots = in ? 3 : 2; else if (op == 4 || op == 8) slots = 2; else if (op == 5 || op == 9) slots = 3;
            if (off >= co) switch (op) {
                case 0: REG(c, in) = *(uint64_t *)RSP(c); RSP(c) += 8; break;
                case 1: RSP(c) += in ? s2 : s1 * 8; break;
                case 2: RSP(c) += in * 8 + 8; break;
                case 3: RSP(c) = REG(c, fr) - fo; break;
                case 4: REG(c, in) = *(uint64_t *)(fbase + s1 * 8); break;
                case 5: REG(c, in) = *(uint64_t *)(fbase + s2); break;
                case 6: break;
                case 8: memcpy(XMM(c, in), (void *)(fbase + s1 * 16), 16); break;
                case 9: memcpy(XMM(c, in), (void *)(fbase + s2), 16); break;
                case 10: { uint64_t s = RSP(c) + in * 8; RIP(c) = *(uint64_t *)s; RSP(c) = *(uint64_t *)(s + 24); *data = 0; return 0; }
                default: fprintf(stderr, "w64: unwind code %u not handled\n", op); abort();
            }
            i += slots;
        }
        const uint32_t *tail = (void *)(u + 4 + ((n + 1) & ~1u) * 2);
        if (fl & 4) { f = (const rtf *)tail; first = 0; (void)top; continue; }
        if ((fl & want) && !in_prolog) { handler = base + tail[0]; *data = (void *)(tail + 1); }
        break;
    }
    RIP(c) = *(uint64_t *)RSP(c); RSP(c) += 8;
    return handler;
}
/* One step: 1 = walked (handler may be set), 0 = left Windows code */
static int step(uint32_t want, ctx_t *c, disp_t *d, uint64_t *handler) {
    *handler = 0;
    while (RIP(c) == (uint64_t)w64_tramp_ret) { ctx_t t = **(ctx_t **)(RSP(c) + 0x28); *c = t; }
    d->pc = RIP(c); d->fe = lookup(d->pc, &d->base);
    if (!d->base) return 0;
    if (!d->fe) { d->frame = RSP(c); RIP(c) = *(uint64_t *)RSP(c); RSP(c) += 8; return 1; }
    *handler = d->handler = vunwind(want, d->base, d->pc, d->fe, c, &d->data, &d->frame);
    return 1;
}
static uint64_t g_filter;
static void unhandled(rec_t *r, ctx_t *c) {
    if (g_filter) { void *p[2] = {r, c}; if ((int)w64_call_handler(g_filter, p, 0, 0, 0, c) == -1) w64_restore(c); }
    const w64_mod *m = w64_mod_at(r->addr);
    fprintf(stderr, "w64: UNHANDLED exception %#x at %#llx (%s+%#llx)", r->code, r->addr, m ? m->name : "?", m ? r->addr - m->base : 0);
    for (uint32_t i = 0; i < r->n && i < 4; i++) fprintf(stderr, " %#llx", r->info[i]);
    if (r->code == 0xc06d007e || r->code == 0xc06d007f) { uint64_t *d = (uint64_t *)r->info[0]; fprintf(stderr, " delay-loaded %s", (char *)d[3]); if (d[4] & 0xffffffff) fprintf(stderr, " %s", (char *)d[5]); }
    fputs("\nw64: stack", stderr); ctx_t t = *c; disp_t dd = {0}; uint64_t hh; for (int i = 0; i < 14 && step(1, &t, &dd, &hh); i++) { const w64_mod *q = w64_mod_at(RIP(&t)); if (!q) break; fprintf(stderr, " %s+%#llx", q->name, RIP(&t) - q->base); }
    fputc('\n', stderr); fflush(0); _exit(71);
}
/* the last C++ throw on this thread (MSVC: 0xe06d7363 with ThrowInfo and image base), so terminate() can say what
   was in flight and where it came from: a terminate() with no name is otherwise a dead end */
static __thread struct { uint64_t addr, ti, base; } t_cxx;
void w64_last_cxx(char *o, int n) {
    o[0] = 0; if (!t_cxx.ti) return; const w64_mod *m = w64_mod_at(t_cxx.addr); const char *ty = "?";
    const uint32_t *ti = (const uint32_t *)t_cxx.ti; if (t_cxx.base && ti[3]) { const uint32_t *cta = (const uint32_t *)(t_cxx.base + ti[3]); if (cta[0] && cta[1]) { const uint32_t *ct = (const uint32_t *)(t_cxx.base + cta[1]); if (ct[1]) ty = (const char *)(t_cxx.base + ct[1] + 16); } }
    snprintf(o, n, "C++ exception %s thrown at %s+%#llx", ty, m ? m->name : "?", m ? t_cxx.addr - m->base : t_cxx.addr);
}
__attribute__((noreturn)) void w64_dispatch(ctx_t *orig, rec_t *r) {
    if (r->code == 0xe06d7363 && r->n >= 4 && r->info[2]) { t_cxx.addr = r->addr; t_cxx.ti = r->info[2]; t_cxx.base = r->info[3]; }
    if (getenv("W64_EXC")) { const w64_mod *em = w64_mod_at(r->addr); fprintf(stderr, "w64: exception %#x at %#llx (%s+%#llx) %#llx %#llx rsp %#llx\n", r->code, r->addr, em ? em->name : "?", em ? r->addr - em->base : 0, r->n ? r->info[0] : 0, r->n > 1 ? r->info[1] : 0, RSP(orig)); }
    if ((r->code >> 8) == 0xc06d00 && r->n && r->info[0]) { uint64_t *dl = (uint64_t *)r->info[0]; fprintf(stderr, "w64: delay-load failed: %s %s\n", dl[3] ? (char *)dl[3] : "?", (uint32_t)dl[4] && dl[5] > 0xffff ? (char *)dl[5] : "#"); }
    if (g_nveh) { ctx_t vc = *orig; void *ep[2] = {r, orig}; uint64_t hv[16]; int nv; pthread_rwlock_rdlock(&g_ftl); nv = g_nveh; for (int v = 0; v < nv; v++) hv[v] = g_veh[v].f; pthread_rwlock_unlock(&g_ftl);   /* handlers run unlocked: they may add or remove handlers */
        for (int v = 0; v < nv; v++) if (((WINAPI64 int (*)(void *))A64_FN(hv[v]))(ep) == -1) w64_restore(orig); }
    ctx_t c = *orig; disp_t d = {0}; uint64_t h;
    while (step(1, &c, &d, &h)) {
        if (!h) continue;
        d.ctx = &c; d.scope = 0;
        int x = (int)w64_call_handler(h, r, d.frame, orig, &d, orig);
        if (x == 0) { if (r->flags & 1) { fprintf(stderr, "w64: continue on a noncontinuable exception %#x\n", r->code); _exit(71); } w64_restore(orig); }
        if (x != 1) { fprintf(stderr, "w64: exception disposition %d not handled\n", x); abort(); }
    }
    unhandled(r, orig); abort();
}
__attribute__((noreturn)) void w64_raise(ctx_t *c, uint32_t code, uint32_t flags, uint32_t n, const uint64_t *p) {
    rec_t r = {code, flags & 1, 0, RIP(c), p ? (n > 15 ? 15 : n) : 0};
    if (p) memcpy(r.info, p, r.n * 8);
    w64_dispatch(c, &r);
}
static __attribute__((noreturn)) void restore_ctx(ctx_t *c, rec_t *r) {
    if (r && r->code == 0x80000029 && r->n >= 1) { ctx_t k = *c; RIP(&k) = w64_call_handler(r->info[0], r, 0, 0, 0, c); w64_restore(&k); }
    if (r && r->code == 0x80000026 && r->n >= 1) {           /* STATUS_LONGJUMP: MSVC longjmp lands on the setjmp state in its _JUMP_BUFFER */
        const uint64_t *j = (void *)r->info[0];                 /* Frame, Rbx, Rsp, Rbp, Rsi, Rdi, R12-R15, Rip, MxCsr|FpCsr, Xmm6-15 */
        C64(c, 0x90) = j[1]; RSP(c) = j[2]; C64(c, 0xa0) = j[3]; C64(c, 0xa8) = j[4]; C64(c, 0xb0) = j[5];
        for (int k = 0; k < 4; k++) C64(c, 0xd8 + 8 * k) = j[6 + k];
        RIP(c) = j[10]; *(uint32_t *)(c->b + 0x34) = (uint32_t)j[11]; *(uint32_t *)(c->b + 0x118) = (uint32_t)j[11];
        memcpy(c->b + 0x200, j + 12, 160);                     /* FltSave.Xmm6.. (XMM_SAVE_AREA32 at 0x100, Xmm0 at +0xa0) */
    }
    w64_restore(c);
}
__attribute__((noreturn)) void w64_unwind_ex(ctx_t *c0, uint64_t target, uint64_t ip, rec_t *r, uint64_t ret) {
    rec_t own = {0xc0000027, 0, 0, RIP(c0), 0}; if (!r) r = &own;
    r->flags |= 2 | (target ? 0 : 4);
    ctx_t c = *c0, prev; disp_t d = {0}; uint64_t h;
    for (;;) {
        while (RIP(&c) == (uint64_t)w64_tramp_ret) { ctx_t t = **(ctx_t **)(RSP(&c) + 0x28); c = t; }
        prev = c;
        if (!step(2, &c, &d, &h)) { fprintf(stderr, "w64: unwind target %#llx not found\n", target); abort(); }
        int at = target && d.frame == target;
        if (target && d.frame > target) { fprintf(stderr, "w64: unwind went past its target\n"); abort(); }
        if (h) {
            if (at) r->flags |= 0x20;
            d.ctx = &prev; d.target_ip = ip; d.scope = 0; REG(&prev, 0) = ret;
            int x = (int)w64_call_handler(h, r, d.frame, &prev, &d, &prev);
            if (x != 1) { fprintf(stderr, "w64: unwind disposition %d not handled\n", x); abort(); }
            r->flags &= ~0x60u;
        }
        if (at) { REG(&prev, 0) = ret; if (r->code != 0x80000029) RIP(&prev) = ip; restore_ctx(&prev, r); }
    }
}
#ifndef __aarch64__   /* on arm64 the fault handler and these entry points are w64/a64glue.c's */
/* Faults in Windows code become Windows exceptions on the faulting thread's own stack. */
static struct sigaction g_old[32];
static void on_signal(int s, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_; struct __darwin_x86_thread_state64 *t = &uc->uc_mcontext->__ss;
    if (!w64_teb() || !w64_mod_at(t->__rip)) { signal(s, SIG_DFL); return; }
    uint64_t sp = (t->__rsp - 0x100 - 0x700) & ~15ull; ctx_t *c = (ctx_t *)sp; rec_t *r = (rec_t *)(sp + 0x500);
    memset(c, 0, 0x700);
    uint64_t v[16] = {t->__rax, t->__rcx, t->__rdx, t->__rbx, t->__rsp, t->__rbp, t->__rsi, t->__rdi, t->__r8, t->__r9, t->__r10, t->__r11, t->__r12, t->__r13, t->__r14, t->__r15};
    memcpy(c->b + 0x78, v, 128); RIP(c) = t->__rip; *(uint32_t *)(c->b + 0x44) = (uint32_t)t->__rflags; *(uint32_t *)(c->b + 0x30) = 0x10000f;
    memcpy(c->b + 0x100, (uint8_t *)&uc->uc_mcontext->__fs.__fpu_fcw, 512); memcpy(c->b + 0x34, &uc->uc_mcontext->__fs.__fpu_mxcsr, 4);
    r->addr = t->__rip;
    uint32_t err = uc->uc_mcontext->__es.__err, trap = uc->uc_mcontext->__es.__trapno;
    if (trap == 14 || trap == 13) { r->code = 0xc0000005; r->n = 2; r->info[0] = trap == 14 ? (err & 16 ? 8 : (err >> 1 & 1)) : 0; r->info[1] = trap == 14 ? uc->uc_mcontext->__es.__faultvaddr : ~0ull; }
    else if (trap == 0) r->code = 0xc0000094; else if (trap == 3) { r->code = 0x80000003; r->addr--; RIP(c)--; }
    else if (trap == 1) r->code = 0x80000004; else if (trap == 6) r->code = 0xc000001d; else r->code = 0xc000001d;
    t->__rdi = (uint64_t)c; t->__rsi = (uint64_t)r; t->__rsp = sp; t->__rip = (uint64_t)w64_fault_entry; t->__rflags &= ~0x500ull;
}
void w64_seh_thread(void) { stack_t ss = {malloc(65536), 65536, 0}; sigaltstack(&ss, 0); }
void w64_seh_init(void) {
    struct sigaction a = {0}; a.sa_sigaction = on_signal; a.sa_flags = SA_SIGINFO | SA_ONSTACK; sigemptyset(&a.sa_mask);
    int s[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP}; for (int i = 0; i < 5; i++) sigaction(s[i], &a, &g_old[s[i]]);
}
#endif
W64(KERNEL32, RtlLookupFunctionEntry, const rtf *, uint64_t pc, uint64_t *base, void *h) { return lookup(pc, base); }
W64(KERNEL32, RtlPcToFileHeader, void *, uint64_t pc, uint64_t *base) { const w64_mod *m = w64_mod_at(pc); *base = m ? m->base : 0; return (void *)*base; }
W64(KERNEL32, RtlVirtualUnwind, uint64_t, uint32_t type, uint64_t base, uint64_t pc, const rtf *f, ctx_t *c, void **data, uint64_t *frame, void *p) { return vunwind(type, base, pc, f, c, data, frame); }
W64(KERNEL32, RtlRestoreContext, void, ctx_t *c, rec_t *r) { restore_ctx(c, r); }
W64(KERNEL32, SetUnhandledExceptionFilter, uint64_t, uint64_t f) { uint64_t o = g_filter; g_filter = f; return o; }
W64(KERNEL32, UnhandledExceptionFilter, int, void *p) { return 0; }
extern void w64_RtlCaptureContext(void), w64_RaiseException(void), w64_RtlUnwindEx(void), w64_setjmp(void), w64_longjmp(void);
W64ADDR(KERNEL32, RtlCaptureContext, w64_RtlCaptureContext)
W64ADDR(KERNEL32, RaiseException, w64_RaiseException)
W64ADDR(KERNEL32, RtlUnwindEx, w64_RtlUnwindEx)
W64ADDR(KERNEL32, RtlUnwind, w64_RtlUnwindEx)
W64ADDR(msvcrt, _setjmp, w64_setjmp)
W64ADDR(msvcrt, longjmp, w64_longjmp)
/* the C handler behind __try: filters and __finally blocks are the program's own code */
static uint64_t c_handler(rec_t *r, uint64_t frame, ctx_t *c, disp_t *d, ctx_t *resume) {
    const uint32_t *t = d->data, n = t[0]; uint32_t pc = (uint32_t)(d->pc - d->base), tip = (uint32_t)(d->target_ip - d->base);
    for (uint32_t i = d->scope; i < n; i++) {
        uint32_t b = t[1 + 4 * i], e = t[2 + 4 * i], h = t[3 + 4 * i], j = t[4 + 4 * i];
        if (pc < b || pc >= e) continue;
        if (!(r->flags & 6)) {
            if (!j) continue;
            int v = 1; void *ep[2] = {r, c};
            if (h != 1) v = (int)w64_call_handler(d->base + h, ep, frame, 0, 0, resume);
            if (v < 0) return 0;
            if (v > 0) w64_unwind_ex(resume, frame, d->base + j, r, r->code);
        } else {
            if ((r->flags & 0x20) && tip >= b && tip < e && j == 0) { if (d->target_ip) return 1; }
            if (j) { if ((r->flags & 0x20) && j == tip) return 1; continue; }
            d->scope = i + 1; w64_call_handler(d->base + h, (void *)1, frame, 0, 0, resume);
        }
    }
    return 1;
}
W64(KERNEL32, __C_specific_handler, uint64_t, rec_t *r, uint64_t frame, ctx_t *c, disp_t *d) { return c_handler(r, frame, c, d, c); }
W64(KERNEL32, RtlAddFunctionTable, uint8_t, const void *t, uint32_t n, uint64_t base) { pthread_rwlock_wrlock(&g_ftl); int ok = g_nft < 64; if (ok) { g_ft[g_nft].t = t; g_ft[g_nft].n = n; g_ft[g_nft].base = base; g_nft++; } pthread_rwlock_unlock(&g_ftl); return ok; }
W64(KERNEL32, RtlDeleteFunctionTable, uint8_t, const void *t) { int r = 0; pthread_rwlock_wrlock(&g_ftl); for (int i = 0; i < g_nft; i++) if (g_ft[i].t == t) { g_ft[i] = g_ft[--g_nft]; r = 1; break; } pthread_rwlock_unlock(&g_ftl); return r; }
