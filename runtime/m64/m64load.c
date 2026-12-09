/* m64: start-up of a lifted 64-bit Intel Mac program (runtime/m64/m64.h).

   1. The images: the program's and one for each library of its own (tools/build_m64.py), each a file beside the
      executable (<program>.img, <program>.<k>.img) or in the app's Resources (m64.img, m64.<k>.img), holding every
      segment at its offset from the image's base, its pointers already final (rebases applied, the binds between the
      program's own images written). Each is mapped at its own addresses, readable and writable, never executable. A
      plug-in (an image only dlopen or NSBundle loads) is mapped when the program loads it, with the images it links.
   2. Imports: each pointer the program's dyld information binds is written with the Mac's own symbol (dlsym), or with
      a raw handler's address for the few this runtime takes itself (setjmp, the message senders, thread-local
      variables). A function the SDK declares gets its typed adapter (m64_native_add); a weak import the Mac does not
      have is 0; any other missing one stops the program by name when it is called.
   3. Thread-local variables (__thread): each descriptor's thunk becomes this runtime's, which answers the variable's
      address in the calling thread's copy of its image's template (the descriptor's key slot holds the image).
   4. Objective-C (m64objc.m), then the static initializers, each image after the ones it links, then
      main(argc, argv, envp, apple).
   5. dlopen/dlsym/dlclose of the program's own images are answered here (the Mac's dyld cannot load x86-64 code);
      any other path goes to the Mac's. */
#include "m64.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* MAP_FIXED would replace whatever is there; without it the kernel moves the mapping elsewhere, which is checked */
#define MAP_FIXED_NOREPLACE_COMPAT 0

/* ---------------------------------------------------------------- missing imports */
#define MAXMISS 65536
static const char *g_missn[MAXMISS]; static uint8_t g_missk[MAXMISS]; static uint32_t g_nmiss;
static void raw_missing(cpu_t *c, uint64_t fn) {
    for (uint32_t i = 0; i < g_nmiss; i++)
        if ((uint64_t)(uintptr_t)&g_missk[i] == fn)
            m64_die("the program called %s, which this Mac's libraries do not have (called from %#llx)", g_missn[i], (unsigned long long)LD64(0, c->r[4]));
    m64_die("the program called a missing function");
}

/* the file the images belong to: the executable, or (build_m64 --library) the library this runtime is in; its
   images are found beside it */
static int self_path(char *out, uint32_t n) {
    if (!m64_library) return _NSGetExecutablePath(out, &n);
    Dl_info di;
    if (!dladdr((const void *)&m64_prog, &di) || !di.dli_fname || strlen(di.dli_fname) >= n) return -1;
    strcpy(out, di.dli_fname); return 0;
}

/* ---------------------------------------------------------------- thread-local variables */
/* per thread: one block per image that has thread-local variables, made on first use from that image's template */
static pthread_key_t g_tlvk; static pthread_once_t g_tlvo = PTHREAD_ONCE_INIT;
static void tlv_free(void *p) { uint8_t **v = p; for (uint32_t i = 0; i < m64_prog.nimage; i++) free(v[i]); free(v); }
static void tlv_key(void) { pthread_key_create(&g_tlvk, tlv_free); }
static uint64_t tlv_base(uint32_t k) {
    pthread_once(&g_tlvo, tlv_key);
    uint8_t **v = pthread_getspecific(g_tlvk);
    if (!v) { v = calloc(m64_prog.nimage, sizeof *v); pthread_setspecific(g_tlvk, v); }
    if (k >= m64_prog.nimage) m64_die("a thread-local variable of an unknown image (%u)", k);
    if (!v[k]) {
        const m64_image *I = m64_prog.images[k];
        v[k] = calloc(1, I->tlv_size ? I->tlv_size : 1);
        if (I->tlv_init_size) memcpy(v[k], (const void *)(uintptr_t)I->tlv_init, I->tlv_init_size);
    }
    return (uint64_t)(uintptr_t)v[k];
}
/* the descriptor's thunk: rdi = the descriptor {thunk, key, offset}; rax = the variable's address; every other
   register kept (dyld's tlv_get_addr contract) */
static void raw_tlv(cpu_t *c, uint64_t fn) {
    (void)fn;
    c->r[0] = tlv_base((uint32_t)LD64(0, c->r[7] + 8)) + LD64(0, c->r[7] + 16);
    c->eip = LD64(0, c->r[4]); c->r[4] += 8;
}

/* ---------------------------------------------------------------- the images */
static uint8_t g_mapped[4096], g_ready[4096];   /* per image: mapped and bound; initialized */
static pthread_mutex_t g_loadm = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
const m64_image *m64_image_of(uint64_t a) {
    for (uint32_t i = 0; i < m64_prog.nimage; i++) {
        const m64_image *I = m64_prog.images[i];
        if (a - I->base < I->size) return I;
    }
    return 0;
}
static int open_img(const char *exe, uint32_t k) {
    char p[2400], sfx[16] = "", d[2048];
    if (k) snprintf(sfx, sizeof sfx, ".%u", k);
    const char *ov = getenv("M64_IMAGE");
    int fd = -1;
    if (ov) { snprintf(p, sizeof p, "%s%s", ov, sfx); fd = open(p, O_RDONLY); }
    if (fd < 0) { snprintf(p, sizeof p, "%s%s.img", exe, sfx); fd = open(p, O_RDONLY); }
    snprintf(d, sizeof d, "%s", exe); char *s = strrchr(d, '/'); const char *nm = s ? s + 1 : d; if (s) *s = 0; else strcpy(d, ".");
    if (fd < 0) { snprintf(p, sizeof p, "%s/../Resources/%s.m64%s.img", d, nm, sfx); fd = open(p, O_RDONLY); }   /* a helper program in an app */
    if (fd < 0) { snprintf(p, sizeof p, "%s/../Resources/m64%s.img", d, sfx); fd = open(p, O_RDONLY); }
    return fd;
}
static void map_image(const m64_image *I) {
    char exe[2048]; uint32_t n = sizeof exe;
    if (self_path(exe, n)) m64_die("the executable's path is too long");
    int fd = open_img(exe, I->index);
    if (fd < 0) m64_die("the image of %s (%s%s.img, or m64%s.img in the app's Resources) is missing", I->name, exe,
                        I->index ? ".<k>" : "", I->index ? ".<k>" : "");
    struct stat st; fstat(fd, &st);
    if ((uint64_t)st.st_size < I->size) m64_die("the image of %s is %lld bytes, not %llu", I->name, (long long)st.st_size, (unsigned long long)I->size);
    void *want = (void *)(uintptr_t)I->base;
    void *a = mmap(want, I->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED_NOREPLACE_COMPAT, fd, 0);
    if (a != want) m64_die("the address range %#llx-%#llx of %s is taken in this process (mapped at %p)",
                           (unsigned long long)I->base, (unsigned long long)(I->base + I->size), I->name, a);
    close(fd);
}

/* libdaisycxx.dylib (tools/cxx_kit.py): beside the program, or in the app's Frameworks */
static void *g_cxx;
static void *cxx_lib(void) {
    if (g_cxx) return g_cxx;
    char exe[2048], p[2200]; uint32_t n = sizeof exe;
    if (self_path(exe, n)) m64_die("the executable's path is too long");
    char *s = strrchr(exe, '/'); if (s) *s = 0;
    snprintf(p, sizeof p, "%s/libdaisycxx.dylib", exe); g_cxx = dlopen(p, RTLD_NOW | RTLD_LOCAL);
    if (!g_cxx) { snprintf(p, sizeof p, "%s/../Frameworks/libdaisycxx.dylib", exe); g_cxx = dlopen(p, RTLD_NOW | RTLD_LOCAL); }
    if (!g_cxx) m64_die("the program's C++ library (libdaisycxx.dylib, beside the program or in the app's Frameworks) is missing: %s", dlerror());
    return g_cxx;
}
static uint64_t host_sym(const char *nm, int cxx) {
    uint64_t v = m64_raw_key(nm);
    /* a libc++ import: the x86-64-layout libc++ first (it re-exports libc++abi) */
    if (!v && cxx) v = (uint64_t)(uintptr_t)dlsym(cxx_lib(), nm);
    if (!v) v = (uint64_t)(uintptr_t)dlsym(RTLD_DEFAULT, nm);
    if (!v && strchr(nm, '$')) {
        /* x86-64's variants (stat$INODE64, fopen$DARWIN_EXTSN, write$UNIX2003): arm64 has only the one function */
        char bn[256]; size_t l = (size_t)(strchr(nm, '$') - nm); if (l >= sizeof bn) l = sizeof bn - 1;
        memcpy(bn, nm, l); bn[l] = 0;
        /* stat$INODE64 is today's stat: never the 32-bit-inode converter the plain name has (legacy_inode_init) */
        v = strstr(nm, "$INODE64") ? 0 : m64_raw_key(bn); if (!v) v = (uint64_t)(uintptr_t)dlsym(RTLD_DEFAULT, bn);
    }
    return v;
}
int m64_new_ready;   /* every image mapped and bound: a replaced operator new may call the program (m64new.cpp) */
static void bind_image(const m64_image *I) {
    for (uint32_t i = 0; i < I->nbind; i++) {
        const m64_bind *b = &I->binds[i];
        const char *nm = b->sym;   /* the C name (build_m64.py took the Mach-O underscore off) */
        uint64_t v = host_sym(nm, b->flags & M64_CXX);
        /* data the runtime answers for itself: compiler-rt's x86 processor model (m64glue.c) */
        if (!strcmp(nm, "__cpu_model")) v = (uint64_t)(uintptr_t)m64_cpu_model;
        else if (!strcmp(nm, "__cpu_features2")) v = (uint64_t)(uintptr_t)m64_cpu_features2;
        if (!v && !(b->flags & M64_WEAK)) {
            if ((b->flags & M64_CODE) && g_nmiss < MAXMISS) {
                uint32_t k = g_nmiss++; g_missn[k] = nm; v = (uint64_t)(uintptr_t)&g_missk[k]; m64_raw_add(v, raw_missing);
            } else if (strcmp(nm, "_objc_empty_vtable") && strcmp(nm, "objc_empty_vtable"))   /* x86-64's runtime only: every class names it, and 0 is what arm64's runtime reads there */
                fprintf(stderr, "m64: the Mac has no %s (a data symbol %s uses; it reads 0)\n", nm, I->name);
        }
        if (v && (b->flags & M64_CODE) && b->sig >= 0) m64_native_add(v, b->sig);
        else if (v && (b->flags & M64_SRET) && !m64_raw_key(nm)) m64_native_add(v, M64_SIG_SRET);
        ST64(0, b->addr, v ? v + (uint64_t)b->addend : 0);
    }
    /* the program's overrides that libdaisycxx calls with Apple's convention: a typed entry in the vtable (the program
       calling its own slot lands back in its own code: m64_guest_of) */
    for (uint32_t i = 0; i < I->nvslot; i++) {
        uint64_t f = LD64(0, I->vslots[i].slot);
        if (m64_in_image(f)) ST64(0, I->vslots[i].slot, (uint64_t)(uintptr_t)m64_typed_entry(f, I->vslots[i].types));
    }
    if (I->ntlv) {
        uint64_t k = m64_raw_key("__daisy_tlv_get_addr");
        for (uint64_t i = 0; i < I->ntlv; i++) { ST64(0, I->tlv + 24 * i, k); ST64(0, I->tlv + 24 * i + 8, I->index); }
    }
}
/* map and bind an image and those it links (depth first) */
static void map_tree(uint32_t k) {
    if (g_mapped[k]) return;
    g_mapped[k] = 1;
    const m64_image *I = m64_prog.images[k];
    map_image(I);
    for (uint32_t j = 0; j < I->ndep; j++) map_tree(I->deps[j]);
    bind_image(I);
}
static char **g_argv, **g_envp, **g_apple; static int g_argc;
extern const char *const m64_preload[], *const m64_env[];
/* the arm64 libraries of the app's its images link (tools/build_m64.py arm64_deps), loaded before binding so their
   symbols are found; and the environment the program starts with (KEY=VALUE, put before a value it has) */
static void preload(void) {
    for (int i = 0; m64_env[i]; i++) {
        const char *e = strchr(m64_env[i], '='); if (!e) continue;
        char k[128]; size_t n = (size_t)(e - m64_env[i]); if (n >= sizeof k) continue; memcpy(k, m64_env[i], n); k[n] = 0;
        const char *old = getenv(k); char v[4096];
        snprintf(v, sizeof v, "%s%s%s", e + 1, old && *old ? " " : "", old ? old : "");
        setenv(k, v, 1);
    }
    char self[2048], p[2400];
    if (self_path(self, sizeof self)) return;
    char *s = strrchr(self, '/'); if (s) *s = 0;
    for (int i = 0; m64_preload[i]; i++) {
        if (m64_preload[i][0] == '/') snprintf(p, sizeof p, "%s", m64_preload[i]);   /* a Mac library standing in (build_m64 STANDINS) */
        else snprintf(p, sizeof p, "%s/%s", self, m64_preload[i]);
        if (!dlopen(p, RTLD_NOW | RTLD_GLOBAL)) m64_die("the app's library %s (arm64) could not be loaded: %s", m64_preload[i], dlerror());
    }
}
/* Objective-C and the initializers: the images it links first */
static void init_tree(uint32_t k) {
    if (g_ready[k]) return;
    g_ready[k] = 1;
    const m64_image *I = m64_prog.images[k];
    for (uint32_t j = 0; j < I->ndep; j++) init_tree(I->deps[j]);
    m64_objc_load(I);
    uint64_t a[4] = {(uint64_t)g_argc, (uint64_t)(uintptr_t)g_argv, (uint64_t)(uintptr_t)g_envp, (uint64_t)(uintptr_t)g_apple};
    for (uint32_t i = 0; i < I->ninit; i++) m64_call(I->inits[i], 4, a, 0, 0, 0, 0, 0, 0, 0);
    if (m64_trace) fprintf(stderr, "m64: loaded %s at %#llx\n", I->name, (unsigned long long)I->base);
}
static void load_tree(uint32_t k) { pthread_mutex_lock(&g_loadm); map_tree(k); init_tree(k); pthread_mutex_unlock(&g_loadm); }

/* ---------------------------------------------------------------- dlopen, dlsym, dlclose */
static uint8_t g_handle[4096];   /* the handle of image k is &g_handle[k] */
static int same_file(const char *a, const char *b) {
    struct stat x, y;
    return !stat(a, &x) && !stat(b, &y) && x.st_dev == y.st_dev && x.st_ino == y.st_ino;
}
int m64_find_path(const char *path) {
    if (!path) return -1;
    for (uint32_t k = 1; k < m64_prog.nimage; k++) {
        const m64_image *I = m64_prog.images[k];
        const char *s = strrchr(path, '/');
        /* the same file as the one it was built from (its path from the executable's folder), or one of the same
           name (an @rpath name, a copy elsewhere in the app) */
        char exe[2048], full[2600]; uint32_t n = sizeof exe; full[0] = 0;
        if (!self_path(exe, n)) { char *e = strrchr(exe, '/'); if (e) *e = 0; snprintf(full, sizeof full, "%s/%s", exe, I->path); }
        if ((full[0] && same_file(path, full)) || !strcmp(s ? s + 1 : path, I->name)) return (int)k;
    }
    return -1;
}
int m64_load_path(const char *path) { int k = m64_find_path(path); if (k > 0) load_tree((uint32_t)k); return k; }
uint64_t m64_first_class(int k) {
    const m64_image *I = k > 0 && (uint32_t)k < m64_prog.nimage ? m64_prog.images[k] : 0;
    return I && I->nclass ? LD64(0, I->classlist) : 0;
}
static void ret(cpu_t *c, uint64_t v) { c->r[0] = v; c->eip = LD64(0, c->r[4]); c->r[4] += 8; }
static uint32_t handle_of(uint64_t h) { return h - (uint64_t)(uintptr_t)g_handle < m64_prog.nimage ? (uint32_t)(h - (uint64_t)(uintptr_t)g_handle) : 0xffffffffu; }
static uint64_t export_of(const m64_image *I, const char *nm) {
    uint32_t lo = 0, hi = I->nexport;   /* sorted by name (build_m64.py) */
    while (lo < hi) { uint32_t k = (lo + hi) / 2; int d = strcmp(I->exports[k].name, nm); if (!d) return I->exports[k].addr; if (d < 0) lo = k + 1; else hi = k; }
    return 0;
}
static void raw_dlopen(cpu_t *c, uint64_t fn) {
    (void)fn;
    const char *path = (const char *)(uintptr_t)c->r[7];
    if (!path) { ret(c, (uint64_t)(uintptr_t)&g_handle[0]); return; }
    int k = m64_load_path(path);
    if (k >= 0) { ret(c, (uint64_t)(uintptr_t)&g_handle[k]); return; }
    void *h = dlopen(path, (int)c->r[6]);
    if (!h && m64_trace) fprintf(stderr, "m64: dlopen %s: %s\n", path, dlerror());
    ret(c, (uint64_t)(uintptr_t)h);
}
static void raw_dlsym(cpu_t *c, uint64_t fn) {
    (void)fn;
    uint64_t h = c->r[7]; const char *nm = (const char *)(uintptr_t)c->r[6];
    uint32_t k = handle_of(h);
    if (k != 0xffffffffu && k != 0) { uint64_t v = g_ready[k] ? export_of(m64_prog.images[k], nm) : 0; ret(c, v); return; }
    /* the program itself, RTLD_DEFAULT, RTLD_MAIN_ONLY, RTLD_SELF, RTLD_NEXT: the program's loaded images first */
    if (k == 0 || (int64_t)h < 0) {
        for (uint32_t i = 0; i < m64_prog.nimage; i++)
            if (g_ready[i]) { uint64_t v = export_of(m64_prog.images[i], nm); if (v) { ret(c, v); return; } }
        if (k == 0 || h == (uint64_t)-5) { ret(c, 0); return; }   /* RTLD_MAIN_ONLY: nothing else */
        h = (uint64_t)(intptr_t)RTLD_DEFAULT;
    }
    uint64_t v = (uint64_t)(uintptr_t)dlsym((void *)(uintptr_t)h, nm);
    /* a Mac function the program will call through this pointer: typed by its prototype when the build found one
       (build_m64.py reads the names in the program's C strings), as an import of it is */
    if (v && nm && !m64_raw_key(nm))
        for (uint32_t i = 0; i < m64_prog.nsig; i++)
            if (m64_prog.sigs[i].name && !strcmp(m64_prog.sigs[i].name, nm)) { m64_native_typed(v, (int32_t)i); break; }
    ret(c, v);
}
static void raw_dlclose(cpu_t *c, uint64_t fn) {
    (void)fn;
    if (handle_of(c->r[7]) != 0xffffffffu) { ret(c, 0); return; }   /* the program's images stay (as dyld keeps most) */
    ret(c, (uint64_t)dlclose((void *)(uintptr_t)c->r[7]));
}

static void start(int argc, char **argv, char **envp, char **apple) {
    m64_trace = getenv("M64_TRACE") != 0;
    if (m64_prog.nimage > sizeof g_mapped) m64_die("the program has %u images; this runtime carries %zu", m64_prog.nimage, sizeof g_mapped);
    g_argc = argc; g_argv = argv; g_envp = envp; g_apple = apple;
    m64_fault_init();
    m64_jmp_init();
    m64_exc_init();
    m64_sig_init();
    m64_objc_init();
    m64_raw_name("__daisy_tlv_get_addr", raw_tlv);
    m64_cpu_init();
    m64_jit_init();
    m64_raw_name("dlopen", raw_dlopen); m64_raw_name("dlsym", raw_dlsym); m64_raw_name("dlclose", raw_dlclose);
    m64_posix_init();   /* m64posix.c: 32-bit-inode stat and readdir for programs built for 10.5 */
    preload();
    /* every image the program links (not its plug-ins): mapped and bound, then initialized */
    pthread_mutex_lock(&g_loadm);
    for (uint32_t k = 0; k < m64_prog.nimage; k++) if (!m64_prog.images[k]->dynamic) map_tree(k);
    m64_new_ready = 1;
    for (uint32_t k = 1; k < m64_prog.nimage; k++) if (!m64_prog.images[k]->dynamic) init_tree(k);
    init_tree(0);
    pthread_mutex_unlock(&g_loadm);
}
#ifndef M64_LIBRARY
int main(int argc, char **argv, char **envp, char **apple) {
    start(argc, argv, envp, apple);
    m64_objc_bundles();
    m64_test_start();
    const m64_image *I = m64_prog.images[0];
    if (!I->main_fn) m64_die("the program has no main (LC_MAIN)");
    uint64_t a[4] = {(uint64_t)argc, (uint64_t)(uintptr_t)argv, (uint64_t)(uintptr_t)envp, (uint64_t)(uintptr_t)apple};
    uint64_t r = m64_call(I->main_fn, 4, a, 0, 0, 0, 0, 0, 0, 0);
    exit((int)r);
}
#else
/* a library: the images start when the host loads it (dlopen of a .node module, System.loadLibrary of a JNI
   library), before the host looks up its exports; each export is a stub into the lifted function (build_m64) */
#include <crt_externs.h>
__attribute__((constructor)) static void m64_library_start(void) {
    m64_library = 1;
    start(*_NSGetArgc(), *_NSGetArgv(), *_NSGetEnviron(), 0);
}
#endif
