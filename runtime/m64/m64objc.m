/* m64: the program's Objective-C on the Mac's own runtime (runtime/m64/m64.h).

   An x86-64 image and an arm64 one hold the same Objective-C metadata (the 64-bit "non-fragile" structures, the same
   layouts), so the program's classes are given to the Mac's runtime as they are, with three changes made first in
   the program's (writable) copy of its metadata:
     - every method's implementation becomes a typed entry (m64abi.c m64_typed_entry: a libffi closure for the method's
       type encoding) that runs the program's code with the SysV convention; a method list in the newer relative form
       (offsets, which cannot reach a host entry) is rewritten as a list of pointers;
     - selector references are made the runtime's selectors (sel_registerName);
     - protocol lists are taken off the class and added back afterwards through the runtime (the program's protocol
       structures are registered by name first, objc_allocateProtocol).
   Each class is then read with objc_readClassPair, superclasses first; it computes the instance variable offsets and
   writes them into the program's offset variables, where its code reads them. Categories add their methods with
   class_replaceMethod. +load runs last, classes before categories, as dyld runs it.

   The program's messages go out through its imports of objc_msgSend and kin, each a raw handler here: the method's
   type encoding (asked of the runtime for the receiver's class and the selector, or of methodSignatureForSelector:)
   drives the conversion (m64_send_types). Messages to nil answer zero without a call, as the x86-64 runtime does. */
#import <Foundation/Foundation.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <dlfcn.h>
#include <pthread.h>
#include "m64.h"

Class objc_readClassPair(Class cls, const void *info);
static struct { uint32_t version, flags; } g_info = {0, 0x40};   /* objc_image_info: modern, no GC */

#define P(a) ((uint64_t)(a))
#define R64(a) LD64(0, (a))
#define R32(a) LD32(0, (a))
#define W64(a, v) ST64(0, (a), (uint64_t)(v))

/* ---------------------------------------------------------------- method lists */
/* method_list_t: entsizeAndFlags, count, then entries. A big entry is {SEL name, char *types, IMP imp}; a small one
   (flag 0x80000000) three 32-bit offsets from each field: to a selector reference, to the types, to the code */
static uint64_t fix_methods(uint64_t ml) {
    if (!ml) return 0;
    uint32_t ef = R32(ml), n = R32(ml + 4), es = ef & 0xfffc;
    int small = (ef & 0x80000000u) != 0;
    uint64_t out = ml;
    if (small) {
        out = (uint64_t)(uintptr_t)calloc(1, 8 + 24ull * n);
        ST32(0, out, 24); ST32(0, out + 4, n);
    }
    for (uint32_t i = 0; i < n; i++) {
        uint64_t e = ml + 8 + (uint64_t)es * i, name, types, imp;
        if (small) {
            int32_t on = (int32_t)R32(e), ot = (int32_t)R32(e + 4), oi = (int32_t)R32(e + 8);
            name = R64(e + (int64_t)on); types = e + 4 + (int64_t)ot; imp = oi ? e + 8 + (int64_t)oi : 0;
        } else { name = R64(e); types = R64(e + 8); imp = R64(e + 16); }
        SEL s = sel_registerName((const char *)(uintptr_t)name);
        /* a method with a SIMD vector: typed from the SDK's headers for its selector (m64abi.c m64_vec_types) */
        uint64_t host = imp && m64_in_image(imp) ? (uint64_t)(uintptr_t)m64_typed_entry(imp, m64_vec_types((const char *)(uintptr_t)name, (const char *)(uintptr_t)types)) : imp;
        uint64_t o = out + 8 + 24ull * i;
        W64(o, (uintptr_t)s); W64(o + 8, types); W64(o + 16, host);
    }
    return out;
}
/* the program's +load in a method list (its own code), or 0 */
static uint64_t find_load(uint64_t ml) {
    if (!ml) return 0;
    uint32_t n = R32(ml + 4);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t o = ml + 8 + 24ull * i;
        if (!strcmp(sel_getName((SEL)(uintptr_t)R64(o)), "load")) return R64(o + 16);
    }
    return 0;
}

/* ---------------------------------------------------------------- protocols */
/* protocol_t: isa, mangledName, protocols, instanceMethods, classMethods, optionalInstanceMethods,
   optionalClassMethods, instanceProperties, size, flags, ... */
static Protocol *proto_of(uint64_t pt) {
    if (!pt) return nil;
    const char *name = (const char *)(uintptr_t)R64(pt + 8);
    Protocol *p = objc_getProtocol(name);
    if (p) return p;
    p = objc_allocateProtocol(name);
    if (!p) return objc_getProtocol(name);
    uint64_t pl = R64(pt + 16);
    if (pl) { uint64_t n = R64(pl); for (uint64_t i = 0; i < n; i++) { Protocol *q = proto_of(R64(pl + 8 + 8 * i)); if (q) protocol_addProtocol(p, q); } }
    static const struct { int off; BOOL req, inst; } ml[] = {{24, YES, YES}, {32, YES, NO}, {40, NO, YES}, {48, NO, NO}};
    for (int k = 0; k < 4; k++) {
        uint64_t m = R64(pt + ml[k].off); if (!m) continue;
        uint32_t ef = R32(m), n = R32(m + 4), es = ef & 0xfffc; int small = (ef & 0x80000000u) != 0;
        for (uint32_t i = 0; i < n; i++) {
            uint64_t e = m + 8 + (uint64_t)es * i, name, types;
            if (small) { name = R64(e + (int64_t)(int32_t)R32(e)); types = e + 4 + (int64_t)(int32_t)R32(e + 4); }
            else { name = R64(e); types = R64(e + 8); }
            protocol_addMethodDescription(p, sel_registerName((const char *)(uintptr_t)name), (const char *)(uintptr_t)types, ml[k].req, ml[k].inst);
        }
    }
    objc_registerProtocol(p);
    return p;
}

/* ---------------------------------------------------------------- classes */
/* class_t: isa, superclass, cache, vtable, data (class_ro_t | flags); class_ro_t: flags, instanceStart, instanceSize,
   reserved, ivarLayout, name, baseMethods, baseProtocols, ivars, weakIvarLayout, baseProperties */
#define RO(cls) (R64((cls) + 32) & ~7ull)
typedef struct { uint64_t cls; int done; uint64_t protos; } gcls;
static gcls *g_cls; static int g_ncls;
static int cls_index(uint64_t c) { for (int i = 0; i < g_ncls; i++) if (g_cls[i].cls == c) return i; return -1; }
static void read_class(int i) {
    if (g_cls[i].done) return;
    g_cls[i].done = 1;
    uint64_t c = g_cls[i].cls, meta = R64(c), sup = R64(c + 8);
    int si = cls_index(sup); if (si >= 0) read_class(si);   /* a superclass of the program's: first */
    uint64_t ro = RO(c), mro = RO(meta);
    W64(ro + 32, fix_methods(R64(ro + 32)));
    W64(mro + 32, fix_methods(R64(mro + 32)));
    g_cls[i].protos = R64(ro + 40);
    W64(ro + 40, 0); W64(mro + 40, 0);
    Class k = objc_readClassPair((Class)(uintptr_t)c, &g_info);
    if (!k) { fprintf(stderr, "m64: the runtime refused the class %s\n", (const char *)(uintptr_t)R64(ro + 24)); return; }
    uint64_t pl = g_cls[i].protos;
    if (pl) { uint64_t n = R64(pl); for (uint64_t j = 0; j < n; j++) { Protocol *p = proto_of(R64(pl + 8 + 8 * j)); if (p) class_addProtocol(k, p); } }
    if (m64_trace) fprintf(stderr, "m64: class %s\n", class_getName(k));
}
static void add_methods(Class k, uint64_t ml) {
    if (!ml) return;
    uint64_t f = fix_methods(ml); uint32_t n = R32(f + 4);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t o = f + 8 + 24ull * i;
        class_replaceMethod(k, (SEL)(uintptr_t)R64(o), (IMP)(uintptr_t)R64(o + 16), (const char *)(uintptr_t)R64(o + 8));
    }
}

/* the order +load runs in: a superclass's before its subclasses', as the Objective-C runtime orders them (the list
   is in the compiler's order: a subclass written first ran first, before the superclass it may rely on) */
void m64_load_order(const uint64_t *cls, int n, int *order) {
    char done[4096]; int no = 0; memset(done, 0, (size_t)(n < 4096 ? n : 4096));
    for (int i = 0; i < n && i < 4096; i++) {
        int chain[64], c = 0;                       /* this class and its superclasses in the list, not yet placed */
        for (Class k = (Class)(uintptr_t)cls[i]; k && c < 64; k = class_getSuperclass(k))
            for (int j = 0; j < n; j++) if (cls[j] == (uint64_t)(uintptr_t)k && !done[j]) { chain[c++] = j; break; }
        while (c > 0) { int j = chain[--c]; if (!done[j]) { done[j] = 1; order[no++] = j; } }
    }
}
void m64_objc_load(const m64_image *I) {
    free(g_cls); g_cls = 0;
    /* selectors first: the program's code and its method lists name them */
    for (uint64_t i = 0; i < I->nselref; i++) {
        uint64_t a = I->selrefs + 8 * i;
        W64(a, (uintptr_t)sel_registerName((const char *)(uintptr_t)R64(a)));
    }
    for (uint64_t i = 0; i < I->nproto; i++) proto_of(R64(I->protolist + 8 * i));
    for (uint64_t i = 0; i < I->nprotoref; i++) { uint64_t a = I->protorefs + 8 * i; Protocol *p = proto_of(R64(a)); if (p) W64(a, (uintptr_t)p); }
    g_ncls = (int)I->nclass; g_cls = calloc((size_t)g_ncls + 1, sizeof *g_cls);
    for (int i = 0; i < g_ncls; i++) g_cls[i].cls = R64(I->classlist + 8ull * (uint64_t)i);
    for (int i = 0; i < g_ncls; i++) read_class(i);
    /* category_t: name, cls, instanceMethods, classMethods, protocols, instanceProperties */
    uint64_t loads[4096]; int nl = 0;
    for (uint64_t i = 0; i < I->ncat; i++) {
        uint64_t cat = R64(I->catlist + 8 * i); Class k = (Class)(uintptr_t)R64(cat + 8);
        if (!k) { fprintf(stderr, "m64: a category %s for a class the Mac does not have\n", (const char *)(uintptr_t)R64(cat)); continue; }
        add_methods(k, R64(cat + 16));
        uint64_t cm = R64(cat + 24);
        if (cm) { uint64_t f = fix_methods(cm); W64(cat + 24, f); add_methods(object_getClass((id)k), f); }
        uint64_t pl = R64(cat + 32);
        if (pl) { uint64_t n = R64(pl); for (uint64_t j = 0; j < n; j++) { Protocol *p = proto_of(R64(pl + 8 + 8 * j)); if (p) class_addProtocol(k, p); } }
    }
    /* +load: the classes in the non-lazy list, then the categories in theirs, each its own implementation, called
       through the runtime with the class as the receiver */
    for (uint64_t i = 0; i < I->nnlcls && nl < 4096; i++) loads[nl++] = R64(I->nlclslist + 8 * i);
    int order[4096]; m64_load_order(loads, nl, order);
    for (int i = 0; i < nl; i++) {
        int j = order[i];
        uint64_t mro = RO(R64(loads[j])); uint64_t imp = find_load(R64(mro + 32));
        if (imp) ((void (*)(id, SEL))(uintptr_t)imp)((id)(uintptr_t)loads[j], sel_registerName("load"));
    }
    for (uint64_t i = 0; i < I->nnlcat; i++) {
        uint64_t cat = R64(I->nlcatlist + 8 * i); Class k = (Class)(uintptr_t)R64(cat + 8);
        uint64_t imp = k ? find_load(R64(cat + 24)) : 0;
        if (imp) ((void (*)(id, SEL))(uintptr_t)imp)((id)k, sel_registerName("load"));
    }
}

/* ---------------------------------------------------------------- messages from the program */
/* the method's type encoding for a receiver's class (or a super lookup's class) and a selector; cached */
typedef struct mt { Class k; SEL s; const char *types; struct mt *next; } mt;
static mt *g_mt[8192]; static pthread_mutex_t g_mtm = PTHREAD_MUTEX_INITIALIZER;
static const char *types_of(Class k, SEL s, id self) {
    unsigned h = (unsigned)((((uintptr_t)k >> 3) ^ ((uintptr_t)s >> 3)) * 2654435761u) % 8192;
    pthread_mutex_lock(&g_mtm);
    for (mt *m = g_mt[h]; m; m = m->next) if (m->k == k && m->s == s) { pthread_mutex_unlock(&g_mtm); return m->types; }
    pthread_mutex_unlock(&g_mtm);
    const char *t = 0;
    Method m = class_getInstanceMethod(k, s);
    if (m) t = method_getTypeEncoding(m);
    if (!t && self) {
        /* forwarded or resolved dynamically: the receiver's own description of the message */
        NSMethodSignature *g = nil;
        @try { g = [self methodSignatureForSelector:s]; } @catch (id e) { g = nil; }
        if (g) {
            NSMutableString *b = [NSMutableString stringWithUTF8String:[g methodReturnType]];
            for (NSUInteger i = 0; i < [g numberOfArguments]; i++) [b appendFormat:@"%s", [g getArgumentTypeAtIndex:i]];
            t = strdup([b UTF8String]);
        }
    }
    if (!t) return 0;
    mt *n = malloc(sizeof *n); n->k = k; n->s = s; n->types = t;
    pthread_mutex_lock(&g_mtm); n->next = g_mt[h]; g_mt[h] = n; pthread_mutex_unlock(&g_mtm);
    return t;
}
/* the format argument of a selector (counted from self), or -1; NSString's formats: kind 2, a va_list after: 5.
   A selector whose last part names a format (stringWithFormat:, appendFormat:, initWithFormat:, predicateWithFormat:)
   takes further arguments; one that is not variadic (setDateFormat:) gets none, as its string has no conversions,
   and any it got would sit unread on the stack. */
static int ends(const char *s, const char *t) { size_t a = strlen(s), b = strlen(t); return a >= b && !strcmp(s + a - b, t); }
static int fmt_arg(const char *sel, int *kind, int *nilterm) {
    *kind = 0; *nilterm = 0;
    size_t n = strlen(sel);
    if (ends(sel, "WithObjects:") || ends(sel, "WithObjectsAndKeys:")) { *nilterm = 1; return -1; }
    const char *f = 0; int va = 0;
    if (ends(sel, "Format:") || ends(sel, "format:")) f = sel + n - 7;
    else { const char *a = strstr(sel, "Format:arguments:"); if (!a) a = strstr(sel, "format:arguments:"); if (a) { f = a; va = 1; } }
    if (!f) return -1;
    int colons = 0; for (const char *p = sel; p < f; p++) if (*p == ':') colons++;
    *kind = va ? 5 : 2;
    return 2 + colons;
}
static void send(cpu_t *c, id self, SEL s, Class lookup, void *fn) {
    const char *t = m64_vec_types(sel_getName(s), types_of(lookup, s, self));
    if (!t) { m64_call_generic(c, fn); return; }
    int kind, nilterm, f = fmt_arg(sel_getName(s), &kind, &nilterm);
    if (m64_trace) fprintf(stderr, "m64: [%s %s] %s\n", class_getName(lookup), sel_getName(s), t);
    m64_send_types(c, fn, t, f, kind, nilterm);
}
static void pop_ret(cpu_t *c) { c->eip = LD64(0, c->r[4]); c->r[4] += 8; }
static void nil_result(cpu_t *c, uint64_t stret) {
    c->r[0] = 0; c->r[2] = 0; memset(&c->x[0], 0, 32);
    if (stret) { (void)stret; }
}
/* objc_msgSend(self, _cmd, ...) and objc_msgSend_fpret / _fp2ret (the same on arm64) */
static void raw_send(cpu_t *c, uint64_t fn) {
    (void)fn;
    id self = (id)(uintptr_t)c->r[7]; SEL s = (SEL)(uintptr_t)c->r[6];
    if (!self) { nil_result(c, 0); pop_ret(c); return; }
    send(c, self, s, object_getClass(self), (void *)objc_msgSend);
    pop_ret(c);
}
/* objc_msgSend_fpret (a long double result) and _fp2ret (a long double _Complex): to nil, the result is 0.0 on the
   x87 stack, one value or two, as Apple's x86-64 runtime leaves it (fldz); the caller pops it with fstp, and with
   nothing pushed it took an empty register and the stack was off by one from there on */
static void raw_send_fpret(cpu_t *c, uint64_t fn) {
    id self = (id)(uintptr_t)c->r[7];
    if (!self) { nil_result(c, 0); fpush(c, 0.0); pop_ret(c); return; }
    raw_send(c, fn);
}
static void raw_send_fp2ret(cpu_t *c, uint64_t fn) {
    id self = (id)(uintptr_t)c->r[7];
    if (!self) { nil_result(c, 0); fpush(c, 0.0); fpush(c, 0.0); pop_ret(c); return; }
    raw_send(c, fn);
}
/* objc_msgSend_stret(buffer, self, _cmd, ...): the same message; the buffer is the result's (SysV MEMORY class) */
static void raw_send_stret(cpu_t *c, uint64_t fn) {
    (void)fn;
    id self = (id)(uintptr_t)c->r[6]; SEL s = (SEL)(uintptr_t)c->r[2];
    if (!self) { nil_result(c, 0); pop_ret(c); return; }
    send(c, self, s, object_getClass(self), (void *)objc_msgSend);
    pop_ret(c);
}
/* objc_msgSendSuper2(&{receiver, current class}, _cmd, ...): the lookup starts at the superclass; objc_msgSendSuper
   names the superclass itself */
static void super_send(cpu_t *c, uint64_t sup, int two) {
    id self = (id)(uintptr_t)R64(sup); Class k = (Class)(uintptr_t)R64(sup + 8);
    Class look = two ? class_getSuperclass(k) : k;
    SEL s = (SEL)(uintptr_t)(c->r[7] == sup ? c->r[6] : c->r[2]);
    if (!self) { nil_result(c, 0); pop_ret(c); return; }
    /* the Mac's objc_msgSendSuper takes the superclass itself */
    static __thread uint64_t sb[2]; sb[0] = (uint64_t)(uintptr_t)self; sb[1] = (uint64_t)(uintptr_t)look;
    if (c->r[7] == sup) c->r[7] = (uint64_t)(uintptr_t)sb; else c->r[6] = (uint64_t)(uintptr_t)sb;
    send(c, self, s, look, (void *)objc_msgSendSuper);
    pop_ret(c);
}
static void raw_super(cpu_t *c, uint64_t fn) { (void)fn; super_send(c, c->r[7], 0); }
static void raw_super2(cpu_t *c, uint64_t fn) { (void)fn; super_send(c, c->r[7], 1); }
static void raw_super_stret(cpu_t *c, uint64_t fn) { (void)fn; super_send(c, c->r[6], 0); }
static void raw_super2_stret(cpu_t *c, uint64_t fn) { (void)fn; super_send(c, c->r[6], 1); }

/* ---------------------------------------------------------------- the runtime functions that take the program's code */
/* class_addMethod(cls, sel, imp, types) and class_replaceMethod: the program's function becomes a typed entry */
static void raw_add_method(cpu_t *c, uint64_t fn) {
    uint64_t imp = c->r[2]; const char *types = (const char *)(uintptr_t)c->r[1];
    if (m64_in_image(imp) && types) c->r[2] = (uint64_t)(uintptr_t)m64_typed_entry(imp, m64_vec_types(sel_getName((SEL)(uintptr_t)c->r[6]), types));
    m64_call_generic(c, (void *)(uintptr_t)fn);
    pop_ret(c);
}
/* method_setImplementation(m, imp) */
static void raw_set_imp(cpu_t *c, uint64_t fn) {
    uint64_t imp = c->r[6];
    if (m64_in_image(imp)) c->r[6] = (uint64_t)(uintptr_t)m64_typed_entry(imp, m64_vec_types(sel_getName(method_getName((Method)(uintptr_t)c->r[7])), method_getTypeEncoding((Method)(uintptr_t)c->r[7])));
    m64_call_generic(c, (void *)(uintptr_t)fn);
    uint64_t old = c->r[0]; c->r[0] = m64_guest_of(old);
    pop_ret(c);
}

void m64_objc_init(void) {
    const struct { const char *n; m64_raw f; } t[] = {
        {"objc_msgSend", raw_send}, {"objc_msgSend_fpret", raw_send_fpret}, {"objc_msgSend_fp2ret", raw_send_fp2ret},
        {"objc_msgSend_stret", raw_send_stret}, {"objc_msgSendSuper", raw_super}, {"objc_msgSendSuper2", raw_super2},
        {"objc_msgSendSuper_stret", raw_super_stret}, {"objc_msgSendSuper2_stret", raw_super2_stret},
        {"class_addMethod", raw_add_method}, {"class_replaceMethod", raw_add_method}, {"method_setImplementation", raw_set_imp},
    };
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) m64_raw_name(t[i].n, t[i].f);
}

/* ---------------------------------------------------------------- NSBundle and the program's plug-ins */
/* A plug-in bundle of the program's (Contents/PlugIns, a bundle it loads by path) holds x86-64 code the Mac's dyld
   cannot load: -[NSBundle load] for one of those loads the lifted image instead (m64load.c), and the bundle answers
   isLoaded, principalClass and classNamed: from it. Any other bundle is the Mac's as before. */
static char g_bkey;
static int lifted_index(NSBundle *b) { NSString *p = b.executablePath; return p ? m64_find_path(p.fileSystemRepresentation) : -1; }
static BOOL bundle_load(NSBundle *b) {
    if (objc_getAssociatedObject(b, &g_bkey)) return YES;
    int k = m64_load_path(b.executablePath.fileSystemRepresentation);
    if (k <= 0) return NO;
    objc_setAssociatedObject(b, &g_bkey, @(k), OBJC_ASSOCIATION_RETAIN);
    [[NSNotificationCenter defaultCenter] postNotificationName:NSBundleDidLoadNotification object:b userInfo:nil];
    return YES;
}
static void swap_imp(SEL s, id block, IMP *old) {
    Method m = class_getInstanceMethod([NSBundle class], s);
    if (m) *old = method_setImplementation(m, imp_implementationWithBlock(block));
}
static IMP o_load, o_loaderr, o_isloaded, o_principal, o_named;
void m64_objc_bundles(void) {
    swap_imp(@selector(load), ^BOOL(NSBundle *b) {
        if (lifted_index(b) > 0) return bundle_load(b);
        return ((BOOL (*)(id, SEL))o_load)(b, @selector(load)); }, &o_load);
    swap_imp(@selector(loadAndReturnError:), ^BOOL(NSBundle *b, NSError **e) {
        if (lifted_index(b) > 0) return bundle_load(b);
        return ((BOOL (*)(id, SEL, NSError **))o_loaderr)(b, @selector(loadAndReturnError:), e); }, &o_loaderr);
    swap_imp(@selector(isLoaded), ^BOOL(NSBundle *b) {
        if (objc_getAssociatedObject(b, &g_bkey)) return YES;
        return ((BOOL (*)(id, SEL))o_isloaded)(b, @selector(isLoaded)); }, &o_isloaded);
    swap_imp(@selector(principalClass), ^Class(NSBundle *b) {
        if (lifted_index(b) > 0) {
            if (!bundle_load(b)) return Nil;
            NSString *n = b.infoDictionary[@"NSPrincipalClass"];
            Class k = n ? NSClassFromString(n) : Nil;
            return k ? k : (Class)(uintptr_t)m64_first_class(lifted_index(b));
        }
        return ((Class (*)(id, SEL))o_principal)(b, @selector(principalClass)); }, &o_principal);
    swap_imp(@selector(classNamed:), ^Class(NSBundle *b, NSString *n) {
        if (lifted_index(b) > 0) return bundle_load(b) ? NSClassFromString(n) : Nil;
        return ((Class (*)(id, SEL, NSString *))o_named)(b, @selector(classNamed:), n); }, &o_named);
}
