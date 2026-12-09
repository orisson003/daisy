/* tests/linux/mmxlayout.c: the operand layouts Lifter32.mmx (tools/elf2mac.py) uses to run an MMX instruction as its
   128-bit SSE twin, checked against the processor's own MMX instruction. x86 only (an Intel Mac, or Rosetta):
     clang -arch x86_64 -mssse3 -O1 tests/linux/mmxlayout.c -o mmxlayout && ./mmxlayout
   For each instruction, random 64-bit operands: the MMX result, and the SSE instruction on the layout the lifter
   builds (dst in q[0]; pack/phadd/phsub: src in dst's q[1]; palignr: src:dst as the source, zero destination; pshufb:
   indices & 0x87; pextrw/pinsrw: word & 3). Prints PASS or the first difference. */
#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint64_t rs = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }
static __m64 m(uint64_t v) { return _mm_cvtsi64_m64((long long)v); }
static uint64_t u(__m64 v) { return (uint64_t)_mm_cvtm64_si64(v); }
static __m128i x(uint64_t lo, uint64_t hi) { return _mm_set_epi64x((long long)hi, (long long)lo); }
static uint64_t lo(__m128i v) { return (uint64_t)_mm_cvtsi128_si64(v); }
static int bad;
static void chk(const char *n, uint64_t want, uint64_t got, uint64_t d, uint64_t s) {
    if (want != got && !bad++) printf("FAIL %s: d %016llx s %016llx: mmx %016llx, lifted layout %016llx\n", n,
                                      (unsigned long long)d, (unsigned long long)s, (unsigned long long)want, (unsigned long long)got);
}
int main(void) {
    for (int t = 0; t < 20000; t++) {
        uint64_t d = rnd(), s = rnd();
        chk("phaddw", u(_mm_hadd_pi16(m(d), m(s))), lo(_mm_hadd_epi16(x(d, s), x(d, s))), d, s);
        chk("phaddd", u(_mm_hadd_pi32(m(d), m(s))), lo(_mm_hadd_epi32(x(d, s), x(d, s))), d, s);
        chk("phaddsw", u(_mm_hadds_pi16(m(d), m(s))), lo(_mm_hadds_epi16(x(d, s), x(d, s))), d, s);
        chk("phsubw", u(_mm_hsub_pi16(m(d), m(s))), lo(_mm_hsub_epi16(x(d, s), x(d, s))), d, s);
        chk("phsubd", u(_mm_hsub_pi32(m(d), m(s))), lo(_mm_hsub_epi32(x(d, s), x(d, s))), d, s);
        chk("phsubsw", u(_mm_hsubs_pi16(m(d), m(s))), lo(_mm_hsubs_epi16(x(d, s), x(d, s))), d, s);
        chk("packsswb", u(_mm_packs_pi16(m(d), m(s))), lo(_mm_packs_epi16(x(d, s), x(d, s))), d, s);
#define ALIGN(n) chk("palignr " #n, u(_mm_alignr_pi8(m(d), m(s), n)), lo(_mm_alignr_epi8(x(0, 0), x(s, d), n)), d, s);
        ALIGN(0) ALIGN(1) ALIGN(3) ALIGN(7) ALIGN(8) ALIGN(9) ALIGN(15) ALIGN(16) ALIGN(20)
        chk("pshufb", u(_mm_shuffle_pi8(m(d), m(s))), lo(_mm_shuffle_epi8(x(d, 0), x(s & 0x8787878787878787ull, 0))), d, s);
#define EXT(n) chk("pextrw " #n, (uint64_t)(uint16_t)_mm_extract_pi16(m(d), n), (uint64_t)(uint16_t)_mm_extract_epi16(x(d, 0), (n) & 3), d, s);
        EXT(0) EXT(1) EXT(2) EXT(3)
    }
    /* the old layouts, which this test exists to catch: they must differ (the check sees the bug) */
    uint64_t d = 0x0102030405060708ull, s = 0x1112131415161718ull;
    int old = u(_mm_hadd_pi16(m(d), m(s))) != lo(_mm_hadd_epi16(x(d, 0), x(s, 0)))
           && u(_mm_alignr_pi8(m(d), m(s), 3)) != lo(_mm_alignr_epi8(x(d, 0), x(s, 0), 3))
           && u(_mm_shuffle_pi8(m(d), m(0x0f0e0d0c0b0a0908ull))) != lo(_mm_shuffle_epi8(x(d, 0), x(0x0f0e0d0c0b0a0908ull, 0)));
    if (!old) { printf("FAIL the old layouts were not caught (negative control)\n"); bad++; }
    _mm_empty();
    printf(bad ? "FAIL\n" : "PASS (old layouts differ: caught)\n");
    return bad != 0;
}
