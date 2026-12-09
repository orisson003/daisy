/* DirectWrite (dwrite.dll) over CoreText: what DirectWriteForwarder and PresentationCore's text stack call.

   Objects are real COM objects (vtable first, IUnknown in slots 0-2, then dwrite.h's method order), because
   DirectWriteForwarder calls them through their vtables from compiled C++/CLI, and the engine (wpfgfx_draw.c) is
   handed an IDWriteFont pointer in every glyph run.

   - Factory: the system font collection, custom collections built through the caller's own collection and file loaders
     (WPF's font cache hands DWrite its font files this way), font file references (local paths, custom keys), font
     faces, the text analyzer.
   - Collection / family / font / face: the Mac's fonts, grouped by family name. "Segoe UI" (the Windows UI face WPF
     asks for everywhere) and its usual neighbours are the Mac's system UI font when the Mac has no font of that name.
   - Metrics come from the font's own OpenType tables (head, hhea, OS/2, post), read through CoreText, by the rule
     DWrite uses: OS/2 typo metrics when USE_TYPO_METRICS is set, else usWinAscent/usWinDescent, with the line gap that
     keeps hhea's line spacing. Glyph advances and bounds are CoreText's at a size of one em in design units, so a
     variable font's instance (the system UI font is one) reports its own widths.
   - Text analyzer: nominal glyphs (cmap) and design advances, one glyph per UTF-16 unit or surrogate pair. Shaping
     (ligatures, marks, complex scripts) is a later step and is not faked: a cluster that would need it is still mapped
     one to one.

   Not here yet: GetGlyphRunOutline, rendering params, text formats and layouts (WPF does not use them), AnalyzeBidi and
   AnalyzeLineBreakpoints (WPF has its own), font-face simulations (bold/oblique emboldening). */
#ifndef DAISY_W32
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "w64.h"

typedef int32_t HR;
typedef struct { uint32_t a; uint16_t b, c; uint8_t d[8]; } dguid;
#define E_NOTIMPL_ ((HR)0x80004001)
#define E_NOINTERFACE_ ((HR)0x80004002)
#define E_POINTER_ ((HR)0x80004003)
#define E_FAIL_ ((HR)0x80004005)
#define E_OUTOFMEMORY_ ((HR)0x8007000E)
#define E_INVALIDARG_ ((HR)0x80070057)
#define DWRITE_E_FILEFORMAT ((HR)0x88985000)
#define DWRITE_E_NOFONT ((HR)0x88985002)
#define DWRITE_E_FILENOTFOUND ((HR)0x88985003)
#define VT(o, i) ((*(void ***)(o))[i])
int w64_hpath(const char *, char *, int);

typedef struct { void **vt; int32_t ref; } dobj;
static int32_t ref_add(void *o) { return __atomic_add_fetch(&((dobj *)o)->ref, 1, __ATOMIC_SEQ_CST); }
static int32_t ref_sub(void *o) { return __atomic_sub_fetch(&((dobj *)o)->ref, 1, __ATOMIC_SEQ_CST); }
static void *mk(size_t n, void **vt) { dobj *o = calloc(1, n); if (o) { o->vt = vt; o->ref = 1; } return o; }
static void com_release(void *o) { if (o) GCALL(uint32_t, ((WINAPI64 uint32_t (*)(void *))VT(o, 2)), 1, o); }
static void com_addref(void *o) { if (o) GCALL(uint32_t, ((WINAPI64 uint32_t (*)(void *))VT(o, 1)), 1, o); }
static WINAPI64 uint32_t m_addref(void *t) { return (uint32_t)ref_add(t); }
static WINAPI64 HR m_notimpl(void *t) { return E_NOTIMPL_; }
static int geq(const dguid *a, const uint8_t *b) { return a && !memcmp(a, b, 16); }
#define IID(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) (const uint8_t[16]){(a) & 255, (a) >> 8 & 255, (a) >> 16 & 255, (uint32_t)(a) >> 24, (b) & 255, (b) >> 8, (c) & 255, (c) >> 8, d0, d1, d2, d3, d4, d5, d6, d7}
static const uint8_t *const IID_IUnknown_ = IID(0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46);
static HR qi(void *t, const dguid *iid, void **o, const uint8_t *a, const uint8_t *b) {
    if (!o) return E_POINTER_;
    *o = 0;
    if (geq(iid, IID_IUnknown_) || (a && geq(iid, a)) || (b && geq(iid, b))) { ref_add(t); *o = t; return 0; }
    return E_NOINTERFACE_;
}

/* ---------------------------------------------------------------- one font: CoreText and its tables */
typedef struct {   /* DWRITE_FONT_METRICS */
    uint16_t upem, ascent, descent; int16_t gap; uint16_t cap, xh; int16_t ulpos; uint16_t ulthick; int16_t stpos; uint16_t stthick;
} dmetrics;
typedef struct fdata {
    int32_t ref; CTFontRef ct;                 /* at a size of one em, so CoreText answers in design units */
    dmetrics m; uint32_t weight, stretch, style, glyphs, symbol;
    CFStringRef family, face, psname; char path[1024]; int sysui; uint32_t traits;
    CFDataRef data;                            /* the file's bytes when it came from a caller's loader */
    uint32_t index;
} fdata;
static fdata *fd_retain(fdata *f) { __atomic_add_fetch(&f->ref, 1, __ATOMIC_SEQ_CST); return f; }
static void fd_release(fdata *f) {
    if (!f || __atomic_sub_fetch(&f->ref, 1, __ATOMIC_SEQ_CST)) return;
    CFRelease(f->ct); if (f->family) CFRelease(f->family); if (f->face) CFRelease(f->face); if (f->psname) CFRelease(f->psname);
    if (f->data) CFRelease(f->data);
    free(f);
}
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static CFDataRef table(CTFontRef f, uint32_t tag) { return CTFontCopyTable(f, tag, kCTFontTableOptionNoOptions); }
#define TAG(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static void read_metrics(fdata *f) {
    CFDataRef head = table(f->ct, TAG('h', 'e', 'a', 'd')), hhea = table(f->ct, TAG('h', 'h', 'e', 'a')),
              os2 = table(f->ct, TAG('O', 'S', '/', '2')), post = table(f->ct, TAG('p', 'o', 's', 't'));
    dmetrics *m = &f->m;
    m->upem = head && CFDataGetLength(head) >= 54 ? be16(CFDataGetBytePtr(head) + 18) : (uint16_t)CTFontGetUnitsPerEm(f->ct);
    int asc = (int)CTFontGetAscent(f->ct), dsc = (int)CTFontGetDescent(f->ct), hgap = (int)CTFontGetLeading(f->ct);
    if (hhea && CFDataGetLength(hhea) >= 36) { const uint8_t *p = CFDataGetBytePtr(hhea); asc = (int16_t)be16(p + 4); dsc = -(int16_t)be16(p + 6); hgap = (int16_t)be16(p + 8); }
    m->ascent = (uint16_t)asc; m->descent = (uint16_t)dsc; m->gap = (int16_t)hgap;
    m->cap = (uint16_t)CTFontGetCapHeight(f->ct); m->xh = (uint16_t)CTFontGetXHeight(f->ct);
    f->weight = 400; f->stretch = 5; f->style = 0;
    if (os2 && CFDataGetLength(os2) >= 78) {
        const uint8_t *p = CFDataGetBytePtr(os2); uint16_t sel = be16(p + 62);
        f->weight = be16(p + 4) ? be16(p + 4) : 400; f->stretch = be16(p + 6) >= 1 && be16(p + 6) <= 9 ? be16(p + 6) : 5;
        f->style = sel & 0x200 ? 1 : sel & 1 ? 2 : 0;
        m->stthick = be16(p + 26); m->stpos = (int16_t)be16(p + 28);
        int typo_asc = (int16_t)be16(p + 68), typo_dsc = -(int16_t)be16(p + 70), typo_gap = (int16_t)be16(p + 72);
        int win_asc = be16(p + 74), win_dsc = be16(p + 76);
        if (sel & 0x80) { m->ascent = (uint16_t)typo_asc; m->descent = (uint16_t)typo_dsc; m->gap = (int16_t)typo_gap; }
        else if (win_asc || win_dsc) {   /* win metrics, with the gap that keeps hhea's line spacing */
            int g = asc + dsc + hgap - (win_asc + win_dsc);
            m->ascent = (uint16_t)win_asc; m->descent = (uint16_t)win_dsc; m->gap = (int16_t)(g > 0 ? g : 0);
        }
        /* cap and x height stay CoreText's: for a variable font's instance it applies the metrics variations (MVAR),
           where OS/2 holds only the default instance's */
    }
    if (post && CFDataGetLength(post) >= 16) { const uint8_t *p = CFDataGetBytePtr(post); m->ulpos = (int16_t)be16(p + 8); m->ulthick = be16(p + 10); }
    if (!m->ulthick) { m->ulthick = (uint16_t)(m->upem / 14); m->ulpos = (int16_t)-(m->upem / 10); }
    if (!m->stthick) { m->stthick = m->ulthick; m->stpos = (int16_t)(m->xh / 2); }
    CTFontSymbolicTraits tr = CTFontGetSymbolicTraits(f->ct); f->traits = tr;
    if (tr & kCTFontTraitBold && f->weight < 600) f->weight = 700;   /* a bold instance of a variable font keeps the default's OS/2 */
    if (tr & kCTFontTraitItalic && !f->style) f->style = 2;
    f->glyphs = (uint32_t)CTFontGetGlyphCount(f->ct);
    CFDataRef cmap = table(f->ct, TAG('c', 'm', 'a', 'p'));   /* a (3, 0) symbol subtable marks a symbol font */
    if (cmap && CFDataGetLength(cmap) >= 4) {
        const uint8_t *p = CFDataGetBytePtr(cmap); long n = CFDataGetLength(cmap); uint16_t k = be16(p + 2);
        for (uint16_t i = 0; i < k && 4 + 8 * (i + 1) <= n; i++) if (be16(p + 4 + 8 * i) == 3 && be16(p + 6 + 8 * i) == 0) f->symbol = 1;
    }
    if (cmap) CFRelease(cmap);
    if (head) CFRelease(head);
    if (hhea) CFRelease(hhea);
    if (os2) CFRelease(os2);
    if (post) CFRelease(post);
}
/* A font with an optical-size axis (the Mac's system UI font) changes its shapes and widths with the point size when
   CoreText picks the size automatically. DWrite's metrics are one set of design units for every size, and WPF lays out
   with them, so the axis is pinned once, at the 12-point optical size, for the metrics and
   for drawing alike: the glyphs drawn then have exactly the advances the layout used */
static CTFontDescriptorRef pinned(CTFontDescriptorRef d) {
    CTFontRef probe = CTFontCreateWithFontDescriptor(d, 12, 0); if (!probe) return CFRetain(d);
    CFArrayRef axes = CTFontCopyVariationAxes(probe); int has = 0; const int opsz = 0x6F70737A;
    for (CFIndex i = 0; axes && i < CFArrayGetCount(axes); i++) {
        CFNumberRef id = CFDictionaryGetValue(CFArrayGetValueAtIndex(axes, i), kCTFontVariationAxisIdentifierKey); int v = 0;
        if (id && CFNumberGetValue(id, kCFNumberIntType, &v) && v == opsz) has = 1;
    }
    if (axes) CFRelease(axes);
    CTFontDescriptorRef out = 0;
    if (has) {   /* kCTFontOpticalSizeAttribute: a number fixes the optical size whatever the point size */
        double pt = 12; CFNumberRef v = CFNumberCreate(0, kCFNumberDoubleType, &pt);
        const void *k[] = {kCTFontOpticalSizeAttribute}, *vv[] = {v};
        CFDictionaryRef at = CFDictionaryCreate(0, k, vv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        out = CTFontDescriptorCreateCopyWithAttributes(d, at); CFRelease(at); CFRelease(v);
    }
    CFRelease(probe);
    return out ? out : CFRetain(d);
}
static fdata *fd_new(CTFontDescriptorRef d0, CFStringRef family, int sysui) {
    fdata *f = calloc(1, sizeof *f); if (!f) return 0;
    f->ref = 1;
    CTFontDescriptorRef d = pinned(d0);
    CTFontRef probe = CTFontCreateWithFontDescriptor(d, 0, 0); unsigned upem = probe ? CTFontGetUnitsPerEm(probe) : 2048;
    f->ct = CTFontCreateWithFontDescriptor(d, upem ? upem : 2048, 0);
    if (probe) CFRelease(probe);
    CFRelease(d);
    if (!f->ct) { free(f); return 0; }
    f->family = family ? CFRetain(family) : CTFontCopyFamilyName(f->ct);
    f->face = CTFontCopyName(f->ct, kCTFontStyleNameKey); f->psname = CTFontCopyPostScriptName(f->ct); f->sysui = sysui;
    CFURLRef u = CTFontCopyAttribute(f->ct, kCTFontURLAttribute);
    if (u) { CFURLGetFileSystemRepresentation(u, 1, (uint8_t *)f->path, sizeof f->path); CFRelease(u); }
    read_metrics(f); return f;
}

/* ---------------------------------------------------------------- localized strings */
typedef struct { CFStringRef locale, text; } lstr;
typedef struct { void **vt; int32_t ref; uint32_t n; lstr *s; } dstrings;
static WINAPI64 HR ls_qi(void *t, const dguid *iid, void **o) { return qi(t, iid, o, IID(0x08256209, 0x099a, 0x4b34, 0xb8, 0x6d, 0xc2, 0x2b, 0x11, 0x0e, 0x77, 0x71), 0); }
static WINAPI64 uint32_t ls_release(dstrings *t) {
    int32_t r = ref_sub(t);
    if (!r) { for (uint32_t i = 0; i < t->n; i++) { CFRelease(t->s[i].locale); CFRelease(t->s[i].text); } free(t->s); free(t); }
    return (uint32_t)r;
}
static WINAPI64 uint32_t ls_count(dstrings *t) { return t->n; }
static CFStringRef cfw(const uint16_t *s) { size_t n = 0; while (s && s[n]) n++; return CFStringCreateWithCharacters(0, s, (CFIndex)n); }
static WINAPI64 HR ls_find(dstrings *t, const uint16_t *name, uint32_t *idx, int32_t *exists) {
    if (!idx || !exists) return E_INVALIDARG_;
    CFStringRef n = cfw(name); *idx = 0xffffffffu; *exists = 0;
    for (uint32_t i = 0; i < t->n; i++) if (CFStringCompare(t->s[i].locale, n, kCFCompareCaseInsensitive) == kCFCompareEqualTo) { *idx = i; *exists = 1; break; }
    CFRelease(n); return 0;
}
static HR ls_len(CFStringRef s, uint32_t *len) { if (!len) return E_INVALIDARG_; *len = (uint32_t)CFStringGetLength(s); return 0; }
static HR ls_copy(CFStringRef s, uint16_t *b, uint32_t size) {
    CFIndex n = CFStringGetLength(s); if (!b || size < (uint32_t)n + 1) return (HR)0x8007007A;   /* E_NOT_SUFFICIENT_BUFFER */
    CFStringGetCharacters(s, CFRangeMake(0, n), b); b[n] = 0; return 0;
}
static WINAPI64 HR ls_loclen(dstrings *t, uint32_t i, uint32_t *n) { return i < t->n ? ls_len(t->s[i].locale, n) : E_INVALIDARG_; }
static WINAPI64 HR ls_loc(dstrings *t, uint32_t i, uint16_t *b, uint32_t sz) { return i < t->n ? ls_copy(t->s[i].locale, b, sz) : E_INVALIDARG_; }
static WINAPI64 HR ls_strlen(dstrings *t, uint32_t i, uint32_t *n) { return i < t->n ? ls_len(t->s[i].text, n) : E_INVALIDARG_; }
static WINAPI64 HR ls_str(dstrings *t, uint32_t i, uint16_t *b, uint32_t sz) { return i < t->n ? ls_copy(t->s[i].text, b, sz) : E_INVALIDARG_; }
static void *ls_vt[] = {ls_qi, m_addref, ls_release, ls_count, ls_find, ls_loclen, ls_loc, ls_strlen, ls_str};
static void ls_add(dstrings *s, const char *locale, CFStringRef text) {
    for (uint32_t i = 0; i < s->n; i++) if (CFStringCompare(s->s[i].text, text, 0) == kCFCompareEqualTo && !strcmp(locale, "en-us")) return;
    lstr *n = realloc(s->s, (s->n + 1) * sizeof *n); if (!n) return;
    s->s = n; n[s->n].locale = CFStringCreateWithCString(0, locale, kCFStringEncodingUTF8); n[s->n].text = CFRetain(text); s->n++;
}
static dstrings *ls_one(CFStringRef text) { dstrings *s = mk(sizeof *s, ls_vt); if (s && text) ls_add(s, "en-us", text); return s; }
/* every string of one name ID in a font's 'name' table (Windows and Unicode platforms), en-us first */
static const struct { uint16_t lcid; const char *name; } lcids[] = {{0x409, "en-us"}, {0x407, "de-de"}, {0x40c, "fr-fr"}, {0x410, "it-it"},
    {0x411, "ja-jp"}, {0x412, "ko-kr"}, {0x804, "zh-cn"}, {0x404, "zh-tw"}, {0x419, "ru-ru"}, {0x40a, "es-es"}, {0x416, "pt-br"}, {0x413, "nl-nl"}};
static dstrings *name_strings(CTFontRef f, uint16_t id) {
    dstrings *s = mk(sizeof *s, ls_vt); if (!s) return 0;
    CFDataRef t = table(f, TAG('n', 'a', 'm', 'e'));
    if (t && CFDataGetLength(t) >= 6) {
        const uint8_t *p = CFDataGetBytePtr(t); long n = CFDataGetLength(t); uint16_t cnt = be16(p + 2), off = be16(p + 4);
        for (int pass = 0; pass < 2; pass++)
            for (uint16_t i = 0; i < cnt && 6 + 12 * (i + 1) <= n; i++) {
                const uint8_t *r = p + 6 + 12 * i; uint16_t plat = be16(r), lang = be16(r + 4), nid = be16(r + 6), len = be16(r + 8), o = be16(r + 10);
                if (nid != id || plat != 3 || off + o + len > n || ((lang == 0x409) != (pass == 0))) continue;
                UniChar u[512]; int k = 0; for (int j = 0; j + 1 < len && k < 512; j += 2) u[k++] = be16(p + off + o + j);
                CFStringRef str = CFStringCreateWithCharacters(0, u, k); const char *loc = 0;
                for (size_t q = 0; q < sizeof lcids / sizeof *lcids; q++) if (lcids[q].lcid == lang) loc = lcids[q].name;
                if (loc) ls_add(s, loc, str);
                CFRelease(str);
            }
    }
    if (t) CFRelease(t);
    return s;
}

/* ---------------------------------------------------------------- collections and families */
typedef struct { CFStringRef name; fdata **f; uint32_t n; } fam;
typedef struct dcoll { void **vt; int32_t ref; fam *fam; uint32_t n; int system; } dcoll;
typedef struct { void **vt; int32_t ref; dcoll *c; uint32_t fi; fdata **sub; uint32_t nsub; } dfamily;   /* also IDWriteFontList */
/* sims: DWRITE_FONT_SIMULATIONS, BOLD 1 and OBLIQUE 2, when the family has no real bold or italic face to give */
typedef struct { void **vt; int32_t ref; dcoll *c; uint32_t fi; fdata *f; uint32_t sims; } dfont;
typedef struct { void **vt; int32_t ref; fdata *f; uint32_t sims; } dface;

static void *coll_vt[], *fam_vt[], *list_vt[], *font_vt[], *face_vt[];
static dfont *font_new(dcoll *c, uint32_t fi, fdata *f) { dfont *o = mk(sizeof *o, font_vt); if (!o) return 0; o->c = c; o->fi = fi; o->f = fd_retain(f); if (c) ref_add(c); return o; }
static dface *face_new(fdata *f) { dface *o = mk(sizeof *o, face_vt); if (o) o->f = fd_retain(f); return o; }
static dface *face_sim(fdata *f, uint32_t sims) { dface *o = face_new(f); if (o) o->sims = sims; return o; }

static void coll_add(dcoll *c, CFStringRef name, fdata *f) {
    for (uint32_t i = 0; i < c->n; i++) if (CFStringCompare(c->fam[i].name, name, kCFCompareCaseInsensitive) == kCFCompareEqualTo) {
        fdata **g = realloc(c->fam[i].f, (c->fam[i].n + 1) * sizeof *g); if (!g) return; c->fam[i].f = g; g[c->fam[i].n++] = f; return;
    }
    fam *g = realloc(c->fam, (c->n + 1) * sizeof *g); if (!g) return;
    c->fam = g; g[c->n].name = CFRetain(name); g[c->n].f = malloc(sizeof(fdata *)); g[c->n].f[0] = f; g[c->n].n = 1; c->n++;
}
/* Windows faces a program names that a Mac may not have: the Mac's system UI font stands in for the UI faces */
static const char *const ui_aliases[] = {"Segoe UI", "Segoe UI Variable", "Segoe UI Variable Display", "Segoe UI Variable Text", "Global User Interface"};
static void add_sysui(dcoll *c, const char *name) {
    CFStringRef n = CFStringCreateWithCString(0, name, kCFStringEncodingUTF8);
    for (uint32_t i = 0; i < c->n; i++) if (CFStringCompare(c->fam[i].name, n, kCFCompareCaseInsensitive) == kCFCompareEqualTo) { CFRelease(n); return; }
    CTFontRef base = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, 0, 0);
    if (base) {
        CTFontSymbolicTraits want[4] = {0, kCTFontTraitBold, kCTFontTraitItalic, kCTFontTraitBold | kCTFontTraitItalic};
        for (int k = 0; k < 4; k++) {
            CTFontRef v = k ? CTFontCreateCopyWithSymbolicTraits(base, 0, 0, want[k], want[k]) : CFRetain(base);
            if (!v) continue;
            CTFontDescriptorRef d = CTFontCopyFontDescriptor(v); fdata *f = fd_new(d, n, 1);
            if (f) coll_add(c, n, f);
            CFRelease(d); CFRelease(v);
        }
        CFRelease(base);
    }
    CFRelease(n);
}
static dcoll *g_system; static pthread_mutex_t g_sysm = PTHREAD_MUTEX_INITIALIZER;
static dcoll *system_collection(void) {
    pthread_mutex_lock(&g_sysm);
    if (!g_system && (g_system = mk(sizeof *g_system, coll_vt))) {
        g_system->system = 1; g_system->ref = 1 << 30;   /* lives for the process */
        CTFontCollectionRef all = CTFontCollectionCreateFromAvailableFonts(0);
        CFArrayRef ds = all ? CTFontCollectionCreateMatchingFontDescriptors(all) : 0;
        for (CFIndex i = 0; ds && i < CFArrayGetCount(ds); i++) {
            CTFontDescriptorRef d = CFArrayGetValueAtIndex(ds, i);
            CFStringRef famname = CTFontDescriptorCopyAttribute(d, kCTFontFamilyNameAttribute);
            if (famname && CFStringGetLength(famname) && CFStringGetCharacterAtIndex(famname, 0) != '.') {
                fdata *f = fd_new(d, famname, 0); if (f) coll_add(g_system, famname, f);
            }
            if (famname) CFRelease(famname);
        }
        if (ds) CFRelease(ds);
        if (all) CFRelease(all);
        for (size_t k = 0; k < sizeof ui_aliases / sizeof *ui_aliases; k++) add_sysui(g_system, ui_aliases[k]);
    }
    pthread_mutex_unlock(&g_sysm);
    return g_system;
}

static WINAPI64 HR coll_qi(void *t, const dguid *iid, void **o) { return qi(t, iid, o, IID(0xa84cee02, 0x3eea, 0x4eee, 0xa8, 0x27, 0x87, 0xc1, 0xa0, 0x2a, 0x0f, 0xcc), 0); }
static WINAPI64 uint32_t coll_release(dcoll *t) {
    int32_t r = ref_sub(t);
    if (!r && !t->system) {
        for (uint32_t i = 0; i < t->n; i++) { CFRelease(t->fam[i].name); for (uint32_t k = 0; k < t->fam[i].n; k++) fd_release(t->fam[i].f[k]); free(t->fam[i].f); }
        free(t->fam); free(t);
    }
    return (uint32_t)r;
}
static WINAPI64 uint32_t coll_count(dcoll *t) { return t->n; }
static WINAPI64 HR coll_family(dcoll *t, uint32_t i, void **o) {
    if (!o) return E_INVALIDARG_;
    *o = 0; if (i >= t->n) return E_INVALIDARG_;
    dfamily *f = mk(sizeof *f, fam_vt); if (!f) return E_OUTOFMEMORY_;
    f->c = t; f->fi = i; ref_add(t); *o = f; return 0;
}
static WINAPI64 HR coll_find(dcoll *t, const uint16_t *name, uint32_t *idx, int32_t *exists) {
    if (!name || !idx || !exists) return E_INVALIDARG_;
    CFStringRef n = cfw(name); *idx = 0xffffffffu; *exists = 0;
    for (uint32_t i = 0; i < t->n; i++) if (CFStringCompare(t->fam[i].name, n, kCFCompareCaseInsensitive) == kCFCompareEqualTo) { *idx = i; *exists = 1; break; }
    CFRelease(n); return 0;
}
static WINAPI64 HR coll_from_face(dcoll *t, dface *face, void **o) {
    if (!face || !o) return E_INVALIDARG_;
    *o = 0;
    for (uint32_t i = 0; i < t->n; i++) for (uint32_t k = 0; k < t->fam[i].n; k++)
        if (t->fam[i].f[k] == face->f || (t->fam[i].f[k]->psname && face->f->psname && CFEqual(t->fam[i].f[k]->psname, face->f->psname))) { *o = font_new(t, i, t->fam[i].f[k]); return *o ? 0 : E_OUTOFMEMORY_; }
    return DWRITE_E_NOFONT;
}
static void *coll_vt[] = {coll_qi, m_addref, coll_release, coll_count, coll_family, coll_find, coll_from_face};

/* a family is also the IDWriteFontList of all its fonts; GetMatchingFonts hands back a list of a subset */
static fdata **fam_fonts(dfamily *t, uint32_t *n) { if (t->sub) { *n = t->nsub; return t->sub; } *n = t->c->fam[t->fi].n; return t->c->fam[t->fi].f; }
static WINAPI64 HR fam_qi(void *t, const dguid *iid, void **o) {
    return qi(t, iid, o, IID(0xda20d8ef, 0x812a, 0x4c43, 0x98, 0x02, 0x62, 0xec, 0x4a, 0xbd, 0x7a, 0xdd), IID(0x1a0d8438, 0x1d97, 0x4ec1, 0xae, 0xf9, 0xa2, 0xfb, 0x86, 0xed, 0x6a, 0xcb));
}
static WINAPI64 uint32_t fam_release(dfamily *t) { int32_t r = ref_sub(t); if (!r) { coll_release(t->c); free(t->sub); free(t); } return (uint32_t)r; }
static WINAPI64 HR fam_collection(dfamily *t, void **o) { if (!o) return E_INVALIDARG_; ref_add(t->c); *o = t->c; return 0; }
static WINAPI64 uint32_t fam_count(dfamily *t) { uint32_t n; fam_fonts(t, &n); return n; }
static WINAPI64 HR fam_font(dfamily *t, uint32_t i, void **o) {
    uint32_t n; fdata **f = fam_fonts(t, &n); if (!o) return E_INVALIDARG_;
    *o = 0; if (i >= n) return E_INVALIDARG_;
    *o = font_new(t->c, t->fi, f[i]); return *o ? 0 : E_OUTOFMEMORY_;
}
static WINAPI64 HR fam_names(dfamily *t, void **o) {
    if (!o) return E_INVALIDARG_;
    fdata *f = t->c->fam[t->fi].f[0]; dstrings *s;
    /* a stand-in family answers with the name it was asked by; a real one with its font's own localized names */
    if (f->sysui) s = ls_one(t->c->fam[t->fi].name);
    else { s = name_strings(f->ct, 16); if (s && !s->n) { ls_release(s); s = name_strings(f->ct, 1); } if (s && !s->n) ls_add(s, "en-us", t->c->fam[t->fi].name); }
    *o = s; return s ? 0 : E_OUTOFMEMORY_;
}
/* the font nearest a requested weight, stretch and style, by DWrite's order: stretch, then style, then weight */
static int distance(fdata *f, uint32_t w, uint32_t st, uint32_t sy) {
    int ds = abs((int)f->stretch - (int)st), dy = f->style == sy ? 0 : (sy && f->style) ? 1 : 2;
    int dw = (int)f->weight - (int)w; if (dw < 0) dw = -dw * 2 + (w <= 500 ? 1 : 0);   /* lighter is farther for regular text */
    return ds * 100000 + dy * 10000 + dw;
}
static WINAPI64 HR fam_first(dfamily *t, uint32_t w, uint32_t st, uint32_t sy, void **o) {
    uint32_t n; fdata **f = fam_fonts(t, &n); if (!o) return E_INVALIDARG_;
    *o = 0; if (!n) return DWRITE_E_NOFONT;
    uint32_t best = 0; for (uint32_t i = 1; i < n; i++) if (distance(f[i], w, st, sy) < distance(f[best], w, st, sy)) best = i;
    dfont *r = font_new(t->c, t->fi, f[best]); if (!r) return E_OUTOFMEMORY_;
    /* DWrite's rule: a bold request (600+) met by a face of 500 or lighter is emboldened; an italic or oblique request
       met by an upright face is slanted */
    if (w >= 600 && f[best]->weight <= 500) r->sims |= 1;
    if (sy && !f[best]->style) r->sims |= 2;
    *o = r; return 0;
}
static WINAPI64 HR fam_matching(dfamily *t, uint32_t w, uint32_t st, uint32_t sy, void **o) {
    uint32_t n; fdata **f = fam_fonts(t, &n); if (!o) return E_INVALIDARG_;
    dfamily *l = mk(sizeof *l, list_vt); if (!l) return E_OUTOFMEMORY_;
    l->c = t->c; l->fi = t->fi; ref_add(t->c); l->sub = malloc((n ? n : 1) * sizeof *l->sub); l->nsub = n;
    memcpy(l->sub, f, n * sizeof *f);
    for (uint32_t i = 1; i < n; i++) for (uint32_t j = i; j > 0 && distance(l->sub[j], w, st, sy) < distance(l->sub[j - 1], w, st, sy); j--) { fdata *x = l->sub[j]; l->sub[j] = l->sub[j - 1]; l->sub[j - 1] = x; }
    *o = l; return 0;
}
static void *fam_vt[] = {fam_qi, m_addref, fam_release, fam_collection, fam_count, fam_font, fam_names, fam_first, fam_matching};
static void *list_vt[] = {fam_qi, m_addref, fam_release, fam_collection, fam_count, fam_font};

/* ---------------------------------------------------------------- IDWriteFont */
static WINAPI64 HR font_qi(void *t, const dguid *iid, void **o) { return qi(t, iid, o, IID(0xacd16696, 0x8c14, 0x4f5d, 0x87, 0x7e, 0xfe, 0x3f, 0xc1, 0xd3, 0x27, 0x37), 0); }
static WINAPI64 uint32_t font_release(dfont *t) { int32_t r = ref_sub(t); if (!r) { fd_release(t->f); if (t->c) coll_release(t->c); free(t); } return (uint32_t)r; }
static WINAPI64 HR font_family(dfont *t, void **o) { if (!o) return E_INVALIDARG_; *o = 0; return t->c ? coll_family(t->c, t->fi, o) : DWRITE_E_NOFONT; }
static WINAPI64 uint32_t font_weight(dfont *t) { return t->f->weight; }
static WINAPI64 uint32_t font_stretch(dfont *t) { return t->f->stretch; }
static WINAPI64 uint32_t font_style(dfont *t) { return t->f->style; }
static WINAPI64 int32_t font_symbol(dfont *t) { return (int32_t)t->f->symbol; }
static WINAPI64 HR font_facenames(dfont *t, void **o) {
    if (!o) return E_INVALIDARG_;
    dstrings *s = t->f->sysui ? ls_one(0) : name_strings(t->f->ct, 17);
    if (s && !s->n) { if (!t->f->sysui) { ls_release(s); s = name_strings(t->f->ct, 2); } }
    if (s && !s->n && t->f->face) ls_add(s, "en-us", t->f->face);
    if (s && !s->n) { CFStringRef r = CFSTR("Regular"); ls_add(s, "en-us", r); }
    *o = s; return s ? 0 : E_OUTOFMEMORY_;
}
/* DWRITE_INFORMATIONAL_STRING_ID -> name table ID */
static const uint16_t info_ids[] = {0xffff, 0, 5, 7, 8, 9, 12, 10, 11, 13, 14, 1, 2, 16, 17, 19, 4, 6, 20, 0xffff, 0xffff};
static WINAPI64 HR font_info(dfont *t, uint32_t id, void **o, int32_t *exists) {
    if (!o || !exists) return E_INVALIDARG_;
    *o = 0; *exists = 0;
    if (id >= sizeof info_ids / sizeof *info_ids || info_ids[id] == 0xffff) return 0;
    dstrings *s = name_strings(t->f->ct, info_ids[id]);
    if (s && !s->n && t->f->sysui && (id == 11 || id == 13)) ls_add(s, "en-us", t->f->family);
    if (s && s->n) { *o = s; *exists = 1; } else if (s) ls_release(s);
    return 0;
}
static WINAPI64 uint32_t font_sims(dfont *t) { return t->sims; }
static WINAPI64 void font_metrics(dfont *t, dmetrics *m) { if (m) *m = t->f->m; }
static WINAPI64 HR font_has(dfont *t, uint32_t cp, int32_t *o) {
    if (!o) return E_INVALIDARG_;
    UniChar u[2]; CGGlyph g[2] = {0}; int n = cp > 0xffff ? 2 : 1;
    if (n == 2) { u[0] = (UniChar)(0xd800 + ((cp - 0x10000) >> 10)); u[1] = (UniChar)(0xdc00 + (cp & 0x3ff)); } else u[0] = (UniChar)cp;
    *o = CTFontGetGlyphsForCharacters(t->f->ct, u, g, n) && g[0]; return 0;
}
static WINAPI64 HR font_face(dfont *t, void **o) { if (!o) return E_INVALIDARG_; *o = face_sim(t->f, t->sims); return *o ? 0 : E_OUTOFMEMORY_; }
static void *font_vt[] = {font_qi, m_addref, font_release, font_family, font_weight, font_stretch, font_style, font_symbol, font_facenames,
    font_info, font_sims, font_metrics, font_has, font_face};

/* ---------------------------------------------------------------- font files and the local loader */
typedef struct { void **vt; int32_t ref; } dloader;
typedef struct { void **vt; int32_t ref; uint8_t *key; uint32_t nkey; void *loader; fdata *f; } dfile;
typedef struct { void **vt; int32_t ref; CFDataRef d; } dstream;
static WINAPI64 HR st_qi(void *t, const dguid *iid, void **o) { return qi(t, iid, o, IID(0x6d4865fe, 0x0ab8, 0x4d91, 0x8f, 0x62, 0x5d, 0xd6, 0xbe, 0x34, 0xa3, 0xe0), 0); }
static WINAPI64 uint32_t st_release(dstream *t) { int32_t r = ref_sub(t); if (!r) { CFRelease(t->d); free(t); } return (uint32_t)r; }
static WINAPI64 HR st_read(dstream *t, const void **start, uint64_t off, uint64_t size, void **ctx) {
    if (!start || !ctx) return E_INVALIDARG_;
    *ctx = 0; if (off + size > (uint64_t)CFDataGetLength(t->d)) return E_FAIL_;
    *start = CFDataGetBytePtr(t->d) + off; return 0;
}
static WINAPI64 void st_unread(dstream *t, void *ctx) { }
static WINAPI64 HR st_size(dstream *t, uint64_t *n) { if (!n) return E_INVALIDARG_; *n = (uint64_t)CFDataGetLength(t->d); return 0; }
static WINAPI64 HR st_time(dstream *t, uint64_t *n) { if (!n) return E_INVALIDARG_; *n = 0; return 0; }
static void *st_vt[] = {st_qi, m_addref, st_release, st_read, st_unread, st_size, st_time};
/* the local loader's key is the font's Mac path in UTF-16, terminator included */
static CFDataRef read_path(const char *p) {
    CFURLRef u = CFURLCreateFromFileSystemRepresentation(0, (const uint8_t *)p, (CFIndex)strlen(p), 0);
    CFReadStreamRef rs = u ? CFReadStreamCreateWithFile(0, u) : 0; CFMutableDataRef d = 0;
    if (rs && CFReadStreamOpen(rs)) { d = CFDataCreateMutable(0, 0); uint8_t b[65536]; CFIndex k; while ((k = CFReadStreamRead(rs, b, sizeof b)) > 0) CFDataAppendBytes(d, b, k); CFReadStreamClose(rs); }
    if (rs) CFRelease(rs);
    if (u) CFRelease(u);
    return d;
}
static void key_path(const void *key, uint32_t n, char *p, int cap) {
    const uint16_t *k = key; size_t m = 0; char w[1024];
    for (uint32_t i = 0; i < n / 2 && k[i] && m + 4 < sizeof w; i++) {
        uint16_t c = k[i];
        if (c < 0x80) w[m++] = (char)c;
        else if (c < 0x800) { w[m++] = (char)(0xc0 | c >> 6); w[m++] = (char)(0x80 | (c & 63)); }
        else { w[m++] = (char)(0xe0 | c >> 12); w[m++] = (char)(0x80 | (c >> 6 & 63)); w[m++] = (char)(0x80 | (c & 63)); }
    }
    w[m] = 0;
    if (w[0] == '/' || w64_hpath(w, p, cap) <= 0) snprintf(p, cap, "%s", w);
}
static WINAPI64 HR ll_qi(void *t, const dguid *iid, void **o) {
    return qi(t, iid, o, IID(0x727cad4e, 0xd6af, 0x4c9e, 0x8a, 0x08, 0xd6, 0x95, 0xb1, 0x1c, 0xaa, 0x49), IID(0xb2d9f3ec, 0xc9fe, 0x4a11, 0xa2, 0xec, 0xd8, 0x62, 0x08, 0xf7, 0xc0, 0xa2));
}
static WINAPI64 uint32_t ll_release(dloader *t) { return 1; }   /* one loader for the process */
static WINAPI64 HR ll_stream(dloader *t, const void *key, uint32_t n, void **o) {
    if (!o) return E_INVALIDARG_;
    char p[1024]; key_path(key, n, p, sizeof p); CFDataRef d = read_path(p);
    *o = 0; if (!d) return DWRITE_E_FILENOTFOUND;
    dstream *s = mk(sizeof *s, st_vt); if (!s) { CFRelease(d); return E_OUTOFMEMORY_; }
    s->d = d; *o = s; return 0;
}
static WINAPI64 HR ll_pathlen(dloader *t, const void *key, uint32_t n, uint32_t *len) {
    if (!len) return E_INVALIDARG_;
    uint32_t k = 0; const uint16_t *w = key; while (k < n / 2 && w[k]) k++;
    *len = k; return 0;
}
static WINAPI64 HR ll_path(dloader *t, const void *key, uint32_t n, uint16_t *b, uint32_t cap) {
    uint32_t len; ll_pathlen(t, key, n, &len);
    if (!b || cap < len + 1) return (HR)0x8007007A;
    memcpy(b, key, len * 2); b[len] = 0; return 0;
}
static WINAPI64 HR ll_time(dloader *t, const void *key, uint32_t n, uint64_t *ft) { if (!ft) return E_INVALIDARG_; *ft = 0; return 0; }
static void *ll_vt[] = {ll_qi, m_addref, ll_release, ll_stream, ll_pathlen, ll_path, ll_time};
static dloader g_local = {ll_vt, 1};

static WINAPI64 HR file_qi(void *t, const dguid *iid, void **o) { return qi(t, iid, o, IID(0x739d886a, 0xcef5, 0x47dc, 0x87, 0x69, 0x1a, 0x8b, 0x41, 0xbe, 0xbb, 0xb0), 0); }
static WINAPI64 uint32_t file_release(dfile *t) { int32_t r = ref_sub(t); if (!r) { free(t->key); com_release(t->loader); if (t->f) fd_release(t->f); free(t); } return (uint32_t)r; }
static WINAPI64 HR file_key(dfile *t, const void **k, uint32_t *n) { if (!k || !n) return E_INVALIDARG_; *k = t->key; *n = t->nkey; return 0; }
static WINAPI64 HR file_loader(dfile *t, void **o) { if (!o) return E_INVALIDARG_; com_addref(t->loader); *o = t->loader; return 0; }
/* the file's bytes, from its loader's stream (a caller's loader, or the local one) */
static CFDataRef file_bytes(dfile *t) {
    void *st = 0; HR hr = GCALL(HR, ((WINAPI64 HR (*)(void *, const void *, uint32_t, void **))VT(t->loader, 3)), 4, t->loader, t->key, t->nkey, &st);
    if (hr || !st) return 0;
    uint64_t n = 0; CFDataRef d = 0;
    if (!GCALL(HR, ((WINAPI64 HR (*)(void *, uint64_t *))VT(st, 5)), 2, st, &n) && n && n < (1u << 30)) {
        const void *p = 0; void *ctx = 0;
        if (!GCALL(HR, ((WINAPI64 HR (*)(void *, const void **, uint64_t, uint64_t, void **))VT(st, 3)), 5, st, &p, 0, n, &ctx) && p) {
            d = CFDataCreate(0, p, (CFIndex)n);
            GCALL(int, ((WINAPI64 void (*)(void *, void *))VT(st, 4)), 2, st, ctx);
        }
    }
    com_release(st); return d;
}
/* Analyze(isSupported, fileType, faceType, numberOfFaces): OpenType (TrueType or CFF), or a collection */
static WINAPI64 HR file_analyze(dfile *t, int32_t *ok, uint32_t *ftype, uint32_t *face, uint32_t *nfaces) {
    if (!ok || !ftype || !nfaces) return E_INVALIDARG_;
    CFDataRef d = file_bytes(t); *ok = 0; *ftype = 0; *nfaces = 0; if (face) *face = 0;
    if (d && CFDataGetLength(d) >= 12) {
        const uint8_t *p = CFDataGetBytePtr(d); uint32_t tag = be32(p);
        if (tag == TAG('t', 't', 'c', 'f')) { *ok = 1; *ftype = 4; *nfaces = be32(p + 8); if (face) *face = 2; }
        else if (tag == 0x00010000 || tag == TAG('t', 'r', 'u', 'e')) { *ok = 1; *ftype = 3; *nfaces = 1; if (face) *face = 1; }
        else if (tag == TAG('O', 'T', 'T', 'O')) { *ok = 1; *ftype = 1; *nfaces = 1; if (face) *face = 0; }
    }
    if (d) CFRelease(d);
    return 0;
}
static void *file_vt[] = {file_qi, m_addref, file_release, file_key, file_loader, file_analyze};
static dfile *file_new(const void *key, uint32_t n, void *loader) {
    dfile *f = mk(sizeof *f, file_vt); if (!f) return 0;
    f->key = malloc(n ? n : 1); memcpy(f->key, key, n); f->nkey = n; f->loader = loader; com_addref(loader); return f;
}
static dfile *file_for(fdata *fd) {   /* the file behind a font, keyed by its path for the local loader */
    uint16_t k[1024]; size_t n = 0; const char *p = fd->path;
    while (*p && n < 1023) { uint32_t c = (uint8_t)*p++; if (c >= 0xe0 && p[0] && p[1]) { c = (c & 15) << 12 | (p[0] & 63) << 6 | (p[1] & 63); p += 2; } else if (c >= 0xc0 && p[0]) { c = (c & 31) << 6 | (*p++ & 63); } k[n++] = (uint16_t)c; }
    k[n++] = 0;
    dfile *f = file_new(k, (uint32_t)(n * 2), &g_local); if (f) f->f = fd_retain(fd);
    return f;
}

/* ---------------------------------------------------------------- IDWriteFontFace */
static WINAPI64 HR face_qi(void *t, const dguid *iid, void **o) { return qi(t, iid, o, IID(0x5f49804d, 0x7024, 0x4d43, 0xbf, 0xa9, 0xd2, 0x59, 0x84, 0xf5, 0x38, 0x49), 0); }
static WINAPI64 uint32_t face_release(dface *t) { int32_t r = ref_sub(t); if (!r) { fd_release(t->f); free(t); } return (uint32_t)r; }
static WINAPI64 uint32_t face_type(dface *t) { CFDataRef d = table(t->f->ct, TAG('C', 'F', 'F', ' ')); if (d) { CFRelease(d); return 0; } return 1; }   /* CFF 0, TrueType 1 */
static WINAPI64 HR face_files(dface *t, uint32_t *n, void **files) {
    if (!n) return E_INVALIDARG_;
    if (!files) { *n = 1; return 0; }
    if (*n < 1) return E_INVALIDARG_;
    *n = 1; files[0] = file_for(t->f); return files[0] ? 0 : E_OUTOFMEMORY_;
}
static WINAPI64 uint32_t face_index(dface *t) { return t->f->index; }
static WINAPI64 uint32_t face_sims(dface *t) { return t->sims; }
static WINAPI64 int32_t face_symbol(dface *t) { return (int32_t)t->f->symbol; }
static WINAPI64 void face_metrics(dface *t, dmetrics *m) { if (m) *m = t->f->m; }
static WINAPI64 uint16_t face_count(dface *t) { return (uint16_t)t->f->glyphs; }
typedef struct { int32_t lsb; uint32_t adv; int32_t rsb, tsb; uint32_t advh; int32_t bsb, vorg; } gmetrics;   /* DWRITE_GLYPH_METRICS */
/* design-unit metrics: CoreText at one em; vertical ones from the ascent/descent box, as DWrite does without vmtx */
static void glyph_metrics(fdata *f, uint32_t sims, const uint16_t *g, uint32_t n, gmetrics *m) {
    CGGlyph *cg = malloc(n * sizeof *cg); CGSize *adv = malloc(n * sizeof *adv); CGRect *bb = malloc(n * sizeof *bb);
    for (uint32_t i = 0; i < n; i++) cg[i] = g[i];
    CTFontGetAdvancesForGlyphs(f->ct, kCTFontOrientationHorizontal, cg, adv, (CFIndex)n);
    CTFontGetBoundingRectsForGlyphs(f->ct, kCTFontOrientationHorizontal, cg, bb, (CFIndex)n);
    int32_t asc = f->m.ascent, h = f->m.ascent + f->m.descent;
    for (uint32_t i = 0; i < n; i++) {
        int32_t a = (int32_t)lround(adv[i].width); m[i].adv = (uint32_t)a; m[i].advh = (uint32_t)h; m[i].vorg = asc;
        if (CGRectIsEmpty(bb[i])) { m[i].lsb = 0; m[i].rsb = a; m[i].tsb = h; m[i].bsb = 0; continue; }
        int32_t x0 = (int32_t)floor(bb[i].origin.x), x1 = (int32_t)ceil(bb[i].origin.x + bb[i].size.width);
        int32_t y1 = (int32_t)ceil(bb[i].origin.y + bb[i].size.height), y0 = (int32_t)floor(bb[i].origin.y);
        m[i].lsb = x0; m[i].rsb = a - x1; m[i].tsb = asc - y1; m[i].bsb = h - m[i].tsb - (y1 - y0);
    }
    /* the bold simulation (an outline stroke of upem/32, half of it outside) widens each advance by upem/32 */
    if (sims & 1) for (uint32_t i = 0; i < n; i++) { int32_t e = f->m.upem / 32; m[i].adv += (uint32_t)e; m[i].lsb -= e / 2; m[i].rsb += e / 2; }
    free(cg); free(adv); free(bb);
}
static WINAPI64 HR face_design(dface *t, const uint16_t *g, uint32_t n, gmetrics *m, int32_t sideways) {
    if ((!g || !m) && n) return E_INVALIDARG_;
    glyph_metrics(t->f, t->sims, g, n, m); return 0;
}
static WINAPI64 HR face_indices(dface *t, const uint32_t *cps, uint32_t n, uint16_t *g) {
    if ((!cps || !g) && n) return E_INVALIDARG_;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t cp = cps[i]; UniChar u[2]; CGGlyph gg[2] = {0}; int k = cp > 0xffff ? 2 : 1;
        if (k == 2) { u[0] = (UniChar)(0xd800 + ((cp - 0x10000) >> 10)); u[1] = (UniChar)(0xdc00 + (cp & 0x3ff)); } else u[0] = (UniChar)cp;
        CTFontGetGlyphsForCharacters(t->f->ct, u, gg, k); g[i] = gg[0];
    }
    return 0;
}
/* tags arrive as DWRITE_MAKE_OPENTYPE_TAG: the first letter in the low byte */
static WINAPI64 HR face_table(dface *t, uint32_t tag, const void **data, uint32_t *size, void **ctx, int32_t *exists) {
    if (!data || !size || !ctx || !exists) return E_INVALIDARG_;
    uint32_t ct = (tag & 255) << 24 | (tag >> 8 & 255) << 16 | (tag >> 16 & 255) << 8 | tag >> 24;
    CFDataRef d = table(t->f->ct, ct);
    *data = d ? CFDataGetBytePtr(d) : 0; *size = d ? (uint32_t)CFDataGetLength(d) : 0; *ctx = (void *)d; *exists = d != 0; return 0;
}
static WINAPI64 void face_untable(dface *t, void *ctx) { if (ctx) CFRelease((CFDataRef)ctx); }
/* GDI-compatible metrics are the design ones here: CoreText does not hint to a pixel grid */
static WINAPI64 HR face_gdimetrics(dface *t, float em, float ppd, const void *xf, dmetrics *m) { if (!m) return E_INVALIDARG_; *m = t->f->m; return 0; }
static WINAPI64 HR face_gdiglyphs(dface *t, float em, float ppd, const void *xf, int32_t natural, const uint16_t *g, uint32_t n, gmetrics *m, int32_t sideways) {
    if ((!g || !m) && n) return E_INVALIDARG_;
    glyph_metrics(t->f, t->sims, g, n, m); return 0;
}
static void *face_vt[] = {face_qi, m_addref, face_release, face_type, face_files, face_index, face_sims, face_symbol, face_metrics, face_count,
    face_design, face_indices, face_table, face_untable, m_notimpl /* GetGlyphRunOutline */, m_notimpl /* GetRecommendedRenderingMode */,
    face_gdimetrics, face_gdiglyphs};

/* ---------------------------------------------------------------- custom collections through a caller's loaders */
/* IDWriteFontCollectionLoader::CreateEnumeratorFromKey(factory, key, size, enumerator); the enumerator's
   MoveNext(hasCurrent) / GetCurrentFontFile(file). Each file's bytes become CoreText fonts */
static void *g_factory;
static HR custom_collection(void *loader, const void *key, uint32_t n, dcoll **o) {
    void *en = 0; HR hr = GCALL(HR, ((WINAPI64 HR (*)(void *, void *, const void *, uint32_t, void **))VT(loader, 3)), 5, loader, g_factory, key, n, &en);
    if (hr) return hr;
    dcoll *c = mk(sizeof *c, coll_vt); if (!c) { com_release(en); return E_OUTOFMEMORY_; }
    for (int guard = 0; guard < 100000; guard++) {
        int32_t more = 0; void *file = 0;
        if (GCALL(HR, ((WINAPI64 HR (*)(void *, int32_t *))VT(en, 3)), 2, en, &more) || !more) break;
        if (GCALL(HR, ((WINAPI64 HR (*)(void *, void **))VT(en, 4)), 2, en, &file) || !file) continue;
        /* the file is ours (CreateCustomFontFileReference made it) or the caller's: read through its own loader */
        CFDataRef d = 0;
        if (*(void ***)file == file_vt) d = file_bytes(file);
        else {
            const void *k = 0; uint32_t kn = 0; void *ld = 0;
            if (!GCALL(HR, ((WINAPI64 HR (*)(void *, const void **, uint32_t *))VT(file, 3)), 3, file, &k, &kn) &&
                !GCALL(HR, ((WINAPI64 HR (*)(void *, void **))VT(file, 4)), 2, file, &ld) && ld) {
                dfile tmp = {file_vt, 1, (uint8_t *)k, kn, ld, 0}; d = file_bytes(&tmp); com_release(ld);
            }
        }
        com_release(file);
        CFArrayRef ds = d ? CTFontManagerCreateFontDescriptorsFromData(d) : 0;
        for (CFIndex i = 0; ds && i < CFArrayGetCount(ds); i++) {
            CTFontDescriptorRef fd = CFArrayGetValueAtIndex(ds, i);
            CFStringRef famname = CTFontDescriptorCopyAttribute(fd, kCTFontFamilyNameAttribute);
            fdata *f = famname ? fd_new(fd, famname, 0) : 0;
            if (f) { f->data = CFRetain(d); f->index = (uint32_t)i; coll_add(c, famname, f); }
            if (famname) CFRelease(famname);
        }
        if (ds) CFRelease(ds);
        if (d) CFRelease(d);
    }
    com_release(en); *o = c; return 0;
}

/* ---------------------------------------------------------------- text analyzer: CoreText shaping
   GetGlyphs shapes a run (one script, one direction, as AnalyzeScript itemized it) with CoreText on this face alone:
   ligatures, kerning and mark positioning come from the font's own GSUB/GPOS (or AAT) tables. Characters the face has
   no glyph for get glyph 0 (CoreText's fallback fonts are not this face's glyphs; WPF picks fonts per character
   before it shapes). Glyphs come back in logical order, as DWrite returns them: a right-to-left run's visual order is
   reversed. The cluster map gives each character its cluster's first glyph; a mark joins its base's cluster.
   GetGlyphPlacements shapes the same text again (shaping is deterministic) for advances and offsets at the em size.
   Offsets follow WPF's GlyphRun: left-to-right, x = pen + offset; right-to-left, x = pen - (nominal advance + offset) */
typedef struct { uint32_t n; uint16_t *g; uint32_t *si; double *adv, *dx, *dy; } shaped;
static void shaped_free(shaped *s) { free(s->g); free(s->si); free(s->adv); free(s->dx); free(s->dy); memset(s, 0, sizeof *s); }
int wpfclass_of(uint32_t cp); const void *wpfclass_attr(int cls);
static int is_mark(uint32_t cp) { const uint8_t *a = wpfclass_attr(wpfclass_of(cp)); return a && (a[1] == 7 || a[1] == 8); }   /* ItemClass Simple/ComplexMark */
/* the font a face draws with: the em font, with the bold simulation's extra width folded into the advances */
static double sim_extra(fdata *f, uint32_t sims) { return sims & 1 ? f->m.upem / 32.0 : 0; }
static HR shape(fdata *f, uint32_t sims, const uint16_t *text, uint32_t len, int rtl, shaped *o) {
    memset(o, 0, sizeof *o);
    if (!len) return 0;
    CFStringRef s = CFStringCreateWithCharactersNoCopy(0, text, len, kCFAllocatorNull);
    const void *k[] = {kCTFontAttributeName}, *v[] = {f->ct};
    CFDictionaryRef at = CFDictionaryCreate(0, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef as = CFAttributedStringCreate(0, s, at);
    int level = rtl ? 1 : 0; CFNumberRef lv = CFNumberCreate(0, kCFNumberIntType, &level);
    const void *ok[] = {kCTTypesetterOptionForcedEmbeddingLevel}, *ov[] = {lv};
    CFDictionaryRef opts = CFDictionaryCreate(0, ok, ov, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CTTypesetterRef ts = CTTypesetterCreateWithAttributedStringAndOptions(as, opts);
    CTLineRef line = ts ? CTTypesetterCreateLine(ts, CFRangeMake(0, len)) : 0;
    CFArrayRef runs = line ? CTLineGetGlyphRuns(line) : 0; CFIndex nr = runs ? CFArrayGetCount(runs) : 0, total = 0;
    for (CFIndex r = 0; r < nr; r++) total += CTRunGetGlyphCount(CFArrayGetValueAtIndex(runs, r));
    o->g = malloc((total + 1) * sizeof *o->g); o->si = malloc((total + 1) * sizeof *o->si); o->adv = malloc((total + 1) * sizeof *o->adv);
    o->dx = malloc((total + 1) * sizeof *o->dx); o->dy = malloc((total + 1) * sizeof *o->dy);
    double *x = malloc((total + 1) * sizeof *x); CFStringRef ps = CTFontCopyPostScriptName(f->ct);
    for (CFIndex r = 0; r < nr; r++) {   /* runs and their glyphs in visual order, left to right */
        CTRunRef run = CFArrayGetValueAtIndex(runs, r); CFIndex c = CTRunGetGlyphCount(run);
        CTFontRef rf = CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName); CFStringRef rps = rf ? CTFontCopyPostScriptName(rf) : 0;
        int ours = rps && ps && CFEqual(rps, ps); if (rps) CFRelease(rps);
        CGGlyph *g = malloc(c * sizeof *g); CFIndex *si = malloc(c * sizeof *si); CGSize *a = malloc(c * sizeof *a); CGPoint *p = malloc(c * sizeof *p);
        CTRunGetGlyphs(run, CFRangeMake(0, 0), g); CTRunGetStringIndices(run, CFRangeMake(0, 0), si);
        CTRunGetAdvances(run, CFRangeMake(0, 0), a); CTRunGetPositions(run, CFRangeMake(0, 0), p);
        for (CFIndex i = 0; i < c; i++) {
            uint32_t n = o->n++; o->si[n] = (uint32_t)si[i]; o->dy[n] = p[i].y; x[n] = p[i].x;
            if (ours) { o->g[n] = g[i]; o->adv[n] = a[i].width; }
            else {   /* a fallback font's glyph: this face's own nominal glyph (0 when it has none) and its advance */
                CGGlyph og = 0; UniChar u = text[si[i]]; CTFontGetGlyphsForCharacters(f->ct, &u, &og, 1); CGSize oa = {0};
                CTFontGetAdvancesForGlyphs(f->ct, kCTFontOrientationHorizontal, &og, &oa, 1); o->g[n] = og; o->adv[n] = oa.width; o->dy[n] = 0;
            }
        }
        free(g); free(si); free(a); free(p);
    }
    if (ps) CFRelease(ps);
    /* visual -> logical: a right-to-left run reads from its rightmost glyph */
    double width = 0; for (uint32_t i = 0; i < o->n; i++) width += o->adv[i];
    if (rtl) for (uint32_t i = 0, j = o->n ? o->n - 1 : 0; i < j; i++, j--) {
        uint16_t tg = o->g[i]; o->g[i] = o->g[j]; o->g[j] = tg; uint32_t ts2 = o->si[i]; o->si[i] = o->si[j]; o->si[j] = ts2;
        double t = o->adv[i]; o->adv[i] = o->adv[j]; o->adv[j] = t; t = o->dy[i]; o->dy[i] = o->dy[j]; o->dy[j] = t; t = x[i]; x[i] = x[j]; x[j] = t;
    }
    double acc = 0, extra = sim_extra(f, sims);
    for (uint32_t i = 0; i < o->n; i++) {
        CGSize nom = {0}; CGGlyph gg = o->g[i]; CTFontGetAdvancesForGlyphs(f->ct, kCTFontOrientationHorizontal, &gg, &nom, 1);
        o->dx[i] = rtl ? width - acc - nom.width - x[i] : x[i] - acc;
        if (fabs(o->dx[i]) < 1e-6) o->dx[i] = 0;
        acc += o->adv[i]; o->adv[i] += extra;
    }
    free(x);
    if (line) CFRelease(line);
    if (ts) CFRelease(ts);
    CFRelease(opts); CFRelease(lv); CFRelease(as); CFRelease(at); CFRelease(s);
    return 0;
}
typedef struct { void **vt; int32_t ref; } danalyzer;
static WINAPI64 HR an_qi(void *t, const dguid *iid, void **o) { return qi(t, iid, o, IID(0xb7e6163e, 0x7f46, 0x43b4, 0x84, 0xb3, 0xe4, 0xe6, 0x24, 0x9c, 0x36, 0x5d), 0); }
static WINAPI64 uint32_t an_release(danalyzer *t) { int32_t r = ref_sub(t); if (!r) free(t); return (uint32_t)r; }
static WINAPI64 HR an_glyphs(danalyzer *t, const uint16_t *text, uint32_t len, dface *face, int32_t sideways, int32_t rtl, const void *sa,
    const uint16_t *locale, void *numsub, const void *features, const uint32_t *flen, uint32_t nfeat, uint32_t maxg,
    uint16_t *cluster, uint16_t *textprops, uint16_t *glyphs, uint16_t *glyphprops, uint32_t *count) {
    if (!text || !face || !cluster || !textprops || !glyphs || !glyphprops || !count) return E_INVALIDARG_;
    if (*(void ***)face != face_vt) return E_INVALIDARG_;
    shaped s; HR hr = shape(face->f, face->sims, text, len, rtl & 1, &s); if (hr) return hr;
    if (s.n > maxg) { shaped_free(&s); return (HR)0x8007007A; }   /* E_NOT_SUFFICIENT_BUFFER: the caller grows and asks again */
    /* clusters: a glyph starts one when its first character is not already inside the previous glyph's characters;
       a mark character belongs to the cluster before it */
    for (uint32_t i = 0; i < len; i++) { cluster[i] = 0xffff; textprops[i] = 0; }
    uint32_t prev = 0xffffffffu;
    for (uint32_t g = 0; g < s.n; g++) {
        glyphs[g] = s.g[g]; glyphprops[g] = 0;
        uint32_t c = s.si[g];
        int starts = c != prev && !(c < len && is_mark(text[c]) && g > 0);
        if (starts) { glyphprops[g] |= 0x10; if (c < len && cluster[c] == 0xffff) cluster[c] = (uint16_t)g; }   /* isClusterStart */
        if (c < len && is_mark(text[c]) && s.adv[g] == 0) glyphprops[g] |= 0x20;   /* isDiacritic */
        prev = c;
    }
    /* characters no glyph names (the second of a ligature, a surrogate's low half, a mark) take the cluster before them */
    for (uint32_t i = 0; i < len; i++) if (cluster[i] == 0xffff) cluster[i] = i ? cluster[i - 1] : 0;
    for (uint32_t i = 0; i < len; i++) if (!i || cluster[i] != cluster[i - 1]) textprops[i] |= 1;   /* isShapedAlone at a cluster's first character */
    *count = s.n; shaped_free(&s); return 0;
}
static WINAPI64 HR an_place(danalyzer *t, const uint16_t *text, const uint16_t *cluster, uint16_t *textprops, uint32_t len, const uint16_t *glyphs,
    const uint16_t *glyphprops, uint32_t n, dface *face, float em, int32_t sideways, int32_t rtl, const void *sa, const uint16_t *locale,
    const void *features, const uint32_t *flen, uint32_t nfeat, float *adv, float *off) {
    if (!glyphs || !face || !adv || !off) return E_INVALIDARG_;
    if (*(void ***)face != face_vt) return E_INVALIDARG_;
    double k = em / face->f->m.upem; shaped s; int same = 0;
    if (text && len && !shape(face->f, face->sims, text, len, rtl & 1, &s)) {
        same = s.n == n; for (uint32_t i = 0; same && i < n; i++) same = s.g[i] == glyphs[i];
        if (same) for (uint32_t i = 0; i < n; i++) { adv[i] = (float)(s.adv[i] * k); off[2 * i] = (float)(s.dx[i] * k); off[2 * i + 1] = (float)(s.dy[i] * k); }
        shaped_free(&s);
    }
    if (!same) {   /* glyphs from elsewhere: their design advances, no offsets */
        gmetrics *m = malloc((n ? n : 1) * sizeof *m); if (!m) return E_OUTOFMEMORY_;
        glyph_metrics(face->f, face->sims, glyphs, n, m);
        for (uint32_t i = 0; i < n; i++) { adv[i] = (float)(m[i].adv * k); off[2 * i] = off[2 * i + 1] = 0; }
        free(m);
    }
    return 0;
}
static WINAPI64 HR an_gdiplace(danalyzer *t, const uint16_t *text, const uint16_t *cluster, uint16_t *textprops, uint32_t len, const uint16_t *glyphs,
    const uint16_t *glyphprops, uint32_t n, dface *face, float em, float ppd, const void *xf, int32_t natural, int32_t sideways, int32_t rtl,
    const void *sa, const uint16_t *locale, const void *features, const uint32_t *flen, uint32_t nfeat, float *adv, float *off) {
    return an_place(t, text, cluster, textprops, len, glyphs, glyphprops, n, face, em, sideways, rtl, sa, locale, features, flen, nfeat, adv, off);
}
/* AnalyzeScript(source, position, length, sink): runs of one script, read through the source (GetTextAtPosition, slot 3)
   and reported through the sink (SetScriptAnalysis, slot 3) as DWRITE_SCRIPT_ANALYSIS {UINT16 script; shapes}.
   The script number is ICU's UScriptCode + 1 (DWrite's numbers are its own; WPF only passes them back to GetGlyphs).
   Common and inherited characters (spaces, punctuation, marks) take the script around them, as DWrite resolves them;
   controls and format characters are DWRITE_SCRIPT_SHAPES_NO_VISUAL */
int wpfclass_icu_script(uint32_t cp, int *novisual);
static WINAPI64 HR an_script(danalyzer *t, void *src, uint32_t pos, uint32_t len, void *sink) {
    if (!src || !sink) return E_INVALIDARG_;
    uint32_t *sc = malloc((len ? len : 1) * sizeof *sc); uint8_t *nv = malloc(len ? len : 1); uint16_t *txt = malloc((len ? len : 1) * 2);
    uint32_t got = 0;
    while (got < len) {   /* the source may hand the text back in pieces */
        const uint16_t *p = 0; uint32_t n = 0;
        if (GCALL(HR, ((WINAPI64 HR (*)(void *, uint32_t, const uint16_t **, uint32_t *))VT(src, 3)), 4, src, pos + got, &p, &n) || !p || !n) break;
        if (n > len - got) n = len - got;
        memcpy(txt + got, p, n * 2); got += n;
    }
    for (uint32_t i = 0; i < got; ) {
        uint32_t cp = txt[i], w = 1;
        if (cp >= 0xd800 && cp < 0xdc00 && i + 1 < got && txt[i + 1] >= 0xdc00 && txt[i + 1] < 0xe000) { cp = 0x10000 + ((cp - 0xd800) << 10) + (txt[i + 1] - 0xdc00); w = 2; }
        int novis = 0, s = wpfclass_icu_script(cp, &novis);
        for (uint32_t k = 0; k < w; k++) { sc[i + k] = (uint32_t)s; nv[i + k] = (uint8_t)novis; }
        i += w;
    }
    /* ICU's Common 0 and Inherited 1 take the previous real script, or the next at the start */
    uint32_t last = 0xffffffffu;
    for (uint32_t i = 0; i < got; i++) { if (sc[i] > 1) last = sc[i]; else if (last != 0xffffffffu) sc[i] = last; }
    last = 0xffffffffu;
    for (uint32_t i = got; i-- > 0;) { if (sc[i] > 1) last = sc[i]; else if (last != 0xffffffffu) sc[i] = last; }
    HR hr = 0;
    for (uint32_t i = 0; i < got && !hr; ) {
        uint32_t j = i + 1; while (j < got && sc[j] == sc[i] && nv[j] == nv[i]) j++;
        struct { uint16_t script; uint16_t pad; uint32_t shapes; } a = {(uint16_t)(sc[i] + 1), 0, nv[i] ? 1u : 0u};
        hr = GCALL(HR, ((WINAPI64 HR (*)(void *, uint32_t, uint32_t, const void *))VT(sink, 3)), 4, sink, pos + i, j - i, &a);
        i = j;
    }
    free(sc); free(nv); free(txt); return hr;
}
/* AnalyzeNumberSubstitution: the source's substitution (GetNumberSubstitution, slot 7) over the range, to the sink
   (SetNumberSubstitution, slot 6); none is reported as none */
static WINAPI64 HR an_numsub(danalyzer *t, void *src, uint32_t pos, uint32_t len, void *sink) {
    if (!src || !sink) return E_INVALIDARG_;
    for (uint32_t at = pos; at < pos + len; ) {
        uint32_t n = 0; void *ns = 0;
        if (GCALL(HR, ((WINAPI64 HR (*)(void *, uint32_t, uint32_t *, void **))VT(src, 7)), 4, src, at, &n, &ns) || !n) break;
        if (n > pos + len - at) n = pos + len - at;
        if (ns) { HR hr = GCALL(HR, ((WINAPI64 HR (*)(void *, uint32_t, uint32_t, void *))VT(sink, 6)), 4, sink, at, n, ns); com_release(ns); if (hr) return hr; }
        at += n;
    }
    return 0;
}
static void *an_vt[] = {an_qi, m_addref, an_release, an_script, m_notimpl /* AnalyzeBidi: WPF runs its own bidi */,
    an_numsub, m_notimpl /* AnalyzeLineBreakpoints: WPF breaks lines itself */, an_glyphs, an_place, an_gdiplace};

/* IDWriteNumberSubstitution: what CreateNumberSubstitution was given. Digits are drawn as the text has them: substitution
   into a locale's native digits is not applied yet */
typedef struct { void **vt; int32_t ref; uint32_t method; int32_t ignore; uint16_t locale[86]; } dnumsub;
static WINAPI64 HR ns_qi(void *t, const dguid *iid, void **o) { return qi(t, iid, o, IID(0x14885cc9, 0xbab0, 0x4f90, 0xb6, 0xed, 0x5c, 0x36, 0x6a, 0x2c, 0xd0, 0x3d), 0); }
static WINAPI64 uint32_t ns_release(dnumsub *t) { int32_t r = ref_sub(t); if (!r) free(t); return (uint32_t)r; }
static void *ns_vt[] = {ns_qi, m_addref, ns_release};
static WINAPI64 HR fac_numsub(void *t, uint32_t method, const uint16_t *locale, int32_t ignore, void **o) {
    if (!o) return E_INVALIDARG_;
    dnumsub *n = mk(sizeof *n, ns_vt); if (!n) return E_OUTOFMEMORY_;
    n->method = method; n->ignore = ignore; for (int i = 0; locale && locale[i] && i < 85; i++) n->locale[i] = locale[i];
    *o = n; return 0;
}

/* ---------------------------------------------------------------- factory */
static WINAPI64 HR fac_qi(void *t, const dguid *iid, void **o) { return qi(t, iid, o, IID(0xb859ee5a, 0xd838, 0x4b5b, 0xa2, 0xe8, 0x1a, 0xdc, 0x7d, 0x93, 0xdb, 0x48), 0); }
static WINAPI64 uint32_t fac_release(dobj *t) { return 1; }   /* shared, like DWRITE_FACTORY_TYPE_SHARED */
static WINAPI64 HR fac_system(void *t, void **o, int32_t check) { if (!o) return E_INVALIDARG_; *o = system_collection(); return *o ? 0 : E_FAIL_; }
static WINAPI64 HR fac_custom(void *t, void *loader, const void *key, uint32_t n, void **o) {
    if (!loader || !o) return E_INVALIDARG_;
    *o = 0; return custom_collection(loader, key, n, (dcoll **)o);
}
static WINAPI64 HR fac_ok(void *t, void *loader) { return loader ? 0 : E_INVALIDARG_; }   /* Register/Unregister*Loader */
static WINAPI64 HR fac_fileref(void *t, const uint16_t *path, const void *ft, void **o) {
    if (!path || !o) return E_INVALIDARG_;
    size_t n = 0; while (path[n]) n++;
    *o = file_new(path, (uint32_t)(n + 1) * 2, &g_local); return *o ? 0 : E_OUTOFMEMORY_;
}
static WINAPI64 HR fac_customref(void *t, const void *key, uint32_t n, void *loader, void **o) {
    if (!loader || !o) return E_INVALIDARG_;
    *o = file_new(key, n, loader); return *o ? 0 : E_OUTOFMEMORY_;
}
/* CreateFontFace(type, nfiles, files, faceIndex, simulations, face): the face inside the first file's bytes */
static WINAPI64 HR fac_face(void *t, uint32_t type, uint32_t nfiles, void *const *files, uint32_t idx, uint32_t sims, void **o) {
    if (!nfiles || !files || !files[0] || !o) return E_INVALIDARG_;
    *o = 0;
    dfile *f = files[0]; CFDataRef d = 0;
    if (*(void ***)f == file_vt) { if (f->f) { *o = face_sim(f->f, sims & 3); return *o ? 0 : E_OUTOFMEMORY_; } d = file_bytes(f); }
    CFArrayRef ds = d ? CTFontManagerCreateFontDescriptorsFromData(d) : 0; HR hr = DWRITE_E_FILEFORMAT;
    if (ds && (CFIndex)idx < CFArrayGetCount(ds)) {
        fdata *fd = fd_new(CFArrayGetValueAtIndex(ds, idx), 0, 0);
        if (fd) { fd->data = CFRetain(d); fd->index = idx; *o = face_sim(fd, sims & 3); fd_release(fd); hr = *o ? 0 : E_OUTOFMEMORY_; }
    }
    if (ds) CFRelease(ds);
    if (d) CFRelease(d);
    return hr;
}
static WINAPI64 HR fac_analyzer(void *t, void **o) { if (!o) return E_INVALIDARG_; *o = mk(sizeof(danalyzer), an_vt); return *o ? 0 : E_OUTOFMEMORY_; }
static void *fac_vt[] = {fac_qi, m_addref, fac_release, fac_system, fac_custom, fac_ok, fac_ok, fac_fileref, fac_customref, fac_face,
    m_notimpl, m_notimpl, m_notimpl /* rendering params */, fac_ok, fac_ok, m_notimpl /* CreateTextFormat */, m_notimpl /* CreateTypography */,
    m_notimpl /* GetGdiInterop */, m_notimpl /* CreateTextLayout */, m_notimpl, m_notimpl /* CreateEllipsisTrimmingSign */, fac_analyzer,
    fac_numsub, m_notimpl /* CreateGlyphRunAnalysis */};
static dobj g_fac = {fac_vt, 1};

/* the shared factory, for this layer's own text layout (wpfpara.c) */
void *dwrite_factory(void) { g_factory = &g_fac; return &g_fac; }
/* DWriteCreateFactory(type, iid, factory): one shared factory */
W64(dwrite, DWriteCreateFactory, HR, uint32_t type, const dguid *iid, void **o) {
    if (!o) return E_POINTER_;
    g_factory = &g_fac; *o = &g_fac; return 0;
}

/* ---------------------------------------------------------------- for the engine: the font behind a glyph run */
CTFontRef dwrite_ctfont(void *font) {   /* an IDWriteFont or IDWriteFontFace of ours; 0 for anything else */
    if (!font) return 0;
    void **vt = *(void ***)font;
    if (vt == font_vt) return ((dfont *)font)->f->ct;
    if (vt == face_vt) return ((dface *)font)->f->ct;
    return 0;
}
/* the font a record names, built the way the collection built it (same optical-size pin); the caller releases it */
CTFontRef dwrite_font_from_record(int sysui, uint32_t traits, const char *ps) {
    CTFontRef b = 0;
    if (sysui) { CTFontRef s = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, 0, 0); b = s && traits ? CTFontCreateCopyWithSymbolicTraits(s, 0, 0, traits, traits) : 0; if (!b) b = s; else if (s) CFRelease(s); }
    else { CFStringRef n = CFStringCreateWithCString(0, ps, kCFStringEncodingUTF8); b = n ? CTFontCreateWithName(n, 0, 0) : 0; if (n) CFRelease(n); }
    if (!b) return 0;
    CTFontDescriptorRef d0 = CTFontCopyFontDescriptor(b), d = pinned(d0); CTFontRef f = CTFontCreateWithFontDescriptor(d, CTFontGetUnitsPerEm(b), 0);
    CFRelease(d0); CFRelease(d); CFRelease(b); return f;
}
/* how to find the same font again in another run: system UI font plus traits, or a PostScript name */
/* the simulations a font or face of ours carries (bold 1, oblique 2) */
uint32_t dwrite_sims(void *font) {
    if (!font) return 0;
    void **vt = *(void ***)font;
    return vt == font_vt ? ((dfont *)font)->sims : vt == face_vt ? ((dface *)font)->sims : 0;
}
int dwrite_describe(void *font, char *ps, int cap, uint32_t *traits, int *sysui) {
    if (!font || (*(void ***)font != font_vt && *(void ***)font != face_vt)) return 0;
    fdata *f = *(void ***)font == font_vt ? ((dfont *)font)->f : ((dface *)font)->f;
    *traits = f->traits & (kCTFontTraitBold | kCTFontTraitItalic); *sysui = f->sysui;
    if (!f->psname || !CFStringGetCString(f->psname, ps, cap, kCFStringEncodingUTF8)) ps[0] = 0;
    return 1;
}
#endif
