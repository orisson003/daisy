/* m64: a 64-bit Intel Mac program (x86_64 Mach-O) rewritten for Apple silicon (docs/MAC64.md).

   The program's code is lifted to C ahead of time (pe2mac/lift_a64.py through pe2mac/macho64.py) and linked into one
   arm64 executable with this runtime. Its image (every segment, as the file has it, its pointers already final) is
   mapped at the program's own addresses, readable and writable but never executable. Addresses stay the program's
   everywhere: return addresses, function pointers, method implementations.

   The program calls the Mac's own libraries, which are arm64 code with Apple's arm64 calling convention; the program
   uses the SysV x86-64 one. Every call across is converted from the callee's type:
     - a C function the program imports: its prototype, read from the SDK at build time (tools/m64sigs.py) as one
       Objective-C type encoding per argument;
     - a message (objc_msgSend and its kin): the method's own type encoding, asked of the runtime per class and
       selector;
     - a variadic one (printf, NSLog, stringWithFormat:): its format string says what each further argument is.
   Calls the other way (the Mac calling the program: a method of the program's own classes, a callback, a block) go
   through an entry that converts back: typed for methods (libffi closures, as the 32-bit Mac layer does), and for
   anything else the fact that both conventions number integer and floating-point arguments separately, which makes
   the scalar case exact without knowing the type. A call from the Mac straight to a program address (the program's
   pages are not executable) faults, and the fault handler turns it into such an entry. */
#pragma once
#define GUEST64 1
#include "x86cpu.h"
#include <stdint.h>
#include <stddef.h>

/* one pointer the loader writes: a symbol of the Mac's libraries, at an address in the image */
/* M64_CXX: from libc++, bound to libdaisycxx.dylib (tools/cxx_kit.py: libc++ with x86-64's layouts);
   M64_SRET: a function returning in memory, whose x86-64 caller passes the result's address in rdi (arm64: x8) */
enum { M64_WEAK = 1, M64_CODE = 2, M64_CXX = 4, M64_SRET = 8 };
#define M64_SIG_SRET (-2)   /* m64_native_add's sig for an untyped call returning in memory */
typedef struct { uint64_t addr; const char *sym; int64_t addend; uint32_t flags; int32_t sig; } m64_bind;
/* a C function's type as the SDK declares it: enc[0] the result, enc[1..n-1] the arguments (Objective-C type
   encodings); variadic: arguments past n-1 are the "..."; fmt: the index of its format argument (-1: none), fmtkind
   1 printf-like (a C string), 2 NSString-like (%@), 3 scanf-like (every further argument a pointer), 4 a va_list
   follows the format (vprintf-like), 5 the same for an NSString format */
typedef struct { const char *name; const char *const *enc; uint16_t n, variadic; int16_t fmt, fmtkind;
                 const char *const *const *cb; } m64_sig;   /* cb[k]: argument k's function-pointer type (its encodings,
                                                                result first, 0-ended), or 0 */
/* how to step over one of the program's frames from a call site (pe2mac/macho64.py unwind_rules): the CFA is
   rsp-after-the-call (or rbp, cfa_rbp) + cfa_off; rbx rbp r12 r13 r14 r15 were saved at CFA + saved[k] (0x7fff: not
   saved); the function's start and its LSDA (0: none) */
typedef struct { uint64_t ra, start, lsda; int32_t cfa_off; uint8_t cfa_rbp; int16_t saved[6]; } m64_urule;
typedef struct { const char *name; uint64_t addr; } m64_export;
/* one x86-64 image: the program, or a library or plug-in of its own (tools/build_m64.py) */
typedef struct {
    const char *name, *path;             /* the file's name, and its path from the program's folder (dlopen matches it) */
    uint64_t base, size;                 /* the image's span: every segment, contiguous */
    uint64_t main_fn;                    /* LC_MAIN: main(argc, argv, envp, apple); the program only */
    const m64_bind *binds; uint32_t nbind;
    const uint64_t *inits; uint32_t ninit;           /* static initializers, in order */
    /* Objective-C metadata (address, count of pointers) */
    uint64_t classlist, nclass, nlclslist, nnlcls, catlist, ncat, nlcatlist, nnlcat, selrefs, nselref, protolist, nproto,
             protorefs, nprotoref;
    /* thread-local variables: their descriptors (3 pointers each) and the template (initialized bytes then zeros) */
    uint64_t tlv, ntlv, tlv_init, tlv_init_size, tlv_size;
    const a64_mod64 *code;
    const m64_export *exports; uint32_t nexport;     /* what it exports (dlsym), names without the underscore */
    uint32_t dynamic;                    /* loaded only when the program dlopens it (a plug-in) */
    uint32_t index;
    const uint32_t *deps; uint32_t ndep; /* the images of the program's it links (their indexes) */
    /* virtual functions of the image's that override one of libdaisycxx's classes which the library calls with
       Apple's convention (a class returned through memory, a long double): each vtable slot gets a typed entry */
    const struct m64_vslot *vslots; uint32_t nvslot;
} m64_image;
typedef struct m64_vslot { uint64_t slot; const char *types; } m64_vslot;
/* the whole program: its images (the program first, then the rest with each after those it depends on), the
   prototypes of the Mac functions they import, and the unwind rules of all their call sites (sorted) */
typedef struct {
    const m64_image *const *images; uint32_t nimage;
    const m64_sig *sigs; uint32_t nsig;
    const m64_urule *urules; uint32_t nurule;
} m64_program;
extern const m64_program m64_prog;
const m64_image *m64_image_of(uint64_t a);   /* the image holding an address, or 0 */

/* ---------------------------------------------------------------- m64glue.c */
cpu_t *m64_cpu(void);
/* a call into the program: integer arguments (rdi..r9, then the stack), floating-point ones (xmm0..7), extra stack
   words after the register arguments; rax back, xmm0/xmm1 and rdx in *x0, *x1, *rdx when given */
uint64_t m64_call(uint64_t fn, int ni, const uint64_t *ia, int nf, const uint64_t *fa, int ns, const uint64_t *sa,
                  uint64_t *x0, uint64_t *x1, uint64_t *rdx);
int m64_in_image(uint64_t a);
void m64_die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
/* a host function the program may call by its address: run by the adapter for its signature (sig < 0: untyped) */
void m64_native_add(uint64_t host_fn, int32_t sig);
void m64_native_typed(uint64_t host_fn, int32_t sig);
const char *m64_vec_types(const char *sel, const char *types);   /* a method's types, from the SDK's headers when a SIMD vector left the runtime's unreadable */   /* the same, unless already known (dlsym's results) */
/* a function of ours the program calls with its own registers (setjmp, the message senders) */
typedef void (*m64_raw)(cpu_t *c, uint64_t fn);
void m64_raw_add(uint64_t host_fn, m64_raw f);
uint64_t m64_raw_name(const char *name, m64_raw f);   /* by the imported name (see m64glue.c) */
uint64_t m64_raw_name_only(const char *name, m64_raw f);   /* the same, not for the Mac function of that name */
uint64_t m64_raw_key(const char *name);
void m64_jmp_init(void);
/* a host-callable entry for a program function, for an untyped callback (one of a fixed pool) */
uint64_t m64_callback(uint64_t guest_fn);
uint64_t m64_guest_of(uint64_t maybe_callback);   /* a pool entry's program function, or the value itself */
void m64_fault_init(void);
extern int m64_trace;
void m64_resume(cpu_t *c) __attribute__((noreturn));   /* run on at c's state, on the level holding its stack */
uint64_t m64_end_marker(void);                          /* the return address of a call from here into the program */
void m64_sig_init(void);                                /* signal() and sigaction() for the program's handlers */

/* ---------------------------------------------------------------- m64exc.mm */
int m64_guard(void (*f)(cpu_t *, uint64_t), cpu_t *c, uint64_t a);   /* 1: f threw (the exception is kept) */
void m64_throw(cpu_t *c) __attribute__((noreturn));                    /* carry it through the program's frames */
void m64_exc_init(void);

/* ---------------------------------------------------------------- m64abi.c */
typedef struct m64_t m64_t;
/* a parsed type encoding (one value) */
struct m64_t {
    char k;                 /* i u (integers, signed/unsigned), f d (float, double), L (long double), p (pointer, id,
                               SEL, Class, char *), c (function pointer: a callback), b (block), S (struct/union/array
                               by value), v (void) */
    int size, align;
    int nleaf; struct { int off; char k; int size; } leaf[32];   /* S: its scalar members, flattened */
    int unaligned;          /* S: a member off its natural alignment (SysV: in memory) */
    int ind;                /* "!" before a structure: a C++ class returned through memory whatever its size (not
                               trivially copyable: SysV rdi, arm64 x8), built in the caller's buffer itself */
    int pld;                /* "^D": a pointer to a long double (x86-64: 80-bit in 16 bytes; arm64: a double) */
    int bad;                /* a type the encoding does not carry: a SIMD vector (clang's @encode is empty for one;
                               tools/m64sigs.py writes "x"), or an encoding cut short; a call with one stops by name */
};
const char *m64_parse(const char *p, m64_t *t);       /* one type from an encoding; returns the rest */
const char *m64_skip(const char *p);
/* a call from the program to a host function of the given encodings (one per value, result first), the registers
   and stack in c; nvar: the encodings of the variadic arguments that follow (from the format), or 0 */
void m64_call_host(cpu_t *c, void *fn, const char *const *enc, int n, int variadic, int fmt, int fmtkind, const char *const *const *cb);
/* a message: encodings from a method's type encoding string (result, self, _cmd, ...); fmt: the argument (from self)
   holding a format string (-1: none), fmtkind as for m64_sig; nilterm: objects follow up to and with a nil */
void m64_send_types(cpu_t *c, void *fn, const char *types, int fmt, int fmtkind, int nilterm);
/* an untyped call: six integer, eight floating-point, two stack words in registers and eight more on the stack */
void m64_call_generic(cpu_t *c, void *fn);
void m64_call_generic_sret(cpu_t *c, void *fn);   /* the same for a function returning in memory */
/* the entry for a host call into the program of the given method encoding (libffi closure); its host address */
void *m64_typed_entry(uint64_t guest_fn, const char *types);
uint64_t m64_typed_guest(uint64_t host_entry);   /* the program function behind a typed entry, or 0 */

/* ---------------------------------------------------------------- m64objc.m */
void m64_objc_load(const m64_image *I);   /* one image's classes, categories, +load */
void m64_load_order(const uint64_t *cls, int n, int *order);   /* +load's order: superclasses first */
void m64_objc_bundles(void);              /* NSBundle loads the program's own plug-ins (m64load.c) */
void m64_test_start(void);              /* M64_TEST: DAISY's own tests drive the app from inside (m64test.m) */
int m64_avx(void);                       /* AVX offered (every image lifted its VEX code) */
void m64_cpu_init(void);
void m64_jit_init(void);
extern int m64_library;                  /* inside a library another program loads (--library) */                 /* executable memory the program asks for: refused (m64glue.c) */                 /* sysctl hw.optional.* and compiler-rt's __cpu_model answered as a64_cpuid */
extern uint32_t m64_cpu_model[4], m64_cpu_features2[3];
int m64_find_path(const char *path);     /* an image of the program's by its path: its index, or -1 */
int m64_load_path(const char *path);     /* the same, and loaded (with the images it links) */
uint64_t m64_first_class(int k);         /* image k's first Objective-C class, or 0 */
void m64_posix_init(void);   /* m64posix.c: 32-bit-inode stat, readdir, statfs for programs built for 10.5 */
void m64_objc_init(void);   /* the message senders, before anything runs */
