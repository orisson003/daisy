/* wpfgfx_cor3 (milcore): the composition engine. It keeps the resources the DUCE stream describes and draws each
   window's visual tree with CoreGraphics into that window's surface.

   Resources. Every committed batch (wpfgfx_chan.c) is read here, packet by packet:
   - MilCmdChannelCreateResource / DeleteResource / DuplicateHandle make, drop and copy handle slots, per channel;
   - visual packets (offset, transform, clip, alpha, content, children) update a visual's fields;
   - hwnd-target packets (create, root, clear colour, window settings) update a target;
   - MilCmdBitmapSource hands the engine an IWICBitmapSource;
   - every other packet addressed to a live handle (brushes, pens, transforms, geometries, render data) is kept whole as
     the resource's current value and read when drawn. Packet layouts are the managed side's (dotnet/wpf release/8.0,
     Common/Graphics/Generated/wgx_commands.cs, Pack=1 explicit offsets), so offsets below are byte offsets.

   Drawing. A target is cleared to its clear colour and its root visual drawn: per visual, offset then transform, then
   clip (in the visual's own space), alpha as a transparency layer, its content (render data), then its children in
   order. Render data is the record stream of RenderData.cs: {int Size; MILCMD Id} + the instruction struct, Size
   counting the 8-byte header; pushes (clip, opacity, transform, guidelines) nest until their Pop.

   Colours arrive as scRGB floats (CompositionResourceManager.ColorToMilColorF: Color.ScR...); they are turned back
   into sRGB bytes with WPF's own ScRgbTosRgb and drawn in sRGB, so a #DDDDDD brush paints exactly 0xDD. Gradients in
   ScRgbLinearInterpolation mode interpolate in linear sRGB, SRgbLinearInterpolation in sRGB, as WPF does.

   Pixel geometry: WPF and CoreGraphics both centre pixels on half-integers, so a rectangle at (10, 10) 20 wide covers
   columns 10-29 in both, and edges between pixels are anti-aliased the same way.

   Glyph runs are drawn with CoreText from the IDWriteFont they carry (dwrite.c), grayscale anti-aliased.

   Not drawn yet (each skipped, never approximated as something else): Drawing content
   (DrawingGroup and friends), image/visual/drawing brushes, dash styles, brush RelativeTransform, Reflect/Repeat gradient
   spread (drawn as Pad), opacity masks, effects, animations (the base values are drawn), arc segments' gaps flags,
   3D. */
#ifndef DAISY_W32
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <ImageIO/ImageIO.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "w64.h"

void wpfgfx_lock(void); void wpfgfx_unlock(void);
void *w64_native_fn(const char *, const char *);
void w64_argb(void *dc, int x, int y, int w, int h, const uint32_t *px, int sw, int sh, int grey);   /* draw.h */
void wpfgfx_record(uint32_t kind, uint32_t ch, const void *p, uint32_t n);   /* wpfgfx_chan.c */
CTFontRef dwrite_ctfont(void *font); int dwrite_describe(void *font, char *ps, int cap, uint32_t *traits, int *sysui);   /* dwrite.c */
CTFontRef dwrite_font_from_record(int sysui, uint32_t traits, const char *ps); uint32_t dwrite_sims(void *font);

/* MILCMD values (wgx_command_types.h, release/8.0) */
enum {
    C_CREATE = 0x07, C_DELETE = 0x08, C_DUP = 0x09, C_BITMAPSOURCE = 0x0c, C_RENDERDATA = 0x18, C_GLYPHRUN = 0x3a,
    C_VSETOFFSET = 0x1b, C_VSETTRANSFORM = 0x1c, C_VSETCLIP = 0x1f, C_VSETALPHA = 0x20, C_VSETCONTENT = 0x22,
    C_VREMOVEALL = 0x24, C_VREMOVE = 0x25, C_VINSERT = 0x26,
    C_HWNDTARGET = 0x31, C_TSETTINGS = 0x33, C_TSETROOT = 0x35, C_TSETCLEAR = 0x36,
    C_TRANSFORMGROUP = 0x72, C_TRANSLATE = 0x73, C_SCALE = 0x74, C_SKEW = 0x75, C_ROTATE = 0x76, C_MATRIX = 0x77,
    C_LINEGEOM = 0x78, C_RECTGEOM = 0x79, C_ELLIPSEGEOM = 0x7a, C_GEOMGROUP = 0x7b, C_COMBINEDGEOM = 0x7c, C_PATHGEOM = 0x7d,
    C_SOLID = 0x7e, C_LINEAR = 0x7f, C_RADIAL = 0x80, C_PEN = 0x86,
    /* render-data instructions */
    I_LINE = 0x3e, I_LINE_A, I_RECT, I_RECT_A, I_RRECT, I_RRECT_A, I_ELLIPSE, I_ELLIPSE_A, I_GEOMETRY, I_IMAGE, I_IMAGE_A,
    I_GLYPHRUN, I_DRAWING, I_VIDEO, I_VIDEO_A, I_PUSHCLIP, I_PUSHMASK, I_PUSHOPACITY, I_PUSHOPACITY_A, I_PUSHTRANSFORM,
    I_PUSHGUIDES, I_PUSHGUIDEY1, I_PUSHGUIDEY2, I_PUSHEFFECT, I_POP,
};

/* ---------------------------------------------------------------- the engine's resource table */
typedef struct { uint32_t *kids, nk, ck; double ox, oy, alpha; uint32_t xf, clip, content; } vis;
typedef struct { uint64_t hwnd; uint32_t w, h, root; float clear[4]; } tgt;
typedef struct { uint32_t type; void *bmp; uint8_t *pk; uint32_t npk; vis *v; tgt *t; } sres;
typedef struct { sres *r; uint32_t n; } stab;
static stab g_srv[256];
static int g_offline;   /* replaying a recording: bitmap pointers in it belong to another run */

static void com_call(void *p, int slot) { if (p) GCALL(uint32_t, ((WINAPI64 uint32_t (*)(void *))(*(void ***)p)[slot]), 1, p); }
static sres *slot(uint32_t ch, uint32_t h, int make) {
    if (ch >= 256 || !h) return 0;
    stab *t = &g_srv[ch];
    if (h >= t->n) {
        if (!make || h > 0x1000000) return 0;
        uint32_t n = (h + 256) & ~255u; sres *r = realloc(t->r, n * sizeof *r); if (!r) return 0;
        memset(r + t->n, 0, (n - t->n) * sizeof *r); t->r = r; t->n = n;
    }
    return &t->r[h];
}
static sres *live(uint32_t ch, uint32_t h) { sres *s = slot(ch, h, 0); return s && s->type ? s : 0; }
/* little-endian fields of a packet, 0 past its end */
static uint32_t U(const uint8_t *p, uint32_t n, uint32_t o) { uint32_t v = 0; if (o + 4 <= n) memcpy(&v, p + o, 4); return v; }
static double D(const uint8_t *p, uint32_t n, uint32_t o) { double v = 0; if (o + 8 <= n) memcpy(&v, p + o, 8); return v; }
static float F(const uint8_t *p, uint32_t n, uint32_t o) { float v = 0; if (o + 4 <= n) memcpy(&v, p + o, 4); return v; }
static uint64_t Q(const uint8_t *p, uint32_t n, uint32_t o) { uint64_t v = 0; if (o + 8 <= n) memcpy(&v, p + o, 8); return v; }
/* MILCMD_GLYPHRUN_CREATE carries an IDWriteFont the managed side AddRef'd for the engine (GetDWriteFontAddRef) */
static void *glyphrun_font(const sres *s) { void *f = 0; if (s->pk && s->npk >= 16 && U(s->pk, s->npk, 0) == C_GLYPHRUN) memcpy(&f, s->pk + 8, sizeof f); return f; }
static void clear_slot(sres *s) {
    if (!g_offline) { com_call(s->bmp, 2); com_call(glyphrun_font(s), 2); }
    free(s->pk); if (s->v) free(s->v->kids);
    free(s->v); free(s->t); memset(s, 0, sizeof *s);
}
static vis *visual(sres *s) {
    if (!s->v && (s->v = calloc(1, sizeof *s->v))) s->v->alpha = 1;
    return s->v;
}
static tgt *target(sres *s) { if (!s->t) s->t = calloc(1, sizeof *s->t); return s->t; }

/* ---------------------------------------------------------------- fonts across runs
   A recording keeps a glyph run's font pointer, which means nothing in another process. The first time the engine meets
   a font it records how to find it again (record kind 11: u64 pointer, u32 traits, u32 system-UI flag, PostScript
   name); a replay maps the pointer back to that font */
typedef struct { uint64_t ptr; CTFontRef ct; uint32_t sims; } fmap;
static fmap g_fonts[256]; static int g_nfonts;
static void note_font(uint32_t ch, void *font) {
    for (int i = 0; i < g_nfonts; i++) if (g_fonts[i].ptr == (uint64_t)(uintptr_t)font) return;
    uint8_t rec[16 + 256] = {0}; uint32_t traits = 0; int sysui = 0;
    if (!font || !dwrite_describe(font, (char *)rec + 16, 255, &traits, &sysui)) return;
    traits |= dwrite_sims(font) << 16;   /* simulations ride above the CoreText traits */
    uint64_t p = (uint64_t)(uintptr_t)font; uint32_t sui = (uint32_t)sysui; memcpy(rec, &p, 8); memcpy(rec + 8, &traits, 4); memcpy(rec + 12, &sui, 4);
    if (g_nfonts < 256) g_fonts[g_nfonts++].ptr = p;
    wpfgfx_record(11, ch, rec, 16 + (uint32_t)strlen((char *)rec + 16) + 1);
}
static void replay_font(const uint8_t *p, uint32_t n) {
    if (n < 17 || g_nfonts >= 256) return;
    uint64_t ptr; uint32_t traits, sui; memcpy(&ptr, p, 8); memcpy(&traits, p + 8, 4); memcpy(&sui, p + 12, 4);
    char name[256]; memcpy(name, p + 16, n - 16 < 255 ? n - 16 : 255); name[255] = 0;
    CTFontRef f = dwrite_font_from_record((int)sui, traits & 0xffff, name);
    if (f) { g_fonts[g_nfonts].ptr = ptr; g_fonts[g_nfonts].sims = traits >> 16; g_fonts[g_nfonts++].ct = f; }
}
static CTFontRef font_of(void *ptr, uint32_t *sims) {
    *sims = 0;
    if (!g_offline) { *sims = dwrite_sims(ptr); return dwrite_ctfont(ptr); }
    for (int i = 0; i < g_nfonts; i++) if (g_fonts[i].ptr == (uint64_t)(uintptr_t)ptr) { *sims = g_fonts[i].sims; return g_fonts[i].ct; }
    return 0;
}

/* ---------------------------------------------------------------- batches */
static void present_channel(uint32_t ch);
void wpfgfx_engine_batch(uint32_t ch, const uint8_t *p, uint32_t n) {
    int drew = 0;
    wpfgfx_lock();
    for (uint32_t o = 0; o + 4 <= n; ) {
        uint32_t sz; memcpy(&sz, p + o, 4);
        if (sz < 4 || sz > n - o - 4) { fprintf(stderr, "wpfgfx: channel %u: malformed batch item at %u (size %u of %u)\n", ch, o, sz, n); break; }
        const uint8_t *c = p + o + 4; uint32_t type = U(c, sz, 0), h = U(c, sz, 4); sres *s;
        switch (type) {
        case C_CREATE: if ((s = slot(ch, h, 1))) { clear_slot(s); s->type = U(c, sz, 8); } break;
        case C_DELETE: if ((s = slot(ch, h, 0))) clear_slot(s); break;
        case C_DUP: {
            sres *a = live(ch, h), *b = slot(U(c, sz, 8), U(c, sz, 12), 1);
            if (!a || !b || a == b) break;
            clear_slot(b); b->type = a->type; b->bmp = a->bmp; if (!g_offline) com_call(b->bmp, 1);
            if (a->pk && (b->pk = malloc(a->npk))) { memcpy(b->pk, a->pk, a->npk); b->npk = a->npk; }
            if (a->v && (b->v = malloc(sizeof *b->v))) { *b->v = *a->v; b->v->kids = 0; b->v->nk = b->v->ck = 0;
                if (a->v->nk && (b->v->kids = malloc(a->v->nk * 4))) { memcpy(b->v->kids, a->v->kids, a->v->nk * 4); b->v->nk = b->v->ck = a->v->nk; } }
            if (a->t && (b->t = malloc(sizeof *b->t))) *b->t = *a->t;
            break; }
        case C_BITMAPSOURCE: {
            void *bp = 0; if (sz >= 16) memcpy(&bp, c + 8, sizeof bp);
            if (g_offline) break;
            if ((s = live(ch, h))) { com_call(s->bmp, 2); s->bmp = bp; } else com_call(bp, 2);
            break; }
        case C_VSETOFFSET: if ((s = live(ch, h)) && visual(s)) { s->v->ox = D(c, sz, 8); s->v->oy = D(c, sz, 16); } break;
        case C_VSETTRANSFORM: if ((s = live(ch, h)) && visual(s)) s->v->xf = U(c, sz, 8); break;
        case C_VSETCLIP: if ((s = live(ch, h)) && visual(s)) s->v->clip = U(c, sz, 8); break;
        case C_VSETALPHA: if ((s = live(ch, h)) && visual(s)) s->v->alpha = D(c, sz, 8); break;
        case C_VSETCONTENT: if ((s = live(ch, h)) && visual(s)) s->v->content = U(c, sz, 8); break;
        case C_VREMOVEALL: if ((s = live(ch, h)) && visual(s)) s->v->nk = 0; break;
        case C_VREMOVE: if ((s = live(ch, h)) && visual(s)) { vis *v = s->v; uint32_t k = U(c, sz, 8);
            for (uint32_t i = 0; i < v->nk; i++) if (v->kids[i] == k) { memmove(v->kids + i, v->kids + i + 1, (v->nk - i - 1) * 4); v->nk--; break; } }
            break;
        case C_VINSERT: if ((s = live(ch, h)) && visual(s)) { vis *v = s->v; uint32_t k = U(c, sz, 8), at = U(c, sz, 12);
            if (v->nk == v->ck) { uint32_t nc = v->ck ? v->ck * 2 : 8, *nk = realloc(v->kids, nc * 4); if (!nk) break; v->kids = nk; v->ck = nc; }
            if (at > v->nk) at = v->nk;
            memmove(v->kids + at + 1, v->kids + at, (v->nk - at) * 4); v->kids[at] = k; v->nk++; }
            break;
        case C_HWNDTARGET: if ((s = live(ch, h)) && target(s)) { tgt *t = s->t; t->hwnd = Q(c, sz, 8); t->w = U(c, sz, 32); t->h = U(c, sz, 36);
            for (int i = 0; i < 4; i++) t->clear[i] = F(c, sz, 40 + 4 * i); }
            break;
        case C_TSETROOT: if ((s = live(ch, h)) && target(s)) s->t->root = U(c, sz, 8); break;
        case C_TSETCLEAR: if ((s = live(ch, h)) && target(s)) for (int i = 0; i < 4; i++) s->t->clear[i] = F(c, sz, 8 + 4 * i); break;
        case C_TSETTINGS: if ((s = live(ch, h)) && target(s)) {   /* windowRect: RECT left, top, right, bottom */
            int32_t l = (int32_t)U(c, sz, 8), t = (int32_t)U(c, sz, 12), r = (int32_t)U(c, sz, 16), b = (int32_t)U(c, sz, 20);
            if (r > l && b > t) { s->t->w = (uint32_t)(r - l); s->t->h = (uint32_t)(b - t); } }
            break;
        default:   /* a resource's new value: kept whole */
            if (type >= 0x0d && sz >= 8 && (s = live(ch, h))) {
                uint8_t *k = malloc(sz);
                if (k) { memcpy(k, c, sz); if (!g_offline) com_call(glyphrun_font(s), 2); free(s->pk); s->pk = k; s->npk = sz; }
                if (k && type == C_GLYPHRUN && !g_offline) note_font(ch, glyphrun_font(s));
            }
        }
        if (type != 0x01) drew = 1;   /* anything but a bare sync flush can change a picture */
        o += 4 + sz + (4 - sz % 4) % 4;
    }
    wpfgfx_unlock();
    if (drew && !g_offline) present_channel(ch);
}
void wpfgfx_engine_channel_gone(uint32_t ch) {
    if (ch >= 256) return;
    wpfgfx_lock(); stab *t = &g_srv[ch];
    for (uint32_t i = 0; i < t->n; i++) clear_slot(&t->r[i]);
    free(t->r); t->r = 0; t->n = 0; wpfgfx_unlock();
}
uint32_t wpfgfx_engine_lookup(uint32_t ch, uint32_t h, void **bmp) {
    wpfgfx_lock(); sres *s = slot(ch, h, 0); uint32_t t = s ? s->type : 0; if (bmp) *bmp = s ? s->bmp : 0; wpfgfx_unlock(); return t;
}

/* ---------------------------------------------------------------- colours */
/* System.Windows.Media.Color.ScRgbTosRgb, the conversion WPF itself uses */
static uint8_t srgb_byte(float v) {
    if (!(v > 0.0f)) return 0;
    if (v <= 0.0031308f) return (uint8_t)(255.0f * v * 12.92f + 0.5f);
    if (v < 1.0f) return (uint8_t)(255.0f * (1.055f * (float)pow(v, 1.0 / 2.4) - 0.055f) + 0.5f);
    return 255;
}
static CGColorSpaceRef srgb(void) { static CGColorSpaceRef cs; if (!cs) cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB); return cs; }
static CGColorSpaceRef linear(void) { static CGColorSpaceRef cs; if (!cs) cs = CGColorSpaceCreateWithName(kCGColorSpaceLinearSRGB); return cs; }
static void color_of(const float *f, double opacity, CGFloat *o) {
    for (int i = 0; i < 3; i++) o[i] = srgb_byte(f[i]) / 255.0;
    double a = f[3] * opacity; o[3] = a < 0 ? 0 : a > 1 ? 1 : a;
}

/* ---------------------------------------------------------------- transforms */
static CGAffineTransform xform(uint32_t ch, uint32_t h, int depth) {
    sres *s = live(ch, h); if (!s || !s->pk || depth > 32) return CGAffineTransformIdentity;
    const uint8_t *p = s->pk; uint32_t n = s->npk;
    switch (U(p, n, 0)) {
    case C_TRANSLATE: return CGAffineTransformMakeTranslation(D(p, n, 8), D(p, n, 16));
    case C_SCALE: { double cx = D(p, n, 24), cy = D(p, n, 32);
        return CGAffineTransformMake(D(p, n, 8), 0, 0, D(p, n, 16), cx - D(p, n, 8) * cx, cy - D(p, n, 16) * cy); }
    case C_ROTATE: { double a = D(p, n, 8) * M_PI / 180, cx = D(p, n, 16), cy = D(p, n, 24), co = cos(a), si = sin(a);
        /* WPF's RotateTransform: M11 cos, M12 sin, M21 -sin, M22 cos, about the centre (clockwise on a y-down screen) */
        return CGAffineTransformMake(co, si, -si, co, cx - co * cx + si * cy, cy - si * cx - co * cy); }
    case C_SKEW: { double tx = tan(D(p, n, 8) * M_PI / 180), ty = tan(D(p, n, 16) * M_PI / 180), cx = D(p, n, 24), cy = D(p, n, 32);
        return CGAffineTransformMake(1, ty, tx, 1, -cy * tx, -cx * ty); }
    case C_MATRIX: return CGAffineTransformMake(D(p, n, 8), D(p, n, 16), D(p, n, 24), D(p, n, 32), D(p, n, 40), D(p, n, 48));
    case C_TRANSFORMGROUP: {   /* ChildrenSize bytes of handles after the 12-byte packet; the first child applies first */
        CGAffineTransform m = CGAffineTransformIdentity; uint32_t cb = U(p, n, 8);
        for (uint32_t i = 0; i + 4 <= cb && 12 + i + 4 <= n; i += 4) m = CGAffineTransformConcat(m, xform(ch, U(p, n, 12 + i), depth + 1));
        return m; }
    }
    return CGAffineTransformIdentity;
}

/* ---------------------------------------------------------------- geometry */
/* SVG-style endpoint arc to Beziers, for MIL_SEGMENT_ARC */
static void add_arc(CGMutablePathRef pa, const CGAffineTransform *m, CGPoint p0, CGPoint p1, double rx, double ry, double rot, int large, int sweep) {
    rx = fabs(rx); ry = fabs(ry);
    if (rx < 1e-9 || ry < 1e-9 || (p0.x == p1.x && p0.y == p1.y)) { CGPathAddLineToPoint(pa, m, p1.x, p1.y); return; }
    double phi = rot * M_PI / 180, cp = cos(phi), sp = sin(phi), dx = (p0.x - p1.x) / 2, dy = (p0.y - p1.y) / 2;
    double x1 = cp * dx + sp * dy, y1 = -sp * dx + cp * dy, l = x1 * x1 / (rx * rx) + y1 * y1 / (ry * ry);
    if (l > 1) { rx *= sqrt(l); ry *= sqrt(l); }
    double num = rx * rx * ry * ry - rx * rx * y1 * y1 - ry * ry * x1 * x1, den = rx * rx * y1 * y1 + ry * ry * x1 * x1;
    double k = sqrt(fmax(0, num / den)) * (large == sweep ? -1 : 1), cx1 = k * rx * y1 / ry, cy1 = -k * ry * x1 / rx;
    double cx = cp * cx1 - sp * cy1 + (p0.x + p1.x) / 2, cy = sp * cx1 + cp * cy1 + (p0.y + p1.y) / 2;
    double t1 = atan2((y1 - cy1) / ry, (x1 - cx1) / rx), dt = atan2((-y1 - cy1) / ry, (-x1 - cx1) / rx) - t1;
    if (sweep && dt < 0) dt += 2 * M_PI; else if (!sweep && dt > 0) dt -= 2 * M_PI;
    int segs = (int)ceil(fabs(dt) / (M_PI / 2)); double step = dt / segs, a = 4.0 / 3 * tan(step / 4);
    for (int i = 0; i < segs; i++) {
        double s0 = t1 + i * step, s1 = s0 + step;
        double e0x = cos(s0), e0y = sin(s0), e1x = cos(s1), e1y = sin(s1);
        double q[6] = {e0x - a * e0y, e0y + a * e0x, e1x + a * e1y, e1y - a * e1x, e1x, e1y};
        CGPoint pt[3]; for (int j = 0; j < 3; j++) { double ux = q[2 * j] * rx, uy = q[2 * j + 1] * ry; pt[j] = CGPointMake(cp * ux - sp * uy + cx, sp * ux + cp * uy + cy); }
        CGPathAddCurveToPoint(pa, m, pt[0].x, pt[0].y, pt[1].x, pt[1].y, pt[2].x, pt[2].y);
    }
}
/* MIL_PATHGEOMETRY (48 bytes: Size, Flags, Bounds, FigureCount) then figures: MIL_PATHFIGURE (40 bytes: BackSize, Flags,
   Count, Size, StartPoint, ...) then Count segments in sequence, each MIL_SEGMENT_* (Type 1 line 32 B, 2 bezier 64 B, 3 quadratic
   48 B, 4 arc 64 B, 5/6/7 poly: 16 B + Count points). Figure flag 4: closed */
static void add_figures(CGMutablePathRef pa, const CGAffineTransform *m, const uint8_t *p, uint32_t n) {
    if (n < 48) return;
    uint32_t nf = U(p, n, 40), o = 48;
    for (uint32_t f = 0; f < nf && o + 40 <= n; f++) {
        uint32_t fl = U(p, n, o + 4), cnt = U(p, n, o + 8); CGPoint cur = {D(p, n, o + 16), D(p, n, o + 24)};
        CGPathMoveToPoint(pa, m, cur.x, cur.y);
        uint32_t so = o + 40;
        for (uint32_t i = 0; i < cnt && so + 16 <= n; i++) {
            uint32_t ty = U(p, n, so), len;
            switch (ty) {
            case 1: cur = CGPointMake(D(p, n, so + 16), D(p, n, so + 24)); CGPathAddLineToPoint(pa, m, cur.x, cur.y); len = 32; break;
            case 2: cur = CGPointMake(D(p, n, so + 48), D(p, n, so + 56));
                CGPathAddCurveToPoint(pa, m, D(p, n, so + 16), D(p, n, so + 24), D(p, n, so + 32), D(p, n, so + 40), cur.x, cur.y); len = 64; break;
            case 3: cur = CGPointMake(D(p, n, so + 32), D(p, n, so + 40)); CGPathAddQuadCurveToPoint(pa, m, D(p, n, so + 16), D(p, n, so + 24), cur.x, cur.y); len = 48; break;
            case 4: { CGPoint to = {D(p, n, so + 16), D(p, n, so + 24)};
                add_arc(pa, m, cur, to, D(p, n, so + 32), D(p, n, so + 40), D(p, n, so + 48), U(p, n, so + 12) != 0, U(p, n, so + 56) != 0);
                cur = to; len = 64; break; }
            case 5: case 6: case 7: {
                uint32_t k = U(p, n, so + 12), per = ty == 5 ? 1 : ty == 6 ? 3 : 2; len = 16 + 16 * k;
                for (uint32_t j = 0; j + per <= k; j += per) {
                    double x[3], y[3]; for (uint32_t q = 0; q < per; q++) { x[q] = D(p, n, so + 16 + 16 * (j + q)); y[q] = D(p, n, so + 24 + 16 * (j + q)); }
                    if (per == 1) CGPathAddLineToPoint(pa, m, x[0], y[0]);
                    else if (per == 3) CGPathAddCurveToPoint(pa, m, x[0], y[0], x[1], y[1], x[2], y[2]);
                    else CGPathAddQuadCurveToPoint(pa, m, x[0], y[0], x[1], y[1]);
                    cur = CGPointMake(x[per - 1], y[per - 1]);
                }
                break; }
            default: if (fl & 4) CGPathCloseSubpath(pa); return;   /* an unknown segment type: nothing after it can be found */
            }
            so += len;
        }
        if (fl & 4) CGPathCloseSubpath(pa);
        o = so;   /* figures follow one another, as PathGeometry.cs walks them */
    }
}
/* the path of a geometry resource; *eo: even-odd fill (MilFillMode Alternate 0, Nonzero 1) */
static void add_geom(CGMutablePathRef pa, uint32_t ch, uint32_t h, CGAffineTransform outer, int *eo, int depth) {
    sres *s = live(ch, h); if (!s || !s->pk || depth > 32) return;
    const uint8_t *p = s->pk; uint32_t n = s->npk, ty = U(p, n, 0);
    uint32_t hx = ty == C_RECTGEOM ? U(p, n, 56) : ty == C_ELLIPSEGEOM ? U(p, n, 40) : ty == C_LINEGEOM ? U(p, n, 40) : U(p, n, 8);
    CGAffineTransform m = CGAffineTransformConcat(xform(ch, hx, 0), outer);
    switch (ty) {
    case C_RECTGEOM: { double rx = fabs(D(p, n, 8)), ry = fabs(D(p, n, 16)); CGRect r = CGRectMake(D(p, n, 24), D(p, n, 32), D(p, n, 40), D(p, n, 48));
        if (r.size.width < 0 || r.size.height < 0) break;   /* Rect.Empty */
        rx = fmin(rx, r.size.width / 2); ry = fmin(ry, r.size.height / 2);
        if (rx > 0 && ry > 0) CGPathAddRoundedRect(pa, &m, r, rx, ry); else CGPathAddRect(pa, &m, r);
        break; }
    case C_ELLIPSEGEOM: { double rx = fabs(D(p, n, 8)), ry = fabs(D(p, n, 16)), cx = D(p, n, 24), cy = D(p, n, 32);
        CGPathAddEllipseInRect(pa, &m, CGRectMake(cx - rx, cy - ry, 2 * rx, 2 * ry)); break; }
    case C_LINEGEOM: CGPathMoveToPoint(pa, &m, D(p, n, 8), D(p, n, 16)); CGPathAddLineToPoint(pa, &m, D(p, n, 24), D(p, n, 32)); break;
    case C_PATHGEOM: { uint32_t cb = U(p, n, 16); if (eo) *eo = U(p, n, 12) == 0;
        if (20 + cb <= n) add_figures(pa, &m, p + 20, cb); break; }
    case C_GEOMGROUP: { uint32_t cb = U(p, n, 16); if (eo) *eo = U(p, n, 12) == 0;
        for (uint32_t i = 0; i + 4 <= cb && 20 + i + 4 <= n; i += 4) add_geom(pa, ch, U(p, n, 20 + i), m, 0, depth + 1);
        break; }
    case C_COMBINEDGEOM: {   /* MilCombineMode: Union 0, Intersect 1, Xor 2, Exclude 3 */
        CGMutablePathRef a = CGPathCreateMutable(), b = CGPathCreateMutable(); int ea = 0, eb = 0;
        add_geom(a, ch, U(p, n, 16), m, &ea, depth + 1); add_geom(b, ch, U(p, n, 20), m, &eb, depth + 1);
        CGPathRef r = 0; uint32_t mode = U(p, n, 12);
        if (__builtin_available(macOS 14, *)) {
            r = mode == 1 ? CGPathCreateCopyByIntersectingPath(a, b, ea) : mode == 2 ? CGPathCreateCopyBySymmetricDifferenceOfPath(a, b, ea)
              : mode == 3 ? CGPathCreateCopyBySubtractingPath(a, b, ea) : CGPathCreateCopyByUnioningPath(a, b, ea);
        }
        CGPathAddPath(pa, 0, r ? r : a);   /* before macOS 14: the first geometry alone */
        if (r) CGPathRelease(r);
        CGPathRelease(a); CGPathRelease(b); break; }
    }
}

/* ---------------------------------------------------------------- brushes and pens */
typedef struct { CGContextRef c; uint32_t ch; int depth; } rctx;
static CGGradientRef gradient(const uint8_t *p, uint32_t n, uint32_t head, uint32_t cb, int scrgb, double opacity) {
    uint32_t k = cb / 24; if (!k || head + 24 * k > n) return 0;
    CGFloat *comp = malloc(k * 4 * sizeof *comp), *loc = malloc(k * sizeof *loc); uint32_t *ord = malloc(k * 4);
    for (uint32_t i = 0; i < k; i++) ord[i] = i;
    for (uint32_t i = 1; i < k; i++) for (uint32_t j = i; j > 0 && D(p, n, head + 24 * ord[j]) < D(p, n, head + 24 * ord[j - 1]); j--) { uint32_t t = ord[j]; ord[j] = ord[j - 1]; ord[j - 1] = t; }
    for (uint32_t i = 0; i < k; i++) {   /* MIL_GRADIENTSTOP: Position (double), Color (MilColorF) */
        uint32_t o = head + 24 * ord[i]; float f[4]; for (int q = 0; q < 4; q++) f[q] = F(p, n, o + 8 + 4 * q);
        double at = D(p, n, o); loc[i] = at < 0 ? 0 : at > 1 ? 1 : at;
        if (scrgb) { for (int q = 0; q < 3; q++) comp[4 * i + q] = f[q] < 0 ? 0 : f[q] > 1 ? 1 : f[q]; comp[4 * i + 3] = fmin(1, fmax(0, f[3] * opacity)); }
        else color_of(f, opacity, comp + 4 * i);
    }
    CGGradientRef g = CGGradientCreateWithColorComponents(scrgb ? linear() : srgb(), comp, loc, k);
    free(comp); free(loc); free(ord); return g;
}
/* fill the context's current clip region (already set to the shape) with a gradient brush; bbox: the shape's bounds */
static void fill_gradient(rctx *r, const uint8_t *p, uint32_t n, CGRect bbox) {
    int radial = U(p, n, 0) == C_RADIAL;
    uint32_t base = radial ? 76 : 60, hxf = U(p, n, radial ? 68 : 52);
    int scrgb = U(p, n, base) == 0, rel = U(p, n, base + 4) == 1;
    CGGradientRef g = gradient(p, n, radial ? 108 : 84, U(p, n, base + 12), scrgb, D(p, n, 8)); if (!g) return;
    CGContextRef c = r->c;
    if (rel) CGContextConcatCTM(c, CGAffineTransformMake(bbox.size.width, 0, 0, bbox.size.height, bbox.origin.x, bbox.origin.y));
    CGContextConcatCTM(c, xform(r->ch, hxf, 0));
    CGGradientDrawingOptions ext = kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation;
    if (!radial) CGContextDrawLinearGradient(c, g, CGPointMake(D(p, n, 16), D(p, n, 24)), CGPointMake(D(p, n, 32), D(p, n, 40)), ext);
    else {   /* an ellipse: the unit circle scaled by the radii about the centre; the focus is GradientOrigin */
        double cx = D(p, n, 16), cy = D(p, n, 24), rx = D(p, n, 32), ry = D(p, n, 40), gx = D(p, n, 48), gy = D(p, n, 56);
        if (rx > 0 && ry > 0) {
            CGContextConcatCTM(c, CGAffineTransformMake(rx, 0, 0, ry, cx, cy));
            CGContextDrawRadialGradient(c, g, CGPointMake((gx - cx) / rx, (gy - cy) / ry), 0, CGPointZero, 1, ext);
        }
    }
    CGGradientRelease(g);
}
static void fill_path(rctx *r, uint32_t brush, CGPathRef path, int eo, CGRect bbox) {
    sres *s = live(r->ch, brush); if (!s || !s->pk || CGPathIsEmpty(path)) return;
    const uint8_t *p = s->pk; uint32_t n = s->npk, ty = U(p, n, 0); CGContextRef c = r->c;
    if (ty == C_SOLID) {
        float f[4]; for (int i = 0; i < 4; i++) f[i] = F(p, n, 16 + 4 * i);
        CGFloat k[4]; color_of(f, D(p, n, 8), k); CGContextSetFillColorSpace(c, srgb()); CGContextSetFillColor(c, k);
        CGContextAddPath(c, path); if (eo) CGContextEOFillPath(c); else CGContextFillPath(c);
    } else if (ty == C_LINEAR || ty == C_RADIAL) {
        CGContextSaveGState(c); CGContextAddPath(c, path); if (eo) CGContextEOClip(c); else CGContextClip(c);
        fill_gradient(r, p, n, bbox); CGContextRestoreGState(c);
    }
}
/* MilPenCap: Flat 0, Square 1, Round 2, Triangle 3 (drawn flat); MilPenJoin: Miter 0, Bevel 1, Round 2.
   WPF's MiterLimit is miter length over half the thickness; CoreGraphics' is over the whole width */
static void stroke_path(rctx *r, uint32_t pen, CGPathRef path, CGRect bbox) {
    sres *s = live(r->ch, pen); if (!s || !s->pk || U(s->pk, s->npk, 0) != C_PEN) return;
    const uint8_t *p = s->pk; uint32_t n = s->npk; double w = D(p, n, 8);
    if (!(w > 0) || CGPathIsEmpty(path)) return;
    uint32_t cap = U(p, n, 32), join = U(p, n, 44);
    CGPathRef st = CGPathCreateCopyByStrokingPath(path, 0, w, cap == 2 ? kCGLineCapRound : cap == 1 ? kCGLineCapSquare : kCGLineCapButt,
        join == 2 ? kCGLineJoinRound : join == 1 ? kCGLineJoinBevel : kCGLineJoinMiter, fmax(1, D(p, n, 16) / 2));
    if (st) { fill_path(r, U(p, n, 24), st, 0, bbox); CGPathRelease(st); }
}
static void shape(rctx *r, CGPathRef path, int eo, uint32_t brush, uint32_t pen) {
    CGRect bb = CGPathGetPathBoundingBox(path);
    if (brush) fill_path(r, brush, path, eo, bb);
    if (pen) stroke_path(r, pen, path, bb);
}

/* ---------------------------------------------------------------- images */
static void draw_image(rctx *r, uint32_t h, CGRect dst) {
    sres *s = live(r->ch, h); if (!s || !s->bmp || dst.size.width <= 0 || dst.size.height <= 0) return;
    void *src = s->bmp, *conv = 0; uint32_t w = 0, hh = 0;
    if (GCALL(int32_t, ((WINAPI64 int32_t (*)(void *, uint32_t *, uint32_t *))(*(void ***)src)[3]), 3, src, &w, &hh) || !w || !hh || (uint64_t)w * hh > 1u << 28) return;
    static const uint8_t pbgra[16] = {0x24, 0xc3, 0xdd, 0x6f, 0x03, 0x4e, 0xfe, 0x4b, 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x10};
    WINAPI64 int32_t (*cvt)(const void *, void *, void **) = w64_native_fn("windowscodecs.dll", "WICConvertBitmapSource");
    if (!cvt || GCALL(int32_t, cvt, 3, pbgra, src, &conv)) return;
    uint8_t *px = malloc((size_t)w * hh * 4);
    int32_t hr = px ? GCALL(int32_t, ((WINAPI64 int32_t (*)(void *, const void *, uint32_t, uint32_t, void *))(*(void ***)conv)[7]), 5, conv, 0, w * 4, w * hh * 4, px) : -1;
    com_call(conv, 2);
    if (!hr) {
        CGContextRef bc = CGBitmapContextCreate(px, w, hh, 8, w * 4, srgb(), kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
        CGImageRef im = bc ? CGBitmapContextCreateImage(bc) : 0;
        if (im) {   /* the context is y-down: flip locally so the image's top row lands at the rectangle's top */
            CGContextSaveGState(r->c); CGContextSetInterpolationQuality(r->c, kCGInterpolationHigh);
            CGContextTranslateCTM(r->c, dst.origin.x, dst.origin.y + dst.size.height); CGContextScaleCTM(r->c, 1, -1);
            CGContextDrawImage(r->c, CGRectMake(0, 0, dst.size.width, dst.size.height), im);
            CGContextRestoreGState(r->c); CGImageRelease(im);
        }
        if (bc) CGContextRelease(bc);
    }
    free(px);
}

/* ---------------------------------------------------------------- glyph runs
   MILCMD_GLYPHRUN_CREATE (76 bytes: font @8, flags @16, origin (2 floats) @20, em size @28, bounds @32, count @64, bidi
   level @68, measuring mode @72, each a 4-byte field: a recorded "Hello, World" run is exactly 76 + 12 * 14 bytes), then
   count glyph indices (u16), count advances (float), and with flag HasOffsets (0x10) count (x, y) offsets (float):
   DWrite's advance offset along the line and ascender offset upward. BidiLevel @68: an odd level runs right to left from
   the origin, each glyph at origin - advances so far - (its nominal advance + offset), as GlyphRun.cs places them.
   Simulations: bold strokes the outlines em/32 wide (adding em/32 to each advance, as dwrite.c's metrics do), oblique
   shears them by 1/3. Both are this layer's choices; DWrite's exact amounts are not published */
static void draw_glyphrun(rctx *r, uint32_t brush, uint32_t run) {
    sres *s = live(r->ch, run); if (!s || !s->pk || U(s->pk, s->npk, 0) != C_GLYPHRUN) return;
    const uint8_t *p = s->pk; uint32_t n = s->npk, cnt = U(p, n, 64) & 0xffff, flags = U(p, n, 16) & 0xffff;
    uint32_t need = 76 + cnt * 6 + (flags & 0x10 ? cnt * 8 : 0);
    if (!cnt || need > n) return;
    void *fp = 0; memcpy(&fp, p + 8, sizeof fp);
    uint32_t sims = 0; CTFontRef base = font_of(fp, &sims); float em = F(p, n, 28), ox = F(p, n, 20), oy = F(p, n, 24);
    int rtl = U(p, n, 68) & 1;
    if (!base || !(em > 0)) return;
    CGAffineTransform shear = CGAffineTransformMake(1, 0, sims & 2 ? 1.0 / 3 : 0, 1, 0, 0);
    CTFontRef f = CTFontCreateCopyWithAttributes(base, em, &shear, 0); if (!f) return;
    CGGlyph *g = malloc(cnt * sizeof *g); CGPoint *pt = malloc(cnt * sizeof *pt); double acc = 0, extra = sims & 1 ? em / 32.0 : 0;
    for (uint32_t i = 0; i < cnt; i++) {
        uint16_t gi; memcpy(&gi, p + 76 + 2 * i, 2); g[i] = gi;
        float adv = F(p, n, 76 + cnt * 2 + 4 * i), dx = 0, dy = 0;
        if (flags & 0x10) { dx = F(p, n, 76 + cnt * 6 + 8 * i); dy = F(p, n, 76 + cnt * 6 + 8 * i + 4); }
        double x;
        if (rtl) { CGSize nom = {0}; CTFontGetAdvancesForGlyphs(f, kCTFontOrientationHorizontal, &g[i], &nom, 1); x = ox - acc - (nom.width + extra + dx); }
        else x = ox + acc + dx;
        pt[i] = CGPointMake(x, -(oy - dy));   /* drawn in a y-flipped space: glyphs stand upright; a bold stroke grows ink em/64 each side */
        acc += adv;
    }
    CGContextRef c = r->c; sres *b = live(r->ch, brush); uint32_t bt = b && b->pk ? U(b->pk, b->npk, 0) : 0;
    CGContextSaveGState(c);
    CGContextSetShouldSmoothFonts(c, false); CGContextSetShouldAntialias(c, true);
    CGContextSetAllowsFontSubpixelPositioning(c, true); CGContextSetShouldSubpixelPositionFonts(c, true);
    if (bt == C_SOLID) {
        float fc[4]; for (int i = 0; i < 4; i++) fc[i] = F(b->pk, b->npk, 16 + 4 * i);
        CGFloat k[4]; color_of(fc, D(b->pk, b->npk, 8), k); CGContextSetFillColorSpace(c, srgb()); CGContextSetFillColor(c, k);
        CGContextScaleCTM(c, 1, -1);
        if (sims & 1) { CGContextSetStrokeColorSpace(c, srgb()); CGContextSetStrokeColor(c, k); CGContextSetLineWidth(c, em / 32.0); CGContextSetLineJoin(c, kCGLineJoinRound); CGContextSetTextDrawingMode(c, kCGTextFillStroke); }
        CTFontDrawGlyphs(f, g, pt, cnt, c);
    } else if (bt == C_LINEAR || bt == C_RADIAL) {   /* the glyph outlines are filled with the gradient, mapped over the run's bounds */
        CGRect bb = CGRectMake(D(p, n, 32), D(p, n, 40), D(p, n, 48), D(p, n, 56));
        CGMutablePathRef pa = CGPathCreateMutable();
        for (uint32_t i = 0; i < cnt; i++) { CGAffineTransform m = CGAffineTransformMake(1, 0, 0, -1, pt[i].x, -pt[i].y); CGPathRef gp = CTFontCreatePathForGlyph(f, g[i], &m); if (gp) { CGPathAddPath(pa, 0, gp); CGPathRelease(gp); } }
        fill_path(r, brush, pa, 0, bb.size.width > 0 ? bb : CGPathGetPathBoundingBox(pa)); CGPathRelease(pa);
    }
    CGContextRestoreGState(c);
    free(g); free(pt); CFRelease(f);
}

/* ---------------------------------------------------------------- render data */
/* clip the context to a geometry (an empty or unknown geometry clips everything away, as an empty clip does) */
static void clip_to(rctx *r, uint32_t geom) {
    CGMutablePathRef pa = CGPathCreateMutable(); int eo = 0;
    add_geom(pa, r->ch, geom, CGAffineTransformIdentity, &eo, 0);
    if (CGPathIsEmpty(pa)) CGContextClipToRect(r->c, CGRectZero);
    else { CGContextAddPath(r->c, pa); if (eo) CGContextEOClip(r->c); else CGContextClip(r->c); }
    CGPathRelease(pa);
}
static void draw_renderdata(rctx *r, const uint8_t *p, uint32_t n) {
    uint8_t layer[256]; int top = 0;   /* per push: 1 when it opened a transparency layer */
    CGContextRef c = r->c;
    for (uint32_t o = 12; o + 8 <= n; ) {
        int32_t size = (int32_t)U(p, n, o); uint32_t id = U(p, n, o + 4);
        if (size < 8 || (uint32_t)size > n - o) { fprintf(stderr, "wpfgfx: render data record at %u has size %d of %u\n", o, size, n - o); break; }
        const uint8_t *d = p + o + 8; uint32_t dn = (uint32_t)size - 8; CGMutablePathRef pa;
        switch (id) {
        case I_RECT: case I_RECT_A:
            pa = CGPathCreateMutable(); CGPathAddRect(pa, 0, CGRectMake(D(d, dn, 0), D(d, dn, 8), D(d, dn, 16), D(d, dn, 24)));
            shape(r, pa, 0, U(d, dn, 32), U(d, dn, 36)); CGPathRelease(pa); break;
        case I_RRECT: case I_RRECT_A: {
            CGRect rc = CGRectMake(D(d, dn, 0), D(d, dn, 8), D(d, dn, 16), D(d, dn, 24));
            double rx = fmin(fabs(D(d, dn, 32)), rc.size.width / 2), ry = fmin(fabs(D(d, dn, 40)), rc.size.height / 2);
            pa = CGPathCreateMutable();
            if (rc.size.width >= 0 && rc.size.height >= 0) { if (rx > 0 && ry > 0) CGPathAddRoundedRect(pa, 0, rc, rx, ry); else CGPathAddRect(pa, 0, rc); }
            shape(r, pa, 0, U(d, dn, 48), U(d, dn, 52)); CGPathRelease(pa); break; }
        case I_ELLIPSE: case I_ELLIPSE_A: {
            double cx = D(d, dn, 0), cy = D(d, dn, 8), rx = fabs(D(d, dn, 16)), ry = fabs(D(d, dn, 24));
            pa = CGPathCreateMutable(); CGPathAddEllipseInRect(pa, 0, CGRectMake(cx - rx, cy - ry, 2 * rx, 2 * ry));
            shape(r, pa, 0, U(d, dn, 32), U(d, dn, 36)); CGPathRelease(pa); break; }
        case I_LINE: case I_LINE_A:
            pa = CGPathCreateMutable(); CGPathMoveToPoint(pa, 0, D(d, dn, 0), D(d, dn, 8)); CGPathAddLineToPoint(pa, 0, D(d, dn, 16), D(d, dn, 24));
            shape(r, pa, 0, 0, U(d, dn, 32)); CGPathRelease(pa); break;
        case I_GEOMETRY: { int eo = 0; pa = CGPathCreateMutable(); add_geom(pa, r->ch, U(d, dn, 8), CGAffineTransformIdentity, &eo, 0);
            shape(r, pa, eo, U(d, dn, 0), U(d, dn, 4)); CGPathRelease(pa); break; }
        case I_IMAGE: case I_IMAGE_A: draw_image(r, U(d, dn, 32), CGRectMake(D(d, dn, 0), D(d, dn, 8), D(d, dn, 16), D(d, dn, 24))); break;
        case I_GLYPHRUN: draw_glyphrun(r, U(d, dn, 0), U(d, dn, 4)); break;
        case I_PUSHCLIP: case I_PUSHOPACITY: case I_PUSHOPACITY_A: case I_PUSHTRANSFORM: case I_PUSHGUIDES: case I_PUSHGUIDEY1:
        case I_PUSHGUIDEY2: case I_PUSHMASK: case I_PUSHEFFECT:
            if (top == (int)sizeof layer) { fprintf(stderr, "wpfgfx: render data pushes nest deeper than %d\n", top); goto done; }
            CGContextSaveGState(c); layer[top] = 0;
            if (id == I_PUSHCLIP) clip_to(r, U(d, dn, 0));
            else if (id == I_PUSHTRANSFORM) CGContextConcatCTM(c, xform(r->ch, U(d, dn, 0), 0));
            else if (id == I_PUSHOPACITY || id == I_PUSHOPACITY_A) {
                double a = D(d, dn, 0); CGContextSetAlpha(c, a < 0 ? 0 : a > 1 ? 1 : a); CGContextBeginTransparencyLayer(c, 0); layer[top] = 1;
            }
            top++; break;
        case I_POP:
            if (top > 0) { top--; if (layer[top]) CGContextEndTransparencyLayer(c); CGContextRestoreGState(c); }
            break;
        default: break;   /* glyph runs, drawings, video: later steps */
        }
        o += (uint32_t)size;
    }
done:
    while (top > 0) { top--; if (layer[top]) CGContextEndTransparencyLayer(c); CGContextRestoreGState(c); }
}
static void draw_visual(rctx *r, uint32_t h) {
    sres *s = live(r->ch, h); if (!s || !s->v || r->depth > 512) return;
    vis *v = s->v; CGContextRef c = r->c;
    if (!(v->alpha > 0)) return;
    CGContextSaveGState(c); r->depth++;
    /* offset applies after the visual's own transform: point -> Transform -> + Offset -> parent */
    CGContextTranslateCTM(c, v->ox, v->oy);
    if (v->xf) CGContextConcatCTM(c, xform(r->ch, v->xf, 0));
    int layered = v->alpha < 1;
    if (v->clip) clip_to(r, v->clip);
    if (layered) { CGContextSetAlpha(c, v->alpha); CGContextBeginTransparencyLayer(c, 0); }
    sres *ct = live(r->ch, v->content);
    if (ct && ct->pk && U(ct->pk, ct->npk, 0) == C_RENDERDATA) { CGContextSaveGState(c); draw_renderdata(r, ct->pk, ct->npk); CGContextRestoreGState(c); }
    for (uint32_t i = 0; i < v->nk; i++) draw_visual(r, v->kids[i]);
    if (layered) CGContextEndTransparencyLayer(c);
    r->depth--; CGContextRestoreGState(c);
}

/* ---------------------------------------------------------------- targets */
/* one target's picture: w x h premultiplied BGRA rows, top row first; the caller frees *px. Engine lock held */
static int render_locked(uint32_t ch, uint32_t h, uint8_t **px, int *pw, int *ph) {
    sres *s = live(ch, h); if (!s || !s->t || !s->t->w || !s->t->h || s->t->w > 16384 || s->t->h > 16384) return 0;
    tgt *t = s->t; uint8_t *b = calloc((size_t)t->w * t->h, 4); if (!b) return 0;
    CGContextRef c = CGBitmapContextCreate(b, t->w, t->h, 8, t->w * 4, srgb(), kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    if (!c) { free(b); return 0; }
    CGFloat k[4]; color_of(t->clear, 1, k); CGContextSetFillColorSpace(c, srgb()); CGContextSetFillColor(c, k);
    CGContextSetBlendMode(c, kCGBlendModeCopy); CGContextFillRect(c, CGRectMake(0, 0, t->w, t->h)); CGContextSetBlendMode(c, kCGBlendModeNormal);
    CGContextTranslateCTM(c, 0, t->h); CGContextScaleCTM(c, 1, -1);   /* WPF's y-down device space */
    rctx r = {c, ch, 0}; draw_visual(&r, t->root);
    CGContextRelease(c); *px = b; *pw = (int)t->w; *ph = (int)t->h; return 1;
}
int wpfgfx_render(uint32_t ch, uint32_t h, uint8_t **px, int *w, int *hh) { wpfgfx_lock(); int ok = render_locked(ch, h, px, w, hh); wpfgfx_unlock(); return ok; }
/* every hwnd target on a channel, drawn and put into its window through the window's own DC, the way GDI painting
   reaches the window surface (w64_argb takes straight-alpha 0xAARRGGBB) */
static void present_channel(uint32_t ch) {
    if (ch >= 256) return;
    WINAPI64 void *(*getdc)(void *) = w64_native_fn("user32.dll", "GetDC");
    WINAPI64 int32_t (*reldc)(void *, void *) = w64_native_fn("user32.dll", "ReleaseDC");
    if (!getdc || !reldc) return;
    for (uint32_t h = 1;; h++) {
        wpfgfx_lock();
        if (h >= g_srv[ch].n) { wpfgfx_unlock(); break; }
        sres *s = &g_srv[ch].r[h]; uint8_t *px = 0; int w = 0, hh = 0; void *hwnd = s->type && s->t ? (void *)(uintptr_t)s->t->hwnd : 0;
        int ok = hwnd && render_locked(ch, h, &px, &w, &hh);
        wpfgfx_unlock();
        if (!ok) continue;
        uint32_t *q = (uint32_t *)px;
        for (size_t i = 0; i < (size_t)w * hh; i++) {
            uint32_t v = q[i], a = v >> 24;
            if (a && a < 255) v = a << 24 | ((v >> 16 & 255) * 255 + a / 2) / a << 16 | ((v >> 8 & 255) * 255 + a / 2) / a << 8 | ((v & 255) * 255 + a / 2) / a;
            q[i] = v;
        }
        void *dc = GCALL(void *, getdc, 1, hwnd);
        if (dc) { w64_argb(dc, 0, 0, w, hh, q, w, hh, 0); GCALL(int32_t, reldc, 2, hwnd, dc); }
        free(px);
    }
}

/* ---------------------------------------------------------------- offline: a recording into PNGs */
int wpfgfx_write_png(const char *path, const uint8_t *px, int w, int h) {
    CGContextRef c = CGBitmapContextCreate((void *)px, w, h, 8, (size_t)w * 4, srgb(), kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGImageRef im = c ? CGBitmapContextCreateImage(c) : 0; int ok = 0;
    CFURLRef u = CFURLCreateFromFileSystemRepresentation(0, (const uint8_t *)path, (CFIndex)strlen(path), 0);
    CGImageDestinationRef d = im && u ? CGImageDestinationCreateWithURL(u, CFSTR("public.png"), 1, 0) : 0;
    if (d) { CGImageDestinationAddImage(d, im, 0); ok = CGImageDestinationFinalize(d); CFRelease(d); }
    if (u) CFRelease(u);
    if (im) CGImageRelease(im);
    if (c) CGContextRelease(c);
    return ok;
}
static int png_channel(uint32_t ch, const char *prefix) {
    int made = 0;
    for (uint32_t h = 1; ch < 256 && h < g_srv[ch].n; h++) {
        uint8_t *px; int w, hh; char path[4096];
        if (!g_srv[ch].r[h].t || !wpfgfx_render(ch, h, &px, &w, &hh)) continue;
        snprintf(path, sizeof path, "%s-%u-%u.png", prefix, ch, h);
        if (wpfgfx_write_png(path, px, w, hh)) { made++; printf("%s: %d x %d\n", path, w, hh); }
        else fprintf(stderr, "wpfgfx: %s not written\n", path);
        free(px);
    }
    return made;
}
/* replay a DAISY_MIL_RECORD file through the engine and write every window target it ends with (or had when its channel
   was destroyed) as <prefix>-<channel>-<handle>.png. Returns the number of PNGs, -1 for a file that is not a recording */
int wpfgfx_replay(const char *rec, const char *prefix) {
    FILE *f = fopen(rec, "rb"); if (!f) return -1;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = n > 0 ? malloc((size_t)n) : 0; if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return -1; }
    fclose(f);
    if (n < 12 || memcmp(b, "DAISYMIL", 8)) { free(b); return -1; }
    /* the font table starts empty: entries the live engine noted (pointers only) must not shadow the recorded ones */
    for (int i = 0; i < g_nfonts; i++) if (g_fonts[i].ct) CFRelease(g_fonts[i].ct);
    g_nfonts = 0;
    g_offline = 1; int made = 0; long o = 12; uint8_t seen[256] = {0};
    while (o + 24 <= n) {
        uint32_t h[3]; memcpy(h, b + o, 12); o += 24;
        if (h[2] > (uint64_t)(n - o)) { fprintf(stderr, "wpfgfx: %s: record at %ld cut short\n", rec, o - 24); break; }
        if (h[1] < 256) {
            if (h[0] == 5) { seen[h[1]] = 1; wpfgfx_engine_batch(h[1], b + o, h[2]); }
            else if (h[0] == 11) replay_font(b + o, h[2]);
            else if (h[0] == 4 && seen[h[1]]) { made += png_channel(h[1], prefix); wpfgfx_engine_channel_gone(h[1]); seen[h[1]] = 0; }
        }
        o += h[2] + (4 - h[2] % 4) % 4;
    }
    for (uint32_t ch = 0; ch < 256; ch++) if (seen[ch]) { made += png_channel(ch, prefix); wpfgfx_engine_channel_gone(ch); }
    for (int i = 0; i < g_nfonts; i++) if (g_fonts[i].ct) CFRelease(g_fonts[i].ct);
    g_nfonts = 0; g_offline = 0; free(b); return made;
}
#endif
