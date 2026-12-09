/* Small SHLWAPI, GDI and USER32 functions shared by both window layers: included by k32.c (64-bit programs) and by
   runtime/gui32_wapi.m (32-bit ones, whose own runtime functions of the same names win). The includer provides nar(),
   err() and w_KERNEL32_GetFileAttributesW. */
/* SHLWAPI */
static int wl_(const uint16_t *s) { int n = 0; while (s && s[n]) n++; return n; }
static uint16_t wlow(uint16_t c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
W64(SHLWAPI, StrCmpIW, int, const uint16_t *a, const uint16_t *b) { for (;; a++, b++) { int x = wlow(*a), y = wlow(*b); if (x != y) return x < y ? -1 : 1; if (!x) return 0; } }
W64(SHLWAPI, StrChrW, const uint16_t *, const uint16_t *s, uint16_t c) { for (; s && *s; s++) if (*s == c) return s; return 0; }
/* digits compare by value: "file2" < "file10" */
W64(SHLWAPI, StrCmpLogicalW, int, const uint16_t *a, const uint16_t *b) {
    while (*a && *b) {
        if (*a >= '0' && *a <= '9' && *b >= '0' && *b <= '9') {
            while (*a == '0') a++; while (*b == '0') b++; int la = 0, lb = 0; while (a[la] >= '0' && a[la] <= '9') la++; while (b[lb] >= '0' && b[lb] <= '9') lb++;
            if (la != lb) return la < lb ? -1 : 1; for (int i = 0; i < la; i++) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1; a += la; b += lb; continue; }
        int x = wlow(*a), y = wlow(*b); if (x != y) return x < y ? -1 : 1; a++; b++; }
    return *a ? 1 : *b ? -1 : 0; }
static int wcin(const uint16_t *t, uint16_t c) { for (; t && *t; t++) if (*t == c) return 1; return 0; }
W64(SHLWAPI, StrTrimW, int, uint16_t *s, const uint16_t *t) { int n = wl_(s), b = 0, e = n;
    while (b < e && wcin(t, s[b])) b++; while (e > b && wcin(t, s[e - 1])) e--; if (b == 0 && e == n) return 0; memmove(s, s + b, 2 * (e - b)); s[e - b] = 0; return 1; }
W64(SHLWAPI, PathIsDirectoryW, int, const uint16_t *p) { uint32_t a = w_KERNEL32_GetFileAttributesW(p); return a != ~0u && (a & 0x10) ? 0x10 : 0; }
W64(SHLWAPI, PathStripToRootW, int, uint16_t *p) { if (!p || !p[0]) return 0; if (p[1] == ':') { p[p[2] == '\\' ? 3 : 2] = 0; return 1; } if (p[0] == '\\' && p[1] == '\\') { int k = 2, s = 0; for (; p[k]; k++) if (p[k] == '\\' && ++s == 2) break; p[k] = 0; return 1; } if (p[0] == '\\') { p[1] = 0; return 1; } p[0] = 0; return 0; }
W64(SHLWAPI, PathGetCharTypeW, uint32_t, uint16_t c) { if (c == '\\' || c == '/') return 8; if (c == ':') return 8; if (c < 32 || c == '"' || c == '<' || c == '>' || c == '|') return 0; if (c == '*' || c == '?') return 4; return c >= 128 ? 7 : 7; }   /* GCT_LFNCHAR | GCT_SHORTCHAR | GCT_WILD, GCT_SEPARATOR */
W64(SHLWAPI, UrlIsW, int, const uint16_t *u, int k) { if (!u) return 0; char b[16]; nar(u, b, 16); if (k == 4 || k == 3) return !strncasecmp(b, "file:", 5); return strstr(b, ":") != 0 && strncasecmp(b, "file:", 5) != 0 && !(b[1] == ':'); }   /* URLIS_FILEURL / URLIS_URL */
W64(SHLWAPI, PathCompactPathW, int, void *dc, uint16_t *p, uint32_t px) { return 1; }   /* the path is left whole */
W64(SHLWAPI, SHAutoComplete, uint32_t, void *w, uint32_t f) { return 0; }
W64(SHLWAPI, StrFormatByteSizeW, uint16_t *, int64_t v, uint16_t *o, uint32_t n) { char b[64]; static const char *u[] = {"bytes", "KB", "MB", "GB", "TB", "PB"}; if (v < 1024) snprintf(b, 64, "%lld bytes", (long long)v); else { double d = (double)v; int i = 0; while (d >= 1024 && i < 5) { d /= 1024; i++; } snprintf(b, 64, d < 10 ? "%.2f %s" : d < 100 ? "%.1f %s" : "%.0f %s", d, u[i]); } uint32_t i = 0; for (; b[i] && i + 1 < n; i++) o[i] = (uint8_t)b[i]; if (n) o[i] = 0; return o; }
/* the old registry forms (RegOpenKeyW, RegQueryValueW, RegSetValueW, ...): w64/reg.c */
/* GDI: one mapping mode, MM_TEXT (one logical unit is one pixel), so the extents are 1 x 1 and stay so */
static int ext1(int32_t *o) { if (o) { o[0] = 1; o[1] = 1; } return 1; }
W64(gdi32, GetMapMode, int, void *dc) { return 1; }
W64(gdi32, SetViewportExtEx, int, void *dc, int x, int y, int32_t *o) { return ext1(o); }
W64(gdi32, SetWindowExtEx, int, void *dc, int x, int y, int32_t *o) { return ext1(o); }
W64(gdi32, GetViewportExtEx, int, void *dc, int32_t *o) { return ext1(o); }
W64(gdi32, GetWindowExtEx, int, void *dc, int32_t *o) { return ext1(o); }
W64(gdi32, ScaleViewportExtEx, int, void *dc, int a, int b, int c, int d, int32_t *o) { return ext1(o); }
W64(gdi32, ScaleWindowExtEx, int, void *dc, int a, int b, int c, int d, int32_t *o) { return ext1(o); }
W64(gdi32, GetLayout, uint32_t, void *dc) { return 0; }
static int g_pfm = 1; W64(gdi32, SetPolyFillMode, int, void *dc, int m) { int o = g_pfm; if (m == 1 || m == 2) g_pfm = m; return o; }
W64(gdi32, GetPolyFillMode, int, void *dc) { return g_pfm; }
/* no printers here: printing stops before it starts */
W64(gdi32, Escape, int, void *dc, int e, int n, const void *in, void *out) { return 0; }
W64(gdi32, AbortDoc, int, void *dc) { return -1; }
W64(gdi32, SetAbortProc, int, void *dc, void *f) { return -1; }
W64(gdi32, CopyMetaFileW, void *, void *m, const uint16_t *f) { err(120); return 0; }
/* user32 text helpers */
W64(user32, CharNextW, const uint16_t *, const uint16_t *s) { return s && *s ? s + 1 : s; }
W64(user32, CharPrevW, const uint16_t *, const uint16_t *b, const uint16_t *s) { return s > b ? s - 1 : b; }
W64(user32, CharNextA, const char *, const char *s) { return s && *s ? s + 1 : s; }
W64(user32, CharPrevA, const char *, const char *b, const char *s) { return s > b ? s - 1 : b; }
W64(user32, GetTabbedTextExtentW, uint32_t, void *dc, const uint16_t *s, int n, int nt, const int *t) { int32_t sz[2] = {0, 0}; if (n < 0) n = wl_(s); ((WINAPI64 int (*)(void *, const uint16_t *, int, int32_t *))w64_native_fn("gdi32.dll", "GetTextExtentPoint32W"))(dc, s, n, sz); return (uint32_t)sz[1] << 16 | (uint16_t)sz[0]; }
W64(user32, TabbedTextOutW, int32_t, void *dc, int x, int y, const uint16_t *s, int n, int nt, const int *t, int org) { if (n < 0) n = wl_(s); ((WINAPI64 int (*)(void *, int, int, const uint16_t *, int))w64_native_fn("gdi32.dll", "TextOutW"))(dc, x, y, s, n); return (int32_t)w_user32_GetTabbedTextExtentW(dc, s, n, nt, t); }
W64(user32, GrayStringW, int, void *dc, void *br, void *f, int64_t d, int n, int x, int y, int cx, int cy) { if (f) return 0; const uint16_t *s = (const uint16_t *)d; if (!s) return 0; if (n <= 0) n = wl_(s); ((WINAPI64 int (*)(void *, int, int, const uint16_t *, int))w64_native_fn("gdi32.dll", "TextOutW"))(dc, x, y, s, n); return 1; }
W64(user32, GetMenuCheckMarkDimensions, int32_t, void) { return 15 << 16 | 15; }
W64(user32, ReplyMessage, int, int64_t r) { return 0; }
W64(user32, WinHelpW, int, void *w, const uint16_t *f, uint32_t c, uint64_t d) { return 1; }
/* DDE (another program opening files in this one) never happens here; a packed parameter is the low word itself */
W64(user32, UnpackDDElParam, int, uint32_t m, int64_t lp, uint64_t *lo, uint64_t *hi) { if (lo) *lo = (uint64_t)lp; if (hi) *hi = 0; return 1; }
W64(user32, ReuseDDElParam, int64_t, int64_t lp, uint32_t mi, uint32_t mo, uint64_t lo, uint64_t hi) { return (int64_t)lo; }
W64(user32, PackDDElParam, int64_t, uint32_t m, uint64_t lo, uint64_t hi) { return (int64_t)lo; }
W64(user32, FreeDDElParam, int, uint32_t m, int64_t lp) { return 1; }
/* ---------------- what Qt 6's Windows platform plug-in calls while it makes its first windows: the per-monitor DPI
   forms answer as their plain forms (one scale, the window's), pointer input is the mouse */
#define UFN(name, T) ((WINAPI64 T)w64_native_fn("user32.dll", name))
W64(user32, GetSystemMetricsForDpi, int, int i, uint32_t dpi) { return UFN("GetSystemMetrics", int (*)(int))(i); }
