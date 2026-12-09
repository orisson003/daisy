/* Further Windows calls on the Mac: clipboard, BSTR strings, security tokens, small kernel32 pieces. A device the Mac build does not have answers "not present". */
#include "w64.h"
#include <TargetConditionals.h>
#if TARGET_OS_IOS
#import <Foundation/Foundation.h>
#else
#import <Cocoa/Cocoa.h>
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
void *w64_native_fn(const char *, const char *); int w64_wide(const uint16_t *, char *, int);
#ifdef DAISY_W32
static void err(uint32_t e) { *(uint32_t *)(w64_teb() + 0x34) = e; }   /* a 32-bit program's TEB keeps it at 0x34 */
#else
static void err(uint32_t e) { *(uint32_t *)(w64_teb() + 0x68) = e; }
#endif
#define K(n, r, ...) W64(KERNEL32, n, r, __VA_ARGS__)
#ifdef DAISY_W32
/* not for 32-bit programs: a stub declared without its parameters would pop none of a stdcall caller's arguments;
   the loader's own stub for a missing function knows each one's argument size (tools/apiargs.json.gz) */
#define NO(d, n, code, val)
#else
#define NO(d, n, code, val) W64(d, n, uint64_t, void) { err(code); return val; }
#endif
/* kernel32 */
typedef struct { int kind; pthread_t t; int done; uint32_t code; } thr;
K(GetExitCodeProcess, int, void *p, uint32_t *c) { *c = 259; return 1; }
K(GetProcessId, uint32_t, void *p) { return getpid(); }
K(IsDBCSLeadByte, int, uint8_t c) { return 0; }
K(IsThreadAFiber, int, void) { return 0; }
K(HeapCompact, uint64_t, void *h, uint32_t f) { return 1 << 20; }
K(DebugBreak, void, void) { fprintf(stderr, "w64: DebugBreak\n"); abort(); }
K(FreeConsole, int, void) { return 1; }
K(GetLargePageMinimum, uint64_t, void) { return 0; }
K(IsValidLocale, int, uint32_t l, uint32_t f) { return l == 0x409 || l == 0x400 || l == 0x7f; }
K(GetThreadLocale, uint32_t, void) { return 0x409; }
K(EnumSystemLocalesW, int, WINAPI64 int (*f)(const uint16_t *), uint32_t fl) { static const uint16_t l[] = {'0','0','0','0','0','4','0','9',0}; GCALL(int, f, 1, l); return 1; }   /* GCALL: a 32-bit program's procedure too */
K(DosDateTimeToFileTime, int, uint16_t d, uint16_t t, uint64_t *o) { struct tm m = {0}; m.tm_year = (d >> 9) + 80; m.tm_mon = ((d >> 5) & 15) - 1; m.tm_mday = d & 31; m.tm_hour = t >> 11; m.tm_min = (t >> 5) & 63; m.tm_sec = (t & 31) * 2; *o = ((uint64_t)timegm(&m) + 11644473600ull) * 10000000ull; return 1; }
K(GetDateFormatW, int, uint32_t l, uint32_t f, const uint16_t *st, const uint16_t *fm, uint16_t *o, int n) { char b[32]; time_t t = time(0); struct tm m; localtime_r(&t, &m); int y = m.tm_year + 1900, mo = m.tm_mon + 1, d = m.tm_mday; if (st) { y = st[0]; mo = st[1]; d = st[3]; } int k = snprintf(b, 32, "%d/%d/%d", mo, d, y) + 1; if (n) for (int i = 0; i < k && i < n; i++) o[i] = b[i]; return k; }
K(GetTimeFormatW, int, uint32_t l, uint32_t f, const uint16_t *st, const uint16_t *fm, uint16_t *o, int n) { char b[32]; time_t t = time(0); struct tm m; localtime_r(&t, &m); int h = m.tm_hour, mi = m.tm_min, s = m.tm_sec; if (st) { h = st[4]; mi = st[5]; s = st[6]; } int k = snprintf(b, 32, "%d:%02d:%02d %s", h % 12 ? h % 12 : 12, mi, s, h < 12 ? "AM" : "PM") + 1; if (n) for (int i = 0; i < k && i < n; i++) o[i] = b[i]; return k; }
K(GetLogicalDriveStringsW, uint32_t, uint32_t n, uint16_t *o) { static const uint16_t s[] = {'C', ':', '\\', 0, 0}; if (n >= 5) memcpy(o, s, 10); return n >= 5 ? 4 : 5; }
K(GetDriveTypeA, uint32_t, const char *n) { return 3; }
K(QueryDosDeviceW, uint32_t, void *a, void *b, uint32_t n) { err(2); return 0; }
K(MoveFileExA, int, const char *a, const char *b, uint32_t f) { uint16_t x[1024], y[1024]; int i; for (i = 0; a[i] && i < 1023; i++) x[i] = (uint8_t)a[i]; x[i] = 0; for (i = 0; b && b[i] && i < 1023; i++) y[i] = (uint8_t)b[i]; y[i] = 0; return ((WINAPI64 int (*)(void *, void *, uint32_t))w64_native_fn("KERNEL32.dll", "MoveFileExW"))(x, b ? y : 0, f); }
K(MoveFileWithProgressW, int, void *a, void *b, void *cb, void *d, uint32_t f) { return ((WINAPI64 int (*)(void *, void *, uint32_t))w64_native_fn("KERNEL32.dll", "MoveFileExW"))(a, b, f); }
K(CreateToolhelp32Snapshot, void *, uint32_t f, uint32_t p) { return calloc(1, 16); }
K(GetDynamicTimeZoneInformation, uint32_t, int32_t *o) { memset(o, 0, 432); o[0] = -(int32_t)([NSTimeZone localTimeZone].secondsFromGMT / 60); return 0; }
NO(KERNEL32, Module32First, 18, 0) NO(KERNEL32, Module32Next, 18, 0)
NO(KERNEL32, OpenEventW, 2, 0) NO(KERNEL32, OpenFileMappingW, 2, 0) NO(KERNEL32, FindFirstStreamW, 38, ~0ull) NO(KERNEL32, FindNextStreamW, 38, 0) NO(KERNEL32, GetOverlappedResult, 6, 0)
  NO(KERNEL32, CreateSymbolicLinkW, 1314, 0)  NO(KERNEL32, GetCommState, 6, 0) NO(KERNEL32, SetCommState, 6, 0)
/* security: the Mac decides; there are no Windows privileges to raise */
NO(advapi32, LookupPrivilegeValueW, 1313, 0) NO(advapi32, AdjustTokenPrivileges, 1300, 0) NO(advapi32, GetFileSecurityW, 5, 0) NO(advapi32, SetFileSecurityW, 5, 0) 
/* no devices of these kinds */
NO(winmm, midiOutOpen, 0, 2) NO(winmm, midiStreamOpen, 0, 2) NO(winmm, midiOutGetDevCapsA, 0, 2) NO(winmm, midiOutGetDevCapsW, 0, 2) NO(winmm, timeSetEvent, 0, 0) NO(winmm, timeKillEvent, 0, 97)
NO(winmm, midiOutClose, 0, 5) NO(winmm, midiOutReset, 0, 5) NO(winmm, midiOutShortMsg, 0, 5) NO(winmm, midiOutLongMsg, 0, 5) NO(winmm, midiOutPrepareHeader, 0, 5) NO(winmm, midiOutUnprepareHeader, 0, 5) NO(winmm, midiStreamClose, 0, 5) NO(winmm, midiStreamStop, 0, 5)
NO(imm32, ImmNotifyIME, 0, 0) NO(imm32, ImmSetCompositionWindow, 0, 0) NO(imm32, ImmSetCandidateWindow, 0, 0) NO(imm32, ImmGetCompositionStringW, 0, 0) NO(imm32, ImmSetCompositionStringW, 0, 0) NO(imm32, ImmGetCandidateListW, 0, 0) NO(imm32, ImmGetProperty, 0, 0)
NO(setupapi, SetupDiGetDeviceRegistryPropertyA, 13, 0) NO(setupapi, SetupDiGetDeviceInterfaceDetailA, 13, 0) NO(user32, GetRawInputDeviceInfoA, 0, 0xffffffff)
NO(dbghelp, StackWalk64, 0, 0) NO(dbghelp, SymFromAddr, 487, 0) NO(dbghelp, SymFunctionTableAccess64, 0, 0) NO(dbghelp, SymGetLineFromAddr64, 487, 0) NO(dbghelp, SymGetModuleBase64, 0, 0) NO(avrt, AvSetMmThreadCharacteristicsW, 1552, 0) NO(avrt, AvRevertMmThreadCharacteristics, 6, 0)
NO(shell32, DragFinish, 0, 0) NO(shell32, DragQueryFileW, 0, 0) NO(shell32, SHAddToRecentDocs, 0, 0)
/* palettes: a 32-bit screen has none */
W64(gdi32, CreatePalette, void *, const void *l) { return calloc(1, 4096); }   /* kind 0: a handle that draws nothing */
NO(gdi32, RealizePalette, 0, 0) NO(gdi32, SelectPalette, 0, 1) NO(gdi32, SetMapMode, 0, 1)
/* oleaut32 strings: byte length sits before the text */
static uint16_t *bs(const void *s, uint32_t n) { uint8_t *p = malloc(n + 8 + 6); if (!p) return 0; *(uint32_t *)(p + 4) = n; if (s) memcpy(p + 8, s, n); else memset(p + 8, 0, n); memset(p + 8 + n, 0, 6); return (uint16_t *)(p + 8); }
static uint32_t wl(const uint16_t *s) { uint32_t n = 0; while (s[n]) n++; return n; }
static void bfree(void *b) { if (b) free((uint8_t *)b - 8); }
static uint32_t blen(void *b) { return b ? ((uint32_t *)b)[-1] : 0; }
W64(oleaut32, SysAllocString, void *, const uint16_t *s) { return s ? bs(s, wl(s) * 2) : 0; }
W64(oleaut32, SysAllocStringLen, void *, const uint16_t *s, uint32_t n) { return bs(s, n * 2); }
W64(oleaut32, SysFreeString, void, void *b) { bfree(b); }
W64(oleaut32, SysStringLen, uint32_t, void *b) { return blen(b) / 2; }
W64(oleaut32, SysStringByteLen, uint32_t, void *b) { return blen(b); }
W64(oleaut32, SysAllocStringByteLen, void *, const void *s, uint32_t n) { return bs(s, n); }
W64(oleaut32, VariantClear, uint32_t, uint16_t *v) { if (v[0] == 8) bfree(*(void **)(v + 4)); memset(v, 0, 24); return 0; }
W64(oleaut32, VariantCopy, uint32_t, uint16_t *d, const uint16_t *s) { if (d == s) return 0; if (d[0] == 8) bfree(*(void **)(d + 4)); memcpy(d, s, 24); if (s[0] == 8) { void *b = *(void **)(s + 4); *(void **)(d + 4) = b ? bs(b, blen(b)) : 0; } return 0; }
W64(user32, CharPrevExA, const char *, uint16_t cp, const char *s, const char *p, uint32_t f) { return p > s ? p - 1 : s; }
#ifndef DAISY_W32
/* ---- the rest of oleaut32 WinMerge imports (by ordinal): reallocating strings, SAFEARRAY, VariantChangeType and the
   date conversions. 64-bit layouts: VARIANT 24 bytes (vt, 3 reserved, data at 8); SAFEARRAY cDims, fFeatures,
   cbElements, cLocks, pvData at 16, bounds at 24 {cElements, lLbound} stored rightmost dimension first. */
W64(oleaut32, SysReAllocStringLen, int, uint16_t **pb, const uint16_t *s, uint32_t n) { uint16_t *b = bs(s, n * 2); if (!b) return 0; bfree(*pb); *pb = b; return 1; }
W64(oleaut32, SysReAllocString, int, uint16_t **pb, const uint16_t *s) { return w_oleaut32_SysReAllocStringLen(pb, s, s ? wl(s) : 0); }
static void unk_release(void *u) { if (u) { WINAPI64 uint32_t (*rel)(void *) = (*(void ***)u)[2]; GCALL(uint32_t, rel, 1, u); } }
static void unk_addref(void *u) { if (u) { WINAPI64 uint32_t (*ad)(void *) = (*(void ***)u)[1]; GCALL(uint32_t, ad, 1, u); } }
static uint32_t sa_esize(uint16_t vt) { switch (vt) { case 16: case 17: return 1; case 2: case 18: case 11: return 2; case 3: case 4: case 10: case 19: case 22: case 23: return 4; case 12: return 24; default: return 8; } }
static int sa_off(const uint8_t *sa, const int32_t *ix, uint64_t *off) {
    uint16_t nd = *(const uint16_t *)sa; uint64_t cell = 0, mul = 1;
    for (int d = 0; d < nd; d++) { const int32_t *b = (const int32_t *)(sa + 24 + 8 * (nd - 1 - d)); int64_t i = (int64_t)ix[d] - b[1]; if (i < 0 || i >= (uint32_t)b[0]) return 0; cell += (uint64_t)i * mul; mul *= (uint32_t)b[0]; }
    *off = cell * *(const uint32_t *)(sa + 4); return 1;
}
static uint64_t sa_count(const uint8_t *sa) { uint16_t nd = *(const uint16_t *)sa; uint64_t n = 1; for (int d = 0; d < nd; d++) n *= *(const uint32_t *)(sa + 24 + 8 * d); return n; }
static void sa_clear_cells(uint8_t *sa, uint64_t from, uint64_t to) {
    uint16_t f = *(uint16_t *)(sa + 2); uint8_t *p = *(uint8_t **)(sa + 16); uint32_t es = *(uint32_t *)(sa + 4); if (!p) return;
    for (uint64_t i = from; i < to; i++) { uint8_t *c = p + i * es; if (f & 0x100) bfree(*(void **)c); else if (f & 0x600) unk_release(*(void **)c); else if (f & 0x800) w_oleaut32_VariantClear((uint16_t *)c); }
}
W64(oleaut32, SafeArrayCreate, uint8_t *, uint16_t vt, uint32_t nd, const uint32_t *b) {
    if (!nd || !b) return 0; uint8_t *base = calloc(1, 16 + 24 + 8 * nd); if (!base) return 0; uint8_t *sa = base + 16; *(uint32_t *)(sa - 4) = vt;
    *(uint16_t *)sa = nd; *(uint16_t *)(sa + 2) = 0x80 | (vt == 8 ? 0x100 : vt == 13 ? 0x200 : vt == 9 ? 0x400 : vt == 12 ? 0x800 : 0); *(uint32_t *)(sa + 4) = sa_esize(vt);
    for (uint32_t d = 0; d < nd; d++) memcpy(sa + 24 + 8 * (nd - 1 - d), b + 2 * d, 8);
    uint64_t n = sa_count(sa); *(void **)(sa + 16) = calloc(n ? n : 1, sa_esize(vt)); return sa;
}
W64(oleaut32, SafeArrayDestroy, uint32_t, uint8_t *sa) { if (!sa) return 0; if (*(uint32_t *)(sa + 8)) return 0x8002000Du; sa_clear_cells(sa, 0, sa_count(sa)); free(*(void **)(sa + 16)); free(sa - 16); return 0; }
W64(oleaut32, SafeArrayGetDim, uint32_t, uint8_t *sa) { return sa ? *(uint16_t *)sa : 0; }
W64(oleaut32, SafeArrayGetElemsize, uint32_t, uint8_t *sa) { return sa ? *(uint32_t *)(sa + 4) : 0; }
W64(oleaut32, SafeArrayGetUBound, uint32_t, uint8_t *sa, uint32_t d, int32_t *o) { if (!sa || !o) return 0x80070057u; uint16_t nd = *(uint16_t *)sa; if (d < 1 || d > nd) return 0x8002000Bu; const int32_t *b = (const int32_t *)(sa + 24 + 8 * (nd - d)); *o = b[1] + b[0] - 1; return 0; }
W64(oleaut32, SafeArrayGetLBound, uint32_t, uint8_t *sa, uint32_t d, int32_t *o) { if (!sa || !o) return 0x80070057u; uint16_t nd = *(uint16_t *)sa; if (d < 1 || d > nd) return 0x8002000Bu; *o = ((const int32_t *)(sa + 24 + 8 * (nd - d)))[1]; return 0; }
W64(oleaut32, SafeArrayLock, uint32_t, uint8_t *sa) { if (!sa) return 0x80070057u; (*(uint32_t *)(sa + 8))++; return 0; }
W64(oleaut32, SafeArrayUnlock, uint32_t, uint8_t *sa) { if (!sa) return 0x80070057u; if (!*(uint32_t *)(sa + 8)) return 0x8000FFFFu; (*(uint32_t *)(sa + 8))--; return 0; }
W64(oleaut32, SafeArrayAccessData, uint32_t, uint8_t *sa, void **o) { if (!sa || !o) return 0x80070057u; (*(uint32_t *)(sa + 8))++; *o = *(void **)(sa + 16); return 0; }
W64(oleaut32, SafeArrayUnaccessData, uint32_t, uint8_t *sa) { return w_oleaut32_SafeArrayUnlock(sa); }
W64(oleaut32, SafeArrayPtrOfIndex, uint32_t, uint8_t *sa, const int32_t *ix, void **o) { uint64_t off; if (!sa || !ix || !o) return 0x80070057u; if (!sa_off(sa, ix, &off)) return 0x8002000Bu; *o = *(uint8_t **)(sa + 16) + off; return 0; }
W64(oleaut32, SafeArrayGetElement, uint32_t, uint8_t *sa, const int32_t *ix, void *o) {
    uint64_t off; if (!sa || !ix || !o) return 0x80070057u; if (!sa_off(sa, ix, &off)) return 0x8002000Bu; uint8_t *c = *(uint8_t **)(sa + 16) + off; uint16_t f = *(uint16_t *)(sa + 2);
    if (f & 0x100) { void *b = *(void **)c; *(void **)o = b ? bs(b, blen(b)) : 0; } else if (f & 0x800) { memset(o, 0, 24); return w_oleaut32_VariantCopy(o, (uint16_t *)c); }
    else { memcpy(o, c, *(uint32_t *)(sa + 4)); if (f & 0x600) unk_addref(*(void **)c); } return 0;
}
W64(oleaut32, SafeArrayPutElement, uint32_t, uint8_t *sa, const int32_t *ix, void *v) {
    uint64_t off; if (!sa || !ix) return 0x80070057u; if (!sa_off(sa, ix, &off)) return 0x8002000Bu; uint8_t *c = *(uint8_t **)(sa + 16) + off; uint16_t f = *(uint16_t *)(sa + 2);
    if (f & 0x100) { bfree(*(void **)c); *(void **)c = v ? bs(v, blen(v)) : 0; }   /* the BSTR itself is the argument */
    else if (f & 0x600) { unk_release(*(void **)c); *(void **)c = v; unk_addref(v); }
    else if (f & 0x800) return w_oleaut32_VariantCopy((uint16_t *)c, v);
    else if (v) memcpy(c, v, *(uint32_t *)(sa + 4)); return 0;
}
W64(oleaut32, SafeArrayRedim, uint32_t, uint8_t *sa, const uint32_t *nb) {
    if (!sa || !nb) return 0x80070057u; if (*(uint32_t *)(sa + 8)) return 0x8002000Du; uint64_t old = sa_count(sa), keep = old / (*(uint32_t *)(sa + 24) ? *(uint32_t *)(sa + 24) : 1);
    uint64_t n = keep * nb[0]; if (n < old) sa_clear_cells(sa, n, old); uint32_t es = *(uint32_t *)(sa + 4); uint8_t *p = realloc(*(void **)(sa + 16), n ? n * es : 1); if (!p) return 0x8007000Eu;
    if (n > old) memset(p + old * es, 0, (n - old) * es); *(void **)(sa + 16) = p; memcpy(sa + 24, nb, 8); return 0;   /* the rightmost dimension changes */
}
/* DATE: days since 1899-12-30, the fraction the time of day */
static int64_t days_civil(int64_t y, unsigned m, unsigned d) { y -= m <= 2; int64_t era = (y >= 0 ? y : y - 399) / 400; unsigned yoe = (unsigned)(y - era * 400), doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy; return era * 146097 + doe - 719468; }
static void civil_days(int64_t z, int *y, int *m, int *d) { z += 719468; int64_t era = (z >= 0 ? z : z - 146096) / 146097; unsigned doe = (unsigned)(z - era * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153; *d = doy - (153 * mp + 2) / 5 + 1; *m = mp < 10 ? mp + 3 : mp - 9; *y = (int)(yoe + era * 400 + (*m <= 2)); }
static const int64_t k1899 = -25569;   /* 1899-12-30 counted from 1970-01-01 */
W64(oleaut32, SystemTimeToVariantTime, int, const uint16_t *st, double *o) {
    if (!st || !o || st[1] < 1 || st[1] > 12 || st[3] < 1 || st[3] > 31) return 0; double day = (double)(days_civil(st[0], st[1], st[3]) - k1899), t = (st[4] * 3600 + st[5] * 60 + st[6]) / 86400.0;
    *o = day >= 0 ? day + t : day - t; return 1;   /* before 1899 the time still counts forward from the day's start */
}
W64(oleaut32, VariantTimeToSystemTime, int, double v, uint16_t *st) {
    if (!st) return 0; double di = v >= 0 ? floor(v) : ceil(v), fr = fabs(v - di); int64_t secs = llround(fr * 86400); if (secs >= 86400) { secs -= 86400; di += v >= 0 ? 1 : -1; }
    int y, m, d; int64_t z = (int64_t)di + k1899; civil_days(z, &y, &m, &d); st[0] = y; st[1] = m; st[2] = (uint16_t)(((z % 7) + 11) % 7); st[3] = d; st[4] = secs / 3600; st[5] = secs / 60 % 60; st[6] = secs % 60; st[7] = 0; return 1;
}
W64(oleaut32, VarDateFromStr, uint32_t, const uint16_t *s, uint32_t lcid, uint32_t fl, double *o) {
    if (!s || !o) return 0x80070057u; char a[128]; int k = 0; for (; s[k] && k < 127; k++) a[k] = s[k] < 128 ? (char)s[k] : ' '; a[k] = 0;
    static const char *fm[] = {"%Y-%m-%dT%H:%M:%S", "%Y-%m-%d %H:%M:%S", "%Y-%m-%d", "%m/%d/%Y %H:%M:%S", "%m/%d/%Y %I:%M:%S %p", "%m/%d/%Y", "%H:%M:%S", 0};
    for (int i = 0; fm[i]; i++) { struct tm t = {0}; const char *e = strptime(a, fm[i], &t); if (!e) continue; while (*e == ' ') e++; if (*e) continue;
        uint16_t st[8] = {(uint16_t)(t.tm_year ? t.tm_year + 1900 : 1899), (uint16_t)(t.tm_year ? t.tm_mon + 1 : 12), 0, (uint16_t)(t.tm_year ? t.tm_mday : 30), (uint16_t)t.tm_hour, (uint16_t)t.tm_min, (uint16_t)t.tm_sec, 0};
        return w_oleaut32_SystemTimeToVariantTime(st, o) ? 0 : 0x80020005u; }
    return 0x80020005u;   /* DISP_E_TYPEMISMATCH */
}
W64(oleaut32, VariantCopyInd, uint32_t, uint16_t *d, const uint16_t *s) {
    if (!(s[0] & 0x4000)) return w_oleaut32_VariantCopy(d, s); uint16_t vt = s[0] & ~0x4000; const void *p = *(void *const *)(s + 4); uint16_t t[12] = {0};
    if (vt == 12) return w_oleaut32_VariantCopy(d, p); t[0] = vt; memcpy(t + 4, p, sa_esize(vt) > 8 ? 8 : sa_esize(vt)); return w_oleaut32_VariantCopy(d, t);
}
/* VariantChangeType between the plain types: numbers, BOOL, DATE and BSTR */
static int vnum(const uint16_t *v, double *x, int64_t *i, int *isint) {
    const uint8_t *p = (const uint8_t *)(v + 4); *isint = 1;
    switch (v[0]) { case 0: case 1: *i = 0; break; case 2: *i = *(int16_t *)p; break; case 3: case 22: *i = *(int32_t *)p; break; case 16: *i = *(int8_t *)p; break; case 17: *i = *p; break; case 18: *i = *(uint16_t *)p; break;
        case 19: case 23: *i = *(uint32_t *)p; break; case 20: case 21: *i = *(int64_t *)p; break; case 11: *i = *(int16_t *)p ? -1 : 0; break;
        case 4: *x = *(float *)p; *isint = 0; break; case 5: case 7: *x = *(double *)p; *isint = 0; break;
        case 8: { const uint16_t *b = *(uint16_t *const *)p; char a[128]; int k = 0; for (; b && b[k] && k < 127; k++) a[k] = (char)b[k]; a[k] = 0;
            if (!strcasecmp(a, "true")) { *i = -1; break; } if (!strcasecmp(a, "false")) { *i = 0; break; } char *e; *x = strtod(a, &e); while (e && *e == ' ') e++; if (!k || (e && *e)) return 0; *isint = 0; break; }
        default: return 0; }
    if (*isint) *x = (double)*i; else *i = (int64_t)llround(*x); return 1;
}
W64(oleaut32, VariantChangeType, uint32_t, uint16_t *d, const uint16_t *s, uint16_t fl, uint16_t vt) {
    if (!d || !s) return 0x80070057u; uint16_t src[12]; memset(src, 0, 24); uint32_t r = w_oleaut32_VariantCopyInd(src, s); if (r) return r;
    uint16_t out[12] = {0}; out[0] = vt; uint8_t *p = (uint8_t *)(out + 4);
    if (src[0] == vt) { memcpy(out, src, 24); goto done; }
    if (vt == 8) { char a[64]; double x; int64_t i; int ii;
        if (src[0] == 11) snprintf(a, sizeof a, "%s", *(int16_t *)(src + 4) ? "True" : "False");
        else if (src[0] == 7) { uint16_t st[8]; w_oleaut32_VariantTimeToSystemTime(*(double *)(src + 4), st); snprintf(a, sizeof a, "%u/%u/%u %u:%02u:%02u", st[1], st[3], st[0], st[4], st[5], st[6]); }
        else if (!vnum(src, &x, &i, &ii)) { w_oleaut32_VariantClear(src); return 0x80020005u; } else if (ii) snprintf(a, sizeof a, "%lld", (long long)i); else snprintf(a, sizeof a, "%.15g", x);
        uint16_t w[64]; int k = 0; for (; a[k]; k++) w[k] = (uint8_t)a[k]; *(void **)p = bs(w, k * 2); goto done; }
    { double x; int64_t i; int ii; if (src[0] == 8 && vt == 7) { if (w_oleaut32_VarDateFromStr(*(uint16_t **)(src + 4), 0, 0, &x)) { w_oleaut32_VariantClear(src); return 0x80020005u; } *(double *)p = x; goto done; }
      if (!vnum(src, &x, &i, &ii)) { w_oleaut32_VariantClear(src); return 0x80020005u; }
      switch (vt) { case 2: *(int16_t *)p = (int16_t)i; break; case 3: case 22: *(int32_t *)p = (int32_t)i; break; case 16: *(int8_t *)p = (int8_t)i; break; case 17: *p = (uint8_t)i; break; case 18: *(uint16_t *)p = (uint16_t)i; break;
          case 19: case 23: *(uint32_t *)p = (uint32_t)i; break; case 20: case 21: *(int64_t *)p = i; break; case 4: *(float *)p = (float)x; break; case 5: case 7: *(double *)p = x; break; case 11: *(int16_t *)p = x != 0 ? -1 : 0; break;
          default: w_oleaut32_VariantClear(src); return 0x80020005u; } }
done:
    w_oleaut32_VariantClear(src); if (d != s || 1) w_oleaut32_VariantClear(d); memcpy(d, out, 24); return 0;
}
W64(oleaut32, CreateErrorInfo, uint32_t, void **o) { if (o) *o = 0; return 0x80004001u; }   /* E_NOTIMPL: no rich error objects */
W64(oleaut32, LoadRegTypeLib, uint32_t, const void *g, uint16_t ma, uint16_t mi, uint32_t l, void **o) { if (o) *o = 0; return 0x8002801Du; }   /* TYPE_E_LIBNOTREGISTERED */
W64(oleaut32, RegisterTypeLib, uint32_t, void *t, const uint16_t *p, const uint16_t *h) { return 0; }
W64(oleaut32, UnRegisterTypeLib, uint32_t, const void *g, uint16_t ma, uint16_t mi, uint32_t l, int k) { return 0; }
W64(oleaut32, VarUI4FromStr, uint32_t, const uint16_t *s, uint32_t l, uint32_t f, uint32_t *o) { uint16_t v[12] = {8}; *(const uint16_t **)(v + 4) = s; double x; int64_t i; int ii; if (!o || !vnum(v, &x, &i, &ii) || i < 0 || i > 0xffffffffLL) return 0x80020005u; *o = (uint32_t)i; return 0; }
#endif

/* clipboard: text on the Mac pasteboard. GlobalAlloc memory is plain memory here. */
static void *g_clip;
/* dialogs from templates are not drawn yet; say so and answer cancel */
W64(user32, ChangeDisplaySettingsW, int, void *m, uint32_t f) { return 0; }

/* C library */
#ifndef DAISY_W32   /* 64-bit only: the 32-bit window layer's invokers carry no floating-point arguments ("w32: floating-point
                      argument not supported (double x)" at every 32-bit GUI start); 32-bit programs get the C library
                      from runtime/crt32.c */
W64(msvcrt, _j0, double, double x) { return j0(x); }
W64(msvcrt, _j1, double, double x) { return j1(x); }
W64(msvcrt, _jn, double, int n, double x) { return jn(n, x); }
W64(msvcrt, _y0, double, double x) { return y0(x); }
W64(msvcrt, _y1, double, double x) { return y1(x); }
W64(msvcrt, _yn, double, int n, double x) { return yn(n, x); }
#endif
#ifndef DAISY_W32   /* 64-bit C++ names */
static WINAPI64 void ti_dtor(void *t) {} static WINAPI64 void cxx_term(void) { fprintf(stderr, "w64: terminate\n"); abort(); }
__attribute__((used, section("__DATA,w64nat"))) static const w64_native r_ti = {"msvcrt.dll", "??1type_info@@UEAA@XZ", (void *)ti_dtor}, r_tm = {"msvcrt.dll", "?terminate@@YAXXZ", (void *)cxx_term};
#endif
W64(userenv, GetUserProfileDirectoryW, int, void *t, uint16_t *o, uint32_t *n) { static const char p[] = "C:\\daisy"; if (!o || *n < sizeof p) { *n = sizeof p; err(122); return 0; } for (unsigned i = 0; i < sizeof p; i++) o[i] = p[i]; *n = sizeof p; return 1; }
NO(winhttp, WinHttpOpen, 12029, 0)
static uint32_t ntio(const char *fn, void *h, uint64_t *iosb, void *b, uint32_t n) { uint32_t k = 0; int r = ((WINAPI64 int (*)(void *, void *, uint32_t, uint32_t *, void *))w64_native_fn("KERNEL32.dll", fn))(h, b, n, &k, 0); uint32_t st = r ? (*fn == 'R' && n && !k ? 0xc0000011u : 0) : 0xc0000008u; if (iosb) { iosb[0] = st; iosb[1] = k; } return st; }
K(NtReadFile, uint32_t, void *h, void *e, void *a, void *c, uint64_t *io, void *b, uint32_t n, void *off, void *key) { return ntio("ReadFile", h, io, b, n); }
K(NtWriteFile, uint32_t, void *h, void *e, void *a, void *c, uint64_t *io, void *b, uint32_t n, void *off, void *key) { return ntio("WriteFile", h, io, b, n); }
NO(winhttp, WinHttpCloseHandle, 12029, 0)
NO(winhttp, WinHttpConnect, 12029, 0)
NO(winhttp, WinHttpCrackUrl, 12029, 0)
NO(winhttp, WinHttpOpenRequest, 12029, 0)
NO(winhttp, WinHttpQueryDataAvailable, 12029, 0)
NO(winhttp, WinHttpQueryHeaders, 12029, 0)
NO(winhttp, WinHttpReadData, 12029, 0)
NO(winhttp, WinHttpReceiveResponse, 12029, 0)
NO(winhttp, WinHttpSendRequest, 12029, 0)
NO(winhttp, WinHttpSetStatusCallback, 12029, ~0ull)
NO(winhttp, WinHttpWriteData, 12029, 0)
NO(winhttp, WinHttpSetOption, 12029, 0)
NO(winhttp, WinHttpAddRequestHeaders, 12029, 0)
NO(winhttp, WinHttpSetTimeouts, 12029, 0)
NO(KERNEL32, TerminateThread, 5, 0) NO(KERNEL32, SuspendThread, 5, 0xffffffff)
K(lstrcpyA, char *, char *d, const char *s) { return strcpy(d, s); }
K(lstrcatA, char *, char *d, const char *s) { return strcat(d, s); }
K(lstrcmpA, int, const char *a, const char *b) { return strcmp(a, b); }
K(lstrcpynA, char *, char *d, const char *s, int n) { if (n > 0) { strncpy(d, s, n - 1); d[n - 1] = 0; } return d; }
