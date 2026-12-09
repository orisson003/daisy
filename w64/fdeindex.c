// A sorted index of the program's unwind records, for the .NET runtime's exception unwinder (managed builds only).
//
// A compiled .NET program describes nearly every function with a DWARF unwind record (598,354 of 605,963 in Greenshot),
// and the compact table that points at them holds the record's offset in 24 bits. Past 16 MB of __eh_frame (Greenshot's
// is 29 MB) the pointer cannot be stored, and libunwind's CFI_Parser::findFDE then reads the whole section from the
// start, for every frame of every exception: one exception at start-up took seconds, and Greenshot took minutes to
// show its first window. The runtime's findFDE is a weak definition; this strong one replaces it at link time and
// answers from a table built once, by binary search. Each record is still read by the runtime's own decodeFDE.
#ifdef DAISY_MANAGED
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uintptr_t fdeStart, fdeLength, fdeInstructions, pcStart, pcEnd, lsda; } fde_info;   // libunwind FDE_Info
typedef struct { uintptr_t lo, hi, rec; } span;

// libunwind::CFI_Parser<LocalAddressSpace>::decodeFDE(as, fdeStart, FDE_Info *, CIE_Info *, bool useCIEInfo)
extern const char *decode_fde(void *as, uintptr_t fde, fde_info *fi, void *ci, int useci)
    __asm__("__ZN9libunwind10CFI_ParserINS_17LocalAddressSpaceEE9decodeFDEERS1_mPNS2_8FDE_InfoEPNS2_8CIE_InfoEb");

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static uintptr_t built;               // the __eh_frame the table was built for
static span *tab; static size_t ntab;

static int bylo(const void *a, const void *b)
{
    uintptr_t x = ((const span *)a)->lo, y = ((const span *)b)->lo;
    return x < y ? -1 : x > y;
}

static void build(void *as, uintptr_t start, size_t len)
{
    size_t cap = 1 << 16; span *t = malloc(cap * sizeof *t); size_t n = 0;
    uint64_t ci[64];                  // CIE_Info: scratch, larger than libunwind's
    for (uintptr_t p = start, end = start + len; p + 8 <= end;) {
        uint64_t l = *(uint32_t *)p; uintptr_t body = p + 4;
        if (l == 0) break;            // terminator
        if (l == 0xffffffff) { l = *(uint64_t *)(p + 4); body = p + 12; }
        uint32_t id = *(uint32_t *)body;
        if (id != 0) {                // an FDE (a CIE has id 0)
            fde_info fi;
            if (!decode_fde(as, p, &fi, ci, 0) && fi.pcEnd > fi.pcStart) {
                if (n == cap) { cap *= 2; t = realloc(t, cap * sizeof *t); }
                t[n++] = (span){fi.pcStart, fi.pcEnd, p};
            }
        }
        p = body + l;
    }
    qsort(t, n, sizeof *t, bylo);
    free(tab); tab = t; ntab = n; built = start;
}

// libunwind::CFI_Parser<LocalAddressSpace>::findFDE(as, pc, ehSectionStart, sectionLength, fdeHint, FDE_Info *, CIE_Info *)
__attribute__((visibility("hidden")))
int find_fde(void *as, uintptr_t pc, uintptr_t start, size_t len, uintptr_t hint, fde_info *fi, void *ci)
    __asm__("__ZN9libunwind10CFI_ParserINS_17LocalAddressSpaceEE7findFDEERS1_mmmmPNS2_8FDE_InfoEPNS2_8CIE_InfoE");
int find_fde(void *as, uintptr_t pc, uintptr_t start, size_t len, uintptr_t hint, fde_info *fi, void *ci)
{
    (void)hint;
    pthread_mutex_lock(&lk);
    if (built != start) build(as, start, len);   // one program image: built once
    span *t = tab; size_t n = ntab;
    pthread_mutex_unlock(&lk);
    size_t lo = 0, hi = n;
    while (lo < hi) { size_t m = (lo + hi) / 2; if (t[m].lo <= pc) lo = m + 1; else hi = m; }
    if (lo == 0 || pc >= t[lo - 1].hi) return 0;
    return decode_fde(as, t[lo - 1].rec, fi, ci, 0) == 0;
}
#endif
