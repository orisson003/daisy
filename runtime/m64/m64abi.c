/* m64: calls between the program (SysV x86-64) and the Mac's libraries (Apple arm64), from their types
   (runtime/m64/m64.h).

   A type is an Objective-C type encoding: the SDK's prototypes are written that way at build time (tools/m64sigs.py)
   and methods carry their own. The program's side is read by the SysV rules: integers and pointers in rdi rsi rdx rcx
   r8 r9, float and double in xmm0-7, then the stack above the return address in argument order (8-byte words); a
   structure up to 16 bytes travels one eightbyte per register, a general one when it holds anything but float or
   double ("INTEGER"), an SSE one otherwise; a larger one, or one with a long double or a member off its natural
   alignment, in memory (on the stack as an argument, through a hidden pointer in rdi as a result). The Mac's side is
   libffi's (Apple's arm64 rules: homogeneous floating-point aggregates in v registers, other aggregates up to 16 bytes
   in x registers, larger ones by reference, stack arguments packed at their natural alignment, every variadic
   argument on the stack). long double is x87's 80 bits in the program and a double on Apple arm64.
   A variadic function's further arguments are typed by its format string (printf's conversions, NSString's %@, scanf's
   pointers); a va_list the program built (vprintf, initWithFormat:arguments:) is read the same way and rebuilt as
   Apple's. A function pointer argument becomes a host entry for the program's function (m64_callback); a block
   argument has its invoke (and copy/dispose helpers) made host entries in place. */
#include "m64.h"
#include <ffi/ffi.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- type encodings */
const char *m64_skip(const char *p);
static const char *quals(const char *p) { while (*p && strchr("rnNoORVA", *p)) p++; return p; }
static const char *digits(const char *p) { if (*p == '-') p++; while (*p >= '0' && *p <= '9') p++; return p; }
static void leaf(m64_t *t, int off, char k, int size) {
    if (t->nleaf < (int)(sizeof t->leaf / sizeof t->leaf[0])) { t->leaf[t->nleaf].off = off; t->leaf[t->nleaf].k = k; t->leaf[t->nleaf].size = size; }
    t->nleaf++;
    if (off % (size > 8 ? 16 : size ? size : 1)) t->unaligned = 1;
}
static void scalar(m64_t *t, char k, int size) { t->k = k; t->size = size; t->align = size > 8 ? 16 : size ? size : 1; t->nleaf = 0; t->unaligned = 0; }
/* a member of a structure at offset off: its leaves added to the outer type */
static const char *member(const char *p, m64_t *outer, int *off, int *maxal, int is_union) {
    m64_t m; p = m64_parse(p, &m);
    if (m.bad) outer->bad = 1;
    if (m.k == 'v') return p;
    int o = (*off + m.align - 1) & ~(m.align - 1);
    if (is_union) o = 0;
    if (m.k == 'S') for (int i = 0; i < m.nleaf && i < 32; i++) leaf(outer, o + m.leaf[i].off, m.leaf[i].k, m.leaf[i].size);
    else leaf(outer, o, m.k == 'L' ? 'L' : (m.k == 'f' || m.k == 'd') ? m.k : 'i', m.size);
    if (m.k == 'S' && m.unaligned) outer->unaligned = 1;
    if (m.align > *maxal) *maxal = m.align;
    if (is_union) { if (m.size > *off) *off = m.size; }
    else *off = o + m.size;
    return p;
}
const char *m64_parse(const char *p, m64_t *t) {
    memset(t, 0, sizeof *t);
    p = quals(p);
    /* an empty encoding (a vector member: "[4]", "{?=}"), or one cut short: never read past its end */
    if (!*p || *p == ']' || *p == '}' || *p == ')') { scalar(t, 'p', 8); t->bad = 1; return p; }
    /* a type that begins with a digit: the runtime's own encoding of a method with a SIMD vector, which clang leaves
       empty ("16@0:8" for -(simd_float3)position): the offset is read as this type's, which is unknown */
    if (*p >= '0' && *p <= '9') { scalar(t, 'p', 8); t->bad = 1; return digits(p); }
    switch (*p++) {
    case 'c': scalar(t, 'i', 1); break;  case 'C': scalar(t, 'u', 1); break;  case 'B': scalar(t, 'u', 1); break;
    case 's': scalar(t, 'i', 2); break;  case 'S': scalar(t, 'u', 2); break;
    case 'i': scalar(t, 'i', 4); break;  case 'I': scalar(t, 'u', 4); break;
    case 'l': scalar(t, 'i', 4); break;  case 'L': scalar(t, 'u', 4); break;   /* "l" is a 32-bit long in encodings */
    case 'q': scalar(t, 'i', 8); break;  case 'Q': scalar(t, 'u', 8); break;
    case 'f': scalar(t, 'f', 4); break;  case 'd': scalar(t, 'd', 8); break;
    case 'D': scalar(t, 'L', 16); break;
    case 'v': scalar(t, 'v', 0); break;
    case 'x': {   /* m64sigs.py: a SIMD vector of n bytes, "x16"; a structure of one vector leaf (the rules below are a
                    structure's: one xmm with its upper half for 16 bytes, q registers as a homogeneous aggregate) */
        if (*p < '0' || *p > '9') { scalar(t, 'p', 8); t->bad = 1; break; }   /* "x" alone: a vector of a size not carried */
        int n = (int)strtol(p, (char **)&p, 10);
        t->k = 'S'; t->size = n; t->align = n >= 16 ? 16 : n ? n : 1; t->nleaf = 0; leaf(t, 0, 'V', n);
        return p;
    }
    case '*': case '#': case ':': scalar(t, 'p', 8); break;
    case '@':
        scalar(t, 'p', 8);
        if (*p == '?') { t->k = 'b'; p++; if (*p == '<') { int d = 1; p++; while (*p && d) { if (*p == '<') d++; else if (*p == '>') d--; p++; } } }
        else if (*p == '"') { p++; while (*p && *p != '"') p++; if (*p) p++; }
        break;
    case '^':
        scalar(t, 'p', 8);
        if (*p == '?') { t->k = 'c'; p++; } else { t->pld = quals(p)[0] == 'D'; p = m64_skip(p); }
        break;
    case '!': { p = m64_parse(p, t); t->ind = 1; if (t->k != 'S') { t->k = 'S'; t->nleaf = 0; } return p; }
    case '?': scalar(t, 'p', 8); break;
    case 'b': scalar(t, 'u', 4); p = digits(p); break;   /* a bit-field: its storage unit */
    case '[': {
        int n = (int)strtol(p, (char **)&p, 10);
        m64_t e; p = m64_parse(p, &e); if (*p == ']') p++;
        if (e.bad) t->bad = 1;
        t->k = 'S'; t->align = e.align ? e.align : 1; t->size = n * e.size;
        for (int k = 0; k < n; k++) {
            if (e.k == 'S') for (int i = 0; i < e.nleaf && i < 32; i++) leaf(t, k * e.size + e.leaf[i].off, e.leaf[i].k, e.leaf[i].size);
            else leaf(t, k * e.size, (e.k == 'f' || e.k == 'd' || e.k == 'L') ? e.k : 'i', e.size);
        }
        break;
    }
    case '{': case '(': {
        int un = p[-1] == '(', close = un ? ')' : '}';
        const char *eq = p; while (*eq && *eq != '=' && *eq != close) eq++;
        t->k = 'S'; t->align = 1;
        if (*eq != '=') { p = *eq ? eq + 1 : eq; t->size = 0; break; }   /* an opaque structure: never by value */
        p = eq + 1;
        int off = 0, al = 1;
        while (*p && *p != close) {
            if (*p == '"') { p++; while (*p && *p != '"') p++; if (*p) p++; continue; }   /* a member name */
            p = member(p, t, &off, &al, un);
        }
        if (*p) p++;
        if (p - eq <= 2) t->bad = 1;   /* "{?=}": its members were vectors clang could not encode */
        t->align = al; t->size = (off + al - 1) & ~(al - 1);
        break;
    }
    default: scalar(t, 'p', 8); break;
    }
    return digits(p);
}
const char *m64_skip(const char *p) { m64_t t; return m64_parse(p, &t); }

/* the SysV classes of a structure: "ii", "is", "s"... (one letter per eightbyte), or "" when it is passed in memory */
static void sysv_class(const m64_t *t, char cls[3]) {
    cls[0] = cls[1] = cls[2] = 0;
    if (t->ind || t->size > 16 || t->unaligned || t->nleaf > 32) return;
    int n = (t->size + 7) / 8;
    for (int e = 0; e < n; e++) cls[e] = 0;
    for (int i = 0; i < t->nleaf; i++) {
        if (t->leaf[i].k == 'L') { cls[0] = cls[1] = 0; return; }
        if (t->leaf[i].k == 'V') {
            int sz = t->leaf[i].size, e0 = t->leaf[i].off / 8;
            if (sz > 16) { cls[0] = cls[1] = 0; return; }   /* a 32-byte vector without AVX: in memory */
            if (sz == 16) { cls[0] = 's'; cls[1] = 'u'; continue; }
            if (sz == 8) { if (e0 <= 1 && cls[e0] != 'i') cls[e0] = 's'; continue; }
            cls[e0 > 1 ? 1 : e0] = 'i'; continue;           /* a vector under 8 bytes: an integer, both sides */
        }
        int e = t->leaf[i].off / 8; if (e > 1) e = 1;
        if (t->leaf[i].k == 'f' || t->leaf[i].k == 'd') { if (cls[e] != 'i') cls[e] = 's'; }
        else cls[e] = 'i';
    }
    for (int e = 0; e < n; e++) if (!cls[e]) cls[e] = 'i';
}

/* ---------------------------------------------------------------- libffi types */
static ffi_type *ft_scalar(const m64_t *t) {
    switch (t->k) {
    case 'i': return t->size == 1 ? &ffi_type_sint8 : t->size == 2 ? &ffi_type_sint16 : t->size == 4 ? &ffi_type_sint32 : &ffi_type_sint64;
    case 'u': return t->size == 1 ? &ffi_type_uint8 : t->size == 2 ? &ffi_type_uint16 : t->size == 4 ? &ffi_type_uint32 : &ffi_type_uint64;
    case 'f': return &ffi_type_float;
    case 'd': case 'L': return &ffi_type_double;   /* long double is a double on Apple arm64 */
    case 'v': return &ffi_type_void;
    default: return &ffi_type_pointer;
    }
}
/* a structure as libffi lays it out: its leaves at their offsets, with padding members where there are gaps (each leaf
   at its natural alignment, so libffi's layout puts it at the same offset) */
static ffi_type *ft_struct(const m64_t *t) {
    ffi_type *s = calloc(1, sizeof *s);
    int n = t->nleaf < 32 ? t->nleaf : 32;
    ffi_type **el = calloc((size_t)(2 * n + t->size + 2), sizeof *el); int k = 0, at = 0;
    for (int i = 0; i < n; i++) {
        if (t->leaf[i].off < at) continue;   /* a union's overlapping member: the first one at an offset stands for it */
        while (at < t->leaf[i].off) { el[k++] = &ffi_type_uint8; at++; }
        m64_t l = {0}; l.k = t->leaf[i].k; l.size = t->leaf[i].size;
        if (l.k == 'L') { el[k++] = &ffi_type_uint64; el[k++] = &ffi_type_uint64; }   /* never by value in practice */
        else el[k++] = l.k == 'f' ? &ffi_type_float : l.k == 'd' ? &ffi_type_double : ft_scalar(&l);
        at = t->leaf[i].off + t->leaf[i].size;
    }
    while (at < t->size) { el[k++] = &ffi_type_uint8; at++; }
    el[k] = 0;
    s->type = FFI_TYPE_STRUCT; s->elements = el;
    return s;
}
/* "!": an indirect class result is described to libffi as at least 24 bytes, which Apple arm64 returns through x8 like
   any structure over 16 (the class's own size may be 8: std::locale) */
static ffi_type *ft_of(const m64_t *t) {
    if (t->ind && t->size < 24) { m64_t w = *t; w.size = 24; return ft_struct(&w); }
    return t->k == 'S' ? ft_struct(t) : ft_scalar(t);
}
/* a long double the program's memory holds as x87's 80 bits, and Apple's code as a double, in place */
static void ld_to_host(uint64_t p) { if (p) { double d = f80_load((const uint8_t *)(uintptr_t)p); memcpy((void *)(uintptr_t)p, &d, 8); } }
static void ld_to_prog(uint64_t p) { if (p) { double d; memcpy(&d, (const void *)(uintptr_t)p, 8); f80_store((uint8_t *)(uintptr_t)p, d); } }

/* ---------------------------------------------------------------- a parsed signature (cached) */
#define MAXA 40
typedef struct psig { const void *key; int n, vec; m64_t t[MAXA]; ffi_type *ft[MAXA]; char cls[MAXA][3]; const char *cb[MAXA]; struct psig *next; } psig;
static psig *g_ps[4096]; static pthread_mutex_t g_psm = PTHREAD_MUTEX_INITIALIZER;
static psig *psig_new(const void *key) { psig *s = calloc(1, sizeof *s); s->key = key; return s; }
static void psig_add(psig *s, const char *enc) {
    if (s->n >= MAXA) return;
    m64_parse(enc, &s->t[s->n]); s->ft[s->n] = ft_of(&s->t[s->n]);
    if (s->t[s->n].k == 'S') sysv_class(&s->t[s->n], s->cls[s->n]);
    for (int i = 0; i < s->t[s->n].nleaf && i < 32; i++) if (s->t[s->n].leaf[i].k == 'V') s->vec = 1;
    s->n++;
}
static psig *psig_find(const void *key) {
    unsigned h = (unsigned)(((uintptr_t)key >> 4) * 2654435761u) % 4096;
    for (psig *s = g_ps[h]; s; s = s->next) if (s->key == key) return s;
    return 0;
}
static void psig_put(psig *s) { unsigned h = (unsigned)(((uintptr_t)s->key >> 4) * 2654435761u) % 4096; s->next = g_ps[h]; g_ps[h] = s; }
static psig *psig_list(const char *const *enc, int n, const char *const *const *cb) {
    pthread_mutex_lock(&g_psm);
    psig *s = psig_find(enc);
    if (!s) {
        s = psig_new(enc);
        for (int k = 0; k < n; k++) {
            psig_add(s, enc[k]);
            if (cb && cb[k] && k < MAXA) {   /* a callback's prototype: its encodings joined, as a method's are */
                size_t l = 1; for (int j = 0; cb[k][j]; j++) l += strlen(cb[k][j]);
                char *t = calloc(1, l); for (int j = 0; cb[k][j]; j++) strcat(t, cb[k][j]);
                s->cb[k] = t;
            }
        }
        psig_put(s);
    }
    pthread_mutex_unlock(&g_psm);
    return s;
}
static psig *psig_types(const char *types) {   /* a method's: result, self, _cmd, arguments */
    pthread_mutex_lock(&g_psm);
    psig *s = psig_find(types);
    if (!s) {
        s = psig_new(types);
        for (const char *p = types; *p && s->n < MAXA; ) { const char *q = m64_skip(p); if (q == p) break; char e[512]; size_t l = (size_t)(q - p); if (l >= sizeof e) l = sizeof e - 1;
            memcpy(e, p, l); e[l] = 0; psig_add(s, e); p = q; }
        psig_put(s);
    }
    pthread_mutex_unlock(&g_psm);
    return s;
}

/* x87 extended values: f80_load and f80_store (x86cpu.h) */

/* ---------------------------------------------------------------- the program's argument registers */
typedef struct { cpu_t *c; int gi, si; uint64_t sp; } rd;
static const int GPR[6] = {7, 6, 2, 1, 8, 9};
static uint64_t gnext(rd *r) { if (r->gi < 6) return r->c->r[GPR[r->gi++]]; uint64_t v = LD64(0, r->sp); r->sp += 8; return v; }
static uint64_t fnext(rd *r) { if (r->si < 8) return r->c->x[r->si++].q[0]; uint64_t v = LD64(0, r->sp); r->sp += 8; return v; }
static double lnext(rd *r) { r->sp = (r->sp + 15) & ~15ull; double v = f80_load((const uint8_t *)(uintptr_t)r->sp); r->sp += 16; return v; }
static void block_fix(uint64_t b);
/* one value of type t from the program's arguments into buf (the Mac's representation) */
static uint64_t typed_cb(uint64_t g, const char *types);
static void read_arg(rd *r, const m64_t *t, const char *cls, uint8_t *buf, const char *cbt) {
    switch (t->k) {
    case 'f': { uint64_t w = fnext(r); memcpy(buf, &w, 4); return; }
    case 'd': { uint64_t w = fnext(r); memcpy(buf, &w, 8); return; }
    case 'L': { double v = lnext(r); memcpy(buf, &v, 8); return; }
    case 'S': {
        int n8 = (t->size + 7) / 8, ci = 0, cs = 0;
        for (int e = 0; e < n8 && cls[0]; e++) { if (cls[e] == 'i') ci++; else if (cls[e] == 's') cs++; }
        if (cls[0] && r->gi + ci <= 6 && r->si + cs <= 8) {
            for (int e = 0; e < n8; e++) { uint64_t w = cls[e] == 'i' ? gnext(r) : cls[e] == 'u' ? r->c->x[r->si - 1].q[1] : fnext(r); size_t l = (size_t)(t->size - 8 * e < 8 ? t->size - 8 * e : 8); memcpy(buf + 8 * e, &w, l); }
        } else {
            if (t->align > 8) r->sp = (r->sp + 15) & ~15ull;
            if (t->size >= 32 && t->nleaf == 1 && t->leaf[0].k == 'V') r->sp = (r->sp + 31) & ~31ull;   /* a 32-byte vector in memory: 32-aligned */
            memcpy(buf, (const void *)(uintptr_t)r->sp, (size_t)t->size); r->sp += ((uint64_t)t->size + 7) & ~7ull;
        }
        return;
    }
    default: {
        uint64_t v = gnext(r);
        if (t->k == 'i') v = t->size == 1 ? (uint64_t)(int64_t)(int8_t)v : t->size == 2 ? (uint64_t)(int64_t)(int16_t)v : t->size == 4 ? (uint64_t)(int64_t)(int32_t)v : v;
        else if (t->k == 'u') v = t->size == 1 ? (uint8_t)v : t->size == 2 ? (uint16_t)v : t->size == 4 ? (uint32_t)v : v;
        else if (t->k == 'c') v = cbt && m64_in_image(v) ? typed_cb(v, cbt) : m64_callback(v);   /* typed when its prototype is known */
        else if (t->k == 'b') block_fix(v);
        memcpy(buf, &v, t->size > 0 && t->size <= 8 ? (size_t)t->size : 8);
    }
    }
}
/* a result into the program's registers (or its buffer, given in mem) */
static void write_ret(cpu_t *c, const m64_t *t, const char *cls, const uint8_t *buf, uint64_t mem) {
    switch (t->k) {
    case 'v': return;
    case 'f': c->x[0].q[0] = 0; memcpy(&c->x[0].q[0], buf, 4); c->x[0].q[1] = 0; return;
    case 'd': memcpy(&c->x[0].q[0], buf, 8); c->x[0].q[1] = 0; return;
    case 'L': { double v; memcpy(&v, buf, 8); fpush(c, v); return; }
    case 'S': {
        if (!cls[0]) { memcpy((void *)(uintptr_t)mem, buf, (size_t)t->size); c->r[0] = mem; return; }
        int ri = 0, rs = 0; static const int rr[2] = {0, 2};
        for (int e = 0; e < (t->size + 7) / 8; e++) {
            uint64_t w = 0; size_t l = (size_t)(t->size - 8 * e < 8 ? t->size - 8 * e : 8); memcpy(&w, buf + 8 * e, l);
            if (cls[e] == 'i') c->r[rr[ri++]] = w; else if (cls[e] == 'u') c->x[rs - 1].q[1] = w; else { c->x[rs].q[0] = w; c->x[rs].q[1] = 0; rs++; }
        }
        return;
    }
    default: {
        uint64_t v = 0;
        switch (t->size) {
        case 1: v = t->k == 'i' ? (uint64_t)(int64_t)*(const int8_t *)buf : *buf; break;
        case 2: v = t->k == 'i' ? (uint64_t)(int64_t)*(const int16_t *)buf : *(const uint16_t *)buf; break;
        case 4: v = t->k == 'i' ? (uint64_t)(int64_t)*(const int32_t *)buf : *(const uint32_t *)buf; break;
        default: memcpy(&v, buf, 8);
        }
        c->r[0] = v;
    }
    }
}

/* ---------------------------------------------------------------- formats */
/* the kinds of a format's further arguments: 'i' integer or pointer, 'd' double, 'L' long double. kind: 1 printf,
   2 NSString (%@ is an object), 3 scanf (every conversion a pointer). A positional conversion (%2$f, a width *3$)
   types the argument it names: read in order, "%2$s %1$f" typed the double as the string's pointer and the reverse.
   An argument no conversion names stays an integer. Returns how many arguments are typed (the highest named). */
static int fmt_kinds(const char *f, int kind, char *out, int max) {
    int n = 0, top = 0;
    if (!f || max <= 0) return 0;
    memset(out, 'i', (size_t)max);
#define FK_PUT(no, k) do { int no_ = (no); if (no_ >= 1 && no_ <= max) { out[no_ - 1] = (k); if (no_ > top) top = no_; } } while (0)
#define FK_POS(var) do { const char *q_ = p; int v_ = 0; while (*q_ >= '0' && *q_ <= '9' && v_ < 100000) v_ = v_ * 10 + (*q_++ - '0'); if (*q_ == '$' && v_ > 0) { var = v_; p = q_ + 1; } } while (0)
    for (const char *p = f; *p; p++) {
        if (*p != '%') continue;
        p++;
        if (*p == '%') continue;
        int argno = 0; FK_POS(argno);
        if (kind == 3) {
            int sup = 0;
            if (*p == '*') { sup = 1; p++; }
            while (*p && strchr("0123456789hlLqjzt", *p)) p++;
            if (*p == '[') { p++; if (*p == '^') p++; if (*p == ']') p++; while (*p && *p != ']') p++; }
            if (!*p) break;
            if (!sup) FK_PUT(argno ? argno : ++n, 'i');
            continue;
        }
        while (*p && strchr("-+ #0'", *p)) p++;
        if (*p == '*') { p++; int w = 0; FK_POS(w); FK_PUT(w ? w : ++n, 'i'); } else while (*p >= '0' && *p <= '9') p++;
        if (*p == '.') { p++; if (*p == '*') { p++; int w = 0; FK_POS(w); FK_PUT(w ? w : ++n, 'i'); } else while (*p >= '0' && *p <= '9') p++; }
        int L = 0;
        while (*p && strchr("hlLqjztI", *p)) { if (*p == 'L') L = 1; p++; }
        if (!*p) break;
        char k = 0;
        switch (*p) {
        case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A': k = L ? 'L' : 'd'; break;
        case '@': case 'd': case 'i': case 'o': case 'u': case 'x': case 'X': case 'c': case 'C': case 's': case 'S':
        case 'p': case 'n': case 'D': case 'U': case 'O': k = 'i'; break;
        default: break;
        }
        if (k) FK_PUT(argno ? argno : ++n, k);
    }
#undef FK_PUT
#undef FK_POS
    return top;
}
static const char *ns_utf8(uint64_t s) {
    if (!s) return 0;
    return ((const char *(*)(id, SEL))objc_msgSend)((id)(uintptr_t)s, sel_registerName("UTF8String"));
}

/* the program's x86-64 va_list: gp_offset, fp_offset (into the register save area), overflow area, save area */
typedef struct { uint32_t gp, fp; uint64_t ov, save; } xva;
static uint64_t va_int(xva *v) { if (v->gp < 48) { uint64_t w = LD64(0, v->save + v->gp); v->gp += 8; return w; } uint64_t w = LD64(0, v->ov); v->ov += 8; return w; }
static uint64_t va_dbl(xva *v) { if (v->fp < 176) { uint64_t w = LD64(0, v->save + v->fp); v->fp += 16; return w; } uint64_t w = LD64(0, v->ov); v->ov += 8; return w; }
static double va_ld(xva *v) { v->ov = (v->ov + 15) & ~15ull; double d = f80_load((const uint8_t *)(uintptr_t)v->ov); v->ov += 16; return d; }

/* ---------------------------------------------------------------- the call */
static void call_vec(cpu_t *c, void *fn, psig *s);
static void *vstub_new(uint64_t fn, psig *s);
/* Every buffer of a call is its own, on the host stack: a Mac function called here can call back into the program
   (a comparator, an enumeration block, -description for a %@), and a typed call made there used the same per-thread
   buffers, so the outer call's va_list slots (still being read by vprintf), its structures and its result were
   overwritten under it. About 5 KB a level, and a structure over 32 bytes takes its own size. */
static void call_typed(cpu_t *c, void *fn, psig *s, int variadic, int fmt, int fmtkind, const char *xk, int nxk) {
    uint8_t t_vals[MAXA + 64][32] __attribute__((aligned(16)));
    if (s->n < 1) m64_die("a call with no result type");
    for (int k = 0; k < s->n; k++) if (s->t[k].bad) m64_die("a call with a type its encoding does not carry (type %d of %d): a SIMD vector or a structure of them the SDK's headers gave no layout for", k, s->n - 1);
    if (s->vec) { if (variadic) m64_die("a variadic call with a SIMD vector argument"); call_vec(c, fn, s); return; }
    rd r = {c, 0, 0, c->r[4] + 8};
    const m64_t *rt = &s->t[0];
    uint64_t mem = 0;
    if (rt->k == 'S' && !s->cls[0][0]) mem = gnext(&r);   /* a result in memory: the program's buffer comes first */
    void *av[MAXA + 64]; ffi_type *at[MAXA + 64]; int na = 0;
    const char *fstr = 0;
    for (int k = 1; k < s->n; k++, na++) {
        const m64_t *t = &s->t[k]; uint8_t *buf = t_vals[na];
        if (t->k == 'S' && t->size > (int)sizeof t_vals[0]) { if (t->size > 65536) m64_die("a structure argument too large to carry"); buf = __builtin_alloca((size_t)t->size + 16); }
        memset(buf, 0, 16);
        read_arg(&r, t, s->cls[k], buf, s->cb[k]);
        av[na] = buf; at[na] = s->ft[k];
        if (k - 1 == fmt) {
            uint64_t p; memcpy(&p, buf, 8);
            fstr = (fmtkind == 2 || fmtkind == 5) ? ns_utf8(p) : (const char *)(uintptr_t)p;
        }
    }
    int nfixed = na;
    uint64_t slots[128];   /* the rebuilt va_list: read by the callee, so it lives as long as this call, not one block */
    if (fmtkind == 4 || fmtkind == 5 || fmtkind == 6) {   /* 6: vsscanf's, its conversions all pointers */
        /* a va_list after the format: the program's x86-64 one becomes Apple's (a pointer to 8-byte slots) */
        if (fmt + 1 < na) {
            uint64_t vp; memcpy(&vp, av[fmt + 1], 8);
            char kinds[128];
            int nk = fmt_kinds(fstr, fmtkind == 5 ? 2 : fmtkind == 6 ? 3 : 1, kinds, 128);
            if (vp) {
                xva v; memcpy(&v, (const void *)(uintptr_t)vp, sizeof v);
                for (int i = 0; i < nk; i++) {
                    if (kinds[i] == 'd') slots[i] = va_dbl(&v);
                    else if (kinds[i] == 'L') { double d = va_ld(&v); memcpy(&slots[i], &d, 8); }
                    else slots[i] = va_int(&v);
                }
            }
            uint64_t ap = (uint64_t)(uintptr_t)slots; memcpy(av[fmt + 1], &ap, 8);
        }
    } else if (variadic) {
        char kinds[300]; int nk;
        if (xk) { nk = nxk < 300 ? nxk : 300; memcpy(kinds, xk, (size_t)nk); }
        else if (fmt >= 0 && fmtkind) nk = fmt_kinds(fstr, fmtkind, kinds, 64);
        else {
            /* no format to read: further integer registers and a few stack words as integers (open's mode,
               fcntl's and ioctl's argument), then the vector registers the caller said it used (al) */
            nk = 0; int nv = (int)(c->r[0] & 0xff);
            while (r.gi < 6 && nk < 6) kinds[nk++] = 'i';
            for (int i = 0; i < 4; i++) kinds[nk++] = 's';
            while (r.si < nv && r.si < 8 && nk < 64) kinds[nk++] = 'x';
        }
        for (int i = 0; i < nk && na < MAXA + 60; i++, na++) {
            uint8_t *buf = t_vals[na]; uint64_t w;
            switch (kinds[i]) {
            case 'd': case 'x': w = fnext(&r); memcpy(buf, &w, 8); at[na] = &ffi_type_double; break;
            case 'L': { double d = lnext(&r); memcpy(buf, &d, 8); at[na] = &ffi_type_double; break; }
            case 's': w = LD64(0, r.sp); r.sp += 8; memcpy(buf, &w, 8); at[na] = &ffi_type_sint64; break;
            default: w = gnext(&r); memcpy(buf, &w, 8); at[na] = &ffi_type_sint64;
            }
            av[na] = buf;
        }
    }
    ffi_cif cif;
    ffi_status st = (variadic && na > nfixed) ? ffi_prep_cif_var(&cif, FFI_DEFAULT_ABI, (unsigned)nfixed, (unsigned)na, s->ft[0], at)
                                              : ffi_prep_cif(&cif, FFI_DEFAULT_ABI, (unsigned)na, s->ft[0], at);
    if (st != FFI_OK) m64_die("a call libffi cannot make (status %d)", (int)st);
    uint8_t ret[1024] __attribute__((aligned(16)));
    memset(ret, 0, 32);
    for (int k = 1; k < s->n && k - 1 < na; k++) if (s->t[k].pld) { uint64_t p; memcpy(&p, av[k - 1], 8); ld_to_host(p); }
    /* an indirect class result is built in the program's own buffer (its constructor may keep its address) */
    ffi_call(&cif, FFI_FN(fn), rt->ind && mem ? (void *)(uintptr_t)mem : (void *)ret, av);
    for (int k = 1; k < s->n && k - 1 < na; k++) if (s->t[k].pld) { uint64_t p; memcpy(&p, av[k - 1], 8); ld_to_prog(p); }
    if (rt->ind) { c->r[0] = mem; return; }
    /* libffi widens an integer result to a full register (ffi_arg) */
    if ((rt->k == 'i' || rt->k == 'u') && rt->size < 8) {
        ffi_arg a; memcpy(&a, ret, sizeof a);
        if (rt->size == 1) ret[0] = (uint8_t)a; else if (rt->size == 2) { uint16_t v = (uint16_t)a; memcpy(ret, &v, 2); } else { uint32_t v = (uint32_t)a; memcpy(ret, &v, 4); }
    }
    write_ret(c, rt, s->cls[0], ret, mem);
}
void m64_call_host(cpu_t *c, void *fn, const char *const *enc, int n, int variadic, int fmt, int fmtkind, const char *const *const *cb) {
    call_typed(c, fn, psig_list(enc, n, cb), variadic, fmt, fmtkind, 0, 0);
}
/* a message to the Mac: the method's encodings (result, self, _cmd, ...); objc_msgSend on arm64 has no stret variants:
   a result in memory goes by x8, which libffi sets from the result type. fmt: the argument holding a format (counted
   from self), or -1; nilterm: the further arguments are objects up to and with a nil (arrayWithObjects:) */
void m64_send_types(cpu_t *c, void *fn, const char *types, int fmt, int fmtkind, int nilterm) {
    psig *s = psig_types(types);
    if (nilterm) {
        rd r = {c, 0, 0, c->r[4] + 8}; uint8_t b[1024];
        if (s->t[0].k == 'S' && !s->cls[0][0]) gnext(&r);
        for (int k = 1; k < s->n; k++) read_arg(&r, &s->t[k], s->cls[k], b, 0);
        char kinds[260]; int nk = 0;
        while (nk < 256) { uint64_t w = gnext(&r); kinds[nk++] = 'i'; if (!w) break; }
        call_typed(c, fn, s, 1, -1, 0, kinds, nk);
        return;
    }
    call_typed(c, fn, s, fmt >= 0, fmt, fmtkind, 0, 0);
}

/* ---------------------------------------------------------------- blocks the program hands to the Mac */
/* Block_layout: isa, flags (int), reserved, invoke, descriptor {reserved, size, [copy, dispose], [signature]}. The
   invoke function and the copy and dispose helpers of a block made by the program are its code; the Mac calls them,
   so they become host entries in place (the program calling them later lands back in its own code, a64_go). */
static void block_fix(uint64_t b) {
    if (!b) return;
    uint64_t inv = LD64(0, b + 16);
    uint32_t fl = LD32(0, b + 8); uint64_t d = LD64(0, b + 24);
    /* BLOCK_HAS_SIGNATURE: the invoke function's types (the block itself first): a typed entry, which carries structure
       arguments too; otherwise the untyped pool entry */
    const char *sig = 0;
    if (d && (fl & (1u << 30))) sig = (const char *)(uintptr_t)LD64(0, d + 16 + ((fl & (1u << 25)) ? 16 : 0));
    if (m64_in_image(inv)) ST64(0, b + 16, sig ? typed_cb(inv, sig) : m64_callback(inv));
    if (d && (fl & (1u << 25))) {   /* BLOCK_HAS_COPY_DISPOSE */
        for (int k = 0; k < 2; k++) { uint64_t h = LD64(0, d + 16 + 8ull * (uint64_t)k); if (m64_in_image(h)) ST64(0, d + 16 + 8ull * (uint64_t)k, m64_callback(h)); }
    }
}

/* ---------------------------------------------------------------- typed entries: the Mac calling a method of the program */
typedef struct { uint64_t fn; psig *s; } entry_ud;
static void entry_fn(ffi_cif *cif, void *ret, void **args, void *ud_) {
    (void)cif;
    entry_ud *ud = ud_; psig *s = ud->s;
    for (int k = 0; k < s->n; k++) if (s->t[k].bad) m64_die("a callback with a type its encoding does not carry (type %d of %d): a SIMD vector or a structure of them the SDK's headers gave no layout for", k, s->n - 1);
    uint64_t ia[6]; int ni = 0; uint64_t fa[8]; int nf = 0; uint64_t sa[64]; int ns = 0;
    const m64_t *rt = &s->t[0];
    uint8_t rbuf[1024] __attribute__((aligned(16)));
    int mem = rt->k == 'S' && !s->cls[0][0];
    if (mem) ia[ni++] = (uint64_t)(uintptr_t)(!rt->ind && rt->size <= (int)sizeof rbuf ? rbuf : ret);
    uint8_t ldb[8][16] __attribute__((aligned(16))); uint64_t ldp[8]; int nld = 0;   /* "^D" arguments: 80-bit copies */
#define PUTI(v) do { if (ni < 6) ia[ni++] = (v); else if (ns < 64) sa[ns++] = (v); } while (0)
#define PUTF(v) do { if (nf < 8) fa[nf++] = (v); else if (ns < 64) sa[ns++] = (v); } while (0)
    uint64_t fahi[8] = {0};   /* each xmm's upper half: a 16-byte vector fills one whole */
    for (int k = 1; k < s->n; k++) {
        const m64_t *t = &s->t[k]; const uint8_t *a = args[k - 1];
        switch (t->k) {
        case 'f': { uint64_t w = 0; memcpy(&w, a, 4); PUTF(w); break; }
        case 'd': { uint64_t w; memcpy(&w, a, 8); PUTF(w); break; }
        case 'L': { double d; memcpy(&d, a, 8); if (ns & 1) ns++; uint8_t b[16]; f80_store(b, d); if (ns + 2 <= 64) { memcpy(&sa[ns], b, 16); ns += 2; } break; }
        case 'p':
            if (t->pld && nld < 8) {
                uint64_t p; memcpy(&p, a, 8); ldp[nld] = p;
                if (p) { double d; memcpy(&d, (const void *)(uintptr_t)p, 8); f80_store(ldb[nld], d); PUTI((uint64_t)(uintptr_t)ldb[nld]); }
                else PUTI(0);
                nld++; break;
            }
            { uint64_t v; memcpy(&v, a, 8); PUTI(v); } break;
        case 'S': {
            const char *cl = s->cls[k]; int n8 = (t->size + 7) / 8, ci = 0, cs = 0;
            for (int e = 0; e < n8 && cl[0]; e++) { if (cl[e] == 'i') ci++; else if (cl[e] == 's') cs++; }
            if (cl[0] && ni + ci <= 6 && nf + cs <= 8)
                for (int e = 0; e < n8; e++) { uint64_t w = 0; memcpy(&w, a + 8 * e, (size_t)(t->size - 8 * e < 8 ? t->size - 8 * e : 8)); if (cl[e] == 'i') ia[ni++] = w; else if (cl[e] == 'u') fahi[nf - 1] = w; else fa[nf++] = w; }
            else { if (t->align > 8 && (ns & 1)) ns++;
                   if (t->size >= 32 && t->nleaf == 1 && t->leaf[0].k == 'V') while (ns & 3) ns++;   /* 32-aligned */ for (int e = 0; e < n8 && ns < 64; e++) { uint64_t w = 0; memcpy(&w, a + 8 * e, (size_t)(t->size - 8 * e < 8 ? t->size - 8 * e : 8)); sa[ns++] = w; } }
            break;
        }
        default: {
            uint64_t v = 0;
            switch (t->size) {
            case 1: v = t->k == 'i' ? (uint64_t)(int64_t)*(const int8_t *)a : *a; break;
            case 2: v = t->k == 'i' ? (uint64_t)(int64_t)*(const int16_t *)a : *(const uint16_t *)a; break;
            case 4: v = t->k == 'i' ? (uint64_t)(int64_t)*(const int32_t *)a : *(const uint32_t *)a; break;
            default: memcpy(&v, a, 8);
            }
            PUTI(v);
        }
        }
    }
    uint64_t x0 = 0, x1 = 0, rdx = 0;
    extern __thread const uint64_t *m64_call_fahi; extern __thread uint64_t m64_call_xhi[2];
    m64_call_fahi = fahi;
    uint64_t rax = m64_call(ud->fn, ni, ia, nf, fa, ns, sa, &x0, &x1, &rdx);
    for (int i = 0; i < nld; i++) if (ldp[i]) { double d = f80_load(ldb[i]); memcpy((void *)(uintptr_t)ldp[i], &d, 8); }
    switch (rt->k) {
    case 'v': break;
    case 'f': memcpy(ret, &x0, 4); break;
    case 'd': memcpy(ret, &x0, 8); break;
    case 'L': { extern __thread double m64_call_st0; double d = m64_call_st0; memcpy(ret, &d, 8); break; }   /* read before m64_call put the caller's x87 file back */
    case 'S':
        if (mem) { if (!rt->ind && rt->size <= (int)sizeof rbuf) memcpy(ret, rbuf, (size_t)rt->size); }
        else {
            uint64_t gi[2] = {rax, rdx}, gs[2] = {x0, x1}; int ri = 0, rs = 0;
            for (int e = 0; e < (rt->size + 7) / 8; e++) {
                uint64_t w = s->cls[0][e] == 'i' ? gi[ri++] : s->cls[0][e] == 'u' ? m64_call_xhi[rs - 1] : gs[rs++];
                memcpy((uint8_t *)ret + 8 * e, &w, (size_t)(rt->size - 8 * e < 8 ? rt->size - 8 * e : 8));
            }
        }
        break;
    default: {
        /* libffi reads an integer result as a full register */
        ffi_arg v = (ffi_arg)rax;
        if (rt->k == 'i') v = rt->size == 1 ? (ffi_arg)(int64_t)(int8_t)rax : rt->size == 2 ? (ffi_arg)(int64_t)(int16_t)rax : rt->size == 4 ? (ffi_arg)(int64_t)(int32_t)rax : v;
        else if (rt->k == 'u') v = rt->size == 1 ? (uint8_t)rax : rt->size == 2 ? (uint16_t)rax : rt->size == 4 ? (uint32_t)rax : v;
        memcpy(ret, &v, sizeof v);
    }
    }
}
/* typed entries made, both ways: (program function, types) -> entry, entry -> program function */
typedef struct te { uint64_t fn; const char *types; uint64_t code; struct te *nf, *nc; } te;
static te *g_tef[4096], *g_tec[4096]; static pthread_mutex_t g_tem = PTHREAD_MUTEX_INITIALIZER;
static unsigned teh(uint64_t a) { return (unsigned)((a >> 3) * 2654435761u) % 4096; }
uint64_t m64_typed_guest(uint64_t code) {
    pthread_mutex_lock(&g_tem); uint64_t r = 0;
    for (te *e = g_tec[teh(code)]; e; e = e->nc) if (e->code == code) { r = e->fn; break; }
    pthread_mutex_unlock(&g_tem); return r;
}
static void *typed_entry_new(uint64_t fn, const char *types);
void *m64_typed_entry(uint64_t fn, const char *types) {
    pthread_mutex_lock(&g_tem);
    for (te *e = g_tef[teh(fn)]; e; e = e->nf) if (e->fn == fn && (e->types == types || !strcmp(e->types, types))) { pthread_mutex_unlock(&g_tem); return (void *)(uintptr_t)e->code; }
    pthread_mutex_unlock(&g_tem);
    void *code = typed_entry_new(fn, types);
    if (!code) return 0;
    te *e = malloc(sizeof *e); e->fn = fn; e->types = types; e->code = (uint64_t)(uintptr_t)code;
    pthread_mutex_lock(&g_tem); e->nf = g_tef[teh(fn)]; g_tef[teh(fn)] = e; e->nc = g_tec[teh(e->code)]; g_tec[teh(e->code)] = e; pthread_mutex_unlock(&g_tem);
    return code;
}
static uint64_t typed_cb(uint64_t g, const char *types) { void *e = m64_typed_entry(g, types); return e ? (uint64_t)(uintptr_t)e : m64_callback(g); }
static void *typed_entry_new(uint64_t fn, const char *types) {
    psig *s = psig_types(types);
    if (s->n < 1) return 0;
    if (s->vec) return vstub_new(fn, s);   /* a vector: one of this file's own entries, not a libffi closure */
    ffi_cif *cif = calloc(1, sizeof *cif);
    if (ffi_prep_cif(cif, FFI_DEFAULT_ABI, (unsigned)(s->n - 1), s->ft[0], s->ft + 1) != FFI_OK) return 0;
    void *code = 0; ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
    if (!cl) m64_die("no memory for a method entry");
    entry_ud *ud = calloc(1, sizeof *ud); ud->fn = fn; ud->s = s;
    if (ffi_prep_closure_loc(cl, cif, entry_fn, ud, code) != FFI_OK) m64_die("a method entry libffi cannot make");
    return code;
}

/* ---------------------------------------------------------------- SIMD vectors: calls libffi cannot make
   libffi has no vector type, so a signature with one (simd_float3, a simd_float4x4 of four columns, a quaternion) is
   called and entered here, by Apple's arm64 rules, which this does in full for every argument of such a call:
   x0-x7 for integers, pointers and other aggregates up to 16 bytes (two registers, an even pair when 16-aligned);
   v0-v7 for float and double and for a homogeneous aggregate of up to four of one floating-point type or one 8- or
   16-byte vector type (a vector alone is one); a larger aggregate, a 32-byte vector included, by reference to a copy;
   the stack at each value's natural alignment (Apple packs scalars; aggregates take 8-byte steps). Results: x0/x1,
   v0-v3 for a homogeneous aggregate, x8's buffer for anything larger. The program's side is SysV's: a 16-byte vector
   is one whole xmm (classes 's' then 'u'), 8 bytes the low half; larger ones go in memory (no AVX ymm passing). */
typedef struct { int kind, reg, n, esz, off; } aloc;   /* kind 0: x registers, 1: v registers, 2: the stack */
static int hv_of(const m64_t *t, int *n, int *esz) {
    if (t->k == 'f' || t->k == 'd' || t->k == 'L') { *n = 1; *esz = t->k == 'f' ? 4 : 8; return 1; }
    if (t->k != 'S' || t->ind || t->nleaf < 1 || t->nleaf > 4) return 0;
    char k = t->leaf[0].k; int sz = t->leaf[0].size;
    if (!(k == 'f' || k == 'd' || (k == 'V' && (sz == 8 || sz == 16)))) return 0;
    for (int i = 0; i < t->nleaf; i++) if (t->leaf[i].k != k || t->leaf[i].size != sz || t->leaf[i].off != i * sz) return 0;
    if (t->size != t->nleaf * sz) return 0;
    *n = t->nleaf; *esz = sz; return 1;
}
static int byref(const m64_t *t) { int n, e; return t->k == 'S' && (t->size > 16 || t->ind) && !hv_of(t, &n, &e); }
static void stk(int *nsaa, int al, int sz, aloc *l) { *nsaa = (*nsaa + al - 1) & ~(al - 1); l->kind = 2; l->off = *nsaa; l->n = sz; *nsaa += sz; }
static void aa_arg(const m64_t *t, int *ngrn, int *nsrn, int *nsaa, aloc *l) {
    int n, esz;
    memset(l, 0, sizeof *l);
    if (hv_of(t, &n, &esz)) {
        if (*nsrn + n <= 8) { l->kind = 1; l->reg = *nsrn; l->n = n; l->esz = esz; *nsrn += n; return; }
        *nsrn = 8;
        if (t->k == 'S') stk(nsaa, t->align > 8 ? 16 : 8, (t->size + 7) & ~7, l); else stk(nsaa, esz, esz, l);
        return;
    }
    if (t->k == 'S' && !byref(t)) {
        int nr = (t->size + 7) / 8;
        if (t->align >= 16 && (*ngrn & 1)) (*ngrn)++;
        if (*ngrn + nr <= 8) { l->kind = 0; l->reg = *ngrn; l->n = nr; *ngrn += nr; return; }
        *ngrn = 8; stk(nsaa, t->align > 8 ? 16 : 8, (t->size + 7) & ~7, l); return;
    }
    /* an integer, a pointer, or the address of a copy (byref) */
    if (*ngrn < 8) { l->kind = 0; l->reg = (*ngrn)++; l->n = 1; return; }
    int sz = byref(t) ? 8 : t->size > 0 && t->size <= 8 ? t->size : 8;
    stk(nsaa, sz, sz, l);
}
static uint64_t ext(const m64_t *t, const uint8_t *buf) {   /* a scalar integer, widened as Apple's callee may assume */
    uint64_t v = 0;
    switch (t->size) {
    case 1: v = t->k == 'i' ? (uint64_t)(int64_t)*(const int8_t *)buf : *buf; break;
    case 2: { int16_t a; uint16_t b; memcpy(&a, buf, 2); memcpy(&b, buf, 2); v = t->k == 'i' ? (uint64_t)(int64_t)a : b; break; }
    case 4: { int32_t a; uint32_t b; memcpy(&a, buf, 4); memcpy(&b, buf, 4); v = t->k == 'i' ? (uint64_t)(int64_t)a : b; break; }
    default: memcpy(&v, buf, 8);
    }
    return v;
}
void m64_vcall(void *fn, const uint64_t *xr, const void *vr, const void *stk, uint64_t nstk, uint64_t *xo, void *vo);
static void call_vec(cpu_t *c, void *fn, psig *s) {
    rd r = {c, 0, 0, c->r[4] + 8};
    const m64_t *rt = &s->t[0];
    uint64_t mem = 0;
    if (rt->k == 'S' && !s->cls[0][0]) mem = gnext(&r);   /* the program's result buffer comes first (SysV memory) */
    uint64_t xr[9] = {0}, xo[2] = {0};
    uint8_t vr[8][16] __attribute__((aligned(16))) = {{0}}, vo[4][16] __attribute__((aligned(16))) = {{0}};
    uint8_t sk[1024] __attribute__((aligned(16))) = {0};
    int ngrn = 0, nsrn = 0, nsaa = 0;
    for (int k = 1; k < s->n; k++) {
        const m64_t *t = &s->t[k];
        uint8_t *buf = __builtin_alloca((size_t)(t->size > 16 ? t->size : 16) + 16);
        buf = (uint8_t *)(((uintptr_t)buf + 15) & ~(uintptr_t)15); memset(buf, 0, 16);
        read_arg(&r, t, s->cls[k], buf, s->cb[k]);
        aloc l; aa_arg(t, &ngrn, &nsrn, &nsaa, &l);
        uint64_t w = byref(t) ? (uint64_t)(uintptr_t)buf : t->k == 'S' ? 0 : ext(t, buf);
        if (l.kind == 2 && l.off + l.n > (int)sizeof sk) m64_die("a vector call with more stack arguments than this carries");
        if (l.kind == 0) {
            if (t->k == 'S' && !byref(t)) for (int i = 0; i < l.n; i++) memcpy(&xr[l.reg + i], buf + 8 * i, (size_t)(t->size - 8 * i < 8 ? t->size - 8 * i : 8));
            else xr[l.reg] = w;
        } else if (l.kind == 1) {
            for (int i = 0; i < l.n; i++) memcpy(vr[l.reg + i], buf + i * l.esz, (size_t)l.esz);
        } else if (t->k == 'S' && !byref(t)) memcpy(sk + l.off, buf, (size_t)t->size);
        else if (t->k == 'f' || t->k == 'd' || t->k == 'L') memcpy(sk + l.off, buf, (size_t)l.n);
        else memcpy(sk + l.off, &w, (size_t)l.n);
    }
    uint8_t ret[1024] __attribute__((aligned(16))) = {0};
    int n, esz, hv = rt->k != 'v' && hv_of(rt, &n, &esz);
    if (rt->k == 'S' && !hv && (rt->size > 16 || rt->ind)) {
        if (rt->size > (int)sizeof ret && !(rt->ind && mem)) m64_die("a vector call's result is larger than this carries");
        xr[8] = rt->ind && mem ? mem : (uint64_t)(uintptr_t)ret;
    }
    m64_vcall(fn, xr, vr, sk, (uint64_t)((nsaa + 15) & ~15), xo, vo);
    if (rt->ind) { c->r[0] = mem; return; }
    if (hv) for (int i = 0; i < n; i++) memcpy(ret + i * esz, vo[i], (size_t)esz);
    else if (rt->k == 'S' && rt->size <= 16) memcpy(ret, xo, (size_t)rt->size);
    else if (rt->k != 'S' && rt->k != 'v') memcpy(ret, xo, 8);
    write_ret(c, rt, s->cls[0], ret, mem);
}

/* the call itself: x0-x8 and q0-q7 from the arrays, the stack arguments copied below the frame; x0, x1 and q0-q3
   come back */
__asm__(
    ".text\n.p2align 2\n.globl _m64_vcall\n_m64_vcall:\n"
    "  stp x29, x30, [sp, #-48]!\n  mov x29, sp\n  stp x19, x20, [sp, #16]\n  stp x21, x22, [sp, #32]\n"
    "  mov x19, x0\n  mov x20, x1\n  mov x21, x5\n  mov x22, x6\n"
    "  sub sp, sp, x4\n  mov x10, #0\n"
    "1: cmp x10, x4\n  b.hs 2f\n  ldr x11, [x3, x10]\n  str x11, [sp, x10]\n  add x10, x10, #8\n  b 1b\n"
    "2: ldp q0, q1, [x2]\n  ldp q2, q3, [x2, #32]\n  ldp q4, q5, [x2, #64]\n  ldp q6, q7, [x2, #96]\n"
    "  ldp x0, x1, [x20]\n  ldp x2, x3, [x20, #16]\n  ldp x4, x5, [x20, #32]\n  ldp x6, x7, [x20, #48]\n  ldr x8, [x20, #64]\n"
    "  blr x19\n"
    "  mov sp, x29\n  stp x0, x1, [x21]\n  stp q0, q1, [x22]\n  stp q2, q3, [x22, #32]\n"
    "  ldp x21, x22, [sp, #32]\n  ldp x19, x20, [sp, #16]\n  ldp x29, x30, [sp], #48\n  ret\n");

/* entries the Mac calls with vectors: a fixed pool of stubs (no code is made at run time), each loading its number
   and going to one common entry, which saves x0-x8 and q0-q7 and hands them to m64_vstub_c; that answers in the
   same frame */
#define NVSTUB 512
static struct { uint64_t fn; psig *s; } g_vst[NVSTUB]; static int g_nvst; static pthread_mutex_t g_vstm = PTHREAD_MUTEX_INITIALIZER;
extern const uint8_t m64_vstubs[];
__asm__(
    ".text\n.p2align 2\n_m64_vstub_common:\n"
    "  stp x29, x30, [sp, #-16]!\n  mov x29, sp\n  sub sp, sp, #224\n"
    "  stp x0, x1, [sp]\n  stp x2, x3, [sp, #16]\n  stp x4, x5, [sp, #32]\n  stp x6, x7, [sp, #48]\n  str x8, [sp, #64]\n"
    "  stp q0, q1, [sp, #80]\n  stp q2, q3, [sp, #112]\n  stp q4, q5, [sp, #144]\n  stp q6, q7, [sp, #176]\n"
    "  mov x0, x9\n  mov x1, sp\n  add x2, x29, #16\n  bl _m64_vstub_c\n"
    "  ldp x0, x1, [sp]\n  ldp q0, q1, [sp, #80]\n  ldp q2, q3, [sp, #112]\n"
    "  mov sp, x29\n  ldp x29, x30, [sp], #16\n  ret\n"
    ".p2align 3\n.globl _m64_vstubs\n_m64_vstubs:\n"
    "  .set vsi, 0\n  .rept 512\n  mov x9, #vsi\n  b _m64_vstub_common\n  .set vsi, vsi + 1\n  .endr\n");
void m64_vstub_c(uint64_t i, uint64_t *fr, const uint8_t *stack) {
    if (i >= (uint64_t)g_nvst) m64_die("a vector entry that was never made (%llu)", (unsigned long long)i);
    psig *s = g_vst[i].s; const m64_t *rt = &s->t[0];
    uint8_t *q = (uint8_t *)fr + 80;   /* q0-q7, 16 bytes each */
    void *args[MAXA]; int ngrn = 0, nsrn = 0, nsaa = 0;
    for (int k = 1; k < s->n; k++) {
        const m64_t *t = &s->t[k];
        uint8_t *buf = __builtin_alloca((size_t)(t->size > 16 ? t->size : 16) + 16);
        buf = (uint8_t *)(((uintptr_t)buf + 15) & ~(uintptr_t)15); memset(buf, 0, 16);
        aloc l; aa_arg(t, &ngrn, &nsrn, &nsaa, &l);
        if (byref(t)) {   /* the Mac passed the address of its copy */
            uint64_t p = l.kind == 0 ? fr[l.reg] : 0; if (l.kind == 2) memcpy(&p, stack + l.off, 8);
            args[k - 1] = (void *)(uintptr_t)p; continue;
        }
        if (l.kind == 0) for (int j = 0; j < l.n; j++) memcpy(buf + 8 * j, &fr[l.reg + j], t->k == 'S' ? (size_t)(t->size - 8 * j < 8 ? t->size - 8 * j : 8) : 8);
        else if (l.kind == 1) for (int j = 0; j < l.n; j++) memcpy(buf + j * l.esz, q + 16 * (l.reg + j), (size_t)l.esz);
        else memcpy(buf, stack + l.off, (size_t)(t->k == 'S' ? t->size : l.n));
        args[k - 1] = buf;
    }
    uint8_t ret[1024] __attribute__((aligned(16))) = {0};
    int n, esz, hv = rt->k != 'v' && hv_of(rt, &n, &esz);
    void *rp = rt->k == 'S' && !hv && (rt->size > 16 || rt->ind) ? (void *)(uintptr_t)fr[8] : ret;   /* x8: the caller's buffer */
    entry_ud ud = {g_vst[i].fn, s};
    entry_fn(0, rp, args, &ud);
    if (hv) { memset(q, 0, 64); for (int j = 0; j < n; j++) memcpy(q + 16 * j, ret + j * esz, (size_t)esz); }
    else if (rt->k == 'S' && rp == ret) { fr[0] = fr[1] = 0; memcpy(fr, ret, (size_t)rt->size); }
    else if (rt->k != 'S' && rt->k != 'v') memcpy(&fr[0], ret, 8);
}
static void *vstub_new(uint64_t fn, psig *s) {
    pthread_mutex_lock(&g_vstm);
    if (g_nvst >= NVSTUB) m64_die("more than %d program functions the Mac calls with SIMD vectors", NVSTUB);
    int i = g_nvst; g_vst[i].fn = fn; g_vst[i].s = s; __atomic_store_n(&g_nvst, i + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_vstm);
    return (void *)(m64_vstubs + 8 * i);
}

/* a method's types for a selector, when the runtime's own encoding cannot be read (a SIMD vector, which clang leaves
   empty: "16@0:8", "v36@0:816i32", "{?=[4]}"): the signature tools/m64sigs.py wrote from the SDK's headers for that
   selector ("objc:<selector>" in the program's table), joined as a method's types are. Otherwise the types given. */
const char *m64_vec_types(const char *sel, const char *types) {
    if (!sel) return types;
    if (types) {
        psig *ps = psig_types(types);
        int colons = 0; for (const char *p = sel; *p; p++) colons += *p == ':';
        int bad = 0; for (int k = 0; k < ps->n; k++) bad |= ps->t[k].bad;
        if (!bad && ps->n == 3 + colons) return types;
    }
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER; static struct vt { const char *sel; char *types; struct vt *next; } *cache;
    pthread_mutex_lock(&m);
    for (struct vt *v = cache; v; v = v->next) if (!strcmp(v->sel, sel)) { pthread_mutex_unlock(&m); return v->types ? v->types : types; }
    pthread_mutex_unlock(&m);
    for (uint32_t i = 0; i < m64_prog.nsig; i++) {
        const m64_sig *g = &m64_prog.sigs[i];
        if (!g->name || strncmp(g->name, "objc:", 5) || strcmp(g->name + 5, sel)) continue;
        size_t l = 1; for (int k = 0; k < g->n; k++) l += strlen(g->enc[k]);
        char *t = calloc(1, l); for (int k = 0; k < g->n; k++) strcat(t, g->enc[k]);
        struct vt *v = malloc(sizeof *v); v->sel = strdup(sel); v->types = t;
        pthread_mutex_lock(&m); v->next = cache; cache = v; pthread_mutex_unlock(&m);
        if (m64_trace) fprintf(stderr, "m64: [%s] typed from the SDK's headers: %s\n", sel, t);
        return t;
    }
    struct vt *v = malloc(sizeof *v); v->sel = strdup(sel); v->types = 0;   /* none: remembered, the table is not read again */
    pthread_mutex_lock(&m); v->next = cache; cache = v; pthread_mutex_unlock(&m);
    return types;
}
