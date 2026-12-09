/* Selftest for w64/wpfgfx_draw.c: a Window + Grid + Button scene sent through the real milcore transport the way
   PresentationCore's DUCE sends it (packets at the managed side's byte offsets, colours as scRGB, render data as
   {Size, Id} records), drawn by the engine, presented through a stand-in DC, recorded, replayed offline into a PNG and
   compared pixel for pixel.

     clang -DDAISY_MANAGED -fsanitize=address -g -O0 -I w64 tests/wpf/render_test.c w64/wpfgfx_draw.c w64/wpfgfx_chan.c \
       w64/wpfgfx.c w64/wic.c w64/dwrite.c w64/wpfclass.c -framework CoreFoundation -framework CoreGraphics -framework CoreText -framework ImageIO -o build/wpf/render_test
     build/wpf/render_test build/wpf/scene      (writes scene.milrec, scene-live.png and the replayed PNG) */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int32_t HR;
typedef struct { uint32_t a; uint16_t b, c; uint8_t d[8]; } G;
HR w_wpfgfx_cor3_WgxConnection_Create(int32_t, void **);
HR w_wpfgfx_cor3_MilConnection_CreateChannel(void *, void *, void **);
HR w_wpfgfx_cor3_MilConnection_DestroyChannel(void *);
HR w_wpfgfx_cor3_MilChannel_BeginCommand(void *, const void *, uint32_t, uint32_t);
HR w_wpfgfx_cor3_MilChannel_AppendCommandData(void *, const void *, uint32_t);
HR w_wpfgfx_cor3_MilChannel_EndCommand(void *);
HR w_wpfgfx_cor3_MilResource_SendCommand(const void *, uint32_t, int32_t, void *);
HR w_wpfgfx_cor3_MilComposition_SyncFlush(void *);
HR w_wpfgfx_cor3_MilResource_CreateOrAddRefOnChannel(void *, uint32_t, uint32_t *);
HR w_wpfgfx_cor3_MilResource_SendCommandBitmapSource(uint32_t, void *, void *);
uint32_t w_wpfgfx_cor3_MILRelease(void *);
HR w_windowscodecs_WICCreateImagingFactory_Proxy(uint32_t, void **);
HR w_windowscodecs_IWICImagingFactory_CreateBitmapFromMemory_Proxy(void *, uint32_t, uint32_t, const G *, uint32_t, uint32_t, const void *, void **);
HR w_windowscodecs_WICConvertBitmapSource(const G *, void *, void **);
void wpfgfx_record_reset(void);
uint32_t wpfgfx_channel_id(void *);
int wpfgfx_render(uint32_t, uint32_t, uint8_t **, int *, int *);
int wpfgfx_write_png(const char *, const uint8_t *, int, int);
int wpfgfx_replay(const char *, const char *);

/* the layer around the engine, as the test's stand-ins: user32's DC for the window, GDI's w64_argb, WIC by name */
static int dc_gets, argb_calls, argb_w, argb_h; static uint32_t argb_px; static void *dc_for;
static void *f_getdc(void *hwnd) { dc_gets++; dc_for = hwnd; return (void *)0xdc; }
static int32_t f_reldc(void *hwnd, void *dc) { return 1; }
void w64_argb(void *dc, int x, int y, int w, int h, const uint32_t *px, int sw, int sh, int grey) {
    argb_calls++; argb_w = w; argb_h = h; argb_px = px[(size_t)60 * sw + 60];   /* the button's face */
}
int g_present = 0;
void *w64_native_fn(const char *dll, const char *n) {
    if (!strcmp(n, "WICConvertBitmapSource")) return w_windowscodecs_WICConvertBitmapSource;
    if (g_present && !strcmp(n, "GetDC")) return f_getdc;
    if (g_present && !strcmp(n, "ReleaseDC")) return f_reldc;
    return 0;
}
int w64_hpath(const char *w, char *o, int n) { return 0; }

static int ok, bad;
static void arm(const char *name, int cond, const char *fmt, ...) {
    char got[256]; va_list ap; va_start(ap, fmt); vsnprintf(got, sizeof got, fmt, ap); va_end(ap);
    printf("%s %s (got %s)\n", cond ? "ok  " : "FAIL", name, got); if (cond) ok++; else bad++;
}

/* System.Windows.Media.Color.sRgbToScRgb: what Color.ScR returns for a colour made from bytes */
static float sc(uint8_t b) { float v = b / 255.0f; if (!(v > 0.0)) return 0; if (v <= 0.04045) return v / 12.92f; if (v < 1.0f) return (float)pow((v + 0.055) / 1.055, 2.4); return 1; }
typedef struct { float r, g, b, a; } C4;
static C4 col(uint32_t argb) { return (C4){sc(argb >> 16 & 255), sc(argb >> 8 & 255), sc(argb & 255), (argb >> 24) / 255.0f}; }

static void *ch;
static void put(uint8_t *p, int o, const void *v, int n) { memcpy(p + o, v, n); }
static void pu(uint8_t *p, int o, uint32_t v) { put(p, o, &v, 4); }
static void pd(uint8_t *p, int o, double v) { put(p, o, &v, 8); }
static uint32_t res(uint32_t type) { uint32_t h = 0; w_wpfgfx_cor3_MilResource_CreateOrAddRefOnChannel(ch, type, &h); return h; }
static void send(const void *p, uint32_t n) { HR hr = w_wpfgfx_cor3_MilResource_SendCommand(p, n, 0, ch); if (hr) printf("send %x failed %08x\n", *(uint32_t *)p, hr); }
enum { T_VISUAL = 39, T_RENDERDATA = 43, T_HWNDTARGET = 46, T_TRANSLATE = 62, T_SCALE = 63, T_MATRIX = 66, T_RECTGEOM = 69, T_PATHGEOM = 73,
       T_SOLID = 75, T_LINEAR = 76, T_RADIAL = 77, T_PEN = 85, T_BITMAPSOURCE = 95 };

/* MILCMD_SOLIDCOLORBRUSH: 48 bytes */
static uint32_t solid(uint32_t argb) {
    uint32_t h = res(T_SOLID); uint8_t p[48] = {0}; C4 c = col(argb);
    pu(p, 0, 0x7e); pu(p, 4, h); pd(p, 8, 1.0); put(p, 16, &c, 16); send(p, 48); return h;
}
/* MILCMD_LINEARGRADIENTBRUSH (84) / RADIALGRADIENTBRUSH (108) + MIL_GRADIENTSTOP {double, MilColorF} each */
static uint32_t gradient(int radial, uint32_t c0, uint32_t c1, double x0, double y0, double x1, double y1) {
    uint32_t h = res(radial ? T_RADIAL : T_LINEAR); uint8_t p[108] = {0}; int head = radial ? 108 : 84, base = radial ? 76 : 60;
    pu(p, 0, radial ? 0x80 : 0x7f); pu(p, 4, h); pd(p, 8, 1.0);
    if (radial) { pd(p, 16, 0.5); pd(p, 24, 0.5); pd(p, 32, 0.5); pd(p, 40, 0.5); pd(p, 48, 0.5); pd(p, 56, 0.5); }
    else { pd(p, 16, x0); pd(p, 24, y0); pd(p, 32, x1); pd(p, 40, y1); }
    pu(p, base, 1); pu(p, base + 4, 1); pu(p, base + 8, 0); pu(p, base + 12, 48);   /* sRGB interpolation, relative, pad, 2 stops */
    uint8_t st[48] = {0}; C4 a = col(c0), b = col(c1); pd(st, 0, 0); put(st, 8, &a, 16); pd(st, 24, 1); put(st, 32, &b, 16);
    w_wpfgfx_cor3_MilChannel_BeginCommand(ch, p, head, 48); w_wpfgfx_cor3_MilChannel_AppendCommandData(ch, st, 48); w_wpfgfx_cor3_MilChannel_EndCommand(ch);
    return h;
}
static uint32_t pen(uint32_t brush, double w) {   /* MILCMD_PEN: 52 bytes, flat caps, miter join, limit 10 */
    uint32_t h = res(T_PEN); uint8_t p[52] = {0}; pu(p, 0, 0x86); pu(p, 4, h); pd(p, 8, w); pd(p, 16, 10); pu(p, 24, brush); send(p, 52); return h;
}
static uint32_t translate(double x, double y) { uint32_t h = res(T_TRANSLATE); uint8_t p[32] = {0}; pu(p, 0, 0x73); pu(p, 4, h); pd(p, 8, x); pd(p, 16, y); send(p, 32); return h; }
static uint32_t scale(double sx, double sy) { uint32_t h = res(T_SCALE); uint8_t p[56] = {0}; pu(p, 0, 0x74); pu(p, 4, h); pd(p, 8, sx); pd(p, 16, sy); send(p, 56); return h; }
static uint32_t rectgeom(double x, double y, double w, double hh) {   /* MILCMD_RECTANGLEGEOMETRY: 72 bytes */
    uint32_t h = res(T_RECTGEOM); uint8_t p[72] = {0}; pu(p, 0, 0x79); pu(p, 4, h); pd(p, 24, x); pd(p, 32, y); pd(p, 40, w); pd(p, 48, hh); send(p, 72); return h;
}
/* a closed triangle: MIL_PATHGEOMETRY + one MIL_PATHFIGURE + one MIL_SEGMENT_POLY (PolyLine) with two points */
static uint32_t triangle(double x0, double y0, double x1, double y1, double x2, double y2) {
    uint32_t h = res(T_PATHGEOM); uint8_t hd[20] = {0}, f[48 + 40 + 16 + 32] = {0};
    pu(f, 0, sizeof f); pu(f, 40, 1);                                     /* geometry: size, figure count */
    pu(f, 48 + 4, 4 | 8); pu(f, 48 + 8, 1); pu(f, 48 + 12, 40 + 16 + 32); pd(f, 48 + 16, x0); pd(f, 48 + 24, y0);   /* closed, fillable */
    pu(f, 88, 5); pu(f, 88 + 12, 2); pd(f, 104, x1); pd(f, 112, y1); pd(f, 120, x2); pd(f, 128, y2);
    pu(hd, 0, 0x7d); pu(hd, 4, h); pu(hd, 12, 1); pu(hd, 16, sizeof f);   /* FillRule Nonzero */
    w_wpfgfx_cor3_MilChannel_BeginCommand(ch, hd, 20, sizeof f); w_wpfgfx_cor3_MilChannel_AppendCommandData(ch, f, sizeof f); w_wpfgfx_cor3_MilChannel_EndCommand(ch);
    return h;
}
/* render data: records {int Size; MILCMD Id} + the instruction struct */
typedef struct { uint8_t b[2048]; uint32_t n; } RD;
static void rec(RD *r, uint32_t id, const void *d, uint32_t n) { pu(r->b, r->n, 8 + n); pu(r->b, r->n + 4, id); memcpy(r->b + r->n + 8, d, n); r->n += 8 + n; }
static void rect(RD *r, double x, double y, double w, double h, uint32_t br, uint32_t pn) { uint8_t d[40] = {0}; pd(d, 0, x); pd(d, 8, y); pd(d, 16, w); pd(d, 24, h); pu(d, 32, br); pu(d, 36, pn); rec(r, 0x40, d, 40); }
static void rrect(RD *r, double x, double y, double w, double h, double rx, double ry, uint32_t br) { uint8_t d[56] = {0}; pd(d, 0, x); pd(d, 8, y); pd(d, 16, w); pd(d, 24, h); pd(d, 32, rx); pd(d, 40, ry); pu(d, 48, br); rec(r, 0x42, d, 56); }
static void ellipse(RD *r, double cx, double cy, double rx, double ry, uint32_t br) { uint8_t d[40] = {0}; pd(d, 0, cx); pd(d, 8, cy); pd(d, 16, rx); pd(d, 24, ry); pu(d, 32, br); rec(r, 0x44, d, 40); }
static void line(RD *r, double x0, double y0, double x1, double y1, uint32_t pn) { uint8_t d[40] = {0}; pd(d, 0, x0); pd(d, 8, y0); pd(d, 16, x1); pd(d, 24, y1); pu(d, 32, pn); rec(r, 0x3e, d, 40); }
static void geom(RD *r, uint32_t br, uint32_t pn, uint32_t g) { uint8_t d[16] = {0}; pu(d, 0, br); pu(d, 4, pn); pu(d, 8, g); rec(r, 0x46, d, 16); }
static void image(RD *r, double x, double y, double w, double h, uint32_t img) { uint8_t d[40] = {0}; pd(d, 0, x); pd(d, 8, y); pd(d, 16, w); pd(d, 24, h); pu(d, 32, img); rec(r, 0x47, d, 40); }
static void push1(RD *r, uint32_t id, uint32_t h) { uint8_t d[8] = {0}; pu(d, 0, h); rec(r, id, d, 8); }
static void opacity(RD *r, double a) { uint8_t d[8]; pd(d, 0, a); rec(r, 0x4f, d, 8); }
static void pop(RD *r) { rec(r, 0x56, 0, 0); }
static uint32_t renderdata(RD *r) {
    uint32_t h = res(T_RENDERDATA); uint8_t p[12]; pu(p, 0, 0x18); pu(p, 4, h); pu(p, 8, r->n);
    w_wpfgfx_cor3_MilChannel_BeginCommand(ch, p, 12, r->n); w_wpfgfx_cor3_MilChannel_AppendCommandData(ch, r->b, r->n); w_wpfgfx_cor3_MilChannel_EndCommand(ch);
    return h;
}
static uint32_t visual(double ox, double oy) {
    uint32_t h = res(T_VISUAL); uint8_t p[24]; pu(p, 0, 0x1b); pu(p, 4, h); pd(p, 8, ox); pd(p, 16, oy); send(p, 24); return h;
}
static void vset(uint32_t cmd, uint32_t v, uint32_t x) { uint8_t p[12]; pu(p, 0, cmd); pu(p, 4, v); pu(p, 8, x); send(p, 12); }
static void child(uint32_t parent, uint32_t kid, uint32_t at) { uint8_t p[16]; pu(p, 0, 0x26); pu(p, 4, parent); pu(p, 8, kid); pu(p, 12, at); send(p, 16); }

/* pixels: premultiplied BGRA rows; these tests use opaque results, so they are the colour */
static uint8_t *px; static int W, H;
static uint32_t at(const uint8_t *b, int x, int y) { const uint8_t *q = b + ((size_t)y * W + x) * 4; return (uint32_t)q[3] << 24 | q[2] << 16 | q[1] << 8 | q[0]; }
static int near(uint32_t a, uint32_t b, int tol) { for (int s = 0; s < 32; s += 8) if (abs((int)(a >> s & 255) - (int)(b >> s & 255)) > tol) return 0; return 1; }

int main(int argc, char **argv) {
    char base[1024], recpath[1100], livepng[1100];
    snprintf(base, sizeof base, "%s", argc > 1 ? argv[1] : "/tmp/daisy-wpf-scene");
    snprintf(recpath, sizeof recpath, "%s.milrec", base); snprintf(livepng, sizeof livepng, "%s-live.png", base);
    setenv("DAISY_MIL_RECORD", recpath, 1); wpfgfx_record_reset();
    void *conn = 0; w_wpfgfx_cor3_WgxConnection_Create(0, &conn); w_wpfgfx_cor3_MilConnection_CreateChannel(conn, 0, &ch);

    /* the window's target: MILCMD_HWNDTARGET_CREATE (92 bytes), 200 x 120, clear colour white */
    uint32_t tg = res(T_HWNDTARGET); uint8_t tp[92] = {0}; C4 white = col(0xffffffff); uint64_t hwnd = 0x5150;
    pu(tp, 0, 0x31); pu(tp, 4, tg); put(tp, 8, &hwnd, 8); pu(tp, 32, 200); pu(tp, 36, 120); put(tp, 40, &white, 16); pd(tp, 76, 96); pd(tp, 84, 96);
    send(tp, 92);

    /* brushes and pens, as the Aero2 theme's colours */
    uint32_t window = solid(0xfff0f0f0), border = solid(0xff707070), face = solid(0xffdddddd), red = solid(0xffff0000), black = solid(0xff000000),
             blue = solid(0xff0000ff), orange = solid(0xffff8000), lin = gradient(0, 0xff0000ff, 0xff00ff00, 0, 0, 0, 1),
             rad = gradient(1, 0xffffffff, 0xff000000, 0, 0, 0, 0), line2 = pen(black, 2);

    /* a 2 x 2 bitmap: red, green / blue, white */
    void *fac = 0, *bmp = 0; static const uint32_t four[4] = {0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffffff};
    static const G BGRA = {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0f}};
    w_windowscodecs_WICCreateImagingFactory_Proxy(0x237, &fac);
    w_windowscodecs_IWICImagingFactory_CreateBitmapFromMemory_Proxy(fac, 2, 2, &BGRA, 8, 16, four, &bmp);
    uint32_t img = res(T_BITMAPSOURCE); w_wpfgfx_cor3_MilResource_SendCommandBitmapSource(img, bmp, ch);

    /* Window: the background, and a picture top right */
    RD r0 = {{0}}; rect(&r0, 0, 0, 200, 120, window, 0); image(&r0, 170, 5, 20, 20, img);
    uint32_t root = visual(0, 0); vset(0x22, root, renderdata(&r0));
    /* Grid */
    uint32_t grid = visual(0, 0); child(root, grid, 0);
    /* Button at (50, 40), 75 x 23: border then face (a uniform Border), a half-transparent mark, a 2-px line under it */
    RD r1 = {{0}}; rect(&r1, 0, 0, 75, 23, border, 0); rect(&r1, 1, 1, 73, 21, face, 0);
    opacity(&r1, 0.5); rect(&r1, 10, 5, 20, 10, red, 0); pop(&r1); line(&r1, 0, 30, 75, 30, line2);
    uint32_t button = visual(50, 40); vset(0x22, button, renderdata(&r1)); child(grid, button, 0);
    /* shapes at (10, 10): rounded gradient, radial ellipse, translated + clipped rectangle, a triangle */
    RD r2 = {{0}}; rrect(&r2, 0, 0, 30, 30, 8, 8, lin); ellipse(&r2, 55, 15, 12, 12, rad);
    push1(&r2, 0x51, translate(0, 35)); push1(&r2, 0x4d, rectgeom(0, 0, 15, 30)); rect(&r2, 0, 0, 30, 10, blue, 0); pop(&r2); pop(&r2);
    geom(&r2, orange, 0, triangle(70, 0, 100, 0, 70, 30));
    uint32_t shapes = visual(10, 10); vset(0x22, shapes, renderdata(&r2)); child(grid, shapes, 1);
    /* a half-transparent, doubled square at (150, 80) */
    RD r3 = {{0}}; rect(&r3, 0, 0, 10, 10, black, 0);
    uint32_t sq = visual(150, 80); vset(0x22, sq, renderdata(&r3)); vset(0x1c, sq, scale(2, 2));
    uint8_t al[16] = {0}; pu(al, 0, 0x20); pu(al, 4, sq); pd(al, 8, 0.5); send(al, 16); child(grid, sq, 2);
    /* the target's root, then the commit that shows it */
    vset(0x35, tg, root);
    g_present = 1; w_wpfgfx_cor3_MilComposition_SyncFlush(ch); g_present = 0;

    arm("a commit presents the window: one DC for the target's hwnd, 200 x 120, the button face 0xffdddddd straight-alpha",
        dc_gets == 1 && dc_for == (void *)0x5150 && argb_calls == 1 && argb_w == 200 && argb_h == 120 && argb_px == 0xffdddddd,
        "dc %d hwnd %p calls %d %dx%d px %08x", dc_gets, dc_for, argb_calls, argb_w, argb_h, argb_px);
    int got = wpfgfx_render(wpfgfx_channel_id(ch), tg, &px, &W, &H);
    arm("the target renders at its own size", got && W == 200 && H == 120, "%d %dx%d", got, W, H);
    if (!got) { printf("%d ok, %d failed\n", ok, bad); return 1; }
    wpfgfx_write_png(livepng, px, W, H);
    arm("the window background is #F0F0F0 exactly (scRGB in, sRGB bytes out)", at(px, 5, 115) == 0xfff0f0f0 && at(px, 199, 0) == 0xfff0f0f0, "%08x %08x", at(px, 5, 115), at(px, 199, 0));
    arm("the button's border is #707070 on its first column and row, its face #DDDDDD inside",
        at(px, 50, 50) == 0xff707070 && at(px, 60, 40) == 0xff707070 && at(px, 124, 62) == 0xff707070 && at(px, 51, 41) == 0xffdddddd && at(px, 123, 61) == 0xffdddddd,
        "%08x %08x %08x %08x %08x", at(px, 50, 50), at(px, 60, 40), at(px, 124, 62), at(px, 51, 41), at(px, 123, 61));
    arm("pixels just outside the button are background (edges land on pixel boundaries, no bleed)", at(px, 49, 50) == 0xfff0f0f0 && at(px, 125, 50) == 0xfff0f0f0 && at(px, 60, 39) == 0xfff0f0f0 && at(px, 60, 63) == 0xfff0f0f0,
        "%08x %08x %08x %08x", at(px, 49, 50), at(px, 125, 50), at(px, 60, 39), at(px, 60, 63));
    arm("red at opacity 0.5 over #DDDDDD blends to (238, 110, 110) within 1", near(at(px, 65, 50), 0xffee6e6e, 1), "%08x", at(px, 65, 50));
    arm("a 2-px black line at y 30 fills rows 69 and 70 and nothing below", at(px, 80, 69) == 0xff000000 && at(px, 80, 70) == 0xff000000 && at(px, 80, 71) == 0xfff0f0f0,
        "%08x %08x %08x", at(px, 80, 69), at(px, 80, 70), at(px, 80, 71));
    uint32_t mid = at(px, 25, 25);
    arm("the rounded rectangle's gradient runs blue to green: half-way down it is about half of each", (mid >> 16 & 255) < 3 && near(mid & 0xff00ff00, 0xff008000, 6) && abs((int)(mid & 255) - 0x7c) <= 6,
        "%08x", mid);
    arm("its top row is near blue and its bottom row near green", near(at(px, 25, 10), 0xff0000ff, 12) && near(at(px, 25, 39), 0xff00ff00, 12), "%08x %08x", at(px, 25, 10), at(px, 25, 39));
    arm("the 8-px rounded corner leaves the corner pixel as background", at(px, 10, 10) == 0xfff0f0f0 && at(px, 39, 39) == 0xfff0f0f0, "%08x %08x", at(px, 10, 10), at(px, 39, 39));
    uint32_t c = at(px, 65, 25), e = at(px, 73, 33), o = at(px, 78, 25);   /* e: on the rim at 45 degrees */
    arm("the radial ellipse is near white at its centre and background outside it", near(c, 0xffffffff, 24) && o == 0xfff0f0f0, "%08x %08x", c, o);
    arm("the ellipse's rim pixel at 45 degrees is anti-aliased: between the dark rim and the background",
        (e & 255) > 8 && (e & 255) < 0xf0 && (e >> 24) == 255, "%08x", e);
    arm("a pushed translation moves the blue rectangle down 35; the pushed clip keeps only its left 15 px",
        at(px, 15, 50) == 0xff0000ff && at(px, 24, 50) == 0xff0000ff && at(px, 25, 50) == 0xfff0f0f0 && at(px, 35, 50) == 0xfff0f0f0 && at(px, 15, 44) == 0xfff0f0f0,
        "%08x %08x %08x %08x %08x", at(px, 15, 50), at(px, 24, 50), at(px, 25, 50), at(px, 35, 50), at(px, 15, 44));
    arm("the path triangle is filled orange inside and leaves its other half alone", at(px, 82, 13) == 0xffff8000 && at(px, 107, 37) == 0xfff0f0f0, "%08x %08x", at(px, 82, 13), at(px, 107, 37));
    arm("a visual with alpha 0.5 and a 2x scale paints a 20 x 20 square at half black over #F0F0F0 (0x78 within 1)",
        near(at(px, 151, 81), 0xff787878, 1) && near(at(px, 169, 99), 0xff787878, 1) && at(px, 171, 99) == 0xfff0f0f0 && at(px, 169, 101) == 0xfff0f0f0,
        "%08x %08x %08x %08x", at(px, 151, 81), at(px, 169, 99), at(px, 171, 99), at(px, 169, 101));
    arm("the 2 x 2 bitmap drawn at 20 x 20: its four colours in the four quarters",
        near(at(px, 171, 6), 0xffff0000, 8) && near(at(px, 188, 6), 0xff00ff00, 8) && near(at(px, 171, 23), 0xff0000ff, 8) && near(at(px, 188, 23), 0xffffffff, 8),
        "%08x %08x %08x %08x", at(px, 171, 6), at(px, 188, 6), at(px, 171, 23), at(px, 188, 23));

    /* offline: the recording into a PNG, compared with the live picture */
    w_wpfgfx_cor3_MilConnection_DestroyChannel(ch); wpfgfx_record_reset();
    int made = wpfgfx_replay(recpath, base);
    char out[1200]; snprintf(out, sizeof out, "%s-1-%u.png", base, tg);
    CFURLRef u = CFURLCreateFromFileSystemRepresentation(0, (const uint8_t *)out, (CFIndex)strlen(out), 0);
    CGImageSourceRef is = CGImageSourceCreateWithURL(u, 0); CGImageRef im = is ? CGImageSourceCreateImageAtIndex(is, 0, 0) : 0;
    uint8_t *rp = calloc((size_t)W * H, 4); int diff = -1, imgdiff = 0, imgbg = 1;
    if (im && CGImageGetWidth(im) == (size_t)W && CGImageGetHeight(im) == (size_t)H) {
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef cx = CGBitmapContextCreate(rp, W, H, 8, W * 4, cs, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
        CGContextDrawImage(cx, CGRectMake(0, 0, W, H), im); CGContextRelease(cx); CGColorSpaceRelease(cs);
        diff = 0;
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
            int inimg = x >= 170 && x < 190 && y >= 5 && y < 25;
            if (inimg) { imgdiff += at(rp, x, y) != at(px, x, y); imgbg &= at(rp, x, y) == 0xfff0f0f0; }
            else diff += at(rp, x, y) != at(px, x, y);
        }
    }
    arm("the recording replays into one PNG identical to the live picture outside the bitmap", made == 1 && diff == 0, "%d PNGs, %d pixels differ", made, diff);
    arm("offline, the bitmap (a pointer from the recorded run) is left out, not drawn from stale memory", imgdiff > 0 && imgbg, "%d differ, background %d", imgdiff, imgbg);
    if (im) CGImageRelease(im);
    if (is) CFRelease(is);
    if (u) CFRelease(u);
    free(rp); free(px);
    w_wpfgfx_cor3_MILRelease(bmp); w_wpfgfx_cor3_MILRelease(fac);
    printf("%d ok, %d failed\n", ok, bad);
    return bad != 0;
}
