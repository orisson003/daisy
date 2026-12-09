/* The 64-bit window, menu, control, and drawing code (user32.m, font.m and what they include) built into the 32-bit
   runtime. w64.h includes this instead of its own registration macros when DAISY_W32 is defined.
   - Each W64() function keeps its ms_abi body. Its 32-bit entry point (w32_invoke, in runtime/w32glue.m) widens
     the program's 32-bit stack arguments by the parameter types written in the macro, and converts the Windows
     structures listed in w32glue.m's table between their 32-bit and 64-bit layouts.
   - Every object handed to the program (windows, DCs, GDI objects, menus, image lists) comes from the heap below
     4 GB, so a handle is the object's address in both widths.
   - The program's window procedures and callbacks are 32-bit code: every call into one goes through WCALL / GCALL,
     which run it through pe2_callback and convert the message's structure on the way. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#ifdef A64_GEN
#define WINAPI64 __a64__                         /* tools/a64thunks.py --invokers looks for the definitions this marks */
#else
#define WINAPI64 __attribute__((ms_abi))
#endif
#define DAISY_W32_TID 0x24                       /* thread id in the 32-bit TEB (0x48 in the 64-bit one) */
typedef struct { uint64_t base, size, entry, slot; char name[]; } w64_mod;
typedef struct w32_reg { const char *dll, *name; uint64_t (*fn)(uint32_t *a); uint32_t argbytes, ordinal, flags; } w32_reg;
typedef struct w32_desc { const char *dll, *name; void *fn; const char *sig, *ret; w32_reg *reg; int nargs; uint32_t sx; const struct w32_conv *conv; } w32_desc;
uint64_t w32_invoke(w32_desc *d, uint32_t *a);
#define W32_WEAK 2                               /* a hand-written 32-bit entry of the same name wins */
#define W32_ENTRY(dll, regdll, nm, sigstr, retstr, fnp, tag)                                                     \
    static w32_desc d_##regdll##_##nm##tag = {#regdll ".dll", #nm, (void *)(fnp), sigstr, retstr, 0, -1, 0, 0};    \
    static uint64_t n_##regdll##_##nm##tag(uint32_t *a) { return w32_invoke(&d_##regdll##_##nm##tag, a); }        \
    __attribute__((used, section("__DATA,pe2nat"))) static w32_reg r_##regdll##_##nm##tag =                       \
        {#regdll ".dll", #nm, n_##regdll##_##nm##tag, 0, 0, W32_WEAK};                                             \
    __attribute__((used, section("__DATA,w32desc"))) static w32_desc *const dp_##regdll##_##nm##tag[2] =           \
        {&d_##regdll##_##nm##tag, (w32_desc *)&r_##regdll##_##nm##tag};
/* an entry exported by ordinal only */
#define W32_ORD(dll, n, fnp, sigstr)                                                                              \
    static w32_desc d_ord_##dll##_##fnp = {#dll ".dll", "#" #n, (void *)(fnp), sigstr, "", 0, -1, 0, 0};             \
    static uint64_t n_ord_##dll##_##fnp(uint32_t *a) { return w32_invoke(&d_ord_##dll##_##fnp, a); }               \
    __attribute__((used, section("__DATA,pe2nat"))) static w32_reg r_ord_##dll##_##fnp =                          \
        {#dll ".dll", "#" #n, n_ord_##dll##_##fnp, 0, n, W32_WEAK};                                                 \
    __attribute__((used, section("__DATA,w32desc"))) static w32_desc *const dp_ord_##dll##_##fnp[2] =              \
        {&d_ord_##dll##_##fnp, (w32_desc *)&r_ord_##dll##_##fnp};
/* a forward declaration in a shared source (user32.m) names the same linkage W64 gives the definition */
#define W64_LINK static
#define W64(dll, nm, ret, ...) static WINAPI64 ret w_##dll##_##nm(__VA_ARGS__);                                \
    W32_ENTRY(dll, dll, nm, #__VA_ARGS__, #ret, w_##dll##_##nm, )                                               \
    static WINAPI64 ret w_##dll##_##nm(__VA_ARGS__)
#define W64ALIAS(dll, dll2, nm) W32_ENTRY(dll, dll2, nm, 0, 0, w_##dll##_##nm, _alias)
/* a function registered by address: its argument count is given, and every argument is taken as unsigned */
#define W64ADDRN(dll, nm, sym, n) W32_ENTRY(dll, dll, nm, "#" #n, "", sym, _addr)
void w64_seh_init(void); void w64_seh_thread(void);
uint8_t *w64_teb(void);

/* calls into the program's own code */
int64_t w32_wcall(void *proc, void *h, uint32_t m, uint64_t wp, int64_t lp);            /* a window procedure */
uint64_t w32_gcall(void *fn, int n, const uint64_t *args);                                /* any other callback */
#define WCALL(p, h, m, wp, lp) w32_wcall((void *)(p), (void *)(h), (m), (wp), (lp))
#define W32_A(x) (uint64_t)(uintptr_t)(x)
#define W32_N(...) W32_N_(__VA_ARGS__, 6, 5, 4, 3, 2, 1)
#define W32_N_(a, b, c, d, e, f, n, ...) n
#define W32_M1(a) W32_A(a)
#define W32_M2(a, ...) W32_A(a), W32_M1(__VA_ARGS__)
#define W32_M3(a, ...) W32_A(a), W32_M2(__VA_ARGS__)
#define W32_M4(a, ...) W32_A(a), W32_M3(__VA_ARGS__)
#define W32_M5(a, ...) W32_A(a), W32_M4(__VA_ARGS__)
#define W32_M6(a, ...) W32_A(a), W32_M5(__VA_ARGS__)
#define W32_CAT(a, b) W32_CAT_(a, b)
#define W32_CAT_(a, b) a##b
#define GCALL(type, f, n, ...) ((type)w32_gcall((void *)(f), (n), (const uint64_t[]){W32_CAT(W32_M, W32_N(__VA_ARGS__))(__VA_ARGS__)}))
/* a copy below 4 GB of a buffer of ours that a callback reads (each thread has its own ring of these) */
void *w32_low(const void *p, size_t n);
uint64_t w32_px(uint32_t v);                                                              /* a stored 32-bit pointer, widened */
#define W32_LOW(p, n) w32_low((p), (n))
/* a window procedure of ours, as an address the program can call and store */
void *w32_proc(void *native);
#define W32_PROC(p) w32_proc((void *)(p))
