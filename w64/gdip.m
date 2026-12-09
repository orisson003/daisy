/* GDI+ for 64-bit Windows programs and .NET programs (System.Drawing, WinForms), drawn with CoreGraphics and CoreText.

   A Graphics draws either into an image's own pixels or into a GDI device context. For a device context each drawing
   call renders its device-space bounding box into a layer (premultiplied BGRA), and the layer is blended into the
   DC with w64_argb, which applies the DC's origin and clipping exactly as GDI drawing does. Images keep premultiplied
   BGRA rows, top row first; LockBits, GetPixel and the codecs convert at the edges.

   GDI+ puts pixel centres on integer coordinates unless PixelOffsetMode is Half or HighQuality; CoreGraphics puts
   them on half-integers. Every drawing is therefore shifted by half a pixel in device space in the default modes:
   FillRectangle(0, 0, 10, 10) then covers pixels 0-9 aliased, and a one-pixel line at y = 10 covers row 10.

   The 32-bit runtime keeps its own smaller GDI+ in font.m. */
#ifndef DAISY_W32
#include <TargetConditionals.h>
#if TARGET_OS_IOS
#import <Foundation/Foundation.h>
#else
#import <Cocoa/Cocoa.h>
#endif
#import <CoreText/CoreText.h>
#import <ImageIO/ImageIO.h>
#include "w64.h"
#include "gdi.h"
#include <math.h>

enum { Ok, GenericError, InvalidParameter, OutOfMemory, ObjectBusy, InsufficientBuffer, NotImplemented, Win32Error,
       WrongState, Aborted, FileNotFound, ValueOverflow, AccessDenied, UnknownImageFormat, FontFamilyNotFound,
       FontStyleNotFound, NotTrueTypeFont, UnsupportedGdiplusVersion, GdiplusNotInitialized, PropertyNotFound };
enum { K_G = 0x67706701, K_BR, K_PEN, K_PATH, K_REG, K_MAT, K_IMG, K_FAM, K_FONT, K_SF, K_IA, K_FC };
#define CHK(p, k) do { if (!(p) || (p)->kind != (k)) return InvalidParameter; } while (0)
#define OUT(o) do { if (!(o)) return InvalidParameter; } while (0)
NSString *w64_face(NSString *f);   /* font.m: a Windows face name -> the Mac font that stands in for it */

typedef struct { float x, y; } PF; typedef struct { int x, y; } PI; typedef struct { float x, y, w, h; } RF; typedef struct { int x, y, w, h; } RI;
typedef struct { uint32_t kind; CGAffineTransform m; } gmat;
typedef struct { uint32_t kind; int n, cap, fill, newfig; PF *pt; uint8_t *ty; } gpath;
typedef struct greg { uint32_t kind; int t, op; gpath *p; struct greg *a, *b; } greg;   /* t: 0 empty, 1 infinite, 2 path, 3 a op b */
typedef struct { uint32_t kind; int w, h; uint32_t fmt, flags; uint32_t *px; float dpx, dpy; int rawfmt; uint32_t pal[256]; int npal;
    CGImageSourceRef src; int frames, frame, dimpage; uint32_t *delays; int loop;
    uint8_t *user; int ustride; int locked; RI lr; uint32_t lfmt, lfl; uint8_t *lbuf; int lstride, lown; } gimg;
typedef struct { uint32_t kind; int type; uint32_t c[2]; int hatch, wrap, nb, np, nsc, gamma; gimg *tex; CGAffineTransform xf;
    PF p0, p1; RF rect; float *bf, *bp, *pp; uint32_t *pc, *sc, cc; gpath *pg; PF center; float fx, fy; } gbr;
typedef struct { uint32_t kind; float w, miter, doff, *dash, *comp; int unit, sc, ec, dc, join, dstyle, ndash, align, ncomp; gbr *br; CGAffineTransform xf; } gpen;
typedef struct { uint32_t kind; CFStringRef name; int stat; } gfam;
typedef struct { uint32_t kind; gfam *fam; float size; int style, unit; } gfont;
typedef struct { uint32_t kind; int flags, align, line, trim, hot, stat, ntab, nr, digit; uint16_t lang; float tab0, *tabs; int32_t *ranges; } gsf;
typedef struct { uint32_t kind; int cm, ck, nmap, wrap; float m[25], gamma; uint32_t klo, khi, wc, *map; } gia;
typedef struct { uint32_t kind; int priv; CFMutableArrayRef names; } gfc;
typedef struct gst { struct gst *next; uint32_t id; CGAffineTransform world; int unit; float scale; greg *clip; int smooth, text, comp, compq, interp, pixoff; } gst;
typedef struct { uint32_t kind; gdc *dc; void *hwnd; int owndc; gimg *img; CGAffineTransform world; int unit; float scale; greg *clip;
    int smooth, text, comp, compq, interp, pixoff, contrast; PI origin; gst *st; uint32_t nid; gdc *hdc; gobj *hbmp; } gg;

static void *mk(size_t n, uint32_t kind) { uint32_t *p = calloc(1, n); if (p) *p = kind; return p; }
static void *wfn(const char *dll, const char *nm) { void *w64_native_fn(const char *, const char *); return w64_native_fn(dll, nm); }
static CFStringRef cfw(const uint16_t *s, int n) { if (!s) return CFSTR(""); if (n < 0) { n = 0; while (s[n]) n++; } return CFStringCreateWithCharacters(0, s, n); }
static void put_w16(CFStringRef s, uint16_t *o, int cap) { CFIndex n = CFStringGetLength(s); if (n > cap - 1) n = cap - 1; CFStringGetCharacters(s, CFRangeMake(0, n), o); o[n] = 0; }

/* ---------------------------------------------------------------- colours, pixels */
static uint32_t pm(uint32_t c) { uint32_t a = c >> 24; if (a == 255) return c; if (!a) return 0;
    return a << 24 | ((c >> 16 & 255) * a / 255) << 16 | ((c >> 8 & 255) * a / 255) << 8 | (c & 255) * a / 255; }
static uint32_t unpm(uint32_t c) { uint32_t a = c >> 24; if (a == 255 || !a) return a ? c : 0;
    return a << 24 | ((c >> 16 & 255) * 255 / a) << 16 | ((c >> 8 & 255) * 255 / a) << 8 | (c & 255) * 255 / a; }
static CGColorRef cgc(uint32_t c) { static CGColorSpaceRef cs; if (!cs) cs = CGColorSpaceCreateDeviceRGB();
    CGFloat v[4] = {(c >> 16 & 255) / 255.0, (c >> 8 & 255) / 255.0, (c & 255) / 255.0, (c >> 24) / 255.0}; return CGColorCreate(cs, v); }
static void fillc(CGContextRef c, uint32_t v) { CGColorRef k = cgc(v); CGContextSetFillColorWithColor(c, k); CGColorRelease(k); }
static void strokec(CGContextRef c, uint32_t v) { CGColorRef k = cgc(v); CGContextSetStrokeColorWithColor(c, k); CGColorRelease(k); }
static CGContextRef bgra(void *px, int w, int h) { static CGColorSpaceRef cs; if (!cs) cs = CGColorSpaceCreateDeviceRGB();
    return CGBitmapContextCreate(px, w, h, 8, (size_t)w * 4, cs, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little); }

/* pixel formats: index bits 8-15 = bits per pixel; 0x10000 indexed, 0x40000 alpha, 0x80000 premultiplied */
enum { F1 = 0x30101, F4 = 0x30402, F8 = 0x30803, F555 = 0x21005, F565 = 0x21006, F1555 = 0x61007, F16G = 0x101004, F24 = 0x21808,
       F32 = 0x22009, FA = 0x26200A, FPA = 0xE200B, F48 = 0x10300C, F64 = 0x34400D, FP64 = 0x1A400E };
static int fbpp(uint32_t f) { return f >> 8 & 255; }
static uint32_t rd(uint32_t f, const uint8_t *row, int x, const uint32_t *pal) {
    switch (f) {
    case FA: { uint32_t v; memcpy(&v, row + 4 * x, 4); return v; }
    case FPA: { uint32_t v; memcpy(&v, row + 4 * x, 4); return unpm(v); }
    case F32: { uint32_t v; memcpy(&v, row + 4 * x, 4); return v | 0xff000000u; }
    case F24: return 0xff000000u | row[3 * x + 2] << 16 | row[3 * x + 1] << 8 | row[3 * x];
    case F565: { uint16_t v = row[2 * x] | row[2 * x + 1] << 8; return 0xff000000u | (v >> 11 & 31) * 255 / 31 << 16 | (v >> 5 & 63) * 255 / 63 << 8 | (v & 31) * 255 / 31; }
    case F555: case F1555: { uint16_t v = row[2 * x] | row[2 * x + 1] << 8; uint32_t a = f == F1555 ? (v >> 15 ? 255u : 0u) : 255u;
        return a << 24 | (v >> 10 & 31) * 255 / 31 << 16 | (v >> 5 & 31) * 255 / 31 << 8 | (v & 31) * 255 / 31; }
    case F8: return pal[row[x]];
    case F4: return pal[row[x / 2] >> (x & 1 ? 0 : 4) & 15];
    case F1: return pal[row[x / 8] >> (7 - (x & 7)) & 1];
    case F48: return 0xff000000u | row[6 * x + 5] << 16 | row[6 * x + 3] << 8 | row[6 * x + 1];
    case F64: case FP64: { uint32_t v = (uint32_t)row[8 * x + 7] << 24 | row[8 * x + 5] << 16 | row[8 * x + 3] << 8 | row[8 * x + 1]; return f == FP64 ? unpm(v) : v; }
    }
    return 0;
}
static int nearest(const uint32_t *pal, int n, uint32_t c) { int b = 0; long bd = 1L << 40;
    for (int i = 0; i < n; i++) { long dr = (long)(pal[i] >> 16 & 255) - (c >> 16 & 255), dg = (long)(pal[i] >> 8 & 255) - (c >> 8 & 255), db = (long)(pal[i] & 255) - (c & 255), d = dr * dr + dg * dg + db * db; if (d < bd) { bd = d; b = i; } }
    return b; }
static void wr(uint32_t f, uint8_t *row, int x, uint32_t c, const uint32_t *pal, int npal) {
    switch (f) {
    case FA: memcpy(row + 4 * x, &c, 4); break;
    case FPA: c = pm(c); memcpy(row + 4 * x, &c, 4); break;
    case F32: c |= 0xff000000u; memcpy(row + 4 * x, &c, 4); break;
    case F24: row[3 * x] = c; row[3 * x + 1] = c >> 8; row[3 * x + 2] = c >> 16; break;
    case F565: { uint16_t v = (c >> 19 & 31) << 11 | (c >> 10 & 63) << 5 | (c >> 3 & 31); row[2 * x] = v; row[2 * x + 1] = v >> 8; break; }
    case F555: case F1555: { uint16_t v = (c >> 19 & 31) << 10 | (c >> 11 & 31) << 5 | (c >> 3 & 31) | (f == F1555 && c >> 31 ? 0x8000 : 0); row[2 * x] = v; row[2 * x + 1] = v >> 8; break; }
    case F8: row[x] = nearest(pal, npal, c); break;
    case F4: { int i = nearest(pal, npal, c) & 15; row[x / 2] = x & 1 ? (row[x / 2] & 0xf0) | i : (row[x / 2] & 15) | i << 4; break; }
    case F1: { int i = nearest(pal, npal, c) & 1, s = 7 - (x & 7); row[x / 8] = (row[x / 8] & ~(1 << s)) | i << s; break; }
    case F48: for (int k = 0; k < 3; k++) row[6 * x + 2 * k] = row[6 * x + 2 * k + 1] = c >> (8 * k); break;
    case F64: case FP64: { uint32_t v = f == FP64 ? pm(c) : c; for (int k = 0; k < 4; k++) row[8 * x + 2 * k] = row[8 * x + 2 * k + 1] = v >> (8 * k); break; }
    }
}
static int known_fmt(uint32_t f) { switch (f) { case F1: case F4: case F8: case F555: case F565: case F1555: case F24: case F32: case FA: case FPA: case F48: case F64: case FP64: return 1; } return 0; }
static void default_pal(gimg *m) {
    if (m->fmt == F1) { m->npal = 2; m->pal[0] = 0xff000000u; m->pal[1] = 0xffffffffu; }
    else if (m->fmt == F4) { static const uint32_t v[16] = {0xff000000, 0xff800000, 0xff008000, 0xff808000, 0xff000080, 0xff800080, 0xff008080, 0xff808080, 0xffc0c0c0, 0xffff0000, 0xff00ff00, 0xffffff00, 0xff0000ff, 0xffff00ff, 0xff00ffff, 0xffffffff}; m->npal = 16; memcpy(m->pal, v, sizeof v); }
    else if (m->fmt == F8) { m->npal = 256; int i = 0; for (int r = 0; r < 6; r++) for (int g = 0; g < 6; g++) for (int b = 0; b < 6; b++) m->pal[i++] = 0xff000000u | r * 51 << 16 | g * 51 << 8 | b * 51; while (i < 256) { int v = (i - 216) * 255 / 39; m->pal[i++] = 0xff000000u | v << 16 | v << 8 | v; } }
}

/* ---------------------------------------------------------------- images */
static gimg *img_new(int w, int h, uint32_t fmt) { if (w <= 0 || h <= 0 || (int64_t)w * h > (1LL << 28)) return 0; gimg *m = mk(sizeof *m, K_IMG); m->w = w; m->h = h; m->fmt = fmt; m->dpx = m->dpy = 96;
    m->px = calloc((size_t)w * h, 4); m->frames = 1; m->rawfmt = 0; default_pal(m); if (!m->px) { free(m); return 0; } return m; }
/* a bitmap made over the caller's memory (Bitmap(w, h, stride, format, scan0)) reads and writes that memory itself */
static void img_pull(gimg *m) { if (!m->user) return; for (int y = 0; y < m->h; y++) { const uint8_t *r = m->user + (int64_t)y * m->ustride; for (int x = 0; x < m->w; x++) m->px[(size_t)y * m->w + x] = pm(rd(m->fmt, r, x, m->pal)); } }
static void img_push(gimg *m) { if (!m->user) return; for (int y = 0; y < m->h; y++) { uint8_t *r = m->user + (int64_t)y * m->ustride; for (int x = 0; x < m->w; x++) wr(m->fmt, r, x, unpm(m->px[(size_t)y * m->w + x]), m->pal, m->npal); } }
static void img_free(gimg *m) { if (!m) return; m->kind = 0; free(m->px); free(m->delays); free(m->lbuf); if (m->src) CFRelease(m->src); free(m); }
/* the image as a CGImage; flip: rows reversed, for drawing it into a top-down (flipped) context as a tile */
static CGImageRef cgimg(gimg *m, int flip) { img_pull(m); size_t n = (size_t)m->w * m->h * 4; uint8_t *c = malloc(n);
    if (!flip) memcpy(c, m->px, n); else for (int y = 0; y < m->h; y++) memcpy(c + (size_t)y * m->w * 4, m->px + (size_t)(m->h - 1 - y) * m->w, (size_t)m->w * 4);
    CGContextRef x = bgra(c, m->w, m->h); CGImageRef im = CGBitmapContextCreateImage(x); CGContextRelease(x); free(c); return im; }
enum { RAW_MEMBMP, RAW_BMP, RAW_EMF, RAW_WMF, RAW_JPEG, RAW_PNG, RAW_GIF, RAW_TIFF, RAW_EXIF, RAW_ICON };
static const uint8_t g_rawguid[10][16] = {   /* ImageFormat GUIDs {b96b3caa..b5-0728-11d3-9d7b-0000f81ef32e} */
    {0xaa,0x3c,0x6b,0xb9,0x28,0x07,0xd3,0x11,0x9d,0x7b,0,0,0xf8,0x1e,0xf3,0x2e}, {0xab,0x3c,0x6b,0xb9,0x28,0x07,0xd3,0x11,0x9d,0x7b,0,0,0xf8,0x1e,0xf3,0x2e},
    {0xac,0x3c,0x6b,0xb9,0x28,0x07,0xd3,0x11,0x9d,0x7b,0,0,0xf8,0x1e,0xf3,0x2e}, {0xad,0x3c,0x6b,0xb9,0x28,0x07,0xd3,0x11,0x9d,0x7b,0,0,0xf8,0x1e,0xf3,0x2e},
    {0xae,0x3c,0x6b,0xb9,0x28,0x07,0xd3,0x11,0x9d,0x7b,0,0,0xf8,0x1e,0xf3,0x2e}, {0xaf,0x3c,0x6b,0xb9,0x28,0x07,0xd3,0x11,0x9d,0x7b,0,0,0xf8,0x1e,0xf3,0x2e},
    {0xb0,0x3c,0x6b,0xb9,0x28,0x07,0xd3,0x11,0x9d,0x7b,0,0,0xf8,0x1e,0xf3,0x2e}, {0xb1,0x3c,0x6b,0xb9,0x28,0x07,0xd3,0x11,0x9d,0x7b,0,0,0xf8,0x1e,0xf3,0x2e},
    {0xb2,0x3c,0x6b,0xb9,0x28,0x07,0xd3,0x11,0x9d,0x7b,0,0,0xf8,0x1e,0xf3,0x2e}, {0xb5,0x3c,0x6b,0xb9,0x28,0x07,0xd3,0x11,0x9d,0x7b,0,0,0xf8,0x1e,0xf3,0x2e}};
static void img_frame(gimg *m, int i) {
    CGImageRef im = CGImageSourceCreateImageAtIndex(m->src, i, 0); if (!im) return;
    memset(m->px, 0, (size_t)m->w * m->h * 4); CGContextRef c = bgra(m->px, m->w, m->h);
    CGContextDrawImage(c, CGRectMake(0, 0, m->w, m->h), im); CGContextRelease(c); CGImageRelease(im); m->frame = i;
}
static gimg *img_decode(CFDataRef d) {
    CGImageSourceRef s = CGImageSourceCreateWithData(d, 0); if (!s) return 0;
    size_t n = CGImageSourceGetCount(s); CFStringRef t = CGImageSourceGetType(s);
    CFDictionaryRef pr = n ? CGImageSourceCopyPropertiesAtIndex(s, 0, 0) : 0; int w = 0, h = 0, alpha = 1; double dx = 96, dy = 96;
    if (pr) { CFNumberRef v; if ((v = CFDictionaryGetValue(pr, kCGImagePropertyPixelWidth))) CFNumberGetValue(v, kCFNumberIntType, &w);
        if ((v = CFDictionaryGetValue(pr, kCGImagePropertyPixelHeight))) CFNumberGetValue(v, kCFNumberIntType, &h);
        if ((v = CFDictionaryGetValue(pr, kCGImagePropertyDPIWidth))) CFNumberGetValue(v, kCFNumberDoubleType, &dx);
        if ((v = CFDictionaryGetValue(pr, kCGImagePropertyDPIHeight))) CFNumberGetValue(v, kCFNumberDoubleType, &dy);
        CFBooleanRef a = CFDictionaryGetValue(pr, kCGImagePropertyHasAlpha); alpha = !a || CFBooleanGetValue(a); CFRelease(pr); }
    gimg *m = n ? img_new(w, h, FA) : 0; if (!m) { CFRelease(s); return 0; }
    m->src = s; m->frames = (int)n; m->dpx = dx > 0 ? dx : 96; m->dpy = dy > 0 ? dy : 96;
    int raw = RAW_PNG; if (t) { if (CFEqual(t, CFSTR("public.jpeg"))) raw = RAW_JPEG; else if (CFEqual(t, CFSTR("com.compuserve.gif"))) raw = RAW_GIF;
        else if (CFEqual(t, CFSTR("com.microsoft.bmp"))) raw = RAW_BMP; else if (CFEqual(t, CFSTR("public.tiff"))) raw = RAW_TIFF; else if (CFEqual(t, CFSTR("com.microsoft.ico"))) raw = RAW_ICON; }
    m->rawfmt = raw; m->dimpage = raw == RAW_TIFF || raw == RAW_ICON;
    if (!alpha && (raw == RAW_JPEG || raw == RAW_BMP)) m->fmt = F24;
    m->flags = (alpha ? 0x2 : 0) | (raw == RAW_JPEG ? 0x40 : 0x10) | 0x3000;   /* HasAlpha, ColorSpace YCbCr / RGB, HasRealDpi | HasRealPixelSize */
    if (raw == RAW_GIF && n > 1) {   /* animated GIF: the frame delays ImageAnimator reads (property 0x5100, 1/100 s) */
        m->delays = calloc(n, 4); m->loop = 0;
        for (size_t i = 0; i < n; i++) { CFDictionaryRef p = CGImageSourceCopyPropertiesAtIndex(s, i, 0); CFDictionaryRef g = p ? CFDictionaryGetValue(p, kCGImagePropertyGIFDictionary) : 0; double dl = 0.1;
            if (g) { CFNumberRef v = CFDictionaryGetValue(g, kCGImagePropertyGIFUnclampedDelayTime); if (!v) v = CFDictionaryGetValue(g, kCGImagePropertyGIFDelayTime); if (v) CFNumberGetValue(v, kCFNumberDoubleType, &dl); }
            m->delays[i] = (uint32_t)(dl * 100 + .5); if (p) CFRelease(p); }
    }
    img_frame(m, 0); return m;
}
/* a file name as the program gave it, as a Mac path: a Windows one through DAISY's own mapping (w64_hpath, as
   CreateFileW does); a .NET program already passes Mac paths */
static int host_path(const uint16_t *f, char *o, int n) { CFStringRef s = cfw(f, -1); char w[4096]; int ok = CFStringGetCString(s, w, sizeof w, kCFStringEncodingUTF8); CFRelease(s); if (!ok) return 0;
    if (w[0] == '/') { snprintf(o, n, "%s", w); return 1; } int w64_hpath(const char *, char *, int); return w64_hpath(w, o, n) > 0; }
static CFDataRef read_file(const uint16_t *f) { char p[4096]; if (!host_path(f, p, sizeof p)) return 0;
    NSData *d = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:p]]; return d ? CFDataCreate(0, d.bytes, d.length) : 0; }
/* an IStream: Read is vtable slot 3, Write 4, Seek 5 */
static CFDataRef read_stream(void *st) {
    if (!st) return 0; void **vt = *(void ***)st; WINAPI64 uint32_t (*rdf)(void *, void *, uint32_t, uint32_t *) = vt[3];
    CFMutableDataRef d = CFDataCreateMutable(0, 0); uint8_t b[65536];
    for (;;) { uint32_t got = 0; uint32_t hr = GCALL(uint32_t, rdf, 4, st, b, (uint32_t)sizeof b, &got); if (got) CFDataAppendBytes(d, b, got); if (hr || got < sizeof b) break; }
    return d;
}

/* ---------------------------------------------------------------- paths */
static gpath *path_new(int fill) { gpath *p = mk(sizeof *p, K_PATH); p->fill = fill; p->newfig = 1; return p; }
static void path_put(gpath *p, float x, float y, int t) {
    if (p->n == p->cap) { p->cap = p->cap ? p->cap * 2 : 16; p->pt = realloc(p->pt, p->cap * sizeof *p->pt); p->ty = realloc(p->ty, p->cap); }
    p->pt[p->n].x = x; p->pt[p->n].y = y; p->ty[p->n++] = t;
}
/* a point that continues the current figure, or starts a new one */
static void path_pt(gpath *p, float x, float y, int t) { if (p->newfig || !p->n) { path_put(p, x, y, 0); p->newfig = 0; if (t == 0) return; if (t == 1) return; } path_put(p, x, y, t); }
static void path_line(gpath *p, float x0, float y0, float x1, float y1) {
    if (p->newfig || !p->n) { path_put(p, x0, y0, 0); p->newfig = 0; } else if (p->pt[p->n - 1].x != x0 || p->pt[p->n - 1].y != y0) path_put(p, x0, y0, 1);
    path_put(p, x1, y1, 1); }
static void path_close(gpath *p) { if (p->n && !p->newfig) { p->ty[p->n - 1] |= 0x80; } p->newfig = 1; }
static gpath *path_clone(const gpath *s) { gpath *p = path_new(s->fill); p->newfig = s->newfig; for (int i = 0; i < s->n; i++) path_put(p, s->pt[i].x, s->pt[i].y, s->ty[i]); return p; }
static void path_free(gpath *p) { if (!p) return; p->kind = 0; free(p->pt); free(p->ty); free(p); }
static void path_xf(gpath *p, CGAffineTransform m) { for (int i = 0; i < p->n; i++) { CGPoint q = CGPointApplyAffineTransform(CGPointMake(p->pt[i].x, p->pt[i].y), m); p->pt[i].x = q.x; p->pt[i].y = q.y; } }
static CGPathRef cgpath(const gpath *p, const CGAffineTransform *m) {
    CGMutablePathRef c = CGPathCreateMutable();
    for (int i = 0; i < p->n; i++) {
        int t = p->ty[i] & 7; CGFloat x = p->pt[i].x, y = p->pt[i].y;
        if (t == 0) CGPathMoveToPoint(c, m, x, y);
        else if (t == 3 && i + 2 < p->n) { CGPathAddCurveToPoint(c, m, x, y, p->pt[i + 1].x, p->pt[i + 1].y, p->pt[i + 2].x, p->pt[i + 2].y); i += 2; }
        else CGPathAddLineToPoint(c, m, x, y);
        if (p->ty[i] & 0x80) CGPathCloseSubpath(c);
    }
    return c;
}
/* an arc of the ellipse in (x, y, w, h), angles in degrees clockwise from the x axis measured to the point on the
   ellipse (GDI+'s angle, not the parametric one), as cubic Beziers */
static float param(float a, float rx, float ry) { float r = a * (float)M_PI / 180; float t = atan2f(rx * sinf(r), ry * cosf(r)); float k = floorf(r / (2 * (float)M_PI) + .5f) * 2 * (float)M_PI; t += k; if (t - r > (float)M_PI) t -= 2 * (float)M_PI; if (r - t > (float)M_PI) t += 2 * (float)M_PI; return t; }
static void path_arc(gpath *p, float x, float y, float w, float h, float a0, float sw, int join) {
    float rx = w / 2, ry = h / 2, cx = x + rx, cy = y + ry; if (sw > 360) sw = 360; if (sw < -360) sw = -360;
    float t0 = param(a0, rx, ry), t1 = fabsf(sw) >= 360 ? t0 + (sw > 0 ? 2 : -2) * (float)M_PI : param(a0 + sw, rx, ry);
    if (sw > 0 && t1 < t0) t1 += 2 * (float)M_PI; if (sw < 0 && t1 > t0) t1 -= 2 * (float)M_PI;
    int n = (int)ceilf(fabsf(t1 - t0) / ((float)M_PI / 2) - 1e-4f); if (n < 1) n = 1; float d = (t1 - t0) / n, k = 4.f / 3 * tanf(d / 4);
    float px0 = cx + rx * cosf(t0), py0 = cy + ry * sinf(t0);
    if (join && p->n && !p->newfig) path_put(p, px0, py0, 1); else { path_put(p, px0, py0, 0); p->newfig = 0; }
    for (int i = 0; i < n; i++) { float a = t0 + i * d, b = a + d;
        path_put(p, cx + rx * (cosf(a) - k * sinf(a)), cy + ry * (sinf(a) + k * cosf(a)), 3);
        path_put(p, cx + rx * (cosf(b) + k * sinf(b)), cy + ry * (sinf(b) - k * cosf(b)), 3);
        path_put(p, cx + rx * cosf(b), cy + ry * sinf(b), 3); }
}
static void path_ellipse(gpath *p, float x, float y, float w, float h) { p->newfig = 1; path_arc(p, x, y, w, h, 0, 360, 0); path_close(p); }
static void path_rect(gpath *p, float x, float y, float w, float h) { if (w == 0 || h == 0) return; p->newfig = 1; path_put(p, x, y, 0); path_put(p, x + w, y, 1); path_put(p, x + w, y + h, 1); path_put(p, x, y + h, 1 | 0x80); p->newfig = 1; }
static void path_pie(gpath *p, float x, float y, float w, float h, float a0, float sw) { p->newfig = 1; path_put(p, x + w / 2, y + h / 2, 0); p->newfig = 0; path_arc(p, x, y, w, h, a0, sw, 1); path_close(p); }
static void path_poly(gpath *p, const PF *q, int n, int close) { if (n < 1) return; p->newfig = 1; path_put(p, q[0].x, q[0].y, 0); p->newfig = 0; for (int i = 1; i < n; i++) path_put(p, q[i].x, q[i].y, 1); if (close) path_close(p); }
static void path_beziers(gpath *p, const PF *q, int n) { if (n < 4) return; if (p->newfig || !p->n) { path_put(p, q[0].x, q[0].y, 0); p->newfig = 0; } else path_put(p, q[0].x, q[0].y, 1); for (int i = 1; i + 2 < n; i += 3) for (int k = 0; k < 3; k++) path_put(p, q[i + k].x, q[i + k].y, 3); }
/* a cardinal spline through the points, as Beziers: each control point is the neighbour difference times tension / 3 */
static void path_curve(gpath *p, const PF *q, int n, int off, int segs, float ten, int closed) {
    if (n < 2) return; if (!closed) { if (segs <= 0 || off + segs >= n) segs = n - 1 - off; } else { off = 0; segs = n; }
    float t = ten / 3; PF a = q[off]; if (p->newfig || !p->n) { path_put(p, a.x, a.y, 0); p->newfig = 0; } else path_put(p, a.x, a.y, 1);
    for (int i = off; i < off + segs; i++) {
        PF p0 = closed ? q[(i - 1 + n) % n] : q[i > 0 ? i - 1 : 0], p1 = q[i % n], p2 = q[(i + 1) % n], p3 = closed ? q[(i + 2) % n] : q[i + 2 < n ? i + 2 : n - 1];
        path_put(p, p1.x + t * (p2.x - p0.x), p1.y + t * (p2.y - p0.y), 3); path_put(p, p2.x - t * (p3.x - p1.x), p2.y - t * (p3.y - p1.y), 3); path_put(p, p2.x, p2.y, 3); }
    if (closed) path_close(p);
}
static PF *pts_i(const PI *q, int n) { PF *f = malloc(sizeof *f * (n > 0 ? n : 1)); for (int i = 0; i < n; i++) { f[i].x = q[i].x; f[i].y = q[i].y; } return f; }
/* a CGPath back into GDI+ points and types (widened and flattened paths, glyph outlines) */
static void cg_to_path(void *info, const CGPathElement *e) { gpath *p = info;
    switch (e->type) { case kCGPathElementMoveToPoint: p->newfig = 1; path_put(p, e->points[0].x, e->points[0].y, 0); p->newfig = 0; break;
    case kCGPathElementAddLineToPoint: path_put(p, e->points[0].x, e->points[0].y, 1); break;
    case kCGPathElementAddQuadCurveToPoint: { CGPoint a = p->n ? CGPointMake(p->pt[p->n - 1].x, p->pt[p->n - 1].y) : e->points[0], c = e->points[0], b = e->points[1];
        path_put(p, a.x + 2.0 / 3 * (c.x - a.x), a.y + 2.0 / 3 * (c.y - a.y), 3); path_put(p, b.x + 2.0 / 3 * (c.x - b.x), b.y + 2.0 / 3 * (c.y - b.y), 3); path_put(p, b.x, b.y, 3); break; }
    case kCGPathElementAddCurveToPoint: for (int k = 0; k < 3; k++) path_put(p, e->points[k].x, e->points[k].y, 3); break;
    case kCGPathElementCloseSubpath: path_close(p); break; } }
static void flatten_into(gpath *dst, const gpath *s, float tol) {   /* every Bezier as line segments within tol */
    for (int i = 0; i < s->n; i++) { int t = s->ty[i] & 7;
        if (t == 3 && i + 2 < s->n && i > 0) { PF a = s->pt[i - 1], b = s->pt[i], c = s->pt[i + 1], d = s->pt[i + 2];
            float len = hypotf(b.x - a.x, b.y - a.y) + hypotf(c.x - b.x, c.y - b.y) + hypotf(d.x - c.x, d.y - c.y); int n = (int)ceilf(sqrtf(len / (tol > 0 ? tol : .25f))); if (n < 2) n = 2; if (n > 256) n = 256;
            for (int k = 1; k <= n; k++) { float u = (float)k / n, v = 1 - u; path_put(dst, v*v*v*a.x + 3*v*v*u*b.x + 3*v*u*u*c.x + u*u*u*d.x, v*v*v*a.y + 3*v*v*u*b.y + 3*v*u*u*c.y + u*u*u*d.y, k == n ? (1 | (s->ty[i + 2] & 0xf0)) : 1); }
            i += 2; }
        else path_put(dst, s->pt[i].x, s->pt[i].y, s->ty[i]); }
}

/* ---------------------------------------------------------------- regions (kept in device space for a Graphics' clip) */
static greg *reg_new(int t) { greg *r = mk(sizeof *r, K_REG); r->t = t; return r; }
static greg *reg_clone(const greg *s) { if (!s) return 0; greg *r = reg_new(s->t); r->op = s->op; if (s->p) r->p = path_clone(s->p); r->a = reg_clone(s->a); r->b = reg_clone(s->b); return r; }
static void reg_free(greg *r) { if (!r) return; reg_free(r->a); reg_free(r->b); path_free(r->p); r->kind = 0; free(r); }
static void reg_set(greg *r, greg *v) { reg_free(r->a); reg_free(r->b); path_free(r->p); r->t = v->t; r->op = v->op; r->p = v->p; r->a = v->a; r->b = v->b; v->p = 0; v->a = v->b = 0; free(v); }
static greg *reg_path(const gpath *p) { greg *r = reg_new(2); r->p = path_clone(p); return r; }
static greg *reg_rect(float x, float y, float w, float h) { greg *r = reg_new(2); r->p = path_new(0); if (w < 0) { x += w; w = -w; } if (h < 0) { y += h; h = -h; } path_rect(r->p, x, y, w, h); return r; }
/* combine modes: 0 replace, 1 intersect, 2 union, 3 xor, 4 exclude (a minus b), 5 complement (b minus a) */
static void reg_combine(greg *r, greg *b, int mode) {
    if (mode == 0) { reg_set(r, b); return; }
    greg *a = reg_new(r->t); a->op = r->op; a->p = r->p; a->a = r->a; a->b = r->b; r->p = 0; r->a = 0; r->b = 0;
    r->t = 3; r->op = mode; r->a = a; r->b = b;
}
static void reg_xf(greg *r, CGAffineTransform m) { if (!r) return; if (r->p) path_xf(r->p, m); reg_xf(r->a, m); reg_xf(r->b, m); }
static int reg_hit(const greg *r, float x, float y) {
    switch (r->t) { case 0: return 0; case 1: return 1;
    case 2: { CGPathRef c = cgpath(r->p, 0); int h = CGPathContainsPoint(c, 0, CGPointMake(x, y), r->p->fill == 0); CGPathRelease(c); return h; }
    default: { int a = reg_hit(r->a, x, y), b = reg_hit(r->b, x, y);
        switch (r->op) { case 1: return a && b; case 2: return a || b; case 3: return a != b; case 4: return a && !b; case 5: return b && !a; } } }
    return 0;
}
static const CGRect INF = {{-4194304, -4194304}, {8388608, 8388608}};
static CGRect reg_box(const greg *r) {   /* a bound, exact for paths and unions, conservative otherwise */
    switch (r->t) { case 0: return CGRectNull; case 1: return INF;
    case 2: { CGPathRef c = cgpath(r->p, 0); CGRect b = CGPathGetPathBoundingBox(c); CGPathRelease(c); return r->p->n ? b : CGRectNull; }
    default: { CGRect a = reg_box(r->a), b = reg_box(r->b);
        switch (r->op) { case 1: return CGRectIntersection(a, b); case 2: case 3: return CGRectUnion(a, b); case 4: return a; case 5: return b; } } }
    return CGRectNull;
}
/* coverage of the region over a device area, one byte per pixel, rows top first; clipping is aliased in GDI+ */
static uint8_t *reg_cov(const greg *r, int bx, int by, int bw, int bh) {
    uint8_t *c = calloc((size_t)bw * bh, 1); if (!c) return 0;
    if (r->t == 1) { memset(c, 255, (size_t)bw * bh); return c; }
    if (r->t == 2) { CGContextRef x = CGBitmapContextCreate(c, bw, bh, 8, bw, 0, kCGImageAlphaOnly); CGContextTranslateCTM(x, 0, bh); CGContextScaleCTM(x, 1, -1);
        CGContextTranslateCTM(x, -bx, -by); CGContextSetShouldAntialias(x, false); CGPathRef p = cgpath(r->p, 0); CGContextAddPath(x, p); CGContextSetGrayFillColor(x, 1, 1);
        if (r->p->fill) CGContextFillPath(x); else CGContextEOFillPath(x); CGPathRelease(p); CGContextRelease(x); return c; }
    if (r->t == 3) { uint8_t *a = reg_cov(r->a, bx, by, bw, bh), *b = reg_cov(r->b, bx, by, bw, bh); size_t n = (size_t)bw * bh;
        for (size_t i = 0; i < n; i++) { int u = a[i] > 127, v = b[i] > 127, o = 0; switch (r->op) { case 1: o = u && v; break; case 2: o = u || v; break; case 3: o = u != v; break; case 4: o = u && !v; break; case 5: o = v && !u; break; } c[i] = o ? 255 : 0; }
        free(a); free(b); }
    return c;
}
static CGRect reg_bounds(const greg *r) {   /* exact pixel bounds through coverage when the region is a combination */
    CGRect b = reg_box(r); if (r->t != 3 || CGRectIsNull(b) || CGRectEqualToRect(b, INF)) return b;
    b = CGRectIntegral(b); if (b.size.width * b.size.height > 64e6) return b;
    int bx = b.origin.x, by = b.origin.y, bw = b.size.width, bh = b.size.height; uint8_t *c = reg_cov(r, bx, by, bw, bh); if (!c) return b;
    int x0 = bw, y0 = bh, x1 = -1, y1 = -1; for (int y = 0; y < bh; y++) for (int x = 0; x < bw; x++) if (c[(size_t)y * bw + x]) { if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
    free(c); return x1 < 0 ? CGRectNull : CGRectMake(bx + x0, by + y0, x1 - x0 + 1, y1 - y0 + 1);
}
/* the region as rectangles, one run per row merged down while rows repeat */
static int32_t *reg_scans(const greg *r, int *n) {
    *n = 0; CGRect b = reg_bounds(r); if (CGRectIsNull(b)) return 0; if (CGRectEqualToRect(b, INF)) { int32_t *o = malloc(16); o[0] = -4194304; o[1] = -4194304; o[2] = 4194304; o[3] = 4194304; *n = 1; return o; }
    b = CGRectIntegral(b); int bx = b.origin.x, by = b.origin.y, bw = b.size.width, bh = b.size.height; if ((double)bw * bh > 64e6) return 0;
    uint8_t *c = reg_cov(r, bx, by, bw, bh); if (!c) return 0; int cap = 64, prev = 0, nprev = 0; int32_t *o = malloc(16 * cap), *run = malloc(8 * (bw / 2 + 2));
    for (int y = 0; y < bh; y++) { const uint8_t *row = c + (size_t)y * bw; int k = 0;
        for (int x = 0; x < bw;) { while (x < bw && !row[x]) x++; if (x >= bw) break; int s0 = x; while (x < bw && row[x]) x++; run[2 * k] = bx + s0; run[2 * k + 1] = bx + x; k++; }
        int same = k && k == nprev; for (int i = 0; same && i < k; i++) same = o[4 * (prev + i)] == run[2 * i] && o[4 * (prev + i) + 2] == run[2 * i + 1];
        if (same) { for (int i = 0; i < k; i++) o[4 * (prev + i) + 3] = by + y + 1; continue; }
        prev = *n; nprev = k;
        for (int i = 0; i < k; i++) { if (*n == cap) { cap *= 2; o = realloc(o, 16 * cap); } o[4 * *n] = run[2 * i]; o[4 * *n + 1] = by + y; o[4 * *n + 2] = run[2 * i + 1]; o[4 * *n + 3] = by + y + 1; (*n)++; } }
    free(run); free(c); return o;
}

/* ---------------------------------------------------------------- the Graphics and its device transform */
static float unit_px(int u, float dpi) { switch (u) { case 3: return dpi / 72; case 4: return dpi; case 5: return dpi / 300; case 6: return dpi / 25.4f; default: return 1; } }
static float pagef(gg *g) { return unit_px(g->unit, 96) * g->scale; }
static CGAffineTransform devxf(gg *g) { float s = pagef(g); return CGAffineTransformConcat(g->world, CGAffineTransformMakeScale(s, s)); }
static float devscale(gg *g) { CGAffineTransform m = devxf(g); return sqrtf(fabsf((float)(m.a * m.d - m.b * m.c))); }
static void target_size(gg *g, int *W, int *H) {
    *W = *H = 4096; if (g->img) { *W = g->img->w; *H = g->img->h; return; } gdc *d = g->dc; if (!d) return;
    if (d->bmp && d->bmp->bits) { *W = d->bmp->w; *H = d->bmp->h < 0 ? -d->bmp->h : d->bmp->h; return; }
    uint32_t *px; int w, h; if (d->win && w64_surface(d->win, &px, &w, &h)) { *W = w; *H = h; }
}
typedef void (^painter)(CGContextRef c);
/* one drawing call: dev is its device-space extent; extra, if any, is a further device-space mask (FillRegion) */
static void render(gg *g, CGRect dev, const greg *extra, painter fn) {
    if (CGRectIsNull(dev)) return; int W, H; target_size(g, &W, &H);
    CGRect area = CGRectIntersection(CGRectIntegral(CGRectInset(dev, -2, -2)), CGRectMake(0, 0, W, H));
    if (g->clip && g->clip->t != 1) area = CGRectIntersection(area, CGRectIntegral(reg_bounds(g->clip)));
    if (extra && extra->t != 1) area = CGRectIntersection(area, CGRectIntegral(reg_bounds(extra)));
    if (CGRectIsNull(area) || area.size.width < 1 || area.size.height < 1) return;
    int bx = area.origin.x, by = area.origin.y, bw = area.size.width, bh = area.size.height;
    uint32_t *buf = 0; CGContextRef c; int cw, ch, ox, oy;
    if (g->img) { img_pull(g->img); c = bgra(g->img->px, g->img->w, g->img->h); cw = g->img->w; ch = g->img->h; ox = 0; oy = 0; }
    else { buf = calloc((size_t)bw * bh, 4); if (!buf) return; c = bgra(buf, bw, bh); cw = bw; ch = bh; ox = bx; oy = by; }
    if (!c) { free(buf); return; }
    CGRect raw = CGRectMake(bx - ox, ch - (by - oy) - bh, bw, bh);   /* the area in the context's own (bottom-up) space */
    CGContextClipToRect(c, raw);
    if ((g->clip && g->clip->t != 1) || (extra && extra->t != 1)) {
        uint8_t *m = g->clip && g->clip->t != 1 ? reg_cov(g->clip, bx, by, bw, bh) : 0, *e = extra && extra->t != 1 ? reg_cov(extra, bx, by, bw, bh) : 0;
        if (m && e) for (size_t i = 0; i < (size_t)bw * bh; i++) m[i] = m[i] && e[i] ? 255 : 0; if (!m) { m = e; e = 0; } free(e);
        CGColorSpaceRef gs = CGColorSpaceCreateDeviceGray(); CGDataProviderRef pv = CGDataProviderCreateWithData(0, m, (size_t)bw * bh, 0);
        CGImageRef mi = CGImageCreate(bw, bh, 8, 8, bw, gs, kCGImageAlphaNone, pv, 0, false, kCGRenderingIntentDefault);
        CGContextClipToMask(c, raw, mi); CGImageRelease(mi); CGDataProviderRelease(pv); CGColorSpaceRelease(gs); free(m);
    }
    CGContextTranslateCTM(c, 0, ch); CGContextScaleCTM(c, 1, -1); CGContextTranslateCTM(c, -ox, -oy);
    if (g->pixoff != 2 && g->pixoff != 4) CGContextTranslateCTM(c, .5, .5);
    CGContextConcatCTM(c, devxf(g));
    CGContextSetShouldAntialias(c, g->smooth == 2 || g->smooth == 4 || g->smooth == 5);
    CGContextSetInterpolationQuality(c, g->interp == 5 ? kCGInterpolationNone : g->interp == 1 || g->interp == 3 ? kCGInterpolationLow : kCGInterpolationHigh);
    if (g->comp == 1) CGContextSetBlendMode(c, kCGBlendModeCopy);
    fn(c);
    CGContextRelease(c);
    if (g->img) { img_push(g->img); return; }
    for (size_t i = 0; i < (size_t)bw * bh; i++) buf[i] = unpm(buf[i]);
    w64_argb(g->dc, bx, by, bw, bh, buf, bw, bh, 0); free(buf);
}
static CGRect dev_box(gg *g, CGPathRef p, float pad) { CGAffineTransform m = devxf(g); CGRect b = CGPathGetPathBoundingBox(p); if (CGRectIsNull(b)) return b; b = CGRectApplyAffineTransform(b, m); return CGRectInset(b, -pad, -pad); }

/* ---------------------------------------------------------------- brushes */
static CGGradientRef gradient(gbr *b, uint32_t c0, uint32_t c1) {
    static CGColorSpaceRef cs; if (!cs) cs = CGColorSpaceCreateDeviceRGB();
    int n; CGFloat *loc, *comp;
    if (b->np >= 2) { n = b->np; loc = malloc(sizeof *loc * n); comp = malloc(sizeof *comp * 4 * n);
        for (int i = 0; i < n; i++) { uint32_t c = b->pc[i]; loc[i] = b->pp[i]; comp[4*i] = (c >> 16 & 255) / 255.; comp[4*i+1] = (c >> 8 & 255) / 255.; comp[4*i+2] = (c & 255) / 255.; comp[4*i+3] = (c >> 24) / 255.; } }
    else if (b->nb >= 2) { n = b->nb; loc = malloc(sizeof *loc * n); comp = malloc(sizeof *comp * 4 * n);
        for (int i = 0; i < n; i++) { float f = b->bf[i]; loc[i] = b->bp[i]; for (int k = 0; k < 4; k++) { int sh = k == 3 ? 24 : 16 - 8 * k; comp[4*i+k] = ((c0 >> sh & 255) * (1 - f) + (c1 >> sh & 255) * f) / 255.; } } }
    else { n = 2; loc = malloc(sizeof *loc * 2); comp = malloc(sizeof *comp * 8); loc[0] = 0; loc[1] = 1;
        for (int i = 0; i < 2; i++) { uint32_t c = i ? c1 : c0; comp[4*i] = (c >> 16 & 255) / 255.; comp[4*i+1] = (c >> 8 & 255) / 255.; comp[4*i+2] = (c & 255) / 255.; comp[4*i+3] = (c >> 24) / 255.; } }
    CGGradientRef gr = CGGradientCreateWithColorComponents(cs, comp, loc, n); free(loc); free(comp); return gr;
}
/* the 8 x 8 hatch cells: rows top first, bit 7 = left pixel. Styles without a cell of their own use the nearest
   density (Percent styles by their number, the rest 50%). */
static const uint8_t g_hatch[][8] = {
    {0,0,0,0,0,0,0,0xff}, {1,1,1,1,1,1,1,1}, {0x80,0x40,0x20,0x10,8,4,2,1}, {1,2,4,8,0x10,0x20,0x40,0x80}, {1,1,1,1,1,1,1,0xff}, {0x81,0x42,0x24,0x18,0x18,0x24,0x42,0x81},
    {0x80,0,0,0,8,0,0,0}, {0x80,0,8,0,0x80,0,8,0}, {0x88,0,0x22,0,0x88,0,0x22,0}, {0x88,0x22,0x88,0x22,0x88,0x22,0x88,0x22}, {0xaa,0x44,0xaa,0x11,0xaa,0x44,0xaa,0x11},
    {0xaa,0x55,0xaa,0x55,0xaa,0x55,0xaa,0x55}, {0xbb,0x55,0xee,0x55,0xbb,0x55,0xee,0x55}, {0xdd,0x77,0xdd,0x77,0xdd,0x77,0xdd,0x77}, {0xff,0xdd,0xff,0x77,0xff,0xdd,0xff,0x77},
    {0xff,0xf7,0xff,0x7f,0xff,0xf7,0xff,0x7f}, {0xff,0xff,0xff,0xf7,0xff,0xff,0xff,0x7f}, {0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xf7}};
static void hatch_draw(void *info, CGContextRef c) { gbr *b = info; int s = b->hatch; const uint8_t *cell = s >= 0 && s < 18 ? g_hatch[s] : g_hatch[11];
    fillc(c, b->c[1]); CGContextFillRect(c, CGRectMake(0, 0, 8, 8)); fillc(c, b->c[0]);
    for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) if (cell[y] >> (7 - x) & 1) CGContextFillRect(c, CGRectMake(x, 7 - y, 1, 1)); }
static void paint_area(CGContextRef c, gbr *b, CGRect box) {
    switch (b->type) {
    case 0: fillc(c, b->c[0]); CGContextFillRect(c, box); break;
    case 1: { static const CGPatternCallbacks cb = {0, hatch_draw, 0}; CGPatternRef pt = CGPatternCreate(b, CGRectMake(0, 0, 8, 8), CGAffineTransformIdentity, 8, 8, kCGPatternTilingConstantSpacing, true, &cb);
        CGColorSpaceRef ps = CGColorSpaceCreatePattern(0); CGContextSetFillColorSpace(c, ps); CGFloat one = 1; CGContextSetFillPattern(c, pt, &one); CGContextFillRect(c, box); CGColorSpaceRelease(ps); CGPatternRelease(pt); break; }
    case 2: { if (!b->tex) break; CGContextSaveGState(c); CGContextConcatCTM(c, b->xf); CGImageRef im = cgimg(b->tex, 1);
        if (b->wrap == 4) { CGImageRef one = cgimg(b->tex, 0); CGContextTranslateCTM(c, 0, b->tex->h); CGContextScaleCTM(c, 1, -1); CGContextDrawImage(c, CGRectMake(0, 0, b->tex->w, b->tex->h), one); CGImageRelease(one); }
        else CGContextDrawTiledImage(c, CGRectMake(0, 0, b->tex->w, b->tex->h), im);
        CGImageRelease(im); CGContextRestoreGState(c); break; }
    case 3: { /* path gradient: centre colour to the first surround colour over the path's bounding ellipse */
        CGRect r = CGRectMake(b->rect.x, b->rect.y, b->rect.w, b->rect.h); if (r.size.width <= 0 || r.size.height <= 0) break;
        CGGradientRef gr = gradient(b, b->cc, b->nsc ? b->sc[0] : b->c[1]); CGContextSaveGState(c); CGContextConcatCTM(c, b->xf);
        CGContextTranslateCTM(c, b->center.x, b->center.y); CGContextScaleCTM(c, r.size.width / 2 / M_SQRT1_2, r.size.height / 2 / M_SQRT1_2);
        CGContextDrawRadialGradient(c, gr, CGPointZero, 0, CGPointZero, M_SQRT1_2 * 1.0, kCGGradientDrawsAfterEndLocation);
        CGContextRestoreGState(c); CGGradientRelease(gr); break; }
    case 4: { /* linear gradient, repeated along its axis (Tile, the default) or mirrored (TileFlip) over the area */
        CGGradientRef gr = gradient(b, b->c[0], b->c[1]), gf = gradient(b, b->c[1], b->c[0]);
        CGContextSaveGState(c); CGContextConcatCTM(c, b->xf);
        CGAffineTransform inv = CGAffineTransformInvert(b->xf); CGRect bb = CGRectApplyAffineTransform(box, inv);
        float dx = b->p1.x - b->p0.x, dy = b->p1.y - b->p0.y, L2 = dx * dx + dy * dy; if (L2 <= 0) { CGContextRestoreGState(c); CGGradientRelease(gr); CGGradientRelease(gf); break; }
        float tmin = 1e30f, tmax = -1e30f; CGPoint cn[4] = {bb.origin, {CGRectGetMaxX(bb), bb.origin.y}, {bb.origin.x, CGRectGetMaxY(bb)}, {CGRectGetMaxX(bb), CGRectGetMaxY(bb)}};
        for (int i = 0; i < 4; i++) { float t = ((cn[i].x - b->p0.x) * dx + (cn[i].y - b->p0.y) * dy) / L2; if (t < tmin) tmin = t; if (t > tmax) tmax = t; }
        int k0 = (int)floorf(tmin), k1 = (int)ceilf(tmax); if (k1 - k0 > 4096) { k0 = 0; k1 = 1; }
        for (int k = k0; k < k1; k++) { int flip = b->wrap == 1 && (k & 1); CGContextDrawLinearGradient(c, flip ? gf : gr, CGPointMake(b->p0.x + k * dx, b->p0.y + k * dy), CGPointMake(b->p1.x + k * dx, b->p1.y + k * dy),
            (k == k0 ? kCGGradientDrawsBeforeStartLocation : 0) | (k == k1 - 1 ? kCGGradientDrawsAfterEndLocation : 0)); }
        CGContextRestoreGState(c); CGGradientRelease(gr); CGGradientRelease(gf); break; }
    }
}
static void fill_path(CGContextRef c, gbr *b, CGPathRef p, int winding) {
    if (b->type == 0) { fillc(c, b->c[0]); CGContextAddPath(c, p); if (winding) CGContextFillPath(c); else CGContextEOFillPath(c); return; }
    CGContextSaveGState(c); CGContextAddPath(c, p); if (winding) CGContextClip(c); else CGContextEOClip(c); paint_area(c, b, CGContextGetClipBoundingBox(c)); CGContextRestoreGState(c);
}
static gbr *br_clone(const gbr *s) { gbr *b = mk(sizeof *b, K_BR); *b = *s;
    if (s->nb) { b->bf = malloc(4 * s->nb); b->bp = malloc(4 * s->nb); memcpy(b->bf, s->bf, 4 * s->nb); memcpy(b->bp, s->bp, 4 * s->nb); }
    if (s->np) { b->pc = malloc(4 * s->np); b->pp = malloc(4 * s->np); memcpy(b->pc, s->pc, 4 * s->np); memcpy(b->pp, s->pp, 4 * s->np); }
    if (s->nsc) { b->sc = malloc(4 * s->nsc); memcpy(b->sc, s->sc, 4 * s->nsc); }
    if (s->pg) b->pg = path_clone(s->pg);
    if (s->tex) { gimg *t = img_new(s->tex->w, s->tex->h, s->tex->fmt); if (t) { img_pull(s->tex); memcpy(t->px, s->tex->px, (size_t)t->w * t->h * 4); } b->tex = t; }
    return b; }
static void br_free(gbr *b) { if (!b) return; b->kind = 0; free(b->bf); free(b->bp); free(b->pc); free(b->pp); free(b->sc); path_free(b->pg); img_free(b->tex); free(b); }

/* ---------------------------------------------------------------- pens */
static void stroke_path(CGContextRef c, gg *g, gpen *p, CGPathRef path) {
    float w = p->w; if (p->unit == 2 || p->unit == 1) w /= devscale(g) ? devscale(g) : 1;   /* a width in pixels */
    if (w <= 0) w = 1 / (devscale(g) ? devscale(g) : 1);
    CGContextSetLineWidth(c, w);
    static const CGLineCap caps[] = {kCGLineCapButt, kCGLineCapSquare, kCGLineCapRound, kCGLineCapButt};
    CGContextSetLineCap(c, p->sc >= 0 && p->sc < 4 ? caps[p->sc] : p->sc == 0x12 || p->sc == 0x13 ? kCGLineCapRound : kCGLineCapButt);
    static const CGLineJoin joins[] = {kCGLineJoinMiter, kCGLineJoinBevel, kCGLineJoinRound, kCGLineJoinMiter}; CGContextSetLineJoin(c, joins[p->join & 3]);
    CGContextSetMiterLimit(c, p->miter > 0 ? p->miter : 10);
    float u = w < 1 ? 1 : w; CGFloat d[16]; int n = 0;
    switch (p->dstyle) { case 1: d[0] = 3; d[1] = 1; n = 2; break; case 2: d[0] = 1; d[1] = 1; n = 2; break; case 3: d[0] = 3; d[1] = 1; d[2] = 1; d[3] = 1; n = 4; break;
        case 4: d[0] = 3; d[1] = 1; d[2] = 1; d[3] = 1; d[4] = 1; d[5] = 1; n = 6; break; case 5: for (n = 0; n < p->ndash && n < 16; n++) d[n] = p->dash[n]; break; }
    for (int i = 0; i < n; i++) d[i] *= u; CGContextSetLineDash(c, p->doff * u, n ? d : 0, n);
    CGContextAddPath(c, path);
    if (!p->br || p->br->type == 0) { strokec(c, p->br ? p->br->c[0] : 0xff000000u); CGContextStrokePath(c); return; }
    CGContextSaveGState(c); CGContextReplacePathWithStrokedPath(c); CGContextClip(c); paint_area(c, p->br, CGContextGetClipBoundingBox(c)); CGContextRestoreGState(c);
}
static float pen_pad(gg *g, gpen *p) { float w = p->w * (p->unit == 2 || p->unit == 1 ? 1 : devscale(g)); return (w < 1 ? 1 : w) * (p->join == 0 ? 6 : 1) + 2; }
static int draw_path(gg *g, gpen *p, CGPathRef cp) { render(g, dev_box(g, cp, pen_pad(g, p)), 0, ^(CGContextRef c) { stroke_path(c, g, p, cp); }); return Ok; }
static int draw_gpath(gg *g, gpen *p, gpath *gp) { CHK(g, K_G); CHK(p, K_PEN); CGPathRef cp = cgpath(gp, 0); draw_path(g, p, cp); CGPathRelease(cp); return Ok; }
static int fill_gpath(gg *g, gbr *b, gpath *gp) { CHK(g, K_G); CHK(b, K_BR); CGPathRef cp = cgpath(gp, 0); int wind = gp->fill;
    render(g, dev_box(g, cp, 1), 0, ^(CGContextRef c) { fill_path(c, b, cp, wind); }); CGPathRelease(cp); return Ok; }

/* ================================================================ the flat API: start-up */
W64(gdiplus, GdiplusNotificationHook, int, uint64_t *tok) { if (tok) *tok = 1; return Ok; }
W64(gdiplus, GdiplusNotificationUnhook, int, uint64_t tok) { (void)tok; return Ok; }
/* input: version, debug callback, SuppressBackgroundThread, SuppressExternalCodecs; output: the two hooks */
W64(gdiplus, GdiplusStartup, int, uint64_t *tok, const uint32_t *in, void **out) {
    if (!tok || !in) return InvalidParameter; *tok = 1; if (in[0] < 1 || in[0] > 3) return UnsupportedGdiplusVersion;
    if (out && in[4]) { out[0] = wfn("gdiplus.dll", "GdiplusNotificationHook"); out[1] = wfn("gdiplus.dll", "GdiplusNotificationUnhook"); }
    return Ok; }
W64(gdiplus, GdiplusShutdown, void, uint64_t tok) { (void)tok; }
W64(gdiplus, GdipAlloc, void *, uint64_t n) { return malloc(n ? n : 1); }
W64(gdiplus, GdipFree, void, void *p) { free(p); }

/* ---------------------------------------------------------------- Graphics */
static gg *g_new(void) { gg *g = mk(sizeof *g, K_G); g->world = CGAffineTransformIdentity; g->unit = 1; g->scale = 1; g->clip = reg_new(1); return g; }
W64(gdiplus, GdipCreateFromHDC, int, gdc *d, gg **o) { OUT(o); if (!d) return OutOfMemory; gg *g = g_new(); g->dc = d; *o = g; return Ok; }
W64(gdiplus, GdipCreateFromHDC2, int, gdc *d, void *dev, gg **o) { (void)dev; return w_gdiplus_GdipCreateFromHDC(d, o); }
W64(gdiplus, GdipCreateFromHWND, int, void *w, gg **o) { OUT(o); WINAPI64 gdc *(*gd)(void *) = wfn("user32.dll", "GetDC"); gdc *d = gd ? GCALL(gdc *, gd, 1, w) : 0;
    if (!d) return OutOfMemory; gg *g = g_new(); g->dc = d; g->hwnd = w; g->owndc = 1; *o = g; return Ok; }
W64(gdiplus, GdipCreateFromHWNDICM, int, void *w, gg **o) { return w_gdiplus_GdipCreateFromHWND(w, o); }
static void st_free(gst *s) { while (s) { gst *n = s->next; reg_free(s->clip); free(s); s = n; } }
W64(gdiplus, GdipDeleteGraphics, int, gg *g) { CHK(g, K_G);
    if (g->owndc) { WINAPI64 int (*rel)(void *, gdc *) = wfn("user32.dll", "ReleaseDC"); if (rel) GCALL(int, rel, 2, g->hwnd, g->dc); }
    reg_free(g->clip); st_free(g->st); g->kind = 0; free(g); return Ok; }
W64(gdiplus, GdipGetImageGraphicsContext, int, gimg *m, gg **o) { CHK(m, K_IMG); OUT(o); if (m->fmt & 0x10000) return OutOfMemory;   /* GDI+ refuses indexed images */
    gg *g = g_new(); g->img = m; *o = g; return Ok; }
W64(gdiplus, GdipGetDC, int, gg *g, gdc **o) { CHK(g, K_G); OUT(o);
    if (g->dc) { *o = g->dc; return Ok; }
    /* an image's Graphics: a memory DC over a copy of the pixels, written back by ReleaseDC */
    WINAPI64 gdc *(*cc)(gdc *) = wfn("gdi32.dll", "CreateCompatibleDC"); WINAPI64 void *(*so)(gdc *, void *) = wfn("gdi32.dll", "SelectObject");
    if (!cc || !so) return NotImplemented; gimg *m = g->img; img_pull(m); gobj *b = w64_new_bitmap(m->w, m->h); if (!b || !b->bits) return OutOfMemory;
    for (int y = 0; y < m->h; y++) for (int x = 0; x < m->w; x++) { uint32_t v = unpm(m->px[(size_t)y * m->w + x]); memcpy(b->bits + (size_t)y * b->stride + 4 * x, &v, 4); }
    gdc *d = GCALL(gdc *, cc, 1, (gdc *)0); GCALL(void *, so, 2, d, (void *)b); g->hdc = d; g->hbmp = b; *o = d; return Ok; }
W64(gdiplus, GdipReleaseDC, int, gg *g, gdc *d) { CHK(g, K_G);
    if (g->hdc && d == g->hdc) { gimg *m = g->img; gobj *b = g->hbmp;
        for (int y = 0; y < m->h; y++) for (int x = 0; x < m->w; x++) { uint32_t v; memcpy(&v, b->bits + (size_t)y * b->stride + 4 * x, 4); m->px[(size_t)y * m->w + x] = v | 0xff000000u; }
        img_push(m); WINAPI64 int (*dd)(gdc *) = wfn("gdi32.dll", "DeleteDC"); WINAPI64 int (*dob)(void *) = wfn("gdi32.dll", "DeleteObject");
        if (dd) GCALL(int, dd, 1, d); if (dob) GCALL(int, dob, 1, (void *)b); g->hdc = 0; g->hbmp = 0; }
    return Ok; }
W64(gdiplus, GdipFlush, int, gg *g, int how) { (void)how; CHK(g, K_G); return Ok; }
#define GSET(name, field) W64(gdiplus, GdipSet##name, int, gg *g, int v) { CHK(g, K_G); g->field = v; return Ok; } \
    W64(gdiplus, GdipGet##name, int, gg *g, int *v) { CHK(g, K_G); OUT(v); *v = g->field; return Ok; }
GSET(CompositingMode, comp) GSET(CompositingQuality, compq) GSET(TextRenderingHint, text) GSET(PixelOffsetMode, pixoff) GSET(TextContrast, contrast)
W64(gdiplus, GdipSetSmoothingMode, int, gg *g, int v) { CHK(g, K_G); g->smooth = v == 0 ? 3 : v == 2 ? 4 : v; return Ok; }   /* Default = None, HighQuality = AntiAlias */
W64(gdiplus, GdipGetSmoothingMode, int, gg *g, int *v) { CHK(g, K_G); OUT(v); *v = g->smooth == 3 ? 0 : g->smooth; return Ok; }
W64(gdiplus, GdipSetInterpolationMode, int, gg *g, int v) { CHK(g, K_G); g->interp = v == 0 ? 3 : v == 2 ? 7 : v; return Ok; }
W64(gdiplus, GdipGetInterpolationMode, int, gg *g, int *v) { CHK(g, K_G); OUT(v); *v = g->interp ? g->interp : 3; return Ok; }
W64(gdiplus, GdipSetRenderingOrigin, int, gg *g, int x, int y) { CHK(g, K_G); g->origin.x = x; g->origin.y = y; return Ok; }
W64(gdiplus, GdipGetRenderingOrigin, int, gg *g, int *x, int *y) { CHK(g, K_G); if (x) *x = g->origin.x; if (y) *y = g->origin.y; return Ok; }
W64(gdiplus, GdipGetDpiX, int, gg *g, float *v) { CHK(g, K_G); OUT(v); *v = g->img ? g->img->dpx : 96; return Ok; }
W64(gdiplus, GdipGetDpiY, int, gg *g, float *v) { CHK(g, K_G); OUT(v); *v = g->img ? g->img->dpy : 96; return Ok; }
W64(gdiplus, GdipSetPageUnit, int, gg *g, int u) { CHK(g, K_G); if (u < 1 || u > 6) return InvalidParameter; g->unit = u; return Ok; }
W64(gdiplus, GdipGetPageUnit, int, gg *g, int *u) { CHK(g, K_G); OUT(u); *u = g->unit; return Ok; }
W64(gdiplus, GdipSetPageScale, int, gg *g, float s) { CHK(g, K_G); if (s <= 0) return InvalidParameter; g->scale = s; return Ok; }
W64(gdiplus, GdipGetPageScale, int, gg *g, float *s) { CHK(g, K_G); OUT(s); *s = g->scale; return Ok; }
W64(gdiplus, GdipSetWorldTransform, int, gg *g, gmat *m) { CHK(g, K_G); CHK(m, K_MAT); g->world = m->m; return Ok; }
W64(gdiplus, GdipGetWorldTransform, int, gg *g, gmat *m) { CHK(g, K_G); CHK(m, K_MAT); m->m = g->world; return Ok; }
W64(gdiplus, GdipResetWorldTransform, int, gg *g) { CHK(g, K_G); g->world = CGAffineTransformIdentity; return Ok; }
/* order 0 = prepend: the new operation applies to points first */
static CGAffineTransform mul(CGAffineTransform m, CGAffineTransform op, int order) { return order ? CGAffineTransformConcat(m, op) : CGAffineTransformConcat(op, m); }
W64(gdiplus, GdipMultiplyWorldTransform, int, gg *g, gmat *m, int order) { CHK(g, K_G); CHK(m, K_MAT); g->world = mul(g->world, m->m, order); return Ok; }
W64(gdiplus, GdipTranslateWorldTransform, int, gg *g, float x, float y, int order) { CHK(g, K_G); g->world = mul(g->world, CGAffineTransformMakeTranslation(x, y), order); return Ok; }
W64(gdiplus, GdipScaleWorldTransform, int, gg *g, float x, float y, int order) { CHK(g, K_G); g->world = mul(g->world, CGAffineTransformMakeScale(x, y), order); return Ok; }
W64(gdiplus, GdipRotateWorldTransform, int, gg *g, float a, int order) { CHK(g, K_G); g->world = mul(g->world, CGAffineTransformMakeRotation(a * M_PI / 180), order); return Ok; }
/* coordinate spaces: 0 world, 1 page, 2 device */
static CGAffineTransform space(gg *g, int s) { float f = pagef(g); return s == 0 ? CGAffineTransformIdentity : s == 1 ? g->world : CGAffineTransformConcat(g->world, CGAffineTransformMakeScale(f, f)); }
W64(gdiplus, GdipTransformPoints, int, gg *g, int dst, int src, PF *p, int n) { CHK(g, K_G); if (!p || n <= 0) return InvalidParameter;
    CGAffineTransform m = CGAffineTransformConcat(CGAffineTransformInvert(space(g, src)), space(g, dst));
    for (int i = 0; i < n; i++) { CGPoint q = CGPointApplyAffineTransform(CGPointMake(p[i].x, p[i].y), m); p[i].x = q.x; p[i].y = q.y; } return Ok; }
W64(gdiplus, GdipTransformPointsI, int, gg *g, int dst, int src, PI *p, int n) { CHK(g, K_G); if (!p || n <= 0) return InvalidParameter;
    CGAffineTransform m = CGAffineTransformConcat(CGAffineTransformInvert(space(g, src)), space(g, dst));
    for (int i = 0; i < n; i++) { CGPoint q = CGPointApplyAffineTransform(CGPointMake(p[i].x, p[i].y), m); p[i].x = (int)lroundf(q.x); p[i].y = (int)lroundf(q.y); } return Ok; }
W64(gdiplus, GdipSaveGraphics, int, gg *g, uint32_t *id) { CHK(g, K_G); OUT(id); gst *s = calloc(1, sizeof *s); s->id = ++g->nid; s->world = g->world; s->unit = g->unit; s->scale = g->scale;
    s->clip = reg_clone(g->clip); s->smooth = g->smooth; s->text = g->text; s->comp = g->comp; s->compq = g->compq; s->interp = g->interp; s->pixoff = g->pixoff; s->next = g->st; g->st = s; *id = s->id; return Ok; }
W64(gdiplus, GdipRestoreGraphics, int, gg *g, uint32_t id) { CHK(g, K_G); gst *s = g->st; while (s && s->id != id) s = s->next; if (!s) return Ok;
    while (g->st != s) { gst *n = g->st->next; reg_free(g->st->clip); free(g->st); g->st = n; }
    g->world = s->world; g->unit = s->unit; g->scale = s->scale; reg_free(g->clip); g->clip = s->clip; g->smooth = s->smooth; g->text = s->text; g->comp = s->comp; g->compq = s->compq; g->interp = s->interp; g->pixoff = s->pixoff;
    g->st = s->next; free(s); return Ok; }
W64(gdiplus, GdipBeginContainer2, int, gg *g, uint32_t *id) { return w_gdiplus_GdipSaveGraphics(g, id); }
W64(gdiplus, GdipBeginContainer, int, gg *g, const RF *dst, const RF *src, int unit, uint32_t *id) { int r = w_gdiplus_GdipSaveGraphics(g, id); if (r) return r; if (!dst || !src || src->w == 0 || src->h == 0) return Ok;
    float f = unit_px(unit, 96) / pagef(g); CGAffineTransform m = CGAffineTransformMakeTranslation(-src->x * f, -src->y * f);
    m = CGAffineTransformConcat(m, CGAffineTransformMakeScale(dst->w / (src->w * f), dst->h / (src->h * f))); m = CGAffineTransformConcat(m, CGAffineTransformMakeTranslation(dst->x, dst->y));
    g->world = CGAffineTransformConcat(m, g->world); return Ok; }
W64(gdiplus, GdipBeginContainerI, int, gg *g, const RI *dst, const RI *src, int unit, uint32_t *id) { if (!dst || !src) return InvalidParameter; RF d = {dst->x, dst->y, dst->w, dst->h}, s = {src->x, src->y, src->w, src->h}; return w_gdiplus_GdipBeginContainer(g, &d, &s, unit, id); }
W64(gdiplus, GdipEndContainer, int, gg *g, uint32_t id) { return w_gdiplus_GdipRestoreGraphics(g, id); }

/* ---------------------------------------------------------------- clipping (kept in device space) */
static void clip_with(gg *g, greg *r, int mode) { reg_xf(r, devxf(g)); reg_combine(g->clip, r, mode); }
W64(gdiplus, GdipSetClipRect, int, gg *g, float x, float y, float w, float h, int mode) { CHK(g, K_G); clip_with(g, reg_rect(x, y, w, h), mode); return Ok; }
W64(gdiplus, GdipSetClipRectI, int, gg *g, int x, int y, int w, int h, int mode) { return w_gdiplus_GdipSetClipRect(g, x, y, w, h, mode); }
W64(gdiplus, GdipSetClipPath, int, gg *g, gpath *p, int mode) { CHK(g, K_G); CHK(p, K_PATH); clip_with(g, reg_path(p), mode); return Ok; }
W64(gdiplus, GdipSetClipRegion, int, gg *g, greg *r, int mode) { CHK(g, K_G); CHK(r, K_REG); clip_with(g, reg_clone(r), mode); return Ok; }
W64(gdiplus, GdipSetClipGraphics, int, gg *g, gg *s, int mode) { CHK(g, K_G); CHK(s, K_G); reg_combine(g->clip, reg_clone(s->clip), mode); return Ok; }
/* a GDI region is in device pixels already */
static greg *reg_hrgn(gobj *h) { if (!h) return reg_new(1); greg *r = reg_new(2); r->p = path_new(0); for (int i = 0; i < h->nr; i++) { int32_t *q = h->rr + 4 * i; path_rect(r->p, q[0], q[1], q[2] - q[0], q[3] - q[1]); } if (!h->nr) r->t = 0; return r; }
W64(gdiplus, GdipSetClipHrgn, int, gg *g, gobj *h, int mode) { CHK(g, K_G); reg_combine(g->clip, reg_hrgn(h), mode); return Ok; }
W64(gdiplus, GdipResetClip, int, gg *g) { CHK(g, K_G); reg_free(g->clip); g->clip = reg_new(1); return Ok; }
W64(gdiplus, GdipTranslateClip, int, gg *g, float x, float y) { CHK(g, K_G); CGAffineTransform m = devxf(g); CGSize d = CGSizeApplyAffineTransform(CGSizeMake(x, y), m); reg_xf(g->clip, CGAffineTransformMakeTranslation(d.width, d.height)); return Ok; }
W64(gdiplus, GdipTranslateClipI, int, gg *g, int x, int y) { return w_gdiplus_GdipTranslateClip(g, x, y); }
W64(gdiplus, GdipGetClip, int, gg *g, greg *r) { CHK(g, K_G); CHK(r, K_REG); greg *c = reg_clone(g->clip); reg_xf(c, CGAffineTransformInvert(devxf(g))); reg_set(r, c); return Ok; }
static CGRect world_rect(gg *g, CGRect dev) { if (CGRectIsNull(dev)) return CGRectZero; if (CGRectEqualToRect(dev, INF)) return dev; return CGRectApplyAffineTransform(dev, CGAffineTransformInvert(devxf(g))); }
W64(gdiplus, GdipGetClipBounds, int, gg *g, RF *o) { CHK(g, K_G); OUT(o); CGRect b = world_rect(g, reg_bounds(g->clip)); o->x = b.origin.x; o->y = b.origin.y; o->w = b.size.width; o->h = b.size.height; return Ok; }
W64(gdiplus, GdipGetClipBoundsI, int, gg *g, RI *o) { RF f; int r = w_gdiplus_GdipGetClipBounds(g, &f); if (r) return r; OUT(o); o->x = (int)floorf(f.x); o->y = (int)floorf(f.y); o->w = (int)ceilf(f.w); o->h = (int)ceilf(f.h); return Ok; }
W64(gdiplus, GdipGetVisibleClipBounds, int, gg *g, RF *o) { CHK(g, K_G); OUT(o); int W, H; target_size(g, &W, &H); CGRect b = CGRectIntersection(reg_bounds(g->clip), CGRectMake(0, 0, W, H));
    b = world_rect(g, b); o->x = b.origin.x; o->y = b.origin.y; o->w = b.size.width; o->h = b.size.height; return Ok; }
W64(gdiplus, GdipGetVisibleClipBoundsI, int, gg *g, RI *o) { RF f; int r = w_gdiplus_GdipGetVisibleClipBounds(g, &f); if (r) return r; OUT(o); o->x = (int)floorf(f.x); o->y = (int)floorf(f.y); o->w = (int)ceilf(f.w); o->h = (int)ceilf(f.h); return Ok; }
W64(gdiplus, GdipIsClipEmpty, int, gg *g, int *o) { CHK(g, K_G); OUT(o); *o = CGRectIsNull(reg_bounds(g->clip)); return Ok; }
W64(gdiplus, GdipIsVisibleClipEmpty, int, gg *g, int *o) { RF f; int r = w_gdiplus_GdipGetVisibleClipBounds(g, &f); if (r) return r; OUT(o); *o = f.w <= 0 || f.h <= 0; return Ok; }
W64(gdiplus, GdipIsVisiblePoint, int, gg *g, float x, float y, int *o) { CHK(g, K_G); OUT(o); CGPoint p = CGPointApplyAffineTransform(CGPointMake(x, y), devxf(g)); int W, H; target_size(g, &W, &H);
    *o = p.x >= 0 && p.y >= 0 && p.x < W && p.y < H && reg_hit(g->clip, p.x, p.y); return Ok; }
W64(gdiplus, GdipIsVisiblePointI, int, gg *g, int x, int y, int *o) { return w_gdiplus_GdipIsVisiblePoint(g, x, y, o); }
W64(gdiplus, GdipIsVisibleRect, int, gg *g, float x, float y, float w, float h, int *o) { CHK(g, K_G); OUT(o); RF v; w_gdiplus_GdipGetVisibleClipBounds(g, &v);
    *o = CGRectIntersectsRect(CGRectMake(x, y, w, h), CGRectMake(v.x, v.y, v.w, v.h)); return Ok; }
W64(gdiplus, GdipIsVisibleRectI, int, gg *g, int x, int y, int w, int h, int *o) { return w_gdiplus_GdipIsVisibleRect(g, x, y, w, h, o); }

/* ---------------------------------------------------------------- drawing */
W64(gdiplus, GdipGraphicsClear, int, gg *g, uint32_t c) { CHK(g, K_G); int W, H; target_size(g, &W, &H); int comp = g->comp; g->comp = 1;
    CGAffineTransform inv = CGAffineTransformInvert(devxf(g));
    render(g, CGRectMake(0, 0, W, H), 0, ^(CGContextRef x) { fillc(x, c); CGContextFillRect(x, CGRectApplyAffineTransform(CGRectMake(-1, -1, W + 2, H + 2), inv)); }); g->comp = comp; return Ok; }
W64(gdiplus, GdipDrawLine, int, gg *g, gpen *p, float x1, float y1, float x2, float y2) { gpath *q = path_new(0); path_line(q, x1, y1, x2, y2); int r = draw_gpath(g, p, q); path_free(q); return r; }
W64(gdiplus, GdipDrawLineI, int, gg *g, gpen *p, int x1, int y1, int x2, int y2) { return w_gdiplus_GdipDrawLine(g, p, x1, y1, x2, y2); }
W64(gdiplus, GdipDrawLines, int, gg *g, gpen *p, const PF *pt, int n) { if (!pt || n < 2) return InvalidParameter; gpath *q = path_new(0); path_poly(q, pt, n, 0); int r = draw_gpath(g, p, q); path_free(q); return r; }
W64(gdiplus, GdipDrawLinesI, int, gg *g, gpen *p, const PI *pt, int n) { if (!pt || n < 2) return InvalidParameter; PF *f = pts_i(pt, n); int r = w_gdiplus_GdipDrawLines(g, p, f, n); free(f); return r; }
W64(gdiplus, GdipDrawArc, int, gg *g, gpen *p, float x, float y, float w, float h, float a, float s) { gpath *q = path_new(0); path_arc(q, x, y, w, h, a, s, 0); int r = draw_gpath(g, p, q); path_free(q); return r; }
W64(gdiplus, GdipDrawArcI, int, gg *g, gpen *p, int x, int y, int w, int h, float a, float s) { return w_gdiplus_GdipDrawArc(g, p, x, y, w, h, a, s); }
W64(gdiplus, GdipDrawBezier, int, gg *g, gpen *p, float x1, float y1, float x2, float y2, float x3, float y3, float x4, float y4) { PF q4[4] = {{x1, y1}, {x2, y2}, {x3, y3}, {x4, y4}}; gpath *q = path_new(0); path_beziers(q, q4, 4); int r = draw_gpath(g, p, q); path_free(q); return r; }
W64(gdiplus, GdipDrawBezierI, int, gg *g, gpen *p, int x1, int y1, int x2, int y2, int x3, int y3, int x4, int y4) { return w_gdiplus_GdipDrawBezier(g, p, x1, y1, x2, y2, x3, y3, x4, y4); }
W64(gdiplus, GdipDrawBeziers, int, gg *g, gpen *p, const PF *pt, int n) { if (!pt || n < 4) return InvalidParameter; gpath *q = path_new(0); path_beziers(q, pt, n); int r = draw_gpath(g, p, q); path_free(q); return r; }
W64(gdiplus, GdipDrawBeziersI, int, gg *g, gpen *p, const PI *pt, int n) { if (!pt) return InvalidParameter; PF *f = pts_i(pt, n); int r = w_gdiplus_GdipDrawBeziers(g, p, f, n); free(f); return r; }
W64(gdiplus, GdipDrawRectangle, int, gg *g, gpen *p, float x, float y, float w, float h) { gpath *q = path_new(0); path_rect(q, x, y, w, h); int r = draw_gpath(g, p, q); path_free(q); return r; }
W64(gdiplus, GdipDrawRectangleI, int, gg *g, gpen *p, int x, int y, int w, int h) { return w_gdiplus_GdipDrawRectangle(g, p, x, y, w, h); }
W64(gdiplus, GdipDrawRectangles, int, gg *g, gpen *p, const RF *rc, int n) { if (!rc || n <= 0) return InvalidParameter; gpath *q = path_new(0); for (int i = 0; i < n; i++) path_rect(q, rc[i].x, rc[i].y, rc[i].w, rc[i].h); int r = draw_gpath(g, p, q); path_free(q); return r; }
W64(gdiplus, GdipDrawRectanglesI, int, gg *g, gpen *p, const RI *rc, int n) { if (!rc || n <= 0) return InvalidParameter; gpath *q = path_new(0); for (int i = 0; i < n; i++) path_rect(q, rc[i].x, rc[i].y, rc[i].w, rc[i].h); int r = draw_gpath(g, p, q); path_free(q); return r; }
W64(gdiplus, GdipDrawEllipse, int, gg *g, gpen *p, float x, float y, float w, float h) { gpath *q = path_new(0); path_ellipse(q, x, y, w, h); int r = draw_gpath(g, p, q); path_free(q); return r; }
W64(gdiplus, GdipDrawEllipseI, int, gg *g, gpen *p, int x, int y, int w, int h) { return w_gdiplus_GdipDrawEllipse(g, p, x, y, w, h); }
W64(gdiplus, GdipDrawPie, int, gg *g, gpen *p, float x, float y, float w, float h, float a, float s) { gpath *q = path_new(0); path_pie(q, x, y, w, h, a, s); int r = draw_gpath(g, p, q); path_free(q); return r; }
W64(gdiplus, GdipDrawPieI, int, gg *g, gpen *p, int x, int y, int w, int h, float a, float s) { return w_gdiplus_GdipDrawPie(g, p, x, y, w, h, a, s); }
W64(gdiplus, GdipDrawPolygon, int, gg *g, gpen *p, const PF *pt, int n) { if (!pt || n < 2) return InvalidParameter; gpath *q = path_new(0); path_poly(q, pt, n, 1); int r = draw_gpath(g, p, q); path_free(q); return r; }
W64(gdiplus, GdipDrawPolygonI, int, gg *g, gpen *p, const PI *pt, int n) { if (!pt) return InvalidParameter; PF *f = pts_i(pt, n); int r = w_gdiplus_GdipDrawPolygon(g, p, f, n); free(f); return r; }
W64(gdiplus, GdipDrawPath, int, gg *g, gpen *p, gpath *q) { CHK(q, K_PATH); return draw_gpath(g, p, q); }
W64(gdiplus, GdipDrawCurve3, int, gg *g, gpen *p, const PF *pt, int n, int off, int segs, float t) { if (!pt || n < 2) return InvalidParameter; gpath *q = path_new(0); path_curve(q, pt, n, off, segs, t, 0); int r = draw_gpath(g, p, q); path_free(q); return r; }
W64(gdiplus, GdipDrawCurve2, int, gg *g, gpen *p, const PF *pt, int n, float t) { return w_gdiplus_GdipDrawCurve3(g, p, pt, n, 0, n - 1, t); }
W64(gdiplus, GdipDrawCurve, int, gg *g, gpen *p, const PF *pt, int n) { return w_gdiplus_GdipDrawCurve3(g, p, pt, n, 0, n - 1, .5f); }
W64(gdiplus, GdipDrawCurve3I, int, gg *g, gpen *p, const PI *pt, int n, int off, int segs, float t) { if (!pt) return InvalidParameter; PF *f = pts_i(pt, n); int r = w_gdiplus_GdipDrawCurve3(g, p, f, n, off, segs, t); free(f); return r; }
W64(gdiplus, GdipDrawCurve2I, int, gg *g, gpen *p, const PI *pt, int n, float t) { return w_gdiplus_GdipDrawCurve3I(g, p, pt, n, 0, n - 1, t); }
W64(gdiplus, GdipDrawCurveI, int, gg *g, gpen *p, const PI *pt, int n) { return w_gdiplus_GdipDrawCurve3I(g, p, pt, n, 0, n - 1, .5f); }
W64(gdiplus, GdipDrawClosedCurve2, int, gg *g, gpen *p, const PF *pt, int n, float t) { if (!pt || n < 2) return InvalidParameter; gpath *q = path_new(0); path_curve(q, pt, n, 0, 0, t, 1); int r = draw_gpath(g, p, q); path_free(q); return r; }
W64(gdiplus, GdipDrawClosedCurve, int, gg *g, gpen *p, const PF *pt, int n) { return w_gdiplus_GdipDrawClosedCurve2(g, p, pt, n, .5f); }
W64(gdiplus, GdipDrawClosedCurve2I, int, gg *g, gpen *p, const PI *pt, int n, float t) { if (!pt) return InvalidParameter; PF *f = pts_i(pt, n); int r = w_gdiplus_GdipDrawClosedCurve2(g, p, f, n, t); free(f); return r; }
W64(gdiplus, GdipDrawClosedCurveI, int, gg *g, gpen *p, const PI *pt, int n) { return w_gdiplus_GdipDrawClosedCurve2I(g, p, pt, n, .5f); }
W64(gdiplus, GdipFillRectangle, int, gg *g, gbr *b, float x, float y, float w, float h) { gpath *q = path_new(0); path_rect(q, x, y, w, h); int r = fill_gpath(g, b, q); path_free(q); return r; }
W64(gdiplus, GdipFillRectangleI, int, gg *g, gbr *b, int x, int y, int w, int h) { return w_gdiplus_GdipFillRectangle(g, b, x, y, w, h); }
W64(gdiplus, GdipFillRectangles, int, gg *g, gbr *b, const RF *rc, int n) { if (!rc || n <= 0) return InvalidParameter; gpath *q = path_new(1); for (int i = 0; i < n; i++) path_rect(q, rc[i].x, rc[i].y, rc[i].w, rc[i].h); int r = fill_gpath(g, b, q); path_free(q); return r; }
W64(gdiplus, GdipFillRectanglesI, int, gg *g, gbr *b, const RI *rc, int n) { if (!rc || n <= 0) return InvalidParameter; gpath *q = path_new(1); for (int i = 0; i < n; i++) path_rect(q, rc[i].x, rc[i].y, rc[i].w, rc[i].h); int r = fill_gpath(g, b, q); path_free(q); return r; }
W64(gdiplus, GdipFillEllipse, int, gg *g, gbr *b, float x, float y, float w, float h) { gpath *q = path_new(0); path_ellipse(q, x, y, w, h); int r = fill_gpath(g, b, q); path_free(q); return r; }
W64(gdiplus, GdipFillEllipseI, int, gg *g, gbr *b, int x, int y, int w, int h) { return w_gdiplus_GdipFillEllipse(g, b, x, y, w, h); }
W64(gdiplus, GdipFillPie, int, gg *g, gbr *b, float x, float y, float w, float h, float a, float s) { gpath *q = path_new(0); path_pie(q, x, y, w, h, a, s); int r = fill_gpath(g, b, q); path_free(q); return r; }
W64(gdiplus, GdipFillPieI, int, gg *g, gbr *b, int x, int y, int w, int h, float a, float s) { return w_gdiplus_GdipFillPie(g, b, x, y, w, h, a, s); }
W64(gdiplus, GdipFillPolygon, int, gg *g, gbr *b, const PF *pt, int n, int fill) { if (!pt || n < 2) return InvalidParameter; gpath *q = path_new(fill); path_poly(q, pt, n, 1); int r = fill_gpath(g, b, q); path_free(q); return r; }
W64(gdiplus, GdipFillPolygonI, int, gg *g, gbr *b, const PI *pt, int n, int fill) { if (!pt) return InvalidParameter; PF *f = pts_i(pt, n); int r = w_gdiplus_GdipFillPolygon(g, b, f, n, fill); free(f); return r; }
W64(gdiplus, GdipFillPolygon2, int, gg *g, gbr *b, const PF *pt, int n) { return w_gdiplus_GdipFillPolygon(g, b, pt, n, 0); }
W64(gdiplus, GdipFillPolygon2I, int, gg *g, gbr *b, const PI *pt, int n) { return w_gdiplus_GdipFillPolygonI(g, b, pt, n, 0); }
W64(gdiplus, GdipFillPath, int, gg *g, gbr *b, gpath *q) { CHK(q, K_PATH); return fill_gpath(g, b, q); }
W64(gdiplus, GdipFillClosedCurve2, int, gg *g, gbr *b, const PF *pt, int n, float t, int fill) { if (!pt || n < 2) return InvalidParameter; gpath *q = path_new(fill); path_curve(q, pt, n, 0, 0, t, 1); int r = fill_gpath(g, b, q); path_free(q); return r; }
W64(gdiplus, GdipFillClosedCurve, int, gg *g, gbr *b, const PF *pt, int n) { return w_gdiplus_GdipFillClosedCurve2(g, b, pt, n, .5f, 0); }
W64(gdiplus, GdipFillClosedCurve2I, int, gg *g, gbr *b, const PI *pt, int n, float t, int fill) { if (!pt) return InvalidParameter; PF *f = pts_i(pt, n); int r = w_gdiplus_GdipFillClosedCurve2(g, b, f, n, t, fill); free(f); return r; }
W64(gdiplus, GdipFillClosedCurveI, int, gg *g, gbr *b, const PI *pt, int n) { return w_gdiplus_GdipFillClosedCurve2I(g, b, pt, n, .5f, 0); }
W64(gdiplus, GdipFillRegion, int, gg *g, gbr *b, greg *r) { CHK(g, K_G); CHK(b, K_BR); CHK(r, K_REG); greg *d = reg_clone(r); reg_xf(d, devxf(g)); CGRect box = reg_bounds(d);
    if (CGRectEqualToRect(box, INF)) { int W, H; target_size(g, &W, &H); box = CGRectMake(0, 0, W, H); }
    render(g, box, d, ^(CGContextRef c) { CGRect a = CGContextGetClipBoundingBox(c); CGMutablePathRef p = CGPathCreateMutable(); CGPathAddRect(p, 0, a); fill_path(c, b, p, 1); CGPathRelease(p); });
    reg_free(d); return Ok; }

/* ---------------------------------------------------------------- matrices */
W64(gdiplus, GdipCreateMatrix, int, gmat **o) { OUT(o); gmat *m = mk(sizeof *m, K_MAT); m->m = CGAffineTransformIdentity; *o = m; return Ok; }
W64(gdiplus, GdipCreateMatrix2, int, float a, float b, float c, float d, float x, float y, gmat **o) { OUT(o); gmat *m = mk(sizeof *m, K_MAT); m->m = CGAffineTransformMake(a, b, c, d, x, y); *o = m; return Ok; }
/* the matrix that maps the rectangle onto the parallelogram (upper-left, upper-right, lower-left) */
W64(gdiplus, GdipCreateMatrix3, int, const RF *r, const PF *p, gmat **o) { OUT(o); if (!r || !p || r->w == 0 || r->h == 0) return InvalidParameter;
    float a = (p[1].x - p[0].x) / r->w, b = (p[1].y - p[0].y) / r->w, c = (p[2].x - p[0].x) / r->h, d = (p[2].y - p[0].y) / r->h;
    return w_gdiplus_GdipCreateMatrix2(a, b, c, d, p[0].x - a * r->x - c * r->y, p[0].y - b * r->x - d * r->y, o); }
W64(gdiplus, GdipCreateMatrix3I, int, const RI *r, const PI *p, gmat **o) { if (!r || !p) return InvalidParameter; RF f = {r->x, r->y, r->w, r->h}; PF q[3]; for (int i = 0; i < 3; i++) { q[i].x = p[i].x; q[i].y = p[i].y; } return w_gdiplus_GdipCreateMatrix3(&f, q, o); }
W64(gdiplus, GdipCloneMatrix, int, gmat *m, gmat **o) { CHK(m, K_MAT); OUT(o); gmat *c = mk(sizeof *c, K_MAT); c->m = m->m; *o = c; return Ok; }
W64(gdiplus, GdipDeleteMatrix, int, gmat *m) { CHK(m, K_MAT); m->kind = 0; free(m); return Ok; }
W64(gdiplus, GdipSetMatrixElements, int, gmat *m, float a, float b, float c, float d, float x, float y) { CHK(m, K_MAT); m->m = CGAffineTransformMake(a, b, c, d, x, y); return Ok; }
W64(gdiplus, GdipGetMatrixElements, int, gmat *m, float *e) { CHK(m, K_MAT); OUT(e); e[0] = m->m.a; e[1] = m->m.b; e[2] = m->m.c; e[3] = m->m.d; e[4] = m->m.tx; e[5] = m->m.ty; return Ok; }
W64(gdiplus, GdipMultiplyMatrix, int, gmat *m, gmat *n, int order) { CHK(m, K_MAT); CHK(n, K_MAT); m->m = mul(m->m, n->m, order); return Ok; }
W64(gdiplus, GdipTranslateMatrix, int, gmat *m, float x, float y, int order) { CHK(m, K_MAT); m->m = mul(m->m, CGAffineTransformMakeTranslation(x, y), order); return Ok; }
W64(gdiplus, GdipScaleMatrix, int, gmat *m, float x, float y, int order) { CHK(m, K_MAT); m->m = mul(m->m, CGAffineTransformMakeScale(x, y), order); return Ok; }
W64(gdiplus, GdipRotateMatrix, int, gmat *m, float a, int order) { CHK(m, K_MAT); m->m = mul(m->m, CGAffineTransformMakeRotation(a * M_PI / 180), order); return Ok; }
W64(gdiplus, GdipShearMatrix, int, gmat *m, float x, float y, int order) { CHK(m, K_MAT); m->m = mul(m->m, CGAffineTransformMake(1, y, x, 1, 0, 0), order); return Ok; }
W64(gdiplus, GdipInvertMatrix, int, gmat *m) { CHK(m, K_MAT); double det = m->m.a * m->m.d - m->m.b * m->m.c; if (fabs(det) < 1e-12) return InvalidParameter; m->m = CGAffineTransformInvert(m->m); return Ok; }
W64(gdiplus, GdipTransformMatrixPoints, int, gmat *m, PF *p, int n) { CHK(m, K_MAT); if (!p) return InvalidParameter; for (int i = 0; i < n; i++) { CGPoint q = CGPointApplyAffineTransform(CGPointMake(p[i].x, p[i].y), m->m); p[i].x = q.x; p[i].y = q.y; } return Ok; }
W64(gdiplus, GdipTransformMatrixPointsI, int, gmat *m, PI *p, int n) { CHK(m, K_MAT); if (!p) return InvalidParameter; for (int i = 0; i < n; i++) { CGPoint q = CGPointApplyAffineTransform(CGPointMake(p[i].x, p[i].y), m->m); p[i].x = (int)lroundf(q.x); p[i].y = (int)lroundf(q.y); } return Ok; }
W64(gdiplus, GdipVectorTransformMatrixPoints, int, gmat *m, PF *p, int n) { CHK(m, K_MAT); if (!p) return InvalidParameter; for (int i = 0; i < n; i++) { CGSize q = CGSizeApplyAffineTransform(CGSizeMake(p[i].x, p[i].y), m->m); p[i].x = q.width; p[i].y = q.height; } return Ok; }
W64(gdiplus, GdipVectorTransformMatrixPointsI, int, gmat *m, PI *p, int n) { CHK(m, K_MAT); if (!p) return InvalidParameter; for (int i = 0; i < n; i++) { CGSize q = CGSizeApplyAffineTransform(CGSizeMake(p[i].x, p[i].y), m->m); p[i].x = (int)lroundf(q.width); p[i].y = (int)lroundf(q.height); } return Ok; }
W64(gdiplus, GdipIsMatrixInvertible, int, gmat *m, int *o) { CHK(m, K_MAT); OUT(o); *o = fabs(m->m.a * m->m.d - m->m.b * m->m.c) > 1e-12; return Ok; }
W64(gdiplus, GdipIsMatrixIdentity, int, gmat *m, int *o) { CHK(m, K_MAT); OUT(o); *o = CGAffineTransformIsIdentity(m->m); return Ok; }
W64(gdiplus, GdipIsMatrixEqual, int, gmat *m, gmat *n, int *o) { CHK(m, K_MAT); CHK(n, K_MAT); OUT(o); *o = CGAffineTransformEqualToTransform(m->m, n->m); return Ok; }

/* ---------------------------------------------------------------- paths, the API */
W64(gdiplus, GdipCreatePath, int, int fill, gpath **o) { OUT(o); *o = path_new(fill); return Ok; }
W64(gdiplus, GdipCreatePath2, int, const PF *pt, const uint8_t *ty, int n, int fill, gpath **o) { OUT(o); if (n < 0 || (n && (!pt || !ty))) return InvalidParameter; gpath *p = path_new(fill); for (int i = 0; i < n; i++) path_put(p, pt[i].x, pt[i].y, ty[i]); p->newfig = !n || (ty[n - 1] & 0x80); *o = p; return Ok; }
W64(gdiplus, GdipCreatePath2I, int, const PI *pt, const uint8_t *ty, int n, int fill, gpath **o) { if (n && !pt) return InvalidParameter; PF *f = pts_i(pt, n); int r = w_gdiplus_GdipCreatePath2(f, ty, n, fill, o); free(f); return r; }
W64(gdiplus, GdipClonePath, int, gpath *p, gpath **o) { CHK(p, K_PATH); OUT(o); *o = path_clone(p); return Ok; }
W64(gdiplus, GdipDeletePath, int, gpath *p) { CHK(p, K_PATH); path_free(p); return Ok; }
W64(gdiplus, GdipResetPath, int, gpath *p) { CHK(p, K_PATH); p->n = 0; p->newfig = 1; p->fill = 0; return Ok; }
W64(gdiplus, GdipGetPointCount, int, gpath *p, int *n) { CHK(p, K_PATH); OUT(n); *n = p->n; return Ok; }
W64(gdiplus, GdipGetPathTypes, int, gpath *p, uint8_t *t, int n) { CHK(p, K_PATH); if (!t || n < p->n) return InsufficientBuffer; memcpy(t, p->ty, p->n); return Ok; }
W64(gdiplus, GdipGetPathPoints, int, gpath *p, PF *o, int n) { CHK(p, K_PATH); if (!o || n < p->n) return InsufficientBuffer; memcpy(o, p->pt, sizeof *o * p->n); return Ok; }
W64(gdiplus, GdipGetPathPointsI, int, gpath *p, PI *o, int n) { CHK(p, K_PATH); if (!o || n < p->n) return InsufficientBuffer; for (int i = 0; i < p->n; i++) { o[i].x = (int)lroundf(p->pt[i].x); o[i].y = (int)lroundf(p->pt[i].y); } return Ok; }
W64(gdiplus, GdipGetPathFillMode, int, gpath *p, int *f) { CHK(p, K_PATH); OUT(f); *f = p->fill; return Ok; }
W64(gdiplus, GdipSetPathFillMode, int, gpath *p, int f) { CHK(p, K_PATH); p->fill = f; return Ok; }
typedef struct { int n; PF *pt; uint8_t *ty; } pathdata;
W64(gdiplus, GdipGetPathData, int, gpath *p, pathdata *d) { CHK(p, K_PATH); OUT(d); if (!d->pt || !d->ty || d->n < p->n) return InsufficientBuffer; memcpy(d->pt, p->pt, sizeof *d->pt * p->n); memcpy(d->ty, p->ty, p->n); d->n = p->n; return Ok; }
W64(gdiplus, GdipStartPathFigure, int, gpath *p) { CHK(p, K_PATH); p->newfig = 1; return Ok; }
W64(gdiplus, GdipClosePathFigure, int, gpath *p) { CHK(p, K_PATH); path_close(p); return Ok; }
W64(gdiplus, GdipClosePathFigures, int, gpath *p) { CHK(p, K_PATH); for (int i = 1; i < p->n; i++) if (!(p->ty[i] & 7)) p->ty[i - 1] |= 0x80; path_close(p); return Ok; }
W64(gdiplus, GdipSetPathMarker, int, gpath *p) { CHK(p, K_PATH); if (p->n) p->ty[p->n - 1] |= 0x20; return Ok; }
W64(gdiplus, GdipClearPathMarkers, int, gpath *p) { CHK(p, K_PATH); for (int i = 0; i < p->n; i++) p->ty[i] &= ~0x20; return Ok; }
W64(gdiplus, GdipReversePath, int, gpath *p) { CHK(p, K_PATH);
    /* each figure reversed: the segment that ended at point j (its type) ends at point j - 1 in the reversed figure */
    for (int s0 = 0; s0 < p->n;) { int e = s0 + 1; while (e < p->n && (p->ty[e] & 7)) e++; int closed = p->ty[e - 1] & 0x80;
        uint8_t *ty = malloc(e - s0); for (int j = s0 + 1; j < e; j++) ty[(s0 + e - 1 - (j - 1)) - s0] = p->ty[j] & 7; ty[0] = 0;
        for (int a = s0, b = e - 1; a < b; a++, b--) { PF t = p->pt[a]; p->pt[a] = p->pt[b]; p->pt[b] = t; }
        for (int i = s0; i < e; i++) p->ty[i] = ty[i - s0]; if (closed) p->ty[e - 1] |= 0x80; free(ty); s0 = e; }
    return Ok; }
W64(gdiplus, GdipGetPathLastPoint, int, gpath *p, PF *o) { CHK(p, K_PATH); OUT(o); if (!p->n) return InvalidParameter; *o = p->pt[p->n - 1]; return Ok; }
W64(gdiplus, GdipAddPathLine, int, gpath *p, float x1, float y1, float x2, float y2) { CHK(p, K_PATH); path_line(p, x1, y1, x2, y2); return Ok; }
W64(gdiplus, GdipAddPathLineI, int, gpath *p, int x1, int y1, int x2, int y2) { return w_gdiplus_GdipAddPathLine(p, x1, y1, x2, y2); }
W64(gdiplus, GdipAddPathLine2, int, gpath *p, const PF *pt, int n) { CHK(p, K_PATH); if (!pt || n < 1) return InvalidParameter; path_line(p, pt[0].x, pt[0].y, pt[0].x, pt[0].y); p->n--; for (int i = 1; i < n; i++) path_put(p, pt[i].x, pt[i].y, 1); if (n == 1) path_put(p, pt[0].x, pt[0].y, p->n ? 1 : 0); return Ok; }
W64(gdiplus, GdipAddPathLine2I, int, gpath *p, const PI *pt, int n) { if (!pt) return InvalidParameter; PF *f = pts_i(pt, n); int r = w_gdiplus_GdipAddPathLine2(p, f, n); free(f); return r; }
W64(gdiplus, GdipAddPathArc, int, gpath *p, float x, float y, float w, float h, float a, float s) { CHK(p, K_PATH); path_arc(p, x, y, w, h, a, s, 1); return Ok; }
W64(gdiplus, GdipAddPathArcI, int, gpath *p, int x, int y, int w, int h, float a, float s) { return w_gdiplus_GdipAddPathArc(p, x, y, w, h, a, s); }
W64(gdiplus, GdipAddPathBezier, int, gpath *p, float x1, float y1, float x2, float y2, float x3, float y3, float x4, float y4) { CHK(p, K_PATH); PF q[4] = {{x1, y1}, {x2, y2}, {x3, y3}, {x4, y4}}; path_beziers(p, q, 4); return Ok; }
W64(gdiplus, GdipAddPathBezierI, int, gpath *p, int x1, int y1, int x2, int y2, int x3, int y3, int x4, int y4) { return w_gdiplus_GdipAddPathBezier(p, x1, y1, x2, y2, x3, y3, x4, y4); }
W64(gdiplus, GdipAddPathBeziers, int, gpath *p, const PF *pt, int n) { CHK(p, K_PATH); if (!pt || n < 4) return InvalidParameter; path_beziers(p, pt, n); return Ok; }
W64(gdiplus, GdipAddPathBeziersI, int, gpath *p, const PI *pt, int n) { if (!pt) return InvalidParameter; PF *f = pts_i(pt, n); int r = w_gdiplus_GdipAddPathBeziers(p, f, n); free(f); return r; }
W64(gdiplus, GdipAddPathCurve3, int, gpath *p, const PF *pt, int n, int off, int segs, float t) { CHK(p, K_PATH); if (!pt || n < 2) return InvalidParameter; path_curve(p, pt, n, off, segs, t, 0); return Ok; }
W64(gdiplus, GdipAddPathCurve2, int, gpath *p, const PF *pt, int n, float t) { return w_gdiplus_GdipAddPathCurve3(p, pt, n, 0, n - 1, t); }
W64(gdiplus, GdipAddPathCurve, int, gpath *p, const PF *pt, int n) { return w_gdiplus_GdipAddPathCurve3(p, pt, n, 0, n - 1, .5f); }
W64(gdiplus, GdipAddPathCurve3I, int, gpath *p, const PI *pt, int n, int off, int segs, float t) { if (!pt) return InvalidParameter; PF *f = pts_i(pt, n); int r = w_gdiplus_GdipAddPathCurve3(p, f, n, off, segs, t); free(f); return r; }
W64(gdiplus, GdipAddPathCurve2I, int, gpath *p, const PI *pt, int n, float t) { return w_gdiplus_GdipAddPathCurve3I(p, pt, n, 0, n - 1, t); }
W64(gdiplus, GdipAddPathCurveI, int, gpath *p, const PI *pt, int n) { return w_gdiplus_GdipAddPathCurve3I(p, pt, n, 0, n - 1, .5f); }
W64(gdiplus, GdipAddPathClosedCurve2, int, gpath *p, const PF *pt, int n, float t) { CHK(p, K_PATH); if (!pt || n < 2) return InvalidParameter; p->newfig = 1; path_curve(p, pt, n, 0, 0, t, 1); return Ok; }
W64(gdiplus, GdipAddPathClosedCurve, int, gpath *p, const PF *pt, int n) { return w_gdiplus_GdipAddPathClosedCurve2(p, pt, n, .5f); }
W64(gdiplus, GdipAddPathClosedCurve2I, int, gpath *p, const PI *pt, int n, float t) { if (!pt) return InvalidParameter; PF *f = pts_i(pt, n); int r = w_gdiplus_GdipAddPathClosedCurve2(p, f, n, t); free(f); return r; }
W64(gdiplus, GdipAddPathClosedCurveI, int, gpath *p, const PI *pt, int n) { return w_gdiplus_GdipAddPathClosedCurve2I(p, pt, n, .5f); }
W64(gdiplus, GdipAddPathRectangle, int, gpath *p, float x, float y, float w, float h) { CHK(p, K_PATH); path_rect(p, x, y, w, h); return Ok; }
W64(gdiplus, GdipAddPathRectangleI, int, gpath *p, int x, int y, int w, int h) { return w_gdiplus_GdipAddPathRectangle(p, x, y, w, h); }
W64(gdiplus, GdipAddPathRectangles, int, gpath *p, const RF *r, int n) { CHK(p, K_PATH); if (!r) return InvalidParameter; for (int i = 0; i < n; i++) path_rect(p, r[i].x, r[i].y, r[i].w, r[i].h); return Ok; }
W64(gdiplus, GdipAddPathRectanglesI, int, gpath *p, const RI *r, int n) { CHK(p, K_PATH); if (!r) return InvalidParameter; for (int i = 0; i < n; i++) path_rect(p, r[i].x, r[i].y, r[i].w, r[i].h); return Ok; }
W64(gdiplus, GdipAddPathEllipse, int, gpath *p, float x, float y, float w, float h) { CHK(p, K_PATH); path_ellipse(p, x, y, w, h); return Ok; }
W64(gdiplus, GdipAddPathEllipseI, int, gpath *p, int x, int y, int w, int h) { return w_gdiplus_GdipAddPathEllipse(p, x, y, w, h); }
W64(gdiplus, GdipAddPathPie, int, gpath *p, float x, float y, float w, float h, float a, float s) { CHK(p, K_PATH); path_pie(p, x, y, w, h, a, s); return Ok; }
W64(gdiplus, GdipAddPathPieI, int, gpath *p, int x, int y, int w, int h, float a, float s) { return w_gdiplus_GdipAddPathPie(p, x, y, w, h, a, s); }
W64(gdiplus, GdipAddPathPolygon, int, gpath *p, const PF *pt, int n) { CHK(p, K_PATH); if (!pt || n < 3) return InvalidParameter; path_poly(p, pt, n, 1); return Ok; }
W64(gdiplus, GdipAddPathPolygonI, int, gpath *p, const PI *pt, int n) { if (!pt) return InvalidParameter; PF *f = pts_i(pt, n); int r = w_gdiplus_GdipAddPathPolygon(p, f, n); free(f); return r; }
W64(gdiplus, GdipAddPathPath, int, gpath *p, gpath *q, int connect) { CHK(p, K_PATH); CHK(q, K_PATH); for (int i = 0; i < q->n; i++) { int t = q->ty[i]; if (i == 0 && connect && p->n && !p->newfig) t = (t & ~7) | 1; path_put(p, q->pt[i].x, q->pt[i].y, t); } p->newfig = q->newfig; return Ok; }
W64(gdiplus, GdipTransformPath, int, gpath *p, gmat *m) { CHK(p, K_PATH); if (m) { CHK(m, K_MAT); path_xf(p, m->m); } return Ok; }
W64(gdiplus, GdipFlattenPath, int, gpath *p, gmat *m, float tol) { CHK(p, K_PATH); if (m && m->kind == K_MAT) path_xf(p, m->m); gpath *f = path_new(p->fill); flatten_into(f, p, tol); free(p->pt); free(p->ty); p->pt = f->pt; p->ty = f->ty; p->n = f->n; p->cap = f->cap; free(f); return Ok; }
W64(gdiplus, GdipWidenPath, int, gpath *p, gpen *pen, gmat *m, float tol) { CHK(p, K_PATH); CHK(pen, K_PEN); (void)tol; CGAffineTransform x = m && m->kind == K_MAT ? m->m : CGAffineTransformIdentity;
    CGPathRef c = cgpath(p, &x); CGPathRef w = CGPathCreateCopyByStrokingPath(c, 0, pen->w > 0 ? pen->w : 1, kCGLineCapButt, pen->join == 2 ? kCGLineJoinRound : pen->join == 1 ? kCGLineJoinBevel : kCGLineJoinMiter, pen->miter > 0 ? pen->miter : 10);
    p->n = 0; p->newfig = 1; CGPathApply(w, p, cg_to_path); p->fill = 1; CGPathRelease(c); CGPathRelease(w); return Ok; }
W64(gdiplus, GdipWarpPath, int, gpath *p, gmat *m, const PF *pt, int n, float x, float y, float w, float h, int mode, float tol) { (void)p; (void)m; (void)pt; (void)n; (void)x; (void)y; (void)w; (void)h; (void)mode; (void)tol; return NotImplemented; }
W64(gdiplus, GdipGetPathWorldBounds, int, gpath *p, RF *o, gmat *m, gpen *pen) { CHK(p, K_PATH); OUT(o); CGAffineTransform x = m && m->kind == K_MAT ? m->m : CGAffineTransformIdentity; CGPathRef c = cgpath(p, &x); CGRect b = p->n ? CGPathGetPathBoundingBox(c) : CGRectZero; CGPathRelease(c);
    if (pen && pen->kind == K_PEN && p->n) b = CGRectInset(b, -pen->w / 2, -pen->w / 2); o->x = b.origin.x; o->y = b.origin.y; o->w = b.size.width; o->h = b.size.height; return Ok; }
W64(gdiplus, GdipGetPathWorldBoundsI, int, gpath *p, RI *o, gmat *m, gpen *pen) { RF f; int r = w_gdiplus_GdipGetPathWorldBounds(p, &f, m, pen); if (r) return r; OUT(o); o->x = (int)floorf(f.x); o->y = (int)floorf(f.y); o->w = (int)ceilf(f.w); o->h = (int)ceilf(f.h); return Ok; }
W64(gdiplus, GdipIsVisiblePathPoint, int, gpath *p, float x, float y, gg *g, int *o) { CHK(p, K_PATH); OUT(o); (void)g; CGPathRef c = cgpath(p, 0); *o = CGPathContainsPoint(c, 0, CGPointMake(x, y), p->fill == 0); CGPathRelease(c); return Ok; }
W64(gdiplus, GdipIsVisiblePathPointI, int, gpath *p, int x, int y, gg *g, int *o) { return w_gdiplus_GdipIsVisiblePathPoint(p, x, y, g, o); }
W64(gdiplus, GdipIsOutlineVisiblePathPoint, int, gpath *p, float x, float y, gpen *pen, gg *g, int *o) { CHK(p, K_PATH); CHK(pen, K_PEN); OUT(o); (void)g; CGPathRef c = cgpath(p, 0);
    CGPathRef w = CGPathCreateCopyByStrokingPath(c, 0, pen->w > 1 ? pen->w : 1, kCGLineCapButt, kCGLineJoinMiter, 10); *o = CGPathContainsPoint(w, 0, CGPointMake(x, y), false); CGPathRelease(c); CGPathRelease(w); return Ok; }
W64(gdiplus, GdipIsOutlineVisiblePathPointI, int, gpath *p, int x, int y, gpen *pen, gg *g, int *o) { return w_gdiplus_GdipIsOutlineVisiblePathPoint(p, x, y, pen, g, o); }

/* ---------------------------------------------------------------- regions, the API */
W64(gdiplus, GdipCreateRegion, int, greg **o) { OUT(o); *o = reg_new(1); return Ok; }
W64(gdiplus, GdipCreateRegionRect, int, const RF *r, greg **o) { OUT(o); if (!r) return InvalidParameter; *o = reg_rect(r->x, r->y, r->w, r->h); return Ok; }
W64(gdiplus, GdipCreateRegionRectI, int, const RI *r, greg **o) { OUT(o); if (!r) return InvalidParameter; *o = reg_rect(r->x, r->y, r->w, r->h); return Ok; }
W64(gdiplus, GdipCreateRegionPath, int, gpath *p, greg **o) { CHK(p, K_PATH); OUT(o); *o = reg_path(p); return Ok; }
W64(gdiplus, GdipCreateRegionHrgn, int, gobj *h, greg **o) { OUT(o); if (!h) return InvalidParameter; *o = reg_hrgn(h); return Ok; }
W64(gdiplus, GdipCreateRegionRgnData, int, const uint8_t *d, int n, greg **o) { (void)d; (void)n; if (o) *o = 0; return NotImplemented; }
W64(gdiplus, GdipCloneRegion, int, greg *r, greg **o) { CHK(r, K_REG); OUT(o); *o = reg_clone(r); return Ok; }
W64(gdiplus, GdipDeleteRegion, int, greg *r) { CHK(r, K_REG); reg_free(r); return Ok; }
W64(gdiplus, GdipSetInfinite, int, greg *r) { CHK(r, K_REG); reg_set(r, reg_new(1)); return Ok; }
W64(gdiplus, GdipSetEmpty, int, greg *r) { CHK(r, K_REG); reg_set(r, reg_new(0)); return Ok; }
W64(gdiplus, GdipCombineRegionRect, int, greg *r, const RF *q, int mode) { CHK(r, K_REG); if (!q) return InvalidParameter; reg_combine(r, reg_rect(q->x, q->y, q->w, q->h), mode); return Ok; }
W64(gdiplus, GdipCombineRegionRectI, int, greg *r, const RI *q, int mode) { CHK(r, K_REG); if (!q) return InvalidParameter; reg_combine(r, reg_rect(q->x, q->y, q->w, q->h), mode); return Ok; }
W64(gdiplus, GdipCombineRegionPath, int, greg *r, gpath *p, int mode) { CHK(r, K_REG); CHK(p, K_PATH); reg_combine(r, reg_path(p), mode); return Ok; }
W64(gdiplus, GdipCombineRegionRegion, int, greg *r, greg *s, int mode) { CHK(r, K_REG); CHK(s, K_REG); reg_combine(r, reg_clone(s), mode); return Ok; }
W64(gdiplus, GdipTranslateRegion, int, greg *r, float x, float y) { CHK(r, K_REG); reg_xf(r, CGAffineTransformMakeTranslation(x, y)); return Ok; }
W64(gdiplus, GdipTranslateRegionI, int, greg *r, int x, int y) { return w_gdiplus_GdipTranslateRegion(r, x, y); }
W64(gdiplus, GdipTransformRegion, int, greg *r, gmat *m) { CHK(r, K_REG); CHK(m, K_MAT); reg_xf(r, m->m); return Ok; }
W64(gdiplus, GdipGetRegionBounds, int, greg *r, gg *g, RF *o) { CHK(r, K_REG); OUT(o); (void)g; CGRect b = reg_bounds(r); if (CGRectIsNull(b)) b = CGRectZero; o->x = b.origin.x; o->y = b.origin.y; o->w = b.size.width; o->h = b.size.height; return Ok; }
W64(gdiplus, GdipGetRegionBoundsI, int, greg *r, gg *g, RI *o) { RF f; int e = w_gdiplus_GdipGetRegionBounds(r, g, &f); if (e) return e; OUT(o); o->x = (int)floorf(f.x); o->y = (int)floorf(f.y); o->w = (int)ceilf(f.w); o->h = (int)ceilf(f.h); return Ok; }
W64(gdiplus, GdipGetRegionHRgn, int, greg *r, gg *g, gobj **o) { CHK(r, K_REG); OUT(o); (void)g; if (r->t == 1) { *o = 0; return Ok; } int n; int32_t *s = reg_scans(r, &n); *o = w64_rg(n, s ? s : (int32_t[4]){0}); free(s); return Ok; }
W64(gdiplus, GdipIsEmptyRegion, int, greg *r, gg *g, int *o) { CHK(r, K_REG); OUT(o); (void)g; *o = CGRectIsNull(reg_bounds(r)); return Ok; }
W64(gdiplus, GdipIsInfiniteRegion, int, greg *r, gg *g, int *o) { CHK(r, K_REG); OUT(o); (void)g; *o = r->t == 1; return Ok; }
W64(gdiplus, GdipIsEqualRegion, int, greg *r, greg *s, gg *g, int *o) { CHK(r, K_REG); CHK(s, K_REG); OUT(o); (void)g;
    int na, nb; int32_t *a = reg_scans(r, &na), *b = reg_scans(s, &nb); *o = na == nb && (!na || !memcmp(a, b, 16 * (size_t)na)); free(a); free(b); return Ok; }
W64(gdiplus, GdipIsVisibleRegionPoint, int, greg *r, float x, float y, gg *g, int *o) { CHK(r, K_REG); OUT(o); (void)g; *o = reg_hit(r, x, y); return Ok; }
W64(gdiplus, GdipIsVisibleRegionPointI, int, greg *r, int x, int y, gg *g, int *o) { return w_gdiplus_GdipIsVisibleRegionPoint(r, x, y, g, o); }
W64(gdiplus, GdipIsVisibleRegionRect, int, greg *r, float x, float y, float w, float h, gg *g, int *o) { CHK(r, K_REG); OUT(o); (void)g;
    greg *t = reg_clone(r); reg_combine(t, reg_rect(x, y, w, h), 1); *o = !CGRectIsNull(reg_bounds(t)); reg_free(t); return Ok; }
W64(gdiplus, GdipIsVisibleRegionRectI, int, greg *r, int x, int y, int w, int h, gg *g, int *o) { return w_gdiplus_GdipIsVisibleRegionRect(r, x, y, w, h, g, o); }
W64(gdiplus, GdipGetRegionScansCount, int, greg *r, uint32_t *n, gmat *m) { CHK(r, K_REG); OUT(n); greg *t = reg_clone(r); if (m && m->kind == K_MAT) reg_xf(t, m->m); int k; free(reg_scans(t, &k)); reg_free(t); *n = k; return Ok; }
W64(gdiplus, GdipGetRegionScans, int, greg *r, RF *o, int *n, gmat *m) { CHK(r, K_REG); OUT(n); greg *t = reg_clone(r); if (m && m->kind == K_MAT) reg_xf(t, m->m); int k; int32_t *s = reg_scans(t, &k); reg_free(t);
    if (o) for (int i = 0; i < k; i++) { o[i].x = s[4*i]; o[i].y = s[4*i+1]; o[i].w = s[4*i+2] - s[4*i]; o[i].h = s[4*i+3] - s[4*i+1]; } *n = k; free(s); return Ok; }
W64(gdiplus, GdipGetRegionScansI, int, greg *r, RI *o, int *n, gmat *m) { CHK(r, K_REG); OUT(n); greg *t = reg_clone(r); if (m && m->kind == K_MAT) reg_xf(t, m->m); int k; int32_t *s = reg_scans(t, &k); reg_free(t);
    if (o) for (int i = 0; i < k; i++) { o[i].x = s[4*i]; o[i].y = s[4*i+1]; o[i].w = s[4*i+2] - s[4*i]; o[i].h = s[4*i+3] - s[4*i+1]; } *n = k; free(s); return Ok; }
W64(gdiplus, GdipGetRegionDataSize, int, greg *r, uint32_t *n) { (void)r; if (n) *n = 0; return NotImplemented; }
W64(gdiplus, GdipGetRegionData, int, greg *r, uint8_t *d, uint32_t n, uint32_t *got) { (void)r; (void)d; (void)n; if (got) *got = 0; return NotImplemented; }

/* ---------------------------------------------------------------- brushes, the API */
W64(gdiplus, GdipCreateSolidFill, int, uint32_t c, gbr **o) { OUT(o); gbr *b = mk(sizeof *b, K_BR); b->type = 0; b->c[0] = c; b->xf = CGAffineTransformIdentity; *o = b; return Ok; }
W64(gdiplus, GdipSetSolidFillColor, int, gbr *b, uint32_t c) { CHK(b, K_BR); b->c[0] = c; return Ok; }
W64(gdiplus, GdipGetSolidFillColor, int, gbr *b, uint32_t *c) { CHK(b, K_BR); OUT(c); *c = b->c[0]; return Ok; }
W64(gdiplus, GdipCloneBrush, int, gbr *b, gbr **o) { CHK(b, K_BR); OUT(o); *o = br_clone(b); return Ok; }
W64(gdiplus, GdipDeleteBrush, int, gbr *b) { CHK(b, K_BR); br_free(b); return Ok; }
W64(gdiplus, GdipGetBrushType, int, gbr *b, int *t) { CHK(b, K_BR); OUT(t); *t = b->type; return Ok; }
W64(gdiplus, GdipCreateHatchBrush, int, int style, uint32_t fore, uint32_t back, gbr **o) { OUT(o); if (style < 0 || style > 52) return InvalidParameter; gbr *b = mk(sizeof *b, K_BR); b->type = 1; b->hatch = style; b->c[0] = fore; b->c[1] = back; b->xf = CGAffineTransformIdentity; *o = b; return Ok; }
W64(gdiplus, GdipGetHatchStyle, int, gbr *b, int *s) { CHK(b, K_BR); OUT(s); *s = b->hatch; return Ok; }
W64(gdiplus, GdipGetHatchForegroundColor, int, gbr *b, uint32_t *c) { CHK(b, K_BR); OUT(c); *c = b->c[0]; return Ok; }
W64(gdiplus, GdipGetHatchBackgroundColor, int, gbr *b, uint32_t *c) { CHK(b, K_BR); OUT(c); *c = b->c[1]; return Ok; }
static gimg *img_crop(gimg *m, float x, float y, float w, float h) { img_pull(m); int X = (int)x, Y = (int)y, W = (int)w, H = (int)h;
    if (W <= 0 || H <= 0) { X = Y = 0; W = m->w; H = m->h; } if (X < 0 || Y < 0 || X + W > m->w || Y + H > m->h) return 0;
    gimg *t = img_new(W, H, m->fmt & 0x10000 ? FA : m->fmt); if (!t) return 0; for (int r = 0; r < H; r++) memcpy(t->px + (size_t)r * W, m->px + (size_t)(Y + r) * m->w + X, (size_t)W * 4); return t; }
W64(gdiplus, GdipCreateTexture2, int, gimg *m, int wrap, float x, float y, float w, float h, gbr **o) { CHK(m, K_IMG); OUT(o); gimg *t = img_crop(m, x, y, w, h); if (!t) return InvalidParameter;
    gbr *b = mk(sizeof *b, K_BR); b->type = 2; b->tex = t; b->wrap = wrap; b->xf = CGAffineTransformIdentity; *o = b; return Ok; }
W64(gdiplus, GdipCreateTexture, int, gimg *m, int wrap, gbr **o) { return w_gdiplus_GdipCreateTexture2(m, wrap, 0, 0, 0, 0, o); }
W64(gdiplus, GdipCreateTexture2I, int, gimg *m, int wrap, int x, int y, int w, int h, gbr **o) { return w_gdiplus_GdipCreateTexture2(m, wrap, x, y, w, h, o); }
W64(gdiplus, GdipCreateTextureIA, int, gimg *m, gia *ia, float x, float y, float w, float h, gbr **o) { (void)ia; return w_gdiplus_GdipCreateTexture2(m, 0, x, y, w, h, o); }
W64(gdiplus, GdipCreateTextureIAI, int, gimg *m, gia *ia, int x, int y, int w, int h, gbr **o) { (void)ia; return w_gdiplus_GdipCreateTexture2(m, 0, x, y, w, h, o); }
W64(gdiplus, GdipGetTextureImage, int, gbr *b, gimg **o) { CHK(b, K_BR); OUT(o); if (b->type != 2 || !b->tex) return InvalidParameter; gimg *t = img_crop(b->tex, 0, 0, 0, 0); *o = t; return t ? Ok : OutOfMemory; }
#define BXF(name, T) \
    W64(gdiplus, GdipSet##name##Transform, int, gbr *b, gmat *m) { CHK(b, K_BR); CHK(m, K_MAT); b->xf = m->m; return Ok; } \
    W64(gdiplus, GdipGet##name##Transform, int, gbr *b, gmat *m) { CHK(b, K_BR); CHK(m, K_MAT); m->m = b->xf; return Ok; } \
    W64(gdiplus, GdipReset##name##Transform, int, gbr *b) { CHK(b, K_BR); b->xf = CGAffineTransformIdentity; return Ok; } \
    W64(gdiplus, GdipMultiply##name##Transform, int, gbr *b, gmat *m, int order) { CHK(b, K_BR); CHK(m, K_MAT); b->xf = mul(b->xf, m->m, order); return Ok; } \
    W64(gdiplus, GdipTranslate##name##Transform, int, gbr *b, float x, float y, int order) { CHK(b, K_BR); b->xf = mul(b->xf, CGAffineTransformMakeTranslation(x, y), order); return Ok; } \
    W64(gdiplus, GdipScale##name##Transform, int, gbr *b, float x, float y, int order) { CHK(b, K_BR); b->xf = mul(b->xf, CGAffineTransformMakeScale(x, y), order); return Ok; } \
    W64(gdiplus, GdipRotate##name##Transform, int, gbr *b, float a, int order) { CHK(b, K_BR); b->xf = mul(b->xf, CGAffineTransformMakeRotation(a * M_PI / 180), order); return Ok; }
BXF(Texture, 2) BXF(Line, 4) BXF(PathGradient, 3)
W64(gdiplus, GdipSetTextureWrapMode, int, gbr *b, int w) { CHK(b, K_BR); b->wrap = w; return Ok; }
W64(gdiplus, GdipGetTextureWrapMode, int, gbr *b, int *w) { CHK(b, K_BR); OUT(w); *w = b->wrap; return Ok; }
W64(gdiplus, GdipCreateLineBrush, int, const PF *p1, const PF *p2, uint32_t c1, uint32_t c2, int wrap, gbr **o) { OUT(o); if (!p1 || !p2) return InvalidParameter;
    gbr *b = mk(sizeof *b, K_BR); b->type = 4; b->p0 = *p1; b->p1 = *p2; b->c[0] = c1; b->c[1] = c2; b->wrap = wrap; b->xf = CGAffineTransformIdentity;
    b->rect.x = fminf(p1->x, p2->x); b->rect.y = fminf(p1->y, p2->y); b->rect.w = fabsf(p2->x - p1->x); b->rect.h = fabsf(p2->y - p1->y); *o = b; return Ok; }
W64(gdiplus, GdipCreateLineBrushI, int, const PI *p1, const PI *p2, uint32_t c1, uint32_t c2, int wrap, gbr **o) { if (!p1 || !p2) return InvalidParameter; PF a = {p1->x, p1->y}, b = {p2->x, p2->y}; return w_gdiplus_GdipCreateLineBrush(&a, &b, c1, c2, wrap, o); }
/* a rectangle with an angle: the gradient runs across the rectangle along that angle, end colours on its corners */
W64(gdiplus, GdipCreateLineBrushFromRectWithAngle, int, const RF *r, uint32_t c1, uint32_t c2, float ang, int scal, int wrap, gbr **o) { OUT(o); if (!r || r->w == 0 || r->h == 0) return InvalidParameter; (void)scal;
    float a = ang * (float)M_PI / 180, ca = cosf(a), sa = sinf(a), cx = r->x + r->w / 2, cy = r->y + r->h / 2, ext = fabsf(r->w / 2 * ca) + fabsf(r->h / 2 * sa);
    PF p1 = {cx - ca * ext, cy - sa * ext}, p2 = {cx + ca * ext, cy + sa * ext}; int e = w_gdiplus_GdipCreateLineBrush(&p1, &p2, c1, c2, wrap, o); if (!e) (*o)->rect = *r; return e; }
W64(gdiplus, GdipCreateLineBrushFromRectWithAngleI, int, const RI *r, uint32_t c1, uint32_t c2, float ang, int scal, int wrap, gbr **o) { if (!r) return InvalidParameter; RF f = {r->x, r->y, r->w, r->h}; return w_gdiplus_GdipCreateLineBrushFromRectWithAngle(&f, c1, c2, ang, scal, wrap, o); }
/* modes: 0 horizontal, 1 vertical, 2 forward diagonal (45), 3 backward diagonal (135) */
W64(gdiplus, GdipCreateLineBrushFromRect, int, const RF *r, uint32_t c1, uint32_t c2, int mode, int wrap, gbr **o) { static const float ang[4] = {0, 90, 45, 135}; return w_gdiplus_GdipCreateLineBrushFromRectWithAngle(r, c1, c2, ang[mode & 3], 1, wrap, o); }
W64(gdiplus, GdipCreateLineBrushFromRectI, int, const RI *r, uint32_t c1, uint32_t c2, int mode, int wrap, gbr **o) { if (!r) return InvalidParameter; RF f = {r->x, r->y, r->w, r->h}; return w_gdiplus_GdipCreateLineBrushFromRect(&f, c1, c2, mode, wrap, o); }
W64(gdiplus, GdipSetLineColors, int, gbr *b, uint32_t c1, uint32_t c2) { CHK(b, K_BR); b->c[0] = c1; b->c[1] = c2; return Ok; }
W64(gdiplus, GdipGetLineColors, int, gbr *b, uint32_t *c) { CHK(b, K_BR); OUT(c); c[0] = b->c[0]; c[1] = b->c[1]; return Ok; }
W64(gdiplus, GdipGetLineRect, int, gbr *b, RF *r) { CHK(b, K_BR); OUT(r); *r = b->rect; return Ok; }
W64(gdiplus, GdipGetLineRectI, int, gbr *b, RI *r) { CHK(b, K_BR); OUT(r); r->x = (int)b->rect.x; r->y = (int)b->rect.y; r->w = (int)b->rect.w; r->h = (int)b->rect.h; return Ok; }
W64(gdiplus, GdipSetLineGammaCorrection, int, gbr *b, int v) { CHK(b, K_BR); b->gamma = v; return Ok; }
W64(gdiplus, GdipGetLineGammaCorrection, int, gbr *b, int *v) { CHK(b, K_BR); OUT(v); *v = b->gamma; return Ok; }
W64(gdiplus, GdipSetLineWrapMode, int, gbr *b, int w) { CHK(b, K_BR); b->wrap = w; return Ok; }
W64(gdiplus, GdipGetLineWrapMode, int, gbr *b, int *w) { CHK(b, K_BR); OUT(w); *w = b->wrap; return Ok; }
static int set_blend(gbr *b, const float *f, const float *p, int n) { if (!f || !p || n < 1) return InvalidParameter; free(b->bf); free(b->bp); b->bf = malloc(4 * n); b->bp = malloc(4 * n); memcpy(b->bf, f, 4 * n); memcpy(b->bp, p, 4 * n); b->nb = n; b->np = 0; return Ok; }
W64(gdiplus, GdipSetLineBlend, int, gbr *b, const float *f, const float *p, int n) { CHK(b, K_BR); return set_blend(b, f, p, n); }
W64(gdiplus, GdipGetLineBlendCount, int, gbr *b, int *n) { CHK(b, K_BR); OUT(n); *n = b->nb ? b->nb : 1; return Ok; }
W64(gdiplus, GdipGetLineBlend, int, gbr *b, float *f, float *p, int n) { CHK(b, K_BR); if (!f || !p) return InvalidParameter; if (!b->nb) { if (n < 1) return InsufficientBuffer; f[0] = 1; p[0] = 0; return Ok; } if (n < b->nb) return InsufficientBuffer; memcpy(f, b->bf, 4 * b->nb); memcpy(p, b->bp, 4 * b->nb); return Ok; }
/* a bell-shaped (sigma) or triangular blend peaking at focus, as GDI+ builds them: 256 / 3 samples */
static void shape_blend(gbr *b, float focus, float scale, int sigma) { int n = sigma ? 65 : 3; float *f = malloc(4 * n), *p = malloc(4 * n);
    if (!sigma) { p[0] = 0; f[0] = 0; p[1] = focus; f[1] = scale; p[2] = 1; f[2] = 0; if (focus <= 0) { p[0] = 0; f[0] = scale; p[1] = .5f; f[1] = scale / 2; } if (focus >= 1) { p[1] = .5f; f[1] = scale / 2; f[2] = scale; } }
    else for (int i = 0; i < n; i++) { float x = (float)i / (n - 1), d = x < focus ? (focus > 0 ? (x - focus) / focus : 0) : (focus < 1 ? (x - focus) / (1 - focus) : 0); p[i] = x; f[i] = scale * expf(-d * d * 4.5f); }
    set_blend(b, f, p, n); free(f); free(p); }
W64(gdiplus, GdipSetLineSigmaBlend, int, gbr *b, float focus, float scale) { CHK(b, K_BR); shape_blend(b, focus, scale, 1); return Ok; }
W64(gdiplus, GdipSetLineLinearBlend, int, gbr *b, float focus, float scale) { CHK(b, K_BR); shape_blend(b, focus, scale, 0); return Ok; }
static int set_preset(gbr *b, const uint32_t *c, const float *p, int n) { if (!c || !p || n < 2) return InvalidParameter; free(b->pc); free(b->pp); b->pc = malloc(4 * n); b->pp = malloc(4 * n); memcpy(b->pc, c, 4 * n); memcpy(b->pp, p, 4 * n); b->np = n; b->nb = 0; return Ok; }
W64(gdiplus, GdipSetLinePresetBlend, int, gbr *b, const uint32_t *c, const float *p, int n) { CHK(b, K_BR); return set_preset(b, c, p, n); }
W64(gdiplus, GdipGetLinePresetBlendCount, int, gbr *b, int *n) { CHK(b, K_BR); OUT(n); *n = b->np; return Ok; }
W64(gdiplus, GdipGetLinePresetBlend, int, gbr *b, uint32_t *c, float *p, int n) { CHK(b, K_BR); if (!c || !p || n < b->np) return InvalidParameter; memcpy(c, b->pc, 4 * b->np); memcpy(p, b->pp, 4 * b->np); return Ok; }
/* path gradient: the colour runs from the centre to the outline */
W64(gdiplus, GdipCreatePathGradient, int, const PF *pt, int n, int wrap, gbr **o) { OUT(o); if (!pt || n < 2) return InvalidParameter; gbr *b = mk(sizeof *b, K_BR); b->type = 3; b->wrap = wrap; b->xf = CGAffineTransformIdentity;
    b->pg = path_new(0); path_poly(b->pg, pt, n, 1); float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f, cx = 0, cy = 0;
    for (int i = 0; i < n; i++) { x0 = fminf(x0, pt[i].x); y0 = fminf(y0, pt[i].y); x1 = fmaxf(x1, pt[i].x); y1 = fmaxf(y1, pt[i].y); cx += pt[i].x; cy += pt[i].y; }
    b->rect.x = x0; b->rect.y = y0; b->rect.w = x1 - x0; b->rect.h = y1 - y0; b->center.x = cx / n; b->center.y = cy / n; b->cc = 0xff000000u; b->sc = malloc(4); b->sc[0] = 0xffffffffu; b->nsc = 1; b->fx = b->fy = 0; *o = b; return Ok; }
W64(gdiplus, GdipCreatePathGradientI, int, const PI *pt, int n, int wrap, gbr **o) { if (!pt) return InvalidParameter; PF *f = pts_i(pt, n); int r = w_gdiplus_GdipCreatePathGradient(f, n, wrap, o); free(f); return r; }
W64(gdiplus, GdipCreatePathGradientFromPath, int, gpath *p, gbr **o) { CHK(p, K_PATH); OUT(o); if (p->n < 2) return OutOfMemory; gpath *f = path_new(p->fill); flatten_into(f, p, .25f);
    int r = w_gdiplus_GdipCreatePathGradient(f->pt, f->n, 0, o); path_free(f); if (!r) { path_free((*o)->pg); (*o)->pg = path_clone(p);
        CGPathRef c = cgpath(p, 0); CGRect bb = CGPathGetPathBoundingBox(c); CGPathRelease(c); (*o)->center.x = CGRectGetMidX(bb); (*o)->center.y = CGRectGetMidY(bb); } return r; }
W64(gdiplus, GdipGetPathGradientCenterColor, int, gbr *b, uint32_t *c) { CHK(b, K_BR); OUT(c); *c = b->cc; return Ok; }
W64(gdiplus, GdipSetPathGradientCenterColor, int, gbr *b, uint32_t c) { CHK(b, K_BR); b->cc = c; return Ok; }
W64(gdiplus, GdipGetPathGradientSurroundColorCount, int, gbr *b, int *n) { CHK(b, K_BR); OUT(n); *n = b->pg ? b->pg->n : 1; return Ok; }
W64(gdiplus, GdipGetPathGradientSurroundColorsWithCount, int, gbr *b, uint32_t *c, int *n) { CHK(b, K_BR); if (!c || !n) return InvalidParameter; int k = b->pg ? b->pg->n : 1; if (*n < k) return InvalidParameter; for (int i = 0; i < k; i++) c[i] = b->sc[i < b->nsc ? i : b->nsc - 1]; *n = b->nsc; return Ok; }
W64(gdiplus, GdipSetPathGradientSurroundColorsWithCount, int, gbr *b, const uint32_t *c, int *n) { CHK(b, K_BR); if (!c || !n || *n < 1) return InvalidParameter; free(b->sc); b->sc = malloc(4 * *n); memcpy(b->sc, c, 4 * *n); b->nsc = *n; return Ok; }
W64(gdiplus, GdipGetPathGradientCenterPoint, int, gbr *b, PF *p) { CHK(b, K_BR); OUT(p); *p = b->center; return Ok; }
W64(gdiplus, GdipGetPathGradientCenterPointI, int, gbr *b, PI *p) { CHK(b, K_BR); OUT(p); p->x = (int)lroundf(b->center.x); p->y = (int)lroundf(b->center.y); return Ok; }
W64(gdiplus, GdipSetPathGradientCenterPoint, int, gbr *b, const PF *p) { CHK(b, K_BR); OUT(p); b->center = *p; return Ok; }
W64(gdiplus, GdipSetPathGradientCenterPointI, int, gbr *b, const PI *p) { CHK(b, K_BR); OUT(p); b->center.x = p->x; b->center.y = p->y; return Ok; }
W64(gdiplus, GdipGetPathGradientRect, int, gbr *b, RF *r) { CHK(b, K_BR); OUT(r); *r = b->rect; return Ok; }
W64(gdiplus, GdipGetPathGradientRectI, int, gbr *b, RI *r) { CHK(b, K_BR); OUT(r); r->x = (int)b->rect.x; r->y = (int)b->rect.y; r->w = (int)b->rect.w; r->h = (int)b->rect.h; return Ok; }
W64(gdiplus, GdipGetPathGradientPointCount, int, gbr *b, int *n) { CHK(b, K_BR); OUT(n); *n = b->pg ? b->pg->n : 0; return Ok; }
W64(gdiplus, GdipGetPathGradientPath, int, gbr *b, gpath *p) { (void)b; (void)p; return NotImplemented; }
W64(gdiplus, GdipSetPathGradientPath, int, gbr *b, gpath *p) { (void)b; (void)p; return NotImplemented; }
W64(gdiplus, GdipSetPathGradientFocusScales, int, gbr *b, float x, float y) { CHK(b, K_BR); b->fx = x; b->fy = y; return Ok; }
W64(gdiplus, GdipGetPathGradientFocusScales, int, gbr *b, float *x, float *y) { CHK(b, K_BR); if (!x || !y) return InvalidParameter; *x = b->fx; *y = b->fy; return Ok; }
W64(gdiplus, GdipSetPathGradientBlend, int, gbr *b, const float *f, const float *p, int n) { CHK(b, K_BR); return set_blend(b, f, p, n); }
W64(gdiplus, GdipGetPathGradientBlendCount, int, gbr *b, int *n) { CHK(b, K_BR); OUT(n); *n = b->nb ? b->nb : 1; return Ok; }
W64(gdiplus, GdipGetPathGradientBlend, int, gbr *b, float *f, float *p, int n) { return w_gdiplus_GdipGetLineBlend(b, f, p, n); }
W64(gdiplus, GdipSetPathGradientPresetBlend, int, gbr *b, const uint32_t *c, const float *p, int n) { CHK(b, K_BR); return set_preset(b, c, p, n); }
W64(gdiplus, GdipGetPathGradientPresetBlendCount, int, gbr *b, int *n) { CHK(b, K_BR); OUT(n); *n = b->np; return Ok; }
W64(gdiplus, GdipGetPathGradientPresetBlend, int, gbr *b, uint32_t *c, float *p, int n) { return w_gdiplus_GdipGetLinePresetBlend(b, c, p, n); }
W64(gdiplus, GdipSetPathGradientSigmaBlend, int, gbr *b, float focus, float scale) { CHK(b, K_BR); shape_blend(b, focus, scale, 1); return Ok; }
W64(gdiplus, GdipSetPathGradientLinearBlend, int, gbr *b, float focus, float scale) { CHK(b, K_BR); shape_blend(b, focus, scale, 0); return Ok; }
W64(gdiplus, GdipSetPathGradientWrapMode, int, gbr *b, int w) { CHK(b, K_BR); b->wrap = w; return Ok; }
W64(gdiplus, GdipGetPathGradientWrapMode, int, gbr *b, int *w) { CHK(b, K_BR); OUT(w); *w = b->wrap; return Ok; }
W64(gdiplus, GdipSetPathGradientGammaCorrection, int, gbr *b, int v) { CHK(b, K_BR); b->gamma = v; return Ok; }
W64(gdiplus, GdipGetPathGradientGammaCorrection, int, gbr *b, int *v) { CHK(b, K_BR); OUT(v); *v = b->gamma; return Ok; }

/* ---------------------------------------------------------------- pens, the API */
static gpen *pen_new(float w, int unit) { gpen *p = mk(sizeof *p, K_PEN); p->w = w; p->unit = unit; p->miter = 10; p->xf = CGAffineTransformIdentity; return p; }
W64(gdiplus, GdipCreatePen1, int, uint32_t c, float w, int unit, gpen **o) { OUT(o); gpen *p = pen_new(w, unit); w_gdiplus_GdipCreateSolidFill(c, &p->br); *o = p; return Ok; }
W64(gdiplus, GdipCreatePen2, int, gbr *b, float w, int unit, gpen **o) { CHK(b, K_BR); OUT(o); gpen *p = pen_new(w, unit); p->br = br_clone(b); *o = p; return Ok; }
W64(gdiplus, GdipClonePen, int, gpen *p, gpen **o) { CHK(p, K_PEN); OUT(o); gpen *c = mk(sizeof *c, K_PEN); *c = *p; c->br = p->br ? br_clone(p->br) : 0;
    if (p->ndash) { c->dash = malloc(4 * p->ndash); memcpy(c->dash, p->dash, 4 * p->ndash); } if (p->ncomp) { c->comp = malloc(4 * p->ncomp); memcpy(c->comp, p->comp, 4 * p->ncomp); } *o = c; return Ok; }
W64(gdiplus, GdipDeletePen, int, gpen *p) { CHK(p, K_PEN); br_free(p->br); free(p->dash); free(p->comp); p->kind = 0; free(p); return Ok; }
W64(gdiplus, GdipSetPenWidth, int, gpen *p, float w) { CHK(p, K_PEN); p->w = w; return Ok; }
W64(gdiplus, GdipGetPenWidth, int, gpen *p, float *w) { CHK(p, K_PEN); OUT(w); *w = p->w; return Ok; }
W64(gdiplus, GdipSetPenUnit, int, gpen *p, int u) { CHK(p, K_PEN); p->unit = u; return Ok; }
W64(gdiplus, GdipGetPenUnit, int, gpen *p, int *u) { CHK(p, K_PEN); OUT(u); *u = p->unit; return Ok; }
W64(gdiplus, GdipSetPenColor, int, gpen *p, uint32_t c) { CHK(p, K_PEN); br_free(p->br); w_gdiplus_GdipCreateSolidFill(c, &p->br); return Ok; }
W64(gdiplus, GdipGetPenColor, int, gpen *p, uint32_t *c) { CHK(p, K_PEN); OUT(c); if (p->br && p->br->type) return InvalidParameter; *c = p->br ? p->br->c[0] : 0; return Ok; }
W64(gdiplus, GdipSetPenBrushFill, int, gpen *p, gbr *b) { CHK(p, K_PEN); CHK(b, K_BR); br_free(p->br); p->br = br_clone(b); return Ok; }
W64(gdiplus, GdipGetPenBrushFill, int, gpen *p, gbr **o) { CHK(p, K_PEN); OUT(o); *o = br_clone(p->br); return Ok; }
W64(gdiplus, GdipGetPenFillType, int, gpen *p, int *t) { CHK(p, K_PEN); OUT(t); *t = p->br ? p->br->type : 0; return Ok; }
W64(gdiplus, GdipSetPenLineCap197819, int, gpen *p, int s, int e, int d) { CHK(p, K_PEN); p->sc = s; p->ec = e; p->dc = d; return Ok; }
#define PINT(name, field) W64(gdiplus, GdipSetPen##name, int, gpen *p, int v) { CHK(p, K_PEN); p->field = v; return Ok; } \
    W64(gdiplus, GdipGetPen##name, int, gpen *p, int *v) { CHK(p, K_PEN); OUT(v); *v = p->field; return Ok; }
PINT(StartCap, sc) PINT(EndCap, ec) PINT(DashCap197819, dc) PINT(LineJoin, join) PINT(Mode, align)
W64(gdiplus, GdipSetPenMiterLimit, int, gpen *p, float v) { CHK(p, K_PEN); p->miter = v; return Ok; }
W64(gdiplus, GdipGetPenMiterLimit, int, gpen *p, float *v) { CHK(p, K_PEN); OUT(v); *v = p->miter; return Ok; }
W64(gdiplus, GdipSetPenDashStyle, int, gpen *p, int v) { CHK(p, K_PEN); p->dstyle = v; return Ok; }
W64(gdiplus, GdipGetPenDashStyle, int, gpen *p, int *v) { CHK(p, K_PEN); OUT(v); *v = p->dstyle; return Ok; }
W64(gdiplus, GdipSetPenDashOffset, int, gpen *p, float v) { CHK(p, K_PEN); p->doff = v; return Ok; }
W64(gdiplus, GdipGetPenDashOffset, int, gpen *p, float *v) { CHK(p, K_PEN); OUT(v); *v = p->doff; return Ok; }
static const float g_dashes[5][6] = {{0}, {3, 1}, {1, 1}, {3, 1, 1, 1}, {3, 1, 1, 1, 1, 1}}; static const int g_ndash[5] = {0, 2, 2, 4, 6};
W64(gdiplus, GdipGetPenDashCount, int, gpen *p, int *n) { CHK(p, K_PEN); OUT(n); *n = p->dstyle == 5 ? p->ndash : p->dstyle > 0 && p->dstyle < 5 ? g_ndash[p->dstyle] : 0; return Ok; }
W64(gdiplus, GdipSetPenDashArray, int, gpen *p, const float *d, int n) { CHK(p, K_PEN); if (!d || n < 1) return InvalidParameter; for (int i = 0; i < n; i++) if (d[i] <= 0) return InvalidParameter; free(p->dash); p->dash = malloc(4 * n); memcpy(p->dash, d, 4 * n); p->ndash = n; p->dstyle = 5; return Ok; }
W64(gdiplus, GdipGetPenDashArray, int, gpen *p, float *d, int n) { CHK(p, K_PEN); if (!d) return InvalidParameter; if (p->dstyle == 5) { if (n < p->ndash) return InvalidParameter; memcpy(d, p->dash, 4 * p->ndash); return Ok; }
    if (p->dstyle > 0 && p->dstyle < 5) { if (n < g_ndash[p->dstyle]) return InvalidParameter; memcpy(d, g_dashes[p->dstyle], 4 * g_ndash[p->dstyle]); return Ok; } return OutOfMemory; }
W64(gdiplus, GdipSetPenCompoundArray, int, gpen *p, const float *d, int n) { CHK(p, K_PEN); if (!d || n < 2) return InvalidParameter; free(p->comp); p->comp = malloc(4 * n); memcpy(p->comp, d, 4 * n); p->ncomp = n; return Ok; }
W64(gdiplus, GdipGetPenCompoundCount, int, gpen *p, int *n) { CHK(p, K_PEN); OUT(n); *n = p->ncomp; return Ok; }
W64(gdiplus, GdipGetPenCompoundArray, int, gpen *p, float *d, int n) { CHK(p, K_PEN); if (!d || n < p->ncomp) return InvalidParameter; memcpy(d, p->comp, 4 * p->ncomp); return Ok; }
W64(gdiplus, GdipSetPenCustomStartCap, int, gpen *p, void *c) { CHK(p, K_PEN); (void)c; return Ok; }   /* custom caps (arrows from a path) draw as flat ends */
W64(gdiplus, GdipSetPenCustomEndCap, int, gpen *p, void *c) { CHK(p, K_PEN); (void)c; return Ok; }
W64(gdiplus, GdipGetPenCustomStartCap, int, gpen *p, void **c) { (void)p; if (c) *c = 0; return NotImplemented; }
W64(gdiplus, GdipGetPenCustomEndCap, int, gpen *p, void **c) { (void)p; if (c) *c = 0; return NotImplemented; }
W64(gdiplus, GdipSetPenTransform, int, gpen *p, gmat *m) { CHK(p, K_PEN); CHK(m, K_MAT); p->xf = m->m; return Ok; }
W64(gdiplus, GdipGetPenTransform, int, gpen *p, gmat *m) { CHK(p, K_PEN); CHK(m, K_MAT); m->m = p->xf; return Ok; }
W64(gdiplus, GdipResetPenTransform, int, gpen *p) { CHK(p, K_PEN); p->xf = CGAffineTransformIdentity; return Ok; }
W64(gdiplus, GdipMultiplyPenTransform, int, gpen *p, gmat *m, int order) { CHK(p, K_PEN); CHK(m, K_MAT); p->xf = mul(p->xf, m->m, order); return Ok; }
W64(gdiplus, GdipTranslatePenTransform, int, gpen *p, float x, float y, int order) { CHK(p, K_PEN); p->xf = mul(p->xf, CGAffineTransformMakeTranslation(x, y), order); return Ok; }
W64(gdiplus, GdipScalePenTransform, int, gpen *p, float x, float y, int order) { CHK(p, K_PEN); p->xf = mul(p->xf, CGAffineTransformMakeScale(x, y), order); return Ok; }
W64(gdiplus, GdipRotatePenTransform, int, gpen *p, float a, int order) { CHK(p, K_PEN); p->xf = mul(p->xf, CGAffineTransformMakeRotation(a * M_PI / 180), order); return Ok; }

/* ---------------------------------------------------------------- images, the API */
W64(gdiplus, GdipCreateBitmapFromScan0, int, int w, int h, int stride, uint32_t fmt, uint8_t *bits, gimg **o) { OUT(o); if (!known_fmt(fmt)) return InvalidParameter;
    gimg *m = img_new(w, h, fmt); if (!m) return w <= 0 || h <= 0 ? InvalidParameter : OutOfMemory;
    if (bits) { m->user = bits; m->ustride = stride; img_pull(m); } else if (!(fmt & 0x40000) && fbpp(fmt) >= 16) for (size_t i = 0; i < (size_t)w * h; i++) m->px[i] = 0xff000000u;
    m->rawfmt = RAW_MEMBMP; m->flags = (fmt & 0x40000) ? 0x2 : 0; *o = m; return Ok; }
W64(gdiplus, GdipCreateBitmapFromGraphics, int, int w, int h, gg *g, gimg **o) { int r = w_gdiplus_GdipCreateBitmapFromScan0(w, h, 0, FPA, 0, o); if (!r && g && g->kind == K_G && g->img) { (*o)->dpx = g->img->dpx; (*o)->dpy = g->img->dpy; } return r; }
W64(gdiplus, GdipLoadImageFromStream, int, void *st, gimg **o) { OUT(o); CFDataRef d = read_stream(st); if (!d) return InvalidParameter; *o = img_decode(d); CFRelease(d); return *o ? Ok : OutOfMemory; }
W64(gdiplus, GdipLoadImageFromStreamICM, int, void *st, gimg **o) { return w_gdiplus_GdipLoadImageFromStream(st, o); }
W64(gdiplus, GdipCreateBitmapFromStream, int, void *st, gimg **o) { return w_gdiplus_GdipLoadImageFromStream(st, o); }
W64(gdiplus, GdipCreateBitmapFromStreamICM, int, void *st, gimg **o) { return w_gdiplus_GdipLoadImageFromStream(st, o); }
W64(gdiplus, GdipLoadImageFromFile, int, const uint16_t *f, gimg **o) { OUT(o); if (!f) return InvalidParameter; CFDataRef d = read_file(f); if (!d) return OutOfMemory; *o = img_decode(d); CFRelease(d); return *o ? Ok : OutOfMemory; }
W64(gdiplus, GdipLoadImageFromFileICM, int, const uint16_t *f, gimg **o) { return w_gdiplus_GdipLoadImageFromFile(f, o); }
W64(gdiplus, GdipCreateBitmapFromFile, int, const uint16_t *f, gimg **o) { return w_gdiplus_GdipLoadImageFromFile(f, o); }
W64(gdiplus, GdipCreateBitmapFromFileICM, int, const uint16_t *f, gimg **o) { return w_gdiplus_GdipLoadImageFromFile(f, o); }
W64(gdiplus, GdipCreateBitmapFromHBITMAP, int, gobj *hb, void *pal, gimg **o) { OUT(o); (void)pal; if (!hb || hb->w <= 0) return InvalidParameter; int h = hb->h < 0 ? -hb->h : hb->h;
    gimg *m = img_new(hb->w, h, F32); if (!m) return OutOfMemory; for (int y = 0; y < h; y++) for (int x = 0; x < hb->w; x++) m->px[(size_t)y * hb->w + x] = 0xff000000u | (w64_pixel(hb, x, y) & 0xffffff);
    m->rawfmt = RAW_MEMBMP; *o = m; return Ok; }
W64(gdiplus, GdipCreateBitmapFromHICON, int, gobj *ic, gimg **o) { OUT(o); if (!ic || ic->w <= 0) return InvalidParameter; int h = ic->h < 0 ? -ic->h : ic->h;
    gimg *m = img_new(ic->w, h, FA); if (!m) return OutOfMemory;
    for (int y = 0; y < h; y++) for (int x = 0; x < ic->w; x++) m->px[(size_t)y * ic->w + x] = ic->px ? pm(ic->px[(size_t)y * ic->w + x]) : 0xff000000u | (w64_pixel(ic, x, y) & 0xffffff);
    m->rawfmt = RAW_MEMBMP; *o = m; return Ok; }
W64(gdiplus, GdipCreateHBITMAPFromBitmap, int, gimg *m, gobj **o, uint32_t bg) { CHK(m, K_IMG); OUT(o); img_pull(m); gobj *b = w64_new_bitmap(m->w, m->h); if (!b || !b->bits) return OutOfMemory;
    for (int y = 0; y < m->h; y++) for (int x = 0; x < m->w; x++) { uint32_t v = m->px[(size_t)y * m->w + x], a = v >> 24;
        if (a < 255 && bg >> 24) { uint32_t ia = 255 - a; v = 0xff000000u | (((v >> 16 & 255) + (bg >> 16 & 255) * ia / 255) << 16) | (((v >> 8 & 255) + (bg >> 8 & 255) * ia / 255) << 8) | ((v & 255) + (bg & 255) * ia / 255); }
        memcpy(b->bits + (size_t)y * b->stride + 4 * x, &v, 4); }
    *o = b; return Ok; }
W64(gdiplus, GdipCreateHICONFromBitmap, int, gimg *m, gobj **o) { CHK(m, K_IMG); OUT(o); CGImageRef im = cgimg(m, 0); CFMutableDataRef d = CFDataCreateMutable(0, 0);
    CGImageDestinationRef ds = CGImageDestinationCreateWithData(d, CFSTR("public.png"), 1, 0); CGImageDestinationAddImage(ds, im, 0); CGImageDestinationFinalize(ds); CFRelease(ds); CGImageRelease(im);
    *o = w64_icon(CFDataGetBytePtr(d), (uint32_t)CFDataGetLength(d)); CFRelease(d); return *o ? Ok : GenericError; }
W64(gdiplus, GdipCloneBitmapArea, int, float x, float y, float w, float h, uint32_t fmt, gimg *s, gimg **o) { CHK(s, K_IMG); OUT(o); gimg *t = img_crop(s, x, y, w, h); if (!t) return InvalidParameter;
    if (known_fmt(fmt)) { t->fmt = fmt; default_pal(t); if (fmt & 0x10000 && s->npal) { memcpy(t->pal, s->pal, sizeof t->pal); t->npal = s->npal; } } t->dpx = s->dpx; t->dpy = s->dpy; *o = t; return Ok; }
W64(gdiplus, GdipCloneBitmapAreaI, int, int x, int y, int w, int h, uint32_t fmt, gimg *s, gimg **o) { return w_gdiplus_GdipCloneBitmapArea(x, y, w, h, fmt, s, o); }
W64(gdiplus, GdipCloneImage, int, gimg *s, gimg **o) { CHK(s, K_IMG); OUT(o); gimg *t = img_crop(s, 0, 0, 0, 0); if (!t) return OutOfMemory; t->fmt = s->fmt; memcpy(t->pal, s->pal, sizeof t->pal); t->npal = s->npal; t->dpx = s->dpx; t->dpy = s->dpy; t->rawfmt = s->rawfmt; t->flags = s->flags;
    if (s->src) { t->src = s->src; CFRetain(t->src); t->frames = s->frames; t->frame = s->frame; t->dimpage = s->dimpage; if (s->delays) { t->delays = malloc(4 * s->frames); memcpy(t->delays, s->delays, 4 * s->frames); } }
    *o = t; return Ok; }
W64(gdiplus, GdipDisposeImage, int, gimg *m) { CHK(m, K_IMG); img_free(m); return Ok; }
W64(gdiplus, GdipGetImageWidth, int, gimg *m, uint32_t *o) { CHK(m, K_IMG); OUT(o); *o = m->w; return Ok; }
W64(gdiplus, GdipGetImageHeight, int, gimg *m, uint32_t *o) { CHK(m, K_IMG); OUT(o); *o = m->h; return Ok; }
W64(gdiplus, GdipGetImageDimension, int, gimg *m, float *w, float *h) { CHK(m, K_IMG); if (!w || !h) return InvalidParameter; *w = m->w; *h = m->h; return Ok; }
W64(gdiplus, GdipGetImageBounds, int, gimg *m, RF *r, int *unit) { CHK(m, K_IMG); if (!r || !unit) return InvalidParameter; r->x = r->y = 0; r->w = m->w; r->h = m->h; *unit = 2; return Ok; }
W64(gdiplus, GdipGetImagePixelFormat, int, gimg *m, uint32_t *o) { CHK(m, K_IMG); OUT(o); *o = m->fmt; return Ok; }
W64(gdiplus, GdipGetImageType, int, gimg *m, int *t) { CHK(m, K_IMG); OUT(t); *t = 1; return Ok; }   /* ImageTypeBitmap */
W64(gdiplus, GdipGetImageFlags, int, gimg *m, uint32_t *f) { CHK(m, K_IMG); OUT(f); *f = m->flags | ((m->fmt & 0x40000) ? 2 : 0); return Ok; }
W64(gdiplus, GdipGetImageRawFormat, int, gimg *m, uint8_t *g) { CHK(m, K_IMG); OUT(g); memcpy(g, g_rawguid[m->rawfmt], 16); return Ok; }
W64(gdiplus, GdipGetImageHorizontalResolution, int, gimg *m, float *v) { CHK(m, K_IMG); OUT(v); *v = m->dpx; return Ok; }
W64(gdiplus, GdipGetImageVerticalResolution, int, gimg *m, float *v) { CHK(m, K_IMG); OUT(v); *v = m->dpy; return Ok; }
W64(gdiplus, GdipBitmapSetResolution, int, gimg *m, float x, float y) { CHK(m, K_IMG); if (x <= 0 || y <= 0) return InvalidParameter; m->dpx = x; m->dpy = y; return Ok; }
/* a palette: flags (4), count (4), entries */
W64(gdiplus, GdipGetImagePaletteSize, int, gimg *m, int *n) { CHK(m, K_IMG); OUT(n); *n = 8 + 4 * ((m->fmt & 0x10000) ? m->npal : 0); if (*n == 8) *n = 12; return Ok; }
W64(gdiplus, GdipGetImagePalette, int, gimg *m, uint32_t *p, int n) { CHK(m, K_IMG); if (!p) return InvalidParameter; int k = (m->fmt & 0x10000) ? m->npal : 0; if (n < 8 + 4 * k) return InvalidParameter;
    p[0] = (m->fmt == F16G ? 2 : 0); p[1] = k; memcpy(p + 2, m->pal, 4 * k); return Ok; }
W64(gdiplus, GdipSetImagePalette, int, gimg *m, const uint32_t *p) { CHK(m, K_IMG); if (!p || p[1] > 256) return InvalidParameter; m->npal = p[1]; memcpy(m->pal, p + 2, 4 * m->npal); return Ok; }
W64(gdiplus, GdipBitmapGetPixel, int, gimg *m, int x, int y, uint32_t *c) { CHK(m, K_IMG); OUT(c); if (x < 0 || y < 0 || x >= m->w || y >= m->h) return InvalidParameter; img_pull(m); *c = unpm(m->px[(size_t)y * m->w + x]); if (!(m->fmt & 0x40000)) *c |= 0xff000000u; return Ok; }
W64(gdiplus, GdipBitmapSetPixel, int, gimg *m, int x, int y, uint32_t c) { CHK(m, K_IMG); if (x < 0 || y < 0 || x >= m->w || y >= m->h) return InvalidParameter; if (m->fmt & 0x10000) return InvalidParameter;
    img_pull(m); m->px[(size_t)y * m->w + x] = pm((m->fmt & 0x40000) ? c : c | 0xff000000u); img_push(m); return Ok; }
/* BitmapData: width, height, stride, format, Scan0, reserved. Flags: 1 read, 2 write, 4 the caller's own buffer */
typedef struct { uint32_t w, h; int32_t stride; uint32_t fmt; uint8_t *scan0; uint64_t res; } bdata;
W64(gdiplus, GdipBitmapLockBits, int, gimg *m, const RI *r, uint32_t fl, uint32_t fmt, bdata *d) { CHK(m, K_IMG); OUT(d); if (m->locked) return WrongState; if (!known_fmt(fmt)) return InvalidParameter;
    if ((fmt & 0x10000) && fmt != m->fmt) return InvalidParameter;   /* indexed data only in the image's own indexed format */
    RI a = r ? *r : (RI){0, 0, m->w, m->h}; if (a.x < 0 || a.y < 0 || a.w <= 0 || a.h <= 0 || a.x + a.w > m->w || a.y + a.h > m->h) return InvalidParameter;
    int stride = ((a.w * fbpp(fmt) + 31) / 32) * 4; uint8_t *buf; int own = !(fl & 4);
    if (own) { buf = calloc((size_t)stride, a.h); if (!buf) return OutOfMemory; } else { buf = d->scan0; stride = d->stride; if (!buf) return InvalidParameter; }
    img_pull(m);
    if (fl & 1) for (int y = 0; y < a.h; y++) { uint8_t *row = buf + (int64_t)y * stride; for (int x = 0; x < a.w; x++) wr(fmt, row, x, unpm(m->px[(size_t)(a.y + y) * m->w + a.x + x]), m->pal, m->npal); }
    m->locked = 1; m->lr = a; m->lfmt = fmt; m->lfl = fl; m->lbuf = buf; m->lstride = stride; m->lown = own;
    d->w = a.w; d->h = a.h; d->stride = stride; d->fmt = fmt; d->scan0 = buf; return Ok; }
W64(gdiplus, GdipBitmapUnlockBits, int, gimg *m, bdata *d) { CHK(m, K_IMG); (void)d; if (!m->locked) return WrongState;
    if (m->lfl & 2) for (int y = 0; y < m->lr.h; y++) { const uint8_t *row = m->lbuf + (int64_t)y * m->lstride; for (int x = 0; x < m->lr.w; x++) m->px[(size_t)(m->lr.y + y) * m->w + m->lr.x + x] = pm(rd(m->lfmt, row, x, m->pal)); }
    if (m->lfl & 2) img_push(m); if (m->lown) free(m->lbuf); m->lbuf = 0; m->locked = 0; return Ok; }
/* RotateFlip types 0-7: rotation by type & 3 quarter turns clockwise, then a horizontal flip when type & 4 */
W64(gdiplus, GdipImageRotateFlip, int, gimg *m, int t) { CHK(m, K_IMG); img_pull(m); int q = t & 3, fx = t >> 2 & 1, W = q & 1 ? m->h : m->w, H = q & 1 ? m->w : m->h; uint32_t *o = malloc((size_t)W * H * 4); if (!o) return OutOfMemory;
    for (int y = 0; y < m->h; y++) for (int x = 0; x < m->w; x++) { int X, Y; switch (q) { case 0: X = x; Y = y; break; case 1: X = m->h - 1 - y; Y = x; break; case 2: X = m->w - 1 - x; Y = m->h - 1 - y; break; default: X = y; Y = m->w - 1 - x; }
        if (fx) X = W - 1 - X; o[(size_t)Y * W + X] = m->px[(size_t)y * m->w + x]; }
    free(m->px); m->px = o; m->w = W; m->h = H; if (q & 1) { float d = m->dpx; m->dpx = m->dpy; m->dpy = d; } m->user = 0; return Ok; }
W64(gdiplus, GdipGetImageThumbnail, int, gimg *m, uint32_t w, uint32_t h, gimg **o, void *cb, void *cd) { CHK(m, K_IMG); OUT(o); (void)cb; (void)cd; if (!w || !h) { w = h = 120; }
    gimg *t = img_new(w, h, FPA); if (!t) return OutOfMemory; CGImageRef im = cgimg(m, 0); CGContextRef c = bgra(t->px, w, h); CGContextSetInterpolationQuality(c, kCGInterpolationHigh);
    CGContextDrawImage(c, CGRectMake(0, 0, w, h), im); CGContextRelease(c); CGImageRelease(im); *o = t; return Ok; }
static const uint8_t g_dimtime[16] = {0x6d,0xbd,0xed,0x6a,0xb5,0x3f,0x8a,0x41,0x83,0xa6,0x7f,0x45,0x22,0x9d,0xc8,0x72}, g_dimpage[16] = {0x86,0xdc,0x62,0x74,0x80,0x61,0x7e,0x4c,0x8e,0x3f,0xee,0x73,0x33,0xa7,0xa4,0x83};
W64(gdiplus, GdipImageGetFrameDimensionsCount, int, gimg *m, uint32_t *n) { CHK(m, K_IMG); OUT(n); *n = 1; return Ok; }
W64(gdiplus, GdipImageGetFrameDimensionsList, int, gimg *m, uint8_t *g, uint32_t n) { CHK(m, K_IMG); if (!g || n < 1) return InvalidParameter; memcpy(g, m->dimpage ? g_dimpage : g_dimtime, 16); return Ok; }
W64(gdiplus, GdipImageGetFrameCount, int, gimg *m, const uint8_t *g, uint32_t *n) { CHK(m, K_IMG); OUT(n); (void)g; *n = m->frames; return Ok; }
W64(gdiplus, GdipImageSelectActiveFrame, int, gimg *m, const uint8_t *g, uint32_t i) { CHK(m, K_IMG); (void)g; if ((int)i >= m->frames) return InvalidParameter; if (m->src && (int)i != m->frame) img_frame(m, i); return Ok; }
/* property items (x64 layout: id 4, length 4, type 2, pad, value pointer): the GIF frame delays and loop count */
typedef struct { uint32_t id, len; uint16_t type; uint16_t pad[3]; void *val; } pitem;
static int props(gimg *m, uint32_t *ids) { int n = 0; if (m->delays) { if (ids) { ids[n] = 0x5100; ids[n + 1] = 0x5101; } n += 2; } return n; }
W64(gdiplus, GdipGetPropertyCount, int, gimg *m, uint32_t *n) { CHK(m, K_IMG); OUT(n); *n = props(m, 0); return Ok; }
W64(gdiplus, GdipGetPropertyIdList, int, gimg *m, uint32_t n, uint32_t *ids) { CHK(m, K_IMG); if (!ids || (int)n < props(m, 0)) return InvalidParameter; props(m, ids); return Ok; }
static uint32_t prop_len(gimg *m, uint32_t id) { return id == 0x5100 && m->delays ? 4u * m->frames : id == 0x5101 && m->delays ? 2u : 0u; }
W64(gdiplus, GdipGetPropertyItemSize, int, gimg *m, uint32_t id, uint32_t *n) { CHK(m, K_IMG); OUT(n); uint32_t l = prop_len(m, id); if (!l) return PropertyNotFound; *n = sizeof(pitem) + l; return Ok; }
W64(gdiplus, GdipGetPropertyItem, int, gimg *m, uint32_t id, uint32_t n, pitem *p) { CHK(m, K_IMG); OUT(p); uint32_t l = prop_len(m, id); if (!l) return PropertyNotFound; if (n < sizeof *p + l) return InvalidParameter;
    p->id = id; p->len = l; p->type = id == 0x5100 ? 4 : 3; p->val = p + 1; if (id == 0x5100) memcpy(p->val, m->delays, l); else { uint16_t z = (uint16_t)m->loop; memcpy(p->val, &z, 2); } return Ok; }
W64(gdiplus, GdipGetPropertySize, int, gimg *m, uint32_t *size, uint32_t *n) { CHK(m, K_IMG); if (!size || !n) return InvalidParameter; *n = props(m, 0); *size = *n ? 2 * sizeof(pitem) + prop_len(m, 0x5100) + prop_len(m, 0x5101) : 0; return Ok; }
W64(gdiplus, GdipGetAllPropertyItems, int, gimg *m, uint32_t size, uint32_t n, pitem *p) { CHK(m, K_IMG); if (!p) return InvalidParameter; if (!n) return Ok; if (!m->delays || n < 2) return InvalidParameter;
    uint8_t *v = (uint8_t *)(p + 2); (void)size; p[0].id = 0x5100; p[0].len = prop_len(m, 0x5100); p[0].type = 4; p[0].val = v; memcpy(v, m->delays, p[0].len);
    p[1].id = 0x5101; p[1].len = 2; p[1].type = 3; p[1].val = v + p[0].len; uint16_t z = (uint16_t)m->loop; memcpy(p[1].val, &z, 2); return Ok; }
W64(gdiplus, GdipSetPropertyItem, int, gimg *m, const pitem *p) { CHK(m, K_IMG); (void)p; return Ok; }   /* accepted, not kept: no codec here writes metadata */
W64(gdiplus, GdipRemovePropertyItem, int, gimg *m, uint32_t id) { CHK(m, K_IMG); (void)id; return PropertyNotFound; }
/* codecs: ImageCodecInfo (x64): CLSID, FormatID, 5 string pointers, flags, version, sig count, sig size, 2 pointers = 104 bytes */
typedef struct { const char *mime, *ext, *name, *uti; int raw; uint8_t clsid_last; int enc; } codec;
static const codec g_codecs[] = {{"image/bmp", "*.BMP;*.DIB;*.RLE", "Built-in BMP Codec", "com.microsoft.bmp", RAW_BMP, 0, 1},
    {"image/jpeg", "*.JPG;*.JPEG;*.JPE;*.JFIF", "Built-in JPEG Codec", "public.jpeg", RAW_JPEG, 1, 1}, {"image/gif", "*.GIF", "Built-in GIF Codec", "com.compuserve.gif", RAW_GIF, 2, 1},
    {"image/tiff", "*.TIF;*.TIFF", "Built-in TIFF Codec", "public.tiff", RAW_TIFF, 5, 1}, {"image/png", "*.PNG", "Built-in PNG Codec", "public.png", RAW_PNG, 6, 1},
    {"image/x-icon", "*.ICO", "Built-in ICO Codec", "com.microsoft.ico", RAW_ICON, 7, 0}};
static void clsid(uint8_t *o, int last) { static const uint8_t b[16] = {0x00,0xf4,0x7c,0x55,0x04,0x1a,0xd3,0x11,0x9a,0x73,0,0,0xf8,0x1e,0xf3,0x2e}; memcpy(o, b, 16); o[0] = (uint8_t)last; }
static int codec_list(int enc, uint32_t *n, uint32_t *sz, uint8_t *out, uint32_t cap) {
    int k = 0; size_t strs = 0; for (size_t i = 0; i < sizeof g_codecs / sizeof *g_codecs; i++) if (!enc || g_codecs[i].enc) { k++; strs += 2 * (strlen(g_codecs[i].name) + strlen("Built-in") + strlen(g_codecs[i].ext) + strlen(g_codecs[i].ext) + strlen(g_codecs[i].mime) + 5); }
    uint32_t total = (uint32_t)(104 * k + strs); if (n) *n = k; if (sz) *sz = total; if (!out) return Ok; if (cap < total) return InsufficientBuffer;
    uint16_t *s = (uint16_t *)(out + 104 * k); int j = 0;
    for (size_t i = 0; i < sizeof g_codecs / sizeof *g_codecs; i++) { const codec *c = &g_codecs[i]; if (enc && !c->enc) continue; uint8_t *e = out + 104 * j++; memset(e, 0, 104);
        clsid(e, c->clsid_last); memcpy(e + 16, g_rawguid[c->raw], 16);
        const char *v[5] = {c->name, "Built-in", c->ext, c->ext, c->mime}; for (int f = 0; f < 5; f++) { uint16_t *p = s; for (const char *q = v[f]; *q; q++) *s++ = *q; *s++ = 0; memcpy(e + 32 + 8 * f, &p, 8); }
        uint32_t fl = enc ? 0x10007 : 0x10006, ver = 1; memcpy(e + 72, &fl, 4); memcpy(e + 76, &ver, 4); }
    return Ok;
}
W64(gdiplus, GdipGetImageEncodersSize, int, uint32_t *n, uint32_t *sz) { if (!n || !sz) return InvalidParameter; return codec_list(1, n, sz, 0, 0); }
W64(gdiplus, GdipGetImageEncoders, int, uint32_t n, uint32_t sz, uint8_t *o) { (void)n; if (!o) return InvalidParameter; return codec_list(1, 0, 0, o, sz); }
W64(gdiplus, GdipGetImageDecodersSize, int, uint32_t *n, uint32_t *sz) { if (!n || !sz) return InvalidParameter; return codec_list(0, n, sz, 0, 0); }
W64(gdiplus, GdipGetImageDecoders, int, uint32_t n, uint32_t sz, uint8_t *o) { (void)n; if (!o) return InvalidParameter; return codec_list(0, 0, 0, o, sz); }
W64(gdiplus, GdipGetEncoderParameterListSize, int, gimg *m, const uint8_t *cls, uint32_t *sz) { (void)m; (void)cls; if (sz) *sz = 0; return NotImplemented; }
W64(gdiplus, GdipGetEncoderParameterList, int, gimg *m, const uint8_t *cls, uint32_t sz, void *o) { (void)m; (void)cls; (void)sz; (void)o; return NotImplemented; }
/* encode with the codec the CLSID names; JPEG quality comes from the EncoderQuality parameter */
static CFDataRef encode(gimg *m, const uint8_t *cls, const uint8_t *params) {
    const codec *c = 0; for (size_t i = 0; i < sizeof g_codecs / sizeof *g_codecs; i++) { uint8_t id[16]; clsid(id, g_codecs[i].clsid_last); if (cls && !memcmp(id, cls, 16) && g_codecs[i].enc) c = &g_codecs[i]; }
    if (!c) return 0; CFMutableDictionaryRef opt = CFDictionaryCreateMutable(0, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (params) { static const uint8_t q[16] = {0xb5,0xe4,0x5b,0x1d,0x4a,0xfa,0x2d,0x45,0x9c,0xdd,0x5d,0xb3,0x51,0x05,0xe7,0xeb}; uint32_t n; memcpy(&n, params, 4);
        for (uint32_t i = 0; i < n && i < 64; i++) { const uint8_t *e = params + 8 + 32 * i; if (!memcmp(e, q, 16)) { void *v; memcpy(&v, e + 24, 8); if (v) { double f = *(uint32_t *)v / 100.0; CFNumberRef num = CFNumberCreate(0, kCFNumberDoubleType, &f); CFDictionarySetValue(opt, kCGImageDestinationLossyCompressionQuality, num); CFRelease(num); } } } }
    double dpi[2] = {m->dpx, m->dpy}; CFNumberRef dx = CFNumberCreate(0, kCFNumberDoubleType, &dpi[0]), dy = CFNumberCreate(0, kCFNumberDoubleType, &dpi[1]);
    CFDictionarySetValue(opt, kCGImagePropertyDPIWidth, dx); CFDictionarySetValue(opt, kCGImagePropertyDPIHeight, dy); CFRelease(dx); CFRelease(dy);
    CFStringRef uti = CFStringCreateWithCString(0, c->uti, kCFStringEncodingUTF8); CFMutableDataRef d = CFDataCreateMutable(0, 0); CGImageDestinationRef ds = CGImageDestinationCreateWithData(d, uti, 1, 0); CFRelease(uti);
    CGImageRef im = cgimg(m, 0); if (ds) { CGImageDestinationAddImage(ds, im, opt); if (!CGImageDestinationFinalize(ds)) CFDataSetLength(d, 0); CFRelease(ds); } CGImageRelease(im); CFRelease(opt);
    if (!CFDataGetLength(d)) { CFRelease(d); return 0; } return d;
}
W64(gdiplus, GdipSaveImageToStream, int, gimg *m, void *st, const uint8_t *cls, const uint8_t *params) { CHK(m, K_IMG); if (!st || !cls) return InvalidParameter; CFDataRef d = encode(m, cls, params); if (!d) return UnknownImageFormat;
    WINAPI64 uint32_t (*wrf)(void *, const void *, uint32_t, uint32_t *) = (*(void ***)st)[4]; uint32_t put = 0;
    uint32_t hr = GCALL(uint32_t, wrf, 4, st, CFDataGetBytePtr(d), (uint32_t)CFDataGetLength(d), &put); CFRelease(d); return hr ? Win32Error : Ok; }
W64(gdiplus, GdipSaveImageToFile, int, gimg *m, const uint16_t *f, const uint8_t *cls, const uint8_t *params) { CHK(m, K_IMG); if (!f || !cls) return InvalidParameter; CFDataRef d = encode(m, cls, params); if (!d) return UnknownImageFormat;
    char p[4096]; if (!host_path(f, p, sizeof p)) { CFRelease(d); return Win32Error; }
    BOOL ok = [[NSData dataWithBytes:CFDataGetBytePtr(d) length:CFDataGetLength(d)] writeToFile:[NSString stringWithUTF8String:p] atomically:YES]; CFRelease(d); return ok ? Ok : Win32Error; }
W64(gdiplus, GdipSaveAdd, int, gimg *m, const uint8_t *params) { (void)m; (void)params; return NotImplemented; }
W64(gdiplus, GdipSaveAddImage, int, gimg *m, gimg *n, const uint8_t *params) { (void)m; (void)n; (void)params; return NotImplemented; }

/* ---------------------------------------------------------------- image attributes */
W64(gdiplus, GdipCreateImageAttributes, int, gia **o) { OUT(o); gia *a = mk(sizeof *a, K_IA); a->gamma = 1; *o = a; return Ok; }
W64(gdiplus, GdipCloneImageAttributes, int, gia *a, gia **o) { CHK(a, K_IA); OUT(o); gia *c = mk(sizeof *c, K_IA); *c = *a; if (a->nmap) { c->map = malloc(8 * a->nmap); memcpy(c->map, a->map, 8 * a->nmap); } *o = c; return Ok; }
W64(gdiplus, GdipDisposeImageAttributes, int, gia *a) { CHK(a, K_IA); free(a->map); a->kind = 0; free(a); return Ok; }
W64(gdiplus, GdipResetImageAttributes, int, gia *a, int type) { CHK(a, K_IA); (void)type; free(a->map); memset(&a->cm, 0, sizeof *a - offsetof(gia, cm)); a->gamma = 1; return Ok; }
W64(gdiplus, GdipSetImageAttributesColorMatrix, int, gia *a, int type, int on, const float *m, const float *gm, int flags) { CHK(a, K_IA); (void)type; (void)gm; (void)flags; a->cm = on && m; if (a->cm) memcpy(a->m, m, sizeof a->m); return Ok; }
W64(gdiplus, GdipSetImageAttributesColorKeys, int, gia *a, int type, int on, uint32_t lo, uint32_t hi) { CHK(a, K_IA); (void)type; a->ck = on; a->klo = lo; a->khi = hi; return Ok; }
W64(gdiplus, GdipSetImageAttributesGamma, int, gia *a, int type, int on, float g) { CHK(a, K_IA); (void)type; a->gamma = on && g > 0 ? g : 1; return Ok; }
W64(gdiplus, GdipSetImageAttributesWrapMode, int, gia *a, int w, uint32_t c, int clamp) { CHK(a, K_IA); (void)clamp; a->wrap = w; a->wc = c; return Ok; }
W64(gdiplus, GdipSetImageAttributesRemapTable, int, gia *a, int type, int on, uint32_t n, const uint32_t *map) { CHK(a, K_IA); (void)type; free(a->map); a->map = 0; a->nmap = 0; if (on && map && n) { a->map = malloc(8 * n); memcpy(a->map, map, 8 * n); a->nmap = n; } return Ok; }
W64(gdiplus, GdipSetImageAttributesNoOp, int, gia *a, int type, int on) { CHK(a, K_IA); (void)type; if (on) { a->cm = a->ck = 0; a->gamma = 1; } return Ok; }
W64(gdiplus, GdipSetImageAttributesThreshold, int, gia *a, int type, int on, float t) { CHK(a, K_IA); (void)type; (void)on; (void)t; return Ok; }
W64(gdiplus, GdipSetImageAttributesOutputChannel, int, gia *a, int type, int on, int ch) { CHK(a, K_IA); (void)type; (void)on; (void)ch; return Ok; }
W64(gdiplus, GdipSetImageAttributesOutputChannelColorProfile, int, gia *a, int type, int on, const uint16_t *f) { CHK(a, K_IA); (void)type; (void)on; (void)f; return Ok; }
W64(gdiplus, GdipGetImageAttributesAdjustedPalette, int, gia *a, uint32_t *p, int type) { CHK(a, K_IA); (void)p; (void)type; return Ok; }
/* the image with its attributes applied, as a new image (straight colours, then premultiplied again) */
static gimg *apply_ia(gimg *m, gia *a) {
    gimg *t = img_crop(m, 0, 0, 0, 0); if (!t) return 0; size_t n = (size_t)t->w * t->h;
    for (size_t i = 0; i < n; i++) { uint32_t c = unpm(t->px[i]);
        for (int k = 0; k < a->nmap; k++) if (c == a->map[2 * k]) { c = a->map[2 * k + 1]; break; }
        if (a->ck) { int in = 1; for (int s = 0; s < 32; s += 8) if ((c >> s & 255) < (a->klo >> s & 255) || (c >> s & 255) > (a->khi >> s & 255)) in = 0; if (in) c = 0; }
        if (a->cm) { float v[5] = {(c >> 16 & 255) / 255.f, (c >> 8 & 255) / 255.f, (c & 255) / 255.f, (c >> 24) / 255.f, 1}, o[4];
            for (int j = 0; j < 4; j++) { o[j] = 0; for (int k = 0; k < 5; k++) o[j] += v[k] * a->m[k * 5 + j]; o[j] = o[j] < 0 ? 0 : o[j] > 1 ? 1 : o[j]; }
            c = (uint32_t)(o[3] * 255 + .5f) << 24 | (uint32_t)(o[0] * 255 + .5f) << 16 | (uint32_t)(o[1] * 255 + .5f) << 8 | (uint32_t)(o[2] * 255 + .5f); }
        if (a->gamma != 1) { uint32_t r = 0; for (int s = 0; s < 24; s += 8) r |= (uint32_t)(powf((c >> s & 255) / 255.f, a->gamma) * 255 + .5f) << s; c = (c & 0xff000000u) | r; }
        t->px[i] = pm(c); }
    return t;
}

/* ---------------------------------------------------------------- drawing images */
/* the source rectangle (in srcUnit) of image m into the parallelogram p0 (upper-left), p1 (upper-right), p2 (lower-left) */
static int draw_img(gg *g, gimg *m, PF p0, PF p1, PF p2, float sx, float sy, float sw, float sh, int unit, gia *ia) {
    CHK(g, K_G); CHK(m, K_IMG); if (unit != 2 && unit != 0) { float f = unit_px(unit, m->dpx); sx *= f; sy *= f; sw *= f; sh *= f; }
    gimg *src = ia && ia->kind == K_IA ? apply_ia(m, ia) : m; if (!src) return OutOfMemory; img_pull(src);
    int X = (int)floorf(sx), Y = (int)floorf(sy), W = (int)ceilf(sx + sw) - X, H = (int)ceilf(sy + sh) - Y;
    if (X < 0) { W += X; X = 0; } if (Y < 0) { H += Y; Y = 0; } if (X + W > src->w) W = src->w - X; if (Y + H > src->h) H = src->h - Y;
    if (W <= 0 || H <= 0) { if (src != m) img_free(src); return Ok; }
    CGImageRef all = cgimg(src, 0), im = CGImageCreateWithImageInRect(all, CGRectMake(X, Y, W, H)); CGImageRelease(all);
    CGAffineTransform u = CGAffineTransformMake(p1.x - p0.x, p1.y - p0.y, p2.x - p0.x, p2.y - p0.y, p0.x, p0.y);   /* unit square -> parallelogram */
    CGRect box = CGRectApplyAffineTransform(CGRectApplyAffineTransform(CGRectMake(0, 0, 1, 1), u), devxf(g));
    int nearest = g->interp == 5;
    render(g, box, 0, ^(CGContextRef c) { CGContextConcatCTM(c, u); CGContextTranslateCTM(c, 0, 1); CGContextScaleCTM(c, 1, -1);
        if (nearest) CGContextSetInterpolationQuality(c, kCGInterpolationNone); CGContextSetShouldAntialias(c, false); CGContextDrawImage(c, CGRectMake(0, 0, 1, 1), im); });
    CGImageRelease(im); if (src != m) img_free(src); return Ok;
}
static PF pf(float x, float y) { PF p = {x, y}; return p; }
/* an image drawn at a point keeps its physical size: pixels at the image's resolution, in the Graphics' units */
static void phys(gg *g, gimg *m, float *w, float *h) { float pf_ = pagef(g); *w = m->w * 96 / m->dpx / pf_; *h = m->h * 96 / m->dpy / pf_; }
W64(gdiplus, GdipDrawImage, int, gg *g, gimg *m, float x, float y) { CHK(g, K_G); CHK(m, K_IMG); float w, h; phys(g, m, &w, &h); return draw_img(g, m, pf(x, y), pf(x + w, y), pf(x, y + h), 0, 0, m->w, m->h, 2, 0); }
W64(gdiplus, GdipDrawImageI, int, gg *g, gimg *m, int x, int y) { return w_gdiplus_GdipDrawImage(g, m, x, y); }
W64(gdiplus, GdipDrawImageRect, int, gg *g, gimg *m, float x, float y, float w, float h) { CHK(m, K_IMG); return draw_img(g, m, pf(x, y), pf(x + w, y), pf(x, y + h), 0, 0, m->w, m->h, 2, 0); }
W64(gdiplus, GdipDrawImageRectI, int, gg *g, gimg *m, int x, int y, int w, int h) { return w_gdiplus_GdipDrawImageRect(g, m, x, y, w, h); }
W64(gdiplus, GdipDrawImagePoints, int, gg *g, gimg *m, const PF *p, int n) { CHK(m, K_IMG); if (!p || n != 3) return InvalidParameter; return draw_img(g, m, p[0], p[1], p[2], 0, 0, m->w, m->h, 2, 0); }
W64(gdiplus, GdipDrawImagePointsI, int, gg *g, gimg *m, const PI *p, int n) { if (!p || n != 3) return InvalidParameter; PF f[3]; for (int i = 0; i < 3; i++) f[i] = pf(p[i].x, p[i].y); return w_gdiplus_GdipDrawImagePoints(g, m, f, 3); }
W64(gdiplus, GdipDrawImagePointRect, int, gg *g, gimg *m, float x, float y, float sx, float sy, float sw, float sh, int unit) { CHK(g, K_G); CHK(m, K_IMG); float f = unit_px(unit == 0 ? 2 : unit, m->dpx) * 96 / m->dpx / pagef(g);
    return draw_img(g, m, pf(x, y), pf(x + sw * f, y), pf(x, y + sh * f), sx, sy, sw, sh, unit, 0); }
W64(gdiplus, GdipDrawImagePointRectI, int, gg *g, gimg *m, int x, int y, int sx, int sy, int sw, int sh, int unit) { return w_gdiplus_GdipDrawImagePointRect(g, m, x, y, sx, sy, sw, sh, unit); }
W64(gdiplus, GdipDrawImageRectRect, int, gg *g, gimg *m, float dx, float dy, float dw, float dh, float sx, float sy, float sw, float sh, int unit, gia *ia, void *cb, void *cd) { (void)cb; (void)cd;
    return draw_img(g, m, pf(dx, dy), pf(dx + dw, dy), pf(dx, dy + dh), sx, sy, sw, sh, unit, ia); }
W64(gdiplus, GdipDrawImageRectRectI, int, gg *g, gimg *m, int dx, int dy, int dw, int dh, int sx, int sy, int sw, int sh, int unit, gia *ia, void *cb, void *cd) { return w_gdiplus_GdipDrawImageRectRect(g, m, dx, dy, dw, dh, sx, sy, sw, sh, unit, ia, cb, cd); }
W64(gdiplus, GdipDrawImagePointsRect, int, gg *g, gimg *m, const PF *p, int n, float sx, float sy, float sw, float sh, int unit, gia *ia, void *cb, void *cd) { (void)cb; (void)cd; if (!p || n != 3) return InvalidParameter; return draw_img(g, m, p[0], p[1], p[2], sx, sy, sw, sh, unit, ia); }
W64(gdiplus, GdipDrawImagePointsRectI, int, gg *g, gimg *m, const PI *p, int n, int sx, int sy, int sw, int sh, int unit, gia *ia, void *cb, void *cd) { if (!p || n != 3) return InvalidParameter; PF f[3]; for (int i = 0; i < 3; i++) f[i] = pf(p[i].x, p[i].y); return w_gdiplus_GdipDrawImagePointsRect(g, m, f, 3, sx, sy, sw, sh, unit, ia, cb, cd); }

/* ---------------------------------------------------------------- font families, collections, fonts */
static CFStringRef mac_family(CFStringRef win) { NSString *m = w64_face((NSString *)win); return (CFStringRef)(m ? m : (NSString *)win); }
static int family_exists(CFStringRef name) { CTFontDescriptorRef d = CTFontDescriptorCreateWithAttributes((CFDictionaryRef)@{(id)kCTFontFamilyNameAttribute: (id)mac_family(name)});
    CTFontDescriptorRef m = CTFontDescriptorCreateMatchingFontDescriptor(d, 0); CFRelease(d); if (!m) return 0;
    CFStringRef got = CTFontDescriptorCopyAttribute(m, kCTFontFamilyNameAttribute); int ok = got && CFStringCompare(got, mac_family(name), kCFCompareCaseInsensitive) == 0; if (got) CFRelease(got); CFRelease(m); return ok; }
static gfam *fam_new(CFStringRef name) { gfam *f = mk(sizeof *f, K_FAM); f->name = CFStringCreateCopy(0, name); return f; }
static CTFontRef ctfont(CFStringRef fam, int style, CGFloat size) {
    CTFontSymbolicTraits t = (style & 1 ? kCTFontBoldTrait : 0) | (style & 2 ? kCTFontItalicTrait : 0);
    NSDictionary *a = @{(id)kCTFontFamilyNameAttribute: (id)mac_family(fam), (id)kCTFontTraitsAttribute: @{(id)kCTFontSymbolicTrait: @(t)}};
    CTFontDescriptorRef d = CTFontDescriptorCreateWithAttributes((CFDictionaryRef)a); CTFontRef f = CTFontCreateWithFontDescriptor(d, size > 0 ? size : 12, 0); CFRelease(d); return f; }
W64(gdiplus, GdipCreateFontFamilyFromName, int, const uint16_t *name, gfc *fc, gfam **o) { OUT(o); if (!name) return InvalidParameter; (void)fc; CFStringRef s = cfw(name, -1);
    if (!family_exists(s)) { CFRelease(s); return FontFamilyNotFound; } *o = fam_new(s); CFRelease(s); return Ok; }
W64(gdiplus, GdipCloneFontFamily, int, gfam *f, gfam **o) { CHK(f, K_FAM); OUT(o); *o = fam_new(f->name); return Ok; }
W64(gdiplus, GdipDeleteFontFamily, int, gfam *f) { CHK(f, K_FAM); if (f->stat) return Ok; CFRelease(f->name); f->kind = 0; free(f); return Ok; }
W64(gdiplus, GdipGetFamilyName, int, gfam *f, uint16_t *o, uint16_t lang) { CHK(f, K_FAM); OUT(o); (void)lang; put_w16(f->name, o, 32); return Ok; }
W64(gdiplus, GdipIsStyleAvailable, int, gfam *f, int style, int *o) { CHK(f, K_FAM); OUT(o); (void)style; *o = 1; return Ok; }
/* family metrics in design units of a 2048-unit em */
static void fam_metrics(gfam *f, int style, uint16_t *m) { CTFontRef c = ctfont(f->name, style, 2048); CGFloat a = CTFontGetAscent(c), d = CTFontGetDescent(c), l = CTFontGetLeading(c); CFRelease(c);
    m[0] = 2048; m[1] = (uint16_t)lround(a); m[2] = (uint16_t)lround(d); m[3] = (uint16_t)lround(a + d + l); }
W64(gdiplus, GdipGetEmHeight, int, gfam *f, int style, uint16_t *o) { CHK(f, K_FAM); OUT(o); uint16_t m[4]; fam_metrics(f, style, m); *o = m[0]; return Ok; }
W64(gdiplus, GdipGetCellAscent, int, gfam *f, int style, uint16_t *o) { CHK(f, K_FAM); OUT(o); uint16_t m[4]; fam_metrics(f, style, m); *o = m[1]; return Ok; }
W64(gdiplus, GdipGetCellDescent, int, gfam *f, int style, uint16_t *o) { CHK(f, K_FAM); OUT(o); uint16_t m[4]; fam_metrics(f, style, m); *o = m[2]; return Ok; }
W64(gdiplus, GdipGetLineSpacing, int, gfam *f, int style, uint16_t *o) { CHK(f, K_FAM); OUT(o); uint16_t m[4]; fam_metrics(f, style, m); *o = m[3]; return Ok; }
static gfam *generic(int i) { static gfam f[3]; static const char *n[3] = {"Microsoft Sans Serif", "Times New Roman", "Courier New"};
    if (!f[i].kind) { f[i].kind = K_FAM; f[i].stat = 1; f[i].name = CFStringCreateWithCString(0, n[i], kCFStringEncodingUTF8); } return &f[i]; }
W64(gdiplus, GdipGetGenericFontFamilySansSerif, int, gfam **o) { OUT(o); *o = generic(0); return Ok; }
W64(gdiplus, GdipGetGenericFontFamilySerif, int, gfam **o) { OUT(o); *o = generic(1); return Ok; }
W64(gdiplus, GdipGetGenericFontFamilyMonospace, int, gfam **o) { OUT(o); *o = generic(2); return Ok; }
W64(gdiplus, GdipNewInstalledFontCollection, int, gfc **o) { OUT(o); static gfc c; if (!c.kind) { c.kind = K_FC; c.names = CFArrayCreateMutableCopy(0, 0, (CFArrayRef)CTFontManagerCopyAvailableFontFamilyNames()); } *o = &c; return Ok; }
W64(gdiplus, GdipNewPrivateFontCollection, int, gfc **o) { OUT(o); gfc *c = mk(sizeof *c, K_FC); c->priv = 1; c->names = CFArrayCreateMutable(0, 0, &kCFTypeArrayCallBacks); *o = c; return Ok; }
W64(gdiplus, GdipDeletePrivateFontCollection, int, gfc **c) { if (!c || !*c || (*c)->kind != K_FC) return InvalidParameter; CFRelease((*c)->names); (*c)->kind = 0; free(*c); *c = 0; return Ok; }
W64(gdiplus, GdipGetFontCollectionFamilyCount, int, gfc *c, int *n) { CHK(c, K_FC); OUT(n); *n = (int)CFArrayGetCount(c->names); return Ok; }
W64(gdiplus, GdipGetFontCollectionFamilyList, int, gfc *c, int want, gfam **o, int *got) { CHK(c, K_FC); if (!o || !got) return InvalidParameter; int n = (int)CFArrayGetCount(c->names); if (n > want) n = want;
    for (int i = 0; i < n; i++) o[i] = fam_new(CFArrayGetValueAtIndex(c->names, i)); *got = n; return Ok; }
static int add_font_data(gfc *c, CFDataRef d) { CFArrayRef ds = CTFontManagerCreateFontDescriptorsFromData(d); if (!ds || !CFArrayGetCount(ds)) { if (ds) CFRelease(ds); return FileNotFound; }
    for (CFIndex i = 0; i < CFArrayGetCount(ds); i++) { CTFontDescriptorRef fd = CFArrayGetValueAtIndex(ds, i); CFStringRef n = CTFontDescriptorCopyAttribute(fd, kCTFontFamilyNameAttribute); if (n) { if (!CFArrayContainsValue(c->names, CFRangeMake(0, CFArrayGetCount(c->names)), n)) CFArrayAppendValue(c->names, n); CFRelease(n); } }
    CGDataProviderRef pv = CGDataProviderCreateWithCFData(d); CGFontRef f = CGFontCreateWithDataProvider(pv); if (f) { CTFontManagerRegisterGraphicsFont(f, 0); CGFontRelease(f); } CGDataProviderRelease(pv); CFRelease(ds); return Ok; }
W64(gdiplus, GdipPrivateAddMemoryFont, int, gfc *c, const void *mem, int n) { CHK(c, K_FC); if (!mem || n <= 0) return InvalidParameter; CFDataRef d = CFDataCreate(0, mem, n); int r = add_font_data(c, d); CFRelease(d); return r; }
W64(gdiplus, GdipPrivateAddFontFile, int, gfc *c, const uint16_t *f) { CHK(c, K_FC); if (!f) return InvalidParameter; CFDataRef d = read_file(f); if (!d) return FileNotFound; int r = add_font_data(c, d); CFRelease(d); return r; }
/* units: 0 world, 2 pixel, 3 point (default for a Font), 4 inch, 5 document, 6 millimetre */
static float em_px(gfont *f, float dpi) { return f->unit == 0 || f->unit == 2 ? f->size : f->size * unit_px(f->unit, dpi); }
W64(gdiplus, GdipCreateFont, int, gfam *fam, float size, int style, int unit, gfont **o) { CHK(fam, K_FAM); OUT(o); if (size <= 0 || unit == 1) return InvalidParameter;
    gfont *f = mk(sizeof *f, K_FONT); f->fam = fam_new(fam->name); f->size = size; f->style = style; f->unit = unit; *o = f; return Ok; }
W64(gdiplus, GdipCloneFont, int, gfont *f, gfont **o) { CHK(f, K_FONT); OUT(o); return w_gdiplus_GdipCreateFont(f->fam, f->size, f->style, f->unit, o); }
W64(gdiplus, GdipDeleteFont, int, gfont *f) { CHK(f, K_FONT); w_gdiplus_GdipDeleteFontFamily(f->fam); f->kind = 0; free(f); return Ok; }
W64(gdiplus, GdipGetFamily, int, gfont *f, gfam **o) { CHK(f, K_FONT); OUT(o); *o = fam_new(f->fam->name); return Ok; }
W64(gdiplus, GdipGetFontStyle, int, gfont *f, int *s) { CHK(f, K_FONT); OUT(s); *s = f->style; return Ok; }
W64(gdiplus, GdipGetFontSize, int, gfont *f, float *s) { CHK(f, K_FONT); OUT(s); *s = f->size; return Ok; }
W64(gdiplus, GdipGetFontUnit, int, gfont *f, int *u) { CHK(f, K_FONT); OUT(u); *u = f->unit; return Ok; }
static float line_px(gfont *f, float dpi) { uint16_t m[4]; fam_metrics(f->fam, f->style, m); return em_px(f, dpi) * m[3] / m[0]; }
W64(gdiplus, GdipGetFontHeightGivenDPI, int, gfont *f, float dpi, float *h) { CHK(f, K_FONT); OUT(h); *h = line_px(f, dpi); return Ok; }
W64(gdiplus, GdipGetFontHeight, int, gfont *f, gg *g, float *h) { CHK(f, K_FONT); OUT(h); float px = line_px(f, 96); *h = g && g->kind == K_G ? px / pagef(g) : px; return Ok; }
/* LOGFONT (W: 92 bytes, A: 60): height, width, escapement, orientation, weight, italic, underline, strikeout, charset,
   4 precision/quality bytes, the face name */
static gfont *from_lf(const uint8_t *lf, int wide) { int32_t h, wt; memcpy(&h, lf, 4); memcpy(&wt, lf + 16, 4); CFStringRef nm;
    if (wide) nm = cfw((const uint16_t *)(lf + 28), -1); else { char b[33]; memcpy(b, lf + 28, 32); b[32] = 0; nm = CFStringCreateWithCString(0, b, kCFStringEncodingWindowsLatin1); }
    if (!CFStringGetLength(nm) || !family_exists(nm)) { CFRelease(nm); nm = CFStringCreateWithCString(0, "Microsoft Sans Serif", kCFStringEncodingUTF8); }
    gfont *f = mk(sizeof *f, K_FONT); f->fam = fam_new(nm); f->unit = 0; f->style = (wt >= 600 ? 1 : 0) | (lf[20] ? 2 : 0) | (lf[21] ? 4 : 0) | (lf[22] ? 8 : 0);
    if (h < 0) f->size = -h; else if (h > 0) { uint16_t m[4]; fam_metrics(f->fam, f->style, m); f->size = h * (float)m[0] / (m[1] + m[2]); } else f->size = 12;
    CFRelease(nm); return f; }
W64(gdiplus, GdipCreateFontFromLogfontW, int, gdc *dc, const uint8_t *lf, gfont **o) { OUT(o); (void)dc; if (!lf) return InvalidParameter; *o = from_lf(lf, 1); return Ok; }
W64(gdiplus, GdipCreateFontFromLogfontA, int, gdc *dc, const uint8_t *lf, gfont **o) { OUT(o); (void)dc; if (!lf) return InvalidParameter; *o = from_lf(lf, 0); return Ok; }
W64(gdiplus, GdipCreateFontFromDC, int, gdc *dc, gfont **o) { OUT(o); if (!dc) return InvalidParameter; gobj *g = dc->font ? dc->font : w64_uifont(); uint8_t lf[92] = {0};
    int32_t h = g && g->height ? (g->height > 0 ? -g->height : g->height) : -13, wt = g && g->weight ? g->weight : 400; memcpy(lf, &h, 4); memcpy(lf + 16, &wt, 4);
    if (g) { lf[20] = g->italic; lf[21] = g->under; memcpy(lf + 28, g->face, 64); } *o = from_lf(lf, 1); return Ok; }
W64(gdiplus, GdipGetLogFontW, int, gfont *f, gg *g, uint8_t *lf) { CHK(f, K_FONT); OUT(lf); memset(lf, 0, 92); float dpi = g && g->kind == K_G && g->img ? g->img->dpy : 96;
    int32_t h = -(int32_t)lroundf(em_px(f, dpi)), wt = f->style & 1 ? 700 : 400; memcpy(lf, &h, 4); memcpy(lf + 16, &wt, 4);
    lf[20] = f->style & 2 ? 1 : 0; lf[21] = f->style & 4 ? 1 : 0; lf[22] = f->style & 8 ? 1 : 0; lf[23] = 1; lf[26] = 5; put_w16(f->fam->name, (uint16_t *)(lf + 28), 32); return Ok; }
W64(gdiplus, GdipGetLogFontA, int, gfont *f, gg *g, uint8_t *lf) { uint8_t w[92]; int r = w_gdiplus_GdipGetLogFontW(f, g, w); if (r) return r; memcpy(lf, w, 28); for (int i = 0; i < 32; i++) lf[28 + i] = (uint8_t)((uint16_t *)(w + 28))[i]; return Ok; }

/* ---------------------------------------------------------------- string formats */
static gsf *sf_new(int flags) { gsf *s = mk(sizeof *s, K_SF); s->flags = flags; s->trim = 1; return s; }
W64(gdiplus, GdipCreateStringFormat, int, int flags, uint16_t lang, gsf **o) { OUT(o); gsf *s = sf_new(flags); s->lang = lang; *o = s; return Ok; }
/* the generic formats: Typographic has NoFitBlackBox | LineLimit | NoClip and no padding, trimming none */
W64(gdiplus, GdipStringFormatGetGenericDefault, int, gsf **o) { OUT(o); static gsf s; if (!s.kind) { s.kind = K_SF; s.trim = 1; s.stat = 1; } *o = &s; return Ok; }
W64(gdiplus, GdipStringFormatGetGenericTypographic, int, gsf **o) { OUT(o); static gsf s; if (!s.kind) { s.kind = K_SF; s.flags = 0x6004; s.trim = 0; s.stat = 2; } *o = &s; return Ok; }
W64(gdiplus, GdipCloneStringFormat, int, gsf *f, gsf **o) { CHK(f, K_SF); OUT(o); gsf *c = mk(sizeof *c, K_SF); *c = *f; c->stat = f->stat == 2 ? 3 : 0;
    if (f->ntab) { c->tabs = malloc(4 * f->ntab); memcpy(c->tabs, f->tabs, 4 * f->ntab); } if (f->nr) { c->ranges = malloc(8 * f->nr); memcpy(c->ranges, f->ranges, 8 * f->nr); } *o = c; return Ok; }
W64(gdiplus, GdipDeleteStringFormat, int, gsf *f) { CHK(f, K_SF); if (f->stat == 1 || f->stat == 2) return Ok; free(f->tabs); free(f->ranges); f->kind = 0; free(f); return Ok; }
#define SFINT(name, field) W64(gdiplus, GdipSetStringFormat##name, int, gsf *f, int v) { CHK(f, K_SF); f->field = v; return Ok; } \
    W64(gdiplus, GdipGetStringFormat##name, int, gsf *f, int *v) { CHK(f, K_SF); OUT(v); *v = f->field; return Ok; }
SFINT(Flags, flags) SFINT(Align, align) SFINT(LineAlign, line) SFINT(Trimming, trim) SFINT(HotkeyPrefix, hot)
W64(gdiplus, GdipSetStringFormatTabStops, int, gsf *f, float first, int n, const float *t) { CHK(f, K_SF); if (n < 0 || (n && !t)) return InvalidParameter; free(f->tabs); f->tabs = n ? malloc(4 * n) : 0; if (n) memcpy(f->tabs, t, 4 * n); f->ntab = n; f->tab0 = first; return Ok; }
W64(gdiplus, GdipGetStringFormatTabStopCount, int, gsf *f, int *n) { CHK(f, K_SF); OUT(n); *n = f->ntab; return Ok; }
W64(gdiplus, GdipGetStringFormatTabStops, int, gsf *f, int n, float *first, float *t) { CHK(f, K_SF); if (!first || !t) return InvalidParameter; *first = f->tab0; memcpy(t, f->tabs, 4 * (n < f->ntab ? n : f->ntab)); return Ok; }
W64(gdiplus, GdipSetStringFormatDigitSubstitution, int, gsf *f, uint16_t lang, int s) { CHK(f, K_SF); f->lang = lang; f->digit = s; return Ok; }
W64(gdiplus, GdipGetStringFormatDigitSubstitution, int, gsf *f, uint16_t *lang, int *s) { CHK(f, K_SF); if (lang) *lang = f->lang; if (s) *s = f->digit; return Ok; }
W64(gdiplus, GdipSetStringFormatMeasurableCharacterRanges, int, gsf *f, int n, const int32_t *r) { CHK(f, K_SF); if (n < 0 || n > 32 || (n && !r)) return n > 32 ? ValueOverflow : InvalidParameter; free(f->ranges); f->ranges = n ? malloc(8 * n) : 0; if (n) memcpy(f->ranges, r, 8 * n); f->nr = n; return Ok; }
W64(gdiplus, GdipGetStringFormatMeasurableCharacterRangeCount, int, gsf *f, int *n) { CHK(f, K_SF); OUT(n); *n = f->nr; return Ok; }

/* ---------------------------------------------------------------- text: layout with CoreText, drawn line by line */
typedef struct { CTLineRef line; CGFloat w; CFIndex start, len; } tline;
typedef struct { tline *l; int n; CGFloat em, asc, desc, lh, pad, width, height; CFStringRef shown; int hot; CTFontRef font; } layout_t;
static void layout_free(layout_t *L) { for (int i = 0; i < L->n; i++) CFRelease(L->l[i].line); free(L->l); if (L->shown) CFRelease(L->shown); if (L->font) CFRelease(L->font); }
/* the text as GDI+ lays it out in box (w or h 0 = unbounded): wrapping, line limit, trimming, the hotkey '&' */
static void lay(layout_t *L, const uint16_t *s, int n, gfont *f, gg *g, RF box, gsf *sf) {
    memset(L, 0, sizeof *L); L->hot = -1; if (n < 0) { n = 0; while (s[n]) n++; }
    int flags = sf ? sf->flags : 0, hot = sf ? sf->hot : 0, trim = sf ? sf->trim : 1, typo = sf && (sf->stat == 2 || sf->stat == 3);
    uint16_t *t = malloc(2 * (n + 1)); int k = 0;
    for (int i = 0; i < n; i++) { if (hot && s[i] == '&' && i + 1 < n) { i++; if (s[i] != '&' && hot == 1 && L->hot < 0) L->hot = k; } t[k++] = s[i]; }
    L->shown = CFStringCreateWithCharacters(0, t, k); free(t);
    L->em = em_px(f, 96) / (g ? pagef(g) : 1); L->font = ctfont(f->fam->name, f->style, L->em);
    L->asc = CTFontGetAscent(L->font); L->desc = CTFontGetDescent(L->font); L->lh = ceil(L->asc + L->desc + CTFontGetLeading(L->font));
    L->pad = typo ? 0 : L->em / 6;
    CFMutableAttributedStringRef a = CFAttributedStringCreateMutable(0, 0); CFAttributedStringReplaceString(a, CFRangeMake(0, 0), L->shown);
    CFIndex len = CFAttributedStringGetLength(a); CFAttributedStringSetAttribute(a, CFRangeMake(0, len), kCTFontAttributeName, L->font);
    CFAttributedStringSetAttribute(a, CFRangeMake(0, len), kCTForegroundColorFromContextAttributeName, kCFBooleanTrue);
    CTTypesetterRef ts = CTTypesetterCreateWithAttributedString(a);
    double wrapw = box.w > 0 && !(flags & 0x1000) ? box.w - 2 * L->pad : 1e7; if (wrapw < 1) wrapw = 1;
    int cap = 8; L->l = malloc(sizeof *L->l * cap);
    for (CFIndex at = 0; at < len;) {
        CFIndex c = CTTypesetterSuggestLineBreak(ts, at, wrapw); if (c <= 0) c = 1;
        CFIndex e = c; while (e > 0 && at + e - 1 < len) { UniChar u = CFStringGetCharacterAtIndex(L->shown, at + e - 1); if (u == '\n' || u == '\r') e--; else break; }
        if (L->n == cap) { cap *= 2; L->l = realloc(L->l, sizeof *L->l * cap); }
        CTLineRef ln = CTTypesetterCreateLine(ts, CFRangeMake(at, e)); tline *tl = &L->l[L->n++]; tl->line = ln; tl->start = at; tl->len = e;
        tl->w = CTLineGetTypographicBounds(ln, 0, 0, 0) - ((flags & 0x800) ? 0 : CTLineGetTrailingWhitespaceWidth(ln)); at += c;
    }
    if (!L->n) { L->l[0].line = CTLineCreateWithAttributedString(a); L->l[0].w = 0; L->l[0].start = 0; L->l[0].len = 0; L->n = 1; }
    /* the lines that fit: LineLimit keeps only whole lines, otherwise a partly visible last line stays */
    if (box.h > 0) { int fit = (int)floor((box.h + .001) / L->lh); if (!(flags & 0x2000) && fit * L->lh < box.h) fit++; if (fit < 1 && !(flags & 0x2000)) fit = 1;
        if (fit < L->n) { for (int i = fit; i < L->n; i++) CFRelease(L->l[i].line); L->n = fit < 0 ? 0 : fit;
            if (L->n && trim >= 3) { tline *tl = &L->l[L->n - 1]; CFAttributedStringRef el = CFAttributedStringCreate(0, CFSTR("…"), (CFDictionaryRef)@{(id)kCTFontAttributeName: (id)L->font, (id)kCTForegroundColorFromContextAttributeName: @YES});
                CTLineRef ell = CTLineCreateWithAttributedString(el); CTLineRef whole = CTTypesetterCreateLine(ts, CFRangeMake(tl->start, len - tl->start));
                CTLineRef tr = CTLineCreateTruncatedLine(whole, box.w > 0 ? box.w - 2 * L->pad : tl->w, kCTLineTruncationEnd, ell);
                if (tr) { CFRelease(tl->line); tl->line = tr; tl->w = CTLineGetTypographicBounds(tr, 0, 0, 0); } CFRelease(whole); CFRelease(ell); CFRelease(el); } } }
    /* a line wider than the box without wrapping: trimmed with an ellipsis when asked */
    if (box.w > 0 && trim >= 3) for (int i = 0; i < L->n; i++) if (L->l[i].w > box.w - 2 * L->pad) {
        CFAttributedStringRef el = CFAttributedStringCreate(0, CFSTR("…"), (CFDictionaryRef)@{(id)kCTFontAttributeName: (id)L->font, (id)kCTForegroundColorFromContextAttributeName: @YES});
        CTLineRef ell = CTLineCreateWithAttributedString(el); CTLineRef tr = CTLineCreateTruncatedLine(L->l[i].line, box.w - 2 * L->pad, trim == 5 ? kCTLineTruncationMiddle : kCTLineTruncationEnd, ell);
        if (tr) { CFRelease(L->l[i].line); L->l[i].line = tr; L->l[i].w = CTLineGetTypographicBounds(tr, 0, 0, 0); } CFRelease(ell); CFRelease(el); }
    for (int i = 0; i < L->n; i++) if (L->l[i].w > L->width) L->width = L->l[i].w;
    L->width += L->width > 0 || len ? 2 * L->pad : 0; L->height = L->n * L->lh;
    CFRelease(ts); CFRelease(a);
}
static CGFloat line_x(layout_t *L, int i, RF box, gsf *sf) { int al = sf ? sf->align : 0; CGFloat w = box.w > 0 ? box.w : L->width, x = box.x + L->pad;
    return al == 1 ? box.x + (w - L->l[i].w) / 2 : al == 2 ? box.x + w - L->pad - L->l[i].w : x; }
static CGFloat top_y(layout_t *L, RF box, gsf *sf) { int al = sf ? sf->line : 0; return box.h > 0 && al == 1 ? box.y + (box.h - L->height) / 2 : box.h > 0 && al == 2 ? box.y + box.h - L->height : box.y; }
W64(gdiplus, GdipDrawString, int, gg *g, const uint16_t *s, int n, gfont *f, const RF *box, gsf *sf, gbr *b) {
    CHK(g, K_G); CHK(f, K_FONT); CHK(b, K_BR); if (!s || !box) return InvalidParameter; if (sf && sf->kind != K_SF) sf = 0;
    layout_t *L = calloc(1, sizeof *L); RF bx = *box; lay(L, s, n, f, g, bx, sf); int flags = sf ? sf->flags : 0, style = f->style;
    CGRect dev = CGRectApplyAffineTransform(CGRectMake(bx.x - L->em, top_y(L, bx, sf) - L->em, (bx.w > 0 ? bx.w : L->width) + 2 * L->em, (bx.h > 0 ? fmax(bx.h, L->height) : L->height) + 2 * L->em), devxf(g));
    render(g, dev, 0, ^(CGContextRef c) {
        if (bx.w > 0 && bx.h > 0 && !(flags & 0x4000)) CGContextClipToRect(c, CGRectMake(bx.x, bx.y, bx.w, bx.h));
        CGContextSetShouldAntialias(c, true); CGContextSetTextMatrix(c, CGAffineTransformMakeScale(1, -1));
        if (b->type == 0) fillc(c, b->c[0]); else fillc(c, b->c[0] ? b->c[0] : 0xff000000u);
        CGFloat y = top_y(L, bx, sf);
        for (int i = 0; i < L->n; i++) { CGFloat x = line_x(L, i, bx, sf), base = y + i * L->lh + L->asc;
            CGContextSetTextPosition(c, x, base); CTLineDraw(L->l[i].line, c);
            if (style & 12) { CGFloat th = fmax(1, L->em / 14); if (style & 4) CGContextFillRect(c, CGRectMake(x, base + L->desc / 2, L->l[i].w, th)); if (style & 8) CGContextFillRect(c, CGRectMake(x, base - L->asc / 3, L->l[i].w, th)); }
            if (L->hot >= L->l[i].start && L->hot < L->l[i].start + L->l[i].len) { CGFloat a0 = CTLineGetOffsetForStringIndex(L->l[i].line, L->hot, 0), a1 = CTLineGetOffsetForStringIndex(L->l[i].line, L->hot + 1, 0);
                CGContextFillRect(c, CGRectMake(x + a0, base + L->desc / 2, a1 - a0, fmax(1, L->em / 14))); } }
    });
    layout_free(L); free(L); return Ok; }
W64(gdiplus, GdipMeasureString, int, gg *g, const uint16_t *s, int n, gfont *f, const RF *box, gsf *sf, RF *out, int *fitted, int *lines) {
    CHK(g, K_G); CHK(f, K_FONT); if (!s || !box || !out) return InvalidParameter; if (sf && sf->kind != K_SF) sf = 0;
    layout_t L; lay(&L, s, n, f, g, *box, sf); CGFloat w = L.width, h = L.height; if (box->w > 0 && w > box->w) w = box->w; if (box->h > 0 && h > box->h) h = box->h;
    RF b = *box; out->x = b.w > 0 && sf && sf->align ? (sf->align == 1 ? b.x + (b.w - w) / 2 : b.x + b.w - w) : b.x; out->y = top_y(&L, b, sf); out->w = w; out->h = h;
    if (fitted) { int k = 0; for (int i = 0; i < L.n; i++) k = (int)(L.l[i].start + L.l[i].len); int len = n < 0 ? 0 : n; if (n < 0) while (s[len]) len++; *fitted = L.n && k >= (int)CFStringGetLength(L.shown) ? len : k; }
    if (lines) *lines = L.n; layout_free(&L); return Ok; }
W64(gdiplus, GdipMeasureCharacterRanges, int, gg *g, const uint16_t *s, int n, gfont *f, const RF *box, gsf *sf, int cnt, greg **regs) {
    CHK(g, K_G); CHK(f, K_FONT); CHK(sf, K_SF); if (!s || !box || !regs || cnt < sf->nr) return InvalidParameter;
    layout_t L; lay(&L, s, n, f, g, *box, sf); CGFloat y = top_y(&L, *box, sf);
    for (int r = 0; r < sf->nr; r++) { CHK(regs[r], K_REG); reg_set(regs[r], reg_new(0)); int a = sf->ranges[2 * r], len = sf->ranges[2 * r + 1];
        for (int i = 0; i < L.n; i++) { CFIndex s0 = L.l[i].start, s1 = s0 + L.l[i].len; int lo = a > s0 ? a : (int)s0, hi = a + len < s1 ? a + len : (int)s1; if (lo >= hi) continue;
            CGFloat x = line_x(&L, i, *box, sf), x0 = CTLineGetOffsetForStringIndex(L.l[i].line, lo, 0), x1 = CTLineGetOffsetForStringIndex(L.l[i].line, hi, 0);
            greg *q = reg_rect(x + x0, y + i * L.lh, x1 - x0, L.lh); if (regs[r]->t == 0) reg_set(regs[r], q); else reg_combine(regs[r], q, 2); } }
    layout_free(&L); return Ok; }
W64(gdiplus, GdipAddPathString, int, gpath *p, const uint16_t *s, int n, gfam *fam, int style, float em, const RF *box, gsf *sf) {
    CHK(p, K_PATH); CHK(fam, K_FAM); if (!s || !box) return InvalidParameter; if (sf && sf->kind != K_SF) sf = 0;
    gfont f = {K_FONT, fam, em, style, 0}; layout_t L; lay(&L, s, n, &f, 0, *box, sf); CGFloat y = top_y(&L, *box, sf);
    for (int i = 0; i < L.n; i++) { CGFloat x = line_x(&L, i, *box, sf), base = y + i * L.lh + L.asc; CFArrayRef runs = CTLineGetGlyphRuns(L.l[i].line);
        for (CFIndex r = 0; r < CFArrayGetCount(runs); r++) { CTRunRef run = CFArrayGetValueAtIndex(runs, r); CTFontRef rf = CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName); CFIndex gn = CTRunGetGlyphCount(run);
            CGGlyph *gl = malloc(sizeof *gl * gn); CGPoint *pos = malloc(sizeof *pos * gn); CTRunGetGlyphs(run, CFRangeMake(0, 0), gl); CTRunGetPositions(run, CFRangeMake(0, 0), pos);
            for (CFIndex k = 0; k < gn; k++) { CGAffineTransform m = CGAffineTransformMake(1, 0, 0, -1, x + pos[k].x, base - pos[k].y); CGPathRef gp = CTFontCreatePathForGlyph(rf ? rf : L.font, gl[k], &m); if (gp) { CGPathApply(gp, p, cg_to_path); CGPathRelease(gp); } }
            free(gl); free(pos); } }
    p->fill = 1; layout_free(&L); return Ok; }
W64(gdiplus, GdipAddPathStringI, int, gpath *p, const uint16_t *s, int n, gfam *fam, int style, float em, const RI *box, gsf *sf) { if (!box) return InvalidParameter; RF f = {box->x, box->y, box->w, box->h}; return w_gdiplus_GdipAddPathString(p, s, n, fam, style, em, &f, sf); }
W64(gdiplus, GdipDrawDriverString, int, gg *g, const uint16_t *s, int n, gfont *f, gbr *b, const PF *pos, int flags, gmat *m) { CHK(g, K_G); CHK(f, K_FONT); if (!s || !pos) return InvalidParameter; (void)m;
    /* glyph indices are Windows font indices, not Mac ones: drawn as characters at the first position */
    if (flags & 1) return NotImplemented; RF box = {pos[0].x, pos[0].y, 0, 0}; layout_t L; lay(&L, s, n, f, g, box, 0); box.y -= L.asc; box.x -= L.pad; layout_free(&L);
    return w_gdiplus_GdipDrawString(g, s, n, f, &box, 0, b); }
W64(gdiplus, GdipMeasureDriverString, int, gg *g, const uint16_t *s, int n, gfont *f, const PF *pos, int flags, gmat *m, RF *out) { CHK(g, K_G); CHK(f, K_FONT); if (!s || !pos || !out) return InvalidParameter; (void)flags; (void)m;
    layout_t L; RF box = {0, 0, 0, 0}; lay(&L, s, n, f, g, box, 0); out->x = pos[0].x; out->y = pos[0].y - L.asc; out->w = L.width - 2 * L.pad; out->h = L.lh; layout_free(&L); return Ok; }

/* ---------------------------------------------------------------- the rest */
W64(gdiplus, GdipGetNearestColor, int, gg *g, uint32_t *c) { CHK(g, K_G); (void)c; return Ok; }
W64(gdiplus, GdipCreateHalftonePalette, void *, void) { return 0; }
W64(gdiplus, GdipComment, int, gg *g, uint32_t n, const uint8_t *d) { CHK(g, K_G); (void)n; (void)d; return Ok; }
W64(gdiplus, GdipGraphicsSetAbort, int, gg *g, void *a) { CHK(g, K_G); (void)a; return Ok; }

/* ---- images: validation (System.Drawing calls it on every image it reads; ours are decoded up front), cached bitmaps */
W64(gdiplus, GdipImageForceValidation, int, gimg *m) { CHK(m, K_IMG); return Ok; }
enum { K_CBMP = 0x67706780, K_ITER, K_CAP };
typedef struct { uint32_t kind; gimg *img; } gcbmp;
W64(gdiplus, GdipCreateCachedBitmap, int, gimg *b, gg *g, gcbmp **o) { CHK(b, K_IMG); CHK(g, K_G); OUT(o); gimg *c = 0; int r = w_gdiplus_GdipCloneImage(b, &c); if (r) return r; gcbmp *x = mk(sizeof *x, K_CBMP); x->img = c; *o = x; return Ok; }
W64(gdiplus, GdipDeleteCachedBitmap, int, gcbmp *c) { CHK(c, K_CBMP); w_gdiplus_GdipDisposeImage(c->img); c->kind = 0; free(c); return Ok; }
W64(gdiplus, GdipDrawCachedBitmap, int, gg *g, gcbmp *c, int x, int y) { CHK(c, K_CBMP); return w_gdiplus_GdipDrawImageI(g, c->img, x, y); }

/* ---- path iterators: subpaths (a start point to the next), runs of one segment type, and marker sections */
typedef struct { uint32_t kind; int n, sub, typ, mark; PF *pt; uint8_t *ty; } giter;
W64(gdiplus, GdipCreatePathIter, int, giter **o, gpath *p) { OUT(o); if (p && p->kind != K_PATH) return InvalidParameter; giter *it = mk(sizeof *it, K_ITER); if (p && p->n) { it->n = p->n; it->pt = malloc(sizeof *it->pt * p->n); it->ty = malloc(p->n); memcpy(it->pt, p->pt, sizeof *it->pt * p->n); memcpy(it->ty, p->ty, p->n); } *o = it; return Ok; }
W64(gdiplus, GdipDeletePathIter, int, giter *it) { CHK(it, K_ITER); free(it->pt); free(it->ty); it->kind = 0; free(it); return Ok; }
W64(gdiplus, GdipPathIterGetCount, int, giter *it, int *c) { CHK(it, K_ITER); OUT(c); *c = it->n; return Ok; }
W64(gdiplus, GdipPathIterGetSubpathCount, int, giter *it, int *c) { CHK(it, K_ITER); OUT(c); int k = 0; for (int i = 0; i < it->n; i++) if ((it->ty[i] & 7) == 0) k++; *c = k; return Ok; }
W64(gdiplus, GdipPathIterHasCurve, int, giter *it, int *b) { CHK(it, K_ITER); OUT(b); *b = 0; for (int i = 0; i < it->n; i++) if ((it->ty[i] & 7) == 3) *b = 1; return Ok; }
W64(gdiplus, GdipPathIterRewind, int, giter *it) { CHK(it, K_ITER); it->sub = it->typ = it->mark = 0; return Ok; }
static int sub_end(giter *it, int s) { int e = s + 1; while (e < it->n && (it->ty[e] & 7) != 0) e++; return e - 1; }
W64(gdiplus, GdipPathIterNextSubpath, int, giter *it, int *c, int *s, int *e, int *closed) { CHK(it, K_ITER); OUT(c); if (it->sub >= it->n) { *c = 0; if (s) *s = 0; if (e) *e = 0; if (closed) *closed = 0; return Ok; } int a = it->sub, b = sub_end(it, a); *c = b - a + 1; if (s) *s = a; if (e) *e = b; if (closed) *closed = (it->ty[b] & 0x80) != 0; it->typ = a; it->sub = b + 1; return Ok; }   /* NextPathType walks the subpath just returned */
W64(gdiplus, GdipPathIterNextSubpathPath, int, giter *it, int *c, gpath *p, int *closed) { CHK(it, K_ITER); OUT(c); int s, e; w_gdiplus_GdipPathIterNextSubpath(it, c, &s, &e, closed); if (p && p->kind == K_PATH) { p->n = 0; p->newfig = 1; for (int i = s; *c && i <= e; i++) path_put(p, it->pt[i].x, it->pt[i].y, it->ty[i]); } return Ok; }
W64(gdiplus, GdipPathIterNextPathType, int, giter *it, int *c, uint8_t *t, int *s, int *e) { CHK(it, K_ITER); OUT(c); int lo = it->typ, end = it->sub ? it->sub - 1 : -1; if (end < 0 || lo >= end) { *c = 0; return Ok; } int k = lo + 1, ty = it->ty[k] & 7; while (k + 1 <= end && (it->ty[k + 1] & 7) == ty) k++; *c = k - lo + 1; if (t) *t = ty; if (s) *s = lo; if (e) *e = k; it->typ = k; return Ok; }
W64(gdiplus, GdipPathIterNextMarker, int, giter *it, int *c, int *s, int *e) { CHK(it, K_ITER); OUT(c); if (it->mark >= it->n) { *c = 0; return Ok; } int a = it->mark, b = a; while (b < it->n - 1 && !(it->ty[b] & 0x20)) b++; *c = b - a + 1; if (s) *s = a; if (e) *e = b; it->mark = b + 1; return Ok; }
W64(gdiplus, GdipPathIterNextMarkerPath, int, giter *it, int *c, gpath *p) { CHK(it, K_ITER); OUT(c); int s = 0, e = 0; w_gdiplus_GdipPathIterNextMarker(it, c, &s, &e); if (p && p->kind == K_PATH) { p->n = 0; p->newfig = 1; for (int i = s; *c && i <= e; i++) path_put(p, it->pt[i].x, it->pt[i].y, it->ty[i]); } return Ok; }
W64(gdiplus, GdipPathIterCopyData, int, giter *it, int *c, PF *pt, uint8_t *ty, int s, int e) { CHK(it, K_ITER); OUT(c); *c = 0; if (s < 0 || e >= it->n || s > e) return Ok; for (int i = s; i <= e; i++) { if (pt) pt[i - s] = it->pt[i]; if (ty) ty[i - s] = it->ty[i]; } *c = e - s + 1; return Ok; }
W64(gdiplus, GdipPathIterEnumerate, int, giter *it, int *c, PF *pt, uint8_t *ty, int n) { CHK(it, K_ITER); OUT(c); int k = n < it->n ? n : it->n; return w_gdiplus_GdipPathIterCopyData(it, c, pt, ty, 0, k - 1); }

/* ---- custom line caps: kept with every setting a program reads back; a pen draws them as its flat end (pen.m note) */
typedef struct { uint32_t kind; int type, base, sc, ec, join, fill; float inset, scale, h, w, mid; gpath *fp, *sp; } gcap;
static gpath *path_dup(gpath *q) { if (!q || q->kind != K_PATH) return 0; gpath *p = path_new(q->fill); for (int i = 0; i < q->n; i++) path_put(p, q->pt[i].x, q->pt[i].y, q->ty[i]); return p; }
W64(gdiplus, GdipCreateCustomLineCap, int, gpath *f, gpath *st, int base, float inset, gcap **o) { OUT(o); gcap *c = mk(sizeof *c, K_CAP); c->base = base; c->inset = inset; c->scale = 1; c->fp = path_dup(f); c->sp = path_dup(st); *o = c; return Ok; }
W64(gdiplus, GdipCreateAdjustableArrowCap, int, float h, float w, int fill, gcap **o) { OUT(o); gcap *c = mk(sizeof *c, K_CAP); c->type = 1; c->h = h; c->w = w; c->fill = fill; c->base = 3; c->scale = 1; *o = c; return Ok; }
W64(gdiplus, GdipCloneCustomLineCap, int, gcap *c, gcap **o) { CHK(c, K_CAP); OUT(o); gcap *d = mk(sizeof *d, K_CAP); *d = *c; d->fp = path_dup(c->fp); d->sp = path_dup(c->sp); *o = d; return Ok; }
W64(gdiplus, GdipDeleteCustomLineCap, int, gcap *c) { CHK(c, K_CAP); path_free(c->fp); path_free(c->sp); c->kind = 0; free(c); return Ok; }
W64(gdiplus, GdipGetCustomLineCapType, int, gcap *c, int *t) { CHK(c, K_CAP); OUT(t); *t = c->type; return Ok; }
W64(gdiplus, GdipGetCustomLineCapBaseCap, int, gcap *c, int *v) { CHK(c, K_CAP); OUT(v); *v = c->base; return Ok; }
W64(gdiplus, GdipSetCustomLineCapBaseCap, int, gcap *c, int v) { CHK(c, K_CAP); c->base = v; return Ok; }
W64(gdiplus, GdipGetCustomLineCapBaseInset, int, gcap *c, float *v) { CHK(c, K_CAP); OUT(v); *v = c->inset; return Ok; }
W64(gdiplus, GdipSetCustomLineCapBaseInset, int, gcap *c, float v) { CHK(c, K_CAP); c->inset = v; return Ok; }
W64(gdiplus, GdipGetCustomLineCapStrokeCaps, int, gcap *c, int *s, int *e) { CHK(c, K_CAP); if (s) *s = c->sc; if (e) *e = c->ec; return Ok; }
W64(gdiplus, GdipSetCustomLineCapStrokeCaps, int, gcap *c, int s, int e) { CHK(c, K_CAP); c->sc = s; c->ec = e; return Ok; }
W64(gdiplus, GdipGetCustomLineCapStrokeJoin, int, gcap *c, int *v) { CHK(c, K_CAP); OUT(v); *v = c->join; return Ok; }
W64(gdiplus, GdipSetCustomLineCapStrokeJoin, int, gcap *c, int v) { CHK(c, K_CAP); c->join = v; return Ok; }
W64(gdiplus, GdipGetCustomLineCapWidthScale, int, gcap *c, float *v) { CHK(c, K_CAP); OUT(v); *v = c->scale; return Ok; }
W64(gdiplus, GdipSetCustomLineCapWidthScale, int, gcap *c, float v) { CHK(c, K_CAP); c->scale = v; return Ok; }
W64(gdiplus, GdipGetAdjustableArrowCapHeight, int, gcap *c, float *v) { CHK(c, K_CAP); OUT(v); *v = c->h; return Ok; }
W64(gdiplus, GdipSetAdjustableArrowCapHeight, int, gcap *c, float v) { CHK(c, K_CAP); c->h = v; return Ok; }
W64(gdiplus, GdipGetAdjustableArrowCapWidth, int, gcap *c, float *v) { CHK(c, K_CAP); OUT(v); *v = c->w; return Ok; }
W64(gdiplus, GdipSetAdjustableArrowCapWidth, int, gcap *c, float v) { CHK(c, K_CAP); c->w = v; return Ok; }
W64(gdiplus, GdipGetAdjustableArrowCapMiddleInset, int, gcap *c, float *v) { CHK(c, K_CAP); OUT(v); *v = c->mid; return Ok; }
W64(gdiplus, GdipSetAdjustableArrowCapMiddleInset, int, gcap *c, float v) { CHK(c, K_CAP); c->mid = v; return Ok; }
W64(gdiplus, GdipGetAdjustableArrowCapFillState, int, gcap *c, int *v) { CHK(c, K_CAP); OUT(v); *v = c->fill; return Ok; }
W64(gdiplus, GdipSetAdjustableArrowCapFillState, int, gcap *c, int v) { CHK(c, K_CAP); c->fill = v; return Ok; }

/* ---- metafiles (EMF/WMF records) and bitmaps from Win32 resources: not built yet. GDI+'s own NotImplemented status,
   so a program that uses one fails with that name instead of drawing nothing */
#define GNOTYET(n) W64(gdiplus, n, int, void *a) { (void)a; return NotImplemented; }
GNOTYET(GdipCreateBitmapFromResource) GNOTYET(GdipCreateMetafileFromEmf) GNOTYET(GdipCreateMetafileFromFile)
GNOTYET(GdipCreateMetafileFromStream) GNOTYET(GdipCreateMetafileFromWmf) GNOTYET(GdipGetHemfFromMetafile)
GNOTYET(GdipGetMetafileHeaderFromEmf) GNOTYET(GdipGetMetafileHeaderFromFile) GNOTYET(GdipGetMetafileHeaderFromMetafile)
GNOTYET(GdipGetMetafileHeaderFromStream) GNOTYET(GdipGetMetafileHeaderFromWmf) GNOTYET(GdipPlayMetafileRecord)
GNOTYET(GdipRecordMetafile) GNOTYET(GdipRecordMetafileFileName) GNOTYET(GdipRecordMetafileFileNameI) GNOTYET(GdipRecordMetafileI)
GNOTYET(GdipRecordMetafileStream) GNOTYET(GdipRecordMetafileStreamI)
GNOTYET(GdipEnumerateMetafileDestPoint) GNOTYET(GdipEnumerateMetafileDestPointI) GNOTYET(GdipEnumerateMetafileDestPoints)
GNOTYET(GdipEnumerateMetafileDestPointsI) GNOTYET(GdipEnumerateMetafileDestRect) GNOTYET(GdipEnumerateMetafileDestRectI)
GNOTYET(GdipEnumerateMetafileSrcRectDestPoint) GNOTYET(GdipEnumerateMetafileSrcRectDestPointI) GNOTYET(GdipEnumerateMetafileSrcRectDestPoints)
GNOTYET(GdipEnumerateMetafileSrcRectDestPointsI) GNOTYET(GdipEnumerateMetafileSrcRectDestRect) GNOTYET(GdipEnumerateMetafileSrcRectDestRectI)
#endif
