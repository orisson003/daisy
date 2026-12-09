/* The unpacked original for DAISY's static unpackers (pe2mac/unpack/): a small Windows console program with what a
   packer must give back - code, read-only data, initialised and zero data, a table of function pointers (base
   relocations), imports from kernel32 by name, and an entry point. Built for 32-bit and 64-bit PE (build.sh, clang-cl
   and lld-link with an import library made from kernel32.def: no Windows SDK). It prints one line and exits 7; the
   unpack tests compare a packed copy, unpacked, with this file's sections, imports, relocations and entry point. */
typedef unsigned long DWORD;
typedef int BOOL;
typedef void *HANDLE;
__declspec(dllimport) HANDLE __stdcall GetStdHandle(DWORD);
__declspec(dllimport) BOOL __stdcall WriteFile(HANDLE, const void *, DWORD, DWORD *, void *);
__declspec(dllimport) void __stdcall ExitProcess(unsigned);
__declspec(dllimport) DWORD __stdcall GetTickCount(void);

static const char msg[] = "daisy packer target: ";
static char buf[64];
static unsigned zeros[256];                                  /* .bss */
static unsigned add(unsigned a, unsigned b) { return a + b; }
static unsigned mul(unsigned a, unsigned b) { return a * b; }
static unsigned xor_(unsigned a, unsigned b) { return a ^ b; }
unsigned (*volatile ops[3])(unsigned, unsigned) = {add, mul, xor_};    /* absolute pointers in .data: relocations */

static unsigned put(char *o, unsigned v) {
    char t[12]; int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    for (int k = 0; k < n; k++) o[k] = t[n - 1 - k];
    return (unsigned)n;
}

void __stdcall start(void) {
    unsigned v = 1;
    for (int k = 0; k < 30; k++) v = ops[k % 3](v, (unsigned)k + 3) + zeros[k];
    unsigned n = 0;
    for (const char *p = msg; *p; p++) buf[n++] = *p;
    n += put(buf + n, v); buf[n++] = '\r'; buf[n++] = '\n';
    DWORD w = 0;
    (void)GetTickCount();
    WriteFile(GetStdHandle((DWORD)-11), buf, n, &w, 0);
    ExitProcess(7);
}
