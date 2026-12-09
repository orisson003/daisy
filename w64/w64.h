/* 64-bit runtime: loads modules that pe64.py placed at fixed addresses. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#ifdef __OBJC__
#include <TargetConditionals.h>
#include <CoreGraphics/CoreGraphics.h>
#if TARGET_OS_IOS
#import <UIKit/UIKit.h>
static inline CGSize w64_screen(void) { return UIScreen.mainScreen.bounds.size; }
#else
/* the primary screen's size in points. [NSScreen mainScreen] is main-thread only and is nil while the app is still
   launching, which gave Windows programs a 0 x 0 screen on their own thread (ScummVM failed 1 start in 3).
   CoreGraphics answers from any thread. */
static inline CGSize w64_screen(void) { return CGDisplayBounds(CGMainDisplayID()).size; }
#endif
#endif
#ifdef DAISY_W32
#include "w32.h"
#else
/* W64_LIFTED: the program's own code runs as lifted arm64 (a cpu_t holds its registers). Not for a .NET program,
   whose code is compiled for the Mac directly. */
#if defined(__aarch64__) && !defined(DAISY_MANAGED)
#define W64_LIFTED 1
#else
#define W64_LIFTED 0
#endif
#if defined(DAISY_MANAGED)
/* a .NET program compiled ahead of time (tools/daisynet.py): its imports call these functions directly with the Mac's
   own convention, so they carry no Windows convention and are global (the link names each one after its Windows
   import). Its callbacks (window procedures, enumerators) are compiled code with the Mac convention too. */
#define WINAPI64
/* weak: a function two sources define (a fuller one added later beside an early one) is taken from the first source
   in link order, the same one the section lookup (find_native) answers with in a game's build */
#define W64_LINK __attribute__((weak))
#include <stdarg.h>                              /* the C runtime's variadic functions take the Mac's own va_list */
#define __builtin_ms_va_list va_list
#define __builtin_ms_va_start(a, last) va_start(a, last)
#define __builtin_ms_va_end(a) va_end(a)
#define __builtin_ms_va_copy(d, s) va_copy(d, s)
#define __builtin_ms_va_arg(a, T) va_arg(a, T)
#elif defined(__aarch64__)
#include "a64.h"                                 /* lifted code: WINAPI64, WCALL and GCALL for arm64 */
#define W64_LINK static
#else
#define WINAPI64 __attribute__((ms_abi))
#define W64_LINK static
#endif
typedef struct { uint64_t base, size, entry, slot; char name[]; } w64_mod;
typedef struct { const char *dll, *name; void *fn; } w64_native;
#define W64(dll, nm, ret, ...) W64_LINK WINAPI64 ret w_##dll##_##nm(__VA_ARGS__); \
    __attribute__((used, section("__DATA,w64nat"))) static const w64_native r_##dll##_##nm = {#dll ".dll", #nm, (void *)w_##dll##_##nm}; \
    W64_LINK WINAPI64 ret w_##dll##_##nm(__VA_ARGS__)
#define W64ADDR(dll, nm, sym) __attribute__((used, section("__DATA,w64nat"))) static const w64_native r_##dll##_##nm = {#dll ".dll", #nm, (void *)(sym)};
#define W64ALIAS(dll, dll2, nm) __attribute__((used, section("__DATA,w64nat"))) static const w64_native r_##dll2##_##nm = {#dll2 ".dll", #nm, (void *)w_##dll##_##nm};
void w64_seh_init(void); void w64_seh_thread(void); int w64_run(const w64_mod *m, int argc, char **argv);
#define W64ADDRN(dll, nm, sym, n) W64ADDR(dll, nm, sym)
#ifdef DAISY_MANAGED
/* a function registered by table entry (W64ADDR, W64ALIAS) also gets a global pointer, p_<dll>_<name>: a .NET program
   binds its imports at link time (daisynet) and jumps through it */
#undef W64ADDR
#undef W64ALIAS
#define W64ADDR(dll, nm, sym) __attribute__((used, section("__DATA,w64nat"))) static const w64_native r_##dll##_##nm = {#dll ".dll", #nm, (void *)(sym)}; \
    __attribute__((weak, used)) void *const p_##dll##_##nm = (void *)(sym);
#define W64ALIAS(dll, dll2, nm) __attribute__((used, section("__DATA,w64nat"))) static const w64_native r_##dll2##_##nm = {#dll2 ".dll", #nm, (void *)w_##dll##_##nm}; \
    __attribute__((weak, used)) void *const p_##dll2##_##nm = (void *)w_##dll##_##nm;
#endif
/* calls into the program's own code; the 32-bit build (w32.h) and arm64 (a64.h) route these through the runtime */
#if !defined(__aarch64__) || defined(DAISY_MANAGED)
#define WCALL(p, h, m, wp, lp) ((wndproc)(p))((void *)(h), (m), (wp), (lp))
#define GCALL(type, f, n, ...) (f)(__VA_ARGS__)
#define A64_FN(p) (p)                            /* the program's code is callable as it is */
#endif
#define W32_PROC(p) (p)
#define W32_LOW(p, n) (p)
#define DAISY_W32_TID 0x48                       /* thread id in the 64-bit TEB */
#endif
/* a C function whose Windows name is the same as the macOS one */
void  w64_init(void);                       /* once, main thread */
void  w64_thread_attach(void);              /* each thread, before it runs Windows code */
int   w64_load(const w64_mod *m);           /* bind imports, TLS, DllMain; 0 on success */
void  w64_prepare(const w64_mod *m, int argc, char **argv);   /* the program's module and arguments, before loading */
void *w64_export(const w64_mod *m, const char *name);
const char *w64_tmpdir(void);              /* this user's own temporary folder, ends in '/' */
uint8_t *w64_teb(void);
