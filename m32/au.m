/* Old 32-bit Mac Audio Units (Component Manager components, .rsrc 'thng'), rewritten and hosted.

   macOS no longer loads a component registered only by its resource file, on any Mac. DAISY rewrites its 32-bit code
   (m32) and this file drives it: its entry point (<Name>Entry, a Component Manager dispatcher) is called with the
   Audio Unit selectors, and the helper's VST 2 shaped protocol (shim/plughost.h, wide mode) is answered from them, so
   the component gets the same VST 3, CLAP, VST 2 and Audio Unit fronts as every converted plug-in.

   Also here: what such a component imports that no other rewritten program needed (the Component Manager's instance
   storage, CFDictionary and friends, the number formatter, gcc 4's red-black tree helpers, keymgr, pthread mutexes).
   ComponentParameters on i386: {UInt8 flags, UInt8 paramSize, SInt16 what, long params[]}, the parameters in
   reverse order (AUBase's PARAM macro reads params[n - 1 - i]). */
#import <Cocoa/Cocoa.h>
#include <AudioToolbox/AudioToolbox.h>
#include <sys/sysctl.h>
#include <pthread.h>
#include <dlfcn.h>
#include <math.h>
#include "m32.h"
#include "shim/plughost.h"

#define CF(h) ((CFTypeRef)m32_o(h))
#define H(o) m32_h((void *)(o))
void *m32_callbacks(uint32_t a);
uint32_t m32_native_addr(const char *sym);   /* core.c */
static int32_t i32(uint32_t v) { return (int32_t)v; }

/* ---------------------------------------------------------------- the Component Manager */
#define CI_BASE 0x00ac0000u          /* component instance handles: tokens, never dereferenced */
static uint32_t g_storage[64];
MAC(GetComponentInstanceStorage) { uint32_t i = a[0] - CI_BASE; return i < 64 ? g_storage[i] : 0; }
MAC(SetComponentInstanceStorage) { uint32_t i = a[0] - CI_BASE; if (i < 64) g_storage[i] = a[1]; return 0; }

/* ---------------------------------------------------------------- CoreFoundation (handles in, handles out) */
MAC(CFArrayCreate) {
    uint32_t n = a[2]; const void **v = calloc(n ? n : 1, sizeof *v);
    for (uint32_t i = 0; i < n; i++) v[i] = CF(((uint32_t *)P(a[1]))[i]);
    CFArrayRef r = CFArrayCreate(NULL, v, (CFIndex)n, &kCFTypeArrayCallBacks); free(v); return H(r);
}
MAC(CFDataCreateMutable) { return H(CFDataCreateMutable(NULL, i32(a[1]))); }
MAC(CFDataAppendBytes) { CFDataAppendBytes((CFMutableDataRef)CF(a[0]), P(a[1]), i32(a[2])); return 0; }
MAC(CFDictionaryCreateMutable) {
    const CFDictionaryKeyCallBacks *k = m32_callbacks(a[2]); const CFDictionaryValueCallBacks *v = m32_callbacks(a[3]);
    return H(CFDictionaryCreateMutable(NULL, i32(a[1]), k ? k : &kCFTypeDictionaryKeyCallBacks, v ? v : &kCFTypeDictionaryValueCallBacks));
}
MAC(CFDictionarySetValue) { CFDictionarySetValue((CFMutableDictionaryRef)CF(a[0]), CF(a[1]), CF(a[2])); return 0; }
MAC(CFDictionaryContainsKey) { return CFDictionaryContainsKey((CFDictionaryRef)CF(a[0]), CF(a[1])) ? 1 : 0; }
MAC(CFDictionaryGetCount) { return (uint32_t)CFDictionaryGetCount((CFDictionaryRef)CF(a[0])); }
MAC(CFDictionaryGetTypeID) { return (uint32_t)CFDictionaryGetTypeID(); }
MAC(CFDictionaryGetValueIfPresent) {
    const void *v = NULL; Boolean ok = CFDictionaryGetValueIfPresent((CFDictionaryRef)CF(a[0]), CF(a[1]), &v);
    if (ok && a[2]) *(uint32_t *)P(a[2]) = H(v);
    return ok ? 1 : 0;
}
MAC(CFDictionaryGetKeysAndValues) {
    CFDictionaryRef d = (CFDictionaryRef)CF(a[0]); CFIndex n = CFDictionaryGetCount(d);
    const void **k = calloc(n ? n : 1, sizeof *k), **v = calloc(n ? n : 1, sizeof *v);
    CFDictionaryGetKeysAndValues(d, k, v);
    for (CFIndex i = 0; i < n; i++) { if (a[1]) ((uint32_t *)P(a[1]))[i] = H(k[i]); if (a[2]) ((uint32_t *)P(a[2]))[i] = H(v[i]); }
    free(k); free(v); return 0;
}
MAC(CFLocaleCopyCurrent) { return H(CFLocaleCopyCurrent()); }
MAC(CFNumberFormatterCreate) { return H(CFNumberFormatterCreate(NULL, (CFLocaleRef)CF(a[1]), i32(a[2]))); }
MAC(CFNumberFormatterSetProperty) { CFNumberFormatterSetProperty((CFNumberFormatterRef)CF(a[0]), (CFStringRef)CF(a[1]), CF(a[2])); return 0; }
/* a CFNumberType whose size changed between the views (long, CFIndex, CGFloat: 4 bytes in the program) is read as the
   4-byte type of the same kind */
static CFNumberType ntype(uint32_t t) { return t == kCFNumberLongType || t == kCFNumberCFIndexType ? kCFNumberSInt32Type : t == kCFNumberCGFloatType ? kCFNumberFloat32Type : (CFNumberType)t; }
MAC(CFNumberFormatterCreateStringWithValue) { return H(CFNumberFormatterCreateStringWithValue(NULL, (CFNumberFormatterRef)CF(a[1]), ntype(a[2]), P(a[3]))); }
MAC(CFNumberFormatterGetValueFromString) {
    CFRange r = {0, 0}, *rp = NULL;
    if (a[2]) { int32_t *q = P(a[2]); r.location = q[0]; r.length = q[1]; rp = &r; }
    Boolean ok = CFNumberFormatterGetValueFromString((CFNumberFormatterRef)CF(a[0]), (CFStringRef)CF(a[1]), rp, ntype(a[3]), P(a[4]));
    if (a[2]) { int32_t *q = P(a[2]); q[0] = (int32_t)r.location; q[1] = (int32_t)r.length; }
    return ok ? 1 : 0;
}

/* ---------------------------------------------------------------- libc, threads, atomics */
MAC(OSAtomicCompareAndSwap32Barrier) { return __sync_bool_compare_and_swap((int32_t *)P(a[2]), (int32_t)a[0], (int32_t)a[1]) ? 1 : 0; }
MAC(OSMemoryBarrier) { __sync_synchronize(); return 0; }
MAC(fmax) { return ret_double(fmax(arg_double(a, 0), arg_double(a, 2))); }
MAC(frexpf) { float x; int e; memcpy(&x, a, 4); float r = frexpf(x, &e); if (a[1]) *(int32_t *)P(a[1]) = e; return ret_double(r); }
MAC(reallocf) { void *p = lo_realloc(a[0] ? P(a[0]) : 0, a[1] ? a[1] : 1, 0); if (!p && a[0]) lo_free(P(a[0])); return A32(p); }
MAC(dlopen) { return 0; }            /* a component's optional look-ups (other frameworks by path): absent, as it allows */
MAC(dlsym) { return 0; }
MAC(sysctlbyname) {
    size_t n = a[2] ? *(uint32_t *)P(a[2]) : 0;
    int r = sysctlbyname(S(0), a[1] ? P(a[1]) : NULL, a[2] ? &n : NULL, a[3] ? P(a[3]) : NULL, a[4]);
    if (a[2]) *(uint32_t *)P(a[2]) = (uint32_t)n;
    return (uint32_t)r;
}
/* a 32-bit pthread_mutex_t is 44 bytes, a native one 64: each program mutex is a native one found by its address,
   made on first use (a statically initialised one is locked without pthread_mutex_init) */
static pthread_mutex_t g_mxlk = PTHREAD_MUTEX_INITIALIZER;
static struct { uint32_t at; pthread_mutex_t *m; } g_mx[4096]; static int g_nmx;
static pthread_mutex_t *mx(uint32_t at, int make) {
    pthread_mutex_lock(&g_mxlk);
    for (int i = 0; i < g_nmx; i++) if (g_mx[i].at == at) { pthread_mutex_t *m = g_mx[i].m; pthread_mutex_unlock(&g_mxlk); return m; }
    pthread_mutex_t *m = NULL;
    if (make && g_nmx < 4096) {
        m = malloc(sizeof *m); pthread_mutexattr_t at_; pthread_mutexattr_init(&at_);
        pthread_mutexattr_settype(&at_, PTHREAD_MUTEX_RECURSIVE);     /* CAMutex checks its owner itself; recursion is harmless */
        pthread_mutex_init(m, &at_); g_mx[g_nmx].at = at; g_mx[g_nmx].m = m; g_nmx++;
    }
    pthread_mutex_unlock(&g_mxlk); return m;
}
MAC(pthread_mutex_init) { mx(a[0], 1); return 0; }
MAC(pthread_mutex_destroy) { return 0; }
MAC(pthread_mutex_lock) { return (uint32_t)pthread_mutex_lock(mx(a[0], 1)); }
MAC(pthread_mutex_trylock) { return (uint32_t)pthread_mutex_trylock(mx(a[0], 1)); }
MAC(pthread_mutex_unlock) { return (uint32_t)pthread_mutex_unlock(mx(a[0], 1)); }
MAC(pthread_self) { if (!pe2_teb) pe2_teb = m32_new_thread_block(1u << 20); return A32(pe2_teb); }   /* the thread's own block: unique per thread */
MAC(pthread_equal) { return a[0] == a[1] ? 1 : 0; }
/* keymgr (gcc 4's unwinder keeps its registered frames here) */
static uint32_t g_keys[32];
MAC(_keymgr_get_and_lock_processwide_ptr) { return a[0] < 32 ? g_keys[a[0]] : 0; }
MAC(_keymgr_get_and_lock_processwide_ptr_2) { if (a[1]) *(uint32_t *)P(a[1]) = a[0] < 32 ? g_keys[a[0]] : 0; return 0; }
MAC(_keymgr_set_and_unlock_processwide_ptr) { if (a[0] < 32) g_keys[a[0]] = a[1]; return 0; }

/* ---------------------------------------------------------------- gcc 4 libstdc++: std::map's red-black tree */
/* nodes: {int color (0 red, 1 black), parent, left, right}, 32-bit pointers; the header's parent is the root */
#define RB_C(x) (((int32_t *)P(x))[0])
#define RB_P(x) (((uint32_t *)P(x))[1])
#define RB_L(x) (((uint32_t *)P(x))[2])
#define RB_R(x) (((uint32_t *)P(x))[3])
MAC(_ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base) {
    uint32_t x = a[0];
    if (RB_R(x)) { x = RB_R(x); while (RB_L(x)) x = RB_L(x); }
    else { uint32_t y = RB_P(x); while (x == RB_R(y)) { x = y; y = RB_P(y); } if (RB_R(x) != y) x = y; }
    return x;
}
MAC(_ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base) {
    uint32_t x = a[0];
    if (RB_C(x) == 0 && RB_P(RB_P(x)) == x) x = RB_R(x);                  /* the header: its right is the last node */
    else if (RB_L(x)) { uint32_t y = RB_L(x); while (RB_R(y)) y = RB_R(y); x = y; }
    else { uint32_t y = RB_P(x); while (x == RB_L(y)) { x = y; y = RB_P(y); } x = y; }
    return x;
}
static void rb_rot_left(uint32_t x, uint32_t *root) {
    uint32_t y = RB_R(x); RB_R(x) = RB_L(y); if (RB_L(y)) RB_P(RB_L(y)) = x; RB_P(y) = RB_P(x);
    if (x == *root) *root = y; else if (x == RB_L(RB_P(x))) RB_L(RB_P(x)) = y; else RB_R(RB_P(x)) = y;
    RB_L(y) = x; RB_P(x) = y;
}
static void rb_rot_right(uint32_t x, uint32_t *root) {
    uint32_t y = RB_L(x); RB_L(x) = RB_R(y); if (RB_R(y)) RB_P(RB_R(y)) = x; RB_P(y) = RB_P(x);
    if (x == *root) *root = y; else if (x == RB_R(RB_P(x))) RB_R(RB_P(x)) = y; else RB_L(RB_P(x)) = y;
    RB_R(y) = x; RB_P(x) = y;
}
MAC(_ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_) {
    int left = (a[0] & 0xff) != 0; uint32_t x = a[1], p = a[2], hd = a[3]; uint32_t root = RB_P(hd);
    RB_P(x) = p; RB_L(x) = 0; RB_R(x) = 0; RB_C(x) = 0;
    if (left) { RB_L(p) = x; if (p == hd) { root = x; RB_R(hd) = x; } else if (p == RB_L(hd)) RB_L(hd) = x; }
    else { RB_R(p) = x; if (p == RB_R(hd)) RB_R(hd) = x; }
    while (x != root && RB_C(RB_P(x)) == 0) {
        uint32_t xpp = RB_P(RB_P(x));
        if (RB_P(x) == RB_L(xpp)) {
            uint32_t y = RB_R(xpp);
            if (y && RB_C(y) == 0) { RB_C(RB_P(x)) = 1; RB_C(y) = 1; RB_C(xpp) = 0; x = xpp; }
            else { if (x == RB_R(RB_P(x))) { x = RB_P(x); rb_rot_left(x, &root); } RB_C(RB_P(x)) = 1; RB_C(xpp) = 0; rb_rot_right(xpp, &root); }
        } else {
            uint32_t y = RB_L(xpp);
            if (y && RB_C(y) == 0) { RB_C(RB_P(x)) = 1; RB_C(y) = 1; RB_C(xpp) = 0; x = xpp; }
            else { if (x == RB_L(RB_P(x))) { x = RB_P(x); rb_rot_right(x, &root); } RB_C(RB_P(x)) = 1; RB_C(xpp) = 0; rb_rot_left(xpp, &root); }
        }
    }
    RB_C(root) = 1; RB_P(hd) = root; return 0;
}
/* C++ exceptions of the rewritten code: not unwound yet; a component that throws stops with the reason said */
MAC(_ZSt17__throw_bad_allocv) { m32_fatal("the plug-in ran out of memory (std::bad_alloc)"); }
MAC(_ZSt20__throw_length_errorPKc) { m32_fatal("the plug-in threw std::length_error: %s", a[0] ? S(0) : ""); }
MAC(__cxa_allocate_exception) { return A32(lo_alloc(a[0] + 64, 1)); }
MAC(__cxa_throw) { m32_fatal("the plug-in threw a C++ exception, which rewritten 32-bit Mac code cannot catch yet"); }
MAC(__cxa_begin_catch) { return a[0]; }
MAC(__cxa_end_catch) { return 0; }
MAC(_Unwind_Resume) { m32_fatal("a C++ exception passed through the plug-in, which rewritten 32-bit Mac code cannot unwind yet"); }
MAC(_ZNSt9bad_allocD1Ev) { return 0; }

/* ---------------------------------------------------------------- the component's calls into its host */
static uint32_t g_entry, g_ci = CI_BASE;
static __thread uint32_t t_cp;       /* each thread's ComponentParameters block (the audio thread calls while others do) */
static int32_t au_call(int16_t what, const uint32_t *args, int n) {
    if (!t_cp) t_cp = A32(lo_alloc(4 + 4 * 16, 1));
    uint8_t *cp = P(t_cp); cp[0] = 0; cp[1] = (uint8_t)(4 * n); memcpy(cp + 2, &what, 2);
    for (int i = 0; i < n; i++) ((uint32_t *)(cp + 4))[n - 1 - i] = args[i];
    uint32_t ca[2] = {t_cp, g_storage[g_ci - CI_BASE]};
    return (int32_t)m32_call(g_entry, ca, 2);
}
enum { S_INIT = 1, S_UNINIT = 2, S_PROPINFO = 3, S_GETPROP = 4, S_SETPROP = 5, S_GETPARAM = 6, S_SETPARAM = 7, S_RESET = 9,
       S_RENDER = 14, S_MIDI = 0x101, S_OPEN = -1, S_CLOSE = -2 };
/* calls the component makes on a unit (AUBase pulling from a connection, AUEffectBase reading a parameter): on itself,
   the only unit it can have here */
MAC(AudioUnitGetProperty) { uint32_t v[5] = {a[1], a[2], a[3], a[4], a[5]}; return (uint32_t)au_call(S_GETPROP, v, 5); }
MAC(AudioUnitGetParameter) { uint32_t v[4] = {a[1], a[2], a[3], a[4]}; return (uint32_t)au_call(S_GETPARAM, v, 4); }
MAC(AudioUnitRender) { uint32_t v[5] = {a[1], a[2], a[3], a[4], a[5]}; return (uint32_t)au_call(S_RENDER, v, 5); }
MAC(AUParameterSet) { return 0; }   /* parameter listeners: none in a converted plug-in's helper */

/* ---------------------------------------------------------------- the host: identity from the component's resources */
static char g_name[64] = "Audio Unit", g_vendor[64] = "Audio Unit"; static uint32_t g_type = 'aufx', g_sub = 'dsy0';
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
/* a resource of a resource file in the data fork: its bytes and length, or NULL */
static const uint8_t *rsrc(const uint8_t *f, size_t n, uint32_t type, int16_t id, uint32_t *len) {
    if (n < 16) return NULL;
    uint32_t doff = be32(f), moff = be32(f + 4);
    if (moff + 30 > n || doff > n) return NULL;
    const uint8_t *m = f + moff, *tl = m + be16(m + 24); int nt = be16(tl) + 1;
    for (int t = 0; t < nt; t++) {
        const uint8_t *te = tl + 2 + 8 * t; if (te + 8 > f + n) return NULL;
        if (be32(te) != type) continue;
        int nr = be16(te + 4) + 1; const uint8_t *rl = tl + be16(te + 6);
        for (int r = 0; r < nr; r++) {
            const uint8_t *re = rl + 12 * r; if (re + 12 > f + n) return NULL;
            if (id != -32768 && (int16_t)be16(re) != id) continue;
            uint32_t o = doff + (be32(re + 4) & 0xffffff); if (o + 4 > n) return NULL;
            *len = be32(f + o); if (o + 4 + *len > n) return NULL;
            return f + o + 4;
        }
    }
    return NULL;
}
static void read_identity(void) {
    char exe[2048]; uint32_t n = sizeof exe; extern int _NSGetExecutablePath(char *, uint32_t *);
    if (_NSGetExecutablePath(exe, &n)) return;
    char *s = strrchr(exe, '/'); if (!s) return; *s = 0;                     /* .../Contents/Helpers */
    NSString *res = [[@(exe) stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"Resources"];
    for (NSString *f in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:res error:nil]) {
        if (![f.pathExtension isEqualToString:@"rsrc"]) continue;
        NSData *d = [NSData dataWithContentsOfFile:[res stringByAppendingPathComponent:f]]; const uint8_t *b = d.bytes; uint32_t len;
        const uint8_t *th = rsrc(b, d.length, 'thng', -32768, &len);
        if (!th || len < 32) continue;
        g_type = be32(th); g_sub = be32(th + 4);
        uint32_t ntype = be32(th + 26); int16_t nid = (int16_t)be16(th + 30);   /* the component's name: a 'STR ' resource */
        const uint8_t *str = rsrc(b, d.length, ntype, nid, &len);
        if (str && len && str[0] < len) {
            char full[256]; memcpy(full, str + 1, str[0]); full[str[0]] = 0;
            char *c = strstr(full, ": ");                                     /* "Manufacturer: Name", as AU names are */
            if (c) { *c = 0; snprintf(g_vendor, sizeof g_vendor, "%s", full); snprintf(g_name, sizeof g_name, "%s", c + 2); }
            else snprintf(g_name, sizeof g_name, "%s", full);
        }
        return;
    }
}

/* ---------------------------------------------------------------- the host: the VST 2 shaped calls answered */
typedef struct { char name[52]; uint32_t unitName, clumpID, cfNameString, unit; float minValue, maxValue, defaultValue; uint32_t flags; } pinfo32;
static uint32_t g_np, *g_ids; static pinfo32 *g_pi; static double g_rate = 44100; static uint32_t g_block = 512, g_inited;
static uint32_t g_io;                                  /* guest: AudioBufferList (2 buffers) + 4 channels of g_block floats */
static float *g_inch[2];                               /* this block's input, for the render callback */
static uint32_t g_inframes;
static uint32_t gbuf(uint32_t n) { return A32(lo_alloc(n, 1)); }
static int32_t setprop(uint32_t id, uint32_t scope, uint32_t el, const void *data, uint32_t len) {
    uint32_t g = gbuf(len ? len : 4); memcpy(P(g), data, len); uint32_t v[5] = {id, scope, el, g, len};
    int32_t r = au_call(S_SETPROP, v, 5); lo_free(P(g)); return r;
}
static int32_t getprop(uint32_t id, uint32_t scope, uint32_t el, void *out, uint32_t *len) {
    uint32_t g = gbuf(*len ? *len : 4), gl = gbuf(4); *(uint32_t *)P(gl) = *len; uint32_t v[5] = {id, scope, el, g, gl};
    int32_t r = au_call(S_GETPROP, v, 5); if (!r) { *len = *(uint32_t *)P(gl); memcpy(out, P(g), *len); }
    lo_free(P(g)); lo_free(P(gl)); return r;
}
/* the input the component pulls: the block the host gave (kAudioUnitProperty_SetRenderCallback) */
MAC(m32_au_input) {
    uint32_t *abl = P(a[5]), nb = abl[0], frames = a[4];
    for (uint32_t b = 0; b < nb; b++) {
        uint32_t *ab = abl + 1 + 3 * b; uint32_t bytes = 4 * frames;
        if (!ab[2]) ab[2] = g_io + 64 + 4 * g_block * b;              /* the component asked us for the memory */
        const float *src = g_inch[b < 2 ? b : 1];
        if (src && frames <= g_inframes) memcpy(P(ab[2]), src, bytes); else memset(P(ab[2]), 0, bytes);
        ab[1] = bytes;
    }
    return 0;
}
static void setup(int init) {
    if (g_inited) { au_call(S_UNINIT, NULL, 0); g_inited = 0; }
    AudioStreamBasicDescription f = {g_rate, kAudioFormatLinearPCM, kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved, 4, 1, 4, 2, 32, 0};
    setprop(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f);
    setprop(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0, &f, sizeof f);
    setprop(kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &g_block, 4);
    uint32_t cb[2] = {m32_native_addr("_m32_au_input"), 0};
    if (g_type != 'aumu') setprop(kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, cb, 8);
    if (g_io) lo_free(P(g_io));
    g_io = gbuf(64 + 4 * 4 * g_block);
    if (init && !au_call(S_INIT, NULL, 0)) g_inited = 1;
}
static float au_get(uint32_t i) {
    if (i >= g_np) return 0;
    uint32_t g = gbuf(4), v[4] = {g_ids[i], kAudioUnitScope_Global, 0, g}; float x = 0;
    if (!au_call(S_GETPARAM, v, 4)) memcpy(&x, P(g), 4);
    lo_free(P(g)); return x;
}
static float norm(uint32_t i, float x) { float lo = g_pi[i].minValue, hi = g_pi[i].maxValue; return hi > lo ? (x - lo) / (hi - lo) : 0; }
static float denorm(uint32_t i, float v) { float lo = g_pi[i].minValue, hi = g_pi[i].maxValue; return lo + v * (hi - lo); }
static void cfstr(uint32_t h, char *out, int cap) { CFStringRef s = (CFStringRef)CF(h); out[0] = 0; if (s && CFGetTypeID(s) == CFStringGetTypeID()) CFStringGetCString(s, out, cap, kCFStringEncodingUTF8); }
static const char *unit_label(uint32_t i) {
    static const char *const u[] = {"", "", "", "%", "s", "samples", "", "", "Hz", "cents", "semitones", "", "", "dB", "", "deg", "", "", "",
                                    "", "cents", "oct", "BPM", "beats", "ms", "", ""};
    return g_pi[i].unit < sizeof u / sizeof *u ? u[g_pi[i].unit] : "";
}
static int64_t au_dispatch(uint64_t ae, int32_t op, int32_t i, int64_t v, uint64_t p, float o) {
    char *s = (char *)(uintptr_t)p; static uint8_t *chunk;
    switch (op) {
    case 1: if (g_inited) au_call(S_UNINIT, NULL, 0); g_inited = 0; return 0;                 /* effClose */
    case 6: if (s && (uint32_t)i < g_np) {                                                     /* effGetParamLabel */
                if (g_pi[i].unit == 26 && g_pi[i].unitName) cfstr(g_pi[i].unitName, s, 8); else snprintf(s, 8, "%s", unit_label(i)); }
            return 0;
    case 7: if (s && (uint32_t)i < g_np) {                                                     /* effGetParamDisplay */
                float x = au_get(i);
                if (g_pi[i].unit == 1 || g_pi[i].unit == 2) {                                   /* indexed: its value strings */
                    uint32_t h = 0, len = 4;
                    if (!getprop(kAudioUnitProperty_ParameterValueStrings, kAudioUnitScope_Global, g_ids[i], &h, &len) && h) {
                        CFArrayRef arr = (CFArrayRef)CF(h); CFIndex k = (CFIndex)lrintf(x - g_pi[i].minValue);
                        if (arr && k >= 0 && k < CFArrayGetCount(arr)) { CFStringGetCString(CFArrayGetValueAtIndex(arr, k), s, 24, kCFStringEncodingUTF8); return 0; }
                    }
                    snprintf(s, 24, g_pi[i].unit == 2 ? (x >= 0.5f ? "On" : "Off") : "%d", (int)lrintf(x)); return 0;
                }
                snprintf(s, 24, "%.3g", x); }
            return 0;
    case 8: if (s && (uint32_t)i < g_np) {                                                     /* effGetParamName */
                if ((g_pi[i].flags & kAudioUnitParameterFlag_HasCFNameString) && g_pi[i].cfNameString) cfstr(g_pi[i].cfNameString, s, 32);
                else snprintf(s, 32, "%.*s", 52, g_pi[i].name); }
            return 0;
    case 10: g_rate = o > 0 ? o : g_rate; setup(1); return 0;                                 /* effSetSampleRate */
    case 11: if (v > 0 && v <= 8192) g_block = (uint32_t)v; setup(1); return 0;               /* effSetBlockSize */
    case 12: if (v) { uint32_t r[2] = {kAudioUnitScope_Global, 0}; au_call(S_RESET, r, 2); } return 0;   /* effMainsChanged */
    case 23: {                                                                                  /* effGetChunk: ClassInfo, as a binary property list */
        uint32_t h = 0, len = 4; if (getprop(kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &h, &len) || !h) return 0;
        CFDataRef d = CFPropertyListCreateData(NULL, CF(h), kCFPropertyListBinaryFormat_v1_0, 0, NULL); if (!d) return 0;
        free(chunk); chunk = malloc((size_t)CFDataGetLength(d)); memcpy(chunk, CFDataGetBytePtr(d), (size_t)CFDataGetLength(d));
        int64_t n = CFDataGetLength(d); CFRelease(d); if (s) *(void **)s = chunk; return n;
    }
    case 24: if (s && v > 0) {                                                                  /* effSetChunk */
                CFDataRef d = CFDataCreate(NULL, (const UInt8 *)s, (CFIndex)v);
                CFPropertyListRef pl = d ? CFPropertyListCreateWithData(NULL, d, kCFPropertyListImmutable, NULL, NULL) : NULL;
                if (pl) { uint32_t h = H(pl); setprop(kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &h, 4); }
                if (d) CFRelease(d);
             }
             return 0;
    case 25: if (s && g_type == 'aumu') {                                                       /* effProcessEvents: MIDI to a synth */
                int32_t n; memcpy(&n, s, 4); void **evp = (void **)(s + 16);
                for (int k = 0; k < n; k++) {
                    const uint8_t *e = evp[k]; int32_t type, off; memcpy(&type, e, 4); memcpy(&off, e + 8, 4);
                    if (type != 1) continue;                                                    /* kVstMidiType */
                    uint32_t m[4] = {e[24], e[25], e[26], (uint32_t)off}; au_call(S_MIDI, m, 4);
                }
             }
             return 1;
    case 35: return g_type == 'aumu' ? 2 : 1;                                                  /* effGetPlugCategory */
    case 45: case 48: if (s) snprintf(s, 64, "%s", g_name); return 1;
    case 47: if (s) snprintf(s, 64, "%s", g_vendor); return 1;
    case 51: return s && g_type == 'aumu' && (!strcmp(s, "receiveVstEvents") || !strcmp(s, "receiveVstMidiEvent")) ? 1 : 0;
    case 58: return 2400;
    }
    return 0;
}
static float au_get64(uint64_t ae, int32_t i) { return (uint32_t)i < g_np ? norm((uint32_t)i, au_get((uint32_t)i)) : 0; }
static void au_set64(uint64_t ae, int32_t i, float x) {
    if ((uint32_t)i >= g_np) return;
    float v = denorm((uint32_t)i, x); uint32_t bits; memcpy(&bits, &v, 4);
    uint32_t a5[5] = {g_ids[i], kAudioUnitScope_Global, 0, bits, 0}; au_call(S_SETPARAM, a5, 5);
}
static void au_process(uint64_t ae, uint64_t fn, uint64_t ins, uint64_t outs, int32_t n) {
    float **in = (float **)(uintptr_t)ins, **out = (float **)(uintptr_t)outs;
    for (int32_t done = 0; done < n;) {
        uint32_t k = (uint32_t)(n - done) > g_block ? g_block : (uint32_t)(n - done);
        static float sil[8192]; float *ic[2] = {in && in[0] ? in[0] + done : sil, in && in[1] ? in[1] + done : (in && in[0] ? in[0] + done : sil)};
        g_inch[0] = ic[0]; g_inch[1] = ic[1]; g_inframes = k;
        uint32_t *abl = P(g_io); abl[0] = 2;
        for (int b = 0; b < 2; b++) { abl[1 + 3 * b] = 1; abl[2 + 3 * b] = 4 * k; abl[3 + 3 * b] = g_io + 64 + 4 * g_block * (2 + b); }
        static __thread uint32_t ts, fl; if (!ts) { ts = gbuf(64); fl = gbuf(4); }
        static double sample; double st = sample; memcpy(P(ts), &st, 8); ((uint32_t *)P(ts))[14] = kAudioTimeStampSampleTimeValid; *(uint32_t *)P(fl) = 0;
        uint32_t r[5] = {fl, ts, 0, k, g_io};
        int32_t err = au_call(S_RENDER, r, 5); sample += k;
        for (int b = 0; b < 2; b++) {
            float *dst = out && out[b] ? out[b] + done : NULL; if (!dst) continue;
            uint32_t data = abl[3 + 3 * b];
            if (err || !data) memset(dst, 0, 4 * k); else memcpy(dst, P(data), 4 * k);
        }
        done += (int32_t)k;
    }
}

int m32_au_host(uint32_t entry, uint64_t (*call)(uint32_t, const uint32_t *, uint32_t), float (*call_fp)(uint32_t, const uint32_t *, uint32_t),
                uint64_t (*ed_open)(void), void (*ed_opened)(int, int), void (*ed_close)(void), void (*ed_input)(const pipc_input *),
                void (*ed_place)(int, int), void (*pump)(void)) {
    g_entry = entry; read_identity();
    uint32_t op[1] = {g_ci};
    if (au_call(S_OPEN, op, 1) || !g_storage[0]) { fprintf(stderr, "au: the component did not open\n"); return 1; }
    setup(1);
    uint32_t len = 0, g = gbuf(4), gw = gbuf(4), v[5] = {kAudioUnitProperty_ParameterList, kAudioUnitScope_Global, 0, g, gw};
    if (!au_call(S_PROPINFO, v, 5)) len = *(uint32_t *)P(g);
    g_np = len / 4; g_ids = calloc(g_np ? g_np : 1, 4); g_pi = calloc(g_np ? g_np : 1, sizeof *g_pi);
    if (g_np) getprop(kAudioUnitProperty_ParameterList, kAudioUnitScope_Global, 0, g_ids, &len);
    for (uint32_t i = 0; i < g_np; i++) { uint32_t pl = sizeof(pinfo32); getprop(kAudioUnitProperty_ParameterInfo, kAudioUnitScope_Global, g_ids[i], &g_pi[i], &pl); }
    /* the AEffect the protocol reads (64-bit layout, wide): counts and flags; its functions are never called */
    uint8_t *e = calloc(1, 256); uint32_t magic = 0x56737450, nio = 2, flags = (1 << 4) | (1 << 5) | (g_type == 'aumu' ? 1 << 8 : 0);
    memcpy(e, &magic, 4); memcpy(e + 44, &g_np, 4); memcpy(e + 48, &nio, 4); memcpy(e + 52, &nio, 4); memcpy(e + 56, &flags, 4);
    memcpy(e + 112, &g_sub, 4); uint64_t one = 1; memcpy(e + 8, &one, 8); memcpy(e + 16, &one, 8); memcpy(e + 24, &one, 8); memcpy(e + 32, &one, 8); memcpy(e + 120, &one, 8);
    ph = (ph_platform){call, call_fp, NULL, lo_free, NULL, ed_open, ed_opened, ed_close, ed_input, ed_place, pump, 1, au_dispatch, au_get64, au_set64, au_process};
    ph.alloc = (void *(*)(uint32_t, int))lo_alloc;
    uint64_t ae = (uint64_t)(uintptr_t)e;
    if (getenv("M32_SERVE")) { extern void m32_plug_service_hook(void (*)(int)); m32_plug_service_hook(ph_service); return ph_serve(getenv("M32_SERVE"), ae); }
    return ph_selftest(ae);
}
