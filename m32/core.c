/* Runtime for a rewritten 32-bit Mac program: binds what the program imports to native functions here, sets up its
   32-bit stack and starts it. The program's image is part of this binary at its original addresses (the build puts
   each original segment there); its rewritten code is linked in and described by the m32_mod records.
   Shares the call glue (runtime/glue.s) and the low-memory allocator (runtime/lowheap.c) with the Windows runtime. */
#include "m32.h"
#include <errno.h>
#include <sys/mman.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

__thread uint8_t *pe2_teb;
uint32_t pe2_argbytes[8192];            /* all zero: every native here is called the C way (caller removes arguments) */
extern uint64_t pe2_call_game(uint64_t newaddr, const uint32_t *args, uint32_t nargs, uint64_t stacktop, uint64_t table, uint64_t teb);
#ifdef __aarch64__
/* Apple silicon: the images are lifted to C (pe2mac/lift_a64.py) and run in the 4 GB window (runtime/arm64/glue.c).
   Natives and missing functions are the window's stub addresses the dispatcher calls; code addresses stay original. */
#define NATIVE_AT(i)  (PE2_STUBS + 16u * (i))
#define MISSING_AT(i) (PE2_STUBS + 0x40000u + 16u * (i))
extern long double a64_call_game_fp(uint64_t, const uint32_t *, uint32_t, uint64_t, uint64_t, uint64_t);
#define m32_call_game_fp a64_call_game_fp
#else
extern uint8_t pe2_native_tab[], pe2_missing_tab[];
#define NATIVE_AT(i)  A32(pe2_native_tab + 16 * (i))
#define MISSING_AT(i) A32(pe2_missing_tab + 16 * (i))
#endif

static const pe2_native *g_nat; static uint32_t g_nnat;
static const char *g_missing[4096]; static uint32_t g_nmissing;

void m32_fatal(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); fprintf(stderr, "m32: "); vfprintf(stderr, fmt, ap); fprintf(stderr, "\n"); va_end(ap); _exit(70);
}
uint64_t pe2_dispatch(uint32_t idx, uint32_t *args) {
    if (getenv("M32_TRACE")) fprintf(stderr, "m32: %s(%#x, %#x, %#x)\n", g_nat[idx].name, args[0], args[1], args[2]);
    return g_nat[idx].fn(args);
}
#ifdef __aarch64__
uint64_t
#else
void
#endif
pe2_missing_c(uint32_t idx) { m32_fatal("the program called %s, which is not implemented", idx < g_nmissing ? g_missing[idx] : "?"); }
void m32_bad_target(uint32_t a) { m32_fatal("jump to %#x, which is not code this program was rewritten with", a); }

/* a function the program imports: the address of its entry stub (below 4 GB, so it fits a 32-bit pointer slot) */
static uint32_t native_addr(const char *sym) {
    char n[128]; snprintf(n, sizeof n, "%s", sym[0] == '_' ? sym + 1 : sym);
    char *v = strchr(n, '$'); if (v) *v = 0;                 /* name$UNIX2003 and the like: a variant of the same function */
    if (strstr(sym, "$INODE64")) {                            /* except the 64-bit file number variant: its structures differ */
        char n64[160]; snprintf(n64, sizeof n64, "%s_INODE64", n);
        for (uint32_t i = 0; i < g_nnat; i++) if (!strcmp(g_nat[i].name, n64)) return NATIVE_AT(i);
    }
    for (uint32_t i = 0; i < g_nnat; i++) if (!strcmp(g_nat[i].name, n)) return NATIVE_AT(i);
    for (const m32_mod *const *m = m32_modules; *m; m++)          /* another rewritten image of the program offers it */
        for (uint64_t i = 0; i < (*m)->nexports; i++) if (!strcmp((*m)->exports[i].name, sym)) return (uint32_t)(*m)->exports[i].addr;
    if (g_nmissing >= 4096) m32_fatal("too many missing imports");
    g_missing[g_nmissing] = sym; return MISSING_AT(g_nmissing++);
}

uint32_t m32_native_addr(const char *sym) { return native_addr(sym); }
uint32_t m32_export_addr(const char *sym) {          /* a function one of the rewritten images exports, at its original address */
    for (const m32_mod *const *m = m32_modules; *m; m++)
        for (uint64_t i = 0; i < (*m)->nexports; i++) if (!strcmp((*m)->exports[i].name, sym)) return (uint32_t)(*m)->exports[i].addr;
    return 0;
}

/* ---- data the program imports by name: each is a variable in low memory ---- */
static struct { const char *name; uint32_t addr; } g_data[512]; static int g_ndata;
uint32_t m32_data(const char *name, uint32_t size) {
    for (int i = 0; i < g_ndata; i++) if (!strcmp(g_data[i].name, name)) return g_data[i].addr;
    if (g_ndata >= 512) m32_fatal("too many data imports");
    g_data[g_ndata].name = name; g_data[g_ndata].addr = A32(lo_alloc(size < 16 ? 16 : size, 1)); return g_data[g_ndata++].addr;
}
static int is_data(const char *s) {
    static const char *const names[] = {"___stderrp", "___stdoutp", "___stdinp", "_errno", "__DefaultRuneLocale", "_NSApp", "_environ",
        "___stack_chk_guard", "__cthread_init_routine", "_mach_init_routine", "___keymgr_dwarf2_register_sections", "dyld_stub_binder", 0};
    for (int i = 0; names[i]; i++) if (!strcmp(s, names[i])) return 1;
    return 0;
}

static int have_native(const char *sym) {
    char n[128]; snprintf(n, sizeof n, "%s", sym[0] == '_' ? sym + 1 : sym);
    char *v = strchr(n, '$'); if (v) *v = 0;
    for (uint32_t i = 0; i < g_nnat; i++) if (!strcmp(g_nat[i].name, n)) return 1;
    for (const m32_mod *const *m = m32_modules; *m; m++)
        for (uint64_t i = 0; i < (*m)->nexports; i++) if (!strcmp((*m)->exports[i].name, sym)) return 1;
    return 0;
}

uint64_t m32_code(uint32_t orig) {
#ifdef __aarch64__
    return orig;                                   /* lifted code is found by its original address (the block map) */
#endif
    for (const m32_mod *const *m = m32_modules; *m; m++)
        if (orig >= (*m)->lo && orig < (*m)->hi) { uint32_t n = (*m)->map[orig - (*m)->lo]; if (n) return (uint64_t)(uintptr_t)((*m)->text0 + n); }
    if (orig >= 0xa0000000u) return orig;          /* already native: an entry stub */
    m32_bad_target(orig); return 0;
}
/* runtime/glue.s (shared with the Windows runtime) asks this for an indirect branch to an original address; a Mac
   program has no window-procedure thunks, so ecx is never set */
typedef struct { uint64_t target, ecx; } fixres;
/* the glue looks an indirect branch up here first ((orig << 32) | new, by orig >> 2); a Mac program fills nothing in,
   so every lookup misses and asks pe2_fix_target. It must exist: glue.s refers to it (the link failed without it). */
uint64_t pe2_fixcache[65536] __attribute__((aligned(64)));
#ifndef __aarch64__
/* runtime/glue.s calls this before a Windows exception unwinds (return addresses made original for SEH); a Mac
   program has no SEH, so there is nothing to do (the link failed without it: no old-Mac program built on Intel) */
void pe2_guestify_c(uint32_t esp) { (void)esp; }
#endif
#ifdef __aarch64__
/* an import stub's original address -> what it is bound to (a native's stub address, or another image's function) */
static struct { uint32_t at, to; } *g_alias; static uint32_t g_nalias;
static int alias_cmp(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }
#endif
fixres pe2_fix_target(uint32_t orig, uint64_t from) {
#ifdef __aarch64__
    uint32_t lo = 0, hi = g_nalias;
    while (lo < hi) { uint32_t m = (lo + hi) / 2; if (g_alias[m].at < orig) lo = m + 1; else hi = m; }
    if (lo < g_nalias && g_alias[lo].at == orig) return (fixres){g_alias[lo].to, 0};
    (void)from; return (fixres){orig, 0};          /* the dispatcher reports a target with no lifted code */
#endif
    uint64_t t = m32_code(orig);
    if (!t) { fprintf(stderr, "m32: indirect branch to %#x (from %#llx), which has no rewritten code\n", orig, (unsigned long long)from); fflush(stderr); _exit(73); }
    return (fixres){t, 0};
}
/* Call program code from native code (a callback), on the calling thread's own program stack. Natives run on the
   program's stack (the bridge does not switch stacks), so when this thread is already inside program code the new
   frame goes below the native frame that is running now; a thread that never ran program code starts at its top. */
extern long double m32_call_game_fp(uint64_t, const uint32_t *, uint32_t, uint64_t, uint64_t, uint64_t);
uint32_t m32_call_top(uint32_t n) {
    if (!pe2_teb) pe2_teb = m32_new_thread_block(1u << 20);        /* a native thread calling in for the first time */
    uint32_t top = (*teb32(TEB_STACKTOP) - 64) & ~15u, lim = *teb32(TEB_STACKLIM);
    uintptr_t here = (uintptr_t)__builtin_frame_address(0);
    if (here > lim && here < top) top = (uint32_t)(here - 512) & ~15u;
    top -= (16 - (4 * n) % 16) % 16;                                /* the stack is 16-byte aligned where the arguments end */
    return top;
}
uint64_t m32_call(uint32_t orig, const uint32_t *args, uint32_t n) {
    uint32_t top = m32_call_top(n);
    return pe2_call_game(m32_code(orig), args, n, top, 0, (uint64_t)(uintptr_t)pe2_teb);
}
long double m32_call_fp(uint32_t orig, const uint32_t *args, uint32_t n) {
    uint32_t top = m32_call_top(n);
    return m32_call_game_fp(m32_code(orig), args, n, top, 0, (uint64_t)(uintptr_t)pe2_teb);
}
uint8_t *m32_new_thread_block(uint32_t stack_size) {
    uint32_t stack = pages_alloc(stack_size), teb = pages_alloc(TEB_SIZE);
    if (!stack || !teb) m32_fatal("out of low memory for a thread");
    uint32_t *t = P(teb); t[TEB_STACKTOP / 4] = stack + stack_size; t[TEB_STACKLIM / 4] = stack; t[TEB_SELF / 4] = teb;
    return P(teb);
}

/* Each image's static initializers (__mod_init_func: C++ constructors of globals), in image order, as dyld ran
   them before main. The load commands give the old addresses of an image the build moved: the difference to where
   its header is now is added. */
#include <mach-o/loader.h>
static void run_initializers(void) {
    for (const m32_mod *const *mp = m32_modules; *mp; mp++) {
        const struct mach_header *h = P((*mp)->header);
        if (!(*mp)->header || h->magic != MH_MAGIC) continue;
        uint32_t slide = 0; const uint8_t *lc = (const uint8_t *)(h + 1);
        for (uint32_t i = 0; i < h->ncmds; i++) { const struct segment_command *sg = (const void *)lc; if (sg->cmd == LC_SEGMENT && !strncmp(sg->segname, "__TEXT", 16)) slide = (uint32_t)(*mp)->header - sg->vmaddr; lc += sg->cmdsize; }
        lc = (const uint8_t *)(h + 1);
        for (uint32_t i = 0; i < h->ncmds; i++) {
            const struct segment_command *sg = (const void *)lc;
            if (sg->cmd == LC_SEGMENT) {
                const struct section *x = (const void *)(sg + 1);
                for (uint32_t k = 0; k < sg->nsects; k++, x++)
                    if ((x->flags & SECTION_TYPE) == S_MOD_INIT_FUNC_POINTERS)
                        for (uint32_t a = x->addr + slide; a < x->addr + slide + x->size; a += 4) {
                            uint32_t fn = *(uint32_t *)P(a), args[4] = {0, 0, 0, 0};
                            if (getenv("M32_TRACE")) fprintf(stderr, "m32: static initializer %#x\n", fn);
                            if (fn) m32_call(fn, args, 4);
                        }
            }
            lc += sg->cmdsize;
        }
    }
}

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <libgen.h>
/* A converted program opened from the Finder (its parent is launchd) has nowhere to print: its messages go to
   ~/Library/Logs/DAISY/<program>.log, newest run only, where DAISY's Send logs button collects them. Started from a
   terminal or by the converter's own checks, it prints as before. */
static void daisy_log_to_file(const char *argv0) {
    const char *h = getenv("HOME"); if (getppid() != 1 || isatty(2) || !h || !argv0) return;
    char d[1024], p[1400], n[512]; snprintf(n, sizeof n, "%s", argv0); snprintf(d, sizeof d, "%s/Library/Logs", h); mkdir(d, 0755);
    snprintf(d, sizeof d, "%s/Library/Logs/DAISY", h); mkdir(d, 0755); snprintf(p, sizeof p, "%s/%s.log", d, basename(n));
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (fd >= 0) { dup2(fd, 2); close(fd); }
}
int main(int argc, char **argv) {
    daisy_log_to_file(argv[0]);
    unsigned long sz = 0; g_nat = (const pe2_native *)getsectiondata(&_mh_execute_header, "__DATA", "pe2nat", &sz); g_nnat = (uint32_t)(sz / sizeof *g_nat);
    if (g_nnat > 8192) m32_fatal("too many natives");
    pe2_teb = m32_new_thread_block(8u << 20);
    for (uint32_t i = 0; i < g_nnat; i++) pe2_argbytes[i] = g_nat[i].argbytes;   /* struct-returning natives pop the hidden pointer */
#ifdef __aarch64__
    {   /* each image's segments into the window, at their (build-placed) addresses */
        uint64_t ns = 0;
        for (const m32_mod *const *mp = m32_modules; *mp; mp++) {
            for (uint64_t i = 0; i < (*mp)->nsegs; i++) {
                const m32_seg *s = &(*mp)->segs[i];
                /* an old program linked at 0x1000 sits in the window's guard pages (runtime/arm64/glue.c): opened again */
                if (s->vmaddr < 0x10000u) mprotect(P(s->vmaddr & ~0x3fffu), ((s->vmaddr + s->vmsize + 0x3fffu) & ~0x3fffu) - (s->vmaddr & ~0x3fffu), PROT_READ | PROT_WRITE);
                if (s->filesize) memcpy(P(s->vmaddr), (*mp)->bytes + s->fileoff, s->filesize < s->vmsize ? s->filesize : s->vmsize);
            }
            ns += (*mp)->nstubs;
        }
        g_alias = calloc(ns ? ns : 1, sizeof *g_alias);
    }
#endif
    m32_libc_init();
    for (const m32_mod *const *mp = m32_modules; *mp; mp++) {
        const m32_mod *m = *mp;
        for (uint64_t i = 0; i < m->nstubs; i++) {
            uint32_t t = is_data(m->stubs[i].name) ? 0 : native_addr(m->stubs[i].name);
#ifdef __aarch64__
            if (t) { g_alias[g_nalias].at = (uint32_t)m->stubs[i].addr; g_alias[g_nalias].to = t; g_nalias++; }
            continue;
#endif
            *m->stubs[i].slot = t && t < 0xa0000000u ? m32_code(t) : t;   /* a function of another image: its new code */
        }
        for (uint64_t i = 0; i < m->nslots; i++) {
            const char *n = m->slots[i].name; uint32_t v;
            if (n[0] == '+') {        /* symbol + addend already in the word: a vtable of the C++ runtime, a function */
                n++;
                if (!strncmp(n, "__ZTV", 5) || !strncmp(n, "__ZTI", 5)) v = m32_data(n, 256);   /* the C++ runtime's own type objects */
                else if (have_native(n)) v = native_addr(n);
                else if (!(v = m32_objc_data(n))) v = m32_data(n, 64);
                *(uint32_t *)P(m->slots[i].addr) += v;
                continue;
            }
            if (!strcmp(n, "_NSApp")) v = m32_objc_data(n);
            else if (is_data(n)) v = m32_data(n, 16);
            /* the C++ runtime's type objects and personality routine: blocks of their own, as for the '+' form above
               (read through dlsym they were the 64-bit runtime's data, taken for Objective-C objects: a trap) */
            else if (!strncmp(n, "__ZTI", 5) || !strncmp(n, "__ZTV", 5) || !strncmp(n, "__ZTS", 5) || strstr(n, "_personality_")) v = m32_data(n, 256);
            else if (!have_native(n) && (v = m32_objc_data(n))) ;     /* a framework constant: a variable holding its value */
            else v = native_addr(n);
            *(uint32_t *)P(m->slots[i].addr) = v;
        }
    }
#ifdef __aarch64__
    qsort(g_alias, g_nalias, sizeof *g_alias, alias_cmp);
#endif
    if (m32_main_kind) m32_objc_init();       /* (kind 2, a plug-in, may carry Objective-C too); an SDL program's own Objective-C stub is not used */
    run_initializers();                       /* after Objective-C, as dyld orders them */
    if (g_nmissing && getenv("M32_TRACE")) for (uint32_t i = 0; i < g_nmissing; i++) fprintf(stderr, "m32: not implemented: %s\n", g_missing[i]);
    /* the program's files are in "data" next to the app; it starts there */
    char p[4096], real[4096]; uint32_t n = sizeof p;
    if (!getenv("M32_ROOT") && !_NSGetExecutablePath(p, &n) && realpath(p, real)) {
        char *a = strstr(real, ".app/Contents/MacOS/");
        /* an installed app names the folder that holds its files in Contents/Resources/daisy-root */
        char rf[4200], line[4096] = ""; FILE *rfp = 0;
        if (a) { snprintf(rf, sizeof rf, "%.*s.app/Contents/Resources/daisy-root", (int)(a - real), real); rfp = fopen(rf, "r"); }
        if (rfp) { if (!fgets(line, sizeof line - 8, rfp)) line[0] = 0; fclose(rfp); line[strcspn(line, "\n")] = 0; }
        if (line[0]) { strcat(line, "/data"); chdir(line); }
        else if (a) { *a = 0; char *s = strrchr(real, '/'); if (s) { strcpy(s, "/data"); chdir(real); } }
    } else if (getenv("M32_ROOT")) chdir(getenv("M32_ROOT"));
    /* its main(argc, argv): argv is an array of 32-bit pointers in low memory */
    uint32_t *av = lo_alloc(4 * (argc + 1), 1);
    for (int i = 0; i < argc; i++) av[i] = A32(lo_strdup(argv[i]));
    uint32_t args[2] = {(uint32_t)argc, A32(av)};
    if (m32_main_kind == 2) { extern int m32_plugin_host(void); fflush(0); int rc = m32_plugin_host(); fflush(0); return rc; }   /* a plug-in */
    if (!m32_main) m32_fatal("the program's main function was not found");
    uint64_t r = m32_call(m32_main, args, 2);
    fflush(0); return (int)r;
}
