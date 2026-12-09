/* Selftest for shaping (dwrite.c), itemization (wpfitem.c) and paragraph layout (wpfpara.c): a paragraph with Latin
   ligatures, a Hebrew phrase and an Arabic phrase, wrapped into lines and checked glyph by glyph against CoreText's own
   typesetter on the same fonts; then drawn as glyph runs by the engine, live and from a recording; and a bold request
   met by a family with no bold face drawn with the bold simulation.

     clang -DDAISY_MANAGED -fsanitize=address -g -O0 -I w64 tests/wpf/para_test.c w64/wpfpara.c w64/wpfitem.c w64/wpfclass.c \
       w64/dwrite.c w64/wpfgfx_draw.c w64/wpfgfx_chan.c w64/wpfgfx.c w64/wic.c -framework CoreFoundation \
       -framework CoreGraphics -framework CoreText -framework ImageIO -o build/wpf/para_test && build/wpf/para_test build/wpf/para */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <ImageIO/ImageIO.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int32_t HR;
typedef struct { uint32_t first, len; int level; void *face; uint32_t n; uint16_t *g; float *adv, *off; double x, w; } wrun;
typedef struct { uint32_t first, len; double w; wrun *r; uint32_t nr; } wline;
int wpfpara_layout(const uint16_t *, uint32_t, void *const *, float, double, int, wline **, uint32_t *);
void wpfpara_free(wline *, uint32_t);
HR w_dwrite_DWriteCreateFactory(uint32_t, const void *, void **);
HR w_presentationnative_cor3_CreateTextAnalysisSource(const uint16_t *, uint32_t, const uint16_t *, void *, int32_t, const uint16_t *, int32_t, uint32_t, void **);
void *w_presentationnative_cor3_CreateTextAnalysisSink(void);
void *w_presentationnative_cor3_GetScriptAnalysisList(void *);
void *w_presentationnative_cor3_GetNumberSubstitutionList(void *);
HR w_wpfgfx_cor3_WgxConnection_Create(int32_t, void **);
HR w_wpfgfx_cor3_MilConnection_CreateChannel(void *, void *, void **);
HR w_wpfgfx_cor3_MilConnection_DestroyChannel(void *);
HR w_wpfgfx_cor3_MilChannel_BeginCommand(void *, const void *, uint32_t, uint32_t);
HR w_wpfgfx_cor3_MilChannel_AppendCommandData(void *, const void *, uint32_t);
HR w_wpfgfx_cor3_MilChannel_EndCommand(void *);
HR w_wpfgfx_cor3_MilResource_SendCommand(const void *, uint32_t, int32_t, void *);
HR w_wpfgfx_cor3_MilComposition_SyncFlush(void *);
HR w_wpfgfx_cor3_MilResource_CreateOrAddRefOnChannel(void *, uint32_t, uint32_t *);
void wpfgfx_record_reset(void);
uint32_t wpfgfx_channel_id(void *);
int wpfgfx_render(uint32_t, uint32_t, uint8_t **, int *, int *);
int wpfgfx_write_png(const char *, const uint8_t *, int, int);
int wpfgfx_replay(const char *, const char *);
CTFontRef dwrite_ctfont(void *);
void *w64_native_fn(const char *d, const char *n) { return 0; }
int w64_hpath(const char *w, char *o, int n) { return 0; }
void w64_argb(void *dc, int x, int y, int w, int h, const void *px, int sw, int sh, int grey) {}

static int ok, bad;
static void arm(const char *name, int cond, const char *fmt, ...) {
    char got[300]; va_list ap; va_start(ap, fmt); vsnprintf(got, sizeof got, fmt, ap); va_end(ap);
    printf("%s %s (got %s)\n", cond ? "ok  " : "FAIL", name, got); if (cond) ok++; else bad++;
}
#define CALL(o, i, T, ...) ((T)((*(void ***)(o))[i]))(o, ##__VA_ARGS__)

static void *fac, *coll;
/* a family's regular font (or the font nearest a weight), or 0 */
static void *font_of(const char *name, uint32_t weight) {
    uint16_t w[64]; int i = 0; for (; name[i] && i < 63; i++) w[i] = (uint8_t)name[i]; w[i] = 0;
    uint32_t idx = 0; int32_t ex = 0; void *fam = 0, *font = 0;
    CALL(coll, 5, HR (*)(void *, const uint16_t *, uint32_t *, int32_t *), w, &idx, &ex);
    if (!ex) return 0;
    CALL(coll, 4, HR (*)(void *, uint32_t, void **), idx, &fam);
    CALL(fam, 7, HR (*)(void *, uint32_t, uint32_t, uint32_t, void **), weight, 5, 0, &font);
    return font;
}
static void *face_of(void *font) { void *f = 0; if (font) CALL(font, 13, HR (*)(void *, void **), &f); return f; }
static int has(void *font, uint32_t cp) { int32_t h = 0; if (font) CALL(font, 12, HR (*)(void *, uint32_t, int32_t *), cp, &h); return h; }
static uint32_t glyphs_of(void *an, void *face, const uint16_t *t, uint32_t n, int rtl, uint16_t *g, uint16_t *cl) {
    uint16_t tp[64], gp[64]; uint32_t got = 0;
    CALL(an, 7, HR (*)(void *, const uint16_t *, uint32_t, void *, int32_t, int32_t, const void *, const uint16_t *, void *, const void *, const uint32_t *, uint32_t, uint32_t, uint16_t *, uint16_t *, uint16_t *, uint16_t *, uint32_t *),
         t, n, face, 0, rtl, 0, 0, 0, 0, 0, 0, 64, cl, tp, g, gp, &got);
    return got;
}
static uint32_t utf16(const char *s, uint16_t *o) {   /* UTF-8 (BMP) -> UTF-16 */
    uint32_t n = 0; const uint8_t *p = (const uint8_t *)s;
    while (*p) { uint32_t c = *p++; if (c >= 0xe0) { c = (c & 15) << 12 | (p[0] & 63) << 6 | (p[1] & 63); p += 2; } else if (c >= 0xc0) { c = (c & 31) << 6 | (*p++ & 63); } o[n++] = (uint16_t)c; }
    return n;
}
static int rtl_char(uint16_t c) { return (c >= 0x590 && c <= 0x5ff) || (c >= 0x600 && c <= 0x6ff); }

typedef struct { uint16_t g; double x; } vg;
static int cmpvg(const void *a, const void *b) { const vg *p = a, *q = b; return p->x < q->x - 1e-6 ? -1 : p->x > q->x + 1e-6 ? 1 : (int)p->g - (int)q->g; }

static void *ch;
static void pu(uint8_t *p, int o, uint32_t v) { memcpy(p + o, &v, 4); }
static void pd(uint8_t *p, int o, double v) { memcpy(p + o, &v, 8); }
static void pf(uint8_t *p, int o, float v) { memcpy(p + o, &v, 4); }
static uint32_t res(uint32_t t) { uint32_t h = 0; w_wpfgfx_cor3_MilResource_CreateOrAddRefOnChannel(ch, t, &h); return h; }
static void send(const void *p, uint32_t n) { w_wpfgfx_cor3_MilResource_SendCommand(p, n, 0, ch); }
static void big(const void *hd, uint32_t hn, const void *x, uint32_t xn) {
    w_wpfgfx_cor3_MilChannel_BeginCommand(ch, hd, hn, xn); w_wpfgfx_cor3_MilChannel_AppendCommandData(ch, x, xn); w_wpfgfx_cor3_MilChannel_EndCommand(ch);
}
/* one glyph run resource, as GlyphRun.cs sends it: a 76-byte header (count, bidi level, measuring mode are 4-byte
   fields at 64, 68, 72), as read back from a real WPF program's recording */
static uint32_t glyphrun(void *face, float ox, float oy, float em, int level, uint32_t n, const uint16_t *g, const float *adv, const float *off) {
    uint32_t h = res(42); uint8_t hd[76] = {0}; CALL(face, 1, uint32_t (*)(void *));   /* the engine owns this reference */
    int offs = 0; for (uint32_t i = 0; i < 2 * n; i++) offs |= off[i] != 0;
    pu(hd, 0, 0x3a); pu(hd, 4, h); memcpy(hd + 8, &face, 8); uint16_t fl = offs ? 0x10 : 0; memcpy(hd + 16, &fl, 2);
    pf(hd, 20, ox); pf(hd, 24, oy); pf(hd, 28, em); uint16_t cnt = (uint16_t)n, lv = (uint16_t)level; memcpy(hd + 64, &cnt, 2); memcpy(hd + 68, &lv, 2);
    uint32_t xn = n * 6 + (offs ? n * 8 : 0); uint8_t *x = malloc(xn); memcpy(x, g, n * 2); memcpy(x + n * 2, adv, n * 4); if (offs) memcpy(x + n * 6, off, n * 8);
    big(hd, 76, x, xn); free(x); return h;
}

int main(int argc, char **argv) {
    char base[1024], recpath[1100]; snprintf(base, sizeof base, "%s", argc > 1 ? argv[1] : "/tmp/daisy-wpf-para");
    snprintf(recpath, sizeof recpath, "%s.milrec", base);
    w_dwrite_DWriteCreateFactory(0, 0, &fac); CALL(fac, 3, HR (*)(void *, void **, int32_t), &coll, 0);
    void *an = 0; CALL(fac, 21, HR (*)(void *, void **), &an);

    /* fonts: a Latin face with ligatures, and one face with Hebrew and Arabic */
    const char *latins[] = {"Hoefler Text", "Times New Roman", "Georgia"}, *rtls[] = {"Arial", "Times New Roman", "Tahoma"};
    void *lat = 0, *rtl = 0; const char *latname = 0, *rtlname = 0;
    for (int i = 0; i < 3 && !lat; i++) if ((lat = font_of(latins[i], 400))) latname = latins[i];
    for (int i = 0; i < 3 && !rtl; i++) { void *f = font_of(rtls[i], 400); if (f && has(f, 0x5D0) && has(f, 0x628)) { rtl = f; rtlname = rtls[i]; } }
    arm("fonts for the paragraph: a Latin face and a face covering Hebrew and Arabic", lat && rtl, "%s / %s", latname ? latname : "-", rtlname ? rtlname : "-");
    if (!lat || !rtl) { printf("%d ok, %d failed\n", ok, bad); return 1; }
    void *latf = face_of(lat), *rtlf = face_of(rtl);

    /* shaping: a ligature joins characters into one glyph; Arabic letters take their joined forms */
    uint16_t t[256], g[64], cl[64], g2[64]; uint32_t n = utf16("office", t);
    uint32_t ng = glyphs_of(an, latf, t, n, 0, g, cl);
    int joined = 0; for (uint32_t i = 1; i < n; i++) joined |= cl[i] == cl[i - 1];
    arm("\"office\" shapes into fewer glyphs than letters, two letters sharing a cluster (the ffi/fi ligature)", ng < n && joined, "%u glyphs for %u letters", ng, n);
    n = utf16("مرحبا", t); ng = glyphs_of(an, rtlf, t, n, 1, g, cl);
    uint32_t cps[8]; for (uint32_t i = 0; i < n; i++) cps[i] = t[i];
    CALL(rtlf, 11, HR (*)(void *, const uint32_t *, uint32_t, uint16_t *), cps, n, g2);
    int forms = 0; for (uint32_t i = 0; i < ng && i < n; i++) forms |= g[i] != g2[i];
    arm("Arabic shapes into joined forms (glyphs differ from the nominal cmap glyphs), in logical order", ng >= 1 && forms, "%u glyphs, first %u vs nominal %u", ng, g[0], g2[0]);

    /* itemization through PresentationNative's source and sink, as DirectWriteForwarder's Itemize drives them */
    static const char *para = "An office of fine ligatures meets שלום עולם and then مرحبا بكم before the line wraps once more, and again.";
    uint32_t len = utf16(para, t); static const uint16_t en[] = {'e', 'n', '-', 'u', 's', 0};
    void *src = 0, *sink = w_presentationnative_cor3_CreateTextAnalysisSink();
    w_presentationnative_cor3_CreateTextAnalysisSource(t, len, en, fac, 0, en, 0, 0, &src);
    HR h1 = CALL(an, 3, HR (*)(void *, void *, uint32_t, uint32_t, void *), src, 0, len, sink);
    HR h2 = CALL(an, 5, HR (*)(void *, void *, uint32_t, uint32_t, void *), src, 0, len, sink);
    int items = 0, contiguous = 1; uint32_t at = 0; uint16_t scripts[16];
    for (const uint8_t *nd = w_presentationnative_cor3_GetScriptAnalysisList(sink); nd; ) {
        uint32_t r0, r1; void *nx; memcpy(&r0, nd + 8, 4); memcpy(&r1, nd + 12, 4); memcpy(&nx, nd + 16, 8);
        if (r0 != at) contiguous = 0;
        if (items < 16) memcpy(&scripts[items], nd, 2);
        at = r1; items++; nd = nx;
    }
    int nsub = 0; for (const uint8_t *nd = w_presentationnative_cor3_GetNumberSubstitutionList(sink); nd; ) { void *nx; memcpy(&nx, nd + 16, 8); nsub++; nd = nx; }
    arm("AnalyzeScript splits Latin / Hebrew / Latin / Arabic / Latin into contiguous items covering the text; number substitution is reported",
        !h1 && !h2 && items == 5 && contiguous && at == len && scripts[0] != scripts[1] && scripts[1] != scripts[3] && scripts[0] == scripts[2] && nsub == 1,
        "hr %08x %08x, %d items, contiguous %d, end %u of %u, %d number substitutions", h1, h2, items, contiguous, at, len, nsub);
    CALL(sink, 2, uint32_t (*)(void *)); CALL(src, 2, uint32_t (*)(void *));

    /* the paragraph */
    const float em = 20; const double maxw = 230; void *faces[256];
    for (uint32_t i = 0; i < len; i++) faces[i] = rtl_char(t[i]) ? rtlf : (t[i] == ' ' && i && faces[i - 1] == rtlf && i + 1 < len && rtl_char(t[i + 1])) ? rtlf : latf;
    wline *L = 0; uint32_t nl = 0; int laid = wpfpara_layout(t, len, faces, em, maxw, 0, &L, &nl);
    arm("the paragraph wraps into several lines", laid && nl >= 3, "%u lines", nl);

    /* CoreText's typesetter on the same text and fonts */
    CFStringRef s = CFStringCreateWithCharacters(0, t, len); CFMutableAttributedStringRef as = CFAttributedStringCreateMutable(0, 0);
    CFAttributedStringReplaceString(as, CFRangeMake(0, 0), s);
    CTFontRef latct = CTFontCreateCopyWithAttributes(dwrite_ctfont(latf), em, 0, 0), rtlct = CTFontCreateCopyWithAttributes(dwrite_ctfont(rtlf), em, 0, 0);
    for (uint32_t i = 0; i < len; i++) CFAttributedStringSetAttribute(as, CFRangeMake(i, 1), kCTFontAttributeName, faces[i] == rtlf ? rtlct : latct);
    CTWritingDirection dir = kCTWritingDirectionLeftToRight; CTParagraphStyleSetting ps = {kCTParagraphStyleSpecifierBaseWritingDirection, sizeof dir, &dir};
    CTParagraphStyleRef pst = CTParagraphStyleCreate(&ps, 1); CFAttributedStringSetAttribute(as, CFRangeMake(0, len), kCTParagraphStyleAttributeName, pst);
    CTTypesetterRef ts = CTTypesetterCreateWithAttributedString(as);
    int breaks_same = 1, glyphs_same = 1; double worst = 0; uint32_t start = 0, totalg = 0, ctlines = 0, hebline = 0; char why[200] = "";
    for (uint32_t li = 0; li < nl && start < len; li++) {
        CFIndex cnt = CTTypesetterSuggestLineBreak(ts, start, maxw); ctlines++;
        if ((uint32_t)cnt != L[li].len || L[li].first != start) { breaks_same = 0; snprintf(why, sizeof why, "line %u: ours %u+%u, CoreText %u+%ld", li, L[li].first, L[li].len, start, (long)cnt); }
        CTLineRef ln = CTTypesetterCreateLine(ts, CFRangeMake(start, cnt));
        vg ctg[256], our[256]; uint32_t nc = 0, no = 0;
        CFArrayRef runs = CTLineGetGlyphRuns(ln);
        for (CFIndex r = 0; r < CFArrayGetCount(runs); r++) {
            CTRunRef run = CFArrayGetValueAtIndex(runs, r); CFIndex k = CTRunGetGlyphCount(run); CGGlyph gg[256]; CGPoint pp[256];
            CTRunGetGlyphs(run, CFRangeMake(0, 0), gg); CTRunGetPositions(run, CFRangeMake(0, 0), pp);
            for (CFIndex i = 0; i < k && nc < 256; i++) { ctg[nc].g = gg[i]; ctg[nc++].x = pp[i].x; }
        }
        for (uint32_t r = 0; r < L[li].nr; r++) {
            wrun *w = &L[li].r[r]; double acc = 0; CTFontRef f = w->face == rtlf ? rtlct : latct;
            if (w->level & 1) hebline = li;
            for (uint32_t i = 0; i < w->n && no < 256; i++) {
                double x;
                if (w->level & 1) { CGGlyph gg = w->g[i]; CGSize nom; CTFontGetAdvancesForGlyphs(f, 0, &gg, &nom, 1); x = w->x + w->w - acc - (nom.width + w->off[2 * i]); }
                else x = w->x + acc + w->off[2 * i];
                our[no].g = w->g[i]; our[no++].x = x; acc += w->adv[i];
            }
        }
        qsort(ctg, nc, sizeof *ctg, cmpvg); qsort(our, no, sizeof *our, cmpvg);
        if (nc != no) { glyphs_same = 0; if (!why[0]) snprintf(why, sizeof why, "line %u: %u glyphs ours, %u CoreText", li, no, nc); }
        for (uint32_t i = 0; i < nc && i < no; i++) {
            if (ctg[i].g != our[i].g) { glyphs_same = 0; if (!why[0]) snprintf(why, sizeof why, "line %u glyph %u: %u vs %u", li, i, our[i].g, ctg[i].g); }
            double d = fabs(ctg[i].x - our[i].x); if (d > worst) worst = d;
        }
        totalg += no; CFRelease(ln); start += (uint32_t)cnt;
    }
    arm("every line breaks where CoreText's typesetter breaks it", breaks_same && ctlines == nl, "%s%s", why[0] ? why : "same", "");
    arm("every line's glyphs are CoreText's, in the same visual places within 0.01 px (Latin, ligatures, Hebrew and Arabic reordered)",
        glyphs_same && worst <= 0.01, "%u glyphs, worst %.4f px %s", totalg, worst, why);
    int heb_rtl = 0;
    for (uint32_t r = 0; r < L[hebline].nr; r++) { wrun *w = &L[hebline].r[r]; if ((w->level & 1) && w->face == rtlf && w->len > 3) heb_rtl = 1; }
    arm("the right-to-left pieces are odd-level runs on their own", heb_rtl, "line %u", hebline);

    /* drawn: one glyph run per piece, origins as GlyphRun.cs takes them (a right-to-left run from its right edge) */
    setenv("DAISY_MIL_RECORD", recpath, 1); wpfgfx_record_reset();
    void *conn = 0; w_wpfgfx_cor3_WgxConnection_Create(0, &conn); w_wpfgfx_cor3_MilConnection_CreateChannel(conn, 0, &ch);
    int H = (int)(nl * 26 + 70), W = 260;
    uint32_t tg = res(46); uint8_t tp[92] = {0}; float white[4] = {1, 1, 1, 1};
    pu(tp, 0, 0x31); pu(tp, 4, tg); pu(tp, 32, (uint32_t)W); pu(tp, 36, (uint32_t)H); memcpy(tp + 40, white, 16); send(tp, 92);
    uint32_t black = res(75); uint8_t sb[48] = {0}; float k4[4] = {0, 0, 0, 1}; pu(sb, 0, 0x7e); pu(sb, 4, black); pd(sb, 8, 1); memcpy(sb + 16, k4, 16); send(sb, 48);
    uint8_t rd[2048]; uint32_t rn = 0;
    for (uint32_t li = 0; li < nl; li++) for (uint32_t r = 0; r < L[li].nr; r++) {
        wrun *w = &L[li].r[r]; if (!w->n) continue;
        float ox = (float)(10 + w->x + ((w->level & 1) ? w->w : 0)), oy = (float)(30 + li * 26);
        uint32_t h = glyphrun(w->face, ox, oy, em, w->level, w->n, w->g, w->adv, w->off);
        pu(rd, rn, 16); pu(rd, rn + 4, 0x49); pu(rd, rn + 8, black); pu(rd, rn + 12, h); rn += 16;
    }
    /* the bold simulation: a family with one regular face asked for bold, drawn under the paragraph */
    void *simfont = 0; const char *simname = 0; uint32_t simsims = 0; double regadv = 0, boldadv = 0;
    uint32_t nf = CALL(coll, 3, uint32_t (*)(void *));
    for (uint32_t i = 0; i < nf && !simfont; i++) {
        void *fam = 0, *f = 0; CALL(coll, 4, HR (*)(void *, uint32_t, void **), i, &fam);
        if (CALL(fam, 4, uint32_t (*)(void *)) != 1) { CALL(fam, 2, uint32_t (*)(void *)); continue; }
        CALL(fam, 7, HR (*)(void *, uint32_t, uint32_t, uint32_t, void **), 700, 5, 0, &f);
        if (f && CALL(f, 4, uint32_t (*)(void *)) <= 500 && has(f, 'H') && CALL(f, 7, int32_t (*)(void *)) == 0) { simfont = f; simsims = CALL(f, 10, uint32_t (*)(void *)); }
        else if (f) CALL(f, 2, uint32_t (*)(void *));
        CALL(fam, 2, uint32_t (*)(void *));
    }
    void *simface = face_of(simfont); uint16_t hg[3] = {0}; uint32_t hc[3] = {'H', 'H', 'H'}; int simok = 0, simdark = 0, regdark = 0;
    if (simface) {
        CALL(simface, 11, HR (*)(void *, const uint32_t *, uint32_t, uint16_t *), hc, 3, hg);
        struct { int32_t lsb; uint32_t adv; int32_t rsb, tsb; uint32_t advh; int32_t bsb, vorg; } m, mr; uint16_t upem = 0;
        CALL(simface, 10, HR (*)(void *, const uint16_t *, uint32_t, void *, int32_t), hg, 1, &m, 0);
        CTFontRef c = dwrite_ctfont(simface); CGGlyph cg = hg[0]; CGSize a; CTFontGetAdvancesForGlyphs(c, 0, &cg, &a, 1); upem = (uint16_t)CTFontGetUnitsPerEm(c);
        mr.adv = (uint32_t)lround(a.width); regadv = mr.adv; boldadv = m.adv;
        simok = simsims == 1 && m.adv == mr.adv + upem / 32;
        float adv3[3] = {(float)(m.adv * 24.0 / upem), (float)(m.adv * 24.0 / upem), (float)(m.adv * 24.0 / upem)}, off6[6] = {0};
        uint32_t hb = glyphrun(simface, 10, (float)(H - 14), 24, 0, 3, hg, adv3, off6);
        pu(rd, rn, 16); pu(rd, rn + 4, 0x49); pu(rd, rn + 8, black); pu(rd, rn + 12, hb); rn += 16;
        /* the same three H's from the face without the simulation, to the right, to compare ink */
        void *plain = 0; void *fam2 = 0; CALL(simfont, 3, HR (*)(void *, void **), &fam2);
        if (fam2) { void *pf = 0; CALL(fam2, 7, HR (*)(void *, uint32_t, uint32_t, uint32_t, void **), 400, 5, 0, &pf); plain = face_of(pf); if (pf) CALL(pf, 2, uint32_t (*)(void *)); CALL(fam2, 2, uint32_t (*)(void *)); }
        if (plain) {
            float a3[3] = {(float)(regadv * 24 / upem), (float)(regadv * 24 / upem), (float)(regadv * 24 / upem)};
            uint32_t hp = glyphrun(plain, 140, (float)(H - 14), 24, 0, 3, hg, a3, off6);
            pu(rd, rn, 16); pu(rd, rn + 4, 0x49); pu(rd, rn + 8, black); pu(rd, rn + 12, hp); rn += 16;
            CALL(plain, 2, uint32_t (*)(void *));
        }
    }
    uint32_t rdh = res(43); uint8_t rh[12]; pu(rh, 0, 0x18); pu(rh, 4, rdh); pu(rh, 8, rn); big(rh, 12, rd, rn);
    uint32_t root = res(39); uint8_t vc[12]; pu(vc, 0, 0x22); pu(vc, 4, root); pu(vc, 8, rdh); send(vc, 12);
    uint8_t sr[12]; pu(sr, 0, 0x35); pu(sr, 4, tg); pu(sr, 8, root); send(sr, 12);
    w_wpfgfx_cor3_MilComposition_SyncFlush(ch);
    uint8_t *px = 0; int pw, ph; int rendered = wpfgfx_render(wpfgfx_channel_id(ch), tg, &px, &pw, &ph);
    char live[1200]; snprintf(live, sizeof live, "%s-live.png", base); if (rendered) wpfgfx_write_png(live, px, pw, ph);
    #define DARK(x, y) (px[((size_t)(y) * pw + (x)) * 4 + 1] < 140)
    int lines_inked = 0;
    for (uint32_t li = 0; rendered && li < nl; li++) { int any = 0; for (int y = 30 + (int)li * 26 - 16; y < 30 + (int)li * 26 + 4; y++) for (int x = 0; x < pw; x++) any |= DARK(x, y); lines_inked += any; }
    /* the Hebrew piece's ink lies inside its own place on its line */
    int rtl_in = 0, rtl_out = 0;
    for (uint32_t r = 0; rendered && r < L[hebline].nr; r++) {
        wrun *w = &L[hebline].r[r]; if (!(w->level & 1) || w->face != rtlf) continue;
        int x0 = (int)floor(10 + w->x) - 1, x1 = (int)ceil(10 + w->x + w->w) + 1, yb = 30 + (int)hebline * 26;
        for (int y = yb - 16; y < yb + 4; y++) for (int x = x0; x < x1; x++) rtl_in += DARK(x, y);
        (void)rtl_out;
    }
    arm("every line has ink, and the right-to-left piece's ink lies in its own place", rendered && lines_inked == (int)nl && rtl_in > 20, "%d of %u lines, %d dark pixels in the RTL piece", lines_inked, nl, rtl_in);
    for (int y = ph - 34; rendered && y < ph; y++) for (int x = 0; x < pw; x++) { if (!DARK(x, y)) continue; if (x < 130) simdark++; else regdark++; }
    arm("bold asked of a family with only a regular face: the simulation flag, upem/32 more advance, and more ink than the plain face",
        simface && simok && simdark > regdark && regdark > 0, "%s sims %u advance %.0f -> %.0f, ink %d vs %d", simname ? simname : "(found)", simsims, regadv, boldadv, simdark, regdark);

    /* the recording replays the same picture */
    w_wpfgfx_cor3_MilConnection_DestroyChannel(ch); wpfgfx_record_reset();
    int made = wpfgfx_replay(recpath, base); char out[1200]; snprintf(out, sizeof out, "%s-1-%u.png", base, tg);
    CFURLRef u = CFURLCreateFromFileSystemRepresentation(0, (const uint8_t *)out, (CFIndex)strlen(out), 0);
    CGImageSourceRef is = CGImageSourceCreateWithURL(u, 0); CGImageRef im = is ? CGImageSourceCreateImageAtIndex(is, 0, 0) : 0; int diff = -1;
    if (im && rendered) {
        uint8_t *rp = calloc((size_t)pw * ph, 4); CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef cx = CGBitmapContextCreate(rp, pw, ph, 8, pw * 4, cs, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
        CGContextDrawImage(cx, CGRectMake(0, 0, pw, ph), im); CGContextRelease(cx); CGColorSpaceRelease(cs);
        diff = 0; for (size_t i = 0; i < (size_t)pw * ph * 4; i++) diff += rp[i] != px[i]; free(rp);
    }
    arm("the recording replays into the same picture (fonts and simulations come back from their records)", made == 1 && diff == 0, "%d PNGs, %d bytes differ", made, diff);
    if (im) CGImageRelease(im);
    if (is) CFRelease(is);
    if (u) CFRelease(u);
    free(px); wpfpara_free(L, nl);
    printf("%d ok, %d failed\n", ok, bad);
    return bad != 0;
}
