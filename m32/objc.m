/* Objective-C for rewritten 32-bit Mac programs.

   A 32-bit Mac program was built for the old ("fragile") Objective-C runtime: its classes are structures in its
   __OBJC segment, ids and selectors are 32-bit pointers, and messages pass 32-bit arguments on the stack. That
   runtime does not exist in a 64-bit process, and its structures cannot be handed to the 64-bit runtime, so:

   - every class the program defines is rebuilt in the 64-bit runtime at load (objc_allocateClassPair) as a subclass
     of the real 64-bit superclass; each of its methods is an ffi closure that converts the 64-bit arguments to the
     program's 32-bit view and calls the rewritten method body. Categories go onto their classes the same way.
   - an id the program sees is a 32-bit handle: a small block in low memory whose first word is the program's view of
     the object's class (so isa reads work) followed by the instance variables at the program's own 32-bit offsets.
     The 64-bit object it stands for is found through a table; a native object gets a 16-byte block. Instance
     variables of the program's classes therefore live in the handle block, which is exactly where the program's
     code reads and writes them. Nib outlets reach them through KVC's undefined-key hooks.
   - objc_msgSend from the program looks the method up in the 64-bit runtime. A method of the program's own is called
     directly with the same 32-bit arguments (no conversion); a native method's 64-bit type encoding drives the
     conversion of each argument and of the result (NSRect floats to CGRect doubles, NSInteger widths, ids, SELs).
   - selectors are the program's own selector strings, made unique by name, so a SEL compares equal in both views.

   The 64-bit type encodings do not say whether a 'd' was a CGFloat (float in 32-bit) or a real double, nor whether a
   'q' was NSInteger (32-bit) or long long. Inside structs both are always the narrow type; for scalar arguments the
   selector name decides (time intervals, "Double", "LongLong" and file offsets keep 64 bits). Methods the program
   implements carry their own exact 32-bit encodings. */
#import <Cocoa/Cocoa.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <ffi/ffi.h>
#include <dlfcn.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include "m32.h"

static pthread_mutex_t g_lock;
static int g_trace;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void lock_init(void) {
    pthread_mutexattr_t at; pthread_mutexattr_init(&at); pthread_mutexattr_settype(&at, PTHREAD_MUTEX_RECURSIVE); pthread_mutex_init(&g_lock, &at);
    g_trace = getenv("M32_TRACE") != NULL;
}
#define TR(...) do { if (g_trace) fprintf(stderr, "m32 objc: " __VA_ARGS__); } while (0)

/* ---------------------------------------------------------------- small hash maps (key 0 empty, 1 removed) */
typedef struct { uint64_t k, v; } kv;
typedef struct { kv *t; uint64_t cap, n; } hmap;
static uint64_t hh(uint64_t k) { k ^= k >> 33; k *= 0xff51afd7ed558ccdULL; k ^= k >> 33; return k; }
static void hput(hmap *m, uint64_t k, uint64_t v);
static void hgrow(hmap *m) {
    kv *old = m->t; uint64_t oc = m->cap;
    m->cap = oc ? oc * 2 : 1024; m->t = calloc(m->cap, sizeof(kv)); m->n = 0;
    for (uint64_t i = 0; i < oc; i++) if (old[i].k > 1) hput(m, old[i].k, old[i].v);
    free(old);
}
static void hput(hmap *m, uint64_t k, uint64_t v) {
    if ((m->n + 1) * 2 > m->cap) hgrow(m);
    uint64_t i = hh(k) & (m->cap - 1), tomb = ~0ull;
    for (;; i = (i + 1) & (m->cap - 1)) {
        if (m->t[i].k == k) { m->t[i].v = v; return; }
        if (m->t[i].k == 1 && tomb == ~0ull) tomb = i;
        if (!m->t[i].k) break;
    }
    if (tomb != ~0ull) i = tomb; else m->n++;
    m->t[i].k = k; m->t[i].v = v;
}
static int hget(hmap *m, uint64_t k, uint64_t *v) {
    if (!m->cap) return 0;
    for (uint64_t i = hh(k) & (m->cap - 1);; i = (i + 1) & (m->cap - 1)) {
        if (m->t[i].k == k) { if (v) *v = m->t[i].v; return 1; }
        if (!m->t[i].k) return 0;
    }
}
static void hdel(hmap *m, uint64_t k) {
    if (!m->cap) return;
    for (uint64_t i = hh(k) & (m->cap - 1);; i = (i + 1) & (m->cap - 1)) {
        if (m->t[i].k == k) { m->t[i].k = 1; return; }
        if (!m->t[i].k) return;
    }
}

static hmap g_o2h, g_h2o;          /* 64-bit object <-> handle */
static hmap g_sel;                 /* SEL -> the program's selector (a string in low memory) */
static hmap g_pcls;                /* Class (or metaclass) of the program's -> index into g_cls + 1 */
static hmap g_imps;                /* IMP of a closure -> its method record */
static hmap g_sigs;                /* Method (or class^sel) -> parsed native signature */

/* ---------------------------------------------------------------- selectors */
static uint32_t sel32(SEL s) {
    if (!s) return 0;
    pthread_once(&g_once, lock_init);
    uint64_t v; pthread_mutex_lock(&g_lock);
    if (!hget(&g_sel, (uint64_t)(uintptr_t)s, &v)) { v = A32(lo_strdup(sel_getName(s))); hput(&g_sel, (uint64_t)(uintptr_t)s, v); }
    pthread_mutex_unlock(&g_lock); return (uint32_t)v;
}
static SEL sel64(uint32_t s) { return s ? sel_registerName((const char *)P(s)) : NULL; }
/* the program's own copy of a selector name becomes the one value for that selector, unless one was chosen already */
static uint32_t sel_canon(uint32_t s) {
    SEL k = sel64(s); uint64_t v;
    pthread_mutex_lock(&g_lock);
    if (!hget(&g_sel, (uint64_t)(uintptr_t)k, &v)) { v = s; hput(&g_sel, (uint64_t)(uintptr_t)k, v); }
    pthread_mutex_unlock(&g_lock); return (uint32_t)v;
}

/* ---------------------------------------------------------------- the program's classes */
/* Nib loading sets an outlet with the class's setter or, failing that, straight into a 64-bit instance variable of
   that name; it never asks KVC. So each object instance variable of the program's classes also exists as a 64-bit
   ivar ("mirror"); whatever lands there is moved into the handle block before the program next runs a method of
   that object. */
typedef struct { Ivar iv; uint32_t off; } mirror;
typedef struct { uint32_t c32, m32, size32; Class c64; int nmir, anymir; mirror *mir; } pcls;
static pcls g_cls[4096]; static int g_ncls;
static const pcls *pcls_of(Class c) {          /* the nearest class of the program's at or above c */
    for (; c; c = class_getSuperclass(c)) { uint64_t i; if (hget(&g_pcls, (uint64_t)(uintptr_t)c, &i)) return &g_cls[i - 1]; }
    return NULL;
}

/* ---------------------------------------------------------------- handles */
static uint32_t cls_handle(Class c);
@interface M32Reaper : NSObject { @public uint32_t h; uintptr_t o; } @end
@implementation M32Reaper
- (void)dealloc {     /* the object this handle stood for is gone: the handle and its block go with it */
    pthread_mutex_lock(&g_lock);
    uint64_t v;
    if (hget(&g_h2o, h, &v) && v == o) { hdel(&g_h2o, h); hdel(&g_o2h, o); lo_free(P(h)); }
    pthread_mutex_unlock(&g_lock);
    [super dealloc];
}
@end
static char g_reaper_key;

static void map_pair(uint32_t h, id o) { hput(&g_o2h, (uint64_t)(uintptr_t)o, h); hput(&g_h2o, h, (uint64_t)(uintptr_t)o); }

uint32_t m32_h(void *obj) {
    id o = (id)obj; if (!o) return 0;
    pthread_once(&g_once, lock_init);
    uint64_t v;
    pthread_mutex_lock(&g_lock);
    int found = hget(&g_o2h, (uint64_t)(uintptr_t)o, &v);
    pthread_mutex_unlock(&g_lock);
    if (found) return (uint32_t)v;
    Class c = object_getClass(o);
    if (class_isMetaClass(c)) return cls_handle((Class)o);
    const pcls *pc = pcls_of(c);
    uint32_t size = pc ? (pc->size32 < 16 ? 16 : pc->size32) : 16;
    uint32_t *b = lo_alloc(size, 1);
    b[0] = pc ? pc->c32 : cls_handle(c);
    pthread_mutex_lock(&g_lock);
    if (hget(&g_o2h, (uint64_t)(uintptr_t)o, &v)) { pthread_mutex_unlock(&g_lock); lo_free(b); return (uint32_t)v; }   /* another thread won */
    map_pair(A32(b), o);
    pthread_mutex_unlock(&g_lock);
    if (!((uintptr_t)o & 1)) {                    /* tagged pointers are values, never freed */
        M32Reaper *r = [M32Reaper new]; r->h = A32(b); r->o = (uintptr_t)o;
        objc_setAssociatedObject(o, &g_reaper_key, r, OBJC_ASSOCIATION_RETAIN_NONATOMIC); [r release];
    }
    return A32(b);
}
static int g_quiet;
void *m32_o(uint32_t h) {
    if (!h) return nil;
    pthread_once(&g_once, lock_init);
    uint64_t v; pthread_mutex_lock(&g_lock); int f = hget(&g_h2o, h, &v); pthread_mutex_unlock(&g_lock);
    if (f) return (void *)(uintptr_t)v;
    if (!g_quiet) fprintf(stderr, "m32 objc: %#x is not an object this program was given; treated as nil\n", h);
    return nil;
}
#define H(o) m32_h((void *)(o))
#define O(h) ((id)m32_o(h))

/* Opaque native pointers that are not objects (EventRef, MenuRef, ATSUI objects...): a 32-bit stand-in per pointer.
   The stand-in is a small zeroed low-memory block, so code that only stores and passes it never sees 64 bits. */
static hmap g_p2h, g_h2p;
uint32_t m32_ph(void *p) {
    if (!p) return 0;
    if (!((uintptr_t)p >> 32)) return (uint32_t)(uintptr_t)p;          /* already a low address (one of ours) */
    pthread_once(&g_once, lock_init);
    uint64_t v; pthread_mutex_lock(&g_lock);
    if (!hget(&g_p2h, (uint64_t)(uintptr_t)p, &v)) { v = A32(lo_alloc(16, 1)); hput(&g_p2h, (uint64_t)(uintptr_t)p, v); hput(&g_h2p, v, (uint64_t)(uintptr_t)p); }
    pthread_mutex_unlock(&g_lock); return (uint32_t)v;
}
void *m32_hp(uint32_t h) {
    if (!h) return NULL;
    pthread_once(&g_once, lock_init);
    uint64_t v; pthread_mutex_lock(&g_lock); int f = hget(&g_h2p, h, &v); pthread_mutex_unlock(&g_lock);
    return f ? (void *)(uintptr_t)v : (void *)(uintptr_t)h;                 /* not a stand-in: a low address of ours */
}

/* a native class in the program's view: a structure shaped like an old runtime class (isa, super_class, name,
   version, info, instance_size, ...), so code that reads a class's name or super_class finds them */
static uint32_t cls_handle(Class c) {
    if (!c) return 0;
    uint64_t v;
    pthread_mutex_lock(&g_lock); int f = hget(&g_o2h, (uint64_t)(uintptr_t)c, &v); pthread_mutex_unlock(&g_lock);
    if (f) return (uint32_t)v;
    int meta = class_isMetaClass(c);
    uint32_t *b = lo_alloc(48, 1);
    pthread_mutex_lock(&g_lock); map_pair(A32(b), (id)c); pthread_mutex_unlock(&g_lock);
    b[2] = A32(lo_strdup(class_getName(c))); b[4] = meta ? 2 : 1; b[5] = 4;
    b[0] = meta ? cls_handle(object_getClass((id)c)) : cls_handle(object_getClass((id)c));
    b[1] = cls_handle(class_getSuperclass(c));
    return A32(b);
}

/* ---------------------------------------------------------------- types: one node describes a value in both views */
enum { K_V, K_INT, K_FLT, K_OBJ, K_SEL, K_STR, K_PTR, K_ST, K_FN, K_OPAQUE };
typedef struct tn {
    uint8_t k, s32, s64, a32, a64, sgn;
    uint16_t n;                 /* struct: fields */
    struct tn **f; uint16_t *o32, *o64;
    struct tn *pt;              /* pointer: what it points to (NULL: unknown) */
    ffi_type *ft;
    char *name;                 /* struct tag */
} tn;
static int long_sel(const char *s) {     /* 'q' that stays 64-bit in the 32-bit view */
    return s && (strstr(s, "LongLong") || strstr(s, "FileOffset") || strstr(s, "offsetInFile") || strstr(s, "seekToEndOfFile") || strstr(s, "fileSize"));
}
static int double_sel(const char *s) {   /* 'd' that was a real double (not CGFloat) in the 32-bit view */
    static const char *const w[] = {"Interval", "Delay", "elay:", "Duration", "duration", "Date", "Double", "Time", "time", "econds", "imeout", 0};
    if (!s) return 0;
    for (int i = 0; w[i]; i++) if (strstr(s, w[i])) return 1;
    return 0;
}
static ffi_type *int_ft(int s, int sg) {
    switch (s) { case 1: return sg ? &ffi_type_sint8 : &ffi_type_uint8; case 2: return sg ? &ffi_type_sint16 : &ffi_type_uint16;
                 case 4: return sg ? &ffi_type_sint32 : &ffi_type_uint32; default: return sg ? &ffi_type_sint64 : &ffi_type_uint64; }
}
static tn *mk(int k, int s32, int s64) { tn *t = calloc(1, sizeof *t); t->k = k; t->s32 = s32; t->s64 = s64; t->a32 = s32 > 4 ? 4 : s32 ? s32 : 1; t->a64 = s64 ? s64 : 1; return t; }
static const char *skip_type(const char *p);
static const char *skip_quals(const char *p) { while (*p && strchr("rnNoORVA", *p)) p++; return p; }
static const char *skip_num(const char *p) { if (*p == '-') p++; while (*p >= '0' && *p <= '9') p++; return p; }
static const char *skip_type(const char *p) {
    p = skip_quals(p);
    switch (*p) {
    case '{': case '(': { char close = *p == '{' ? '}' : ')'; int d = 0;
        for (; *p; p++) { if (*p == '{' || *p == '(') d++; else if (*p == '}' || *p == ')') { if (--d == 0) return p + 1; } else if (*p == '"') { p++; while (*p && *p != '"') p++; } }
        (void)close; return p; }
    case '[': { int d = 0; for (; *p; p++) { if (*p == '[') d++; else if (*p == ']' && --d == 0) return p + 1; } return p; }
    case '^': return skip_type(p + 1);
    case '@': p++; if (*p == '?') return p + 1; if (*p == '"') { p++; while (*p && *p != '"') p++; if (*p) p++; } return p;
    case 'b': return skip_num(p + 1);
    case 0: return p;
    default: return p + 1;
    }
}
static void layout(tn *t) {
    uint32_t o32 = 0, o64 = 0, a32 = 1, a64 = 1;
    t->o32 = calloc(t->n + 1, 2); t->o64 = calloc(t->n + 1, 2);
    for (int i = 0; i < t->n; i++) {
        tn *f = t->f[i];
        o32 = (o32 + f->a32 - 1) & ~(f->a32 - 1u); o64 = (o64 + f->a64 - 1) & ~(f->a64 - 1u);
        t->o32[i] = o32; t->o64[i] = o64; o32 += f->s32; o64 += f->s64;
        if (f->a32 > a32) a32 = f->a32; if (f->a64 > a64) a64 = f->a64;
    }
    t->a32 = a32; t->a64 = a64;
    t->s32 = (o32 + a32 - 1) & ~(a32 - 1); t->s64 = (o64 + a64 - 1) & ~(a64 - 1);
    if (!t->n) { t->s32 = t->s64 = 0; }
    t->ft = calloc(1, sizeof(ffi_type)); t->ft->type = FFI_TYPE_STRUCT;
    t->ft->elements = calloc(t->n + 1, sizeof(ffi_type *));
    for (int i = 0; i < t->n; i++) t->ft->elements[i] = t->f[i]->ft;
}
/* abi: 64 = the encoding is a 64-bit runtime's (the 32-bit view is derived), 32 = the program's own (the 64-bit view
   is derived). ctx: 0 an argument or result, 1 a struct field, 2 what a pointer points to. */
static tn *parse(const char **pp, int abi, int ctx, const char *sel) {
    const char *p = skip_quals(*pp); tn *t;
    char c = *p++;
    switch (c) {
    case 'c': t = mk(K_INT, 1, 1); t->sgn = 1; break;
    case 'C': case 'B': t = mk(K_INT, 1, 1); break;
    case 's': t = mk(K_INT, 2, 2); t->sgn = 1; break;
    case 'S': t = mk(K_INT, 2, 2); break;
    case 'i': t = mk(K_INT, 4, 4); t->sgn = 1; break;
    case 'I': t = mk(K_INT, 4, 4); break;
    case 'l': t = abi == 32 ? mk(K_INT, 4, 8) : mk(K_INT, 4, 4); t->sgn = 1; break;
    case 'L': t = abi == 32 ? mk(K_INT, 4, 8) : mk(K_INT, 4, 4); break;
    case 'q': case 'Q':
        t = abi == 32 ? mk(K_INT, 8, 8) : mk(K_INT, ctx != 1 && long_sel(sel) ? 8 : 4, 8); t->sgn = c == 'q'; break;
    case 'f':
        if (abi == 64) t = mk(K_FLT, 4, 4);
        else t = mk(K_FLT, 4, ctx == 1 || !(sel && strstr(sel, "loat")) ? 8 : 4);        /* a CGFloat, unless it says float */
        break;
    case 'd': t = abi == 32 ? mk(K_FLT, 8, 8) : mk(K_FLT, ctx != 1 && double_sel(sel) ? 8 : 4, 8); break;
    case 'D': t = mk(K_FLT, 12, 16); break;
    case 'v': t = mk(K_V, 0, 0); break;
    case '@': t = mk(K_OBJ, 4, 8);
        if (*p == '?') p++; else if (*p == '"') { p++; while (*p && *p != '"') p++; if (*p) p++; }
        break;
    case '#': t = mk(K_OBJ, 4, 8); break;
    case ':': t = mk(K_SEL, 4, 8); break;
    case '*': t = mk(K_STR, 4, 8); break;
    case '?': t = mk(K_FN, 4, 8); break;
    case '^': t = mk(K_PTR, 4, 8);
        if (*p == '?') { t->k = K_FN; p++; }
        else if (*p == 'v' || *p == 'c' || *p == 'C' || *p == '{' && !strchr(p, '=')) p = skip_type(p);   /* bytes or an opaque struct: as is */
        else { const char *q = p; t->pt = parse(&q, abi, 2, sel); p = q; if (t->pt->k == K_OPAQUE || t->pt->k == K_V) t->pt = NULL; }
        break;
    case '{': case '(': {
        const char *e = p; while (*e && *e != '=' && *e != '}' && *e != ')') e++;
        t = mk(K_ST, 0, 0); t->name = strndup(p, e - p);
        if (*e != '=') { t->k = K_OPAQUE; p = *e ? e + 1 : e; break; }
        p = e + 1;
        tn *fs[64]; int n = 0;
        while (*p && *p != '}' && *p != ')') {
            if (*p == '"') { p++; while (*p && *p != '"') p++; if (*p) p++; continue; }   /* field name */
            const char *q = p; tn *f = parse(&q, abi, 1, sel); p = q;
            if (n < 64) fs[n++] = f;
        }
        if (*p) p++;
        if (c == '(') {        /* a union: the largest member, as bytes */
            uint32_t m32 = 0, m64 = 0; for (int i = 0; i < n; i++) { if (fs[i]->s32 > m32) m32 = fs[i]->s32; if (fs[i]->s64 > m64) m64 = fs[i]->s64; }
            t->k = K_OPAQUE; t->s32 = m32; t->s64 = m64; break;
        }
        t->n = n; t->f = malloc(n * sizeof(tn *)); memcpy(t->f, fs, n * sizeof(tn *));
        layout(t); break; }
    case '[': {
        int cnt = (int)strtol(p, (char **)&p, 10);
        const char *q = p; tn *el = parse(&q, abi, 1, sel); p = q; if (*p == ']') p++;
        t = mk(K_ST, 0, 0); t->n = cnt > 256 ? 256 : cnt; t->f = malloc(t->n * sizeof(tn *));
        for (int i = 0; i < t->n; i++) t->f[i] = el;
        layout(t); break; }
    case 'b': t = mk(K_OPAQUE, 4, 4); p = skip_num(p); break;
    default: t = mk(K_OPAQUE, 4, 8); break;
    }
    if (!t->ft) switch (t->k) {
        case K_V: t->ft = &ffi_type_void; break;
        case K_INT: t->ft = int_ft(t->s64, t->sgn); break;
        case K_FLT: t->ft = t->s64 == 4 ? &ffi_type_float : t->s64 == 8 ? &ffi_type_double : &ffi_type_longdouble; break;
        case K_OPAQUE: if (t->s64 <= 8) { t->ft = int_ft(t->s64 ? t->s64 : 8, 0); break; } /* fall through */
        default: t->ft = &ffi_type_pointer; break;
    }
    if (t->k == K_FLT) { t->a32 = 4; t->a64 = t->s64 > 8 ? 16 : t->s64; }
    *pp = skip_num(p);
    return t;
}
static int needs_conv(const tn *t) {
    if (!t) return 0;
    if (t->k == K_ST) { for (int i = 0; i < t->n; i++) if (needs_conv(t->f[i])) return 1; return t->s32 != t->s64; }
    return t->k != K_OPAQUE && (t->s32 != t->s64 || t->k == K_OBJ || t->k == K_SEL);
}

static int64_t rd_int(const void *p, int s, int sg) {
    switch (s) { case 1: return sg ? *(int8_t *)p : *(uint8_t *)p; case 2: return sg ? *(int16_t *)p : *(uint16_t *)p;
                 case 4: return sg ? *(int32_t *)p : *(uint32_t *)p; default: return *(int64_t *)p; }
}
static void wr_int(void *p, int s, int64_t v) { memcpy(p, &v, s); }   /* little-endian: the low bytes */
static double rd_flt(const void *p, int s) { if (s == 4) return *(float *)p; if (s == 8) return *(double *)p; return (double)*(long double *)p; }
static void wr_flt(void *p, int s, double v) { if (s == 4) *(float *)p = (float)v; else if (s == 8) *(double *)p = v; else { long double l = v; memcpy(p, &l, 10); } }

static void to64(const tn *t, const uint8_t *s, uint8_t *d) {
    switch (t->k) {
    case K_INT: { int64_t v = rd_int(s, t->s32, t->sgn);
        if (t->s32 == 4 && t->s64 == 8 && (uint32_t)v == 0x7fffffff) v = INT64_MAX;     /* NSNotFound */
        wr_int(d, t->s64, v); break; }
    case K_FLT: wr_flt(d, t->s64, rd_flt(s, t->s32)); break;
    case K_OBJ: { id o = O(*(uint32_t *)s); memcpy(d, &o, 8); break; }
    case K_SEL: { SEL x = sel64(*(uint32_t *)s); memcpy(d, &x, 8); break; }
    case K_STR: case K_PTR: case K_FN: { uint64_t v = *(uint32_t *)s; memcpy(d, &v, 8); break; }
    case K_ST: for (int i = 0; i < t->n; i++) to64(t->f[i], s + t->o32[i], d + t->o64[i]); break;
    case K_OPAQUE: memcpy(d, s, t->s32 < t->s64 ? t->s32 : t->s64); break;
    }
}
static uint32_t low_copy(const void *p, size_t n) { void *d = lo_alloc((uint32_t)n, 0); memcpy(d, p, n); return A32(d); }
static void to32(const tn *t, const uint8_t *s, uint8_t *d) {
    switch (t->k) {
    case K_INT: { int64_t v = rd_int(s, t->s64, t->sgn);
        if (t->s64 == 8 && t->s32 == 4 && v == INT64_MAX) v = 0x7fffffff;
        wr_int(d, t->s32, v); break; }
    case K_FLT: wr_flt(d, t->s32, rd_flt(s, t->s64)); break;
    case K_OBJ: { id o; memcpy(&o, s, 8); *(uint32_t *)d = H(o); break; }
    case K_SEL: { SEL x; memcpy(&x, s, 8); *(uint32_t *)d = sel32(x); break; }
    case K_STR: { uint64_t v; memcpy(&v, s, 8); *(uint32_t *)d = v >> 32 ? low_copy((void *)v, strlen((char *)v) + 1) : (uint32_t)v; break; }
    case K_PTR: case K_FN: { uint64_t v; memcpy(&v, s, 8);
        if (v >> 32) { fprintf(stderr, "m32 objc: a native pointer above 4 GB (%#llx) cannot be given to the program; it gets 0\n", v); v = 0; }
        *(uint32_t *)d = (uint32_t)v; break; }
    case K_ST: for (int i = 0; i < t->n; i++) to32(t->f[i], s + t->o64[i], d + t->o32[i]); break;
    case K_OPAQUE: memcpy(d, s, t->s32 < t->s64 ? t->s32 : t->s64); break;
    }
}
static uint32_t words32(const tn *t) { return (t->s32 + 3) / 4; }

/* ---------------------------------------------------------------- signatures */
typedef struct { int n; tn **a; tn *ret; ffi_cif cif; ffi_type **at; int words; int var_at, var_kind; } sig;
static void var_kind_of(const char *sel, sig *g) {
    /* methods that take a variable argument list, known by their last selector part: "...Format:" (printf-style)
       or "...Objects:" / "...ObjectsAndKeys:" (a nil-terminated list of objects) */
    g->var_at = -1; g->var_kind = 0;
    int parts = 0; const char *last = sel, *p;
    for (p = sel; *p; p++) if (*p == ':') { parts++; if (p[1]) last = p + 1; }
    if (!parts) return;
    size_t l = strlen(last); if (l < 2) return;
    char comp[128]; snprintf(comp, sizeof comp, "%.*s", (int)(l - 1), last);
    size_t cl = strlen(comp);
    if ((cl >= 6 && !strcasecmp(comp + cl - 6, "format"))) { g->var_kind = 1; g->var_at = 2 + parts; }
    else if ((cl >= 7 && !strcmp(comp + cl - 7, "Objects")) || (cl >= 14 && !strcmp(comp + cl - 14, "ObjectsAndKeys"))) { g->var_kind = 2; g->var_at = 2 + parts; }
}
static sig *sig_parse(const char *enc, int abi, const char *sel, const char *enc32) {
    sig *g = calloc(1, sizeof *g);
    tn *a[64]; int n = 0;
    const char *p = enc;
    g->ret = parse(&p, abi, 0, sel);
    while (*p && n < 64) { a[n++] = parse(&p, abi, 0, sel); }
    if (enc32) {               /* the program's own encoding is exact for the 32-bit side: take its sizes */
        const char *q = enc32; tn *r32 = parse(&q, 32, 0, sel); int i = 0;
        if (r32->k == g->ret->k && r32->k != K_ST) { g->ret->s32 = r32->s32; }
        while (*q && i < n) { tn *x = parse(&q, 32, 0, sel); if (x->k == a[i]->k && x->k != K_ST && x->k != K_PTR) a[i]->s32 = x->s32; i++; }
    }
    g->n = n; g->a = malloc(n * sizeof(tn *)); memcpy(g->a, a, n * sizeof(tn *));
    g->at = malloc((n ? n : 1) * sizeof(ffi_type *));
    for (int i = 0; i < n; i++) { g->at[i] = g->a[i]->ft; if (i >= 2) g->words += words32(g->a[i]); }
    var_kind_of(sel, g);
    if (ffi_prep_cif(&g->cif, FFI_DEFAULT_ABI, n, g->ret->ft, g->at) != FFI_OK) { free(g); return NULL; }
    return g;
}
static const char *g_last_sel;
static sig *native_sig(Class cls, SEL sel, id self) {
    Method m = class_getInstanceMethod(cls, sel);
    uint64_t key = m ? (uint64_t)(uintptr_t)m : ((uint64_t)(uintptr_t)cls ^ ((uint64_t)(uintptr_t)sel << 1)) | 1ull << 63;
    uint64_t v;
    pthread_mutex_lock(&g_lock); int f = hget(&g_sigs, key, &v); pthread_mutex_unlock(&g_lock);
    if (f) return (sig *)(uintptr_t)v;
    char buf[1024]; const char *enc = m ? method_getTypeEncoding(m) : NULL;
    if (!enc) {            /* forwarded or dynamic: ask the object for the signature */
        NSMethodSignature *ms = nil;
        @try { ms = [self methodSignatureForSelector:sel]; } @catch (id e) { ms = nil; }
        if (!ms) return NULL;
        snprintf(buf, sizeof buf, "%s", ms.methodReturnType);
        for (NSUInteger i = 0; i < ms.numberOfArguments; i++) strlcat(buf, [ms getArgumentTypeAtIndex:i], sizeof buf);
        enc = buf;
    }
    sig *g = sig_parse(enc, 64, sel_getName(sel), NULL);
    if (!g) return NULL;
    pthread_mutex_lock(&g_lock); hput(&g_sigs, key, (uint64_t)(uintptr_t)g); pthread_mutex_unlock(&g_lock);
    return g;
}

/* ---------------------------------------------------------------- variable argument lists */
typedef struct { ffi_type *t[64]; void *v[64]; uint64_t store[64]; int n; } vargs;
static void va_add(vargs *x, ffi_type *t, uint64_t bits) { if (x->n >= 64) return; x->store[x->n] = bits; x->t[x->n] = t; x->v[x->n] = &x->store[x->n]; x->n++; }
/* printf/NSString-format arguments from the 32-bit stack, each widened the way the 64-bit callee reads it */
static void va_format(vargs *x, const char *f, const uint32_t *va) {
    int k = 0;
    for (const char *p = f; *p; p++) {
        if (*p != '%') continue;
        p++; if (*p == '%') continue;
        while (*p && strchr("-+ #0'", *p)) p++;
        if (*p == '*') { va_add(x, &ffi_type_sint32, (uint64_t)(int64_t)(int32_t)va[k++]); p++; } else while (*p >= '0' && *p <= '9') p++;
        if (*p == '$') return;                                   /* positional arguments: not supported */
        if (*p == '.') { p++; if (*p == '*') { va_add(x, &ffi_type_sint32, (uint64_t)(int64_t)(int32_t)va[k++]); p++; } else while (*p >= '0' && *p <= '9') p++; }
        int ll = 0;
        for (;; p++) { if (*p == 'l' || *p == 'q' || *p == 'L' || *p == 'j') ll++; else if (*p == 'h' || *p == 'z' || *p == 't') ; else break; }
        if (*p == 'q') ll = 2;
        switch (*p) {
        case 'd': case 'i': case 'D':
            if (ll >= 2) { va_add(x, &ffi_type_sint64, va[k] | (uint64_t)va[k + 1] << 32); k += 2; }
            else va_add(x, &ffi_type_sint64, (uint64_t)(int64_t)(int32_t)va[k++]);
            break;
        case 'u': case 'x': case 'X': case 'o': case 'c': case 'C': case 'U': case 'O':
            if (ll >= 2) { va_add(x, &ffi_type_uint64, va[k] | (uint64_t)va[k + 1] << 32); k += 2; }
            else va_add(x, &ffi_type_uint64, va[k++]);
            break;
        case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A': {
            uint64_t b; memcpy(&b, va + k, 8); k += 2; va_add(x, &ffi_type_double, b); break; }
        case 's': case 'S': case 'p': va_add(x, &ffi_type_pointer, va[k++]); break;
        case '@': va_add(x, &ffi_type_pointer, (uint64_t)(uintptr_t)O(va[k++])); break;
        default: return;
        }
    }
}
uint32_t m32_fmt_string(uint32_t fmt, const uint32_t *va) {
    NSString *f = O(fmt); if (!f) return 0;
    vargs x = {0};
    id cls = [NSString class]; SEL s = @selector(stringWithFormat:);
    va_add(&x, &ffi_type_pointer, (uint64_t)(uintptr_t)cls); va_add(&x, &ffi_type_pointer, (uint64_t)(uintptr_t)s); va_add(&x, &ffi_type_pointer, (uint64_t)(uintptr_t)f);
    va_format(&x, f.UTF8String, va);
    ffi_cif cif; id r = nil;
    if (ffi_prep_cif_var(&cif, FFI_DEFAULT_ABI, 3, x.n, &ffi_type_pointer, x.t) == FFI_OK) ffi_call(&cif, FFI_FN(objc_msgSend), &r, x.v);
    return H(r);
}

/* ---------------------------------------------------------------- the program's methods */
typedef struct { uint32_t imp32, sel32; SEL sel; sig *g; int stret32, fpret; ffi_closure *cl; void *code; const char *cls; } pmeth;

static BOOL no_direct(id self, SEL _cmd) { return NO; }
static void sync_mirrors(id o) {
    if (!o || ((uintptr_t)o & 1)) return;
    Class c = object_getClass(o); if (class_isMetaClass(c)) return;
    const pcls *pc = pcls_of(c);
    if (!pc || !pc->anymir) return;
    uint32_t h = H(o);
    for (; pc; pc = pcls_of(class_getSuperclass(pc->c64)))
        for (int i = 0; i < pc->nmir; i++) {
            id v = object_getIvar(o, pc->mir[i].iv);
            if (v) { *(uint32_t *)((uint8_t *)P(h) + pc->mir[i].off) = H(v); object_setIvar(o, pc->mir[i].iv, nil); TR("outlet %s.%s\n", class_getName(c), ivar_getName(pc->mir[i].iv)); }
        }
}
static void closure_fn(ffi_cif *cif, void *ret, void **av, void *ud) {
    pmeth *pm = ud; sig *g = pm->g;
    uint32_t w[160]; int n = 0; uint8_t *tmp = NULL;
    (void)cif;
    if (pm->stret32) { tmp = lo_alloc(g->ret->s32 + 4, 1); w[n++] = A32(tmp); }
    sync_mirrors(*(id *)av[0]);
    w[n++] = H(*(id *)av[0]); w[n++] = pm->sel32;
    for (int i = 2; i < g->n && n < 150; i++) {
        tn *t = g->a[i]; memset(&w[n], 0, 4 * words32(t));
        if (t->k == K_PTR && t->pt && needs_conv(t->pt)) {        /* a pointer to something shaped differently: a low copy */
            void *p = *(void **)av[i]; uint8_t *lo = NULL;
            if (p) { lo = lo_alloc(t->pt->s32 + 4, 1); to32(t->pt, p, lo); }
            w[n] = A32(lo);
        } else to32(t, av[i], (uint8_t *)&w[n]);
        n += words32(t);
    }
    if (g_trace) fprintf(stderr, "m32 objc: -> %s %s\n", pm->cls, sel_getName(pm->sel));
    if (pm->fpret) { long double r = m32_call_fp(pm->imp32, w, n); wr_flt(ret, g->ret->s64, (double)r); }
    else {
        uint64_t r = m32_call(pm->imp32, w, n);
        tn *rt = g->ret;
        if (rt->k == K_V) ;
        else if (rt->k == K_ST) to64(rt, pm->stret32 ? tmp : (uint8_t *)&r, ret);
        else if (rt->k == K_INT) { int64_t v = rd_int(&r, rt->s32, rt->sgn); if (rt->s32 == 4 && rt->s64 == 8 && (uint32_t)v == 0x7fffffff) v = INT64_MAX; memcpy(ret, &v, 8); }
        else { uint64_t z = 0; to64(rt, (uint8_t *)&r, (uint8_t *)&z); memcpy(ret, &z, 8); }
    }
    /* pointer arguments copied low: their contents go back */
    for (int i = 2, k = pm->stret32 + 2; i < g->n; k += words32(g->a[i]), i++) {
        tn *t = g->a[i];
        if (t->k == K_PTR && t->pt && needs_conv(t->pt) && *(void **)av[i] && w[k]) { to64(t->pt, P(w[k]), *(void **)av[i]); lo_free(P(w[k])); }
    }
    if (tmp) lo_free(tmp);
}
/* a 64-bit encoding written from a parsed program encoding */
static void enc_write(const tn *t, char *b, size_t cap) {
    char one[4] = {0};
    switch (t->k) {
    case K_V: one[0] = 'v'; break;
    case K_INT: one[0] = "cCsSiIqQ"[(t->s64 == 1 ? 0 : t->s64 == 2 ? 2 : t->s64 == 4 ? 4 : 6) + !t->sgn]; break;
    case K_FLT: one[0] = t->s64 == 4 ? 'f' : t->s64 == 8 ? 'd' : 'D'; break;
    case K_OBJ: one[0] = '@'; break;
    case K_SEL: one[0] = ':'; break;
    case K_STR: one[0] = '*'; break;
    case K_FN: strlcat(b, "^?", cap); return;
    case K_PTR: strlcat(b, "^", cap); if (t->pt) enc_write(t->pt, b, cap); else strlcat(b, "v", cap); return;
    case K_ST: strlcat(b, "{", cap); strlcat(b, t->name ? t->name : "?", cap); strlcat(b, "=", cap);
        for (int i = 0; i < t->n; i++) enc_write(t->f[i], b, cap);
        strlcat(b, "}", cap); return;
    default: one[0] = t->s64 == 8 ? 'Q' : 'I'; break;
    }
    strlcat(b, one, cap);
}
static Protocol *__unsafe_unretained *g_protos; static unsigned g_nprotos;
static const char *proto_types(SEL s, BOOL inst) {
    if (!g_protos) g_protos = objc_copyProtocolList(&g_nprotos);
    for (unsigned i = 0; i < g_nprotos; i++)
        for (int req = 1; req >= 0; req--) { struct objc_method_description d = protocol_getMethodDescription(g_protos[i], s, req, inst); if (d.types) return d.types; }
    return NULL;
}
static pmeth *make_method(Class cls, uint32_t name32, uint32_t types32, uint32_t imp32, int meta, const char *clsname) {
    SEL s = sel64(name32); const char *sn = sel_getName(s);
    const char *t32 = types32 ? (const char *)P(types32) : "v@:";
    Class sup = class_getSuperclass(cls);
    Method nm = sup ? class_getInstanceMethod(sup, s) : NULL;      /* an override of a native method: its exact 64-bit types */
    const char *t64 = nm ? method_getTypeEncoding(nm) : proto_types(s, !meta);
    sig *g = t64 ? sig_parse(t64, 64, sn, t32) : NULL;
    if (g) {               /* the native encoding must describe the same number of arguments as the program's */
        int n32 = 0; const char *q = t32; tn *r = parse(&q, 32, 0, sn); (void)r; while (*q) { parse(&q, 32, 0, sn); n32++; }
        if (n32 != g->n) g = NULL;
    }
    char enc[1024] = {0};
    if (!g) {
        g = sig_parse(t32, 32, sn, NULL);
        if (!g) { fprintf(stderr, "m32 objc: cannot read the types of %s %s (%s)\n", clsname, sn, t32); return NULL; }
        enc_write(g->ret, enc, sizeof enc); for (int i = 0; i < g->n; i++) enc_write(g->a[i], enc, sizeof enc);
        t64 = strdup(enc);
    }
    pmeth *pm = calloc(1, sizeof *pm);
    pm->imp32 = imp32; pm->sel = s; pm->sel32 = sel_canon(name32); pm->g = g; pm->cls = clsname;
    pm->stret32 = g->ret->k == K_ST && !(g->ret->s32 == 1 || g->ret->s32 == 2 || g->ret->s32 == 4 || g->ret->s32 == 8);
    pm->fpret = g->ret->k == K_FLT;
    pm->cl = ffi_closure_alloc(sizeof(ffi_closure), &pm->code);
    if (!pm->cl || ffi_prep_closure_loc(pm->cl, &g->cif, closure_fn, pm, pm->code) != FFI_OK) { fprintf(stderr, "m32 objc: no closure for %s\n", sn); return NULL; }
    if (!class_addMethod(cls, s, (IMP)pm->code, t64)) class_replaceMethod(cls, s, (IMP)pm->code, t64);
    hput(&g_imps, (uint64_t)(uintptr_t)pm->code, (uint64_t)(uintptr_t)pm);
    return pm;
}

/* ---------------------------------------------------------------- messages from the program */
static uint32_t *g_nsapp;
static uint64_t msg_send(uint32_t *a, int stret, int super_) {
    uint8_t *retp = NULL;
    if (stret) { retp = P(a[0]); a++; }
    uint32_t self32 = a[0], s32 = a[1];
    id self; Class look; struct objc_super sup;
    if (super_) { uint32_t *sp = P(self32); self32 = sp[0]; self = O(sp[0]); look = (Class)O(sp[1]); sup.receiver = self; sup.super_class = look; }
    else { self = O(self32); look = self ? object_getClass(self) : Nil; }
    if (!self || !look) {
        if (g_trace) fprintf(stderr, "m32 objc: nil %s (receiver %#x)\n", s32 ? (const char *)P(s32) : "?", self32);
        if (stret && retp) memset(retp, 0, 16);
        return 0;
    }
    SEL sel = sel64(s32);
#ifdef __aarch64__   /* arm64 has no _stret entry points: a large structure comes back through x8 from the plain ones */
    IMP imp = class_getMethodImplementation(look, sel);
#else
    IMP imp = stret ? class_getMethodImplementation_stret(look, sel) : class_getMethodImplementation(look, sel);
#endif
    uint64_t pv;
    if (hget(&g_imps, (uint64_t)(uintptr_t)imp, &pv)) {             /* the program's own method: same arguments, called directly */
        pmeth *pm = (pmeth *)(uintptr_t)pv;
        uint32_t w[160]; int n = 0, nw = pm->g->words;
        sync_mirrors(self);
        if (stret) w[n++] = A32(retp);
        w[n++] = self32; w[n++] = s32;
        for (int i = 0; i < nw && n < 160; i++) w[n++] = a[2 + i];
        if (pm->fpret) return ret_double((double)m32_call_fp(pm->imp32, w, n));
        return m32_call(pm->imp32, w, n);
    }
    sig *g = native_sig(look, sel, self);
    if (!g) {
        fprintf(stderr, "m32 objc: %s does not respond to %s; the program gets 0\n", class_getName(look), sel_getName(sel));
        return 0;
    }
    uint64_t st[64][4]; void *av[72]; uint8_t big[64][64]; int nb = 0;
    struct { int i; uint8_t *lo; void *tmp; } back[16]; int nback = 0;
    void *self_p = super_ ? (void *)&sup : (void *)self;
    av[0] = &self_p; av[1] = &sel;
    const uint32_t *w = a + 2;
    int last = g->var_at > 0 && g->var_at <= g->n ? g->var_at : g->n;
    for (int i = 2; i < last; i++) {
        tn *t = g->a[i]; void *dst = t->s64 <= 32 ? (void *)st[i] : (nb < 64 ? big[nb++] : st[i]);
        memset(dst, 0, t->s64 <= 32 ? 32 : 64);
        if (t->k == K_PTR && t->pt && needs_conv(t->pt) && *w && nback < 16) {   /* an out (or in/out) pointer */
            void *tmp = calloc(1, t->pt->s64 + 8);
            g_quiet = 1; to64(t->pt, P(*w), tmp); g_quiet = 0;
            back[nback].i = i; back[nback].lo = P(*w); back[nback].tmp = tmp; nback++;
            memcpy(dst, &tmp, 8);
        } else to64(t, (const uint8_t *)w, dst);
        av[i] = dst; w += words32(t);
    }
#ifdef __aarch64__
    void *fn = super_ ? (void *)objc_msgSendSuper : (void *)objc_msgSend;   /* libffi passes x8 for a large result */
#else
    void *fn = super_ ? (g->ret->k == K_ST && g->ret->s64 > 16 ? (void *)objc_msgSendSuper_stret : (void *)objc_msgSendSuper)
                      : (g->ret->k == K_ST && g->ret->s64 > 16 ? (void *)objc_msgSend_stret : (void *)objc_msgSend);
#endif
    uint8_t rv[64] = {0};
    if (g_trace) fprintf(stderr, "m32 objc: %c[%s %s]\n", class_isMetaClass(look) ? '+' : '-', class_getName(look), sel_getName(sel));
    @try {
        if (g->var_kind) {
            vargs x = {0};
            for (int i = 0; i < last; i++) va_add(&x, g->a[i]->ft, 0), memcpy(&x.store[i], av[i], 8);
            if (g->var_kind == 1 && last > 2) { id f; memcpy(&f, av[last - 1], 8); if (f) va_format(&x, [f UTF8String], w); }
            else if (g->var_kind == 2) { for (int k = 0; k < 60; k++) { id o = O(w[k]); va_add(&x, &ffi_type_pointer, (uint64_t)(uintptr_t)o); if (!w[k]) break; } }
            ffi_cif cif;
            if (ffi_prep_cif_var(&cif, FFI_DEFAULT_ABI, last, x.n, g->ret->ft, x.t) == FFI_OK) ffi_call(&cif, FFI_FN(fn), rv, x.v);
        } else ffi_call(&g->cif, FFI_FN(fn), rv, av);
    } @catch (NSException *e) {
        fprintf(stderr, "m32 objc: -[%s %s] raised %s: %s; the program gets 0\n", class_getName(look), sel_getName(sel), e.name.UTF8String, e.reason.UTF8String);
        memset(rv, 0, sizeof rv);
    }
    for (int k = 0; k < nback; k++) { to32(g->a[back[k].i]->pt, back[k].tmp, back[k].lo); free(back[k].tmp); }
    if (g_nsapp && !*g_nsapp && NSApp) *g_nsapp = H(NSApp);
    tn *rt = g->ret;
    switch (rt->k) {
    case K_V: return 0;
    case K_FLT: return ret_double(rd_flt(rv, rt->s64));
    case K_ST:
        if (stret && retp) { to32(rt, rv, retp); return 0; }
        { uint64_t r = 0; if (rt->s32 <= 8) to32(rt, rv, (uint8_t *)&r); return r; }
    case K_PTR:
        if (!strcmp(sel_getName(sel), "bytes") || !strcmp(sel_getName(sel), "mutableBytes")) {   /* NSData's bytes: a low copy */
            void *p; memcpy(&p, rv, 8); if (!p || !((uint64_t)(uintptr_t)p >> 32)) return (uint32_t)(uintptr_t)p;
            NSUInteger len = [(NSData *)self length]; return low_copy(p, len ? len : 1);
        }
        /* fall through */
    default: { uint64_t r = 0; to32(rt, rv, (uint8_t *)&r); return r; }
    }
}
MAC(objc_msgSend)       { return msg_send(a, 0, 0); }
MAC(objc_msgSend_fpret) { return msg_send(a, 0, 0); }
PE2_REG(mac, objc_msgSend_stret, 4, 0, 0)      { return msg_send(a, 1, 0); }
MAC(objc_msgSendSuper)  { return msg_send(a, 0, 1); }
PE2_REG(mac, objc_msgSendSuper_stret, 4, 0, 0) { return msg_send(a, 1, 1); }
MAC(objc_getClass)      { return cls_handle(objc_getClass(S(0))) ?: (uint32_t)0; }
MAC(objc_lookUpClass)   { return cls_handle(objc_lookUpClass(S(0))); }
MAC(objc_getMetaClass)  { return cls_handle(objc_getMetaClass(S(0))); }
MAC(sel_registerName)   { return sel32(sel_registerName(S(0))); }
MAC(sel_getUid)         { return sel32(sel_getUid(S(0))); }
MAC(sel_getName)        { return a[0]; }
MAC(sel_isEqual)        { return a[0] == a[1]; }
MAC(class_getName)      { Class c = (Class)O(a[0]); return c ? A32(lo_strdup(class_getName(c))) : 0; }
MAC(object_getClass)    { id o = O(a[0]); return o ? H(object_getClass(o)) : 0; }
MAC(object_getClassName){ id o = O(a[0]); return A32(lo_strdup(o ? object_getClassName(o) : "nil")); }
MAC(class_respondsToSelector) { return class_respondsToSelector((Class)O(a[0]), sel64(a[1])); }
MAC(NSClassFromString)  { return H(NSClassFromString(O(a[0]))); }
MAC(NSStringFromClass)  { return H(NSStringFromClass((Class)O(a[0]))); }
MAC(NSSelectorFromString) { return sel32(NSSelectorFromString(O(a[0]))); }
MAC(NSStringFromSelector) { return H(NSStringFromSelector(sel64(a[0]))); }
MAC(objc_exception_throw) { @throw O(a[0]); }
MAC(NSLog)              { NSString *s = O(m32_fmt_string(a[0], a + 1)); NSLog(@"%@", s); return 0; }
MAC(NSLogv)             { NSString *s = O(m32_fmt_string(a[0], P(a[1]))); NSLog(@"%@", s); return 0; }

/* ---------------------------------------------------------------- KVC: nib outlets and bindings reach the program's ivars */
static int ivar_find(uint32_t c32, const char *key, uint32_t *off, const char **type) {
    char alt[256]; snprintf(alt, sizeof alt, "_%s", key);
    for (int depth = 0; c32 && depth < 64; depth++) {
        uint64_t i; id c = O(c32);
        if (!c || !hget(&g_pcls, (uint64_t)(uintptr_t)c, &i)) return 0;      /* above the program's classes: no ivars of its */
        uint32_t *cs = P(c32), il = cs[6];
        if (il) {
            uint32_t n = *(uint32_t *)P(il);
            for (uint32_t k = 0; k < n && k < 4096; k++) {
                uint32_t *iv = (uint32_t *)P(il + 4 + 12 * k);
                const char *nm = iv[0] ? (const char *)P(iv[0]) : "";
                if (!strcmp(nm, key) || !strcmp(nm, alt)) { *off = iv[2]; *type = iv[1] ? (const char *)P(iv[1]) : "@"; return 1; }
            }
        }
        c32 = cs[1];
    }
    return 0;
}
static void kvc_set(id self, SEL _cmd, id value, NSString *key) {
    uint32_t h = H(self), off; const char *ty;
    TR("KVC set %s.%s\n", object_getClassName(self), key.UTF8String);
    if (ivar_find(*(uint32_t *)P(h), key.UTF8String, &off, &ty)) {
        uint8_t *p = (uint8_t *)P(h) + off;
        switch (*skip_quals(ty)) {
        case '@': case '#': *(uint32_t *)p = H(value); break;
        case 'c': case 'C': case 'B': *p = [value charValue]; break;
        case 's': case 'S': *(int16_t *)p = [value shortValue]; break;
        case 'i': case 'I': case 'l': case 'L': *(int32_t *)p = [value intValue]; break;
        case 'f': *(float *)p = [value floatValue]; break;
        case 'd': *(double *)p = [value doubleValue]; break;
        default: break;
        }
        return;
    }
    struct objc_super s = {self, class_getSuperclass(pcls_of(object_getClass(self))->c64)};
    ((void (*)(struct objc_super *, SEL, id, id))objc_msgSendSuper)(&s, _cmd, value, key);
}
static id kvc_get(id self, SEL _cmd, NSString *key) {
    uint32_t h = H(self), off; const char *ty;
    if (ivar_find(*(uint32_t *)P(h), key.UTF8String, &off, &ty)) {
        uint8_t *p = (uint8_t *)P(h) + off;
        switch (*skip_quals(ty)) {
        case '@': case '#': return O(*(uint32_t *)p);
        case 'c': case 'C': case 'B': return @(*(signed char *)p);
        case 'i': case 'I': case 'l': case 'L': return @(*(int32_t *)p);
        case 'f': return @(*(float *)p);
        case 'd': return @(*(double *)p);
        default: return nil;
        }
    }
    struct objc_super s = {self, class_getSuperclass(pcls_of(object_getClass(self))->c64)};
    return ((id (*)(struct objc_super *, SEL, id))objc_msgSendSuper)(&s, _cmd, key);
}

/* ---------------------------------------------------------------- loading the program's Objective-C */
typedef struct { uint32_t addr, size; } span;
typedef struct { span mrefs, crefs, minfo, cfstr, imeth, cmeth, cimeth, ccmeth; } objc_img;
static objc_img g_img[16]; static int g_nimg;

static void read_img(const m32_mod *m, objc_img *o) {
    memset(o, 0, sizeof *o);
    const struct mach_header *h = P(m->header);
    if (!m->header || h->magic != MH_MAGIC) return;
    const uint8_t *lc = (const uint8_t *)(h + 1);
    uint32_t slide = 0;                    /* an image the build moved: its load commands still give the old addresses */
    for (uint32_t i = 0; i < h->ncmds; i++) {
        const struct segment_command *sg = (const void *)lc;
        if (sg->cmd == LC_SEGMENT && !strncmp(sg->segname, "__TEXT", 16)) slide = (uint32_t)m->header - sg->vmaddr;
        lc += sg->cmdsize;
    }
    lc = (const uint8_t *)(h + 1);
    for (uint32_t i = 0; i < h->ncmds; i++) {
        const struct load_command *c = (const void *)lc;
        if (c->cmd == LC_SEGMENT) {
            const struct segment_command *sg = (const void *)c; const struct section *s = (const void *)(sg + 1);
            for (uint32_t k = 0; k < sg->nsects; k++, s++) {
                span sp = {s->addr + slide, s->size};
                if (!strncmp(s->segname, "__OBJC", 16)) {
                    if (!strncmp(s->sectname, "__message_refs", 16)) o->mrefs = sp;
                    else if (!strncmp(s->sectname, "__cls_refs", 16)) o->crefs = sp;
                    else if (!strncmp(s->sectname, "__module_info", 16)) o->minfo = sp;
                    else if (!strncmp(s->sectname, "__inst_meth", 16)) o->imeth = sp;
                    else if (!strncmp(s->sectname, "__cls_meth", 16)) o->cmeth = sp;
                    else if (!strncmp(s->sectname, "__cat_inst_meth", 16)) o->cimeth = sp;
                    else if (!strncmp(s->sectname, "__cat_cls_meth", 16)) o->ccmeth = sp;
                } else if (!strncmp(s->sectname, "__cfstring", 16)) o->cfstr = sp;
            }
        }
        lc += c->cmdsize;
    }
}
static int in_span(span s, uint32_t a) { return s.size && a >= s.addr && a < s.addr + s.size; }
/* a class's method lists: one list, or (old runtime) an array of lists ended by -1 */
static int method_lists(const objc_img *o, uint32_t ml, uint32_t *out, int cap) {
    if (!ml) return 0;
    if (in_span(o->imeth, ml) || in_span(o->cmeth, ml) || in_span(o->cimeth, ml) || in_span(o->ccmeth, ml)) { out[0] = ml; return 1; }
    int n = 0; for (uint32_t *p = P(ml); *p && *p != 0xffffffffu && n < cap; p++) out[n++] = *p;
    return n;
}
static void add_methods(const objc_img *o, Class cls, uint32_t ml, int meta, const char *name, uint32_t *load_imp) {
    uint32_t lists[32]; int nl = method_lists(o, ml, lists, 32);
    for (int l = nl - 1; l >= 0; l--) {           /* later lists first, so the first list's methods win, as in the old runtime */
        uint32_t *L = P(lists[l]); uint32_t n = L[1];
        for (uint32_t k = 0; k < n && k < 65536; k++) {
            uint32_t *me = L + 2 + 3 * k;
            if (!me[0] || !me[2]) continue;
            if (meta && load_imp && !strcmp((const char *)P(me[0]), "load")) { *load_imp = me[2]; continue; }   /* +load is called once, not registered */
            make_method(cls, me[0], me[1], me[2], meta, name);
        }
    }
}
typedef struct { const objc_img *o; uint32_t c32; int done; } pend;

void m32_objc_init(void) {
    pthread_once(&g_once, lock_init);
    for (const m32_mod *const *m = m32_modules; *m && g_nimg < 16; m++) read_img(*m, &g_img[g_nimg++]);
    /* 1. selectors: every message reference and method name becomes the one value for its name */
    for (int i = 0; i < g_nimg; i++) {
        objc_img *o = &g_img[i];
        for (uint32_t a = o->mrefs.addr; a < o->mrefs.addr + o->mrefs.size; a += 4) { uint32_t *r = P(a); if (*r) *r = sel_canon(*r); }
    }
    /* 2. string constants: { isa, flags, chars, length } become NSStrings, with their own address as the handle */
    for (int i = 0; i < g_nimg; i++) {
        objc_img *o = &g_img[i];
        for (uint32_t a = o->cfstr.addr; a + 16 <= o->cfstr.addr + o->cfstr.size; a += 16) {
            uint32_t *e = P(a); CFStringRef s;
            if (e[1] & 0x10) s = CFStringCreateWithCharacters(NULL, P(e[2]), e[3]);           /* stored as UTF-16 */
            else { s = CFStringCreateWithBytes(NULL, P(e[2]), e[3], kCFStringEncodingUTF8, 0);
                   if (!s) s = CFStringCreateWithBytes(NULL, P(e[2]), e[3], kCFStringEncodingMacRoman, 0); }
            if (s) map_pair(a, (id)s);
        }
    }
    /* 3. classes, superclasses first (a superclass may be native, or another class of the program) */
    pend pd[4096]; int np = 0;
    struct { const objc_img *o; uint32_t cat; } cats[2048]; int ncat = 0;
    for (int i = 0; i < g_nimg; i++) {
        objc_img *o = &g_img[i];
        for (uint32_t a = o->minfo.addr; a + 16 <= o->minfo.addr + o->minfo.size; a += 16) {
            uint32_t *mi = P(a); if (!mi[3]) continue;
            uint8_t *st = P(mi[3]); uint16_t ncls = *(uint16_t *)(st + 8), nc = *(uint16_t *)(st + 10); uint32_t *defs = (uint32_t *)(st + 12);
            for (int k = 0; k < ncls && np < 4096; k++) pd[np++] = (pend){o, defs[k], 0};
            for (int k = 0; k < nc && ncat < 2048; k++) { cats[ncat].o = o; cats[ncat].cat = defs[ncls + k]; ncat++; }
            uint32_t *refs = P(*(uint32_t *)(st + 4)); uint32_t nref = *(uint32_t *)st;
            for (uint32_t k = 0; refs && k < nref; k++) if (refs[k]) refs[k] = sel_canon(refs[k]);
        }
    }
    struct { uint32_t imp, cls; } loads[512]; int nload = 0;
    for (int progress = 1; progress;) {
        progress = 0;
        for (int i = 0; i < np; i++) {
            if (pd[i].done) continue;
            uint32_t *c = P(pd[i].c32), *mc = P(c[0]);
            const char *name = (const char *)P(c[2]), *supn = c[1] ? (const char *)P(c[1]) : NULL;
            Class sup = Nil;
            if (supn) {
                int waiting = 0;
                for (int k = 0; k < np; k++) if (!pd[k].done && k != i && !strcmp((const char *)P(((uint32_t *)P(pd[k].c32))[2]), supn)) waiting = 1;
                if (waiting) continue;
                sup = objc_getClass(supn);
                if (!sup) { fprintf(stderr, "m32 objc: class %s: superclass %s does not exist here; skipped\n", name, supn); pd[i].done = 1; continue; }
            }
            pd[i].done = 1; progress = 1;
            Class cls = objc_allocateClassPair(sup, name, 0);
            mirror mir[256]; int nmir = 0;
            if (cls && c[6]) {
                uint32_t n = *(uint32_t *)P(c[6]);
                for (uint32_t k = 0; k < n && k < 4096 && nmir < 256; k++) {
                    uint32_t *iv = P(c[6] + 4 + 12 * k);
                    if (iv[0] && iv[1] && *(const char *)P(iv[1]) == '@' && class_addIvar(cls, (const char *)P(iv[0]), 8, 3, "@")) mir[nmir++].off = iv[2];
                }
            }
            if (!cls) { fprintf(stderr, "m32 objc: class %s already exists natively; the program's methods are added to it\n", name); cls = objc_getClass(name); nmir = 0; }
            else objc_registerClassPair(cls);
            Class meta = object_getClass((id)cls);
            if (g_ncls >= 4096) m32_fatal("too many classes");
            g_cls[g_ncls] = (pcls){pd[i].c32, c[0], c[5], cls};
            if (nmir) {
                uint32_t n = *(uint32_t *)P(c[6]); int j = 0;
                g_cls[g_ncls].mir = calloc(nmir, sizeof(mirror));
                for (uint32_t k = 0; k < n && j < nmir; k++) {
                    uint32_t *iv = P(c[6] + 4 + 12 * k); Ivar x;
                    if (iv[0] && iv[1] && *(const char *)P(iv[1]) == '@' && (x = class_getInstanceVariable(cls, (const char *)P(iv[0]))) && ivar_getOffset(x) >= (ptrdiff_t)class_getInstanceSize(sup))
                        g_cls[g_ncls].mir[j++] = (mirror){x, iv[2]};
                }
                g_cls[g_ncls].nmir = j;
                class_addMethod(meta, @selector(accessInstanceVariablesDirectly), (IMP)no_direct, "c@:");   /* KVC uses the handle block instead */
            }
            { const pcls *sp = pcls_of(sup); g_cls[g_ncls].anymir = g_cls[g_ncls].nmir || (sp && sp->anymir); }
            hput(&g_pcls, (uint64_t)(uintptr_t)cls, g_ncls + 1); hput(&g_pcls, (uint64_t)(uintptr_t)meta, g_ncls + 1); g_ncls++;
            map_pair(pd[i].c32, (id)cls); map_pair(c[0], (id)meta);
            /* the program's view of the class now points at real classes: super_class, and the metaclass's isa/super */
            c[1] = sup ? cls_handle(sup) : 0;
            mc[0] = cls_handle(object_getClass((id)(sup ?: cls))) ; if (sup) { Class r = sup; while (class_getSuperclass(r)) r = class_getSuperclass(r); mc[0] = cls_handle(object_getClass((id)r)); }
            mc[1] = sup ? cls_handle(object_getClass((id)sup)) : 0;
            uint32_t load_imp = 0;
            add_methods(pd[i].o, cls, c[7], 0, name, NULL);
            add_methods(pd[i].o, meta, mc[7], 1, name, &load_imp);
            if (c[6]) {              /* instance variables live in the handle block: outlets arrive through KVC */
                class_addMethod(cls, @selector(setValue:forUndefinedKey:), (IMP)kvc_set, "v@:@@");
                class_addMethod(cls, @selector(valueForUndefinedKey:), (IMP)kvc_get, "@@:@");
            }
            if (load_imp && nload < 512) { loads[nload].imp = load_imp; loads[nload].cls = pd[i].c32; nload++; }
            TR("class %s : %s, %u bytes\n", name, supn ? supn : "(root)", c[5]);
        }
    }
    for (int k = 0; k < ncat; k++) {
        uint32_t *ca = P(cats[k].cat);
        const char *cn = (const char *)P(ca[1]);
        Class cls = objc_getClass(cn);
        if (!cls) { fprintf(stderr, "m32 objc: category %s on missing class %s skipped\n", (const char *)P(ca[0]), cn); continue; }
        uint32_t load_imp = 0;
        add_methods(cats[k].o, cls, ca[2], 0, cn, NULL);
        add_methods(cats[k].o, object_getClass((id)cls), ca[3], 1, cn, &load_imp);
        if (load_imp && nload < 512) { loads[nload].imp = load_imp; loads[nload].cls = cls_handle(cls); nload++; }
        TR("category %s(%s)\n", cn, (const char *)P(ca[0]));
    }
    /* 4. class references: names become class handles */
    for (int i = 0; i < g_nimg; i++) {
        objc_img *o = &g_img[i];
        for (uint32_t a = o->crefs.addr; a < o->crefs.addr + o->crefs.size; a += 4) {
            uint32_t *r = P(a); if (!*r) continue;
            Class c = objc_getClass((const char *)P(*r));
            if (!c) fprintf(stderr, "m32 objc: the program refers to class %s, which does not exist here\n", (const char *)P(*r));
            *r = cls_handle(c);
        }
    }
    /* 5. +load, as the old runtime did when an image was loaded */
    uint32_t lsel = sel32(@selector(load));
    for (int k = 0; k < nload; k++) { uint32_t w[2] = {loads[k].cls, lsel}; m32_call(loads[k].imp, w, 2); }
    if (g_ncls || ncat) fprintf(stderr, "m32 objc: %d classes, %d categories, %d +load\n", g_ncls, ncat, nload);
}

/* ---------------------------------------------------------------- constants the program imports from the frameworks */
static int is_data_addr(void *p) {
    Dl_info di; if (!dladdr(p, &di) || !di.dli_fbase) return 0;
    const struct mach_header_64 *h = di.dli_fbase; const uint8_t *lc = (const uint8_t *)(h + 1);
    intptr_t slide = 0;
    for (uint32_t i = 0; i < h->ncmds; i++) {
        const struct segment_command_64 *s = (const void *)lc;
        if (s->cmd == LC_SEGMENT_64 && !strcmp(s->segname, "__TEXT")) slide = (intptr_t)h - (intptr_t)s->vmaddr;
        lc += s->cmdsize;
    }
    lc = (const uint8_t *)(h + 1);
    for (uint32_t i = 0; i < h->ncmds; i++) {
        const struct segment_command_64 *s = (const void *)lc;
        if (s->cmd == LC_SEGMENT_64) {      /* by section: constants such as kCFAllocatorDefault sit in __TEXT,__const */
            const struct section_64 *x = (const void *)(s + 1);
            for (uint32_t k = 0; k < s->nsects; k++, x++)
                if ((uintptr_t)p >= x->addr + slide && (uintptr_t)p < x->addr + slide + x->size)
                    return !(x->flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS));
        }
        lc += s->cmdsize;
    }
    return 0;
}
uint32_t m32_objc_data(const char *name) {
    const char *n = name[0] == '_' ? name + 1 : name;
    pthread_once(&g_once, lock_init);
    if (!strcmp(n, "NSApp")) { if (!g_nsapp) g_nsapp = lo_alloc(16, 1); return A32(g_nsapp); }
    void *p = dlsym(RTLD_DEFAULT, n);
    if (!p || !is_data_addr(p)) return 0;
    /* the class of the image's constant CFStrings: class data, not an object (reading it as one trapped in
       class_getSuperclass); the strings themselves are mapped by address (m32_objc_init) */
    if (strstr(n, "ClassReference")) return A32(lo_alloc(64, 1));
    if (strstr(n, "CallBacks")) {           /* a table of CF callbacks: the CF natives recognise its address */
        uint32_t *v = lo_alloc(32, 1); v[7] = 0x6d333262; memcpy(v, &p, 8); return A32(v);
    }
    if (!strncmp(n, "kHIView", 7) && strstr(n, "ID")) { uint32_t *v = lo_alloc(16, 1); memcpy(v, p, 8); return A32(v); }   /* an HIViewID {signature, id}, as it is */
    if (strstr(n, "VersionNumber")) { double *d = lo_alloc(16, 1); *d = *(double *)p; return A32(d); }
    if (strstr(n, "Zero")) return A32(lo_alloc(32, 1));     /* NSZeroRect, NSZeroPoint, NSZeroSize */
    uint32_t *v = lo_alloc(16, 1); *v = H(*(id *)p);         /* the rest are objects (strings, mostly) */
    return A32(v);
}
/* a callbacks table passed by its 32-bit address: the native table it stands for, or NULL */
void *m32_callbacks(uint32_t a) { if (!a) return NULL; uint32_t *v = P(a); if (v[7] != 0x6d333262) return NULL; void *p; memcpy(&p, v, 8); return p; }
