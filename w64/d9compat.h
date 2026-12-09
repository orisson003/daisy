/* The 64-bit build of the Direct3D 9 and DirectSound code in runtime/ (the same source files the 32-bit runtime
   builds). pe2.h includes this instead of its 32-bit body when DAISY_W64 is defined.
   - a[] holds the method's arguments as 64-bit values. The typed entry points in d9thunks.m (generated from the
     Windows headers by tools/gen_d3d9_w64.py) zero-extend 32-bit arguments, so a[i] < n tests stay right.
   - Objects this code makes (COM objects, vtables) live below 4 GB, so the 32-bit handle fields that hold them
     stay exact. Everything the program owns (its buffers, structs, windows) is a full 64-bit pointer. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

typedef uint64_t gp;                         /* an argument, or an address the program can see */
#ifdef __aarch64__
/* arm64 macOS maps nothing below 4 GB: our objects live in a 4 GB-aligned window at d9_lobase instead, and a 32-bit
   field holds an object's low 32 bits. A program pointer is always above 4 GB there, so a value below 4 GB can only
   be one of our objects and P() puts it back into the window. */
extern uint64_t d9_lobase;
static inline uint64_t d9_p(uint64_t x) { return x && x < 0x100000000ull ? d9_lobase | x : x; }
#else
#define d9_p(x) ((uint64_t)(x))
#endif
#define P(x)   ((void *)(uintptr_t)d9_p((uint64_t)(x)))
#define A32(p) ((uint64_t)(uintptr_t)(p))
uint32_t d9_lo32(const void *p);             /* our own object's address; aborts if it is not below 4 GB */
#define LO32(p) d9_lo32(p)

typedef uint64_t (*pe2_fn)(const uint64_t *a);
typedef struct { const char *dll, *name; pe2_fn fn; } d9_body;
#define PE2_REG(dll, nm)                                                                                  \
    static uint64_t n_##dll##_##nm(const uint64_t *a);                                                    \
    __attribute__((used, section("__DATA,d9body"))) static const d9_body r9_##dll##_##nm =                \
        {#dll ".dll", #nm, n_##dll##_##nm};                                                               \
    static uint64_t n_##dll##_##nm(const uint64_t *a)
#define NATIVE(dll, nm, n) PE2_REG(dll, nm)
#define COM(iface, m, n)   PE2_REG(iface, m)
#define CDECL(dll, nm)     PE2_REG(dll, nm)

/* COM object layout (dword index): 64-bit vtable pointer first, then the count, the kind, the implementation */
#define CO_REF 2
#define CO_KIND 3
#define CO_RES 4
#define PUTOBJ(pp, v) (*(uint64_t *)P(pp) = d9_p((uint64_t)(v)))
#define PUTPTR(pp, v) (*(uint64_t *)P(pp) = d9_p((uint64_t)(v)))
static inline gp RDPTR(const void *p) { uint64_t v; memcpy(&v, p, 8); return v; }   /* a pointer field inside a program struct */

void    *lo_alloc(uint32_t size, int zero);       /* below 4 GB: objects and vtables only */
#define  SH_ALLOC(n) calloc(1, (n))               /* lock memory: anywhere */
gp       pages_alloc(uint32_t size);
void     pages_free(gp addr, uint32_t size);
char    *lo_strdup(const char *s);
uint32_t com_vtable(const char *iface, const char *const *methods, uint32_t n);
void    *com_new(uint32_t vtbl, uint32_t size);

/* the window the device draws into */
#ifdef __OBJC__
@class CAMetalLayer;
CAMetalLayer *pe2_window_layer(gp hwnd);
#endif
void pe2_window_size(gp hwnd, int *cw, int *ch);
void pe2_display_size(uint32_t *w, uint32_t *h);
void pe2_set_mode(gp hwnd, int w, int h);
void pe2_pump_events(void);
void pe2_autoclick_frame(uint64_t f);
static inline void set_last_error(uint32_t e) { (void)e; }
void d9_callback4(gp fn, gp a, gp b, gp c, gp d);   /* call a program function (Windows calling convention) */
#define NATIVE_ORD(dll, nm, o, n) PE2_REG(dll, nm)
