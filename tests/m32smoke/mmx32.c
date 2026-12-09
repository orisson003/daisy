/* mmx32: MMX in a 32-bit Windows program (tests/m32smoke/run.sh). Known values, computed by hand: each line is
   "ok <what>" or "FAIL <what>". */
#include <mmintrin.h>
typedef unsigned long long u64;
int printf(const char *, ...);
__declspec(dllimport) void __stdcall ExitProcess(unsigned);
static int fails;
static void check(u64 got, u64 want, const char *what) { int ok = got == want; printf("%s %s %08x%08x\n", ok ? "ok" : "FAIL", what, (unsigned)(got >> 32), (unsigned)got); fails += !ok; }
static u64 q(__m64 v) { return (u64)_mm_cvtm64_si64(v); }
void mainCRTStartup(void) {
    volatile u64 A = 0x7F01FF0010203040ull, B = 0x0101010101010101ull, C = 0x0807060504030201ull, D = 0x1817161514131211ull;
    volatile u64 E = 0x0004000300020001ull, F = 0x0008000700060005ull;
    check(q(_mm_add_pi8(_mm_cvtsi64_m64(A), _mm_cvtsi64_m64(B))), 0x8002000111213141ull, "paddb wraps");
    check(q(_mm_adds_pi8(_mm_cvtsi64_m64(A), _mm_cvtsi64_m64(B))), 0x7F02000111213141ull, "paddsb saturates");
    check(q(_mm_unpacklo_pi8(_mm_cvtsi64_m64(C), _mm_cvtsi64_m64(D))), 0x1404130312021101ull, "punpcklbw interleaves");
    check(q(_mm_madd_pi16(_mm_cvtsi64_m64(E), _mm_cvtsi64_m64(F))), 0x0000003500000011ull, "pmaddwd multiplies and adds pairs");
    _mm_empty();
    printf("mmx32: %d failed\n", fails);
    ExitProcess(fails != 0);
}
