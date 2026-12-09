/* Windows functions .NET Framework programs and WinForms reach (KeePass: DPI hosting, desktops, input state, theme
   text, metafiles, DPAPI's neighbours). Real answers where the Mac has one; clean Windows failures elsewhere, so a
   program's own error path runs instead of a missing-function exception. Neighbours in other files are reached through
   DAISY's export table (in a native build each file's functions are its own). */
#include "w64.h"
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <TargetConditionals.h>
#include <CoreGraphics/CoreGraphics.h>
void *w64_module(const char *), *w64_proc(void *, const char *);
#define NB(dll, fn, T) static T fn##_p; if (!fn##_p) fn##_p = (T)w64_proc(w64_module(dll), #fn)
static void seterr(uint32_t e) { typedef WINAPI64 void (*F)(uint32_t); NB("kernel32.dll", SetLastError, F); if (SetLastError_p) SetLastError_p(e); }

/* ---- user32: desktops and window stations (one of each, always open) */
W64(user32, CreateDesktopW, void *, const uint16_t *n, const uint16_t *d, void *dm, uint32_t f, uint32_t a, void *sa) { return (void *)(uint64_t)0x5158; }
W64(user32, OpenInputDesktop, void *, uint32_t f, int inh, uint32_t a) { return (void *)(uint64_t)0x5158; }
W64(user32, CloseDesktop, int, void *h) { return 1; }
W64(user32, SwitchDesktop, int, void *h) { return 1; }
W64(user32, SetThreadDesktop, int, void *h) { return 1; }
W64(user32, CloseWindowStation, int, void *h) { return 1; }
/* input */
W64(user32, BlockInput, int, int b) { seterr(5); return 0; }   /* a program may not freeze the Mac's input */
W64(user32, GetLastInputInfo, int, uint32_t *li) {   /* LASTINPUTINFO: the tick of the user's last input, from the system's idle time */
    if (!li || li[0] < 8) { seterr(87); return 0; } typedef WINAPI64 uint32_t (*F)(void); NB("kernel32.dll", GetTickCount, F);
#if TARGET_OS_IOS
    double idle = 0;   /* no system-wide idle time on iOS: the user is taken as active */
#else
    double idle = CGEventSourceSecondsSinceLastEventType(kCGEventSourceStateCombinedSessionState, kCGAnyInputEventType);
#endif
    li[1] = (GetTickCount_p ? GetTickCount_p() : 0) - (uint32_t)(idle * 1000); return 1; }
W64(user32, GetPhysicalCursorPos, int, int32_t *p) { typedef WINAPI64 int (*F)(int32_t *); NB("user32.dll", GetCursorPos, F); return GetCursorPos_p ? GetCursorPos_p(p) : 0; }
W64(user32, SetKeyboardState, int, const uint8_t *k) { return 1; }
W64(user32, MapVirtualKeyExW, uint32_t, uint32_t c, uint32_t t, void *hkl) { typedef WINAPI64 uint32_t (*F)(uint32_t, uint32_t); NB("user32.dll", MapVirtualKeyW, F); return MapVirtualKeyW_p ? MapVirtualKeyW_p(c, t) : 0; }
W64(user32, MapVirtualKeyExA, uint32_t, uint32_t c, uint32_t t, void *hkl) { return w_user32_MapVirtualKeyExW(c, t, hkl); }
W64(user32, VkKeyScanExW, int16_t, uint16_t ch, void *hkl) { typedef WINAPI64 int16_t (*F)(uint16_t); NB("user32.dll", VkKeyScanW, F); return VkKeyScanW_p ? VkKeyScanW_p(ch) : -1; }
W64(user32, VkKeyScanExA, int16_t, char ch, void *hkl) { return w_user32_VkKeyScanExW((uint8_t)ch, hkl); }
W64(user32, ToUnicodeEx, int, uint32_t vk, uint32_t sc, const uint8_t *ks, uint16_t *o, int n, uint32_t f, void *hkl) { typedef WINAPI64 int (*F)(uint32_t, uint32_t, const uint8_t *, uint16_t *, int, uint32_t); NB("user32.dll", ToUnicode, F); return ToUnicode_p ? ToUnicode_p(vk, sc, ks, o, n, f) : 0; }
W64(user32, OemKeyScan, uint32_t, uint16_t c) { int16_t v = w_user32_VkKeyScanExW(c, 0); return v == -1 ? 0xffffffff : (uint32_t)(v & 0xff) | (uint32_t)(v & 0x700) << 8; }
/* DPI: the same answers as GetProcessDpiAwareness (system aware, 96 dpi) */
W64(user32, IsProcessDPIAware, int, void) { return 1; }
W64(user32, SetThreadDpiAwarenessContext, void *, void *c) { return (void *)(int64_t)-2; }   /* the previous context: system aware */
W64(user32, GetThreadDpiHostingBehavior, int, void) { return 0; }   /* DPI_HOSTING_BEHAVIOR_DEFAULT */
W64(user32, SetThreadDpiHostingBehavior, int, int b) { return 0; }
/* messages */
W64(user32, SendMessageTimeoutA, int64_t, void *h, uint32_t m, uint64_t w, int64_t l, uint32_t f, uint32_t t, uint64_t *r) { typedef WINAPI64 int64_t (*F)(void *, uint32_t, uint64_t, int64_t); NB("user32.dll", SendMessageA, F); int64_t v = SendMessageA_p ? SendMessageA_p(h, m, w, l) : 0; if (r) *r = (uint64_t)v; return 1; }
/* accessibility event hooks: none fire on the Mac side; the hook is accepted */
W64(user32, SetWinEventHook, void *, uint32_t a, uint32_t b, void *m, void *p, uint32_t pid, uint32_t tid, uint32_t f) { return (void *)(uint64_t)0x5159; }
W64(user32, UnhookWinEvent, int, void *h) { return 1; }
W64(user32, ShutdownBlockReasonCreate, int, void *w, const uint16_t *r) { return 1; }
W64(user32, ShutdownBlockReasonDestroy, int, void *w) { return 1; }
W64(user32, DrawAnimatedRects, int, void *w, int a, const void *f, const void *t) { return 1; }
W64(user32, GetGuiResources, uint32_t, void *p, uint32_t f) { return 32; }

/* ---- uxtheme: themes are off here (OpenThemeData returns no theme), so these see no theme and say so; the two that
   draw or measure text do it with GDI, as Windows does for an unthemed part */
#define E_FAIL_ 0x80004005u
W64(uxtheme, DrawThemeText, uint32_t, void *t, void *dc, int p, int s, const uint16_t *x, int n, uint32_t f, uint32_t f2, const int32_t *r) {
    typedef WINAPI64 int (*F)(void *, const uint16_t *, int, int32_t *, uint32_t); NB("user32.dll", DrawTextW, F); if (!DrawTextW_p || !r) return E_FAIL_; int32_t q[4] = {r[0], r[1], r[2], r[3]}; DrawTextW_p(dc, x, n, q, f); return 0; }
W64(uxtheme, GetThemeTextExtent, uint32_t, void *t, void *dc, int p, int s, const uint16_t *x, int n, uint32_t f, const int32_t *b, int32_t *o) {
    typedef WINAPI64 int (*F)(void *, const uint16_t *, int, int32_t *, uint32_t); NB("user32.dll", DrawTextW, F); if (!DrawTextW_p || !o) return E_FAIL_;
    o[0] = b ? b[0] : 0; o[1] = b ? b[1] : 0; o[2] = b ? b[2] : 0; o[3] = b ? b[3] : 0; DrawTextW_p(dc, x, n, o, f | 0x400); return 0; }   /* DT_CALCRECT */
W64(uxtheme, GetThemeTextMetrics, uint32_t, void *t, void *dc, int p, int s, void *tm) { typedef WINAPI64 int (*F)(void *, void *); NB("gdi32.dll", GetTextMetricsW, F); return GetTextMetricsW_p && GetTextMetricsW_p(dc, tm) ? 0 : E_FAIL_; }
/* Visual styles are on, with Windows 10/11's theme file: WPF reads these two to pick its theme assembly (aero.msstyles
   on Windows 8 and later is Aero2; with styles off it wants PresentationFramework.classic). GetThemeAppProperties
   still answers 0, so WinForms and common controls keep drawing their classic look (OpenThemeData has no themes). */
W64(uxtheme, IsThemeActive, int, void) { return 1; }
static void thm_put(uint16_t *d, int n, const char *s) { if (!d || n <= 0) return; int i = 0; for (; s[i] && i < n - 1; i++) d[i] = (uint8_t)s[i]; d[i] = 0; }
W64(uxtheme, GetCurrentThemeName, uint32_t, uint16_t *f, int nf, uint16_t *c, int nc, uint16_t *s, int ns) {
    thm_put(f, nf, "C:\\Windows\\resources\\Themes\\aero\\aero.msstyles"); thm_put(c, nc, "NormalColor"); thm_put(s, ns, "NormalSize"); return 0;
}
W64(uxtheme, GetThemeAppProperties, uint32_t, void) { return 0; }
W64(uxtheme, SetThemeAppProperties, void, uint32_t f) {}
W64(uxtheme, IsThemePartDefined, int, void *t, int p, int s) { return 0; }
W64(uxtheme, IsThemeBackgroundPartiallyTransparent, int, void *t, int p, int s) { return 0; }
W64(uxtheme, GetThemeSysBool, int, void *t, int id) { return 0; }
W64(uxtheme, GetThemeSysInt, uint32_t, void *t, int id, int *v) { if (v) *v = 0; return E_FAIL_; }
#define TFAIL(n) W64(uxtheme, n, uint32_t, void *t) { return E_FAIL_; }
TFAIL(DrawThemeEdge) TFAIL(GetThemeBackgroundExtent) TFAIL(GetThemeBackgroundRegion) TFAIL(GetThemeBool) TFAIL(GetThemeDocumentationProperty)
TFAIL(GetThemeEnumValue) TFAIL(GetThemeFilename) TFAIL(GetThemeInt) TFAIL(GetThemeMargins) TFAIL(GetThemePosition) TFAIL(GetThemeString) TFAIL(HitTestThemeBackground)

/* ---- gdi32: brush origin and world transform as a plain DC has them; enhanced metafiles are not recorded here */
W64(gdi32, GetBrushOrgEx, int, void *dc, int32_t *p) { if (p) p[0] = p[1] = 0; return 1; }
W64(gdi32, GetWorldTransform, int, void *dc, float *x) { if (!x) return 0; x[0] = 1; x[1] = 0; x[2] = 0; x[3] = 1; x[4] = 0; x[5] = 0; return 1; }
W64(gdi32, ResetDCW, void *, void *dc, const void *dm) { return dc; }
W64(gdi32, CreateHalftonePalette, void *, void *dc) { typedef WINAPI64 void *(*F)(int); NB("gdi32.dll", GetStockObject, F); return GetStockObject_p ? GetStockObject_p(15) : 0; }   /* DEFAULT_PALETTE */
W64(gdi32, GetPaletteEntries, uint32_t, void *p, uint32_t s, uint32_t n, void *o) { return 0; }
W64(gdi32, GetSystemPaletteEntries, uint32_t, void *dc, uint32_t s, uint32_t n, void *o) { return 0; }
W64(gdi32, CreateEnhMetaFileW, void *, void *dc, const uint16_t *f, const void *r, const uint16_t *d) { seterr(120); return 0; }
W64(gdi32, CloseEnhMetaFile, void *, void *dc) { return 0; }
W64(gdi32, DeleteEnhMetaFile, int, void *h) { return h != 0; }
W64(gdi32, DeleteMetaFile, int, void *h) { return h != 0; }
W64(gdi32, EnumEnhMetaFile, int, void *dc, void *h, void *p, void *d, const void *r) { return 0; }

/* ---- the rest a Framework program may touch, answered as Windows answers when the service is not there */
W64(kernel32, MoveFileTransactedW, int, const uint16_t *a, const uint16_t *b, void *p, void *d, uint32_t f, void *t) { seterr(50); return 0; }   /* ERROR_NOT_SUPPORTED */
W64(imm32, ImmDisableIME, int, uint32_t t) { return 1; }
W64(shell32, SHChangeNotify, void, int e, uint32_t f, const void *a, const void *b) {}
W64(shlwapi, PathRelativePathToW, int, uint16_t *o, const uint16_t *f, uint32_t fa, const uint16_t *t, uint32_t ta) { return 0; }
W64(dwmapi, DwmInvalidateIconicBitmaps, uint32_t, void *w) { return 0; }
W64(dwmapi, DwmSetIconicThumbnail, uint32_t, void *w, void *b, uint32_t f) { return 0; }
W64(dwmapi, DwmSetIconicLivePreviewBitmap, uint32_t, void *w, void *b, void *p, uint32_t f) { return 0; }
W64(advapi32, OpenEventLogW, void *, const uint16_t *s, const uint16_t *n) { seterr(1722); return 0; }   /* the event log service is not available */
W64(advapi32, CloseEventLog, int, void *h) { return 1; }
W64(advapi32, ClearEventLogW, int, void *h, const uint16_t *b) { seterr(6); return 0; }
W64(advapi32, ReadEventLogW, int, void *h, uint32_t f, uint32_t o, void *b, uint32_t n, uint32_t *r, uint32_t *m) { seterr(6); return 0; }
W64(advapi32, GetNumberOfEventLogRecords, int, void *h, uint32_t *n) { if (n) *n = 0; return 1; }
W64(advapi32, GetOldestEventLogRecord, int, void *h, uint32_t *n) { if (n) *n = 0; return 1; }
W64(advapi32, NotifyChangeEventLog, int, void *h, void *e) { return 1; }
W64(advapi32, RegLoadMUIStringW, int32_t, void *k, const uint16_t *v, uint16_t *o, uint32_t n, uint32_t *u, uint32_t f, const uint16_t *d) { return 2; }   /* ERROR_FILE_NOT_FOUND: the caller reads the plain value */
W64(advapi32, PerfStartProvider, uint32_t, void *g, void *c, void **h) { if (h) *h = 0; return 0; }
W64(advapi32, PerfStopProvider, uint32_t, void *h) { return 0; }
W64(advapi32, PerfSetCounterSetInfo, uint32_t, void *h, void *t, uint32_t n) { return 0; }
W64(advapi32, PerfCreateInstance, void *, void *h, const void *g, const uint16_t *n, uint32_t i) { return 0; }
W64(advapi32, PerfDeleteInstance, uint32_t, void *h, void *i) { return 0; }
W64(advapi32, PerfSetCounterRefValue, uint32_t, void *h, void *i, uint32_t c, void *a) { return 0; }
W64(uiautomationcore, UiaDisconnectProvider, uint32_t, void *p) { return 0; }
W64(uiautomationcore, UiaRaiseNotificationEvent, uint32_t, void *p, int k, int pr, void *d, void *a) { return 0; }
W64(uiautomationcore, UiaRaiseStructureChangedEvent, uint32_t, void *p, int t, int *r, int n) { return 0; }
W64(uiautomationcore, UiaGetReservedNotSupportedValue, uint32_t, void **v) { if (v) *v = 0; return 0; }
W64(oleacc, LresultFromObject, int64_t, const void *r, uint64_t w, void *u) { return 0x80004002; }   /* E_NOINTERFACE */
W64(oleacc, CreateStdAccessibleObject, uint32_t, void *w, int32_t id, const void *r, void **o) { if (o) *o = 0; return 0x80004002; }

/* ---- wer: Windows Error Reporting. The Mac has its own crash reporter; a program's exclusion request is accepted. */
W64(wer, WerAddExcludedApplication, uint32_t, const uint16_t *exe, int all) { return 0; }
W64(wer, WerRemoveExcludedApplication, uint32_t, const uint16_t *exe, int all) { return 0; }

/* ---- advapi32: who the program runs as. The user DAISY reports everywhere (MAC\Player), a member of Everyone,
   Users and the logon groups, and of Administrators only as a deny-only group: an owner account that has not been
   elevated, which is how a Windows program started normally runs. SIDs in their Windows form; LSA lookups by name
   and by SID answer for these accounts. */
typedef struct { uint8_t rev, n, auth[6]; uint32_t sub[5]; } wsid;
static const wsid S_USER = {1, 5, {0, 0, 0, 0, 0, 5}, {21, 1004336348, 1177238915, 682003330, 1001}},
    S_MACHINE = {1, 4, {0, 0, 0, 0, 0, 5}, {21, 1004336348, 1177238915, 682003330}}, S_EVERYONE = {1, 1, {0, 0, 0, 0, 0, 1}, {0}},
    S_BUILTIN = {1, 1, {0, 0, 0, 0, 0, 5}, {32}}, S_USERS = {1, 2, {0, 0, 0, 0, 0, 5}, {32, 545}}, S_ADMINS = {1, 2, {0, 0, 0, 0, 0, 5}, {32, 544}},
    S_NTAUTH = {1, 0, {0, 0, 0, 0, 0, 5}, {0}}, S_AUTHUSERS = {1, 1, {0, 0, 0, 0, 0, 5}, {11}}, S_INTERACTIVE = {1, 1, {0, 0, 0, 0, 0, 5}, {4}},
    S_MEDIUM = {1, 1, {0, 0, 0, 0, 0, 16}, {8192}};
static int sidlen(const void *s) { return 8 + 4 * ((const uint8_t *)s)[1]; }
static int sideq(const void *a, const void *b) { return a && b && sidlen(a) == sidlen(b) && !memcmp(a, b, sidlen(a)); }
/* accounts: SID_NAME_USE 1 user, 4 alias, 5 well-known group; domain 0 = MAC, 1 = BUILTIN, 2 = NT AUTHORITY, -1 none */
static const struct { const wsid *s; int dom; const char *name; int use; uint32_t grp; } ACCT[] = {
    {&S_USER, 0, "Player", 1, 0}, {&S_EVERYONE, -1, "Everyone", 5, 7}, {&S_USERS, 1, "Users", 4, 7}, {&S_ADMINS, 1, "Administrators", 4, 0x10},
    {&S_AUTHUSERS, 2, "Authenticated Users", 5, 7}, {&S_INTERACTIVE, 2, "INTERACTIVE", 5, 7}};
static const char *DOMS[] = {"MAC", "BUILTIN", "NT AUTHORITY"}; static const wsid *DOMSID[] = {&S_MACHINE, &S_BUILTIN, &S_NTAUTH};
#define NACCT ((int)(sizeof ACCT / sizeof ACCT[0]))
int w64_sid_member(const void *sid) { for (int i = 0; i < NACCT; i++) if (sideq(sid, ACCT[i].s)) return ACCT[i].grp != 0x10; return 0; }   /* gap.c CheckTokenMembership */
static int wsieq(const uint16_t *w, int wn, const char *a) { int n = (int)strlen(a); if (wn != n) return 0; for (int i = 0; i < n; i++) { uint16_t c = w[i]; if (c < 128 && tolower(c) == tolower((unsigned char)a[i])) continue; return 0; } return 1; }
static int acct_by_name(const uint16_t *w, int wn) {   /* "name" or "DOMAIN\name" */
    int dom = -2; for (int i = 0; i < wn; i++) if (w[i] == '\\') { for (int d = 0; d < 3; d++) if (wsieq(w, i, DOMS[d])) dom = d; if (dom == -2) return -1; w += i + 1; wn -= i + 1; break; }
    for (int k = 0; k < NACCT; k++) if (wsieq(w, wn, ACCT[k].name) && (dom == -2 || dom == ACCT[k].dom)) return k;
    for (int d = 0; d < 3 && dom == -2; d++) if (wsieq(w, wn, DOMS[d])) return 100 + d;   /* a domain's own name */
    return -1; }
static int acct_by_sid(const void *s) { for (int k = 0; k < NACCT; k++) if (sideq(s, ACCT[k].s)) return k; for (int d = 0; d < 3; d++) if (sideq(s, DOMSID[d])) return 100 + d; return -1; }
typedef struct { uint16_t len, max; uint32_t pad; uint16_t *buf; } ustr;
static uint16_t *ustr_put(ustr *u, uint16_t *at, const char *s) { int n = (int)strlen(s); for (int i = 0; i < n; i++) at[i] = (uint8_t)s[i]; at[n] = 0; u->len = (uint16_t)(2 * n); u->max = (uint16_t)(2 * n + 2); u->buf = at; return at + n + 1; }
/* LSA_REFERENCED_DOMAIN_LIST with the three domains, one block (LsaFreeMemory frees it) */
static void *lsa_domains(void) { typedef struct { ustr name; void *sid; } trust; size_t sz = 16 + 3 * sizeof(trust) + 3 * 32 + 3 * 28;
    uint8_t *b = calloc(1, sz); *(uint32_t *)b = 3; trust *t = (trust *)(b + 16); *(void **)(b + 8) = t; uint8_t *sp = (uint8_t *)(t + 3); uint16_t *np = (uint16_t *)(sp + 3 * 28);
    for (int d = 0; d < 3; d++) { memcpy(sp, DOMSID[d], sidlen(DOMSID[d])); t[d].sid = sp; sp += 28; np = ustr_put(&t[d].name, np, DOMS[d]); } return b; }
static int lsa_ok = 0x15a0;
W64(advapi32, LsaLookupNames2, uint32_t, void *h, uint32_t fl, uint32_t n, const ustr *names, void **doms, void **sids) {
    typedef struct { uint32_t use, pad; void *sid; int32_t dom; uint32_t flags; } tsid2; if (!doms || !sids) return 0xC000000D;
    uint8_t *b = calloc(1, n * (sizeof(tsid2) + 28) + 8); tsid2 *t = (tsid2 *)b; uint8_t *sp = b + n * sizeof(tsid2); uint32_t got = 0;
    for (uint32_t i = 0; i < n; i++) { int k = acct_by_name(names[i].buf, names[i].len / 2); t[i].dom = -1; t[i].use = 8;
        if (k >= 0) { const wsid *s = k >= 100 ? DOMSID[k - 100] : ACCT[k].s; memcpy(sp, s, sidlen(s)); t[i].sid = sp; sp += 28; t[i].use = k >= 100 ? 3 : (uint32_t)ACCT[k].use; t[i].dom = k >= 100 ? k - 100 : ACCT[k].dom; got++; } }
    *sids = b; *doms = lsa_domains(); return got == n ? 0 : got ? 0x107 : 0xC0000073; }
W64(advapi32, LsaLookupSids2, uint32_t, void *h, uint32_t opt, uint32_t n, void **sids, void **doms, void **names) {
    typedef struct { uint32_t use, pad; ustr name; int32_t dom; uint32_t pad2; } tname; if (!doms || !names) return 0xC000000D;
    uint8_t *b = calloc(1, n * (sizeof(tname) + 2 * 40) + 8); tname *t = (tname *)b; uint16_t *np = (uint16_t *)(b + n * sizeof(tname)); uint32_t got = 0;
    for (uint32_t i = 0; i < n; i++) { int k = sids[i] ? acct_by_sid(sids[i]) : -1; t[i].dom = -1; t[i].use = 8;
        if (k >= 0) { np = ustr_put(&t[i].name, np, k >= 100 ? DOMS[k - 100] : ACCT[k].name); t[i].use = k >= 100 ? 3 : (uint32_t)ACCT[k].use; t[i].dom = k >= 100 ? k - 100 : ACCT[k].dom; got++; } else np = ustr_put(&t[i].name, np, ""); }
    *names = b; *doms = lsa_domains(); return got == n ? 0 : got ? 0x107 : 0xC0000073; }
W64(advapi32, LsaLookupSids, uint32_t, void *h, uint32_t n, void **sids, void **doms, void **names) { return w_advapi32_LsaLookupSids2(h, 0, n, sids, doms, names); }
static int put_name(const char *s, uint16_t *o, uint32_t *n) { uint32_t k = (uint32_t)strlen(s); if (!n || *n < k + 1 || !o) { if (n) *n = k + 1; return 0; } for (uint32_t i = 0; i <= k; i++) o[i] = (uint8_t)s[i]; *n = k; return 1; }
W64(advapi32, LookupAccountSidW, int, const uint16_t *sys, const void *sid, uint16_t *name, uint32_t *nn, uint16_t *dom, uint32_t *dn, uint32_t *use) {
    int k = sid ? acct_by_sid(sid) : -1; if (k < 0) { seterr(1332); return 0; }
    const char *a = k >= 100 ? DOMS[k - 100] : ACCT[k].name, *d = k >= 100 ? DOMS[k - 100] : ACCT[k].dom >= 0 ? DOMS[ACCT[k].dom] : "";
    int ok = put_name(a, name, nn); ok &= put_name(d, dom, dn); if (!ok) { seterr(122); return 0; } if (use) *use = k >= 100 ? 3 : (uint32_t)ACCT[k].use; return 1; }
W64(advapi32, LookupAccountNameW, int, const uint16_t *sys, const uint16_t *acct, void *sid, uint32_t *cb, uint16_t *dom, uint32_t *dn, uint32_t *use) {
    int n = 0; while (acct && acct[n]) n++; int k = acct ? acct_by_name(acct, n) : -1; if (k < 0) { seterr(1332); return 0; }
    const wsid *s = k >= 100 ? DOMSID[k - 100] : ACCT[k].s; const char *d = k >= 100 ? DOMS[k - 100] : ACCT[k].dom >= 0 ? DOMS[ACCT[k].dom] : "";
    uint32_t need = (uint32_t)sidlen(s); int ok = cb && *cb >= need && sid; if (cb) *cb = need; ok &= put_name(d, dom, dn); if (!ok) { seterr(122); return 0; }
    memcpy(sid, s, need); if (use) *use = k >= 100 ? 3 : (uint32_t)ACCT[k].use; return 1; }
W64(advapi32, GetTokenInformation, int, void *tok, uint32_t cls, void *buf, uint32_t len, uint32_t *ret) {
    uint8_t tmp[1024]; memset(tmp, 0, sizeof tmp); uint32_t need = 0; uint8_t *b = tmp;
    switch (cls) {
    case 1: case 4: case 5: { const wsid *s = cls == 5 ? &S_USERS : &S_USER; need = 16 + sidlen(s); memcpy(b + 16, s, sidlen(s)); *(void **)b = buf ? (uint8_t *)buf + 16 : 0; break; }   /* TokenUser, TokenOwner, TokenPrimaryGroup */
    case 2: { int g = 0; uint8_t *sp = b + 8 + 16 * (NACCT - 1); for (int k = 1; k < NACCT; k++, g++) { memcpy(sp, ACCT[k].s, sidlen(ACCT[k].s)); *(void **)(b + 8 + 16 * g) = buf ? (uint8_t *)buf + (sp - b) : 0; *(uint32_t *)(b + 16 + 16 * g) = ACCT[k].grp; sp += 28; }
        *(uint32_t *)b = (uint32_t)g; need = (uint32_t)(sp - b); break; }   /* TokenGroups */
    case 3: need = 4; break;   /* TokenPrivileges: none */
    case 6: need = 8; break;   /* TokenDefaultDacl: none */
    case 8: need = 4; *(uint32_t *)b = 1; break;   /* TokenType: primary */
    case 10: need = 56; *(uint64_t *)b = 0x5158; *(uint64_t *)(b + 8) = 0x3e8; *(uint32_t *)(b + 24) = 1; *(uint32_t *)(b + 40) = NACCT - 1; break;   /* TokenStatistics */
    case 12: need = 4; *(uint32_t *)b = 1; break;   /* TokenSessionId */
    case 18: need = 4; *(uint32_t *)b = 3; break;   /* TokenElevationType: limited */
    case 20: need = 4; break;   /* TokenElevation: not elevated */
    case 25: need = 16 + sidlen(&S_MEDIUM); memcpy(b + 16, &S_MEDIUM, sidlen(&S_MEDIUM)); *(void **)b = buf ? (uint8_t *)buf + 16 : 0; *(uint32_t *)(b + 8) = 0x20; break;   /* TokenIntegrityLevel: medium */
    default: seterr(87); return 0; }
    if (ret) *ret = need; if (!buf || len < need) { seterr(122); return 0; } memcpy(buf, b, need); return 1; }
/* SIDs are revision 1, a sub-authority count, a 6-byte authority, then the count of 32-bit sub-authorities. Unity reads
   its integrity level through GetSidSubAuthority(label, count - 1) and dereferences the answer: a stub that said 0
   crashed the engine at start. */
static int sid_ok(const uint8_t *s) { return s && s[0] == 1 && s[1] <= 15; }
W64(advapi32, IsValidSid, int, const uint8_t *s) { return sid_ok(s); }
W64(advapi32, GetLengthSid, uint32_t, const uint8_t *s) { return sid_ok(s) ? 8u + 4u * s[1] : 0; }
W64(advapi32, GetSidSubAuthorityCount, uint8_t *, uint8_t *s) { return sid_ok(s) ? s + 1 : 0; }
W64(advapi32, GetSidSubAuthority, uint32_t *, uint8_t *s, uint32_t i) { return sid_ok(s) ? (uint32_t *)(s + 8) + i : 0; }
W64(advapi32, GetSidIdentifierAuthority, uint8_t *, uint8_t *s) { return sid_ok(s) ? s + 2 : 0; }
W64(advapi32, EqualSid, int, const uint8_t *a, const uint8_t *b) { if (!sid_ok(a) || !sid_ok(b)) return 0; seterr(0); return a[1] == b[1] && !memcmp(a, b, 8 + 4 * a[1]); }
W64(advapi32, CopySid, int, uint32_t n, uint8_t *d, const uint8_t *s) {
    if (!sid_ok(s)) { seterr(87); return 0; } uint32_t need = 8 + 4 * s[1]; if (!d || n < need) { seterr(122); return 0; } memcpy(d, s, need); return 1; }
W64(advapi32, OpenThreadToken, int, void *th, uint32_t a, int self, void **t) { if (t) *t = 0; seterr(1008); return 0; }   /* not impersonating: the process token answers */
W64(advapi32, AllocateAndInitializeSid, int, const uint8_t *auth, uint8_t n, uint32_t s0, uint32_t s1, uint32_t s2, uint32_t s3, uint32_t s4, uint32_t s5, uint32_t s6, uint32_t s7, void **o) {
    if (!o || n > 8) { seterr(87); return 0; } uint8_t *s = calloc(1, 8 + 4 * 8); s[0] = 1; s[1] = n; memcpy(s + 2, auth, 6); uint32_t v[8] = {s0, s1, s2, s3, s4, s5, s6, s7}; memcpy(s + 8, v, 4 * n); *o = s; return 1; }
W64(advapi32, FreeSid, void *, void *s) { free(s); return 0; }
W64(advapi32, DuplicateTokenEx, int, void *t, uint32_t a, void *sa, uint32_t lvl, uint32_t type, void **o) { if (!o) { seterr(87); return 0; } *o = t; return 1; }   /* one token: the copy is the same */
W64(advapi32, SetThreadToken, int, void **th, void *t) { return 1; }
/* WELL_KNOWN_SID_TYPE -> SID: authority, sub-authorities */
static int wk_sid(int type, const void *dom, uint8_t *o) {
    static const struct { int t; uint8_t auth; int n; uint32_t sub[2]; } W[] = {{0, 0, 1, {0}}, {1, 1, 1, {0}}, {2, 2, 1, {0}}, {3, 3, 1, {0}}, {4, 3, 1, {1}},
        {7, 5, 0, {0}}, {11, 5, 1, {4}}, {16, 5, 1, {10}}, {17, 5, 1, {11}}, {22, 5, 1, {18}}, {23, 5, 1, {19}}, {24, 5, 1, {20}}, {25, 5, 1, {32}},
        {26, 5, 2, {32, 544}}, {27, 5, 2, {32, 545}}, {28, 5, 2, {32, 546}}, {29, 5, 2, {32, 547}}, {66, 16, 1, {4096}}, {67, 16, 1, {8192}}, {68, 16, 1, {12288}}, {69, 16, 1, {16384}}};
    for (unsigned i = 0; i < sizeof W / sizeof W[0]; i++) if (W[i].t == type) { memset(o, 0, 8); o[0] = 1; o[1] = (uint8_t)W[i].n; o[7] = W[i].auth; memcpy(o + 8, W[i].sub, 4 * W[i].n); return 8 + 4 * W[i].n; }
    if (type >= 37 && type <= 53 && dom) { static const uint32_t rid[] = {500, 501, 512, 513, 514, 515, 516, 517, 518, 519, 520, 553, 0, 0, 0, 0, 0}; uint32_t r = rid[type - 37]; if (!r) return 0;   /* account domain RIDs */
        int n = ((const uint8_t *)dom)[1]; memcpy(o, dom, 8 + 4 * n); o[1] = (uint8_t)(n + 1); memcpy(o + 8 + 4 * n, &r, 4); return 12 + 4 * n; }
    return 0; }
W64(advapi32, CreateWellKnownSid, int, int type, const void *dom, void *sid, uint32_t *cb) { uint8_t t[68]; int n = wk_sid(type, dom, t); if (!n) { seterr(87); return 0; }
    if (!cb || !sid || *cb < (uint32_t)n) { if (cb) *cb = (uint32_t)n; seterr(122); return 0; } memcpy(sid, t, n); *cb = (uint32_t)n; return 1; }
W64(advapi32, IsWellKnownSid, int, const void *sid, int type) { uint8_t t[68]; int n = wk_sid(type, &S_MACHINE, t); return n && sid && sidlen(sid) == n && !memcmp(sid, t, n); }
W64(advapi32, GetWindowsAccountDomainSid, int, const uint8_t *sid, void *o, uint32_t *cb) {
    if (!sid || sid[7] != 5 || sid[1] < 4 || *(const uint32_t *)(sid + 8) != 21) { seterr(1257); return 0; }   /* not an account SID */
    int n = 8 + 4 * 4; if (!cb || !o || *cb < (uint32_t)n) { if (cb) *cb = (uint32_t)n; seterr(122); return 0; } memcpy(o, sid, n); ((uint8_t *)o)[1] = 4; *cb = (uint32_t)n; return 1; }
W64(advapi32, EqualDomainSid, int, const uint8_t *a, const uint8_t *b, int *eq) { uint8_t da[68], db[68]; uint32_t na = 68, nb = 68;
    if (!w_advapi32_GetWindowsAccountDomainSid(a, da, &na) || !w_advapi32_GetWindowsAccountDomainSid(b, db, &nb)) return 0; *eq = na == nb && !memcmp(da, db, na); return 1; }
/* "S-1-5-21-..." and the SDDL account abbreviations -> a SID the caller frees with LocalFree */
W64(advapi32, ConvertStringSidToSidW, int, const uint16_t *s, void **o) {
    typedef WINAPI64 void *(*LA)(uint32_t, size_t); NB("kernel32.dll", LocalAlloc, LA); char a[200]; int k = 0; if (!s || !o || !LocalAlloc_p) { seterr(87); return 0; }
    while (s[k] && k < 199) { a[k] = (char)s[k]; k++; } a[k] = 0; uint8_t t[68]; int n = 0;
    static const struct { const char *ab; int type; } AB[] = {{"WD", 1}, {"BA", 26}, {"BU", 27}, {"BG", 28}, {"AU", 17}, {"IU", 11}, {"SY", 22}, {"LS", 23}, {"NS", 24}, {"CO", 3}, {"CG", 4}};
    for (unsigned i = 0; i < sizeof AB / sizeof AB[0]; i++) if (!strcmp(a, AB[i].ab)) n = wk_sid(AB[i].type, 0, t);
    if (!n && (a[0] == 'S' || a[0] == 's') && a[1] == '-') { char *p = a + 2; unsigned long rev = strtoul(p, &p, 10); if (*p != '-') goto bad; unsigned long long au = strtoull(p + 1, &p, 10);
        memset(t, 0, 8); t[0] = (uint8_t)rev; for (int i = 0; i < 6; i++) t[2 + i] = (uint8_t)(au >> (8 * (5 - i))); int c = 0;
        while (*p == '-' && c < 15) { uint32_t v = (uint32_t)strtoul(p + 1, &p, 10); memcpy(t + 8 + 4 * c, &v, 4); c++; } if (*p) goto bad; t[1] = (uint8_t)c; n = 8 + 4 * c; }
    if (!n) { bad: seterr(1337); return 0; }   /* ERROR_INVALID_SID */
    void *m = LocalAlloc_p(0x40, n); if (!m) { seterr(8); return 0; } memcpy(m, t, n); *o = m; return 1; }
