/* m64: exceptions through the program's frames (runtime/m64/m64.h, docs/MAC64.md batch 2).

   The program's frames are on its own stack, which the Mac's unwinder never sees: an exception the Mac throws (an
   NSException from Foundation, a C++ exception from libc++, or the program's own @throw / throw, which go through the
   Mac's objc_exception_throw / __cxa_throw) runs up the host stack to the adapter that made the call for the program.
   Every such call is guarded here: the exception is caught and kept (std::exception_ptr), and the program's frames
   are unwound by this file from the call site up.

   Each frame: its call site's rule, made at build time from the program's compact unwind and DWARF CFI
   (pe2mac/macho64.py unwind_rules): where the frame's CFA is and where it saved rbx rbp r12-r15. With the function's
   LSDA (the same format on both architectures) the call site's landing pad and actions are read:
     - a catch clause whose type matches: an Objective-C class the exception's object is a kind of (Objective-C's
       typeinfo names a class; "id" catches any), a C++ type of the same name, or catch (...);
     - a cleanup (a destructor, an @finally): it runs, and ends in _Unwind_Resume, which continues here.
   The program lands with rax = the exception's _Unwind_Exception (what objc_begin_catch / __cxa_begin_catch take) and
   rdx = the clause's selector, its callee-saved registers and stack as they were in that frame. A level's top (the
   end marker of a call from the Mac into the program) with no handler below it: the exception is thrown on to the
   Mac's caller, exactly as if the program's frames had let it pass. */
#import <Foundation/Foundation.h>
#include <objc/runtime.h>
#include <exception>
#include <typeinfo>
#include <unwind.h>
#include <string.h>
#include <stdio.h>
extern "C" {
#include "m64.h"
#include <dlfcn.h>
}

extern "C" const void *objc_ehtype_vtable[];
extern "C" std::type_info *__cxa_current_exception_type(void);
struct cxa_globals { void *caught; unsigned int uncaught; };
extern "C" cxa_globals *__cxa_get_globals(void);
extern "C" void __cxa_increment_exception_refcount(void *);

/* the exceptions being carried through the program's frames, a few per thread: a cleanup the unwind runs (a
   destructor) may throw and catch one of its own, and with one slot that replaced the first, whose _Unwind_Resume
   then named an exception this unwinder no longer held. The current one is t_exc / t_ti / t_hdr; _Unwind_Resume
   makes the one it names current again. */
#define M64_NEXC 16
static __thread struct { std::exception_ptr *e; const std::type_info *ti; void *hdr; } t_ex[M64_NEXC];
static __thread int t_exn;                           /* the next slot to take, round */
static __thread std::exception_ptr *t_exc;
static __thread const std::type_info *t_ti;
static __thread void *t_hdr;
static int exc_find(void *hdr) { for (int i = 0; i < M64_NEXC; i++) if (t_ex[i].e && t_ex[i].hdr == hdr) return i; return -1; }
static void exc_use(int i) { t_exc = t_ex[i].e; t_ti = t_ex[i].ti; t_hdr = t_ex[i].hdr; }

extern "C" int m64_guard(void (*f)(cpu_t *, uint64_t), cpu_t *c, uint64_t a) {
    /* A forced unwind (pthread_cancel's) never enters this: libc++abi's personality runs only cleanups for one, and
       a catch (...) is a handler, not a cleanup. */
    try { f(c, a); return 0; }
    catch (...) {
        std::exception_ptr cur = std::current_exception();
        /* the thrown object follows its _Unwind_Exception (libc++abi's __cxa_exception ends with it) */
        void *hdr = (uint8_t *)*(void **)&cur - sizeof(_Unwind_Exception);
        int i = exc_find(hdr);                           /* the same exception again (a rethrow): its own slot */
        if (i < 0) { i = t_exn; t_exn = (t_exn + 1) % M64_NEXC; if (!t_ex[i].e) t_ex[i].e = new std::exception_ptr(); }
        *t_ex[i].e = cur; t_ex[i].ti = __cxa_current_exception_type(); t_ex[i].hdr = hdr;
        exc_use(i);
        return 1;
    }
}

/* ---------------------------------------------------------------- the call-site rules */
static const m64_urule *rule_at(uint64_t ra) {
    const m64_program *I = &m64_prog;
    uint32_t lo = 0, hi = I->nurule;
    while (lo < hi) { uint32_t k = (lo + hi) / 2; if (I->urules[k].ra < ra) lo = k + 1; else hi = k; }
    return lo < I->nurule && I->urules[lo].ra == ra ? &I->urules[lo] : 0;
}

/* ---------------------------------------------------------------- LSDA */
static uint64_t uleb(const uint8_t **p) { uint64_t v = 0; int s = 0; uint8_t b; do { b = *(*p)++; v |= (uint64_t)(b & 0x7f) << s; s += 7; } while (b & 0x80); return v; }
static int64_t sleb(const uint8_t **p) { int64_t v = 0; int s = 0; uint8_t b; do { b = *(*p)++; v |= (int64_t)(b & 0x7f) << s; s += 7; } while (b & 0x80); if (s < 64 && (b & 0x40)) v |= -((int64_t)1 << s); return v; }
static uint64_t enc_read(const uint8_t **p, uint8_t enc) {
    if (enc == 0xff) return 0;
    const uint8_t *at = *p; uint64_t v = 0;
    switch (enc & 0x0f) {
    case 0x00: memcpy(&v, at, 8); *p += 8; break;
    case 0x01: v = uleb(p); break;
    case 0x02: { uint16_t x; memcpy(&x, at, 2); v = x; *p += 2; break; }
    case 0x03: { uint32_t x; memcpy(&x, at, 4); v = x; *p += 4; break; }
    case 0x04: memcpy(&v, at, 8); *p += 8; break;
    case 0x09: v = (uint64_t)sleb(p); break;
    case 0x0a: { int16_t x; memcpy(&x, at, 2); v = (uint64_t)(int64_t)x; *p += 2; break; }
    case 0x0b: { int32_t x; memcpy(&x, at, 4); v = (uint64_t)(int64_t)x; *p += 4; break; }
    case 0x0c: memcpy(&v, at, 8); *p += 8; break;
    default: m64_die("an LSDA pointer encoding %#x this unwinder does not read", enc);
    }
    if (v && (enc & 0x70) == 0x10) v += (uint64_t)(uintptr_t)at;
    if (v && (enc & 0x80)) v = *(const uint64_t *)(uintptr_t)v;
    return v;
}
static int enc_size(uint8_t enc) { switch (enc & 0x0f) { case 0x02: case 0x0a: return 2; case 0x03: case 0x0b: return 4; default: return 8; } }

/* what __cxa_begin_catch / objc_begin_catch hand the catch clause: the exception header's adjustedPtr (the word just
   before its _Unwind_Exception), which the personality routine sets as it chooses a clause. The guard's catch (...)
   set it to the thrown object; an Objective-C clause wants the object's id itself (objc_begin_catch returns it) */
static __thread void *t_adj;
/* does a catch clause's typeinfo (the program's, or the Mac's it bound) take this exception? */
/* C++ clause matching: the thrown type or one of its public bases (the Itanium ABI's type_info classes: a class
   with one public non-virtual base at offset 0 is __si_class_type_info, any other with bases __vmi_class_type_info),
   compared by name (the program's type_info and the library's for one type are different objects), the object
   adjusted to the base's address as a catch of the base sees it */
static uint64_t vt_of(const char *s) { void *p = dlsym(RTLD_DEFAULT, s); return p ? (uint64_t)(uintptr_t)p + 16 : 1; }
static const char *ti_name(uint64_t ti) {
    const char *n = (const char *)(uintptr_t)(*(const uint64_t *)(uintptr_t)(ti + 8) & ~(1ull << 63));   /* arm64's non-unique bit */
    return *n == '*' ? n + 1 : n;
}
static int base_at(uint64_t ti, const char *want, uint64_t obj, uint64_t *at, int depth) {
    static uint64_t si, vmi;
    if (!si) { si = vt_of("_ZTVN10__cxxabiv120__si_class_type_infoE"); vmi = vt_of("_ZTVN10__cxxabiv121__vmi_class_type_infoE"); }
    if (!ti || depth > 64) return 0;
    if (!strcmp(ti_name(ti), want)) { *at = obj; return 1; }
    uint64_t v = *(const uint64_t *)(uintptr_t)ti;
    if (v == si) return base_at(*(const uint64_t *)(uintptr_t)(ti + 16), want, obj, at, depth + 1);
    if (v != vmi) return 0;
    uint32_t n = *(const uint32_t *)(uintptr_t)(ti + 20);
    for (uint32_t i = 0; i < n && i < 256; i++) {
        uint64_t b = *(const uint64_t *)(uintptr_t)(ti + 24 + 16ull * i);
        int64_t of = *(const int64_t *)(uintptr_t)(ti + 32 + 16ull * i), off = of >> 8;
        if (!(of & 2)) continue;                                  /* not a public base: a catch of it does not match */
        if (of & 1) off = *(const int64_t *)(uintptr_t)(*(const uint64_t *)(uintptr_t)obj + (uint64_t)off);   /* virtual: its offset is in the vtable */
        if (base_at(b, want, obj + (uint64_t)off, at, depth + 1)) return 1;
    }
    return 0;
}
static int matches(uint64_t ti) {
    void *thrown = *(void **)t_exc;
    t_adj = thrown;
    if (!ti) return 1;                                          /* catch (...) */
    const char *name = *(const char *const *)(uintptr_t)(ti + 8);
    int objc_thrown = t_ti && *(const void *const *)t_ti == (const void *)(objc_ehtype_vtable + 2);
    int objc_catch = *(const void *const *)(uintptr_t)ti == (const void *)(objc_ehtype_vtable + 2);
    if (objc_thrown && objc_catch) {
        Class k = *(Class *)(uintptr_t)(ti + 16); if (!k) k = objc_getClass(name);
        id o = *(id *)thrown;                                   /* struct objc_exception { id obj; ... } */
        t_adj = (void *)o;
        return !strcmp(name, "id") || (k && o && [o isKindOfClass:k]);
    }
    if (objc_thrown || objc_catch) return 0;
    if (*name == '*') name++;
    uint64_t at;
    if (t_ti && base_at((uint64_t)(uintptr_t)t_ti, name, (uint64_t)(uintptr_t)thrown, &at, 0)) { t_adj = (void *)(uintptr_t)at; return 1; }
    return 0;
}

/* ---------------------------------------------------------------- phase 2 over the program's frames */
static const int SAVED[6] = {3, 5, 12, 13, 14, 15};            /* rbx rbp r12 r13 r14 r15 in cpu_t */
extern "C" void m64_resume(cpu_t *c) __attribute__((noreturn));
extern "C" uint64_t m64_end_marker(void);
static __attribute__((noreturn)) void unwind_from(cpu_t *c, uint64_t ra, uint64_t rsp) {
    uint64_t r[16]; memcpy(r, c->r, sizeof r);
    for (int depth = 0; depth < 100000; depth++) {
        if (ra == m64_end_marker()) {
            /* the top of this level: the exception goes on to the Mac's code that called into the program */
            std::exception_ptr e = *t_exc;
            std::rethrow_exception(e);
        }
        const m64_urule *u = rule_at(ra);
        if (!u) m64_die("an exception passes a frame with no unwind information (return address %#llx): it cannot reach its handler",
                        (unsigned long long)ra);
        if (u->lsda) {
            const uint8_t *p = (const uint8_t *)(uintptr_t)u->lsda;
            uint8_t lpe = *p++; uint64_t lpstart = lpe == 0xff ? u->start : enc_read(&p, lpe);
            uint8_t tte = *p++; const uint8_t *ttbase = 0;
            if (tte != 0xff) { uint64_t o = uleb(&p); ttbase = p + o; }
            uint8_t cse = *p++; uint64_t csl = uleb(&p); const uint8_t *cs = p, *cse_end = p + csl, *acts = cse_end;
            uint64_t pc = ra - 1 - lpstart;
            while (cs < cse_end) {
                uint64_t st = enc_read(&cs, cse), ln = enc_read(&cs, cse), lp = enc_read(&cs, cse), ac = uleb(&cs);
                if (pc < st) break;
                if (pc >= st + ln) continue;
                if (!lp) break;                                 /* no landing pad: this frame lets it pass */
                int64_t sel = 0; int land = 0;
                if (!ac) land = 1;                              /* a cleanup only */
                else {
                    const uint8_t *a = acts + ac - 1; int cleanup = 0;
                    for (;;) {
                        int64_t f = sleb(&a); const uint8_t *nx = a; int64_t next = sleb(&a);
                        if (f > 0 && ttbase) {
                            const uint8_t *tp = ttbase - (int64_t)enc_size(tte) * f;
                            uint64_t ti = enc_read(&tp, tte);
                            if (matches(ti)) { sel = f; land = 1; break; }
                        } else if (f < 0 && ttbase) {
                            /* an exception specification (throw(A, B), throw()): the type indices from ttbase - f - 1,
                               to a 0. An exception it does not list lands with the negative selector, where the
                               program calls __cxa_call_unexpected; one it lists goes on through the actions */
                            const uint8_t *fl = ttbase + (-f - 1); int listed = 0;
                            for (uint64_t ix; (ix = uleb(&fl)) != 0; ) {
                                const uint8_t *tp = ttbase - (int64_t)enc_size(tte) * (int64_t)ix;
                                if (matches(enc_read(&tp, tte))) { listed = 1; break; }
                            }
                            if (!listed) { t_adj = *(void **)t_exc; sel = f; land = 1; break; }
                        } else if (f == 0) cleanup = 1;
                        if (!next) break;
                        a = nx + next;
                    }
                    if (!land && cleanup) land = 1;
                }
                if (land) {
                    memcpy(c->r, r, sizeof r);
                    c->r[4] = rsp; c->r[0] = (uint64_t)(uintptr_t)t_hdr; c->r[2] = (uint64_t)sel;
                    c->eip = lpstart + lp;
                    if (sel) {
                        /* the landing pad's begin_catch counts it caught (and uncaught no more), and its end_catch drops
                           a reference: one is added for it, so the exception outlives the clause as the guard's copy
                           expects (it is released when the next exception replaces it) */
                        __cxa_get_globals()->uncaught++;
                        *(void **)((uint8_t *)t_hdr - sizeof(void *)) = t_adj;
                        __cxa_increment_exception_refcount(*(void **)t_exc);
                    }
                    if (m64_trace) fprintf(stderr, "m64: exception lands at %#llx (selector %lld)\n", (unsigned long long)c->eip, (long long)sel);
                    m64_resume(c);
                }
                break;
            }
        }
        /* to the caller: the CFA, the saved registers, the return address under the CFA */
        uint64_t cfa = (u->cfa_rbp ? r[5] : rsp) + (uint64_t)(int64_t)u->cfa_off;
        for (int k = 0; k < 6; k++) if (u->saved[k] != 0x7fff) r[SAVED[k]] = LD64(0, cfa + (uint64_t)(int64_t)u->saved[k]);
        ra = LD64(0, cfa - 8); rsp = cfa;
    }
    m64_die("an exception's unwind did not end");
}
/* a guarded call threw: the program's frames from the call site (its return address on top of the stack) */
extern "C" void m64_throw(cpu_t *c) {
    if (m64_trace) fprintf(stderr, "m64: exception %s from a call at %#llx\n", t_ti ? t_ti->name() : "?", (unsigned long long)LD64(0, c->r[4]));
    unwind_from(c, LD64(0, c->r[4]), c->r[4] + 8);
}
/* _Unwind_Resume(exception) from a cleanup of the program's: phase 2 goes on from the cleanup's caller */
static void raw_resume(cpu_t *c, uint64_t fn) {
    (void)fn;
    int i = exc_find((void *)(uintptr_t)c->r[7]);
    if (i < 0) m64_die("_Unwind_Resume of an exception this unwinder did not carry");
    exc_use(i);                                      /* a cleanup's own exception may have been the current one */
    unwind_from(c, LD64(0, c->r[4]), c->r[4] + 8);
}
extern "C" void m64_exc_init(void) { m64_raw_name("_Unwind_Resume", raw_resume); }
