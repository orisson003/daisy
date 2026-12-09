/* Paragraph layout for line services: one paragraph of text, each character with its font face, into lines of
   positioned glyph runs. This is the engine PresentationNative's line services sit on (LoCreateLine and friends);
   it is built and proved on its own first, against CoreText's typesetter.

   1. Bidi: ICU's UBA (ubidi), the paragraph's levels, then per line again (ubidi_setLine) so trailing white space and
      line ends take the paragraph level (rule L1).
   2. Items: DWrite's AnalyzeScript through PresentationNative's analysis source and sink (wpfitem.c), split further
      where the face or the bidi level changes.
   3. Shaping: DWrite's GetGlyphs and GetGlyphPlacements (dwrite.c: CoreText on that face alone).
   4. Breaking: ICU's UAX #14 line break iterator; greedy, the last opportunity whose text (trailing white space not
      counted) fits; a word longer than the line breaks at the last cluster that fits.
   5. Each line's pieces are shaped again on their own (a ligature does not survive a line break), ordered visually
      (rule L2: reverse each run of levels >= k, from the highest level down to the lowest odd one) and placed left to
      right. A right-to-left run's glyph origin is its right edge, as WPF's GlyphRun draws it.

   ICU is the Mac's own libicucore, opened at run time like the classification tables'.

   Only for a .NET program (and the plain Intel build): the lifted arm64 runtime's GCALL takes at most eight arguments
   and GetGlyphs takes eighteen; nothing a lifted Windows game runs reaches WPF's line services. */
#ifndef DAISY_W32
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "w64.h"
#if !W64_LIFTED

typedef int32_t HR;
#define VT(o, i) ((*(void ***)(o))[i])
void *dwrite_factory(void);
HR wpfitem_source(const uint16_t *text, uint32_t len, const uint16_t *culture, void *factory, int rtl, void **out);
void *wpfitem_sink(void); void *wpfitem_scripts(void *sink);
static void com_release(void *o) { if (o) GCALL(uint32_t, ((WINAPI64 uint32_t (*)(void *))VT(o, 2)), 1, o); }

/* ---------------------------------------------------------------- ICU */
typedef struct UBiDi UBiDi; typedef struct UBrk UBrk;
static UBiDi *(*ubidi_open_)(void); static void (*ubidi_close_)(UBiDi *);
static void (*ubidi_setPara_)(UBiDi *, const uint16_t *, int32_t, uint8_t, uint8_t *, int32_t *);
static void (*ubidi_setLine_)(const UBiDi *, int32_t, int32_t, UBiDi *, int32_t *);
static const uint8_t *(*ubidi_getLevels_)(UBiDi *, int32_t *);
static UBrk *(*ubrk_open_)(int32_t, const char *, const uint16_t *, int32_t, int32_t *); static void (*ubrk_close_)(UBrk *);
static int8_t (*ubrk_isBoundary_)(UBrk *, int32_t);
static int g_icu;
static void icu(void) {
    void *h = dlopen("/usr/lib/libicucore.A.dylib", RTLD_LAZY);
    if (!h) return;
    ubidi_open_ = dlsym(h, "ubidi_open"); ubidi_close_ = dlsym(h, "ubidi_close"); ubidi_setPara_ = dlsym(h, "ubidi_setPara");
    ubidi_setLine_ = dlsym(h, "ubidi_setLine"); ubidi_getLevels_ = dlsym(h, "ubidi_getLevels");
    ubrk_open_ = dlsym(h, "ubrk_open"); ubrk_close_ = dlsym(h, "ubrk_close"); ubrk_isBoundary_ = dlsym(h, "ubrk_isBoundary");
    g_icu = ubidi_open_ && ubidi_close_ && ubidi_setPara_ && ubidi_setLine_ && ubidi_getLevels_ && ubrk_open_ && ubrk_close_ && ubrk_isBoundary_;
}
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

/* ---------------------------------------------------------------- shaping one piece */
typedef struct { uint32_t first, len; int level; void *face; uint32_t n; uint16_t *g; float *adv, *off; double x, w; } wrun;
typedef struct { uint32_t first, len; double w; wrun *r; uint32_t nr; } wline;
/* GetGlyphs (slot 7) then GetGlyphPlacements (slot 8) of the factory's text analyzer; cluster widths into cw if given */
static int shape_piece(void *an, const uint16_t *t, uint32_t len, void *face, float em, int rtl, wrun *r, double *cw) {
    uint32_t cap = len * 3 + 16, n = 0; uint16_t *cl = malloc(len * 2), *tp = malloc(len * 2), *g = 0, *gp = 0; HR hr;
    for (;;) {
        g = realloc(g, cap * 2); gp = realloc(gp, cap * 2);
        hr = GCALL(HR, ((WINAPI64 HR (*)(void *, const uint16_t *, uint32_t, void *, int32_t, int32_t, const void *, const uint16_t *, void *, const void *, const uint32_t *, uint32_t, uint32_t, uint16_t *, uint16_t *, uint16_t *, uint16_t *, uint32_t *))VT(an, 7)),
                   18, an, t, len, face, 0, rtl, 0, 0, 0, 0, 0, 0, cap, cl, tp, g, gp, &n);
        if (hr != (HR)0x8007007A) break;
        cap *= 2;
    }
    float *adv = malloc((n + 1) * 4), *off = malloc((n + 1) * 8);
    if (!hr) hr = GCALL(HR, ((WINAPI64 HR (*)(void *, const uint16_t *, const uint16_t *, uint16_t *, uint32_t, const uint16_t *, const uint16_t *, uint32_t, void *, float, int32_t, int32_t, const void *, const uint16_t *, const void *, const uint32_t *, uint32_t, float *, float *))VT(an, 8)),
                        19, an, t, cl, tp, len, g, gp, n, face, em, 0, rtl, 0, 0, 0, 0, 0, adv, off);
    if (hr) { free(cl); free(tp); free(g); free(gp); free(adv); free(off); return 0; }
    r->n = n; r->g = g; r->adv = adv; r->off = off; r->w = 0;
    for (uint32_t i = 0; i < n; i++) r->w += adv[i];
    if (cw) {   /* a cluster's advances belong to its first character; the rest of its characters measure 0 */
        for (uint32_t c = 0; c < len; c++) cw[c] = 0;
        for (uint32_t c = 0; c < len; c++) {
            if (c && cl[c] == cl[c - 1]) continue;
            uint32_t end = n; for (uint32_t d = c + 1; d < len; d++) if (cl[d] != cl[c]) { end = cl[d]; break; }
            for (uint32_t k = cl[c]; k < end && k < n; k++) cw[c] += adv[k];
        }
    }
    free(cl); free(tp); free(gp); return 1;
}

/* pieces of [a, b): same script item, same face, same level */
typedef struct { uint32_t a, b; } span;
static uint32_t pieces(const uint8_t *lv, uint32_t base, void *const *faces, const uint32_t *script_end, uint32_t a, uint32_t b, span *out) {
    uint32_t n = 0;
    for (uint32_t i = a; i < b; ) {
        uint32_t j = i + 1;
        while (j < b && lv[j - base] == lv[i - base] && faces[j] == faces[i] && script_end[j] == script_end[i]) j++;
        out[n].a = i; out[n].b = j; n++; i = j;
    }
    return n;
}

int wpfpara_layout(const uint16_t *t, uint32_t len, void *const *faces, float em, double maxw, int pararl, wline **out, uint32_t *nout) {
    pthread_once(&g_once, icu);
    *out = 0; *nout = 0;
    if (!g_icu) { fprintf(stderr, "wpfpara: libicucore not usable: no paragraph layout\n"); return 0; }
    if (!len) return 1;
    void *fac = dwrite_factory(), *an = 0;
    if (GCALL(HR, ((WINAPI64 HR (*)(void *, void **))VT(fac, 21)), 2, fac, &an) || !an) return 0;
    int32_t err = 0; UBiDi *para = ubidi_open_(), *line = ubidi_open_();
    ubidi_setPara_(para, t, (int32_t)len, (uint8_t)(pararl ? 1 : 0), 0, &err);
    const uint8_t *plv = err > 0 ? 0 : ubidi_getLevels_(para, &err);
    /* script items: each character tagged with the end of its item */
    uint32_t *send = malloc(len * 4); for (uint32_t i = 0; i < len; i++) send[i] = len;
    void *src = 0, *sink = wpfitem_sink(); static const uint16_t en[] = {'e', 'n', '-', 'u', 's', 0};
    if (sink && !wpfitem_source(t, len, en, fac, pararl, &src) && src) {
        GCALL(HR, ((WINAPI64 HR (*)(void *, void *, uint32_t, uint32_t, void *))VT(an, 3)), 5, an, src, 0, len, sink);
        for (const uint8_t *nd = wpfitem_scripts(sink); nd; ) {
            uint32_t r0, r1; void *next; memcpy(&r0, nd + 8, 4); memcpy(&r1, nd + 12, 4); memcpy(&next, nd + 16, sizeof next);
            for (uint32_t i = r0; i < r1 && i < len; i++) send[i] = r1;
            nd = next;
        }
    }
    com_release(src); com_release(sink);
    /* widths per character, from each piece shaped whole */
    double *cw = calloc(len, sizeof *cw); span *sp = malloc(len * sizeof *sp);
    uint32_t np = plv ? pieces(plv, 0, faces, send, 0, len, sp) : 0;
    for (uint32_t k = 0; k < np; k++) { wrun r = {0}; if (shape_piece(an, t + sp[k].a, sp[k].b - sp[k].a, faces[sp[k].a], em, plv[sp[k].a] & 1, &r, cw + sp[k].a)) { free(r.g); free(r.adv); free(r.off); } }
    /* greedy breaking at UAX #14 opportunities */
    UBrk *br = ubrk_open_(2 /* UBRK_LINE */, "en_US", t, (int32_t)len, &err);
    wline *lines = 0; uint32_t nl = 0;
    for (uint32_t start = 0; start < len; ) {
        double w = 0, inked = 0; uint32_t last = 0, end = len;
        for (uint32_t c = start; c < len; c++) {
            w += cw[c];
            int space = t[c] == ' ' || t[c] == 0x3000 || t[c] == '\t';
            if (!space) inked = w;
            if (inked > maxw && c > start) { end = last > start ? last : c; break; }   /* the last opportunity, else the last cluster that fit */
            if (br && ubrk_isBoundary_(br, (int32_t)c + 1)) last = c + 1;
        }
        lines = realloc(lines, (nl + 1) * sizeof *lines); wline *L = &lines[nl++]; memset(L, 0, sizeof *L);
        L->first = start; L->len = end - start;
        /* this line's levels (L1 applied), its pieces shaped again, ordered visually */
        ubidi_setLine_(para, (int32_t)start, (int32_t)end, line, &err);
        const uint8_t *lv = ubidi_getLevels_(line, &err);
        uint32_t n = pieces(lv, start, faces, send, start, end, sp);
        L->r = calloc(n, sizeof *L->r); L->nr = n;
        int maxlv = 0, minodd = 255;
        for (uint32_t k = 0; k < n; k++) {
            wrun *r = &L->r[k]; r->first = sp[k].a; r->len = sp[k].b - sp[k].a; r->level = lv[sp[k].a - start]; r->face = faces[sp[k].a];
            shape_piece(an, t + r->first, r->len, r->face, em, r->level & 1, r, 0);
            if (r->level > maxlv) maxlv = r->level;
            if ((r->level & 1) && r->level < minodd) minodd = r->level;
        }
        for (int k = maxlv; k >= minodd && minodd < 255; k--)
            for (uint32_t i = 0; i < n; ) {
                if (L->r[i].level < k) { i++; continue; }
                uint32_t j = i; while (j < n && L->r[j].level >= k) j++;
                for (uint32_t a = i, b = j - 1; a < b; a++, b--) { wrun x = L->r[a]; L->r[a] = L->r[b]; L->r[b] = x; }
                i = j;
            }
        double x = 0; for (uint32_t k = 0; k < n; k++) { L->r[k].x = x; x += L->r[k].w; }
        L->w = x; start = end;
    }
    if (br) ubrk_close_(br);
    ubidi_close_(line); ubidi_close_(para); com_release(an);
    free(cw); free(sp); free(send);
    *out = lines; *nout = nl; return 1;
}
void wpfpara_free(wline *l, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) { for (uint32_t k = 0; k < l[i].nr; k++) { free(l[i].r[k].g); free(l[i].r[k].adv); free(l[i].r[k].off); } free(l[i].r); }
    free(l);
}
#endif
#endif
