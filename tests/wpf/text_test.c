/* Selftest for step 5 (text): the classification tables (w64/wpfclass.c) read the way Classification.cs reads them,
   DirectWrite over CoreText (w64/dwrite.c) checked against CoreText's own numbers, and "Hello, World" laid out the way
   WPF's simple text path does (glyph indices + design advances at the em size) and drawn as a glyph run by the engine,
   live and from a recording.

     clang -DDAISY_MANAGED -fsanitize=address -g -O0 -I w64 tests/wpf/text_test.c w64/wpfclass.c w64/dwrite.c w64/wpfgfx_draw.c \
       w64/wpfgfx_chan.c w64/wpfgfx.c w64/wic.c -framework CoreFoundation -framework CoreGraphics -framework CoreText \
       -framework ImageIO -o build/wpf/text_test && build/wpf/text_test build/wpf/hello */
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
#include <time.h>

typedef int32_t HR;
void w_presentationnative_cor3_MILGetClassificationTables(void **out);
HR w_dwrite_DWriteCreateFactory(uint32_t, const void *, void **);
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

/* ---- Classification.cs, transcribed */
typedef struct { uint8_t script, item; uint16_t flags; uint8_t brk, bidi; int16_t lb; } attr;
static void **tables[3];
static int klass(int cp) {
    short ***pl = (short ***)tables[0]; short **pp = pl[((cp >> 16) & 0xff) % 17];
    if ((long)pp < 0x1D8) return (int)(long)pp;
    short *pc = pp[(cp & 0xffff) >> 8];
    if ((long)pc < 0x1D8) return (int)(long)pc;
    return pc[cp & 0xff];
}
static attr at_(int cp) { return ((attr *)tables[1])[klass(cp)]; }
enum { F_COMPLEX = 1, F_RTL = 2, F_LINEBREAK = 4, F_FASTTEXT = 0x10, F_IDEO = 0x20, F_EXTENDED = 0x40, F_SPACE = 0x80, F_DIGIT = 0x100,
       F_PARABREAK = 0x200, F_CRLF = 0x400, F_LETTER = 0x800 };

/* ---- the scene through the transport */
static void *ch;
static void pu(uint8_t *p, int o, uint32_t v) { memcpy(p + o, &v, 4); }
static void pd(uint8_t *p, int o, double v) { memcpy(p + o, &v, 8); }
static void pf(uint8_t *p, int o, float v) { memcpy(p + o, &v, 4); }
static uint32_t res(uint32_t t) { uint32_t h = 0; w_wpfgfx_cor3_MilResource_CreateOrAddRefOnChannel(ch, t, &h); return h; }
static void send(const void *p, uint32_t n) { w_wpfgfx_cor3_MilResource_SendCommand(p, n, 0, ch); }
static void big(const void *hd, uint32_t hn, const void *x, uint32_t xn) {
    w_wpfgfx_cor3_MilChannel_BeginCommand(ch, hd, hn, xn); w_wpfgfx_cor3_MilChannel_AppendCommandData(ch, x, xn); w_wpfgfx_cor3_MilChannel_EndCommand(ch);
}
static int W, H;
static int dark(const uint8_t *px, int x, int y) { if (x < 0 || y < 0 || x >= W || y >= H) return 0; return px[((size_t)y * W + x) * 4 + 1] < 160; }

int main(int argc, char **argv) {
    char base[1024], recpath[1100], live[1100];
    snprintf(base, sizeof base, "%s", argc > 1 ? argv[1] : "/tmp/daisy-wpf-hello");
    snprintf(recpath, sizeof recpath, "%s.milrec", base); snprintf(live, sizeof live, "%s-live.png", base);

    /* classification */
    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
    void *raw[9] = {0}; w_presentationnative_cor3_MILGetClassificationTables(raw); clock_gettime(CLOCK_MONOTONIC, &t1);
    tables[0] = raw[0]; tables[1] = raw[1]; tables[2] = raw[2];
    double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    int maxc = 0; for (int cp = 0; cp <= 0x10FFFF; cp += 7) if (klass(cp) > maxc) maxc = klass(cp);
    arm("the tables build from the system's ICU, every class below UnicodeClass.Max (0x1D8)", raw[0] && raw[1] && maxc < 0x1D8, "highest class %d, built in %.0f ms", maxc, ms);
    attr A = at_('A'), five = at_('5'), sp = at_(' '), lf = at_('\n'), cr = at_('\r'), ps = at_(0x2029), alef = at_(0x5D0), acute = at_(0x301),
         han = at_(0x4E00), hi = at_(0xD83D), emoji = at_(0x1F600), comma = at_(',');
    arm("'A': Latin, strong, a letter on the fast text path, left-to-right",
        A.script == 0x1F && A.item == 5 && (A.flags & (F_LETTER | F_FASTTEXT)) == (F_LETTER | F_FASTTEXT) && !(A.flags & F_COMPLEX) && A.bidi == 0, "script %x item %d flags %x bidi %d", A.script, A.item, A.flags, A.bidi);
    arm("'5': the Digit script, DigitClass, the digit flag, European number", five.script == 0x3D && five.item == 0 && (five.flags & F_DIGIT) && five.bidi == 3, "script %x item %d flags %x bidi %d", five.script, five.item, five.flags, five.bidi);
    arm("space and comma are fast text; space is white space, comma a common separator", (sp.flags & F_SPACE) && (sp.flags & F_FASTTEXT) && sp.bidi == 18 && (comma.flags & F_FASTTEXT) && comma.bidi == 6,
        "space %x/%d comma %x/%d", sp.flags, sp.bidi, comma.flags, comma.bidi);
    arm("LF and CR end a line and are CRLF; PARAGRAPH SEPARATOR ends a paragraph", (lf.flags & (F_LINEBREAK | F_CRLF)) == (F_LINEBREAK | F_CRLF) && (cr.flags & (F_LINEBREAK | F_CRLF)) == (F_LINEBREAK | F_CRLF) && (ps.flags & F_PARABREAK),
        "%x %x %x", lf.flags, cr.flags, ps.flags);
    arm("Hebrew alef is right-to-left and complex; a combining acute is a simple mark, complex; U+4E00 is CJK ideographic",
        alef.script == 0x19 && (alef.flags & (F_RTL | F_COMPLEX)) == (F_RTL | F_COMPLEX) && alef.bidi == 1 && acute.item == 7 && (acute.flags & F_COMPLEX) && han.script == 0xA && (han.flags & F_IDEO),
        "alef %x/%x acute %d/%x han %x/%x", alef.script, alef.flags, acute.item, acute.flags, han.script, han.flags);
    arm("a high surrogate is 'extended' and an emoji (plane 1) is reached through the plane table", (hi.flags & F_EXTENDED) && !(emoji.flags & F_FASTTEXT) && klass(0x1F600) != klass('A'),
        "surrogate %x emoji class %d flags %x", hi.flags, klass(0x1F600), emoji.flags);

    /* DirectWrite */
    void *fac = 0, *coll = 0, *fam = 0, *font = 0, *face = 0; uint32_t idx = 0; int32_t exists = 0;
    w_dwrite_DWriteCreateFactory(0, 0, &fac);
    HR hr = CALL(fac, 3, HR (*)(void *, void **, int32_t), &coll, 0);
    uint16_t segoe[] = {'S', 'e', 'g', 'o', 'e', ' ', 'U', 'I', 0}, helv[] = {'H', 'e', 'l', 'v', 'e', 't', 'i', 'c', 'a', 0}, nope[] = {'N', 'o', 'p', 'e', 'X', 0};
    uint32_t nfam = coll ? CALL(coll, 3, uint32_t (*)(void *)) : 0;
    if (!hr) hr = CALL(coll, 5, HR (*)(void *, const uint16_t *, uint32_t *, int32_t *), segoe, &idx, &exists);
    uint32_t hidx = 0, nidx = 0; int32_t hex = 0, nex = 1;
    CALL(coll, 5, HR (*)(void *, const uint16_t *, uint32_t *, int32_t *), helv, &hidx, &hex);
    CALL(coll, 5, HR (*)(void *, const uint16_t *, uint32_t *, int32_t *), nope, &nidx, &nex);
    arm("the system collection lists the Mac's families; Segoe UI and Helvetica are found, an unknown name is not", !hr && nfam > 20 && exists && hex && !nex, "%u families, segoe %d helvetica %d unknown %d", nfam, exists, hex, nex);
    CALL(coll, 4, HR (*)(void *, uint32_t, void **), idx, &fam);
    void *names = 0; uint16_t nb[64] = {0}; CALL(fam, 6, HR (*)(void *, void **), &names);
    if (names) CALL(names, 8, HR (*)(void *, uint32_t, uint16_t *, uint32_t), 0, nb, 64);
    arm("the Segoe UI stand-in answers to its Windows name", nb[0] == 'S' && nb[6] == 'U' && nb[8] == 0, "%c%c%c%c%c%c%c%c", nb[0], nb[1], nb[2], nb[3], nb[4], nb[5], nb[6], nb[7]);
    CALL(fam, 7, HR (*)(void *, uint32_t, uint32_t, uint32_t, void **), 400, 5, 0, &font);
    uint32_t wt = CALL(font, 4, uint32_t (*)(void *)), sty = CALL(font, 6, uint32_t (*)(void *));
    void *bold = 0; CALL(fam, 7, HR (*)(void *, uint32_t, uint32_t, uint32_t, void **), 700, 5, 0, &bold);
    uint32_t bwt = bold ? CALL(bold, 4, uint32_t (*)(void *)) : 0;
    arm("GetFirstMatchingFont: regular gives weight 400 upright, bold gives 700", wt == 400 && sty == 0 && bwt == 700, "%u/%u bold %u", wt, sty, bwt);
    CALL(font, 13, HR (*)(void *, void **), &face);
    CTFontRef ct = dwrite_ctfont(face);
    struct { uint16_t upem, asc, dsc; int16_t gap; uint16_t cap, xh; int16_t ulp; uint16_t ult; int16_t stp; uint16_t stt; } m;
    CALL(face, 8, void (*)(void *, void *), &m);
    arm("font metrics: design units per em is the font's own, cap and x height match CoreText's",
        ct && m.upem == CTFontGetUnitsPerEm(ct) && fabs(m.cap - CTFontGetCapHeight(ct)) <= 1 && fabs(m.xh - CTFontGetXHeight(ct)) <= 1 && m.asc > m.cap && m.dsc > 0,
        "upem %u (ct %u) asc %u dsc %u gap %d cap %u xh %u", m.upem, ct ? CTFontGetUnitsPerEm(ct) : 0, m.asc, m.dsc, m.gap, m.cap, m.xh);
    const void *tdata = 0; uint32_t tsize = 0; void *tctx = 0; int32_t tex = 0;
    CALL(face, 12, HR (*)(void *, uint32_t, const void **, uint32_t *, void **, int32_t *), 'c' | 'm' << 8 | 'a' << 16 | 'p' << 24, &tdata, &tsize, &tctx, &tex);
    arm("TryGetFontTable takes DWrite's tag order and hands back the cmap table (version 0)", tex && tsize > 4 && ((const uint8_t *)tdata)[0] == 0 && ((const uint8_t *)tdata)[1] == 0, "exists %d size %u", tex, tsize);
    CALL(face, 13, void (*)(void *, void *), tctx);

    /* "Hello, World" the way the simple text path lays it out */
    static const char *text = "Hello, World"; enum { N = 12 }; const double em = 24;
    uint32_t cps[N]; uint16_t gi[N]; for (int i = 0; i < N; i++) cps[i] = (uint8_t)text[i];
    CALL(face, 11, HR (*)(void *, const uint32_t *, uint32_t, uint16_t *), cps, N, gi);
    struct { int32_t lsb; uint32_t adv; int32_t rsb, tsb; uint32_t advh; int32_t bsb, vorg; } gm[N];
    CALL(face, 10, HR (*)(void *, const uint16_t *, uint32_t, void *, int32_t), gi, N, gm, 0);
    CTFontRef f24 = CTFontCreateCopyWithAttributes(ct, em, 0, 0); UniChar u[N]; CGGlyph cg[N]; CGSize ca[N]; CGRect bb[N];
    for (int i = 0; i < N; i++) u[i] = (UniChar)text[i];
    CTFontGetGlyphsForCharacters(f24, u, cg, N); CTFontGetAdvancesForGlyphs(f24, kCTFontOrientationHorizontal, cg, ca, N);
    CTFontGetBoundingRectsForGlyphs(f24, kCTFontOrientationHorizontal, cg, bb, N);
    int same = 1; double worst = 0; float adv[N];
    for (int i = 0; i < N; i++) { same &= gi[i] == cg[i]; adv[i] = (float)(gm[i].adv * em / m.upem); double d = fabs(adv[i] - ca[i].width); if (d > worst) worst = d; }
    arm("glyph indices for \"Hello, World\" are CoreText's", same && gi[0], "H=%u (ct %u) o=%u (ct %u)", gi[0], cg[0], gi[4], cg[4]);
    arm("design advances at 24 px equal CoreText's advances within one design unit", worst <= em / m.upem + 1e-6, "worst difference %.5f px (one unit %.5f), H advance %.3f", worst, em / m.upem, adv[0]);
    void *an = 0; CALL(fac, 21, HR (*)(void *, void **), &an);
    uint16_t txt[N], cl[N], tp[N], g2[N], gp[N]; uint32_t got = 0; float a2[N], off[2 * N];
    for (int i = 0; i < N; i++) txt[i] = (uint16_t)text[i];
    HR h1 = CALL(an, 7, HR (*)(void *, const uint16_t *, uint32_t, void *, int32_t, int32_t, const void *, const uint16_t *, void *, const void *, const uint32_t *, uint32_t, uint32_t, uint16_t *, uint16_t *, uint16_t *, uint16_t *, uint32_t *),
                 txt, N, face, 0, 0, 0, 0, 0, 0, 0, 0, N, cl, tp, g2, gp, &got);
    HR h2 = CALL(an, 8, HR (*)(void *, const uint16_t *, const uint16_t *, uint16_t *, uint32_t, const uint16_t *, const uint16_t *, uint32_t, void *, float, int32_t, int32_t, const void *, const uint16_t *, const void *, const uint32_t *, uint32_t, float *, float *),
                 txt, cl, tp, N, g2, gp, got, face, (float)em, 0, 0, 0, 0, 0, 0, 0, a2, off);
    /* shaped advances are CoreText's line advances (kerning included), not the nominal ones */
    CFStringRef hs = CFStringCreateWithCharacters(0, txt, N); const void *hk[] = {kCTFontAttributeName}, *hv[] = {f24};
    CFDictionaryRef ha = CFDictionaryCreate(0, hk, hv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef has_ = CFAttributedStringCreate(0, hs, ha); CTLineRef hl = CTLineCreateWithAttributedString(has_);
    CGSize la[N] = {{0}}; CFArrayRef hr_ = CTLineGetGlyphRuns(hl); CFIndex at_ = 0;
    for (CFIndex r = 0; r < CFArrayGetCount(hr_); r++) { CTRunRef run = CFArrayGetValueAtIndex(hr_, r); CFIndex k = CTRunGetGlyphCount(run); if (at_ + k <= N) CTRunGetAdvances(run, CFRangeMake(0, 0), la + at_); at_ += k; }
    int asame = !h1 && !h2 && got == N && at_ == N; int kerned = 0;
    for (int i = 0; asame && i < N; i++) { asame = g2[i] == gi[i] && fabs(a2[i] - la[i].width) < 1e-3 && cl[i] == i; kerned |= fabs(a2[i] - adv[i]) > 1e-3; }
    arm("the text analyzer's glyphs are the nominal ones, one cluster per character, and its advances are CoreText's shaped (kerned) advances",
        asame, "hr %08x %08x count %u, kerning applied %d", h1, h2, got, kerned);
    CFRelease(hl); CFRelease(has_); CFRelease(ha); CFRelease(hs);

    /* the glyph run through the transport, drawn */
    setenv("DAISY_MIL_RECORD", recpath, 1); wpfgfx_record_reset();
    void *conn = 0; w_wpfgfx_cor3_WgxConnection_Create(0, &conn); w_wpfgfx_cor3_MilConnection_CreateChannel(conn, 0, &ch);
    uint32_t tg = res(46); uint8_t tp92[92] = {0}; uint64_t hwnd = 0; float white[4] = {1, 1, 1, 1};
    pu(tp92, 0, 0x31); pu(tp92, 4, tg); memcpy(tp92 + 8, &hwnd, 8); pu(tp92, 32, 240); pu(tp92, 36, 60); memcpy(tp92 + 40, white, 16); send(tp92, 92);
    uint32_t black = res(75); uint8_t sb[48] = {0}; pu(sb, 0, 0x7e); pu(sb, 4, black); pd(sb, 8, 1); float k[4] = {0, 0, 0, 1}; memcpy(sb + 16, k, 16); send(sb, 48);
    const float ox = 10, oy = 40;
    uint32_t run = res(42); uint8_t gh[74] = {0}; void *fp = font; CALL(font, 1, uint32_t (*)(void *));   /* the engine owns this reference */
    pu(gh, 0, 0x3a); pu(gh, 4, run); memcpy(gh + 8, &fp, 8); pf(gh, 20, ox); pf(gh, 24, oy); pf(gh, 28, (float)em);
    pd(gh, 32, ox); pd(gh, 40, oy - em); pd(gh, 48, 200); pd(gh, 56, em * 1.4); uint16_t cnt = N; memcpy(gh + 64, &cnt, 2);
    uint8_t gv[N * 6]; memcpy(gv, gi, N * 2); memcpy(gv + N * 2, adv, N * 4); big(gh, 74, gv, N * 6);
    uint8_t rd[16] = {0}; pu(rd, 0, 16); pu(rd, 4, 0x49); pu(rd, 8, black); pu(rd, 12, run);
    uint32_t rdh = res(43); uint8_t rh[12]; pu(rh, 0, 0x18); pu(rh, 4, rdh); pu(rh, 8, 16); big(rh, 12, rd, 16);
    uint32_t root = res(39); uint8_t vc[12]; pu(vc, 0, 0x22); pu(vc, 4, root); pu(vc, 8, rdh); send(vc, 12);
    uint8_t sr[12]; pu(sr, 0, 0x35); pu(sr, 4, tg); pu(sr, 8, root); send(sr, 12);
    w_wpfgfx_cor3_MilComposition_SyncFlush(ch);
    uint8_t *px = 0; int okr = wpfgfx_render(wpfgfx_channel_id(ch), tg, &px, &W, &H);
    if (okr) wpfgfx_write_png(live, px, W, H);
    /* every glyph with ink has dark pixels inside its own box: pen x + CoreText's bounds at 24 px, baseline at y 40 */
    int inked = 0, want = 0, outside = 0; double x = ox; int ux0 = 9999, uy0 = 9999, ux1 = -1, uy1 = -1;
    for (int i = 0; okr && i < N; i++) {
        if (!CGRectIsEmpty(bb[i])) {
            int x0 = (int)floor(x + bb[i].origin.x), x1 = (int)ceil(x + bb[i].origin.x + bb[i].size.width);
            int y0 = (int)floor(oy - bb[i].origin.y - bb[i].size.height), y1 = (int)ceil(oy - bb[i].origin.y);
            int any = 0; for (int y = y0; y < y1; y++) for (int xx = x0; xx < x1; xx++) any |= dark(px, xx, y);
            want++; inked += any;
            if (x0 < ux0) ux0 = x0; if (y0 < uy0) uy0 = y0; if (x1 > ux1) ux1 = x1; if (y1 > uy1) uy1 = y1;
        }
        x += adv[i];
    }
    for (int y = 0; okr && y < H; y++) for (int xx = 0; xx < W; xx++) if (dark(px, xx, y) && (xx < ux0 - 1 || xx > ux1 || y < uy0 - 1 || y > uy1)) outside++;
    arm("each of the 11 inked glyphs of \"Hello, World\" has dark pixels inside its own CoreText box", okr && inked == want && want == 11, "%d of %d", inked, want);
    arm("no dark pixel falls outside the union of the glyph boxes (within a pixel)", okr && outside == 0, "%d stray pixels, boxes x %d-%d y %d-%d", outside, ux0, ux1, uy0, uy1);
    /* the H's left stem: CoreText's left bearing places it; the pixel column there is dark across the cap height */
    int stem = (int)floor(ox + bb[0].origin.x) + 1, col = 0;
    for (int y = (int)(oy - m.cap * em / m.upem) + 2; y < (int)oy - 1; y++) col += dark(px, stem, y);
    arm("the H's left stem stands at its bearing: a dark column from cap height to the baseline", okr && col >= (int)(m.cap * em / m.upem) - 4, "%d dark pixels in column %d", col, stem);

    /* the recording: the font is found again by its record, and the picture is the same */
    w_wpfgfx_cor3_MilConnection_DestroyChannel(ch); wpfgfx_record_reset();
    int made = wpfgfx_replay(recpath, base); char out[1200]; snprintf(out, sizeof out, "%s-1-%u.png", base, tg);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(0, (const uint8_t *)out, (CFIndex)strlen(out), 0);
    CGImageSourceRef is = CGImageSourceCreateWithURL(url, 0); CGImageRef im = is ? CGImageSourceCreateImageAtIndex(is, 0, 0) : 0;
    int diff = -1;
    if (im && okr) {
        uint8_t *rp = calloc((size_t)W * H, 4); CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef cx = CGBitmapContextCreate(rp, W, H, 8, W * 4, cs, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
        CGContextDrawImage(cx, CGRectMake(0, 0, W, H), im); CGContextRelease(cx); CGColorSpaceRelease(cs);
        diff = 0; for (size_t i = 0; i < (size_t)W * H * 4; i++) diff += rp[i] != px[i];
        free(rp);
    }
    arm("the recording replays the text: the font comes back from its record and the PNG equals the live picture", made == 1 && diff == 0, "%d PNGs, %d bytes differ", made, diff);
    if (im) CGImageRelease(im);
    if (is) CFRelease(is);
    if (url) CFRelease(url);
    free(px); CFRelease(f24);
    printf("%d ok, %d failed\n", ok, bad);
    return bad != 0;
}
